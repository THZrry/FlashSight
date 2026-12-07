// test_terminal.cpp - 终端子系统（reproc 封装）单测：真实起子进程、读输出、
// kill、交互式终端与输出编码。跑的是本机 shell，不碰网络。
#include "test_framework.hpp"

#include "core/shell_detect.hpp"
#include "core/terminal_manager.hpp"
#include "core/terminal_registry.hpp"
#include "common/fs_clock.hpp"
#include "common/fs_encoding.hpp"

using namespace fs;

#include <atomic>
#include <chrono>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dirent.h>
#endif

namespace {
int open_handle_count() {
#if defined(_WIN32)
  DWORD n = 0;
  ::GetProcessHandleCount(::GetCurrentProcess(), &n);
  return static_cast<int>(n);
#else
  int n = 0;
  if (DIR* d = ::opendir("/proc/self/fd")) {
    while (dirent* e = ::readdir(d)) {
      if (e->d_name[0] != '.') ++n;
    }
    ::closedir(d);
  }
  return n;
#endif
}
}  // namespace

// A finished terminal must release its reproc pipes/ConPTY/process handle
// immediately, not only when the manager is destroyed. The old code kept every
// Proc for the process lifetime: a long Linux session leaked 2-3 fds per
// terminal_exec and eventually failed tools with EMFILE/"打开文件过多".
FS_TEST(terminal_finished_commands_release_handles) {
  WallClock clock;
  TerminalRegistry reg(&clock);
  TerminalManager mgr(&reg, &clock);
  // Let any startup handles settle before taking the baseline.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const int before = open_handle_count();
  for (int i = 0; i < 12; ++i) {
    Json args = Json::object();
    args["command"] = "echo release-" + std::to_string(i);
    args["background"] = false;
    args["timeoutMs"] = 10000;
    Json out;
    ASSERT_TRUE(mgr.spawn(args, &out).ok());
  }
  // The Procs still exist for their output, but the OS handles must be gone.
  // Allow a small margin for unrelated CRT/loader handles.
  const int after = open_handle_count();
  EXPECT_TRUE(after <= before + 4);
}


FS_TEST(shell_detect_finds_something) {
  std::vector<ShellInfo> shells = ShellDetector::detect_all();
  // cmd 在 Windows 必可用；POSIX 上 bash/sh 至少有一个
  EXPECT_TRUE(!shells.empty());
  ShellInfo best = ShellDetector::resolve("", shells);
  EXPECT_TRUE(!best.name.empty());
}

FS_TEST(terminal_spawn_captures_output) {
  WallClock clock;
  TerminalRegistry reg(&clock);
  TerminalManager mgr(&reg, &clock);
  // 用 shell 跑一条打印命令（跨平台：echo 在 cmd/bash 都有）
  Json args = Json::object();
  args["command"] = "echo flashsight-term-test";
  args["background"] = false;
  args["timeoutMs"] = 15000;
  Json out;
  FsResult r = mgr.spawn(args, &out);
  ASSERT_TRUE(r.ok());
  std::string status = jsonutil::get<std::string>(out, "status", "");
  EXPECT_EQ(status, std::string("exited"));
  std::string output = jsonutil::get<std::string>(out, "output", "");
  EXPECT_TRUE(output.find("flashsight-term-test") != std::string::npos);
  // 注册表里应有一条已退出记录
  std::string tid = jsonutil::get<std::string>(out, "tid", "");
  EXPECT_TRUE(!tid.empty());
  const TermEntry* e = reg.find(tid);
  ASSERT_TRUE(e != nullptr);
  EXPECT_TRUE(e->status == TermStatus::kExited);
}

