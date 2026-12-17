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

// Two concurrent turns (multi-session auto mode) must not starve the UI's own
// panels: each turn holds a worker for its whole round trip, and a balance probe
// or a terminal grid fetch can hold another. 4 left no headroom, so every panel
// call queued behind the turns and the window showed stale state.
constexpr int kMaxWorkers = 8;
constexpr int kMaxControlWorkers = 4;
// Continuations (session.continue / session.resume) run a whole turn, so they
// get their own lane: sized like control, never shared with it (a continuation
// must not hold a control slot - 中止 has to stay instant) and never shared with
// the pool (which is where they used to wait behind other sessions' turns).
constexpr int kMaxContinuationWorkers = 4;
// The query lane's cap. Read-only panel loads (model list, a tab switch, the
// subagent list) run here so a turn cannot block them; four covers a session
// open, which fires info + turns + terminals + todos at once.
// 8, not 4: entering a session fires info + turns + terminals + todos, and the
// usage panel also fires provider.balances, which probes every vendor over the
// network (up to 5 s per call). With 4 workers a balance probe occupied a query
// worker and the next panel load waited for it - "进会话卡在额度查询".
constexpr int kMaxQueryWorkers = 8;
// Network probes: they are slow (up to 5 s each) but rare, and running many at
// once only multiplies the load on the vendor. Two covers "balances + model
// list" which the UI fires together when a session opens.
constexpr int kMaxNetWorkers = 2;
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

// CONTROL methods must never wait for a turn.
//
// The pool below exists so a model turn (minutes) does not freeze the window.
// But everything shared one queue: with two sessions running, two workers were
// parked inside session.send, and `session.interrupt` sat in the same queue
// BEHIND them. The user pressed 中止, the UI printed 正在停止…, and the request
// that would actually stop the turn was waiting for that turn to finish - up to
// the 120 s HTTP read timeout, or forever on an idle stream. `session.loopState`
// queued the same way, so turn_running never refreshed and the composer kept
// claiming 请求中 on a dead turn.
//
// These methods are all SHORT (set a flag, read a state, persist a setting) and
// are exactly the ones the UI needs while a turn is in flight, so they get their
// own lane.
bool NativeBackend::is_control_method(const std::string& m) {
  return m == "session.interrupt" || m == "session.loopState" ||
         m == "session.suspend" || m == "session.liveTurn" ||
         m == "session.todos" || m == "session.pendingWakes" ||
         m == "session.cancelWake" || m == "session.schedule" ||
         m == "session.setModel" || m == "session.setProvider" ||
         m == "session.setThinking" || m == "session.setAutoMode" ||
         m == "session.setPermission" || m == "session.setEnterSend" ||
         m == "session.refreshConfig" || m == "session.markSeen" ||
         // Approving a gate / answering an ask is the SAME failure mode: the turn
         // that is waiting for the answer is exactly the one holding the worker.
         m == "session.approve" || m == "tool.askAnswer" ||
         m == "steering.list" || m == "steering.push" ||
         m == "steering.edit" || m == "steering.erase" ||
         m == "steering.take" || m == "steering.reorder";
}
// CONTINUATIONS (session.continue / session.resume) are turns: the call does not
// return until the whole model round trip is over. That makes them unfit for
// BOTH other lanes:
//
//   * the shared pool is where they used to sit, and it is precisely what they
//     ended up waiting for - with two sessions running, every worker was inside
//     a turn and 继续 sat behind them ("点了继续没反应"),
//   * the control lane would be worse: four continuations would hold all four
//     control workers for minutes and 中止 itself would queue behind them - the
//     exact failure that lane exists to prevent.
//
// So they get a lane of their own, sized like control and never shared.
bool NativeBackend::is_continuation_method(const std::string& m) {
  return m == "session.continue" || m == "session.resume";
}
// READ-ONLY QUERIES get their own lane too.
//
// A turn holds a worker for MINUTES. Everything the UI reads WHILE a turn runs
// used to queue behind it in the shared pool, so with one turn in flight:
//
//   * the model picker spun on "加载中…" until that turn finished
//     ("模型列表不加载"),
//   * a freshly spawned subagent took minutes to appear ("子代理很久才加载
//     出来，感觉要等一轮完成"),
//   * a tab switch showed an empty transcript until the turn ended.
//
// These calls are short, they only READ, and the UI needs them exactly when a
// turn is busy - which is the definition of "must not be queued behind it".
// They are deliberately NOT on the control lane: a slow one (git.status spawns a
// process, provider.balances probes endpoints) must never delay 中止.
bool NativeBackend::is_query_method(const std::string& m) {
  return m == "model.allEnabled" || m == "model.list" ||
         m == "provider.listProviders" ||
         m == "provider.getProvider" || m == "provider.templates" ||
         m == "subagent.list" || m == "subagent.detail" ||
         m == "subagent.presets" ||
         m == "session.info" || m == "session.turns" ||
         m == "session.list" || m == "session.get" ||
         m == "session.context" || m == "usage.session" ||
         m == "usage.query" || m == "terminal.list" ||
         m == "terminal.show" || m == "terminal.search" ||
         m == "plan.get" || m == "plan.list" ||
         m == "workflow.list" || m == "workflow.get" ||
         m == "workflow.runs" || m == "git.status" ||
         m == "git.log" || m == "git.diff" || m == "git.branches" ||
         m == "skill.list" || m == "mcp.list" || m == "settings.dump" ||
         m == "session.todos";
}

