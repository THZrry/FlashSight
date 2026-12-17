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
// thread. FsApi is not thread-safe, so UiApi::call takes FsApi's shared
// recursive mutex around every route; the turn releases it for the model call
// so control calls (suspend / approve / panel loads) still get through.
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
  // CONTROL calls (interrupt / loopState / suspend / liveTurn) are NOT queued
  // behind the shared worker pool: see is_control_method() in the .cpp. They run
  // on their own lane so a turn that occupies a worker for an hour can never
  // delay the request that stops it. session.continue / session.resume are
  // turn-length calls, so they get a THIRD lane of their own rather than a
  // control slot - see is_continuation_method().
  void call_async(const std::string& method, const Json& args,
                  BackendDone done) override;

  // True for the methods that must never wait for a turn (exposed for tests:
  // the property is "stopping is not queued behind what it stops", which is
  // otherwise only observable by timing out a real turn).
  static bool is_control_method(const std::string& method);
  static bool is_query_method(const std::string& method);
  // True for the read-only calls that talk to a VENDOR over the network
  // (provider.balances probes every endpoint, listModels/testConnection do a
  // real round trip). Separate from the query lane: a memory read must never
  // queue behind a 5 s probe.
  static bool is_net_method(const std::string& method);
  // True for the calls that RUN a whole turn but are not session.send
  // (session.continue / session.resume). They get their own lane: the shared
  // pool is what they used to wait behind, and the control lane would let four
  // of them starve 中止.
  static bool is_continuation_method(const std::string& method);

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
  void spawn_worker();
  void worker_main();
  void control_main();
  void enqueue_control(Job job);
  // Continuation lane: whole-turn calls (continue / resume), separate from both
  // the pool (they must not wait behind another session's turn) and the control
  // lane (中止 must never wait behind them).
  void continuation_main();
  void enqueue_continuation(Job job);
  // Runs one job and queues the result for poll(). Shared by every lane.
  void run_job(Job& job);

  std::unique_ptr<UiApi> api_;
  // Kept so shutdown can remove the event listener and abort running agents
  // BEFORE joining workers. Destroying the backend while the terminal poller/a
  // turn still holds a callback into it was a use-after-free at app exit.
  FsApi* fs_api_ = nullptr;
  int listener_id_ = 0;
  std::vector<BackendEvent> subs_;

  // UI-facing queue (workers and the event sink -> UI thread).
  std::deque<Item> queue_;
  std::mutex mu_;

  // Work queue + worker pool (turns and panel loads).
  std::deque<Job> jobs_;
  std::mutex job_mu_;
  std::condition_variable job_cv_;
  std::vector<std::thread> workers_;
  int idle_workers_ = 0;  // guarded by job_mu_
  bool quit_ = false;
  std::atomic<int> active_jobs_{0};

  // Control lane. Deliberately NOT part of the pool above: the whole point is
  std::deque<Job> ctrl_jobs_;
  std::mutex ctrl_mu_;
  std::condition_variable ctrl_cv_;
  std::vector<std::thread> ctrl_workers_;
  bool ctrl_quit_ = false;
  std::atomic<int> active_ctrl_{0};

  // Continuation lane: session.continue / session.resume run a whole turn, so
  // they belong to neither lane above - the pool is what they used to wait
  // behind, and control must stay free for 中止.
  std::deque<Job> cont_jobs_;
  std::mutex cont_mu_;
  std::condition_variable cont_cv_;
  std::vector<std::thread> cont_workers_;
  bool cont_quit_ = false;
  std::atomic<int> active_cont_{0};

  // Query lane: read-only panel loads. A turn holds a worker for minutes, so a
  // model list / tab switch / subagent list must not queue behind it. Kept
  // SEPARATE from the control lane so a slow read (git.status spawns a process)
  // can never delay 中止.
  void query_main();
  void enqueue_query(Job job);
  std::deque<Job> query_jobs_;
  std::mutex query_mu_;
  std::condition_variable query_cv_;
  std::vector<std::thread> query_workers_;
  bool query_quit_ = false;
  std::atomic<int> active_query_{0};

  // NETWORK lane: read-only calls that talk to a vendor (provider.balances
  // probes every configured endpoint, up to 5 s each; provider.listModels and
  // provider.testConnection do a real round trip).
  //
  // They used to share the query lane with pure-memory reads, and with enough
  // providers the probes occupied every query worker - the model picker then sat
  // on "加载中…" behind them ("模型列表要等极为夸张的延迟"). A memory read must
  // never queue behind a network probe.
  void net_main();
  void enqueue_net(Job job);
  std::deque<Job> net_jobs_;
  std::mutex net_mu_;
  std::condition_variable net_cv_;
  std::vector<std::thread> net_workers_;
  bool net_quit_ = false;
  std::atomic<int> active_net_{0};
};

}  // namespace ui
}  // namespace fs
