// agent_host.hpp - AgentHost：Loop/工具/子代理/唤醒/引导队列的宿主（FsApi 持有）
// 职责：按 sid 管理 AgentLoop；工具回调接线（terminal/net/vision）；事件扇出；落库。
#pragma once

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "agent_loop.hpp"
#include "fs_clock.hpp"
#include "fs_error.hpp"
#include "fs_json.hpp"
#include "overfit.hpp"
#include "skill_registry.hpp"
#include "steering_queue.hpp"
#include "subagent.hpp"
#include "mcp_tools.hpp"
#include "todo_store.hpp"
#include "tool_registry.hpp"
#include "wake_scheduler.hpp"

namespace fs {

// 宿主依赖（FsApi 注入：存储/网络/provider）
struct AgentHostDeps {
  // 会话 full.json 读写（SessionManager 接口子集）
  std::function<FsResult(const std::string&, Json*)> load_full;
  // META ONLY: full.json without the turns.
  //
  // `load_full` parses the whole session - every turn, and with the sharded
  // layout that means reading and parsing every turns/*.json shard. `loop_for`
  // and `build_context` need exactly two things from it (cwd/pid and the model /
  // thinking / provider settings), and they did that on EVERY send - so the first
  // token waited for a full history parse of a long session. That is the
  // "一次调用只要 2s 就开始返回，却要半分钟到 3 分钟才显示" report: the model
  // answered, the app was still reading its own transcript.
  std::function<FsResult(const std::string&, Json*)> load_head;
  std::function<FsResult(const std::string&, const Json&)> append_turn;
  std::function<FsResult(const std::string&, const Json&)> write_patch;
  // 模型调用（ProviderClient 包装）。第三个参数是流式回调：每段文本到达时调一次。
  std::function<FsResult(const ModelCallRequest&, ModelCallResult*,
                         const std::function<void(const std::string&)>&)>
      call_model;
  // 事件扇出（UI 订阅）
  EventFn event;
  // 终端回调（FsApi 的 TerminalManager；工具层只调回调）
  std::function<FsResult(const Json&, Json*,
                         const std::function<bool()>&)> terminal_spawn;
  std::function<FsResult(const Json&, Json*)> terminal_poll;
  std::function<FsResult(const Json&, Json*)> terminal_kill;
  // 网络回调（fetch/search；FsApi 的 NetClient）
  std::function<FsResult(const Json&, Json*)> net_fetch;
  // Web 搜索：{query, count} -> {hits, provider}（未配置时返回可读错误）
  std::function<FsResult(const Json&, Json*)> web_search;
  // LSP 客户端（FsApi 的 LspClient；空 = 未接线，工具返回可读错误）
  std::function<FsResult(const Json&, Json*)> lsp_call;
  // 黑白名单判定（FsApi 的 DenyList；空 = 全部放行）
  std::function<bool(const std::string& abs_path, std::string* reason)> deny_check;
  // 设置读取（pid 空 = 只用全局；非空 = 项目覆盖全局）。上下文层用它填环境/
  // 记忆/上限。agent 层不碰 SettingsStore，所以由宿主注入。
  std::function<Json(const std::string& pid, const std::string& key, const Json& def)>
      setting;
  // 项目指令文件（AGENTS.md / .flashsight/instructions.md）。宿主读盘，
  // 因为 agent 层不做文件 IO。
  std::function<std::string(const std::string& cwd)> project_instructions;
  std::function<std::string(const std::string& cwd)> instructions_source;
  // git 摘要（branch/dirty/...）；空 = 不显示
  std::function<Json(const std::string& cwd)> git_summary;
  // 上下文窗口（token）：按会话选中的 (provider, model) 查询；0 = 未知。
  // 只按模型名查会拿到另一个供应商同名的较小窗口，水位/短视图判断随之错误。
  std::function<int64_t(const std::string& provider,
                        const std::string& model)> context_limit;
  // 上一次请求的 prompt tokens（从用量日志读；重启后水位仍可用）
  std::function<int64_t(const std::string& sid)> last_prompt_tokens;
  // 规划树（PlanStore）；空 = 无规划
  std::function<Json(const std::string& sid)> plan_get;
  // Session title upkeep (placeholder, then a model summary). Called after each
  // persisted turn; empty = no automatic titles (tests).
  std::function<void(const std::string& sid)> title_upkeep;
  // Write the in-flight turn snapshot next to the session (crash safety).
  // Empty = not wired (tests).
  std::function<void(const std::string& sid, const Json& live)> write_live;
  // Persist a finished subagent's record next to the session. The record used to
  // live only in memory, so a restart made every "打开记录" button in an older
  // transcript dead. Empty = not wired (tests).
  std::function<void(const std::string& sid, const std::string& id, const Json& rec)>
      write_subagent;
  std::function<FsResult(const std::string& sid, const Json& plan)> plan_update;
  // The task list (todo) is part of the session, not scratch memory: load it on
  // first use and save it after every change, so reopening a session (or the app)
  // starts from the checklist the task already had. Subagent owners have no
  // session file; the FsApi side ignores them.
  std::function<Json(const std::string& owner)> todo_load;
  std::function<void(const std::string& owner, const Json& items)> todo_save;
  // Durable compaction: {summary, compactedTurns, lastTurnId}. Losing it across
  // a restart makes a reopened session replay the full transcript, blow the
  // window and regenerate a lossy short view (and an unstable prompt prefix).
  std::function<Json(const std::string& sid)> compaction_load;
  std::function<void(const std::string& sid, const Json& state)> compaction_save;
  // 工作流（WorkflowStore）。工具层只转发 {op, sid, ...}
  std::function<FsResult(const Json&, Json*)> workflow_op;
  const Clock* clock = nullptr;
};

class AgentHost {
 public:
  explicit AgentHost(AgentHostDeps deps);
  ~AgentHost();
  AgentHost(const AgentHost&) = delete;
  AgentHost& operator=(const AgentHost&) = delete;