// NETWORK lane: read-only, but every call is a real round trip to a vendor.
//
// provider.balances probes each configured endpoint (up to 5 s each) and
// provider.listModels / provider.testConnection wait for a model listing. They
// used to sit on the query lane with pure-memory reads; with several providers
// the probes occupied every query worker and the model picker sat on "加载中…"
// behind them ("模型列表要等极为夸张的延迟"). A memory read must never queue
// behind a network probe, so the two are separate queues.
bool NativeBackend::is_net_method(const std::string& m) {
  return m == "provider.balances" || m == "provider.listModels" ||
         m == "provider.testConnection";
}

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
    std::lock_guard<std::mutex> lk(ctrl_mu_);
    ctrl_quit_ = true;
  }
  ctrl_cv_.notify_all();
  for (size_t i = 0; i < ctrl_workers_.size(); ++i) {
    if (ctrl_workers_[i].joinable()) ctrl_workers_[i].join();
  }
  ctrl_workers_.clear();
  {
    std::lock_guard<std::mutex> lk(cont_mu_);
    cont_quit_ = true;
  }
  cont_cv_.notify_all();
  for (size_t i = 0; i < cont_workers_.size(); ++i) {
    if (cont_workers_[i].joinable()) cont_workers_[i].join();
  }
  cont_workers_.clear();
  {
    std::lock_guard<std::mutex> lk(net_mu_);
    net_quit_ = true;
  }
  net_cv_.notify_all();
  for (size_t i = 0; i < net_workers_.size(); ++i) {
    if (net_workers_[i].joinable()) net_workers_[i].join();
  }
  net_workers_.clear();
  {
    std::lock_guard<std::mutex> lk(query_mu_);
    query_quit_ = true;
  }
  query_cv_.notify_all();
  for (size_t i = 0; i < query_workers_.size(); ++i) {
    if (query_workers_[i].joinable()) query_workers_[i].join();
  }
  query_workers_.clear();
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
  queue_.push_back(std::move(item));
  if (queue_.size() <= kMaxQueuedItems) return;
  // Over the cap: drop the OLDEST droppable event. Scanning from the front
  // keeps the newest content (what the user will see when the UI recovers) and
  // never drops a lifecycle event. O(n) only while overloaded.
  for (std::deque<Item>::iterator it = queue_.begin(); it != queue_.end(); ++it) {
    if (it->is_event && droppable_event(it->name)) {
      queue_.erase(it);
      return;
    }
  }
  // A flood of lifecycle events: hard drop the oldest so the queue is bounded
  // no matter what.
  if (queue_.size() > kMaxQueuedItems + 1024) queue_.pop_front();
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
  if (is_control_method(method)) {
    enqueue_control(std::move(j));
    return;
  }
  if (is_continuation_method(method)) {
    enqueue_continuation(std::move(j));
    return;
  }
  if (is_net_method(method)) {
    enqueue_net(std::move(j));
    return;
  }
  if (is_query_method(method)) {
    enqueue_query(std::move(j));
    return;
  }
  bool need_worker = false;
  {
    std::lock_guard<std::mutex> lk(job_mu_);
    jobs_.push_back(std::move(j));
    ++active_jobs_;
    // Grow the pool on demand: a turn occupies one worker for minutes, and the
    // UI still needs to load panels while it runs. Idle workers are reused.
    if (idle_workers_ == 0 && static_cast<int>(workers_.size()) < kMaxWorkers) {
      need_worker = true;
    }
  }
  if (need_worker) spawn_worker();
  job_cv_.notify_one();
}

