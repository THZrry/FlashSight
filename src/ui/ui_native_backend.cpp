// ui_native_backend.cpp - in-process IUiBackend over FsApi.
//
// See the header for the two decisions that matter:
//   * calls run OFF the UI thread (otherwise a model turn freezes the window),
//   * a nested call from inside a turn runs INLINE (otherwise it would queue
//     behind the turn and deadlock).
#include "ui_native_backend.hpp"

#include <chrono>

#include "core/fs_api.hpp"

namespace fs {
namespace ui {

namespace {
// "This thread is already inside a backend call." A turn callback that calls
// back into the backend must not be queued behind the turn itself.
thread_local int g_in_backend_call = 0;

// The UI queue is bounded. The UI thread drains it every 50 ms, but a long
// tool-heavy turn can emit hundreds of events per second, and if the UI thread
// is stuck for a while (a big patch, a slow machine, a compositor stall) the
// queue used to grow without any limit - tool payloads and deltas accumulating
// in memory for as long as the stall lasts. That is the tool <-> UI seam the
// user suspected: the backend keeps working, the window is stuck, and memory
// climbs with every event.
constexpr size_t kMaxQueuedItems = 20000;

bool droppable_event(const std::string& name) {
  // Display-only events: the turn itself is persisted by the loop, and the
  // final state is re-read on turn.done / tab switch. Lifecycle events
  // (turn.done, loop.interrupted, permission.prompt, ...) are never dropped.
  return name == "stream.delta" || name == "tool.update" ||
         name == "assistant.interim" || name == "terminal.output" ||
         name == "subagent.started";
}
}  // namespace

NativeBackend::NativeBackend(FsApi* api)
    : api_(new UiApi(api)), fs_api_(api) {
  if (api) {
    // FsApi fans events out through this sink. Called from ANY thread (the turn
    // thread, a subagent, the terminal poller), so it only appends to the queue;
    // delivery happens in poll() on the UI thread. Keep the id so shutdown can
    // REMOVE it before `this` dies.
    listener_id_ = api->add_event_listener([this](const std::string& e, const Json& p) {
      Item item;
      item.is_event = true;
      item.name = e;
      item.payload = p;
      push(std::move(item));
    });
  }
}

NativeBackend::~NativeBackend() {
  // Order matters at app exit:
  //   1. Unsubscribe (waits for an in-flight emit, then no new callbacks can
  //      reach a half-destroyed NativeBackend).
  //   2. Abort every turn/subagent and stop the terminal poller, or the joins
  //      below wait for the running task (the console never exited).
  //   3. Only then stop and join the worker pool.
  if (fs_api_) {
    if (listener_id_ > 0) fs_api_->remove_event_listener(listener_id_);
    fs_api_->abort_all_agents();
  }
  {
    std::lock_guard<std::mutex> lk(job_mu_);
    quit_ = true;
  }
  job_cv_.notify_all();
  for (size_t i = 0; i < workers_.size(); ++i) {
    if (workers_[i].joinable()) workers_[i].join();
  }
  workers_.clear();
}

void NativeBackend::push(Item item) {
  std::lock_guard<std::mutex> lk(mu_);
  if (!item.is_event) {
    // Results go to their own queue and are delivered BEFORE any event, so a
    // sidebar refresh or a model list never waits behind a turn's stream.
    results_.push_back(std::move(item));
    return;
  }
  push_event_locked(std::move(item));
}

void NativeBackend::push_event_locked(Item item) {
  // COALESCE CONSECUTIVE DELTAS. A fast model emits hundreds of these per
  // second; each one used to be its own queue entry that the UI thread had to
  // walk (and, before the queue was split, that delayed every result behind
  // it). Merging the tail turns a burst into one entry with the same text.
  const bool delta = (item.name == "stream.delta" || item.name == "thinking.delta");
  if (delta && !events_.empty()) {
    Item& tail = events_.back();
    if (tail.is_event && tail.name == item.name &&
        jsonutil::get<std::string>(tail.payload, "sid", "") ==
            jsonutil::get<std::string>(item.payload, "sid", "") &&
        jsonutil::get<bool>(tail.payload, "fromSubagent", false) ==
            jsonutil::get<bool>(item.payload, "fromSubagent", false)) {
      tail.payload["text"] = jsonutil::get<std::string>(tail.payload, "text", "") +
                             jsonutil::get<std::string>(item.payload, "text", "");
      return;
    }
  }
  events_.push_back(std::move(item));
  if (events_.size() <= kMaxQueuedItems) return;
  // Over the cap: drop the OLDEST droppable event. Scanning from the front
  // keeps the newest content (what the user will see when the UI recovers) and
  // never drops a lifecycle event. O(n) only while overloaded.
  for (std::deque<Item>::iterator it = events_.begin(); it != events_.end(); ++it) {
    if (it->is_event && droppable_event(it->name)) {
      events_.erase(it);
      return;
    }
  }
  // A flood of lifecycle events: hard drop the oldest so the queue is bounded
  // no matter what.
  if (events_.size() > kMaxQueuedItems + 1024) events_.pop_front();
}

BackendResult NativeBackend::call(const std::string& method, const Json& args) {
  ++g_in_backend_call;
  BackendResult r;
  try {
    r = to_backend_result(api_->call(method, args));
  } catch (const std::exception& e) {
    r.ok = false;
    r.code = "internal";
    r.message = e.what();
  } catch (...) {
    r.ok = false;
    r.code = "internal";
    r.message = "unknown error";
  }
  --g_in_backend_call;
  return r;
}

void NativeBackend::call_async(const std::string& method, const Json& args,
                               BackendDone done) {
  // Re-entrant call (a turn callback asking for something): run it here. If it
  // were queued it would wait for the very turn that is asking, forever.
  if (g_in_backend_call > 0) {
    BackendResult r = call(method, args);
    if (done) done(r);
    return;
  }
  Job j;
  j.method = method;
  j.args = args;
  j.done = done;
  {
    std::lock_guard<std::mutex> lk(job_mu_);
    jobs_.push_back(std::move(j));
    ++active_jobs_;
    // GROW ON DEMAND. This is the whole scheduling policy: if no worker is idle,
    // the call gets its own thread. A turn therefore never delays 中止, a panel
    // read, a model listing or another session's turn - there is nothing to
    // classify and no list to keep in sync.
    if (idle_workers_ < static_cast<int>(jobs_.size()) &&
        static_cast<int>(workers_.size()) < max_workers()) {
      spawn_worker_locked();
    }
  }
  job_cv_.notify_all();
}

void NativeBackend::spawn_worker_locked() {
  // Caller holds job_mu_. The thread starts, blocks on the same mutex, and
  // returns here as soon as this scope ends.
  workers_.push_back(std::thread([this]() { worker_main(); }));
}

void NativeBackend::worker_main() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lk(job_mu_);
      ++idle_workers_;
      job_cv_.wait(lk, [this]() { return quit_ || !jobs_.empty(); });
      --idle_workers_;
      if (quit_ && jobs_.empty()) return;
      job = std::move(jobs_.front());
      jobs_.pop_front();
    }
    run_job(job);
    --active_jobs_;
  }
}