  // 注册全部内置工具（file/term/net/vision/mcp/ask；ask 在自动模式下移除）
  void register_builtin_tools(McpRegistry* mcp);

  // ----- send/append（FsApi session.send/append）-----
  // model 是会话当前选中的模型：会话页换模型后立刻发送时必须带上，否则 loop
  // 会一直用创建时的模型（空串则回退到第一个 provider 的默认模型）。
  FsResult send(const std::string& sid, const std::string& text,
                const Json& attachments, bool auto_mode,
                const std::string& permission = "permissive",
                const std::string& model = "",
                const std::string& thinking = "",
                const std::string& provider = "");
  FsResult append(const std::string& sid, const std::string& text);

  // 打断后续接（addon2 任务健壮性）：给原任务发送特定引导并续跑
  FsResult continue_task(const std::string& sid, const std::string& guidance,
                         bool suppress_queue_once = false);
  // Route the parked/next turn with the session's CURRENT model (a model switch
  // while parked must not be ignored by 继续). `provider` may be empty (resolve
  // by name); two providers can serve the same model id.
  void set_session_model(const std::string& sid, const std::string& model,
                         const std::string& provider = "");
  // Turning auto mode off must affect the RUNNING loop immediately; writing only
  // sessionSettings left a turn that was already in flight auto-continuing.
  void set_session_auto_mode(const std::string& sid, bool on);
  // 工作偏好改动：记一条待追加的“改变成为 xxx”备注，下一轮带一次。
  FsResult note_work_pref(const std::string& sid, const std::string& axis,
                         const std::string& value);
  // 下一轮备注：自动续跑时给下一轮的输入，取一次就清。
  FsResult set_next_round_note(const std::string& sid, const std::string& note);
  // 子代理引导（addon2：子代理无轮概念，只需当前引导）
  // `from`: "" = user, "main" = the main agent, "system", or "sub:<id>" = a
  // sibling subagent. The text is prefixed with the matching speaker label so
  // the receiver can tell a steer from its own reasoning.
  FsResult subagent_steer(const std::string& id, const std::string& text,
                          const std::string& from = std::string());
  // 批准/拒绝（approve 档权限门）
  FsResult approve(const std::string& sid, bool yes);