void NativeBackend::enqueue_control(Job job) {
  std::lock_guard<std::mutex> lk(ctrl_mu_);
  ctrl_jobs_.push_back(std::move(job));
  ++active_ctrl_;
  // Grow on demand, up to a small cap: two control calls that both touch the disk
  // (markSeen retries a rename, refreshConfig re-reads the file) must not make
  // 中止 wait for each other. The thread is started here, under the lock; it
  // simply blocks on the same mutex until this returns.
  if (static_cast<int>(ctrl_workers_.size()) < kMaxControlWorkers &&
      static_cast<int>(ctrl_workers_.size()) < static_cast<int>(ctrl_jobs_.size())) {
    ctrl_workers_.push_back(std::thread([this]() { control_main(); }));
  }
  ctrl_cv_.notify_all();
}

void NativeBackend::enqueue_continuation(Job job) {
  std::lock_guard<std::mutex> lk(cont_mu_);
  cont_jobs_.push_back(std::move(job));
  ++active_cont_;
  // Same growth rule as the other lanes: a continuation for session B must not
  // wait for the one session A is running.
  if (static_cast<int>(cont_workers_.size()) < kMaxContinuationWorkers &&
      static_cast<int>(cont_workers_.size()) < static_cast<int>(cont_jobs_.size())) {
    cont_workers_.push_back(std::thread([this]() { continuation_main(); }));
  }
  cont_cv_.notify_all();
}
void NativeBackend::enqueue_query(Job job) {
  std::lock_guard<std::mutex> lk(query_mu_);
  query_jobs_.push_back(std::move(job));
  ++active_query_;
  // A few threads: opening a session fires info + turns + terminals + todos at
  // once, and they should not serialize behind each other.
  if (static_cast<int>(query_workers_.size()) < kMaxQueryWorkers &&
      static_cast<int>(query_workers_.size()) < static_cast<int>(query_jobs_.size())) {
    query_workers_.push_back(std::thread([this]() { query_main(); }));
  }
  query_cv_.notify_all();
}

void NativeBackend::enqueue_net(Job job) {
  std::lock_guard<std::mutex> lk(net_mu_);
  net_jobs_.push_back(std::move(job));
  ++active_net_;
  // Small cap: a balance probe is one call per provider and the UI fires it
  // once per session open. More threads would only multiply the probes.
  if (static_cast<int>(net_workers_.size()) < kMaxNetWorkers &&
      static_cast<int>(net_workers_.size()) < static_cast<int>(net_jobs_.size())) {
    net_workers_.push_back(std::thread([this]() { net_main(); }));
  }
  net_cv_.notify_all();
}

// Runs one job and queues its result for poll(). Every lane shares this: the
// lanes differ only in WHICH queue a job waits in, never in how it is run.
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

