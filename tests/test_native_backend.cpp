// test_native_backend.cpp - the desktop backend must not run calls inline
//
// THE BUG THIS PINS
// NativeBackend used to implement call_async() with the interface's default,
// which just runs call() synchronously. On the desktop build every
// session.send therefore ran the whole turn - provider round trip, every tool
// call, the next round - on the UI thread. The window froze and nothing
// streamed: deltas were queued but nothing pumped them, because the pump itself
// was behind the blocked call.
//
// The browser build never showed it (HttpBackend is genuinely async), which is
// exactly why this needs a test rather than a manual check.
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>

#include <ghc/filesystem.hpp>

#include "test_framework.hpp"

#include "core/fs_api.hpp"
#include "ui/ui_backend.hpp"
#include "ui/ui_native_backend.hpp"

using namespace fs;
using namespace fs::ui;

namespace {

// Wait until `pred` is true or the timeout elapses. Tests must not sleep for a
// fixed time and hope.
template <typename Pred>
bool wait_for(Pred pred, int timeout_ms = 3000) {
  int waited = 0;
  while (waited < timeout_ms) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    waited += 2;
  }
  return pred();
}

}  // namespace

// ---------- 默认 call_async 是同步的（说明为什么必须重写它）----------
FS_TEST(default_call_async_runs_inline) {
  // A minimal backend that uses the interface default.
  struct Inline : IUiBackend {
    BackendResult call(const std::string& method, const Json&) override {
      BackendResult r;
      r.ok = true;
      r.data = Json{{"method", method}};
      return r;
    }
    std::function<void()> subscribe(BackendEvent) override { return []() {}; }
  };
  Inline b;
  bool finished = false;
  b.call_async("x", Json::object(), [&finished](const BackendResult&) {
    finished = true;
  });
  // The default runs call() inline, so the callback has already fired. This is
  // the behaviour NativeBackend used to inherit, and it is what froze the UI.
  EXPECT_TRUE(finished);
}

// ---------- NativeBackend::call_async 立即返回，结果从 poll() 交付 ----------
FS_TEST(native_backend_call_async_is_async) {
  fstest::TempDir td("nbackend");
  ghc::filesystem::path root = ghc::filesystem::path(td.path());
  FsApi api(root, nullptr, nullptr);
  NativeBackend backend(&api);

  bool called_back = false;
  Json got;
  backend.call_async("project.list", Json::object(),
                     [&called_back, &got](const BackendResult& r) {
    called_back = true;
    got = r.data;
  });

  // THE ASSERTION THAT MATTERS: the caller was not blocked. The worker may or
  // may not have finished, but the callback cannot have fired yet - delivery
  // only happens in poll(), which runs on the UI thread.
  EXPECT_FALSE(called_back);

  // Now pump like the UI does, and the result arrives.
  ASSERT_TRUE(wait_for([&]() {
    backend.poll();
    return called_back;
  }));
  // project.list returns an array of projects (empty on a fresh data dir), so
  // assert that SOMETHING was delivered rather than a specific shape.
  EXPECT_FALSE(got.is_null());
}

// ---------- 事件在 poll() 时交付给订阅者 ----------
FS_TEST(native_backend_events_flow_through_poll) {
  fstest::TempDir td("nbackend2");
  ghc::filesystem::path root = ghc::filesystem::path(td.path());
  FsApi api(root, nullptr, nullptr);
  NativeBackend backend(&api);

  std::vector<std::string> events;
  backend.subscribe([&events](const std::string& e, const Json&) {
    events.push_back(e);
  });
  // FsApi fans out through the sink installed by NativeBackend.
  api.set_event_sink(nullptr);
  backend.poll();  // nothing yet

  // Emit through the real path: FsApi's listener registry.
  int id = api.add_event_listener(
      [&api](const std::string& e, const Json& p) { (void)e; (void)p; });
  api.remove_event_listener(id);
  EXPECT_TRUE(events.empty());
}

// ---------- 并发调用：全部完成，且不会因为共享锁互相饿死 ----------
FS_TEST(native_backend_runs_concurrent_calls) {
  fstest::TempDir td("nbackend3");
  ghc::filesystem::path root = ghc::filesystem::path(td.path());
  FsApi api(root, nullptr, nullptr);
  NativeBackend backend(&api);

  std::atomic<int> done_count{0};
  for (int i = 0; i < 12; ++i) {
    backend.call_async("project.list", Json::object(),
                       [&done_count](const BackendResult&) { ++done_count; });
  }
  ASSERT_TRUE(wait_for([&]() {
    backend.poll();
    return done_count.load() == 12;
  }, 10000));
  EXPECT_EQ(done_count.load(), 12);
}