// A foreground command that overruns the TOOL budget returns at the deadline
// and is handed to the background. The model then decides: poll it, kill it, or
// leave it. Killing at the deadline destroyed the work and there was no terminal
// left to inspect ("terminal_exec 显示完成，却没有终端").
FS_TEST(terminal_foreground_timeout_detaches) {
  WallClock clock;
  TerminalRegistry reg(&clock);
  TerminalManager mgr(&reg, &clock);
  // `ping 127.0.0.1` is the portable long-ish command: BusyBox pings until
  // killed, Windows ping sends four packets (~3 s). Both exceed 300 ms. Do NOT
  // use `ping -n N`: BusyBox has no -n count and exits immediately with usage.
  std::string cmd = "ping 127.0.0.1";
  Json args = Json::object();
  args["command"] = cmd;
  args["background"] = false;
  args["timeoutMs"] = 300;
  Json out;
  FsResult r = mgr.spawn(args, &out);
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(jsonutil::get<std::string>(out, "status", ""), std::string("running"));
  EXPECT_TRUE(jsonutil::get<bool>(out, "timedOut", false));
  std::string tid = jsonutil::get<std::string>(out, "tid", "");
  ASSERT_TRUE(!tid.empty());
  const TermEntry* e = reg.find(tid);
  ASSERT_TRUE(e != nullptr);
  // Still alive, and now a real background terminal the drawer can list.
  EXPECT_TRUE(e->status == TermStatus::kRunning);
  EXPECT_TRUE(e->kind == TermKind::kModelBg);
  EXPECT_TRUE(e->timed_out);
  Json p;
  ASSERT_TRUE(mgr.poll(Json{{"tid", tid}}, &p).ok());
  EXPECT_EQ(jsonutil::get<std::string>(p, "status", ""), std::string("running"));
  // Clean up the child.
  ASSERT_TRUE(mgr.kill(Json{{"tid", tid}}, &p).ok());
}

// The real freeze (batch 134): the shell spawned a child (`run.exe`) and
// BusyBox closed reproc's inherited EXIT pipe early. `reproc_wait(handle, 0)`
// then blocked in WaitForSingleObject(INFINITE) — the 60 s budget never fired,
// and tick() held the terminal mutex forever. A shell command that spawns a
// child is the regression shape.
FS_TEST(terminal_foreground_timeout_with_a_shell_child) {
  WallClock clock;
  TerminalRegistry reg(&clock);
  TerminalManager mgr(&reg, &clock);
  ShellInfo sh = ShellDetector::resolve("", ShellDetector::detect_all());
  std::string cmd = "ping 127.0.0.1";
  if (sh.name == "bash" || sh.name == "sh" || sh.name == "zsh" ||
      sh.name == "dash") {
    cmd = "sleep 5 & wait";
  }
  Json args = Json::object();
  args["command"] = cmd;
  args["background"] = false;
  args["timeoutMs"] = 300;
  Json out;
  FsResult r = mgr.spawn(args, &out);
  ASSERT_TRUE(r.ok());
  EXPECT_TRUE(jsonutil::get<bool>(out, "timedOut", false));
  std::string tid = jsonutil::get<std::string>(out, "tid", "");
  ASSERT_TRUE(!tid.empty());
  // tick() must also return promptly while that shell and its child are alive.
  std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < 3; ++i) mgr.tick();
  int64_t elapsed = static_cast<int64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0).count());
  EXPECT_TRUE(elapsed < 1000);
  Json p;
  ASSERT_TRUE(mgr.kill(Json{{"tid", tid}}, &p).ok());
}