// Runs one job and queues its result for poll().
void NativeBackend::run_job(Job& job) {
  BackendResult r = call(job.method, job.args);
  Item item;
  item.is_event = false;
  item.name = job.method;
  item.payload = r.data;
  item.ok = r.ok;
  item.code = r.code;
  item.message = r.message;
  item.done = job.done;
  push(std::move(item));
}

std::function<void()> NativeBackend::subscribe(BackendEvent fn) {
  subs_.push_back(std::move(fn));
  size_t id = subs_.size() - 1;
  return [this, id]() {
    if (id < subs_.size()) subs_[id] = nullptr;
  };
}

void NativeBackend::poll() {
  std::deque<Item> results;
  std::deque<Item> events;
  {
    std::lock_guard<std::mutex> lk(mu_);
    results.swap(results_);
    events.swap(events_);
  }
  // RESULTS FIRST. The UI is blocked on these (a sidebar refresh, a model list,
  // a panel read); the events are stream content that can afford to wait one
  // more frame. This is what keeps the session and model lists loading while a
  // turn is streaming.
  for (size_t i = 0; i < results.size(); ++i) {
    Item& item = results[i];
    if (!item.done) continue;
    BackendResult r;
    r.ok = item.ok;
    r.data = item.payload;
    r.code = item.code;
    r.message = item.message;
    item.done(r);
  }
  for (size_t i = 0; i < events.size(); ++i) {
    Item& item = events[i];
    for (size_t k = 0; k < subs_.size(); ++k) {
      if (subs_[k]) subs_[k](item.name, item.payload);
    }
  }
}

void NativeBackend::wait_idle() {
  for (;;) {
    bool busy = false;
    {
      std::lock_guard<std::mutex> lk(job_mu_);
      busy = !jobs_.empty() || active_jobs_.load() != 0;
    }
    if (!busy) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

}  // namespace ui
}  // namespace fs