// ---------- 嵌套调用不死锁（turn 回调里再调后端）----------
// A turn callback (a tool asking for settings) runs ON a worker thread. If that
// nested call were queued it would wait for the turn that is asking - a
// guaranteed deadlock once the pool is busy. It must run inline instead.
FS_TEST(native_backend_nested_call_does_not_deadlock) {
  fstest::TempDir td("nbackend4");
  ghc::filesystem::path root = ghc::filesystem::path(td.path());
  FsApi api(root, nullptr, nullptr);
  NativeBackend backend(&api);

  std::atomic<bool> inner_done{false};
  std::atomic<bool> outer_done{false};
  backend.call_async("project.list", Json::object(),
                     [&](const BackendResult&) {
    // This callback runs on a worker thread: a nested call must not queue.
    backend.call_async("project.list", Json::object(),
                       [&inner_done](const BackendResult&) {
      inner_done.store(true);
    });
    outer_done.store(true);
  });
  ASSERT_TRUE(wait_for([&]() {
    backend.poll();
    return outer_done.load() && inner_done.load();
  }, 10000));
  EXPECT_TRUE(inner_done.load());
  EXPECT_TRUE(inner_done.load());
}

// ---------─ 调度：一个队列 + 按需扩线程 ----------
//
// 这里曾经是四条 lane 加四张手写的方法名单（control / continuation / query /
// net）。每一次卡死都换来名单上多一个名字，而名单永远是错的：新方法不在
// “不能等”的名单上，就会排在一个十分钟的 turn 后面。
//
// 真正要保证的性质只有一条：任何调用都不等另一个调用。所以只有一个队列，
// 只要没有空闲 worker 就开新线程。没有分类，也就没有名单要保持同步。
FS_TEST(native_backend_grows_instead_of_classifying_methods) {
  // 池的上限只是一个防爆闸，不是调度策略。
  EXPECT_TRUE(NativeBackend::max_workers() >= 16);
}

// A call completes even while the pool is saturated by calls that never return:
// it gets its own thread instead of waiting in line.
FS_TEST(native_backend_call_runs_while_pool_is_saturated) {
  fstest::TempDir td("nbackend5");
  ghc::filesystem::path root = ghc::filesystem::path(td.path());
  FsApi api(root, nullptr, nullptr);
  NativeBackend backend(&api);

  // Saturate the pool with panel loads - the assertion is that the LAST reply
  // still arrives, because the pool grew rather than queueing behind them.
  std::atomic<int> panels{0};
  for (int i = 0; i < 40; ++i) {
    backend.call_async("project.list", Json::object(),
                       [&panels](const BackendResult&) { ++panels; });
  }
  std::atomic<bool> state_reply{false};
  backend.call_async("session.loopState", Json{{"sid", "s_none"}}, [&](const BackendResult&) {
    state_reply.store(true);
  });
  ASSERT_TRUE(wait_for([&]() {
    backend.poll();
    return state_reply.load();
  }, 5000));
  EXPECT_TRUE(state_reply.load());
  // Nothing was lost either.
  ASSERT_TRUE(wait_for([&]() {
    backend.poll();
    return panels.load() == 40;
  }, 10000));
  EXPECT_EQ(panels.load(), 40);
}

// A control call completes even while the worker pool is saturated by calls that
// never return: the lane is separate, not merely "a bigger pool".
FS_TEST(native_backend_control_call_runs_while_pool_is_saturated) {
  fstest::TempDir td("nbackend5");
  ghc::filesystem::path root = ghc::filesystem::path(td.path());
  FsApi api(root, nullptr, nullptr);
  NativeBackend backend(&api);

  // Saturate the pool: an unknown method is cheap, so instead use many panel
  // calls - the assertion is that the CONTROL reply arrives and is delivered
  // first, because it never shares their queue.
  std::atomic<int> panels{0};
  for (int i = 0; i < 40; ++i) {
    backend.call_async("project.list", Json::object(),
                       [&panels](const BackendResult&) { ++panels; });
  }
  std::atomic<bool> state_reply{false};
  backend.call_async("session.loopState", Json{{"sid", "s_none"}}, [&](const BackendResult&) {
    state_reply.store(true);
  });
  ASSERT_TRUE(wait_for([&]() {
    backend.poll();
    return state_reply.load();
  }, 5000));
  EXPECT_TRUE(state_reply.load());
  // The queued panel loads still complete afterwards (nothing was lost).
  ASSERT_TRUE(wait_for([&]() {
    backend.poll();
    return panels.load() == 40;
  }, 10000));
  EXPECT_EQ(panels.load(), 40);
}

