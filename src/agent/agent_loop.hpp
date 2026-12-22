// agent_loop.hpp - Agent 主循环状态机（agent-loop.md）
//
// Design notes (why it looks like this):
//
// * The loop owns NO provider shape. It builds a provider-neutral conversation
//   and lets prompt::adapt() render it, so switching models mid-session (or
//   running against Anthropic) cannot produce a malformed request.
// * One model reply may contain several tool calls. They are executed in order
//   and each result is appended as its own `tool` message, matched by call id.
//   The old code lumped every result into one Anthropic-shaped user message,
//   which OpenAI-compatible endpoints ignored - the model then repeated the
//   same call until the iteration cap.
// * Every step is bounded: max tool rounds per turn, max consecutive identical
//   calls, max auto-continues. A loop that cannot make progress must stop and
//   say why, not spin.
#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "agent_context.hpp"
#include "fs_clock.hpp"
#include "fs_error.hpp"
#include "fs_json.hpp"
#include "history_builder.hpp"
#include "overfit.hpp"
#include "tool_registry.hpp"

namespace fs {

// Loop 状态（agent-loop.md 1）
enum class LoopState {
  kIdle,
  kPlanning,
  kToolCalling,
  kWaiting,      // 等 permission 批准 / ask 回答
  kTurnDone,
};

const char* loop_state_str(LoopState s);

// 事件回调（后端->UI，ui-events.md 2）
using EventFn = std::function<void(const std::string& event, const Json& payload)>;

// 模型调用抽象（ProviderClient 包装，便于测试桩）
struct ModelCallRequest {
  std::string model;
  // The connection the user picked for this model. Two providers can serve the
  // same model id; empty = resolve by name (legacy).
  std::string provider;
  Json messages = Json::array();  // 中性消息（prompt::adapt 之前）
  Json tools = Json::array();     // 中性工具定义 [{name, description, parameters}]
  bool auto_mode = false;
  // 会话亲和 id（kPlan 套餐连接透传为 x-opencode-session，provider.md §5）
  std::string session_id;
  // 思考强度（模型档位；空 = 不发送）
  std::string thinking;
  // Abort predicate handed all the way down to the SSE reader (see
  // ChatRequest::cancel). The loop sets it to its own suspend flag, so 停止生成
  // cuts a streaming answer instead of waiting for it to finish.
  std::function<bool()> cancel;
  // Reasoning/thinking deltas (not the answer): progress for the watchdog and
  // text for the UI thinking block.
  std::function<void(const std::string&)> on_reasoning;
  // Nobody is watching this call (auto mode, a subagent, a wake timer). A
  // failure cannot be reacted to, so the retry budget is much larger - see
  // RetryPolicy::unattended_max_retries.
  bool unattended = false;
};

struct ModelCallResult {
  std::string text;
  Json tool_calls = Json::array();  // 中性 [{id,name,args}]（已归一化）
  std::string error;                // 空=成功
  int64_t in_tokens = 0;
  int64_t out_tokens = 0;
  int64_t cache_tokens = 0;
  bool cache_known = false;  // false = the endpoint reported no cache figure
  // Appended at the END so existing aggregate initializers keep their order.
  std::string thinking;
  // "stop" | "length" | "content_filter" | "tool_use" | "end_turn" | ...
  // Verbatim from the provider; empty when it reported nothing. A relay that
  // cuts the stream mid-answer leaves this set (or empty), and the UI uses it to
  // say WHY the reply ended instead of pretending it was complete.
  std::string stop_reason;
};

class AgentLoop {
 public:
  struct Options {
    HistoryBuilder::Options history;
    ContextInput context;           // 稳定上下文（宿主每轮刷新）
    EventFn event;                  // 事件推送
    std::string cwd;                // 项目根
    std::string sid;
    std::string pid;
    std::string model;
    std::string provider;                    // 模型所属连接（同名模型区分供应商）
    std::string permission = "permissive";  // 文件权限档
    std::string thinking;                   // 思考强度
    std::string thinking_lang = "";         // 思考语言（zh/en；空=不指定）
    // Safety net, not a feature: a model that never stops calling tools would
    // otherwise burn the user's quota forever. Set high enough that real work
    // never reaches it; when it trips the turn is PAUSED (not failed) and says so
    // in one line, and the user can continue.
    int max_tool_rounds = 200;              // 单轮最多模型往返次数（安全上限）
    int max_repeat_calls = 3;               // 连续相同调用上限
    // No hard auto-continue cap: open todos / an open plan are the stop
    // condition, and the empty-round + repeat guards already stop a runaway.
    // <=0 means unlimited. A configured positive value is only a test/safety net.
    int max_auto_continues = 0;
    // 无人值守（子代理）：需要批准的动作直接拒绝并回填原因，而不是进入
    // waiting 等一个不会有人按的按钮。
    bool unattended = false;
    // 防过拟合（默认关，设置 session.overfitEnabled）。只发提示事件，
    // 后端不截断（agent-loop.md §5）。
    bool overfit_enabled = false;
    // No token progress for this long aborts the model call (a relay can hold an
    // SSE socket open forever). 0 = the default 10 minutes; tests set it low.
    int64_t model_progress_timeout_ms = 10LL * 60 * 1000;
    // A subagent/fork loop has a STATIC runtime block (its environment never
    // changes). Wrapping every user/guidance message with the same <runtime>
    // XML repeated it on every input and wasted tokens; with this flag the
    // block is emitted once, on the first user message.
    bool runtime_once = false;
    // Process shutdown. Aborts model calls and tools even when this loop never
    // received interrupt(); subagent loops are not in AgentHost::loops_, so they
    // had no way to be stopped and kept the app process alive on window close.
    std::function<bool()> external_cancel;
  };