  // ----- 挂起/恢复/取消唤醒 -----
  // 挂起: finish the current round, then park. 中止: cut the reply in flight.
  FsResult suspend(const std::string& sid);
  FsResult interrupt(const std::string& sid);
  // Stop EVERY agent (main turns, wake continuations, subagents) for process
  // shutdown. Without this, closing the window left the backend joining worker
  // threads for the duration of a running turn.
  void abort_all();
  FsResult resume(const std::string& sid);
  FsResult cancel_wake(const std::string& sid);

  // ----- 工具直接调用（FsApi tool.*）-----
  FsResult tool_invoke(const std::string& sid, const std::string& name,
                       const Json& args, bool auto_mode,
                       const std::string& permission = "permissive");

  // ----- ask 回答（FsApi tool.ask.answer）-----
  FsResult ask_answer(const std::string& sid, int ask_id, const std::string& selection);

  // ----- 子代理（FsApi subagent.*）-----
  // `role` 决定用哪个角色模型（设置 model.role.*）：
  //   "main"          subagent_spawn 原始入口
  //   "researchStep"  research_step
  //   "completeStep"  complete_step / step
  //   "emitSteps"     emit_steps 发射的步骤
  // 对应的设置值为空串时回退会话模型；`model` 非空（内部入口/测试）则直接使用。
  FsResult subagent_spawn(const std::string& sid, const std::string& kind,
                          const std::string& task, const std::string& model,
                          int depth, int64_t timeout_ms, std::string* out_id,
                          const Json& extra = Json::object(),
                          const std::string& role = "main");
  FsResult subagent_cancel(const std::string& id);
  FsResult subagent_list(const std::string& sid);
  // One subagent's full record (transcript included). A list deliberately omits
  // the transcript, so the detail view asks for it per agent.
  FsResult subagent_detail(const std::string& id);
  // Continue a FINISHED subagent with more work, in the same context. A subagent
  // that reported back is not necessarily done with its area: the parent may
  // want "now also do X there". The run is re-opened under the same id and seeded
  // with its previous transcript, so the panel row continues rather than
  // spawning a second unrelated agent. Returns the run's summary.
  FsResult subagent_follow_up(const std::string& id, const std::string& text);
  // RESTART the subagents of this session that died on a TRANSPORT failure.
  //
  // A quota error (or a dropped connection that exhausted the retry budget) ends
  // every running subagent at once. When the user continues the task, those
  // agents are gone from the panel and nothing re-runs them - so the steps they
  // were doing are silently lost ("额度不足断掉，所有 subagent 都没了，继续应该
  // 尝试重启它们"). Called from continue_task, before the turn starts.
  //
  // Only `failed` records are restarted, and only when the failure looks
  // transport-shaped (a network/timeout error code in the summary). A step that
  // failed on its own merits (compile error, permission denied) would fail
  // again identically.
  int restart_failed_subagents(const std::string& sid);
  // ----- 唤醒事件（终端退出/定时器/子代理完成）-----
  FsResult on_terminal_exit(const std::string& sid, const std::string& tid, int exit_code);
  FsResult on_timer_tick();
  FsResult on_subagent_done(const std::string& id, const std::string& summary);

  // ----- 引导队列（addon1.md）-----
  FsResult steering_push(const std::string& sid, const std::string& kind,
                         const std::string& text);
  FsResult steering_edit(const std::string& sid, int id, const std::string& text);
  FsResult steering_erase(const std::string& sid, int id);
  // Remove one item and return its text; the UI then interrupts the turn and
  // sends exactly THIS text, leaving the other queued items alone.
  FsResult steering_take(const std::string& sid, int id);
  FsResult steering_reorder(const std::string& sid, const std::vector<int>& order);
  FsResult steering_list(const std::string& sid);