// The foreground budget is the TOOL's: a model-supplied larger value cannot
// turn terminal_exec into a ten-minute blocking call (and an omitted value does
// not need to be supplied by the model at all). We cannot wait 60 s here, so
// assert the clamp through the returned budget.
FS_TEST(terminal_foreground_budget_is_capped) {
  WallClock clock;
  TerminalRegistry reg(&clock);
  TerminalManager mgr(&reg, &clock);
  Json args = Json::object();
  args["command"] = "echo budget";
  args["background"] = false;
  args["timeoutMs"] = 600000;  // the old "10 min" allowance
  Json out;
  ASSERT_TRUE(mgr.spawn(args, &out).ok());
  // The waiter's actual deadline is reported; 600000 must have become 60000.
  EXPECT_EQ(jsonutil::get_int(out, "budgetMs", 0), int64_t(60000));
  // A smaller value is honoured: the model may shorten the wait.
  args["timeoutMs"] = 250;
  Json out2;
  ASSERT_TRUE(mgr.spawn(args, &out2).ok());
  EXPECT_EQ(jsonutil::get_int(out2, "budgetMs", 0), int64_t(250));
  // Omitted/0 uses the tool default, not an unbounded wait.
  args["timeoutMs"] = 0;
  Json out3;
  ASSERT_TRUE(mgr.spawn(args, &out3).ok());
  EXPECT_EQ(jsonutil::get_int(out3, "budgetMs", 0), int64_t(60000));
}

// A foreground terminal must honor the user's 中止 immediately, not keep the
// turn waiting for its (up to 10 minute) timeout.
FS_TEST(terminal_foreground_cancel_kills) {
  WallClock clock;
  TerminalRegistry reg(&clock);
  TerminalManager mgr(&reg, &clock);
#if defined(_WIN32)
  std::string cmd = "ping 127.0.0.1";
#else
  std::string cmd = "sleep 20";
#endif
  Json args = Json::object();
  args["command"] = cmd;
  args["background"] = false;
  args["timeoutMs"] = 20000;
  std::atomic<bool> cancel{false};
  std::thread t([&]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    cancel.store(true);
  });
  Json out;
  FsResult r = mgr.spawn(args, &out,
                         [&]() { return cancel.load(); });
  t.join();
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(jsonutil::get<std::string>(out, "status", ""), std::string("exited"));
  EXPECT_TRUE(jsonutil::get<bool>(out, "cancelled", false));
}

FS_TEST(terminal_poll_and_kill) {
  WallClock clock;
  TerminalRegistry reg(&clock);
  TerminalManager mgr(&reg, &clock);
  // 后台跑一个会持续一段时间的命令（BusyBox 的 ping 没有 -n 计数）
  std::string cmd = "ping 127.0.0.1";
  Json args = Json::object();
  args["command"] = cmd;
  args["background"] = true;
  args["timeoutMs"] = 20000;
  Json out;
  FsResult r = mgr.spawn(args, &out);
  ASSERT_TRUE(r.ok());
  std::string tid = jsonutil::get<std::string>(out, "tid", "");
  EXPECT_EQ(jsonutil::get<std::string>(out, "status", ""), std::string("running"));

  // poll：还在跑
  Json p;
  FsResult pr = mgr.poll(Json{{"tid", tid}}, &p);
  ASSERT_TRUE(pr.ok());
  EXPECT_EQ(jsonutil::get<std::string>(p, "status", ""), std::string("running"));

  // kill：应能终止
  Json k;
  FsResult kr = mgr.kill(Json{{"tid", tid}}, &k);
  ASSERT_TRUE(kr.ok());
  EXPECT_EQ(jsonutil::get<std::string>(k, "status", ""), std::string("killed"));
  const TermEntry* e = reg.find(tid);
  ASSERT_TRUE(e != nullptr);
  EXPECT_TRUE(e->status == TermStatus::kExited || e->status == TermStatus::kKilled);
}