  explicit AgentLoop(Options opts);

  // 状态查询
  // atomic: the turn runs on its own thread while the UI polls state() to paint
  // the status dot. A plain enum read there is a data race.
  LoopState state() const { return state_.load(); }

  // ---- 统一状态快照 -------------------------------------------------------
  // 状态只有一个来源：LOOP。它每次改变后发布**整份**快照，不是增量补丁。
  //
  // 为什么是整份：以前每个状态字段各自发一条事件（或压根不发），前端因此
  // 只能猜测——`turn_active_` 是判忙的唯一权威，却零事件，UI 只好用 2s 看门狗
  // 轮询；`state_` 有 11 处迁移不发事件；`loop_state()` 与 `any_running()` 甚至
  // 用相反的判据。整份快照让“前端看到的”和“Loop 持有的”在结构上无法分叉。
  //
  // 发布时机：任何会改变下列字段的地方调 publish_state()。URGENT 只在“用户
  // 刚刚操作过、必须立刻回显”时用（中止/挂起/发送），其余合并到一个 tick 内
  // 发一次，避免流式输出把事件队列灌满。
  Json snapshot() const;
  void publish_state(bool urgent = false);
  bool suspend_requested() const { return suspend_requested_.load(); }
  bool has_saved_context() const { return saved_valid_.load(); }
  // A turn is IN FLIGHT. This is the ONE predicate the host uses to decide
  // "queue this as guidance" vs "start a turn", and it must not be derived
  // from `state()` alone.
  //
  // Between `AgentHost::send` releasing the host lock and `run_turn_impl`
  // setting `state_ = kPlanning`, the loop still reads kIdle/kTurnDone. A
  // second send in that window saw "not running" and started a SECOND turn on
  // the same loop - two threads writing state_, live_ and the transcript. The
  // UI showed a spinner while neither turn made progress ("一轮后空转：发送了
  // 显示在跑但实际上不动"). `turn_active_` is set under the host lock before
  // the turn is dispatched, so the window does not exist.
  bool turn_active() const { return turn_active_.load(); }
  // Claim the loop for a turn. Returns false when one is already in flight.
  // Called by AgentHost under its lock; the turn clears it in its terminal
  // paths (see run_turn / continue_task / resume_task).
  bool begin_turn() {
    bool expected = false;
    bool ok = turn_active_.compare_exchange_strong(expected, true);
    if (ok) publish_state(true);  // URGENT: the send button must flip NOW
    return ok;
  }
  void end_turn() {
    turn_active_.store(false);
    publish_state(true);  // URGENT: nothing else tells the UI the turn ended
  }