  // ----- 进程（todo，addon2 长任务-进程）-----
  // owner 缺省为 sid；子代理传自己的 id 得到独立进程树
  FsResult todo_op(const std::string& owner, const Json& args);
  int todo_pending(const std::string& owner) const;
  TodoStore& todos() { return todos_; }
  // Load this owner's persisted checklist once (no-op after that).
  //
  // The disk read happens WITHOUT the host lock: that mutex is shared with FsApi
  // and every other session's interrupt / loopState / steering would queue behind
  // a file read + JSON parse.
  void preload_todos(const std::string& owner);
  void save_todos(const std::string& owner);

  // ----- skill（addon2：中英双语，按需加载）-----
  SkillRegistry& skills() { return skills_; }

  // 思考语言设置（addon2；"auto|zh|en"）
  void set_thinking_lang(const std::string& lang) { thinking_lang_ = lang; }
  const std::string& thinking_lang() const { return thinking_lang_; }

  // 工具注册表（测试/上层用）
  ToolRegistry& tools() { return tools_; }
  SubagentManager& subagents() { return subagents_; }
  WakeScheduler& wakes() { return wakes_; }

  // ----- 上下文压缩 -----
  // 手动压缩：下一轮构建 history 时强制压缩一次（用户点"压缩"或水位提示）。
  FsResult request_compress(const std::string& sid);
  // /compact: compress NOW (not next turn), with optional user guidance woven
  // into the summarizer prompt.
  FsResult compact_now(const std::string& sid, const std::string& hint);
  // 当前水位（给 UI：不依赖 UI 自己算）：{promptTokens, contextLimit, pct,
  // compressAtPct, lastPromptTokens}
  FsResult context_status(const std::string& sid);
  // The in-flight turn of a session (text streamed so far, tools run so far).
  // A tab reopened mid-turn renders from this until the turn lands on disk.
  // -> {running, text, startedAt, autoRound, tools}
  FsResult live_turn(const std::string& sid);

  // ----- 测试钩子 -----
  // 子代理构建工具集后回调一次（只读代理裁剪是否正确，靠它验证）。
  // 生产代码不设，开销为零。
  void set_subagent_tool_probe(std::function<void(const Json&)> fn) {
    subagent_tool_probe_ = std::move(fn);
  }
  // Test hook: the tool context the host builds for a session, which is the only
  // object carrying `subagent_op`. Production paths get one from make_ctx.
  ToolContext test_tool_ctx(const std::string& sid, bool auto_mode) {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    return make_ctx(sid, auto_mode);
  }
  void wait_subagents();
  // Join and drop finished subagent threads. A completed-but-unjoined
  // std::thread keeps its stack reserved for the life of the process, so
  // without this every subagent ever spawned leaked its stack. Called before
  // each spawn and from the periodic tick.
  void reap_subagent_threads();
  // Test hook: prune finished records for one session down to `keep`.
  int subagent_prune_for_test(const std::string& sid, size_t keep) {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    return subagents_.prune_finished(sid, keep);
  }

