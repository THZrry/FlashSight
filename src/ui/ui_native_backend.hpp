// ui_native_backend.hpp - in-process backend (desktop builds: webview, WhaleUI).
//
// Calls FsApi directly; no HTTP, no serialization on the wire (rules: "桌面原生
// 不需要走 http，直接进程内用函数调用即可"). Events come from the FsApi event
// sink and are queued until the UI pumps them.
//
// ---------------------------------------------------------------------------
// WHY CALLS RUN OFF THE UI THREAD
//
// A model turn is not a fast function call: session.send blocks for the whole
// turn (provider round trip, then every tool call, then the next round). Running
// it on the UI thread froze the window for the entire turn - the desktop build
// had no streaming at all, just a dead frame until the answer was complete and
// then one repaint. The browser build never showed this because HttpBackend is
// genuinely async.
//
// So calls run on worker threads and results are delivered by poll() on the UI
// thread.
//
// ---------------------------------------------------------------------------
// ONE QUEUE, GROW ON DEMAND - NO LANES, NO WHITELISTS
//
// This used to be five queues with a hand-maintained list of methods per queue:
// control (interrupt/loopState/...), continuation (continue/resume), query
// (panel reads), net (vendor probes), and the shared pool. Every freeze was
// followed by a new name on one of those lists, and every list was wrong the
// moment a new method appeared: a method that was not on the "must not wait"
// list waited behind a ten-minute turn, and the fix was always "add it to the
// whitelist" - which is a maintenance treadmill, not a design.
//
// The real property is simply: NO CALL MAY WAIT FOR ANOTHER CALL. So there is
// one queue and the pool GROWS whenever every worker is busy. A turn occupies
// its own thread for its whole round trip; 中止, a panel read, a model listing
// and another session's turn each get their own thread the moment they arrive.
// Nothing is ordered against anything else, so there is nothing to classify and
// nothing to keep in sync.
//
// The cap only exists so a pathological burst cannot spawn unbounded threads;
// with 32 slots it is never reached in practice (the UI issues a handful of
// calls per interaction).
//
// ---------------------------------------------------------------------------
// RESULTS AND EVENTS ARE TWO QUEUES, AND DELTAS ARE COALESCED
//
// They used to share ONE FIFO. A streaming turn emits hundreds of deltas per
// second (every token of text and of reasoning), and the UI thread drains the
// queue in order - so a `session.list` or `model.allEnabled` reply that arrived
// while a turn was streaming sat behind thousands of deltas. The sidebar and the
// model list stayed empty until the turn stopped: "一个会话正在启动，其他会话和模型
// 列表都加载不出来".
//
// Two changes remove that:
//   * results are delivered FIRST (they are what the UI is waiting for), events
//     after; order within each queue is preserved,
//   * consecutive deltas for the same session are merged into one item, so a
//     burst of 300 tokens is one queue entry, not 300.
//
// The event queue stays bounded (kMaxQueuedItems) and drops only display-only
// events when it overflows - lifecycle events are never dropped.
//
// RE-ENTRANCY: a turn callback can call back into the backend (a tool asking for
// settings). That must NOT be queued behind the turn's own worker, or it would
// deadlock waiting for itself. `thread_local` marks "this thread is already
// inside a backend call", and such nested calls run inline.
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "ui_api.hpp"
#include "ui_backend.hpp"

namespace fs {

class FsApi;

namespace ui {

class NativeBackend : public IUiBackend {
 public:
  explicit NativeBackend(FsApi* api);
  ~NativeBackend() override;

  // Synchronous call: runs on the calling thread. Used by tests and by nested
  // calls from inside a turn.
  BackendResult call(const std::string& method, const Json& args) override;

  // Asynchronous: queued for a worker, result delivered by poll().
  //
  // The pool grows on demand (see the header comment): a call never waits for a
  // running turn, whatever method it is. There is no per-method lane.
  void call_async(const std::string& method, const Json& args,
                  BackendDone done) override;

  // Hard ceiling on worker threads. Growth is per queued call, so this is only
  // a guard against a pathological burst.
  static int max_workers() { return 32; }

  std::function<void()> subscribe(BackendEvent fn) override;

  // Called from the UI thread: delivers finished results and queued events.
  // Results and events share one queue, so their order is preserved.
  void poll() override;

  // FsApi runs the terminal poller on its own thread here.
  bool polls_server_side() const override { return true; }

  // Wait for in-flight calls (destructor, tests).
  void wait_idle();

  UiApi& api() { return *api_; }

 private:
  struct Item {
    bool is_event = false;
    std::string name;   // method (for a result) or event name
    Json payload;       // result data or event payload
    bool ok = true;
    std::string code;
    std::string message;
    BackendDone done;
  };

  struct Job {
    std::string method;
    Json args;
    BackendDone done;
  };

  void push(Item item);
  // Append to the event queue, merging into the tail when it is the same
  // coalescable delta for the same session. Caller holds mu_.
  void push_event_locked(Item item);
  void spawn_worker_locked();  // caller holds job_mu_
  void worker_main();
  void run_job(Job& job);

  std::unique_ptr<UiApi> api_;
  // Kept so shutdown can remove the event listener and abort running agents
  // BEFORE joining workers. Destroying the backend while the terminal poller/a
  // turn still holds a callback into it was a use-after-free at app exit.
  FsApi* fs_api_ = nullptr;
  int listener_id_ = 0;
  std::vector<BackendEvent> subs_;

  // UI-facing queues (workers and the event sink -> UI thread).
  //
  // SEPARATE ON PURPOSE: a result is what the UI is blocked on (a sidebar
  // refresh, a model list, a panel read) and must never wait behind a turn's
  // stream of deltas. See the header comment.
  std::deque<Item> results_;
  std::deque<Item> events_;
  std::mutex mu_;

  // The ONE work queue. Every method goes through it; the pool grows when no
  // worker is idle, so a queued call never waits for a running one.
  std::deque<Job> jobs_;
  std::mutex job_mu_;
  std::condition_variable job_cv_;
  std::vector<std::thread> workers_;
  int idle_workers_ = 0;  // guarded by job_mu_
  bool quit_ = false;     // guarded by job_mu_
  std::atomic<int> active_jobs_{0};
};

}  // namespace ui
}  // namespace fs