  // 会话级属性更新（FsApi 读 sessionSettings 后传入）
  // 每个 setter 都发布快照：这些值以前只在下一轮 send 时才被前端看到。
  void set_permission(const std::string& perm) {
    if (opts_.permission == perm) return;
    opts_.permission = perm;
    publish_state(true);
  }
  void set_thinking_lang(const std::string& lang) { opts_.thinking_lang = lang; }
  void set_model(const std::string& m) {
    if (opts_.model == m) return;
    opts_.model = m;
    publish_state(true);
  }
  // The PROVIDER is part of the model's identity: two providers can serve the
  // same model id, and the request must go to the one the user picked. Empty =
  // resolve by model name (backward compatible).
  void set_provider(const std::string& p) {
    if (opts_.provider == p) return;
    opts_.provider = p;
    publish_state(true);
  }
  const std::string& provider() const { return opts_.provider; }
  void set_thinking(const std::string& t) {
    if (opts_.thinking == t) return;
    opts_.thinking = t;
    publish_state(true);
  }
  // The model this loop will send. Read by the host when it builds the context
  // and by subagents (which inherit the parent's model): `context().model` is
  // NOT it - a fresh loop has an empty ContextInput until set_context(), so
  // reading the model from there gave subagents an empty name.
  const std::string& model() const { return opts_.model; }
  // History thresholds are SETTINGS, and settings change while a session lives.
  // They used to be copied once when the loop was created, so moving the
  // compaction slider had no effect until the app was restarted - the option
  // was real but unreachable. The host re-reads them before every send.
  void set_history_options(const HistoryBuilder::Options& h) {
    // `tools` belongs to the context refresh (set_tools), not to the thresholds:
    // overwriting it here would empty the provider's tool list mid-session.
    Json tools = opts_.history.tools;
    opts_.history = h;
    opts_.history.tools = tools;
  }
  const HistoryBuilder::Options& history_options() const { return opts_.history; }
  void set_auto_mode(bool on) {
    if (opts_.context.auto_mode == on) return;
    opts_.context.auto_mode = on;
    publish_state(true);
  }
  void set_overfit_enabled(bool on);
  void set_cwd(const std::string& cwd) { opts_.cwd = cwd; }
  // Provider tool list (neutral). Kept on the loop so a resumed turn can reuse
  // it without the host re-deriving it.
  void set_tools(const Json& tools) { opts_.history.tools = tools; }
  const Json& tools() const { return opts_.history.tools; }
  // 整份上下文刷新（refreshConfig / 每轮 send 前由宿主调用）
  void set_context(const ContextInput& ctx) { opts_.context = ctx; }
  const ContextInput& context() const { return opts_.context; }
  // 运行期状态（规划/清单/子代理/水位）：每轮开跑前由宿主提供
  std::function<RuntimeState()> runtime_state;
  // 上下文窗口（水位显示用）。atomic: read by the UI thread while the turn runs.
  std::atomic<int64_t> context_limit{0};
  // 用户点"压缩"/UI 提示时置位：下一轮构建 history 时强制压缩一次。
  void request_compress() {
    compress_requested_.store(true);
    publish_state(true);
  }
  // User-invoked `/compact`: compress the durable history NOW, with an optional
  // extra instruction woven into the summarizer prompt. Returns an error when
  // there is no history to fold or the summarizer fails.
  FsResult compact_now(const std::string& hint);
  bool compress_requested() const { return compress_requested_.load(); }
  // Model-called emergency brake (auto_stop): finish this turn, then do not
  // start another auto round. Ordinary uncertainty belongs in plan/todo.
  void request_auto_stop() { auto_stop_requested_.store(true); }
  // 上一次请求的 prompt tokens（水位），由 Host 持久化到用量后回灌。
  void set_last_prompt_tokens(int64_t t) { last_in_tokens_ = t; }
  int64_t last_prompt_tokens() const { return last_in_tokens_; }
  // 工作偏好的变更备注：下一轮的 runtime block 带一次，然后清空。
  // 上下文仅追加——不重建 system prompt（会丢 prompt 缓存，也改写模型已推理的规则）。
  void set_work_pref_note(const std::string& n) {
    std::lock_guard<std::mutex> lk(work_pref_mu_);
    work_pref_note_ = n;
  }
  std::string take_work_pref_note() {
    std::lock_guard<std::mutex> lk(work_pref_mu_);
    std::string n = work_pref_note_;
    work_pref_note_.clear();
    return n;
  }
  // 下一轮备注：自动续跑时用户留给下一轮的输入。取一次就清。
  void set_next_round_note(const std::string& n) {
    std::lock_guard<std::mutex> lk(work_pref_mu_);
    next_round_note_ = n;
  }
  std::string take_next_round_note() {
    std::lock_guard<std::mutex> lk(work_pref_mu_);
    std::string n = next_round_note_;
    next_round_note_.clear();
    return n;
  }
  // Start time of the turn in flight (0 = no turn). Used to tag the plan
  // document with the turn that wrote it.
  int64_t current_turn_started_ms() const { return turn_started_ms_; }