  // 该会话是否正在跑（有 loop 且处于运行态）。UI 用它显示会话状态：
  // "正在运行"是当前事实，不是落盘的历史，所以从内存问而不是读文件。
  bool is_running(const std::string& sid) const;
  // Live loop state for a session ("idle"|"planning"|"toolCalling"|"waiting"|
  // "turnDone"). The UI turns this into a status dot: waiting means the model is
  // blocked on the user (a permission prompt), which is different from running.
  std::string loop_state(const std::string& sid) const;
  // The model's checklist for a session, as stored in memory. The floating todo
  // panel needs it when a session is REOPENED - the live `todo.updated` event
  // only covers items added while the user is watching.
  Json todos_for(const std::string& sid);
  // The auto-continue round this session is currently on (0 = not in one).
  // The UI uses it for the purple "background" dot and the round divider.
  int auto_round(const std::string& sid) const;
  // ONE lock, ONE answer for the three live facts `session.list` needs per
  // session. It used to call is_running / loop_state / auto_round separately,
  // taking the host lock three times per session per refresh - and the refresh
  // runs every 800 ms while anything is running.
  struct LiveStatus {
    bool running = false;
    std::string loop_state = "idle";
    int auto_round = 0;
  };
  LiveStatus live_status(const std::string& sid) const;
  // Any session with a turn in flight? Used by the UI's status refresh and by
  // FsApi's turn-thread bookkeeping.
  bool any_running() const;