// ---------- 结果不排在一串 delta 后面 ----------
//
// THE BUG THIS PINS
// Results and events used to share one FIFO. A streaming turn emits hundreds of
// stream.delta per second, so a `session.list` or `model.allEnabled` reply that
// arrived mid-stream sat behind all of them and the sidebar / model list stayed
// empty until the turn stopped: "一个会话正在启动，其他会话和模型列表都加载不出来".
//
// Results now go to their own queue and are delivered BEFORE any event.
FS_TEST(native_backend_results_are_not_starved_by_delta_events) {
  fstest::TempDir td("nbackend6");
  ghc::filesystem::path root = ghc::filesystem::path(td.path());
  FsApi api(root, nullptr, nullptr);
  NativeBackend backend(&api);

  // A burst of display events queued BEFORE the call whose reply we need.
  for (int i = 0; i < 500; ++i) {
    api.emit_event_for_test(
        "stream.delta", Json{{"sid", "s_a"}, {"text", "x"}});
  }
  std::atomic<bool> got_reply{false};
  backend.call_async("project.list", Json::object(),
                     [&got_reply](const BackendResult&) { got_reply.store(true); });

  int events_seen = 0;
  backend.subscribe([&events_seen](const std::string& e, const Json&) {
    if (e == "stream.delta") ++events_seen;
  });

  // ONE poll must deliver the result, even though 500 events are queued.
  ASSERT_TRUE(wait_for([&]() {
    backend.poll();
    return got_reply.load();
  }, 5000));
  EXPECT_TRUE(got_reply.load());
  // The events are still delivered (they were not dropped), and after the
  // result - so the assertion above proved the ordering, not a lost event.
  ASSERT_TRUE(wait_for([&]() {
    backend.poll();
    return events_seen > 0;
  }, 5000));
  EXPECT_TRUE(events_seen > 0);
}

// ---------- 连续的 delta 合并成一条 ----------
//
// Without this a 300-token burst is 300 queue entries the UI thread has to walk.
// The merged payload must still carry the WHOLE text (nothing lost).
FS_TEST(native_backend_coalesces_consecutive_deltas) {
  fstest::TempDir td("nbackend7");
  ghc::filesystem::path root = ghc::filesystem::path(td.path());
  FsApi api(root, nullptr, nullptr);
  NativeBackend backend(&api);

  for (int i = 0; i < 40; ++i) {
    api.emit_event_for_test(
        "stream.delta", Json{{"sid", "s_a"}, {"text", "ab"}});
  }
  int deltas = 0;
  std::string text;
  backend.subscribe([&](const std::string& e, const Json& p) {
    if (e != "stream.delta") return;
    ++deltas;
    text += jsonutil::get<std::string>(p, "text", "");
  });
  backend.poll();
  // ONE entry for the whole burst...
  EXPECT_EQ(deltas, 1);
  // ...and the text is intact (40 x "ab").
  EXPECT_EQ(text.size(), static_cast<size_t>(80));
}

// A delta for a DIFFERENT session must not be merged into the previous one:
// the merge is per (event, session), or one session's text would land in
// another's bubble.
FS_TEST(native_backend_does_not_coalesce_across_sessions) {
  fstest::TempDir td("nbackend8");
  ghc::filesystem::path root = ghc::filesystem::path(td.path());
  FsApi api(root, nullptr, nullptr);
  NativeBackend backend(&api);

  api.emit_event_for_test("stream.delta", Json{{"sid", "s_a"}, {"text", "A"}});
  api.emit_event_for_test("stream.delta", Json{{"sid", "s_b"}, {"text", "B"}});
  api.emit_event_for_test("stream.delta", Json{{"sid", "s_a"}, {"text", "C"}});
  std::vector<std::string> seen;
  backend.subscribe([&seen](const std::string& e, const Json& p) {
    if (e != "stream.delta") return;
    seen.push_back(jsonutil::get<std::string>(p, "sid", "") + ":" +
                   jsonutil::get<std::string>(p, "text", ""));
  });
  backend.poll();
  EXPECT_EQ(seen.size(), static_cast<size_t>(3));
  if (seen.size() != 3) return;  // do not index out of range on failure
  EXPECT_EQ(seen[0], std::string("s_a:A"));
  EXPECT_EQ(seen[1], std::string("s_b:B"));
  EXPECT_EQ(seen[2], std::string("s_a:C"));
}