  // send：用户输入（含引导队列合并），进入 planning
  FsResult send(const std::string& text);
  // append：追加输入（引导队列 >1 合并）
  FsResult append(const std::string& text);

  // 权限门（approve 档）：批准/拒绝当前等待的 tool
  FsResult approve(bool yes);
  // ask 回答：把用户的选择作为 ask 工具的结果回填，然后继续本轮
  FsResult answer_ask(int ask_id, const std::string& selection);

  // Is this turn an auto-continue round (not a user message)? The UI uses it to
  // draw the divider and the purple "background" dot instead of a user bubble.
  bool is_auto_round() const { return current_auto_round_.load() > 0; }
  int auto_round() const { return current_auto_round_.load(); }

  // 挂起/恢复/取消唤醒
  //
  // 挂起 is GRACEFUL: the model call in flight finishes, its tools run, and the
  // loop parks before starting another round. Nothing is cut, so the transcript
  // stays consistent and 恢复 simply continues.
  void suspend();
  // 中止 is the hard stop: abort the reply being streamed and park with what
  // arrived. Separate flag on purpose - one "stop" cannot mean both "let this
  // round finish" and "cut it now".
  void interrupt();
  void resume();
  // Continue a turn that the suspend parked. `resume()` alone only clears the
  // request flag for a turn that is STILL running; once the loop actually parked
  // (it returns between tool batches), nothing is running to notice the flag, so
  // the task stayed stopped forever ("挂起之后点恢复没反应"). This re-runs the
  // saved transcript without appending a user message.
  FsResult resume_task();
  // True while a turn is parked between tool batches because of a suspend.
  bool parked() const { return parked_.load(); }

  // 中断后续接（addon2）：给原任务发送特定引导，从保存点继续
  FsResult continue_task(const std::string& guidance,
                         bool suppress_queue_once = false);

  // Drain every pending guidance source (the host's queue and this loop's own)
  // into one string. Both `apply_steering` and the end-of-turn check use it, so
  // a guidance item can never be readable from only one of them.
  std::string drain_pending_guidance(std::vector<int>* drained_ids = nullptr);
  // 最后一轮的文本输出 / 消息数组（子代理摘要用）
  const std::string& last_text() const { return last_text_; }
  const Json& last_messages() const { return last_messages_; }
  // The in-flight request messages, for a FORK (complete_step / research_step /
  // step): it continues the main conversation in an isolated context. Copied
  // under a mutex because the turn thread keeps mutating its own vector.
  Json messages_snapshot() const {
    std::lock_guard<std::mutex> lk(msgs_mu_);
    return live_messages_;
  }