 private:
  AgentHostDeps deps_;
  // The host's ONE state lock, declared before the state it guards.
  //
  // This used to be a pointer (`mu_`) with a `set_shared_mutex` injection point,
  // documented as "the ONE lock shared with FsApi". Nothing ever called the
  // setter - not FsApi, not a test - so it was dead indirection that made every
  // reader of this file believe a second layer of locking existed. It did not:
  // `mu_` was always nullptr and `lock()` always returned `own_mu_`.
  //
  // One lock for ALL sessions looks heavy, but its critical sections are
  // deliberately short: every slow operation inside them (session file reads,
  // git child processes, todo persistence, event fan-out, subagent runs,
  // transcript serialisation) was moved out and is visible as such at each call
  // site. What it protects is in-memory maps (`loops_`, `subagents_`, `todos_`,
  // `session_ctx_`, `steering_`), and a pointer-swap there is microseconds.
  //
  // Per-session locks would be the next step if a critical section ever grows a
  // slow call again - not before, because `subagent_spawn` and the nested-spawn
  // paths legitimately touch two sessions' state at once, and a wrong lock
  // order there is a deadlock rather than a slowdown.
  std::recursive_mutex own_mu_;
  ToolRegistry tools_;
  SubagentManager subagents_;
  WakeScheduler wakes_;
  TodoStore todos_;
  // Owners whose persisted checklist has been loaded (or found empty) already.
  // TodoStore has no "loaded" bit of its own.
  std::set<std::string> todos_hydrated_;
  SkillRegistry skills_;
  std::string thinking_lang_ = "auto";
  std::map<std::string, std::unique_ptr<AgentLoop>> loops_;
  std::map<std::string, SteeringQueue> steering_;
  std::map<std::string, OverfitDetector> overfit_;
  // 待落库的要点（session.keypoint 事件收集；persist_turn 时写入 turn.keyPoints）
  std::map<std::string, std::vector<Json>> pending_keypoints_;
  // emit() 会被子代理工作线程调用，而 pending_keypoints_ 也由主线程读写，
  // 所以单独一把锁（不要复用 subagent_mu_，避免锁序纠缠）。
  std::mutex keypoint_mu_;
  // Set by abort_all() when the UI window closes. The loops' cancel predicates
  // and every subagent's external_cancel read it; a subagent is not in loops_,
  // so interrupt() alone could never stop one.
  std::atomic<bool> shutting_down_{false};
  // ---- wait/notify for subagent completion -----------------------------------
  //
  // `subagent_spawn` (slot wait), `do_spawn` (single wait) and `waitAll` used to
  // POLL: sleep 20-50 ms, re-take the host lock, re-scan the records. With N
  // parallel steps that is N threads waking 20-50 times a second, each one
  // grabbing the same host lock that every other session's request needs - a
  // fixed CPU burn that grows with parallelism, plus up to 50 ms of latency on
  // every completion. Nothing about that is a "wait".
  //
  // Now a waiter releases the host lock and sleeps on `subagent_cv_`. Every
  // place that can change a record's status (complete / cancel / fail / switch
  // to follow-up / shutdown) bumps `subagent_gen_` and notifies, so a waiter
  // wakes exactly when the set it is waiting on may have changed.
  //
  // The generation counter, not the predicate, is what the waiter compares: a
  // condition variable is allowed to wake spuriously, and re-checking "is it
  // done" needs the host lock (which would serialise the very waiters this
  // exists to decouple). The counter is atomic, so the check is lock-free.
  std::mutex subagent_wait_mu_;
  std::condition_variable subagent_cv_;
  std::atomic<uint64_t> subagent_gen_{0};
  // Wake every waiter. Callers may hold the host lock (it is never taken here),
  // so this can sit inside an existing critical section.
  void notify_subagent_waiters() {
    subagent_gen_.fetch_add(1);
    { std::lock_guard<std::mutex> lk(subagent_wait_mu_); }
    subagent_cv_.notify_all();
  }
  // Block until a record changed or `timeout_ms` elapsed (0 = no timeout).
  // MUST be called with NO host lock held; it only takes the (tiny)
  // wait mutex. Returns false on timeout.
  bool wait_for_subagent_change(uint64_t seen_gen, int64_t timeout_ms) {
    std::unique_lock<std::mutex> lk(subagent_wait_mu_);
    auto changed = [this, seen_gen]() { return subagent_gen_.load() != seen_gen; };
    if (timeout_ms <= 0) {
      subagent_cv_.wait(lk, changed);
      return true;
    }
    return subagent_cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), changed);
  }
  // 子代理执行线程（spawn 非阻塞：模型拿到 id 后可以继续做别的）。
  // 每项带子代理 id：线程跑完但没 join 时仍占着栈，reap_subagent_threads()
  // 依据记录状态把它们 join 掉并移出（否则每条子代理都泄漏一份线程栈）。
  struct SubagentThread {
    std::string id;
    std::thread thread;
  };
  std::vector<SubagentThread> subagent_threads_;
  std::mutex subagent_mu_;
  // Background drivers for emit_steps: the tool launches the first wave and
  // returns, and one of these threads launches the remaining waves as their
  // dependencies finish. Joined in the destructor like every other worker.
  std::vector<std::thread> step_drivers_;
  std::mutex step_driver_mu_;

  // Wake continuations. A fired wake starts a turn; that must NOT run on the
  // terminal poller (it would block every later wake) and must be joinable
  // (a detached thread that outlives AgentHost is a use-after-free). Same
  // done-flag + reaper pattern as subagent threads.
  struct WakeThread {
    std::thread thread;
    std::shared_ptr<std::atomic<bool> > done;
  };
  std::vector<WakeThread> wake_threads_;
  std::mutex wake_mu_;
  // One continuation per session at a time. A second wake while it runs is
  // delivered as round-end steering instead of starting a parallel turn.
  std::set<std::string> wake_inflight_;
  void start_wake_continuation(const PendingWake& w);
  void reap_wake_threads();
  void wait_wake_threads();

  // 子代理执行器（宿主内部实现；seed 是父会话的环境快照）
  FsResult run_subagent(const Json& req, const ContextInput& seed, Json* out);
  // The environment a spawn inherits, keyed by whoever is spawning.
  //
  // This used to hold SESSION ids only, and `subagent_op` is bound to the id of
  // the loop that owns it - so a subagent spawning a subagent looked itself up
  // and found nothing. The empty seed made ctx.model and ctx.provider empty, and
  // an empty model is what made provider routing fall back to "the first enabled
  // connection" with the hard-coded gpt-4o-mini: a DeepSeek session's nested
  // research agent was posted to an unrelated provider under a model nobody
  // configured. A spawn therefore inherits from its NEAREST ancestor that has an
  // entry, walking the subagent records when the direct key is missing.
  ContextInput seed_for(const std::string& owner);
  // Role model from settings (model.role.main / researchStep / completeStep / emitSteps).
  // Empty = the caller falls back to the session model (env.model).
  std::string role_model_for(const ContextInput& env, const std::string& role);
  std::map<std::string, ContextInput> session_ctx_;
  // Its OWN mutex: session_ctx_ is read on spawn paths (seed_for) and written by
  // send, which deliberately runs OUTSIDE the host lock. It is never taken while
  // the host lock is held for a long call, so the two never nest deeply.
  mutable std::mutex session_ctx_mu_;
  // 子代理 → 它实现的清单项（step 标题 / todo id）。用于侧栏进度显示与
  // 完成时自动勾选；不进提示词，也不进会话历史。
  std::map<std::string, Json> subagent_steps_;
  // 子代理工具集探针（测试用；生产为空）
  std::function<void(const Json&)> subagent_tool_probe_;

  // 或建 Loop
  AgentLoop& loop_for(const std::string& sid, bool auto_mode,
                      const std::string& permission = "permissive");
  // Returns the loop, creating it when missing. THE CREATION RUNS WITHOUT THE
  // HOST LOCK (it reads the session head from disk), so callers that already
  // hold the lock must use loop_for instead.
  AgentLoop* ensure_loop(const std::string& sid, bool auto_mode,
                         const std::string& permission);
  // The lock every public entry point takes. const so the read-only queries
  // (is_running, loop_state, todo_pending) can take it too.
  std::recursive_mutex& lock() const {
    return const_cast<std::recursive_mutex&>(own_mu_);
  }
  // 工具调用上下文
  ToolContext make_ctx(const std::string& sid, bool auto_mode);
  // 事件转发
  void emit(const std::string& event, const Json& payload);
  // 落库 turn（含 toolCalls/usage/ask/sysop）
  FsResult persist_turn(const std::string& sid, const Json& turn);  // 用当前设置/会话/项目状态重建某会话的 ContextInput。
  // 每轮 send 前调用：模型、权限、工具集、项目指令都可能已变。
  ContextInput build_context(const std::string& sid, bool auto_mode,
                             const std::string& permission,
                             const std::string& model,
                             const std::string& thinking);
  // 会话当前模型/思考档（loop 创建时读 sessionSettings，之后随 send 更新）
  void apply_session_state(AgentLoop* loop, const Json& full,
                           const std::string& sid, bool auto_mode);
  // 每轮的状态块（规划/清单/子代理/唤醒）
  RuntimeState collect_runtime(const std::string& sid);
  // 项目上下文缓存（cwd -> instructions），避免每轮读盘
  struct ProjectCtx {
    std::string instructions;
    std::string source;
  };
  std::map<std::string, ProjectCtx> project_ctx_;
  // Git summary cache (cwd -> summary + timestamp). See build_context: the
  // summary costs three child processes, so it must not run per send.
  struct GitCtx {
    Json summary = Json::object();
    int64_t at_ms = 0;
  };
  std::map<std::string, GitCtx> git_ctx_;
  // BOTH CACHES HAVE THEIR OWN LOCK, because build_context runs OUTSIDE the
  // host lock on purpose (it reads files and spawns git child processes; doing
  // that under the shared lock made every other request wait for a send). Two
  // sessions sending at once therefore inserted into these maps concurrently -
  // a data race on std::map, which corrupts the tree or spins inside a
  // rebalanced node. Same class as collect_runtime's unlocked read, and it only
  // shows up with two sessions running.
  //
  // One mutex, not two: both are touched together in build_context, and neither
  // is ever held while calling out.
  mutable std::mutex ctx_cache_mu_;
  // The plan document as last read for the state snapshot. `state.changed`
  // fires up to every 80 ms during a turn, and PlanStore::get scans the plans
  // directory and reads the markdown - so the snapshot reuses this copy for 2 s
  // instead of putting a directory scan in every streaming tick.
  mutable std::mutex plan_cache_mu_;
  Json plan_cache_ = Json::object();
  std::string plan_cache_sid_;
  int64_t plan_cache_ms_ = 0;
};

}  // namespace fs