void NativeBackend::query_main() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lk(query_mu_);
      query_cv_.wait(lk, [this]() { return query_quit_ || !query_jobs_.empty(); });
      if (query_quit_ && query_jobs_.empty()) return;
      job = std::move(query_jobs_.front());
      query_jobs_.pop_front();
    }
    run_job(job);
    --active_query_;
  }
}

void NativeBackend::net_main() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lk(net_mu_);
      net_cv_.wait(lk, [this]() { return net_quit_ || !net_jobs_.empty(); });
      if (net_quit_ && net_jobs_.empty()) return;
      job = std::move(net_jobs_.front());
      net_jobs_.pop_front();
    }
    run_job(job);
    --active_net_;
  }
}

void NativeBackend::control_main() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lk(ctrl_mu_);
      ctrl_cv_.wait(lk, [this]() { return ctrl_quit_ || !ctrl_jobs_.empty(); });
      if (ctrl_quit_ && ctrl_jobs_.empty()) return;
      job = std::move(ctrl_jobs_.front());
      ctrl_jobs_.pop_front();
    }
    run_job(job);
    --active_ctrl_;
  }
}

void NativeBackend::continuation_main() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lk(cont_mu_);
      cont_cv_.wait(lk, [this]() { return cont_quit_ || !cont_jobs_.empty(); });
      if (cont_quit_ && cont_jobs_.empty()) return;
      job = std::move(cont_jobs_.front());
      cont_jobs_.pop_front();
    }
    run_job(job);
    --active_cont_;
  }
}
void NativeBackend::spawn_worker() {
  // Spawned under job_mu_ by the caller's bookkeeping; the thread itself only
  // reads the queue.
  std::thread t([this]() { worker_main(); });
  std::lock_guard<std::mutex> lk(job_mu_);
  workers_.push_back(std::move(t));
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

std::function<void()> NativeBackend::subscribe(BackendEvent fn) {
  subs_.push_back(std::move(fn));
  size_t id = subs_.size() - 1;
  return [this, id]() {
    if (id < subs_.size()) subs_[id] = nullptr;
  };
}

void NativeBackend::poll() {
  std::deque<Item> batch;
  {
    std::lock_guard<std::mutex> lk(mu_);
    batch.swap(queue_);
  }
  for (size_t i = 0; i < batch.size(); ++i) {
    Item& item = batch[i];
    if (item.is_event) {
      for (size_t k = 0; k < subs_.size(); ++k) {
        if (subs_[k]) subs_[k](item.name, item.payload);
      }
      continue;
    }
    if (item.done) {
      BackendResult r;
      r.ok = item.ok;
      r.data = item.payload;
      r.code = item.code;
      r.message = item.message;
      item.done(r);
    }
  }
}

void NativeBackend::wait_idle() {
  // Every lane, not just the pool: a continuation or a panel load is also
  // "in flight", and a caller that waits only for jobs_ would join a thread
  // that is still inside a turn.
  for (;;) {
    bool busy = false;
    {
      std::lock_guard<std::mutex> lk(job_mu_);
      busy = !jobs_.empty() || active_jobs_.load() != 0;
    }
    {
      std::lock_guard<std::mutex> lk(ctrl_mu_);
      busy = busy || !ctrl_jobs_.empty() || active_ctrl_.load() != 0;
    }
    {
      std::lock_guard<std::mutex> lk(cont_mu_);
      busy = busy || !cont_jobs_.empty() || active_cont_.load() != 0;
    }
    {
      std::lock_guard<std::mutex> lk(query_mu_);
      busy = busy || !query_jobs_.empty() || active_query_.load() != 0;
    }
    {
      std::lock_guard<std::mutex> lk(net_mu_);
      busy = busy || !net_jobs_.empty() || active_net_.load() != 0;
    }
    if (!busy) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

}  // namespace ui
}  // namespace fs