  // Live turn snapshot, for a UI that (re)opens a session while it is running.
  //
  // The transcript on disk only has the finished turns, so a tab closed during
  // a turn and reopened later showed nothing of the answer that was streaming -
  // the work was still happening, invisibly. This is the in-memory half of
  // "实时保存": the user turn is on disk immediately, and the in-flight answer
  // is served from here until the turn ends and is written.
  // -> {running, text, startedAt, autoRound, tools}
  Json live_state() const;
  // Throttled write of live_state() to disk (see the .cpp for why).
  void maybe_persist_live();

  // 模型调用抽象（测试可注入）
  std::function<FsResult(const ModelCallRequest&, ModelCallResult*,
                         const std::function<void(const std::string&)>&)>
      call_model;

  // 会话历史（Host 注入：返回 full.json）
  std::function<FsResult(Json*)> load_history;
  // Durable compaction state for this session. Loaded before each turn and
  // saved after a FULL compression, so reopening the app reuses the summary
  // instead of replaying a transcript that no longer fits the window.
  std::function<Json(const std::string& sid)> compaction_load;
  std::function<void(const std::string& sid, const Json& state)> compaction_save;
  // Host-owned guidance queue. The host can list/edit/delete these items; the
  // loop drains them before the next model call. Empty = use the internal queue
  // (unit tests / direct AgentLoop users).
  // The drained item IDS come back through the out-parameter so the UI can drop
  // exactly those rows (see apply_steering).
  std::function<std::string(std::vector<int>*)> drain_steering;
  // 落库一轮
  std::function<void(const Json&)> persist_turn;
  // Write the IN-FLIGHT turn to disk (a crash-safe snapshot), called every couple
  // of seconds while a turn runs. The turn is only appended to the session when it
  // finishes, so a crash mid-turn used to lose everything the model had produced -
  // the user saw exactly that after a webview crash. `sid` + the payload let the
  // host stash it next to the session (runtime.json) and replay it on reopen.
  // Empty = not wired (tests).
  std::function<void(const std::string& sid, const Json& live)> persist_live;
  // Ask the model for a short session title. Called by the host when the turn
  // count or the tool-call count makes the placeholder title worth replacing.
  // Empty = not wired (tests).
  std::function<void(const std::string& sid, const std::string& text)> summarize_title;
  // 工具执行抽象（Host 注入）
  std::function<FsResult(const ToolContext&, const std::string&, const Json&)> invoke_tool;

 private:
  Options opts_;
  // atomic: the turn runs on its own thread while the UI polls these to paint
  // the status dot / the suspend button. A plain enum/bool read there is a
  // data race, and it is the one place a torn value would actually show.
  std::atomic<LoopState> state_{LoopState::kIdle};
  std::atomic<bool> suspend_requested_{false};
  std::atomic<bool> auto_stop_requested_{false};
  // Hard stop (中止): aborts the streaming reply itself. Kept apart from
  // suspend_requested_ so 挂起 can mean "finish this round, then wait".
  std::atomic<bool> abort_requested_{false};
  // Last time the model produced ANY token for this turn. A relay that keeps an
  // SSE connection open with heartbeats but never answers used to hold a turn
  // for half an hour; the request's cancel callback treats this as a deadline.
  std::atomic<int64_t> model_activity_ms_{0};
  // Set when the loop parks because of a suspend (it returned at a tool-batch
  // boundary with the transcript saved). Distinguishes "parked by the user from
  // a still-running turn" - only the former needs resume_task to continue.
  std::atomic<bool> parked_{false};
  // See turn_active(): set before the turn is dispatched, cleared when it ends.
  std::atomic<bool> turn_active_{false};
  std::vector<std::string> steering_queue_;
  // "Send now" already put its text directly into the resumed messages; do not
  // also drain the remaining queue on that first call. The rest go at the NEXT
  // call, as the queue contract says.
  bool suppress_steering_once_ = false;

  // 等待中的工具（approve 门）
  std::string pending_tool_;
  Json pending_args_ = Json::object();
  std::string pending_call_id_;
  std::string current_call_id_;
  Json pending_tool_results_ = Json::array();
  // 自动轮空续跑（见 run_loop）：本轮要再来一轮时把下一轮消息放这里，避免
  // run_loop 递归。
  bool auto_pending_ = false;
  Json auto_pending_messages_ = Json::array();
  std::string auto_pending_model_;
  Json auto_pending_tools_ = Json::array();