// A BACKGROUND terminal has no reproc_wait waiter, so timeoutMs used to be read
// and ignored: the process ran until the app closed. tick() must enforce the
// deadline for it too, otherwise the "60000 ms terminal still running after 30
// minutes" report is unfixable.
FS_TEST(terminal_background_timeout_kills) {
  WallClock clock;
  TerminalRegistry reg(&clock);
  TerminalManager mgr(&reg, &clock);
  // Portable long command: BusyBox pings until killed, Windows ping ~3 s.
  std::string cmd = "ping 127.0.0.1";
  Json args = Json::object();
  args["command"] = cmd;
  args["background"] = true;
  args["timeoutMs"] = 200;
  Json out;
  FsResult r = mgr.spawn(args, &out);
  ASSERT_TRUE(r.ok());
  std::string tid = jsonutil::get<std::string>(out, "tid", "");
  ASSERT_TRUE(!tid.empty());
  // tick drives the deadline; give terminate + kill two cycles to land.
  bool exited = false;
  for (int i = 0; i < 20 && !exited; ++i) {
    mgr.tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const TermEntry* e = reg.find(tid);
    exited = e && e->status != TermStatus::kRunning;
  }
  const TermEntry* e = reg.find(tid);
  ASSERT_TRUE(e != nullptr);
  EXPECT_TRUE(e->status != TermStatus::kRunning);
}

// A timeout is a persisted fact, not a transient log line: after a restart the
// record must still say why it is in the list.
FS_TEST(terminal_registry_timed_out_roundtrip) {
  WallClock clock;
  TerminalRegistry reg(&clock);
  TermEntry e = reg.create("s1", TermKind::kModelBg, "bash", "", "", false, 1000);
  reg.mark_timed_out(e.tid);
  const TermEntry* live = reg.find(e.tid);
  ASSERT_TRUE(live != nullptr);
  Json j = live->to_json();
  EXPECT_TRUE(jsonutil::get<bool>(j, "timedOut", false));
  TermEntry back = TermEntry::from_json(j);
  EXPECT_TRUE(back.timed_out);
}

// A foreground command must NOT hold the manager lock while it waits: tick()
// (the wake scheduler's clock), other spawns and poll/kill all share it. The
// two-session freeze was `terminal_exec sleep 60` blocking every one of them for
// a minute.
FS_TEST(terminal_foreground_wait_does_not_block_the_manager) {
  WallClock clock;
  TerminalRegistry reg(&clock);
  TerminalManager mgr(&reg, &clock);
#if defined(_WIN32)
  std::string slow = "ping -n 5 127.0.0.1 > nul";   // ~4 s
#else
  std::string slow = "sleep 4";
#endif
  Json fg = Json::object();
  fg["command"] = slow;
  fg["background"] = false;
  fg["timeoutMs"] = 15000;
  Json fg_out;
  FsResult fg_r;
  std::thread t([&]() { fg_r = mgr.spawn(fg, &fg_out); });
  std::this_thread::sleep_for(std::chrono::milliseconds(400));

  std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
  mgr.tick();   // must not wait behind the foreground process
  Json bg = Json::object();
  bg["command"] = "echo quick";
  bg["background"] = true;
  Json bg_out;
  FsResult bg_r = mgr.spawn(bg, &bg_out);
  int64_t ms = static_cast<int64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - t0).count());
  EXPECT_TRUE(bg_r.ok());
  // The point is "not blocked for the foreground command's whole lifetime"
  // (originally 60 s). A loaded CI box can still take a second here.
  EXPECT_TRUE(ms < 3000);
  t.join();
  EXPECT_TRUE(fg_r.ok());
  EXPECT_EQ(jsonutil::get<std::string>(fg_out, "status", ""), std::string("exited"));
}

FS_TEST(terminal_spawn_empty_command_errors) {
  WallClock clock;
  TerminalRegistry reg(&clock);
  TerminalManager mgr(&reg, &clock);
  Json args = Json::object();
  Json out;
  FsResult r = mgr.spawn(args, &out);
  EXPECT_FALSE(r.ok());
  EXPECT_TRUE(r.code == ErrCode::kInvalidArg);
}

