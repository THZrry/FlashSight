// ui_app.cpp - User layer implementation: the FlashSight UI itself.
//
// Layout follows the user's reference screenshots and feedback list:
//   * top tab strip with closable tabs and a "+" button
//   * home: centered title buttons (探索/项目/用量统计) - color+underline only
//   * 项目: cards; left = project info, right = expandable session list
//   * session: article-style chat (user = bubble, assistant = plain article,
//     system = centered dim line), foldable flow blocks, unfolded summary,
//     free-form side-panel tabs, terminal selector
//   * settings: roomy two-column page
#include "ui_app.hpp"
#include "ui_path_range.hpp"
#include "ui_tool_display.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <thread>
#include <functional>
#include <vector>

#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#endif

#include "core/settings_store.hpp"
#include "fs_highlight.hpp"
#include "fs_i18n.hpp"
#include "provider/model_naming.hpp"
#include "term/fs_vt.hpp"

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif

namespace fs {
namespace ui {

using comp::TabSpec;

namespace {

// Sentinel key for the subagent page's LIVE (still running) work block, kept in
// the same per-message map as transcript rows (size_t::max cannot collide with
// a transcript index).
const size_t kLiveWorkKey = static_cast<size_t>(-1);

// i18n: 源码写中文，) 按当前语言查表（中文时原样返回）
std::string tr(const std::string& zh) { return i18n::tr(zh); }

// Logs a backend event whose handler (state update + render) took long enough
// to be felt as a freeze. The user's report is precise: the window froze right
// after a tool call, and the system followed seconds later. If the UI thread
// blocks inside a tool event, this names the event and the duration instead of
// leaving another "it froze" with nothing to go on. Opt-in: FS_RES_LOG=1, same
// file as the periodic resource samples.
class SlowEventLog {
 public:
  explicit SlowEventLog(const std::string& name) : name_(name), t0_(mono_ms()) {}
  ~SlowEventLog() {
    int64_t dt = mono_ms() - t0_;
    if (dt < 500) return;
    // ON by default (a slow-event line is rare and tiny); FS_RES_LOG=0 opts out.
    // The old test was inverted, so the one diagnostic meant for an unattended
    // freeze was off unless someone set the env var.
    const char* env = std::getenv("FS_RES_LOG");
    if (env && std::strcmp(env, "0") == 0) return;
    const char* tmp = std::getenv("TEMP");
    std::string path =
        std::string(tmp && *tmp ? tmp : ".") + "\\flashsight_res.log";
    if (FILE* f = std::fopen(path.c_str(), "a")) {
      std::fprintf(f, "[slow] event=%s ms=%lld\n", name_.c_str(),
                   static_cast<long long>(dt));
      std::fclose(f);
    }
  }

 private:
  static int64_t mono_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
  }
  std::string name_;
  int64_t t0_;
};

// Per-pass timing split for UiApp::render(). `[slow] render` reports a total
// and nothing else, and the parts of a pass are unrelated work: rebuilding the
// shell from state, diffing that tree into the DOM (the one that issues every
// write), moving the layout forward so the writes are measurable, restoring
// scroll positions, and re-wiring handlers. When the total is slow the split
// says which of them it was; the cost when nothing is slow is a handful of
// steady_clock reads per pass.
class SlowSplit {
 public:
  template <typename Fn>
  auto mark(const char* name, Fn&& fn) -> decltype(fn()) {
    const auto t0 = std::chrono::steady_clock::now();
    if (fn_ == nullptr) fn_ = name;  // first segment of this pass
    auto out = fn();
    const auto dt = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    parts_.push_back(Part{name, static_cast<int64_t>(dt)});
    return out;
  }
  // Mark a segment that returns nothing.
  void mark_void(const char* name, std::function<void()> fn) {
    mark(name, [&fn]() { fn(); return 0; });
  }
  // Start a new pass: the split describes ONE pass, and a pass that asked for
  // itself again is a different measurement.
  void reset() { parts_.clear(); fn_ = nullptr; }
  // Print every segment plus the share of `total_ms` it took. Ordered by
  // decreasing cost: the first line is the answer.
  void report(const char* tag, const int64_t total_ms) const {
    if (parts_.empty()) return;
    std::vector<Part> sorted = parts_;
    std::sort(sorted.begin(), sorted.end(),
              [](const Part& a, const Part& b) { return a.us > b.us; });
    const char* env = std::getenv("FS_RES_LOG");
    const bool to_file = !(env && std::strcmp(env, "0") == 0);
    std::string path;
    if (to_file) {
      const char* tmp = std::getenv("TEMP");
      path = std::string(tmp && *tmp ? tmp : ".") + "\\flashsight_res.log";
    }
    FILE* f = (to_file && !path.empty()) ? std::fopen(path.c_str(), "a") : nullptr;
    for (const Part& p : sorted) {
      std::fprintf(stderr, "[slow] %s part=%s us=%lld share=%d%%\n", tag,
                   p.name, static_cast<long long>(p.us),
                   total_ms > 0 ? static_cast<int>(p.us / 10 / total_ms) : 0);
      if (f) {
        std::fprintf(f, "[slow] %s part=%s us=%lld share=%d%%\n", tag, p.name,
                     static_cast<long long>(p.us),
                     total_ms > 0 ? static_cast<int>(p.us / 10 / total_ms) : 0);
      }
    }
    if (f) std::fclose(f);
  }

 private:
  struct Part {
    const char* name;
    int64_t us;
  };
  std::vector<Part> parts_;
  const char* fn_ = nullptr;
};

#if defined(_WIN32) && !defined(__EMSCRIPTEN__)
// Process + system memory, for the resource log. The previous incident was
// diagnosed only from function timings and handle counts, which cannot show a
// 54 GB commit leak. These numbers make that visible on the next run.
std::atomic<int> g_render_stack_peak_kb(0);

void note_render_stack() {
  ULONG_PTR low = 0, high = 0;
  ::GetCurrentThreadStackLimits(&low, &high);
  if (high <= low) return;
  uintptr_t sp = reinterpret_cast<uintptr_t>(&low);
  int used_kb = high > sp ? static_cast<int>((high - sp) / 1024) : 0;
  int old = g_render_stack_peak_kb.load(std::memory_order_relaxed);
  while (used_kb > old &&
         !g_render_stack_peak_kb.compare_exchange_weak(old, used_kb)) {
  }
}

// Child-process and thread enumeration is NOT cheap and may block on a hung
// WebView2 process. A send froze the UI right after this logging was added, so
// it runs on its own thread; the UI only reads cached atomics.
std::atomic<unsigned long long> g_webview_mb(0);
std::atomic<int> g_webview_count(0);
std::atomic<int> g_thread_count(0);

void refresh_child_stats() {
  const unsigned long long mb = 1024ULL * 1024ULL;
  unsigned long long webview_mb = 0;
  int webview_count = 0;
  HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap != INVALID_HANDLE_VALUE) {
    PROCESSENTRY32 pe;
    std::memset(&pe, 0, sizeof(pe));
    pe.dwSize = sizeof(pe);
    if (::Process32First(snap, &pe)) {
      do {
        if (::_stricmp(pe.szExeFile, "msedgewebview2.exe") != 0) continue;
        HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                 pe.th32ProcessID);
        if (!h) continue;
        PROCESS_MEMORY_COUNTERS_EX c;
        std::memset(&c, 0, sizeof(c));
        if (::GetProcessMemoryInfo(h,
                                   reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&c),
                                   sizeof(c))) {
          webview_mb += static_cast<unsigned long long>(c.PrivateUsage) / mb;
          ++webview_count;
        }
        ::CloseHandle(h);
      } while (::Process32Next(snap, &pe));
    }
    ::CloseHandle(snap);
  }
  int thread_count = 0;
  HANDLE tsnap = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (tsnap != INVALID_HANDLE_VALUE) {
    THREADENTRY32 te;
    std::memset(&te, 0, sizeof(te));
    te.dwSize = sizeof(te);
    DWORD self = ::GetCurrentProcessId();
    if (::Thread32First(tsnap, &te)) {
      do {
        if (te.th32OwnerProcessID == self) ++thread_count;
      } while (::Thread32Next(tsnap, &te));
    }
    ::CloseHandle(tsnap);
  }
  g_webview_mb.store(webview_mb, std::memory_order_relaxed);
  g_webview_count.store(webview_count, std::memory_order_relaxed);
  g_thread_count.store(thread_count, std::memory_order_relaxed);
}

// Background sampler for the [res] diagnostic. Its lifetime is the PROCESS's,
// not the window's: `for (;;)` with a detached thread kept running after the
// window closed, so the process never exited and the exe stayed in Task Manager
// (and kept the build output locked - "点关闭后后台还在，构建链接时坑我" ).
// The loop now watches a flag and the thread is joined at shutdown.
std::atomic<bool> g_child_probe_quit(false);
std::thread g_child_probe_thread;

void start_child_probe() {
  static std::once_flag once;
  std::call_once(once, []() {
    g_child_probe_quit.store(false);
    g_child_probe_thread = std::thread([]() {
      while (!g_child_probe_quit.load()) {
        refresh_child_stats();
        // Sleep in slices so shutdown does not wait 10 s for the tick.
        for (int i = 0; i < 100 && !g_child_probe_quit.load(); ++i) {
          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
      }
    });
  });
}

// Called from the UI shutdown path (before FsApi and the DOM are destroyed).
void stop_child_probe() {
  g_child_probe_quit.store(true);
  if (g_child_probe_thread.joinable()) g_child_probe_thread.join();
}

std::string process_memory_stats() {
  start_child_probe();
  char buf[640];
  PROCESS_MEMORY_COUNTERS_EX pmc;
  std::memset(&pmc, 0, sizeof(pmc));
  const bool have_proc =
      ::GetProcessMemoryInfo(::GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc)) != 0;
  MEMORYSTATUSEX ms;
  std::memset(&ms, 0, sizeof(ms));
  ms.dwLength = sizeof(ms);
  const bool have_sys = ::GlobalMemoryStatusEx(&ms) != 0;
  DWORD gdi = ::GetGuiResources(::GetCurrentProcess(), GR_GDIOBJECTS);
  DWORD user = ::GetGuiResources(::GetCurrentProcess(), GR_USEROBJECTS);
  const unsigned long long mb = 1024ULL * 1024ULL;
  const unsigned long long webview_mb =
      g_webview_mb.load(std::memory_order_relaxed);
  const int webview_count = g_webview_count.load(std::memory_order_relaxed);
  const int thread_count = g_thread_count.load(std::memory_order_relaxed);
  if (have_proc && have_sys) {
    std::snprintf(
        buf, sizeof(buf),
        "mem_ws_mb=%llu mem_peak_ws_mb=%llu mem_private_mb=%llu "
        "mem_commit_mb=%llu "
        "sys_avail_mb=%llu sys_commit_mb=%llu sys_limit_mb=%llu "
        "webview_procs=%d webview_mb=%llu threads=%d "
        "gdi=%lu user=%lu stack_peak_kb=%d",
        static_cast<unsigned long long>(pmc.WorkingSetSize) / mb,
        static_cast<unsigned long long>(pmc.PeakWorkingSetSize) / mb,
        static_cast<unsigned long long>(pmc.PrivateUsage) / mb,
        static_cast<unsigned long long>(pmc.PagefileUsage) / mb,
        static_cast<unsigned long long>(ms.ullAvailPageFile) / mb,
        static_cast<unsigned long long>(ms.ullTotalPageFile - ms.ullAvailPageFile) / mb,
        static_cast<unsigned long long>(ms.ullTotalPageFile) / mb,
        webview_count, webview_mb, thread_count,
        static_cast<unsigned long>(gdi), static_cast<unsigned long>(user),
        g_render_stack_peak_kb.load(std::memory_order_relaxed));
    return std::string(buf);
  }
  if (have_proc) {
    std::snprintf(buf, sizeof(buf),
                  "mem_ws_mb=%llu mem_private_mb=%llu mem_commit_mb=%llu "
                  "gdi=%lu user=%lu stack_peak_kb=%d",
                  static_cast<unsigned long long>(pmc.WorkingSetSize) / mb,
                  static_cast<unsigned long long>(pmc.PrivateUsage) / mb,
                  static_cast<unsigned long long>(pmc.PagefileUsage) / mb,
                  static_cast<unsigned long>(gdi), static_cast<unsigned long>(user),
                  g_render_stack_peak_kb.load(std::memory_order_relaxed));
    return std::string(buf);
  }
  return std::string("mem=unavailable");
}
#else
void note_render_stack() {}
void start_child_probe() {}
void stop_child_probe() {}
std::string process_memory_stats() { return std::string(); }
#endif

// Normalise a shortcut string for comparison: trim, drop spaces around "+",
// lowercase the key name. "Ctrl+W", "ctrl+w" and "Ctrl + W" are the same binding.
std::string normalize_shortcut(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (c == ' ') continue;
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    out += c;
  }
  return out;
}

std::string itos(int v) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%d", v);
  return std::string(buf);
}

// Cut text for DISPLAY at a UTF-8 character boundary. Half a CJK character is
// invalid UTF-8, and these strings go straight to the DOM adapter (which
// re-encodes them), so a cut inside a sequence paints a replacement glyph.
// Byte length of the FIRST UTF-8 character (1..4). Taking substr(0,1) of a CJK
// string produced a lone 0xE8; one invalid byte makes the whole webview DOM
// batch fail to widen, so the page silently stayed empty.
size_t first_utf8_len(const std::string& s) {
  if (s.empty()) return 0;
  unsigned char c = static_cast<unsigned char>(s[0]);
  if (c < 0x80) return 1;
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  if ((c & 0xF8) == 0xF0) return 4;
  return 1;
}

std::string cut_display(const std::string& s, size_t max_bytes,
                        const std::string& suffix) {
  if (s.size() <= max_bytes) return s;
  size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
  return s.substr(0, cut) + suffix;
}

// Token counts are read at a glance, not compared digit by digit: 12.4K is
// more useful in a 360px panel than 12437.
std::string fmt_tokens(int64_t n) {
  char buf[32];
  if (n >= 1000000) {
    std::snprintf(buf, sizeof(buf), "%.1fM", static_cast<double>(n) / 1000000.0);
  } else if (n >= 1000) {
    std::snprintf(buf, sizeof(buf), "%.1fK", static_cast<double>(n) / 1000.0);
  } else {
    std::snprintf(buf, sizeof(buf), "%d", static_cast<int>(n));
  }
  return std::string(buf);
}

// what a terminal tab shows: the user's name when given, else the shell
std::string term_display_name(const TermItem& t) {
  if (!t.label.empty()) return t.label;
  return t.shell.empty() ? std::string("shell") : t.shell;
}

// 0xRRGGBB -> "#rrggbb" for an inline style
std::string color_css(int32_t rgb) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "#%06x", static_cast<unsigned>(rgb) & 0xFFFFFF);
  return std::string(buf);
}

// A terminal grid (terminal.grid reply) as plain text: one line per row, the
// runs concatenated. This is what the overview shows, so escape sequences are
// already resolved by the engine and never reach the screen.
std::string term_grid_text(const Json& grid) {
  if (!grid.is_object()) return std::string();
  const Json& lines = grid["lines"];
  if (!lines.is_array()) return std::string();
  std::string out;
  for (size_t y = 0; y < lines.size(); ++y) {
    std::string line;
    const Json& runs = lines[y];
    if (runs.is_array()) {
      for (size_t k = 0; k < runs.size(); ++k) {
        line += jsonutil::get<std::string>(runs[k], "t", "");
      }
    }
    while (!line.empty() && line[line.size() - 1] == ' ') line.erase(line.size() - 1);
    out += line;
    out += "\n";
  }
  while (!out.empty() && out[out.size() - 1] == '\n') out.erase(out.size() - 1);
  return out;
}

// The last `n` non-empty lines of a grid: what the overview card shows. A whole
// screen per terminal made the list unusable as soon as there were a few.
std::string term_grid_tail(const Json& grid, int n) {
  std::string all = term_grid_text(grid);
  if (all.empty()) return all;
  std::vector<std::string> lines;
  size_t i = 0;
  while (i <= all.size()) {
    size_t e = all.find('\n', i);
    if (e == std::string::npos) e = all.size();
    std::string line = all.substr(i, e - i);
    if (!line.empty()) lines.push_back(line);
    if (e == all.size()) break;
    i = e + 1;
  }
  if (static_cast<int>(lines.size()) > n) {
    lines.erase(lines.begin(), lines.end() - n);
  }
  std::string out;
  for (size_t k = 0; k < lines.size(); ++k) {
    if (!out.empty()) out += "\n";
    out += lines[k];
  }
  return out;
}

// Side-panel kinds. Terminals are NOT here: they live in the bottom terminal
// drawer now (which shows every terminal, running or not), so a second terminal
// panel in the sidebar was just a worse duplicate.
//
// `multi` says whether the kind can be opened more than once. Files and git
// genuinely can (two directories, two diffs); a usage summary or a subagent
// list cannot - a second copy would show the same thing, so those focus the
// existing tab instead of adding another.
struct SideKind {
  const char* kind;
  const char* title;
  const char* desc;
  bool multi;
};
// Only panels the user OPENS BY HAND belong in the "+" picker.
//
// A panel the app pushes open on its own (a subagent record, a file preview, an
// ops log, a tool-call list) is not something to "add": it already appears when
// it has content, and listing it made the picker a catalogue of things nobody
// would add by hand. `workflow` is retired entirely (rules/workflows.md).
const SideKind kSideKinds[] = {
    {"usage", "用量", "上下文水位与本会话成本", false},
    {"subagents", "子代理", "子代理运行状态与引导", false},
    // One subagent's full transcript. A `multi` kind: you may want several open
    // (two running agents side by side). Not listed in the "+" picker (it needs
    // an agent id) - it is opened from a card or a tool row.
    {"subagent", "子代理记录", "单个子代理的完整记录", true},
    {"files", "文件", "项目文件树（可多开）", true},
    // A preview is its OWN tab, not an inline block under the tree: reading a
    // file and browsing the tree are two things you want to see at once, and an
    // inline block pushed the tree out of view.
    {"preview", "预览", "文件内容（可多开）", true},
    {"git", "Git", "Git 状态与变更（可多开）", true},
    // 「下一轮备注」不在这里：它是自动模式的一个输入口，不是一块可开的侧栏
    // 面板。做成面板等于把“输入”藏进一个需要先点开的标签里。
};
const size_t kSideKindCount = sizeof(kSideKinds) / sizeof(kSideKinds[0]);

const SideKind* side_kind(const std::string& kind) {
  for (size_t i = 0; i < kSideKindCount; ++i) {
    if (kind == kSideKinds[i].kind) return &kSideKinds[i];
  }
  return nullptr;
}

std::string side_title(const std::string& kind) {
  const SideKind* k = side_kind(kind);
  // ) the label: the panel TITLE (top of the side tab) is user-visible text
  // exactly like the picker card's label, and it used to stay Chinese in the
  // English UI while the card it was opened from was translated.
  return k ? std::string(tr(k->title)) : kind;
}

// Template id -> Lobe Icons brand key. The backend's template ids are endpoint
// presets ("opencode-zen", "openai", "gemini", ...); the icon set uses its own
// keys, so map the few that differ and pass the rest through (the icon simply
// does not exist for a name that has no brand, which the caller handles).
std::string provider_brand_for_template(const std::string& id) {
  if (id == "opencode-zen" || id == "opencode-go") return "opencode";
  if (id == "openai") return "openai";
  if (id == "anthropic") return "anthropic";
  if (id == "gemini") return "gemini";
  if (id == "deepseek") return "deepseek";
  if (id == "moonshot") return "moonshot";
  if (id == "zhipu") return "zhipu";
  if (id == "dashscope") return "alibaba";
  if (id == "siliconflow") return "siliconcloud";
  if (id == "openrouter") return "openrouter";
  if (id == "ollama") return "ollama";
  if (id == "lmstudio") return "lmstudio";
  if (id == "vllm") return "vllm";
  if (id == "azure") return "azure";
  // The mainstream endpoints added later: each has a lobe brand mark, so the
  // template grid stays scannable instead of showing a bare first letter.
  if (id == "groq") return "groq";
  if (id == "mistral") return "mistral";
  if (id == "xai") return "xai";
  if (id == "together") return "together";
  if (id == "fireworks") return "fireworks";
  if (id == "cerebras") return "cerebras";
  if (id == "minimax") return "minimax";
  if (id == "stepfun") return "stepfun";
  if (id == "volcengine") return "bytedance";
  return std::string();  // "custom" and anything unknown: letter fallback
}

// Plan id -> Lobe brand key. The plan catalog uses its own ids ("codex",
// "glm", "volc", ...), and two of them pointed at brands that do not exist in
// the bundled icon set (zai), or had no mapping at all (volc/qwen/tencent), so
// those cards showed a bare first character instead of a logo.
std::string plan_brand(const std::string& id) {
  if (id == "claude") return "claude";
  if (id == "codex") return "openai";
  if (id == "gemini") return "gemini";
  if (id == "glm") return "zhipu";
  if (id == "volc") return "bytedance";
  if (id == "qwen") return "qwen";
  if (id == "tencent") return "hunyuan";
  return std::string();
}

// Brand mark for a SAVED provider, derived from its endpoint (then its name).
//
// The template id is gone once the provider is created, so the list could not use
// it: a provider added from the 模板 grid showed no logo at all ("新增的供应商没
// 图片"). The endpoint is stable and is what identifies the vendor everywhere else
// (the balance probe uses the same trick).
std::string provider_brand_for_endpoint(const std::string& base_url,
                                        const std::string& name) {
  std::string s = base_url;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] >= 'A' && s[i] <= 'Z') s[i] = static_cast<char>(s[i] - 'A' + 'a');
  }
  std::string n = name;
  for (size_t i = 0; i < n.size(); ++i) {
    if (n[i] >= 'A' && n[i] <= 'Z') n[i] = static_cast<char>(n[i] - 'A' + 'a');
  }
  auto has = [](const std::string& h, const char* k) {
    return h.find(k) != std::string::npos;
  };
  if (has(s, "deepseek")) return "deepseek";
  if (has(s, "moonshot") || has(s, "kimi")) return "moonshot";
  if (has(s, "openrouter")) return "openrouter";
  if (has(s, "siliconflow")) return "siliconcloud";
  if (has(s, "bigmodel") || has(s, "zhipu")) return "zhipu";
  if (has(s, "dashscope") || has(s, "aliyun")) return "alibaba";
  if (has(s, "openai.azure")) return "azure";
  if (has(s, "openai.com")) return "openai";
  if (has(s, "anthropic")) return "anthropic";
  if (has(s, "generativelanguage") || has(s, "gemini")) return "gemini";
  if (has(s, "groq.com")) return "groq";
  if (has(s, "mistral.ai")) return "mistral";
  if (has(s, "x.ai")) return "xai";
  if (has(s, "together")) return "together";
  if (has(s, "fireworks")) return "fireworks";
  if (has(s, "cerebras")) return "cerebras";
  if (has(s, "minimax")) return "minimax";
  if (has(s, "stepfun")) return "stepfun";
  if (has(s, "volces") || has(s, "volcengine")) return "bytedance";
  if (has(s, "hunyuan") || has(s, "tencent")) return "hunyuan";
  if (has(s, "qwencloud") || has(s, "dashscope")) return "qwen";
  if (has(s, ":11434")) return "ollama";
  if (has(s, ":1234")) return "lmstudio";
  if (has(s, "opencode")) return "opencode";
  // Fall back to the NAME: a gateway or a renamed provider still says what it is.
  if (has(n, "deepseek")) return "deepseek";
  if (has(n, "claude") || has(n, "anthropic")) return "anthropic";
  if (has(n, "gpt") || has(n, "openai")) return "openai";
  if (has(n, "gemini")) return "gemini";
  if (has(n, "qwen") || has(n, "通义")) return "qwen";
  return std::string();
}

// last path segment (both separators; the backend may be on another OS)
std::string folder_basename(const std::string& path) {
  size_t end = path.size();
  while (end > 0 && (path[end - 1] == '\\' || path[end - 1] == '/')) --end;
  size_t cut = end;
  while (cut > 0 && path[cut - 1] != '\\' && path[cut - 1] != '/') --cut;
  return path.substr(cut, end - cut);
}

// Read a string setting from the cached section values (default when absent).
// The dump wraps values as {value, source}; a bare value is accepted too.
std::string sv_str_inner(const Json& vals, const std::string& key,
                         const std::string& def) {
  if (!vals.is_object() || !vals.contains(key)) return def;
  const Json& v = vals[key];
  if (v.is_string()) return v.get<std::string>();
  if (v.is_object() && v.contains("value") && v["value"].is_string()) {
    return v["value"].get<std::string>();
  }
  return def;
}
std::string sv_str(const Json& vals, const std::string& key,
                   const std::string& def) {
  return sv_str_inner(vals, key, def);
}

// append a class to an already-built VNode (used for mount animations on
// subtrees returned by the page builders)
void add_class(const VNodePtr& v, const std::string& cls) {
  if (!v || cls.empty()) return;
  for (size_t i = 0; i < v->attrs.size(); ++i) {
    if (v->attrs[i].key == "class") {
      if (!v->attrs[i].value.empty()) v->attrs[i].value += " ";
      v->attrs[i].value += cls;
      return;
    }
  }
  VAttr a;
  a.key = "class";
  a.value = cls;
  v->attrs.push_back(a);
}

// Apply an animation INTENT to an already-built subtree (see the anim registry
// in ui_vdom.hpp). Used by the page builders, which return a finished tree.
void add_anim(const VNodePtr& v, const char* intent) {
  if (!v) return;
  v->anim = intent;
  add_class(v, anim::css_class(intent));
}

// wall clock in ms (toast deadlines). On wasm, std::chrono::steady_clock can
// be non-monotonic/constant depending on the libc++ ABI, so use
// emscripten_get_now() (performance.now()) there; std::chrono on native.
int64_t now_ms() {
#if defined(__EMSCRIPTEN__)
  return static_cast<int64_t>(emscripten_get_now());
#else
  return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count());
#endif
}

const int64_t kToastMs = 3200;  // how long a toast stays on screen

// EPOCH milliseconds (not the monotonic `now_ms()` above). Anything compared with
// a timestamp that came from the BACKEND - a session's updatedAt, a turn's ts -
// must use this: steady_clock starts at boot, so comparing it with epoch values
// silently never matches (the "the blue dot never clears" bug).
int64_t wall_ms() {
  return static_cast<int64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

std::string lower_ascii(const std::string& s) {
  std::string o = s;
  for (size_t i = 0; i < o.size(); ++i) {
    o[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(o[i])));
  }
  return o;
}

// Does `pat` contain regex syntax? If it does the user means a pattern; if not,
// a plain/fuzzy substring match is what they want ("bld" should still find
// "build-log").
bool looks_like_regex(const std::string& pat) {
  return pat.find_first_of(".^$*+?()[]{}|\\") != std::string::npos;
}

// Fuzzy subsequence match: every character of the pattern appears in order.
bool fuzzy_match(const std::string& hay_lower, const std::string& pat_lower) {
  if (pat_lower.empty()) return true;
  size_t p = 0;
  for (size_t i = 0; i < hay_lower.size() && p < pat_lower.size(); ++i) {
    if (hay_lower[i] == pat_lower[p]) ++p;
  }
  return p == pat_lower.size();
}

// Match `pat` against one haystack.
//   * looks like a regex -> case-insensitive regex search
//   * a regex that does not compile (the user is mid-typing "foo[") -> the
//     metacharacters are dropped and the rest is fuzzy-matched. Blanking the
//     list on a half-typed pattern is the most annoying possible behavior, and
//     "foo[" clearly means "foo".
//   * anything else -> fuzzy subsequence, so "bld" finds "build-log"
bool term_match_one(const std::string& hay, const std::string& pat) {
  if (pat.empty()) return true;
  std::string hp = lower_ascii(hay);
  std::string pp = lower_ascii(pat);
  if (looks_like_regex(pat)) {
    try {
      std::regex re(pat, std::regex::icase);
      return std::regex_search(hay, re);
    } catch (...) {
      std::string stripped;
      for (size_t i = 0; i < pp.size(); ++i) {
        if (std::string(".^$*+?()[]{}|\\").find(pp[i]) == std::string::npos) {
          stripped.push_back(pp[i]);
        }
      }
      if (stripped.empty()) return true;  // only metacharacters so far
      return fuzzy_match(hp, stripped);
    }
  }
  return fuzzy_match(hp, pp);
}

// a session that has never been opened starts from these defaults
SessionView default_session_view() {
  SessionView v;
  v.side_tabs.push_back(SideTab{"usage", "用量", "usage"});
  v.side_tabs.push_back(SideTab{"subagents", "子代理", "subagents"});
  // No terminal panel: terminals live in the bottom drawer now, so a sidebar
  // copy would be a worse duplicate of the same thing.
  v.side_seq = 2;
  // The FIRST panel is the one on screen. Leaving active_side empty showed the
  // usage body (the kind falls back to "usage") with NO tab highlighted - it
  // looked like "nothing is open but stats are showing".
  v.active_side = v.side_tabs[0].id;
  return v;
}

// split a textarea's lines into a JSON string array (blanks/whitespace dropped)
Json split_lines(const std::string& text) {
  Json arr = Json::array();
  size_t i = 0;
  while (i <= text.size()) {
    size_t e = text.find('\n', i);
    if (e == std::string::npos) e = text.size();
    std::string line = text.substr(i, e - i);
    size_t a = 0, b = line.size();
    while (a < b && (line[a] == ' ' || line[a] == '\t' || line[a] == '\r')) ++a;
    while (b > a && (line[b - 1] == ' ' || line[b - 1] == '\t' || line[b - 1] == '\r')) --b;
    if (b > a) arr.push_back(line.substr(a, b - a));
    if (e == text.size()) break;
    i = e + 1;
  }
  return arr;
}

// 思考档位标签：协议值 → 界面中文。这些是**预置翻译**，未知档位原样显示，
// 所以模型可以有自己的档位名而不被这里限制住。已知档位走 tr()：中文是键，
// 英文界面靠 kEnTable 查表，否则英文 UI 里这里会一直蹦中文。
std::string thinking_label(const std::string& v) {
  if (v == "off" || v == "disable" || v == "disabled") return tr("关");
  if (v == "on" || v == "enable" || v == "enabled") return tr("开");
  if (v == "minimal") return tr("最低");
  if (v == "low") return tr("低");
  if (v == "medium") return tr("中");
  if (v == "high") return tr("高");
  if (v == "xhigh" || v == "extra-high" || v == "extra_high") return tr("超高");
  if (v == "max") return tr("最大");
  if (v == "auto") return tr("自动");
  return v;
}

// FontAwesome icon for a thinking level: ONE distinct glyph per level.
//
// Every name must exist in the subset (web/icons/fa-subset.css). The first
// version returned `brain` for every level except "off", so 低/中/高 all looked
// identical - "图标也只有关闭和其他". Each level now gets its own image, and an
// unknown level name gets a generic bulb: we know it IS a level, just not one we
// have a picture for ("未知的选项就用个通用的灯泡或大脑吧").
const char* thinking_icon(const std::string& v) {
  if (v == "off" || v == "disable" || v == "disabled" || v == "none") {
    return "power-off";
  }
  if (v == "minimal") return "feather";
  if (v == "low") return "gauge";
  if (v == "medium") return "brain";
  if (v == "high") return "fire";
  if (v == "xhigh" || v == "extra-high" || v == "extra_high") {
    return "gauge-high";
  }
  if (v == "max") return "infinity";
  if (v == "auto") return "wand-magic-sparkles";
  if (v == "on" || v == "enable" || v == "enabled") return "brain";
  return "lightbulb";  // unknown level: generic, never blank
}

// 相对时间（"3 分钟前"）。列表里给一个大致时间就够了，绝对时间戳反而要花力气
// 去读；只算到"天"，再久就显示日期。
//
// 注意基准：会话时间来自后端 full.json 的 mtime（真实墙上时间），而这里的
// now_ms() 是**单调时钟**（steady_clock / performance.now()），两者原点不同。
// 所以这里用系统墙上时间做差，不能拿 now_ms() 去减 mtime，否则会算出天量偏差。
// 时长（"1 分 12 秒"）：结束时间减去开始时间；还没结束时用 now。
std::string session_duration(int64_t from_ms, int64_t to_ms) {
  if (from_ms <= 0) return std::string();
  int64_t end = to_ms > 0 ? to_ms : static_cast<int64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
  int64_t d = end - from_ms;
  if (d < 0) d = 0;
  int64_t sec = d / 1000;
  if (sec < 60) return itos(static_cast<int>(sec)) + tr(" 秒");
  int64_t min = sec / 60;
  if (min < 60) {
    int64_t rem = sec % 60;
    return itos(static_cast<int>(min)) + tr(" 分 ") + itos(static_cast<int>(rem)) + tr(" 秒");
  }
  return itos(static_cast<int>(min / 60)) + tr(" 小时 ") +
         itos(static_cast<int>(min % 60)) + tr(" 分");
}

std::string rel_time(int64_t ms) {
  if (ms <= 0) return std::string();
  int64_t now_wall = static_cast<int64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
  int64_t d = now_wall - ms;
  if (d < 0) d = 0;
  int64_t sec = d / 1000;
  if (sec < 60) return tr("刚刚");
  int64_t min = sec / 60;
  if (min < 60) return itos(static_cast<int>(min)) + tr(" 分钟前");
  int64_t hr = min / 60;
  if (hr < 24) return itos(static_cast<int>(hr)) + tr(" 小时前");
  int64_t day = hr / 24;
  if (day < 30) return itos(static_cast<int>(day)) + tr(" 天前");
  // older than a month: an absolute date is more useful than "87 天前"
  time_t t = static_cast<time_t>(ms / 1000);
  struct tm* g = localtime(&t);
  if (!g) return std::string();
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", g->tm_year + 1900,
                g->tm_mon + 1, g->tm_mday);
  return std::string(buf);
}

// Temporary diagnostics for the settings click bug (FS_UI_EVENT_DEBUG=1).
void fsdbg(const char* fmt, ...) {
  if (!std::getenv("FS_UI_EVENT_DEBUG")) return;
  FILE* f = std::fopen("C:\\aaa\\FlashSight\\temp\\fs_event.log", "a");
  if (!f) return;
  va_list ap;
  va_start(ap, fmt);
  std::vfprintf(f, fmt, ap);
  va_end(ap);
  std::fprintf(f, "\n");
  std::fclose(f);
}

// Is this tool row the CALL that started a subagent? Only those rows can own
// nested children in the work log, so only those are candidates when a child
// looks for the row to hang under.
bool is_delegation_tool(const std::string& name) {
  return name == "complete_step" || name == "research_step" ||
         name == "emit_steps" || name == "subagent_spawn" ||
         name == "subagent_follow_up";
}

}  // namespace
std::vector<AppState::TodoItem> parse_todo_items(const Json& items);

// ===========================================================================
// AppState
// ===========================================================================
AppState AppState::make() {
  AppState s;
  s.tab_ids.push_back("home");
  // 设置不是标签页（见 modal_page 的说明）：它点开就显示、关掉就销毁。
  // side panel starts with the panels that have real data today; others are
  // added on demand via the "+" button. Terminals are not here - they live in
  // the bottom drawer.
  s.side_tabs.push_back(SideTab{"usage", "用量", "usage"});
  s.side_tabs.push_back(SideTab{"subagents", "子代理", "subagents"});
  s.side_seq = 2;
  s.active_side = s.side_tabs[0].id;
  // project/session/terminal/subagent lists are loaded from the backend
  return s;
}

// ===========================================================================
// UiApp
// ===========================================================================
UiApp::UiApp(IDom& dom, AppState state, IUiBackend* backend)
    : dom_(dom), st_(std::move(state)), backend_(backend) {}

UiApp::~UiApp() {
  // drop all handlers this app registered (ids are monotonic; a new app starts
  // fresh above the old high-water mark)
  if (unsubscribe_events_) unsubscribe_events_();
  // The [res] sampler is a PROCESS-lifetime thread; without this join the
  // process outlived its window (see start_child_probe).
  stop_child_probe();
  comp::markdown_cache_clear();
  bus().retain(std::vector<int>());
}

void UiApp::mount() {
  if (mounted_) {
    // A page reload can replace #fs-root while this UiApp survives. Rebuild the
    // tree into the new document WITHOUT subscribing again: the doubled mount
    // was exactly what delivered every stream.delta twice. Ordinary session
    // re-entry does not call mount at all (it goes through switch_tab /
    // load_session / render), so this path only runs for a real re-mount.
    tree_.reset();
    msg_nodes_.clear();
    root_ = dom_.root();
    dom_.clear(root_);
    render();
    return;
  }
  root_ = dom_.root();
  // Push the appearance defaults immediately: the CSS keeps a media query for
  // "never told", but once the app is up the mode must be explicit (the user can
  // pin light/dark regardless of the OS).
  apply_appearance();
  if (backend_) {
    unsubscribe_events_ = backend_->subscribe(
        [this](const std::string& e, const Json& p) { on_backend_event(e, p); });
    load_projects();
    // Appearance and the tab layout live in settings, so they must be loaded at
    // STARTUP: waiting until the settings page is opened meant a saved
    // ui.tabs=left (or palette/font) was ignored on every fresh launch.
    load_settings_section("");
  }
  render();
  mounted_ = true;
}

// ---------------------------------------------------------------------------
// Backend plumbing
// ---------------------------------------------------------------------------
void UiApp::call_async(const std::string& method, const Json& args,
                       std::function<void(const BackendResult&)> done,
                       bool quiet) {
  if (!backend_) {
    if (done) {
      BackendResult r;
      r.ok = false;
      r.code = "no-backend";
      r.message = "no backend bound";
      done(r);
    }
    return;
  }
  backend_->call_async(method, args, [this, done, quiet](const BackendResult& r) {
    if (!r.ok && !r.message.empty() && !quiet) {
      // surface backend failures instead of failing silently
      st_.toast = r.code.empty() ? r.message : (r.code + ": " + r.message);
      st_.toast_deadline_ms = now_ms() + kToastMs;
    }
    if (done) done(r);
    render();
  });
}

void UiApp::pump() {
  if (backend_) backend_->poll();
  // Native frameless windows: a WM-driven maximize (Windows caption double-click
  // or a compositor action) never tells the app. One cheap platform query per tick, and
  // a render only when the state really changed, keeps the maximize/restore
  // glyph honest.
  {
    const WindowCaps wc = dom_.window_caps();
    if (wc.frameless && wc.is_maximized != last_window_maximized_) {
      last_window_maximized_ = wc.is_maximized;
      render();
    }
  }
  // Flush a delta that the paint floor held back. Deltas normally paint from the
  // SSE frame itself (see apply_session_event) - this is only the tail of a
  // burst, and it is the last paint of a streaming turn.
  if (stream_dirty_) {
    stream_dirty_ = false;
    render();
    follow_history_if_pinned();
  }
  // A subagent's live preview is painted here, not per delta (see
  // apply_session_event): hundreds of deltas per second would each trigger a
  // full re-render and freeze the app.
  if (subagent_stream_dirty_) {
    subagent_stream_dirty_ = false;
    render();
  }
  // Drive the backend's non-blocking terminal poller. On desktop FsApi runs it
  // on a thread already, so only the browser needs this tick; any output still
  // arrives as a terminal.output event.
  if (backend_ && !backend_->polls_server_side()) {
    backend_->call_async("terminal.tick", Json::object(), nullptr);
  }
  // toasts carry a deadline: clear them here so they cannot linger forever
  // (pump runs on the browser's 250ms timer; the native build calls it too)
  if (!st_.toast.empty() && now_ms() >= st_.toast_deadline_ms) {
    st_.toast.clear();
    render();
  }
  // drop subtrees whose exit animation is over (they are outside the tree, so
  // only this timer can clean them up)
  sweep_exits(dom_, now_ms());
  // Countdowns in the wake bar are only correct if they are refreshed. The
  // interval is deliberately coarse: this is a "5 分钟后" label, not a clock.
  if (!st_.pending_wakes.empty()) {
    int64_t now = now_ms();
    if (now - last_wake_refresh_ms_ > 5000) {
      last_wake_refresh_ms_ = now;
      refresh_pending_wakes();
    }
  }
  // Live turn timer. A streaming message shows "how long has this been running",
  // which only moves if something repaints it. Once a second is enough for a
  // counter and cheap: it rebuilds the ONE streaming message, not the transcript.
  {
    int64_t now = now_ms();
    if (now - last_stream_tick_ms_ >= 1000) {
      for (size_t i = 0; i < st_.messages.size(); ++i) {
        if (st_.messages[i].streaming) {
          last_stream_tick_ms_ = now;
          st_.messages[i].now_ms = now;
          st_.messages[i].rev = next_msg_rev_++;
          render();
          break;
        }
      }
    }
  }
  // The project/nav session rows carry their own status (running / terminal /
  // auto round) and come from `session.list`. Nothing in the app refreshed that
  // list on the events that CHANGE it, so a project's dot stayed idle while its
  // agent worked or a terminal printed ("项目那里的小圆点没有反应"). Coalesced:
  // a fast turn emits dozens of events and each refresh is one request per
  // project.
  if (sessions_dirty_) {
    int64_t now = now_ms();
    if (now - sessions_refresh_ms_ >= 800) {
      sessions_dirty_ = false;
      sessions_refresh_ms_ = now;
      refresh_session_rows();
    }
  }
  // ---- status watchdog: "running" must never get stuck ----
  // The backend is the authority. If the snapshot (or this view) says something
  // is still running, re-read the rows every 2 s; when the turn has really ended
  // (a provider error, a parked loop, a missed event) the dot clears on its own.
  // Polling ONLY while something looks busy keeps the cost at zero when idle.
  {
    // stop_pending counts as "busy": the user pressed 中止, the UI already
    // marked the turn finished, and the ONLY thing that clears 正在停止… is a
    // loopState reply saying !running. Without it in this condition nothing ever
    // polled again, so the bar hung on screen forever ("按了停止还在跑").
    bool looks_running = st_.turn_running || st_.auto_round > 0 || st_.stop_pending;
    if (!looks_running) {
      for (size_t i = 0; i < st_.projects.size() && !looks_running; ++i) {
        for (size_t k = 0; k < st_.projects[i].sessions.size(); ++k) {
          if (st_.projects[i].sessions[k].running) {
            looks_running = true;
            break;
          }
        }
      }
    }
    int64_t now = now_ms();
    if (looks_running && now - status_poll_ms_ >= 2000) {
      status_poll_ms_ = now;
      refresh_session_rows();
      if (!st_.active_tab.empty() && st_.active_tab != "home") {
        refresh_loop_state(st_.active_tab);
      }
    }
  }
  // Checklist: updates arrive as `todo.updated` broadcasts; opening the session
  // or its panel forces a read (see the 清单 button). No polling loop here.
  // The 操作记录 panel must follow the log while it is on screen. Coarse (2 s):
  // it is a log, and each refresh is a session.info round trip.
  {
    std::string kind;
    for (size_t i = 0; i < st_.side_tabs.size(); ++i) {
      if (st_.side_tabs[i].id == st_.active_side) kind = st_.side_tabs[i].kind;
    }
    if (kind == "ops" && !st_.side_collapsed) {
      int64_t now = now_ms();
      if (now - last_ops_refresh_ms_ >= 2000) {
        last_ops_refresh_ms_ = now;
        refresh_session_ops();
      }
    }
  }
  // A proposed / advancing workflow: refresh the panel (and the runs the panel
  // reads) shortly after the event, so a plan appears without reopening it.
  if (workflows_dirty_) {
    int64_t now = now_ms();
    if (now - workflows_refresh_ms_ >= 1200) {
      workflows_dirty_ = false;
      workflows_refresh_ms_ = now;
      if (!st_.active_tab.empty() && st_.active_tab != "home") {
        load_workflows(st_.active_tab);
      }
    }
  }
}

// The number in front of a terminal (#3) IS its tid - the same id the model sees.
//
// Two wrong answers preceded this one:
//   * the index into the CURRENT display order, so pressing 排序 renumbered every
//     terminal while its content stayed put;
//   * a "creation rank" 1..N over the visible list, which is stable across a sort
//     but is still NOT the id the model reads back. A tool result says
//     "（终端 #5）" and the drawer showed #2 for that same terminal.
//
// The user's rule is that the number is bound to the terminal's content and to
// what the model reports. Only the raw tid satisfies both: it never changes, and
// it is exactly what `terminal_exec` / `terminal_poll` / `terminal_kill` take.
std::string UiApp::term_display_no(const std::string& tid) const {
  return tid.empty() ? std::string("?") : tid;
}

// Terminal refresh, driven by its own (faster) timer: a terminal must keep up
// with typing, so it cannot wait for the 250ms event pump. Only one grid fetch
// is in flight at a time.
//
// The overview needs every terminal's screen (each card shows its last few
// lines), so there it walks the list round-robin - one terminal per tick keeps
// the request rate bounded no matter how many terminals are open.
void UiApp::tick_terminal() {
  if (!st_.terminal_open) return;
  if (term_grid_inflight_) return;
  if (st_.term_tab != "all") {
    for (size_t i = 0; i < st_.terminals.size(); ++i) {
      if (st_.terminals[i].tid == st_.term_tab) {
        if (st_.terminals[i].status == "running") {
          load_terminal_grid(st_.term_tab);
        } else if (term_replay_done_.find(st_.term_tab) == term_replay_done_.end()) {
          // A RESTORED terminal (a record from a previous run) has a fixed
          // replay: fetch it ONCE. Without this the screen said "暂无输出" until
          // you clicked the tab - the record existed but nothing ever asked for
          // its content ("列表确实没有终端内容，点进去才有").
          term_replay_done_.insert(st_.term_tab);
          load_terminal_grid(st_.term_tab);
        }
        return;
      }
    }
    return;
  }
  // overview: round-robin over the running terminals
  if (st_.terminals.empty()) return;
  size_t n = st_.terminals.size();
  bool any_running = false;
  for (size_t k = 0; k < n; ++k) {
    size_t i = (term_grid_rr_ + k) % n;
    if (st_.terminals[i].status != "running") continue;
    any_running = true;
    term_grid_rr_ = (i + 1) % n;
    load_terminal_grid(st_.terminals[i].tid);
    return;
  }
  // Nothing is running: give the restored ones their one replay fetch each, so
  // the overview cards are not all "暂无输出".
  if (any_running) return;
  for (size_t k = 0; k < n; ++k) {
    const std::string& tid = st_.terminals[k].tid;
    if (term_replay_done_.find(tid) != term_replay_done_.end()) continue;
    term_replay_done_.insert(tid);
    load_terminal_grid(tid);
    return;
  }
}

std::string UiApp::active_sid() const {
  if (st_.active_tab == "home") return "";
  return st_.active_tab;
}

void UiApp::load_projects() {
  call_async("project.list", Json::object(), [this](const BackendResult& r) {
    if (!r.ok || !r.data.is_array()) return;
    std::vector<ProjectCard> cards;
    for (size_t i = 0; i < r.data.size(); ++i) {
      const Json& p = r.data[i];
      ProjectCard c;
      c.pid = jsonutil::get<std::string>(p, "pid", "");
      c.name = jsonutil::get<std::string>(p, "name", "");
      c.path = jsonutil::get<std::string>(p, "path", "");
      c.session_count = static_cast<int>(jsonutil::get_int(p, "sessionCount", 0));
      if (c.pid.empty() && c.path.empty()) continue;
      if (c.name.empty()) c.name = folder_basename(c.path);
      if (c.name.empty()) c.name = c.pid;
      cards.push_back(c);
    }
    st_.projects.swap(cards);
    render();
    // The session list is part of the card in the wide layout (it is shown
    // without any interaction), so fetch it for every card up front rather than
    // waiting for a click that the wide layout never needs.
    for (size_t i = 0; i < st_.projects.size(); ++i) load_sessions(i);
  });
}
void UiApp::run_search(const std::string& query) {
  if (query.empty()) {
    update([&](AppState& s) {
      s.search_hits.clear();
      s.search_loaded = true;
      s.search_error.clear();
    });
    return;
  }
  // The empty results go in immediately: the backend may read shards, and leaving
  // the PREVIOUS results on screen while the new query runs made it look like the
  // search had ignored the input.
  update([&](AppState& s) {
    s.search_hits.clear();
    s.search_loaded = false;
    s.search_error.clear();
  });
  call_async("search.query",
             Json{{"q", query}, {"perSession", 3}, {"max", 60}},
             [this, query](const BackendResult& r) {
    // A stale answer must not overwrite a newer query's results: the input is
    // free text and every keystroke can fire one.
    if (st_.search_query != query) return;
    if (!r.ok) {
      update([&](AppState& s) {
        s.search_loaded = true;
        s.search_error = r.message.empty() ? std::string("search failed")
                                           : r.message;
      });
      return;
    }
    std::vector<AppState::SearchHit> hits;
    if (r.data.is_array()) {
      for (size_t i = 0; i < r.data.size(); ++i) {
        const Json& h = r.data[i];
        AppState::SearchHit e;
        e.sid = jsonutil::get<std::string>(h, "sid", "");
        e.title = jsonutil::get<std::string>(h, "title", "");
        e.pid = jsonutil::get<std::string>(h, "pid", "");
        e.project_name = jsonutil::get<std::string>(h, "projectName", "");
        e.project_path = jsonutil::get<std::string>(h, "projectPath", "");
        e.match_kind = jsonutil::get<std::string>(h, "matchKind", "session");
        e.excerpt = jsonutil::get<std::string>(h, "excerpt", "");
        e.turn_index = jsonutil::get_int(h, "turnIndex", -1);
        e.updated_ms = jsonutil::get_int(h, "updatedAt", 0);
        if (e.sid.empty()) continue;
        hits.push_back(e);
      }
    }
    update([&](AppState& s) {
      s.search_hits.swap(hits);
      s.search_loaded = true;
    });
  });
}

void UiApp::load_terminals(const std::string& sid, int64_t before,
                           bool append) {
  if (sid.empty()) return;
  // 500, not 200: a long-running session legitimately accumulates hundreds of
  // model `terminal_exec` records, and the overview is the only place to find
  // one. 200 made the list look truncated no matter how it was paged.
  const int kLimit = 500;
  const bool oldest_first = !st_.term_newest_first;
  if (append) st_.term_loading_more = true;
  call_async("terminal.list",
             Json{{"sid", sid}, {"before", before}, {"limit", kLimit},
                  {"oldestFirst", oldest_first}},
             [this, append](const BackendResult& r) {
    st_.term_loading_more = false;
    if (!r.ok || !r.data.is_array()) return;
    std::vector<TermItem> terms;
    for (size_t i = 0; i < r.data.size(); ++i) {
      const Json& t = r.data[i];
      TermItem it;
      it.tid = jsonutil::get<std::string>(t, "tid", "");
      it.shell = jsonutil::get<std::string>(t, "shell", "");
      it.label = jsonutil::get<std::string>(t, "label", "");
      it.status = jsonutil::get<std::string>(t, "status", "running");
      it.kind = jsonutil::get<std::string>(t, "kind", "user");
      it.timed_out = jsonutil::get<bool>(t, "timedOut", false);
      it.started_at = jsonutil::get_int(t, "startedAt", 0);
      // A closed terminal is still LISTED (it keeps running; closing only
      // removed its tab), so it is not filtered out here - the tab strip skips
      // it and the overview shows it as an inactive row.
      if (!it.tid.empty()) terms.push_back(it);
    }
    st_.term_has_more = (static_cast<int>(r.data.size()) >= kLimit);
    if (append) {
      for (size_t i = 0; i < terms.size(); ++i) {
        bool known = false;
        for (size_t k = 0; k < st_.terminals.size(); ++k) {
          if (st_.terminals[k].tid == terms[i].tid) { known = true; break; }
        }
        if (!known) st_.terminals.push_back(terms[i]);
      }
    } else {
      st_.terminals.swap(terms);
    }
    // A model `terminal_exec` is a command result, not a terminal the user
    // opened. Do not push every one of them into the tab strip; they remain in
    // 所有终端 and can be opened deliberately. Only NEW tids are hidden, so a
    // tab the user already opened stays open. Do this BEFORE term_order is
    // rebuilt (the rebuild appends every terminal).
    for (size_t k = 0; k < st_.terminals.size(); ++k) {
      const TermItem& t = st_.terminals[k];
      if (t.kind == "user") {
        // A user terminal is a tab by definition. Clear a mark added
        // speculatively when its output arrived before this list did.
        for (size_t i = 0; i < st_.term_hidden.size();) {
          if (st_.term_hidden[i] == t.tid) {
            st_.term_hidden.erase(st_.term_hidden.begin() + static_cast<long>(i));
          } else {
            ++i;
          }
        }
        continue;
      }
      // Every model terminal - foreground command results AND long-running
      // background jobs - is a record in 所有终端, not a tab the user opened.
      // Auto-opening all of them is what put four stale test terminals on the
      // right of a WhaleUI session every time it was opened.
      if (t.kind != "model-fg" && t.kind != "model-bg") continue;
      bool known = false;
      for (size_t i = 0; i < st_.term_order.size(); ++i) {
        if (st_.term_order[i] == t.tid) { known = true; break; }
      }
      if (known) continue;
      bool hidden = false;
      for (size_t i = 0; i < st_.term_hidden.size(); ++i) {
        if (st_.term_hidden[i] == t.tid) { hidden = true; break; }
      }
      if (!hidden) st_.term_hidden.push_back(t.tid);
    }
    // The backend sorts by tid; the strip shows them in the user's own order
    // (see term_order). tids not seen before are appended, and tids that are
    // gone are dropped, so the order stays in sync without re-sorting what the
    // user arranged.
    {
      std::vector<std::string> order;
      for (size_t i = 0; i < st_.term_order.size(); ++i) {
        for (size_t k = 0; k < st_.terminals.size(); ++k) {
          if (st_.terminals[k].tid == st_.term_order[i]) {
            order.push_back(st_.term_order[i]);
            break;
          }
        }
      }
      for (size_t k = 0; k < st_.terminals.size(); ++k) {
        bool known = false;
        for (size_t i = 0; i < order.size(); ++i) {
          if (order[i] == st_.terminals[k].tid) { known = true; break; }
        }
        if (!known) order.push_back(st_.terminals[k].tid);
      }
      st_.term_order.swap(order);
    }
    if (!st_.terminals.empty() && st_.active_term.empty()) {
      st_.active_term = st_.terminals[0].tid;
    }
    // The selected tab may have been a model terminal that is now hidden; fall
    // back to the overview instead of showing a pane whose tab does not exist.
    if (!st_.term_tab.empty() && st_.term_tab != "all") {
      for (size_t i = 0; i < st_.term_hidden.size(); ++i) {
        if (st_.term_hidden[i] == st_.term_tab) {
          st_.term_tab = "all";
          break;
        }
      }
    }
    render();
    // The terminal drawer can be opened on a terminal that has never been
    // clicked this session (a restored record, or one the model started): its
    // screen was empty until you re-selected it. Pull the grid for the tab that
    // would be shown.
    if (st_.terminal_open && !st_.term_tab.empty() && st_.term_tab != "all" &&
        st_.term_grids.find(st_.term_tab) == st_.term_grids.end()) {
      load_terminal_grid(st_.term_tab);
    }
  });
}

// Terminals in display order: the strip and the overview both use this so they
// can never disagree about what exists or in what order.
std::vector<const TermItem*> UiApp::ordered_terminals() const {
  std::vector<const TermItem*> out;
  for (size_t i = 0; i < st_.term_order.size(); ++i) {
    for (size_t k = 0; k < st_.terminals.size(); ++k) {
      if (st_.terminals[k].tid == st_.term_order[i]) {
        out.push_back(&st_.terminals[k]);
        break;
      }
    }
  }
  // a terminal that arrived without going through load_terminals (an event for a
  // terminal the model just started) still has to show up
  for (size_t k = 0; k < st_.terminals.size(); ++k) {
    bool known = false;
    for (size_t i = 0; i < out.size(); ++i) {
      if (out[i]->tid == st_.terminals[k].tid) { known = true; break; }
    }
    if (!known) out.push_back(&st_.terminals[k]);
  }
  return out;
}

void UiApp::save_session_view(const std::string& sid) {
  if (sid.empty()) return;
  SessionView& v = views_.get_or_create(sid);
  // The transcript is NOT copied into the view when a backend exists.
  //
  // It used to be, and then switch_tab's prune_inactive_views released it again
  // moments later (an idle view keeps only light UI state) - so every tab switch
  // copied a whole transcript and immediately threw it away. That copy was also
  // the source of the "切页面再回来：先照原样显示，然后全部消失，再重新显示"
  // flicker: the stash was restored and painted, then the view was emptied and
  // the fetch repainted. Without the copy the switch paints the new session's
  // content exactly once, when its turns arrive. The no-backend path (UI tests,
  // demo shell) still needs it: there the view IS the only store.
  if (!backend_) {
    v.messages = st_.messages;
  } else {
    // ...but the messages the DISK does not know about yet must survive a switch:
    // a send appends its question (and the "waiting for the model" bubble)
    // optimistically, and the backend persists them only when the turn ends.
    // Dropping them here is what made a just-sent message vanish on a tab switch
    // until the disk caught up. Only the un-persisted ones are kept (normally one
    // or two), so this is not the full-transcript copy the comment above rules
    // out.
    std::vector<comp::ChatMsg> pending;
    for (size_t i = 0; i < st_.messages.size(); ++i) {
      if (st_.messages[i].turn_id.empty()) pending.push_back(st_.messages[i]);
    }
    v.pending_messages.swap(pending);
  }
  v.plan_path = st_.plan_path;
  v.steering_items = st_.steering_items;
  v.session_loaded = st_.session_loaded;
  v.hist_scroll = st_.hist_scroll;
  v.hist_follow = st_.hist_follow;
  // Anchor to a MESSAGE, not only to pixels: when the view is rebuilt (a
  // reopened session, a page of older turns arriving) the content above can
  // change height, and a pixel offset then lands anywhere. The adapter can tell
  // which message is at the top; stores that message's stable uid so the
  // restore can scroll IT into view. -1 (unsupported adapter) keeps the pixel
  // path as the fallback.
  v.hist_anchor_uid = 0;
  if (!st_.hist_follow) {
    VNodePtr hist = find_by_key(tree_, "chat-history");
    if (hist && hist->dom.valid()) {
      int idx = dom_.scroll_anchor(hist->dom);
      if (idx >= 0 && static_cast<size_t>(idx) < st_.messages.size()) {
        v.hist_anchor_uid = st_.messages[static_cast<size_t>(idx)].uid;
      }
    }
  }
  v.history_total = st_.history_total;
  v.history_start = st_.history_start;
  v.history_has_more = st_.history_has_more;
  v.history_loading_older = false;  // an in-flight page belongs to the old view
  v.session_input = st_.session_input;
  v.edit_turn_id = st_.edit_turn_id;
  v.model = st_.model;
  v.model_provider = st_.model_provider;
  v.model_index = st_.model_index;
  v.model_available = st_.model_available;
  v.model_thinking_levels = st_.model_thinking_levels;
  v.model_thinking_default = st_.model_thinking_default;
  v.model_provider_label = st_.model_provider_label;
  v.permission = st_.permission;
  v.perm_index = st_.perm_index;
  v.auto_mode = st_.auto_mode;
  v.thinking = st_.thinking;
  v.attachments = st_.attachments;
  v.suspended = st_.suspended;
  v.turn_running = st_.turn_running;
  v.stop_pending = st_.stop_pending;
  v.auto_round = st_.auto_round;
  v.interrupted = st_.interrupted;
  v.interrupt_reason = st_.interrupt_reason;
  v.pending_wakes = st_.pending_wakes;
  v.schedule_open = st_.schedule_open;
  v.schedule_text = st_.schedule_text;
  v.enter_send = st_.enter_send;
  v.context_pct = st_.context_pct;
  v.context_compacted = st_.context_compacted;
  v.context_tokens = st_.context_tokens;
  v.context_window = st_.context_window;
  v.cache_hit_pct = st_.cache_hit_pct;
  v.session_cache_tokens = st_.session_cache_tokens;
  v.cache_reported = st_.cache_reported;
  v.session_cost_kind = st_.session_cost_kind;
  v.usage_calls = st_.usage_calls;
  v.session_cost = st_.session_cost;
  v.session_tokens_in = st_.session_tokens_in;
  v.session_tokens_out = st_.session_tokens_out;
  v.session_usage_loaded = st_.session_usage_loaded;
  v.turn_cost_micros = st_.turn_cost_micros;
  v.turn_in = st_.turn_in;
  v.turn_out = st_.turn_out;
  v.turn_cost_kind = st_.turn_cost_kind;
  v.side_tabs = st_.side_tabs;
  v.active_side = st_.active_side;
  v.side_seq = st_.side_seq;
  v.side_menu_open = st_.side_menu_open;
  v.side_width = st_.side_width;
  v.active_pid = st_.active_pid;
  v.session_ops = st_.session_ops;
  v.skill_menu_open = st_.skill_menu_open;
  v.command_menu = st_.command_menu;
  v.terminals = st_.terminals;
  v.active_term = st_.active_term;
  v.terminal_open = st_.terminal_open;
  v.term_height = st_.term_height;
  v.term_outputs = st_.term_outputs;
  v.term_tab = st_.term_tab;
  v.term_grids = st_.term_grids;
  v.term_renaming = st_.term_renaming;
  v.term_rename_text = st_.term_rename_text;
  v.term_cols = st_.term_cols;
  v.term_rows = st_.term_rows;
  v.term_app_keys = st_.term_app_keys;
  v.term_has_more = st_.term_has_more;
  v.term_order = st_.term_order;
  v.term_newest_first = st_.term_newest_first;
  v.term_filter = st_.term_filter;
  v.term_filter_input = st_.term_filter_input;
  v.term_filter_text = st_.term_filter_text;
  v.term_hidden = st_.term_hidden;
  v.subagents = st_.subagents;
  v.todos = st_.todos;
  v.todo_open = st_.todo_open;
}

void UiApp::prune_inactive_views(const std::string& keep_a,
                                 const std::string& keep_b) {
  // Without a backend the view is the only copy of a session's messages (UI
  // tests/demo shell); releasing it would lose the transcript on switch.
  if (!backend_) return;
  std::vector<std::string> keys = views_.keys();
  for (size_t i = 0; i < keys.size(); ++i) {
    if (keys[i] == keep_a || keys[i] == keep_b) continue;
    SessionView& v = views_.get_or_create(keys[i]);
    // A background RUNNING session needs its view: its stream/tool events are
    // applied there. An idle one only needs the cheap UI state; its transcript is
    // re-fetched when opened and save_session_view refills the view when left.
    if (v.turn_running || v.auto_round > 0) continue;
    // `pending_messages` are the messages the DISK does not have yet (an
    // optimistic send, a streaming answer). They exist NOWHERE else - the
    // session.turns reply cannot restore them - so releasing them loses the
    // user's just-sent text. This is the "切会话历史消失" that got worse as
    // more sessions were open: the more views existed, the more likely this
    // prune ran on the one that had unsaved messages.
    if (!v.pending_messages.empty()) continue;
    // Do NOT wipe the paging cursor.
    //
    // `release_heavy()` also resets history_total / history_start /
    // history_has_more. Those three are what make the NEXT page reachable: with
    // them at 0 the reopened session thinks it has no earlier turns, so
    // scrolling to the top loads nothing and the older history is gone from the
    // UI even though it is still on disk ("切会话消失的是历史消息，旧的，以前的").
    // The transcript itself is re-fetched on open; the cursor must survive.
    const int keep_total = v.history_total;
    const int keep_start = v.history_start;
    const bool keep_more = v.history_has_more;
    v.release_heavy();
    v.history_total = keep_total;
    v.history_start = keep_start;
    v.history_has_more = keep_more;
    // `session_loaded` drives the entrance animation only; keeping it true
    // avoids replaying the animation over a transcript that is about to be
    // refetched.
    v.session_loaded = true;
  }
}

void UiApp::load_session_view(const std::string& sid) {
  SessionView v = default_session_view();
  views_.restore(sid, &v);  // keeps the defaults when the key is new
  // A view can exist WITHOUT the defaults: `views_.get_or_create(sid)` (used for
  // background events and when stashing) constructs a raw SessionView, and
  // restoring that one left the side panel with no tabs and no active tab - it
  // then showed the usage body with nothing highlighted ("默认什么都不开却显示
  // 用量统计"). Put the defaults back where they are missing.
  if (v.side_tabs.empty()) {
    SessionView d = default_session_view();
    v.side_tabs = d.side_tabs;
    if (v.side_seq <= 0) v.side_seq = d.side_seq;
  }
  if (v.active_side.empty()) v.active_side = v.side_tabs[0].id;
  // With a backend the transcript always comes from session.turns, so the flat
  // state starts EMPTY. Painting the previous session's messages here for one
  // frame and then replacing them with the fetched ones was the visible
  // "先照原样显示 → 全部消失 → 再重新显示" on every tab switch (and, because
  // the message cache is keyed by (sid, uid), every one of those nodes was
  // rebuilt).
  if (backend_) {
    // ...but the messages the DISK does not have yet must come back: a send
    // appends its question (and the "waiting for the model" bubble) optimistically
    // and the backend persists them only when the turn ends. save_session_view
    // stashed exactly those (empty turn id), so seed the flat state with them and
    // let the session.turns reply merge the persisted ones underneath.
    st_.messages = v.pending_messages;
  } else {
    st_.messages = v.messages;
  }
  st_.plan_path = v.plan_path;
  st_.steering_items = v.steering_items;
  st_.session_loaded = v.session_loaded;
  st_.hist_scroll = v.hist_scroll;
  st_.hist_anchor_uid = v.hist_anchor_uid;
  st_.hist_follow = v.hist_follow;
  st_.history_total = v.history_total;
  st_.history_start = v.history_start;
  st_.history_has_more = v.history_has_more;
  st_.history_loading_older = false;
  st_.session_input = v.session_input;
  st_.edit_turn_id = v.edit_turn_id;
  st_.model = v.model;
  st_.model_provider = v.model_provider;
  // NO global-default fallback here. A session that has never picked a model
  // must stay empty (the button says 选择模型) - filling it from
  // `session.default.model` made a session with no model of its own silently run
  // on whatever the DEFAULT was, and after switching providers it looked as if
  // the previous session's choice had been inherited. The backend already stamps
  // the default into sessionSettings when a session is CREATED
  // (SessionManager::create -> default_session_settings), so the only thing this
  // fallback could do was resurrect a stale/global value in an old session.
  st_.model_index = v.model_index;
  // `model_available` is the result of a BACKEND CHECK, not session data. A
  // stashed false (an old failed check, a slow reply) made the send button
  // permanently disabled after switching tabs. Start optimistic and let the
  // refresh clear it if the model is really gone.
  st_.model_available = true;
  // The label / thinking ladder belong to the model that was in the box when
  // they were fetched. Restoring them for a DIFFERENT model showed the old
  // provider's name next to the new model until session.info landed.
  if (v.model != st_.model) {
    st_.model_provider_label.clear();
    st_.model_thinking_levels.clear();
    st_.model_thinking_default.clear();
  } else {
    st_.model_provider_label = v.model_provider_label;
    st_.model_thinking_levels = v.model_thinking_levels;
    st_.model_thinking_default = v.model_thinking_default;
  }
  st_.permission = v.permission;
  st_.perm_index = v.perm_index;
  st_.auto_mode = v.auto_mode;
  st_.thinking = v.thinking;
  st_.attachments = v.attachments;
  st_.suspended = v.suspended;
  // An interrupted/failed turn is OVER. Restoring the stashed "running" flag
  // for it put 中止 (and the running dot) back on a task that had already
  // stopped; the switch must not resurrect it.
  st_.turn_running = v.turn_running && !v.interrupted;
  st_.stop_pending = v.stop_pending && !v.interrupted;
  // auto_round was NOT restored here: the flat field kept the PREVIOUS session's
  // value until the slower session.info reply arrived, so switching to an idle
  // session showed the old session's spinner/"运行中" dot. An interrupted or
  // non-running view has no auto round in flight.
  st_.auto_round = (v.interrupted || !st_.turn_running) ? 0 : v.auto_round;
  st_.suspend_pending = false;  // a request in flight does not survive a switch
  st_.interrupted = v.interrupted;
  st_.interrupt_reason = v.interrupt_reason;
  st_.pending_wakes = v.pending_wakes;
  st_.schedule_open = v.schedule_open;
  st_.schedule_text = v.schedule_text;
  st_.enter_send = v.enter_send;
  st_.context_pct = v.context_pct;
  st_.context_compacted = v.context_compacted;
  st_.context_tokens = v.context_tokens;
  st_.context_window = v.context_window;
  st_.cache_hit_pct = v.cache_hit_pct;
  st_.session_cache_tokens = v.session_cache_tokens;
  st_.cache_reported = v.cache_reported;
  st_.session_cost_kind = v.session_cost_kind;
  st_.usage_calls = v.usage_calls;
  st_.session_cost = v.session_cost;
  st_.session_tokens_in = v.session_tokens_in;
  st_.session_tokens_out = v.session_tokens_out;
  st_.session_usage_loaded = v.session_usage_loaded;
  st_.turn_cost_micros = v.turn_cost_micros;
  st_.turn_in = v.turn_in;
  st_.turn_out = v.turn_out;
  st_.turn_cost_kind = v.turn_cost_kind;
  st_.side_tabs = v.side_tabs;
  st_.active_side = v.active_side;
  st_.side_seq = v.side_seq;
  st_.side_menu_open = false;  // transient popovers never survive a switch
  st_.side_width = v.side_width;
  st_.active_pid = v.active_pid;
  st_.session_ops = v.session_ops;
  st_.skill_menu_open = false;
  st_.thinking_menu_open = false;
  st_.command_menu = v.command_menu;
  st_.terminals = v.terminals;
  st_.active_term = v.active_term;
  st_.terminal_open = v.terminal_open;
  st_.term_height = v.term_height;
  st_.term_outputs = v.term_outputs;
  st_.term_tab = v.term_tab;
  st_.term_grids = v.term_grids;
  st_.term_renaming = v.term_renaming;
  st_.term_rename_text = v.term_rename_text;
  st_.term_cols = v.term_cols;
  st_.term_rows = v.term_rows;
  st_.term_app_keys = v.term_app_keys;
  st_.term_has_more = v.term_has_more;
  st_.term_order = v.term_order;
  st_.term_newest_first = v.term_newest_first;
  st_.term_filter = v.term_filter;
  st_.term_filter_input = v.term_filter_input;
  st_.term_filter_text = v.term_filter_text;
  st_.term_hidden = v.term_hidden;
  st_.subagents = v.subagents;
  st_.todos = v.todos;
  st_.todo_open = v.todo_open;
}

void UiApp::switch_tab(const std::string& id, int dir) {
  // The flat session fields belong to the tab we are leaving. Prefer the
  // tracked key, but fall back to active_tab: if something set active_tab
  // directly, the fields still have to be stashed under the right session or
  // its history would be lost on the way back.
  std::string leaving = last_session_key_;
  if (leaving.empty() && st_.active_tab != "home") {
    leaving = st_.active_tab;
  }
  if (id == st_.active_tab && last_session_key_ == leaving && leaving == id) return;
  // Save the chat scroll offset BEFORE stashing the view: the payload is what
  // restore() puts back, so reading it later would store the default.
  //
  // This is a DELIBERATE read, at a moment the user chose to leave the tab, so it
  // is not guarded by restoring_scroll_: that guard exists for the scroll EDGE
  // handler, whose events also fire while a restore is driving the DOM. Guarding
  // here would instead drop the position the user actually scrolled to.
  {
    VNodePtr h = find_by_key(tree_, "chat-history");
    if (h && h->dom.valid()) st_.hist_scroll = dom_.scroll_top(h->dom);
  }
  if (!leaving.empty()) save_session_view(leaving);
  // Entering AND leaving are explicit status reads. The pushed session.status
  // covers transitions while you watch; this closes the gap for a state that
  // changed while the tab was in the background (or before this process knew
  // about the session). `session.loopState` updates the stashed view; the row
  // refresh updates the sidebar immediately instead of waiting for a coalesced
  // pump pass.
  if (backend_) {
    // Entering: rows (all projects) are re-read NOW.
    // Leaving: the old session's loopState is explicitly queried as well, so a
    // turn that broke while it was in the background cannot come back as
    // "running" when it is opened again.
    if (!leaving.empty()) refresh_loop_state(leaving);
    refresh_session_rows();
  }
  // Any open transient popup belongs to the tab being left. Leaving it up is how
  // the model picker "stayed glued" across a tab switch.
  st_.model_picker_open = false;
  st_.model_picker_owner.clear();
  st_.model_picker_target.clear();
  st_.model_picker_models.clear();
  st_.model_picker_loaded = false;
  st_.model_picker_focus.clear();
  st_.model_picker_focus_provider.clear();
  st_.skill_menu_open = false;
  st_.mode_menu_open = false;
  st_.thinking_menu_open = false;
  st_.side_menu_open = false;
  // The inline completion menu is SESSION state too. Left set, the next tab's
  // textarea kept data-keys-capture and an open menu for text that belonged to
  // the previous session (Enter/Tab then behaved as if a menu was showing).
  st_.complete_kind = AppState::CompleteKind::kNone;
  st_.complete_query.clear();
  st_.complete_prefix.clear();
  st_.complete_dir.clear();
  st_.complete_items.clear();
  st_.complete_token_start = 0;
  st_.complete_token_end = 0;
  st_.complete_index = 0;
  // A context menu belongs to what was right-clicked; navigating away leaves
  // nothing for it to act on.
  st_.ctx_open = false;
  // Switching tabs also dismisses a modal page: it was opened ON TOP of a tab,
  // so navigating away means it is done with.
  st_.modal_page.clear();
  // Record where we came from so closing this tab can return here. The SAME
  // stack tells us the direction of this navigation: if the target is exactly
  // the page we just came FROM (the stack's top), this is an undo of the last
  // move, so the page slides in from the left. Any other move - including going
  // back to a tab visited long ago - is forward and comes from the right.
  // Closing a tab pops the stack before calling us, so it passes dir=-1.
  if (!st_.active_tab.empty() && st_.active_tab != id) {
    if (dir == 0) {
      dir = (!st_.tab_history.empty() && st_.tab_history.back() == id) ? -1 : 1;
    }
    st_.tab_history.push_back(st_.active_tab);
    if (st_.tab_history.size() > 64) st_.tab_history.erase(st_.tab_history.begin());
    page_dir_ = dir < 0 ? "-1" : "1";
  } else {
    page_dir_.clear();
  }
  st_.active_tab = id;
  // Only a session tab carries a per-session view; the home page has none.
  std::string sid = (id == "home") ? "" : id;
  if (sid.empty()) {
    last_session_key_.clear();
    render();
    return;
  }
  bool had_view = views_.has(sid);
  load_session_view(sid);
  // The restored flat state is now the active copy; do not also keep the same
  // transcript in the stashed view (a long session was held twice in RAM). With
  // no backend (UI tests/demo) the view is the ONLY store, so keep it.
  if (backend_) {
    SessionView& restored = views_.get_or_create(sid);
    restored.messages.clear();
    restored.messages.shrink_to_fit();
  }
  last_session_key_ = sid;
  // Ask the backend for THIS session's real loop state immediately. Waiting for
  // the slower session.info round trip left a switched-to tab showing the
  // stashed running flag (and a running dot) even after the turn had stopped.
  refresh_loop_state(sid);
  // The tab just left and the new one stay materialised so a quick back-switch
  // is instant; every other idle session is released. A background RUNNING
  // session is kept because its events land in its view.
  prune_inactive_views(leaving, sid);
  // The user is looking at this tab now: its "new output" dot is spent.
  for (size_t i = 0; i < st_.sessions.size(); ++i) {
    if (st_.sessions[i].id == sid) {
      st_.sessions[i].dirty = false;
      break;
    }
  }
  // ...and the "finished / failed" dot on its session row is spent too - it
  // means "something happened since you last looked", which stops being true
  // the moment you look.
  session_seen_ms_[sid] = wall_ms();
  if (session_seen_ms_.size() > 512) session_seen_ms_.clear();
  // ...and persist it: the red failed dot must not return after a restart.
  call_async("session.markSeen", Json{{"sid", sid}, {"ms", session_seen_ms_[sid]}});
  // Re-read the rows' status after a switch: which session is RUNNING is a
  // backend fact, and the snapshot in hand was taken before the switch. Without
  // this, opening another session made the still-running one's indicator look
  // gone until some later event happened to refresh the list.
  mark_sessions_dirty();
  // A returning visit already HAS its transcript in the view, so the render below
  // can position it in the same frame it paints - no flash of the top of the chat
  // while the refresh is in flight. (The refresh then lands and does the same
  // again with the final content; that is idempotent.)
  request_history_scroll_restore();
  render();
  // The composer textarea is FOCUSED while the user types, and the diff
  // deliberately never writes `value` into a focused control (caret safety).
  // On a tab switch that left the PREVIOUS session's text visible in the new
  // one ("会把我在别的会话的输入渲染出来"). Write the restored value through.
  sync_composer_textarea();
  // Scroll restore is NOT done here. The transcript has not been fetched yet, so
  // the container is empty: a programmatic scroll to the saved offset is clamped
  // to 0, and the scroll handler then wrote that 0 back over the saved position -
  // so the SECOND visit to a session landed at the top ("重新点进来却变成顶上").
  // load_session() applies the offset once the messages exist.
  if (st_.messages.empty() && st_.hist_scroll < 0) {
    // First visit of a never-loaded session: start at the bottom.
    st_.hist_follow = true;
  }
  // "Has a stashed view" is NOT the same as "its history was fetched": leaving
  // a tab always stashes a default view, so this used to skip the fetch on the
  // way back to a session that had never loaded (the composer then showed an
  // empty model and no messages). Ask the restored view itself.
  //
  // Re-fetching on every visit is deliberate: the message list is the truth on
  // disk, and another tab (or the model itself) may have appended turns since
  // this view was stashed. The render is a no-op when nothing changed.
  bool loaded = views_.get_or_create(sid).loaded;
  (void)had_view;
  (void)loaded;
  load_session(sid);
  // The side panel was restored from the stashed view, which is as old as the
  // last visit. Re-read whatever it shows: "切标签页还是旧数据" was the restored
  // usage/ops/files/git panel never asking the backend again.
  if (!st_.side_collapsed && !st_.active_side.empty()) load_side_tab(st_.active_side);
}

void UiApp::sync_composer_textarea() {
  VNodePtr ta = find_by_key(tree_, "session-input");
  if (ta && ta->dom.valid()) dom_.set_attr(ta->dom, "value", st_.session_input);
}

void UiApp::open_session(const std::string& sid, const std::string& title) {
  if (sid.empty()) return;
  // add the tab if missing
  update([&](AppState& s) {
    bool found = false;
    for (size_t t = 0; t < s.tab_ids.size(); ++t) {
      if (s.tab_ids[t] == sid) found = true;
    }
    if (!found) {
      s.tab_ids.push_back(sid);
      SessionTab st;
      st.id = sid;
      st.title = title.empty() ? (tr("会话") + sid) : title;
      s.sessions.push_back(st);
    }
  });
  switch_tab(sid);  // restores an existing view, or fetches on first visit
}

// Turn JSON -> ChatMsg. `abs_index` is the turn's position in the STORED
// session; it becomes the message's stable identity, so paging backwards does
// not renumber (and therefore rebuild) what is already on screen.
//
// Loaded turns are FROZEN: each gets one revision and never changes again,
// which is what makes reopening a long session cheap (the render cache serves
// every message instead of re-parsing it).
comp::ChatMsg UiApp::turn_to_message(const Json& t, int64_t abs_index) {
  comp::ChatMsg m;
  m.uid = abs_index;
  m.turn_id = jsonutil::get<std::string>(t, "turnId", "");
  m.role = jsonutil::get<std::string>(t, "role", "");
  // An auto-continue round is stored as a user turn whose promptRaw is the
  // system's "Continue." nudge. Rendering that as a user bubble put words in the
  // user's mouth and glued the auto round onto the previous exchange - the
  // "把自动轮的历史和上一轮放到一起" report. Marked rounds render as a system
  // marker instead (divider + round number).
  int auto_round = static_cast<int>(jsonutil::get_int(t, "autoRound", 0));
  bool is_system_turn = jsonutil::get<bool>(t, "system", false);
  if (auto_round > 0 && m.role == "user") {
    m.role = "system";
    m.text = tr("自动继续 · 第 ") + itos(auto_round) + tr(" 轮");
    std::string reason = jsonutil::get<std::string>(t, "autoReason", "");
    if (!reason.empty()) m.text += "：" + reason;
    m.started_at = jsonutil::get_int(t, "ts", 0);
    m.rev = next_msg_rev_++;
    return m;
  }
  if (is_system_turn && m.role == "user") m.role = "system";
  // A stored turn uses a different field per role: a user turn keeps the prompt
  // in `promptRaw`, an assistant turn keeps the reply in `streamSummary`. Reading
  // only `text`/`streamSummary` made every reloaded USER message empty - the
  // transcript showed the answers with no questions above them.
  m.text = jsonutil::get<std::string>(t, "text", "");
  if (m.text.empty()) m.text = jsonutil::get<std::string>(t, "promptRaw", "");
  if (m.text.empty()) m.text = jsonutil::get<std::string>(t, "streamSummary", "");
  // Internal compaction material is model CONTEXT, not a conversational turn.
  // If an older build ever wrote one of these synthetic user messages to disk,
  // reopening the session showed the summary as a question bubble (the recurring
  // "压缩的输出又露出来了"). Never render it.
  if (m.role == "user" &&
      (m.text.rfind("[Earlier conversation was compacted]", 0) == 0 ||
       m.text.rfind("[Key points]", 0) == 0 ||
       m.text.rfind("[Short view:", 0) == 0)) {
    m.role.clear();
    m.text.clear();
    return m;
  }
  // Reasoning is part of the stored turn when the provider returned it.
  m.thinking = jsonutil::get<std::string>(t, "thinking",
                 jsonutil::get<std::string>(t, "reasoning", ""));
  // A turn that stopped on an error was persisted WITH the reason: the reload
  // must say why the answer ended instead of showing a silently clipped reply.
  m.error = jsonutil::get<std::string>(t, "error", "");
  // A non-error stop ("length", "content_filter", ...) is not a failure, but it
  // DOES explain a truncated answer. Kept in its own field so the bubble can
  // show it as an informational line rather than as a red error.
  m.stop_reason = jsonutil::get<std::string>(t, "stopReason", "");
  m.started_at = jsonutil::get_int(t, "startedAt", 0);
  m.ended_at = jsonutil::get_int(t, "ts", 0);
  m.rev = next_msg_rev_++;
  // Tool calls become the flow blocks under the message: without this a
  // reloaded session lost every "read file / edit / diff" block and looked
  // like the model answered out of thin air.
  if (m.role == "assistant" && t.contains("toolCalls") && t["toolCalls"].is_array()) {
    const Json& tc = t["toolCalls"];
    for (size_t k = 0; k < tc.size(); ++k) {
      comp::ToolBlock tb;
      tb.name = jsonutil::get<std::string>(tc[k], "name", "");
      // Prefer the stored, already-summarised detail: `args` alone says what was
      // asked for, not what came back. Older turns only have args, so fall back.
      std::string detail = jsonutil::get<std::string>(tc[k], "detail", "");
      tb.ok = jsonutil::get<bool>(tc[k], "ok", true);
      Json targs = tc[k].contains("args") ? tc[k]["args"] : Json::object();
      tb.summary = tool_display_summary(tb.name, targs, detail, tb.ok);
      if (tb.summary.empty()) {
        tb.summary = jsonutil::get<std::string>(tc[k], "summary", "");
      }
      tb.detail = cut_display(detail, 65536, "\n… (输出已截断；完整内容仍保存在会话记录中)");
      // The call's INPUT is its own section (the block used to show only the
      // result). An empty object carries no information - skip it.
      if (tc[k].contains("args") && tc[k]["args"].is_object() &&
          !tc[k]["args"].empty()) {
        // The stored args are NOT truncated (the model needs them whole), but
        // the transcript does not: a write_file carries the entire new file as
        // its input, and building a message node around a 200KB string on every
        // repaint is pure waste. Display-only cap.
        tb.input = cut_display(dump_safe(tc[k]["args"], 2), 6000,
                               "\n… (输入已截断)");
      }
      // Do NOT copy the input into `detail` when a turn stored no result: that
      // duplicated the args text (once as input, once as output) for every row.
      tb.detail = cut_display(detail, 65536, "\n… (输出已截断；完整内容仍保存在会话记录中)");
      tb.ok = jsonutil::get<bool>(tc[k], "ok", true);
      // A subagent tool call must keep its id across a reload, or the "打开记录"
      // button disappears the moment the session is reopened - which is exactly
      // "子代理还是无法在历史记录里打开". The live path reads the id from the tool
      // RESULT; the stored turn keeps that same result in `detail`, so recover it
      // the same way (the id is also written as a first-class field for turns
      // saved after this change).
      if (tb.name == "subagent_spawn" || tb.name == "subagent_follow_up" ||
          tb.name == "complete_step" || tb.name == "research_step") {
        tb.subagent_id = jsonutil::get<std::string>(tc[k], "subagentId", "");
        if (tb.subagent_id.empty()) {
          try {
            Json d = Json::parse(detail);
            tb.subagent_id = jsonutil::get<std::string>(d, "id", "");
            // NOTE: the step's SUMMARY is deliberately NOT copied into the
            // transcript. It is the tool RESULT (the subagent's answer to the
            // main agent) and lives in the collapsed tool row, exactly like
            // every other tool result. The user's "怎么 complete_step 还有子代理
            // 过程啊" was this: the summary was appended to `notices` on BOTH
            // the live path (subagent.done) and this reload path, so a step's
            // report appeared twice in the work log and read as if the main
            // agent had said it.
          } catch (...) {
          }
        }
      }
      if (!tb.name.empty()) m.tools.push_back(tb);
    }
  }
  if (m.role == "assistant" && t.contains("keyPoints") && t["keyPoints"].is_array()) {
    for (size_t k = 0; k < t["keyPoints"].size(); ++k) {
      if (!m.summary.empty()) m.summary += "\n";
      if (t["keyPoints"][k].is_string()) m.summary += t["keyPoints"][k].get<std::string>();
    }
  }
  // The model's between-tools narration (see ChatMsg::interim): stored with the
  // turn, rendered in the work log.
  if (m.role == "assistant" && t.contains("interim") && t["interim"].is_array()) {
    for (size_t k = 0; k < t["interim"].size(); ++k) {
      if (t["interim"][k].is_string()) {
        m.interim.push_back(t["interim"][k].get<std::string>());
      }
    }
    // Where each note sits relative to the tool calls. Older stored turns do not
    // have it; the stream then falls back to the note index.
    if (t.contains("interimAfter") && t["interimAfter"].is_array()) {
      for (size_t k = 0; k < t["interimAfter"].size(); ++k) {
        int64_t n = 0;
        if (t["interimAfter"][k].is_number()) n = t["interimAfter"][k].get<int64_t>();
        m.interim_after.push_back(static_cast<size_t>(n < 0 ? 0 : n));
      }
    }
  }
  if (m.role == "assistant" && t.contains("guidance") && t["guidance"].is_array()) {
    for (size_t k = 0; k < t["guidance"].size(); ++k) {
      if (t["guidance"][k].is_string()) {
        m.guidance.push_back(t["guidance"][k].get<std::string>());
        size_t after = 0;
        if (t.contains("guidanceAfter") && t["guidanceAfter"].is_array() &&
            k < t["guidanceAfter"].size()) {
          int64_t v = t["guidanceAfter"][k].is_number()
                          ? t["guidanceAfter"][k].get<int64_t>()
                          : 0;
          after = v > 0 ? static_cast<size_t>(v) : 0;
        }
        m.guidance_after.push_back(after);
      }
    }
  }
  if (m.role == "assistant" && t.contains("thoughts") && t["thoughts"].is_array()) {
    for (auto& th : t["thoughts"]) {
      if (!th.is_object()) continue;
      comp::ChatMsg::ThinkBlock b;
      b.text = jsonutil::get<std::string>(th, "text", "");
      // Whitespace-only segments are noise, not reasoning.
      if (comp::text_is_blank(b.text)) continue;
      b.after = static_cast<size_t>(jsonutil::get_int(th, "after", 0));
      b.open = jsonutil::get<bool>(th, "open", false);  // stored = folded
      b.rev = next_msg_rev_++;
      m.thoughts.push_back(b);
    }
  }
  // `thinking` and `thoughts` are the SAME reasoning in two shapes: `thinking`
  // is the coalesced blob (what the provider returned) and `thoughts` is the
  // segmented, position-tagged version. Older turns wrote both, and the render
  // draws the blob when `thoughts` is empty - so a turn that had both showed
  // the identical text TWICE ("thought 和 thinking 字段居然会重复同一段思考").
  //
  // Keep only one: the segmented form when it exists, the blob otherwise.
  if (!m.thoughts.empty()) m.thinking.clear();
  return m;
}

// fetch a session's INFO + its newest page of history into its view.
//
// Only the newest page is loaded: a session can hold hundreds of turns and the
// screen shows the last few. Older turns are fetched on demand (load_older) and
// then behave exactly like the first page - frozen, cached, never re-parsed.
void UiApp::load_session(const std::string& sid) {
  if (sid.empty()) return;
  // A tab/page switch tore this session's DOM down. The cached message nodes and
  // memoised tool rows still point at those removed elements, so handing them
  // back leaves rows that CANNOT be clicked or even attached ("切页面后工具调用
  // 点不开"). Drop ALL message nodes, not just OTHER sessions': the target
  // session's entries are the stale ones. Keeping them also kept every visited
  // transcript's VNode tree alive, which is exactly the memory growth the
  // release_heavy path was meant to avoid.
  msg_nodes_.clear();
  comp::tool_block_cache_clear();
  // Without a backend there is nothing to fetch (UI tests, the demo shell). The
  // transcript is whatever the view already holds, so the scroll restore still has
  // to be applied - otherwise the "remembered position" path is exercised only in
  // production and the tests cannot cover it.
  if (!backend_) {
    request_history_scroll_restore();
    render();
    return;
  }
  // Two independent requests: the info (small, needed for the composer) and the
  // last page of turns. They land in either order.
  call_async("session.info", Json{{"sid", sid}}, [this, sid](const BackendResult& r) {
    if (!r.ok) return;
    std::string pid = r.data.contains("meta")
                          ? jsonutil::get<std::string>(r.data["meta"], "pid", "")
                          : "";
    std::vector<AppState::OpRow> ops;
    if (r.data.contains("systemOps") && r.data["systemOps"].is_array()) {
      const Json& so = r.data["systemOps"];
      for (size_t i = 0; i < so.size(); ++i) {
        AppState::OpRow o;
        o.op = jsonutil::get<std::string>(so[i], "op", "");
        o.detail = so[i].dump();
        ops.push_back(o);
      }
    }
    SessionView& v = views_.get_or_create(sid);
    v.session_ops = ops;
    if (!pid.empty()) v.active_pid = pid;
    // The session's OWN settings (model / thinking / permission / auto mode) come
    // with the same reply. Without this the composer showed "choose model" on a
    // session that already had one, and sending used the wrong model.
    Json ss = r.data.contains("sessionSettings") && r.data["sessionSettings"].is_object()
                  ? r.data["sessionSettings"]
                  : Json::object();
    // UNCONDITIONAL. `if (!m.empty()) v.model = m;` kept whatever the view
    // already had when the session had no model of its own - and the view is
    // shared with every earlier session, so an empty session inherited the model
    // (and the provider, which was assigned unconditionally) of the session the
    // user came FROM. That is exactly "切换供应商，到其他会话还会继承".
    std::string m = jsonutil::get<std::string>(ss, "model", "");
    v.model = m;
    v.model_provider = jsonutil::get<std::string>(ss, "provider", "");
    v.model_provider_label.clear();
    v.thinking = jsonutil::get<std::string>(ss, "thinking", "");
    std::string perm = jsonutil::get<std::string>(ss, "filePerm", "");
    if (!perm.empty()) {
      v.permission = perm;
      v.perm_index = perm == "approve" ? 0 : perm == "full" ? 2 : 1;
    }
    if (ss.contains("autoMode")) v.auto_mode = jsonutil::get<bool>(ss, "autoMode", true);
    {
      std::string es = jsonutil::get<std::string>(ss, "enterSend", "enter");
      v.enter_send = es == "ctrlEnter" ? "ctrlEnter" : "enter";
    }
    if (st_.active_tab == sid) {
      st_.session_ops = ops;
      if (!pid.empty()) st_.active_pid = pid;
      st_.model = v.model;
      st_.model_provider = v.model_provider;
      st_.thinking = v.thinking;
      st_.auto_round = (v.interrupted || !v.turn_running) ? 0 : v.auto_round;
      st_.permission = v.permission;
      st_.perm_index = v.perm_index;
      st_.auto_mode = v.auto_mode;
      st_.enter_send = v.enter_send;
      // The wake list is per session, so it has to be re-read when a session is
      // opened - a scheduled task survives a reload and must still be visible.
      refresh_pending_wakes();
      // The remembered model may have been disabled or its provider deleted
      // while this session was closed.
      refresh_model_availability();
      // The stashed view remembers `turn_running` from whenever it was left. If
      // the process is still alive but the turn ended meanwhile (it failed), the
      // restored value put 中止 back on a stopped task and nothing ever corrected
      // it - the composer must ask the backend when a session is opened.
      refresh_loop_state(sid);
    }
    render();
  });
  // The model's checklist is host memory, not part of the stored turns: read it
  // when the session opens so the floating todo panel still shows a list written
  // before the app was started. pump() re-reads it while a turn runs / the panel
  // is open, so a missed todo.updated event cannot leave a stale checklist that
  // disagrees with the loop's auto-continue decision.
  refresh_session_todos(sid);
  refresh_plan_path(sid);
  refresh_steering(sid);
  // Load the terminal strip up front, not on the first drawer open.
  //
  // The header shows "运行中/总数" and the strip needs the tabs BEFORE anyone
  // clicks the bar. Fetching only on open meant the badge was blank and the
  // first click showed an empty list for a round trip ("点开才会加载终端数，
  // 表现效果不好"). It is one cheap request per session open.
  load_terminals(sid);
  call_async("session.turns", Json{{"sid", sid}, {"before", -1}, {"limit", kHistoryPage}},
             [this, sid](const BackendResult& r) {
    if (!r.ok) return;
    const Json& turns = r.data.contains("turns") ? r.data["turns"] : Json::array();
    std::vector<comp::ChatMsg> msgs;
    int start = static_cast<int>(jsonutil::get_int(r.data, "start", 0));
    for (size_t i = 0; i < turns.size(); ++i) {
      comp::ChatMsg m = turn_to_message(turns[i], start + static_cast<int64_t>(i));
      // `system` markers (auto-continue round dividers) are kept: dropping them
      // merged the auto round into the previous exchange on reload.
      if (m.role == "user" || m.role == "assistant" || m.role == "system") {
        msgs.push_back(m);
      }
    }
    int total = static_cast<int>(jsonutil::get_int(r.data, "total", msgs.size()));
    bool has_more = jsonutil::get<bool>(r.data, "hasMore", false);
    // write into the session's view; mirror to the flat fields only when the
    // user is still looking at it (a slow reply must not clobber another tab)
    SessionView& v = views_.get_or_create(sid);
    v.loaded = true;
    v.messages = msgs;
    v.history_total = total;
    v.history_start = start;
    v.history_has_more = has_more;
    v.history_loading_older = false;
    if (st_.active_tab == sid) {
      // A reply describes the session as it was ON DISK when the request was
      // made - which can be older than what the user is looking at: a send
      // appends its message optimistically, and the model's deltas append more.
      // Assigning the reply wholesale therefore ERASED a just-sent message (the
      // transcript "did nothing" until a page switch reloaded it from disk).
      // Keep the local messages that the reply does not know about: no stored
      // turn id, and their text is not already in the reply.
      std::vector<comp::ChatMsg> keep;
      for (size_t i = 0; i < st_.messages.size(); ++i) {
        const comp::ChatMsg& lm = st_.messages[i];
        if (!lm.turn_id.empty()) continue;
        // DROP local live ASSISTANT bubbles. A turn is persisted before
        // turn.done, so a finished one is on disk; a running/crashed one is
        // reconstructed from the live snapshot by attach_live_turn. Keeping the
        // local copy as well produced two assistant bubbles in a row after a
        // page switch (User-User-Assistant-Assistant).
        if (lm.role == "assistant") continue;
        bool seen = false;
        for (size_t k = msgs.size(); k-- > 0;) {
          if (msgs[k].role == lm.role && msgs[k].text == lm.text) {
            seen = true;
            break;
          }
        }
        if (!seen) keep.push_back(lm);
      }
      std::vector<comp::ChatMsg> next = msgs;
      for (size_t i = 0; i < keep.size(); ++i) next.push_back(keep[i]);
      // A revisit often fetches a transcript identical to the stashed one. The
      // old code replaced it and rendered again unconditionally, which on the
      // native renderers means a second layout of the same content right after
      // the page entrance - the intermittent "进入会抽搐" report. Compare first.
      bool same = next.size() == st_.messages.size();
      for (size_t i = 0; same && i < next.size(); ++i) {
        const comp::ChatMsg& a = next[i];
        const comp::ChatMsg& b = st_.messages[i];
        if (a.uid != b.uid || a.turn_id != b.turn_id || a.role != b.role ||
            a.text != b.text || a.thinking != b.thinking ||
            a.streaming != b.streaming || a.work_open != b.work_open ||
            a.tools.size() != b.tools.size() ||
            a.interim.size() != b.interim.size() ||
            a.notices.size() != b.notices.size()) {
          same = false;
          break;
        }
        for (size_t k = 0; same && k < a.tools.size(); ++k) {
          if (a.tools[k].name != b.tools[k].name ||
              a.tools[k].summary != b.tools[k].summary ||
              a.tools[k].detail.size() != b.tools[k].detail.size()) {
            same = false;
          }
        }
      }
      const bool first_load = !st_.session_loaded;
      if (!same) {
        st_.messages = next;
        st_.history_start = start;
        st_.history_has_more = has_more;
        st_.history_loading_older = false;
      }
      // `history_total` is the BASE of every optimistic message's uid
      // (`history_total + messages.size()`), so it must track the disk even when
      // the visible transcript did not change. Leaving it stale made the next
      // appended message reuse a uid that a stored turn already owns - and
      // `msg_nodes_` is keyed by (sid, uid), so the new bubble was handed the
      // CACHED NODE of that other turn and rendered its text. That is the
      // "切页面后气泡一定显示错误" report: deterministic, and it survived a
      // reload because the wrong uid was already in the cache.
      st_.history_total = total;
      // The page's animation replay token is for the FIRST content arrival only.
      // Setting it on every revisit replayed the entrance animation over a fully
      // rendered transcript, which reads as a twitch on the native renderers.
      if (first_load) st_.session_loaded = true;
      // A turn may still be streaming in the backend: the disk transcript ends
      // at the last FINISHED turn, so a tab closed mid-turn and reopened here
      // would show nothing of the answer that is being written right now.
      attach_live_turn(sid);
      if (!same || first_load) {
        // The history just arrived, so whatever we scrolled to before was either
        // an empty page or the previous content's height. Opening a session must
        // land on the latest message, and a return visit must land on the saved
        // offset. The restore is applied by THIS render, not a later tick.
        //
        // ONE render, not two: the messages and the restore land in the same
        // paint instead of painting the transcript at the top and then
        // repositioning it.
        request_history_scroll_restore();
        render();
      }
      // The flat state is the ACTIVE copy. Keeping the same transcript in the
      // stashed view doubles a long session's memory; when this session is left,
      // save_session_view puts the flat state back into the view.
      v.messages.clear();
      v.messages.shrink_to_fit();
    }
    // Terminals are fetched HERE too, not only when the drawer opens.
    //
    // `terminal.list` used to run on the drawer's open click, so the count in
    // the title bar was 0/0 until you clicked - "点开才会加载终端数". The list
    // is one request per session open (and the drawer still refreshes on open),
    // so it is cheap enough to do eagerly.
    load_terminals(sid);
  });
}

// Re-read the model's checklist. The panel and the loop must agree: the loop's
// auto-continue asks the HOST for open items, so a checklist the UI only believes
// is open (a missed todo.updated) would show "清单没清空" while auto mode stops.
// Sharing this one function between session-open and the pump keeps them in step.
void UiApp::refresh_steering(const std::string& sid) {
  if (!backend_ || sid.empty()) return;
  call_async("steering.list", Json{{"sid", sid}}, [this, sid](const BackendResult& r) {
    if (!r.ok) return;
    Json items = r.data.is_array() ? r.data
                   : (r.data.contains("items") && r.data["items"].is_array()
                          ? r.data["items"] : Json::array());
    if (st_.active_tab == sid) {
      // KEEP the optimistic placeholders (id <= 0).
      //
      // The send path shows the user's text immediately as a row with id -1 and
      // adopts the real id when the reply arrives. A refresh that REPLACED the
      // whole list therefore deleted a row whose send was still in flight - the
      // user typed guidance, saw it appear, then vanish ("输入了偶发不插入"),
      // and the row's buttons addressed an id the queue never had ("steering
      // not found"). Merge: real items win, placeholders survive until their own
      // reply replaces them.
      Json merged = Json::array();
      if (items.is_array()) {
        for (size_t i = 0; i < items.size(); ++i) merged.push_back(items[i]);
      }
      for (size_t i = 0; i < st_.steering_items.size(); ++i) {
        const Json& old = st_.steering_items[i];
        if (jsonutil::get_int(old, "id", 0) > 0) continue;
        merged.push_back(old);
      }
      st_.steering_items = merged;
      render();
    } else {
      views_.get_or_create(sid).steering_items = items;
    }
  }, true);
}

void UiApp::refresh_plan_path(const std::string& sid) {  if (!backend_ || sid.empty()) return;
  call_async("plan.get", Json{{"sid", sid}}, [this, sid](const BackendResult& r) {
    if (!r.ok) return;
    bool exists = jsonutil::get<bool>(r.data, "exists", false);
    std::string path;
    if (exists) {
      std::string abs = jsonutil::get<std::string>(r.data, "path", "");
      std::string file = abs;
      size_t slash = file.find_last_of("\\/");
      if (slash != std::string::npos) file = file.substr(slash + 1);
      path = ".flashsight/sessions/" + sid + "/plans/" + file;
    }
    auto stamp = [&](std::vector<comp::ChatMsg>& msgs) {
      for (size_t i = 0; i < msgs.size(); ++i) {
        if (msgs[i].role != "assistant") continue;
        if (msgs[i].plan_path != path) msgs[i].plan_path = path;
      }
    };
    if (st_.active_tab == sid) {
      st_.plan_path = path;
      stamp(st_.messages);
      render();
    } else {
      SessionView& v = views_.get_or_create(sid);
      v.plan_path = path;
      stamp(v.messages);
    }
  }, true);
}

void UiApp::refresh_session_todos(const std::string& sid) {
  if (!backend_ || sid.empty()) return;
  call_async("session.todos", Json{{"sid", sid}}, [this, sid](const BackendResult& r) {
    if (!r.ok) return;
    std::vector<AppState::TodoItem> list =
        parse_todo_items(r.data.contains("items") ? r.data["items"] : Json::array());
    if (st_.active_tab == sid) {
      bool was_empty = st_.todos.empty();
      st_.todos = list;
      if (!list.empty() && was_empty) st_.todo_open = true;
      render();
    } else {
      SessionView& v = views_.get_or_create(sid);
      if (v.todos.empty() && !list.empty()) v.todo_open = true;
      v.todos = list;
    }
  }, true);  // passive reconciliation; the todo panel owns the empty state
}

// Ask the NEXT render to position the transcript at the remembered offset before// the browser paints it.
//
// Two earlier attempts both failed the same way: they set scrollTop in a LATER
// tick. By then the new page had already been painted at scrollTop 0, so a return
// visit showed the TOP of the transcript and jumped afterwards - and if the
// content had not been laid out yet the assignment was clamped to 0 and the
// resulting scroll event wrote that back over the saved value.
//
// The page is built from the view's own messages, so the content is IN THE TREE
// by the time render() has patched it. Reading the container's geometry forces
// layout right there, which means setting scrollTop in the same task is exact -
// the first paint is already at the right place. That is what "提前把布局完成"
// has to mean in practice: not a deferral, the same frame.
void UiApp::snapshot_ui_state(const VNodePtr& v) {
  if (!v) return;
  if (v->key.compare(0, 7, "scroll:") == 0 && v->dom.valid()) {
    ScrollMemory m;
    m.dom_id = v->dom.id;
    m.top = dom_.scroll_top(v->dom);
    scroll_memory_[v->key] = m;
  }
  if (!v->key.empty() && v->dom.valid() &&
      (v->tag == "input" || v->tag == "textarea") && dom_.is_focused(v->dom)) {
    focus_memory_key_ = v->key;
    focus_memory_dom_ = v->dom.id;
  }
  for (size_t i = 0; i < v->children.size(); ++i) {
    snapshot_ui_state(v->children[i]);
  }
}

void UiApp::restore_ui_state(const VNodePtr& v) {
  if (!v) return;
  if (v->key.compare(0, 7, "scroll:") == 0 && v->dom.valid()) {
    std::map<std::string, ScrollMemory>::iterator it =
        scroll_memory_.find(v->key);
    // Only when the DOM node is NEW. Patching an existing node preserves the
    // browser's scroll; re-applying the remembered value would fight the user.
    if (it != scroll_memory_.end() && it->second.dom_id != v->dom.id) {
      dom_.set_scroll_top(v->dom, it->second.top);
      it->second.dom_id = v->dom.id;
    }
  }
  if (!focus_memory_key_.empty() && v->key == focus_memory_key_ &&
      v->dom.valid() && v->dom.id != focus_memory_dom_) {
    if (!dom_.is_focused(v->dom)) dom_.focus(v->dom);
    focus_memory_dom_ = v->dom.id;
  }
  for (size_t i = 0; i < v->children.size(); ++i) {
    restore_ui_state(v->children[i]);
  }
}

void UiApp::request_history_scroll_restore() {
  pending_scroll_apply_ = true;
  pending_scroll_target_ = st_.hist_scroll;
  pending_scroll_follow_ = st_.hist_follow;
  pending_anchor_uid_ = st_.hist_anchor_uid;
  restoring_scroll_ = true;
}

void UiApp::apply_pending_history_scroll() {
  if (!pending_scroll_apply_) return;
  pending_scroll_apply_ = false;
  VNodePtr h = find_by_key(tree_, "chat-history");
  if (h && h->dom.valid()) {
    // Force layout: the browser has not necessarily computed the height of the
    // content that was just inserted, and scrollTop is clamped against whatever
    // height it currently believes in. Reading the geometry is what makes the
    // assignment below exact instead of "the old, shorter page".
    //
    // NOTE (webview): those reads come from the MIRROR here, which is a frame
    // behind - the adapter sends the assignment as a separate script. See
    // request_history_scroll_restore() for why this is still applied in the same
    // task on the browser build and re-applied there for the native one.
    int sh = dom_.scroll_height(h->dom);
    int ch = dom_.client_height(h->dom);
    if (std::getenv("FS_UI_WEBVIEW_DEBUG")) {
      std::fprintf(stderr,
                   "[scroll] restore target=%d follow=%d height=%d client=%d\n",
                   pending_scroll_target_, static_cast<int>(pending_scroll_follow_),
                   sh, ch);
    }
    if (pending_scroll_follow_ || pending_scroll_target_ < 0) {
      // The user was at the END when they left (or this is a first visit), so
      // the end is what they must see - not the numeric offset they left,
      // which is now somewhere in the middle of a longer transcript. This is
      // the "history 大了进入停在顶上" report: the old code restored the saved
      // pixel offset even when the view was pinned to the bottom.
      dom_.scroll_to_bottom(h->dom);
      st_.hist_follow = true;
    } else if (pending_anchor_uid_ != 0) {
      // ANCHOR TO A MESSAGE. The transcript is rebuilt from the view, so the
      // height above the viewport can differ from when the offset was saved
      // (older pages loaded, tool blocks expanded); a pixel offset then points
      // at the wrong message. Scroll the SAVED message to the top instead.
      std::string key = comp::chat_message_key(st_.active_tab, pending_anchor_uid_);
      VNodePtr msg = find_by_key(tree_, key);
      if (msg && msg->dom.valid()) {
        dom_.scroll_into_view(msg->dom);
      } else {
        dom_.set_scroll_top(h->dom, pending_scroll_target_);
      }
    } else {
      dom_.set_scroll_top(h->dom, pending_scroll_target_);
    }
  }
  // The scroll event this causes is delivered asynchronously; ignore it for a
  // couple of ticks so it cannot overwrite the offset we just restored.
  dom_.schedule(0, [this]() {
    dom_.schedule(0, [this]() { restoring_scroll_ = false; });
  });
}

// Fetch the page BEFORE the oldest loaded turn and prepend it.
//
// The reading position is preserved by anchoring to the distance from the
// BOTTOM: prepending changes scrollHeight but not that distance, so restoring it
// keeps the same line under the reader's eye. (Anchoring to scrollTop would jump
// by exactly the height of the inserted content.)
void UiApp::load_older_history() {
  const std::string sid = st_.active_tab;
  if (sid.empty() || sid == "home" || st_.history_loading_older) return;
  if (!st_.history_has_more) return;
  int before = st_.history_start;
  if (before <= 0) return;
  st_.history_loading_older = true;
  // record the anchor while the layout still reflects the OLD content
  {
    VNodePtr h = find_by_key(tree_, "chat-history");
    if (h && h->dom.valid()) {
      int sh = dom_.scroll_height(h->dom);
      int st_top = dom_.scroll_top(h->dom);
      st_.history_anchor_from_bottom = sh > 0 ? (sh - st_top) : -1;
    }
  }
  call_async("session.turns",
             Json{{"sid", sid}, {"before", before}, {"limit", kHistoryPage}},
             [this, sid](const BackendResult& r) {
    if (!r.ok) {
      update([&](AppState& s) { s.history_loading_older = false; });
      return;
    }
    const Json& turns = r.data.contains("turns") ? r.data["turns"] : Json::array();
    std::vector<comp::ChatMsg> older;
    int start = static_cast<int>(jsonutil::get_int(r.data, "start", 0));
    for (size_t i = 0; i < turns.size(); ++i) {
      comp::ChatMsg m = turn_to_message(turns[i], start + static_cast<int64_t>(i));
      if (m.role == "user" || m.role == "assistant" || m.role == "system") {
        older.push_back(m);
      }
    }
    bool has_more = jsonutil::get<bool>(r.data, "hasMore", false);
    SessionView& v = views_.get_or_create(sid);
    int anchor = -1;
    if (st_.active_tab == sid) {
      anchor = st_.history_anchor_from_bottom;
      // prepend to the flat copy and to the stashed one, so a tab switch keeps it
      st_.messages.insert(st_.messages.begin(), older.begin(), older.end());
      st_.history_has_more = has_more;
      st_.history_start = start;
      st_.history_loading_older = false;
      st_.history_anchor_from_bottom = -1;
      v.messages = st_.messages;
      v.history_has_more = has_more;
      v.history_start = start;
      v.history_loading_older = false;
      render();
      if (anchor >= 0) {
        VNodePtr h = find_by_key(tree_, "chat-history");
        if (h && h->dom.valid()) {
          int sh = dom_.scroll_height(h->dom);
          dom_.set_scroll_top(h->dom, sh - anchor);
        }
      }
      // NOTE: rendering does NOT fire a scroll event, so no further page is
      // requested here; the next request only comes from a real user scroll.
    } else {
      // the user moved on: still keep the page, just do not disturb the view
      v.messages.insert(v.messages.begin(), older.begin(), older.end());
      v.history_has_more = has_more;
      v.history_start = start;
      v.history_loading_older = false;
    }
  });
}

void UiApp::load_sessions(size_t project_index) {
  if (project_index >= st_.projects.size()) return;
  std::string pid = st_.projects[project_index].pid;
  if (pid.empty()) return;
  // Key the reply by PID, not by the array index: the project list is re-sorted
  // by activity (a running session changes lastActive), so by the time this
  // reply lands the index may point at ANOTHER project - its session rows would
  // be overwritten (a row showing the wrong dots, or losing "running").
  const int seq = ++sessions_seq_[pid];
  const int status_epoch = status_epoch_;
  call_async("session.list", Json{{"pid", pid}}, [this, pid, seq, status_epoch](const BackendResult& r) {
    if (!r.ok || !r.data.is_array()) return;
    std::map<std::string, int>::iterator sit = sessions_seq_.find(pid);
    if (sit == sessions_seq_.end() || sit->second != seq) return;
    std::vector<ProjectCard::SessionRow> rows;
    for (size_t i = 0; i < r.data.size(); ++i) {
      const Json& s = r.data[i];
      ProjectCard::SessionRow row;
      row.sid = jsonutil::get<std::string>(s, "sid", "");
      row.title = jsonutil::get<std::string>(s, "title", "");
      if (row.title.empty()) row.title = tr("会话 ") + row.sid;  // untitled: readable
      row.updated_ms = jsonutil::get_int(s, "updatedAt", 0);
      row.running = jsonutil::get<bool>(s, "running", false);
      row.loop_state = jsonutil::get<std::string>(s, "loopState", "");
      row.last_error = jsonutil::get<std::string>(s, "lastError", "");
      row.terminal_count = static_cast<int>(jsonutil::get_int(s, "terminalCount", 0));
      row.auto_round = static_cast<int>(jsonutil::get_int(s, "autoRound", 0));
      if (row.auto_round > 0) row.running = true;  // background work → purple dot
      // "Seen" is a BACKEND fact now: the red failed dot must stay gone after the
      // app restarts (it used to live only in this process's map).
      int64_t seen_at = jsonutil::get_int(s, "seenAt", 0);
      if (!row.sid.empty() && seen_at > 0) {
        std::map<std::string, int64_t>::iterator sit = session_seen_ms_.find(row.sid);
        if (sit == session_seen_ms_.end() || sit->second < seen_at) {
          session_seen_ms_[row.sid] = seen_at;
        }
      }
      if (!row.sid.empty()) rows.push_back(row);
    }
    // Most recently touched first: the list is a history, and the thing you want
    // is almost always the one you were just in. A session with no mtime sorts
    // last rather than jumping to the top as if it were newest.
    std::stable_sort(rows.begin(), rows.end(),
                     [](const ProjectCard::SessionRow& a,
                        const ProjectCard::SessionRow& b) {
      return a.updated_ms > b.updated_ms;
    });
    update([&](AppState& st) {
      // Locate the project by PID at APPLY time (see the call above).
      size_t at = st.projects.size();
      for (size_t i = 0; i < st.projects.size(); ++i) {
        if (st.projects[i].pid == pid) { at = i; break; }
      }
      if (at < st.projects.size()) {
        // A pushed status is newer than this snapshot; keep its running/error
        // fields instead of reverting them to the older list values.
        if (status_epoch != status_epoch_) {
          for (size_t k = 0; k < rows.size(); ++k) {
            for (size_t o = 0; o < st.projects[at].sessions.size(); ++o) {
              const ProjectCard::SessionRow& old = st.projects[at].sessions[o];
              if (old.sid != rows[k].sid) continue;
              rows[k].running = old.running;
              rows[k].loop_state = old.loop_state;
              rows[k].last_error = old.last_error;
              rows[k].auto_round = old.auto_round;
              break;
            }
          }
        }
        // Keep an in-progress rename alive: a refresh (which happens after a
        // rename of ANOTHER row, or on any project reload) must not yank the
        // input out from under the user.
        std::string renaming_sid;
        std::string rename_text;
        for (size_t k = 0; k < st.projects[at].sessions.size(); ++k) {
          const ProjectCard::SessionRow& old = st.projects[at].sessions[k];
          if (old.renaming) {
            renaming_sid = old.sid;
            rename_text = old.rename_text;
          }
        }
        for (size_t k = 0; k < rows.size() && !renaming_sid.empty(); ++k) {
          if (rows[k].sid == renaming_sid) {
            rows[k].renaming = true;
            rows[k].rename_text = rename_text;
          }
        }
        st.projects[at].sessions = rows;
        st.projects[at].session_count = static_cast<int>(rows.size());
        st.projects[at].sessions_loaded = true;
      }
    });
  });
}

// Re-read every project's session rows (the source of the dots).
//
// Called from pump() only, and only when something that changes a dot happened.
// It deliberately does NOT reload the project list: pids and paths cannot change
// from a turn or a terminal, and re-fetching them would also rebuild the cards
// the user may be looking at.
void UiApp::refresh_session_rows() {
  for (size_t i = 0; i < st_.projects.size(); ++i) load_sessions(i);
}

// Re-read the 操作记录 (systemOps) list for the open session.
//
// The panel was filled once, when the session was opened, and never again: with
// the panel visible you could change permission/model/etc. and watch nothing
// appear. pump() calls this while the ops panel is the ACTIVE one, at a coarse
// interval - it is a log, not a live stream.
void UiApp::refresh_session_ops() {
  std::string sid = active_sid();
  if (sid.empty() || !backend_) return;
  call_async("session.info", Json{{"sid", sid}}, [this, sid](const BackendResult& r) {
    if (!r.ok) return;
    if (st_.active_tab != sid) return;  // another tab is in front now
    std::vector<AppState::OpRow> ops;
    if (r.data.contains("systemOps") && r.data["systemOps"].is_array()) {
      const Json& so = r.data["systemOps"];
      for (size_t i = 0; i < so.size(); ++i) {
        AppState::OpRow o;
        o.op = jsonutil::get<std::string>(so[i], "op", "");
        o.detail = so[i].dump();
        ops.push_back(o);
      }
    }
    // Same list twice: skip the repaint (this runs on a timer).
    if (ops.size() == st_.session_ops.size()) {
      bool same = true;
      for (size_t i = 0; i < ops.size(); ++i) {
        if (ops[i].op != st_.session_ops[i].op ||
            ops[i].detail != st_.session_ops[i].detail) {
          same = false;
          break;
        }
      }
      if (same) return;
    }
    update([&](AppState& s) { s.session_ops = ops; });
  });
}

// The ACTIVE session's row, with the UI's live state taking precedence.
//
// The list is a snapshot from the backend (up to a second old), while
// `turn_running` / `terminals` change on the event that CAUSED them. Using the
// snapshot for the active row made the dot lag visibly right where the user is
// looking; this override makes it immediate, and the refresh catches the rest.
ProjectCard::SessionRow UiApp::live_session_row(ProjectCard::SessionRow row) const {
  if (row.sid.empty() || row.sid != st_.active_tab) return row;
  // LIVE states can only ADD information, never erase a backend fact. The old
  // `row.running = st_.turn_running` overwrote "the backend says this session is
  // running" with a UI-local flag that is false when the turn was started before
  // this view existed (opening a running session from the project list made its
  // 运行中 dot disappear - pure coupling, as the user put it).
  if (st_.turn_running || st_.auto_round > 0) row.running = true;
  if (st_.auto_round > 0) row.auto_round = st_.auto_round;
  // Terminal count from the LIVE list: opening one shows immediately, and a
  // closed one stops counting even before the next refresh. Count only what the
  // list can actually show: an unlabelled model `terminal_exec` is a tool result
  // (`terminal.list` prunes it), so counting its output event made the badge say
  // 13 while the drawer held 4.
  int running_terms = 0;
  for (size_t i = 0; i < st_.terminals.size(); ++i) {
    const TermItem& t = st_.terminals[i];
    if (t.status != "running") continue;
    // Background model terminals count even unlabelled: they are real processes
    // the drawer can open. Foreground commands are tool results unless marked.
    bool visible = t.kind == "user" || t.kind == "model-bg" ||
                   !t.label.empty();
    if (visible) ++running_terms;
  }
  // Live state can ADD to the backend snapshot, never erase it: before the
  // drawer has been opened `st_.terminals` is empty, and overwriting the count
  // with 0 hid a running background terminal from the session dot.
  if (running_terms > row.terminal_count) row.terminal_count = running_terms;
  // An interrupted turn is a failure the list cannot know about yet.
  //
  // BUT these two flags are STICKY: `interrupted` stays true until the next send
  // clears it, and `suspended` until the loop resumes. Overwriting `running` with
  // them was the "明明还在跑却显示已完成": once a session had been interrupted,
  // every later turn still looked finished (blue dot + idle composer) while the
  // backend was running it. This is exactly what the comment above forbids -
  // live state may ADD information, never erase a backend fact.
  if (row.running) return row;
  if (st_.interrupted && !st_.interrupt_reason.empty()) {
    row.last_error = st_.interrupt_reason;
  }
  return row;
  return row;
}

// The dot for one session row.
//
// Two rules on top of the raw snapshot:
//   * the active session reads the LIVE state (see live_session_row);
//   * "已完成 / 失败" means NEWS since you last looked. The backend's loopState
//     stays "turnDone" forever after a turn, so the blue dot used to be permanent
//     - it survived opening the session AND switching tabs ("可查看了不会消失").
// (session_dot is defined further down with the other home builders.)
H session_dot(const std::string& loop_state, const std::string& last_error,
              bool running, int terminal_count, int auto_round);
H UiApp::dot_for(const ProjectCard::SessionRow& row) const {
  ProjectCard::SessionRow r = live_session_row(row);
  if (!r.running && !r.auto_round && !r.loop_state.empty() &&
      r.loop_state != "waiting") {
    std::map<std::string, int64_t>::const_iterator it =
        session_seen_ms_.find(r.sid);
    if (it != session_seen_ms_.end() && r.updated_ms <= it->second) {
      r.loop_state = "idle";
      r.last_error.clear();
    }
  }
  return session_dot(r.loop_state, r.last_error, r.running, r.terminal_count,
                     r.auto_round);
}

void UiApp::load_usage() {
  // The filter is real: a provider scope and a time range both narrow the query,
  // so the numbers on the page are the numbers that were asked for.
  Json filter = Json::object();
  if (!st_.usage_scope.empty()) filter["provider"] = st_.usage_scope;
  static const int kDays[4] = {1, 7, 30, 0};
  int days = kDays[st_.usage_range < 0 || st_.usage_range > 3 ? 1 : st_.usage_range];
  if (days > 0) {
    int64_t now = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    filter["from"] = now - static_cast<int64_t>(days) * 86400 * 1000;
  }
  call_async("usage.query", Json{{"filter", filter}}, [this](const BackendResult& r) {
    if (!r.ok) return;
    update([&](AppState& s) {
      s.usage = r.data;
      s.usage_loaded = true;
    });
  });
}

// Balance / credit per provider.
//
// Every vendor that exposes one uses a DIFFERENT private endpoint, so the backend
// probes by the configured endpoint and reports one row per provider: the number,
// or why there is none ("不支持" / "获取失败：HTTP 401"). The UI never invents a 0.
void UiApp::load_balances(bool force) {
  if (!backend_ || st_.balances_loading) return;
  int64_t now = now_ms();
  if (st_.balances_at > 0) {
    int64_t since = now - st_.balances_at;
    // "Refresh after every turn" must not become "hammer the vendor": a run of
    // short turns would fire one request per provider each time. The floor is
    // short enough that a normal turn always refreshes.
    if (!force && since < 30000) return;
    if (force && since < 8000) return;
  }
  update([&](AppState& s) { s.balances_loading = true; });
  call_async("provider.balances", Json::object(), [this](const BackendResult& r) {
    std::vector<AppState::BalanceRow> rows;
    if (r.ok && r.data.contains("providers") && r.data["providers"].is_array()) {
      const Json& arr = r.data["providers"];
      for (size_t i = 0; i < arr.size(); ++i) {
        AppState::BalanceRow row;
        row.pid = jsonutil::get<std::string>(arr[i], "pid", "");
        row.name = jsonutil::get<std::string>(arr[i], "name", "");
        row.endpoint = jsonutil::get<std::string>(arr[i], "endpoint", "");
        row.status = jsonutil::get<std::string>(arr[i], "status", "failed");
        row.currency = jsonutil::get<std::string>(arr[i], "currency", "");
        row.balance = jsonutil::get<std::string>(arr[i], "balance", "");
        row.used = jsonutil::get<std::string>(arr[i], "used", "");
        row.limit = jsonutil::get<std::string>(arr[i], "limit", "");
        row.note = jsonutil::get<std::string>(arr[i], "note", "");
        row.enabled = jsonutil::get<bool>(arr[i], "enabled", true);
        rows.push_back(row);
      }
    }
    update([&](AppState& s) {
      s.balances = rows;
      s.balances_loading = false;
      s.balances_at = now_ms();
    });
  }, true);  // the balance panel renders its own failed state
}

// Per-session usage: the side panel's "context level / cache / this turn's cost
// / this session's cost". Every number is a FACT the provider reported:
//   * context level = the LAST request's prompt tokens / the model's context
//     window (from /models, or the model settings when the API does not say).
//     No estimate from the model name - a made-up denominator is worse than
//     showing nothing.
//   * cache hit = cached prompt tokens / prompt tokens, over the rows that
//     actually reported a cache field. -1 (not 0) when nobody reported one.
//   * cost / tokens = the usage rows recorded for this session.
void UiApp::load_session_usage(const std::string& sid) {
  if (sid.empty()) return;
  // Ask with the session's OWN current model/provider. Without them the backend
  // resolved the window from the last usage row - i.e. from the model that
  // served the PREVIOUS turn, which after a switch is a different provider's
  // capacity ("切换供应商…上下文还算的是前面的").
  const SessionView& sv = views_.get_or_create(sid);
  std::string ctx_model = sv.model;
  std::string ctx_provider = sv.model_provider;
  if (sid == st_.active_tab) {
    ctx_model = st_.model;
    ctx_provider = st_.model_provider;
  }
  call_async("usage.session",
             Json{{"sid", sid}, {"model", ctx_model}, {"provider", ctx_provider}},
             [this, sid](const BackendResult& r) {
    if (!r.ok) return;
    int64_t in = jsonutil::get_int(r.data, "totalIn", 0);
    int64_t out = jsonutil::get_int(r.data, "totalOut", 0);
    // One request's cache figures, not the session sum (see usage_query).
    int64_t cache = jsonutil::get_int(r.data, "cacheHitCached", 0);
    double cost = jsonutil::get_number(r.data, "totalCost", 0.0);
    std::string kind = jsonutil::get<std::string>(r.data, "costKind", "unknown");
    int64_t calls = jsonutil::get_int(r.data, "calls", 0);
    int64_t last_in = jsonutil::get_int(r.data, "lastIn", 0);
    int64_t window = jsonutil::get_int(r.data, "contextWindow", 0);
    double cache_hit = jsonutil::get_number(r.data, "cacheHit", -1.0);
    bool cache_reported = jsonutil::get<bool>(r.data, "cacheReported", false);
    int pct = -1;
    if (window > 0 && last_in > 0) {
      pct = static_cast<int>((last_in * 100) / window);
      // A real but tiny usage (a few thousand tokens in a 1M window) rounds to 0,
      // which reads the same as "not computed". Keep it visibly non-zero.
      if (pct <= 0) pct = 1;
      if (pct > 100) pct = 100;
    }
    int cache_pct = -1;
    if (cache_reported && cache_hit >= 0.0) {
      cache_pct = static_cast<int>(cache_hit * 100.0 + 0.5);
      if (cache_pct < 0) cache_pct = 0;
      if (cache_pct > 100) cache_pct = 100;
    }
    std::string cost_text;
    if (kind == "money") {
      char buf[32];
      std::snprintf(buf, sizeof(buf), "¥%.2f", cost);
      cost_text = buf;
    } else if (kind == "quota") {
      // Quota providers report cost 0 inside the plan: "¥0.00" would claim the
      // session was free.
      cost_text = tr("套餐内") + " · " + itos(static_cast<int>(calls)) + tr(" 次");
    } else if (calls > 0) {
      // The provider reports tokens but no money. Showing a number computed from
      // list prices would look like a bill and be wrong (discounts, cache rates,
      // price changes), so this stays "unknown" and the token counts are shown
      // separately for anyone who wants to do the arithmetic.
      cost_text = tr("未知") + " · " + itos(static_cast<int>(calls)) + tr(" 次");
    }

    // This turn: the rows recorded since the current turn started. The panel
    // already knows the start time of the live turn, so the split is computed
    // from the recent tail instead of costing another backend round trip.
    int64_t turn_started = 0;
    {
      const SessionView& v = views_.get_or_create(sid);
      if (!v.messages.empty()) {
        turn_started = v.messages.back().started_at;
        if (turn_started <= 0) turn_started = v.messages.back().ended_at;
      }
    }
    int64_t t_in = 0, t_out = 0;
    double t_cost = 0.0;
    std::string t_kind;
    bool has_turn = false;
    if (r.data.contains("recent") && r.data["recent"].is_array()) {
      for (auto& row : r.data["recent"]) {
        int64_t ts = jsonutil::get_int(row, "ts", 0);
        if (turn_started > 0 && ts < turn_started) continue;
        has_turn = true;
        t_in += jsonutil::get_int(row, "in", 0);
        t_out += jsonutil::get_int(row, "out", 0);
        t_cost += jsonutil::get_number(row, "cost", 0.0);
        std::string k = jsonutil::get<std::string>(row, "costKind", "unknown");
        if (t_kind.empty()) t_kind = k;
        else if (k == "money") t_kind = "money";
      }
    }
    int64_t turn_micros = has_turn ? static_cast<int64_t>(t_cost * 1000000.0) : -1;
    bool turn_known = has_turn;

    update([&](AppState& s) {
      // The reply belongs to `sid`; do not paint it onto a different session
      // that the user switched to while the request was in flight.
      SessionView& v = views_.get_or_create(sid);
      if (s.active_tab != sid) {
        v.context_pct = pct;
        v.context_tokens = last_in;
        v.context_window = window;
        v.cache_hit_pct = cache_pct;
        v.session_cache_tokens = cache;
        v.cache_reported = cache_reported;
        v.session_cost_kind = kind;
        v.usage_calls = calls;
        v.session_cost = cost_text;
        v.session_tokens_in = in;
        v.session_tokens_out = out;
        v.session_usage_loaded = true;
        v.turn_cost_micros = turn_micros;
        v.turn_in = turn_known ? t_in : -1;
        v.turn_out = turn_known ? t_out : -1;
        v.turn_cost_kind = t_kind;
        return;
      }
      s.context_pct = pct;
      s.context_tokens = last_in;
      s.context_window = window;
      s.cache_hit_pct = cache_pct;
      s.session_cache_tokens = cache;
      s.cache_reported = cache_reported;
      s.session_cost_kind = kind;
      s.usage_calls = calls;
      s.session_cost = cost_text;
      s.session_tokens_in = in;
      s.session_tokens_out = out;
      s.session_usage_loaded = true;
      s.turn_cost_micros = turn_micros;
      s.turn_in = turn_known ? t_in : -1;
      s.turn_out = turn_known ? t_out : -1;
      s.turn_cost_kind = t_kind;
    });
  }, true);  // passive: the usage panel shows "—" when data is unavailable
}
void UiApp::attach_live_turn(const std::string& sid) {
  if (sid.empty()) return;
  call_async("session.liveTurn", Json{{"sid", sid}},
             [this, sid](const BackendResult& r) {
    if (!r.ok) return;
    bool running = jsonutil::get<bool>(r.data, "running", false);
    bool crashed = jsonutil::get<bool>(r.data, "crashed", false);
    std::string text = jsonutil::get<std::string>(r.data, "text", "");
    std::string thinking = jsonutil::get<std::string>(r.data, "thinking", "");
    std::vector<comp::ChatMsg::ThinkBlock> live_thoughts;
    if (r.data.contains("thoughts") && r.data["thoughts"].is_array()) {
      for (auto& th : r.data["thoughts"]) {
        if (!th.is_object()) continue;
        comp::ChatMsg::ThinkBlock b;
        b.text = jsonutil::get<std::string>(th, "text", "");
        if (comp::text_is_blank(b.text)) continue;
        b.after = static_cast<size_t>(jsonutil::get_int(th, "after", 0));
        b.open = jsonutil::get<bool>(th, "open", true);
        b.streaming = jsonutil::get<bool>(th, "streaming", false);
        b.rev = next_msg_rev_++;
        live_thoughts.push_back(b);
      }
    }
    std::string user_text = jsonutil::get<std::string>(r.data, "userText", "");
    int auto_round = static_cast<int>(jsonutil::get_int(r.data, "autoRound", 0));
    int64_t started = jsonutil::get_int(r.data, "startedAt", 0);
    // Narration from completed rounds travels with the live snapshot so a tab
    // reopened mid-turn still shows it in the WORK LOG, not concatenated into
    // the answer. Without this, switching pages turned thinking into output.
    std::vector<std::string> interim;
    std::vector<size_t> interim_after;
    Json live_tools = r.data.contains("tools") && r.data["tools"].is_array()
                          ? r.data["tools"] : Json::array();
    if (r.data.contains("interim") && r.data["interim"].is_array()) {
      const Json& arr = r.data["interim"];
      for (size_t i = 0; i < arr.size(); ++i) {
        if (arr[i].is_string()) interim.push_back(arr[i].get<std::string>());
      }
    }
    if (r.data.contains("interimAfter") && r.data["interimAfter"].is_array()) {
      const Json& arr = r.data["interimAfter"];
      for (size_t i = 0; i < arr.size(); ++i) {
        interim_after.push_back(static_cast<size_t>(
            arr[i].is_number() ? arr[i].get<int64_t>() : 0));
      }
    }
    // A crashed turn is shown as a FINISHED message (nobody is writing it any
    // more) plus the user's question when the transcript does not have it. The
    // process died mid-turn, so the answer exists only in this snapshot.
    if (!running && !crashed) return;
    if (st_.active_tab != sid) return;
    auto apply_live = [&](comp::ChatMsg* a) {
      a->text = text;   // current round only; narration is in `interim`
      a->thinking = thinking;
      if (!thinking.empty()) a->thinking_open = true;
      a->thoughts = live_thoughts;
      a->interim = interim;
      a->interim_after = interim_after;
      // Rebuild the running turn's tool rows. They live only in the loop's
      // memory until the turn persists, so a tab switch used to lose them.
      a->tools.clear();
      for (size_t i = 0; i < live_tools.size(); ++i) {
        const Json& t = live_tools[i];
        if (!t.is_object()) continue;
        comp::ToolBlock tb;
        tb.name = jsonutil::get<std::string>(t, "name", "");
        tb.detail = jsonutil::get<std::string>(t, "detail", "");
        tb.ok = jsonutil::get<bool>(t, "ok", true);
        Json targs = t.contains("args") ? t["args"] : Json::object();
        tb.summary = tool_display_summary(tb.name, targs, tb.detail, tb.ok);
        tb.running = false;
        tb.subagent_id = jsonutil::get<std::string>(t, "subagentId", "");
        if (t.contains("args") && t["args"].is_object() && !t["args"].empty()) {
          tb.input = cut_display(dump_safe(t["args"], 2), 6000,
                                 "\n… (输入已截断)");
        }
        tb.rev = next_msg_rev_++;
        if (!tb.name.empty()) a->tools.push_back(tb);
      }
      a->streaming = running;  // a crashed turn is not still being written
      // Do not force a fold the user closed during the turn.
      if (!a->work_touched) a->work_open = running;
      a->started_at = started > 0 ? started : now_ms();
      if (!running) a->ended_at = a->started_at;
      a->now_ms = running ? now_ms() : 0;
      a->rev = next_msg_rev_++;
    };
    update([&](AppState& s) {
      // The question itself may be missing: a crashed turn's user message was
      // written at turn start, but a crash BEFORE that (or a cleared snapshot)
      // leaves nothing. Do not duplicate it when it is already there.
      const bool internal_compaction =
          user_text.rfind("[Earlier conversation was compacted]", 0) == 0 ||
          user_text.rfind("[Key points]", 0) == 0 ||
          user_text.rfind("[Short view:", 0) == 0;
      bool have_user = false;
      if (!user_text.empty() && !internal_compaction) {
        for (size_t i = 0; i < s.messages.size(); ++i) {
          if (s.messages[i].role == "user" && s.messages[i].text == user_text) {
            have_user = true;
            break;
          }
        }
        // An AUTO round is stored as a user turn but renders as a SYSTEM
        // divider. NEVER show the raw "SYSTEM: continue" prompt as a user
        // bubble: if there is no divider yet, create the marker instead.
        const bool system_nudge = user_text.compare(0, 7, "SYSTEM:") == 0;
        if (!have_user && system_nudge) {
          bool marker_at_end = !s.messages.empty() &&
                               s.messages.back().role == "system";
          if (!marker_at_end) {
            comp::ChatMsg sys;
            sys.role = "system";
            sys.text = auto_round > 0
                           ? tr("自动继续 · 第 ") + itos(auto_round) + tr(" 轮")
                           : tr("自动继续");
            sys.rev = next_msg_rev_++;
            sys.uid = next_live_uid_++;
            s.messages.push_back(sys);
          }
          have_user = true;
        }
        if (!have_user) {
          comp::ChatMsg u;
          u.role = "user";
          u.text = user_text;
          u.rev = next_msg_rev_++;
          u.uid = next_live_uid_++;
          s.messages.push_back(u);
        }
      }
      // Only append if the transcript does not already end with this streaming
      // message (a turn.done may have landed between the request and the reply).
      if (!s.messages.empty() && s.messages.back().role == "assistant" &&
          s.messages.back().streaming) {
        apply_live(&s.messages.back());
        return;
      }
      comp::ChatMsg a;
      a.role = "assistant";
      a.uid = next_live_uid_++;
      apply_live(&a);
      s.messages.push_back(a);
    });
    if (crashed) {
      toast(tr("检测到上次运行中断的回合，已恢复已产生的内容"));
    }
    render();
    follow_history_if_pinned();
  });
}

bool UiApp::ui_remote() const {
  // An empty host means a native window (no page origin): local. A non-loopback
  // host means this UI was opened from another machine over the LAN.
  std::string h = dom_.location_host();
  if (h.empty()) return false;
  return !(h == "127.0.0.1" || h == "localhost" || h == "::1" || h == "[::1]");
}

void UiApp::load_plans(bool force) {
  if (!backend_) return;
  if (st_.plans_loaded && !force) return;
  st_.plan_remote = ui_remote();
  call_async("plan.list", Json::object(), [this](const BackendResult& r) {
    if (!r.ok) return;
    st_.plan_catalog = r.data.contains("providers") && r.data["providers"].is_array()
                           ? r.data["providers"] : Json::array();
    st_.plan_connections =
        r.data.contains("connections") && r.data["connections"].is_array()
            ? r.data["connections"] : Json::array();
    st_.plans_loaded = true;
    render();
  }, true);
}

void UiApp::start_plan(const std::string& provider) {
  if (provider.empty()) return;
  if (ui_remote()) {
    toast(tr("远程连接不能添加套餐：授权回调需要在本机浏览器完成"));
    return;
  }
  update([&](AppState& s) {
    s.plan_modal_open = true;
    s.plan_provider = provider;
    s.plan_flow.clear();
    s.plan_url.clear();
    s.plan_status = "starting";
    s.plan_error.clear();
    s.plan_key_draft.clear();
    s.plan_code_draft.clear();
    s.plan_key_mode = false;
  });
  call_async("plan.start", Json{{"provider", provider}, {"remote", false}},
             [this, provider](const BackendResult& r) {
    if (!r.ok) {
      update([&](AppState& s) {
        s.plan_status = "error";
        s.plan_error = r.message;
      });
      return;
    }
    std::string url = jsonutil::get<std::string>(r.data, "url", "");
    std::string flow = jsonutil::get<std::string>(r.data, "flowId", "");
    update([&](AppState& s) {
      s.plan_url = url;
      s.plan_flow = flow;
      s.plan_status = "pending";
      s.plan_error.clear();
    });
    if (!url.empty()) dom_.open_url(url);
    poll_plan_flow();
  });
}

void UiApp::add_plan_key(const std::string& provider, const std::string& key,
                         const std::string& region) {
  if (provider.empty() || key.empty()) return;
  if (ui_remote()) {
    toast(tr("远程连接不能添加套餐"));
    return;
  }
  call_async("plan.addKey", Json{{"provider", provider}, {"key", key},
                                 {"region", region}, {"remote", false}},
             [this](const BackendResult& r) {
    if (!r.ok) {
      update([&](AppState& s) { s.plan_error = r.message; s.plan_status = "error"; });
      return;
    }
    std::string cid = jsonutil::get<std::string>(
        r.data.contains("connection") ? r.data["connection"] : Json::object(), "id", "");
    update([&](AppState& s) {
      s.plan_modal_open = false;
      s.plan_flow.clear();
      s.plan_status.clear();
    });
    toast(tr("套餐已连接"));
    load_plans(true);
    load_providers();
    if (!cid.empty()) refresh_plan_usage(cid);
  });
}

void UiApp::poll_plan_flow() {
  if (plan_poll_inflight_) return;
  if (!st_.plan_modal_open || st_.plan_flow.empty()) return;
  plan_poll_inflight_ = true;
  const std::string flow = st_.plan_flow;
  call_async("plan.poll", Json{{"flowId", flow}}, [this, flow](const BackendResult& r) {
    plan_poll_inflight_ = false;
    if (!st_.plan_modal_open || st_.plan_flow != flow) return;
    std::string status = r.ok ? jsonutil::get<std::string>(r.data, "status", "pending")
                              : "error";
    if (!r.ok) {
      update([&](AppState& s) {
        s.plan_status = "error";
        s.plan_error = r.message;
      });
      return;
    }
    if (status == "ready") {
      std::string cid = jsonutil::get<std::string>(
          r.data.contains("connection") ? r.data["connection"] : Json::object(), "id", "");
      update([&](AppState& s) {
        s.plan_modal_open = false;
        s.plan_flow.clear();
        s.plan_status.clear();
      });
      toast(tr("套餐已连接"));
      load_plans(true);
      load_providers();
      if (!cid.empty()) refresh_plan_usage(cid);
      return;
    }
    if (status == "error") {
      update([&](AppState& s) {
        s.plan_status = "error";
        s.plan_error = jsonutil::get<std::string>(r.data, "error", tr("授权失败"));
      });
      return;
    }
    dom_.schedule(900, [this]() { poll_plan_flow(); });
  }, true);
}

void UiApp::verify_plan() {
  if (st_.plan_flow.empty()) return;
  if (!st_.plan_code_draft.empty()) {
    complete_plan_code();
    return;
  }
  plan_poll_inflight_ = false;
  poll_plan_flow();
}

void UiApp::complete_plan_code() {
  if (st_.plan_flow.empty() || st_.plan_code_draft.empty()) return;
  const std::string code = st_.plan_code_draft;
  call_async("plan.complete",
             Json{{"flowId", st_.plan_flow}, {"code", code}, {"state", ""}},
             [this](const BackendResult& r) {
    if (!r.ok) {
      update([&](AppState& s) {
        s.plan_status = "error";
        s.plan_error = r.message;
      });
      return;
    }
    std::string cid = jsonutil::get<std::string>(
        r.data.contains("connection") ? r.data["connection"] : Json::object(), "id", "");
    update([&](AppState& s) {
      s.plan_modal_open = false;
      s.plan_flow.clear();
      s.plan_status.clear();
      s.plan_code_draft.clear();
    });
    toast(tr("套餐已连接"));
    load_plans(true);
    load_providers();
    if (!cid.empty()) refresh_plan_usage(cid);
  });
}

void UiApp::close_plan_modal() {
  if (!st_.plan_flow.empty()) {
    call_async("plan.cancel", Json{{"flowId", st_.plan_flow}}, nullptr, true);
  }
  update([&](AppState& s) {
    s.plan_modal_open = false;
    s.plan_flow.clear();
    s.plan_url.clear();
    s.plan_status.clear();
    s.plan_error.clear();
    s.plan_key_draft.clear();
    s.plan_code_draft.clear();
  });
}

void UiApp::refresh_plan_usage(const std::string& connection_id) {
  if (st_.plan_usage_loading) return;
  st_.plan_usage_loading = true;
  render();
  call_async("plan.usage", Json{{"connectionId", connection_id}}, [this](const BackendResult& r) {
    st_.plan_usage_loading = false;
    if (!r.ok) {
      toast(tr("额度刷新失败：") + r.message);
      render();
      return;
    }
    load_plans(true);
    render();
  }, true);
}

// A reset grant restarts the 5h/week window immediately. It is destructive on
// the provider side (a consumed grant is gone), so ask first.
void UiApp::reset_plan_credit(const std::string& connection_id) {
  if (connection_id.empty()) return;
  update([&](AppState& s) {
    s.confirm_kind = "plan-reset";
    s.confirm_id = connection_id;
    s.confirm_arg.clear();
    s.confirm_text = tr("使用一次重置额度？这会立即重置该套餐的限额窗口，已用次数不会退回。");
  });
}

void UiApp::apply_plan_reset(const std::string& connection_id) {
  if (connection_id.empty()) return;
  call_async("plan.reset", Json{{"connectionId", connection_id}},
             [this](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("重置失败：") + r.message);
      return;
    }
    std::string msg = jsonutil::get<std::string>(r.data, "message", "");
    toast(msg.empty() ? tr("额度已重置") : msg);
    load_plans(true);
    load_providers();
  }, true);
}

VNodePtr UiApp::build_plan_box() {
  // Recomputed here, not only after the async list: the first paint on a remote
  // page must not briefly offer a login that cannot complete.
  st_.plan_remote = ui_remote();
  H section = el("div", "plan-section");
  H head = el("div", "plan-section-head");
  H titles = el("div", "plan-title-box");
  titles.add(el("div", "plan-section-title").text(tr("已连接的套餐")));
  titles.add(el("div", "plan-section-sub dim").text(
      st_.plan_remote
          ? tr("远程连接不能添加套餐：授权回调需要在本机浏览器完成")
          : tr("这些套餐已加入供应商列表；额度可随时刷新。")));
  head.add(titles);
  head.add(el("span", "grow"));
  if (st_.plan_usage_loading) {
    head.add(el("span", "plan-loading dim").text(tr("刷新额度中…")));
  }
  head.add(comp::icon_button("rotate", tr("刷新额度"), [this](const std::string&) {
    refresh_plan_usage();
  }));
  section.add(head);

  // Reset times come as ISO strings (Claude/Gemini) or epoch ms (Codex/GLM).
  auto reset_label = [](const Json& q) -> std::string {
    if (!q.is_object() || !q.contains("resetAt")) return std::string();
    const Json& v = q["resetAt"];
    int64_t ms = 0;
    if (v.is_number()) {
      ms = v.get<int64_t>();
      // Codex reports seconds; normalize so the label is not 1970.
      if (ms > 0 && ms < 100000000000LL) ms *= 1000;
    } else if (v.is_string()) {
      const std::string s = v.get<std::string>();
      if (s.size() >= 16) {
        std::string out = s.substr(5, 11);
        if (out.size() == 11 && out[5] == 'T') out[5] = ' ';
        return out;
      }
      return s;
    }
    if (ms <= 0) return std::string();
    time_t t = static_cast<time_t>(ms / 1000);
    struct tm* g = localtime(&t);
    if (!g) return std::string();
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d-%02d %02d:%02d", g->tm_mon + 1,
                  g->tm_mday, g->tm_hour, g->tm_min);
    return std::string(buf);
  };

  H grid = el("div", "plan-grid");
  const Json& conns = st_.plan_connections;
  for (size_t i = 0; i < st_.plan_catalog.size(); ++i) {
    const Json& p = st_.plan_catalog[i];
    std::string pid = jsonutil::get<std::string>(p, "id", "");
    if (pid.empty()) continue;
    std::string name = jsonutil::get<std::string>(p, "name", pid);
    std::string auth = jsonutil::get<std::string>(p, "auth", "");
    Json conn = Json::object();
    for (size_t k = 0; k < conns.size(); ++k) {
      if (jsonutil::get<std::string>(conns[k], "provider", "") == pid) {
        conn = conns[k];
        break;
      }
    }
    const bool connected = conn.is_object() && !conn.empty();
    const std::string cid = jsonutil::get<std::string>(conn, "id", "");
    // Unconnected plans are creation OPTIONS and now live in the same grid as
    // the API templates (see build_settings). This box is only the summary of
    // connections that already exist.
    if (!connected) continue;
    H card = el("div", connected ? "plan-tile connected" : "plan-tile");
    card.attr("title", connected ? tr("已连接；可刷新/断开") : tr("点击连接此套餐"));
    // Clicking the tile performs the same action as its primary button.
    if (!connected) {
      card.on(EventKind::kClick, [this, pid, auth](const std::string&) {
        if (ui_remote()) {
          toast(tr("远程连接不能添加套餐"));
          return;
        }
        if (auth == "apikey") {
          update([&](AppState& s) {
            s.plan_modal_open = true;
            s.plan_key_mode = true;
            s.plan_provider = pid;
            s.plan_status.clear();
            s.plan_error.clear();
            s.plan_key_draft.clear();
            s.plan_region = "intl";
          });
        } else {
          start_plan(pid);
        }
      });
    }

    H top = el("div", "plan-tile-top");
    H mark = el("div", "plan-mark");
    std::string brand = plan_brand(pid);
    if (!brand.empty()) {
      mark.add(comp::model_icon(brand, name, "mi-lg"));
    } else {
      size_t n = first_utf8_len(name);
      mark.text(n > 0 ? name.substr(0, n) : "?");
    }
    top.add(mark);
    H names = el("div", "plan-tile-names");
    names.add(el("div", "plan-tile-name").text(name));
    names.add(el("div", "plan-tile-kind dim").text(
        auth == "apikey" ? tr("订阅 API Key") : (auth == "poll" ? tr("OAuth 轮询") : tr("OAuth"))));
    top.add(names);
    if (connected) {
      top.add(comp::badge(tr("已连接")));
    } else {
      top.add(el("span", "plan-off dim").text(tr("未连接")));
    }
    card.add(top);

    if (connected) {
      const Json& u = conn.contains("usage") ? conn["usage"] : Json::object();
      std::string plan = jsonutil::get<std::string>(u, "plan",
                          jsonutil::get<std::string>(conn, "plan", ""));
      if (!plan.empty()) {
        H line = el("div", "plan-plan-line");
        line.add(el("span", "plan-label dim").text(tr("套餐")));
        line.add(el("span", "plan-value").text(plan));
        card.add(line);
      }
      const Json& qs = u.contains("quotas") ? u["quotas"] : Json::array();
      if (qs.is_array() && !qs.empty()) {
        H bars = el("div", "plan-bars");
        for (size_t k = 0; k < qs.size(); ++k) {
          std::string key = jsonutil::get<std::string>(qs[k], "key", "");
          double remain = jsonutil::get_number(qs[k], "remaining", 0);
          double used = jsonutil::get_number(qs[k], "used", 0);
          if (remain < 0) remain = 0;
          if (remain > 100) remain = 100;
          H bar = el("div", "pq");
          H pl = el("div", "pq-line");
          pl.add(el("span", "pq-key").text(key));
          pl.add(el("span", "pq-val").text(
              itos(static_cast<int>(remain)) + tr("% 剩余")));
          std::string reset = reset_label(qs[k]);
          if (!reset.empty()) pl.add(el("span", "pq-reset dim").text(
              tr("· 重置 ") + reset));
          bar.add(pl);
          H track = el("div", "pq-track");
          H fill = el("div", remain <= 0.01 ? "pq-fill empty" : "pq-fill");
          fill.style("width", itos(static_cast<int>(remain)) + "%");
          track.add(fill);
          bar.add(track);
          bar.attr("title", tr("已用 ") + itos(static_cast<int>(used)) + "%");
          bars.add(bar);
        }
        card.add(bars);
      } else {
        std::string err = jsonutil::get<std::string>(u, "error", "");
        if (err == "quota API is not available for this plan") {
          err = tr("该套餐没有公开的额度接口，请在官网控制台查看用量");
        } else if (err == "not connected") {
          err = tr("连接已失效，请重新登录");
        } else if (!err.empty()) {
          err = tr("额度读取失败：") + err;
        }
        card.add(el("div", "plan-quota-note dim").text(
            err.empty() ? tr("额度：尚未读取，点右上角刷新") : err));
      }
      // Paid plans hand out a few "reset the 5h/week window" grants.
      const Json& rc = u.contains("resetCredits") ? u["resetCredits"] : Json::object();
      int reset_count = static_cast<int>(jsonutil::get_int(rc, "availableCount", 0));
      if (reset_count > 0) {
        H rr = el("div", "plan-reset");
        rr.add(el("span", "plan-reset-badge").text(
            tr("可用重置 ") + itos(reset_count) + tr(" 次")));
        rr.add(comp::button(tr("使用重置"), [this, cid](const std::string&) {
          reset_plan_credit(cid);
        }, "ghost"));
        card.add(rr);
      }
      H foot = el("div", "plan-tile-foot");
      if (pid == "glm" || auth == "apikey") {
        foot.add(comp::button(tr("更换密钥"), [this, pid](const std::string&) {
          if (ui_remote()) {
            toast(tr("远程连接不能添加套餐"));
            return;
          }
          update([&](AppState& s) {
            s.plan_modal_open = true;
            s.plan_key_mode = true;
            s.plan_provider = pid;
            s.plan_status.clear();
            s.plan_error.clear();
            s.plan_key_draft.clear();
            s.plan_region = "intl";
          });
        }, "ghost"));
      }
      if (auth != "apikey") {
        foot.add(comp::button(tr("重新登录"), [this, pid](const std::string&) {
          start_plan(pid);
        }, "ghost"));
      }
      foot.add(comp::button(tr("断开"), [this, cid](const std::string&) {
        if (cid.empty()) return;
        call_async("plan.disconnect", Json{{"connectionId", cid}},
                   [this](const BackendResult&) { load_plans(true); load_providers(); },
                   true);
      }, "ghost"));
      card.add(foot);
    } else {
      card.add(el("div", "plan-tile-hint dim").text(
          auth == "apikey"
              ? tr("粘贴官网控制台的套餐 API Key 即可接入")
              : tr("用浏览器登录订阅账号；完成后这里显示 5h / 周额度")));
      H foot = el("div", "plan-tile-foot");
      if (auth == "apikey") {
        H b = comp::button(tr("添加密钥"), [this, pid](const std::string&) {
          if (ui_remote()) {
            toast(tr("远程连接不能添加套餐"));
            return;
          }
          update([&](AppState& s) {
            s.plan_modal_open = true;
            s.plan_key_mode = true;
            s.plan_provider = pid;
            s.plan_status.clear();
            s.plan_error.clear();
            s.plan_key_draft.clear();
            s.plan_region = "intl";
          });
        }, "primary");
        if (st_.plan_remote) b.cls("disabled");
        foot.add(b);
      } else {
        H b = comp::button(tr("连接"), [this, pid](const std::string&) {
          start_plan(pid);
        }, "primary");
        if (st_.plan_remote) {
          b.cls("disabled");
          b.attr("title", tr("远程连接不能添加套餐"));
        }
        foot.add(b);
        if (pid == "glm") {
          foot.add(comp::button(tr("API Key"), [this, pid](const std::string&) {
            if (ui_remote()) {
              toast(tr("远程连接不能添加套餐"));
              return;
            }
            update([&](AppState& s) {
              s.plan_modal_open = true;
              s.plan_key_mode = true;
              s.plan_provider = pid;
              s.plan_status.clear();
              s.plan_error.clear();
              s.plan_key_draft.clear();
              s.plan_region = "intl";
            });
          }, "ghost"));
        }
      }
      card.add(foot);
    }
    grid.add(card);
  }
  if (st_.plan_catalog.empty()) {
    grid.add(el("div", "plan-empty dim").text(tr("正在读取套餐列表…")));
  }
  section.add(grid);
  return section.get();
}

VNodePtr UiApp::build_plan_modal() {
  H back = el("div", "modal-layer");
  back.key("plan-modal-layer");
  back.on(EventKind::kClick, [this](const std::string&) { close_plan_modal(); });
  H box = el("div", "plan-modal");
  box.on(EventKind::kClick, [](const std::string&) {});
  std::string name = st_.plan_provider;
  for (size_t i = 0; i < st_.plan_catalog.size(); ++i) {
    if (jsonutil::get<std::string>(st_.plan_catalog[i], "id", "") == st_.plan_provider) {
      name = jsonutil::get<std::string>(st_.plan_catalog[i], "name", name);
      break;
    }
  }
  box.add(el("div", "plan-modal-title").text(name));
  if (st_.plan_key_mode) {
    box.add(el("div", "field-hint").text(
        tr("粘贴该套餐的订阅 API Key（见官网控制台）；它只保存在本机。")));
    H inp = comp::text_input(st_.plan_key_draft, "API Key", [this](const std::string& v) {
      st_.plan_key_draft = v;
    });
    inp.key("plan-key-input");
    box.add(inp);
    if (st_.plan_provider == "glm") {
      std::vector<std::string> regions;
      regions.push_back(tr("国际站 (z.ai)"));
      regions.push_back(tr("国内站 (bigmodel)"));
      box.add(comp::select(regions, st_.plan_region == "cn" ? 1 : 0,
                           [this](const std::string& v) {
        st_.plan_region = std::atoi(v.c_str()) == 1 ? "cn" : "intl";
      }));
    }
    H acts = el("div", "plan-modal-acts");
    acts.add(comp::button(tr("验证"), [this](const std::string&) {
      add_plan_key(st_.plan_provider, st_.plan_key_draft, st_.plan_region);
    }, "primary"));
    acts.add(comp::button(tr("关闭"), [this](const std::string&) { close_plan_modal(); },
                          "ghost"));
    box.add(acts);
  } else {
    box.add(el("div", "field-hint").text(
        tr("在浏览器完成授权；回调会自动返回。若页面只显示一段代码，请复制到下面点“验证”。")));
    H url = el("input", "text-input plan-url");
    url.attr("type", "text");
    url.attr("value", st_.plan_url);
    url.attr("readonly", "1");
    box.add(url);
    // Manual fallback for providers whose page shows the code instead of
    // redirecting (Claude does this on some browsers).
    H code = comp::text_input(
        st_.plan_code_draft, tr("授权码（页面只显示代码时粘贴到这里）"),
        [this](const std::string& v) { st_.plan_code_draft = v; });
    code.key("plan-code-input");
    box.add(code);
    std::string status = st_.plan_status;
    if (status == "pending" || status == "starting") {
      box.add(el("div", "plan-status dim").text(
          status == "starting" ? tr("正在创建授权…") : tr("等待浏览器授权…")));
    } else if (status == "error") {
      box.add(el("div", "plan-status err").text(st_.plan_error));
    }
    H acts = el("div", "plan-modal-acts");
    acts.add(comp::button(tr("复制"), [this](const std::string&) {
      dom_.copy_text(st_.plan_url);
      toast(tr("已复制授权地址"));
    }, "ghost"));
    acts.add(comp::button(tr("打开"), [this](const std::string&) {
      if (!st_.plan_url.empty()) dom_.open_url(st_.plan_url);
    }, "ghost"));
    acts.add(comp::button(tr("验证"), [this](const std::string&) { verify_plan(); },
                          "primary"));
    acts.add(comp::button(tr("关闭"), [this](const std::string&) { close_plan_modal(); },
                          "ghost"));
    box.add(acts);
  }
  back.add(box);
  return back.get();
}

void UiApp::load_providers() {
  call_async("provider.listProviders", Json::object(), [this](const BackendResult& r) {
    std::vector<AppState::ProviderRow> rows;
    const Json& arr = r.ok ? (r.data.contains("providers") ? r.data["providers"] : r.data)
                           : Json::array();
    if (arr.is_array()) {
      for (size_t i = 0; i < arr.size(); ++i) {
        const Json& p = arr[i];
        AppState::ProviderRow row;
        row.id = jsonutil::get<std::string>(p, "id", "");
        row.name = jsonutil::get<std::string>(p, "name", "");
        row.kind = jsonutil::get<std::string>(p, "kind", "");
        row.endpoint = jsonutil::get<std::string>(p, "baseUrl", "");
        row.enabled = jsonutil::get<bool>(p, "enabled", true);
        row.has_key = jsonutil::get<bool>(p, "hasKey", false);
        rows.push_back(row);
      }
    }
    bool picker_wants_default = false;
    bool want_plans = false;
    std::string select_default;
    update([&](AppState& s) {
      s.providers = rows;
      // set even on failure: the load is render-driven, a retry loop would hang
      s.providers_loaded = true;
      // The model picker can be opened before providers have ever been loaded
      // (a session page, fresh start): it then had no provider to select and
      // showed an empty right pane. Now that the list exists, pick the first
      // one and load its models.
      if (s.model_picker_open && s.model_picker_provider.empty() && !rows.empty()) {
        s.model_picker_provider = rows[0].id;
        s.model_picker_loaded = false;
        picker_wants_default = true;
      }
      // Opening 供应商 with nothing selected showed an empty right pane and made
      // you click the only item in the list. Select the first provider instead;
      // with NO providers at all, open the create wizard - an empty page with a
      // "新增" button somewhere is a dead end.
      if (!s.provider_creating && s.provider_selected.empty() && !rows.empty()) {
        select_default = rows[0].id;
      } else if (!s.provider_creating && s.provider_selected.empty() &&
                 rows.empty() && !provider_auto_opened_) {
        provider_auto_opened_ = true;
        s.provider_creating = true;
        // The create pane shows the subscription cards at its top. This path
        // (no providers yet) is an entry point too, so fetch them here as the
        // 新建 button does.
        want_plans = true;
      }
    });
    if (want_plans) load_plans();
    if (picker_wants_default) load_picker_models(rows[0].id);
    if (!select_default.empty()) select_provider(select_default);
  });
}

void UiApp::load_provider_templates() {
  call_async("provider.templates", Json::object(), [this](const BackendResult& r) {
    std::vector<AppState::ProviderTemplate> rows;
    if (r.ok && r.data.is_array()) {
      for (size_t i = 0; i < r.data.size(); ++i) {
        const Json& t = r.data[i];
        AppState::ProviderTemplate row;
        row.id = jsonutil::get<std::string>(t, "id", "");
        row.name = jsonutil::get<std::string>(t, "name", "");
        row.kind = jsonutil::get<std::string>(t, "kind", "");
        row.base_url = jsonutil::get<std::string>(t, "baseUrl", "");
        row.description = jsonutil::get<std::string>(t, "description", "");
        if (t.contains("headers") && t["headers"].is_object()) {
          const Json& h = t["headers"];
          for (Json::const_iterator it = h.begin(); it != h.end(); ++it) {
            if (it.value().is_string()) {
              row.headers.push_back(
                  std::make_pair(it.key(), it.value().get<std::string>()));
            }
          }
        }
        rows.push_back(row);
      }
    }
    update([&](AppState& s) {
      s.provider_templates = rows;
      s.provider_templates_loaded = true;
    });
  });
}

void UiApp::load_mcp_tools() {
  // In-flight guard: this is called from a BUILD (the explore page needs the
  // list), so without it every render fired another request until the first
  // reply landed - a request storm that starved the event loop and made every
  // click look dead.
  if (mcp_inflight_) return;
  mcp_inflight_ = true;
  call_async("mcp.list", Json::object(), [this](const BackendResult& r) {
    mcp_inflight_ = false;
    std::vector<AppState::McpRow> rows;
    const Json& arr = r.ok && r.data.contains("tools") ? r.data["tools"] : Json::array();
    if (arr.is_array()) {
      for (size_t i = 0; i < arr.size(); ++i) {
        const Json& t = arr[i];
        AppState::McpRow row;
        row.name = jsonutil::get<std::string>(t, "name", "");
        row.dir = jsonutil::get<std::string>(t, "dir", "");
        row.description = jsonutil::get<std::string>(t, "description", "");
        row.kind = jsonutil::get<std::string>(t, "kind", "");
        row.enabled = jsonutil::get<bool>(t, "enabled", true);
        if (t.contains("server") && t["server"].is_object()) {
          const Json& sv = t["server"];
          row.server_command = jsonutil::get<std::string>(sv, "command", "");
          row.server_url = jsonutil::get<std::string>(sv, "url", "");
          if (sv.contains("args") && sv["args"].is_array()) {
            for (size_t k = 0; k < sv["args"].size(); ++k) {
              if (sv["args"][k].is_string()) {
                row.server_args.push_back(sv["args"][k].get<std::string>());
              }
            }
          }
        }
        rows.push_back(row);
      }
    }
    update([&](AppState& s) {
      s.mcp_tools = rows;
      s.mcp_loaded = true;  // render-driven load: stop retrying either way
    });
  });
}

// Workflows: definitions + runs for the active session.
//
// A workflow is a pipeline of steps, each spawning subagents; the panel answers
// "which step is running, which failed, can I retry/skip/steer it". The backend
// already has all of that (workflow.*), so this is a view over it.
void UiApp::load_workflows(const std::string& sid) {
  if (st_.workflows_inflight) return;
  st_.workflows_inflight = true;
  call_async("workflow.list", Json::object(), [this](const BackendResult& r) {
    std::vector<AppState::WorkflowDefRow> defs;
    if (r.ok && r.data.contains("defs") && r.data["defs"].is_array()) {
      const Json& arr = r.data["defs"];
      for (size_t i = 0; i < arr.size(); ++i) {
        AppState::WorkflowDefRow d;
        d.name = jsonutil::get<std::string>(arr[i], "name", "");
        d.description = jsonutil::get<std::string>(arr[i], "description", "");
        if (arr[i].contains("steps") && arr[i]["steps"].is_array()) {
          d.steps = static_cast<int>(arr[i]["steps"].size());
        }
        if (!d.name.empty()) defs.push_back(d);
      }
    }
    update([&](AppState& s) {
      s.workflow_defs = defs;
      s.workflow_defs_loaded = true;
    });
  });
  call_async("workflow.runs", Json{{"sid", sid}},
             [this](const BackendResult& r) {
    std::vector<AppState::WorkflowRunRow> runs;
    if (r.ok && r.data.contains("runs") && r.data["runs"].is_array()) {
      const Json& arr = r.data["runs"];
      for (size_t i = 0; i < arr.size(); ++i) {
        AppState::WorkflowRunRow run;
        run.id = jsonutil::get<std::string>(arr[i], "id", "");
        run.name = jsonutil::get<std::string>(arr[i], "name", "");
        run.state = jsonutil::get<std::string>(arr[i], "state", "");
        if (arr[i].contains("steps") && arr[i]["steps"].is_array()) {
          const Json& steps = arr[i]["steps"];
          for (size_t k = 0; k < steps.size(); ++k) {
            AppState::WorkflowStepRow st;
            st.id = jsonutil::get<std::string>(steps[k], "id", "");
            st.name = jsonutil::get<std::string>(steps[k], "name", "");
            st.state = jsonutil::get<std::string>(steps[k], "state", "pending");
            st.attempts = static_cast<int>(jsonutil::get_int(steps[k], "attempts", 0));
            st.error = jsonutil::get<std::string>(steps[k], "error", "");
            if (!st.id.empty()) run.steps.push_back(st);
          }
        }
        if (!run.id.empty()) runs.push_back(run);
      }
    }
    update([&](AppState& s) {
      s.workflow_runs = runs;
      s.workflow_runs_loaded = true;
    });
    st_.workflows_inflight = false;
  });
}

void UiApp::load_shells() {
  call_async("settings.detectShells", Json::object(), [this](const BackendResult& r) {
    std::vector<AppState::ShellRow> rows;
    const Json& arr = r.ok ? (r.data.contains("shells") ? r.data["shells"] : r.data)
                           : Json::array();
    if (arr.is_array()) {
      for (size_t i = 0; i < arr.size(); ++i) {
        AppState::ShellRow row;
        row.name = jsonutil::get<std::string>(arr[i], "name", "");
        row.path = jsonutil::get<std::string>(arr[i], "path", "");
        if (!row.name.empty()) rows.push_back(row);
      }
    }
    // set even when empty: the render-driven guard stops retrying either way
    update([&](AppState& s) { s.shell_rows = rows; });
  });
}

// The model's checklist items ({id, task, done}) as the floating panel shows
// them. Shared by the live `todo.updated` event and the on-open fetch, so the
// two paths cannot disagree about the shape.
std::vector<AppState::TodoItem> parse_todo_items(const Json& items) {
  std::vector<AppState::TodoItem> out;
  if (!items.is_array()) return out;
  for (size_t i = 0; i < items.size(); ++i) {
    const Json& e = items[i];
    if (!e.is_object()) continue;
    AppState::TodoItem t;
    t.id = jsonutil::get_int(e, "id", 0);
    t.task = jsonutil::get<std::string>(e, "task",
                                         jsonutil::get<std::string>(e, "text", ""));
    t.done = jsonutil::get<bool>(e, "done", false);
    if (!t.task.empty()) out.push_back(t);
  }
  return out;
}

void UiApp::load_subagents(const std::string& sid) {
  if (sid.empty()) return;
  call_async("subagent.list", Json{{"sid", sid}}, [this](const BackendResult& r) {
    if (!r.ok || !r.data.is_array()) return;
    std::vector<AppState::SubagentRow> rows;
    for (size_t i = 0; i < r.data.size(); ++i) {
      const Json& a = r.data[i];
      AppState::SubagentRow row;
      row.id = jsonutil::get<std::string>(a, "id", "");
      row.kind = jsonutil::get<std::string>(a, "kind", "");
      row.status = jsonutil::get<std::string>(a, "status", "");
      if (jsonutil::get<bool>(a, "failed", false)) row.status = "failed";
      // EVERY agent is listed, running ones included. `pending` used to hide a
      // running complete-step from the panel ("it is inline in the chat"), which
      // made the panel look empty exactly while work was happening - "子代理还是
      // 没能直接加载出来". A panel that lists only finished agents answers
      // nothing; the inline copy in the transcript is a second view, not a
      // replacement.
      row.pending = false;
      row.task = jsonutil::get<std::string>(a, "task", "");
      row.model = jsonutil::get<std::string>(a, "model", "");
      row.summary = jsonutil::get<std::string>(a, "summary", "");
      row.started_at = jsonutil::get_int(a, "startedAt", 0);
      row.ended_at = jsonutil::get_int(a, "endedAt", 0);
      row.depth = static_cast<int>(jsonutil::get_int(a, "depth", 1));
      row.parent_id = jsonutil::get<std::string>(a, "parentId", "");
      row.transcript = a.contains("full") ? a["full"] : Json::array();
      // Preserve the user's own row state across the poll-driven refresh: the
      // open fold and the live text (which comes from events, not from this
      // listing). The steer draft lives on the detail page now.
      for (size_t k = 0; k < st_.subagents.size(); ++k) {
        if (st_.subagents[k].id == row.id) {
          row.open = st_.subagents[k].open;
          row.live_text = st_.subagents[k].live_text;
          // The list is poll-driven and arrives while the agent runs; without
          // this the freshly streamed tool rows were wiped on every refresh,
          // which is why the page "seemed to update but showed nothing".
          row.live_tools = st_.subagents[k].live_tools;
        }
      }
      rows.push_back(row);
    }
    update([&](AppState& s) { s.subagents = rows; });
  });
}

// Steering is a typed instruction. The old button sent a hardcoded "继续", which
// is why it looked like it did nothing: the user had no way to say WHAT to
// change, and the toast confirmed a message they never wrote.
//
// A RUNNING subagent is steered (the text reaches it between tool calls); a
// FINISHED one is followed up - the same id runs again with the earlier
// transcript, which is how "keep guiding it after it reported back" works.
// ---------------------------------------------------------------------------
// Composer inline completion ("/" commands, "/" and "./" paths)
// ---------------------------------------------------------------------------
//
// Rules the user asked for:
//   * a "/" at the VERY START of the input opens the command (skill) list;
//   * a "/" or "./" ANYWHERE ELSE opens file/directory candidates for the
//     fragment, relative to the project ("./" or a "/" that names a project
//     folder) or, in permissive mode, to the filesystem.
// Both are HINTS: nothing is inserted until the user picks (Enter/click) or
// presses Tab.
// Indices of the rows the menu ACTUALLY draws. The command list is filtered by
// the typed query here, in the menu builder and in Tab/arrow handling alike;
// previously Tab indexed the UNFILTERED list, so "/ne" followed by Tab inserted
// `/new` (row 0) no matter which filtered row was highlighted.
static std::vector<size_t> visible_complete_indices(const AppState& st) {
  std::vector<size_t> out;
  if (st.complete_kind == AppState::CompleteKind::kCommand) {
    const std::string q = lower_ascii(st.complete_query);
    for (size_t i = 0; i < st.command_menu.size(); ++i) {
      const AppState::CommandRow& c = st.command_menu[i];
      if (!q.empty() && lower_ascii(c.name).find(q) == std::string::npos &&
          lower_ascii(c.title).find(q) == std::string::npos) {
        continue;
      }
      out.push_back(i);
    }
  } else if (st.complete_kind == AppState::CompleteKind::kPath) {
    for (size_t i = 0; i < st.complete_items.size(); ++i) out.push_back(i);
  }
  return out;
}

int UiApp::complete_row_count() const {
  return static_cast<int>(visible_complete_indices(st_).size());
}

void UiApp::update_complete_from_input(const std::string& text, size_t caret) {
  if (caret > text.size()) caret = text.size();
  // A "/" as the FIRST character with the caret at the END: the command list.
  // Keep the current one open while the user narrows it ("/br" still lists
  // commands). Editing the middle of the line must not be reinterpreted as a
  // command and must not replace the whole draft on Tab.
  bool command_mode = !text.empty() && text[0] == '/' && caret == text.size() &&
                      text.find(' ') == std::string::npos &&
                      text.find('\n') == std::string::npos;
  if (command_mode) {
    std::string q = text.substr(1);
    bool was = st_.complete_kind == AppState::CompleteKind::kCommand;
    if (!was || st_.complete_query != q) {
      // Load the command list once; it is backend-owned.
      if (st_.command_menu.empty()) {
        call_async("command.list", Json{{"sid", active_sid()}},
                   [this](const BackendResult& r) {
          if (!r.ok) return;
          std::vector<AppState::CommandRow> rows;
          const Json& arr = r.data.contains("commands") ? r.data["commands"] : r.data;
          if (arr.is_array()) {
            for (size_t i = 0; i < arr.size(); ++i) {
              AppState::CommandRow row;
              row.name = jsonutil::get<std::string>(arr[i], "name", "");
              row.title = jsonutil::get<std::string>(arr[i], "title", row.name);
              row.description = jsonutil::get<std::string>(arr[i], "description", "");
              row.action = jsonutil::get<std::string>(arr[i], "action", "");
              row.group = jsonutil::get<std::string>(arr[i], "group", "");
              if (!row.name.empty()) rows.push_back(row);
            }
          }
          update([&](AppState& s) { s.command_menu = rows; });
          update_complete_from_input(st_.session_input, st_.session_input.size());
        });
      }
      update([&](AppState& s) {
        s.complete_kind = AppState::CompleteKind::kCommand;
        s.complete_query = q;
        s.complete_index = 0;
      });
    }
    return;
  }

  // Path mode is POSITIONAL: parse every path-looking interval of the whole
  // draft greedily, then hit-test the caret against those intervals. The old
  // whitespace token around the caret broke on the two normal ways to type a
  // path in prose - glued to it ("看下./src/ui") or followed by Chinese
  // punctuation ("src/ui，然后") - and it also asked about the prose prefix.
  auto close = [&]() {
    if (st_.complete_kind != AppState::CompleteKind::kNone) {
      update([&](AppState& s) { s.complete_kind = AppState::CompleteKind::kNone; });
    }
  };
  std::vector<PathRange> ranges = parse_path_ranges(text);
  int ri = path_range_at(ranges, caret);
  if (ri < 0) {
    close();
    return;
  }
  const size_t token_start = ranges[static_cast<size_t>(ri)].start;
  const size_t token_end = ranges[static_cast<size_t>(ri)].end;
  const std::string typed = text.substr(token_start, caret - token_start);
  if (typed.empty()) {
    // The caret sits BEFORE the path (hit test includes the start). Completing
    // there would ask about an empty prefix and replace text the user did not
    // touch, so this is not a completion position.
    close();
    return;
  }
  bool was = st_.complete_kind == AppState::CompleteKind::kPath;
  if (was && st_.complete_prefix == typed &&
      st_.complete_token_start == token_start &&
      st_.complete_token_end == token_end) {
    return;  // the same range/prefix, unchanged
  }
  std::string sid = active_sid();
  const std::string expected = text;
  call_async("complete.path", Json{{"sid", sid}, {"typed", typed}},
             [this, typed, expected, token_start, token_end](const BackendResult& r) {
    // Only accept the answer if the DRAFT is still exactly what was queried.
    // Comparing the last slash was wrong for mid-path edits and for a reply that
    // arrived after an unrelated edit elsewhere in the line.
    if (st_.session_input != expected) return;
    if (!r.ok) return;
    std::vector<std::pair<std::string, bool> > items;
    const Json& arr = r.data.contains("entries") ? r.data["entries"] : Json::array();
    if (arr.is_array()) {
      for (size_t i = 0; i < arr.size(); ++i) {
        std::string nm = jsonutil::get<std::string>(arr[i], "name", "");
        if (nm.empty()) continue;
        items.push_back(std::make_pair(
            nm, jsonutil::get<bool>(arr[i], "isDir", false)));
      }
    }
    if (items.empty()) {
      // NO MATCHES = NO POPUP. An empty menu still floats above the composer and
      // blocks what is underneath, which is the "它一直呆在那里挡着" report.
      if (st_.complete_kind == AppState::CompleteKind::kPath) {
        update([&](AppState& s) { s.complete_kind = AppState::CompleteKind::kNone; });
      }
      return;
    }
    update([&](AppState& s) {
      s.complete_kind = AppState::CompleteKind::kPath;
      s.complete_prefix = typed;
      s.complete_dir = jsonutil::get<std::string>(r.data, "dir", "");
      s.complete_items = items;
      s.complete_index = 0;
      s.complete_token_start = token_start;
      s.complete_token_end = token_end;
    });
  });
}

void UiApp::accept_complete() {
  if (st_.complete_kind == AppState::CompleteKind::kNone) return;
  std::vector<size_t> visible = visible_complete_indices(st_);
  int idx = st_.complete_index;
  if (idx < 0 || idx >= static_cast<int>(visible.size())) return;
  const size_t row = visible[static_cast<size_t>(idx)];
  std::string insert;
  bool is_dir = false;
  if (st_.complete_kind == AppState::CompleteKind::kCommand) {
    insert = "/" + st_.command_menu[row].name + " ";
  } else {
    insert = st_.complete_items[row].first;
    is_dir = st_.complete_items[row].second;
  }
  std::string text = st_.session_input;
  size_t caret = text.size();
  if (st_.complete_kind == AppState::CompleteKind::kCommand) {
    text = insert;  // the command replaces the whole line
    caret = text.size();
  } else {
    // Replace the WHOLE path token around the caret, including any suffix after
    // it (completing `src/ma|in.cpp` must not leave `in.cpp` dangling). The
    // backend returned the directory part EXACTLY as typed, so `./`, a project
    // folder prefix and Windows drive paths keep their spelling.
    size_t start = st_.complete_token_start;
    size_t end = st_.complete_token_end;
    if (start > text.size() || end < start || end > text.size()) return;
    std::string replacement = st_.complete_dir + insert;
    if (is_dir) replacement += "/";
    text = text.substr(0, start) + replacement + text.substr(end);
    caret = start + replacement.size();
  }
  AppState::CompleteKind kind = st_.complete_kind;
  update([&](AppState& s) {
    s.session_input = text;
    s.complete_kind = AppState::CompleteKind::kNone;
    s.complete_index = 0;
    s.complete_token_start = 0;
    s.complete_token_end = 0;
  });
  // The accepted text has to be written THROUGH to the DOM. The framework
  // deliberately never overwrites a focused textarea's value (that would move
  // the caret on every keystroke), so a state-only update left the box showing
  // the old draft - typing "/" then Tab kept the literal "/" while the menu
  // closed, which is exactly "Tab 没反应". Same fix as send_message's clear.
  {
    VNodePtr ta = find_by_key(tree_, "session-input");
    if (ta && ta->dom.valid()) {
      dom_.set_attr(ta->dom, "value", text);
      // Without this the browser leaves the caret at the END of the new value;
      // completing a path earlier in the line threw it to the end of the draft.
      dom_.set_text_caret(ta->dom, static_cast<int>(caret));
    }
  }
  // Focus + values live in the DOM mirror: the select is patched by the
  // framework, and the textarea's value follows `session_input`.
  if (kind == AppState::CompleteKind::kPath && is_dir) {
    // A directory was accepted: immediately list its contents.
    update_complete_from_input(text, caret);
  }
}

VNodePtr UiApp::build_complete_menu() {
  H box = el("div", "complete-menu");
  box.key("complete-menu");
  box.anim(anim::kPop);
  int idx = st_.complete_index;
  std::vector<size_t> visible = visible_complete_indices(st_);
  if (st_.complete_kind == AppState::CompleteKind::kCommand) {
    if (visible.empty()) {
      box.add(el("div", "complete-item dim").text(tr("（暂无命令）")));
      return box.get();
    }
    for (size_t pos = 0; pos < visible.size(); ++pos) {
      const AppState::CommandRow& c = st_.command_menu[visible[pos]];
      H it = el("div", static_cast<int>(pos) == idx ? "complete-item sel"
                                                    : "complete-item");
      if (static_cast<int>(pos) == idx) it.key("complete-sel");
      if (!c.title.empty() && c.title != c.name) {
        it.add(el("span", "complete-title").text(c.title));
      }
      if (!c.description.empty()) {
        it.add(el("span", "complete-desc dim").text(c.description));
      }
      size_t n = pos;
      it.on(EventKind::kClick, [this, n](const std::string&) {
        update([&](AppState& s) { s.complete_index = static_cast<int>(n); });
        accept_complete();
      });
      box.add(it);
    }
  } else {
    if (visible.empty()) {
      box.add(el("div", "complete-item dim").text(tr("（没有匹配的文件）")));
      return box.get();
    }
    for (size_t pos = 0; pos < visible.size(); ++pos) {
      const size_t i = visible[pos];
      bool is_dir2 = st_.complete_items[i].second;
      H it = el("div", static_cast<int>(pos) == idx ? "complete-item sel"
                                                    : "complete-item");
      if (static_cast<int>(pos) == idx) it.key("complete-sel");
      it.add(el("span", "complete-name").text(st_.complete_items[i].first +
                                              (is_dir2 ? "/" : "")));
      size_t n = pos;
      it.on(EventKind::kClick, [this, n](const std::string&) {
        update([&](AppState& s) { s.complete_index = static_cast<int>(n); });
        accept_complete();
      });
      box.add(it);
    }
  }
  return box.get();
}

// Steering is a typed instruction. The old button sent a hardcoded "继续", which
// is why it looked like it did nothing: the user had no way to say WHAT to
// change, and the toast confirmed a message they never wrote.
//
// Addressed by ID: the 引导 box lives on the DETAIL page now, and a finished
// agent may no longer be in the overview list (it was pruned), so an index into
// that list cannot name it.
void UiApp::send_subagent_steer_text(const std::string& id, const std::string& text,
                                     bool running) {
  if (id.empty()) return;
  if (text.empty()) {
    toast(tr("请先输入要发送的引导"));
    return;
  }
  std::string method = running ? "subagent.steer" : "subagent.followUp";
  call_async(method, Json{{"id", id}, {"text", text}},
             [this, id, running](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("引导失败：") + r.message);
      return;
    }
    toast(running ? tr("已发送引导") : tr("已追加任务，子代理正在继续"));
    // Clear the box: the message is queued, and leaving it there would send it
    // twice on the next press.
    update([&](AppState& s) {
      std::map<std::string, AppState::SubagentDetail>::iterator it =
          s.subagent_details.find(id);
      if (it != s.subagent_details.end()) it->second.steer_draft.clear();
    });
    // A follow-up produced a new summary; refresh the row from the backend.
    if (!running) load_subagents(active_sid());
  });
}

// Load a file panel's directory. The panel is identified by `tab_id` and keeps
// its own path/entries/preview, so two file panels can sit in two different
// directories at once.
void UiApp::load_files(const std::string& tab_id, const std::string& pid,
                       const std::string& rel, int64_t offset) {
  if (pid.empty()) return;
  call_async("project.files",
             Json{{"pid", pid}, {"path", rel}, {"offset", offset}},
             [this, tab_id, rel, offset](const BackendResult& r) {
    std::vector<SideTab::FileEntry> rows;
    const Json& arr = r.ok && r.data.contains("entries") ? r.data["entries"] : Json::array();
    if (arr.is_array()) {
      for (size_t i = 0; i < arr.size(); ++i) {
        SideTab::FileEntry e;
        e.name = jsonutil::get<std::string>(arr[i], "name", "");
        e.is_dir = jsonutil::get<bool>(arr[i], "isDir", false);
        e.size = jsonutil::get_int(arr[i], "size", 0);
        if (!e.name.empty()) rows.push_back(e);
      }
    }
    const bool more = r.ok && jsonutil::get<bool>(r.data, "truncated", false);
    const int64_t total = r.ok ? jsonutil::get_int(r.data, "total", 0) : 0;
    update([&](AppState& s) {
      for (size_t i = 0; i < s.side_tabs.size(); ++i) {
        if (s.side_tabs[i].id != tab_id) continue;
        SideTab& t = s.side_tabs[i];
        if (offset > 0) {
          // APPEND the next page; keep what is already on screen.
          t.entries.insert(t.entries.end(), rows.begin(), rows.end());
        } else {
          t.entries = rows;
          t.preview_path.clear();
          t.preview.clear();
        }
        t.files_truncated = more;
        t.files_total = total;
        t.files_loading = false;
        t.path = rel;
        t.loaded = true;
        return;
      }
    });
  });
}

// ---- git panel ----------------------------------------------------------
// The panel is a view of the ACTIVE session's project, addressed by pid. Every
// call refreshes the panel's own copy of the status: two git panels can point
// at two different projects, so nothing here reads global state.
void UiApp::load_git(const std::string& tab_id) {
  if (st_.active_pid.empty()) return;
  std::string pid = st_.active_pid;
  call_async("git.status", Json{{"pid", pid}}, [this, tab_id](const BackendResult& r) {
    std::vector<SideTab::GitChange> rows;
    bool ok = r.ok;
    bool is_repo = false;
    std::string root, branch, upstream, operation, error;
    int ahead = 0, behind = 0;
    bool detached = false;
    if (ok) {
      is_repo = jsonutil::get<bool>(r.data, "isRepo", false);
      root = jsonutil::get<std::string>(r.data, "root", "");
      branch = jsonutil::get<std::string>(r.data, "branch", "");
      upstream = jsonutil::get<std::string>(r.data, "upstream", "");
      operation = jsonutil::get<std::string>(r.data, "operation", "");
      error = jsonutil::get<std::string>(r.data, "error", "");
      ahead = static_cast<int>(jsonutil::get_int(r.data, "ahead", 0));
      behind = static_cast<int>(jsonutil::get_int(r.data, "behind", 0));
      detached = jsonutil::get<bool>(r.data, "detached", false);
      const Json& arr = r.data.contains("changes") ? r.data["changes"] : Json::array();
      if (arr.is_array()) {
        for (size_t i = 0; i < arr.size(); ++i) {
          SideTab::GitChange c;
          c.path = jsonutil::get<std::string>(arr[i], "path", "");
          c.orig_path = jsonutil::get<std::string>(arr[i], "origPath", "");
          std::string idx = jsonutil::get<std::string>(arr[i], "index", " ");
          std::string wk = jsonutil::get<std::string>(arr[i], "work", " ");
          c.index = idx.empty() ? ' ' : idx[0];
          c.work = wk.empty() ? ' ' : wk[0];
          c.staged = jsonutil::get<bool>(arr[i], "staged", false);
          c.untracked = jsonutil::get<bool>(arr[i], "untracked", false);
          c.conflicted = jsonutil::get<bool>(arr[i], "conflicted", false);
          if (!c.path.empty()) rows.push_back(c);
        }
      }
    } else {
      error = r.message;
    }
    update([&](AppState& s) {
      for (size_t i = 0; i < s.side_tabs.size(); ++i) {
        if (s.side_tabs[i].id != tab_id) continue;
        SideTab& t = s.side_tabs[i];
        t.git_loaded = true;
        t.git_repo = is_repo;
        t.git_root = root;
        t.git_branch = branch;
        t.git_upstream = upstream;
        t.git_operation = operation;
        t.git_error = error;
        t.git_ahead = ahead;
        t.git_behind = behind;
        t.git_detached = detached;
        t.git_changes = rows;
        // The open diff may no longer exist (staged away, reverted, committed).
        if (!t.git_diff_path.empty()) {
          bool still = false;
          for (size_t k = 0; k < rows.size(); ++k) {
            if (rows[k].path == t.git_diff_path) still = true;
          }
          if (!still) {
            t.git_diff_path.clear();
            t.git_diff_text.clear();
            t.git_diff_truncated = false;
            t.git_diff_error.clear();
          }
        }
        return;
      }
    });
  });
}

void UiApp::load_git_diff(const std::string& tab_id, const std::string& path,
                          bool staged) {
  if (st_.active_pid.empty() || path.empty()) return;
  std::string pid = st_.active_pid;
  call_async("git.diff", Json{{"pid", pid}, {"path", path}, {"staged", staged}},
             [this, tab_id, path, staged](const BackendResult& r) {
    std::string text;
    std::string error;
    bool truncated = false;
    if (r.ok) {
      text = jsonutil::get<std::string>(r.data, "diff", "");
      truncated = jsonutil::get<bool>(r.data, "truncated", false);
      if (!jsonutil::get<bool>(r.data, "ok", true)) {
        error = jsonutil::get<std::string>(r.data, "error", "");
      }
    } else {
      error = r.message;
    }
    update([&](AppState& s) {
      for (size_t i = 0; i < s.side_tabs.size(); ++i) {
        if (s.side_tabs[i].id != tab_id) continue;
        SideTab& t = s.side_tabs[i];
        t.git_diff_path = path;
        t.git_diff_staged = staged;
        t.git_diff_text = text;
        t.git_diff_truncated = truncated;
        t.git_diff_error = error;
        return;
      }
    });
  });
}

void UiApp::load_git_log(const std::string& tab_id) {
  if (st_.active_pid.empty()) return;
  std::string pid = st_.active_pid;
  call_async("git.log", Json{{"pid", pid}, {"maxCount", 40}},
             [this, tab_id](const BackendResult& r) {
    std::vector<SideTab::GitCommit> rows;
    if (r.ok && r.data.contains("commits") && r.data["commits"].is_array()) {
      const Json& arr = r.data["commits"];
      for (size_t i = 0; i < arr.size(); ++i) {
        SideTab::GitCommit c;
        c.hash = jsonutil::get<std::string>(arr[i], "hash", "");
        c.short_hash = jsonutil::get<std::string>(arr[i], "short", "");
        c.author = jsonutil::get<std::string>(arr[i], "author", "");
        c.subject = jsonutil::get<std::string>(arr[i], "subject", "");
        c.time = jsonutil::get_int(arr[i], "time", 0);
        if (!c.hash.empty()) rows.push_back(c);
      }
    }
    update([&](AppState& s) {
      for (size_t i = 0; i < s.side_tabs.size(); ++i) {
        if (s.side_tabs[i].id != tab_id) continue;
        s.side_tabs[i].git_commits = rows;
        s.side_tabs[i].git_log_loaded = true;
        return;
      }
    });
  });
}

void UiApp::load_git_branches(const std::string& tab_id) {
  if (st_.active_pid.empty()) return;
  std::string pid = st_.active_pid;
  call_async("git.branches", Json{{"pid", pid}}, [this, tab_id](const BackendResult& r) {
    std::vector<SideTab::GitBranch> rows;
    if (r.ok && r.data.contains("branches") && r.data["branches"].is_array()) {
      const Json& arr = r.data["branches"];
      for (size_t i = 0; i < arr.size(); ++i) {
        SideTab::GitBranch b;
        b.name = jsonutil::get<std::string>(arr[i], "name", "");
        b.current = jsonutil::get<bool>(arr[i], "current", false);
        if (!b.name.empty()) rows.push_back(b);
      }
    }
    update([&](AppState& s) {
      for (size_t i = 0; i < s.side_tabs.size(); ++i) {
        if (s.side_tabs[i].id != tab_id) continue;
        s.side_tabs[i].git_branch_rows = rows;
        s.side_tabs[i].git_branches_loaded = true;
        return;
      }
    });
  });
}

// The file's content at HEAD. Diff shows what CHANGED; this shows what it
// changed FROM, which is the other half of reading a modification.
void UiApp::load_git_head(const std::string& tab_id, const std::string& path) {
  if (st_.active_pid.empty() || path.empty()) return;
  std::string pid = st_.active_pid;
  call_async("git.showHead", Json{{"pid", pid}, {"path", path}},
             [this, tab_id](const BackendResult& r) {
    std::string text;
    bool exists = false;
    if (r.ok) {
      exists = jsonutil::get<bool>(r.data, "exists", false);
      text = jsonutil::get<std::string>(r.data, "content", "");
    }
    update([&](AppState& s) {
      for (size_t i = 0; i < s.side_tabs.size(); ++i) {
        if (s.side_tabs[i].id != tab_id) continue;
        s.side_tabs[i].git_show_head = true;
        s.side_tabs[i].git_head_text = text;
        s.side_tabs[i].git_head_exists = exists;
        return;
      }
    });
  });
}

void UiApp::git_stage_paths(const std::string& tab_id,
                            const std::vector<std::string>& paths, bool stage) {
  if (st_.active_pid.empty() || paths.empty()) return;
  Json arr = Json::array();
  for (size_t i = 0; i < paths.size(); ++i) arr.push_back(paths[i]);
  std::string pid = st_.active_pid;
  const char* method = stage ? "git.stage" : "git.unstage";
  call_async(method, Json{{"pid", pid}, {"paths", arr}},
             [this, tab_id](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("Git 操作失败：") + r.message);
    } else if (!jsonutil::get<bool>(r.data, "ok", true)) {
      toast(tr("Git 操作失败：") +
            jsonutil::get<std::string>(r.data, "message", ""));
    }
    load_git(tab_id);
  });
}

void UiApp::git_stage_all(const std::string& tab_id) {
  if (st_.active_pid.empty()) return;
  std::string pid = st_.active_pid;
  call_async("git.stageAll", Json{{"pid", pid}}, [this, tab_id](const BackendResult& r) {
    if (!r.ok || !jsonutil::get<bool>(r.data, "ok", true)) {
      toast(tr("暂存失败：") + (r.ok ? jsonutil::get<std::string>(r.data, "message", "")
                                    : r.message));
    }
    load_git(tab_id);
  });
}

void UiApp::git_discard_paths(const std::string& tab_id,
                              const std::vector<std::string>& paths) {
  if (st_.active_pid.empty() || paths.empty()) return;
  Json arr = Json::array();
  for (size_t i = 0; i < paths.size(); ++i) arr.push_back(paths[i]);
  std::string pid = st_.active_pid;
  call_async("git.discard", Json{{"pid", pid}, {"paths", arr}},
             [this, tab_id](const BackendResult& r) {
    if (!r.ok || !jsonutil::get<bool>(r.data, "ok", true)) {
      toast(tr("撤销失败：") + (r.ok ? jsonutil::get<std::string>(r.data, "message", "")
                                    : r.message));
    }
    load_git(tab_id);
  });
}

void UiApp::git_commit(const std::string& tab_id, const std::string& message,
                       bool amend) {
  if (st_.active_pid.empty()) return;
  if (message.empty()) {
    toast(tr("提交信息不能为空"));
    return;
  }
  std::string pid = st_.active_pid;
  call_async("git.commit", Json{{"pid", pid}, {"message", message}, {"amend", amend}},
             [this, tab_id](const BackendResult& r) {
    bool ok = r.ok && jsonutil::get<bool>(r.data, "ok", true);
    if (ok) {
      std::string hash = jsonutil::get<std::string>(r.data, "hash", "");
      toast(hash.empty() ? tr("已提交") : (tr("已提交 ") + hash));
      update([&](AppState& s) {
        for (size_t i = 0; i < s.side_tabs.size(); ++i) {
          if (s.side_tabs[i].id == tab_id) s.side_tabs[i].git_message.clear();
        }
      });
    } else {
      toast(tr("提交失败：") + (r.ok ? jsonutil::get<std::string>(r.data, "message", "")
                                    : r.message));
    }
    load_git(tab_id);
  });
}

// Preview one file inside a specific file panel.
void UiApp::preview_file(const std::string& tab_id, const std::string& rel) {
  if (st_.active_pid.empty() || rel.empty()) return;
  std::string pid = st_.active_pid;
  call_async("project.readFile", Json{{"pid", pid}, {"path", rel}},
             [this, tab_id, rel](const BackendResult& r) {
    update([&](AppState& s) {
      for (size_t i = 0; i < s.side_tabs.size(); ++i) {
        if (s.side_tabs[i].id != tab_id) continue;
        s.side_tabs[i].path = rel;
        s.side_tabs[i].preview_path = rel;
        s.side_tabs[i].loaded = true;
        if (r.ok) {
          std::string kind = jsonutil::get<std::string>(r.data, "kind", "text");
          s.side_tabs[i].preview_kind = kind;
          s.side_tabs[i].preview_size = jsonutil::get_int(r.data, "size", 0);
          s.side_tabs[i].preview_uri =
              kind == "image" ? jsonutil::get<std::string>(r.data, "dataUri", "")
                              : std::string();
          s.side_tabs[i].preview =
              kind == "text"
                  ? jsonutil::get<std::string>(r.data, "content", "")
                  : std::string();
        } else {
          s.side_tabs[i].preview_kind = "text";
          s.side_tabs[i].preview_uri.clear();
          s.side_tabs[i].preview_size = 0;
          s.side_tabs[i].preview = tr("（无法预览：") + r.message + "）";
        }
        return;
      }
    });
  });
}

// Follow a markdown link. The backend decides where it goes: http(s) opens the
// browser, a project-relative path opens the side-panel preview (which is what a
// link to a source file should do), anything else is refused.
void UiApp::open_href(const std::string& href) {
  if (href.empty()) return;
  call_async("link.open", Json{{"sid", active_sid()}, {"href", href}},
             [this](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("无法打开链接：") + r.message);
      return;
    }
    std::string opened = jsonutil::get<std::string>(r.data, "opened", "");
    if (opened == "file") {
      open_file_preview(jsonutil::get<std::string>(r.data, "path", ""));
    }
  });
}

// Open a file's contents in its OWN side tab. Reading a file and browsing the
// tree are two things you want visible at once, which an inline block under the
// tree cannot do.
// Open a subagent's transcript in the SIDEBAR.
//
// It used to open a full-window tab. That was wrong for two reasons the user
// called out: a subagent's history belongs next to the conversation you are
// watching (the sidebar is where "what is the agent doing" already lives), and a
// page could not be closed back to the session without hunting for the tab.
//
// The panel is a real side tab of kind "subagents" carrying `subagent_id`, so it
// coexists with the summary panel and can be closed like any other.
void UiApp::open_subagent_tab(const std::string& subagent_id,
                              const std::string& title) {
  if (subagent_id.empty()) return;
  // Already open for this agent? Focus it.
  for (size_t i = 0; i < st_.side_tabs.size(); ++i) {
    if (st_.side_tabs[i].kind == "subagent" &&
        st_.side_tabs[i].subagent_id == subagent_id) {
      std::string id = st_.side_tabs[i].id;
      update([&](AppState& s) {
        s.side_collapsed = false;
        if (!s.active_side.empty() && s.active_side != id) {
          s.side_history.push_back(s.active_side);
        }
        s.active_side = id;
      });
      load_subagent_detail(subagent_id);
      return;
    }
  }
  std::string id;
  update([&](AppState& s) {
    s.side_collapsed = false;  // asking to see it implies it must be visible
    s.side_seq++;
    SideTab t;
    t.id = "sb" + itos(s.side_seq);
    t.kind = "subagent";
    t.subagent_id = subagent_id;
    t.title = title.empty() ? (tr("子代理 ") + subagent_id) : title;
    s.side_tabs.push_back(t);
    if (!s.active_side.empty() && s.active_side != t.id) {
      s.side_history.push_back(s.active_side);
    }
    s.active_side = t.id;
    id = t.id;
  });
  load_subagent_detail(subagent_id);
}

bool UiApp::subagent_detail_visible(const std::string& id) const {
  if (id.empty() || st_.side_collapsed) return false;
  for (size_t i = 0; i < st_.side_tabs.size(); ++i) {
    if (st_.side_tabs[i].id == st_.active_side &&
        st_.side_tabs[i].kind == "subagent" &&
        st_.side_tabs[i].subagent_id == id) {
      return true;
    }
  }
  return false;
}

void UiApp::load_subagent_detail(const std::string& subagent_id) {
  if (subagent_id.empty()) return;
  // Pass the session too: when the in-memory record is gone (the process
  // restarted, or the record was pruned) the backend reads the copy saved next to
  // this session. A bare id cannot name a session - ids restart at sub_1 in every
  // session.
  call_async("subagent.detail",
             Json{{"id", subagent_id}, {"sid", active_sid()}},
             [this, subagent_id](const BackendResult& r) {
    if (!r.ok) {
      // A FAILED LOAD MUST SETTLE THE PAGE.
      //
      // `loaded` is what the panel uses to tell "still fetching" from "here is
      // the record". Returning early on failure left it false forever, so the
      // page sat on "读取子代理记录…" with no way out - which is the reported
      // "点开子代理一直加载不出来". The error is stored and rendered instead.
      update([&](AppState& s) {
        AppState::SubagentDetail& d = s.subagent_details[subagent_id];
        d.loaded = true;
        d.load_error = r.message.empty() ? std::string("load failed") : r.message;
      });
      return;
    }
    const Json& a = r.data;
    AppState::SubagentRow row;
    row.id = jsonutil::get<std::string>(a, "id", subagent_id);
    row.kind = jsonutil::get<std::string>(a, "kind", "");
    row.status = jsonutil::get<std::string>(a, "status", "");
    if (jsonutil::get<bool>(a, "failed", false)) row.status = "failed";
    row.task = jsonutil::get<std::string>(a, "task", "");
    row.model = jsonutil::get<std::string>(a, "model", "");
    row.summary = jsonutil::get<std::string>(a, "summary", "");
    row.started_at = jsonutil::get_int(a, "startedAt", 0);
    row.ended_at = jsonutil::get_int(a, "endedAt", 0);
    row.transcript = a.contains("full") && a["full"].is_object()
                         ? a["full"].value("transcript", Json::array())
                         : Json::array();
    update([&](AppState& s) {
      AppState::SubagentDetail& d = s.subagent_details[subagent_id];
      d.row = row;
      d.loaded = true;
      // The record endpoint only has FINISHED work; merge the live rows the
      // event stream already produced so opening the page mid-run shows the work
      // immediately instead of an empty "running" page until the next event.
      for (size_t i = 0; i < s.subagents.size(); ++i) {
        if (s.subagents[i].id != subagent_id) continue;
        d.row.live_text = s.subagents[i].live_text;
        d.row.live_tools = s.subagents[i].live_tools;
        break;
      }
    });
  });
}

void UiApp::open_file_preview(const std::string& rel) {  if (rel.empty()) return;
  // Already open for this file? Focus it instead of stacking duplicates.
  for (size_t i = 0; i < st_.side_tabs.size(); ++i) {
    if (st_.side_tabs[i].kind == "preview" && st_.side_tabs[i].path == rel) {
      std::string id = st_.side_tabs[i].id;
      update([&](AppState& s) {
        if (!s.active_side.empty() && s.active_side != id) {
          s.side_history.push_back(s.active_side);
        }
        s.active_side = id;
      });
      return;
    }
  }
  std::string id;
  update([&](AppState& s) {
    s.side_seq++;
    SideTab t;
    t.id = "sb" + itos(s.side_seq);
    t.kind = "preview";
    t.path = rel;
    // The tab is named after the FILE, not the kind: with several previews open
    // a row of identical "预览" tabs tells you nothing.
    t.title = folder_basename(rel);
    s.side_tabs.push_back(t);
    // Programmatic focus still has to record where we came from, or closing the
    // preview falls back to the first panel instead of the file tree.
    if (!s.active_side.empty() && s.active_side != t.id) {
      s.side_history.push_back(s.active_side);
      if (s.side_history.size() > 64) s.side_history.erase(s.side_history.begin());
    }
    s.active_side = t.id;
    id = t.id;
  });
  preview_file(id, rel);
}

void UiApp::append_stream_delta(const std::string& text) {
  if (st_.messages.empty() || st_.messages.back().role != "assistant") {
    comp::ChatMsg m;
    m.role = "assistant";
    m.streaming = true;
    m.rev = next_msg_rev_++;
    // Newest message in the session: distinct from every loaded turn.
    m.uid = next_live_uid_++;
    st_.messages.push_back(m);
  }
  st_.messages.back().text += text;
  st_.messages.back().streaming = true;
  // The streaming message is the ONE that must be rebuilt on every delta; every
  // message before it keeps its revision and is skipped by the render cache.
  st_.messages.back().rev = next_msg_rev_++;
  follow_history_if_pinned();
}

// New content grows the transcript; if the reader is at the end, stay at the end.
//
// This runs AFTER the render that added the content, because only then does the
// container know its new scrollHeight. `hist_follow` is the whole decision: it is
// set by the scroll-edge report (true at the bottom, false as soon as the user
// scrolls away), so a streamed reply never drags the view down while someone is
// reading older turns.
void UiApp::follow_history_if_pinned() {
  if (!st_.hist_follow) return;
  VNodePtr h = find_by_key(tree_, "chat-history");
  if (h && h->dom.valid()) dom_.scroll_to_bottom(h->dom);
}

void UiApp::close_session_turn(std::vector<comp::ChatMsg>& msgs, int& total,
                               const std::string& reason,
                               bool create_if_missing) {
  (void)total;  // no longer an id source; kept for the call sites' symmetry
  const int64_t now = now_ms();
  int last_assistant = -1;
  for (size_t i = msgs.size(); i-- > 0;) {
    if (msgs[i].role == "assistant") {
      last_assistant = static_cast<int>(i);
      break;
    }
  }
  // Close EVERY streaming assistant row of THIS session. The old code only
  // touched `m.back()`; an immediate-guidance interrupt arrived after a new
  // placeholder had been created, so it closed the new row while the previous
  // answer kept its spinner ("旧气泡还有运行中").
  for (size_t i = 0; i < msgs.size(); ++i) {
    comp::ChatMsg& m = msgs[i];
    if (m.role != "assistant" || !m.streaming) continue;
    m.streaming = false;
    m.now_ms = 0;
    if (m.ended_at <= 0) m.ended_at = now;
    if (m.started_at <= 0) m.started_at = m.ended_at;
    m.work_open = false;
    m.work_touched = false;
    m.work_seq = next_msg_rev_++;
    for (size_t k = 0; k < m.thoughts.size(); ++k) {
      m.thoughts[k].streaming = false;
      m.thoughts[k].open = false;
      m.thoughts[k].rev = next_msg_rev_++;
    }
    for (size_t k = 0; k < m.tools.size(); ++k) {
      if (!m.tools[k].running) continue;
      m.tools[k].running = false;
      m.tools[k].ok = false;
      m.tools[k].summary = tr("已中断");
      m.tools[k].rev = next_msg_rev_++;
    }
    m.rev = next_msg_rev_++;
  }
  if (last_assistant >= 0 && static_cast<size_t>(last_assistant) + 1 == msgs.size() &&
      reason.empty()) {
    comp::ChatMsg& m = msgs[static_cast<size_t>(last_assistant)];
    if (m.text.empty() && m.tools.empty() && m.interim.empty() &&
        m.thinking.empty() && m.thoughts.empty()) {
      // A park before the first token leaves no bubble behind.
      msgs.pop_back();
      return;
    }
  }
  if (last_assistant >= 0) {
    comp::ChatMsg& m = msgs[static_cast<size_t>(last_assistant)];
    if (!reason.empty()) m.error = reason;
    for (size_t k = 0; k < m.tools.size(); ++k) {
      if (!m.tools[k].running) continue;
      m.tools[k].running = false;
      m.tools[k].ok = false;
      m.tools[k].summary = tr("已中断");
      m.tools[k].rev = next_msg_rev_++;
    }
    m.work_open = false;
    m.work_touched = false;
    m.work_seq = next_msg_rev_++;
    m.rev = next_msg_rev_++;
    return;
  }
  if (create_if_missing && !reason.empty()) {
    comp::ChatMsg m;
    m.role = "assistant";
    m.started_at = now;
    m.ended_at = now;
    m.error = reason;
    m.rev = next_msg_rev_++;
    m.uid = next_live_uid_++;
    msgs.push_back(m);
    ++total;
  }
}

// Backend events are per-session (payload.sid). They must land in that
// session's view, not blindly on whatever tab happens to be active - a
// background session can stream while the user is elsewhere.
// Make sure the transcript ends with the assistant message of the CURRENT turn.
//
// WHY: a model often replies with ONLY tool calls and no text (very common for
// the first round of a turn). No text means no `stream.delta`, so no assistant
// message was ever created - and `tool.start` / `tool.update` required
// `m.back().role == "assistant"`. They therefore dropped the block entirely:
//   * the work log was missing ("工作过程依旧没看到"),
//   * and the live timer never appeared, because the timer renders on that
//     message and it did not exist ("有时候不显示计时").
// Creating it here fixes both at the source.
static comp::ChatMsg& ensure_turn_message(std::vector<comp::ChatMsg>& m,
                                          int64_t* next_uid, uint64_t* next_rev,
                                          int64_t now) {
  if (!m.empty() && m.back().role == "assistant" && m.back().streaming) {
    return m.back();
  }
  comp::ChatMsg a;
  a.role = "assistant";
  a.streaming = true;
  // A turn in flight shows its work: the process is the only thing moving, and a
  // folded block made a long tool chain look like a frozen screen. turn.done
  // folds it back.
  a.work_open = true;
  a.rev = (*next_rev)++;
  a.started_at = now;
  a.uid = (*next_uid)++;
  m.push_back(a);
  return m.back();
}

void UiApp::apply_session_event(const std::string& sid, const std::string& event,
                                const Json& payload) {
  bool is_active = sid.empty() || sid == st_.active_tab;
  // A SUBAGENT's events are tagged (sid=parent, subagentId, subagentKind). Only
  // a complete-step belongs INLINE in the conversation: it is the current task
  // advancing, and the user should see it happen. Research / explore / check-files
  // are side work - showing their stream and tool rows in the main transcript
  // buried the actual answer, so those stay in the 子代理 sidebar (which is fed
  // by subagent.list / subagent.started / subagent.done separately).
  if (jsonutil::get<bool>(payload, "fromSubagent", false)) {
    // *** A subagent event belongs to the subagent, PERIOD. ***
    //
    // This block used to let a complete-step's events fall through into the
    // MAIN turn handlers. Its stream text was appended to `msg.text` (so the
    // subagent's thinking appeared as the main answer), its tool rows became
    // main tool rows, and its own turn.done could fold/stop the main turn. That
    // is the "思考又跑到外面" / "修一个坏一个" class: transport events for one
    // agent driving another agent's state.
    //
    // Now: update the sidebar/detail live view; for a complete-step, mirror its
    // progress into the main WORK LOG as non-emphasis text; then return. No
    // subagent event ever touches the main answer, tools, or loop state.
    std::string sub_id = jsonutil::get<std::string>(payload, "subagentId", "");
    std::string skind = jsonutil::get<std::string>(payload, "subagentKind", "");
    // WHICH subagents paint their tool rows INTO the main work log.
    //
    // `complete_step` and `research_step` are the only two that do, and only
    // because neither has a sibling: they are the main agent's own work executed
    // in an isolated context, so their rows belong where the user is already
    // looking. An `emit_steps` worker (`kind == "step"`) is one of N parallel
    // branches - N streams interleaved into one transcript buries the answer, so
    // they stay in the panel and the main log shows only the `emit_steps` call
    // itself.
    const bool inline_step =
        (skind == "complete-step" || skind == "local-research" ||
         skind == "research" || skind == "complete");
    // Real tool rows, not just "[调用 read_file]" text. The subagent's record is
    // fetched only when it finishes, so the detail page used to sit empty while
    // it worked; and a complete-step is supposed to look like normal work in the
    // main log until it is packaged into the panel. Both views get the same
    // live row, updated in place by callId.
    if (event == "tool.start" || event == "tool.update") {
      const std::string call_id =
          jsonutil::get<std::string>(payload, "callId", "");
      const std::string nm = jsonutil::get<std::string>(payload, "name", "");
      Json args = payload.contains("args") && payload["args"].is_object()
                      ? payload["args"]
                      : Json::object();
      const std::string detail =
          jsonutil::get<std::string>(payload, "detail", "");
      const bool ok = jsonutil::get<bool>(payload, "ok", true);
      const bool starting = (event == "tool.start");
      const std::string row_key = "sub:" + sub_id + ":" + call_id;
      if (!sub_id.empty() && !call_id.empty()) {
        auto apply_live = [&](std::vector<comp::ToolBlock>* tools) {
          if (!tools) return;
          comp::ToolBlock* tb = nullptr;
          for (size_t i = 0; i < tools->size(); ++i) {
            if ((*tools)[i].key == row_key) {
              tb = &(*tools)[i];
              break;
            }
          }
          if (!tb) {
            comp::ToolBlock fresh;
            fresh.key = row_key;
            fresh.name = nm.empty() ? std::string("tool") : nm;
            // Do NOT attach the subagent id to every inner tool row: tool_block
            // renders "打开记录" for any row carrying one, which put that button
            // on every single tool. Only the subagent's own spawn/complete_step
            // row owns the link.
            //
            // PLACE IT UNDER ITS PARENT ROW, not at the end of the log.
            //
            // Appending put every nested row after whatever the MAIN agent did
            // last, so a subagent's work landed below unrelated rows (and below
            // the guidance strip) instead of under the call that started it -
            // which is what "子代理挂在调用下面" means. The parent is the last
            // indent-0 delegation row; the child block is the run of nested rows
            // that follows it.
            fresh.indent = 1;
            long insert_at = static_cast<long>(tools->size());
            for (long i = static_cast<long>(tools->size()) - 1; i >= 0; --i) {
              const comp::ToolBlock& cand = (*tools)[static_cast<size_t>(i)];
              if (cand.indent != 0) continue;
              if (!is_delegation_tool(cand.name)) continue;
              // Walk past this parent's existing children.
              long end = i + 1;
              while (end < static_cast<long>(tools->size()) &&
                     (*tools)[static_cast<size_t>(end)].indent > 0) {
                ++end;
              }
              insert_at = end;
              break;
            }
            if (insert_at >= static_cast<long>(tools->size())) {
              tools->push_back(fresh);
            } else {
              tools->insert(tools->begin() + insert_at, fresh);
            }
            tb = &(*tools)[static_cast<size_t>(insert_at)];
          }
          if (starting && !args.empty()) {
            tb->input = cut_display(dump_safe(args, 2), 4000,
                                    "\n… (输入已截断)");
          }
          if (!detail.empty()) tb->detail = detail;
          tb->ok = ok;
          tb->running = starting;
          tb->summary = tool_display_summary(tb->name, args, tb->detail, ok);
          tb->rev = next_msg_rev_++;
        };
        std::vector<AppState::SubagentRow>& rows =
            is_active ? st_.subagents : views_.get_or_create(sid).subagents;
        for (size_t k = 0; k < rows.size(); ++k) {
          if (rows[k].id != sub_id) continue;
          apply_live(&rows[k].live_tools);
          // Bounded: a long-running agent must not grow this without limit. The
          // stored transcript is the complete record once it finishes.
          if (rows[k].live_tools.size() > 240) {
            rows[k].live_tools.erase(
                rows[k].live_tools.begin(),
                rows[k].live_tools.begin() +
                    static_cast<long>(rows[k].live_tools.size() - 240));
          }
          break;
        }
        std::map<std::string, AppState::SubagentDetail>::iterator dit =
            st_.subagent_details.find(sub_id);
        if (dit != st_.subagent_details.end()) {
          // Same rule as stream.delta: live rows accumulate even before the
          // record request lands, or a running agent's page renders empty.
          apply_live(&dit->second.row.live_tools);
          if (dit->second.row.live_tools.size() > 240) {
            dit->second.row.live_tools.erase(
                dit->second.row.live_tools.begin(),
                dit->second.row.live_tools.begin() +
                    static_cast<long>(dit->second.row.live_tools.size() - 240));
          }
          // Paint the detail page / overview NOW, not on the next 250 ms pump
          // tick. Tool events are low-frequency; without this the page looked
          // frozen while the model was working.
          if (is_active) {
            bool panel_live = subagent_detail_visible(sub_id);
            if (!panel_live && !st_.side_collapsed) {
              for (size_t sti = 0; sti < st_.side_tabs.size(); ++sti) {
                if (st_.side_tabs[sti].id == st_.active_side &&
                    st_.side_tabs[sti].kind == "subagents") {
                  panel_live = true;
                  break;
                }
              }
            }
            if (panel_live) render();
          }
        }
        if (inline_step) {
          std::vector<comp::ChatMsg>& msgs =
              is_active ? st_.messages : views_.get_or_create(sid).messages;
          int& total =
              is_active ? st_.history_total : views_.get_or_create(sid).history_total;
          comp::ChatMsg& msg =
              ensure_turn_message(msgs, &next_live_uid_, &next_msg_rev_, now_ms());
          apply_live(&msg.tools);
          msg.rev = next_msg_rev_++;
        }
      }
      // The pump paints live rows at a human pace; no render per event.
      subagent_stream_dirty_ = true;
      return;
    }
    if (event == "stream.delta") {
      std::string piece = jsonutil::get<std::string>(payload, "text", "");
      if (!sub_id.empty()) {
        std::vector<AppState::SubagentRow>& rows =
            is_active ? st_.subagents : views_.get_or_create(sid).subagents;
        for (size_t k = 0; k < rows.size(); ++k) {
          if (rows[k].id != sub_id) continue;
          rows[k].live_text += piece;
          if (rows[k].live_text.size() > 2000) {
            rows[k].live_text.erase(0, rows[k].live_text.size() - 2000);
          }
          break;
        }
        // The detail tab is a SEPARATE copy of the row (fetched when it opened).
        //
        // NOT GATED ON `loaded`: the record request is in flight for as long as the
        // backend takes, and every delta that arrives meanwhile used to be dropped
        // into nothing. Opening the page on a RUNNING agent therefore showed no
        // live process at all - the text only appeared once the agent finished and
        // the record arrived ("跑完才渲染"). Accumulating unconditionally is safe:
        // the load path merges the row's live fields when it lands.
        std::map<std::string, AppState::SubagentDetail>::iterator dit =
            st_.subagent_details.find(sub_id);
        if (dit != st_.subagent_details.end()) {
          dit->second.row.live_text += piece;
          if (dit->second.row.live_text.size() > 2000) {
            dit->second.row.live_text.erase(
                0, dit->second.row.live_text.size() - 2000);
          }
          const int64_t now = now_ms();
          bool panel_live = subagent_detail_visible(sub_id);
          if (!panel_live && !st_.side_collapsed) {
            for (size_t sti = 0; sti < st_.side_tabs.size(); ++sti) {
              if (st_.side_tabs[sti].id == st_.active_side &&
                  st_.side_tabs[sti].kind == "subagents") {
                panel_live = true;
                break;
              }
            }
          }
          if (is_active && panel_live &&
              now - last_subagent_detail_paint_ms_ >= 150) {
            last_subagent_detail_paint_ms_ = now;
            render();
          }
        }
      }
      // The subagent's prose stays in ITS record. Mirroring it into the main
      // message as "子代理过程" was the leftover the user spotted: the main
      // transcript showed the subagent's narration under a label of its own.
      // Its tool rows are still mirrored above (complete_step runs inline);
      // the text is not.
      // No render per delta: the pump paints the live preview at a human pace.
      subagent_stream_dirty_ = true;
    }
    return;
  }
  // A fast stream delivers hundreds of deltas in one poll burst. Rendering once
  // per delta starves the browser's event loop: the next poll never runs, and
  // the transcript appears frozen until the burst ends - which is exactly the
  // "it is not really streaming" feeling. Deltas only append text, so they are
  // coalesced: mark dirty, let pump() paint at most every ~50 ms. (The `coalesced`
  // flag itself lives in on_backend_event, which owns the outer paint decision;
  // this function paints its own case inline below.)
  // only touch views_ for a background session; a fresh one gets the default
  // panels seeded so opening it later does not look empty
  SessionView* vp = nullptr;
  if (!is_active) vp = &views_.get_or_create(sid);
  // ---- session-scoped state that must follow a BACKGROUND tab too ----
  // These used to live only in on_backend_event's active branch, so a background
  // session's auto-round/checklist updates were silently dropped and the tab
  // showed stale state when switched to.
  if (event == "auto.next") {
    ++turn_epoch_by_sid_[sid.empty() ? st_.active_tab : sid];
    int round = static_cast<int>(jsonutil::get_int(payload, "round", 1));
    std::string reason = jsonutil::get<std::string>(payload, "reason", "");
    // 自动续跑必须渲染成 SYSTEM 分隔条，和重进会话时一模一样。
    //
    // It used to be pushed into the current turn's `notices` (the work log,
    // collapsed by default), while `turn_to_message` renders a stored auto round
    // as a standalone system divider with the round number. So the SAME round
    // looked like a divider after a reload and like a hidden log line while it
    // ran - the user's "实时的工作UI和重进的不一定长一个样，比如自动续跑只有重进
    // 才显示". One message shape, two paths, same output.
    std::string label = tr("自动继续 · 第 ") + itos(round) + tr(" 轮");
    if (!reason.empty()) label += "：" + reason;
    auto append_divider = [&](std::vector<comp::ChatMsg>& msgs) {
      // Do not stack two dividers for one round (auto.next can arrive twice if a
      // retry re-announces it).
      if (!msgs.empty() && msgs.back().role == "system" &&
          msgs.back().text.compare(0, 4, "自动继续") == 0) {
        msgs.back().text = label;
        msgs.back().rev = next_msg_rev_++;
        return;
      }
      comp::ChatMsg sys;
      sys.role = "system";
      sys.text = label;
      sys.rev = next_msg_rev_++;
      sys.uid = next_live_uid_++;
      msgs.push_back(sys);
    };
    if (is_active) {
      update([&](AppState& s) {
        s.auto_round = round;
        s.turn_running = true;
        s.suspended = false;
        append_divider(s.messages);
      });
      if (!sid.empty()) {
        for (size_t i = 0; i < st_.projects.size(); ++i) load_sessions(i);
      }
    } else {
      vp->auto_round = round;
      vp->turn_running = true;
      vp->suspended = false;
      append_divider(vp->messages);
    }
    return;
  }
  if (event == "auto.halted") {
    std::string reason = jsonutil::get<std::string>(payload, "reason", "");
    std::string note = reason.empty() ? tr("自动继续已停止")
                                      : (tr("自动继续已停止：") + reason);
    if (is_active) {
      update([&](AppState& s) {
        s.auto_round = 0;
        s.turn_running = false;
        s.stop_pending = false;
      });
      // Attach to the turn that just ended; do NOT create a new empty streaming
      // bubble just to hold a note.
      add_work_notice(note);
    } else {
      vp->auto_round = 0;
      vp->turn_running = false;
      vp->stop_pending = false;
      bool placed = false;
      for (size_t i = vp->messages.size(); i-- > 0;) {
        if (vp->messages[i].role != "assistant") continue;
        vp->messages[i].notices.push_back(note);
        vp->messages[i].rev = next_msg_rev_++;
        placed = true;
        break;
      }
      if (!placed) {
        comp::ChatMsg sys;
        sys.role = "system";
        sys.text = note;
        sys.rev = next_msg_rev_++;
        vp->messages.push_back(sys);
      }
    }
    return;
  }
  if (event == "todo.updated") {
    std::vector<AppState::TodoItem> list =
        parse_todo_items(payload.contains("items") ? payload["items"] : Json::array());
    // The host tags the list with its OWNER (a session id for the main agent, a
    // subagent id for its private tree). A subagent's checklist must not replace
    // the session's.
    std::string owner = jsonutil::get<std::string>(payload, "owner", "");
    std::string routed = sid.empty() ? st_.active_tab : sid;
    if (!owner.empty() && !routed.empty() && owner != routed) return;
    if (is_active) {
      bool was_empty = st_.todos.empty();
      st_.todos = list;
      if (!list.empty() && was_empty) st_.todo_open = true;
    } else {
      bool was_empty = vp->todos.empty();
      vp->todos = list;
      if (!list.empty() && was_empty) vp->todo_open = true;
    }
    return;
  }
  if (event == "context.compressed") {
    std::string mode = jsonutil::get<std::string>(payload, "mode", "full");
    int dropped = static_cast<int>(jsonutil::get_int(payload, "droppedTurns", 0));
    int64_t est = jsonutil::get_int(payload, "estTokens", -1);
    if (is_active) {
      if (mode == "short-view") {
        st_.toast = "上下文窗口不足：已把全部历史进一步压缩成摘要（完整记录仍在会话里，未截断消息）";
        st_.toast_deadline_ms = now_ms() + kToastMs * 2;
      } else {
        st_.toast = "上下文已压缩：全部历史 → 摘要（完整记录仍在会话里）" +
                    (dropped > 0 ? "（本次折叠 " + itos(dropped) + " 条）" : "");
        st_.toast_deadline_ms = now_ms() + kToastMs;
      }
      st_.context_compacted = true;
      // The level must reflect the NEXT request (the summary), not the request
      // that triggered compaction. Otherwise the UI keeps showing 80%/54% next
      // to a session whose prompt is now the ~10% summary.
      if (est > 0 && st_.context_window > 0) {
        st_.context_tokens = est;
        st_.context_pct = static_cast<int>(est * 100 / st_.context_window);
      }
    } else if (vp) {
      vp->context_compacted = true;
      if (est > 0 && vp->context_window > 0) {
        vp->context_tokens = est;
        vp->context_pct = static_cast<int>(est * 100 / vp->context_window);
      }
    }
  } else if (event == "steering.applied") {
    std::string text = jsonutil::get<std::string>(payload, "text", "");
    std::vector<comp::ChatMsg>& msgs = is_active ? st_.messages : vp->messages;
    // The item is now part of the request (the backend already appended it as a
    // user message), so it can no longer be edited. Move it from the queue into
    // the transcript in THIS event - waiting for steering.list left an editable-
    // looking row above the composer for seconds after the model had moved on.
    {
      Json& items =
          is_active ? st_.steering_items : views_.get_or_create(sid).steering_items;
      // REMOVE BY ID. Matching the merged text was wrong in both directions: a
      // row whose text is a PREFIX of another survived (the merge contains it),
      // and a row was dropped when its text gained a separator on join - the
      // "引导偶发不消失/误消失" report. Placeholders (id -1) still go: their own
      // reply replaces them.
      std::set<int> consumed;
      if (payload.contains("ids") && payload["ids"].is_array()) {
        for (auto& v : payload["ids"]) {
          if (v.is_number()) consumed.insert(static_cast<int>(v.get<int64_t>()));
        }
      }
      for (size_t i = 0; i < items.size();) {
        const int iid = static_cast<int>(jsonutil::get_int(items[i], "id", 0));
        if (consumed.count(iid) || iid == -1) {
          items.erase(items.begin() + static_cast<long>(i));
        } else {
          ++i;
        }
      }
    }
    int64_t anchor = jsonutil::get_int(payload, "tools", -1);
    if (!text.empty()) {
      comp::ChatMsg* target = nullptr;
      for (size_t i = msgs.size(); i-- > 0;) {
        if (msgs[i].role == "assistant") {
          target = &msgs[i];
          break;
        }
      }
      if (!target) {
        int& total = is_active ? st_.history_total : vp->history_total;
        target = &ensure_turn_message(msgs, &next_live_uid_, &next_msg_rev_, now_ms());
      }
      if (target) {
        target->guidance.push_back(text);
        target->guidance_after.push_back(anchor >= 0
                                             ? static_cast<size_t>(anchor)
                                             : target->tools.size());
        target->work_open = true;
        target->rev = next_msg_rev_++;
      }
    }
    if (is_active) render();
    if (!sid.empty()) refresh_steering(sid);  // reconcile with the host queue
  } else if (event == "turn.started") {
    ++turn_epoch_by_sid_[sid.empty() ? st_.active_tab : sid];
    // A send made while the UI believed a turn was running drew no bubble. If
    // the backend actually STARTED a turn, this event is the first proof: put
    // the question in now, BEFORE ensure_turn_message adds the answer slot.
    auto insert_pending_user = [&](std::vector<comp::ChatMsg>& msgs, int& total) {
      if (pending_guidance_text_.empty() || pending_guidance_sid_ != sid) return;
      comp::ChatMsg u;
      u.role = "user";
      u.text = pending_guidance_text_;
      u.time = "刚刚";
      u.rev = next_msg_rev_++;
      u.uid = next_live_uid_++;
      msgs.push_back(u);
      ++total;
      pending_guidance_text_.clear();
      pending_guidance_sid_.clear();
    };
    // The turn is in flight now: the composer's primary button becomes 中止, and
    // any parked state is stale (a new turn is running). The interrupt bar must
    // disappear NOW - a new turn means the task is no longer parked.
    if (is_active) {
      update([&](AppState& s) {
        s.turn_running = true;
        s.suspended = false;
        s.interrupted = false;
        s.interrupt_reason.clear();
        insert_pending_user(s.messages, s.history_total);
        // The optimistic assistant bubble is created here, not in the send
        // click: a send that the backend turned into guidance starts no turn,
        // and an eager bubble would remain as a phantom empty answer.
        ensure_turn_message(s.messages, &next_live_uid_, &next_msg_rev_, now_ms());
      });
    } else {
      vp->turn_running = true;
      vp->suspended = false;
      vp->interrupted = false;
      vp->interrupt_reason.clear();
      insert_pending_user(vp->messages, vp->history_total);
      ensure_turn_message(vp->messages, &next_live_uid_, &next_msg_rev_, now_ms());
    }
  } else if (event == "loop.resumed") {
    ++turn_epoch_by_sid_[sid.empty() ? st_.active_tab : sid];
    // 继续 starts a turn WITHOUT turn.started, so the interrupt bar used to stay
    // on screen for the whole continuation and every further click started
    // another continue. Clear it (and show the turn as running) the moment the
    // backend confirms the continuation.
    if (is_active) {
      update([&](AppState& s) {
        s.interrupted = false;
        s.interrupt_reason.clear();
        s.turn_running = true;
        s.suspended = false;
        // 继续 does not emit turn.started, so the live stopwatch had no message
        // to hang on and only appeared after the first tool finished. Mark the
        // resumed answer streaming now.
        comp::ChatMsg& msg = ensure_turn_message(s.messages, &next_live_uid_, &next_msg_rev_, now_ms());
        msg.streaming = true;
        msg.now_ms = now_ms();
        if (msg.started_at <= 0) msg.started_at = now_ms();
        msg.rev = next_msg_rev_++;
      });
    } else {
      vp->interrupted = false;
      vp->interrupt_reason.clear();
      vp->turn_running = true;
      vp->suspended = false;
      comp::ChatMsg& msg = ensure_turn_message(vp->messages, &next_live_uid_, &next_msg_rev_, now_ms());
      msg.streaming = true;
      msg.now_ms = now_ms();
      if (msg.started_at <= 0) msg.started_at = now_ms();
      msg.rev = next_msg_rev_++;
    }
    if (is_active) render();
  } else if (event == "thinking.delta") {
    std::string text = jsonutil::get<std::string>(payload, "text", "");
    std::vector<comp::ChatMsg>& m = is_active ? st_.messages : vp->messages;
    int& total = is_active ? st_.history_total : vp->history_total;
    comp::ChatMsg& msg = ensure_turn_message(m, &next_live_uid_, &next_msg_rev_, now_ms());
    const size_t after = msg.tools.size();
    if (!msg.thoughts.empty() && msg.thoughts.back().after == after &&
        msg.thoughts.back().streaming) {
      msg.thoughts.back().text += text;
      msg.thoughts.back().rev = next_msg_rev_++;
    } else if (!comp::text_is_blank(text)) {
      // Do not OPEN a reasoning row on a bare "\n" delta. If real text follows
      // it starts its own row; a whitespace-only segment is never visible.
      comp::ChatMsg::ThinkBlock b;
      b.text = text;
      b.after = after;
      b.open = true;
      b.streaming = true;
      b.rev = next_msg_rev_++;
      msg.thoughts.push_back(b);
    }
    msg.streaming = true;
    msg.rev = next_msg_rev_++;
    msg.now_ms = now_ms();
    if (!is_active) return;
    int64_t now = now_ms();
    if (now - last_stream_paint_ms_ >= 25) {
      last_stream_paint_ms_ = now;
      stream_dirty_ = false;
      render();
    } else {
      stream_dirty_ = true;
    }
  } else if (event == "stream.delta") {
    std::string text = jsonutil::get<std::string>(payload, "text", "");
    std::vector<comp::ChatMsg>& m = is_active ? st_.messages : vp->messages;
    int& total = is_active ? st_.history_total : vp->history_total;
    // A NEW reply starts a NEW message. Testing only `role != "assistant"` was
    // wrong: the previous turn's answer is also an assistant message (just no
    // longer streaming), so the next turn's text was appended onto it - two
    // answers fused into one bubble. ensure_turn_message owns the creation so
    // every event that can open a turn (delta / tool.start / interim) agrees on
    // the message's defaults, including the work fold being open while it runs.
    comp::ChatMsg& msg = ensure_turn_message(m, &next_live_uid_, &next_msg_rev_, now_ms());
    // The answer started: reasoning has ended, fold its segments.
    for (auto& tb : msg.thoughts) {
      if (!tb.streaming) continue;
      tb.streaming = false;
      tb.open = false;
      tb.rev = next_msg_rev_++;
    }
    msg.text += text;
    msg.streaming = true;
    msg.rev = next_msg_rev_++;
    // PAINT NOW, not on a timer. The SSE frame that delivered this delta is a
    // normal task, so painting from here is not throttled; a timer-driven paint
    // is (Chrome clamps timers in occluded/background pages to ~1 Hz, which made
    // a whole reply appear in one or two lumps after it had finished).
    //
    // The 25 ms floor is self-clocking rather than a timer: while deltas keep
    // arriving, the next one past the floor does the paint; when they stop,
    // turn.done paints the final state. Nothing depends on setInterval.
    int64_t now = now_ms();
    // Stamp the live counter on the same clock that paints it: pump() may be
    // throttled to 1 Hz in an occluded tab, and the elapsed time must still move
    // while deltas keep arriving.
    msg.now_ms = now;
    // A background session's delta updates its stashed view only; rendering or
    // following the scroll here repainted the ACTIVE transcript and pulled it to
    // the bottom while the user was reading something else.
    if (!is_active) return;
    if (now - last_stream_paint_ms_ >= 25) {
      last_stream_paint_ms_ = now;
      stream_dirty_ = false;
      render();
      follow_history_if_pinned();
    } else {
      stream_dirty_ = true;
    }
  } else if (event == "turn.done") {
    // Any loopState request issued before this terminal event must not apply a
    // stale "running" reply afterwards.
    ++turn_epoch_by_sid_[sid.empty() ? st_.active_tab : sid];
    // The final paint of the turn: flush any delta held back by the 25 ms floor.
    stream_dirty_ = false;
    // A turn that finished while you were looking at it is NOT news: mark the
    // session as seen, or its blue "done" dot would appear on a transcript you
    // just watched finish.
    if (is_active && !sid.empty()) {
      session_seen_ms_[sid] = wall_ms();
      call_async("session.markSeen", Json{{"sid", sid}, {"ms", session_seen_ms_[sid]}});
    }
    // A turn just spent credit: refresh the provider balances (the usage page and
    // the sidebar show them). Throttled inside load_balances.
    load_balances(true);
    // The turn's LAST checklist edit may have raced its event: force one read at
    // the authoritative end-of-turn moment (the loop used the host's list to
    // decide whether to continue).
    if (!sid.empty()) refresh_session_todos(sid);
    // The turn is over: the primary button goes back to 发送. Derived from the
    // event, not from a click, so it cannot drift from the backend.
    if (is_active) {
      update([&](AppState& s) {
        s.turn_running = false;
        s.stop_pending = false;
        // The auto round that just ENDED is over. If another one follows,
        // auto.next (emitted right after turn.done) sets this again; leaving it
        // set made the session dot spin forever after the last auto round.
        s.auto_round = 0;
      });
    } else {
      vp->turn_running = false;
      vp->stop_pending = false;
      vp->auto_round = 0;
    }
    std::vector<comp::ChatMsg>& m = is_active ? st_.messages : vp->messages;
    if (!m.empty() && m.back().role == "assistant") {
      m.back().streaming = false;
      // A turn is over: every reasoning segment is over too, so fold it.
      for (auto& th : m.back().thoughts) {
        th.streaming = false;
        th.open = false;
        th.rev = next_msg_rev_++;
      }
      // The work is done: fold the process. You watch it while it runs; after
      // that the answer is what you reread, and a long tool log above it buries
      // the reply. A reopened transcript starts folded too, so live and stored
      // now agree. One click reopens it.
      m.back().work_open = false;
      m.back().work_touched = false;
      m.back().work_seq = next_msg_rev_++;  // fold transition (see work_seq)
      // Prefer the backend's own start/end: it knows when the request went out,
      // while the UI only sees the first delta. Falling back to local times
      // keeps the counter correct if an older backend sends no timestamps.
      int64_t be = jsonutil::get_int(payload, "endedAt", 0);
      int64_t bs = jsonutil::get_int(payload, "startedAt", 0);
      m.back().ended_at = be > 0 ? be : now_ms();
      if (bs > 0) m.back().started_at = bs;
      if (m.back().started_at <= 0) m.back().started_at = m.back().ended_at;
      // The provider's own stop reason. A relay that cuts the stream mid-answer
      // reports "length"/"content_filter" (or nothing while the text is visibly
      // truncated); showing it explains the break instead of leaving a clipped
      // answer that looks complete.
      std::string stop_reason =
          jsonutil::get<std::string>(payload, "stopReason", "");
      if (!stop_reason.empty()) m.back().stop_reason = stop_reason;
      m.back().rev = next_msg_rev_++;
    }
    // A "send now" guidance whose turn finished before the abort landed: send
    // it as the next continuation now (only that item; the queue is untouched).
    if (is_active) flush_pending_now(sid.empty() ? st_.active_tab : sid);
    std::string usage_sid = sid.empty() ? st_.active_tab : sid;
    if (!usage_sid.empty()) {
      if (is_active) {
        st_.session_usage_loaded = false;
      } else {
        vp->session_usage_loaded = false;
      }
      load_session_usage(usage_sid);
      // Reconcile the composer with the BACKEND after the turn: a stale
      // session.loopState reply from before the turn could otherwise leave 中止
      // on screen (refresh_loop_state only honours the newest request).
      if (is_active) refresh_loop_state(usage_sid);
    }
  } else if (event == "loop.usage") {
    // Per-CALL usage: the side panel's context level / cache / this-turn numbers
    // move as each model round comes back, instead of jumping once at turn end.
    // Everything here is a FACT the provider reported for THAT call. A background
    // session is skipped: its panel numbers are re-read from usage.session when
    // the tab is opened.
    if (!is_active) return;
    int64_t in = jsonutil::get_int(payload, "in", -1);
    int64_t out = jsonutil::get_int(payload, "out", -1);
    int64_t cached = jsonutil::get_int(payload, "cached", -1);
    bool cache_known = jsonutil::get<bool>(payload, "cacheKnown", false);
    double cost = jsonutil::get_number(payload, "cost", 0.0);
    std::string cost_kind = jsonutil::get<std::string>(payload, "costKind", "");
    update([&](AppState& s) {
      if (in >= 0) {
        s.turn_in = in;
        if (out >= 0) s.turn_out = out;
        s.context_tokens = in;
        if (s.context_window > 0) {
          s.context_pct = static_cast<int>(in * 100 / s.context_window);
        }
        // Between the authoritative usage.session refreshes (turn.done), keep a
        // running total so "累计 tokens" does not freeze mid-turn.
        if (s.session_tokens_in >= 0) s.session_tokens_in += in;
        if (out >= 0 && s.session_tokens_out >= 0) s.session_tokens_out += out;
      }
      // Cache hit = cached input / total input. Only shown when the endpoint
      // actually reported a cache figure; a provider that says nothing is "—",
      // not "0%".
      if (cache_known && cached >= 0 && in > 0) {
        s.cache_reported = true;
        s.session_cache_tokens = cached;
        s.cache_hit_pct = static_cast<int>(cached * 100 / in);
      }
      if (!cost_kind.empty()) {
        s.turn_cost_kind = cost_kind;
        s.turn_cost_micros = static_cast<int64_t>(cost * 1000000.0);
        if (cost_kind == "money" && cost > 0) {
          char buf[48];
          std::snprintf(buf, sizeof(buf), "¥%.4f", cost);
          s.session_cost = buf;
        }
      }
    });
  } else if (event == "assistant.interim") {
    // A round of the turn finished with narration (the model talking to itself
    // between tool calls). File it under the CURRENT assistant message's work log
    // instead of appending it to the answer: it is process, not the answer, and
    // gluing it on made the reply look like it repeated itself.
    std::string text = jsonutil::get<std::string>(payload, "text", "");
    std::vector<comp::ChatMsg>& m = is_active ? st_.messages : vp->messages;
    if (!text.empty()) {
      comp::ChatMsg& msg = ensure_turn_message(m, &next_live_uid_, &next_msg_rev_, now_ms());
      // The same round text ALREADY reached the answer through stream.delta: the
      // provider streams the narration like any other text, and the loop only
      // learns at the end of the round that it was narration. Leaving it there
      // showed the process twice (in the fold AND as the reply), and because a
      // stored turn keeps narration only in `interim`, reopening the session - or
      // switching away and back, which rebuilds from the store - made it vanish.
      // Move it out of the answer so the live transcript matches the saved one.
      std::string& ans = msg.text;
      if (ans.size() >= text.size() &&
          ans.compare(ans.size() - text.size(), text.size(), text) == 0) {
        ans.erase(ans.size() - text.size());
      } else {
        size_t at = ans.rfind(text);
        if (at != std::string::npos) ans.erase(at, text.size());
      }
      msg.interim.push_back(text);
      // Narration means the reasoning segment is over.
      for (auto& th : msg.thoughts) {
        if (!th.streaming) continue;
        th.streaming = false;
        th.open = false;
        th.rev = next_msg_rev_++;
      }
      // The anchor: how many tools had already run when this note arrived.
      int64_t done = jsonutil::get_int(payload, "tools", -1);
      msg.interim_after.push_back(
          done >= 0 ? static_cast<size_t>(done) : msg.tools.size());
      msg.rev = next_msg_rev_++;
      if (is_active) render();
    }
  } else if (event == "tool.start") {
    // A tool was invoked. Show it IMMEDIATELY with its arguments: a slow tool
    // (build, fetch) otherwise leaves the transcript looking frozen, and once it
    // finishes the block already exists so `tool.update` just fills it in.
    //
    // The assistant message is CREATED here when it does not exist yet. A model
    // that opens a turn with a pure tool call (no text) emits no stream.delta, so
    // there was no assistant message - and the old `m.back().role == "assistant"`
    // test then dropped the block entirely. That is why the work log was missing
    // and why the live timer never appeared for those turns.
    std::string name = jsonutil::get<std::string>(payload, "name", "");
    std::vector<comp::ChatMsg>& m = is_active ? st_.messages : vp->messages;
    if (!name.empty()) {
      comp::ChatMsg& msg = ensure_turn_message(m, &next_live_uid_, &next_msg_rev_, now_ms());
      // A tool starts: the reasoning segment that led to it is over.
      for (auto& th : msg.thoughts) {
        if (!th.streaming) continue;
        th.streaming = false;
        th.open = false;
        th.rev = next_msg_rev_++;
      }
      comp::ToolBlock tb;
      tb.name = name;
      tb.summary = tr("运行中…");
      tb.running = true;
      // The ARGUMENTS are this block's input. They used to be written into
      // `detail`, which tool.update then overwrote with the result - so the row
      // looked like it never received a request. An empty object is not an
      // input: `{}` would render as a labelled section holding two braces.
      if (payload.contains("args") && payload["args"].is_object() &&
          !payload["args"].empty()) {
        tb.input = cut_display(dump_safe(payload["args"], 2), 6000,
                               "\n… (输入已截断)");
      }
      // Identity for tool_block_cached: an unchanged row yields the same VNode
      // on later renders instead of copying its strings again.
      tb.rev = next_msg_rev_++;
      // THE PARENT ROW GOES ABOVE ITS CHILDREN.
      //
      // The parallel pre-pass spawns every delegation FIRST, so a subagent's
      // tool rows reach the UI before the `complete_step` row that started them.
      // Appending here put the parent AFTER those children: the log showed an
      // indented run with no visible call above it ("发起的调用的框怎么没了").
      // A trailing run of nested rows therefore belongs to the row being added,
      // and it is inserted before them.
      size_t at = msg.tools.size();
      while (at > 0 && msg.tools[at - 1].indent > 0) --at;
      if (at >= msg.tools.size()) {
        msg.tools.push_back(tb);
      } else {
        msg.tools.insert(msg.tools.begin() + static_cast<long>(at), tb);
      }
      msg.rev = next_msg_rev_++;
      if (is_active) render();
    }
  } else if (event == "tool.update") {
    std::string name = jsonutil::get<std::string>(payload, "name", "");
    bool ok = jsonutil::get<bool>(payload, "ok", true);
    std::string detail = jsonutil::get<std::string>(payload, "detail", "");
    Json args = payload.contains("args") ? payload["args"] : Json::object();
    std::string summary = tool_display_summary(name, args, detail, ok);
    // A subagent tool's result carries the id it created, so the work-log row can
    // offer "打开记录". Without it the row only proved a subagent had run.
    std::string subagent_id;
    if (name == "subagent_spawn" || name == "subagent_follow_up" ||
        name == "complete_step" || name == "research_step") {
      try {
        Json d = Json::parse(detail);
        subagent_id = jsonutil::get<std::string>(d, "id", "");
      } catch (...) {
      }
    }
    std::vector<comp::ChatMsg>& m = is_active ? st_.messages : vp->messages;
    {
      // Same rule as tool.start: a tool.update can arrive for a turn whose
      // assistant message was never created (pure tool-call round), and the block
      // must still be recorded.
      comp::ChatMsg& msg = ensure_turn_message(m, &next_live_uid_, &next_msg_rev_, now_ms());
      // Complete the block `tool.start` created for this call. Matching by name
      // is enough: the loop runs one tool at a time, so the newest unfinished
      // block with that name IS this call. Creating a second block here (the old
      // behaviour) doubled every row: "running" plus "ok".
      comp::ToolBlock* slot = nullptr;
      for (size_t i = msg.tools.size(); i-- > 0;) {
        if (msg.tools[i].running && msg.tools[i].name == name) {
          slot = &msg.tools[i];
          break;
        }
      }
      if (!slot) {
        // A delegation's row goes ABOVE the children the parallel pre-pass has
        // already created for it (see the same rule in tool.start).
        size_t at = msg.tools.size();
        while (at > 0 && msg.tools[at - 1].indent > 0) --at;
        msg.tools.insert(msg.tools.begin() + static_cast<long>(at),
                         comp::ToolBlock());
        slot = &msg.tools[at];
      }
      slot->name = name;
      slot->ok = ok;
      slot->running = false;
      slot->summary = !summary.empty() ? summary : (ok ? "ok" : "failed");
      if (!detail.empty()) slot->detail = detail;
      if (!subagent_id.empty()) slot->subagent_id = subagent_id;
      // The row changed -> new cache identity (see tool_block_cached).
      slot->rev = next_msg_rev_++;
      msg.rev = next_msg_rev_++;
      if (is_active) render();
    }
    // A terminal tool can leave a REAL terminal behind (background spawn, or a
    // foreground command that hit its budget and was handed to the background).
    // The drawer must agree with the backend immediately, not after the user
    // closes and reopens it: the tool row saying "completed" while no terminal
    // exists is exactly the UI/backend split.
    if (is_active && !sid.empty() &&
        (name == "terminal_exec" || name == "terminal_spawn" ||
         name == "terminal_kill")) {
      load_terminals(sid);
    }
  } else if (event == "subagent.done") {
    std::string id = jsonutil::get<std::string>(payload, "id", "");
    std::string summary = jsonutil::get<std::string>(payload, "summary", "");
    std::string kind = jsonutil::get<std::string>(payload, "kind", "");
    std::string task = jsonutil::get<std::string>(payload, "task", "");
    bool failed = jsonutil::get<bool>(payload, "failed", false) ||
                  jsonutil::get<std::string>(payload, "status", "") == "failed";
    int64_t ended = jsonutil::get_int(payload, "endedAt", 0);
    std::vector<AppState::SubagentRow>& subs = is_active ? st_.subagents : vp->subagents;
    bool found = false;
    for (size_t i = 0; i < subs.size(); ++i) {
      if (subs[i].id != id) continue;
      found = true;
      subs[i].status = failed ? "failed" : "done";
      // A complete-step is moved from the inline view into the subagent panel
      // HERE, when its work is finished - not before. The live rows are now
      // represented by the stored transcript the detail page fetches.
      subs[i].pending = false;
      subs[i].live_text.clear();
      std::vector<comp::ToolBlock>().swap(subs[i].live_tools);
      if (!summary.empty()) subs[i].summary = summary;
      if (ended > 0) subs[i].ended_at = ended;
      if (subs[i].ended_at <= 0) subs[i].ended_at = now_ms();
    }
    if (!found && kind == "complete-step" && !id.empty()) {
      AppState::SubagentRow row;
      row.id = id;
      row.kind = kind;
      row.task = task;
      row.status = failed ? "failed" : "done";
      row.summary = summary;
      row.started_at = now_ms();
      row.ended_at = ended > 0 ? ended : now_ms();
      subs.push_back(row);
    }
    // The live process text was the inline view of the work. Once it reports,
    // fold that view back: the record stays in the subagent panel and the main
    // transcript keeps only the tool row + summary.
    std::vector<comp::ChatMsg>& msgs = is_active ? st_.messages : vp->messages;
    // AN emit_steps WORKER'S ROW IS COMPLETED IN PLACE.
    //
    // It was inserted by subagent.started as a nested row under the emit_steps
    // call; without this it would spin forever ("运行中") after the agent
    // reported back.
    for (size_t i = 0; i < msgs.size(); ++i) {
      bool touched = false;
      for (size_t k = 0; k < msgs[i].tools.size(); ++k) {
        comp::ToolBlock& tb = msgs[i].tools[k];
        if (tb.key != "step:" + id) continue;
        tb.running = false;
        tb.ok = !failed;
        tb.summary = !summary.empty()
                         ? summary
                         : (failed ? std::string("failed") : std::string("done"));
        tb.rev = next_msg_rev_++;
        touched = true;
      }
      if (touched) msgs[i].rev = next_msg_rev_++;
    }
    const std::string row_prefix = "sub:" + id + ":";
    for (size_t i = 0; i < msgs.size(); ++i) {
      bool touched = false;
      // Move the complete-step's real tool rows out of the main log: they now
      // live in the subagent panel's transcript.
      std::vector<comp::ToolBlock>& tools = msgs[i].tools;
      for (size_t k = 0; k < tools.size();) {
        if (tools[k].key.compare(0, row_prefix.size(), row_prefix) == 0) {
          tools.erase(tools.begin() + static_cast<long>(k));
          touched = true;
        } else {
          ++k;
        }
      }
      if (touched) msgs[i].rev = next_msg_rev_++;
    }
    // The step's SUMMARY is NOT copied into the transcript: it is the tool
    // RESULT and already visible in the collapsed tool row. Appending it to
    // `notices` here (on top of the stored-turn path doing the same) is what
    // made a step report show up twice and read like a message from the main
    // agent - the user's
    // "怎么 complete_step 还有子代理过程啊？不是早就让删了吗" and, before that,
    // "仍是那个样（甚至显示两遍）",
    // Its real content stays reachable: the tool row has the subagent id, and
    // the record opens from the side panel.
    // A transcript tab for this agent should show the final state too (it was
    // opened while the agent was still running, which is the common case).
    std::map<std::string, AppState::SubagentDetail>::iterator d =
        st_.subagent_details.find(id);
    if (d != st_.subagent_details.end()) {
      d->second.row.status = failed ? "failed" : "done";
      d->second.row.pending = false;
      d->second.row.live_text.clear();
      std::vector<comp::ToolBlock>().swap(d->second.row.live_tools);
      if (!summary.empty()) d->second.row.summary = summary;
      if (ended > 0) d->second.row.ended_at = ended;
      if (d->second.loaded) load_subagent_detail(id);
    }
  } else if (event == "subagent.started") {
    // A NEW subagent gets its row here. The panel's rows come from
    // `subagent.list`, which was fetched when the tab was opened - a subagent
    // that starts AFTER that had no row at all, so its live text (the tagged
    // stream.delta events look the row up by id) was dropped and the tab badge
    // stayed at the old count.
    std::string id = jsonutil::get<std::string>(payload, "id", "");
    if (!id.empty()) {
      std::vector<AppState::SubagentRow>& subs =
          is_active ? st_.subagents : vp->subagents;
      bool known = false;
      for (size_t i = 0; i < subs.size(); ++i) {
        if (subs[i].id == id) { known = true; break; }
      }
      if (!known) {
        AppState::SubagentRow row;
        row.id = id;
        row.kind = jsonutil::get<std::string>(payload, "kind", "");
        row.task = jsonutil::get<std::string>(payload, "task", "");
        row.model = jsonutil::get<std::string>(payload, "model", "");
        row.status = "running";
        // Listed immediately: the panel is where you watch work happen, and a
        // running agent that is missing from it is the "子代理加载不出来" report.
        row.pending = false;
        row.started_at = now_ms();
        // Nesting: a subagent spawned BY a subagent records that parent, so the
        // panel can indent it under its owner.
        row.parent_id = jsonutil::get<std::string>(payload, "parentId", "");
        row.depth = static_cast<int>(jsonutil::get_int(payload, "depth", 1));
        subs.push_back(row);
      }
      // AN emit_steps WORKER GETS A NESTED ROW UNDER THE emit_steps CALL.
      //
      // The main log showed only the `emit_steps` call itself, so N parallel
      // agents were invisible while they worked ("emit_steps 都没有在下面显示所有的
      // 子代理"). Each worker now gets ONE row (indent 1) under that call,
      // carrying its subagent id so "打开记录" reaches the transcript. Its inner
      // tool rows are NOT inlined - N streams interleaved would bury the answer.
      const std::string kind = jsonutil::get<std::string>(payload, "kind", "");
      if (kind == "step") {
        std::vector<comp::ChatMsg>& msgs =
            is_active ? st_.messages : vp->messages;
        comp::ChatMsg& msg =
            ensure_turn_message(msgs, &next_live_uid_, &next_msg_rev_, now_ms());
        long parent_at = -1;
        for (long i = static_cast<long>(msg.tools.size()) - 1; i >= 0; --i) {
          const comp::ToolBlock& cand = msg.tools[static_cast<size_t>(i)];
          if (cand.indent != 0) continue;
          if (cand.name == "emit_steps") { parent_at = i; break; }
        }
        if (parent_at >= 0) {
          comp::ToolBlock child;
          child.key = "step:" + id;
          child.name = "step";
          child.summary = jsonutil::get<std::string>(payload, "task", "");
          child.running = true;
          child.indent = 1;
          child.subagent_id = id;
          child.rev = next_msg_rev_++;
          long at = parent_at + 1;
          while (at < static_cast<long>(msg.tools.size()) &&
                 msg.tools[static_cast<size_t>(at)].indent > 0) {
            ++at;
          }
          msg.tools.insert(msg.tools.begin() + at, child);
          msg.rev = next_msg_rev_++;
        }
      }
    }
  } else if (event == "terminal.exit") {
    std::string tid = jsonutil::get<std::string>(payload, "tid", "");
    std::vector<TermItem>& terms = is_active ? st_.terminals : vp->terminals;
    for (size_t i = 0; i < terms.size(); ++i) {
      if (terms[i].tid == tid) terms[i].status = "exited";
    }
    // Resync the LIST: a short foreground command is pruned from the records on
    // exit, so keeping only the status left stale tab counts/labels (the user
    // saw 1/5 become 0/4 with the removed tab still on screen).
    if (is_active && !sid.empty()) load_terminals(sid);
    // The screen itself lives in the backend (that is where the VT parser is),
    // and pump() re-reads the visible terminal's grid, so nothing to do here -
    // the accumulated text above is only for the overview and for copy.
  } else if (event == "terminal.output") {
    // pushed by the backend's non-blocking poller (no manual refresh).
    // Output accumulates per terminal, so "所有终端" can show every stream
    // and switching tabs never loses what another one printed.
    std::string tid = jsonutil::get<std::string>(payload, "tid", "");
    std::string text = jsonutil::get<std::string>(payload, "text", "");
    std::string kind = jsonutil::get<std::string>(payload, "kind", "");
    std::string label = jsonutil::get<std::string>(payload, "label", "");
    // A foreground model command's output is already in its tool result. Keeping
    // up to 1 MB of it per command in the UI was pure duplication: hundreds of
    // commands meant hundreds of MB. Background/user terminals keep a short tail
    // for the overview; the full transcript and grid are on disk / in backend.
    if (kind == "model-fg" && label.empty()) return;
    std::map<std::string, std::string>& outs =
        is_active ? st_.term_outputs : vp->term_outputs;
    outs[tid] += text;
    const size_t kTermOutputTail = 16 * 1024;
    if (outs[tid].size() > kTermOutputTail) {
      outs[tid].erase(0, outs[tid].size() - kTermOutputTail);
    }
    // A terminal the model started shows up here first. BUT only a terminal the
    // user can actually open belongs in the list: `terminal.list` prunes short
    // model commands (they are tool results, not terminals), so registering
    // every output stream here made the sidebar count and the tab numbers include
    // ghosts that vanished on the next list refresh ("十几个点进去变成几个").
    // Same predicate as `terminal.list`: a background model terminal is a real
    // terminal; a foreground command is a tool result unless it was marked. The
    // event carries `kind` because FsApi now forwards the manager's payload -
    // dropping it made every model terminal look like a ghost here.
    bool user_visible = kind == "user" || kind == "model-bg" ||
                        !label.empty();
    std::vector<std::string>& hidden_list =
        is_active ? st_.term_hidden : vp->term_hidden;
    std::vector<TermItem>& terms = is_active ? st_.terminals : vp->terminals;
    std::vector<std::string>& order = is_active ? st_.term_order : vp->term_order;
    bool known = false;
    for (size_t i = 0; i < terms.size(); ++i) {
      if (terms[i].tid == tid) { known = true; break; }
    }
    if (!user_visible) {
      // Remove a ghost an older build registered before it knew the kind.
      if (known) {
        for (size_t i = 0; i < terms.size(); ++i) {
          if (terms[i].tid == tid) {
            terms.erase(terms.begin() + static_cast<long>(i));
            break;
          }
        }
        for (size_t i = 0; i < order.size(); ++i) {
          if (order[i] == tid) {
            order.erase(order.begin() + static_cast<long>(i));
            break;
          }
        }
        for (size_t i = 0; i < hidden_list.size();) {
          if (hidden_list[i] == tid) {
            hidden_list.erase(hidden_list.begin() + static_cast<long>(i));
          } else {
            ++i;
          }
        }
      }
      return;  // text is still in term_outputs, but it is not a terminal
    }
    bool hidden = false;
    for (size_t i = 0; i < hidden_list.size(); ++i) {
      if (hidden_list[i] == tid) { hidden = true; break; }
    }
    if (!known && !tid.empty()) {
      if (hidden) return;  // the user closed its tab; output must not reopen it
      TermItem it;
      it.tid = tid;
      it.shell = "shell";
      it.status = "running";
      it.kind = kind;
      it.label = label;
      it.timed_out = jsonutil::get<bool>(payload, "timedOut", false);
      terms.push_back(it);
      // A USER terminal is a tab by definition. A model command stays a record
      // in 所有终端 until the user opens it - it must not pop a tab on the right.
      if (kind != "user") hidden_list.push_back(tid);
      // register it in the display order too, or the strip would show it at a
      // position the order list does not know about
      bool in_order = false;
      for (size_t i = 0; i < order.size(); ++i) {
        if (order[i] == tid) { in_order = true; break; }
      }
      if (!in_order) order.push_back(tid);
      // A terminal appeared (the model started one): the session is now doing
      // background work, so its dot changes. Marked here rather than per output
      // chunk - see the note in on_backend_event.
      mark_sessions_dirty();
    }
  }
}

void UiApp::on_backend_event(const std::string& event, const Json& payload) {
  // Times the whole handler (including its render); a freeze caused by one
  // event is written to the resource log (see SlowEventLog).
  SlowEventLog slow_event_log(event);
  ++event_count_;
  std::string sid = jsonutil::get<std::string>(payload, "sid", "");
  // *** A SUBAGENT'S EVENT IS NEVER THE MAIN SESSION'S STATE. ***
  //
  // A subagent runs its own AgentLoop, and that loop emits the SAME lifecycle
  // events as the main one (state.changed, loop.interrupted, turn.started,
  // turn.done, ...), tagged with fromSubagent + subagentId. Everything below
  // this line treats those names as the MAIN loop's state, so a subagent
  // finishing a round cleared the main turn's `turn_running` (the composer
  // button flickered between 发送 and 中止), and a subagent that hit a network
  // error raised the main session's "会话已中断" bar even though the main turn
  // carried on. Route them to the subagent handler before anything else looks
  // at the event name.
  if (jsonutil::get<bool>(payload, "fromSubagent", false)) {
    apply_session_event(sid, event, payload);
    return;
  }
  if (event == "server.moved") {
    // The Web page is served BY the listener that is moving. The PAGE follows
    // it (web/index.html: window.__fsServerMoved): only the page can probe the
    // new port before replacing its location, and only the page can tell that
    // the target is the URL it is already on.
    //
    // Do NOT navigate from here. This used to assign location.href, which
    // reloads the document when the URL is unchanged; a replayed startup frame
    // then produced an endless blank-page reload loop.
    int port = static_cast<int>(jsonutil::get_int(payload, "port", 0));
    std::string host = jsonutil::get<std::string>(payload, "host", "");
    update([&](AppState& s) {
      s.server_host = host;
      if (port > 0) s.server_port = port;
    });
    refresh_server_status();
    return;
  }
  if (event == "session.status") {
    // Authoritative, pushed by the backend on every loop transition. Updating
    // the row here (instead of waiting for a coalesced session.list) is what
    // makes a failure appear immediately and stops a just-left tab from keeping
    // a stale running dot.
    bool running = jsonutil::get<bool>(payload, "running", false);
    std::string state = jsonutil::get<std::string>(payload, "state", "");
    int auto_round = static_cast<int>(jsonutil::get_int(payload, "autoRound", 0));
    std::string error = jsonutil::get<std::string>(payload, "error", "");
    ++status_epoch_;
    update([&](AppState& s) {
      for (size_t i = 0; i < s.projects.size(); ++i) {
        for (size_t k = 0; k < s.projects[i].sessions.size(); ++k) {
          ProjectCard::SessionRow& row = s.projects[i].sessions[k];
          if (row.sid != sid) continue;
          row.running = running;
          row.loop_state = state;
          row.auto_round = auto_round;
          if (!error.empty()) row.last_error = error;
          else if (running) row.last_error.clear();
        }
      }
      if (!sid.empty() && s.active_tab == sid) {
        s.turn_running = running;
        s.auto_round = auto_round;
        s.stop_pending = running ? s.stop_pending : false;
      }
    });
    if (!sid.empty() && st_.active_tab != sid) {
      // A background session's stashed view must not keep "running" from the
      // moment it was left. This is the exact stale value that came back when
      // switching to a session whose turn had already failed.
      SessionView& v = views_.get_or_create(sid);
      v.turn_running = running;
      v.auto_round = auto_round;
      if (!running) v.stop_pending = false;
    }
    render();
    return;
  }

  // THE LOOP'S OWN SNAPSHOT: the one authoritative state push.
  //
  // Every field the composer/sidebar derives from the loop arrives here, in one
  // event, at the moment the loop's state changes. Before this the UI had no way
  // to learn that `turn_active_` had flipped: it polled `session.loopState` every
  // 2 s and guessed. That guess is what produced "一直显示请求中，实际根本没动"
  // (a dead turn no reply ever contradicted) and the reverse (a live turn the
  // watchdog had not caught yet).
  //
  // It is applied through the SAME function the poll uses, so the two can never
  // disagree about the `stop_pending` rule.
  if (event == "state.changed") {
    apply_loop_snapshot(sid, payload);
    return;
  }

  // Anything that changes a session's STATUS also changes a project's dot (and
  // the sidebar rows). The dot used to be fed only by `session.list`, which was
  // fetched on load and never again - so a project looked idle while its agent
  // worked and its terminal printed. Coalesced in pump(); one refresh per burst.
  if (event == "turn.started" || event == "turn.done" ||
      event == "loop.state" || event == "loop.interrupted" ||
      event == "loop.paused" || event == "auto.next" ||
      event == "tool.start" || event == "terminal.exit") {
    mark_sessions_dirty();
  }
  // A workflow event changes BOTH the sidebar panel and the session dot (a run is
  // background work). The panel used to update only when it was reopened.
  if (event.compare(0, 8, "workflow") == 0) {
    workflows_dirty_ = true;
    mark_sessions_dirty();
  }
  // NOTE: terminal.OUTPUT is not in that list on purpose - a chatty terminal
  // would refresh the lists 1.25 times a second forever. Only the appearance of a
  // NEW terminal changes the count, and that is marked where it is registered
  // (see the terminal.output branch).
  // A delta only appends text, and a fast model emits hundreds per poll burst.
  // Repainting per delta starves the browser's event loop (the next poll never
  // runs), which makes the stream LOOK frozen. pump() paints them on a ~50 ms
  // cadence instead; every other event repaints immediately.
  const bool coalesced = (event == "stream.delta" || event == "thinking.delta");
  // session-scoped events go to their own view (may be a background tab)
  if (!sid.empty() && sid != st_.active_tab) {
    // A background tab that is working gets the dot on its tab: without it the
    // only way to know another session produced something was to click every tab.
    if (event == "turn.started" || event == "turn.done" ||
        event == "loop.interrupted" || event == "stream.delta" ||
        event == "tool.start" || event == "assistant.interim") {
      for (size_t i = 0; i < st_.sessions.size(); ++i) {
        if (st_.sessions[i].id == sid) {
          st_.sessions[i].dirty = true;
          break;
        }
      }
    }
    // Interrupt/pause end a background turn without turn.done. The view used to
    // keep turn_running/auto_round set forever, so switching to that tab showed a
    // spinning "running" composer for a task that had already stopped.
    {
      SessionView& v = views_.get_or_create(sid);
      if (event == "loop.interrupted") {
        ++turn_epoch_by_sid_[sid];
        v.turn_running = false;
        v.auto_round = 0;
        v.interrupted = true;
        v.interrupt_reason = jsonutil::get<std::string>(payload, "error", "");
        // The ACTIVE branch used to be the only one that closed the streaming
        // assistant row. A background interrupt therefore left its answer with
        // a spinner in the stashed transcript, and switching to it showed a
        // "running" bubble forever.
        close_session_turn(v.messages, v.history_total, v.interrupt_reason, true);
      } else if (event == "loop.paused") {
        v.turn_running = false;
        close_session_turn(v.messages, v.history_total, "", false);
      } else if (event == "loop.state") {
        std::string state = jsonutil::get<std::string>(payload, "state", "");
        if (state == "suspended") {
          v.turn_running = false;
          v.suspended = true;
          close_session_turn(v.messages, v.history_total, "", false);
        } else if (state == "resumed" || state == "turnDone" ||
                   state == "idle") {
          v.suspended = false;
          v.interrupted = false;
          v.interrupt_reason.clear();
          if (state != "resumed") v.turn_running = false;
        }
      }
    }
    apply_session_event(sid, event, payload);
    // Background stream/tool events update only that session's stashed view.
    // Repainting the ACTIVE page for each one made a second running session's
    // 300+ tool events rebuild and re-diff the visible transcript, which is the
    // "no response while another task runs" report. Lifecycle events (turn/loop/
    // auto/terminal state, subagents, asks) still paint immediately so tabs and
    // dots cannot lag; the hot data events rely on the tab-switch render.
    const bool bulk_event =
        event == "stream.delta" || event == "thinking.delta" ||
        event == "tool.start" || event == "tool.update" ||
        event == "assistant.interim" || event == "loop.usage" ||
        event == "todo.updated" || event == "terminal.output";
    if (!coalesced && !bulk_event) render();
    return;
  }
  if (event == "stream.delta" || event == "thinking.delta" ||
      event == "turn.done" || event == "turn.started" ||
      event == "tool.start" ||
      event == "tool.update" || event == "assistant.interim" ||
      event == "subagent.started" || event == "subagent.done" ||
      event == "loop.usage" ||
      event == "auto.next" || event == "auto.halted" ||
      event == "todo.updated" || event == "context.compressed" ||
      event == "steering.applied" ||
      event == "terminal.exit" || event == "terminal.output") {
    // Session-scoped: apply_session_event writes to AppState or the stashed view,
    // so the same event works for the active tab and a background one.
    apply_session_event(sid, event, payload);
  } else if (event == "permission.prompt") {
    st_.ask_modal = true;
    st_.ask_id = 0;  // permission gate, not an ask question
    st_.ask_options.clear();
    st_.ask_text = "允许执行 " + jsonutil::get<std::string>(payload, "tool", "") + "？";
  } else if (event == "ask.prompt") {
    // The model is ASKING and the turn is parked until answered. A reply can
    // carry SEVERAL questions; they are shown in the composer area as "1/3" and
    // answered one at a time (see build_composer), not as a floating dialog that
    // covers the conversation and renders options as plain text.
    st_.asks.clear();
    if (payload.contains("asks") && payload["asks"].is_array()) {
      for (auto& a : payload["asks"]) {
        if (!a.is_object()) continue;
        AppState::AskItem item;
        item.ask_id = static_cast<int>(jsonutil::get_int(a, "askId", 0));
        item.question = jsonutil::get<std::string>(a, "question", "");
        if (a.contains("options") && a["options"].is_array()) {
          for (auto& o : a["options"]) {
            if (o.is_string()) item.options.push_back(o.get<std::string>());
          }
        }
        item.recommended = static_cast<int>(jsonutil::get_int(a, "recommended", 0));
        item.allow_custom = jsonutil::get<bool>(a, "allowCustom", true);
        st_.asks.push_back(item);
      }
    }
    if (st_.asks.empty()) {
      // Older backend: single-question fields.
      AppState::AskItem item;
      item.ask_id = static_cast<int>(jsonutil::get_int(payload, "askId", 0));
      item.question = jsonutil::get<std::string>(payload, "question", "");
      if (payload.contains("options") && payload["options"].is_array()) {
        for (auto& o : payload["options"]) {
          if (o.is_string()) item.options.push_back(o.get<std::string>());
        }
      }
      item.recommended = static_cast<int>(jsonutil::get_int(payload, "recommended", 0));
      item.allow_custom = jsonutil::get<bool>(payload, "allowCustom", true);
      st_.asks.push_back(item);
    }
    st_.ask_index = 0;
    st_.ask_modal = true;
    st_.interrupted = false;  // this is a question, not a failure
    st_.interrupt_reason.clear();
  } else if (event == "wake.scheduled" || event == "wake.cancelled" ||
             event == "wake.fired") {
    // The wake bar is driven by the scheduler's pending list. Without this a
    // wake scheduled from a tool appeared only after some unrelated refresh,
    // and a fired timer left a stale "5 分钟后" countdown on screen.
    refresh_pending_wakes();
    if (event == "wake.fired" && !sid.empty()) refresh_loop_state(sid);
  } else if (event == "subagent.steered") {
    st_.toast = "子代理已收到引导";
    st_.toast_deadline_ms = now_ms() + kToastMs;
  } else if (event == "steering.queued") {
    if (!sid.empty()) refresh_steering(sid);
  } else if (event == "steering.applied") {
    // The loop DRAINED the queue and put the text into the model request.
    // Without this branch the rows stayed on screen saying "下一次调用带上"
    // forever - the user typed guidance, watched it sit in the queue, and
    // concluded it never took effect. Re-read instead of clearing locally: the
    // loop may have drained only part of it (a "send now" item is taken
    // separately), and the host owns the list.
    if (!sid.empty()) refresh_steering(sid);
    // Show it in the transcript too: the applied guidance is part of the turn
    // (persisted as `guidance`), so the answer must not appear to have been
    // produced out of nowhere.
    std::string applied = jsonutil::get<std::string>(payload, "text", "");
    if (!applied.empty()) {
      add_work_notice(tr("已带上引导：") + applied);
    }
  } else if (event == "steering.deferred") {
    // Guidance arrived after the turn's last model call. The loop picked it up
    // and handed the turn to one more round - so the turn is NOT over, and the
    // row stays in the queue until that round drains it. Only say so.
    if (!sid.empty()) refresh_steering(sid);
    st_.toast = tr("引导已收到，正在带进本轮下一次调用");
    st_.toast_deadline_ms = now_ms() + kToastMs;
  } else if (event == "plan.update") {
    // `plan.update` carries the DOCUMENT (path/status/content), not a step tree
    // to draw. Refresh the header link so the plan can be opened from the work
    // log without hunting for the file.
    if (!sid.empty()) refresh_plan_path(sid);
    // `plan.update` carries the DOCUMENT (path/status/content), not a step tree
    // to draw. Refresh the header link so the plan can be opened from the work
    // log without hunting for the file.
    if (!sid.empty()) refresh_plan_path(sid);
  } else if (event == "loop.paused") {
    // A guard tripped (tool-call limit / repeated call). The turn still produced
    // output, so this is a notice, not the "interrupted, continue?" bar: that bar
    // made a safety limit look like a crash.
    st_.toast = jsonutil::get<std::string>(payload, "note", "本轮已暂停");
    st_.toast_deadline_ms = now_ms() + kToastMs * 2;
  } else if (event == "loop.interrupted") {
    // A bare toast is a dead end: the task stopped and the only useful next
    // action ("continue from here") had no button. The flag shows a persistent
    // bar above the composer until the user continues or sends something new.
    //
    // The REASON matters: "任务已中断" alone looks like a UI glitch when the real
    // cause is a rejected API key or a 429. The backend puts it in `error`.
    st_.interrupted = true;
    ++turn_epoch_by_sid_[sid.empty() ? st_.active_tab : sid];
    st_.turn_running = false;  // nothing is running after an interrupt
    st_.stop_pending = false;
    // The turn ended (possibly mid auto-round) WITHOUT turn.done. Leaving the
    // auto-round marker set made the session dot spin forever after a failure -
    // the "没运行却一直显示运行中" report - because the live row treats
    // auto_round>0 as running.
    st_.auto_round = 0;
    st_.interrupt_reason = jsonutil::get<std::string>(payload, "error", "");
    // Watched live = already seen: the row's red dot is for news you have NOT
    // looked at (the error line is in the transcript right here).
    if (!st_.active_tab.empty() && st_.active_tab != "home") {
      session_seen_ms_[st_.active_tab] = wall_ms();
      call_async("session.markSeen",
                 Json{{"sid", st_.active_tab}, {"ms", session_seen_ms_[st_.active_tab]}});
    }
    // The turn ends mid-stream here too (no turn.done): close EVERY streaming
    // assistant row of this session, not just `back()`. See close_session_turn.
    std::string interrupt_reason = st_.interrupt_reason;
    if (interrupt_reason.empty()) interrupt_reason = tr("未知错误");
    close_session_turn(st_.messages, st_.history_total, interrupt_reason, true);
    if (!st_.interrupt_reason.empty()) {
      add_work_notice(tr("中断：") + st_.interrupt_reason);
    }
    // Ask the backend too: the click/state we set above is our best guess, and
    // the fresh reply also invalidates any older in-flight one.
    if (!st_.active_tab.empty()) refresh_loop_state(st_.active_tab);
    flush_pending_now(st_.active_tab.empty() ? sid : st_.active_tab);
  } else if (event == "loop.state") {
    std::string state = jsonutil::get<std::string>(payload, "state", "");
    if (state == "resumed" || state == "turnDone" || state == "idle") {
      st_.interrupted = false;
      st_.interrupt_reason.clear();
      st_.stop_pending = false;
    }
    // PARKED = the turn stopped on purpose. It ends mid-stream, so no turn.done
    // follows - without this the last assistant message kept its "streaming"
    // flag and the transcript showed a spinner and a running timer for a task
    // that had already stopped ("停止生成/挂起做不完整"). This branch only sees
    // the ACTIVE session (a background one returns earlier), and switching to it
    // reloads the transcript from disk, where streaming is always false.
    if (state == "suspended") {
      st_.turn_running = false;
      st_.stop_pending = false;
      close_session_turn(st_.messages, st_.history_total, "", false);
    }
    if (!sid.empty()) {
      flush_pending_now(sid);
      refresh_loop_state(sid);
      refresh_pending_wakes();
    }
  }
  // Deltas paint inline from apply_session_event (the SSE frame itself is the
  // clock, so occluded-tab timer throttling cannot delay them); this is only the
  // "last delta of a burst was held back by the 25 ms floor" case, and it runs on
  // the next delta or on turn.done.
  if (!coalesced) render();
  if (event == "stream.delta" || event == "tool.update" || event == "turn.done") {
    follow_history_if_pinned();
  }
}

void UiApp::show(const std::string& tab_id) {
  switch_tab(tab_id);
}

void UiApp::update(const std::function<void(AppState&)>& f) {
  f(st_);
  render();
}

void UiApp::toast(const std::string& text) {
  st_.toast = text;
  st_.toast_deadline_ms = now_ms() + kToastMs;
  render();
}

void UiApp::add_work_notice(const std::string& text) {
  if (text.empty() || st_.active_tab.empty() || st_.active_tab == "home") return;
  update([&](AppState& s) {
    // The notice belongs to the turn whose work log is on screen. A notice with
    // no turn yet becomes a small system line rather than disappearing.
    for (size_t i = s.messages.size(); i-- > 0;) {
      if (s.messages[i].role != "assistant") continue;
      s.messages[i].notices.push_back(text);
      s.messages[i].rev = next_msg_rev_++;
      return;
    }
    comp::ChatMsg sys;
    sys.role = "system";
    sys.text = text;
    sys.rev = next_msg_rev_++;
    sys.uid = next_live_uid_++;
    s.messages.push_back(sys);
  });
}

std::string UiApp::debug_stats() const {
  size_t tools = 0;
  size_t msg_bytes = 0;
  size_t tool_bytes = 0;
  for (size_t i = 0; i < st_.messages.size(); ++i) {
    const comp::ChatMsg& m = st_.messages[i];
    msg_bytes += m.text.size();
    for (size_t k = 0; k < m.interim.size(); ++k) msg_bytes += m.interim[k].size();
    for (size_t k = 0; k < m.guidance.size(); ++k) msg_bytes += m.guidance[k].size();
    for (size_t k = 0; k < m.thoughts.size(); ++k) msg_bytes += m.thoughts[k].text.size();
    tools += m.tools.size();
    for (size_t k = 0; k < m.tools.size(); ++k) {
      tool_bytes += m.tools[k].input.size() + m.tools[k].detail.size();
    }
  }
  size_t term_bytes = 0;
  for (std::map<std::string, std::string>::const_iterator it = st_.term_outputs.begin();
       it != st_.term_outputs.end(); ++it) {
    term_bytes += it->second.size();
  }
  size_t grid_bytes = 0;
  for (std::map<std::string, Json>::const_iterator it = st_.term_grids.begin();
       it != st_.term_grids.end(); ++it) {
    grid_bytes += it->second.dump().size();
  }
  uint64_t vnode_nodes = 0, vnode_bytes = 0;
  vnode_stats(tree_, &vnode_nodes, &vnode_bytes);
  size_t sessions = 0;
  for (size_t i = 0; i < st_.projects.size(); ++i) {
    sessions += st_.projects[i].sessions.size();
  }
  // Inactive session views are a large hidden cost: every visited tab used to
  // keep its transcript/tool payloads/terminal grids. Report them so [res]
  // shows whether pruning works instead of guessing.
  size_t view_msgs = 0, view_tools = 0, view_terms = 0;
  std::vector<std::string> vkeys = views_.keys();
  for (size_t vi = 0; vi < vkeys.size(); ++vi) {
    const SessionView* v = views_.find(vkeys[vi]);
    if (!v) continue;
    for (size_t i = 0; i < v->messages.size(); ++i) {
      view_msgs += v->messages[i].text.size();
      for (size_t k = 0; k < v->messages[i].tools.size(); ++k) {
        view_tools += v->messages[i].tools[k].input.size() +
                      v->messages[i].tools[k].detail.size();
      }
    }
    for (std::map<std::string, std::string>::const_iterator it =
             v->term_outputs.begin(); it != v->term_outputs.end(); ++it) {
      view_terms += it->second.size();
    }
  }
  char buf[896];
  std::snprintf(
      buf, sizeof(buf),
      "msgs=%d tools=%d msg_bytes=%d tool_bytes=%d msg_nodes=%d views=%d "
      "view_msgs=%d view_tools=%d view_terms=%d "
      "md_cache_bytes=%d tool_cache_bytes=%d "
      "details=%d subagents=%d ops=%d todos=%d terms=%d term_bytes=%d "
      "term_grids=%d grid_bytes=%d vnodes=%llu vnode_bytes=%llu "
      "term_order=%d term_hidden=%d "
      "projects=%d sessions=%d tabs=%d side_tabs=%d wakes=%d "
      "auto_round=%d turn_running=%d",
      static_cast<int>(st_.messages.size()), static_cast<int>(tools),
      static_cast<int>(msg_bytes), static_cast<int>(tool_bytes),
      static_cast<int>(msg_nodes_.size()), static_cast<int>(views_.size()),
      static_cast<int>(view_msgs), static_cast<int>(view_tools),
      static_cast<int>(view_terms),
      static_cast<int>(comp::markdown_cache_bytes()),
      static_cast<int>(comp::tool_block_cache_bytes()),
      static_cast<int>(st_.subagent_details.size()),
      static_cast<int>(st_.subagents.size()),
      static_cast<int>(st_.session_ops.size()),
      static_cast<int>(st_.todos.size()),
      static_cast<int>(st_.terminals.size()), static_cast<int>(term_bytes),
      static_cast<int>(st_.term_grids.size()), static_cast<int>(grid_bytes),
      static_cast<unsigned long long>(vnode_nodes),
      static_cast<unsigned long long>(vnode_bytes),
      static_cast<int>(st_.term_order.size()),
      static_cast<int>(st_.term_hidden.size()),
      static_cast<int>(st_.projects.size()), static_cast<int>(sessions),
      static_cast<int>(st_.sessions.size()), static_cast<int>(st_.side_tabs.size()),
      static_cast<int>(st_.pending_wakes.size()), st_.auto_round,
      st_.turn_running ? 1 : 0);
  std::string out(buf);
  const std::string mem = process_memory_stats();
  if (!mem.empty()) out += " " + mem;
  const std::string dom = dom_.debug_stats();
  if (!dom.empty()) out += " " + dom;
  return out;
}

void UiApp::render() {
  note_render_stack();
  // With synchronous backends (NativeBackend), a loader triggered from inside
  // a build can complete and call update()->render() while we are still
  // building. Defer that nested render instead of patching mid-build.
  if (render_in_progress_) {
    render_pending_ = true;
    return;
  }
  // How long a paint takes. On the wasm build this blocks the whole tab, so a
  // slow one IS the "opening a big history freezes" report - log it (stderr
  // reaches the browser console, the native build's stderr goes to its console).
  const int64_t render_t0 = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  render_in_progress_ = true;
  int render_passes = 0;
  SlowSplit split;
  do {
    split.reset();
    render_pending_ = false;
    ++render_count_;
    ++render_passes;
    VNodePtr neu = split.mark("build_shell", [this] { return build_shell(); });
    // Exit direction belongs to the MOVE, not to the page: a page's exit_anim
    // was baked in when it was CREATED, so a page opened by a forward move
    // would always slide out to the left even when you go back. Stamp the
    // outgoing page here, where both the old and the new page are known.
    {
      VNodePtr old_slot = find_by_key(tree_, "page-slot");
      VNodePtr new_slot = find_by_key(neu, "page-slot");
      if (old_slot && new_slot && !old_slot->children.empty() &&
          !new_slot->children.empty()) {
        VNodePtr op = old_slot->children[0];
        VNodePtr np = new_slot->children[0];
        if (op && np && op->key != np->key) {
          op->exit_anim = (page_dir_ == "-1") ? anim::kExitRight : anim::kExitLeft;
        }
      }
    }
    // Remember where every keyed scroll container was BEFORE the patch. When a
    // key is recreated (the side panel swaps its body per tab), its old offset
    // is restored below - no business code copies it into a view struct.
    snapshot_ui_state(tree_);
    split.mark_void("patch", [this, &neu] { patch(dom_, tree_, neu, root_); });
    // Ship this frame's DOM writes as one batch before anything below READS the
    // DOM (the scroll restore reads real heights, the wiring binds handlers to
    // live nodes). A bridged adapter buffers per-node writes; without this they
    // would still be sitting in its buffer while those calls execute.
    split.mark_void("dom_flush", [this] { dom_.flush(); });
    tree_ = neu;
    last_rendered_tab_ = st_.active_tab;
    // If a keyed input/textarea was recreated by this render, give it focus
    // back before the scroll restore (focusing can scroll).
    // One pass restores focus and keyed scroll containers. The transcript's own
    // pending restore below is more precise (anchored to a message) and wins.
    split.mark_void("ui_state_restore", [this] { restore_ui_state(tree_); });
    // The transcript (if this render created one) is in the DOM now, so a
    // pending restore can be applied against the REAL height in this same task -
    // before the browser paints. Doing it in a later tick is what made a return
    // visit show the top of the transcript and jump afterwards.
    split.mark_void("hist_scroll", [this] { apply_pending_history_scroll(); });
    // Keep the keyboard-selected completion row on screen. The menu is a
    // scrollable box (max-height 260px); without this the selection walked off
    // the bottom and the list looked frozen — the "一直按下往下走但超过视口不会
    // 滚动" report. One row of margin so the next item is already visible.
    split.mark_void("complete_scroll", [this] {
      if (st_.complete_kind == AppState::CompleteKind::kNone) return;
      VNodePtr sel = find_by_key(tree_, "complete-sel");
      if (sel && sel->dom.valid()) dom_.scroll_item_into_view(sel->dom);
    });
    // drop handlers from the previous generation (ids are monotonic, so no
    // collision with the still-bound listeners of the current tree)
    std::vector<int> live;
    split.mark_void("retain_handlers", [this, &live] {
      collect_handler_ids(tree_, &live);
      // Cached markdown templates are not always in the current tree, but their
      // clones will reuse these handler ids on a later page rebuild. Keep them.
      comp::markdown_cache_handler_ids(&live);
      bus().retain(live);
    });
    // Cached markdown templates are not always in the current tree, but their
    // clones will reuse these handler ids on a later page rebuild. Keep them.
    comp::markdown_cache_handler_ids(&live);
    bus().retain(live);
    // (re)wire the side-panel drag divider; bind_splitter is idempotent, so
    // this works whether the node survived a patch or was just created.
    //
    // Only while the panel is SHOWN: a collapsed divider is just a thin handle
    // strip, and dragging it had no visible effect but still reported a width -
    // which then came back as the panel's width on expand and made it look
    // broken. With no binding there is nothing to drag and nothing to persist.
    VNodePtr bar = find_by_key(tree_, "side-splitter");
    VNodePtr side = find_by_key(tree_, "side-panel");
    // (re)wire the chat's scroll edges. Two jobs, both keyed off the SAME
    // report so they cannot disagree:
    //   * at_top    -> the user wants older turns; load the previous page.
    //   * at_bottom -> new output keeps following the end. Following is a
    //     PERSISTENT flag: it is turned on when the user lands at the bottom and
    //     off as soon as they scroll away, so a streamed reply never yanks the
    //     view down while someone is reading history.
    {
      VNodePtr hist = find_by_key(tree_, "chat-history");
      if (hist && hist->dom.valid()) {
        dom_.bind_scroll_edges(hist->dom, [this](bool at_top, bool at_bottom) {
          // While a restore drives the DOM, its own scroll event reports the
          // CLAMPED position (a short page reads as top AND bottom). Believing it
          // flipped `hist_follow` (the top-then-bottom jump on a return visit) and
          // could even trigger a spurious older-page load. The restore sets follow
          // explicitly on the branch it takes; ignore its echo entirely.
          if (restoring_scroll_) return;
          if (at_bottom) st_.hist_follow = true;
          else st_.hist_follow = false;
          // Keep the remembered offset CURRENT on every real user scroll.
          VNodePtr h = find_by_key(tree_, "chat-history");
          if (h && h->dom.valid()) st_.hist_scroll = dom_.scroll_top(h->dom);
          if (at_top && st_.history_has_more && !st_.history_loading_older) {
            load_older_history();
          }
        });
      }
    }
    if (bar && side && !st_.side_collapsed && bar->dom.valid() && side->dom.valid()) {
      // persist the dragged width into state so it survives tab switches and
      // node re-creation (the inline width alone is lost with the node)
      dom_.bind_splitter(bar->dom, side->dom, [this](int w) {
        if (w > 0) {
          st_.side_width = w;
          if (!last_session_key_.empty()) {
            views_.get_or_create(last_session_key_).side_width = w;
          }
        }
      });
    } else if (bar && bar->dom.valid()) {
      // clear any binding left over from when the panel was open
      dom_.bind_splitter(bar->dom, Node{0}, nullptr);
    }
    // (re)wire the bottom panel's top-edge drag handle (terminal height)
    VNodePtr grip = find_by_key(tree_, "term-splitter");
    VNodePtr panel = find_by_key(tree_, "term-panel");
    if (grip && panel && grip->dom.valid() && panel->dom.valid()) {
      dom_.bind_vsplitter(grip->dom, panel->dom, [this](int h) {
        if (h > 0) {
          st_.term_height = h;
          if (!last_session_key_.empty()) {
            views_.get_or_create(last_session_key_).term_height = h;
          }
        }
      });
    }
    // (re)wire the window-wide drop zone (folder / file / url / text)
    VNodePtr dz = find_by_key(tree_, "drop-zone");
    if (dz && dz->dom.valid()) {
      dom_.bind_drop_zone(dz->dom,
                          [this](const std::string& kind, const std::string& value) {
        handle_drop(kind, value);
      });
    }
    // Top tab strip: drag a tab onto another to reorder it.
    VNodePtr tabstrip = find_by_key(tree_, "top-tabs");
    if (tabstrip && tabstrip->dom.valid()) {
      dom_.bind_tab_drag(tabstrip->dom, [this](const std::string& payload) {
        // "from\tto\tafter" - `after` says which half of the target was under
        // the pointer (1 = drop after it).
        size_t a = payload.find('\t');
        if (a == std::string::npos) return;
        size_t b = payload.find('\t', a + 1);
        std::string from = payload.substr(0, a);
        std::string to = b == std::string::npos ? payload.substr(a + 1)
                                                : payload.substr(a + 1, b - a - 1);
        bool after = b != std::string::npos && b + 1 < payload.size() &&
                     payload[b + 1] == '1';
        move_tab(from, to, after);
      });
    }
    // Every open model picker: anchor it to its button (flip down when there is
    // no room above) and dismiss it on a press outside. The owner name can be
    // dynamic (subagent rows), so the popup is found by key prefix.
    {
      VNodePtr pop = find_by_key_prefix(tree_, "model-picker:");
      VNodePtr anchor = find_by_key_prefix(tree_, "model-field:");
      if (pop && !anchor) {
        // The composer picker must open above the INPUT, not above the model
        // BUTTON: the button sits below the textarea, so anchoring to it covered
        // the input with the popup. Clicks meant for the input then hit a model
        // row (first click selected/closed, second focused) and "clicking
        // outside" could not reach the field at all.
        if (st_.model_picker_owner == "composer") {
          anchor = find_by_key(tree_, "session-input");
        }
        if (!anchor) anchor = find_by_key(tree_, "model-btn-wrap");
      }
      if (pop && anchor && pop->dom.valid() && anchor->dom.valid()) {
        dom_.place_popup(pop->dom, anchor->dom);
      }
      if (pop && pop->dom.valid()) {
        dom_.bind_outside_click(pop->dom, [this]() {
          update([&](AppState& s) {
            s.model_picker_open = false;
            s.model_picker_owner.clear();
          });
        });
      }
    }
    if (st_.mode_menu_open) {
      VNodePtr pop = find_by_key(tree_, "mode-menu");
      if (pop && pop->dom.valid()) {
        dom_.bind_outside_click(pop->dom, [this]() {
          update([&](AppState& s) { s.mode_menu_open = false; });
        });
      }
    }
    // Context menu: closes on a press outside, WITHOUT swallowing that press -
    // so right-clicking another row closes this menu and immediately opens the
    // menu for what was just clicked.
    //
    // Looked up by KEY, not through the cached `ctx_menu_node_`: that pointer was
    // captured when the menu was first built, and after the menu was rebuilt
    // (another right-click) it referred to a node that is no longer in the tree -
    // so the binding went to a detached element and the visible menu never
    // closed. The key survives the rebuild.
    if (st_.ctx_open) {
      VNodePtr menu = find_by_key(tree_, "ctx-menu");
      if (menu && menu->dom.valid()) {
        dom_.bind_outside_click(menu->dom, [this]() {
          update([&](AppState& s) { s.ctx_open = false; });
        });
      }
    }
    // Modals: losing focus dismisses them, with the exit animation. The node
    // carries the same callbacks the inline backdrop click uses, so Esc, a press
    // on the backdrop and a press anywhere else all take the SAME path (clearing
    // the state) and the framework plays exit_anim because the node is keyed.
    //
    // The backdrop click alone was not enough: the backdrop only covers the
    // viewport of the element that rendered it, so a dialog opened over a tag
    // page did not react to a press on the tag strip above it.
    if (st_.ask_modal) {
      VNodePtr m = find_by_key_prefix(tree_, "modal:");
      if (m && m->dom.valid()) {
        dom_.bind_outside_click(m->dom, [this]() {
          std::string sid = active_sid();
          bool permission_gate = st_.asks.empty();
          update([&](AppState& s) { s.ask_modal = false; });
          if (!permission_gate || sid.empty()) return;
          // A dismissed PERMISSION gate is a refusal, not a no-op: the loop is
          // parked waiting for an answer, and leaving it parked forever would
          // hang the turn. Deny explicitly, exactly like the 取消 button.
          call_async("session.approve", Json{{"sid", sid}, {"yes", false}});
        });
      }
    }
    if (!st_.confirm_kind.empty()) {
      VNodePtr m = find_by_key_prefix(tree_, "modal:");
      if (m && m->dom.valid()) {
        dom_.bind_outside_click(m->dom, [this]() {
          update([&](AppState& s) {
            s.confirm_kind.clear();
            s.confirm_id.clear();
            s.confirm_arg.clear();
            s.confirm_text.clear();
          });
        });
      }
    }
    // Side panel tabs: same drag-to-reorder as the top strip.
    VNodePtr sidetabs = find_by_key(tree_, "side-tabs");
    if (sidetabs && sidetabs->dom.valid()) {
      dom_.bind_tab_drag(sidetabs->dom, [this](const std::string& payload) {
        size_t a = payload.find('\t');
        if (a == std::string::npos) return;
        size_t b = payload.find('\t', a + 1);
        std::string from = payload.substr(0, a);
        std::string to = b == std::string::npos ? payload.substr(a + 1)
                                                : payload.substr(a + 1, b - a - 1);
        bool after = b != std::string::npos && b + 1 < payload.size() &&
                     payload[b + 1] == '1';
        move_side_tab(from, to, after);
      });
    }
    // Project nav rail divider (left mode): its own binding, so dragging it
    // never moves the side panel
    VNodePtr navbar = find_by_key(tree_, "nav-splitter");
    VNodePtr navrail = find_by_key(tree_, "nav-rail");
    if (navbar && navrail && navbar->dom.valid() && navrail->dom.valid()) {
      dom_.bind_nav_splitter(navbar->dom, navrail->dom, [this](int w) {
        if (w > 0) st_.nav_width = w;
      });
    } else if (navbar && navbar->dom.valid()) {
      dom_.bind_nav_splitter(navbar->dom, Node{0}, nullptr);
    }
    // document-level keys: app shortcuts + dismissing transient overlays.
    //
    // The shortcut table (Settings > 快捷键) used to save values that NOTHING
    // read back - four text fields and no consumer, so every binding in it was
    // decoration. They are matched here, against the same settings keys the page
    // writes, with modifiers included in the reported key.
    dom_.bind_global_key([this](const std::string& key) {
      if (shortcut_matches(key, "关闭标签页", "Ctrl+W")) {
        if (st_.active_tab != "home" && !st_.active_tab.empty()) {
          close_tab(st_.active_tab);
        }
        return;
      }
      if (shortcut_matches(key, "新建标签页", "Ctrl+T")) {
        open_new_tab();
        return;
      }
      if (key != "Escape") return;
      // Order matters: the topmost transient thing closes first, and a modal
      // (which covers the page) outranks the menus underneath it.
      if (st_.ask_modal) {
        // A permission gate is a park: dismissing it must DENY, or the turn
        // waits for an answer nobody will give.
        std::string sid = active_sid();
        bool permission_gate = st_.asks.empty();
        update([&](AppState& s) { s.ask_modal = false; });
        if (permission_gate && !sid.empty()) {
          call_async("session.approve", Json{{"sid", sid}, {"yes", false}});
        }
        return;
      }
      if (!st_.confirm_kind.empty()) {
        update([&](AppState& s) {
          s.confirm_kind.clear();
          s.confirm_id.clear();
          s.confirm_arg.clear();
          s.confirm_text.clear();
        });
        return;
      }
      if (st_.model_picker_open) {
        update([&](AppState& s) {
          s.model_picker_open = false;
          s.model_picker_owner.clear();
        });
        return;
      }
      if (st_.ctx_open) {
        update([&](AppState& s) { s.ctx_open = false; });
        return;
      }
      if (st_.skill_menu_open || st_.mode_menu_open ||
          st_.thinking_menu_open || st_.side_menu_open) {
        update([&](AppState& s) {
          s.skill_menu_open = false;
          s.mode_menu_open = false;
          s.thinking_menu_open = false;
          s.side_menu_open = false;
        });
      }
    });
    // the terminal surface takes raw keys (Ctrl+C is a byte, not a letter, and
    // every browser shortcut must be suppressed while it has focus)
    VNodePtr term = find_by_key(tree_, "term-screen");
    if (term && term->dom.valid()) {
      dom_.bind_key_input(term->dom, [this](const KeyInput& k) {
        send_terminal_key(k);
      });
      // How many character cells fit? Only the DOM knows its own pixel size, so
      // the adapter measures the mono font and reports cols/rows. The child
      // process needs this (a full-screen program lays itself out by it).
      dom_.bind_cell_size(term->dom, [this](int cols, int rows) {
        resize_terminal(cols, rows);
      });
      // Keep the view pinned to the bottom as output arrives - but only when the
      // user is already at the bottom. Scrolling up to read history must not be
      // yanked away by the next line of output.
      dom_.bind_scroll_pin(term->dom, [this](bool at_bottom) {
        term_at_bottom_ = at_bottom;
      });
      if (term_at_bottom_) dom_.scroll_to_bottom(term->dom);
    }
    // rename field: focus it so the user can type immediately
    VNodePtr ren = find_by_key(tree_, "term-rename-input");
    if (ren && ren->dom.valid()) dom_.focus(ren->dom);
    // inline session rename: same treatment, but only on the render that
    // started it (see session_rename_focus_)
    if (session_rename_focus_) {
      VNodePtr sren = find_by_key(tree_, "session-rename-input");
      if (sren && sren->dom.valid()) {
        dom_.focus(sren->dom);
        session_rename_focus_ = false;
      }
    }
    // the 文件 button opens the OS file chooser (only the browser can do that),
    // and the adapter hands back the saved paths
    VNodePtr up = find_by_key(tree_, "upload-btn");
    if (up && up->dom.valid()) {
      dom_.bind_file_picker(up->dom, st_.active_pid, [this](const std::string& reply) {
        handle_upload_reply(reply);
      });
    }
    // Focus the terminal surface only when asked (on spawn / tab switch / click).
    // Focusing on every render would fight with the composer: pump() re-renders
    // ~4x/sec, so anything the user focuses elsewhere would be stolen back.
    if (term_focus_pending_) {
      term_focus_pending_ = false;
      if (term && term->dom.valid()) dom_.focus(term->dom);
    }
    // drop exit-animated nodes whose animation has finished (they are no longer
    // part of the tree, so nothing else would ever remove them)
    split.mark_void("sweep_exits", [this] { sweep_exits(dom_, now_ms()); });
  } while (render_pending_ && render_passes < 16);
  if (render_pending_) {
    // A render that keeps asking for another pass is a feedback loop, not a
    // paint. Drop the pending flag instead of spinning the UI thread forever;
    // the next real update still renders.
    render_pending_ = false;
    std::fprintf(stderr, "[slow] render-loop cut after %d passes msgs=%d\n",
                 render_passes, static_cast<int>(st_.messages.size()));
  }
  render_in_progress_ = false;
  {
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const int64_t dt = now - render_t0;
    // FS_SLOW_SPLIT=1 reports the split of EVERY pass, not just the slow ones.
    // The 200ms threshold is the right default (a line per pass would flood the
    // log), but it also means a slow pass can only be explained on a machine
    // that reproduces it. With the switch on, any run shows where a pass goes.
    static const bool always_split = [] {
      const char* v = std::getenv("FS_SLOW_SPLIT");
      return v && *v && v[0] != '0';
    }();
    if (always_split) {
      split.report("render-any", dt);
    }
    if (dt >= 200) {
      // Which part of the pass actually took the time. The segments above do
      // not add up to `dt` - wiring, focus and the term bindings run between
      // them - so a gap is itself information: it means the cost is in code no
      // bracket covers yet.
      split.report("render", dt);
      std::fprintf(stderr,
                   "[slow] render ms=%lld msgs=%d tab=%s nodes=%d\n",
                   static_cast<long long>(dt),
                   static_cast<int>(st_.messages.size()),
                   st_.active_tab.c_str(), static_cast<int>(msg_nodes_.size()));
      // stderr is invisible in a GUI launch; the resource log is what survives
      // an unattended freeze. Same opt-out as the slow-event log.
      const char* env = std::getenv("FS_RES_LOG");
      if (!(env && std::strcmp(env, "0") == 0)) {
        const char* tmp = std::getenv("TEMP");
        std::string path = std::string(tmp && *tmp ? tmp : ".") +
                           "\\flashsight_res.log";
        if (FILE* f = std::fopen(path.c_str(), "a")) {
          std::fprintf(f, "[slow] render ms=%lld msgs=%d tab=%s nodes=%d\n",
                       static_cast<long long>(dt),
                       static_cast<int>(st_.messages.size()),
                       st_.active_tab.c_str(), static_cast<int>(msg_nodes_.size()));
          std::fclose(f);
        }
      }
    }
  }
}

// ===========================================================================
// Shell: top tabs + active page + overlays
// ===========================================================================

// Which animation each PAGE appears with. Every page must be listed here: the
// framework looks the intent up by page id, so a page cannot quietly end up
// without an animation - adding a page means adding its row (and the test
// below asserts the table covers every page the app can show).
namespace {
struct PageAnim {
  const char* page;   // page id ("home", "settings", "session")
  const char* anim;   // anim registry intent
};
const PageAnim kPageAnims[] = {
    {"home", anim::kView},
    {"settings", anim::kView},
    // the "+" tab is a page of its own (it lists projects to pick from)
    {"new", anim::kView},
    // a session page also fades/slides in; it is the most common switch, so it
    // gets the same treatment rather than being special-cased
    {"session", anim::kView},
};
const size_t kPageAnimCount = sizeof(kPageAnims) / sizeof(kPageAnims[0]);

const char* page_anim_for(const std::string& page) {
  for (size_t i = 0; i < kPageAnimCount; ++i) {
    if (page == kPageAnims[i].page) return kPageAnims[i].anim;
  }
  return nullptr;
}
}  // namespace

VNodePtr UiApp::build_shell() {
  H win = el("div", "window");
  win.key("drop-zone");  // drag & drop a folder anywhere on the window
  const WindowCaps wcaps = dom_.window_caps();
  const bool left_tabs = sv_str(st_.settings_values, "ui.tabs", "top") == "left";
  // CSS needs to know which chrome is present: the settings/new modal layer
  // must not cover it (or the min/max/close buttons disappear while a modal
  // page is open), and the merged top band is taller than the left-mode bar.
  win.attr("data-frameless",
           wcaps.frameless ? (left_tabs ? "left" : "top") : "0");
  last_window_maximized_ = wcaps.is_maximized;
  // The GTK drag gesture is a host-side hit test, so tell it exactly which
  // CSS-px rectangle is draggable. Top mode: the left handle only (the rest of
  // the band holds real tab buttons). Left-tabs mode: the full width of the
  // title bar; w <= 0 means "full width except the window buttons". The
  // settings chrome is [back 36][title/drag ...], so its drag region starts
  // after the back button.
  if (wcaps.frameless) {
    const bool settings_open = st_.modal_page == "settings";
    const int h = left_tabs ? kTitleBarHeight : kTopBarHeight;
    if (settings_open) {
      dom_.set_window_drag_region(kWindowButtonWidth, 0, -1, h);
    } else if (left_tabs) {
      dom_.set_window_drag_region(0, 0, -1, h);
    } else {
      dom_.set_window_drag_region(0, 0, kDragHandleWidth, h);
    }
  } else {
    dom_.set_window_drag_region(0, 0, 0, 0);
  }

  // 设置/新建是"整窗"级别的页面：盖在标签栏之上，而不是缩在标签栏下面。
  // 它们作为最后一层（在 overlays 之上）叠进来，底下的 shell 保持原样：
  // 于是打开/关闭都有真正的进出动画，而不是整个 window 被换掉。
  H shell = el("div", "shell");
  shell.key("shell");
  build_shell_into(shell);
  win.add(shell);
  win.add(build_overlays());
  // 设置是整窗页面（盖住标签栏）；"新建"不是——它只是页面区里的一个页面，
  // 标签栏照常可见可点（用户明确要求新建页不要覆盖标签栏）。
  if (st_.modal_page == "settings") {
    H overlay = el("div", "modal-layer");
    overlay.key("modal-layer");
    // The LAYER is what disappears when the modal closes, so it is the layer
    // that must fade out: fading only the inner page would leave the opaque
    // backdrop covering the shell until the node is dropped.
    overlay.exit(anim::kExitFade);
    VNodePtr page = build_settings();
    page->key = "page:settings";
    add_anim(page, anim::kView);
    page->exit_anim = anim::kExitFade;
    page->anim_key = "modal:settings";
    overlay.add(page);
    win.add(overlay);
  }
  if (st_.plan_modal_open) {
    win.add(build_plan_modal());
  }
  return win.get();
}

// The normal window content (tab strip / nav rail + page slot). Split out of
// build_shell so a modal page can sit ON TOP of it instead of replacing it.
void UiApp::build_shell_into(H& win) {
  const WindowCaps wcaps = dom_.window_caps();
  const bool left_tabs = sv_str(st_.settings_values, "ui.tabs", "top") == "left";
  // 设置不是第二个应用：它没有自己的头部栏，返回箭头和分区标题直接长在程序
  // 标题栏里。设置打开时 chrome 取代标签条（下面的页面本来就被模态盖住）。
  const bool settings_open = st_.modal_page == "settings";

  // Left-tabs mode: the title bar is its own full-width row above the nav rail.
  // Top-tabs mode does not add it here - it merges with the tab strip below, so
  // one band carries the app identity, the tabs and the window buttons.
  if (wcaps.frameless && left_tabs) {
    win.add(settings_open ? build_settings_chrome(wcaps, false)
                          : build_title_bar(wcaps));
  }

  // ---- top tab strip ----
  // 标签位置=左侧时，标签条不再是一排可关闭的工作标签，而是"项目导航栏"：
  // 按项目列出全部会话（见 build_nav_rail）。两者是两种不同的导航模式，不能
  // 混用——所以这里按设置二选一，而不是把同一排标签竖过来。
  if (left_tabs) {
    H row = el("div", "nav-row");
    row.key("nav-row");
    if (!st_.nav_collapsed) {
      row.add(build_nav_rail());
      H navsplit = el("div", "nav-splitter");
      navsplit.key("nav-splitter");
      row.add(navsplit);
    } else {
      // 最小化：只留一条窄条。
      // 顶部只有一个：展开。底部三个从下往上是 设置 - 打开文件夹 - 新建
      // （DOM 顺序反过来：新建、文件夹、设置，因为 flex 列是从上往下排）。
      // 它们是一组，散在两头会让“收起”看起来丢了一半入口；靠底也让展开
      // 按钮独占顶部，不和它们抢位置。
      H mini = el("div", "nav-mini");
      mini.key("nav-mini");
      mini.add(comp::icon_button("chevron-right", tr("展开项目栏"), [this](const std::string&) {
        update([&](AppState& s) { s.nav_collapsed = false; });
      }));
      // 撑开中间，把下面三个推到条底。
      mini.add(el("div", "nav-mini-grow"));
      // 自上而下：新建 → 打开文件夹 → 设置。
      // 于是从下往上看（用户的原话）就是 设置 - 打开文件夹 - 新建。
      mini.add(comp::icon_button("square-plus", tr("新建"), [this](const std::string&) {
        open_new_tab();
      }));
      {
        // 文件夹属于"当前会话的项目"；没有会话时按钮仍然在，只是禁用（把入口
        // 藏起来会让人先开一个会话才能找它）。
        const std::string cur = active_sid();
        std::string pid;
        for (size_t i = 0; i < st_.projects.size() && pid.empty(); ++i) {
          for (size_t k = 0; k < st_.projects[i].sessions.size(); ++k) {
            if (st_.projects[i].sessions[k].sid != cur) continue;
            pid = st_.projects[i].pid;
            break;
          }
        }
        H reveal = comp::icon_button("folder-open", tr("打开项目文件夹"),
                                    [this, pid](const std::string&) {
          if (!pid.empty()) reveal_project(pid);
        });
        if (pid.empty()) {
          reveal.cls("disabled");
          reveal.attr("title", tr("先打开一个会话"));
        }
        mini.add(reveal);
      }
      mini.add(comp::icon_button("gear", tr("设置"), [this](const std::string&) {
        open_modal_page("settings");
      }));
      row.add(mini);
    }
    H col = el("div", "nav-main");
    col.key("nav-main");
    col.add(build_page_slot());
    row.add(col);
    win.add(row);
    return;
  }

  if (wcaps.frameless && settings_open) {
    // Settings chrome: back arrow + section label, no tabs. The settings nav is
    // inside the modal page below this band.
    win.add(build_settings_chrome(wcaps, true));
  } else {
    H strip = build_tab_strip();
    if (wcaps.frameless) {
      // One band: [drag handle] [tabs ...] [fill] [side toggle] [min max close].
      // The toggle sits NEXT TO the window buttons, not after the last tab:
      // the tab strip is content-sized, so putting it inside the strip made it
      // look left-aligned in the middle of the band.
      H topbar = el("div", "topbar");
      topbar.key("topbar");
      topbar.add(build_drag_handle());
      topbar.add(strip);
      // The tabs are content-sized; the empty part of the band is a real drag
      // surface, so dragging anywhere that is not a tab/button moves the window.
      H fill = el("div", "topbar-drag-fill");
      fill.key("topbar-drag-fill");
      fill.on(EventKind::kMouseDown, [this](const std::string&) {
        dom_.begin_window_move();
      });
      fill.on(EventKind::kDblClick, [this](const std::string&) {
        dom_.window_action(WindowAction::kToggleMaximize);
        render();
      });
      topbar.add(fill);
      if (st_.active_tab != "home") topbar.add(build_side_toggle());
      add_window_buttons(topbar, wcaps);
      win.add(topbar);
    } else {
      // Native title bar (no custom window buttons): keep the side toggle at
      // the right edge of the tab band.
      H bar = el("div", "topbar");
      bar.key("topbar");
      bar.add(strip);
      if (st_.active_tab != "home") bar.add(build_side_toggle());
      win.add(bar);
    }
  }

  // ---- page ----
  // keyed by tab so switching pages replaces the subtree instead of patching
  // unrelated content into it
  //
  // A modal page (设置 / 新建) covers whatever tab is underneath instead of
  // becoming a tab of its own: it is opened, used, and closed, and having it in
  // the strip (and in the visit stack) made closing tabs fall back into settings.
  win.add(build_page_slot());
}

// The tab strip itself, in both frameless and decorated windows. Split out so
// top-tabs mode can put it INSIDE the title bar band.
H UiApp::build_tab_strip() {
  std::vector<TabSpec> tabs;
  for (size_t i = 0; i < st_.tab_ids.size(); ++i) {
    const std::string& id = st_.tab_ids[i];
    TabSpec t;
    t.key = id;
    if (id == "home") {
      t.title = "主页";
    } else {
      t.title = id;
      for (size_t k = 0; k < st_.sessions.size(); ++k) {
        if (st_.sessions[k].id == id) {
          t.title = st_.sessions[k].title;
          t.dirty = st_.sessions[k].dirty;
        }
      }
    }
    t.closable = (id != "home");
    tabs.push_back(t);
  }
  // subagent badge on the strip? keep it on the 子代理 side tab instead.
  H strip = comp::tab_strip(
      tabs, st_.active_tab,
      [this](const std::string& k) { show(k); },
      [this](const std::string& k) { close_tab(k); },
      [this](const std::string&) { open_new_tab(); },
      [this](const std::string& v) {
    // "<tabKey>\t<x>\t<y>" - the key is prepended by tab_strip because one
    // handler serves every tab.
    size_t t1 = v.find('\t');
    if (t1 == std::string::npos) return;
    std::string key = v.substr(0, t1);
    size_t t2 = v.find('\t', t1 + 1);
    int x = std::atoi(v.substr(t1 + 1, t2 == std::string::npos ? std::string::npos
                                                               : t2 - t1 - 1).c_str());
    int y = t2 == std::string::npos ? 0 : std::atoi(v.substr(t2 + 1).c_str());
    update([&](AppState& s) {
      s.ctx_open = true;
      s.ctx_x = x;
      s.ctx_y = y;
      s.ctx_kind = "tab";
      s.ctx_id = key;
    });
  });
  strip.key("top-tabs");
  return strip;
}

// The right-hand side-panel toggle. It belongs with the window buttons, not
// after the last tab: the tab strip is content-sized, so inside it the toggle
// sat in the middle of the band ("被放到左边了"). The shell adds it directly
// before min/max/close in both layouts.
H UiApp::build_side_toggle() {
  H t = comp::icon_button(
      st_.side_collapsed ? "chevron-left" : "chevron-right",
      st_.side_collapsed ? tr("展开侧栏") : tr("收起侧栏"),
      [this](const std::string&) {
    update([&](AppState& s) { s.side_collapsed = !s.side_collapsed; });
  });
  t.cls("tabbar-side-toggle");
  t.key("tabbar-side-toggle");
  return t;
}

// The app identity + drag area. In top-tabs mode this is the fixed left segment
// of the merged band; in left-tabs mode it fills the title bar.
H UiApp::build_drag_handle() {
  H drag = el("div", "titlebar-drag");
  drag.key("titlebar-drag");
  drag.on(EventKind::kDblClick, [this](const std::string&) {
    dom_.window_action(WindowAction::kToggleMaximize);
    render();
  });
  // Windows: the host turns this press into a caption move (WebView2's child
  // window hides the top-level WM_NCHITTEST). GTK ignores it: its drag gesture
  // needs the real event sequence/timestamp and starts the move itself.
  drag.on(EventKind::kMouseDown, [this](const std::string&) {
    dom_.begin_window_move();
  });
  drag.add(el("span", "titlebar-name").text("FlashSight"));
  return drag;
}

// Min / maximize-restore / close, shared by the full title bar and the merged
// top band. The maximize glyph follows the live window state (caps is re-read
// every render; pump() repaints when the OS changes it).
void UiApp::add_window_buttons(H& bar, const WindowCaps& caps) {
  H minb = comp::icon_button("\u2212", tr("最小化"), [this](const std::string&) {
    dom_.window_action(WindowAction::kMinimize);
  });
  minb.cls("titlebar-btn");
  minb.key("win-min");
  bar.add(minb);

  H maxb = comp::icon_button(caps.is_maximized ? "\u2750" : "\u25a1",
                             caps.is_maximized ? tr("还原") : tr("最大化"),
                             [this](const std::string&) {
    dom_.window_action(WindowAction::kToggleMaximize);
    render();
  });
  maxb.cls("titlebar-btn");
  maxb.key("win-max");
  bar.add(maxb);

  H closeb = comp::icon_button("\u2715", tr("关闭窗口"),
                               [this](const std::string&) {
    dom_.window_action(WindowAction::kClose);
  });
  closeb.cls("titlebar-btn close");
  closeb.key("win-close");
  bar.add(closeb);
}

// Full-width title bar for left-tabs mode. Top-tabs mode reuses the same parts
// inside build_shell_into (the merged band).
VNodePtr UiApp::build_title_bar(const WindowCaps& caps) {
  H bar = el("div", "titlebar");
  bar.key("titlebar");
  bar.add(build_drag_handle());
  if (st_.active_tab != "home") bar.add(build_side_toggle());
  add_window_buttons(bar, caps);
  return bar.get();
}

// The settings page's header, merged into the program chrome: [← 返回][分区标题
// 拖动区][窗口按钮]. The back button stays OUTSIDE the drag region (the GTK hit
// test starts after kWindowButtonWidth), so clicking it never moves the window.
H UiApp::build_settings_chrome(const WindowCaps& caps, bool top) {
  H bar = el("div", top ? "topbar settings-chrome" : "titlebar settings-chrome");
  bar.key(top ? "topbar" : "titlebar");

  H back = comp::icon_button("arrow-left", tr("返回"), [this](const std::string&) {
    close_modal_page();
  });
  back.cls("titlebar-btn chrome-back");
  back.key("chrome-back");
  bar.add(back);

  H drag = el("div", "titlebar-drag");
  drag.key("titlebar-drag");
  drag.on(EventKind::kDblClick, [this](const std::string&) {
    dom_.window_action(WindowAction::kToggleMaximize);
    render();
  });
  drag.on(EventKind::kMouseDown, [this](const std::string&) {
    dom_.begin_window_move();
  });
  drag.add(el("span", "titlebar-name").text(settings_nav_title()));
  bar.add(drag);

  add_window_buttons(bar, caps);
  return bar;
}

// The page area is its own slot: a leaving page is positioned absolutely INSIDE
// it for the two-view transition, so it must not cover the tab strip.
VNodePtr UiApp::build_page_slot() {
  std::string page_id;
  VNodePtr page;
  if (st_.modal_page == "new") {
    // "新建" is a PAGE inside the tab area, not a full-window modal: the tab
    // strip stays visible (you can still switch tabs from it).
    page_id = "new";
    page = build_new_tab();
  } else if (st_.active_tab == "home") {
    page_id = "home";
    page = build_home();
  } else {
    page_id = "session";
    page = build_session();
  }
  page->key = "page:" + page_id + (page_id == "new" ? "" : st_.active_tab);
  // The framework applies the animation, looked up from the page's declaration
  // above - so a page switch animates because it is DECLARED, not because a
  // builder remembered to add a class. The key change makes the diff recreate
  // the node, which is what fires the animation.
  //
  // The token also carries the load state: a session page whose history has
  // arrived animates again, so a slow load does not spend the animation on an
  // empty page (which is how an animation could look like it never ran).
  //
  // Direction: a backward move (back into the tab we came from) slides in from
  // the LEFT, a forward one from the right, so the motion matches the navigation
  // instead of always coming from the same side.
  const char* pg_anim = page_anim_for(page_id);
  if (pg_anim && std::strcmp(pg_anim, anim::kView) == 0 && !page_dir_.empty()) {
    pg_anim = (page_dir_ == "-1") ? anim::kSlideRight : anim::kSlideLeft;
  }
  add_anim(page, pg_anim ? pg_anim : anim::kView);
  // Stagger: the incoming page waits until the outgoing one is ~80% gone.
  // Expressed INLINE rather than as a class: it is re-applied by every render
  // during the transition (so a mid-transition re-render cannot drop it and make
  // the entrance jump to its end) and the next switch simply overwrites it (so
  // the delay cannot leak into a later animation).
  H pageh(page);
  pageh.style("animation-delay", page_dir_.empty() ? "0s" : ".2s");
  if (!page_dir_.empty()) pageh.style("animation-fill-mode", "backwards");
  page->exit_anim = (page_id == "new")
                        ? anim::kExitFade
                        : ((page_dir_ == "-1") ? anim::kExitRight : anim::kExitLeft);
  {
    std::string token = page_id;
    if (page_id == "session" && st_.session_loaded) token += ":loaded";
    page->anim_key = token;
  }
  H slot = el("div", "page-slot");
  slot.key("page-slot");
  slot.add(page);
  return slot.get();
}
// ===========================================================================
// 左侧栏模式：项目导航
// ===========================================================================
// 这不是"竖过来的标签条"。顶栏模式的标签是一个可以关掉的工作集；左侧栏是
// 导航：永远按项目列出全部会话（和主页·项目一致），点一个就打开，不关闭、
// 不入工作集、不因为开得多而变长。宽度独立（可拖拽），可最小化成一条窄条。
// 会话状态点：运行中=转圈、待确认=黄、报错=红、完成=蓝、空闲=空心。
// 颜色是"这一格现在怎么样"的唯一提示，所以放在标题前面而不是 hover 里。
H session_dot_with(const std::string& base, const std::string& loop_state,
                   const std::string& last_error, bool running,
                   int terminal_count = 0, int auto_round = 0) {
  std::string cls = base;
  std::string title = tr("空闲");
  if (loop_state == "waiting") {
    cls += " waiting";
    title = tr("等待你确认");
  } else if (running) {
    cls += " running";
    title = tr("正在运行");
  } else if (!last_error.empty()) {
    cls += " failed";
    title = tr("上次运行出错");
  } else if (auto_round > 0 || terminal_count > 0) {
    // Purple: background work. An auto-continue round is exactly this - the
    // session is doing work nobody typed - and a live terminal can still print.
    // Without the auto_round term the dot read "idle" while the agent was
    // actually running the next round, which is the "没有紫色小圆点" report.
    cls += " background";
    if (auto_round > 0) {
      title = tr("自动继续中（第 ") + itos(auto_round) + tr(" 轮）");
      if (terminal_count > 0) title += tr("，终端 ") + itos(terminal_count) + tr(" 个");
    } else {
      title = tr("后台运行中（终端 ") + itos(terminal_count) + tr(" 个）");
    }
  } else if (!loop_state.empty() && loop_state != "idle") {
    cls += " done";
    title = tr("已完成");
  }
  H d = el("span", cls);
  d.attr("title", title);
  return d;
}
H session_dot(const std::string& loop_state, const std::string& last_error,
              bool running, int terminal_count = 0, int auto_round = 0) {
  return session_dot_with("ps-dot", loop_state, last_error, running, terminal_count,
                          auto_round);
}

VNodePtr UiApp::build_nav_rail() {
  H rail = el("div", "nav-rail");
  rail.key("nav-rail");
  rail.style("width", itos(st_.nav_width) + "px");
  rail.style("flex", "0 0 auto");

  H head = el("div", "nav-head");
  head.add(el("span", "nav-title").text(tr("项目")));
  head.add(el("span", "grow"));
  // 新建：打开"新建"页（和顶栏 "+" 同一个页面），不是直接在当前项目里开会话
  // ——"新建"要先选项目，这个选择不能替用户做。
  head.add(comp::icon_button("square-plus", tr("新建"), [this](const std::string&) {
    open_new_tab();
  }));
  head.add(comp::icon_button("magnifying-glass", tr("搜索"), [this](const std::string&) {
    update([&](AppState& s) { s.home_tab = 3; });
    show("home");
  }));
  head.add(comp::icon_button("chevron-left", tr("收起侧栏"), [this](const std::string&) {
    update([&](AppState& s) { s.nav_collapsed = true; });
  }));
  rail.add(head);

  // 排序/筛选保留在栏里（它很短），但搜索不放在这里：左栏本来就窄，塞一个
  // 输入框会把会话标题挤到只剩几个字。点放大镜跳到全局搜索页。
  H tools = el("div", "nav-tools");
  H sortrow = el("div", "nav-sort");
  const char* sortLabels[3] = {"最近", "名称", "状态"};
  const char* sortVals[3] = {"", "title", "status"};
  for (int i = 0; i < 3; ++i) {
    std::string v = sortVals[i];
    H b = el("div", st_.session_sort == v ? "nav-sort-btn active" : "nav-sort-btn");
    b.on(EventKind::kClick, [this, v](const std::string&) {
      update([&](AppState& s) { s.session_sort = v; });
    });
    b.text(tr(sortLabels[i]));
    sortrow.add(b);
  }
  tools.add(sortrow);
  rail.add(tools);

  // 主页入口：左栏模式下没有标签条，主页必须能从导航里进去
  H home = el("div", st_.active_tab == "home" && st_.modal_page.empty()
                          ? "nav-home active" : "nav-home");
  home.on(EventKind::kClick, [this](const std::string&) { show("home"); });
  home.add(el("i", "fa fa-house"));
  home.add(el("span").text(tr("主页")));
  rail.add(home);

  H body = el("div", "nav-body");
  if (st_.projects.empty()) {
    body.add(comp::empty_state(tr("还没有项目。"), tr("打开文件夹"),
                               [this](const std::string&) { pick_and_open_folder(); }));
  }
  // 排序：导航栏会越来越长，没有排序只能靠肉眼找。搜索不在这里——见上面
  // 放大镜的说明（左栏太窄，输入框会把标题挤没）。
  size_t nav_hits = 0;
  size_t nav_groups = 0;  // project headers rendered (even with no sessions)
  for (size_t i = 0; i < st_.projects.size(); ++i) {
    const ProjectCard& p = st_.projects[i];
    std::vector<ProjectCard::SessionRow> rows;
    for (size_t k = 0; k < p.sessions.size(); ++k) rows.push_back(p.sessions[k]);
    // A project with no sessions still gets its header: the header carries the
    // two actions (新建会话 / 打开文件夹) and a project you just opened has no
    // sessions yet - skipping it made the project invisible until the first
    // session existed, and its 打开文件夹 button with it.
    // sort: 最近 (default, already sorted by backend) / 名称 / 状态
    if (st_.session_sort == "title") {
      std::stable_sort(rows.begin(), rows.end(),
                       [](const ProjectCard::SessionRow& a,
                          const ProjectCard::SessionRow& b) { return a.title < b.title; });
    } else if (st_.session_sort == "status") {
      auto rank = [](const ProjectCard::SessionRow& r) {
        if (r.loop_state == "waiting") return 0;
        // An auto round is "running" for the user even though no user message
        // started it, so it sorts with the busy sessions.
        if (r.running || r.auto_round > 0) return 1;
        if (!r.last_error.empty()) return 2;
        return 3;
      };
      std::stable_sort(rows.begin(), rows.end(),
                       [&rank](const ProjectCard::SessionRow& a,
                               const ProjectCard::SessionRow& b) {
        return rank(a) < rank(b);
      });
    }
    H grp = el("div", "nav-proj");
    H ph = el("div", "nav-proj-head");
    ph.add(el("span", "nav-proj-mono").text(
        p.name.empty() ? "?" : p.name.substr(0, p.name.size() > 1 ? 2 : 1)));
    ph.add(el("span", "nav-proj-name").text(p.name));
    std::string pid = p.pid;
    // 顺序是 [打开文件夹][+]，和用户要求一致：文件夹是“打开这个项目”，
    // 新建是“在这个项目里做新东西”，先定位再新建。
    H rev = comp::icon_button("folder-open", tr("在资源管理器中打开") + " " + p.name,
                              [this, pid](const std::string&) { reveal_project(pid); });
    rev.cls("nav-proj-reveal");
    ph.add(rev);
    H plus = comp::icon_button("square-plus", tr("在这个项目里新建会话"),
                               [this, pid](const std::string&) {
      new_session_in_project(pid);
    });
    plus.cls("nav-proj-add");
    ph.add(plus);
    grp.add(ph);
    // Per-project collapse: the control is the LAST row of the project list
    // (the user asked for 展开/收起 at the list end, not in the header).
    // The rail is NAVIGATION, not the project card: it keeps at most 10 rows per
    // project visible and puts "展开剩余 N 个" at the END of the list. A project
    // card scrolls instead (the home page is the place that shows everything).
    const size_t kNavLimit = 10;
    const size_t visible = p.nav_open ? rows.size()
                                      : (rows.size() < kNavLimit ? rows.size()
                                                                 : kNavLimit);
    for (size_t k = 0; k < visible; ++k) {
      const ProjectCard::SessionRow& s = rows[k];
      ++nav_hits;
      std::string sid = s.sid;
      std::string title = s.title;
      H row = el("div", s.sid == st_.active_tab ? "nav-session active" : "nav-session");
      row.on(EventKind::kClick, [this, sid, title](const std::string&) {
        open_session(sid, title);
      });
      // Right-click a session in the rail: same menu as the project card row.
      row.on(EventKind::kContextMenu, [this, sid](const std::string& v) {
        size_t t = v.find('\t');
        int x = std::atoi(v.substr(0, t).c_str());
        int y = t == std::string::npos ? 0 : std::atoi(v.substr(t + 1).c_str());
        update([&](AppState& s2) {
          s2.ctx_open = true;
          s2.ctx_x = x;
          s2.ctx_y = y;
          s2.ctx_kind = "session";
          s2.ctx_id = sid;
        });
      });
      // LIVE state for the active session + "news since you looked" for the rest
      // (see dot_for).
      H nd = dot_for(s);
      nd.cls("nav-dot");  // same colour rules, rail-sized
      row.add(nd);
      row.add(el("span", "nav-session-title").text(s.title));
      grp.add(row);
    }
    nav_hits += rows.size() - visible;  // hidden by the cap, not by a filter
    if (rows.size() > kNavLimit) {
      H tg = el("div", "nav-session nav-more");
      tg.text(p.nav_open
                  ? tr("收起") + " \u25be"
                  : tr("展开剩余 ") +
                        itos(static_cast<int>(rows.size() - kNavLimit)) +
                        tr(" 个") + " \u25b8");
      tg.on(EventKind::kClick, [this, i](const std::string&) {
        update([&](AppState& s) {
          if (i < s.projects.size()) {
            s.projects[i].nav_open = !s.projects[i].nav_open;
          }
        });
      });
      grp.add(tg);
    }
    body.add(grp);
    ++nav_groups;
  }
  // Only when NOTHING is listed: a project with no sessions still renders its
  // header (it carries 新建会话 / 打开文件夹), so "没有匹配的会话" would be wrong
  // there - the rail is not empty, it just has no sessions yet.
  if (nav_groups == 0) {
    body.add(el("div", "nav-empty").text(
        st_.projects.empty() ? tr("还没有项目") : tr("没有匹配的会话")));
  }
  rail.add(body);

  H foot = el("div", "nav-foot");
  foot.add(comp::button(tr("打开文件夹"), [this](const std::string&) {
    pick_and_open_folder();
  }, "ghost"));
  // The home footer (hidden in this mode) carried 新建项目; keep it reachable
  // from the rail so the action is not lost with the bar.
  foot.add(comp::icon_button("folder-plus", tr("新建项目"), [this](const std::string&) {
    call_async("project.pickFolder", Json::object(), [this](const BackendResult& r) {
      if (!r.ok) return;
      std::string path = jsonutil::get<std::string>(r.data, "path", "");
      if (path.empty()) return;
      call_async("project.create", Json{{"path", path}}, [this](const BackendResult&) {
        load_projects();
      });
    });
  }));
  foot.add(comp::icon_button("gear", tr("设置"), [this](const std::string&) {
    open_modal_page("settings");
  }));
  rail.add(foot);
  return rail.get();
}

// ===========================================================================
// Home
// ===========================================================================
VNodePtr UiApp::build_home() {
  H wrap = el("div", "page home-page");
  wrap.attr("data-home-tab", itos(st_.home_tab));  // diagnostics + tests
  // centered title buttons: 探索 / 项目 / 用量统计 (+ a search icon at the right)
  std::vector<std::string> items;
  items.push_back(tr("探索"));
  items.push_back(tr("项目"));
  items.push_back(tr("用量统计"));
  H head = el("div", "home-head");
  head.add(comp::title_tabs(items, st_.home_tab > 2 ? -1 : st_.home_tab,
                            [this](const std::string& v) {
    int idx = std::atoi(v.c_str());
    update([&](AppState& s) { s.home_tab = idx; });
    if (idx == 2) {
      // 用量页要显示"按供应商"的范围列表：那来自 provider.listProviders，
      // 以前只有打开过设置或模型选择器才会加载，所以第一次进用量页左侧是空的。
      if (!st_.providers_loaded) load_providers();
      // ALWAYS re-read on entry: the page used to load exactly once per process,
      // so switching back after a turn showed stale numbers ("切页面用量数据不更新").
      load_usage();
    }
  }));
  // 搜索入口放在标题栏最右端（不是紧跟页签）：它是"整页"的动作，右对齐才
  // 不会随着页签文字长度左右浮动。
  H sbtn = comp::icon_button("magnifying-glass", tr("搜索"), [this](const std::string&) {
    update([&](AppState& s) { s.home_tab = 3; });
  });
  sbtn.cls(st_.home_tab == 3 ? "home-search-btn active" : "home-search-btn");
  sbtn.key("home-search-btn");
  head.add(sbtn);
  wrap.add(head);

  H body = el("div", "home-body");
  switch (st_.home_tab) {
    case 0: {
      // The explore page lists MCP + skills, so make sure they are loaded
      // (they are normally fetched by the settings pages).
      if (!st_.skills_loaded) load_skills();
      if (!st_.mcp_loaded) load_mcp_tools();
      VNodePtr p = build_home_explore();
      p->key = "home:explore";
      // Sub-page swap: a fade, NOT the row entry animation. The row animation
      // lifts content by a few pixels, which on a whole page reads as "the page
      // jumped up from the bottom" (that is exactly how switching back from 用量
      // to 项目 looked).
      add_anim(p, anim::kFade);
      p->anim_key = "home:" + itos(st_.home_tab);
      body.add(p);
      break;
    }
    case 2: {
      // Directly opening the page (home_tab=2 restored / tests) must load the
      // same data the tab click does: providers (the left scope list) and usage.
      if (!st_.providers_loaded) load_providers();
      if (!st_.usage_loaded) load_usage();
      VNodePtr p = build_home_usage();
      p->key = "home:usage";
      add_anim(p, anim::kFade);
      p->anim_key = "home:" + itos(st_.home_tab);
      body.add(p);
      break;
    }
    default: {
      if (st_.home_tab == 3) {
        VNodePtr p = build_home_search();
        p->key = "home:search";
        add_anim(p, anim::kFade);
        p->anim_key = "home:" + itos(st_.home_tab);
        body.add(p);
        break;
      }
      VNodePtr p = build_home_projects();
      p->key = "home:projects";
      add_anim(p, anim::kFade);
      p->anim_key = "home:" + itos(st_.home_tab);
      body.add(p);
      break;
    }
  }
  wrap.add(body);

  // footer actions; both flows start from the native folder picker (the
  // browser cannot hand out OS paths, so the backend opens the dialog)
  //
  // In left-rail mode the rail already carries 打开文件夹 / 设置, so this bar
  // would be a second copy of the same controls pinned to the bottom of every
  // page. It is skipped there (the rail has 新建项目 instead).
  if (sv_str(st_.settings_values, "ui.tabs", "top") == "left") return wrap.get();
  H foot = el("div", "home-foot");
  foot.add(comp::button(tr("打开文件夹"), [this](const std::string&) {
    pick_and_open_folder();
  }, "primary"));
  foot.add(comp::button(tr("新建项目"), [this](const std::string&) {
    call_async("project.pickFolder", Json::object(), [this](const BackendResult& r) {
      if (!r.ok) return;
      std::string path = jsonutil::get<std::string>(r.data, "path", "");
      if (path.empty()) return;  // cancelled
      call_async("project.create", Json{{"path", path}}, [this](const BackendResult&) {
        load_projects();
      });
    });
  }));
  H grow = el("span", "grow");
  foot.add(grow);
  foot.add(comp::button(tr("设置"), [this](const std::string&) {
    open_modal_page("settings");
  }, "ghost"));
  wrap.add(foot);
  return wrap.get();
}

// 顶层 "+" 打开的页面：项目卡片 + 每个项目的会话列表（点会话即打开、点
// "新建会话"即建）。它**不是标签页**：盖在当前标签页之上，关掉就消失。
VNodePtr UiApp::build_new_tab() {
  H wrap = el("div", "page new-page");
  H head = el("div", "new-head");
  head.add(el("div", "new-title").text(tr("新建")));
  head.add(el("div", "hint").text(
      tr("选一个项目新建会话，或打开一个已有的会话。")));
  H acts = el("div", "new-acts");
  // 搜索框：新建页同样是"找到某个会话"的入口，所以这里也能直接搜
  H nsearch = comp::search_box(st_.search_query, tr("搜索会话…"),
                               [this](const std::string& v) {
    update([&](AppState& s) { s.search_query = v; });
  });
  nsearch.key("new-search-input");
  acts.add(nsearch);
  acts.add(comp::button(tr("打开文件夹"), [this](const std::string&) {
    pick_and_open_folder();
  }, "primary"));
  acts.add(comp::button(tr("设置"), [this](const std::string&) {
    open_modal_page("settings");
  }, "ghost"));
  acts.add(el("span", "grow"));
  acts.add(comp::icon_button("\u2715", tr("关闭"), [this](const std::string&) {
    close_modal_page();
  }));
  head.add(acts);
  wrap.add(head);
  H body = el("div", "new-body");
  if (st_.search_query.empty()) {
    VNodePtr cards = build_home_projects();
    cards->key = "new:projects";
    body.add(cards);
  } else {
    // A query narrows the page to matching sessions instead of the full cards:
    // that is the whole point of the box being here.
    VNodePtr results = build_home_search();
    results->key = "new:search";
    body.add(results);
  }
  wrap.add(body);
  return wrap.get();
}

// 探索（goal.md：未来作为 MCP / Skill / 插件的浏览器）。
// It is the "what can this agent do" page: everything the model can invoke, in
// one searchable list. MCP entries are model-invoked only; skills are the one
// kind the USER can type as /name, so they are marked differently.
VNodePtr UiApp::build_home_explore() {
  H wrap = el("div", "explore");
  H box = el("div", "explore-box");
  box.add(el("div", "explore-title").text(tr("探索")));
  box.add(el("div", "explore-sub").text(
      tr("这台机器上的能力：MCP 工具与 Skill。")));
  H search = comp::search_box(st_.explore_query, tr("搜索名称或说明…"),
                              [this](const std::string& v) {
    // must re-render: the filter decides which rows exist
    update([&](AppState& s) { s.explore_query = v; });
  });
  box.add(search);
  wrap.add(box);

  const std::string q = lower_ascii(st_.explore_query);
  auto hit = [&q](const std::string& a, const std::string& b) {
    if (q.empty()) return true;
    return lower_ascii(a + " " + b).find(q) != std::string::npos;
  };

  size_t shown = 0;
  H list = el("div", "explore-list");

  // --- MCP ---
  H mcp_sec = el("div", "explore-sec");
  // Section cards rise in sequence (same intent as 项目 cards). The delay is
  // per SECTION here, not per row: a capability list can be long, and a
  // 40ms-per-row cascade would take a second to finish.
  mcp_sec.style("animation-delay", "0ms");
  mcp_sec.style("animation-fill-mode", "backwards");
  H mcp_head = el("div", "explore-sec-head");
  mcp_head.add(el("i", "fa fa-plug"));
  mcp_head.add(el("span").text(tr("MCP")));
  mcp_head.add(comp::badge(tr("模型调用")));
  mcp_sec.add(mcp_head);
  size_t mcp_shown = 0;
  for (size_t i = 0; i < st_.mcp_tools.size(); ++i) {
    const AppState::McpRow& m = st_.mcp_tools[i];
    if (!hit(m.name, m.description + " " + m.dir)) continue;
    ++mcp_shown;
    ++shown;
    H row = el("div", m.enabled ? "explore-row" : "explore-row off");
    row.add(el("span", "er-name").text(m.name));
    row.add(el("span", "er-desc dim").text(m.description));
    row.add(el("span", "grow"));
    if (!m.enabled) row.add(comp::badge(tr("已停用")));
    row.add(comp::icon_button("sliders", tr("在设置中管理"), [this](const std::string&) {
      update([&](AppState& s) { s.settings_nav = "mcp"; });
      open_modal_page("settings");
    }));
    mcp_sec.add(row);
  }
  if (mcp_shown == 0) {
    mcp_sec.add(el("div", "explore-empty").text(
        st_.mcp_tools.empty() ? tr("还没有 MCP。可在设置里探测或导入。")
                              : tr("没有匹配的 MCP。")));
  }
  list.add(mcp_sec);

  // --- Skill ---
  H sk_sec = el("div", "explore-sec");
  sk_sec.style("animation-delay", "60ms");
  sk_sec.style("animation-fill-mode", "backwards");
  H sk_head = el("div", "explore-sec-head");
  sk_head.add(el("i", "fa fa-wand-magic-sparkles"));
  sk_head.add(el("span").text(tr("Skill")));
  sk_head.add(comp::badge(tr("可 /调用")));
  sk_sec.add(sk_head);
  size_t sk_shown = 0;
  for (size_t i = 0; i < st_.skills.size(); ++i) {
    const AppState::SkillRow& s = st_.skills[i];
    std::string label = s.title.empty() ? s.name : s.title;
    if (!hit(label, s.name + " " + s.description)) continue;
    ++sk_shown;
    ++shown;
    H row = el("div", "explore-row");
    row.add(el("span", "er-name").text(label));
    row.add(el("span", "er-slash").text("/" + s.name));
    row.add(el("span", "er-desc dim").text(s.description));
    row.add(el("span", "grow"));
    std::string name = s.name;
    row.add(comp::icon_button("eye", tr("查看内容"), [this, name](const std::string&) {
      call_async("skill.load", Json{{"name", name}}, [this, name](const BackendResult& r) {
        toast(r.ok ? (tr("已加载 skill：") + name) : (tr("加载失败：") + r.message));
      });
    }));
    sk_sec.add(row);
  }
  if (sk_shown == 0) {
    sk_sec.add(el("div", "explore-empty").text(
        st_.skills.empty() ? tr("还没有 Skill。可在设置里探测或导入。")
                           : tr("没有匹配的 Skill。")));
  }
  list.add(sk_sec);

  if (shown == 0 && !q.empty()) {
    wrap.add(comp::empty_state(tr("没有匹配的能力。"), "", nullptr));
  } else {
    wrap.add(list);
  }
  return wrap.get();
}

VNodePtr UiApp::build_home_search() {
  H wrap = el("div", "search-page");
  H box = el("div", "search-box-wrap");
  H search = comp::search_box(st_.search_query, tr("搜索会话标题、项目路径或对话内容…"),
                              [this](const std::string& v) {
    // Fires the BACKEND query as you type. Matching titles locally and calling
    // it "search" is what made a content search always come back empty.
    const std::string q = v;
    update([&](AppState& s) { s.search_query = q; });
    run_search(q);
  });
  search.key("global-search-input");
  box.add(search);
  wrap.add(box);

  const std::string q = st_.search_query;
  if (q.empty()) {
    wrap.add(comp::empty_state(tr("输入关键词搜索所有项目：标题、项目路径、对话内容。"),
                              "", nullptr));
    return wrap.get();
  }
  // SCROLLABLE RESULTS. The page itself is `overflow: auto`, but a result list
  // that grows past the viewport pushed the box away and could not be scrolled
  // on its own - the search page and the terminal both had "结果很多就滚不了".
  H list = el("div", "search-results");
  list.key("global-search-results");
  list.style("overflow", "auto");
  list.style("max-height", "calc(100vh - 190px)");
  list.style("flex", "1 1 auto");
  list.style("min-height", "0");

  size_t hits = 0;
  for (size_t i = 0; i < st_.search_hits.size(); ++i) {
    const AppState::SearchHit& h = st_.search_hits[i];
    ++hits;
    std::string sid = h.sid;
    std::string title = h.title;
    const bool content_hit = h.match_kind == "content";
    H row = el("div", content_hit ? "search-row content" : "search-row");
    // Results cascade in like project cards (capped: a broad query can match
    // dozens, and the last one should not appear a second later).
    int stagger = static_cast<int>(hits - 1) * 30;
    if (stagger > 240) stagger = 240;
    row.style("animation-delay", itos(stagger) + "ms");
    row.style("animation-fill-mode", "backwards");
    row.on(EventKind::kClick, [this, sid, title](const std::string&) {
      open_session(sid, title);
    });
    // The status dot is per SESSION; a content hit is still that session, so
    // reuse the sidebar's dot when the session is in one of the loaded cards.
    bool dotted = false;
    for (size_t p = 0; p < st_.projects.size() && !dotted; ++p) {
      for (size_t k = 0; k < st_.projects[p].sessions.size(); ++k) {
        if (st_.projects[p].sessions[k].sid != sid) continue;
        row.add(dot_for(st_.projects[p].sessions[k]));
        dotted = true;
        break;
      }
    }
    if (!dotted) row.add(el("span", "sr-dot-spacer"));
    H txt = el("div", "search-row-text");
    txt.add(el("div", "search-row-title").text(h.title));
    if (content_hit && !h.excerpt.empty()) {
      // The excerpt IS the answer to "where is this word": show the match with
      // its surroundings, and say which turn it was in.
      txt.add(el("div", "search-row-excerpt").text(h.excerpt));
      std::string sub = h.project_name + "  ·  " + tr("第") +
                        itos(static_cast<int>(h.turn_index + 1)) + tr("轮");
      txt.add(el("div", "search-row-sub dim").text(sub));
    } else {
      txt.add(el("div", "search-row-sub dim").text(
          h.project_name + "  ·  " + h.project_path));
    }
    row.add(txt);
    row.add(el("span", "grow"));
    if (h.updated_ms > 0) {
      row.add(el("span", "search-row-time dim").text(rel_time(h.updated_ms)));
    }
    list.add(row);
  }
  if (hits == 0) {
    if (!st_.search_loaded) {
      wrap.add(comp::empty_state(tr("搜索中…"), "", nullptr));
    } else if (!st_.search_error.empty()) {
      wrap.add(comp::empty_state(tr("搜索失败：") + st_.search_error, "", nullptr));
    } else {
      wrap.add(comp::empty_state(tr("没有匹配的会话或内容。"), "", nullptr));
    }
  } else {
    wrap.add(list);
  }
  return wrap.get();
}

VNodePtr UiApp::build_home_projects() {
  H wrap = el("div", "projects");
  if (st_.projects.empty()) {
    wrap.add(comp::empty_state(
        "还没有项目。点「打开文件夹」选择目录，或直接把文件夹拖进窗口。",
        "打开文件夹", [this](const std::string&) { pick_and_open_folder(); }));
    return wrap.get();
  }
  for (size_t i = 0; i < st_.projects.size(); ++i) {
    ProjectCard& p = st_.projects[i];
    H card = el("div", "proj-card");
    // Stagger the rise: each card starts a beat after the previous one, so a
    // list of them reads as a cascade instead of one block appearing. Capped so
    // a long list does not take a second to finish.
    card.style("animation-delay", itos(static_cast<int>(i) * 40) + "ms");
    card.style("animation-fill-mode", "backwards");

    // ---- left: identity block ----
    // A monogram + name + path, then the numbers that matter, then the primary
    // action. The old version stacked two full-width labelled buttons here,
    // which is what made the column look like a form.
    H top = el("div", "proj-top");
    H idrow = el("div", "proj-id");
    H mono = el("span", "proj-mono");
    // Two letters at most; a path-like name otherwise collapses to one glyph.
    mono.text(p.name.empty() ? "?" : p.name.substr(0, p.name.size() > 1 ? 2 : 1));
    idrow.add(mono);
    H idtext = el("div", "proj-idtext");
    idtext.add(el("div", "proj-name").text(p.name));
    idtext.add(el("div", "proj-path").text(p.path));
    idrow.add(idtext);
    top.add(idrow);

    H stats = el("div", "proj-stats");
    H st1 = el("div", "proj-stat");
    st1.add(el("span", "psv").text(itos(p.session_count)));
    st1.add(el("span", "psl").text(tr("会话")));
    stats.add(st1);
    if (!p.updated.empty()) {
      H st2 = el("div", "proj-stat");
      st2.add(el("span", "psv").text(p.updated));
      st2.add(el("span", "psl").text(tr("最近")));
      stats.add(st2);
    }
    top.add(stats);

    H actions = el("div", "proj-actions");
    std::string pid = p.pid;
    // 新建会话 is the reason you open this page, so it is a real button in the
    // identity block rather than the last row of a list you have to scroll to.
    H mk = comp::button(tr("新建会话"), [this, pid](const std::string&) {
      new_session_in_project(pid);
    }, "primary");
    mk.cls("proj-new");
    actions.add(mk);
    if (!pid.empty()) {
      H reveal = comp::icon_button("folder-open", tr("在资源管理器中打开"),
                                   [this, pid](const std::string&) { reveal_project(pid); });
      actions.add(reveal);
      H rm = comp::icon_button("trash", tr("移出列表（不删除文件）"),
                               [this, pid](const std::string&) {
        call_async("project.remove", Json{{"pid", pid}}, [this](const BackendResult&) {
          load_projects();
        });
      });
      actions.add(rm);
    }
    top.add(actions);
    card.add(top);

    // ---- right: session list ----
    // The list is ALWAYS built - CSS decides how it is shown (wide: directly,
    // with its own height and scroll; narrow: stacked below and collapsed until
    // the header is clicked).
    H right = el("div", p.expanded ? "proj-right open" : "proj-right");
    H rhead = el("div", "proj-right-head");
    rhead.on(EventKind::kClick, [this, i](const std::string&) {
      update([&](AppState& s) {
        if (i < s.projects.size()) s.projects[i].expanded = !s.projects[i].expanded;
      });
    });
    rhead.add(el("span", "prh-title").text(tr("会话")));
    rhead.add(el("span", "prh-count").text(itos(p.session_count)));
    rhead.add(el("span", "grow"));
    // The wide layout SCROLLS the whole list (the user's rule: 主页那个是直接
    // 滚动). All rows are rendered here - capping them at 10 is the left rail's
    // rule, not the project card's. The narrow layout still uses the header
    // collapse, where the list is stacked and a long one would push the card
    // off screen.
    right.add(rhead);
    H list = el("div", "proj-sessions");
    for (size_t k = 0; k < p.sessions.size(); ++k) {
      const ProjectCard::SessionRow& s = p.sessions[k];
      std::string sid = s.sid;
      if (s.renaming) {
        // Inline rename: the row turns into an input. Enter commits, blur also
        // commits (clicking away is the normal way to finish), Esc cancels.
        H rrow = el("div", "proj-session renaming");
        rrow.add(dot_for(s));
        H inp = comp::text_input(s.rename_text, tr("会话名称"),
                                 [this, sid](const std::string& v) {
          update([&](AppState& st2) {
            for (size_t a = 0; a < st2.projects.size(); ++a) {
              for (size_t b = 0; b < st2.projects[a].sessions.size(); ++b) {
                if (st2.projects[a].sessions[b].sid == sid) {
                  st2.projects[a].sessions[b].rename_text = v;
                }
              }
            }
          });
        }, [this, sid](const std::string&) { commit_rename_session(sid); });
        inp.cls("ps-rename-input");
        inp.key("session-rename-input");
        // Enter commits; so does losing focus (clicking away is the normal way
        // to finish a rename). Esc is not bound here - the adapter's text input
        // has no per-node Esc, and committing is the safer default.
        inp.on(EventKind::kBlur, [this, sid](const std::string&) {
          commit_rename_session(sid);
        });
        rrow.add(inp);
        list.add(rrow);
        continue;
      }
      H row = el("div", "proj-session");
      std::string title = s.title;
      row.on(EventKind::kClick, [this, sid, title](const std::string&) {
        open_session(sid, title);
      });
      // Right-click a session row: open / rename / delete. The hover buttons
      // already do this, but they only appear on hover - right-click is the
      // conventional path, and with the browser menu suppressed it would
      // otherwise do nothing.
      row.on(EventKind::kContextMenu, [this, sid](const std::string& v) {
        size_t t = v.find('\t');
        int x = std::atoi(v.substr(0, t).c_str());
        int y = t == std::string::npos ? 0 : std::atoi(v.substr(t + 1).c_str());
        update([&](AppState& s2) {
          s2.ctx_open = true;
          s2.ctx_x = x;
          s2.ctx_y = y;
          s2.ctx_kind = "session";
          s2.ctx_id = sid;
        });
      });
      H dot = dot_for(s);
      row.add(dot);
      row.add(el("span", "ps-title").text(s.title));
      row.add(el("span", "grow"));
      if (s.updated_ms > 0) {
        row.add(el("span", "ps-time dim").text(rel_time(s.updated_ms)));
      }
      // Hover actions: rename + delete. Hidden until hover so a long list does
      // not read as a toolbar; the click must not open the session either.
      H acts = el("span", "ps-acts");
      H ren = comp::icon_button("pen", tr("重命名"), [this, sid](const std::string&) {
        begin_rename_session(sid);
      });
      acts.add(ren);
      H del = comp::icon_button("\u2715", tr("删除会话（不可恢复）"),
                                [this, sid, title](const std::string&) {
        confirm_delete_session(sid, title);
      });
      acts.add(del);
      row.add(acts);
      list.add(row);
    }
    if (p.sessions.empty()) {
      H empty = el("div", "proj-session dim-none");
      empty.add(el("span", "ps-title").text(tr("暂无会话")));
      list.add(empty);
    }
    H addrow = el("div", "proj-session add");
    std::string pid2 = p.pid;
    addrow.on(EventKind::kClick, [this, pid2](const std::string&) {
      new_session_in_project(pid2);
    });
    addrow.add(el("span", "ps-title").text(tr("+ 新建会话")));
    list.add(addrow);
    right.add(list);
    card.add(right);
    wrap.add(card);
  }
  return wrap.get();
}

VNodePtr UiApp::build_home_usage() {
  H wrap = el("div", "usage-page");
  // The page's own entrance comes from build_home (anim::kFade), the same intent
  // every other home sub-page uses. A second animation here overrode it and
  // made this page alone enter with a different motion. The per-section stagger
  // tokens below still drive the bars and rows.

  // ---- left: real scopes (总计 + one per provider) ----
  // The old list was a hardcoded array of three strings, one of which was
  // literally "自定义" - it could not select anything.
  H left = el("div", "usage-scopes");
  H tot = el("div", st_.usage_scope.empty() ? "scope sel" : "scope");
  tot.on(EventKind::kClick, [this](const std::string&) {
    update([&](AppState& s) { s.usage_scope.clear(); });
    load_usage();
    load_balances(false);  // a different scope = a different provider
  });
  tot.add(el("span").text(tr("总计")));
  left.add(tot);
  for (size_t i = 0; i < st_.providers.size(); ++i) {
    const AppState::ProviderRow& p = st_.providers[i];
    bool sel = st_.usage_scope == p.id;
    H it = el("div", sel ? "scope sel" : "scope");
    std::string pid = p.id;
    it.on(EventKind::kClick, [this, pid](const std::string&) {
      update([&](AppState& s) { s.usage_scope = pid; });
      load_usage();
      load_balances(false);  // a different scope = a different provider
    });
    it.add(el("span").text(p.name.empty() ? p.id : p.name));
    left.add(it);
  }
  wrap.add(left);

  H panel = el("div", "usage-panel");

  // range tabs: the query is filtered by `from`, not by a fake bar chart.
  // Labels go through tr() so an English UI does not show "1 天".
  H ranges = el("div", "usage-ranges");
  const char* kRangeLabels[4] = {"1 天", "7 天", "30 天", "全部"};
  for (int i = 0; i < 4; ++i) {
    int idx = i;
    H b = el("div", i == st_.usage_range ? "usage-range active" : "usage-range");
    b.on(EventKind::kClick, [this, idx](const std::string&) {
      update([&](AppState& s) { s.usage_range = idx; });
      load_usage();
    });
    b.add(el("span").text(tr(kRangeLabels[i])));
    ranges.add(b);
  }
  panel.add(ranges);
  // Export: the numbers on this page are a view of the usage log, and the log is
  // what people take into a spreadsheet. The filter is the same one the page is
  // showing (scope + range), so the file matches what is on screen.
  {
    H acts = el("div", "usage-actions");
    acts.add(comp::icon_text_button("file-export", tr("导出 CSV"), [this](const std::string&) {
      Json filter = Json::object();
      if (!st_.usage_scope.empty()) filter["provider"] = st_.usage_scope;
      static const int kDays[4] = {1, 7, 30, 0};
      int days = kDays[st_.usage_range < 0 || st_.usage_range > 3 ? 1 : st_.usage_range];
      if (days > 0) {
        int64_t now = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
        filter["from"] = now - static_cast<int64_t>(days) * 86400 * 1000;
      }
      call_async("usage.exportCsv", Json{{"filter", filter}},
                 [this](const BackendResult& r) {
        if (!r.ok) {
          toast(tr("导出失败：") + r.message);
          return;
        }
        std::string path = jsonutil::get<std::string>(r.data, "path", "");
        toast(path.empty() ? tr("已导出") : (tr("已导出到 ") + path));
      });
    }, "ghost"));
    panel.add(acts);
  }

  // ---- totals ----
  H head = el("div", "usage-head");
  std::string calls = "0";
  std::string cost = "—";
  std::string in_tok = "0";
  std::string out_tok = "0";
  std::string all_tok = "0";
  if (st_.usage_loaded) {
    calls = std::to_string(jsonutil::get_int(st_.usage, "calls", 0));
    int64_t tin = jsonutil::get_int(st_.usage, "totalIn", 0);
    int64_t tout = jsonutil::get_int(st_.usage, "totalOut", 0);
    in_tok = fmt_tokens(tin);
    out_tok = fmt_tokens(tout);
    all_tok = fmt_tokens(tin + tout);
    std::string kind = jsonutil::get<std::string>(st_.usage, "costKind", "");
    double c = jsonutil::get_number(st_.usage, "totalCost", 0.0);
    char buf[64];
    if (kind == "money") {
      std::snprintf(buf, sizeof(buf), "¥%.4f", c);
      cost = buf;
    } else if (kind == "quota") {
      cost = tr("套餐内");
    } else {
      cost = tr("未知");
    }
  }
  head.add(comp::key_value(tr("调用次数"), calls));
  head.add(comp::key_value(tr("总 tokens"), all_tok));
  head.add(comp::key_value(tr("输入 tokens"), in_tok));
  head.add(comp::key_value(tr("输出 tokens"), out_tok));
  head.add(comp::key_value(tr("总成本"), cost));
  panel.add(head);


  // ---- by model: a DONUT (the user asked for 饼/环状图, not bars) ----
  // byModel merges providers: the stats page answers "how much did this MODEL
  // use", and the internal provider id is not user-facing (routing still carries
  // the provider - see session.send providerId).
  Json pm = st_.usage_loaded && st_.usage.contains("byModel") &&
                    st_.usage["byModel"].is_object()
                ? st_.usage["byModel"]
                : Json::object();
  std::vector<std::pair<std::string, int64_t> > rows;
  int64_t total_tok = 0;
  for (Json::const_iterator it = pm.begin(); it != pm.end(); ++it) {
    int64_t n = jsonutil::get_int(it.value(), "in", 0) +
                jsonutil::get_int(it.value(), "out", 0);
    if (n <= 0) n = jsonutil::get_int(it.value(), "calls", 0);  // tokens 未知时按次数
    if (n <= 0) continue;
    std::string model = jsonutil::get<std::string>(it.value(), "model", "");
    if (model.empty()) model = it.key();
    rows.push_back(std::make_pair(model, n));
    total_tok += n;
  }
  std::sort(rows.begin(), rows.end(),
            [](const std::pair<std::string, int64_t>& a,
               const std::pair<std::string, int64_t>& b) { return a.second > b.second; });

  // ---- by day: a real column chart over byDay ----
  // The backend has always returned byDay; nobody drew it. It is the one view
  // that shows WHEN the tokens went out, and it reads as a shape rather than
  // another table. Empty days inside the selected window are kept as zero
  // columns - dropping them would compress the time axis and lie about usage.
  {
    Json bd = st_.usage_loaded && st_.usage.contains("byDay") &&
                      st_.usage["byDay"].is_object()
                  ? st_.usage["byDay"]
                  : Json::object();
    std::map<int64_t, int64_t> by_day;
    std::map<int64_t, int64_t> by_day_calls;
    int64_t any_tokens = 0;
    for (Json::const_iterator it = bd.begin(); it != bd.end(); ++it) {
      int64_t day = std::strtoll(it.key().c_str(), nullptr, 10);
      int64_t n = jsonutil::get_int(it.value(), "in", 0) +
                  jsonutil::get_int(it.value(), "out", 0);
      by_day[day] = n;
      by_day_calls[day] = jsonutil::get_int(it.value(), "calls", 0);
      any_tokens += n;
    }
    // 供应商没回报 usage 时 token 全是 0。此时按调用次数画图，而不是画一排
    // 0 高度的柱子——"有 7 次调用"和"什么都没发生"是两件事。
    bool by_tokens = any_tokens > 0;
    static const int kDays2[4] = {1, 7, 30, 0};
    int win = kDays2[st_.usage_range < 0 || st_.usage_range > 3 ? 1 : st_.usage_range];
    int64_t today = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()) / 86400000;
    std::vector<int64_t> days;
    if (win > 0) {
      for (int i = win - 1; i >= 0; --i) days.push_back(today - i);
    } else {
      for (std::map<int64_t, int64_t>::const_iterator it = by_day.begin();
           it != by_day.end(); ++it) {
        days.push_back(it->first);
      }
      // 全部 can span years; keep the recent tail, which is what is read
      if (days.size() > 60) days.erase(days.begin(), days.end() - 60);
    }
    int64_t peak = 0, sum = 0;
    for (size_t i = 0; i < days.size(); ++i) {
      std::map<int64_t, int64_t>::const_iterator f = by_day.find(days[i]);
      int64_t n = f == by_day.end() ? 0 : f->second;
      if (!by_tokens) {
        std::map<int64_t, int64_t>::const_iterator c = by_day_calls.find(days[i]);
        n = c == by_day_calls.end() ? 0 : c->second;
      }
      if (n > peak) peak = n;
      sum += n;
    }
    H chart = el("div", "usage-chart usage-byday");
    H ctop = el("div", "chart-head");
    ctop.add(el("div", "chart-title").text(
        by_tokens ? tr("按天（输入 + 输出 tokens）") : tr("按天（调用次数）")));
    ctop.add(el("span", "grow"));
    ctop.add(el("span", "chart-total dim").text(
        sum > 0 ? (tr("合计 ") + itos(static_cast<int>(sum)) +
                   (by_tokens ? tr(" tokens") : tr(" 次"))) : std::string()));
    chart.add(ctop);
    H plot = el("div", "bar-chart");
    // The plot is keyed by the filters: changing the range or the provider
    // recreates the bars, which is what replays the growth animation.
    plot.key("ud:" + st_.usage_scope + ":" + itos(st_.usage_range) + ":" +
             itos(static_cast<int>(sum)));
    if (days.empty()) {
      plot.add(el("div", "hint").text(tr("暂无用量记录")));
    }
    for (size_t i = 0; i < days.size(); ++i) {
      std::map<int64_t, int64_t>::const_iterator f = by_day.find(days[i]);
      int64_t n = f == by_day.end() ? 0 : f->second;
      if (!by_tokens) {
        std::map<int64_t, int64_t>::const_iterator c = by_day_calls.find(days[i]);
        n = c == by_day_calls.end() ? 0 : c->second;
      }
      int pct = peak > 0 ? static_cast<int>(n * 100 / peak) : 0;
      if (n > 0 && pct < 2) pct = 2;  // a non-zero day must stay visible
      H bar = el("div", n > 0 ? "bar" : "bar zero");
      bar.style("--grow", itos(pct) + "%");
      bar.style("animation-delay", itos(static_cast<int>(i) * 16) + "ms");
      // 日期 + 数值：柱状图没有数值就只剩形状，读不出量
      time_t t = static_cast<time_t>(days[i] * 86400);
      struct tm* g = localtime(&t);
      char buf[80];
      if (g) {
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d · %ld %s",
                      g->tm_year + 1900, g->tm_mon + 1, g->tm_mday,
                      static_cast<long>(n), by_tokens ? "tokens" : "calls");
      } else {
        std::snprintf(buf, sizeof(buf), "%ld %s", static_cast<long>(n),
                      by_tokens ? "tokens" : "calls");
      }
      bar.attr("title", buf);
      plot.add(bar);
    }
    chart.add(plot);
    // date labels under the columns (only when they do not collide)
    if (!days.empty()) {
      H axis = el("div", "bar-axis");
      bool dense = days.size() <= 12;
      for (size_t i = 0; i < days.size(); ++i) {
        time_t t = static_cast<time_t>(days[i] * 86400);
        struct tm* g = localtime(&t);
        char lab[16] = "";
        if (g) std::snprintf(lab, sizeof(lab), "%d/%d", g->tm_mon + 1, g->tm_mday);
        bool show = dense || i == 0 || i + 1 == days.size() || (i % 5 == 0);
        H sp = el("span", show ? "ba-lab" : "ba-lab off");
        sp.text(show ? lab : std::string());
        axis.add(sp);
      }
      chart.add(axis);
    }
    panel.add(chart);
  }

  H bymodel = el("div", "usage-chart usage-bymodel");
  bymodel.add(el("div", "chart-title").text(tr("按模型")));
  if (rows.empty()) {
    bymodel.add(el("div", "hint").text(tr("暂无用量记录")));
  } else {
    // Keep the ring readable: the top 7 models + 其他. A 40-slice ring is noise.
    static const char* kDonutColors[] = {"#4f8cff", "#58c98b", "#e0a44a",
                                         "#b47cff", "#e05d7b", "#3fb6c9",
                                         "#9aa4b2", "#c9b46a"};
    const int kMaxSlices = 8;
    std::vector<std::pair<std::string, int64_t> > top;
    int64_t other = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      if (static_cast<int>(i) < kMaxSlices - 1) {
        top.push_back(rows[i]);
      } else {
        other += rows[i].second;
      }
    }
    if (other > 0) top.push_back(std::make_pair(tr("其他"), other));

    H wrap = el("div", "donut-wrap");
    H pie = el("div", "donut-pie");
    H ring = el("div", "donut-ring");
    std::string grad = "conic-gradient(";
    int64_t acc = 0;
    for (size_t i = 0; i < top.size(); ++i) {
      double from = total_tok > 0 ? acc * 100.0 / total_tok : 0.0;
      acc += top[i].second;
      double to = total_tok > 0 ? acc * 100.0 / total_tok : 0.0;
      char seg[64];
      std::snprintf(seg, sizeof(seg), "%s %.2f%% %.2f%%%s",
                    kDonutColors[i % 8], from, to,
                    i + 1 == top.size() ? "" : ", ");
      grad += seg;
    }
    grad += ")";
    ring.style("background", grad);
    ring.attr("title", tr("按模型的总 token 占比"));
    pie.add(ring);
    H hole = el("div", "donut-hole");
    hole.add(el("div", "donut-total").text(fmt_tokens(total_tok)));
    hole.add(el("div", "donut-label dim").text(tr("总 tokens")));
    pie.add(hole);
    wrap.add(pie);

    H legend = el("div", "donut-legend");
    for (size_t i = 0; i < top.size(); ++i) {
      int pct = total_tok > 0
                    ? static_cast<int>(top[i].second * 100 / total_tok)
                    : 0;
      H lr = el("div", "donut-item");
      lr.style("animation-delay", itos(30 + static_cast<int>(i) * 25) + "ms");
      H sw = el("span", "donut-swatch");
      sw.style("background", kDonutColors[i % 8]);
      lr.add(sw);
      lr.add(el("span", "donut-name").attr("title", top[i].first).text(top[i].first));
      lr.add(el("span", "donut-val dim").text(itos(pct) + "%"));
      legend.add(lr);
    }
    wrap.add(legend);
    bymodel.add(wrap);
  }
  panel.add(bymodel);

  // ---- table: byModel (providers merged), else an explicit empty state ----
  // Total tokens (in + out) is what the user watches; it replaces the cache
  // column, which was a per-row detail nobody read in this table.
  H tbl = el("table", "stat-table");
  H thead = el("tr");
  const char* hd[5] = {"模型", "输入", "输出", "总 tokens", "成本"};
  for (int i = 0; i < 5; ++i) thead.add(el("th").text(tr(hd[i])));
  tbl.add(thead);
  bool any = false;
  for (Json::const_iterator it = pm.begin(); it != pm.end(); ++it) {
    const Json& e = it.value();
    H tr = el("tr");
    std::string model = jsonutil::get<std::string>(e, "model", "");
    if (model.empty()) model = it.key();
    int64_t tin = jsonutil::get_int(e, "in", 0);
    int64_t tout = jsonutil::get_int(e, "out", 0);
    tr.add(el("td").text(model));
    tr.add(el("td").text(fmt_tokens(tin)));
    tr.add(el("td").text(fmt_tokens(tout)));
    tr.add(el("td").text(fmt_tokens(tin + tout)));
    tr.add(el("td").text(std::to_string(jsonutil::get_int(e, "cost", 0))));
    tbl.add(tr);
    any = true;
  }
  if (!any) {
    H tr = el("tr");
    for (int c = 0; c < 5; ++c) {
      tr.add(el("td").text(c == 0 ? std::string("（暂无用量记录）") : std::string()));
    }
    tbl.add(tr);
  }
  panel.add(tbl);
  // ---- 余额 / 额度（放在最后：它是"还剩多少"，先看用量再看余额）----
  // Per provider, by its ENDPOINT (the only thing that identifies a vendor
  // reliably). Three states, all honest: the number, 不支持 (no public balance
  // API), or 获取失败 WITH the reason. Asked on entering this page, after every
  // finished turn and when the provider filter changes.
  load_balances(false);
  {
    H bal = el("div", "usage-balances");
    H bh = el("div", "chart-head");
    bh.add(el("div", "chart-title").text(tr("余额 / 额度")));
    bh.add(el("span", "grow"));
    if (st_.balances_loading) {
      bh.add(el("span", "bal-loading dim").text(tr("查询中…")));
    } else {
      bh.add(comp::button(tr("刷新"), [this](const std::string&) {
        load_balances(true);
      }, "ghost"));
    }
    bal.add(bh);
    auto money = [](const std::string& cur, const std::string& v) {
      if (v.empty()) return std::string("—");
      if (cur == "CNY") return "¥" + v;
      if (cur == "USD") return "$" + v;
      return cur.empty() ? v : (cur + " " + v);
    };
    if (st_.balances.empty()) {
      bal.add(el("div", "hint").text(
          st_.balances_loading ? tr("正在查询各供应商的余额…")
                               : tr("还没有供应商。在设置-供应商里添加一家之后这里会显示余额。")));
    }
    for (size_t i = 0; i < st_.balances.size(); ++i) {
      const AppState::BalanceRow& b = st_.balances[i];
      H row = el("div", "bal-row");
      row.style("animation-delay", itos(static_cast<int>(i) * 30) + "ms");
      H nm = el("div", "bal-name");
      nm.add(el("span", "bal-pname").text(b.name.empty() ? b.pid : b.name));
      if (!b.enabled) nm.add(el("span", "bal-off dim").text(tr("已停用")));
      row.add(nm);
      H val = el("div", "bal-val");
      std::string cls = "bal-amount";
      std::string text;
      if (b.status == "ok") {
        text = money(b.currency, b.balance);
        if (!b.used.empty() || !b.limit.empty()) {
          text += "  ";
          if (!b.used.empty()) text += tr("已用 ") + money(b.currency, b.used);
          if (!b.limit.empty()) {
            text += tr(" / 额度 ") + money(b.currency, b.limit);
          }
        }
      } else if (b.status == "unsupported") {
        cls += " dim";
        text = tr("不支持");
        if (!b.note.empty()) text += " · " + tr(b.note.c_str());
      } else {
        cls += " bad";
        // The backend already wrote "获取失败：HTTP 401"; show it verbatim - a
        // silent dash would hide that the key or the endpoint is wrong.
        text = b.note.empty() ? tr("获取失败") : tr(b.note.c_str());
      }
      val.add(el("span", cls).text(text));
      row.add(val);
      if (!b.endpoint.empty()) {
        row.add(el("div", "bal-ep dim").text(b.endpoint));
      }
      bal.add(row);
    }
    panel.add(bal);
  }
  wrap.add(panel);
  return wrap.get();
}

// ===========================================================================
// Session page
// ===========================================================================
VNodePtr UiApp::build_session() {
  H wrap = el("div", "page session-page");

  // Layout:
  //   top row : [ plan float ] [ history + composer ] [splitter] [ side panel ]
  //   bottom  : terminal bar (collapsible; hidden by default)
  // The plan panel floats over the history instead of pushing it down, and the
  // side panel collapses from the handle on the divider.
  H top = el("div", "session-top");
  H mid = el("div", "session-mid");

  // ---- center column: history (centered column) + composer ----
  H center = el("div", "session-center");
  H hist = el("div", "history");
  hist.key("chat-history");  // scroll position is saved/restored by this key
  H hist_inner = el("div", "history-inner");
  if (st_.messages.empty()) {
    hist_inner.add(comp::empty_state(tr("开始新的对话。输入消息后 Enter 发送。"), "", nullptr));
  }
  // Messages are rendered through a cache keyed by (sid, index). A session can
  // hold hundreds of turns, and this loop runs on EVERY render - several times a
  // second while a reply streams. Re-parsing every markdown block and rebuilding
  // every node each time was the single largest cost in the app, and it also
  // made the diff walk thousands of identical nodes.
  //
  // A message whose revision and signature are unchanged hands back the SAME
  // VNode object, so the framework skips the subtree entirely (see patch_node).
  // Only the message that actually changed is rebuilt - in the common case the
  // streaming one. A solidified turn never changes again, so its cost drops to
  // one map lookup.
  const std::string msg_sid = st_.active_tab == "home" ? std::string() : st_.active_tab;
  std::set<std::string> live_keys;
  // The LAST user message can be edited and re-sent (a do-over of what you asked).
  // Only the last one: editing an older question would orphan every answer after
  // it, which is what 回滚 is for.
  int last_user_index = -1;
  for (size_t i = 0; i < st_.messages.size(); ++i) {
    if (st_.messages[i].role == "user") last_user_index = static_cast<int>(i);
  }
  for (size_t i = 0; i < st_.messages.size(); ++i) {
    comp::ChatMsg& m = st_.messages[i];
    // The plan link is session-scoped, not stored per turn; stamp it before the
    // signature so a plan appearing/disappearing invalidates the cached row.
    if (m.role == "assistant") m.plan_path = st_.plan_path;
    // Identity: the message's own uid when it has one (loaded turns), else a
    // position-derived fallback for live messages appended this session. Live
    // messages are always at the END, so their position is stable.
    int64_t uid = m.uid != 0 ? m.uid : (1000000000LL + static_cast<int64_t>(i));
    std::string key = comp::chat_message_key(msg_sid, uid);
    live_keys.insert(key);
    const bool can_edit = static_cast<int>(i) == last_user_index;
    // The flag is part of the signature: when a newer message arrives, the one
    // that WAS last must lose its 编辑 action, and a cached node would not.
    uint64_t sig = message_sig(m) ^ (can_edit ? 0x51ed2701ULL : 0ULL);
    std::map<std::string, MsgNode>::iterator hit = msg_nodes_.find(key);
    if (hit != msg_nodes_.end() && hit->second.rev == m.rev && hit->second.sig == sig) {
      hist_inner.add(hit->second.node);
      continue;
    }
    // Handlers address the message by UID, never by the loop index. A cached
    // node keeps the closure it was built with, and prepending an older page
    // shifts every index - so an index-captured handler would toggle (or copy,
    // or fork) whatever message now happens to sit at that position. That is
    // exactly why folding stopped working on older turns after scrolling up.
    H node = comp::chat_message(m, [this, uid](const std::string& v) {
      // Markdown code buttons pass the CODE text; the message action passes "".
      if (!v.empty()) {
        dom_.copy_text(v);
        toast(tr("已复制"));
        return;
      }
      int i = find_message_by_uid(uid);
      if (i >= 0) dom_.copy_text(st_.messages[i].text);
      toast(tr("已复制"));
    },
                               [this, uid](const std::string& v) {
      int i = find_message_by_uid(uid);
      if (i < 0) return;
      if (v == "legacy-think") {
        update([&](AppState& s) {
          if (i < static_cast<int>(s.messages.size())) {
            s.messages[i].thinking_open = !s.messages[i].thinking_open;
            s.messages[i].rev = next_msg_rev_++;
          }
        });
        return;
      }
      if (v.compare(0, 6, "think:") == 0) {
        int ti = std::atoi(v.substr(6).c_str());
        update([&](AppState& s) {
          if (i < static_cast<int>(s.messages.size()) && ti >= 0 &&
              ti < static_cast<int>(s.messages[i].thoughts.size())) {
            s.messages[i].thoughts[ti].open =
                !s.messages[i].thoughts[ti].open;
            s.messages[i].thoughts[ti].rev = next_msg_rev_++;
            s.messages[i].rev = next_msg_rev_++;
          }
        });
        return;
      }
      // The value carries "<blockIndex>\t<action>": a message can have many
      // foldable blocks, and clicking one must not toggle the first.
      size_t tab = v.find('\t');
      int block = 0;
      if (tab != std::string::npos) {
        block = std::atoi(v.substr(0, tab).c_str());
      }
      update([&](AppState& s) {
        if (i < static_cast<int>(s.messages.size()) && block >= 0 &&
            block < static_cast<int>(s.messages[i].tools.size())) {
          bool open = !s.messages[i].tools[block].expanded;
          s.messages[i].tools[block].expanded = open;
          // The memoised row is keyed on its OWN rev as well as `expanded`: a
          // collapsed row's cached node must never be reused after the expanded
          // body was removed from the DOM, or reopening has nothing to re-add
          // ("展开再折叠后点不开"). Bump rev on every toggle.
          s.messages[i].tools[block].rev = next_msg_rev_++;
          s.messages[i].rev = next_msg_rev_++;  // only this message is rebuilt
          // Opening a tool's JSON is almost always to read its END (a result, an
          // error). Scroll the body to the bottom on the next frame, once the
          // node exists: doing it now would scroll the previous layout.
          if (open) {
            std::string sel = "tb-body:" + std::to_string(uid) + ":" +
                              std::to_string(block);
            dom_.schedule(0, [this, sel]() {
              VNodePtr n = find_by_key(tree_, sel);
              if (n && n->dom.valid()) dom_.scroll_to_bottom(n->dom);
            });
          }        }
      });
    },
                               [this, uid](const std::string& v) {
      // "work" toggles the whole group (reasoning + tools) at once; a bare
      // "\t<action>" would mean the thinking block alone.
      int i = find_message_by_uid(uid);
      if (i < 0) return;
      if (v == "work") {
        update([&](AppState& s) {
          if (i < static_cast<int>(s.messages.size())) {
            comp::ChatMsg& m = s.messages[i];
            // Toggle what is on SCREEN, not the raw flag: while a turn runs the
            // fold is open even when `work_open` is false (streaming implies
            // open), so toggling the flag alone made the click look dead.
            bool shown = m.work_open || (m.streaming && !m.work_touched);
            m.work_open = !shown;
            m.work_touched = true;
            // New fold generation: rows cached for the old state must not be
            // reused (see ChatMsg::work_seq).
            m.work_seq = next_msg_rev_++;
            m.rev = next_msg_rev_++;
          }
        });
        return;
      }
      update([&](AppState& s) {
        if (i < static_cast<int>(s.messages.size())) {
          s.messages[i].thinking_open = !s.messages[i].thinking_open;
          s.messages[i].rev = next_msg_rev_++;
        }
      });
    },
                               [this, uid](const std::string& v) {
      int i = find_message_by_uid(uid);
      if (i >= 0) turn_action(static_cast<size_t>(i), v);
    },
                               [this, uid](const std::string& v) {
      // "<x>\t<y>" from the DOM adapter. The menu content depends on WHAT was
      // clicked, so the message body and its turn id are captured here - the
      // menu itself only knows the state fields.
      int i = find_message_by_uid(uid);
      if (i < 0) return;
      int x = 0, y = 0;
      size_t tab = v.find('\t');
      if (tab != std::string::npos) {
        x = std::atoi(v.substr(0, tab).c_str());
        y = std::atoi(v.substr(tab + 1).c_str());
      }
      comp::ChatMsg m = st_.messages[static_cast<size_t>(i)];
      update([&](AppState& s) {
        s.ctx_open = true;
        s.ctx_x = x;
        s.ctx_y = y;
        s.ctx_kind = "message";
        s.ctx_id = m.turn_id;
        s.ctx_label = m.text;
      });
    },
                               [this](const std::string& href) { open_href(href); },
                               // A subagent tool row's "打开记录": open the
                               // transcript as its own tab.
                               [this](const std::string& subagent_id) {
      open_subagent_tab(subagent_id, tr("子代理 ") + subagent_id);
    },
                               // 编辑并重发 applies to the last user message only.
                               can_edit && m.role == "user");
    node.key(key);
    MsgNode mn;
    mn.node = node.get();
    mn.rev = m.rev;
    mn.sig = sig;
    mn.uid = uid;
    msg_nodes_[key] = mn;
    hist_inner.add(node);
  }
  // Drop the cached nodes this session no longer uses (a rolled-back or
  // reloaded history). Other sessions keep theirs, so switching back to a tab
  // is also free - but the map is capped so a long-lived window cannot grow it
  // without bound.
  {
    const std::string prefix = "msg:" + msg_sid + ":";
    for (std::map<std::string, MsgNode>::iterator it = msg_nodes_.begin();
         it != msg_nodes_.end();) {
      if (it->first.compare(0, prefix.size(), prefix) == 0 &&
          live_keys.find(it->first) == live_keys.end()) {
        it = msg_nodes_.erase(it);
      } else {
        ++it;
      }
    }
    // A cached message keeps its whole VNode tree (markdown blocks + every tool
    // input/detail string). 4000 was effectively "the whole session": a long
    // coding session sat at hundreds of MB. The visible page is ~30 messages;
    // 160 covers several pages of scroll-back. Older messages are still in the
    // DOM; dropping their cache only means the next rebuild re-parses them.
    const size_t kMaxCachedMessages = 160;
    while (msg_nodes_.size() > kMaxCachedMessages) {
      std::map<std::string, MsgNode>::iterator oldest = msg_nodes_.begin();
      for (std::map<std::string, MsgNode>::iterator it = msg_nodes_.begin();
           it != msg_nodes_.end(); ++it) {
        if (it->second.uid < oldest->second.uid) oldest = it;
      }
      msg_nodes_.erase(oldest);
    }
  }
  hist.add(hist_inner);
  center.add(hist);

  // There is NO plan float any more. The plan is not a progress widget you stare
  // at: it is a DOCUMENT (.flashsight/plans/<sid>.md) that the model writes and
  // keeps in step, and the per-round work is the task list (todo_float below).
  // Showing a second step tree beside the checklist duplicated the same progress
  // and was never actionable - the user's verdict was "删掉这个窗口".

  // The model's own checklist (todo_add / todo_check), floating like the plan
  // but on the RIGHT so the two never cover each other. It exists because the
  // backend could already add items while the UI dropped every update into a
  // toast - "todo 可以设置但悬浮窗口不显示".
  if (st_.todo_open) {
    H todo = el("div", "todo-float");
    todo.key("todo-float");
    todo.anim(anim::kPop);
    H thead = el("div", "plan-head");
    thead.add(el("span", "plan-title").text(tr("任务清单")));
    thead.add(el("span", "grow"));
    int tdone = 0;
    for (size_t i = 0; i < st_.todos.size(); ++i) {
      if (st_.todos[i].done) ++tdone;
    }
    thead.add(el("span", "todo-progress dim").text(
        itos(tdone) + "/" + itos(static_cast<int>(st_.todos.size()))));
    thead.add(comp::icon_button("\u2715", tr("收起"), [this](const std::string&) {
      update([&](AppState& s) { s.todo_open = false; });
    }));
    todo.add(thead);
    if (st_.todos.empty()) {
      todo.add(el("div", "plan-empty dim").text(tr("暂无任务（模型会在这里记录本轮步骤）")));
    }
    for (size_t i = 0; i < st_.todos.size(); ++i) {
      const AppState::TodoItem& it = st_.todos[i];
      H row = el("div", it.done ? "plan-step st-done" : "plan-step");
      row.add(el("span", "plan-status").text(it.done ? "\u2713" : "\u25cb"));
      row.add(el("span", "plan-text").text(it.task));
      todo.add(row);
    }
    center.add(todo);
  }
  // ---- guidance queue (above the composer) --------------------------------
  // Items are host-owned and editable. "发送" moves an item to the immediate
  // queue, so the next model call carries it directly; the normal send button
  // appends here while a turn is running.
  if (!st_.steering_items.empty()) {
    H q = el("div", "steer-queue");
    // Keyed: it is inserted/removed ABOVE the composer. An unkeyed sibling
    // shifted the composer's children by position, recreating the textarea and
    // dropping focus whenever an auto-guidance row appeared.
    q.key("steer-queue");
    q.add(el("div", "steer-q-head").text(tr("引导队列 · 下一次调用带上")));
    for (size_t i = 0; i < st_.steering_items.size(); ++i) {
      const Json& it = st_.steering_items[i];
      if (!it.is_object()) continue;
      int id = static_cast<int>(jsonutil::get_int(it, "id", 0));
      std::string text = jsonutil::get<std::string>(it, "text", "");
      std::string kind = jsonutil::get<std::string>(it, "kind", "round-end");
      H row = el("div", "steer-q-row");
      if (st_.steering_edit_id == id) {
        H inp = comp::text_input(st_.steering_edit_text, tr("编辑引导…"),
                                 [this](const std::string& v) {
                                   st_.steering_edit_text = v;
                                 });
        inp.key("steer-edit:" + itos(id));
        row.add(inp);
        H save = el("button", "mini-btn");
        save.attr("type", "button");
        save.text(tr("保存"));
        save.on(EventKind::kClick, [this, id](const std::string&) {
          std::string sid = active_sid();
          std::string body = st_.steering_edit_text;
          call_async("steering.edit", Json{{"sid", sid}, {"id", id}, {"text", body}},
                     [this, sid](const BackendResult& r) {
            if (!r.ok) toast(tr("保存引导失败：") + r.message);
            st_.steering_edit_id = 0;
            refresh_steering(sid);
          });
        });
        row.add(save);
        H cancel = el("button", "mini-btn");
        cancel.attr("type", "button");
        cancel.text(tr("取消"));
        cancel.on(EventKind::kClick, [this](const std::string&) {
          st_.steering_edit_id = 0;
          render();
        });
        row.add(cancel);
      } else {
        row.add(el("span", kind == "immediate" ? "steer-q-kind now" : "steer-q-kind")
                    .text(kind == "immediate" ? tr("立即") : tr("队列")));
        row.add(el("span", "steer-q-text").text(text));
        H send = el("button", "mini-btn");
        send.attr("type", "button");
        send.text(tr("立即"));
        send.attr("title", tr("打断当前调用，只发送这一条引导（其余队列保留）"));
        send.on(EventKind::kClick, [this, id](const std::string&) {
          std::string sid = active_sid();
          if (sid.empty()) return;
          // A placeholder row (id <= 0) has no backend identity yet. Sending its
          // -1 to steering.take is what produced "steering item not found":
          // the queue never had that id. Re-read the list instead, which
          // replaces the placeholder with the real item.
          if (id <= 0) {
            refresh_steering(sid);
            return;
          }
          call_async("steering.take", Json{{"sid", sid}, {"id", id}},
                     [this, sid](const BackendResult& r) {
            if (!r.ok) {
              toast(tr("发送引导失败：") + r.message);
              return;
            }
            pending_now_sid_ = sid;
            pending_now_text_ = jsonutil::get<std::string>(r.data, "text", "");
            // Stop the current call; the flush happens on the parked/done event.
            call_async("session.interrupt", Json{{"sid", sid}},
                       [this, sid](const BackendResult& ir) {
              if (!ir.ok) {
                pending_now_sid_.clear();
                pending_now_text_.clear();
                toast(tr("打断失败：") + ir.message);
                refresh_steering(sid);
              }
            });
            refresh_steering(sid);
          }, true);
        });
        H edit = el("button", "mini-btn");
        edit.attr("type", "button");
        edit.text(tr("编辑"));
        edit.on(EventKind::kClick, [this, id, text](const std::string&) {
          // Editing a placeholder would call steering.edit with id -1 ("item not
          // found"). Re-read first; the real row replaces it.
          if (id <= 0) {
            refresh_steering(active_sid());
            return;
          }
          st_.steering_edit_id = id;
          st_.steering_edit_text = text;
          render();
        });
        H del = el("button", "mini-btn");
        del.attr("type", "button");
        del.text(tr("删除"));
        del.on(EventKind::kClick, [this, id](const std::string&) {
          std::string sid = active_sid();
          if (id <= 0) {
            refresh_steering(sid);
            return;
          }
          call_async("steering.erase", Json{{"sid", sid}, {"id", id}},
                     [this, sid](const BackendResult&) { refresh_steering(sid); }, true);
        });
        row.add(send);
        row.add(edit);
        row.add(del);
      }
      q.add(row);
    }
    center.add(q);
  }
  // ---- composer (embedded in the center column, under the history) ----
  H comp_box = el("div", "composer");
  // Stable identity. The queue above it comes and goes; without a key the
  // position-based diff recreated this subtree (textarea included) when the
  // queue appeared, which is the focus loss on terminal auto-guidance.
  comp_box.key("composer");
  // Right-click anywhere in the composer (including the textarea) opens the
  // app's own edit menu. The browser's menu is suppressed globally, so without
  // this a right-click in the input did nothing at all.
  comp_box.on(EventKind::kContextMenu, [this](const std::string& v) {
    size_t t = v.find('\t');
    int x = std::atoi(v.substr(0, t).c_str());
    int y = t == std::string::npos ? 0 : std::atoi(v.substr(t + 1).c_str());
    update([&](AppState& s) {
      s.ctx_open = true;
      s.ctx_x = x;
      s.ctx_y = y;
      s.ctx_kind = "composer";
      s.ctx_id.clear();
      s.ctx_label.clear();
    });
  });
  // 编辑并重发 armed: the next send rewrites the transcript, so say it and offer
  // a way out. Without the bar the message would just vanish on send.
  if (!st_.edit_turn_id.empty()) {
    H bar = el("div", "interrupt-bar edit-bar");
    bar.add(el("i", "fa fa-pen"));
    bar.add(el("span", "ib-text").text(tr("正在编辑上一条消息")));
    bar.add(el("span", "ib-reason dim").text(tr("发送后将替换它和之后的回答")));
    bar.add(el("span", "grow"));
    bar.add(comp::button(tr("取消编辑"), [this](const std::string&) {
      update([&](AppState& s) { s.edit_turn_id.clear(); });
    }, "ghost"));
    comp_box.add(bar);
  }
  // Scheduled wake-ups: the same bar slot as the interrupt notice, because both
  // answer the same question - "is this task parked, and what will happen next?"
  // A timer the user set is a promise the UI has to show; a countdown that only
  // exists in the backend is indistinguishable from nothing being scheduled.
  if (!st_.pending_wakes.empty()) {
    for (size_t i = 0; i < st_.pending_wakes.size(); ++i) {
      const PendingWake& w = st_.pending_wakes[i];
      H bar = el("div", "interrupt-bar wake-bar");
      bar.add(el("i", "fa fa-clock"));
      std::string label = w.source == "timer" ? tr("定时唤醒") : tr("待唤醒");
      bar.add(el("span", "ib-text").text(label));
      std::string when;
      if (w.in_ms > 0) {
        long long secs = (w.in_ms + 999) / 1000;
        when = secs >= 60 ? (std::to_string(secs / 60) + tr(" 分钟后"))
                          : (std::to_string(secs) + tr(" 秒后"));
      }
      if (!when.empty()) bar.add(el("span", "ib-reason dim").text(when));
      if (!w.note.empty()) {
        bar.add(el("span", "ib-reason dim").text("· " + w.note));
      }
      bar.add(el("span", "grow"));
      size_t idx = i;
      bar.add(comp::button(tr("取消"), [this, idx](const std::string&) {
        std::string sid = active_sid();
        if (sid.empty()) return;
        call_async("session.cancelWake", Json{{"sid", sid}},
                   [this, idx](const BackendResult& r) {
          if (!r.ok) {
            toast(tr("取消失败：") + r.message);
            return;
          }
          update([&](AppState& s) {
            if (idx < s.pending_wakes.size()) {
              s.pending_wakes.erase(s.pending_wakes.begin() + idx);
            }
          });
        });
      }, "ghost"));
      comp_box.add(bar);
    }
  }
  // NO "打开记录" bar above the composer.
  //
  // It was a full-width strip saying "当前步骤在主界面内联执行" plus a button, and
  // it appeared for the whole duration of every step - noise above the input for
  // a link that already exists. The tool row that spawned the step carries the
  // id, so 打开记录 lives THERE, on the call it belongs to.
  //
  // The send target is unchanged: the composer still talks to the MAIN session
  // (its message becomes steering for the next main round).
  // Interrupted task: informational only. Continuing is the normal composer
  // send (the host resumes a parked loop); a separate 继续 button was redundant
  // and competed with the send the user actually wants.
  if (st_.stop_pending) {
    H bar = el("div", "interrupt-bar");
    bar.add(el("i", "fa fa-circle-notch fa-spin"));
    bar.add(el("span", "ib-text").text(tr("正在停止…")));
    comp_box.add(bar);
  } else if (st_.interrupted) {
    H bar = el("div", "interrupt-bar");
    bar.add(el("i", "fa fa-circle-exclamation"));
    bar.add(el("span", "ib-text").text(tr("会话已中断")));
    if (!st_.interrupt_reason.empty()) {
      H reason = el("span", "ib-reason dim");
      reason.attr("title", st_.interrupt_reason);
      reason.text(st_.interrupt_reason);
      bar.add(reason);
    }
    bar.add(el("span", "grow"));
    H acts = el("span", "ib-acts");
    std::string sid = active_sid();
    std::string reason_text = st_.interrupt_reason;
    acts.add(comp::icon_text_button("play", tr("继续"), [this, sid, reason_text](const std::string&) {
      if (sid.empty()) return;
      update([&](AppState& s) {
        s.interrupted = false;
        s.interrupt_reason.clear();
        s.turn_running = true;
        s.stop_pending = false;
        // Start the stopwatch with the click, not with the first finished tool.
        comp::ChatMsg& msg = ensure_turn_message(s.messages, &next_live_uid_, &next_msg_rev_, now_ms());
        msg.streaming = true;
        msg.now_ms = now_ms();
        if (msg.started_at <= 0) msg.started_at = now_ms();
        msg.rev = next_msg_rev_++;
      });
      call_async("session.continue",
                 Json{{"sid", sid}, {"guidance", ""}, {"suppressQueue", false}},
                 [this, reason_text](const BackendResult& r) {
        if (!r.ok) {
          // The optimistic clear was wrong: put the bar back so the user can
          // retry (or copy the error) instead of staring at a spinner.
          update([&](AppState& s) {
            s.turn_running = false;
            s.interrupted = true;
            if (s.interrupt_reason.empty()) s.interrupt_reason = reason_text;
          });
          toast(tr("继续失败：") + r.message);
        }
      });
    }, "ghost"));
    acts.add(comp::icon_text_button("xmark", tr("忽略"), [this](const std::string&) {
      update([&](AppState& s) {
        s.interrupted = false;
        s.interrupt_reason.clear();
      });
    }, "ghost"));
    acts.add(comp::icon_text_button("copy", tr("复制"), [this, reason_text](const std::string&) {
      if (reason_text.empty()) return;
      dom_.copy_text(reason_text);
      toast(tr("已复制中断信息"));
    }, "ghost"));
    bar.add(acts);
    comp_box.add(bar);
  }
  // ---- attachments: ABOVE the input, never inside it ----
  // An attachment is not text: mixing @paths into the textarea meant you could
  // not tell what was typed from what was attached, and the "/" menu had to
  // compete with a line of @-references.
  if (!st_.attachments.empty()) {
    H att = el("div", "composer-attach");
    for (size_t i = 0; i < st_.attachments.size(); ++i) {
      H chip = el("span", "att-chip");
      chip.add(comp::file_icon(st_.attachments[i], false));
      chip.add(el("span", "att-name").text(folder_basename(st_.attachments[i])));
      size_t idx = i;
      chip.add(comp::icon_button("\u2715", tr("移除附件"), [this, idx](const std::string&) {
        update([&](AppState& s) {
          if (idx < s.attachments.size()) s.attachments.erase(s.attachments.begin() + idx);
        });
      }));
      att.add(chip);
    }
    comp_box.add(att);
  }

  // ---- ask: the model is WAITING for an answer ----
  //
  // This takes over the composer area instead of floating over the transcript.
  // Two reasons: (1) a dialog covered the conversation the question is about,
  // (2) the answer is composed here (pick an option, or type one), so it belongs
  // where input normally happens. The user must click 发送 explicitly - an
  // option click only SELECTS it, so a misclick cannot answer the model.
  if (st_.ask_modal && !st_.asks.empty()) {
    if (st_.ask_index < 0) st_.ask_index = 0;
    if (st_.ask_index >= static_cast<int>(st_.asks.size())) {
      st_.ask_index = static_cast<int>(st_.asks.size()) - 1;
    }
    const AppState::AskItem& cur = st_.asks[static_cast<size_t>(st_.ask_index)];
    H panel = el("div", "ask-panel");
    H head = el("div", "ask-head");
    head.add(el("i", "fa fa-circle-question"));
    head.add(el("span", "ask-title").text(tr("模型提问")));
    if (st_.asks.size() > 1) {
      // "1/3" so a multi-question prompt is obviously a sequence, not one long
      // question with a strange title.
      head.add(el("span", "ask-counter").text(
          itos(st_.ask_index + 1) + " / " + itos(static_cast<int>(st_.asks.size()))));
    }
    head.add(el("span", "grow"));
    head.add(comp::icon_button("\u2715", tr("忽略这个问题"), [this](const std::string&) {
      // Dismissing must still ANSWER it: leaving the turn parked forever is
      // worse than an explicit "no answer".
      std::string sid = active_sid();
      int ask_id = st_.asks.empty() ? 0 : st_.asks[0].ask_id;
      update([&](AppState& s) {
        s.ask_modal = false;
        s.asks.clear();
        s.ask_index = 0;
      });
      if (sid.empty() || ask_id <= 0) return;
      call_async("tool.askAnswer",
                 Json{{"sid", sid}, {"askId", ask_id}, {"selection", "(dismissed)"}});
    }));
    panel.add(head);
    panel.add(el("div", "ask-question").text(cur.question));

    // Options are ROWS with a radio mark, not a paragraph of text: the whole
    // complaint was "分辨不出哪些是选项".
    //
    // The custom answer is a PEER OPTION, not a separate field below the list:
    // "pick one of these, or write your own" is one choice, and putting the text
    // box outside the list made it read as a comment box for the question.
    H opts = el("div", "ask-options");
    auto is_custom = [&cur](const std::string& v) {
      if (v.empty()) return false;
      for (auto& o : cur.options) {
        if (o == v) return false;
      }
      return true;
    };
    bool custom_picked = is_custom(cur.answer);
    for (size_t k = 0; k < cur.options.size(); ++k) {
      bool selected = !custom_picked && cur.answer == cur.options[k];
      bool rec = static_cast<int>(k) == cur.recommended;
      H row = el("div", selected ? "ask-option selected" : "ask-option");
      row.add(el("span", "ask-radio").text(selected ? "\u25cf" : "\u25cb"));
      row.add(el("span", "ask-option-text").text(cur.options[k]));
      if (rec) row.add(el("span", "ask-option-tag").text(tr("推荐")));
      size_t idx = k;
      row.on(EventKind::kClick, [this, idx](const std::string&) {
        update([&](AppState& s) {
          if (s.ask_index < static_cast<int>(s.asks.size())) {
            AppState::AskItem& it = s.asks[static_cast<size_t>(s.ask_index)];
            if (idx < it.options.size()) {
              it.answer = it.options[idx];
              it.custom_draft.clear();
            }
          }
        });
      });
      opts.add(row);
    }
    if (cur.options.empty() && !cur.allow_custom) {
      opts.add(el("div", "ask-option-empty").text(tr("（没有可选答案）")));
    }
    if (cur.allow_custom) {
      // The "write your own" row: same shape as the others, and picking it
      // reveals the text field right under it (inside the list).
      H row = el("div", custom_picked ? "ask-option selected custom" : "ask-option custom");
      row.add(el("span", "ask-radio").text(custom_picked ? "\u25cf" : "\u25cb"));
      row.add(el("span", "ask-option-text").text(tr("自定义回答")));
      row.on(EventKind::kClick, [this](const std::string&) {
        update([&](AppState& s) {
          if (s.ask_index >= static_cast<int>(s.asks.size())) return;
          AppState::AskItem& it = s.asks[static_cast<size_t>(s.ask_index)];
          // Selecting the row is what "custom" means; with no text yet the
          // answer stays empty, so 发送 stays disabled until something is typed.
          it.answer = it.custom_draft;
        });
      });
      opts.add(row);
      if (custom_picked || (!cur.custom_draft.empty())) {
        H wrap = el("div", "ask-custom-wrap");
        wrap.add(comp::text_input(
            cur.custom_draft, tr("输入你的回答…"),
            [this](const std::string& v) {
          update([&](AppState& s) {
            if (s.ask_index < static_cast<int>(s.asks.size())) {
              AppState::AskItem& it = s.asks[static_cast<size_t>(s.ask_index)];
              it.custom_draft = v;
              it.answer = v;  // typing IS the answer; an empty box un-answers it
            }
          });
        }));
        opts.add(wrap);
      }
    }
    panel.add(opts);

    H acts = el("div", "ask-actions");
    acts.add(el("span", "grow"));
    if (st_.asks.size() > 1 && st_.ask_index + 1 < static_cast<int>(st_.asks.size())) {
      acts.add(comp::button(tr("下一个"), [this](const std::string&) {
        update([&](AppState& s) { s.ask_index++; });
      }, "ghost"));
    }
    bool ready = !cur.answer.empty();
    H send = comp::button(tr("发送回答"), [this](const std::string&) {
      std::string sid = active_sid();
      if (sid.empty()) return;
      // Send EVERY answered question; unanswered ones stay parked in the panel.
      // The backend resumes only when the whole group has answers.
      std::vector<std::pair<int, std::string>> to_send;
      int next_unanswered = -1;
      for (size_t k = 0; k < st_.asks.size(); ++k) {
        if (st_.asks[k].answer.empty()) {
          if (next_unanswered < 0) next_unanswered = static_cast<int>(k);
          continue;
        }
        to_send.push_back(std::make_pair(st_.asks[k].ask_id, st_.asks[k].answer));
      }
      for (size_t k = 0; k < to_send.size(); ++k) {
        call_async("tool.askAnswer",
                   Json{{"sid", sid}, {"askId", to_send[k].first},
                        {"selection", to_send[k].second}});
      }
      update([&](AppState& s) {
        if (next_unanswered >= 0) {
          s.ask_index = next_unanswered;  // move to the next open question
        } else {
          s.ask_modal = false;
          s.asks.clear();
          s.ask_index = 0;
        }
      });
    }, "primary");
    if (!ready) send.cls("disabled");
    acts.add(send);
    panel.add(acts);
    comp_box.add(panel);
  } else {
  // The placeholder has to match the CURRENT Enter setting: it used to say
  // "Enter sends" even with Ctrl+Enter selected, which is exactly the kind of
  // hard-coded text that makes a working setting look broken.
  //
  // The Enter behaviour also honours the 快捷键 page: if the user rebinds
  // "发送消息" to something containing Ctrl, plain Enter becomes a newline. That
  // page used to be four fields nothing read, which is why the user called the
  // Enter shortcuts 摆设.
  std::string enter_mode = st_.enter_send;
  {
    // A binding that includes a modifier means "plain Enter must NOT send".
    // Left at the default ("Enter") the session setting decides - rebinding
    // "发送消息" back to plain Enter must not silently override a session that
    // was explicitly configured for Ctrl+Enter.
    std::string send_key = normalize_shortcut(
        sv_str(st_.settings_values, "shortcuts.发送消息", "Enter"));
    if (send_key.find("ctrl+") != std::string::npos ||
        send_key.find("meta+") != std::string::npos) {
      enter_mode = "ctrlEnter";
    }
  }
  const char* hint_key = enter_mode == "ctrlEnter"
                             ? "输入消息…（Ctrl+Enter 发送，Enter 换行）"
                             : "输入消息…（Enter 发送，Shift+Enter 换行）";
  H ta = comp::textarea(st_.session_input, tr(hint_key),
                        [this](const std::string& v) {
    const std::string old = st_.session_input;
    const bool was_empty = old.empty();
    st_.session_input = v;  // no re-render while typing (avoid caret jumps)
    // The DOM does not hand us the caret with the input event. Derive it from
    // the edit itself: common prefix + common suffix gives the end of the
    // inserted/replaced text. This is what lets completion run at the caret
    // instead of at the end of the whole draft.
    size_t p = 0;
    while (p < old.size() && p < v.size() && old[p] == v[p]) ++p;
    size_t s = 0;
    while (s < old.size() - p && s < v.size() - p &&
           old[old.size() - 1 - s] == v[v.size() - 1 - s]) {
      ++s;
    }
    const size_t caret = v.size() - s;
    // The only state the toolbar depends on is "is there input?" - repaint on
    // that boundary so 中止 ↔ 引导 swaps, without a render per keystroke.
    if (was_empty != v.empty()) render();
    // Inline completion trigger. NO re-render here (that would move the caret),
    // so the menu is (re)built only when the TRIGGER STATE actually changes.
    update_complete_from_input(v, caret);
  },
                        [this](const std::string&) { send_message(); });
  ta.key("session-input");  // send_message() clears it directly after sending
  // 输入过长折叠：最多 10 行，其余滚动。超过 10 行的判定放在这里（而不是 CSS
  // 的 field-sizing），因为折叠态需要用户看得见的提示，而只有 app 知道行数。
  {
    size_t lines = 1;
    for (size_t i = 0; i < st_.session_input.size(); ++i) {
      if (st_.session_input[i] == '\n') ++lines;
    }
    if (lines > 10) ta.cls("long-input");
  }
  // The adapter reads this to decide whether plain Enter sends (see the
  // keyenter handler): the setting has to reach the DOM or it does nothing.
  ta.attr("data-enter-send", enter_mode);
  // While a completion menu is open, the adapter must preventDefault on Tab and
  // the arrow keys. Otherwise the browser moves focus / scrolls BEFORE the key
  // reaches the app, and the highlighted suggestion can never be accepted.
  if (st_.complete_kind != AppState::CompleteKind::kNone) {
    ta.attr("data-keys-capture", "1");
  }
  // Arrow keys / Tab drive the completion menu. These are node-scoped (the
  // textarea has focus), not document-wide: ↑/↓ must move the selection only
  // while a menu is open, and Tab must insert rather than move focus.
  ta.on(EventKind::kKeyDown, [this](const std::string& key) {
    if (st_.complete_kind == AppState::CompleteKind::kNone) return;
    if (key == "ArrowDown" || key == "ArrowUp") {
      int n = static_cast<int>(complete_row_count());
      if (n <= 0) return;
      int idx = st_.complete_index + (key == "ArrowDown" ? 1 : -1);
      if (idx < 0) idx = n - 1;
      if (idx >= n) idx = 0;
      update([&](AppState& s) { s.complete_index = idx; });
      return;
    }
    if (key == "Escape") {
      update([&](AppState& s) { s.complete_kind = AppState::CompleteKind::kNone; });
      return;
    }
    if (key == "Tab") {
      accept_complete();
    }
  });
  comp_box.add(ta);
  // The completion menu floats ABOVE the textarea (same slot the "/" menu uses),
  // so it never pushes the input around while the user types.
  if (st_.complete_kind != AppState::CompleteKind::kNone) {
    comp_box.add(build_complete_menu());
  }

  H tools = el("div", "composer-tools");
  // LEFT: what this message does (attach / command / plan / auto / permission).
  H left_tools = el("div", "ct-left");
  // 文件 = upload an attachment. The click is handled by the DOM adapter
  // (bind_file_picker, wired in render()) because only the browser can open a
  // file chooser; there is no app-side click handler here on purpose.
  H upload = comp::icon_text_button("paperclip", tr("文件"), nullptr, "ghost");
  upload.key("upload-btn");
  left_tools.add(upload);
  left_tools.add(comp::icon_text_button("wand-magic-sparkles", tr("命令"),
                                        [this](const std::string&) {
    // The command list comes from the BACKEND (command.list): built-in actions
    // plus the user-callable skills. Nothing here is hard-coded, so adding a
    // command is a backend change only.
    call_async("command.list", Json{{"sid", active_sid()}},
               [this](const BackendResult& r) {
      if (!r.ok) return;
      std::vector<AppState::CommandRow> rows;
      const Json& arr = r.data.contains("commands") ? r.data["commands"] : r.data;
      if (arr.is_array()) {
        for (size_t i = 0; i < arr.size(); ++i) {
          AppState::CommandRow row;
          row.name = jsonutil::get<std::string>(arr[i], "name", "");
          row.title = jsonutil::get<std::string>(arr[i], "title", row.name);
          row.description = jsonutil::get<std::string>(arr[i], "description", "");
          row.action = jsonutil::get<std::string>(arr[i], "action", "");
          row.group = jsonutil::get<std::string>(arr[i], "group", "");
          if (!row.name.empty()) rows.push_back(row);
        }
      }
      update([&](AppState& s) {
        s.command_menu = rows;
        s.skill_menu_open = true;
      });
    });
  }, "ghost"));
  // The plan has NO composer control: it is a document, not a panel.
  // The task list button is ALWAYS here: it is the only progress view, and a
  // control that appears only after the model remembers to add an item is a
  // control the user cannot find ("把 todo 的按钮搞哪去了"). The panel itself
  // says 暂无任务 when the list is empty.
  left_tools.add(comp::icon_text_button("list-check", tr("清单"),
                                        [this](const std::string&) {
    bool open = !st_.todo_open;
    update([&](AppState& s) { s.todo_open = open; });
    // Opening the panel is an explicit "show me the current list" moment: force
    // a read instead of trusting the last broadcast.
    if (open && !active_sid().empty()) refresh_session_todos(active_sid());
  }, "ghost"));
  // ONE mode control replaces the old 自动 toggle + 文件权限 select. The old
  // pair had a dead corner: auto only ever worked with "full", and full vs
  // permissive gated the same things in practice, so there were really three
  // combinations, not six. Rich rows (icon + name + description) instead of a
  // native <select>: the user explicitly rejected the dropdown look.
  {
    const std::string mode = current_mode();
    const std::string icon =
        mode == "auto" ? "robot" : (mode == "manual" ? "hand" : "shield-halved");
    const std::string label =
        mode == "auto" ? tr("自动") : (mode == "manual" ? tr("手动") : tr("半自动"));
    H wrap = el("div", "mode-wrap");
    H btn = comp::icon_text_button(icon, label, [this](const std::string&) {
      update([&](AppState& s) { s.mode_menu_open = !s.mode_menu_open; });
    }, mode == "auto" ? "ghost on" : "ghost");
    btn.attr("title", tr("模式：手动=逐次批准；半自动=放手，轮次手动触发；自动=放手并自动连续执行"));
    wrap.add(btn);
    if (st_.mode_menu_open) {
      H pop = el("div", "mode-menu");
      pop.key("mode-menu");
      struct ModeOpt {
        const char* value;
        const char* icon;
        const char* title;
        const char* desc;
      };
      const ModeOpt opts[] = {
          {"manual", "hand", "手动", "每次写文件、执行命令都先询问"},
          {"semi", "shield-halved", "半自动", "放手执行；每轮结束后等你手动继续"},
          {"auto", "robot", "自动", "完全放手；自动连续执行直到任务完成"},
      };
      for (size_t i = 0; i < sizeof(opts) / sizeof(opts[0]); ++i) {
        std::string v = opts[i].value;
        H row = el("div", v == mode ? "mode-menu-item sel" : "mode-menu-item");
        row.on(EventKind::kClick, [this, v](const std::string&) { apply_mode(v); });
        row.add(el("i", std::string("fa fa-") + opts[i].icon));
        H txt = el("div", "mode-opt-text");
        txt.add(el("div", "mode-opt-title").text(tr(opts[i].title)));
        txt.add(el("div", "mode-opt-desc dim").text(tr(opts[i].desc)));
        row.add(txt);
        pop.add(row);
      }
      wrap.add(pop);
    }
    left_tools.add(wrap);
  }
  // 工作偏好：紧跟在模式按钮后面，只对自动/半自动显示。
  //
  // It is a SECOND popup rather than more rows in the mode menu because the two
  // answer different questions: the mode decides WHO approves, the preference
  // decides HOW the round is worked. Manual mode hides it entirely - a manual
  // round is one exchange the user drives, so "use subagents" and "report each
  // round" have nothing to act on.
  //
  // The button shows a FIXED icon and a FIXED label. It used to name the current
  // choice, which made the control look like a different button every time a
  // preference changed - and a preference set is several independent axes, so no
  // single icon or word can stand for its state.
  if (current_mode() != "manual") {
    H wrap = el("div", "mode-wrap");
    wrap.key("pref-wrap");
    H btn = comp::icon_text_button("sliders", tr("工作偏好"), [this](const std::string&) {
      update([&](AppState& s) { s.pref_menu_open = !s.pref_menu_open; });
    }, "ghost");
    btn.key("pref-btn");
    btn.attr("title", tr("工作偏好：子代理用法、汇报节奏与设计者"));
    wrap.add(btn);
    if (st_.pref_menu_open) {
      H dismiss = el("div", "skill-menu-backdrop");
      dismiss.on(EventKind::kClick, [this](const std::string&) {
        update([&](AppState& s) { s.pref_menu_open = false; });
      });
      wrap.add(dismiss);
      // 弹层基底直接复用 .mode-menu（同一边框/圆角/阴影/动画/padding），
      // 只叠加 pref-* 的布局。之前 .pref-menu 自己写了一套，于是它和旁边
      // 的模式菜单看起来像两个不同产品里的东西。
      H pop = el("div", "mode-menu pref-menu");
      pop.key("pref-menu");
      // 每轴一块：第一行是轴标题，第二行是横向排开的全部选项（RadioButton 形态）。
      // 旧版一行一个轴、右侧左右箭头切当前值，读起来像下拉框：看不出有几个选项，
      // 也看不出这些轴是彼此独立的。
      struct AxisRow {
        const char* axis;
        const char* label;
        const char* icon;
        const char* const* values;
        const char* const* titles;
        const char* const* icons;
        int count;
      };
      static const char* del_vals[] = {"none", "step", "parallel"};
      static const char* del_titles[] = {"不用子代理", "一步步做", "并行高效完成"};
      static const char* del_icons[] = {"ban", "shoe-prints", "bolt"};
      static const char* cad_vals[] = {"report", "long"};
      static const char* cad_titles[] = {"及时汇报", "长时间执行"};
      static const char* cad_icons[] = {"bullhorn", "hourglass-half"};
      static const char* des_vals[] = {"model", "user"};
      static const char* des_titles[] = {"模型设计", "用户指定"};
      static const char* des_icons[] = {"wand-magic-sparkles", "user-pen"};
      const AxisRow rows[] = {
          {"delegation", "子代理", "cube", del_vals, del_titles, del_icons, 3},
          {"cadence", "节奏", "bullhorn", cad_vals, cad_titles, cad_icons, 2},
          {"design", "设计者", "pen-ruler", des_vals, des_titles, des_icons, 2},
      };
      for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
        const AxisRow& ax = rows[i];
        const std::string cur =
            ax.axis[0] == 'd' && ax.axis[1] == 'e' && ax.axis[2] == 'l'
                ? st_.pref_delegation
                : (ax.axis[1] == 'a' ? st_.pref_cadence : st_.pref_design);
        H sec = el("div", "pref-axis");
        sec.key(std::string("pref-axis:") + ax.axis);
        // data-axis is the stable hook: the key is diff identity and does not
        // reach the DOM, so tests (and CSS) could not address an axis block.
        sec.attr("data-axis", ax.axis);
        H lab = el("div", "pref-axis-title");
        lab.add(el("i", std::string("fa fa-") + ax.icon));
        lab.add(el("span").text(tr(ax.label)));
        sec.add(lab);
        H opts = el("div", "pref-opts");
        std::string axis = ax.axis;
        for (int k = 0; k < ax.count; ++k) {
          std::string v = ax.values[k];
          bool sel = (cur.empty() ? (k == 0) : (cur == v));
          H opt = el("button", sel ? "pref-opt sel" : "pref-opt");
          opt.attr("type", "button");
          // Icon + label, no dot. The dot made the row read as a form control
          // sitting inside a menu; the selected state is already the filled
          // accent pill, which is louder than a 11px circle next to an icon.
          opt.add(el("i", std::string("fa fa-") + ax.icons[k]));
          opt.add(el("span", "pref-opt-text").text(tr(ax.titles[k])));
          opt.on(EventKind::kClick, [this, axis, v](const std::string&) {
            apply_work_pref(axis, v);
          });
          opts.add(opt);
        }
        sec.add(opts);
        pop.add(sec);
      }
      wrap.add(pop);
    }
    left_tools.add(wrap);
  }
  tools.add(left_tools);
  H grow = el("span", "grow");
  tools.add(grow);

  // RIGHT: what the message is sent with (model / thinking / suspend / send).
  H right_tools = el("div", "ct-right");
  // 模型不是一个下拉列表：真实安装里有多个供应商、每个几十个模型，还有能力
  // 和思考档位的差异，所以点开是一个真正的选择器（左供应商 / 右模型）。
  H model_btn = el("button", "model-pick-btn");
  model_btn.attr("type", "button");
  model_btn.attr("title", st_.model.empty() ? tr("还没有选择模型")
                                            : tr("选择模型"));
  model_btn.on(EventKind::kClick, [this](const std::string&) {
    open_model_picker("composer", "");
  });
  model_btn.add(comp::model_icon("", st_.model));
  // The label carries the PROVIDER too. "deepseek-chat" alone is ambiguous once
  // two providers offer a model with the same id (or the user has several
  // endpoints of one vendor) - and the provider is what actually routes the
  // request. Show it dimmed next to the model name.
  if (st_.model.empty()) {
    model_btn.add(el("span", "mpb-name").text(tr("选择模型")));
  } else {
    // The provider comes from model.allEnabled (the authoritative owner of this
    // model id). Fall back to scanning the picker's list so the label still shows
    // before the availability check has replied.
    std::string prov_label = st_.model_provider_label;
    if (prov_label.empty()) {
      for (size_t i = 0; i < st_.models.size(); ++i) {
        if (st_.models[i].id != st_.model) continue;
        std::string pid = st_.models[i].provider;
        for (size_t k = 0; k < st_.providers.size(); ++k) {
          if (st_.providers[k].id != pid) continue;
          prov_label = st_.providers[k].name.empty() ? st_.providers[k].id
                                                     : st_.providers[k].name;
          break;
        }
        if (prov_label.empty()) prov_label = pid;
        break;
      }
    }
    if (!prov_label.empty()) {
      // The provider is part of the MODEL'S IDENTITY here (the same id can exist
      // on two connections). It stays visible in compact mode - hiding it made a
      // provider switch look like a no-op because the button text was identical.
      model_btn.add(el("span", "mpb-prov").text(prov_label));
      model_btn.attr("title", st_.model + " · " + prov_label);
    }
    model_btn.add(el("span", "mpb-name").text(st_.model));
  }
  model_btn.add(el("span", "mpb-caret").text("\u25be"));
  if (!st_.model_available) {
    // The remembered model is gone. The box is already empty (refresh cleared
    // it); mark it so the reason is visible at a glance instead of the user
    // wondering why send is dead.
    model_btn.cls("warn");
    model_btn.attr("title", tr("上次使用的模型已不可用，请重新选择"));
  }
  // 上下文水位：贴在模型按钮底边的一小段线，而不是输入框下面横贯整行的一条
  // （那是"进度条"的语汇，放在这里既抢眼又和发送按钮没有关系）。它是按钮
  // 自身的装饰，宽度跟着按钮走，水位高了颜色才变，所以平时几乎看不见。
  {
    H mb = el("div", "model-btn-wrap");
    mb.key("model-btn-wrap");
    mb.add(model_btn);
    int pct = st_.context_pct < 0 ? 0 : (st_.context_pct > 100 ? 100 : st_.context_pct);
    H lvl = el("div", "model-level");
    H lvl_fill = el("div", "model-level-fill");
    lvl_fill.style("width", itos(pct) + "%");
    if (st_.context_pct >= 85) lvl_fill.cls("hot");
    else if (st_.context_pct >= 60) lvl_fill.cls("warm");
    lvl.add(lvl_fill);
    lvl.attr("title", st_.context_pct < 0
                          ? tr("上下文水位：还没有用量数据")
                          : (tr("上下文水位 ") + itos(st_.context_pct) + "%"));
    mb.add(lvl);
    // A 2px hairline is not readable as a number. Once the level is known, show
    // it as text too: "-1%" told the user nothing was computed, and 1% looked
    // identical to 0%.
    if (st_.context_pct >= 0) {
      H txt = el("span", "model-ctx-pct");
      txt.text(itos(st_.context_pct) + "%");
      if (st_.context_pct >= 85) txt.cls("hot");
      else if (st_.context_pct >= 60) txt.cls("warm");
      mb.add(txt);
    }
    // No "摘要" badge in the model row. The user reads it as a second status
    // label ("why is the session still at 54% when it says summary?"); the water
    // level and the toast already say what happened.
    right_tools.add(mb);
  }
  // 思考档位: ONE control. It used to be an icon button that did nothing plus a
  // native <select> showing the same value next to it, which read as two
  // controls - the first one dead ("思考档位，思考档位（重复！这个按钮按下没反应）).
  // Now the icon IS the control: it opens a list of the model's real levels, and
  // each row carries that level's own icon, so 关/低/中/高 are distinguishable
  // at a glance instead of all sharing one `brain`.
  //
  // The options are EXACTLY what the model's table configures, and the model's
  // own `thinking.default` is pre-selected. There is deliberately no synthetic
  // "默认" row: the levels shown are the real choices the API accepts. The
  // disable/enable ladder is only a FALLBACK for a model whose table carries no
  // levels at all.
  std::vector<std::string> levels = st_.model_thinking_levels;
  // FIRST PAINT: the model table reply is async, so on the very first render of
  // a session the ladder was still empty and the composer showed the generic
  // 关/开 pair until a switch or a save. Use the same name-based fallback the
  // backend fills with, so the correct ladder is there immediately.
  std::string want_default = st_.model_thinking_default;
  if (levels.empty() && !st_.model.empty()) {
    levels = thinking_levels_for(st_.model);
    if (want_default.empty()) want_default = default_thinking_for(st_.model);
    if (levels.empty()) {
      levels.push_back("disable");
      levels.push_back("enable");
    }
  }
  if (!levels.empty()) {
    // Selection: the session's own choice if it is a valid level, otherwise the
    // model's configured default, otherwise the first level. Never "nothing
    // selected", because an empty value means "send no hint" and the control
    // would then misrepresent that as one of the listed options.
    int sel = 0;
    std::string want = st_.thinking.empty() ? want_default : st_.thinking;
    for (size_t i = 0; i < levels.size(); ++i) {
      if (levels[i] == want) { sel = static_cast<int>(i); break; }
    }
    const std::string cur = levels[static_cast<size_t>(sel)];
    // The button AND its list live in one wrapper, so the list opens right above
    // the BUTTON. Rendering it as a child of the composer anchored to the
    // composer's edge put it over the input box, a column away from the control
    // that opened it.
    H thwrap = el("div", "think-wrap");
    thwrap.key("think-wrap");
    H th = comp::icon_text_button(thinking_icon(cur), thinking_label(cur),
                                  [this](const std::string&) {
      update([&](AppState& s) { s.thinking_menu_open = !s.thinking_menu_open; });
    }, "ghost");
    th.key("thinking-btn");
    th.cls("thinking-btn");
    th.attr("title", tr("思考档位：") + thinking_label(cur));
    thwrap.add(th);
    if (st_.thinking_menu_open) {
      H dismiss = el("div", "skill-menu-backdrop");
      dismiss.on(EventKind::kClick, [this](const std::string&) {
        update([&](AppState& s) { s.thinking_menu_open = false; });
      });
      thwrap.add(dismiss);
      H pop = el("div", "think-menu");
      pop.key("think-menu");
      for (size_t i = 0; i < levels.size(); ++i) {
        std::string lv = levels[i];
        const bool on = static_cast<int>(i) == sel;
        H it = el("div", on ? "think-menu-item active" : "think-menu-item");
        it.on(EventKind::kClick, [this, lv](const std::string&) {
          std::string sid = active_sid();
          update([&](AppState& s) {
            s.thinking = lv;
            s.thinking_menu_open = false;
          });
          if (!sid.empty()) {
            call_async("session.setThinking", Json{{"sid", sid}, {"thinking", lv}});
          }
        });
        it.add(el("i", std::string("fa fa-") + thinking_icon(lv)));
        it.add(el("span", "think-menu-label").text(thinking_label(lv)));
        if (on) it.add(el("i", "fa fa-check"));
        pop.add(it);
      }
      thwrap.add(pop);
    }
    right_tools.add(thwrap);
  }
  // 挂起 sits right next to 发送. Both read as a WORD when there is room and as
  // an icon when there is not. Their height never changes, so crossing the
  // threshold cannot reflow the row.
  //
  // The button only EXISTS while it can do something: a turn is in flight, or a
  // turn is parked. An always-visible 挂起 on an idle session was the "功能疑似
  // 没做全" - pressing it set a flag no running loop would ever read, and the
  // button then sat there claiming the task was suspended.
  //
  // 挂起 must NOT flip on click. The backend owns the state: the loop may be
  // mid-tool and only park when the current call returns, so an optimistic flip
  // showed "恢复" while the turn was still running - and a second click then
  // "resumed" something that had never stopped. The label is derived from the
  // backend's reported loop state; the click only SENDS the request.
  {
    bool is_suspended = st_.suspended;
    if (st_.turn_running || is_suspended) {
      H suspend = comp::icon_text_button(
          is_suspended ? "play" : "pause",
          is_suspended ? tr("恢复") : tr("挂起"),
          [this](const std::string&) {
        std::string sid = active_sid();
        if (sid.empty()) return;
        bool want_suspend = !st_.suspended;
        // Disable while the request is in flight: a double click otherwise sent
        // suspend+resume and left the UI out of step with the loop.
        update([&](AppState& s) { s.suspend_pending = true; });
        call_async(want_suspend ? "session.suspend" : "session.resume",
                   Json{{"sid", sid}}, [this, sid](const BackendResult& r) {
          update([&](AppState& s) { s.suspend_pending = false; });
          if (!r.ok) {
            toast(tr("操作失败：") + r.message);
            return;
          }
          // State comes from the backend, never from the click.
          refresh_loop_state(sid);
        });
      }, "ghost");
      suspend.key("suspend-btn").cls("text-wide");
      if (st_.suspend_pending) {
        suspend.cls("disabled");
        suspend.attr("title", tr("正在等待后端确认…"));
      } else if (is_suspended) {
        suspend.attr("title", tr("当前已挂起；点击恢复（从停下那一步继续）"));
      } else {
        suspend.attr("title", tr("挂起：当前回合跑完后停下，不再发起下一次调用"));
      }
      // Wake cancellation: a scheduled wake (a retry after a failure) would
      // otherwise fire while the user is looking at a parked task. It appears only
      // while a wake is actually pending - not as a manual "schedule a wake" button,
      // which is the model's job (session.schedule), not a user action.
      if (is_suspended && !st_.pending_wakes.empty()) {
        H cancel_wake = comp::icon_text_button(
            "bell-slash", tr("取消唤醒"), [this](const std::string&) {
          std::string sid = active_sid();
          if (sid.empty()) return;
          call_async("session.cancelWake", Json{{"sid", sid}},
                     [this](const BackendResult& r) {
            toast(r.ok ? tr("已取消唤醒") : (tr("取消失败：") + r.message));
          });
        }, "ghost");
        cancel_wake.key("cancel-wake-btn");
        right_tools.add(cancel_wake);
      }
      right_tools.add(suspend);
    }
  }
  // 发送 / 中止: the same button. While the turn runs it stops it, which is what
  // the user expects from the primary action - a "send" button that does nothing
  // during a turn hides the only way out of a runaway one.
  //
  // 中止 is the HARD stop (session.interrupt): it aborts the reply being
  // streamed and parks it, keeping the transcript. 挂起 next to it is the
  // graceful one - finish this round, then wait.
  if (st_.turn_running) {
    // While a turn runs and the input is NOT empty, the primary action is
    // "add guidance" (replacing 中止, per the user's instruction). Clear the
    // input to get the 中止 button back. The icon differs from normal send.
    const bool has_input = !st_.session_input.empty() || !st_.attachments.empty();
    if (has_input) {
      H guide = comp::icon_text_button("comments", tr("引导"),
                                       [this](const std::string&) { send_message(); },
                                       "ghost");
      guide.key("guide-btn").cls("text-wide");
      guide.attr("title", tr("加入引导队列：下一次模型调用带上队列里的全部引导"));
      right_tools.add(guide);
    } else {
      H stop = comp::icon_text_button("stop", tr("中止"), [this](const std::string&) {
      std::string sid = active_sid();
      if (sid.empty()) return;
      // 中止 is a LOCAL, immediate operation: mark the turn finished and stop
      // painting the spinner NOW, then abort the socket in the background. The
      // old path waited for the loop to return (up to the HTTP read timeout when
      // the provider was idle), so the button looked dead for minutes.
      int64_t now = now_ms();
      update([&](AppState& s) {
        s.stop_pending = true;
        s.turn_running = false;
        s.auto_round = 0;
        s.suspend_pending = false;
        // No "继续" bar after 中止: the turn is simply stopped. The user sends
        // again (or a queued guidance resumes) when they want to continue.
        s.interrupted = false;
        s.interrupt_reason.clear();
        for (size_t i = s.messages.size(); i-- > 0;) {
          comp::ChatMsg& m = s.messages[i];
          if (m.role != "assistant") continue;
          if (m.streaming) {
            m.streaming = false;
            m.now_ms = 0;
            m.ended_at = now;
            if (m.started_at <= 0) m.started_at = now;
            m.rev = next_msg_rev_++;
          }
          break;
        }
        s.toast = tr("已停止");
        s.toast_deadline_ms = now + kToastMs;
      });
      call_async("session.interrupt", Json{{"sid", sid}},
                 [this, sid](const BackendResult& r) {
        if (!r.ok) {
          update([&](AppState& s) { s.stop_pending = false; });
          toast(tr("取消失败：") + r.message);
        }
        refresh_loop_state(sid);
      });
    }, "danger");
    stop.key("stop-btn").cls("text-wide");
    stop.attr("title", tr("中止本轮（立即停止输出，已产生的输出会保留，可继续）"));
    right_tools.add(stop);
    }
  } else {
    // Sending needs a usable model: a session whose remembered model was disabled
    // (or whose provider was deleted) cannot send, and a click that only produces
    // a backend error is worse than a visibly disabled button.
    bool can_send = !backend_ || (!st_.model.empty() && st_.model_available);
    H send = comp::icon_text_button("paper-plane", tr("发送"),
                                    [this](const std::string&) { send_message(); },
                                    "primary");
    send.key("send-btn").cls("text-wide");
    if (!can_send) {
      send.cls("disabled");
      send.attr("title", st_.model.empty() ? tr("请先选择模型")
                                           : tr("该模型已不可用，请重新选择"));
    }
    right_tools.add(send);
  }
  tools.add(right_tools);
  comp_box.add(tools);

  // "/" skill picker: an overlay floating ABOVE the composer (it must not
  // push the input around), dismissed by picking / clicking outside / Esc
  if (st_.skill_menu_open) {
    H dismiss = el("div", "skill-menu-backdrop");
    dismiss.on(EventKind::kClick, [this](const std::string&) {
      update([&](AppState& s) { s.skill_menu_open = false; });
    });
    comp_box.add(dismiss);
    H pop = el("div", "skill-menu");
    pop.key("skill-menu");
    if (st_.command_menu.empty()) {
      pop.add(el("div", "skill-menu-item dim").text(tr("（暂无命令）")));
    }
    for (size_t i = 0; i < st_.command_menu.size(); ++i) {
      const AppState::CommandRow cmd = st_.command_menu[i];
      H it = el("div", "skill-menu-item");
      it.on(EventKind::kClick, [this, cmd](const std::string&) {
        run_command(cmd);
      });
      it.add(el("span", "skill-menu-name").text("/" + cmd.name));
      if (!cmd.title.empty() && cmd.title != cmd.name) {
        it.add(el("span", "skill-menu-title").text(cmd.title));
      }
      if (!cmd.description.empty()) {
        it.add(el("span", "skill-menu-desc dim").text(cmd.description));
      }
      pop.add(it);
    }
    H close = el("div", "skill-menu-item dim");
    close.on(EventKind::kClick, [this](const std::string&) {
      update([&](AppState& s) { s.skill_menu_open = false; });
    });
    close.add(el("span").text(tr("取消（Esc）")));
    pop.add(close);
    comp_box.add(pop);
  }
  // ---- 模型选择器 ----
  // Anchored to the composer, exactly like the "/" menu above: it opens from the
  // model button, so it has to come out of it (a dialog in the middle of the
  // screen has no visible connection to what opened it).
  //
  // NO BACKDROP. The full-area dismissal layer intercepted the first press on
  // the textarea (or any other control): the picker closed, but the press never
  // reached the input, so it lost focus and the user had to click again. The
  // outside-click dispatcher (render -> bind_outside_click) already dismisses
  // the popup AFTER the press is delivered.
  //
  // The popup itself is a shared component (build_model_picker): the same one is
  // used by the settings fields, so "which model" is answered identically
  // everywhere and there is only one copy to keep working.
  if (st_.model_picker_open && st_.model_picker_owner == "composer") {
    comp_box.add(build_model_picker("composer", st_.model, st_.model_provider));
  }
  }  // end: not showing an ask panel
  center.add(comp_box);

  mid.add(center);

  // ---- divider + collapsible side panel ----
  H split = el("div", st_.side_collapsed ? "side-splitter collapsed" : "side-splitter");
  split.key("side-splitter");
  H handle = el("div", "splitter-handle");
  handle.attr("title", st_.side_collapsed ? "展开侧栏" : "收起侧栏");
  handle.text(st_.side_collapsed ? "\u2039" : "\u203a");
  handle.on(EventKind::kClick, [this](const std::string&) {
    update([&](AppState& s) { s.side_collapsed = !s.side_collapsed; });
  });
  split.add(handle);
  mid.add(split);
  if (!st_.side_collapsed) mid.add(build_side_panel());
  top.add(mid);
  wrap.add(top);

  // ---- bottom row: terminal (collapsible bar) ----
  wrap.add(build_terminal_drawer());
  return wrap.get();
}

// Side panel: free-form tabs (add/close), each renders its own content.
VNodePtr UiApp::build_side_panel() {
  H side = el("div", "side-panel");
  side.key("side-panel");  // find_by_key: splitter drag target
  // width lives in state so it survives tab switches and node re-creation
  side.style("width", itos(st_.side_width) + "px");
  side.style("flex", "0 0 auto");
  std::vector<TabSpec> tabs;
  for (size_t i = 0; i < st_.side_tabs.size(); ++i) {
    TabSpec t;
    t.key = st_.side_tabs[i].id;
    t.title = st_.side_tabs[i].title;
    t.closable = true;
    if (st_.side_tabs[i].kind == "subagents") {
      // RUNNING count, not "every agent this session ever spawned".
      //
      // The badge used to count `!pending` - the rows currently in the list,
      // which is only what arrived since the panel was opened. That number was
      // neither the session's total nor how many are working, so it read as a
      // random number that changed when you switched tabs.
      int n = 0;
      for (size_t k = 0; k < st_.subagents.size(); ++k) {
        if (st_.subagents[k].status == "running") ++n;
      }
      t.badge = n > 0 ? n : -1;
    }
    tabs.push_back(t);
  }
  side.add(comp::panel_tabs(tabs, st_.active_side,
                            [this](const std::string& k) {
    update([&](AppState& s) {
      // remember where we came from so closing this panel returns there
      if (!s.active_side.empty() && s.active_side != k) {
        s.side_history.push_back(s.active_side);
        if (s.side_history.size() > 64) s.side_history.erase(s.side_history.begin());
      }
      s.active_side = k;
    });
    // refresh that panel's own data when it becomes active
    load_side_tab(k);
  },
                            [this](const std::string& k) { close_side_tab(k); },
                            [this](const std::string&) {
    // "+" opens a temporary page that aggregates every panel kind (with a
    // description); it must never silently default to one page.
    //
    // Opening it also EXPANDS the side panel: the "+" lives inside the panel, so
    // if the panel were collapsed the click would look like it did nothing (and
    // with a stale patch it once opened this page behind a hidden panel).
    update([&](AppState& s) {
      s.side_collapsed = false;
      s.side_menu_open = !s.side_menu_open;
    });
  }));
  // 侧栏标签也可以拖着排序：顺序是用户的工作区安排，和顶栏标签同一套交互。
  {
    VNodePtr strip = side.get();
    // the tab strip is the first child of the panel
    for (size_t i = 0; i < strip->children.size(); ++i) {
      std::string cls;
      for (size_t k = 0; k < strip->children[i]->attrs.size(); ++k) {
        if (strip->children[i]->attrs[k].key == "class") {
          cls = strip->children[i]->attrs[k].value;
        }
      }
      if (cls.find("panel-tabs") != std::string::npos) {
        strip->children[i]->key = "side-tabs";
        break;
      }
    }
  }
  // ---- the "+" page: pick a panel to add ----
  // A page rather than a popup menu: there are enough kinds that each needs a
  // one-line explanation, and a menu cannot carry that. Picking one adds the
  // panel (and, like every panel, it is a real tab that can be closed again).
  if (st_.side_menu_open) {
    H page = el("div", "side-add");
    page.anim(anim::kEnter);
    page.add(el("div", "side-add-head").text(tr("添加面板")));
    page.add(comp::hint(tr("选一个面板加到右侧栏；文件/Git 可以多开。")));
    H grid = el("div", "side-add-grid");
    for (size_t i = 0; i < kSideKindCount; ++i) {
      std::string kind = kSideKinds[i].kind;
      bool multi = kSideKinds[i].multi;
      H card = el("div", "side-add-card");
      // a singleton kind that is already open is marked and jumps instead of
      // duplicating; a multi kind always adds a new panel
      bool open = false;
      for (size_t k = 0; k < st_.side_tabs.size(); ++k) {
        if (st_.side_tabs[k].kind == kind) open = true;
      }
      if (open && !multi) card.cls("open");
      card.on(EventKind::kClick, [this, kind](const std::string&) {
        update([&](AppState& s) { s.side_menu_open = false; });
        open_or_focus_side_tab(kind);
      });
      card.add(el("div", "side-add-name").text(tr(kSideKinds[i].title)));
      card.add(el("div", "side-add-desc").text(tr(kSideKinds[i].desc)));
      if (open && !multi) card.add(el("div", "side-add-tag").text(tr("已打开")));
      grid.add(card);
    }
    page.add(grid);
    H acts = el("div", "side-add-acts");
    acts.add(comp::button(tr("取消"), [this](const std::string&) {
      update([&](AppState& s) { s.side_menu_open = false; });
    }, "ghost"));
    page.add(acts);
    side.add(page);
    H sbody = el("div", "side-body");
    H scontent = el("div", "side-content");
    scontent.add(sbody);
    side.add(scontent);
    return side.get();
  }

  // The body lives inside .side-content (absolute, inset 0) so that switching
  // panels can keep the OLD body in the DOM for one animation while the new one
  // enters - the same two-view transition the pages use. Without the wrapper the
  // two bodies would stack in normal flow and each take half the height.
  H content = el("div", "side-content");
  content.key("side-content");
  H body = el("div", "side-body");
  // 侧栏面板内容按面板 key 化：切换面板时整块重新创建并播放进场动画。原来
  // body 是一个无 key 的稳定节点，切换只是原地换字，看起来像"闪了一下"。
  //
  // The direction is HORIZONTAL, matching where the panel came from: a vertical
  // rise inside a right-hand panel reads as the content jumping up. The exit
  // intent is declared too, so the old body slides out while the new one slides
  // in (a real two-view swap) instead of fading in place under the new one.
  // The `scroll:` prefix opts this node into the framework's keyed scroll
  // memory. Switching side tabs recreates the body, and the framework restores
  // the position each tab had - no per-panel bookkeeping in the business layer.
  body.key("scroll:side-body:" + st_.active_side);
  body.anim(anim::kSlideLeft).anim_key("side:" + st_.active_side);
  body.exit(anim::kExitLeft);
  // Stagger, exactly like the page transition: the incoming panel waits until
  // the outgoing one is ~80% gone. Without the delay both bodies move at once
  // and the switch reads as a flicker rather than a swap.
  //
  // The style is re-applied on EVERY render while the entrance is still running
  // (side_entering_key_). The first version only added it on the render that
  // created the node; the second render (the panel's data landing) then produced
  // a tree WITHOUT the inline delay, and patch_attrs cleared the live node's
  // delay - so the animation restarted with 0s and the panel snapped in.
  // The flag is dropped once the stagger + slide has certainly finished.
  {
    std::string body_key = "scroll:side-body:" + st_.active_side;
    if (side_entering_key_ != body_key) {
      side_entering_key_ = body_key;
      dom_.schedule(480, [this, body_key]() {
        if (side_entering_key_ == body_key) side_entering_key_.clear();
      });
    }
    if (!side_entering_key_.empty() && side_entering_key_ == body_key) {
      body.style("animation-delay", ".18s");
      body.style("animation-fill-mode", "backwards");
    }
  }
  // The active panel, so each panel can read ITS OWN state (two file panels sit
  // in two different directories; sharing one set of fields would make them
  // fight over it).
  std::string kind = "usage";
  const SideTab* panel = nullptr;
  for (size_t i = 0; i < st_.side_tabs.size(); ++i) {
    if (st_.side_tabs[i].id == st_.active_side) {
      kind = st_.side_tabs[i].kind;
      panel = &st_.side_tabs[i];
    }
  }
  const std::string panel_id = panel ? panel->id : std::string();

  if (kind == "usage") {
    // Every number here comes from usage.session; a value that has not loaded
    // is shown as a placeholder, never as a plausible-looking constant.
    if (!st_.session_usage_loaded && !st_.active_tab.empty() &&
        st_.active_tab != "home") {
      load_session_usage(st_.active_tab);
    }
    // Context: percentage AND absolute numbers. "42%" of a 1M window and 42% of
    // a 32k window are different situations, and only the absolute numbers
    // answer "is there room for one more file read".
    if (st_.context_pct < 0) {
      body.add(comp::key_value(tr("上下文水位"), "—"));
    } else {
      std::string level = itos(st_.context_pct) + "%";
      if (st_.context_window > 0) {
        level += "  (" + fmt_tokens(st_.context_tokens) + " / " +
                 fmt_tokens(st_.context_window) + ")";
      }
      body.add(comp::key_value(tr("上下文水位"), level));
      body.add(comp::progress(st_.context_pct));
      // No "压缩上下文" button: it only armed a flag that the NEXT turn consumed,
      // so pressing it at 90% changed nothing on screen and looked broken. The
      // water-level threshold in settings does the same thing automatically.
    }
    // Cache: the single biggest lever on cost. -1 means the provider never
    // reported it, which is not the same as "no caching".
    if (!st_.cache_reported) {
      body.add(comp::key_value(tr("缓存命中"), "—"));
    } else {
      std::string hit = itos(st_.cache_hit_pct) + "%";
      if (st_.session_cache_tokens > 0) {
        hit += "  (" + fmt_tokens(st_.session_cache_tokens) + tr(" 命中") + ")";
      }
      body.add(comp::key_value(tr("缓存命中"), hit));
    }
    // This turn vs this session: two different questions ("what did that answer
    // cost" vs "what has this conversation cost").
    if (st_.turn_in >= 0) {
      std::string t = fmt_tokens(st_.turn_in) + " / " + fmt_tokens(st_.turn_out);
      if (st_.turn_cost_kind == "money" && st_.turn_cost_micros >= 0) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "  ¥%.4f",
                      static_cast<double>(st_.turn_cost_micros) / 1000000.0);
        t += buf;
      } else if (st_.turn_cost_kind == "quota") {
        t += "  " + tr("套餐内");
      } else if (!st_.turn_cost_kind.empty() && st_.turn_cost_kind != "unknown") {
        t += "  " + tr("未知");
      }
      body.add(comp::key_value(tr("本轮"), t));
    }
    body.add(comp::key_value(tr("本会话成本"),
                             st_.session_cost.empty() ? tr("—") : st_.session_cost));
    if (st_.session_tokens_in >= 0) {
      body.add(comp::key_value(tr("累计 tokens"),
                               fmt_tokens(st_.session_tokens_in) + " / " +
                                   fmt_tokens(st_.session_tokens_out)));
    } else {
      body.add(comp::key_value(tr("累计 tokens"), "—"));
    }
    if (st_.usage_calls > 0) {
      body.add(comp::key_value(tr("调用次数"), itos(static_cast<int>(st_.usage_calls))));
    }
    // ---- 余额 / 额度 ----
    // The same provider.balances rows the usage page shows, in the sidebar: this
    // is where "how much is left" is usually asked (while working, not while
    // reading a report). Asked when the panel is opened and after every turn.
    load_balances(false);
    body.add(el("div", "side-sep"));
    H bhead = el("div", "side-section");
    bhead.add(el("span").text(tr("余额 / 额度")));
    bhead.add(el("span", "grow"));
    if (!st_.balances_loading) {
      bhead.add(comp::icon_button("rotate", tr("重新查询"), [this](const std::string&) {
        load_balances(true);
      }));
    }
    body.add(bhead);
    auto money = [](const std::string& cur, const std::string& v) {
      if (v.empty()) return std::string("—");
      if (cur == "CNY") return "¥" + v;
      if (cur == "USD") return "$" + v;
      return cur.empty() ? v : (cur + " " + v);
    };
    if (st_.balances.empty()) {
      body.add(el("div", "hint").text(st_.balances_loading ? tr("正在查询…")
                                                           : tr("还没有供应商")));
    }
    for (size_t i = 0; i < st_.balances.size(); ++i) {
      const AppState::BalanceRow& b = st_.balances[i];
      std::string right;
      std::string cls = "sb-bal";
      if (b.status == "ok") {
        right = money(b.currency, b.balance);
      } else if (b.status == "unsupported") {
        right = tr("不支持");
        cls += " dim";
      } else {
        right = b.note.empty() ? tr("获取失败") : tr(b.note.c_str());
        cls += " bad";
      }
      H row = el("div", "sb-bal-row");
      row.add(el("span", "sb-bal-name").text(b.name.empty() ? b.pid : b.name));
      row.add(el("span", cls).text(right));
      if (!b.endpoint.empty()) row.attr("title", b.endpoint);
      body.add(row);
    }
  } else if (kind == "subagent") {
    // One subagent's full transcript, in the SIDEBAR (see open_subagent_tab).
    // The id comes from THIS panel, so two agents can be open side by side.
    std::string sub_id = panel ? panel->subagent_id : std::string();
    AppState::SubagentDetail* det = nullptr;
    {
      std::map<std::string, AppState::SubagentDetail>::iterator it =
          st_.subagent_details.find(sub_id);
      if (it != st_.subagent_details.end()) det = &it->second;
    }
    if (!det || !det->loaded) {
      body.add(comp::empty_state(tr("读取子代理记录…"), "", nullptr));
    } else if (!det->load_error.empty()) {
      // Settled with nothing to show. The placeholder above is a LOADING state;
      // showing it forever was the "点开子代理一直加载不出来" report. Retry is an
      // explicit action, and the reason is on screen.
      body.add(comp::empty_state(
          tr("读取子代理记录失败：") + det->load_error +
              "\n" + tr("记录可能已被清理（进程重启后只保留最近的一批）。"),
          tr("重试"),
          [this, sub_id](const std::string&) { load_subagent_detail(sub_id); }));
    } else {
      const AppState::SubagentRow& row = det->row;
      const bool row_running = row.status == "running";
      const bool row_failed = row.status == "failed";
      H hd = el("div", "sap-head");
      hd.add(el("span", row_running ? "sa-status running"
                                    : (row_failed ? "sa-status failed" : "sa-status done"))
                 .text(row_running ? "●" : (row_failed ? "✕" : "✓")));
      if (row_failed) hd.add(el("span", "sa-running-badge failed").text(tr("失败")));
      if (row_running) hd.add(el("span", "sa-running-badge").text(tr("运行中")));
      hd.add(el("span", "sa-kind").text(row.kind));
      if (!row.model.empty()) hd.add(comp::badge(row.model));
      hd.add(el("span", "grow"));
      if (row_running && row.started_at > 0) {
        hd.add(el("span", "dim").text(tr("已运行 ") +
                                      session_duration(row.started_at, 0)));
      } else if (row.started_at > 0 && row.ended_at > 0) {
        hd.add(el("span", "dim").text(session_duration(row.started_at, row.ended_at)));
      }
      hd.add(comp::icon_button("rotate", tr("刷新"), [this, sub_id](const std::string&) {
        load_subagent_detail(sub_id);
      }));

      body.add(hd);
      if (!row.task.empty()) {
        // THE TASK IS A USER BUBBLE, exactly like the main conversation.
        //
        // It used to be a bespoke `sap-task` block: a small label plus a <pre>.
        // Same data, different shape - which is what made the page feel like a
        // different app from the main transcript. Rendering it through the same
        // component means the bubble, the markdown and the fold behave
        // identically.
        comp::ChatMsg tm;
        tm.role = "user";
        tm.text = row.task;
        tm.uid = next_live_uid_++;
        tm.rev = next_msg_rev_++;
        body.add(comp::chat_message(tm, nullptr, nullptr));
      }
      // 引导 lives HERE, on the detail page: a running agent takes it between
      // tool calls, a finished one gets a follow-up that continues with the same
      // transcript. On the overview card the field was unreachable - the card
      // opens the record on click, so every press in the field bubbled into that
      // navigation.
      {
        bool running = row.status == "running";
        H steer = el("div", "sa-steer");
        // 多行：引导/追加任务常常是几句要求，单行输入框只能看到一行，
        // 写完一句就看不见前面的内容了。
        H input = comp::textarea(
            det->steer_draft,
            running ? tr("给这个子代理的引导…") : tr("追加任务，让它继续…"),
            [this, sub_id](const std::string& v) {
          std::map<std::string, AppState::SubagentDetail>::iterator it =
              st_.subagent_details.find(sub_id);
          if (it != st_.subagent_details.end()) it->second.steer_draft = v;
        },
            [this, sub_id, running](const std::string&) {
          std::map<std::string, AppState::SubagentDetail>::iterator it =
              st_.subagent_details.find(sub_id);
          if (it == st_.subagent_details.end()) return;
          send_subagent_steer_text(sub_id, it->second.steer_draft, running);
        });
        input.key("sa-detail-steer:" + sub_id);
        steer.add(input);
        steer.add(comp::icon_button("paper-plane",
                                    running ? tr("发送引导") : tr("追加任务"),
                                    [this, sub_id, running](const std::string&) {
          std::map<std::string, AppState::SubagentDetail>::iterator it =
              st_.subagent_details.find(sub_id);
          if (it == st_.subagent_details.end()) return;
          send_subagent_steer_text(sub_id, it->second.steer_draft, running);
        }));
        body.add(steer);
      }
      // Work in progress, live — rendered as a REAL chat message, not as a
      // bespoke block.
      //
      // This used to be a `sap-label` + a `work-note` div + a flat list of
      // tool_block rows. That is the same data as the main transcript in a
      // different shape: no bubble, no fold, no markdown, and the prose showed
      // as one unbroken line ("气泡没被渲染出来，只有一堆线"). Handing the live
      // state to comp::chat_message makes a running subagent look exactly like a
      // running main turn: bubble, work-log fold, thinking, tool rows.
      if (!row.live_tools.empty() || !row.live_text.empty()) {
        comp::ChatMsg lm;
        lm.role = "assistant";
        lm.text = row.live_text;
        lm.streaming = row_running;
        lm.work_open = true;  // you are watching it happen
        lm.uid = next_live_uid_++;
        lm.rev = next_msg_rev_++;
        lm.tools = row.live_tools;
        for (size_t k = 0; k < lm.tools.size(); ++k) {
          std::map<size_t, bool>::const_iterator wo = det->work_open.find(k);
          lm.tools[k].expanded = wo != det->work_open.end() ? wo->second : true;
          lm.tools[k].rev = next_msg_rev_++;
        }
        EventFn live_toggle = [this, sub_id](const std::string& v) {
          std::map<std::string, AppState::SubagentDetail>::iterator it =
              st_.subagent_details.find(sub_id);
          if (it == st_.subagent_details.end()) return;
          if (v.empty() || v == "work") {
            bool& open = it->second.work_open[kLiveWorkKey];
            open = !open;
          } else {
            size_t tab = v.find('\t');
            std::string ti = tab == std::string::npos ? v : v.substr(0, tab);
            bool& open = it->second.work_open[std::atoi(ti.c_str())];
            open = !open;
          }
          render();
        };
        body.add(comp::chat_message(lm, nullptr, live_toggle, live_toggle));
      }
      if (row.transcript.is_array() && row.transcript.size() > 0) {
        // Tool results arrive as separate `role:"tool"` messages; pair them with
        // their call so the panel shows ONE expandable row per call instead of
        // raw result JSON.
        std::map<std::string, std::string> tool_results;
        for (size_t k = 0; k < row.transcript.size(); ++k) {
          const Json& e = row.transcript[k];
          if (jsonutil::get<std::string>(e, "role", "") != "tool") continue;
          std::string id = jsonutil::get<std::string>(e, "toolCallId", "");
          std::string content = jsonutil::get<std::string>(e, "content", "");
          if (!id.empty()) tool_results[id] = content;
        }
        // Say the ORDER out loud. The panel used to print "对话记录 · N" over a
        // list whose summary sat ABOVE it, so it read as if the result came
        // before the work that produced it.
        body.add(el("div", "sap-label").text(
            tr("过程记录（按时间顺序，最新在最后）") + " · " +
            itos(static_cast<int>(row.transcript.size())) + tr(" 条")));
        for (size_t k = 0; k < row.transcript.size(); ++k) {
          const Json& e = row.transcript[k];
          std::string role = jsonutil::get<std::string>(e, "role", "");
          if (role == "tool") continue;  // rendered under its assistant call
          std::string text = jsonutil::get<std::string>(e, "content",
                              jsonutil::get<std::string>(e, "text", ""));
          const bool has_tools =
              e.contains("toolCalls") && e["toolCalls"].is_array() &&
              !e["toolCalls"].empty();
          if (text.empty() && !has_tools) continue;
          // RENDER IT AS A CONVERSATION, not as a bespoke panel.
          //
          // The subagent page used to hand-roll its own row: a role label, a
          // <pre> for the user turn, markdown only for the assistant, and tool
          // blocks appended flat. It showed the same data in a different shape
          // from the main transcript - "侧边栏看子代理的体验和主会话一样好"
          // was the request, and the fix is to reuse the SAME renderer.
          //
          // A message is built from the stored entry and handed to
          // comp::chat_message, so bubbles, the work-log fold, thinking blocks,
          // markdown and tool rows all behave exactly like the main chat. The
          // callbacks a subagent cannot use (fork/rollback/context menu) are
          // passed as null.
          comp::ChatMsg cm;
          cm.role = role.empty() ? std::string("system") : role;
          cm.text = text;
          cm.uid = next_live_uid_++;
          cm.rev = next_msg_rev_++;
          if (role == "assistant") {
            std::map<size_t, bool>::const_iterator wo = det->work_open.find(k);
            cm.work_open = wo != det->work_open.end() ? wo->second : false;
          }
          if (has_tools) {
            for (size_t c = 0; c < e["toolCalls"].size(); ++c) {
              const Json& call = e["toolCalls"][c];
              std::string nm = jsonutil::get<std::string>(call, "name", "");
              if (nm.empty()) continue;
              std::string id = jsonutil::get<std::string>(call, "id", "");
              Json args = call.contains("args") ? call["args"] : Json::object();
              std::string detail;
              std::map<std::string, std::string>::iterator rit =
                  tool_results.find(id);
              if (rit != tool_results.end()) detail = rit->second;
              bool ok = true;
              try {
                Json d = Json::parse(detail);
                if (d.is_object() && d.contains("ok") && d["ok"].is_boolean()) {
                  ok = d["ok"].get<bool>();
                }
                if (d.is_object() && jsonutil::get<bool>(d, "failed", false)) {
                  ok = false;
                }
              } catch (...) {
              }
              comp::ToolBlock tb;
              tb.name = nm;
              tb.summary = tool_display_summary(nm, args, detail, ok);
              tb.detail = cut_display(detail, 65536, "\n… (输出已截断；完整内容仍保存在会话记录中)");
              tb.ok = ok;
              {
                std::string tk = std::to_string(k) + ":" +
                                 std::to_string(c);
                std::map<std::string, bool>::const_iterator to =
                    det->tool_open.find(tk);
                tb.expanded = to != det->tool_open.end() ? to->second : false;
              }
              tb.rev = next_msg_rev_++;
              if (args.is_object() && !args.empty()) {
                tb.input = cut_display(dump_safe(args, 2), 6000,
                                       "\n… (输入已截断)");
              }
              cm.tools.push_back(tb);
            }
          }
          // Each transcript message owns its own fold. "work" toggles the whole
          // group; "N\t..." addresses one tool row inside THIS message.
          EventFn sub_toggle = [this, sub_id, k](const std::string& v) {
            std::map<std::string, AppState::SubagentDetail>::iterator dit =
                st_.subagent_details.find(sub_id);
            if (dit == st_.subagent_details.end()) return;
            if (v.empty() || v == "work") {
              bool& open = dit->second.work_open[k];
              open = !open;
            } else {
              // "<toolIndex>\t<action>" from comp::chat_message: toggle ONE row
              // of THIS message.
              size_t tab = v.find('\t');
              std::string ti = tab == std::string::npos ? v : v.substr(0, tab);
              std::string tk = std::to_string(k) + ":" + ti;
              bool& open = dit->second.tool_open[tk];
              open = !open;
            }
            render();
          };
          body.add(comp::chat_message(cm, nullptr, sub_toggle, sub_toggle,
                                      nullptr, nullptr, nullptr, nullptr, false));
        }
      } else {
        body.add(comp::empty_state(tr("这个子代理还没有对话记录。"), "", nullptr));
      }
      // The RESULT comes AFTER the process it summarises. It is also what the
      // main conversation received - saying so removes the "is this the prompt
      // or the answer?" ambiguity.
      if (!row.summary.empty()) {
        H sm = el("div", "sap-summary");
        sm.add(el("span", "sap-label").text(tr("结果摘要（已回传主会话）")));
        sm.add(el("div", "sap-summary-text").text(row.summary));
        body.add(sm);
      } else if (row_running) {
        body.add(el("div", "sap-live-hint").text(
            tr("还在运行；结果摘要完成后再回传主会话。")));
      }
    }
  } else if (kind == "subagents") {
    int visible = 0;
    for (size_t i = 0; i < st_.subagents.size(); ++i) {
      if (!st_.subagents[i].pending) ++visible;
    }
    if (visible == 0) {
      body.add(comp::empty_state(tr("没有子代理在运行。"), "", nullptr));
    }
    // TREE ORDER, not the order the backend happened to return.
    //
    // `margin-left` alone was not a tree: a nested agent appeared indented but in
    // an arbitrary position, so a child could sit above its parent or between
    // unrelated siblings. A markdown nested list reads parent-first, then its
    // children, then the next sibling - so the list is reordered here (depth-first
    // over the parent chain) and each level gets an indent plus a guide line.
    struct TreeRow {
      size_t index;
      int level;
    };
    std::vector<TreeRow> order;
    {
      std::map<std::string, std::vector<size_t>> kids;
      std::vector<size_t> roots;
      for (size_t i = 0; i < st_.subagents.size(); ++i) {
        if (st_.subagents[i].pending) continue;
        std::string pid = st_.subagents[i].parent_id;
        // A top-level agent's parent is the SESSION id (or empty), so it is a
        // root. A parent that is no longer in the list also makes this a root:
        // otherwise the child would be unreachable and vanish from the panel.
        bool known = false;
        for (size_t k = 0; k < st_.subagents.size(); ++k) {
          if (!st_.subagents[k].pending && st_.subagents[k].id == pid) known = true;
        }
        if (!known) {
          roots.push_back(i);
          continue;
        }
        kids[pid].push_back(i);
      }
      std::function<void(size_t, int)> walk = [&](size_t idx, int level) {
        std::string id = st_.subagents[idx].id;
        std::map<std::string, std::vector<size_t>>::iterator it = kids.find(id);
        std::vector<size_t> ch = it == kids.end() ? std::vector<size_t>() : it->second;
        order.push_back(TreeRow{idx, level});
        for (size_t k = 0; k < ch.size(); ++k) {
          walk(ch[k], level + 1);
        }
      };
      for (size_t i = 0; i < roots.size(); ++i) walk(roots[i], 0);
      // Anything unreachable (a cycle, or a parent that is no longer listed) is
      // appended flat so it can never vanish from the panel.
      std::set<size_t> seen;
      for (size_t i = 0; i < order.size(); ++i) seen.insert(order[i].index);
      for (size_t i = 0; i < st_.subagents.size(); ++i) {
        if (st_.subagents[i].pending || seen.count(i)) continue;
        order.push_back(TreeRow{i, 0});
      }
    }
    for (size_t oi = 0; oi < order.size(); ++oi) {
      const size_t i = order[oi].index;
      const int level = order[oi].level;
      const AppState::SubagentRow& a = st_.subagents[i];
      const bool a_running = a.status == "running";
      const bool a_failed = a.status == "failed";
      H card = el("div", a_running ? "subagent-card running"
                                   : (a_failed ? "subagent-card failed"
                                               : "subagent-card"));
      // NESTING: the indent comes from the TREE LEVEL computed above, not from
      // `depth` (which is the backend's spawn depth and can disagree with what is
      // actually listed). The guide line draws the parent-child relation.
      if (level > 0) {
        card.style("margin-left", itos(level * 16) + "px");
        card.cls("nested");
        // The CSS draws ONE guide line per level from this attribute. Without
        // it a depth-2 card got a single line at its own edge and the tree read
        // as a flat list of indented cards.
        card.attr("data-level", itos(level));
      }
      if (!a.parent_id.empty() && a.parent_id != st_.active_tab) {
        card.attr("title", tr("父代理：") + a.parent_id);
      }
      H head = el("div", "sa-head");
      head.add(el("span", a_running ? "sa-status running"
                                    : (a_failed ? "sa-status failed" : "sa-status done"))
                   .text(a_running ? "●" : (a_failed ? "✕" : "✓")));
      if (a_failed) head.add(el("span", "sa-running-badge failed").text(tr("失败")));
      // A running agent must be unmistakable in a list that also holds finished
      // ones: the single "●" was easy to miss and the card said nothing else.
      if (a_running) head.add(el("span", "sa-running-badge").text(tr("运行中")));
      head.add(el("span", "sa-kind").text(a.kind));
      head.add(el("span", "sa-id dim").text(a.id));
      if (!a.model.empty()) head.add(comp::badge(a.model));
      head.add(el("span", "grow"));
      // Timing: "what is still running, and how long did the finished ones
      // take" is the question this panel exists to answer.
      if (a.status == "running") {
        head.add(el("span", "sa-time dim").text(
            a.started_at > 0 ? (tr("已运行 ") + session_duration(a.started_at, 0))
                             : std::string()));
      } else if (a.ended_at > 0) {
        head.add(el("span", "sa-time dim").text(
            session_duration(a.started_at, a.ended_at) + "  ·  " +
            rel_time(a.ended_at)));
      }
      card.add(head);
      // The card is CLICKABLE and opens the transcript as its own tab. The old
      // design only folded a few lines inside the sidebar, so a finished
      // subagent's history was effectively unreachable - and a transcript is far
      // too long for a card anyway.
      {
        std::string id = a.id;
        std::string title = a.kind.empty() ? a.id : (a.kind + " · " + a.id);
        card.on(EventKind::kClick, [this, id, title](const std::string&) {
          open_subagent_tab(id, title);
        });
        card.attr("title", tr("点击打开完整记录"));
        card.cls("clickable");
      }
      // The overview is a LIST, not the record: one card with an entire task
      // description pushed every other agent off screen. Full text is on the
      // detail page.
      card.add(el("div", "sa-task").text(
          cut_display(a.task, 240, tr(" …（打开记录查看全文）"))));
      // Live progress: what the subagent is doing RIGHT NOW. A running subagent
      // used to show only "running" plus a duration, so the panel answered
      // "something is happening" but not "what" - the report was "只能在侧边栏
      // 看到在运行，不能看跑的具体内容".
      if (a.status == "running" && !a.live_text.empty()) {
        // Tail only: the row preview is "what is it doing now", and 2000 chars of
        // narration made one card taller than the panel.
        std::string live_text = a.live_text;
        if (live_text.size() > 500) {
          size_t cut = live_text.size() - 500;
          while (cut < live_text.size() &&
                 (static_cast<unsigned char>(live_text[cut]) & 0xC0) == 0x80) {
            ++cut;
          }
          live_text = "…" + live_text.substr(cut);
        }
        H live = el("div", "sa-live");
        live.add(el("span", "sa-live-label").text(tr("正在做")));
        live.add(el("div", "sa-live-text").text(live_text));
        card.add(live);
      }
      // Real tool progress on the card too: the text above narrates, these rows
      // are what it is actually doing. Last three only - the detail page has the
      // full live list.
      if (a.status == "running" && !a.live_tools.empty()) {
        H lt = el("div", "sa-live-tools");
        size_t from = a.live_tools.size() > 3 ? a.live_tools.size() - 3 : 0;
        for (size_t k = from; k < a.live_tools.size(); ++k) {
          const comp::ToolBlock& tb = a.live_tools[k];
          H row = el("div", "sa-live-tool");
          row.add(el("span", tb.running ? "sa-live-dot running" : "sa-live-dot")
                      .text(tb.running ? "●" : (tb.ok ? "✓" : "✕")));
          row.add(el("span", "sa-live-tool-name").text(tb.name));
          row.add(el("span", "sa-live-tool-sum dim").text(tb.summary));
          lt.add(row);
        }
        card.add(lt);
      }
      // The RESULT is the first thing a finished card should answer. It used to
      // be hidden entirely whenever the transcript existed (the toggle branch
      // skipped the summary), so a completed step's card showed neither result
      // nor readable history at a glance.
      if (!a_running && !a.summary.empty()) {
        H sm = el("div", "sa-summary");
        sm.add(el("span", "sa-summary-label").text(tr("结果摘要")));
        sm.add(el("div", "sa-summary-text").text(
            cut_display(a.summary, 500, tr(" …（打开记录查看全文）"))));
        card.add(sm);
      }
      // Transcript: the subagent's own conversation, folded. It is kept out of
      // the main chat on purpose, but the user must be able to read it.
      if (a.transcript.is_array() && a.transcript.size() > 0) {
        H trow = el("div", "sa-history-toggle");
        std::string id = a.id;
        trow.on(EventKind::kClick, [this, id](const std::string&) {
          update([&](AppState& s) {
            for (size_t k = 0; k < s.subagents.size(); ++k) {
              if (s.subagents[k].id == id) s.subagents[k].open = !s.subagents[k].open;
            }
          });
        });
        trow.add(el("span", "sa-caret").text(a.open ? "\u25be" : "\u25b8"));
        trow.add(el("span").text(
            tr("对话记录") + " · " + itos(static_cast<int>(a.transcript.size()))));
        card.add(trow);
        if (a.open) {
          H log = el("div", "sa-history");
          for (size_t k = 0; k < a.transcript.size(); ++k) {
            const Json& e = a.transcript[k];
            std::string role = jsonutil::get<std::string>(e, "role", "");
            std::string text = jsonutil::get<std::string>(e, "content",
                                jsonutil::get<std::string>(e, "text", ""));
            if (text.empty()) {
              text = jsonutil::get<std::string>(e, "summary", "");
            }
            // A tool call inside the transcript: show WHAT was called. Without
            // this the log skipped every tool row and read like a conversation
            // with the actual work removed.
            if (text.empty() && e.contains("toolCalls") && e["toolCalls"].is_array()) {
              std::string names;
              for (size_t c = 0; c < e["toolCalls"].size(); ++c) {
                std::string nm = jsonutil::get<std::string>(e["toolCalls"][c], "name", "");
                if (nm.empty()) continue;
                if (!names.empty()) names += ", ";
                names += nm;
              }
              if (!names.empty()) {
                text = tr("工具调用") + ": " + names;
                if (role.empty()) role = "tool";
              }
            }
            if (role.empty() && text.empty()) continue;
            H line = el("div", "sa-hline " + (role.empty() ? std::string("note") : role));
            line.add(el("span", "sa-hrole").text(role));
            line.add(el("span", "sa-hbody").text(text));
            log.add(line);
          }
          card.add(log);
        }
      }
      // Steering lives on the DETAIL page (this card NAVIGATES on click, so a
      // text field here could not even be clicked into: the click bubbled and
      // opened the record instead). Only 取消 stays here.
      H acts = el("div", "sa-actions");
      acts.add(comp::button(tr("取消"), [this, i](const std::string&) {
        if (i >= st_.subagents.size()) return;
        std::string id = st_.subagents[i].id;
        call_async("subagent.cancel", Json{{"id", id}}, [this, i](const BackendResult&) {
          update([&](AppState& s) {
            if (i < s.subagents.size()) s.subagents.erase(s.subagents.begin() + i);
          });
        });
      }, "ghost"));
      card.add(acts);
      body.add(card);
    }
  } else if (kind == "note") {
    // 下一轮备注：自动模式下给下一轮的输入。多行（备注常常是几句要求），
    // 提交后清空，并在对话里以 SYSTEM 消息显示（自动触发，不是用户发言）。
    if (!st_.auto_mode) {
      body.add(comp::empty_state(
          tr("下一轮备注只在自动模式下使用。"),
          tr("切到自动模式后，这里写的内容会成为下一轮的开头指令。"), nullptr));
    } else {
      H ta = comp::textarea(st_.next_note,
                            tr("给下一轮的输入（自动触发，不计入对话）…"),
                            [this](const std::string& v) {
        update([&](AppState& s) { s.next_note = v; });
      }, nullptr);
      ta.key("next-note-input");
      ta.cls("next-note-input");
      body.add(ta);
      H acts = el("div", "sa-actions");
      H submit = comp::button(tr("留到下一轮"), [this](const std::string&) {
        std::string sid = active_sid();
        std::string note = st_.next_note;
        if (sid.empty() || note.empty()) return;
        update([&](AppState& s) { s.next_note.clear(); });
        call_async("session.nextNote", Json{{"sid", sid}, {"note", note}},
                   [this](const BackendResult& r) {
          if (!r.ok) toast(tr("备注失败：") + r.message);
        });
        // Show it in the transcript right away, marked as auto-triggered: the note
        // is not a user message, and pretending it was one would put words in the
        // user's mouth (the same rule as the auto-round divider).
        update([&](AppState& s) {
          comp::ChatMsg m;
          m.role = "system";
          m.text = tr("下一轮备注（自动触发）：") + note;
          m.rev = next_msg_rev_++;
          m.uid = next_live_uid_++;
          s.messages.push_back(m);
        });
        render();
      }, "ghost");
      submit.key("next-note-submit");
      acts.add(submit);
      body.add(acts);
    }
  } else if (kind == "files") {
    if (st_.active_pid.empty()) {
      body.add(comp::empty_state(tr("先打开一个会话，文件树会显示该项目的文件。"), "", nullptr));
    } else {
      const std::string& path = panel ? panel->path : std::string();
      // breadcrumb / up row
      H nav = el("div", "files-nav");
      if (!path.empty()) {
        nav.add(comp::button(tr("↑ 上级"), [this, panel_id, path](const std::string&) {
          size_t cut = path.find_last_of("/\\");
          std::string parent = cut == std::string::npos ? "" : path.substr(0, cut);
          load_files(panel_id, st_.active_pid, parent);
        }, "ghost"));
      }
      nav.add(el("span", "files-cwd dim").text(path.empty() ? "/" : ("/" + path)));
      nav.add(comp::button(tr("刷新"), [this, panel_id, path](const std::string&) {
        load_files(panel_id, st_.active_pid, path);
      }, "ghost"));
      body.add(nav);
      const std::vector<SideTab::FileEntry>& entries =
          panel ? panel->entries : std::vector<SideTab::FileEntry>();
      if (entries.empty()) {
        body.add(comp::empty_state(tr("（空目录）"), "", nullptr));
      }
      // PAGED: a truncated listing offers the next page instead of a dead note.
      // It used to say "only the first 2000 are listed" and stop there, so the
      // rest of the directory was unreachable.
      if (panel && panel->files_truncated) {
        std::string msg = tr("已列出 ") + itos(static_cast<int>(entries.size()));
        if (panel->files_total > 0) {
          msg += " / " + itos(static_cast<int>(panel->files_total));
        }
        msg += tr(" 项");
        body.add(comp::button(msg + " · " + tr("加载更多"),
                              [this, panel_id, path, entries](
                                  const std::string&) {
          load_files(panel_id, st_.active_pid, path,
                     static_cast<int64_t>(entries.size()));
        }, "ghost"));
      }
      for (size_t i = 0; i < entries.size(); ++i) {
        const SideTab::FileEntry& e = entries[i];
        H row = el("div", "file-row");
        std::string name = e.name;
        bool isdir = e.is_dir;
        row.on(EventKind::kClick, [this, panel_id, path, name, isdir](const std::string&) {
          std::string rel = path.empty() ? name : (path + "/" + name);
          if (isdir) {
            load_files(panel_id, st_.active_pid, rel);
          } else {
            // Opening a file opens a PREVIEW TAB. An inline block under the tree
            // pushed the tree off screen, so you could not read a file and keep
            // browsing at the same time.
            open_file_preview(rel);
          }
        });
        row.add(comp::file_icon(e.name, e.is_dir));
        row.add(el("span", "file-name").text(e.name));
        if (!e.is_dir) {
          row.add(el("span", "file-size dim").text(
              e.size > 1024 ? (itos(static_cast<int>(e.size / 1024)) + "K")
                            : (itos(static_cast<int>(e.size)) + "B")));
        }
        body.add(row);
      }
    }
  } else if (kind == "preview") {
    // One file's contents, in its own tab. WHAT the file is decides the
    // renderer: an image gets an <img>, a binary says so instead of showing
    // mojibake, text is source, and markdown renders as prose with 源码 one
    // click away.
    const std::string& rel = panel ? panel->path : std::string();
    if (rel.empty()) {
      body.add(comp::empty_state(tr("没有选中的文件。"), "", nullptr));
    } else {
      std::string lang = highlight::lang_for_path(rel);
      bool is_md = lang == "markdown";
      std::string pkind = panel->preview_kind.empty() ? "text" : panel->preview_kind;
      H head = el("div", "files-nav");
      head.add(el("span", "files-cwd").text(folder_basename(rel)));
      head.add(el("span", "grow"));
      // Markdown: 渲染 / 源码. Only the INACTIVE half is a live button - clicking
      // the mode you are already in would be a no-op with a lit face.
      if (is_md && panel->loaded && pkind == "text" && !panel->preview.empty()) {
        bool src = panel->preview_source;
        H seg = el("div", "preview-modes");
        EventFn set_src = [this, panel_id](const std::string& v) {
          bool to_src = v == "1";
          update([&](AppState& s) {
            for (size_t i = 0; i < s.side_tabs.size(); ++i) {
              if (s.side_tabs[i].id == panel_id) s.side_tabs[i].preview_source = to_src;
            }
          });
        };
        H b_render = el("button", src ? "mini-btn" : "mini-btn active");
        b_render.attr("type", "button");
        b_render.text(tr("渲染"));
        if (src) {
          b_render.on(EventKind::kClick,
                      [set_src](const std::string&) { set_src("0"); });
        }
        seg.add(b_render);
        H b_src = el("button", src ? "mini-btn active" : "mini-btn");
        b_src.attr("type", "button");
        b_src.text(tr("源码"));
        if (!src) {
          b_src.on(EventKind::kClick,
                   [set_src](const std::string&) { set_src("1"); });
        }
        seg.add(b_src);
        head.add(seg);
      }
      // Copy the project-relative path: that is the string the model and the
      // terminal both understand ("src/core/a.cpp"), unlike an absolute path.
      head.add(comp::icon_button("copy", tr("复制相对路径"), [this, rel](const std::string&) {
        dom_.copy_text(rel);
        toast(tr("已复制路径"));
      }));
      head.add(comp::button(tr("刷新"), [this, panel_id, rel](const std::string&) {
        preview_file(panel_id, rel);
      }, "ghost"));
      body.add(head);
      if (!panel->loaded) {
        body.add(comp::empty_state(tr("加载中…"), "", nullptr));
      } else if (pkind == "image") {
        // The backend hands over a data URI, so the browser paints it with no
        // extra request (and the wasm build has no server to ask).
        H media = el("div", "file-preview-media");
        H img = el("img", "file-preview-img");
        img.attr("src", panel->preview_uri);
        img.attr("alt", folder_basename(rel));
        media.add(img);
        body.add(media);
      } else if (pkind == "binary") {
        std::string sz = panel->preview_size > 1024 * 1024
                             ? itos(static_cast<int>(panel->preview_size / (1024 * 1024))) + " MB"
                             : (panel->preview_size > 1024
                                    ? itos(static_cast<int>(panel->preview_size / 1024)) + " KB"
                                    : itos(static_cast<int>(panel->preview_size)) + " B");
        body.add(comp::empty_state(tr("二进制文件，没有可显示的文字。") + " (" + sz + ")",
                                   "", nullptr));
      } else if (panel->preview.empty()) {
        body.add(comp::empty_state(tr("（空文件）"), "", nullptr));
      } else if (is_md && !panel->preview_source) {
        // Rendered markdown: links open like they do in an answer, and a code
        // block's copy button copies the block (not the whole document).
        H md = el("div", "file-preview-md article");
        md.key("preview-md");
        std::vector<H> blocks = comp::markdown_blocks(
            panel->preview,
            [this](const std::string& t) {
          dom_.copy_text(t);
          toast(tr("已复制"));
        },
            [this](const std::string& href) { open_href(href); });
        for (size_t i = 0; i < blocks.size(); ++i) md.add(blocks[i]);
        body.add(md);
      } else {
        // Line numbers and content share ONE scroll container, so a number can
        // never drift away from its line.
        H box = el("div", "file-preview");
        H pre = el("pre", "file-preview-body");
        // Guess the language from the FILE NAME, not from a fence label: the
        // preview has no language tag to go on. An unknown extension falls back
        // to plain text, which is the right answer for a config or a log.
        if (!lang.empty()) {
          pre.attr("data-lang", lang);
          pre.html(highlight::to_html_cached(panel->preview, lang));
        } else {
          pre.text(panel->preview);
        }
        int nlines = 0;
        for (size_t k = 0; k < panel->preview.size(); ++k) {
          if (panel->preview[k] == '\n') ++nlines;
        }
        if (nlines == 0 || panel->preview[panel->preview.size() - 1] != '\n') ++nlines;
        H gutter = el("div", "file-preview-lines");
        std::string nums;
        for (int n = 1; n <= nlines; ++n) {
          if (n > 1) nums += "\n";
          nums += itos(n);
        }
        gutter.text(nums);
        box.add(gutter);
        box.add(pre);
        body.add(box);
      }
    }
  } else if (kind == "git") {
    // ---- Git panel ----
    // Three states, and they are genuinely different: not a repository (nothing
    // to do), a repository that failed to read (show git's own message), and a
    // repository with a status. Collapsing them into one "no changes" message
    // is how a broken repo looks healthy.
    if (!panel || !panel->git_loaded) {
      body.add(comp::empty_state(tr("读取 Git 状态…"), "", nullptr));
      if (panel && !panel->git_loaded && !st_.active_pid.empty()) load_git(panel->id);
    } else if (!panel->git_repo) {
      body.add(comp::empty_state(
          panel->git_error.empty()
              ? tr("这个项目不是 Git 仓库。")
              : (tr("无法读取 Git 状态：") + panel->git_error),
          "", nullptr));
    } else {
      // --- header: branch / ahead-behind / operation in progress ---
      H head = el("div", "git-head");
      head.add(el("i", "fa fa-code-branch"));
      if (panel->git_detached) {
        head.add(el("span", "git-branch").text(tr("游离 HEAD")));
      } else {
        head.add(el("span", "git-branch").text(
            panel->git_branch.empty() ? tr("（未知分支）") : panel->git_branch));
      }
      if (panel->git_ahead > 0) {
        head.add(el("span", "git-ahead dim").text("\u2191" + itos(panel->git_ahead)));
      }
      if (panel->git_behind > 0) {
        head.add(el("span", "git-behind dim").text("\u2193" + itos(panel->git_behind)));
      }
      head.add(el("span", "grow"));
      head.add(comp::icon_button("\u21bb", tr("刷新"), [this, panel_id](const std::string&) {
        load_git(panel_id);
        load_git_log(panel_id);
        load_git_branches(panel_id);
      }));
      body.add(head);
      if (!panel->git_operation.empty()) {
        H op = el("div", "git-op");
        op.add(el("span", "git-op-name").text(
            tr("进行中的操作：") + panel->git_operation));
        body.add(op);
      }

      // --- view switch: changes / history / branches ---
      // One tab, three views: all three answer "what is the state of this
      // repository", and three side-panel tabs for that would bury the file list.
      {
        H views = el("div", "git-views");
        const char* labels[3] = {"改动", "历史", "分支"};
        const char* keys[3] = {"changes", "log", "branches"};
        for (int k = 0; k < 3; ++k) {
          std::string key = keys[k];
          bool active = panel->git_view == key ||
                        (k == 0 && panel->git_view != "log" && panel->git_view != "branches");
          H b = el("button", active ? "git-view-btn active" : "git-view-btn");
          b.attr("type", "button");
          b.text(tr(labels[k]));
          b.on(EventKind::kClick, [this, panel_id, key](const std::string&) {
            update([&](AppState& s) {
              for (size_t i = 0; i < s.side_tabs.size(); ++i) {
                if (s.side_tabs[i].id == panel_id) s.side_tabs[i].git_view = key;
              }
            });
            if (key == "log") load_git_log(panel_id);
            if (key == "branches") load_git_branches(panel_id);
          });
          views.add(b);
        }
        body.add(views);
      }

      if (panel->git_view == "log") {
        if (!panel->git_log_loaded) {
          body.add(comp::empty_state(tr("读取提交历史…"), "", nullptr));
          load_git_log(panel_id);
        } else if (panel->git_commits.empty()) {
          body.add(comp::empty_state(tr("还没有提交。"), "", nullptr));
        } else {
          H list = el("div", "git-log");
          for (size_t i = 0; i < panel->git_commits.size(); ++i) {
            const SideTab::GitCommit& c = panel->git_commits[i];
            H row = el("div", "git-log-row");
            row.add(el("span", "git-hash").text(c.short_hash));
            row.add(el("span", "git-subject").text(c.subject));
            row.add(el("span", "grow"));
            row.add(el("span", "git-log-meta dim").text(
                c.author + (c.time > 0 ? (" · " + rel_time(c.time)) : "")));
            list.add(row);
          }
          body.add(list);
        }
      } else if (panel->git_view == "branches") {
        if (!panel->git_branches_loaded) {
          body.add(comp::empty_state(tr("读取分支…"), "", nullptr));
          load_git_branches(panel_id);
        } else if (panel->git_branch_rows.empty()) {
          body.add(comp::empty_state(tr("没有分支。"), "", nullptr));
        } else {
          H list = el("div", "git-branches");
          for (size_t i = 0; i < panel->git_branch_rows.size(); ++i) {
            const SideTab::GitBranch& b = panel->git_branch_rows[i];
            H row = el("div", b.current ? "git-branch-row current" : "git-branch-row");
            row.add(el("span", "git-branch-mark").text(b.current ? "\u2713" : ""));
            row.add(el("span", "git-branch-name").text(b.name));
            list.add(row);
          }
          // Switching branches changes files under the user's feet, so it is
          // deliberately not a click on this list; the CLI is one command away.
          body.add(comp::hint(tr("切换分支请在终端执行 git switch。")));
          body.add(list);
        }
      } else {
      // --- changed files: staged group first, then unstaged ---
      // A single list with per-row checkboxes was the alternative; two groups
      // are clearer because "what a commit would record" is the question this
      // panel exists to answer.
      std::vector<size_t> staged_idx, unstaged_idx;
      for (size_t i = 0; i < panel->git_changes.size(); ++i) {
        if (panel->git_changes[i].staged) staged_idx.push_back(i);
        else unstaged_idx.push_back(i);
      }
      if (panel->git_changes.empty()) {
        body.add(comp::empty_state(tr("工作区干净，没有待提交的改动。"), "", nullptr));
      }
      if (!staged_idx.empty()) {
        H sec = el("div", "git-section");
        sec.add(el("div", "git-section-head").text(
            tr("已暂存") + " · " + itos(static_cast<int>(staged_idx.size()))));
        for (size_t k = 0; k < staged_idx.size(); ++k) {
          const SideTab::GitChange& c = panel->git_changes[staged_idx[k]];
          H row = el("div", c.path == panel->git_diff_path && panel->git_diff_staged
                                 ? "git-row open" : "git-row");
          row.add(el("span", "git-code staged").text(
              std::string(1, c.index == ' ' ? 'M' : c.index)));
          std::string shown = c.path;
          if (!c.orig_path.empty()) shown = c.orig_path + " \u2192 " + c.path;
          row.add(el("span", "git-path").text(shown));
          row.on(EventKind::kClick, [this, panel_id, c](const std::string&) {
            load_git_diff(panel_id, c.path, true);
          });
          H acts = el("div", "git-row-acts");
          std::string path = c.path;
          acts.add(comp::icon_button("\u2212", tr("取消暂存"),
                                     [this, panel_id, path](const std::string&) {
            git_stage_paths(panel_id, std::vector<std::string>(1, path), false);
          }));
          row.add(acts);
          sec.add(row);
        }
        body.add(sec);
      }
      if (!unstaged_idx.empty()) {
        H sec = el("div", "git-section");
        H shead = el("div", "git-section-head");
        shead.add(el("span").text(
            tr("未暂存") + " · " + itos(static_cast<int>(unstaged_idx.size()))));
        shead.add(el("span", "grow"));
        shead.add(comp::button(tr("全部暂存"), [this, panel_id](const std::string&) {
          git_stage_all(panel_id);
        }, "ghost"));
        sec.add(shead);
        for (size_t k = 0; k < unstaged_idx.size(); ++k) {
          const SideTab::GitChange& c = panel->git_changes[unstaged_idx[k]];
          H row = el("div", c.path == panel->git_diff_path && !panel->git_diff_staged
                                 ? "git-row open" : "git-row");
          if (c.conflicted) row.cls("conflict");
          row.add(el("span", c.untracked ? "git-code untracked" : "git-code").text(
              std::string(1, c.untracked ? '?' : (c.work == ' ' ? 'M' : c.work))));
          row.add(el("span", "git-path").text(c.path));
          row.on(EventKind::kClick, [this, panel_id, c](const std::string&) {
            load_git_diff(panel_id, c.path, false);
          });
          H acts = el("div", "git-row-acts");
          std::string path = c.path;
          // Discard is destructive and cannot be undone, so it is a separate,
          // clearly-labelled action rather than a hover icon next to stage.
          if (!c.untracked) {
            acts.add(comp::icon_button("\u21ba", tr("撤销改动"),
                                       [this, panel_id, path](const std::string&) {
              git_discard_paths(panel_id, std::vector<std::string>(1, path));
            }));
          }
          acts.add(comp::icon_button("+", tr("暂存"),
                                     [this, panel_id, path](const std::string&) {
            git_stage_paths(panel_id, std::vector<std::string>(1, path), true);
          }));
          row.add(acts);
          sec.add(row);
        }
        body.add(sec);
      }

      // --- diff of the selected file ---
      if (!panel->git_diff_path.empty()) {
        H dh = el("div", "git-diff-head");
        dh.add(el("span", "git-diff-path").text(panel->git_diff_path));
        dh.add(el("span", "grow"));
        dh.add(el("span", "git-diff-side dim").text(
            panel->git_diff_staged ? tr("已暂存") : tr("工作区")));
        // "Before" view: the committed content of the same file. A diff tells
        // you what changed; reading a change often needs the whole old version.
        {
          std::string p = panel->git_diff_path;
          bool showing = panel->git_show_head;
          dh.add(comp::icon_button(showing ? "\u25c0" : "\u2261",
                                   showing ? tr("只看改动") : tr("对照 HEAD"),
                                   [this, panel_id, p, showing](const std::string&) {
            if (showing) {
              update([&](AppState& s) {
                for (size_t i = 0; i < s.side_tabs.size(); ++i) {
                  if (s.side_tabs[i].id == panel_id) {
                    s.side_tabs[i].git_show_head = false;
                    s.side_tabs[i].git_head_text.clear();
                  }
                }
              });
              return;
            }
            load_git_head(panel_id, p);
          }));
        }
        dh.add(comp::icon_button("\u2715", tr("关闭"), [this, panel_id](const std::string&) {
          update([&](AppState& s) {
            for (size_t i = 0; i < s.side_tabs.size(); ++i) {
              if (s.side_tabs[i].id == panel_id) {
                s.side_tabs[i].git_diff_path.clear();
                s.side_tabs[i].git_diff_text.clear();
                s.side_tabs[i].git_show_head = false;
                s.side_tabs[i].git_head_text.clear();
              }
            }
          });
        }));
        body.add(dh);
        if (panel->git_show_head) {
          if (!panel->git_head_exists) {
            body.add(comp::hint(tr("HEAD 里没有这个文件（新增文件）。")));
          } else {
            H pre = el("pre", "git-head-pre");
            pre.html(highlight::to_html_cached(
                panel->git_head_text, highlight::lang_for_path(panel->git_diff_path)));
            body.add(pre);
          }
        }
        if (!panel->git_diff_error.empty()) {
          body.add(comp::hint(tr("无法读取 diff：") + panel->git_diff_error));
        } else if (panel->git_diff_text.empty()) {
          body.add(comp::hint(tr("（这个文件没有差异）")));
        } else {
          H pre = el("pre", "git-diff");
          pre.html(highlight::to_html_cached(panel->git_diff_text, "diff"));
          body.add(pre);
          if (panel->git_diff_truncated) {
            body.add(comp::hint(tr("diff 过长，只显示前一部分。")));
          }
        }
      }

      // --- commit box ---
      // Only shown when something is staged: committing nothing is an error, and
      // offering the button anyway invites the click that produces it.
      if (!staged_idx.empty()) {
        H cbox = el("div", "git-commit");
        H ta = comp::textarea(panel->git_message, tr("提交信息"),
                              [this, panel_id](const std::string& v) {
          update([&](AppState& s) {
            for (size_t i = 0; i < s.side_tabs.size(); ++i) {
              if (s.side_tabs[i].id == panel_id) s.side_tabs[i].git_message = v;
            }
          });
        },
                              [this, panel_id](const std::string&) {
          std::string msg;
          for (size_t i = 0; i < st_.side_tabs.size(); ++i) {
            if (st_.side_tabs[i].id == panel_id) msg = st_.side_tabs[i].git_message;
          }
          git_commit(panel_id, msg, false);
        });
        ta.key("git-message:" + panel_id);
        cbox.add(ta);
        H acts = el("div", "git-commit-acts");
        acts.add(comp::button(tr("提交"), [this, panel_id](const std::string&) {
          std::string msg;
          for (size_t i = 0; i < st_.side_tabs.size(); ++i) {
            if (st_.side_tabs[i].id == panel_id) msg = st_.side_tabs[i].git_message;
          }
          git_commit(panel_id, msg, false);
        }, "primary"));
        cbox.add(acts);
        body.add(cbox);
      }
      }  // end of the "changes" view
    }
  } else if (kind == "workflow") {
    // ---- 工作流：模型规划 → 用户允许 → 这里看进度 ----
    // This panel is NOT a launcher. A workflow is planned by the model (the
    // `workflow_plan` tool), waits for the user's 允许, and then runs; the panel's
    // job is to show the PLAN before it runs and the PROGRESS while it does.
    if (!st_.workflow_runs_loaded) {
      body.add(comp::empty_state(tr("读取工作流…"), "", nullptr));
      load_workflows(active_sid());
    } else {
      std::vector<AppState::WorkflowRunRow> proposed;
      std::vector<AppState::WorkflowRunRow> active;
      for (size_t i = 0; i < st_.workflow_runs.size(); ++i) {
        if (st_.workflow_runs[i].state == "proposed") proposed.push_back(st_.workflow_runs[i]);
        else active.push_back(st_.workflow_runs[i]);
      }
      if (proposed.empty() && active.empty()) {
        body.add(comp::empty_state(
            tr("还没有工作流。模型规划多步任务时会在这里等你允许。"), "", nullptr));
      }
      // ---- 待允许：the plan, with the two buttons that matter ----
      for (size_t i = 0; i < proposed.size(); ++i) {
        AppState::WorkflowRunRow run = proposed[i];
        H card = el("div", "wf-run proposed");
        H head = el("div", "wf-run-head");
        head.add(el("span", "wf-dot wait"));
        head.add(el("span", "wf-run-name").text(run.name));
        head.add(el("span", "grow"));
        head.add(el("span", "wf-state dim").text(tr("待允许")));
        card.add(head);
        body.add(el("div", "wf-plan-note").text(
            tr("模型规划了 " + itos(static_cast<int>(run.steps.size())) + " 步，允许后开始执行").c_str()));
        for (size_t k = 0; k < run.steps.size(); ++k) {
          H row = el("div", "wf-step pending");
          row.add(el("span", "wf-step-state").text(itos(static_cast<int>(k + 1)) + "."));
          row.add(el("span", "wf-step-name").text(run.steps[k].name));
          card.add(row);
        }
        H acts = el("div", "wf-acts");
        std::string run_id = run.id;
        acts.add(comp::button(tr("允许"), [this, run_id](const std::string&) {
          call_async("workflow.approve", Json{{"runId", run_id}},
                     [this](const BackendResult& r) {
            if (!r.ok) {
              toast(tr("启动失败：") + r.message);
              return;
            }
            toast(tr("已允许，开始执行"));
            load_workflows(active_sid());
          });
        }, "primary"));
        acts.add(comp::button(tr("拒绝"), [this, run_id](const std::string&) {
          call_async("workflow.reject", Json{{"runId", run_id}},
                     [this](const BackendResult& r) {
            if (!r.ok) {
              toast(tr("取消失败：") + r.message);
              return;
            }
            load_workflows(active_sid());
          });
        }, "ghost"));
        card.add(acts);
        body.add(card);
      }
      // ---- 运行中 / 历史：the progress ----
      for (size_t i = 0; i < active.size(); ++i) {
        AppState::WorkflowRunRow run = active[i];
        H card = el("div", "wf-run");
        H head = el("div", "wf-run-head");
        std::string state_cls = run.state == "done" ? "ok"
                                : run.state == "failed" ? "err"
                                : run.state == "rejected" ? "err"
                                                          : "run";
        head.add(el("span", "wf-dot " + state_cls));
        head.add(el("span", "wf-run-name").text(run.name));
        head.add(el("span", "grow"));
        std::string state_text = run.state == "done" ? tr("完成")
                                 : run.state == "failed" ? tr("失败")
                                 : run.state == "rejected" ? tr("已拒绝")
                                                           : tr("运行中");
        head.add(el("span", "wf-state dim").text(state_text));
        card.add(head);
        for (size_t k = 0; k < run.steps.size(); ++k) {
          const AppState::WorkflowStepRow& st = run.steps[k];
          H row = el("div", "wf-step " + st.state);
          row.add(el("span", "wf-step-state").text(
              st.state == "done" ? "\u2713" : st.state == "failed" ? "\u2717"
                                    : st.state == "running" ? "\u25cf" : "\u25cb"));
          row.add(el("span", "wf-step-name").text(st.name));
          if (st.attempts > 0) {
            row.add(el("span", "wf-attempts dim").text(
                tr("第 ") + itos(st.attempts) + tr(" 次")));
          }
          if (!st.error.empty()) row.add(el("span", "wf-error dim").text(st.error));
          H acts = el("div", "wf-step-acts");
          if (st.state == "failed") {
            std::string run_id = run.id, step_id = st.id;
            acts.add(comp::icon_button("\u21bb", tr("重试"), [this, run_id, step_id](const std::string&) {
              call_async("workflow.retryStep", Json{{"runId", run_id}, {"stepId", step_id}},
                         [this](const BackendResult& r) {
                if (!r.ok) toast(tr("重试失败：") + r.message);
                load_workflows(active_sid());
              });
            }));
            acts.add(comp::icon_button("\u21b7", tr("跳过"), [this, run_id, step_id](const std::string&) {
              call_async("workflow.skipStep", Json{{"runId", run_id}, {"stepId", step_id}},
                         [this](const BackendResult& r) {
                if (!r.ok) toast(tr("跳过失败：") + r.message);
                load_workflows(active_sid());
              });
            }));
          }
          if (st.state == "running") {
            std::string run_id = run.id, step_id = st.id;
            acts.add(comp::icon_button("comment-dots", tr("引导"), [this, run_id, step_id](const std::string&) {
              call_async("workflow.steer", Json{{"runId", run_id}, {"stepId", step_id},
                                                {"text", "继续"}},
                         [this](const BackendResult& r) {
                toast(r.ok ? tr("已发送引导") : (tr("引导失败：") + r.message));
              });
            }));
          }
          row.add(acts);
          card.add(row);
        }
        body.add(card);
      }
    }
  } else if (kind == "ops") {
    // systemOps: a live log while the panel is open (refresh_session_ops runs on
    // pump's 2 s tick - it used to be fetched once, when the session opened).
    if (st_.session_ops.empty()) {
      body.add(comp::empty_state(tr("暂无操作记录（systemOps）。"), "", nullptr));
    }
    for (size_t i = st_.session_ops.size(); i-- > 0;) {
      H row = el("div", "op-row");
      row.add(el("span", "op-name").text(st_.session_ops[i].op));
      row.add(el("span", "op-detail dim").text(st_.session_ops[i].detail));
      body.add(row);
    }
  } else if (kind == "calls") {
    // The call log IS the transcript's tool blocks - no separate fetch, and no
    // way for the two to disagree. (`session_calls` was a field nothing ever
    // filled, so this panel said "暂无工具调用记录" even during a busy turn.)
    int shown = 0;
    for (size_t i = st_.messages.size(); i-- > 0;) {
      const comp::ChatMsg& m = st_.messages[i];
      for (size_t k = 0; k < m.tools.size(); ++k) {
        const comp::ToolBlock& tb = m.tools[k];
        if (tb.name.empty()) continue;
        H row = el("div", "call-row");
        std::string cls = "call-ico ";
        cls += tb.running ? "run" : (tb.ok ? "ok" : "err");
        row.add(el("span", cls).text(tb.running ? "\u25cb" : (tb.ok ? "\u2713" : "\u2717")));
        row.add(el("span", "call-name").text(tb.name));
        row.add(el("span", "call-args dim").text(tb.summary));
        body.add(row);
        ++shown;
      }
    }
    if (shown == 0) {
      body.add(comp::empty_state(tr("暂无工具调用记录。"), "", nullptr));
    }
  } else {
    body.add(comp::empty_state(tr("面板内容"), "", nullptr));
  }
  content.add(body);
  side.add(content);
  return side.get();
}

// Bottom bar: terminal. Left-right split: left is the screen of the selected
// terminal ("所有终端" lists every stream as text), right is a vertical tab strip
// whose first entry is always 所有终端, followed by one tab per terminal and a
// 新增 entry. The title row toggles the bar; the strip on the TOP edge drags
// the height.
//
// A terminal is a GRID, not a text box: the engine (fs_vt, backend side) parses
// the VT stream into styled cells and this draws them, with the keys going back
// through the DOM adapter's key-input binding. That is why there is no <input>
// here - a real terminal cannot be driven through one (Ctrl+C is not 'c').
//
// 新增 creates a terminal in one click (the shell comes from settings; the name
// is edited on the tab afterwards), and model-started terminals appear in the
// same strip.
VNodePtr UiApp::build_terminal_drawer() {
  H drawer = el("div", st_.terminal_open ? "terminal-bar open" : "terminal-bar");
  drawer.key("term-panel");
  if (st_.terminal_open) {
    drawer.style("height", itos(st_.term_height) + "px");
    // Declared here, and the token changes with the OPEN state so the framework
    // replays it on the existing node - a keyed node is patched, not recreated,
    // so the class alone would only ever animate the first time.
    drawer.anim(anim::kDrawer).anim_key("open");
  } else {
    drawer.anim(anim::kDrawer).anim_key("closed");
  }

  // top edge: drag handle (the whole bar is a flex column, so this is the very
  // first child and sits above the title row). Only while open - a collapsed
  // bar has no height to drag.
  if (st_.terminal_open) {
    H grip = el("div", "td-resize");
    grip.key("term-splitter");
    grip.attr("title", tr("拖拽调整终端高度"));
    drawer.add(grip);
  }

  // The WHOLE title row toggles the drawer.
  //
  // The handler used to sit on `td-head` and swallowed every control inside it
  // (pressing 排序 also closed the drawer), so it was narrowed to a
  // `td-head-toggle` child - which then collapsed to the caret + title text and
  // left the rest of the bar dead ("依旧只有 label 而不是整个栏可点击"). 排序 now
  // lives in the filter strip, so there is nothing left in the header to
  // swallow: the handler goes back on the row itself.
  H head = el("div", "td-head");
  H head_toggle = el("div", "td-head-toggle");
  head.on(EventKind::kClick, [this](const std::string&) {
    bool opening = !st_.terminal_open;
    update([&](AppState& s) {
      s.terminal_open = opening;
      if (!opening) {
        // Closed drawer: the full grid JSON (up to 1200 rows with runs) is no
        // longer displayed. Re-fetch it on open instead of keeping every opened
        // terminal's screen in RAM for the session lifetime.
        std::map<std::string, Json>().swap(s.term_grids);
      }
    });
    // The list is already loaded (load_session fetches it), so opening only has
    // to fetch the SCREEN of the selected terminal. Re-listing here made the
    // first click wait a round trip and briefly show an empty strip.
    if (opening && !active_sid().empty() && st_.term_tab != "all") {
      load_terminal_grid(st_.term_tab);
    }
  });
  head_toggle.key("term-head-toggle");
  head_toggle.add(
      el("span", "td-caret").text(st_.terminal_open ? "\u25be" : "\u25b8"));
  head_toggle.add(el("span", "td-title").text(tr("终端")));
  if (!st_.terminals.empty()) {
    int running = 0;
    for (size_t i = 0; i < st_.terminals.size(); ++i) {
      if (st_.terminals[i].status == "running") ++running;
    }
    head_toggle.add(comp::badge(itos(running) + "/" +
                                itos(static_cast<int>(st_.terminals.size()))));
  }
  head.add(head_toggle);
  drawer.add(head);

  if (!st_.terminal_open) return drawer.get();

  H body = el("div", "td-body");

  // ---- left: the selected terminal's screen (or the aggregate overview) ----
  H left = el("div", "td-left");
  if (st_.term_tab == "all") {
    // Overview: one card per terminal showing its LAST FEW LINES (a full screen
    // per terminal would make the list unusable once there are several) and,
    // when clicked, jumping to that terminal. Nothing here is a dead end.
    // The filter strip is a SIBLING of the scrolling list, not a child.
    //
    // It used to live inside `.td-all` (the overflow:auto container) with
    // `position: sticky`. Sticky does not work reliably inside a flex column
    // scroller, so the input scrolled away with the cards - "输入框会一同滚动".
    // Taking it out of the scroller makes it structurally fixed.
    H wrap = el("div", "td-all-wrap");
    wrap.add(build_terminal_toolbar());
    H list = el("div", "td-all");
    wrap.add(list);
    std::vector<const TermItem*> shown = filtered_terminals();
    if (!st_.term_filter.empty() && shown.empty()) {
      list.add(comp::empty_state(tr("无匹配终端"), "", nullptr));
    }
    for (size_t i = 0; i < shown.size(); ++i) {
      const TermItem& t = *shown[i];
      std::string tid = t.tid;
      bool closed = term_tab_closed(tid);
      H item = el("div", closed ? "td-all-item closed" : "td-all-item");
      // Clicking a card opens it: for a closed terminal that means bringing its
      // tab back, so the overview IS the way to reopen one (no separate entry).
      item.on(EventKind::kClick, [this, tid, closed](const std::string&) {
        if (closed) reopen_terminal_tab(tid);
        update([&](AppState& s) { s.term_tab = tid; });
        term_focus_pending_ = true;
        load_terminal_grid(tid);
      });
      H ih = el("div", "td-all-head");
      ih.add(el("span", t.status == "running" ? "term-dot running" : "term-dot")
                 .text("●"));
      ih.add(el("span", "td-all-name").text("#" + term_display_no(tid) + " " +
                                            term_display_name(t)));
      ih.add(el("span", "grow"));
      // three states, and the tab one matters: a closed terminal keeps running,
      // so "running" alone would not tell you why it has no tab
      std::string state = closed ? tr("标签已关闭")
                                 : (t.status == "running"
                                        ? (t.timed_out ? tr("超时·后台")
                                                       : tr("运行中"))
                                        : (t.timed_out ? tr("超时退出")
                                                       : tr("已退出")));
      ih.add(el("span", "dim").text(state));
      item.add(ih);
      H pre = el("pre", "td-all-out");
      std::map<std::string, Json>::const_iterator gi = st_.term_grids.find(tid);
      std::string text;
      if (gi != st_.term_grids.end()) {
        text = term_grid_tail(gi->second, 5);
      } else {
        std::map<std::string, std::string>::const_iterator it =
            st_.term_outputs.find(tid);
        if (it != st_.term_outputs.end()) text = it->second;
      }
      pre.text(text.empty() ? tr("暂无输出") : text);
      item.add(pre);
      list.add(item);
    }
    if (st_.term_has_more) {
      int64_t cursor = 0;
      for (size_t i = 0; i < st_.terminals.size(); ++i) {
        int64_t started = st_.terminals[i].started_at;
        if (started <= 0) continue;
        if (cursor == 0 ||
            (st_.term_newest_first ? started < cursor : started > cursor)) {
          cursor = started;
        }
      }
      std::string sid = active_sid();
      list.add(comp::button(
          st_.term_loading_more ? tr("加载中…") : tr("加载更多终端"),
          [this, sid, cursor](const std::string&) {
        if (cursor > 0 && !st_.term_loading_more) {
          load_terminals(sid, cursor, true);
        }
      }, "ghost"));
    }
    if (st_.terminals.empty()) {
      list.add(comp::empty_state(tr("点「新增」启动一个终端"), "", nullptr));
    }
    left.add(wrap);
  } else {
    // The terminal surface: focusable, gets raw keys, draws the cell grid, and
    // SCROLLS - a terminal you cannot scroll back through cannot show you what
    // just went past, which is most of what you scroll for. The grid reply
    // includes history above the live screen (backend side), so this is a plain
    // scroll container over history + screen.
    H screen = el("div", "term-screen");
    screen.key("term-screen");   // stable key: the key binding must survive
    screen.attr("tabindex", "0");
    // The rows are keyed by terminal: switching terminals then swaps the subtree
    // (recreating it, so the entry animation fires) instead of patching text
    // into rows that happen to have the same position. That was why switching to
    // a terminal with MORE lines animated and switching to one with fewer did
    // not - the rows were reused, so nothing was ever created.
    H lines_box = el("div", "ts-lines");
    lines_box.key("term-lines:" + st_.term_tab);
    // The BLOCK animates (a fade), not each row: rows are text on a grid, and a
    // per-row translate made a one-line terminal wobble its single line upward.
    lines_box.anim(anim::kFade);
    const Json* grid = nullptr;
    std::map<std::string, Json>::const_iterator gi = st_.term_grids.find(st_.term_tab);
    if (gi != st_.term_grids.end()) grid = &gi->second;
    if (grid && grid->is_object()) {
      const Json& lines = (*grid)["lines"];
      bool cursor_visible = jsonutil::get<bool>(*grid, "cursorVisible", false);
      int cx = static_cast<int>(jsonutil::get_int(*grid, "cursorX", 0));
      int cy = static_cast<int>(jsonutil::get_int(*grid, "cursorY", 0));
      int from = static_cast<int>(jsonutil::get_int(*grid, "from", 0));
      int scrollback = static_cast<int>(jsonutil::get_int(*grid, "scrollback", 0));
      // the cursor's line in the combined buffer, then its index in `lines`
      int cursor_line = scrollback + cy - from;
      if (lines.is_array()) {
        // A terminal screen is always rows x cols: a fresh terminal has ONE line
        // of output and 23 blank ones. Drawing all of them made the surface
        // taller than its box, so a one-line terminal had a scrollbar. Trailing
        // blank rows are not content - drop them, but never the row the cursor
        // is on (the cursor must stay visible even on an empty screen).
        size_t last = lines.size();
        while (last > 0) {
          const Json& runs = lines[last - 1];
          bool blank = true;
          if (runs.is_array()) {
            for (size_t k = 0; k < runs.size(); ++k) {
              if (!jsonutil::get<std::string>(runs[k], "t", "").empty()) {
                blank = false;
                break;
              }
            }
          }
          if (!blank) break;
          if (cursor_visible && static_cast<int>(last - 1) == cursor_line) break;
          --last;
        }
        if (last == 0) last = 1;  // an empty screen still shows its cursor row
        // ONE innerHTML node for the whole grid. Building a VNode (plus a row
        // div, one span per style run and the cursor div) for every line made a
        // 1200-row terminal tens of thousands of VNodes/DOM nodes - the single
        // largest per-task memory jump. The text is escaped; all styling comes
        // from the generated attributes below.
        std::string html;
        html.reserve(last * 96);
        for (size_t y = 0; y < last; ++y) {
          html += "<div class=\"ts-row\" style=\"height:1.28em\">";
          const Json& runs = lines[y];
          if (runs.is_array()) {
            for (size_t k = 0; k < runs.size(); ++k) {
              const Json& run = runs[k];
              std::string text = jsonutil::get<std::string>(run, "t", "");
              if (text.empty()) continue;
              int x = static_cast<int>(jsonutil::get_int(run, "x", 0));
              int32_t fg = static_cast<int32_t>(jsonutil::get_int(run, "fg", -1));
              int32_t bg = static_cast<int32_t>(jsonutil::get_int(run, "bg", -1));
              int attr = static_cast<int>(jsonutil::get_int(run, "a", 0));
              std::string st = "left:" + itos(x) + "ch;";
              if (fg >= 0) st += "color:" + color_css(fg) + ";";
              if (bg >= 0) st += "background:" + color_css(bg) + ";";
              if (attr & 1) st += "font-weight:600;";
              if (attr & 2) st += "opacity:.72;";
              if (attr & 4) st += "font-style:italic;";
              if (attr & 8) st += "text-decoration:underline;";
              if (attr & 32) st += "filter:invert(1);";
              if (attr & 64) st += "text-decoration:line-through;";
              html += "<span class=\"ts-run\" style=\"" + st + "\">" +
                      highlight::escape_html(text) + "</span>";
            }
          }
          // The cursor lives INSIDE its own row. Positioning it as a sibling of
          // the rows (absolute, top: Nem) drifts: the row height is 1.28em while
          // `em` in the offset is the font size, and the panel's padding is not
          // part of either. Inside the row it inherits the row's box, so it
          // lines up by construction.
          if (cursor_visible && static_cast<int>(y) == cursor_line) {
            html += "<div class=\"ts-cursor\" style=\"left:" + itos(cx) + "ch\"></div>";
          }
          html += "</div>";
        }
        lines_box.html(html);
      }
    } else {
      lines_box.add(el("div", "ts-empty").text(tr("（暂无输出）")));
    }
    screen.add(lines_box);
    left.add(screen);
  }
  body.add(left);

  // ---- right: vertical tab strip ----
  // Every entry is KEYED. Unkeyed list items are matched positionally by the
  // diff, so removing one tab made its DOM node get reused for the next item -
  // and the click that was still propagating then landed on a DIFFERENT
  // element's handler. That is what made closing the last terminal instantly
  // spawn a new one (the click reached the 新增 entry after the diff had
  // recycled the node into it).
  H side = el("div", "td-tabs");
  // fixed first entry: aggregate view
  H all_tab = el("div", st_.term_tab == "all" ? "td-tab active" : "td-tab");
  all_tab.key("term-tab:all");
  all_tab.on(EventKind::kClick, [this](const std::string&) {
    update([&](AppState& s) { s.term_tab = "all"; });
  });
  all_tab.add(el("i", "fa fa-terminal"));
  all_tab.add(el("span", "td-tab-name").text(tr("所有终端")));
  side.add(all_tab);
  // The strip lists every terminal that has a TAB, in the user's own order
  // (ordered_terminals). A closed terminal is not a tab - it is a row in the
  // overview list (it keeps running; closing only removes the tab), which is
  // where you find it again. The filter belongs to the overview page: applying
  // it here would hide the tab of a terminal you just created whose name does
  // not match.
  std::vector<const TermItem*> strip = ordered_terminals();
  for (size_t i = 0; i < strip.size(); ++i) {
    const TermItem& t = *strip[i];
    std::string tid = t.tid;
    if (term_tab_closed(tid)) continue;
    // A model `terminal_exec` record is meaningful in 所有终端 but is not a tab
    // the user asked for. load_terminals() collects those tids in term_hidden;
    // the strip must honour it (opening the row clears the mark), otherwise a
    // session with 100 command records opens 100 tabs on the right.
    bool hidden = false;
    for (size_t h = 0; h < st_.term_hidden.size(); ++h) {
      if (st_.term_hidden[h] == tid) { hidden = true; break; }
    }
    if (hidden) continue;
    if (st_.term_renaming == tid) {
      // renaming in place: the terminal keeps running, only the label changes.
      // Losing focus commits (the same as Enter) - a rename field that keeps
      // eating keystrokes after you click elsewhere is a trap.
      H form = el("div", "td-tab td-tab-rename");
      form.key("term-tab:" + tid);
      H inp = comp::text_input(st_.term_rename_text, term_display_name(t),
                               [this](const std::string& v) { st_.term_rename_text = v; },
                               [this, tid](const std::string&) {
        rename_terminal(tid, st_.term_rename_text);
      });
      inp.key("term-rename-input");
      inp.on(EventKind::kBlur, [this, tid](const std::string&) {
        if (st_.term_renaming != tid) return;  // already committed
        rename_terminal(tid, st_.term_rename_text);
      });
      form.add(inp);
      side.add(form);
      continue;
    }
    H tb = el("div", t.tid == st_.term_tab ? "td-tab active" : "td-tab");
    tb.key("term-tab:" + tid);
    tb.on(EventKind::kClick, [this, tid](const std::string&) {
      update([&](AppState& s) { s.term_tab = tid; });
      term_focus_pending_ = true;  // switching to a terminal focuses it
      load_terminal_grid(tid);
    });
    tb.add(el("span", t.status == "running" ? "term-dot running" : "term-dot").text("●"));
    tb.add(el("span", "td-tab-name").text("#" + term_display_no(t.tid) + " " +
                                          term_display_name(t)));
    // rename (the name is cosmetic; the shell keeps running)
    tb.add(comp::icon_button("\u270e", tr("重命名"), [this, tid](const std::string&) {
      update([&](AppState& s) {
        s.term_renaming = tid;
        s.term_rename_text.clear();
      });
    }));
    // close the TAB without ending the terminal (the model may still be using
    // it); 停止 is the one that actually kills it
    tb.add(comp::icon_button("\u00d7", tr("关闭标签（终端继续运行）"),
                             [this, tid](const std::string&) {
      close_terminal_tab(tid);
    }));
    // 停止 ends the process (there is deliberately no "clear")
    tb.add(comp::icon_button("\u25a0", tr("停止"), [this, tid](const std::string&) {
      call_async("terminal.kill", Json{{"tid", tid}}, [this, tid](const BackendResult&) {
        update([&](AppState& s) {
          for (size_t k = 0; k < s.terminals.size(); ++k) {
            if (s.terminals[k].tid == tid) s.terminals[k].status = "exited";
          }
        });
      });
    }));
    // Encoding: a Windows shell emitting GBK is mojibake under UTF-8 decoding.
    // terminal.show carries the current value, so the control reflects reality
    // instead of remembering what was last clicked.
    tb.add(comp::icon_button("language", tr("编码"),
                             [this, tid](const std::string&) {
      call_async("terminal.show", Json{{"tid", tid}},
                 [this, tid](const BackendResult& r) {
        std::string cur = r.ok ? jsonutil::get<std::string>(r.data, "encoding", "") : "";
        // Cycle system-default -> UTF-8 -> GBK. A select inside a tab strip is
        // not usable; three states are cheap to cycle.
        std::string next = cur.empty() ? "UTF-8" : (cur == "UTF-8" ? "GBK" : "");
        call_async("terminal.setEncoding", Json{{"tid", tid}, {"enc", next}},
                   [this, next](const BackendResult& r2) {
          toast(r2.ok ? (tr("编码：") + (next.empty() ? tr("系统默认") : next))
                      : (tr("设置失败：") + r2.message));
        });
      });
    }));
    side.add(tb);
  }
  // 新增: one click. The shell comes from settings (that is what "a terminal"
  // means here) and the name is edited on the tab afterwards, so there is
  // nothing to fill in. Keyed like the rest of the strip (see above).
  H add = el("div", "td-tab td-tab-add");
  add.key("term-tab:add");
  add.on(EventKind::kClick, [this](const std::string&) {
    start_terminal("", "");
  });
  add.add(el("i", "fa fa-plus"));
  add.add(el("span", "td-tab-name").text(tr("新增")));
  side.add(add);
  // Paging belongs to the LIST, but the overview page was the only place it
  // rendered: on a terminal tab you could not ask for the next page at all, and
  // a session with more than one page of terminals looked permanently truncated.
  // The strip is always visible, so the control lives there too.
  if (st_.term_has_more) {
    int64_t cursor = 0;
    for (size_t i = 0; i < st_.terminals.size(); ++i) {
      int64_t started = st_.terminals[i].started_at;
      if (started <= 0) continue;
      if (cursor == 0 ||
          (st_.term_newest_first ? started < cursor : started > cursor)) {
        cursor = started;
      }
    }
    std::string sid = active_sid();
    H more = el("div", "td-tab td-tab-more");
    more.key("term-tab:more");
    more.on(EventKind::kClick, [this, sid, cursor](const std::string&) {
      if (cursor > 0 && !st_.term_loading_more) load_terminals(sid, cursor, true);
    });
    more.add(el("i", st_.term_loading_more ? "fa fa-circle-notch fa-spin"
                                           : "fa fa-ellipsis"));
    more.add(el("span", "td-tab-name").text(
        st_.term_loading_more ? tr("加载中…") : tr("加载更多")));
    side.add(more);
  }
  body.add(side);
  drawer.add(body);
  return drawer.get();
}

// ===========================================================================
// Settings
// ===========================================================================
//
// Navigation is keyed by section (string), so the highlighted item and the
// rendered body can never drift apart. Sections map to real backend settings
// keys (settings_store.hpp) with loaders for the dynamic ones.

namespace {
struct SettingsItem {
  const char* group;
  const char* key;
  const char* title;
};
const SettingsItem kSettingsNav[] = {
    {"通用", "general", "常规"},
    {"通用", "appearance", "外观"},
    // 浏览器控制: removed. Nothing drives a browser yet (no driver, no tools that
    // use one), so every switch on that page was inert.
    {"通用", "computer", "截图"},
    {"模型", "providers", "供应商"},
    {"模型", "session_defaults", "会话默认"},
    {"模型", "model_prefs", "模型偏好"},
    {"模型", "subagents", "子代理"},
    // MCP 与 Skill 分开：两者都是"可能有大量条目"的列表，各自的探测/导入/
    // 新建流程也不一样，塞在一页里只会让两边都挤。
    {"模型", "mcp", "MCP"},
    {"模型", "skills", "Skill"},
    {"模型", "memory", "长期记忆"},
    {"权限", "network", "网络"},
    {"权限", "webserver", "Web 服务"},
    {"权限", "terminal", "终端"},
    {"权限", "files", "文件"},
    {"权限", "environment", "环境"},
    {"其他", "shortcuts", "快捷键"},
    {"其他", "about", "关于"},
};
const size_t kSettingsNavCount =
    sizeof(kSettingsNav) / sizeof(kSettingsNav[0]);

// Read a boolean setting from the cached section values (default when absent).
bool sv_bool(const Json& vals, const std::string& key, bool def) {
  if (!vals.is_object() || !vals.contains(key)) return def;
  const Json& v = vals[key];
  if (v.is_boolean()) return v.get<bool>();
  if (v.is_object() && v.contains("value") && v["value"].is_boolean()) {
    return v["value"].get<bool>();
  }
  return def;
}

int sv_int(const Json& vals, const std::string& key, int def) {
  if (!vals.is_object() || !vals.contains(key)) return def;
  const Json& v = vals[key];
  if (v.is_number()) return static_cast<int>(v.get<int64_t>());
  if (v.is_object() && v.contains("value") && v["value"].is_number()) {
    return static_cast<int>(v["value"].get<int64_t>());
  }
  return def;
}

// settings values arrive either bare or wrapped as {value, source}; return the
// inner value object for map-typed settings (empty object when absent).
Json sv_obj(const Json& vals, const std::string& key) {
  if (!vals.is_object() || !vals.contains(key)) return Json::object();
  const Json& v = vals[key];
  if (v.is_object() && v.contains("value") && v["value"].is_object()) return v["value"];
  return v.is_object() ? v : Json::object();
}

// read a string[] setting as one-newline-per-item text (textarea draft)
std::string join_lines(const Json& vals, const std::string& key) {
  if (!vals.is_object() || !vals.contains(key)) return "";
  const Json& v = vals[key];
  const Json* arr = &v;
  if (v.is_object() && v.contains("value")) arr = &v["value"];
  if (!arr->is_array()) return "";
  std::string out;
  for (size_t i = 0; i < arr->size(); ++i) {
    if (!(*arr)[i].is_string()) continue;
    if (!out.empty()) out += "\n";
    out += (*arr)[i].get<std::string>();
  }
  return out;
}

}  // namespace

void UiApp::set_setting(const std::string& key, const Json& value,
                        std::function<void()> after) {
  update([&](AppState& s) {
    if (!s.settings_values.is_object()) s.settings_values = Json::object();
    Json entry = Json::object();
    entry["value"] = value;
    entry["source"] = "global";
    s.settings_values[key] = entry;
  });
  // 界面语言是 UI 进程内的状态：写盘的同时立即生效，不用等重启
  if (key == "ui.language" && value.is_string()) {
    i18n::set_lang(i18n::lang_from_setting(value.get<std::string>()));
  }
  // re-derive the cached views (long_memory / env_vars / cli_tools / history)
  // so a settings write reflects immediately without a full dump round-trip
  apply_settings(st_.settings_values);
  render();
  call_async("settings.set", Json{{"key", key}, {"value", value}},
             [after](const BackendResult& r) {
    // Run only after the write was accepted: a status read issued before it
    // sees the old listener, which is what made a changed setting look ignored.
    if (r.ok && after) after();
  });
}

void UiApp::apply_settings(const Json& values) {
  // also usable for the settings.dump shape: {"global": {...}}
  if (values.is_object() && values.contains("global") &&
      values["global"].is_object()) {
    st_.settings_values = values["global"];
  } else if (values.is_object()) {
    st_.settings_values = values;
  }
  apply_saved_tab_order();
  // Project-level "ignore global settings" is a property of the DUMP, not a
  // global key: store it where the files page reads it so the toggle reflects
  // the real state instead of always starting unchecked.
  if (values.is_object() && values.contains("ignoreGlobal") &&
      values["ignoreGlobal"].is_boolean()) {
    st_.settings_values["settings.ignoreGlobal"] =
        Json{{"value", values["ignoreGlobal"].get<bool>()}};
  }
  // thinking language is host-side too
  std::string lang = sv_str(st_.settings_values, "model.thinkingLang", "");
  if (!lang.empty()) st_.thinking_lang = lang;
  // 工作偏好：两个轴的当前值（默认：一步步做 + 及时汇报）
  {
    std::string wd = sv_str(st_.settings_values, "work.delegation", "");
    st_.pref_delegation =
        (wd == "none" || wd == "parallel" || wd == "step") ? wd : "step";
    std::string wc = sv_str(st_.settings_values, "work.cadence", "");
    st_.pref_cadence = (wc == "long" || wc == "report") ? wc : "report";
    std::string wds = sv_str(st_.settings_values, "work.design", "");
    st_.pref_design = (wds == "user" || wds == "model") ? wds : "model";
  }
  // ui.language drives this process's own i18n table (the backend persists it
  // and pushes it back on every dump, so a reload keeps the choice)
  {
    std::string ui_lang = sv_str(st_.settings_values, "ui.language", "");
    if (!ui_lang.empty()) {
      st_.ui_lang = ui_lang;
      i18n::set_lang(i18n::lang_from_setting(ui_lang));
    }
  }
  // Compaction: only the water-level threshold is a knob. It triggers a FULL
  // compression; short view is reserved for a too-small model window.
  st_.history_compress_at =
      std::to_string(sv_int(st_.settings_values, "history.compressAtPct", 80));
  // file black/white lists: stored as arrays; join for the textarea draft
  st_.file_blacklist_text = join_lines(st_.settings_values, "permissions.files.blacklist");
  st_.file_whitelist_text = join_lines(st_.settings_values, "permissions.files.whitelist");
  // long memory / env / cli maps (values may be wrapped as {value,source})
  st_.long_memory.clear();
  {
    Json m = sv_obj(st_.settings_values, "model.longMemory");
    for (Json::const_iterator it = m.begin(); it != m.end(); ++it) {
      if (it.value().is_string()) {
        st_.long_memory.push_back(
            std::make_pair(it.key(), it.value().get<std::string>()));
      }
    }
  }
  st_.env_vars.clear();
  {
    Json m = sv_obj(st_.settings_values, "environment.vars");
    for (Json::const_iterator it = m.begin(); it != m.end(); ++it) {
      std::string v = it.value().is_string()
                          ? it.value().get<std::string>()
                          : (it.value().is_object()
                                 ? jsonutil::get<std::string>(it.value(), "value", "")
                                 : "");
      st_.env_vars.push_back(std::make_pair(it.key(), v));
    }
  }
  st_.cli_tools.clear();
  {
    Json m = sv_obj(st_.settings_values, "environment.cliTools");
    for (Json::const_iterator it = m.begin(); it != m.end(); ++it) {
      std::string v = it.value().is_string()
                          ? it.value().get<std::string>()
                          : (it.value().is_object()
                                 ? jsonutil::get<std::string>(it.value(), "path", "")
                                 : "");
      st_.cli_tools.push_back(std::make_pair(it.key(), v));
    }
  }
  // ---- appearance ----
  // ui.theme is "<palette>" or "<palette>:<mode>" is NOT used: palette and mode
  // are separate concerns (which hues vs light/dark), so they are separate keys.
  // ui.theme keeps its historical meaning (the palette name) and ui.mode is new.
  {
    std::string theme = sv_str(st_.settings_values, "ui.theme", "default");
    if (theme == "light" || theme == "dark") {
      // legacy values from the first pass, where the theme WAS the mode
      st_.ui_mode = theme;
      st_.ui_theme = "default";
    } else {
      st_.ui_theme = theme.empty() ? "default" : theme;
      st_.ui_mode = sv_str(st_.settings_values, "ui.mode", "auto");
    }    st_.ui_font = sv_str(st_.settings_values, "ui.font.family", "");
    st_.ui_mono = sv_str(st_.settings_values, "ui.font.monoFamily", "");
    st_.ui_font_size = sv_int(st_.settings_values, "ui.font.size", 0);
    apply_appearance();
  }
}

// Hand the appearance to the DOM adapter, which owns the CSS variables. Kept
// separate from apply_settings so a change can re-theme without re-deriving
// every cached list.
void UiApp::apply_appearance() {
  IDom::Appearance a;
  a.palette = st_.ui_theme;
  a.mode = st_.ui_mode;
  a.font = st_.ui_font;
  a.mono = st_.ui_mono;
  a.font_size = st_.ui_font_size;
  a.code_highlight = sv_bool(st_.settings_values, "ui.codeHighlight", true);
  a.tabs = sv_str(st_.settings_values, "ui.tabs", "top");
  dom_.set_appearance(a);
}

void UiApp::load_settings_section(const std::string& section) {
  if (!backend_) return;
  // pull all settings once (settings.dump gives global + project). Called when
  // the settings page OPENS or its nav item is clicked - never from a build.
  // A loader that re-renders on completion, called from the render it causes,
  // is an infinite render loop (the Web-service page used to do exactly that).
  // So: mutate flags directly; the async completion re-renders when data lands.
  if (!st_.settings_dump_loaded && !st_.settings_dump_inflight) {
    st_.settings_dump_inflight = true;
    call_async("settings.dump", Json::object(), [this](const BackendResult& r) {
      st_.settings_dump_inflight = false;
      if (r.ok) apply_settings(r.data);
      // set even on failure: the load is render-driven, a retry loop would hang
      st_.settings_dump_loaded = true;
    });
  }
  if (section == "providers" && !st_.providers_loaded) {
    load_providers();
  }
  if (section == "providers") load_plans();
  if (section == "providers" && !st_.provider_templates_loaded) {
    load_provider_templates();
  }
  if (section == "subagents" && !st_.presets_loaded) {
    load_preset_agents();
  }
  if (section == "skills" && !st_.skills_loaded) {
    load_skills();
  }
  if (section == "mcp" && !st_.mcp_loaded) {
    load_mcp_tools();
  }
  if (section == "terminal" && st_.shell_rows.empty()) {
    load_shells();
  }
  if (section == "webserver") {
    refresh_server_status();
  }
}

// Execute a command picked from the composer's menu.
//
// "ui:<x>" actions belong to the UI (opening a panel, starting a session) and
// are the ONLY names this function knows. Everything else is a backend action:
// a skill to load, or a session operation. The split matters because the list
// itself comes from the backend - a new command needs no frontend change unless
// it is genuinely a UI action.
void UiApp::run_command(const AppState::CommandRow& cmd) {
  update([&](AppState& s) { s.skill_menu_open = false; });
  const std::string& action = cmd.action;
  if (cmd.name == "compact") {
    // Put the command in the composer instead of firing immediately: the user
    // can append a hint ("/compact 保留接口约定") and press Enter.
    update([&](AppState& s) { s.session_input = "/compact "; });
    sync_composer_textarea();
    VNodePtr ta = find_by_key(tree_, "session-input");
    if (ta && ta->dom.valid()) {
      dom_.focus(ta->dom);
      dom_.set_text_caret(ta->dom, 9);
    }
    return;
  }
  if (action.compare(0, 3, "ui:") == 0) {
    std::string what = action.substr(3);
    if (what == "new-session") {
      open_new_session();
      return;
    }
    if (what.compare(0, 6, "panel:") == 0) {
      update([&](AppState& s) { s.side_collapsed = false; });
      open_or_focus_side_tab(what.substr(6));
      return;
    }
    toast(tr("未知命令：") + cmd.name);
    return;
  }
  // Backend action: a skill load or a session operation.
  std::string sid = active_sid();
  call_async("command.run", Json{{"sid", sid}, {"name", cmd.name}},
             [this, cmd](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("命令失败：") + r.message);
      return;
    }
    toast(tr("已执行：") + cmd.name);
  });
}

int UiApp::find_message_by_uid(int64_t uid) const {
  for (size_t i = 0; i < st_.messages.size(); ++i) {
    // Same fallback the render loop uses, so a live message (uid 0) resolves to
    // the same identity it was rendered with.
    int64_t id = st_.messages[i].uid != 0
                     ? st_.messages[i].uid
                     : (1000000000LL + static_cast<int64_t>(i));
    if (id == uid) return static_cast<int>(i);
  }
  return -1;
}

// A per-turn action from the message menu.
//
// "fork" branches the conversation at this turn (the new session keeps the turns
// up to and including it); "rollback" reverts the files this turn and every
// later turn touched and truncates the history there - destructive, so it asks
// first; "forget" only marks the turn as not-for-context, which is reversible
// informationally and needs no confirmation.
void UiApp::turn_action(size_t message_index, const std::string& action) {
  if (message_index >= st_.messages.size()) return;
  const std::string turn_id = st_.messages[message_index].turn_id;
  const std::string sid = st_.active_tab;
  if (sid.empty() || sid == "home") return;
  if (action == "edit") {
    // 编辑并重发 the last user message: put its text back in the composer and
    // ARM the turn. Nothing is trimmed here - the transcript changes only when
    // the edited text is actually sent, so clicking 编辑 and then changing your
    // mind leaves the conversation intact. The answer after it goes too (a
    // question without its answer is not a turn), but the FILE edits it made
    // stay: "let me rephrase" is not "undo my work".
    if (st_.turn_running || st_.suspended) {
      toast(tr("本轮还在进行，等它结束再编辑"));
      return;
    }
    const std::string text = st_.messages[message_index].text;
    update([&](AppState& s) {
      s.session_input = text;
      s.edit_turn_id = turn_id;
    });
    // The textarea's value only follows state when it is NOT focused (that rule is
    // what keeps the caret still while typing), so write it through directly.
    {
      VNodePtr ta = find_by_key(tree_, "session-input");
      if (ta && ta->dom.valid()) {
        dom_.set_attr(ta->dom, "value", text);
        dom_.focus(ta->dom);
      }
    }
    return;
  }
  if (turn_id.empty()) {
    // A message that is still streaming (or was sent optimistically and not yet
    // persisted) has NO stored turn id - the backend only stamps one when the
    // turn is written. Refusing here is correct for fork/rollback/forget (they
    // address a STORED turn), but the message must not look broken: say WHY and
    // offer the one action that does work.
    toast(tr("这一轮还没写进历史（正在运行或刚发出），等它结束后再操作"));
    return;
  }
  if (action == "fork") {
    fork_from_turn(sid, turn_id);
    return;
  }
  if (action == "forget") {
    forget_turn(sid, turn_id);
    return;
  }
  if (action == "rollback") {
    st_.confirm_kind = "rollback";
    st_.confirm_id = sid;
    st_.confirm_arg = turn_id;
    st_.confirm_text = tr("回滚到这一轮？此轮及之后的文件改动会被撤销，历史也会被截断。");
    render();
    return;
  }
  if (action == "retry") {
    // RE-ASK WITHOUT TOUCHING THE TRANSCRIPT.
    //
    // A relay that dropped mid-answer leaves a truncated reply. The user wants
    // the same question asked again, not a new turn appended on top of a broken
    // one - so this finds the USER message that produced this answer and sends
    // its text again. Nothing is written to the session by the UI: the backend
    // appends the new turn normally, and the old (truncated) one stays in
    // history as the record of what happened.
    std::string question;
    for (size_t i = message_index; i-- > 0;) {
      if (st_.messages[i].role == "user") {
        question = st_.messages[i].text;
        break;
      }
    }
    if (question.empty()) {
      toast(tr("找不到这条回答对应的问题"));
      return;
    }
    if (st_.turn_running) {
      toast(tr("本轮还在进行，等它结束再重新请求"));
      return;
    }
    update([&](AppState& s) {
      s.session_input = question;
      s.interrupted = false;
      s.interrupt_reason.clear();
    });
    send_message();
    return;
  }
}

void UiApp::fork_from_turn(const std::string& sid, const std::string& turn_id) {
  call_async("session.fork", Json{{"sid", sid}, {"turnId", turn_id}},
             [this, sid](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("分叉失败：") + r.message);
      return;
    }
    std::string new_sid = jsonutil::get<std::string>(r.data, "sid", "");
    if (new_sid.empty()) {
      toast(tr("分叉失败：后端没有返回新会话"));
      return;
    }
    // Open the branch immediately: forking and then having to find it in the
    // project list would be a strange way to continue a train of thought.
    open_session(new_sid, tr("分叉会话"));
    for (size_t i = 0; i < st_.projects.size(); ++i) load_sessions(i);
  });
}

void UiApp::rollback_to_turn(const std::string& sid, const std::string& turn_id) {
  call_async("session.rollback", Json{{"sid", sid}, {"turnId", turn_id}},
             [this, sid](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("回滚失败：") + r.message);
      return;
    }
    toast(tr("已回滚"));
    // The transcript on disk changed; reload it rather than patching locally.
    load_session(sid);
  });
}

void UiApp::forget_turn(const std::string& sid, const std::string& turn_id) {
  call_async("session.forget", Json{{"sid", sid}, {"scope", turn_id}},
             [this](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("忘记失败：") + r.message);
      return;
    }
    toast(tr("已忘记这一轮（不再进入上下文）"));
  });
}

void UiApp::refresh_loop_state(const std::string& sid) {
  if (sid.empty()) return;
  // Ordered replies only: opening a session fires a refresh, and a turn that
  // ends while that request is in flight leaves a reply saying "running" -
  // applying it AFTER `loop.interrupted` put 中止 back on a stopped turn.
  int seq = ++loop_state_seq_[sid];
  int epoch = turn_epoch_by_sid_[sid];
  refresh_loop_state_seq(sid, seq, epoch, 0);
}

// One round trip of the loop-state probe. Split out so a reply that turns out to
// be stale can be RE-ASKED instead of dropped (see below).
void UiApp::refresh_loop_state_seq(const std::string& sid, int seq, int epoch,
                                   int retry) {
  call_async("session.loopState", Json{{"sid", sid}},
             [this, sid, seq, epoch, retry](const BackendResult& r) {
    if (!r.ok) return;
    std::map<std::string, int>::iterator sit = loop_state_seq_.find(sid);
    if (sit == loop_state_seq_.end() || seq != sit->second) {
      return;  // a newer request for THIS session supersedes this reply
    }
    std::string state = jsonutil::get<std::string>(r.data, "state", "idle");
    bool compacted = jsonutil::get<bool>(r.data, "compacted", false);
    bool suspended = state == "suspended";
    // A turn is "in flight" for anything except idle/turnDone - and NOT for
    // "suspended": a parked turn is not running, so the primary button has to be
    // 发送 again (sending it continues the parked task). Counting it as running
    // showed 中止 for a task that had already stopped, next to a 恢复 that did
    // nothing - "挂起功能疑似没做全".
    bool running = state != "idle" && state != "turnDone" && !suspended;
    // A turn lifecycle event changed this session while the request was in
    // flight, so this reply may describe an older generation.
    //
    // It used to be DROPPED, which was the worst of both worlds: neither the
    // stale value nor a fresh one was applied, and nothing re-asked. turn_running
    // then stayed whatever it was before - a spinner and a dead 发送 button on a
    // turn that had already ended ("一直显示请求中，实际根本没动"). Ask again
    // instead; the retry is bounded so a pathological event storm cannot loop.
    if (epoch != turn_epoch_by_sid_[sid]) {
      if (retry >= 3) return;
      refresh_loop_state_seq(sid, seq, turn_epoch_by_sid_[sid], retry + 1);
      return;
    }
    apply_loop_state(sid, running, suspended, compacted);
  }, true);  // watchdog; a failed poll must not pop an error toast
}

// The PUSH path: the loop's own snapshot, arriving as `state.changed`.
//
// The poll (`refresh_loop_state_seq`) is the FALLBACK: it exists for a missed
// event and for a session a client opens without having seen the push. Both go
// through `apply_loop_state` below, so the `stop_pending` rule and the
// "parked is not running" rule are written once.
//
// `busy` is the authority (it IS `turn_active_`), not a guess from `state`: a
// loop can be `kWaiting` on an ask (parked, not running) or `kRunning` with no
// turn claimed (idle). The state string is only used to tell "suspended" and
// "compacted" apart.
void UiApp::apply_loop_snapshot(const std::string& sid, const Json& snap) {
  if (sid.empty()) return;
  const std::string state = jsonutil::get<std::string>(snap, "state", "idle");
  const bool suspended = state == "suspended";
  // busy is the turn claim; `suspended`/`parked` are not running by definition.
  bool running = jsonutil::get<bool>(snap, "busy", false);
  if (suspended) running = false;
  const bool compacted = jsonutil::get<bool>(snap, "compacted", false);
  apply_loop_state(sid, running, suspended, compacted);
  // Config that lives on the loop and can change while a turn runs (the model
  // picker writes it). Mirroring it here is what stops the composer from
  // showing a model the loop is no longer using.
  const std::string model = jsonutil::get<std::string>(snap, "model", "");
  const std::string provider = jsonutil::get<std::string>(snap, "provider", "");
  const std::string thinking = jsonutil::get<std::string>(snap, "thinking", "");
  const std::string permission = jsonutil::get<std::string>(snap, "permission", "");
  const bool auto_mode = jsonutil::get<bool>(snap, "autoMode", false);
  const int auto_round = static_cast<int>(jsonutil::get_int(snap, "autoRound", 0));
  const bool same = (st_.active_tab == sid);
  // WRITE ONLY WHAT CHANGED, and do not repaint when nothing did.
  //
  // `state.changed` fires at most every 80 ms while a turn streams, and
  // `update()` renders the whole shell. Rendering on a snapshot that carried no
  // news is pure cost: it is a per-tick full tree diff during exactly the
  // phase (long tool-heavy turns) where the UI must stay responsive. So compare
  // first and only take the update() path on a real difference.
  bool dirty = false;
  auto apply = [&](std::string& dst, const std::string& src) {
    if (!src.empty() && dst != src) { dst = src; dirty = true; }
  };
  auto apply_bool = [&](bool& dst, bool src) {
    if (dst != src) { dst = src; dirty = true; }
  };
  auto apply_int = [&](int& dst, int src) {
    if (dst != src) { dst = src; dirty = true; }
  };
  if (same) {
    apply(st_.model, model);
    apply(st_.model_provider, provider);
    apply(st_.thinking, thinking);
    apply(st_.permission, permission);
    apply_bool(st_.auto_mode, auto_mode);
    apply_int(st_.auto_round, auto_round);
    // THE QUEUES TRAVEL WITH THE SNAPSHOT TOO. They used to arrive only as
    // separate events (steering.queued / todo.updated / subagent.started), so a
    // session opened while the state already existed showed an empty guidance
    // bar and an empty checklist until something happened to push again.
    //
    // Compare before writing: these are arrays, and a snapshot arrives every
    // 80 ms during a turn.
    //
    // STEERING IS MERGED, NOT REPLACED. The send path shows the user's text
    // immediately as a row with id -1 and adopts the real id when the reply
    // arrives; a snapshot that replaced the whole list would delete a row whose
    // send is still in flight ("输入了偶发不插入", and its buttons addressed an
    // id the queue never had). Same rule as refresh_steering: real items win,
    // placeholders survive.
    if (snap.contains("steering") && snap["steering"].is_array()) {
      Json merged = Json::array();
      const Json& from_snap = snap["steering"];
      for (size_t i = 0; i < from_snap.size(); ++i) merged.push_back(from_snap[i]);
      for (size_t i = 0; i < st_.steering_items.size(); ++i) {
        const Json& old = st_.steering_items[i];
        if (jsonutil::get_int(old, "id", 0) > 0) continue;
        merged.push_back(old);
      }
      if (st_.steering_items != merged) {
        st_.steering_items = merged;
        dirty = true;
      }
    }
    if (snap.contains("todos") && snap["todos"].is_array()) {
      std::vector<AppState::TodoItem> items = parse_todo_items(snap["todos"]);
      // TodoItem has no operator==: compare the three fields that matter.
      bool same_todos = items.size() == st_.todos.size();
      for (size_t i = 0; same_todos && i < items.size(); ++i) {
        same_todos = items[i].id == st_.todos[i].id &&
                     items[i].done == st_.todos[i].done &&
                     items[i].task == st_.todos[i].task;
      }
      if (!same_todos) {
        st_.todos = items;
        dirty = true;
      }
    }
    if (dirty) render();
  } else {
    SessionView& v = views_.get_or_create(sid);
    apply(v.model, model);
    apply(v.model_provider, provider);
    apply(v.thinking, thinking);
    apply(v.permission, permission);
    apply_bool(v.auto_mode, auto_mode);
    apply_int(v.auto_round, auto_round);
  }
}

// The single place that writes loop state, shared by the probe and the pump's
// periodic re-sync so both agree on the "stop_pending never resurrects 中止" rule.
void UiApp::apply_loop_state(const std::string& sid, bool running, bool suspended,
                             bool compacted) {
  if (st_.active_tab != sid) {
    SessionView& v = views_.get_or_create(sid);
    v.suspended = suspended;
    // Do not resurrect 中止 after the user pressed it: the loop may still be
    // winding down (tool or socket) while the UI already marked it finished.
    if (v.stop_pending && running) running = false;
    if (!running) v.stop_pending = false;
    v.turn_running = running;
    v.context_compacted = compacted;
    return;
  }
  // Same rule as apply_loop_snapshot: a snapshot that carried no news must not
  // cost a full repaint. `state.changed` arrives at most every 80 ms during a
  // turn, so rendering unconditionally here would peg the UI at 12 fps of tree
  // diffs for no visible change.
  bool dirty = false;
  auto set_bool = [&](bool& dst, bool src) {
    if (dst != src) { dst = src; dirty = true; }
  };
  set_bool(st_.suspended, suspended);
  if (st_.stop_pending && running) running = false;
  if (!running) st_.stop_pending = false;
  set_bool(st_.turn_running, running);
  set_bool(st_.context_compacted, compacted);
  // The backend is the authority: a parked/idle loop has no auto round in
  // flight. Clearing here also recovers from a missed turn.done/auto.halted.
  if (!running && st_.auto_round != 0) {
    st_.auto_round = 0;
    dirty = true;
  }
  if (dirty) render();
  if (!running) flush_pending_now(sid);
}

// A session remembers the model it last used, but that model can disappear: the
// user disabled it, or the provider was deleted outright. Sending then fails
// deep in the provider layer with an error that reads like a network problem,
// and the model box keeps showing a model that no longer exists.
//
// So the composer asks which models are usable and, if the remembered one is not
// among them, CLEARS the model box (it must not silently keep a dead name) and
// disables send. Choosing a model again re-enables it.
void UiApp::refresh_model_availability() {
  std::string sid = active_sid();
  call_async("model.allEnabled", Json::object(),
             [this, sid](const BackendResult& r) {
    if (!r.ok) {
      // A failed CHECK must not leave a dead send button. The old early return
      // kept whatever `model_available` the stashed view had (often false from
      // an earlier failure), so a session could show 发送 permanently disabled
      // even though the model was fine. Let the send itself report a real
      // backend error if there is one.
      bool same = (sid == st_.active_tab) || sid.empty();
      std::string cur = same ? st_.model : views_.get_or_create(sid).model;
      if (cur.empty()) return;
      if (same) {
        update([&](AppState& s) { s.model_available = true; });
      } else {
        views_.get_or_create(sid).model_available = true;
      }
      return;
    }
    std::vector<std::string> ids;
    // The composer needs the model's CONFIGURED thinking levels, not a guess from
    // its name. `thinking_levels_for()` is a hardcoded name whitelist (o1/claude/
    // gemini/deepseek-r...), so a custom or newly-released model produced an empty
    // list and the 思考强度 control never rendered - "没做思考强度按钮". The model
    // table carries what the user (or the API) actually configured.
    std::vector<std::string> levels;
    std::string level_default;
    std::string provider_of_model;
    bool pair_found = false, model_found = false;
    if (r.data.contains("models") && r.data["models"].is_array()) {
      const Json& arr = r.data["models"];
      std::string cur_model = sid == st_.active_tab ? st_.model
                                                    : views_.get_or_create(sid).model;
      std::string cur_provider =
          sid == st_.active_tab ? st_.model_provider
                                : views_.get_or_create(sid).model_provider;
      for (size_t i = 0; i < arr.size(); ++i) {
        std::string id = jsonutil::get<std::string>(arr[i], "id", "");
        if (!id.empty()) ids.push_back(id);
        if (id != cur_model) continue;
        model_found = true;
        std::string entry_provider =
            jsonutil::get<std::string>(arr[i], "providerId", "");
        // When the session remembers a provider, only THAT provider's copy of
        // the model counts; otherwise two providers with the same model id made
        // the wrong entry drive the thinking levels/label.
        if (!cur_provider.empty() && entry_provider != cur_provider) continue;
        if (pair_found) continue;
        pair_found = true;
        provider_of_model =
            jsonutil::get<std::string>(arr[i], "providerName",
                                       entry_provider.empty() ? cur_provider
                                                              : entry_provider);
        if (arr[i].contains("thinking") && arr[i]["thinking"].is_object() &&
            arr[i]["thinking"].contains("levels") &&
            arr[i]["thinking"]["levels"].is_array()) {
          const Json& lv = arr[i]["thinking"]["levels"];
          for (size_t k = 0; k < lv.size(); ++k) {
            if (lv[k].is_string()) levels.push_back(lv[k].get<std::string>());
          }
          // The model's own default drives the pre-selection, so the composer
          // shows the level configured in the model settings instead of a
          // meaningless "默认" row.
          level_default =
              jsonutil::get<std::string>(arr[i]["thinking"], "default", "");
        }
      }
    }
    // The reply belongs to whatever session was active when it was asked. If the
    // user switched tabs meanwhile, only the background view is updated.
    bool same_tab = (sid == st_.active_tab) || sid.empty();
    bool gone = false;
    std::string cur = same_tab ? st_.model : views_.get_or_create(sid).model;
    std::string cur_prov =
        same_tab ? st_.model_provider : views_.get_or_create(sid).model_provider;
    if (!cur.empty()) {
      gone = cur_prov.empty() ? !model_found : !pair_found;
    }
    if (!same_tab) {
      SessionView& v = views_.get_or_create(sid);
      v.available_model_ids = ids;
      v.model_available = !gone;
      if (gone) { v.model.clear(); v.model_provider.clear(); }
      return;
    }
    update([&](AppState& s) {
      s.available_model_ids = ids;
      s.model_available = !gone;
      s.model_thinking_levels = levels;
      s.model_thinking_default = level_default;
      if (!provider_of_model.empty()) s.model_provider_label = provider_of_model;
      // The chosen level belongs to the PREVIOUS model after a switch: "medium"
      // is meaningless on a ladder of off/high. Drop it before pre-selecting, or
      // the control shows the new default while send_message still sends the old
      // level.
      // Only a NON-EMPTY ladder can judge an old value: an empty list means the
      // table does not describe this model, and the fallback pair must not throw
      // away the session's remembered level.
      bool known = false;
      for (size_t i = 0; i < levels.size(); ++i) {
        if (levels[i] == s.thinking && !s.thinking.empty()) known = true;
      }
      if (!levels.empty() && !s.thinking.empty() && !known) s.thinking.clear();
      // Pre-select the model's configured default when this session has not
      // chosen a level yet. Setting it in STATE (not just the <select>) is what
      // makes the choice visible to send_message: the request carries the level
      // shown in the control.
      if (s.thinking.empty() && !level_default.empty()) {
        bool def_known = false;
        for (size_t i = 0; i < levels.size(); ++i) {
          if (levels[i] == level_default) def_known = true;
        }
        if (def_known) s.thinking = level_default;
      }
      if (gone) {
        // Clearing the name is the point: an empty box says "pick one", while a
        // dead name next to a disabled send button says nothing useful.
        s.model.clear();
        s.model_provider.clear();
        s.context_pct = -1;
        toast(tr("上次使用的模型已不可用，请重新选择"));
      }
    });
  }, true);  // passive availability check; failures are handled by keeping send usable
}

void UiApp::refresh_server_status(bool wait_for_change) {
  if (wait_for_change) {
    // A write may land while the passive entry read is still in flight; mark the
    // wait BEFORE bailing out so that read's reply keeps polling.
    server_status_wait_ = true;
    server_status_polls_ = 0;
  }
  // One read at a time: the reply renders the page, and a page build must never
  // start another read (that pair is what froze the app on the Web-service tab).
  if (server_status_inflight_) return;
  server_status_inflight_ = true;
  call_async("server.status", Json::object(), [this](const BackendResult& r) {
    server_status_inflight_ = false;
    if (!r.ok) return;
    // The rebind happens on a helper thread (see UiServer::restart), so a status
    // read right after the settings write can still see the OLD listener. Poll
    // again shortly instead of reporting a stale port as "current".
    const bool pending = jsonutil::get<bool>(r.data, "rebinding", false);
    const bool srv_running = jsonutil::get<bool>(r.data, "running", false);
    const int srv_port = static_cast<int>(jsonutil::get_int(r.data, "port", 0));
    const bool srv_local = jsonutil::get<bool>(r.data, "localAllowed", true);
    const std::string srv_host = jsonutil::get<std::string>(r.data, "host", "");
    const bool srv_pw = jsonutil::get<bool>(r.data, "password", false);
    const std::string srv_error = jsonutil::get<std::string>(r.data, "error", "");
    // A LAN URL is only meaningful when listening on all interfaces. Build it
    // from the machine's real address (server.lanIp, best-effort) so the user
    // can copy it straight into a phone.
    const std::string lan_ip = jsonutil::get<std::string>(r.data, "lanIp", "");
    const std::string lan_url = (srv_host == "0.0.0.0" && !lan_ip.empty())
                                    ? ("http://" + lan_ip + ":" + itos(srv_port) + "/")
                                    : "";
    // Render only on an actual change. Polling around a rebind returns the same
    // values several times; repainting for those served no one and kept the
    // event loop busy while a rebind was in flight.
    if (st_.server_running != srv_running || st_.server_local_allowed != srv_local ||
        st_.server_host != srv_host || st_.server_port != srv_port ||
        st_.server_requires_password != srv_pw || st_.server_error != srv_error ||
        st_.server_lan_url != lan_url) {
      st_.server_running = srv_running;
      st_.server_local_allowed = srv_local;
      st_.server_host = srv_host;
      st_.server_port = srv_port;
      st_.server_requires_password = srv_pw;
      st_.server_error = srv_error;
      st_.server_lan_url = lan_url;
      render();
    }
    // Did the listener reach the state the SAVED settings describe? A rebind is
    // observable through `rebinding`, but a STOP is not (UiServer::stop has no
    // flag), and the read may land before the write is applied at all. Comparing
    // with the desired host/running state covers all three.
    if (!pending && server_status_wait_) {
      const std::string want_host =
          sv_str(st_.settings_values, "server.host", "127.0.0.1");
      const int want_port = sv_int(st_.settings_values, "server.port", 0);
      const bool want_loopback = want_host == "127.0.0.1" ||
                                 want_host == "localhost" || want_host == "::1";
      const bool want_running = srv_local || !want_loopback;
      const bool settled =
          !srv_error.empty() ||   // a failed rebind is final; show its error
          (want_running
               ? (srv_running && srv_host == want_host &&
                  (want_port <= 0 || srv_port == want_port))
               : !srv_running);
      if (settled) server_status_wait_ = false;
    }
    // The rebind happens on a helper thread (see UiServer::restart), so a status
    // read right after the settings write can still see the OLD listener. Re-read
    // until "rebinding" clears; a single fixed delay silently reported the old
    // address as current whenever the swap took longer than the delay.
    if ((pending || server_status_wait_) && ++server_status_polls_ < 20) {
      dom_.schedule(250, [this]() { refresh_server_status(); });
    } else {
      server_status_polls_ = 0;
      server_status_wait_ = false;
      // Fallback for a lost server.moved frame: if the page is still on the old
      // port while the server is already listening on a new one, follow it. The
      // native adapters have no location host, so this only runs in the browser.
      //
      // LOCAL ONLY, and once. A remote client may reach the app through a
      // different public port (port forwarding, reverse proxy, default :80);
      // comparing the server's bind port with its location port then navigates
      // it on EVERY status read, which is the "远程访问不停刷新" loop. A real
      // port change still travels as `server.moved`, which the page follows.
      const std::string h = dom_.location_host();
      const bool local_page = h.empty() ? false
          : (h == "127.0.0.1" || h == "localhost" || h == "::1" || h == "[::1]");
      if (!pending && srv_running && srv_port > 0 && local_page &&
          !server_nav_attempted_) {
        std::string lp = dom_.location_port();
        if (!lp.empty() && lp != itos(srv_port)) {
          server_nav_attempted_ = true;
          dom_.navigate("http://" + h + ":" + itos(srv_port) + "/");
        }
      }
    }
  });
}

void UiApp::refresh_pending_wakes() {
  std::string sid = active_sid();
  if (sid.empty()) return;
  call_async("session.pendingWakes", Json{{"sid", sid}},
             [this, sid](const BackendResult& r) {
    if (!r.ok) return;
    std::vector<PendingWake> list;
    const Json& arr = r.data.contains("wakes") ? r.data["wakes"] : r.data;
    if (arr.is_array()) {
      for (size_t i = 0; i < arr.size(); ++i) {
        PendingWake w;
        w.source = jsonutil::get<std::string>(arr[i], "source", "");
        w.note = jsonutil::get<std::string>(arr[i], "ref", "");
        w.at_ms = jsonutil::get_int(arr[i], "at", 0);
        w.in_ms = jsonutil::get_int(arr[i], "inMs", 0);
        list.push_back(w);
      }
    }
    if (st_.active_tab != sid) return;
    update([&](AppState& s) { s.pending_wakes = list; });
  });
}

void UiApp::load_preset_agents() {
  call_async("subagent.presets", Json::object(), [this](const BackendResult& r) {
    std::vector<AppState::PresetRow> rows;
    if (r.ok && r.data.is_array()) {
      for (size_t i = 0; i < r.data.size(); ++i) {
        const Json& a = r.data[i];
        AppState::PresetRow row;
        row.name = jsonutil::get<std::string>(a, "name", "");
        row.description = jsonutil::get<std::string>(a, "description", "");
        row.enabled = jsonutil::get<bool>(a, "enabled", true);
        row.read_only = jsonutil::get<bool>(a, "readOnly", false);
        rows.push_back(row);
      }
    }
    update([&](AppState& s) {
      s.preset_agents = rows;
      // set even on failure: the load is render-driven, a retry loop would hang
      s.presets_loaded = true;
    });
  });
}

void UiApp::load_skills() {
  // Same in-flight guard as load_mcp_tools: this is called from a build.
  if (skills_inflight_) return;
  skills_inflight_ = true;
  call_async("skill.list", Json::object(), [this](const BackendResult& r) {
    skills_inflight_ = false;
    std::vector<AppState::SkillRow> rows;
    if (r.ok) {
      const Json& arr = r.data.contains("skills") ? r.data["skills"] : r.data;
      if (arr.is_array()) {
        for (size_t i = 0; i < arr.size(); ++i) {
          const Json& s = arr[i];
          AppState::SkillRow row;
          if (s.is_string()) {
            row.name = s.get<std::string>();
          } else {
            row.name = jsonutil::get<std::string>(s, "name", "");
            row.title = jsonutil::get<std::string>(s, "title", "");
            row.description = jsonutil::get<std::string>(s, "description", "");
            row.dir = jsonutil::get<std::string>(s, "dir", "");
            row.loadable = jsonutil::get<bool>(s, "loadable", true);
            row.kind = jsonutil::get<std::string>(s, "kind", "skill");
            row.enabled = jsonutil::get<bool>(s, "enabled", true);
            row.user = jsonutil::get<bool>(s, "user", false);
          }
          if (!row.name.empty()) rows.push_back(row);
        }
      }
    }
    update([&](AppState& s) {
      s.skills = rows;
      s.skills_loaded = true;  // render-driven load: stop retrying either way
    });
  });
}

// Label of the settings section currently shown (its nav item). Used as the
// chrome title while settings is open, and by the decorated window's header.
std::string UiApp::settings_nav_title() const {
  for (size_t i = 0; i < kSettingsNavCount; ++i) {
    if (st_.settings_nav == kSettingsNav[i].key) {
      return tr(kSettingsNav[i].title);
    }
  }
  return tr("设置");
}

VNodePtr UiApp::build_settings() {
  H wrap = el("div", "page settings-page");
  // 无边框窗口里设置没有自己的头部栏：返回箭头和分区标题已经在程序标题栏
  // （build_settings_chrome）里，模态层从 chrome 下方开始。浏览器/有系统标题栏
  // 的窗口没有这条 chrome，仍保留一个头部行作为返回出口。
  if (!dom_.window_caps().frameless) {
    H head = el("div", "settings-head");
    head.add(comp::icon_button("arrow-left", tr("返回"), [this](const std::string&) {
      close_modal_page();
    }));
    head.add(el("div", "settings-head-title").text(settings_nav_title()));
    head.add(el("span", "grow"));
    wrap.add(head);
  }
  H cols = el("div", "settings-cols");
  H nav = el("div", "settings-nav");
  std::string last_group;
  // The Web-service page exists in EVERY variant. 127.0.0.1 is the Web build's
  // UI transport; 0.0.0.0 is remote access and is valid for native windows too,
  // so hiding the page there removed a real feature.
  for (size_t i = 0; i < kSettingsNavCount; ++i) {
    const SettingsItem& it = kSettingsNav[i];
    if (last_group != it.group) {
      nav.add(el("div", "snav-grp").text(tr(it.group)));
      last_group = it.group;
    }
    std::string key = it.key;
    H n = el("div", key == st_.settings_nav ? "snav-item active" : "snav-item");
    n.on(EventKind::kClick, [this, key](const std::string&) {
      update([&](AppState& s) { s.settings_nav = key; });
      if (backend_) load_settings_section(key);
    });
    n.add(el("span").text(tr(it.title)));
    nav.add(n);
  }
  cols.add(nav);

  H body = el("div", "settings-body");
  const std::string& sec = st_.settings_nav;
  // KEY the body by section. Sections have completely different children; with
  // an unkeyed body the diff matched them by position, and through the bridged
  // adapter the old section could stay in the DOM with stale handlers.
  body.key("settings-body:" + sec);
  // The body is declared as an entry-animated panel keyed by SECTION, so
  // switching sections replays the animation (the node would otherwise be
  // patched in place and never animate). This is the per-page animation the
  // settings pages were missing.
  body.anim(anim::kEnter).anim_key("sec:" + sec);

  if (sec == "providers") {
    fsdbg("build providers creating=%d picked=%d selected=%s templates=%zu",
          static_cast<int>(st_.provider_creating),
          static_cast<int>(st_.pv_template_picked), st_.provider_selected.c_str(),
          st_.provider_templates.size());
    // Connected plans are mirrored as providers, so they show up in the list
    // below; the login cards themselves live on the New page.
    // --- 供应商：左列表（选择/新建），右侧编辑或模板向导 ---
    H two = el("div", "pv-two");
    two.key("pv-two");
    H list = el("div", "pv-list");
    H lhead = el("div", "pv-list-head");
    lhead.add(el("span", "pv-list-title").text(tr("供应商")));
    lhead.add(comp::button(tr("新建"), [this](const std::string&) {
      fsdbg("provider new clicked (creating was %d, templates %zu)",
            static_cast<int>(st_.provider_creating), st_.provider_templates.size());
      update([&](AppState& s) {
        s.provider_creating = true;
        s.provider_selected.clear();
      });
      // The subscription cards are part of the provider CREATE flow, not the
      // New-session page: load them when this form becomes visible.
      load_plans();
      fsdbg("provider new applied (creating %d)", static_cast<int>(st_.provider_creating));
    }, "primary"));
    list.add(lhead);
    if (st_.providers.empty()) {
      list.add(el("div", "pv-empty").text(tr("还没有供应商。点「新建」选择模板。")));
    }
    for (size_t i = 0; i < st_.providers.size(); ++i) {
      const AppState::ProviderRow& p = st_.providers[i];
      bool sel = (!st_.provider_creating && st_.provider_selected == p.id);
      H it = el("div", sel ? "pv-item active" : "pv-item");
      std::string id = p.id;
      it.on(EventKind::kClick, [this, id](const std::string&) { select_provider(id); });
      // The provider's brand mark, from its ENDPOINT: a provider created from a
      // template has no template id any more, so the list used to show no logo at
      // all for anything the user added.
      {
        std::string brand = provider_brand_for_endpoint(p.endpoint, p.name);
        H mark = el("span", "pv-item-mark");
        if (!brand.empty()) mark.add(comp::model_icon(brand, p.name, "mi-lg"));
        else {
          size_t clen = first_utf8_len(p.name);
          mark.text(clen > 0 ? p.name.substr(0, clen) : "?");
        }
        it.add(mark);
      }
      H top = el("div", "pv-item-top");
      top.add(el("span", "pv-item-name").text(p.name.empty() ? p.id : p.name));
      // Mirrored subscription connections are providers too, but the user needs
      // to know where they came from (they are managed on the New page).
      if (p.id.rfind("plan_", 0) == 0) top.add(comp::badge(tr("套餐")));
      if (!p.enabled) top.add(comp::badge(tr("停用")));
      if (!p.has_key) top.add(comp::badge(tr("无密钥")));
      it.add(top);
      it.add(el("div", "pv-item-kind").text(p.kind));
      it.add(el("div", "pv-item-url").text(p.endpoint));
      list.add(it);
    }
    two.add(list);

    H detail = el("div", "pv-detail");
    detail.key("pv-detail");
    // Already-connected subscriptions are a STATUS block. The ADD options
    // (unconnected plans + API templates) are one grid below, so "连接套餐" and
    // "新建供应商" no longer read as two different pages.
    if (st_.provider_creating && !st_.pv_template_picked &&
        !st_.plan_connections.empty()) {
      VNodePtr plans = build_plan_box();
      plans->key = "provider:plans";
      detail.add(plans);
    }

    // The form is shared by "new" and "edit": 格式 is a fixed dropdown, the
    // template only pre-fills endpoint + headers, and 高级 holds headers.
    //
    // Layout: the fields and the model list are two PANELS in a wrapping flex
    // row, so a wide detail puts the models beside the form (using the right
    // half, which used to be empty) and a narrow one drops them below in the
    // same column. No media query is needed for either case.
    auto build_form = [this, &detail](bool creating) {
      H cols = el("div", "pv-detail-cols");
      H form = el("div", "pv-form");
      form.add(comp::section_title(creating ? "新建供应商" : "编辑供应商"));
      form.add(comp::field(tr("名称"), comp::text_input(st_.pv_name, "显示名",
                                                    [this](const std::string& v) {
        st_.pv_name = v;
      })));
      // 格式：请求形态（与供应商品牌无关）
      std::vector<std::string> kinds;
      kinds.push_back("OpenAI Chat");
      kinds.push_back("OpenAI Response");
      kinds.push_back("Anthropic");
      kinds.push_back("自定义");
      const char* kind_ids[4] = {"openai-chat", "openai-response", "anthropic",
                                 "custom"};
      int kind_idx = 0;
      for (int k = 0; k < 4; ++k) {
        if (st_.pv_kind == kind_ids[k]) kind_idx = k;
      }
      form.add(comp::field(tr("格式"), comp::select(kinds, kind_idx,
                                                [this](const std::string& v) {
        int i = std::atoi(v.c_str());
        const char* ids[4] = {"openai-chat", "openai-response", "anthropic", "custom"};
        st_.pv_kind = ids[i < 0 || i > 3 ? 0 : i];
      })));
      form.add(comp::field("Endpoint", comp::text_input(st_.pv_base_url, "",
                                                        [this](const std::string& v) {
        st_.pv_base_url = v;
      }), "如 https://api.openai.com/v1"));
      form.add(comp::field("API Key", comp::text_input(st_.pv_key,
                                                       creating ? "sk-…" : "留空 = 不修改",
                                                       [this](const std::string& v) {
        st_.pv_key = v;
      }), creating ? "" : "回显为脱敏值；不改动则留空"));

      // ---- 高级（折叠）：自定义请求头 + 自定义 body ----
      H adv = el("div", "pv-advanced");
      H ahead = el("div", "pv-adv-head");
      ahead.on(EventKind::kClick, [this](const std::string&) {
        update([&](AppState& s) { s.pv_advanced = !s.pv_advanced; });
      });
      ahead.add(el("span", "pv-adv-caret").text(st_.pv_advanced ? "\u25be" : "\u25b8"));
      ahead.add(el("span").text(tr("高级（请求头 / 请求体）")));
      adv.add(ahead);
      if (st_.pv_advanced) {
        H abody = el("div", "pv-adv-body");
        // 自定义请求头。opencode 的会话亲和头不再是一个特殊开关：它只是模板
        // 预填的一条普通头（x-opencode-session: {{SESSION}}），后端把
        // {{SESSION}} 换成会话 id。这样 Azure 的 api-key 和 opencode 的亲和头
        // 走的是同一条路径，没有"某种供应商才有的隐藏开关"。
        for (size_t i = 0; i < st_.pv_headers.size(); ++i) {
          H row = el("div", "settings-row");
          row.add(el("span", "sr-name").text(st_.pv_headers[i].first));
          row.add(el("span", "dim grow").text(st_.pv_headers[i].second));
          size_t idx = i;
          row.add(comp::button(tr("删除"), [this, idx](const std::string&) {
            update([&](AppState& s) {
              if (idx < s.pv_headers.size()) s.pv_headers.erase(s.pv_headers.begin() + idx);
            });
          }, "ghost"));
          abody.add(row);
        }
        H addh = el("div", "pv-header-add");
        addh.add(comp::text_input(st_.pv_new_header_k, tr("Header 名"),
                                  [this](const std::string& v) { st_.pv_new_header_k = v; }));
        addh.add(comp::text_input(st_.pv_new_header_v, tr("值"),
                                  [this](const std::string& v) { st_.pv_new_header_v = v; }));
        addh.add(comp::button(tr("添加"), [this](const std::string&) {
          if (st_.pv_new_header_k.empty()) return;
          update([&](AppState& s) {
            s.pv_headers.push_back(std::make_pair(s.pv_new_header_k, s.pv_new_header_v));
            s.pv_new_header_k.clear();
            s.pv_new_header_v.clear();
          });
        }, "ghost"));
        abody.add(addh);
        // 自定义 body：浅合并进默认请求体。有些网关要求供应商特有的字段，
        // 没有这个就只能改代码。
        //
        // 标题与输入框上下排：这个字段的标签和提示都长，左右排会把输入框挤成
        // 一条细缝（JSON 需要宽度，不是高度）。所以它不用 .field，而是自己
        // 的竖排块。
        H bodyfield = el("div", "pv-body-field");
        bodyfield.add(el("div", "pv-body-label").text(tr("请求体覆盖（JSON）")));
        bodyfield.add(comp::textarea(
            st_.pv_body_text, tr("{\"key\": \"value\"}"), [this](const std::string& v) {
          st_.pv_body_text = v;
        }, nullptr));
        abody.add(bodyfield);
        adv.add(abody);
      }
      form.add(adv);

      if (!st_.provider_status.empty()) {
        form.add(el("div", "pv-status").text(st_.provider_status));
      }
      H acts = el("div", "settings-actions");
      std::string sel = st_.provider_selected;
      acts.add(comp::button(tr("保存"), [this](const std::string&) { save_provider(); }, "primary"));
      if (!creating) {
        acts.add(comp::button(tr("测试连接"), [this, sel](const std::string&) {
          test_provider(sel);
        }));
        acts.add(comp::button(tr("删除"), [this, sel](const std::string&) {
          delete_provider(sel);
        }, "danger"));
      }
      acts.add(comp::button(tr("取消"), [this](const std::string&) {
        update([&](AppState& s) {
          s.provider_creating = false;
          s.pv_template_picked = false;
          s.pv_advanced = false;
          s.pv_name.clear();
          s.pv_kind = "openai-chat";
          s.pv_base_url.clear();
          s.pv_key.clear();
          s.pv_headers.clear();
          s.pv_body_text.clear();
          s.provider_status.clear();
          s.provider_models.clear();
        });
      }, "ghost"));
      form.add(acts);
      cols.add(form);

      // ---- 模型：独立面板（宽屏在右侧，窄屏落到表单下面）----
      // The panel is itself split in two: the scrollable model list on top
      // (enable / test / delete / add, pick one to edit) and that model's
      // advanced settings underneath. Two scroll regions in one panel would be
      // confusing, so only the list scrolls.
      H mpanel = el("div", "pv-models-panel");
      H mhead = el("div", "md-head");
      // No "模型" sub-title: other tables in the app have none, and this panel is
      // not a card any more. The two icon actions are the only controls needed.
      mhead.add(el("span", "grow"));
      if (!sel.empty()) {
        mhead.add(comp::icon_button("\u21bb", tr("获取模型列表"), [this, sel](const std::string&) {
          fetch_provider_models(sel);
        }));
      }
      mhead.add(comp::icon_button("+", tr("新增模型"), [this](const std::string&) {
        begin_new_model();
      }));
      mpanel.add(mhead);
      // Bulk enable/disable: with dozens of models, flipping them one dot at a
      // time is the wrong unit of work.
      if (!creating && !st_.models.empty()) {
        H bulk = el("div", "md-bulk");
        bulk.add(comp::button(tr("全选"), [this](const std::string&) {
          for (size_t i = 0; i < st_.models.size(); ++i) {
            if (!st_.models[i].enabled) toggle_model_enabled(st_.models[i].id, true);
          }
        }, "ghost"));
        bulk.add(comp::button(tr("全不选"), [this](const std::string&) {
          for (size_t i = 0; i < st_.models.size(); ++i) {
            if (st_.models[i].enabled) toggle_model_enabled(st_.models[i].id, false);
          }
        }, "ghost"));
        // Where the list came from matters: preset entries are a guess, not
        // what the endpoint actually serves.
        bool any_api = false, any_preset = false;
        for (size_t i = 0; i < st_.models.size(); ++i) {
          if (st_.models[i].from_api) any_api = true;
          if (st_.models[i].from_preset) any_preset = true;
        }
        bulk.add(el("span", "grow"));
        if (any_api) bulk.add(el("span", "md-src").text(tr("来自 API")));
        else if (any_preset) bulk.add(el("span", "md-src warn").text(tr("内置预置（非 API）")));
        mpanel.add(bulk);
      }

      if (creating) {
        mpanel.add(el("div", "hint").text(tr("保存供应商后可管理模型")));
      } else {
        // search only pays for itself once the list is long
        if (st_.models.size() > 8) {
          mpanel.add(comp::search_box(st_.model_filter, tr("筛选模型"),
                                      [this](const std::string& v) {
            // A filter has to re-render to have any effect (unlike the composer
            // textarea, where suppressing the render is what keeps the caret
            // from jumping). The input is focused, so patch_attrs leaves its
            // value alone and the caret stays put.
            update([&](AppState& s) { s.model_filter = v; });
          }));
        }
        H mlist = el("div", "md-list");
        size_t shown = 0;
        for (size_t i = 0; i < st_.models.size(); ++i) {
          const AppState::ModelRow& m = st_.models[i];
          if (!st_.model_filter.empty() &&
              m.id.find(st_.model_filter) == std::string::npos &&
              m.display.find(st_.model_filter) == std::string::npos) {
            continue;
          }
          ++shown;
          bool is_sel = !st_.model_creating && st_.model_selected == m.id;
          H row = el("div", is_sel ? "md-row active" : "md-row");
          row.key("md-" + m.id);
          std::string mid = m.id;
          row.on(EventKind::kClick, [this, mid](const std::string&) {
            select_model(mid);
          });
          // enable toggle: the model must be switchable without opening it
          H en = el("span", m.enabled ? "md-en on" : "md-en");
          en.attr("title", m.enabled ? tr("已启用（点击停用）") : tr("已停用（点击启用）"));
          en.on(EventKind::kClick, [this, mid, on = m.enabled](const std::string&) {
            toggle_model_enabled(mid, !on);
          });
          row.add(en);
          row.add(comp::model_icon(m.icon, m.id));
          H nm = el("div", "md-name");
          nm.add(el("span", "md-id").text(m.display.empty() ? m.id : m.display));
          // capability badges: only the ones that are set, so the row stays short
          H caps = el("span", "md-caps");
          bool any_cap = false;
          if (m.vision) { caps.add(el("i", "fa fa-eye").attr("title", tr("视觉"))); any_cap = true; }
          if (m.audio) { caps.add(el("i", "fa fa-volume-high").attr("title", tr("音频"))); any_cap = true; }
          if (m.video) { caps.add(el("i", "fa fa-video").attr("title", tr("视频"))); any_cap = true; }
          if (m.pdf) { caps.add(el("i", "fa fa-file-pdf").attr("title", tr("PDF"))); any_cap = true; }
          if (m.structured) { caps.add(el("i", "fa fa-brackets-curly").attr("title", tr("结构化输出"))); any_cap = true; }
          if (!m.thinking_levels.empty()) { caps.add(el("i", "fa fa-brain").attr("title", tr("思考档位"))); any_cap = true; }
          if (any_cap) nm.add(caps);
          row.add(nm);
          row.add(el("span", "grow"));
          if (m.user_set) row.add(el("span", "md-tag").text(tr("自定义")));
          H acts2 = el("span", "md-acts");
          acts2.add(comp::icon_button("\u26a1", tr("测试"), [this, mid](const std::string&) {
            test_model(mid);
          }));
          if (m.user_set) {
            acts2.add(comp::icon_button("\u2715", tr("删除"), [this, mid](const std::string&) {
              delete_model(mid);
            }));
          }
          row.add(acts2);
          mlist.add(row);
        }
        if (st_.models.empty()) {
          mpanel.add(comp::empty_state(tr("还没有模型。点右上「↻」从 API 获取，或「+」手动新增。"),
                                       "", nullptr));
        } else if (shown == 0) {
          mpanel.add(comp::empty_state(tr("没有匹配的模型。"), "", nullptr));
        } else {
          mpanel.add(mlist);
        }
      }

      // ---- 下半部分：选中模型的高级设置 ----
      if (st_.model_creating || !st_.model_selected.empty()) {
        H adv2 = el("div", "md-adv");
        // The replay token is the model id, EXCEPT while creating: there the
        // "id" is whatever is being typed, so keying on it would replay the
        // animation on every keystroke.
        adv2.anim(anim::kEnter).anim_key(
            st_.model_creating ? std::string("md:new") : ("md:" + st_.model_selected));
        AppState::ModelRow& d = st_.model_draft;
        adv2.add(el("div", "md-adv-title").text(
            st_.model_creating ? tr("新增模型") : tr("模型设置")));
        if (st_.model_creating) {
          adv2.add(comp::field(tr("模型名"), comp::text_input(
              st_.model_new_id, "如 gpt-4o-mini",
              [this](const std::string& v) {
          // must re-render: the thinking-level preview below is derived from
          // this name (the focused value is not patched back, so no caret jump)
          update([&](AppState& s) { s.model_new_id = v; });
        }), tr("发给 API 的 model 字段")));
        }
        adv2.add(comp::field(tr("显示名"), comp::text_input(
            d.display, tr("缺省 = 模型名"),
            [this](const std::string& v) { st_.model_draft.display = v; })));
        adv2.add(comp::field(tr("启用"), comp::toggle(d.enabled, "",
            [this](const std::string&) {
          update([&](AppState& s) { s.model_draft.enabled = !s.model_draft.enabled; });
        }), tr("停用后不出现在会话的模型选择器里")));

        adv2.add(comp::section_title(tr("能力")));
        // Two per row: five full-width toggle rows made this block needlessly
        // tall, and the panel is already the taller of the two columns.
        // 工具调用 is NOT here: every model this app can use supports it, so a
        // per-model switch for it was a decision nobody makes.
        H caps_grid = el("div", "md-cap-grid");
        auto cap = [&](const char* label, bool value, const char* icon,
                       std::function<void()> flip) {
          H c = el("div", "md-cap");
          c.add(el("i", "fa fa-" + std::string(icon)));
          c.add(el("span", "md-cap-name").text(tr(label)));
          c.add(comp::toggle(value, "", [flip](const std::string&) { flip(); }));
          caps_grid.add(c);
        };
        cap("视觉", d.vision, "eye", [this]() {
          update([&](AppState& s) { s.model_draft.vision = !s.model_draft.vision; });
        });
        cap("音频", d.audio, "volume-high", [this]() {
          update([&](AppState& s) { s.model_draft.audio = !s.model_draft.audio; });
        });
        cap("视频", d.video, "video", [this]() {
          update([&](AppState& s) { s.model_draft.video = !s.model_draft.video; });
        });
        cap("PDF", d.pdf, "file-pdf", [this]() {
          update([&](AppState& s) { s.model_draft.pdf = !s.model_draft.pdf; });
        });
        cap("结构化输出", d.structured, "brackets-curly", [this]() {
          update([&](AppState& s) { s.model_draft.structured = !s.model_draft.structured; });
        });
        adv2.add(caps_grid);

        adv2.add(comp::section_title(tr("长度")));
        // Context length is NOT required: the API fetch fills it when the
        // endpoint reports one, otherwise the backend uses a sane default.
        adv2.add(comp::field(tr("上下文长度"), comp::text_input(
            d.context_len > 0 ? itos(static_cast<int>(d.context_len)) : std::string(),
            tr("如 1048576，留空按模型匹配"), [this](const std::string& v) {
          st_.model_draft.context_len = static_cast<long long>(std::atoi(v.c_str()));
        }), tr("可选：API 获取优先，留空按模型名自动匹配（默认 1M）")));
        adv2.add(comp::field(tr("最大输出"), comp::text_input(
            d.max_output > 0 ? itos(static_cast<int>(d.max_output)) : std::string(),
            "如 8192", [this](const std::string& v) {
          st_.model_draft.max_output = static_cast<long long>(std::atoi(v.c_str()));
        })));

        adv2.add(comp::section_title(tr("思考档位")));
        // Levels are a property of the MODEL, not a fixed global enum. Editing
        // them as one comma-separated line matches how people think about it
        // ("off, low, high") and is far less clicking than add-one-at-a-time.
        // The protocol values stay as typed; the Chinese names are only a
        // display translation used by the dropdowns elsewhere.
        std::vector<std::string> shown_levels = d.thinking_levels;
        if (st_.model_creating && shown_levels.empty() && !st_.model_new_id.empty()) {
          shown_levels = thinking_levels_for(st_.model_new_id);
        }
        std::string levels_text;
        for (size_t i = 0; i < shown_levels.size(); ++i) {
          if (!levels_text.empty()) levels_text += ", ";
          levels_text += shown_levels[i];
        }
        if (st_.model_creating) {
          // not saved yet: show what the coarse match will produce
          adv2.add(comp::field(tr("档位"), el("div", "hint").text(
              levels_text.empty() ? tr("该模型名没有匹配到档位")
                                  : (levels_text + tr("（保存后生效）")))));
        } else {
          adv2.add(comp::field(tr("档位"), comp::text_input(
              levels_text, tr("以逗号分隔，如 off, low, medium, high"),
              [this](const std::string& v) {
            // Parse on every keystroke: the text is the source of truth, and a
            // half-typed line ("off, lo") is still a valid list of one level.
            update([&](AppState& s) {
              s.model_draft.thinking_levels.clear();
              size_t i = 0;
              while (i <= v.size()) {
                size_t e = v.find(',', i);
                if (e == std::string::npos) e = v.size();
                std::string part = v.substr(i, e - i);
                size_t a = 0, b = part.size();
                while (a < b && (part[a] == ' ' || part[a] == '\t')) ++a;
                while (b > a && (part[b - 1] == ' ' || part[b - 1] == '\t')) --b;
                part = part.substr(a, b - a);
                if (!part.empty()) s.model_draft.thinking_levels.push_back(part);
                if (e == v.size()) break;
                i = e + 1;
              }
              // keep the default valid: if it vanished from the list, fall back
              // to the first level so saving cannot write a dangling value
              bool still = false;
              for (size_t k = 0; k < s.model_draft.thinking_levels.size(); ++k) {
                if (s.model_draft.thinking_levels[k] == s.model_draft.thinking_default) {
                  still = true;
                }
              }
              if (!still) {
                s.model_draft.thinking_default = s.model_draft.thinking_levels.empty()
                                                     ? std::string()
                                                     : s.model_draft.thinking_levels[0];
              }
            });
          }), levels_text.empty() ? tr("留空 = 不可配思考档") : ""));
          // Default level: a dropdown over the levels that actually exist, with
          // the Chinese preset names (off/low/high/xhigh/max ...).
          if (!d.thinking_levels.empty()) {
            std::vector<std::string> opts;
            int sel = 0;
            for (size_t i = 0; i < d.thinking_levels.size(); ++i) {
              opts.push_back(thinking_label(d.thinking_levels[i]));
              if (d.thinking_levels[i] == d.thinking_default) sel = static_cast<int>(i);
            }
            adv2.add(comp::field(tr("默认档位"), comp::select(
                opts, sel, [this](const std::string& v) {
              int idx = std::atoi(v.c_str());
              update([&](AppState& s) {
                if (idx >= 0 && idx < static_cast<int>(s.model_draft.thinking_levels.size())) {
                  s.model_draft.thinking_default = s.model_draft.thinking_levels[idx];
                }
              });
            })));
          }
        }

        adv2.add(comp::section_title(tr("失败重试")));
        adv2.add(comp::field(tr("重试次数"), comp::text_input(
            d.retry_max > 0 ? itos(d.retry_max) : std::string(), "0 = 用全局默认",
            [this](const std::string& v) {
          st_.model_draft.retry_max = std::atoi(v.c_str());
        })));
        adv2.add(comp::field(tr("退避毫秒"), comp::text_input(
            d.retry_backoff_ms > 0 ? itos(d.retry_backoff_ms) : std::string(), "如 500",
            [this](const std::string& v) {
          st_.model_draft.retry_backoff_ms = std::atoi(v.c_str());
        }), tr("首次退避，之后指数增长")));

        if (!st_.model_status.empty()) {
          adv2.add(el("div", "pv-status").text(st_.model_status));
        }
        H macts2 = el("div", "settings-actions");
        macts2.add(comp::button(tr("保存"), [this](const std::string&) { save_model(); },
                                "primary"));
        if (!st_.model_creating) {
          std::string mid = st_.model_selected;
          macts2.add(comp::button(tr("测试"), [this, mid](const std::string&) {
            test_model(mid);
          }));
        }
        macts2.add(comp::button(tr("取消"), [this](const std::string&) {
          update([&](AppState& s) {
            s.model_creating = false;
            s.model_selected.clear();
            s.model_draft = AppState::ModelRow();
            s.model_status.clear();
          });
        }, "ghost"));
        adv2.add(macts2);
        mpanel.add(adv2);
      }
      cols.add(mpanel);

      detail.add(cols);
    };
    
    if (st_.provider_creating && !st_.pv_template_picked) {
      // step 1: ONE grid of ways to add a provider. A subscription login and an
      // API endpoint are both "add a provider", so they share the card language
      // and the grid; the header no longer splits them into two pages.
      detail.add(comp::section_title(tr("新建供应商")));
      detail.add(comp::hint(tr(
          "订阅套餐登录后自动加入列表；API 供应商用模板预填 Endpoint 与请求头。")));
      H tpls = el("div", "pv-templates");
      auto open_plan_key = [this](const std::string& pid) {
        if (ui_remote()) {
          toast(tr("远程连接不能添加套餐：授权回调需要在本机浏览器完成"));
          return;
        }
        update([&](AppState& s) {
          s.plan_modal_open = true;
          s.plan_key_mode = true;
          s.plan_provider = pid;
          s.plan_status.clear();
          s.plan_error.clear();
          s.plan_key_draft.clear();
          s.plan_region = "intl";
        });
      };
      auto add_plan_option = [this, open_plan_key](const std::string& pid,
                                                   const std::string& auth) {
        if (auth == "apikey") open_plan_key(pid);
        else start_plan(pid);
      };
      // Unconnected subscriptions first, VISUALLY THE SAME CARD as a template:
      // brand mark, name, one line of what it is, one line of what happens next.
      for (size_t i = 0; i < st_.plan_catalog.size(); ++i) {
        const Json& p = st_.plan_catalog[i];
        std::string pid = jsonutil::get<std::string>(p, "id", "");
        if (pid.empty()) continue;
        bool connected = false;
        for (size_t k = 0; k < st_.plan_connections.size(); ++k) {
          if (jsonutil::get<std::string>(st_.plan_connections[k], "provider", "") ==
              pid) {
            connected = true;
            break;
          }
        }
        if (connected) continue;
        std::string name = jsonutil::get<std::string>(p, "name", pid);
        std::string auth = jsonutil::get<std::string>(p, "auth", "");
        H c = el("div", "pv-tpl pv-plan");
        c.on(EventKind::kClick, [add_plan_option, pid, auth](const std::string&) {
          add_plan_option(pid, auth);
        });
        H mark = el("span", "pv-tpl-mark");
        std::string brand = plan_brand(pid);
        if (!brand.empty()) {
          mark = el("span", "pv-tpl-mark brand");
          mark.add(comp::model_icon(brand, name, "mi-lg"));
        } else {
          size_t clen = first_utf8_len(name);
          mark.text(clen > 0 ? name.substr(0, clen) : "?");
        }
        c.add(mark);
        H pb = el("div", "pv-tpl-body");
        H pn = el("div", "pv-tpl-name");
        pn.add(el("span").text(name));
        pn.add(comp::badge(tr("套餐")));
        pb.add(pn);
        pb.add(el("div", "pv-tpl-desc").text(
            (auth == "apikey" ? tr("订阅 API Key")
                              : (auth == "poll" ? tr("OAuth 轮询") : tr("OAuth"))) +
            tr(" · 未连接")));
        pb.add(el("div", "pv-tpl-url").text(
            auth == "apikey"
                ? tr("粘贴官网控制台的套餐 API Key 即可接入")
                : tr("用浏览器登录订阅账号，完成后显示 5h / 周额度")));
        c.add(pb);
        H acts = el("div", "pv-plan-acts");
        acts.add(el("span", "pv-plan-act").text(
            auth == "apikey" ? tr("添加密钥") : tr("连接")));
        if (pid == "glm") {
          // GLM also mints a plain API key; keep that path reachable without
          // turning the card back into a second, different control set.
          H alt = el("span", "pv-plan-act alt").text(tr("API Key"));
          alt.on(EventKind::kClick, [open_plan_key, pid](const std::string&) {
            open_plan_key(pid);
          });
          acts.add(alt);
        }
        c.add(acts);
        tpls.add(c);
      }
      for (size_t i = 0; i < st_.provider_templates.size(); ++i) {
        const AppState::ProviderTemplate& t = st_.provider_templates[i];
        H c = el("div", "pv-tpl");
        std::string tid = t.id;
        c.on(EventKind::kClick, [this, tid](const std::string&) {
          begin_new_provider(tid);
        });
        // A brand mark from the local Lobe Icons set: the template id is the
        // brand key (openai/anthropic/gemini/...), so a grid of templates is
        // scannable by logo instead of by reading every name. Unknown ids fall
        // back to the first letter.
        H mark = el("span", "pv-tpl-mark");
        std::string brand = provider_brand_for_template(t.id);
        if (!brand.empty()) {
          mark = el("span", "pv-tpl-mark brand");
          mark.add(comp::model_icon(brand, t.name, "mi-lg"));
        } else {
          // FIRST UTF-8 CHARACTER, not the first byte. `substr(0,1)` cut a CJK
          // name in half; the invalid byte made the whole DOM batch script
          // invalid UTF-8, so WebView2 silently dropped the entire provider
          // template page (26 cards).
          size_t clen = first_utf8_len(t.name);
          mark.text(clen > 0 ? t.name.substr(0, clen) : "?");
        }
        c.add(mark);
        H tbody = el("div", "pv-tpl-body");
        tbody.add(el("div", "pv-tpl-name").text(t.name));
        tbody.add(el("div", "pv-tpl-desc").text(t.description));
        tbody.add(el("div", "pv-tpl-url").text(t.base_url));
        c.add(tbody);
        tpls.add(c);
      }
      detail.add(tpls);
    } else if (st_.provider_creating) {
      // step 2: the form (template already applied)
      H back = el("div", "pv-back");
      back.add(comp::button(tr("\u2190 重新选择模板"), [this](const std::string&) {
        update([&](AppState& s) { s.pv_template_picked = false; });
      }, "ghost"));
      detail.add(back);
      build_form(true);
    } else if (st_.provider_selected.empty()) {
      detail.add(comp::empty_state(tr("从左侧选择一个供应商，或点「新建」"), "", nullptr));
    } else {
      build_form(false);
    }
    two.add(detail);
    body.add(two);
  } else if (sec == "subagents") {
    // --- 子代理 ---
    body.add(comp::section_title(tr("子代理")));
    for (size_t i = 0; i < st_.preset_agents.size(); ++i) {
      const AppState::PresetRow& a = st_.preset_agents[i];
      H row = el("div", "settings-row");
      row.add(el("span", "sr-name").text(a.name));
      row.add(el("span", "dim grow").text(a.description));
      if (a.read_only) row.add(comp::badge(tr("只读")));
      bool enabled = a.enabled;
      std::string name = a.name;
      row.add(comp::toggle(enabled, "", [this, name, enabled](const std::string&) {
        Json v = !enabled;
        call_async("settings.set",
                   Json{{"key", "subagents." + name + ".enabled"}, {"value", v}},
                   [this, name, v](const BackendResult& r) {
          if (!r.ok) return;
          update([&](AppState& s) {
            for (size_t k = 0; k < s.preset_agents.size(); ++k) {
              if (s.preset_agents[k].name == name) s.preset_agents[k].enabled = v;
            }
          });
        });
      }));
      // Which model this agent uses. Same picker component as everywhere else,
      // plus "inherit the session's model" as an explicit choice - a text field
      // here let a typo look like a valid model name.
      std::string cur = sv_str(st_.settings_values, "subagents." + name + ".model", "");
      std::string owner = "subagent_" + name;
      row.add(build_model_field(owner, "subagents." + name + ".model", cur,
                                tr("继承会话")));
      body.add(row);
    }
    body.add(comp::section_title(tr("上限")));
    // 默认 16：emit_steps 的 N 步图在 4 个槽位下会变成多轮串行波次，超过 4 个的
    // 步骤以前直接 kBusy 失败。达到上限现在是排队等待，不是失败。
    H par_row = el("div", "stepper");
    par_row.add(comp::icon_button("\u2212", tr("减少"), [this](const std::string&) {
      int n = sv_int(st_.settings_values, "subagents.maxParallel", 16);
      set_setting("subagents.maxParallel", n > 1 ? n - 1 : 1);
    }));
    par_row.add(el("span", "stepper-value").text(
        itos(sv_int(st_.settings_values, "subagents.maxParallel", 16)) + tr(" 个")));
    par_row.add(comp::icon_button("+", tr("增加"), [this](const std::string&) {
      int n = sv_int(st_.settings_values, "subagents.maxParallel", 16);
      set_setting("subagents.maxParallel", n < 32 ? n + 1 : 32);
    }));
    body.add(comp::field(tr("并行上限"), par_row));
    H dep_row = el("div", "stepper");
    dep_row.add(comp::icon_button("\u2212", tr("减少"), [this](const std::string&) {
      int n = sv_int(st_.settings_values, "subagents.maxDepth", 3);
      set_setting("subagents.maxDepth", n > 1 ? n - 1 : 1);
    }));
    dep_row.add(el("span", "stepper-value").text(
        itos(sv_int(st_.settings_values, "subagents.maxDepth", 3)) + tr(" 层")));
    dep_row.add(comp::icon_button("+", tr("增加"), [this](const std::string&) {
      int n = sv_int(st_.settings_values, "subagents.maxDepth", 3);
      set_setting("subagents.maxDepth", n < 8 ? n + 1 : 8);
    }));
    body.add(comp::field(tr("嵌套深度"), dep_row));
} else if (sec == "model_prefs") {
    // --- 模型偏好 ---
    // NOTE: 子代理's own model lives on the 子代理 page (each agent picks its
    // own); a second, global "subagent default" here just duplicated it.
    body.add(comp::section_title(tr("语言")));
    // 模型输出语言：默认"不指定"，让模型自己决定。以前是"跟随系统"，但那等于
    // 把界面语言当成模型指令，用户并没有这么要求过。
    body.add(comp::field(tr("输出语言"), comp::select(
        std::vector<std::string>{tr("不指定"), "中文", "English"},
        sv_str(st_.settings_values, "model.outputLang", "") == "zh" ? 1
            : sv_str(st_.settings_values, "model.outputLang", "") == "en" ? 2 : 0,
        [this](const std::string& v) {
      int idx = std::atoi(v.c_str());
      const char* langs[3] = {"", "zh", "en"};
      set_setting("model.outputLang", langs[idx < 0 || idx > 2 ? 0 : idx]);
    }), tr("不指定 = 由模型自行决定")));
    body.add(comp::field(tr("思考语言"), comp::select(
        std::vector<std::string>{tr("不指定"), "中文", "English"},
        st_.thinking_lang == "zh" ? 1 : st_.thinking_lang == "en" ? 2 : 0,
        [this](const std::string& v) {
      int idx = std::atoi(v.c_str());
      const char* langs[3] = {"", "zh", "en"};
      std::string l = langs[idx < 0 || idx > 2 ? 0 : idx];
      update([&](AppState& s) { s.thinking_lang = l; });
      set_setting("model.thinkingLang", l);
      // The backend caches the language for skill/MCP descriptions. Writing the
      // setting alone left it at the old value until the next restart.
      call_async("thinking.setLang", Json{{"lang", l.empty() ? "auto" : l}});
    }), tr("影响工具/skill 说明的双语选择")));

    body.add(comp::section_title(tr("失败重试")));
    // The GLOBAL retry policy. The per-model fields already existed, but a model
    // that did not override them had no visible global value to inherit, and the
    // backend never read one at all (the defaults were hard-coded).
    body.add(comp::field(tr("重试次数"), comp::text_input(
        itos(sv_int(st_.settings_values, "model.retry.max", 3)), "3",
        nullptr,
        [this](const std::string& v) {
      int n = std::atoi(v.c_str());
      if (n < 0) n = 0;
      if (n > 10) n = 10;
      set_setting("model.retry.max", n);
    },
        [this](const std::string& v) {
      int n = std::atoi(v.c_str());
      if (n < 0) n = 0;
      if (n > 10) n = 10;
      set_setting("model.retry.max", n);
    }), tr("网络/5xx/429 等失败自动重试（0=不重试）；余额不足、主机不可达不重试")));
    body.add(comp::field(tr("退避基数"), comp::text_input(
        itos(sv_int(st_.settings_values, "model.retry.backoffMs", 1000)), "1000",
        nullptr,
        [this](const std::string& v) {
      int n = std::atoi(v.c_str());
      if (n < 100) n = 100;
      set_setting("model.retry.backoffMs", n);
    },
        [this](const std::string& v) {
      int n = std::atoi(v.c_str());
      if (n < 100) n = 100;
      set_setting("model.retry.backoffMs", n);
    }), tr("毫秒；按 1x/2x/4x 递增")));

    body.add(comp::section_title(tr("压缩")));
    // ONE control. The threshold triggers a FULL compression of the history.
    // Short view is not a setting and not part of the threshold: it is only the
    // automatic fallback when the CURRENT model window cannot hold the prompt
    // (e.g. the user switched to a smaller-window model), and the UI says so.
    body.add(comp::field(tr("上下文水位阈值"), comp::select(
        std::vector<std::string>{"60%", "70%", "80%", "90%", tr("关闭")},
        [&]() {
          int n = sv_int(st_.settings_values, "history.compressAtPct", 80);
          return n <= 0 ? 4 : n <= 60 ? 0 : n <= 70 ? 1 : n <= 80 ? 2 : 3;
        }(),
        [this](const std::string& v) {
      int idx = std::atoi(v.c_str());
      const int vals[5] = {60, 70, 80, 90, 0};
      set_setting("history.compressAtPct", vals[idx < 0 || idx > 4 ? 4 : idx]);
    }), tr("达到后全量压缩历史")));
    // This page used to carry three more knobs. Only the threshold above is a
    // real control:
    //   * "保留最近轮数" - the number of full turns kept when compaction runs is an
    //     internal detail (a constant now); exposing it asked the user to tune
    //     something they cannot observe.
    //   * "立即压缩当前会话" - it only set a flag consumed by the NEXT turn, so
    //     pressing it changed nothing visible and read as broken.
    //   * "最近轮次" window / "token 硬上限" - removed earlier: both compacted on
    //     every turn regardless of the water level.
    // The water-level threshold is the one automatic trigger and the only knob.

    body.add(comp::section_title(tr("摘要")));
    // 摘要默认继承会话模型：只有在需要便宜模型时才有必要单独指定
    body.add(comp::field(tr("摘要模型"),
                         build_model_field("model_pref_summary",
                                           "model.pref.summary.model",
                                           sv_str(st_.settings_values,
                                                  "model.pref.summary.model", ""),
                                           tr("继承会话"))));
  } else if (sec == "mcp") {
    // --- MCP（外部工具包）---
    // MCP 和 Skill 分成两页：两者都可能有很长的列表，探测/导入/新建的流程也不
    // 一样，塞在一页里两边都挤。这一页只管"模型能自主调用的外部工具"。
    H head = el("div", "settings-actions");
    head.add(comp::button(tr("自动探测"), [this](const std::string&) { detect_mcp(); },
                          "primary"));
    head.add(comp::button(tr("手动导入"), [this](const std::string&) {
      call_async("project.pickFolder", Json::object(), [this](const BackendResult& r) {
        if (!r.ok) return;
        std::string path = jsonutil::get<std::string>(r.data, "path", "");
        if (path.empty()) return;
        // mcp_import reads a directory of MCP packages; it is the bulk form of
        // add_mcp and does not need the per-entry dialog.
        call_async("mcp.import", Json{{"dir", path}},
                   [this](const BackendResult& r2) {
          if (!r2.ok) {
            toast(tr("导入失败：") + r2.message);
            return;
          }
          int n = static_cast<int>(jsonutil::get_int(r2.data, "added", 0));
          // mcp_import reports the whole registry rather than a count; say what
          // happened without inventing a number the backend did not send.
          if (n > 0) toast(tr("已导入 ") + itos(n) + tr(" 个 MCP"));
          else toast(tr("已导入"));
          load_mcp_tools();
        });
      });
    }, "ghost"));
    body.add(head);
    body.add(comp::search_box(st_.mcp_filter, tr("搜索 MCP"),
                              [this](const std::string& v) {
      update([&](AppState& s) { s.mcp_filter = v; });
    }));
    size_t shown = 0;
    H list = el("div", "mcp-list");
    // Built-in MCP entries (browser-control, lsp) live in the same registry as
    // skills because the load flow is shared, but they are MCP: the model calls
    // them, the user cannot type /lsp. Listing them under Skill was wrong.
    for (size_t i = 0; i < st_.skills.size(); ++i) {
      const AppState::SkillRow& sk = st_.skills[i];
      if (sk.kind != "mcp") continue;
      std::string label = sk.title.empty() ? sk.name : sk.title;
      if (!st_.mcp_filter.empty() &&
          label.find(st_.mcp_filter) == std::string::npos &&
          sk.name.find(st_.mcp_filter) == std::string::npos) {
        continue;
      }
      ++shown;
      H card = el("div", "mcp-card");
      H top = el("div", "mcp-card-top");
      top.add(el("span", "mcp-card-name").text(label));
      top.add(comp::badge(tr("内置")));
      top.add(el("span", "grow"));
      card.add(top);
      if (!sk.description.empty()) {
        card.add(el("div", "mcp-card-desc").text(sk.description));
      }
      list.add(card);
    }
    for (size_t i = 0; i < st_.mcp_tools.size(); ++i) {
      const AppState::McpRow& m = st_.mcp_tools[i];
      if (!st_.mcp_filter.empty() &&
          m.name.find(st_.mcp_filter) == std::string::npos &&
          m.dir.find(st_.mcp_filter) == std::string::npos) {
        continue;
      }
      ++shown;
      H card = el("div", m.enabled ? "mcp-card" : "mcp-card off");
      H top = el("div", "mcp-card-top");
      top.add(el("span", "mcp-card-name").text(m.name));
      top.add(el("span", "grow"));
      std::string name = m.name;
      bool en = m.enabled;
      top.add(comp::toggle(en, "", [this, name, en](const std::string&) {
        toggle_mcp(name, !en);
      }));
      card.add(top);
      // A server entry shows its command/url - that is what identifies it. A
      // bare directory is the older "folder import" shape and says so instead of
      // pretending to be a server definition.
      if (!m.server_command.empty() || !m.server_url.empty()) {
        std::string line = !m.server_command.empty() ? m.server_command : m.server_url;
        for (size_t k = 0; k < m.server_args.size(); ++k) line += " " + m.server_args[k];
        card.add(el("div", "mcp-card-path").text(line));
      } else if (!m.dir.empty()) {
        card.add(el("div", "mcp-card-path").text(m.dir));
      }
      if (!m.description.empty()) {
        card.add(el("div", "mcp-card-desc").text(m.description));
      }
      H acts = el("div", "mcp-card-acts");
      acts.add(comp::button(tr("移除"), [this, name](const std::string&) {
        remove_mcp(name);
      }, "ghost"));
      card.add(acts);
      list.add(card);
    }
    if (st_.mcp_tools.empty() && shown == 0) {
      // 空列表只说"暂无"，不再在下面挂一个新建表单——那看起来像表单才是主体
      body.add(comp::empty_state(
          tr("暂无 MCP。点「自动探测」扫描常见位置，或用「手动导入」选择目录。"),
          "", nullptr));
    } else if (shown == 0) {
      body.add(comp::empty_state(tr("没有匹配的 MCP。"), "", nullptr));
    } else {
      body.add(list);
    }
  } else if (sec == "skills") {
    // --- Skill ---
    // Skills are the ONLY "/命令" the user can type themselves (MCP commands and
    // subagents are model-invoked only), so this page is about what you can call.
    H head = el("div", "settings-actions");
    head.add(comp::button(tr("新建"), [this](const std::string&) {
      // A user skill is just a name + title + body; the body is what the model
      // receives when it loads it. Creating one here avoids hand-editing a
      // markdown file for what is often a two-line instruction.
      update([&](AppState& s) {
        s.skill_new_name.clear();
        s.skill_new_title.clear();
        s.skill_new_body.clear();
        s.skill_creating = true;
      });
    }, "ghost"));
    head.add(comp::button(tr("自动探测"), [this](const std::string&) { detect_skills(); },
                          "primary"));
    head.add(comp::button(tr("手动导入"), [this](const std::string&) {
      call_async("project.pickFolder", Json::object(), [this](const BackendResult& r) {
        if (!r.ok) return;
        std::string path = jsonutil::get<std::string>(r.data, "path", "");
        if (path.empty()) return;
        update([&](AppState& s) { s.skill_new_dir = path; });
        add_skill();
      });
    }, "ghost"));
    body.add(head);
    if (st_.skill_creating) {
      H form = el("div", "mcp-card");
      form.add(comp::field(tr("名称"), comp::text_input(
          st_.skill_new_name, "my-skill", [this](const std::string& v) {
        st_.skill_new_name = v;  // no re-render while typing
      }), tr("用小写字母和连字符；调用时写 /名称")));
      form.add(comp::field(tr("标题"), comp::text_input(
          st_.skill_new_title, tr("显示名称"), [this](const std::string& v) {
        st_.skill_new_title = v;
      })));
      form.add(comp::field(tr("内容"), comp::textarea(
          st_.skill_new_body, tr("这个 skill 给模型的说明…"),
          [this](const std::string& v) { st_.skill_new_body = v; },
          nullptr)));
      H acts = el("div", "settings-actions");
      acts.add(comp::button(tr("创建"), [this](const std::string&) {
        if (st_.skill_new_name.empty()) {
          toast(tr("名称不能为空"));
          return;
        }
        call_async("skill.create",
                   Json{{"name", st_.skill_new_name},
                        {"title", st_.skill_new_title},
                        {"description", st_.skill_new_body.substr(0, 120)},
                        {"body", st_.skill_new_body}},
                   [this](const BackendResult& r) {
          if (!r.ok) {
            toast(tr("创建失败：") + r.message);
            return;
          }
          update([&](AppState& s) { s.skill_creating = false; });
          load_skills();
        });
      }, "primary"));
      acts.add(comp::button(tr("取消"), [this](const std::string&) {
        update([&](AppState& s) { s.skill_creating = false; });
      }, "ghost"));
      form.add(acts);
      body.add(form);
    }
    body.add(comp::search_box(st_.skill_filter, tr("搜索 Skill"),
                              [this](const std::string& v) {
      update([&](AppState& s) { s.skill_filter = v; });
    }));
    size_t shown = 0;
    H list = el("div", "mcp-list");
    for (size_t i = 0; i < st_.skills.size(); ++i) {
      const AppState::SkillRow& sk = st_.skills[i];
      // Built-in MCP entries are listed on the MCP page, not here: this page is
      // "commands you can type", and /lsp is not one of them.
      if (sk.kind == "mcp") continue;
      std::string label = sk.title.empty() ? sk.name : sk.title;
      if (!st_.skill_filter.empty() &&
          label.find(st_.skill_filter) == std::string::npos &&
          sk.name.find(st_.skill_filter) == std::string::npos) {
        continue;
      }
      ++shown;
      H card = el("div", "mcp-card");
      H top = el("div", "mcp-card-top");
      top.add(el("span", "mcp-card-name").text(label));
      if (!sk.loadable) top.add(comp::badge(tr("常驻")));
      top.add(el("span", "grow"));
      std::string name = sk.name;
      top.add(comp::icon_button("eye", tr("查看内容"), [this, name](const std::string&) {
        call_async("skill.load", Json{{"name", name}},
                   [this, name](const BackendResult& r) {
          toast(r.ok ? (tr("已加载 skill：") + name) : (tr("加载失败：") + r.message));
        });
      }));
      // Enable/disable: a disabled skill stays visible here (you can turn it back
      // on) but stops being offered to the model and in the / command menu.
      {
        bool enabled = sk.enabled;
        top.add(comp::toggle(enabled, "", [this, name, enabled](const std::string&) {
          call_async("skill.setEnabled", Json{{"name", name}, {"enabled", !enabled}},
                     [this](const BackendResult& r) {
            if (!r.ok) {
              toast(tr("操作失败：") + r.message);
              return;
            }
            load_skills();
          });
        }));
      }
      if (sk.user) {
        top.add(comp::icon_button("trash", tr("删除"), [this, name](const std::string&) {
          call_async("skill.remove", Json{{"name", name}},
                     [this](const BackendResult& r) {
            if (!r.ok) {
              toast(tr("删除失败：") + r.message);
              return;
            }
            toast(tr("已删除"));
            load_skills();
          });
        }));
      }
      card.add(top);
      card.add(el("div", "mcp-card-path").text("/" + sk.name +
                                               (sk.dir.empty() ? "" : ("  ·  " + sk.dir))));
      if (!sk.description.empty()) {
        card.add(el("div", "mcp-card-desc").text(sk.description));
      }
      list.add(card);
    }
    if (shown == 0) {
      body.add(comp::empty_state(
          st_.skills.empty()
              ? tr("暂无 Skill。点「自动探测」扫描常见位置，或用「手动导入」选择目录。")
              : tr("没有匹配的 Skill。"),
          "", nullptr));
    } else {
      body.add(list);
    }
  } else if (sec == "memory") {
    // --- 长期记忆 ---
    // 这不是一张用户维护的 KV 表：它是**模型自己以 note 形式写下的提醒**，
    // 用户在这里只是复核/删除/手动补一条。所以按"便签"呈现（内容为主），而不是
    // 键值对表格。
    body.add(comp::section_title(tr("长期记忆")));
    body.add(comp::hint(tr("模型在对话中自行记下的提醒；你可以编辑或删除")));
    if (st_.long_memory.empty()) {
      // 空状态不再带一句解释文字：上面那行 hint 已经把这件事说清楚了，
      // 两句"还没有…"叠在一起只是噪音。
      body.add(comp::empty_state(tr(""), "", nullptr));
    }
    for (size_t i = 0; i < st_.long_memory.size(); ++i) {
      H card = el("div", "note-card");
      H top = el("div", "note-top");
      top.add(el("span", "note-title").text(st_.long_memory[i].first));
      top.add(el("span", "grow"));
      std::string k = st_.long_memory[i].first;
      top.add(comp::icon_button("trash", tr("删除"), [this, k](const std::string&) {
        remove_kv("model.longMemory", k);
      }));
      card.add(top);
      card.add(el("div", "note-body").text(st_.long_memory[i].second));
      body.add(card);
    }
    H madd = el("div", "pv-header-add");
    madd.add(comp::text_input(st_.mem_new_key, tr("标题"),
                              [this](const std::string& v) { st_.mem_new_key = v; }));
    madd.add(comp::text_input(st_.mem_new_value, tr("内容"),
                              [this](const std::string& v) { st_.mem_new_value = v; }));
    madd.add(comp::button(tr("记一条"), [this](const std::string&) {
      add_kv("model.longMemory", st_.mem_new_key, st_.mem_new_value);
    }, "ghost"));
    body.add(madd);
  } else if (sec == "appearance") {
    // 外观：调色板 / 深浅 / 语言 / 字体 / 代码高亮。每一项都直接生效（写设置 +
    // 立即 apply_appearance），所以没有"保存"按钮，也不需要解释性文字。
    body.add(comp::section_title(tr("主题")));
    struct PaletteRow {
      const char* id;
      const char* label;
    };
    static const PaletteRow kPalettes[] = {
        {"default", "默认蓝"}, {"slate", "石板灰"},
        {"forest", "森林绿"}, {"plum", "紫罗兰"}, {"amber", "琥珀橙"},
    };
    H swatches = el("div", "palette-row");
    for (size_t i = 0; i < sizeof(kPalettes) / sizeof(kPalettes[0]); ++i) {
      std::string id = kPalettes[i].id;
      bool active = st_.ui_theme == id;
      H sw = el("div", active ? "palette-swatch active" : "palette-swatch");
      sw.on(EventKind::kClick, [this, id](const std::string&) {
        update([&](AppState& s) { s.ui_theme = id; });
        set_setting("ui.theme", id);
        apply_appearance();
      });
      H dot = el("span", "palette-dot palette-preview-" + id);
      sw.add(dot);
      sw.add(el("span", "palette-name").text(tr(kPalettes[i].label)));
      swatches.add(sw);
    }
    body.add(swatches);
    body.add(comp::field(tr("深浅"), comp::select(
        std::vector<std::string>{tr("跟随系统"), tr("浅色"), tr("深色")},
        st_.ui_mode == "light" ? 1 : st_.ui_mode == "dark" ? 2 : 0,
        [this](const std::string& v) {
      int idx = std::atoi(v.c_str());
      const char* modes[3] = {"auto", "light", "dark"};
      std::string m = modes[idx < 0 || idx > 2 ? 0 : idx];
      update([&](AppState& s) { s.ui_mode = m; });
      set_setting("ui.mode", m);
      apply_appearance();
    })));

    body.add(comp::section_title(tr("语言")));
    body.add(comp::field(tr("界面语言"), comp::select(
        std::vector<std::string>{tr("跟随系统"), "中文", "English"},
        st_.ui_lang == "zh" ? 1 : st_.ui_lang == "en" ? 2 : 0,
        [this](const std::string& v) {
      int idx = std::atoi(v.c_str());
      const char* langs[3] = {"auto", "zh", "en"};
      set_setting("ui.language", langs[idx < 0 || idx > 2 ? 0 : idx]);
    }), tr("只影响界面文字，不影响模型输出")));
    // NOTE: 思考语言 lives under 模型偏好 (it is a model instruction, not a UI
    // appearance setting), together with 输出语言.

    body.add(comp::section_title(tr("字体")));
    // Font choices are free text with a datalist of common families: a picker
    // cannot know what the OS has, and typing a family is what a desktop app
    // does anyway. Empty = the built-in stack.
    H ui_font_in = comp::text_input(st_.ui_font, tr("系统默认"),
                                    [this](const std::string& v) {
      st_.ui_font = v;
    }, [this](const std::string&) {
      set_setting("ui.font.family", st_.ui_font);
      apply_appearance();
    });
    ui_font_in.on(EventKind::kBlur, [this](const std::string&) {
      set_setting("ui.font.family", st_.ui_font);
      apply_appearance();
    });
    body.add(comp::field(tr("界面字体"), ui_font_in));
    H mono_in = comp::text_input(st_.ui_mono, tr("系统默认"),
                                 [this](const std::string& v) { st_.ui_mono = v; },
                                 [this](const std::string&) {
      set_setting("ui.font.monoFamily", st_.ui_mono);
      apply_appearance();
    });
    mono_in.on(EventKind::kBlur, [this](const std::string&) {
      set_setting("ui.font.monoFamily", st_.ui_mono);
      apply_appearance();
    });
    body.add(comp::field(tr("等宽字体"), mono_in));
    // A size stepper rather than a free number: the value has a sane range and
    // stepping is how people actually adjust it.
    H size_row = el("div", "stepper");
    size_row.add(comp::icon_button("\u2212", tr("减小"), [this](const std::string&) {
      int n = st_.ui_font_size > 0 ? st_.ui_font_size : 14;
      n = n > 10 ? n - 1 : 10;
      update([&](AppState& s) { s.ui_font_size = n; });
      set_setting("ui.font.size", n);
      apply_appearance();
    }));
    size_row.add(el("span", "stepper-value").text(
        itos(st_.ui_font_size > 0 ? st_.ui_font_size : 14) + " px"));
    size_row.add(comp::icon_button("+", tr("增大"), [this](const std::string&) {
      int n = st_.ui_font_size > 0 ? st_.ui_font_size : 14;
      n = n < 24 ? n + 1 : 24;
      update([&](AppState& s) { s.ui_font_size = n; });
      set_setting("ui.font.size", n);
      apply_appearance();
    }));
    body.add(comp::field(tr("字号"), size_row));

    body.add(comp::section_title(tr("代码")));
    body.add(comp::field(tr("语法高亮"), comp::toggle(
        sv_bool(st_.settings_values, "ui.codeHighlight", true), "",
        [this](const std::string&) {
      bool cur = sv_bool(st_.settings_values, "ui.codeHighlight", true);
      set_setting("ui.codeHighlight", !cur);
      apply_appearance();
    })));
  } else if (sec == "session_defaults") {
    body.add(comp::section_title(tr("会话默认")));
    body.add(comp::hint(tr("只影响新会话；已有会话不受影响")));
    // 模型：用同一套模型选择器组件（和输入框上的那个是同一个），而不是让用户
    // 手打模型名——手打的名字拼错了只有到调用时才知道。
    body.add(comp::field(tr("默认模型"),
                         build_model_field("session_default_model",
                                           "session.default.model",
                                           sv_str(st_.settings_values,
                                                  "session.default.model", ""),
                                           tr("继承全局"))));
    // 思考档位因模型而异，所以这里不写死 off/low/medium/high：档位取自当前
    // 默认模型粗匹配出来的那份表（没设默认模型时给会话模型的档位）。
    {
      std::string model_for_levels = sv_str(st_.settings_values, "session.default.model", "");
      if (model_for_levels.empty()) model_for_levels = st_.model;
      std::vector<std::string> lv = thinking_levels_for(model_for_levels);
      std::vector<std::string> opts;
      opts.push_back(tr("继承模型默认"));
      for (size_t i = 0; i < lv.size(); ++i) opts.push_back(thinking_label(lv[i]));
      std::string cur = sv_str(st_.settings_values, "session.default.thinking", "");
      int sel = 0;
      for (size_t i = 0; i < lv.size(); ++i) {
        if (lv[i] == cur) sel = static_cast<int>(i) + 1;
      }
      H lvl = comp::select(opts, sel, [this, lv](const std::string& v) {
        int idx = std::atoi(v.c_str());
        std::string val = (idx <= 0 || idx > static_cast<int>(lv.size()))
                              ? std::string() : lv[idx - 1];
        set_setting("session.default.thinking", val);
      });
      body.add(comp::field(tr("默认思考档"), lvl,
                           lv.empty() ? tr("该模型没有可配档位") : ""));
    }
    // ONE default mode. 文件权限 and 自动模式 used to be two independent
    // settings, which produced six combinations for three real behaviours -
    // "full" and "permissive" gated the same things and auto only worked with
    // one of them. The stored keys stay the same (filePerm + autoMode) so old
    // sessions keep their meaning; this page writes them as a pair.
    {
      std::vector<comp::ChoiceOption> modes;
      comp::ChoiceOption o;
      o.value = "manual";
      o.icon = "hand";
      o.title = tr("手动");
      o.desc = tr("每次写文件、执行命令都先询问");
      modes.push_back(o);
      o.value = "semi";
      o.icon = "shield-halved";
      o.title = tr("半自动");
      o.desc = tr("放手执行；每轮结束后等你手动继续");
      modes.push_back(o);
      o.value = "auto";
      o.icon = "robot";
      o.title = tr("自动");
      o.desc = tr("完全放手；自动连续执行直到任务完成");
      modes.push_back(o);
      o.value = "remember";
      o.icon = "clock";
      o.title = tr("记忆上次");
      o.desc = tr("新会话沿用上一次会话的选择");
      modes.push_back(o);
      body.add(comp::section_title(tr("默认模式")));
      const bool remember =
          sv_bool(st_.settings_values, "session.default.filePermRemember", false) ||
          sv_bool(st_.settings_values, "session.default.autoModeRemember", false);
      const std::string cur =
          remember ? "remember"
                   : (sv_bool(st_.settings_values, "session.default.autoMode", false)
                          ? "auto"
                          : (sv_str(st_.settings_values,
                                    "session.default.filePerm", "permissive") ==
                                     "approve"
                                 ? "manual"
                                 : "semi"));
      body.add(comp::choice_list(modes, cur, [this](const std::string& v) {
        if (v == "remember") {
          set_setting("session.default.filePermRemember", true);
          set_setting("session.default.autoModeRemember", true);
          return;
        }
        set_setting("session.default.filePermRemember", false);
        set_setting("session.default.autoModeRemember", false);
        const std::string perm = v == "manual" ? "approve" : "full";
        set_setting("session.default.filePerm", perm);
        set_setting("session.default.autoMode", v == "auto");
      }));
    }
    // 工作偏好：三个轴的默认值。
    //
    // 输入框上的那个 popup 是“现在就改”的快捷入口，这里是“以后都这样”——
    // 两者写同一组 work.* 键，所以改这里等于改默认，改 popup 等于改当前选择。
    // 与上面的模型/模式不同，这三个键是全局读的（build_context 每轮读一次），
    // 所以改完对现有会话的下一轮也生效，不只是新会话。
    body.add(comp::section_title(tr("工作偏好")));
    body.add(comp::hint(tr("输入框旁的 popup 是临时改；这里改的是默认，对所有会话的下一轮生效。")));
    {
      struct PrefAxis {
        std::string key;
        std::string title;
        std::string def;
        std::vector<comp::ChoiceOption> opts;
      };
      std::vector<PrefAxis> axes;
      {
        PrefAxis a;
        a.key = "work.delegation";
        a.title = tr("子代理");
        a.def = "step";
        comp::ChoiceOption o;
        o.value = "none"; o.icon = "ban"; o.title = tr("不用子代理");
        o.desc = tr("所有工作都在主会话里做"); a.opts.push_back(o);
        o.value = "step"; o.icon = "shoe-prints"; o.title = tr("一步步做");
        o.desc = tr("逐项 complete_step，主代理调度"); a.opts.push_back(o);
        o.value = "parallel"; o.icon = "bolt"; o.title = tr("并行高效完成");
        o.desc = tr("互不依赖的项用 emit_steps 一次发射"); a.opts.push_back(o);
        axes.push_back(a);
      }
      {
        PrefAxis a;
        a.key = "work.cadence";
        a.title = tr("节奏");
        a.def = "report";
        comp::ChoiceOption o;
        o.value = "report"; o.icon = "bullhorn"; o.title = tr("及时汇报");
        o.desc = tr("每完成一轮就汇报"); a.opts.push_back(o);
        o.value = "long"; o.icon = "hourglass-half"; o.title = tr("长时间执行");
        o.desc = tr("plan 完成后目标未达成就开新 plan 继续"); a.opts.push_back(o);
        axes.push_back(a);
      }
      {
        PrefAxis a;
        a.key = "work.design";
        a.title = tr("设计者");
        a.def = "model";
        comp::ChoiceOption o;
        o.value = "model"; o.icon = "wand-magic-sparkles"; o.title = tr("模型设计");
        o.desc = tr("设计细节自己定并说明理由"); a.opts.push_back(o);
        o.value = "user"; o.icon = "user-pen"; o.title = tr("用户指定");
        o.desc = tr("架构/接口/命名/交互先问用户"); a.opts.push_back(o);
        axes.push_back(a);
      }
      for (size_t i = 0; i < axes.size(); ++i) {
        const PrefAxis& a = axes[i];
        std::string cur = sv_str(st_.settings_values, a.key, a.def);
        std::string key = a.key;
        body.add(comp::field(
            a.title,
            comp::choice_list(a.opts, cur.empty() ? std::string(a.def) : cur,
                              [this, key](const std::string& v) {
            set_setting(key, v);
          })));
      }
    }
    // Enter behaviour. It used to be removed because it had no visible effect -
    // the composer always sent on Enter, so the setting was a lie. It is back
    // now that it IS wired: the textarea carries data-enter-send, the DOM
    // adapter's key handler reads it, and the value is pushed to the session
    // (session.setEnterSend) so a reload keeps it.
    body.add(comp::section_title(tr("Enter 行为")));
    {
      std::vector<comp::ChoiceOption> enter;
      comp::ChoiceOption o;
      o.value = "enter";
      o.icon = "arrow-right-to-bracket";
      o.title = tr("Enter 发送");
      o.desc = tr("Shift+Enter 换行");
      enter.push_back(o);
      o.value = "ctrlEnter";
      o.icon = "keyboard";
      o.title = tr("Ctrl+Enter 发送");
      o.desc = tr("Enter 直接换行，适合多行输入");
      enter.push_back(o);
      std::string cur = sv_str(st_.settings_values, "session.default.enterSend", "enter");
      body.add(comp::choice_list(enter, cur == "ctrlEnter" ? "ctrlEnter" : "enter",
                                 [this](const std::string& v) {
        apply_enter_binding(v);
      }));
    }
  } else if (sec == "webserver") {
    body.add(comp::section_title(tr("Web 服务")));
    body.add(el("div", "field-hint").text(tr(
        "Web 版用这个服务提供本机界面；Webview / WhaleUI 版有原生窗口。"
        "“开启局域网服务”打开后三个版本都会监听 0.0.0.0，其他设备可访问。"
        "只有设置值真的改变时才会重新监听；当前网页在端口变化后会跳到新地址。"
        "本机访问始终免密，密码只约束远程来源。")));
    // 监听地址：两个明确的选项，而不是让人填 IP。绝大多数人只需要"仅本机"和
    // "局域网/远程"两种；填错 IP 的结果是服务器起不来，而错误信息在远程端看不见。
    // ONE switch: "是否开启局域网服务". It is not a choice between "local vs
    // LAN" - the Web build always has a local server, and a native window has no
    // local server at all. The switch only decides whether 0.0.0.0 (LAN/remote)
    // is opened, and that is meaningful in every variant.
    {
      std::string host = sv_str(st_.settings_values, "server.host", "127.0.0.1");
      bool lan = host == "0.0.0.0";
      body.add(comp::field(
          tr("开启局域网服务"),
          comp::toggle(lan, "", [this, lan](const std::string&) {
        bool next = !lan;
        if (next == lan) return;
        set_setting("server.host", next ? "0.0.0.0" : "127.0.0.1",
                    [this]() { refresh_server_status(true); });
      }),
          tr("关闭时只有 Web 版提供一个本机界面；开启后三个版本都监听 0.0.0.0，"
             "其他设备可通过下方地址访问。")));
    }
    // Port and password are typed, so they commit on ENTER (or when focus
    // leaves the field) - never on every keystroke. Committing per character
    // rebinds the listener once per digit ("1", "18", "189"...), each rebind
    // closes the connection that is still carrying the next keystroke, and the
    // last one can land on a port nobody asked for. That is exactly why editing
    // the port appeared to do nothing.
    //
    // The box shows the draft while there is one: the saved value does not change
    // until commit, and re-rendering from it would erase what is being typed.
    std::string port_text = !st_.server_port_draft.empty()
                                ? st_.server_port_draft
                                : std::to_string(sv_int(st_.settings_values, "server.port", 0));
    // Commit the port. Shared by Enter and blur so clicking away applies too.
    // A value that is not a whole number in [0, 65535] is REJECTED and said so -
    // the old code clamped silently, which is where the mysterious 65535 in the
    // saved config came from: a non-numeric string parsed to 0 by atoi, but the
    // "too big" clamp turned a typo into a real (and unusable) port.
    auto commit_port = [this](const std::string& v) {
      std::string s = v;
      // trim ASCII whitespace
      size_t b = s.find_first_not_of(" \t\r\n");
      size_t e = s.find_last_not_of(" \t\r\n");
      s = (b == std::string::npos) ? std::string() : s.substr(b, e - b + 1);
      bool digits = !s.empty();
      for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') { digits = false; break; }
      }
      int p = 0;
      if (!s.empty()) {
        if (!digits) {
          st_.server_port_draft.clear();
          set_setting("server.port", sv_int(st_.settings_values, "server.port", 0));
          toast(tr("端口要是 0-65535 的数字"));
          render();
          return;
        }
        // strtol so "99999" is caught as out of range instead of wrapping.
        long n = std::strtol(s.c_str(), nullptr, 10);
        if (n < 0 || n > 65535) {
          st_.server_port_draft.clear();
          set_setting("server.port", sv_int(st_.settings_values, "server.port", 0));
          toast(tr("端口要在 0-65535 之间"));
          render();
          return;
        }
        p = static_cast<int>(n);
      }
      st_.server_port_draft.clear();   // the saved value is the source of truth now
      set_setting("server.port", p, [this]() { refresh_server_status(true); });
      toast(p > 0 ? (tr("端口已改为 ") + itos(p))
                  : tr("已设为自动（下次启动生效）"));
    };
    body.add(comp::field(tr("端口"), comp::text_input(
        port_text, "0",
        [this](const std::string& v) {
      // Local echo only: keeps what was typed visible without touching the
      // server. The commit happens on Enter or blur.
      st_.server_port_draft = v;
    },
        commit_port,
        commit_port), tr("0 = 启动时自动选端口；回车或点到别处生效")));
    std::string pw_text = !st_.server_password_draft.empty()
                              ? st_.server_password_draft
                              : sv_str(st_.settings_values, "server.password", "");
    auto commit_pw = [this](const std::string& v) {
      if (v == sv_str(st_.settings_values, "server.password", "")) return;
      st_.server_password_draft.clear();
      set_setting("server.password", v, [this]() { refresh_server_status(true); });
      toast(v.empty() ? tr("已关闭访问密码") : tr("访问密码已更新"));
    };
    body.add(comp::field(tr("访问密码"), comp::text_input(
        pw_text,
        tr("留空 = 不设密码"),
        [this](const std::string& v) {
      st_.server_password_draft = v;
    },
        commit_pw,
        commit_pw), tr("远程连接时需要；本机始终免密；回车或点到别处生效")));
    // 当前生效的地址：用户需要知道该在另一台机器上输入什么。
    if (st_.server_running) {
      H st_row = el("div", "settings-note");
      std::string line = tr("正在监听 ") + st_.server_host + ":" +
                         itos(st_.server_port);
      if (st_.server_requires_password) line += tr("（远程需密码）");
      st_row.text(line);
      body.add(st_row);
      if (st_.server_host == "0.0.0.0") {
        // Show a real, copyable address. The literal "<本机 IP>" placeholder that
        // used to be here could not be typed on a phone.
        std::string lan = !st_.server_lan_url.empty()
                              ? st_.server_lan_url
                              : (tr("http://<本机 IP>:") + itos(st_.server_port) + "/");
        body.add(el("div", "settings-note dim").text(tr("局域网地址：") + lan));
      }
    } else {
      body.add(el("div", "settings-note dim").text(
          st_.server_local_allowed
              ? tr("当前没有运行 Web 服务。")
              : tr("局域网服务已关闭；打开“开启局域网服务”后本版也会监听 0.0.0.0。")));
    }
    // A failed rebind must not look like "the setting did nothing": the address
    // may be taken or the port reserved, and the only place that says so is here.
    if (!st_.server_error.empty()) {
      body.add(el("div", "settings-note err").text(
          tr("重新监听失败：") + st_.server_error + tr("（已保留原监听）")));
    }
  } else if (sec == "network") {
    body.add(comp::section_title(tr("网络")));
    body.add(comp::field(tr("网络总开关"), comp::toggle(
        sv_bool(st_.settings_values, "permissions.network.enabled", true),
        tr("允许模型发起网络请求（fetch/search）"), [this](const std::string&) {
      bool cur = sv_bool(st_.settings_values, "permissions.network.enabled", true);
      set_setting("permissions.network.enabled", !cur);
    })));
    body.add(comp::field(tr("校验证书"), comp::toggle(
        sv_bool(st_.settings_values, "permissions.network.verifyCert", true), "",
        [this](const std::string&) {
      bool cur = sv_bool(st_.settings_values, "permissions.network.verifyCert", true);
      set_setting("permissions.network.verifyCert", !cur);
    })));
    // 代理: 无 / 跟随系统 / 自定义. The three-way choice was removed because it
    // was not wired; now it IS: "system" resolves the OS proxy (WinHTTP/IE on
    // Windows, HTTPS_PROXY/HTTP_PROXY/ALL_PROXY elsewhere) and "none" really
    // clears the proxy. The default is 跟随系统, which is what a desktop app
    // should do - the old default was "no proxy" unless host/port were filled.
    body.add(comp::section_title(tr("代理")));
    {
      std::string mode = sv_str(st_.settings_values,
                                "permissions.network.proxyMode", "");
      if (mode.empty()) {
        mode = sv_str(st_.settings_values, "permissions.network.proxyHost", "").empty()
                   ? "system"
                   : "custom";
      }
      std::vector<comp::ChoiceOption> opts;
      comp::ChoiceOption o;
      o.value = "none";
      o.icon = "ban";
      o.title = tr("无");
      o.desc = tr("直连，不使用代理");
      opts.push_back(o);
      o.value = "system";
      o.icon = "desktop";
      o.title = tr("跟随系统");
      o.desc = tr("使用操作系统的代理设置（默认）");
      opts.push_back(o);
      o.value = "custom";
      o.icon = "gear";
      o.title = tr("自定义");
      o.desc = tr("手动填写代理主机与端口");
      opts.push_back(o);
      body.add(comp::choice_list(opts, mode, [this](const std::string& v) {
        set_setting("permissions.network.proxyMode", v);
      }));
      if (mode == "custom") {
        body.add(comp::field(tr("代理主机"), comp::text_input(
            sv_str(st_.settings_values, "permissions.network.proxyHost", ""),
            "127.0.0.1",
            [this](const std::string& v) {
          set_setting("permissions.network.proxyHost", v);
        }), "如 127.0.0.1"));
        body.add(comp::field(tr("代理端口"), comp::text_input(
            std::to_string(sv_int(st_.settings_values,
                                   "permissions.network.proxyPort", 0)), "",
            [this](const std::string& v) {
          int p = std::atoi(v.c_str());
          set_setting("permissions.network.proxyPort", p > 0 ? p : 0);
        }), tr("如 7890")));
      }
    }

    // ---- 搜索（search_web 工具的后端）----
    // 搜索没有通用协议：每家 API 的请求体与响应都不一样，所以这里只让用户选
    // 一家并填 key/endpoint。没配置时工具会返回"去设置里配"，而不是静默失败。
    body.add(comp::section_title(tr("搜索")));
    {
      std::vector<comp::ChoiceOption> sp;
      comp::ChoiceOption o;
      o.value = "";
      o.icon = "ban";
      o.title = tr("关闭");
      o.desc = tr("search_web 返回\"未配置\"");
      sp.push_back(o);
      o.value = "tavily";
      o.icon = "magnifying-glass";
      o.title = "Tavily";
      o.desc = tr("需要 API key");
      sp.push_back(o);
      o.value = "brave";
      o.icon = "magnifying-glass";
      o.title = "Brave Search";
      o.desc = tr("需要 API key");
      sp.push_back(o);
      o.value = "searxng";
      o.icon = "server";
      o.title = "SearXNG";
      o.desc = tr("自建实例，需要 endpoint");
      sp.push_back(o);
      o.value = "custom";
      o.icon = "plug";
      o.title = tr("自定义");
      o.desc = tr("任意接受 {query,count} 的接口");
      sp.push_back(o);
      // 三个内置的兑底后端。google / bing 不需要 key（直接读公开结果页），
      // 质量不如 API 后端，但胜在配了就能用；deepseek 需要 key，答案质量
      // 好得多。后端早就支持这三个（search_backend.cpp），这里不列出来
      // 用户根本选不到。
      o.value = "bing";
      o.icon = "magnifying-glass";
      o.title = "Bing";
      o.desc = tr("免 key，读公开结果页；质量一般但能兜底");
      sp.push_back(o);
      o.value = "google";
      o.icon = "magnifying-glass";
      o.title = "Google";
      o.desc = tr("免 key，读公开结果页；常被要求验证，默认不推荐");
      sp.push_back(o);
      o.value = "deepseek";
      o.icon = "robot";
      o.title = "DeepSeek";
      o.desc = tr("需要 API key，由模型自己搜索并回答");
      sp.push_back(o);
      std::string provider = sv_str(st_.settings_values, "search.provider", "");
      body.add(comp::choice_list(sp, provider, [this](const std::string& v) {
        set_setting("search.provider", v);
      }));
      if (!provider.empty()) {
        if (provider == "searxng" || provider == "custom") {
          body.add(comp::field(tr("接口地址"), comp::text_input(
              sv_str(st_.settings_values, "search.endpoint", ""),
              provider == "searxng" ? "https://searx.example.org/search"
                                    : "https://example.com/search",
              [this](const std::string& v) { set_setting("search.endpoint", v); }),
              tr("完整 URL（必填）")));
        }
        // 只有真的需要 key 的后端才问 key。google / bing 是免 key 的公开
        // 结果页，给它们一个必填感的 API key 框只会让人以为配错了。
        const bool needs_key = (provider != "searxng" && provider != "custom" &&
                                provider != "bing" && provider != "google");
        if (needs_key) {
          body.add(comp::field("API key", comp::text_input(
              sv_str(st_.settings_values, "search.apiKey", ""), "…",
              [this](const std::string& v) { set_setting("search.apiKey", v); }),
              tr("保存在本地配置文件")));
        }
        body.add(comp::field(tr("返回条数"), comp::text_input(
            std::to_string(sv_int(st_.settings_values, "search.maxResults", 5)), "5",
            [this](const std::string& v) {
          int n = std::atoi(v.c_str());
          if (n < 1) n = 1;
          if (n > 20) n = 20;
          set_setting("search.maxResults", n);
        }), "1-20"));
      }
    }
  } else if (sec == "terminal") {
    body.add(comp::section_title(tr("终端")));
    // 探测到的 shell 列表（"探测"按钮随时重扫；每一项都能直接选中当默认）
    H tacts = el("div", "settings-actions");
    tacts.add(comp::button(tr("重新探测"), [this](const std::string&) {
      load_shells();
    }, "ghost"));
    body.add(tacts);
    if (st_.shell_rows.empty()) {
      body.add(comp::empty_state(tr("没有探测到可用的 shell。"), "", nullptr));
    } else {
      std::vector<comp::ChoiceOption> shells;
      comp::ChoiceOption auto_o;
      auto_o.value = "";
      auto_o.icon = "wand-magic-sparkles";
      auto_o.title = tr("自动选择");
      auto_o.desc = tr("按优先级挑一个可用的");
      shells.push_back(auto_o);
      for (size_t i = 0; i < st_.shell_rows.size(); ++i) {
        comp::ChoiceOption o;
        o.value = st_.shell_rows[i].name;
        o.icon = "terminal";
        o.title = st_.shell_rows[i].name;
        // 显示解析到的路径：两个都叫 pwsh 的安装否则分不出来
        o.desc = st_.shell_rows[i].path;
        shells.push_back(o);
      }
      std::string cur = sv_str(st_.settings_values, "terminal.shell", "");
      body.add(comp::choice_list(shells, cur, [this](const std::string& v) {
        set_setting("terminal.shell", v);
        call_async("settings.setShell", Json{{"name", v}}, [this](const BackendResult& r) {
          toast(r.ok ? tr("已设置 shell") : (tr("设置失败：") + r.message));
        });
      }));
    }
    body.add(comp::field(tr("编码"), comp::select(
        std::vector<std::string>{"系统默认", "UTF-8", "GBK"}, 0,
        [this](const std::string& v) {
      int idx = std::atoi(v.c_str());
      const char* enc[3] = {"", "UTF-8", "GBK"};
      set_setting("terminal.encoding", enc[idx < 0 || idx > 2 ? 0 : idx]);
    }), "终端 spawn 时使用"));
  } else if (sec == "files") {
    body.add(comp::section_title(tr("文件")));
    body.add(comp::field(tr("自动 git init"), comp::toggle(
        sv_bool(st_.settings_values, "permissions.files.autoGitInit", false),
        "非 git 项目打开时自动 git init（默认关，permissions.md §3）",
        [this](const std::string&) {
      bool cur = sv_bool(st_.settings_values, "permissions.files.autoGitInit", false);
      set_setting("permissions.files.autoGitInit", !cur);
    })));
    body.add(comp::section_title(tr("黑名单（拒绝访问）")));
    body.add(comp::hint(tr("优先级：黑名单 > 白名单 > 默认档；一行一个路径前缀")));
    body.add(comp::textarea(st_.file_blacklist_text, "每行一个路径…",
                            [this](const std::string& v) {
      st_.file_blacklist_text = v;  // 提交时拆分成数组
    }, nullptr));
    body.add(comp::section_title(tr("白名单（放行）")));
    body.add(comp::textarea(st_.file_whitelist_text, "每行一个路径…",
                            [this](const std::string& v) {
      st_.file_whitelist_text = v;
    }, nullptr));
    H fsave = el("div", "settings-actions");
    fsave.add(comp::button(tr("保存名单"), [this](const std::string&) {
      Json blist = split_lines(st_.file_blacklist_text);
      Json wlist = split_lines(st_.file_whitelist_text);
      call_async("settings.set", Json{{"key", "permissions.files.blacklist"}, {"value", blist}});
      call_async("settings.set", Json{{"key", "permissions.files.whitelist"}, {"value", wlist}},
                 [this](const BackendResult& r) { toast(r.ok ? "已保存名单" : "保存失败"); });
    }, "primary"));
    // "Reset to defaults" is the counterpart of every setting on this page: a
    // value you cannot unset is a value you are stuck with (and the project-level
    // ignore flag makes the global value invisible, not gone).
    fsave.add(comp::button(tr("恢复默认"), [this](const std::string&) {
      const char* keys[] = {"permissions.files.blacklist",
                            "permissions.files.whitelist",
                            "permissions.files.autoGitInit"};
      for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        call_async("settings.unset", Json{{"key", keys[i]}});
      }
      update([&](AppState& s) {
        s.file_blacklist_text.clear();
        s.file_whitelist_text.clear();
      });
      toast(tr("已恢复默认"));
    }, "ghost"));
    body.add(fsave);
    if (!st_.active_pid.empty()) {
      bool ignore = sv_bool(st_.settings_values, "settings.ignoreGlobal", false);
      body.add(comp::field(tr("忽略全局设置"), comp::toggle(ignore, "",
          [this](const std::string&) {
        bool cur = sv_bool(st_.settings_values, "settings.ignoreGlobal", false);
        std::string pid = st_.active_pid;
        update([&](AppState& s) {
          s.settings_values["settings.ignoreGlobal"] = Json{{"value", !cur}};
        });
        call_async("settings.setIgnoreGlobal", Json{{"pid", pid}, {"ignore", !cur}},
                   [this](const BackendResult& r) {
          toast(r.ok ? tr("已更新") : (tr("更新失败：") + r.message));
        });
      }), tr("本项目只使用项目级设置，忽略全局设置")));
    }
  } else if (sec == "environment") {
    // --- 环境 ---
    // 只有一张表：CLI 工具路径。原来还有一张"环境变量（PATH 追加）"，但它和
    // CLI 工具路径表达的是同一件事（把某个目录/可执行文件交给 agent），两张表
    // 让用户不知道该填哪张。
    H eacts = el("div", "settings-actions");
    eacts.add(comp::button(tr("自动探测"), [this](const std::string&) {
      detect_cli_tools();
    }, "primary"));
    body.add(eacts);
    if (st_.cli_tools.empty()) {
      body.add(comp::empty_state(
          tr("还没有条目。点「自动探测」扫描 PATH 上的常见工具，或手动添加。"),
          "", nullptr));
    }
    for (size_t i = 0; i < st_.cli_tools.size(); ++i) {
      H row = el("div", "settings-row");
      row.add(el("span", "sr-name").text(st_.cli_tools[i].first));
      row.add(el("span", "dim grow").text(st_.cli_tools[i].second));
      std::string k = st_.cli_tools[i].first;
      // 路径可以直接改成另一个文件：给一个"选文件"按钮，省得手打路径
      row.add(comp::icon_button("folder-open", tr("选择文件"), [this, k](const std::string&) {
        pick_cli_tool_path(k);
      }));
      row.add(comp::button(tr("删除"), [this, k](const std::string&) {
        remove_kv("environment.cliTools", k);
      }, "ghost"));
      body.add(row);
    }
    H cadd = el("div", "pv-header-add");
    cadd.add(comp::text_input(st_.cli_new_key, tr("名称"),
                              [this](const std::string& v) { st_.cli_new_key = v; }));
    cadd.add(comp::text_input(st_.cli_new_value, tr("路径"),
                              [this](const std::string& v) { st_.cli_new_value = v; }));
    cadd.add(comp::button(tr("浏览…"), [this](const std::string&) {
      pick_cli_tool_draft();
    }, "ghost"));
    cadd.add(comp::button(tr("添加"), [this](const std::string&) {
      add_kv("environment.cliTools", st_.cli_new_key, st_.cli_new_value);
    }, "ghost"));
    body.add(cadd);
  } else if (sec == "shortcuts") {
    body.add(comp::section_title(tr("快捷键")));
    // These bindings are live now (see the global-key handler in render()):
    // 关闭标签页 / 新建标签页 are matched against the document keydown, and
    // 发送消息 / 换行 are the SAME choice as Enter 行为 - two valid pairs, no
    // free-form third state.
    body.add(comp::hint(tr(
        "关闭/新建标签页在桌面端与浏览器端均生效；发送/换行与 Enter 行为同步")));
    {
      std::string send = normalize_shortcut(
          sv_str(st_.settings_values, "shortcuts.发送消息", "Enter"));
      std::string nl = normalize_shortcut(
          sv_str(st_.settings_values, "shortcuts.换行", "Shift+Enter"));
      std::string pair;
      if (send == "enter" && nl == "shift+enter") pair = "enter";
      else if (send == "ctrl+enter" && nl == "enter") pair = "ctrlEnter";
      // Anything else (an old custom binding) selects NEITHER option; picking
      // one restores a coherent pair.
      std::vector<comp::ChoiceOption> pairs;
      comp::ChoiceOption o;
      o.value = "enter";
      o.icon = "arrow-right-to-bracket";
      o.title = tr("Enter 发送");
      o.desc = tr("Shift+Enter 换行");
      pairs.push_back(o);
      o.value = "ctrlEnter";
      o.icon = "keyboard";
      o.title = tr("Ctrl+Enter 发送");
      o.desc = tr("Enter 换行");
      pairs.push_back(o);
      body.add(comp::field(tr("发送 / 换行"),
                           comp::choice_list(pairs, pair, [this](const std::string& v) {
        apply_enter_binding(v);
      })));
    }
    const char* keys[][2] = {
        {"关闭标签页", "Ctrl+W"}, {"新建标签页", "Ctrl+T"},
    };
    for (int i = 0; i < 2; ++i) {
      H row = el("div", "settings-row");
      std::string action = keys[i][0];
      row.add(el("span", "sr-name").text(action));
      row.add(comp::text_input(sv_str(st_.settings_values, "shortcuts." + action,
                                      keys[i][1]),
                               "", [this, action](const std::string& v) {
        set_setting("shortcuts." + action, v);
      }));
      body.add(row);
    }
  } else if (sec == "computer") {
    // 截图 only. There is no "computer control" (no mouse/keyboard tools yet), and
    // the second toggle here ("允许截图") wrote a key nothing ever read - two
    // switches for one feature, one of them inert. The one that IS read
    // (`computer.enabled`) gates the screenshot tool, so that is the only row.
    body.add(comp::section_title(tr("截图")));
    body.add(comp::field(tr("允许截图"), comp::toggle(
        sv_bool(st_.settings_values, "computer.enabled", true), "",
        [this](const std::string&) {
      bool cur = sv_bool(st_.settings_values, "computer.enabled", true);
      set_setting("computer.enabled", !cur);
    }), tr("关闭后模型的 screenshot 工具会被拒绝")));
  } else if (sec == "about") {
    body.add(comp::section_title(tr("关于")));
    body.add(comp::key_value(tr("版本"), st_.about_version));
    body.add(comp::key_value(tr("构建"), "C++14 · xmake · wasm(emcc)"));
    body.add(comp::key_value(tr("界面"), "FlashSight UI (C++ VNode)"));
  } else {
    // --- 常规：界面显示 ---
    // Per rules/goal.md, 通用·常规 is "界面显示等" - UI behaviour. The context
    // window / compression knobs are agent behaviour and belong to the model
    // section, not here.
    body.add(comp::section_title(tr("界面显示")));
    // Tab placement: a real layout switch (the strip becomes a vertical side
    // strip), applied as a data attribute so CSS owns the layout.
    body.add(comp::field(tr("标签位置"), comp::select(
        std::vector<std::string>{tr("顶部"), tr("左侧")},
        sv_str(st_.settings_values, "ui.tabs", "top") == "left" ? 1 : 0,
        [this](const std::string& v) {
      set_setting("ui.tabs", std::atoi(v.c_str()) == 1 ? "left" : "top");
      apply_appearance();  // a layout switch has to take effect immediately
    })));
    body.add(comp::field(tr("会话名提示"), comp::toggle(
        sv_bool(st_.settings_values, "ui.tabTooltip", true), "",
        [this](const std::string&) {
      bool cur = sv_bool(st_.settings_values, "ui.tabTooltip", true);
      set_setting("ui.tabTooltip", !cur);
    })));
    // NOTE: 会话标签上限 was removed on purpose. The strip scrolls, and 主页 is
    // always there, so a cap only hid tabs the user had open.
    // 过拟合检测 was removed too: it was never wired into a real behavior and its
    // hint fought auto-continue. The setting key is ignored by the backend.

    // Window chrome. Only the native window adapters can drop the system title
    // bar; in the browser and on macOS the row is not shown, and the default is
    // the platform's (off where unsupported). The toggle applies LIVE: the
    // adapter re-decorates the window and the next render adds/removes the bar.
    const WindowCaps wc = dom_.window_caps();
    if (wc.frameless_supported) {
      body.add(comp::section_title(tr("窗口")));
      body.add(comp::field(tr("移除标题栏"), comp::toggle(
          sv_bool(st_.settings_values, "ui.removeTitlebar", wc.frameless_default),
          "",
          [this](const std::string&) {
        const WindowCaps c = dom_.window_caps();
        const bool cur = sv_bool(st_.settings_values, "ui.removeTitlebar",
                                 c.frameless_default);
        const bool next = !cur;
        if (!dom_.set_frameless(next)) return;  // platform refused: keep the value
        set_setting("ui.removeTitlebar", next);
      }), tr("用应用内标题栏代替系统标题栏；窗口按钮在右上角。立即生效。")));
    }

    body.add(comp::section_title(tr("数据保留")));
    H days_row = el("div", "stepper");
    days_row.add(comp::icon_button("\u2212", tr("减少"), [this](const std::string&) {
      int n = sv_int(st_.settings_values, "usage.retainDays", 90);
      n = n > 7 ? n - 7 : 7;
      set_setting("usage.retainDays", n);
    }));
    days_row.add(el("span", "stepper-value").text(
        itos(sv_int(st_.settings_values, "usage.retainDays", 90)) + tr(" 天")));
    days_row.add(comp::icon_button("+", tr("增加"), [this](const std::string&) {
      int n = sv_int(st_.settings_values, "usage.retainDays", 90);
      n = n < 3650 ? n + 7 : 3650;
      set_setting("usage.retainDays", n);
    }));
    body.add(comp::field(tr("用量记录保留"), days_row));
  }
  cols.add(body);
  wrap.add(cols);
  return wrap.get();
}

// ===========================================================================
// Overlays
// ===========================================================================
VNodePtr UiApp::build_overlays() {
  H layer = el("div", "overlay-layer");
  // The ASK panel is NOT an overlay: it replaces the composer area (see
  // build_composer). A floating dialog covered the conversation it was asking
  // about, and its options read as plain text - "分辨不出哪些是选项".
  if (st_.ask_modal && st_.asks.empty()) {
    // ---- permission gate: allow / deny ONE tool call ----
    std::vector<H> body;
    body.push_back(el("div").text(st_.ask_text.empty() ? "模型请求确认。" : st_.ask_text));
    layer.add(comp::modal("需要确认", body, "允许",
                          [this](const std::string&) {
    std::string sid = active_sid();
    update([&](AppState& s) { s.ask_modal = false; });
    if (sid.empty()) return;
    call_async("session.approve", Json{{"sid", sid}, {"yes", true}});
  },
                          [this](const std::string&) {
    std::string sid = active_sid();
    update([&](AppState& s) { s.ask_modal = false; });
    if (sid.empty()) return;
    call_async("session.approve", Json{{"sid", sid}, {"yes", false}});
  }));
  }
  // Generic confirm modal (destructive actions). Its own branch so a session
  // delete and a permission prompt can never be confused for each other.
  //
  // The OK label and the action both come from `confirm_kind`: rollback needs to
  // read as "回滚" rather than "删除", and running the WRONG action because the
  // label was generic is exactly the kind of thing a confirmation is supposed to
  // prevent. `confirm_arg` carries the second value (a turnId, a permission
  // level) since several of these need more than an id.
  if (!st_.confirm_kind.empty()) {
    std::string kind = st_.confirm_kind;
    std::string id = st_.confirm_id;
    std::string arg = st_.confirm_arg;
    std::string ok_label = tr("删除");
    if (kind == "rollback") ok_label = tr("回滚");
    else if (kind == "discard-turn") ok_label = tr("撤销");
    else if (kind == "forget") ok_label = tr("忘记");
    else if (kind == "plan-reset") ok_label = tr("重置");
    std::vector<H> body;
    body.push_back(el("div").text(st_.confirm_text));
    layer.add(comp::modal(tr("请确认"), body, ok_label,
                          [this, kind, id, arg](const std::string&) {
      update([&](AppState& s) {
        s.confirm_kind.clear();
        s.confirm_id.clear();
        s.confirm_arg.clear();
        s.confirm_text.clear();
      });
      if (kind == "session") delete_session(id);
      else if (kind == "rollback") rollback_to_turn(id, arg);
      else if (kind == "forget") forget_turn(id, arg);
      else if (kind == "plan-reset") apply_plan_reset(id);
    },
                          [this](const std::string&) {
      update([&](AppState& s) {
        s.confirm_kind.clear();
        s.confirm_id.clear();
        s.confirm_arg.clear();
        s.confirm_text.clear();
      });
    }));
  }
  if (!st_.toast.empty()) {
    H t = el("div", "toast");
    t.text(st_.toast);
    layer.add(t);
  }
  // ---- right-click menu ----
  // Positioned at the pointer, unlike the other popups (which anchor to a
  // control): a context menu belongs to the click, not to an element.
  if (st_.ctx_open) {
    H menu = el("div", "ctx-menu");
    menu.key("ctx-menu");
    // Inline placement: the framework has no "absolute at (x,y)" primitive and
    // the menu lives in the overlay layer, which is already fixed-positioned.
    menu.attr("style", "left:" + std::to_string(st_.ctx_x) + "px;top:" +
                           std::to_string(st_.ctx_y) + "px");
    auto item = [&](const std::string& label, const std::string& icon,
                    std::function<void()> fn, bool danger = false) {
      H it = el("div", danger ? "ctx-item danger" : "ctx-item");
      if (!icon.empty()) it.add(el("i", "fa fa-" + icon));
      it.add(el("span").text(label));
      it.on(EventKind::kClick, [this, fn](const std::string&) {
        update([&](AppState& s) { s.ctx_open = false; });
        fn();
      });
      menu.add(it);
    };
    auto sep = [&]() { menu.add(el("div", "ctx-sep")); };

    if (st_.ctx_kind == "message") {
      std::string text = st_.ctx_label;   // the message body, captured on click
      std::string turn_id = st_.ctx_id;
      item(tr("复制"), "copy", [this, text]() {
        dom_.copy_text(text);
        toast(tr("已复制"));
      });
      sep();
      // These three only make sense for a stored assistant turn, and they all
      // address the turn by its stable id (never by position: paging shifts it).
      item(tr("从这里分叉"), "code-branch", [this, turn_id]() {
        std::string sid = active_sid();
        if (sid.empty() || turn_id.empty()) return;
        call_async("session.fork", Json{{"sid", sid}, {"turnId", turn_id}},
                   [this](const BackendResult& r) {
          toast(r.ok ? tr("已分叉") : (tr("分叉失败：") + r.message));
          if (r.ok) load_projects();
        });
      });
      item(tr("回滚到这里"), "rotate-left", [this, turn_id]() {
        std::string sid = active_sid();
        if (sid.empty() || turn_id.empty()) return;
        update([&](AppState& s) {
          s.confirm_kind = "rollback";
          s.confirm_id = sid;
          s.confirm_arg = turn_id;
          s.confirm_text = tr("回滚会撤销这之后的所有轮次（文件改动也会一并还原）。确定？");
        });
      });
      item(tr("忘记这一轮"), "eraser", [this, turn_id]() {
        std::string sid = active_sid();
        if (sid.empty() || turn_id.empty()) return;
        update([&](AppState& s) {
          s.confirm_kind = "forget";
          s.confirm_id = sid;
          s.confirm_arg = turn_id;
          s.confirm_text = tr("忘记后这一轮不再进入上下文（文件不动）。确定？");
        });
      }, true);
    } else if (st_.ctx_kind == "tab") {
      std::string tab = st_.ctx_id;
      item(tr("重命名"), "pen", [this, tab]() { begin_rename_session(tab); });
      item(tr("关闭"), "xmark", [this, tab]() { close_tab(tab); });
    } else if (st_.ctx_kind == "session") {
      std::string sid = st_.ctx_id;
      item(tr("打开"), "arrow-up-right-from-square", [this, sid]() {
        open_session(sid);
      });
      item(tr("重命名"), "pen", [this, sid]() { begin_rename_session(sid); });
      // AI rename: ask the model for a title from the transcript. A separate
      // entry because it is a different action from typing one - and because a
      // bad generated title must be easy to overwrite by hand.
      item(tr("AI 重命名"), "wand-magic-sparkles", [this, sid]() {
        call_async("session.aiTitle", Json{{"sid", sid}},
                   [this](const BackendResult& r) {
          if (!r.ok) {
            toast(tr("生成标题失败：") + r.message);
            return;
          }
          std::string title = jsonutil::get<std::string>(r.data, "title", "");
          if (title.empty()) {
            toast(tr("模型没有给出标题"));
            return;
          }
          toast(tr("已重命名为：") + title);
          load_projects();
          // The tab title comes from the session list, so reloading the projects
          // is enough; the open tab picks the new name up on the next render.
        });
      });
      sep();
      item(tr("删除会话"), "trash", [this, sid]() {
        update([&](AppState& s) {
          s.confirm_kind = "session";
          s.confirm_id = sid;
          s.confirm_text = tr("删除后会话记录不可恢复。确定？");
        });
      }, true);
    } else if (st_.ctx_kind == "composer") {
      // The textarea gets the app's own menu too (the browser's is suppressed
      // globally, so there is no native fallback to fall back to).
      item(tr("剪切"), "scissors", [this]() { dom_.exec_edit("cut"); });
      item(tr("复制"), "copy", [this]() { dom_.exec_edit("copy"); });
      item(tr("粘贴"), "paste", [this]() {
        // Native adapters read the OS clipboard themselves; script-initiated
        // clipboard reads are refused by WebView2, which is why right-click
        // paste did nothing. The browser build has no native clipboard and
        // falls back to navigator.clipboard.
        std::string clip = dom_.read_clipboard_text();
        if (!clip.empty()) dom_.insert_text_at_caret(clip);
        else dom_.exec_edit("paste");
      });
      item(tr("全选"), "arrow-up-from-bracket", [this]() { dom_.exec_edit("selectAll"); });
      sep();
      item(tr("清空输入"), "eraser", [this]() {
        update([&](AppState& s) { s.session_input.clear(); });
      }, true);
    }
    layer.add(menu);
    // No full-screen backdrop: it would swallow the right-click that is supposed
    // to open the NEXT menu. `bind_outside_click` closes the menu on any press
    // outside it while letting the event continue to whatever was clicked, so
    // right-clicking another row closes this menu and opens that row's menu.
    // (The binding itself is made in render(), which looks the node up by key:
    // caching the Node here went stale as soon as the menu was rebuilt.)
  }
  return layer.get();
}

// ===========================================================================
// Actions
// ===========================================================================
void UiApp::send_message() {
  // The visible textarea is the source of truth if the input event was lost
  // (a render storm or a WebView bridge interruption). Sending used to return
  // silently when `session_input` was empty even though the box had text - the
  // "Enter and click send do nothing" report.
  if (st_.session_input.empty()) {
    VNodePtr ta = find_by_key(tree_, "session-input");
    if (ta && ta->dom.valid()) {
      std::string typed = dom_.get_value(ta->dom);
      if (!typed.empty()) st_.session_input = typed;
    }
  }
  // A message may be attachments only (dropping a file and hitting send).
  if (st_.session_input.empty() && st_.attachments.empty()) return;
  // /compact is a built-in ACTION, not a model turn. Anything after it is a
  // hint for the summarizer. Catch it before the model-availability guard: a
  // compact does not need a sendable model and must not be turned into a chat
  // message.
  {
    std::string raw = st_.session_input;
    size_t b = raw.find_first_not_of(" \t\r\n");
    if (b != std::string::npos) raw = raw.substr(b);
    if (raw.compare(0, 8, "/compact") == 0 &&
        (raw.size() == 8 || raw[8] == ' ' || raw[8] == '\t' ||
         raw[8] == '\r' || raw[8] == '\n')) {
      std::string hint = raw.size() > 8 ? raw.substr(8) : std::string();
      size_t hb = hint.find_first_not_of(" \t\r\n");
      hint = hb == std::string::npos ? std::string() : hint.substr(hb);
      std::string sid = active_sid();
      if (sid.empty()) {
        toast(tr("请先打开一个会话"));
        return;
      }
      update([&](AppState& s) {
        s.session_input.clear();
        s.attachments.clear();
        s.complete_kind = AppState::CompleteKind::kNone;
      });
      VNodePtr ta = find_by_key(tree_, "session-input");
      if (ta && ta->dom.valid()) dom_.set_attr(ta->dom, "value", "");
      toast(tr("正在压缩上下文…"));
      call_async("session.compact", Json{{"sid", sid}, {"hint", hint}},
                 [this, sid](const BackendResult& r) {
        if (!r.ok) {
          toast(tr("压缩失败：") + r.message);
          return;
        }
        add_work_notice(tr("已按你的要求压缩上下文"));
        refresh_loop_state(sid);
      });
      return;
    }
  }
  // Same guard as the disabled button: sending without a usable model can only
  // fail in the provider layer, where the error no longer mentions the model.
  // Skipped when there is no backend at all (the local demo path) - that mode has
  // no model to resolve and is used by the UI tests and the standalone preview.
  if (backend_ && (st_.model.empty() || !st_.model_available)) {
    // A send that silently refuses reads as a dead button/Enter key (exactly the
    // report). Open the picker: that IS the next action.
    toast(st_.model.empty() ? tr("请先选择模型") : tr("该模型已不可用，请重新选择"));
    if (st_.providers_loaded) open_model_picker("composer", "");
    return;
  }
  std::string text = st_.session_input;
  // Attachments travel with the message as explicit paths. The model reads them
  // with its file tools, so the text carries the list rather than a mystery
  // "@file" token the UI cannot show after sending.
  std::string shown = text;
  for (size_t i = 0; i < st_.attachments.size(); ++i) {
    if (!shown.empty()) shown += "\n";
    shown += "@" + st_.attachments[i];
  }
  if (text.empty()) text = shown;   // attachments only: the paths are the message
  std::string sid = active_sid();
  Json attachments = Json::array();
  for (size_t i = 0; i < st_.attachments.size(); ++i) attachments.push_back(st_.attachments[i]);
  // 编辑并重发: the send REPLACES the armed turn, so the backend history is cut
  // first and only then is the new text sent. Doing it in this order means a
  // failed trim cannot leave a duplicate question behind.
  const std::string edit_tid = st_.edit_turn_id;
  if (!edit_tid.empty() && backend_ && !sid.empty()) {
    update([&](AppState& s) { s.edit_turn_id.clear(); });
    call_async("session.trimHistory", Json{{"sid", sid}, {"turnId", edit_tid}},
               [this, sid, edit_tid, text, shown, attachments](const BackendResult& r) {
      if (!r.ok) {
        toast(tr("无法替换这一轮：") + r.message);
        return;
      }
      // Mirror the trim locally so the old question and its answer disappear now
      // rather than after the reload that would otherwise be needed.
      int from = -1;
      for (size_t i = 0; i < st_.messages.size(); ++i) {
        if (st_.messages[i].turn_id == edit_tid) {
          from = static_cast<int>(i);
          break;
        }
      }
      if (from >= 0) {
        update([&](AppState& s) {
          // Only the MESSAGES are trimmed. `history_total` counts turns on disk
          // and is no longer an id source (see next_live_uid_), so adjusting it
          // here would desync paging from the file.
          s.messages.resize(static_cast<size_t>(from));
        });
      }
      dispatch_message(sid, text, shown, attachments);
    });
    return;
  }
  dispatch_message(sid, text, shown, attachments);
}

void UiApp::dispatch_message(const std::string& sid, const std::string& text,
                             const std::string& shown, const Json& attachments) {
  // SENDING WHILE A TURN RUNS IS GUIDANCE, NOT A NEW CONVERSATION. The backend
  // still owns the decision (`session.send` knows the loop's real state), but the
  // UI must not draw a bubble it is about to retract. When the live state says a
  // turn is running we skip BOTH optimistic bubbles and clear the input; the
  // reply confirms. If the UI was stale and the backend actually started a new
  // turn, the bubbles are created on that reply. The reverse race (UI idle,
  // backend queues) still removes the optimistic pair, which is rare and cannot
  // be known in advance.
  // A parked (suspended) loop is resumed by this send, and the text becomes
  // guidance for the SAME turn. Treating it as a new user message appended a
  // bubble after the paused answer while the backend continued the old turn,
  // which is exactly the "历史顺序错乱" report (and the label stayed 恢复 because
  // `suspended` was never cleared).
  const bool resuming = st_.suspended;
  // An interrupted turn is OVER: sending new text starts a new turn, it must not
  // be queued as steering for a loop that is not running. This was the direct
  // cause of "给那个根本没在运行的会话输入新内容却被当作引导".
  const bool likely_guidance =
      !st_.interrupted && (st_.turn_running || st_.auto_round > 0 || resuming);
  if (likely_guidance) {
    pending_guidance_sid_ = sid;
    pending_guidance_text_ = shown;
    // Show it in the queue IMMEDIATELY. Waiting for the backend's
    // steering.queued event and then an async steering.list took seconds on a
    // busy turn, which read as "my message was swallowed". The placeholder gets
    // the real id when the send reply arrives; a failure removes it.
    update([&](AppState& s) {
      Json item = Json::object();
      item["id"] = -1;
      item["text"] = shown;
      item["kind"] = "round-end";
      s.steering_items.push_back(item);
    });
  } else {
    pending_guidance_sid_.clear();
    pending_guidance_text_.clear();
  }
  int64_t next_live_uid = next_live_uid_++;
  update([&](AppState& s) {
    if (!likely_guidance) {
      // A new send after an interrupt is a new turn: the recovery bar is stale.
      s.interrupted = false;
      s.interrupt_reason.clear();
      s.turn_running = true;
      s.auto_round = 0;
      s.suspended = false;
      s.stop_pending = false;
      comp::ChatMsg m;
      m.role = "user";
      m.text = shown;
      m.time = "刚刚";
      m.rev = next_msg_rev_++;
      m.uid = next_live_uid;
      s.messages.push_back(m);
    }
    if (resuming) {
      s.suspended = false;
      s.turn_running = true;
      s.stop_pending = false;
      // The paused answer continues in place; keep its stopwatch running rather
      // than waiting for the first tool of the resumed work to create one.
      for (size_t i = s.messages.size(); i-- > 0;) {
        if (s.messages[i].role != "assistant") continue;
        s.messages[i].streaming = true;
        if (s.messages[i].started_at <= 0) s.messages[i].started_at = now_ms();
        s.messages[i].now_ms = now_ms();
        s.messages[i].rev = next_msg_rev_++;
        break;
      }
    }
    s.session_input.clear();
    s.attachments.clear();
    s.hist_follow = true;
  });
  // The DOM textarea still holds the typed text: no re-render happens while
  // typing, so both the old and new trees say value="". Write the cleared
  // value through directly.
  VNodePtr ta = find_by_key(tree_, "session-input");
  if (ta && ta->dom.valid()) dom_.set_attr(ta->dom, "value", "");
  if (sid.empty() || !backend_) {
    // no session/backend: keep a local demo reply so the prototype stays usable
    update([&](AppState& s) {
      if (likely_guidance) {
        comp::ChatMsg m;
        m.role = "user";
        m.text = shown;
        m.time = "刚刚";
        m.rev = next_msg_rev_++;
        m.uid = next_live_uid;
        s.messages.push_back(m);
      }
      comp::ChatMsg a;
      a.role = "assistant";
      a.text = "（未绑定会话后端）这是原型回复。\n\n- 事件已接通\n- 组件由 VNode diff 增量更新\n";
      a.time = "刚刚";
      a.rev = next_msg_rev_++;
      s.messages.push_back(a);
    });
    return;
  }
  // 发送时把当前模型一起带上：会话页上换过的模型必须真的用于这次请求，而不是
  // 只改了按钮上的字。
  Json args = Json{{"sid", sid}, {"text", text}, {"attachments", attachments}};
  if (!st_.model.empty()) args["model"] = st_.model;
  // Same model id can exist on two providers: the request must name the one the
  // user picked, or the backend routes it to the first provider that has it.
  if (!st_.model_provider.empty()) args["providerId"] = st_.model_provider;
  if (!st_.thinking.empty()) args["thinking"] = st_.thinking;
  // The wait indicator is an assistant placeholder. Do not add it for guidance:
  // that would be another bubble to retract.
  int64_t wait_uid = -1;
  if (!likely_guidance) {
    wait_uid = next_live_uid_++;
    update([&](AppState& s) {
      s.hist_follow = true;
      if (!s.messages.empty() && s.messages.back().role == "assistant" &&
          s.messages.back().streaming) {
        return;
      }
      comp::ChatMsg a;
      a.role = "assistant";
      a.streaming = true;
      a.work_open = true;
      a.rev = next_msg_rev_++;
      a.started_at = now_ms();
      a.uid = wait_uid;
      s.messages.push_back(a);
    });
  }
  follow_history_if_pinned();
  call_async("session.send", args,
             [this, sid, next_live_uid, wait_uid, likely_guidance, shown,
              attachments](const BackendResult& r) {
    if (!r.ok) {
      if (likely_guidance) {
        // Nothing was echoed, so a failed queue must not swallow the text.
        pending_guidance_sid_.clear();
        pending_guidance_text_.clear();
        update([&](AppState& s) {
          for (size_t i = 0; i < s.steering_items.size(); ++i) {
            if (jsonutil::get_int(s.steering_items[i], "id", 0) == -1 &&
                jsonutil::get<std::string>(s.steering_items[i], "text", "") == shown) {
              s.steering_items.erase(s.steering_items.begin() +
                                     static_cast<long>(i));
              break;
            }
          }
          if (s.session_input.empty()) s.session_input = shown;
          if (s.attachments.empty()) s.attachments = attachments;
        });
        sync_composer_textarea();
      } else {
        // A send that the backend REJECTED started no turn, so no turn.done or
        // loop.interrupted will follow. The optimistic empty answer and the
        // running flag were ours, and leaving them made the composer (and the
        // session row) look like the failed turn was still running - the
        // "错误了的会话切换后还显示运行中" report. Close them here and let the
        // backend's live state confirm.
        update([&](AppState& s) {
          s.turn_running = false;
          s.auto_round = 0;
          s.stop_pending = false;
          for (size_t i = 0; i < s.messages.size(); ++i) {
            comp::ChatMsg& m = s.messages[i];
            if (m.uid != wait_uid || m.role != "assistant") continue;
            if (!m.text.empty() || !m.tools.empty() || !m.interim.empty() ||
                !m.thinking.empty() || !m.thoughts.empty()) {
              break;  // content arrived meanwhile: leave the turn to its events
            }
            m.streaming = false;
            m.now_ms = 0;
            m.error = r.message.empty() ? tr("发送失败") : r.message;
            m.ended_at = now_ms();
            if (m.started_at <= 0) m.started_at = m.ended_at;
            m.rev = next_msg_rev_++;
            break;
          }
        });
        refresh_loop_state(sid);
        mark_sessions_dirty();
      }
      toast(tr("发送失败：") + r.message);
      return;
    }
    if (jsonutil::get<bool>(r.data, "queued", false)) {
      const int64_t real_id = jsonutil::get_int(r.data, "id", 0);
      update([&](AppState& s) {
        for (size_t i = 0; i < s.steering_items.size(); ++i) {
          Json& it = s.steering_items[i];
          if (jsonutil::get_int(it, "id", 0) != -1) continue;
          if (jsonutil::get<std::string>(it, "text", "") != shown) continue;
          // Adopt the backend id now so 编辑/删除/立即 work without waiting for
          // the list refresh.
          if (real_id > 0) {
            it["id"] = real_id;
          } else {
            // The reply carried no id. Leaving the -1 in place is what made
            // 立即/编辑/删除 send id -1 to the backend and report "steering item
            // not found" - the queue never had that id. Drop the placeholder
            // and re-read: the authoritative row carries the real id.
            s.steering_items.erase(s.steering_items.begin() + static_cast<long>(i));
          }
          break;
        }
      });
      if (real_id <= 0) refresh_steering(sid);
      if (!likely_guidance) {
        // Rare stale-UI race: the backend turned a send we drew as a new turn
        // into guidance. Take the optimistic bubbles back out; the item now
        // lives in the guidance queue above the composer.
        update([&](AppState& s) {
          for (size_t i = 0; i < s.messages.size();) {
            const comp::ChatMsg& m = s.messages[i];
            bool user_echo = m.uid == next_live_uid && m.role == "user";
            bool wait_echo = m.uid == wait_uid && m.role == "assistant" &&
                             m.text.empty() && m.tools.empty() &&
                             m.interim.empty() && m.thinking.empty();
            if (user_echo || wait_echo) {
              s.messages.erase(s.messages.begin() + static_cast<long>(i));
            } else {
              ++i;
            }
          }
        });
      }
      pending_guidance_sid_.clear();
      pending_guidance_text_.clear();
      // Do NOT re-list here: the optimistic item is already on screen with the
      // backend id, and a list reply that races the host's push would clear it.
      toast(tr("已加入本轮引导，将在下一次调用带上"));
      return;
    }
    // It was NOT queued: the backend started a new turn despite the stale
    // "running" flag. `turn.started` has already inserted the question and the
    // assistant placeholder; the optimistic queue item must go.
    pending_guidance_sid_.clear();
    pending_guidance_text_.clear();
    update([&](AppState& s) {
      for (size_t i = 0; i < s.steering_items.size(); ++i) {
        if (jsonutil::get_int(s.steering_items[i], "id", 0) == -1 &&
            jsonutil::get<std::string>(s.steering_items[i], "text", "") == shown) {
          s.steering_items.erase(s.steering_items.begin() +
                                 static_cast<long>(i));
          break;
        }
      }
    });
  });
}

void UiApp::continue_with_guidance(const std::string& sid,
                                   const std::string& text) {
  if (sid.empty() || text.empty()) return;
  int64_t user_uid = next_live_uid_++;
  update([&](AppState& s) {
    comp::ChatMsg u;
    u.role = "user";
    u.text = text;
    u.time = "刚刚";
    u.rev = next_msg_rev_++;
    u.uid = user_uid;
    s.messages.push_back(u);
    s.hist_follow = true;
    comp::ChatMsg a;
    a.role = "assistant";
    a.streaming = true;
    a.work_open = true;
    a.rev = next_msg_rev_++;
    a.started_at = now_ms();
    a.uid = next_live_uid_++;
    s.messages.push_back(a);
  });
  follow_history_if_pinned();
  call_async("session.continue",
             Json{{"sid", sid}, {"guidance", text}, {"suppressQueue", true}},
             [this](const BackendResult& r) {
    if (!r.ok) toast(tr("继续失败：") + r.message);
  });
}

void UiApp::flush_pending_now(const std::string& sid) {
  if (pending_now_text_.empty()) return;
  if (!pending_now_sid_.empty() && pending_now_sid_ != sid) return;
  std::string text = pending_now_text_;
  pending_now_text_.clear();
  pending_now_sid_.clear();
  continue_with_guidance(sid, text);
}

std::string UiApp::rel_time_for_test(int64_t ms) { return rel_time(ms); }

// Fingerprint of everything that changes a message's rendered output. Sizes and
// flags only - no string comparison, so this is a handful of adds per message.
// A length change catches streamed text, tool results and thinking; the flags
// catch every fold state.
uint64_t UiApp::message_sig(const comp::ChatMsg& m) {
  uint64_t h = 1469598103934665603ULL;
  auto mix = [&h](uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
  };
  mix(m.text.size());
  mix(m.thinking.size());
  mix(m.tools.size());
  mix(m.summary.size());
  mix(m.plan_path.size());
  mix(m.time.size());
  mix(m.interim.size());
  mix(static_cast<uint64_t>(m.work_open));
  mix(static_cast<uint64_t>(m.work_touched));
  mix(static_cast<uint64_t>(m.thinking_open));
  mix(static_cast<uint64_t>(m.streaming));
  for (size_t i = 0; i < m.tools.size(); ++i) {
    mix(m.tools[i].name.size());
    mix(m.tools[i].summary.size());
    mix(m.tools[i].detail.size());
    mix(static_cast<uint64_t>(m.tools[i].expanded));
    mix(static_cast<uint64_t>(m.tools[i].ok));
  }
  // The interim texts are part of the rendered work log: without mixing their
  // length in, a new narration line could land under an unchanged signature and
  // the cached node would be reused, silently hiding it.
  for (size_t i = 0; i < m.interim.size(); ++i) mix(m.interim[i].size());
  // Guidance blocks are part of the work log too.
  for (size_t i = 0; i < m.guidance.size(); ++i) mix(m.guidance[i].size());
  for (size_t i = 0; i < m.thoughts.size(); ++i) {
    mix(m.thoughts[i].text.size());
    mix(m.thoughts[i].after + 1);
    mix(static_cast<uint64_t>(m.thoughts[i].open));
    mix(static_cast<uint64_t>(m.thoughts[i].streaming));
  }
  for (size_t i = 0; i < m.notices.size(); ++i) mix(m.notices[i].size());
  // ...and so is WHERE each note sits relative to the calls (see interim_after).
  for (size_t i = 0; i < m.interim_after.size(); ++i) mix(m.interim_after[i] + 1);
  return h;
}

void UiApp::open_new_session() {
  // a real session needs a project; without one, fall back to a local tab
  if (!backend_ || st_.projects.empty()) {
    update([&](AppState& s) {
      s.session_seq++;
      std::string id = "s" + itos(s.session_seq);
      SessionTab t;
      t.id = id;
      t.title = tr("会话") + itos(s.session_seq);
      s.sessions.push_back(t);
      s.tab_ids.push_back(id);
      s.active_tab = id;
      s.messages.clear();
      s.session_input.clear();
    });
    return;
  }
  new_session_in_project(st_.projects[0].pid);
}

// 顶层 "+"：打开"新建"页面（内容同主页·项目：点会话即开、点新建即建）。
// 它不是标签页，所以关掉就消失，也不会出现在访问栈里。
void UiApp::open_new_tab() { open_modal_page("new"); }

// 设置/新建这类页面：盖在当前标签页之上，不占标签、不进访问栈。
void UiApp::open_modal_page(const std::string& page) {
  if (page.empty()) return;
  // any transient popup belongs to the page we are leaving
  st_.model_picker_open = false;
  st_.skill_menu_open = false;
  st_.thinking_menu_open = false;
  st_.side_menu_open = false;
  st_.modal_page = page;
  // A modal is not a tab navigation: it always enters the same way, regardless
  // of what the tab stack says about the page underneath.
  page_dir_.clear();
  // Load the visible section's data HERE, as an effect of opening the page.
  // build_settings must stay a pure function of state: when it kicked off a
  // load whose reply re-renders, the Web-service page looped forever.
  if (page == "settings" && backend_) load_settings_section(st_.settings_nav);
  render();
}

void UiApp::close_modal_page() {
  if (st_.modal_page.empty()) return;
  st_.modal_page.clear();
  page_dir_.clear();
  render();
}

void UiApp::new_session_in_project(const std::string& pid) {
  if (!backend_) return;
  std::string cwd;
  for (size_t i = 0; i < st_.projects.size(); ++i) {
    if (st_.projects[i].pid == pid) {
      cwd = st_.projects[i].path;
      break;
    }
  }
  call_async("session.new", Json{{"pid", pid}, {"cwd", cwd}},
             [this, pid](const BackendResult& r) {
    if (!r.ok) return;
    std::string sid = jsonutil::get<std::string>(r.data, "sid", "");
    if (sid.empty()) sid = jsonutil::get<std::string>(r.data, "id", "");
    if (sid.empty()) return;
    update([&](AppState& s) {
      SessionTab t;
      t.id = sid;
      t.title = tr("会话") + itos(static_cast<int>(s.sessions.size() + 1));
      s.sessions.push_back(t);
      s.tab_ids.push_back(sid);
      // remember where we came from so closing this tab returns there
      if (!s.active_tab.empty() && s.active_tab != sid) {
        s.tab_history.push_back(s.active_tab);
      }
      s.active_tab = sid;
      s.messages.clear();
      s.session_input.clear();
    });
    // The cleared input must reach a focused textarea too (see switch_tab).
    sync_composer_textarea();
    // A brand-new session has no terminals; the drawer loads its list on open.
    // The card's list must show the new session (and its count), so re-read the
    // project's sessions rather than waiting for the next full refresh.
    for (size_t i = 0; i < st_.projects.size(); ++i) {
      if (st_.projects[i].pid == pid) load_sessions(i);
    }
  });
}

void UiApp::confirm_delete_session(const std::string& sid, const std::string& title) {
  if (sid.empty()) return;
  // Deleting a session removes its files. That is not undoable, so it goes
  // through the same modal the permission gate uses instead of firing straight
  // from the click.
  st_.confirm_kind = "session";
  st_.confirm_id = sid;
  st_.confirm_text = tr("删除会话「") + (title.empty() ? sid : title) +
                     tr("」？记录与补丁会一并删除，无法恢复。");
  render();
}

void UiApp::delete_session(const std::string& sid) {
  if (sid.empty()) return;
  call_async("session.delete", Json{{"sid", sid}}, [this, sid](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("删除失败：") + r.message);
      return;
    }
    toast(tr("已删除会话"));
    // If it was open, close its tab first (the visit stack then decides where
    // we land), and drop its cached view.
    bool was_open = false;
    for (size_t i = 0; i < st_.tab_ids.size(); ++i) {
      if (st_.tab_ids[i] == sid) was_open = true;
    }
    if (was_open) {
      close_tab(sid);
    } else {
      views_.erase(sid);
    }
    load_projects();  // refresh counts + lists
  });
}

// 重命名：行内编辑。开始编辑时把当前标题放进草稿，Enter/失焦提交。
void UiApp::begin_rename_session(const std::string& sid) {
  update([&](AppState& s) {
    for (size_t i = 0; i < s.projects.size(); ++i) {
      for (size_t k = 0; k < s.projects[i].sessions.size(); ++k) {
        ProjectCard::SessionRow& r = s.projects[i].sessions[k];
        // only one row is ever renaming; clear the others so two inputs cannot
        // both hold focus state
        if (r.sid == sid) {
          r.renaming = true;
          r.rename_text = r.title;
        } else {
          r.renaming = false;
        }
      }
    }
  });
  session_rename_focus_ = true;
  render();
}

void UiApp::commit_rename_session(const std::string& sid) {
  std::string title;
  update([&](AppState& s) {
    for (size_t i = 0; i < s.projects.size(); ++i) {
      for (size_t k = 0; k < s.projects[i].sessions.size(); ++k) {
        ProjectCard::SessionRow& r = s.projects[i].sessions[k];
        if (r.sid != sid) continue;
        title = r.rename_text;
        r.renaming = false;
      }
    }
  });
  if (sid.empty() || title.empty()) return;
  // optimistic: the row shows the new name immediately; the reply only decides
  // whether we have to revert.
  update([&](AppState& s) {
    for (size_t i = 0; i < s.projects.size(); ++i) {
      for (size_t k = 0; k < s.projects[i].sessions.size(); ++k) {
        if (s.projects[i].sessions[k].sid == sid) {
          s.projects[i].sessions[k].title = title;
        }
      }
    }
    // the open tab's title comes from `sessions`, not from the project card
    for (size_t i = 0; i < s.sessions.size(); ++i) {
      if (s.sessions[i].id == sid) s.sessions[i].title = title;
    }
  });
  call_async("session.rename", Json{{"sid", sid}, {"title", title}},
             [this](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("重命名失败：") + r.message);
      load_projects();
    }
  });
}

void UiApp::pick_and_open_folder() {
  // the OS dialog runs in the native process; the browser gets the path back
  call_async("project.pickFolder", Json::object(), [this](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("打开文件夹选择框失败"));
      return;
    }
    std::string path = jsonutil::get<std::string>(r.data, "path", "");
    if (path.empty()) return;  // user cancelled
    call_async("project.open", Json{{"path", path}}, [this](const BackendResult& r2) {
      if (r2.ok) toast(tr("已打开项目"));
      load_projects();
    });
  });
}

// 在文件管理器里打开某个项目自身的目录（不是选目录，也不是当前会话的项目）。
void UiApp::reveal_project(const std::string& pid) {
  if (pid.empty()) return;
  call_async("project.reveal", Json{{"pid", pid}}, [this](const BackendResult& r) {
    if (!r.ok) toast(tr("无法打开文件管理器"));
  });
}

// ===========================================================================
// Settings actions: 供应商
// ===========================================================================
void UiApp::select_provider(const std::string& id) {
  if (id.empty()) return;
  call_async("provider.getProvider", Json{{"providerId", id}}, [this, id](const BackendResult& r) {
    if (!r.ok) return;
    update([&](AppState& s) {
      s.provider_creating = false;
      s.provider_selected = id;
      s.pv_name = jsonutil::get<std::string>(r.data, "name", "");
      s.pv_kind = jsonutil::get<std::string>(r.data, "kind", "openai-chat");
      s.pv_base_url = jsonutil::get<std::string>(r.data, "baseUrl", "");
      s.pv_key.clear();  // 留空 = 不修改（后端保留原密钥）
      s.pv_send_session = jsonutil::get<bool>(r.data, "sendSession", false);
      s.pv_headers.clear();
      s.pv_new_header_k.clear();
      s.pv_new_header_v.clear();
      s.provider_models.clear();
      s.provider_models_level.clear();
      s.provider_status.clear();
      // 换了供应商 -> 上一个供应商的模型列表和草稿都作废
      s.models.clear();
      s.models_loaded = false;
      s.models_provider.clear();
      s.model_selected.clear();
      s.model_creating = false;
      s.model_filter.clear();
      s.model_status.clear();
      s.model_draft = AppState::ModelRow();
      if (r.data.contains("customHeaders") && r.data["customHeaders"].is_object()) {
        const Json& h = r.data["customHeaders"];
        for (Json::const_iterator it = h.begin(); it != h.end(); ++it) {
          if (it.value().is_string()) {
            s.pv_headers.push_back(std::make_pair(it.key(), it.value().get<std::string>()));
          }
        }
      }
      // 请求体覆盖：回显成可编辑的 JSON 文本
      s.pv_body_text.clear();
      if (r.data.contains("bodyOverride") && r.data["bodyOverride"].is_object() &&
          !r.data["bodyOverride"].empty()) {
        s.pv_body_text = r.data["bodyOverride"].dump(2);
      }
    });
    // 选中即加载该供应商的模型列表（列表 + 高级设置都用它）
    load_models(id);
  });
}

void UiApp::begin_new_provider(const std::string& template_id) {
  // The create pane leads with the subscription cards; a template click can be
  // the first entry into this pane, so make sure they are fetched.
  load_plans();
  // template picked: pre-fill endpoint + headers, then show the form. The
  // template only seeds values; 格式 stays user-editable in the dropdown.
  for (size_t i = 0; i < st_.provider_templates.size(); ++i) {
    const AppState::ProviderTemplate& t = st_.provider_templates[i];
    if (t.id != template_id) continue;
    update([&](AppState& s) {
      s.provider_creating = true;
      s.pv_template_picked = true;
      s.provider_selected.clear();
      s.pv_name = t.name;
      // shape defaults to OpenAI Chat; only the endpoint/headers come from the
      // template (opencode-style ones additionally need the session header,
      // which the backend sends itself - so it is not kept as a custom header)
      s.pv_kind = "openai-chat";
      s.pv_base_url = t.base_url;
      s.pv_key.clear();
      s.pv_headers.clear();
      s.pv_send_session = false;
      s.pv_body_text.clear();
      // 模板的 header 原样进表。opencode 的会话亲和头不再是特殊开关：模板给的
      // 就是一条普通头（x-opencode-session: {{SESSION}}），后端替换占位符。
      for (size_t k = 0; k < t.headers.size(); ++k) {
        s.pv_headers.push_back(t.headers[k]);
      }
      s.pv_advanced = false;
      s.provider_status.clear();
      s.provider_models.clear();
      s.models.clear();
      s.models_loaded = false;
      s.models_provider.clear();
      s.model_selected.clear();
      s.model_creating = false;
      s.model_filter.clear();
      s.model_status.clear();
      s.model_draft = AppState::ModelRow();
    });
    return;
  }
}

void UiApp::save_provider() {
  if (st_.pv_base_url.empty()) {
    toast(tr("请填写 Endpoint"));
    return;
  }
  Json conn = Json::object();
  if (!st_.provider_selected.empty()) conn["id"] = st_.provider_selected;
  conn["name"] = st_.pv_name;
  conn["kind"] = st_.pv_kind.empty() ? "openai-chat" : st_.pv_kind;
  conn["baseUrl"] = st_.pv_base_url;
  conn["enabled"] = true;
  conn["sendSession"] = st_.pv_send_session;
  if (!st_.pv_key.empty()) conn["apiKey"] = st_.pv_key;  // 空 = 后端保留原值
  Json h = Json::object();
  for (size_t i = 0; i < st_.pv_headers.size(); ++i) {
    h[st_.pv_headers[i].first] = st_.pv_headers[i].second;
  }
  conn["customHeaders"] = h;
  // 请求体覆盖：必须是合法 JSON 对象，否则后端会静默丢掉它（比报错更糟）。
  if (!st_.pv_body_text.empty()) {
    Json body;
    bool parsed = true;
    try {
      body = Json::parse(st_.pv_body_text);
    } catch (...) {
      parsed = false;
    }
    if (!parsed || !body.is_object()) {
      toast(tr("请求体覆盖必须是 JSON 对象"));
      return;
    }
    conn["bodyOverride"] = body;
  }
  call_async("provider.addProvider", Json{{"conn", conn}}, [this](const BackendResult& r) {
    if (!r.ok) return;
    toast(tr("已保存供应商"));
    update([&](AppState& s) {
      s.provider_creating = false;
      s.pv_template_picked = false;
      s.pv_key.clear();
    });
    load_providers();
  });
}

void UiApp::delete_provider(const std::string& id) {
  if (id.empty()) return;
  call_async("provider.removeProvider", Json{{"providerId", id}},
             [this](const BackendResult&) {
    update([&](AppState& s) {
      s.provider_selected.clear();
      s.pv_name.clear();
      s.pv_base_url.clear();
      s.pv_key.clear();
      s.pv_headers.clear();
    });
    load_providers();
  });
}

void UiApp::test_provider(const std::string& id) {
  if (id.empty()) return;
  update([&](AppState& s) { s.provider_status = "测试中…"; });
  call_async("provider.testConnection", Json{{"providerId", id}},
             [this](const BackendResult& r) {
    update([&](AppState& s) {
      if (r.ok) {
        s.provider_status = "连接成功（" +
            std::to_string(jsonutil::get_int(r.data, "latencyMs", 0)) + "ms）";
      } else {
        s.provider_status = "连接失败：" + r.message;
      }
    });
  });
}

void UiApp::fetch_provider_models(const std::string& id) {
  if (id.empty()) return;
  call_async("provider.listModels", Json{{"providerId", id}},
             [this, id](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("获取失败：") + r.message);
      return;
    }
    std::vector<std::string> models;
    if (r.data.contains("models") && r.data["models"].is_array()) {
      const Json& arr = r.data["models"];
      for (size_t i = 0; i < arr.size(); ++i) {
        std::string mid = jsonutil::get<std::string>(arr[i], "id", "");
        if (!mid.empty()) models.push_back(mid);
      }
    }
    std::string level = jsonutil::get<std::string>(r.data, "level", "");
    std::string message = jsonutil::get<std::string>(r.data, "message", "");
    update([&](AppState& s) {
      s.provider_models = models;
      s.provider_models_level = level;
      s.provider_status = "获取到 " + std::to_string(models.size()) + " 个模型（级别：" +
                          level + "）" + (message.empty() ? "" : ("，" + message));
    });
    // The fetched list is now the provider's model set, so re-read it through
    // model.list: that path merges API models with the user's own overrides and
    // fills in thinking levels + icons, which the raw listModels reply does not.
    load_models(id);
  });
}

// ===========================================================================
// Settings actions: 逐模型（能力 / 档位 / 重试 / 启用 / 图标）
// ===========================================================================
namespace {

// One ModelEntry JSON -> the flat UI row. Kept as a free function so both the
// settings list and the session picker parse replies the same way.
void parse_model_row(const Json& j, AppState::ModelRow* out) {
  if (!out) return;
  out->id = jsonutil::get<std::string>(j, "id", "");
  out->display = jsonutil::get<std::string>(j, "display", out->id);
  out->icon = jsonutil::get<std::string>(j, "icon", "");
  out->enabled = jsonutil::get<bool>(j, "enabled", true);
  out->user_set = jsonutil::get<bool>(j, "userSet", false);
  out->from_api = jsonutil::get<bool>(j, "fromApi", false);
  out->from_preset = jsonutil::get<bool>(j, "fromPreset", false);
  Json c = j.contains("caps") && j["caps"].is_object() ? j["caps"] : Json::object();
  out->vision = jsonutil::get<bool>(c, "vision", false);
  out->audio = jsonutil::get<bool>(c, "audio", false);
  out->video = jsonutil::get<bool>(c, "video", false);
  out->pdf = jsonutil::get<bool>(c, "pdf", false);
  out->structured = jsonutil::get<bool>(c, "structuredOutput", false);
  out->tool_use = jsonutil::get<bool>(c, "toolUse", false);
  out->thinking_cap = jsonutil::get<bool>(c, "thinking", false);
  out->context_len = jsonutil::get_int(c, "contextLen", 0);
  out->max_output = jsonutil::get_int(c, "maxOutput", 0);
  out->thinking_levels.clear();
  if (j.contains("thinking") && j["thinking"].is_object()) {
    const Json& t = j["thinking"];
    if (t.contains("levels") && t["levels"].is_array()) {
      for (size_t i = 0; i < t["levels"].size(); ++i) {
        if (t["levels"][i].is_string()) {
          out->thinking_levels.push_back(t["levels"][i].get<std::string>());
        }
      }
    }
    out->thinking_default = jsonutil::get<std::string>(t, "default", "");
  } else {
    out->thinking_default.clear();
  }
  out->retry_max = 0;
  out->retry_backoff_ms = 0;
  if (j.contains("retry") && j["retry"].is_object()) {
    out->retry_max = static_cast<int>(jsonutil::get_int(j["retry"], "max", 0));
    out->retry_backoff_ms =
        static_cast<int>(jsonutil::get_int(j["retry"], "backoffMs", 0));
  }
}

Json model_row_to_json(const AppState::ModelRow& m) {
  Json j = Json::object();
  j["id"] = m.id;
  j["display"] = m.display.empty() ? m.id : m.display;
  j["enabled"] = m.enabled;
  if (!m.icon.empty()) j["icon"] = m.icon;
  Json c = Json::object();
  c["vision"] = m.vision;
  c["audio"] = m.audio;
  c["video"] = m.video;
  c["pdf"] = m.pdf;
  c["structuredOutput"] = m.structured;
  c["toolUse"] = m.tool_use;
  c["thinking"] = m.thinking_cap || !m.thinking_levels.empty();
  c["contextLen"] = m.context_len;
  c["maxOutput"] = m.max_output;
  j["caps"] = c;
  if (!m.thinking_levels.empty()) {
    Json t = Json::object();
    Json lv = Json::array();
    for (size_t i = 0; i < m.thinking_levels.size(); ++i) lv.push_back(m.thinking_levels[i]);
    t["levels"] = lv;
    t["default"] = m.thinking_default;
    j["thinking"] = t;
  }
  if (m.retry_max > 0 || m.retry_backoff_ms > 0) {
    Json r = Json::object();
    r["max"] = m.retry_max;
    r["backoffMs"] = m.retry_backoff_ms;
    j["retry"] = r;
  }
  return j;
}

}  // namespace

void UiApp::load_models(const std::string& provider_id) {
  if (provider_id.empty()) return;
  call_async("model.list", Json{{"providerId", provider_id}},
             [this, provider_id](const BackendResult& r) {
    if (!r.ok) return;
    std::vector<AppState::ModelRow> rows;
    if (r.data.contains("models") && r.data["models"].is_array()) {
      const Json& arr = r.data["models"];
      for (size_t i = 0; i < arr.size(); ++i) {
        AppState::ModelRow row;
        parse_model_row(arr[i], &row);
        if (!row.id.empty()) rows.push_back(row);
      }
    }
    update([&](AppState& s) {
      // Only accept the reply if it is still the provider we are showing: a
      // slow reply for provider A must not overwrite the list for B.
      if (s.provider_selected != provider_id) return;
      s.models = rows;
      s.models_loaded = true;
      s.models_provider = provider_id;
      // keep the draft in sync with the refreshed data (it may carry new caps)
      if (!s.model_selected.empty()) {
        for (size_t i = 0; i < s.models.size(); ++i) {
          if (s.models[i].id == s.model_selected) {
            AppState::ModelRow keep = s.models[i];
            s.models[i] = keep;
          }
        }
      }
    });
  });
}

void UiApp::select_model(const std::string& model_id) {
  update([&](AppState& s) {
    s.model_creating = false;
    s.model_status.clear();
    s.model_selected = model_id;
    for (size_t i = 0; i < s.models.size(); ++i) {
      if (s.models[i].id == model_id) {
        s.model_draft = s.models[i];
        return;
      }
    }
    s.model_draft = AppState::ModelRow();
    s.model_draft.id = model_id;
    s.model_draft.display = model_id;
  });
}

void UiApp::begin_new_model() {
  update([&](AppState& s) {
    s.model_creating = true;
    s.model_selected.clear();
    s.model_status.clear();
    s.model_draft = AppState::ModelRow();
    s.model_new_id.clear();
  });
}

void UiApp::save_model() {
  std::string pid = st_.provider_selected;
  if (pid.empty()) {
    toast(tr("请先保存供应商"));
    return;
  }
  AppState::ModelRow m = st_.model_draft;
  if (st_.model_creating) m.id = st_.model_new_id;
  if (m.id.empty()) {
    toast(tr("请填写模型名"));
    return;
  }
  // Context length is OPTIONAL: an explicit value wins, an API-fetched one is
  // already in the draft, and an empty field falls back to a sane default. It is
  // NOT a save blocker (the old check turned "leave it empty" into an error).
  // Leave 0 in the draft: the backend fills it from the model name (1M by
  // default, low-tier variants smaller). Baking 128k in here made the fallback
  // look like a user choice and kept every window short.
  if (m.display.empty()) m.display = m.id;
  Json body = model_row_to_json(m);
  call_async("model.save", Json{{"providerId", pid}, {"model", body}},
             [this, pid, mid = m.id](const BackendResult& r) {
    if (!r.ok) {
      update([&](AppState& s) { s.model_status = "保存失败：" + r.message; });
      return;
    }
    update([&](AppState& s) {
      s.model_creating = false;
      s.model_new_id.clear();
      s.model_selected = mid;
      s.model_status = "已保存";
    });
    load_models(pid);
    // The composer's thinking control is built from the model TABLE, so a level
    // ladder edited here has to be re-read immediately. Without this the input row
    // kept showing the old options (or the fallback pair) until the session was
    // reopened - "我设置了模型，输入框那也没变".
    refresh_model_availability();
    // THE CONTEXT WINDOW IS A PROPERTY OF THE MODEL, and it was just edited.
    // `context_window` is read from usage.session (which resolves it through
    // the model table) and cached per session, so every session already using
    // this model kept dividing by the OLD window until it was reopened - the
    // "改了上下文窗口，用同模型的会话不更新" report. Re-read it for the open
    // tab now, and drop the cached flag on the others so their next visit
    // re-fetches instead of trusting a stale percentage.
    {
      std::string sid = active_sid();
      if (!sid.empty() && sid != "home") load_session_usage(sid);
      std::vector<std::string> keys = views_.keys();
      for (size_t i = 0; i < keys.size(); ++i) {
        if (keys[i] == sid) continue;
        views_.get_or_create(keys[i]).session_usage_loaded = false;
      }
    }
  });
}

void UiApp::delete_model(const std::string& model_id) {
  std::string pid = st_.provider_selected;
  if (pid.empty() || model_id.empty()) return;
  call_async("model.remove", Json{{"providerId", pid}, {"modelId", model_id}},
             [this, pid](const BackendResult& r) {
    if (!r.ok) {
      // Preset/API models cannot be deleted - only disabled. Say so instead of
      // failing silently.
      update([&](AppState& s) { s.model_status = "删除失败：" + r.message; });
      return;
    }
    update([&](AppState& s) {
      s.model_selected.clear();
      s.model_draft = AppState::ModelRow();
      s.model_status = "已删除";
    });
    load_models(pid);
  });
}

void UiApp::toggle_model_enabled(const std::string& model_id, bool enabled) {
  std::string pid = st_.provider_selected;
  if (pid.empty() || model_id.empty()) return;
  // optimistic: the checkbox should not lag a round trip
  update([&](AppState& s) {
    for (size_t i = 0; i < s.models.size(); ++i) {
      if (s.models[i].id == model_id) s.models[i].enabled = enabled;
    }
    if (s.model_draft.id == model_id) s.model_draft.enabled = enabled;
  });
  call_async("model.setEnabled",
             Json{{"providerId", pid}, {"modelId", model_id}, {"enabled", enabled}},
             [this, pid](const BackendResult& r) {
    if (!r.ok) load_models(pid);  // revert by re-reading
    else refresh_model_availability();  // a disabled model must leave the composer
  });
}

void UiApp::test_model(const std::string& model_id) {
  std::string pid = st_.provider_selected;
  if (pid.empty() || model_id.empty()) return;
  update([&](AppState& s) { s.model_status = "测试中…（" + model_id + "）"; });
  call_async("model.test", Json{{"providerId", pid}, {"modelId", model_id}},
             [this](const BackendResult& r) {
    update([&](AppState& s) {
      if (r.ok) {
        s.model_status = "可用（" +
            std::to_string(jsonutil::get_int(r.data, "latencyMs", 0)) + "ms）";
      } else {
        s.model_status = "测试失败：" + r.message;
      }
    });
  });
}

// ===========================================================================
// 模型选择器（左供应商 / 右模型）
// ===========================================================================
// It is ONE component reused by every "pick a model" affordance: the composer's
// model button and the settings fields (会话默认 / 模型偏好 / 子代理). `owner`
// says which widget is showing it (only that widget renders the popup, so it can
// never appear twice), and `target` says what a pick means: "" = the session's
// model, otherwise a settings key.
// Owners that can host the shared model picker. The render pass finds the open
// popup by key prefix instead of enumerating owners, because a subagent row's
// owner name is dynamic.
void UiApp::open_model_picker(const std::string& owner, const std::string& target) {
  // The picker lists providers, so make sure they are loaded before it opens
  // (it can be opened from the session page without ever visiting settings).
  if (!st_.providers_loaded) load_providers();
  // Which model is this picker FOR? Opening it on the page of whatever provider
  // was last browsed elsewhere left the current model on a different page - it
  // was there, just not where the eye landed ("不会自动放到选择的那一页").
  std::string focus = target.empty() ? st_.model
                                     : sv_str(st_.settings_values, target, "");
  // Only a session pick knows the provider. A settings field stores the model id
  // alone, so there the first copy remains the best guess.
  std::string focus_provider = target.empty() ? st_.model_provider : std::string();
  update([&](AppState& s) {
    s.model_picker_open = true;
    s.model_picker_owner = owner;
    s.model_picker_target = target;
    s.model_picker_query.clear();
    s.model_picker_focus = focus;
    s.model_picker_focus_provider = focus_provider;
    // Open on the provider that OWNS the current model: that is the page the
    // choice lives on. Falling back to whatever provider was last browsed made
    // two same-name models look like one and opened the wrong page.
    if (!focus_provider.empty()) {
      s.model_picker_provider = focus_provider;
    } else if (s.model_picker_provider.empty()) {
      s.model_picker_provider = !s.provider_selected.empty()
                                    ? s.provider_selected
                                    : (s.providers.empty() ? std::string()
                                                           : s.providers[0].id);
    }
    s.model_picker_models.clear();
    s.model_picker_loaded = false;
    s.model_picker_status.clear();
  });
  load_picker_models(st_.model_picker_provider);
}

void UiApp::load_picker_models(const std::string& provider_id) {
  if (provider_id.empty()) {
    // NO provider to ask about. Returning silently left `model_picker_loaded`
    // false, and the render paints "加载中…" on !loaded - so a picker opened
    // before the provider list existed (or after it came back empty) span a
    // spinner FOREVER with no request in flight. That is the "时间长了模型列表
    // 不加载" report: nothing was loading, the flag just never moved.
    update([&](AppState& s) {
      s.model_picker_loaded = true;
      s.model_picker_models.clear();
      s.model_picker_status = tr("没有可用的供应商，请先在设置里添加");
    });
    return;
  }
  // model.allEnabled returns every enabled model across ALL providers, with the
  // provider attached. The picker filters by provider in memory, so one request
  // covers the whole popup (switching providers costs nothing) and the list is
  // exactly what the session may use - the same source the backend resolves
  // against, instead of a per-provider view that could disagree.
  call_async("model.allEnabled", Json::object(),
             [this, provider_id](const BackendResult& r) {
    if (!r.ok) {
      // `model_picker_loaded` MUST be set even on failure. The render checks
      // `!loaded` to decide whether to paint "加载中…", so a failed request left
      // the picker showing a spinner forever with no retry - the "时间长了模型
      // 列表不加载" report. The failure is reported by the status line below.
      update([&](AppState& s) {
        if (s.model_picker_provider != provider_id) return;
        s.model_picker_loaded = true;
        s.model_picker_models.clear();
        s.model_picker_status = "加载失败：" + r.message;
      });
      return;
    }
    std::vector<AppState::ModelRow> rows;
    if (r.data.contains("models") && r.data["models"].is_array()) {
      const Json& arr = r.data["models"];
      for (size_t i = 0; i < arr.size(); ++i) {
        AppState::ModelRow row;
        parse_model_row(arr[i], &row);
        row.provider = jsonutil::get<std::string>(arr[i], "providerId", "");
        if (!row.id.empty() && row.enabled) rows.push_back(row);
      }
    }
    update([&](AppState& s) {
      if (s.model_picker_provider != provider_id) return;
      s.model_picker_models = rows;
      s.model_picker_loaded = true;
      s.model_picker_status.clear();
      // Open on the page the CURRENT model lives on: the left column is a
      // provider list, and the focus model's provider may not be the one that
      // happened to be selected (a fresh window defaults to providers[0]).
      if (!s.model_picker_focus.empty()) {
        int fallback = -1;
        for (size_t i = 0; i < rows.size(); ++i) {
          if (rows[i].id != s.model_picker_focus) continue;
          if (fallback < 0) fallback = static_cast<int>(i);
          // Prefer the exact (provider, model) pair; a same-name model on
          // another provider is a different choice.
          if (!s.model_picker_focus_provider.empty() &&
              !rows[i].provider.empty() &&
              rows[i].provider != s.model_picker_focus_provider) {
            continue;
          }
          if (!rows[i].provider.empty()) s.model_picker_provider = rows[i].provider;
          fallback = -1;   // exact match found: keep this page
          break;
        }
        // The pair was not in the enabled list (disabled/deleted): still land on
        // the provider the session remembers if it exists, rather than jumping to
        // whichever copy happened to be first.
        if (fallback >= 0) {
          if (!s.model_picker_focus_provider.empty()) {
            s.model_picker_provider = s.model_picker_focus_provider;
          } else if (!rows[fallback].provider.empty()) {
            s.model_picker_provider = rows[fallback].provider;
          }
        }
        s.model_picker_focus.clear();
        s.model_picker_focus_provider.clear();
      }
    });
  });
}

void UiApp::pick_model(const std::string& provider_id, const std::string& model_id) {
  if (model_id.empty()) return;
  std::string target = st_.model_picker_target;
  std::string sid = active_sid();
  update([&](AppState& s) {
    s.model_picker_open = false;
    s.model_picker_owner.clear();
    s.model_picker_target.clear();
  });
  if (target.empty()) {
    // the session's model. The PROVIDER is part of the choice: with the same
    // model id on two providers, storing only the id always sent the request to
    // the first one.
    std::string prov = provider_id;
    std::string prov_label;
    std::string old_model = st_.model;
    std::string old_provider = st_.model_provider;
    if (!prov.empty()) {
      for (size_t i = 0; i < st_.providers.size(); ++i) {
        if (st_.providers[i].id == prov) {
          prov_label = st_.providers[i].name.empty() ? prov : st_.providers[i].name;
          break;
        }
      }
    }
    update([&](AppState& s) {
      s.model = model_id;
      s.model_provider = prov;
      if (!prov_label.empty()) s.model_provider_label = prov_label;
      s.model_available = true;   // an explicit pick is by definition usable
    });
    // The thinking control is built from the model TABLE, not from the picker
    // row: without this the ladder/default only refreshed after saving the model
    // in provider settings ("保存一遍输入框的思考设置才能更新").
    refresh_model_availability();
    if (!sid.empty()) {
      // ONE route writes model + provider together and updates the LIVE loop.
      // Two calls used to race, and an auto-continue round that started between
      // them kept the old provider - the request went to Happy after the user
      // picked A6 ("A6 日志没有，全是 0 输出").
      call_async("session.setModel",
                 Json{{"sid", sid}, {"model", model_id}, {"providerId", prov}},
                 [this, sid](const BackendResult&) {
        call_async("session.refreshConfig", Json{{"sid", sid}});
        // The context window follows the model, so the water level must be
        // recomputed (the old percentage belongs to the old window).
        load_session_usage(sid);
        // A different model is usually a different PROVIDER: balance is stale.
        load_balances(false);
      });
    }
    if (!old_model.empty() &&
        (old_model != model_id || old_provider != prov)) {
      add_work_notice(tr("模型已切换：") + old_model + " → " + model_id);
    }
    return;
  }
  // a settings field: write the key (the field reads it back from settings)
  set_setting(target, model_id);
  toast(tr("已设为 ") + model_id);
}

// A settings field's model button. It renders the same popup as the composer,
// so "which model" is answered by the same component everywhere.
H UiApp::build_model_field(const std::string& owner, const std::string& setting_key,
                           const std::string& current, const std::string& placeholder) {
  H box = el("div", "model-field");
  box.key("model-field:" + owner);
  H btn = el("button", "model-pick-btn");
  btn.attr("type", "button");
  btn.attr("title", tr("选择模型"));
  btn.key("model-btn:" + owner);
  std::string key = setting_key;
  btn.on(EventKind::kClick, [this, owner, key](const std::string&) {
    open_model_picker(owner, key);
  });
  btn.add(comp::model_icon("", current));
  btn.add(el("span", "mpb-name").text(current.empty() ? placeholder : current));
  btn.add(el("span", "mpb-caret").text("\u25be"));
  box.add(btn);
  if (!current.empty()) {
    btn.attr("title", current + "（点击更换）");
    box.add(comp::icon_button("\u2715", tr("清除（继承）"), [this, key](const std::string&) {
      set_setting(key, std::string());
    }));
  }
  if (st_.model_picker_open && st_.model_picker_owner == owner) {
    VNodePtr pop = build_model_picker(owner, current, std::string());
    box.add(pop);
    // Anchored to this field's button, not to the whole window: the placement
    // pass measures and flips it when there is no room above.
    pop->key = "model-picker:" + owner;
  }
  return box;
}

H UiApp::build_model_picker(const std::string& owner, const std::string& current,
                            const std::string& current_provider) {
  H pop = el("div", "model-picker");
  pop.key("model-picker:" + owner);
  pop.anim(anim::kPop);
  H head = el("div", "mp-head");
  head.add(el("span", "mp-title").text(tr("选择模型")));
  head.add(el("span", "grow"));
  head.add(comp::icon_button("\u2715", tr("关闭"), [this](const std::string&) {
    update([&](AppState& s) {
      s.model_picker_open = false;
      s.model_picker_owner.clear();
    });
  }));
  pop.add(head);

  H cols = el("div", "mp-cols");
  // left: providers
  H plist = el("div", "mp-providers");
  for (size_t i = 0; i < st_.providers.size(); ++i) {
    const AppState::ProviderRow& p = st_.providers[i];
    bool active = p.id == st_.model_picker_provider;
    H item = el("div", active ? "mp-prov active" : "mp-prov");
    item.key("mp-" + p.id);
    std::string pid = p.id;
    item.on(EventKind::kClick, [this, pid](const std::string&) {
      update([&](AppState& s) {
        s.model_picker_provider = pid;
        s.model_picker_models.clear();
        s.model_picker_loaded = false;
        s.model_picker_status.clear();
        // A query typed against one provider's models should not silently
        // filter the next provider's list down to nothing.
        s.model_picker_query.clear();
      });
      load_picker_models(pid);
    });
    item.add(el("div", "mp-prov-name").text(p.name.empty() ? p.id : p.name));
    item.add(el("div", "mp-prov-kind dim").text(p.kind));
    plist.add(item);
  }
  if (st_.providers.empty()) {
    plist.add(comp::empty_state(tr("还没有供应商。"), "", nullptr));
  }
  cols.add(plist);

  // right: models of the selected provider
  H mside = el("div", "mp-models");
  H search = comp::search_box(st_.model_picker_query, tr("搜索模型"),
                              [this](const std::string& v) {
    // must re-render: the filter decides which rows exist
    update([&](AppState& s) { s.model_picker_query = v; });
  });
  // Keyed by provider: switching providers clears the query, but a focused
  // input's value is deliberately NOT patched (that is what keeps a caret from
  // jumping mid-typing), so the cleared state would never reach the DOM. A new
  // key recreates the node, which is the framework-level way to say "start over".
  search.key("mp-search:" + owner + ":" + st_.model_picker_provider);
  mside.add(search);
  // Filtering happens here rather than in the backend: the list is already in
  // memory and a round trip per keystroke would make typing feel laggy.
  std::vector<const AppState::ModelRow*> vis;
  for (size_t i = 0; i < st_.model_picker_models.size(); ++i) {
    const AppState::ModelRow& m = st_.model_picker_models[i];
    // The list holds every enabled model; the left column selects which
    // provider's models are shown.
    if (!m.provider.empty() && !st_.model_picker_provider.empty() &&
        m.provider != st_.model_picker_provider) {
      continue;
    }
    if (!st_.model_picker_query.empty()) {
      std::string ql = lower_ascii(st_.model_picker_query);
      if (lower_ascii(m.id + " " + m.display).find(ql) == std::string::npos) continue;
    }
    vis.push_back(&m);
  }
  // Above the threshold the list is sorted and grouped by initial, which only
  // means anything if the order is alphabetical.
  const bool grouped = vis.size() > 20;
  if (grouped) {
    std::sort(vis.begin(), vis.end(),
              [](const AppState::ModelRow* a, const AppState::ModelRow* b) {
      return lower_ascii(a->display.empty() ? a->id : a->display) <
             lower_ascii(b->display.empty() ? b->id : b->display);
    });
  }
  if (!st_.model_picker_loaded) {
    mside.add(el("div", "hint").text(tr("加载中…")));
  } else if (vis.empty()) {
    mside.add(comp::empty_state(
        st_.model_picker_query.empty() ? tr("这个供应商还没有启用中的模型。")
                                       : tr("没有匹配的模型。"),
        "", nullptr));
  } else {
    // A session from before provider identity was persisted has no remembered
    // provider. The backend then resolves by id (first enabled copy), so mark
    // that copy rather than every provider's copy as selected.
    std::string effective_provider = current_provider;
    if (effective_provider.empty() && !current.empty()) {
      for (size_t i = 0; i < st_.model_picker_models.size(); ++i) {
        if (st_.model_picker_models[i].id == current) {
          effective_provider = st_.model_picker_models[i].provider;
          break;
        }
      }
    }
    std::string last_group;
    H list = el("div", "mp-list");
    for (size_t i = 0; i < vis.size(); ++i) {
      const AppState::ModelRow& m = *vis[i];
      std::string label = m.display.empty() ? m.id : m.display;
      if (grouped) {
        char c = label.empty() ? '#' : label[0];
        std::string g;
        if (c >= 'a' && c <= 'z') g = std::string(1, static_cast<char>(c - 'a' + 'A'));
        else if (c >= 'A' && c <= 'Z') g = std::string(1, c);
        else if (c >= '0' && c <= '9') g = "#";
        else g = "·";
        if (g != last_group) {
          list.add(el("div", "mp-group").text(g));
          last_group = g;
        }
      }
      // Selection is the (provider, model) PAIR. Comparing the id alone marked
      // both providers' copies as chosen, so the page showed two checkmarks.
      bool cur = m.id == current &&
                 (effective_provider.empty() || m.provider.empty() ||
                  m.provider == effective_provider);
      H row = el("div", cur ? "mp-model active" : "mp-model");
      // Provider in the key: switching the left column between providers that
      // host the same model must build a NEW row, not reuse one whose active
      // class/checkmark belonged to the other provider's copy.
      row.key("mpm-" + m.provider + ":" + m.id);
      std::string mid = m.id;
      // The row carries its own provider (the list is cross-provider), which is
      // also what the backend needs to resolve the model's capabilities.
      std::string ppid = m.provider.empty() ? st_.model_picker_provider : m.provider;
      row.on(EventKind::kClick, [this, ppid, mid](const std::string&) {
        pick_model(ppid, mid);
      });
      row.add(comp::model_icon(m.icon, m.id));
      H nm = el("div", "mp-model-name");
      nm.add(el("span", "mp-model-id").text(label));
      H caps = el("span", "md-caps");
      bool any_cap = false;
      if (m.vision) { caps.add(el("i", "fa fa-eye").attr("title", tr("视觉"))); any_cap = true; }
      if (m.audio) { caps.add(el("i", "fa fa-volume-high").attr("title", tr("音频"))); any_cap = true; }
      if (m.video) { caps.add(el("i", "fa fa-video").attr("title", tr("视频"))); any_cap = true; }
      if (m.pdf) { caps.add(el("i", "fa fa-file-pdf").attr("title", tr("PDF"))); any_cap = true; }
      if (m.structured) { caps.add(el("i", "fa fa-brackets-curly").attr("title", tr("结构化输出"))); any_cap = true; }
      if (any_cap) nm.add(caps);
      row.add(nm);
      if (m.context_len > 0) {
        row.add(el("span", "mp-ctx dim").text(
            itos(static_cast<int>(m.context_len / 1000)) + "K"));
      }
      if (cur) row.add(el("i", "fa fa-check"));
      list.add(row);
    }
    mside.add(list);
  }
  if (!st_.model_picker_status.empty()) {
    mside.add(el("div", "pv-status").text(st_.model_picker_status));
  }
  cols.add(mside);
  pop.add(cols);
  return pop;
}

// ===========================================================================
// Settings actions: MCP / 外部工具
// ===========================================================================
// The shortcut table's stored binding for `action`, matched against the key the
// adapter reported (which now includes modifiers, so "Ctrl+W" is expressible).
bool UiApp::shortcut_matches(const std::string& key, const std::string& action,
                             const std::string& def) {
  std::string want = sv_str(st_.settings_values, "shortcuts." + action, def);
  if (want.empty()) want = def;
  return normalize_shortcut(want) == normalize_shortcut(key);
}

void UiApp::apply_enter_binding(const std::string& mode) {
  const bool ctrl = mode == "ctrlEnter";
  const std::string send = ctrl ? "Ctrl+Enter" : "Enter";
  const std::string nl = ctrl ? "Enter" : "Shift+Enter";
  set_setting("session.default.enterSend", ctrl ? "ctrlEnter" : "enter");
  set_setting("shortcuts.发送消息", send);
  set_setting("shortcuts.换行", nl);
  std::string sid = active_sid();
  update([&](AppState& s) { s.enter_send = ctrl ? "ctrlEnter" : "enter"; });
  if (!sid.empty()) {
    call_async("session.setEnterSend",
               Json{{"sid", sid}, {"enterSend", ctrl ? "ctrlEnter" : "enter"}});
  }
}
// 工作偏好：写设置并让下一轮把“改变成为 xxx”追加进上下文。
//
// Append-only is the point. Rebuilding the system prompt on every preference
// change would invalidate the provider's prompt cache and (worse) rewrite the
// rules the model already reasoned about. Instead the change is a NOTE the next
// round carries, and the next compaction bakes the current value into the
// rebuilt prompt - so the note is never needed twice.
void UiApp::apply_work_pref(const std::string& axis, const std::string& value) {
  const std::string sid = active_sid();
  const std::string key = axis == "cadence" ? "work.cadence"
                          : axis == "design" ? "work.design"
                                              : "work.delegation";
  update([&](AppState& s) {
    if (axis == "cadence") s.pref_cadence = value;
    else if (axis == "design") s.pref_design = value;
    else s.pref_delegation = value;
    // Keep the popup open: the axes are picked in one visit.
  });
  set_setting(key, value);
  if (!sid.empty()) {
    // The append note is a per-session event so it lands in THAT session's next
    // round, not in every session's.
    call_async("session.workPref",
               Json{{"sid", sid}, {"axis", axis}, {"value", value}});
  }
  render();
}

std::string UiApp::current_mode() const {
  if (st_.auto_mode) return "auto";
  if (st_.permission == "approve") return "manual";
  return "semi";
}
void UiApp::apply_mode(const std::string& mode) {
  // The THREE modes are the whole permission model now:
  //   manual = ask every write/terminal/network action
  //   semi   = no prompts, rounds are triggered manually (no auto-continue)
  //   auto   = no prompts, rounds continue automatically until the task ends
  // permissive is only a legacy STORED permission value; both semi and auto use
  // "full" so an old session cannot reintroduce the old per-path questions.
  const std::string perm = mode == "manual" ? "approve" : "full";
  const bool auto_on = (mode == "auto");
  const std::string sid = active_sid();
  update([&](AppState& s) {
    s.mode_menu_open = false;
    s.permission = perm;
    s.perm_index = perm == "approve" ? 0 : (perm == "full" ? 2 : 1);
    s.auto_mode = auto_on;
  });
  if (sid.empty()) {
    render();
    return;
  }
  call_async("session.setAutoMode", Json{{"sid", sid}, {"autoMode", auto_on}});
  // Permission upgrades require a confirmation token from the backend. Same
  // flow the old select used; it is one place so the two controls cannot drift.
  call_async("session.setPermission", Json{{"sid", sid}, {"permission", perm}},
             [this, sid, perm](const BackendResult& r) {
    if (r.ok || r.code != "confirm-required") return;
    call_async("session.requestPermissionToken",
               Json{{"sid", sid}, {"newPermission", perm}},
               [this, sid, perm](const BackendResult& t) {
      std::string token = jsonutil::get<std::string>(t.data, "token", "");
      if (token.empty()) return;
      call_async("session.setPermissionConfirm",
                 Json{{"sid", sid}, {"permission", perm}, {"token", token}});
    });
  });
  render();
}

void UiApp::detect_mcp() {
  call_async("mcp.detect", Json::object(), [this](const BackendResult& r) {
    if (!r.ok) return;
    size_t n = r.data.contains("scanned") && r.data["scanned"].is_array()
                   ? r.data["scanned"].size() : 0;
    toast(n > 0 ? (tr("探测到 ") + itos(static_cast<int>(n)) + tr(" 个 MCP 配置"))
                : tr("未发现 MCP 服务器配置"));
    load_mcp_tools();
  });
}

// Skill detection. The Skill page used to call detect_mcp, which only knows
// about MCP server configs - so a skill directory was never found, and MCP
// entries ended up listed where skills belong.
void UiApp::detect_skills() {
  call_async("skill.detect", Json::object(), [this](const BackendResult& r) {
    if (!r.ok) return;
    size_t n = r.data.contains("scanned") && r.data["scanned"].is_array()
                   ? r.data["scanned"].size() : 0;
    toast(n > 0 ? (tr("探测到 ") + itos(static_cast<int>(n)) + tr(" 个 Skill 目录"))
                : tr("未发现 Skill 目录"));
    load_skills();
  });
}

void UiApp::add_mcp() {
  if (st_.mcp_new_name.empty() || st_.mcp_new_dir.empty()) {
    toast(tr("请填写名称与目录"));
    return;
  }
  std::string name = st_.mcp_new_name;
  std::string dir = st_.mcp_new_dir;
  call_async("mcp.add", Json{{"name", name}, {"dir", dir}, {"enabled", true}},
             [this](const BackendResult& r) {
    if (!r.ok) return;
    update([&](AppState& s) {
      s.mcp_new_name.clear();
      s.mcp_new_dir.clear();
    });
    load_mcp_tools();
  });
}

void UiApp::remove_mcp(const std::string& name) {
  if (name.empty()) return;
  call_async("mcp.remove", Json{{"name", name}}, [this](const BackendResult&) {
    load_mcp_tools();
  });
}

void UiApp::toggle_mcp(const std::string& name, bool enabled) {
  if (name.empty()) return;
  call_async("mcp.setEnabled", Json{{"name", name}, {"enabled", enabled}},
             [this](const BackendResult&) {
    load_mcp_tools();
  });
}

// A skill is imported from a directory (same flow as MCP: pick a folder, the
// backend reads the manifest out of it).
void UiApp::add_skill() {
  if (!backend_) return;
  std::string dir = st_.skill_new_dir;
  if (dir.empty()) {
    toast(tr("请先选择目录"));
    return;
  }
  call_async("skill.import", Json{{"dir", dir}}, [this](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("导入失败：") + r.message);
      return;
    }
    update([&](AppState& s) { s.skill_new_dir.clear(); });
    load_skills();
    toast(tr("已导入 Skill"));
  });
}

// CLI 工具探测：在 PATH 上找常见的开发工具（git/node/python/cargo/...），把
// 找到的路径写进 environment.cliTools。只列出**找到的**，其余留给用户自己加。
void UiApp::detect_cli_tools() {
  call_async("environment.detectCliTools", Json::object(), [this](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("探测失败：") + r.message);
      return;
    }
    const Json& found = r.data.contains("tools") ? r.data["tools"] : r.data;
    if (!found.is_object()) return;
    // 合并进已有表（用户手填的不能被探测结果冲掉）
    Json cur = sv_obj(st_.settings_values, "environment.cliTools");
    size_t added = 0;
    for (Json::const_iterator it = found.begin(); it != found.end(); ++it) {
      if (!it.value().is_string()) continue;
      if (cur.contains(it.key())) continue;
      cur[it.key()] = it.value();
      ++added;
    }
    if (added == 0) {
      toast(tr("没有发现新的 CLI 工具"));
      return;
    }
    set_setting("environment.cliTools", cur);
    toast(tr("发现 ") + itos(static_cast<int>(added)) + tr(" 个 CLI 工具"));
  });
}

// 选文件 -> 写进某个设置键。驱动路径这类字段需要的是文件本身，用目录选择框
// 选不中，所以这里走 dialog.pickFile。
void UiApp::pick_file_into(const std::string& setting_key,
                           const std::string& filter_desc,
                           const std::string& filter_spec) {
  Json args = Json::object();
  if (!filter_desc.empty()) args["filterDesc"] = filter_desc;
  if (!filter_spec.empty()) args["filterSpec"] = filter_spec;
  call_async("dialog.pickFile", args, [this, setting_key](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("打开文件选择框失败"));
      return;
    }
    std::string path = jsonutil::get<std::string>(r.data, "path", "");
    if (path.empty()) return;  // cancelled
    set_setting(setting_key, path);
  });
}

// CLI 工具路径的两种选文件场景：改已有条目（合并进 map）和填新增草稿（只改草稿
// 输入框，等用户点"添加"）。分开是因为前者写设置、后者只动草稿。
void UiApp::pick_cli_tool_path(const std::string& key) {
  Json args = Json::object();
  args["filterDesc"] = tr("可执行文件");
  args["filterSpec"] = "*.exe;*.cmd;*.bat;*.ps1;*";
  call_async("dialog.pickFile", args, [this, key](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("打开文件选择框失败"));
      return;
    }
    std::string path = jsonutil::get<std::string>(r.data, "path", "");
    if (path.empty()) return;
    Json cur = sv_obj(st_.settings_values, "environment.cliTools");
    cur[key] = path;
    set_setting("environment.cliTools", cur);
  });
}

void UiApp::pick_cli_tool_draft() {
  Json args = Json::object();
  args["filterDesc"] = tr("可执行文件");
  args["filterSpec"] = "*.exe;*.cmd;*.bat;*.ps1;*";
  call_async("dialog.pickFile", args, [this](const BackendResult& r) {
    if (!r.ok) return;
    std::string path = jsonutil::get<std::string>(r.data, "path", "");
    if (path.empty()) return;
    update([&](AppState& s) { s.cli_new_value = path; });
  });
}

void UiApp::add_kv(const std::string& key_setting, const std::string& k,
                   const std::string& v) {
  if (k.empty()) {
    toast(tr("请填写键"));
    return;
  }
  // merge into the existing map so a single entry is added, not the whole table
  Json cur = sv_obj(st_.settings_values, key_setting);
  cur[k] = v;
  update([&](AppState& s) {
    s.mem_new_key.clear();
    s.mem_new_value.clear();
    s.env_new_key.clear();
    s.env_new_value.clear();
    s.cli_new_key.clear();
    s.cli_new_value.clear();
  });
  set_setting(key_setting, cur);
}

void UiApp::remove_kv(const std::string& key_setting, const std::string& k) {
  if (k.empty()) return;
  Json cur = sv_obj(st_.settings_values, key_setting);
  cur.erase(k);
  set_setting(key_setting, cur);
}

// One entry point for everything dropped on the window. The three cases are
// genuinely different, so the adapter tells us which one it is:
//   dir  -> open as a project (browsers only expose the name, so the backend
//           searches the usual roots for it)
//   file -> we only have the name; insert it as an attachment reference
//   url  -> insert the link into the composer
//   text -> insert the text into the composer
//
// Creating a terminal is one click: it runs the shell from settings, and the
// name is edited on the tab afterwards (nothing to type up front).
void UiApp::start_terminal(const std::string& shell, const std::string& label) {
  std::string sid = active_sid();
  if (sid.empty()) {
    toast(tr("请先打开一个会话"));
    return;
  }
  Json args = Json::object();
  args["sid"] = sid;
  if (!shell.empty()) args["shell"] = shell;
  if (!label.empty()) args["label"] = label;
  // ask for a size up front: the shell prints its first prompt for a console of
  // this width, and ConPTY tells the child about it
  if (st_.term_cols > 0 && st_.term_rows > 0) {
    args["cols"] = st_.term_cols;
    args["rows"] = st_.term_rows;
  }
  call_async("terminal.spawn", args, [this](const BackendResult& r) {
    if (!r.ok) {
      toast(tr("启动失败") + "：" + r.message);
      return;
    }
    std::string tid = jsonutil::get<std::string>(r.data, "tid", "");
    update([&](AppState& s) {
      if (!tid.empty()) s.term_tab = tid;  // jump to what we just started
      // You just asked for a terminal, so you must be able to see it: a filter
      // left over from an earlier search would otherwise hide its card on the
      // overview page.
      s.term_filter.clear();
    });
    term_focus_pending_ = true;  // the new terminal takes the keyboard
    load_terminals(active_sid());
    if (!tid.empty()) load_terminal_grid(tid);
    // The session is now "background busy" (a live terminal), and the project's
    // dot says so: a terminal that is merely OPEN prints nothing, so no
    // terminal.output event would have refreshed the row.
    mark_sessions_dirty();
  });
}

// A terminal is driven by keys, not by lines of text: Ctrl+C is a control byte,
// arrows depend on the program's cursor-key mode, and paste must be bracketed.
// The term engine owns that encoding (it is terminal knowledge); here we only
// forward the key press.
void UiApp::send_terminal_key(const KeyInput& k) {
  if (st_.term_tab == "all") return;  // the aggregate view has no single stdin
  std::string tid = st_.term_tab;
  std::string bytes;
  if (k.paste) {
    // a paste is not typing: bracketed paste is how a shell knows to skip
    // auto-indent and not run the text as commands
    bool bracketed = false;
    std::map<std::string, Json>::iterator it = st_.term_grids.find(tid);
    if (it != st_.term_grids.end()) {
      bracketed = jsonutil::get<bool>(it->second, "bracketedPaste", false);
    }
    bytes = vt::encode_paste(k.text, bracketed);
  } else {
    // arrows switch between SS3 and CSI depending on the mode the program set
    bool app_keys = false;
    std::map<std::string, Json>::iterator it = st_.term_grids.find(tid);
    if (it != st_.term_grids.end()) {
      app_keys = jsonutil::get<bool>(it->second, "appKeys", false);
    }
    st_.term_app_keys = app_keys;
    bytes = vt::encode_key(k.key, k.ctrl, k.alt, k.shift, app_keys);
  }
  if (bytes.empty()) return;
  // Remember what was typed into this terminal. "输入匹配" searches these, and
  // a terminal's commands are not visible in its name or (once the screen has
  // scrolled) necessarily on it either. Enter starts a new line of input.
  {
    std::string& log = st_.term_input_log[tid];
    if (bytes == "\r") {
      log += "\n";
    } else if (bytes.size() == 1 && bytes[0] == 0x7f) {
      if (!log.empty() && log[log.size() - 1] != '\n') log.erase(log.size() - 1);
    } else if (bytes.size() == 1 && bytes[0] >= 0x20) {
      log += bytes;
    } else if (bytes.size() > 1 && bytes[0] >= 0x20) {
      log += bytes;  // pasted text
    }
    if (log.size() > 8192) log.erase(0, log.size() - 8192);
  }
  // Queue and flush: keystrokes are bytes whose ORDER carries the meaning, and
  // the transport is async, so writing them in parallel lets a fast typist's
  // last character overtake the Enter. One write in flight at a time.
  term_key_queue_ += bytes;
  flush_terminal_keys();
}

// Send the queued keystrokes, one request at a time, preserving order. The next
// chunk goes out only when the previous one has been acknowledged (or failed),
// so the shell always sees the keys in the order they were pressed.
void UiApp::flush_terminal_keys() {
  if (term_key_inflight_) return;
  if (term_key_queue_.empty()) return;
  if (st_.term_tab == "all") {
    term_key_queue_.clear();
    return;
  }
  std::string tid = st_.term_tab;
  std::string chunk;
  chunk.swap(term_key_queue_);
  term_key_inflight_ = true;
  call_async("terminal.write", Json{{"tid", tid}, {"text", chunk}},
             [this](const BackendResult& r) {
    term_key_inflight_ = false;
    if (!r.ok) {
      term_key_queue_.clear();  // the terminal is gone; do not keep retrying
      toast(tr("发送失败") + "：" + r.message);
      return;
    }
    flush_terminal_keys();
  });
}

// The panel draws the engine's screen grid, not the raw byte stream: escape
// sequences are already resolved into cells by the time it gets here.
void UiApp::load_terminal_grid(const std::string& tid) {
  if (tid.empty()) return;
  term_grid_inflight_ = true;
  call_async("terminal.grid", Json{{"tid", tid}},
             [this, tid](const BackendResult& r) {
    term_grid_inflight_ = false;
    if (!r.ok) return;
    // Skip the re-render when nothing changed: this runs ~20x/sec while a
    // terminal is visible, and an idle terminal's screen is byte-identical.
    std::map<std::string, Json>::iterator it = st_.term_grids.find(tid);
    if (it != st_.term_grids.end() && it->second == r.data) return;
    update([&](AppState& s) {
      // Only the grid on screen is useful. Keeping one entry per terminal made
      // the overview's round-robin accumulate a full 1200-row JSON (with styled
      // runs) for every terminal in the session. Other cards use the 16 KB text
      // tail; selecting a terminal fetches its grid then.
      std::map<std::string, Json>().swap(s.term_grids);
      s.term_grids[tid] = r.data;
      // A REPLAYED terminal (a record from a previous run) has no live output
      // buffer, so the overview's filters matched nothing. Fold the replayed
      // text in once, so searching a restored terminal works like a live one.
      if (jsonutil::get<std::string>(r.data, "replay", "") == "log" &&
          s.term_outputs.find(tid) == s.term_outputs.end()) {
        std::string text;
        if (r.data.contains("lines") && r.data["lines"].is_array()) {
          const Json& lines = r.data["lines"];
          for (size_t i = 0; i < lines.size(); ++i) {
            if (!lines[i].is_array()) continue;
            for (size_t k = 0; k < lines[i].size(); ++k) {
              text += jsonutil::get<std::string>(lines[i][k], "t", "");
            }
            text += "\n";
          }
        }
        const size_t kTail = 16 * 1024;
        if (text.size() > kTail) text.erase(0, text.size() - kTail);
        if (!text.empty()) {
          s.term_outputs[tid] = text;
          // Bounded: this map is per-SESSION and a long session can hold
          // hundreds of replayed terminals. 16 KB each with no cap was one of
          // the steady memory growers (500 MB after a few hours). Keep the most
          // recently touched ones; the rest re-fetch their tail when opened.
          const size_t kMaxOutputs = 24;
          if (s.term_outputs.size() > kMaxOutputs) {
            for (std::map<std::string, std::string>::iterator oit =
                     s.term_outputs.begin();
                 oit != s.term_outputs.end() && s.term_outputs.size() > kMaxOutputs;) {
              if (oit->first == tid) {
                ++oit;
                continue;
              }
              oit = s.term_outputs.erase(oit);
            }
          }
        }
      }
    });
  });
}
// Report how many character cells fit. The backend resizes the pseudo console,
// which is what lets a full-screen program lay itself out correctly.
void UiApp::resize_terminal(int cols, int rows) {
  if (cols <= 0 || rows <= 0) return;
  if (cols == st_.term_cols && rows == st_.term_rows) return;
  st_.term_cols = cols;
  st_.term_rows = rows;
  if (st_.term_tab == "all") return;
  std::string tid = st_.term_tab;
  call_async("terminal.resize", Json{{"tid", tid}, {"cols", cols}, {"rows", rows}});
  load_terminal_grid(tid);
}

// Renaming a terminal only touches its label (the shell keeps running).
void UiApp::rename_terminal(const std::string& tid, const std::string& label) {
  if (tid.empty()) return;
  update([&](AppState& s) {
    for (size_t i = 0; i < s.terminals.size(); ++i) {
      if (s.terminals[i].tid == tid) s.terminals[i].label = label;
    }
    s.term_renaming.clear();
    s.term_rename_text.clear();
  });
  call_async("terminal.rename", Json{{"tid", tid}, {"label", label}});
}

void UiApp::handle_drop(const std::string& kind, const std::string& value) {
  if (value.empty()) return;
  if (kind == "dir") {
    handle_dropped_folder(value);
    return;
  }
  if (st_.active_tab == "home") {
    toast(tr("请先打开一个会话"));
    return;
  }
  if (kind == "url" || kind == "text") {
    // A link IS text: it belongs in the message, where it can be read in context.
    //
    // Selected text dragged into the window used to fall through to the
    // ATTACHMENT branch below (it is not a dir and not a url), so dragging a
    // sentence to quote it added a chip called "hello world" - the "拖拽文字会被
    // 当作附件" report. Only a real file path is an attachment.
    std::string insert = value;
    if (kind == "text") {
      // A dragged file from Explorer arrives as text/plain too; that one IS an
      // attachment. Recognise it by the shape of a path (drive letter or a
      // leading slash / backslash) and only then treat it as a file.
      const bool looks_path =
          (insert.size() > 2 && insert[1] == ':' &&
           ((insert[0] >= 'A' && insert[0] <= 'Z') ||
            (insert[0] >= 'a' && insert[0] <= 'z'))) ||
          (!insert.empty() && (insert[0] == '/' || insert[0] == '\\'));
      if (looks_path) {
        update([&](AppState& s) {
          bool dup = false;
          for (size_t k = 0; k < s.attachments.size(); ++k) {
            if (s.attachments[k] == insert) dup = true;
          }
          if (!dup) s.attachments.push_back(insert);
        });
        toast(tr("已添加附件"));
        return;
      }
    }
    update([&](AppState& s) {
      if (!s.session_input.empty() && s.session_input.back() != ' ') {
        s.session_input += ' ';
      }
      s.session_input += insert;
    });
    VNodePtr ta = find_by_key(tree_, "session-input");
    if (ta && ta->dom.valid()) dom_.set_attr(ta->dom, "value", st_.session_input);
    toast(kind == "url" ? tr("已插入链接") : tr("已插入文本"));
    return;
  }
  // A dropped FILE is an attachment, not text: it becomes a chip like an
  // uploaded one, so the model still gets a readable path but the input stays
  // clean.
  update([&](AppState& s) {
    bool dup = false;
    for (size_t k = 0; k < s.attachments.size(); ++k) {
      if (s.attachments[k] == value) dup = true;
    }
    if (!dup) s.attachments.push_back(value);
  });
  toast(tr("已添加附件"));
}

// An upload finished. The files were stored inside the project by the backend,
// so the model can read them with its ordinary file tools - what it needs is the
// path. We insert the relative paths into the composer (and say so), rather than
// silently attaching something the user cannot see.
void UiApp::handle_upload_reply(const std::string& reply_json) {
  Json j;
  try {
    j = Json::parse(reply_json);
  } catch (...) {
    toast(tr("上传失败"));
    return;
  }
  const Json& files = j.contains("files") ? j["files"] : Json::array();
  if (!files.is_array() || files.empty()) {
    std::string err = jsonutil::get<std::string>(j, "error", "");
    toast(err.empty() ? tr("未选择文件") : (tr("上传失败") + "：" + err));
    return;
  }
  if (st_.active_tab == "home") {
    toast(tr("请先打开一个会话"));
    return;
  }
  // Attachments become chips above the input, NOT @paths in the text: a path is
  // not text, and mixing the two made it impossible to see what was attached.
  size_t added = 0;
  update([&](AppState& s) {
    for (size_t i = 0; i < files.size(); ++i) {
      std::string rel = jsonutil::get<std::string>(files[i], "rel", "");
      if (rel.empty()) continue;
      bool dup = false;
      for (size_t k = 0; k < s.attachments.size(); ++k) {
        if (s.attachments[k] == rel) dup = true;
      }
      if (dup) continue;
      s.attachments.push_back(rel);
      ++added;
    }
  });
  if (added == 0) return;
  toast(tr("已添加附件") + "（" + itos(static_cast<int>(added)) + "）");
}

// Terminals matching the current filter, in display order. An empty filter means
// "everything", so the strip and the overview both go through here.
//
// Three haystacks, because "find that terminal" means different things:
//   name  (always)  the tab label, the shell, and the #id
//   input (opt-in)  the commands typed into it
//   text  (opt-in)  its whole screen, output included
std::vector<const TermItem*> UiApp::filtered_terminals() const {
  std::vector<const TermItem*> out;
  const std::string& pat = st_.term_filter;
  std::vector<const TermItem*> all = ordered_terminals();
  for (size_t i = 0; i < all.size(); ++i) {
    const TermItem& t = *all[i];
    if (pat.empty()) {
      out.push_back(&t);
      continue;
    }
    std::string name = "#" + term_display_no(t.tid) + " " + term_display_name(t) +
                       " " + t.shell;
    bool hit = term_match_one(name, pat);
    if (!hit && st_.term_filter_input) {
      std::map<std::string, std::string>::const_iterator it =
          st_.term_input_log.find(t.tid);
      if (it != st_.term_input_log.end()) hit = term_match_one(it->second, pat);
    }
    if (!hit && st_.term_filter_text) {
      std::map<std::string, Json>::const_iterator it = st_.term_grids.find(t.tid);
      if (it != st_.term_grids.end()) hit = term_match_one(term_grid_text(it->second), pat);
    }
    if (hit) out.push_back(&t);
  }
  return out;
}

// The terminal filter strip: matching modes + the search box.
//
// This is the ORIGINAL layout (a `td-search` row inside the 所有 page). Batch 44
// moved it into a new `td-tools` box with the sort button, which is what the user
// rejected: "莫名其妙给终端按钮多搞个盒子". The search belongs with the list it
// filters; ordering is a header control and lives in `td-head`.
//
// Matching is live (every keystroke re-filters); the two toggles widen it. They
// are icon-only because the strip is narrow, and their titles explain them.
H UiApp::build_terminal_toolbar() {
  H box = el("div", "td-search");
  box.key("term-search");
  H inp = comp::text_input(st_.term_filter, tr("筛选终端…"),
                           [this](const std::string& v) {
    update([&](AppState& s) { s.term_filter = v; });
  });
  inp.key("term-filter-input");
  box.add(inp);
  box.add(comp::icon_button("\u2318", tr("输入匹配：也匹配该终端执行过的命令"),
                            [this](const std::string&) {
    update([&](AppState& s) { s.term_filter_input = !s.term_filter_input; });
  }).cls(st_.term_filter_input ? "on" : ""));
  box.add(comp::icon_button("\u2261", tr("全文匹配：也匹配终端屏幕上的全部内容（含输出）"),
                            [this](const std::string&) {
    update([&](AppState& s) { s.term_filter_text = !s.term_filter_text; });
  }).cls(st_.term_filter_text ? "on" : ""));
  // 排序 sits NEXT TO the filter, in the same row: both answer "where is that
  // terminal?". It used to live in the header, where the row's own click
  // handler swallowed it (reorder + close at once); moving it here is also what
  // lets the header go back to being one big click target.
  H ord = comp::icon_button(
      "\u21c5",
      st_.term_newest_first ? tr("最新在前；点击改为最早在前")
                            : tr("最早在前；点击改为最新在前"),
      [this](const std::string&) {
    // Re-fetch in the new direction: the list order comes from the backend.
    // Nothing renumbers - the # shown is the tid, which the model also sees.
    // a terminal's # is its creation rank, so nothing here renumbers.
    std::string sid = active_sid();
    if (!sid.empty()) load_terminals(sid);
  });
  ord.key("term-sort");
  ord.cls(st_.term_newest_first ? "on" : "");
  box.add(ord);
  return box;
}

// Close a terminal's TAB without ending it. The process keeps running (the model
// may still be using it) - only 停止 kills it.
//
// The terminal stays in the list: `terminals` is what BOTH the strip and the
// overview read, and only the STRIP skips closed ones (term_tab_closed). Removing
// it here is what made a closed terminal vanish from 所有 as well, so it looked
// gone until the next backend refresh put it back.
void UiApp::close_terminal_tab(const std::string& tid) {
  if (tid.empty()) return;
  update([&](AppState& s) {
    bool known = false;
    for (size_t i = 0; i < s.term_hidden.size(); ++i) {
      if (s.term_hidden[i] == tid) { known = true; break; }
    }
    if (!known) s.term_hidden.push_back(tid);
    if (s.term_tab == tid) s.term_tab = "all";
    if (s.term_renaming == tid) {
      s.term_renaming.clear();
      s.term_rename_text.clear();
    }
  });
}

// Bring back a closed terminal's tab. Closing only hides the tab (the process
// keeps running), and the overview card does this on click, so the tab is
// recoverable from the list where the terminal is visible.
//
// The reopened tab goes to the END of the strip: reopening is "give me this
// back", and it should appear where a new tab would - not jump into numeric
// position in the middle of the strip (which is what the backend's tid sort
// would do, and it makes the tab you just asked for hard to find).
void UiApp::reopen_terminal_tab(const std::string& tid) {
  if (tid.empty()) return;
  update([&](AppState& s) {
    for (size_t i = 0; i < s.term_hidden.size(); ++i) {
      if (s.term_hidden[i] == tid) {
        s.term_hidden.erase(s.term_hidden.begin() + i);
        break;
      }
    }
    for (size_t i = 0; i < s.term_order.size(); ++i) {
      if (s.term_order[i] == tid) {
        s.term_order.erase(s.term_order.begin() + i);
        break;
      }
    }
    s.term_order.push_back(tid);
  });
}

void UiApp::handle_native_drop(const std::string& kind, const std::string& path) {
  if (path.empty()) return;
  if (kind == "dir") {
    // GTK gave us the real path, so there is nothing to resolve: open it.
    call_async("project.open", Json{{"path", path}},
               [this](const BackendResult& r) {
      if (r.ok) toast(tr("已打开拖入的项目"));
      load_projects();
    });
    return;
  }
  handle_drop("file", path);
}

void UiApp::handle_dropped_folder(const std::string& name) {  if (name.empty()) return;
  call_async("project.resolveDrop", Json{{"name", name}}, [this, name](const BackendResult& r) {
    if (!r.ok) return;
    if (jsonutil::get<bool>(r.data, "notFound", false)) {
      toast(tr("未找到文件夹「") + name + "」，请用「打开文件夹」手动选择");
      return;
    }
    std::string path = jsonutil::get<std::string>(r.data, "path", "");
    if (path.empty()) return;
    call_async("project.open", Json{{"path", path}}, [this](const BackendResult& r2) {
      if (r2.ok) toast(tr("已打开拖入的项目"));
      load_projects();
    });
  });
}

void UiApp::close_tab(const std::string& id) {
  if (id == "home") return;
  // Where to go after closing: back through the visit stack, skipping tabs that
  // are gone. Only when the stack has nothing usable do we fall back to home -
  // jumping to a fixed tab is what made closing feel random.
  std::string next;
  bool closing_active = (id == st_.active_tab);
  update([&](AppState& s) {
    for (size_t i = 0; i < s.tab_ids.size(); ++i) {
      if (s.tab_ids[i] == id) {
        s.tab_ids.erase(s.tab_ids.begin() + i);
        break;
      }
    }
    for (size_t i = 0; i < s.sessions.size(); ++i) {
      if (s.sessions[i].id == id) {
        s.sessions.erase(s.sessions.begin() + i);
        break;
      }
    }
    if (!closing_active) return;
    // pop the stack until we find a tab that still exists
    while (!s.tab_history.empty()) {
      std::string cand = s.tab_history.back();
      s.tab_history.pop_back();
      if (cand == id) continue;
      bool alive = false;
      for (size_t i = 0; i < s.tab_ids.size(); ++i) {
        if (s.tab_ids[i] == cand) alive = true;
      }
      if (alive) {
        next = cand;
        break;
      }
    }
    if (next.empty()) next = "home";
  });
  if (closing_active) {
    // The session view of the closed tab is dead weight (and its sid could be
    // reused), so drop it.
    views_.erase(id);
    if (last_session_key_ == id) last_session_key_.clear();
    switch_tab(next, -1);  // closing always retraces: animate as a "back"
  }
}

// 拖动标签调换顺序：把 from 移到 to 原来的位置（其余标签相对顺序不变）。
// 主页固定在第一位——它不是工作标签，而是一个入口。
// 按设置里的 ui.tabOrder 重排已打开的标签：用户的排列是持久化的安排，重启后
// 新开同一个会话应当回到原来的位置。未知 id 保持原顺序排在后面，主页永远第一。
void UiApp::apply_saved_tab_order() {
  if (!st_.settings_values.is_object() ||
      !st_.settings_values.contains("ui.tabOrder")) {
    return;
  }
  const Json& raw = st_.settings_values["ui.tabOrder"];
  Json order = (raw.is_object() && raw.contains("value")) ? raw["value"] : raw;
  if (order.is_array()) {
    std::vector<std::string> out;
    out.push_back("home");
    for (size_t i = 0; i < order.size(); ++i) {
      if (!order[i].is_string()) continue;
      std::string id = order[i].get<std::string>();
      if (id == "home") continue;
      for (size_t k = 0; k < st_.tab_ids.size(); ++k) {
        if (st_.tab_ids[k] == id) {
          bool dup = false;
          for (size_t j = 0; j < out.size(); ++j) if (out[j] == id) dup = true;
          if (!dup) out.push_back(id);
        }
      }
    }
    for (size_t k = 0; k < st_.tab_ids.size(); ++k) {
      bool known = false;
      for (size_t j = 0; j < out.size(); ++j) if (out[j] == st_.tab_ids[k]) known = true;
      if (!known) out.push_back(st_.tab_ids[k]);
    }
    st_.tab_ids = out;
  }
}

void UiApp::move_tab(const std::string& from, const std::string& to, bool after) {
  if (from.empty() || to.empty() || from == to) return;
  if (from == "home" || to == "home") return;
  update([&](AppState& s) {
    int fi = -1, ti = -1;
    for (size_t i = 0; i < s.tab_ids.size(); ++i) {
      if (s.tab_ids[i] == from) fi = static_cast<int>(i);
      if (s.tab_ids[i] == to) ti = static_cast<int>(i);
    }
    if (fi < 0 || ti < 0) return;
    std::string moved = s.tab_ids[fi];
    s.tab_ids.erase(s.tab_ids.begin() + fi);
    // The target is still in the list; its index after the erase is the base.
    // BEFORE = its index, AFTER = one past it. (The old "ti - 1" rule made a
    // drop on the adjacent tab a no-op, so dragging looked broken.)
    ti = -1;
    for (size_t i = 0; i < s.tab_ids.size(); ++i) {
      if (s.tab_ids[i] == to) ti = static_cast<int>(i);
    }
    if (ti < 0) return;
    int insert = after ? ti + 1 : ti;
    if (insert < 0) insert = 0;
    if (insert > static_cast<int>(s.tab_ids.size())) insert = static_cast<int>(s.tab_ids.size());
    s.tab_ids.insert(s.tab_ids.begin() + insert, moved);
  });
  // 顺序是用户的安排，重启后应当还在：写回设置。
  Json order = Json::array();
  for (size_t i = 0; i < st_.tab_ids.size(); ++i) order.push_back(st_.tab_ids[i]);
  set_setting("ui.tabOrder", order);
}

void UiApp::open_or_focus_side_tab(const std::string& kind) {
  if (kind.empty()) return;  // never silently default to a tab kind
  const SideKind* k = side_kind(kind);
  // Opening a panel implies wanting to SEE it: a manually collapsed side panel
  // must expand, or the click looks broken (the panel was "opened" but nothing
  // appeared).
  if (st_.side_collapsed) {
    update([&](AppState& s) { s.side_collapsed = false; });
  }
  // A singleton kind focuses its existing tab; a multi kind (files, git) always
  // adds another, because two file panels are two directories.
  if (k && !k->multi) {
    for (size_t i = 0; i < st_.side_tabs.size(); ++i) {
      if (st_.side_tabs[i].kind == kind) {
        std::string key = st_.side_tabs[i].id;
        update([&](AppState& s) {
          if (!s.active_side.empty() && s.active_side != key) {
            s.side_history.push_back(s.active_side);
          }
          s.active_side = key;
        });
        load_side_tab(key);
        return;
      }
    }
  }
  std::string id;
  update([&](AppState& s) {
    s.side_seq++;
    SideTab t;
    t.id = "sb" + itos(s.side_seq);
    t.kind = kind;
    t.title = side_title(t.kind);
    s.side_tabs.push_back(t);
    if (!s.active_side.empty() && s.active_side != t.id) {
      s.side_history.push_back(s.active_side);
    }
    s.active_side = t.id;
    id = t.id;
  });
  load_side_tab(id);
}

// Load (or reload) one panel's data. Each panel loads its OWN state, so two
// file panels can sit in different directories without fighting.
void UiApp::load_side_tab(const std::string& id) {
  std::string kind;
  std::string path;
  for (size_t i = 0; i < st_.side_tabs.size(); ++i) {
    if (st_.side_tabs[i].id == id) {
      kind = st_.side_tabs[i].kind;
      path = st_.side_tabs[i].path;
    }
  }
  if (kind == "subagents") load_subagents(active_sid());
  if (kind == "files" && !st_.active_pid.empty()) load_files(id, st_.active_pid, path);
  if (kind == "git" && !st_.active_pid.empty()) load_git(id);
  if (kind == "workflow") load_workflows(active_sid());
  if (kind == "usage") {
    load_session_usage(active_sid());
    // Opening the panel is a deliberate "what is left?" moment.
    load_balances(true);
  }
}
// 侧栏标签拖拽排序：把 from 放到 to 的左半边（before）或右半边（after）。
void UiApp::move_side_tab(const std::string& from, const std::string& to, bool after) {
  if (from.empty() || to.empty() || from == to) return;
  update([&](AppState& s) {
    int fi = -1;
    for (size_t i = 0; i < s.side_tabs.size(); ++i) {
      if (s.side_tabs[i].id == from) fi = static_cast<int>(i);
    }
    if (fi < 0) return;
    SideTab moved = s.side_tabs[fi];
    s.side_tabs.erase(s.side_tabs.begin() + fi);
    int ti = -1;
    for (size_t i = 0; i < s.side_tabs.size(); ++i) {
      if (s.side_tabs[i].id == to) ti = static_cast<int>(i);
    }
    if (ti < 0) return;
    int insert = after ? ti + 1 : ti;
    if (insert < 0) insert = 0;
    if (insert > static_cast<int>(s.side_tabs.size())) {
      insert = static_cast<int>(s.side_tabs.size());
    }
    s.side_tabs.insert(s.side_tabs.begin() + insert, moved);
  });
}

void UiApp::close_side_tab(const std::string& id) {
  std::string next;
  bool closing_active = (id == st_.active_side);
  update([&](AppState& s) {
    for (size_t i = 0; i < s.side_tabs.size(); ++i) {
      if (s.side_tabs[i].id == id) {
        s.side_tabs.erase(s.side_tabs.begin() + i);
        break;
      }
    }
    // Closing a panel while the "+" page is open must not leave that page
    // standing over the panel you just closed: the page belongs to the panel.
    s.side_menu_open = false;
    if (!closing_active) return;
    // Same rule as the top strip: go back to the panel you came from, skipping
    // ones that are gone. Only fall back to the first tab when nothing is left.
    while (!s.side_history.empty()) {
      std::string cand = s.side_history.back();
      s.side_history.pop_back();
      if (cand == id) continue;
      bool alive = false;
      for (size_t i = 0; i < s.side_tabs.size(); ++i) {
        if (s.side_tabs[i].id == cand) alive = true;
      }
      if (alive) {
        next = cand;
        break;
      }
    }
    if (next.empty() && !s.side_tabs.empty()) next = s.side_tabs[0].id;
    s.active_side = next;
  });
  if (closing_active && !next.empty()) load_side_tab(next);
}

}  // namespace ui
}  // namespace fs