  // Guidance appended by the user WHILE this turn runs. It is injected as a user
  // message before the next model call and persisted with the assistant turn, so
  // it is not lost when the transcript is replayed.
  std::vector<std::string> applied_steering_;
  // Parallel to applied_steering_: how many tool calls had already run when the
  // guidance was injected. The UI places it in the work stream, not at the top.
  std::vector<size_t> applied_steering_after_;
  bool apply_steering(Json* messages);

  // Approval gate state. A model reply can carry several tool calls; when one
  // of them needs the user's yes, the rest must not be lost. `gate_messages_`
  // is the conversation up to and including the assistant message that asked,
  // `gate_calls_` the calls still to run, `gate_index_` the one being asked
  // about. Approving executes it, appends the tool message and resumes.
  Json gate_messages_ = Json::array();
  Json gate_calls_ = Json::array();
  size_t gate_index_ = 0;
  Json gate_tool_msgs_ = Json::array();  // results already produced in this group

  // 本轮执行过的调用（落库用）
  Json executed_calls_ = Json::array();
  // Between-tools narration of this turn, in order. It is the model's own running
  // commentary ("let me check X first"), not the answer - stored with the turn so
  // the work log can show it after a reload instead of losing it.
  Json interim_texts_ = Json::array();
  // For each entry of interim_texts_: how many tool calls had already run when
  // it arrived. That is where the note belongs in the work stream (a round can
  // issue several tools, so the note index and the tool index are not the same
  // thing). Persisted as `interimAfter`.
  std::vector<int> interim_after_;

  // 防过拟合
  OverfitDetector overfit_;
  std::vector<std::string> recent_outputs_;

  // 中断-继续保存点
  Json saved_messages_ = Json::array();
  std::atomic<bool> saved_valid_{false};
  std::string saved_user_text_;

  std::string last_user_text_;
  // Streaming text of the turn in flight, appended as deltas arrive. Read by
  // live_state() so a reopened tab can show an answer that is still being
  // written. Guarded by live_mu_ (the UI thread reads it).
  mutable std::mutex live_mu_;
  std::string live_text_;
  std::string live_thinking_;
  Json live_thoughts_ = Json::array();
  // Narration from COMPLETED rounds, kept apart from the current round's text.
  // Without this, reopening a running tab concatenated every round's narration
  // into the answer ("切页面思考跑到任务输出").
  Json live_interim_ = Json::array();
  std::vector<int64_t> live_interim_after_;
  Json live_tools_ = Json::array();
  int64_t live_started_ms_ = 0;
  bool live_running_ = false;
  // Throttle for maybe_persist_live (ms of the last write).
  int64_t last_live_persist_ms_ = 0;
  int64_t turn_started_ms_ = 0;
  // The user turn was written to disk when the turn STARTED, so the end-of-turn
  // persist must not write it a second time.
  bool user_turn_persisted_ = false;
  int64_t last_in_tokens_ = 0;
  int64_t last_out_tokens_ = 0;
  // 工作偏好变更备注 + 下一轮备注（都是一次性）。
  // 由 UI 线程写、turn 线程取，所以需要自己的锁。
  std::mutex work_pref_mu_;
  std::string work_pref_note_;
  std::string next_round_note_;
  int auto_continues_ = 0;
  // Consecutive auto rounds that executed NO tool. An open todo used to override
  // the empty-round guard forever; a real session accumulated dozens of
  // SYSTEM-continue rounds with empty answers (and the UI re-rendered every one)
  // until the machine ran out of memory. Cap the STREAK, not the work.
  int empty_auto_streak_ = 0;
  std::string last_text_;
  Json last_messages_ = Json::array();
  // In-flight request messages for forks (see messages_snapshot).
  mutable std::mutex msgs_mu_;
  Json live_messages_ = Json::array();
  // runtime_once: the static runtime block was already emitted once.
  bool runtime_emitted_ = false;
  std::atomic<bool> compress_requested_{false};
  // 当前轮是不是自动续跑轮（>0 = 第 N 轮自动续跑）。UI 据此画分隔线与后台小圆点，
  // 也据此决定是否把这一轮渲染成"用户消息"。
  std::atomic<int> current_auto_round_{0};
  // Why the current auto round was started. Persisted with its synthetic user
  // turn so the transcript can say the reason after a reload (it used to be a
  // toast that vanished).
  std::string current_auto_reason_;
  // ask 工具挂起时的现场。一个回复里可能有多条 ask（"1/2" 那种），所以是一组。
  Json pending_asks_ = Json::array();  // [{askId, callId, question, options, ...}]
  Json ask_answers_ = Json::object();  // askId -> selection（回答齐了才续跑）
  int ask_seq_ = 0;