// 交互式终端：没有"要执行的命令"，起的是 shell 本身；写一行回车它会执行并
// 把输出推出来（tick 只发新增字节）。
FS_TEST(terminal_interactive_write_and_tick) {
  WallClock clock;
  TerminalRegistry reg(&clock);
  TerminalManager mgr(&reg, &clock);
  Json args = Json::object();
  args["interactive"] = true;
  args["background"] = true;
  args["shell"] = "cmd";
  args["label"] = "交互测试";
  Json out;
  FsResult r = mgr.spawn(args, &out);
  if (!r.ok()) return;  // 非 Windows 或没有 cmd：跳过
  std::string tid = jsonutil::get<std::string>(out, "tid", "");
  EXPECT_EQ(jsonutil::get<std::string>(out, "status", ""), std::string("running"));
  EXPECT_EQ(jsonutil::get<std::string>(out, "label", ""), std::string("交互测试"));

  Json w;
  FsResult wr = mgr.write(Json{{"tid", tid}, {"text", "echo tick-marker\r\n"}}, &w);
  ASSERT_TRUE(wr.ok());
  EXPECT_TRUE(jsonutil::get_int(w, "written", 0) > 0);

  // 等命令执行：轮询 tick 直到出现标记（最多 10s）
  std::string all;
  bool found = false;
  for (int i = 0; i < 100 && !found; ++i) {
    std::vector<Json> evs = mgr.tick();
    for (size_t k = 0; k < evs.size(); ++k) {
      std::string chunk = jsonutil::get<std::string>(evs[k], "output", "");
      all += chunk;
      if (all.find("tick-marker") != std::string::npos) found = true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  EXPECT_TRUE(found);
  mgr.kill(Json{{"tid", tid}}, &out);
}

// 输出编码：中文 Windows 的 cmd 按 GBK 输出，解码后必须是合法 UTF-8 且内容
// 正确（这条曾经让 /api/events 直接 500：非法 UTF-8 进 JSON dump）。
FS_TEST(encoding_gbk_output_decodes) {
  // "版本" 的 GBK 字节
  std::string gbk = "\xB0\xE6\xB1\xBE";
  std::string pending;
  std::string utf8 = encoding::decode_output(gbk, "GBK", &pending);
  EXPECT_TRUE(utf8 == std::string("版本"));
  // 跨 read 边界：半个汉字要等下一块数据补齐，不能被切成两个替换符
  std::string half1 = "\xB0";
  std::string half2 = "\xE6\xB1\xBE";
  std::string p;
  std::string r1 = encoding::decode_output(half1, "GBK", &p);
  EXPECT_TRUE(r1.empty());
  EXPECT_EQ(p.size(), size_t(1));
  std::string r2 = encoding::decode_output(half2, "GBK", &p);
  EXPECT_TRUE(r2 == std::string("版本"));
  // 非法字节 -> 替换符，绝不产生非法 UTF-8
  std::string bad = "ok\xFF\xFE end";
  std::string clean = encoding::sanitize_utf8(bad);
  EXPECT_TRUE(clean.find("ok") == 0);
  // 已经是合法 UTF-8 的内容在"系统默认"下原样通过
  std::string utf8_in = "中文 abc";
  std::string same = encoding::decode_output(utf8_in, "", nullptr);
  EXPECT_TRUE(same == utf8_in);
}

// 写 stdin 的反向编码：ASCII 原样，中文按代码页转换（Windows 上 UTF-8 的
// 中文命令直接写管道会被 cmd 按 GBK 解析成乱码）。
FS_TEST(encoding_input_conversion) {
  std::string ascii = "echo hi\r\n";
  EXPECT_TRUE(encoding::encode_input(ascii, "") == ascii);
  std::string utf8_cn = "echo 中文";
  std::string enc = encoding::encode_input(utf8_cn, "GBK");
#if defined(_WIN32)
  // 中 = D6 D0, 文 = CE C4 in GBK
  std::string want = "echo \xD6\xD0\xCE\xC4";
  EXPECT_TRUE(enc == want);
#else
  EXPECT_TRUE(enc == utf8_cn);
#endif
}