  FsResult run_turn(const std::string& user_text);
  FsResult run_turn_impl(const std::string& user_text);
  // Write ONLY the user turn. Called when the turn fails before any answer
  // exists: the user's message must still be in the session file, otherwise
  // reopening the session shows the answer without the question.
  void persist_user_turn_only(int64_t now_ms);
  // Persist a turn that died mid-flight (provider error, tool exception, a
  // thrown nlohmann dump). Everything the turn produced is written - partial
  // answer, executed tool calls, narration - plus an `error` field, so reopening
  // the session shows what happened instead of nothing at all.
  bool persist_failed_turn(const std::string& error, const std::string& partial_text);
  FsResult run_loop(Json messages, const std::string& model, const Json& tools);
  // The body of run_loop. The public entry wraps it, so ANY exception still
  // persists the turn and reports `loop.interrupted` instead of unwinding to the
  // caller with the turn lost.
  FsResult run_loop_impl(Json messages, const std::string& model, const Json& tools);
  // Close a turn that died: persist what it produced, report it, return an error.
  FsResult fail_turn(const std::string& error);
  // Execute one assistant reply's tool calls; returns when the group is done,
  // parked on an approval, or interrupted.
  FsResult run_tool_group(const Json& calls, Json* messages);
  FsResult execute_tool(const std::string& name, const Json& args);
  FsResult call_model_once(const Json& messages, const Json& tools,
                           ModelCallResult* out);
  void emit(const std::string& event, const Json& payload);
  void flush_state_if_due(bool force = false);
  static bool is_state_event(const std::string& e);
  bool is_high_risk(const std::string& tool) const;
  bool needs_approval(const std::string& tool, const Json& args) const;
  // 自动模式：规划/清单未闭合则再跑一轮（有上限）
  bool should_auto_continue(std::string* why);
  // Tool list actually in force: context.tools wins, history.tools is the
  const Json& active_tools() const;
  // 上下文水位 + 本轮状态块
  std::string runtime_block();
  // Model-backed summary of the whole session. Empty on failure (caller falls
  std::string summarize_session(const std::string& material,
                                const std::string& hint = std::string());
  // Compact the IN-MEMORY messages after a call crosses the watermark. Used
  // between tool rounds and before an auto round; the next user turn force-
  // compresses the on-disk history (compact_pending_).
  bool compact_in_memory(Json* messages);
  // Rebuild the durable history from disk when the last call crossed the water
  // level. Optionally returns the rebuilt request messages (used by an auto
  // round). Saves compaction.json and emits context.compressed.
  bool compress_durable_history(Json* rebuilt, bool force = false,
                                const std::string& hint = std::string());
  bool compact_pending_ = false;

  // ---- 统一状态快照 -------------------------------------------------------
  // 合并发布：流式输出期间 publish_state 会被高频调用，但快照只在下一个
  // tick 发一次。urgent=true 跳过合并（用户刚操作，必须立刻回显）。
  // 所有 state_ 写入的唯一入口：改完立刻发布快照（80ms 合并）。原来 25 处
  // 直接赋值里有 11 处不发任何事件，前端只能靠轮询。
  void set_state(LoopState s) {
    state_.store(s);
    publish_state(false);
  }
  mutable std::atomic<bool> state_dirty_{false};
  std::atomic<int64_t> last_state_pub_ms_{0};
};

}  // namespace fs
