// agent_host.cpp - AgentHost implementation (part 1: setup + send/suspend)
#include "agent_host.hpp"

#include <chrono>
#include <set>

#include "ask_tool.hpp"
#include "check_dir_tools.hpp"
#include "file_tools.hpp"
#include "lsp_tools.hpp"
#include "mcp_tools.hpp"
#include "net_tools.hpp"
#include "orchestration_tools.hpp"
#include "regex_tools.hpp"
#include "skill_registry.hpp"
#include "summarize_tool.hpp"
#include "term_tools.hpp"
#include "todo_tools.hpp"
#include "todo_graph.hpp"
#include "vision_tools.hpp"
#include "common/fs_i18n.hpp"
#include "core/settings_store.hpp"

namespace fs {

namespace {
// Set while a subagent's own loop is executing on this thread. reap_subagent_threads
// must not run here: a nested spawn would try to join an ancestor (or itself).
thread_local bool g_in_subagent_thread = false;

// Tools that DELEGATE work. A fork (the main agent's clone in an isolated
// context) must not have them: it is the one doing the work. Keeping them was
// what produced complete_step spawning complete_step recursively.
bool is_delegation_tool_name(const std::string& n) {
  return n == "subagent_spawn" || n == "complete_step" || n == "research_step" ||
         n == "emit_steps" || n == "subagent_waitall" || n == "subagent_list" ||
         n == "subagent_follow_up" || n == "subagent_cancel" ||
         n == "subagent_steer";
}

// Which role model a spawn uses. The tool schema no longer carries a `model`
// argument; a subagent's model comes from settings (model.role.*), empty = the
// session model. Role names are the setting suffixes:
//   main          subagent_spawn (raw escape hatch)
//   researchStep  research_step (read-only research)
//   completeStep  complete_step / step
//   emitSteps     emit_steps steps
std::string role_model_key(const std::string& role) {
  if (role == "researchStep") return kKeyModelRoleResearchStep;
  if (role == "completeStep") return kKeyModelRoleCompleteStep;
  if (role == "emitSteps") return kKeyModelRoleEmitSteps;
  return kKeyModelRoleMain;
}

// The runtime block is a prefix on the newest user message; a fork replays the
// main transcript without it (its own runtime block is emitted once, below).
std::string strip_runtime_wrapper(const std::string& s) {
  std::string out = s;
  if (out.rfind("<runtime>", 0) == 0) {
    size_t e = out.find("</runtime>");
    if (e != std::string::npos) {
      out = out.substr(e + 10);
      while (!out.empty() && (out[0] == '\n' || out[0] == '\r' || out[0] == ' ')) {
        out.erase(out.begin());
      }
    }
  }
  if (out.rfind("<user>", 0) == 0) {
    size_t e = out.rfind("</user>");
    if (e != std::string::npos && e + 7 == out.size()) {
      out = out.substr(6, e - 6);
    }
  }
  return out;
}

// A failure that a reconnect can fix: the connection dropped, timed out, or
// the relay answered 5xx/429. A 400/401/403/404 or a tool/permission error is
// NOT retried - it would fail identically on every attempt.
bool subagent_transport_error(const FsResult& rr) {
  if (rr.code == ErrCode::kNetwork || rr.code == ErrCode::kTimeout) return true;
  if (rr.code == ErrCode::kRemote) {
    const std::string& m = rr.message;
    return m.find("429") != std::string::npos ||
           m.find("500") != std::string::npos ||
           m.find("502") != std::string::npos ||
           m.find("503") != std::string::npos ||
           m.find("504") != std::string::npos ||
           m.find("timeout") != std::string::npos ||
           m.find("network") != std::string::npos;
  }
  return false;
}

// Releases an AgentLoop turn claim on scope exit.
//
// THE CLAIM IS OWNED HERE. AgentHost::send / continue_task / resume are the
// only functions that call begin_turn(), so they are the only ones that release
// it - one owner, one place to be correct.
//
// It used to be claimed here and released inside THREE AgentLoop functions, each
// with its own guard. AgentLoop::send has a "a turn is already running" branch
// that returned success without releasing, so a single state mismatch left the
// loop busy FOREVER: every later send took that branch, its text went into a
// queue no thread drains, and the UI sat on "running" - "发消息直接没反应".
class TurnClaim {
 public:
  TurnClaim() {}
  ~TurnClaim() {
    if (loop_) loop_->end_turn();
  }
  TurnClaim(const TurnClaim&) = delete;
  TurnClaim& operator=(const TurnClaim&) = delete;
  // Take the claim. false = another thread (a resume, a continue) owns it.
  // Must be called under the host lock so the check and the claim are atomic.
  bool try_claim(AgentLoop* loop) {
    if (!loop || !loop->begin_turn()) return false;
    loop_ = loop;
    return true;
  }

 private:
  AgentLoop* loop_ = nullptr;
};

std::string platform_name() {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
  return "macos";
#else
  return "linux";
#endif
}

// Tools a read-only agent may use. A research agent that can write is a
// research agent that will "fix" what it was asked to inspect.
//
// file_regex is NOT here: it rewrites files (that is its whole purpose), so a
// read-only agent must not have it. It was in this list before the rename and
// would have let a "read-only" research subagent edit the tree.
bool read_only_tool(const std::string& n) {
  static const char* kAllowed[] = {
      "read_file", "list_dir", "find_files", "check_dir",
      "todo_add", "todo_list", "todo_check", "todo_clear",
      "fetch_url", "search_web", "load_skill", "list_skills",
      // Looking is not touching: a research agent that cannot see a screenshot
      // or an image has to guess about the UI it was asked to inspect.
      "screenshot", "read_image",
      "lsp", "summarize_session", "ask"};
  for (const char* a : kAllowed) {
    if (n == a) return true;
  }
  return false;
}

bool preset_read_only(const std::string& kind) {
  for (auto& p : builtin_preset_agents()) {
    if (p.name == kind) return p.read_only;
  }
  return false;
}
}  // namespace

AgentHost::AgentHost(AgentHostDeps deps) : deps_(std::move(deps)), wakes_(deps_.clock) {
  subagents_.set_done_fn([this](const SubagentRecord& r) {
    emit("subagent.done", r.to_json());
  });
  wakes_.set_fire_fn([this](const PendingWake& w) {
    Json p = Json::object();
    p["sid"] = w.sid;
    p["source"] = wake_source_str(w.source);
    p["ref"] = w.ref;
    emit("wake.fired", p);
    // A wake that only tells the UI "something fired" is a dead end: the
    // terminal-exit / subagent-done / model-timer event is the reason a parked
    // task should resume, and nothing else consumes wake.fired. Start (or
    // steer) that turn here.
    start_wake_continuation(w);
  });
}

AgentHost::~AgentHost() {
  // Worker threads capture `this`; they must be joined before any member is
  // destroyed. A detached thread here would be a use-after-free.
  wait_wake_threads();
  wait_subagents();
  std::vector<std::thread> drivers;
  {
    std::lock_guard<std::mutex> lk(step_driver_mu_);
    drivers.swap(step_drivers_);
  }
  for (size_t i = 0; i < drivers.size(); ++i) {
    if (drivers[i].joinable()) drivers[i].join();
  }
}

void AgentHost::wait_wake_threads() {
  std::vector<WakeThread> jobs;
  {
    std::lock_guard<std::mutex> lk(wake_mu_);
    jobs.swap(wake_threads_);
  }
  for (size_t i = 0; i < jobs.size(); ++i) {
    if (jobs[i].thread.joinable()) jobs[i].thread.join();
  }
  std::lock_guard<std::mutex> lk(wake_mu_);
  wake_inflight_.clear();
}

void AgentHost::reap_wake_threads() {
  std::vector<WakeThread> finished;
  {
    std::lock_guard<std::mutex> lk(wake_mu_);
    for (std::vector<WakeThread>::iterator it = wake_threads_.begin();
         it != wake_threads_.end();) {
      if (it->done && it->done->load()) {
        finished.push_back(std::move(*it));
        it = wake_threads_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (size_t i = 0; i < finished.size(); ++i) {
    if (finished[i].thread.joinable()) finished[i].thread.join();
  }
}

void AgentHost::start_wake_continuation(const PendingWake& w) {
  if (w.sid.empty()) return;
  std::string note;
  switch (w.source) {
    case WakeSource::kTimer:
      note = "SYSTEM: 定时唤醒已到";
      if (!w.ref.empty()) note += "（备注：" + w.ref + "）";
      note += "。请先看规划/清单，按下一步继续；全部完成就收尾并给出总结。";
      break;
    case WakeSource::kTerminalExit:
      note = "SYSTEM: 后台终端 " + w.ref +
             " 已退出。先用 terminal_poll 读取它的输出，再按规划继续；全部完成就"
             "收尾并给出总结。";
      break;
    case WakeSource::kSubagentDone:
      note = "SYSTEM: 子代理 " + w.ref +
             " 已完成。读取它的摘要，按规划继续；全部完成就收尾并给出总结。";
      break;
    default:
      note = "SYSTEM: 唤醒事件已到。按当前规划继续。";
      break;
  }
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    std::map<std::string, std::unique_ptr<AgentLoop> >::iterator it = loops_.find(w.sid);
    if (it == loops_.end() || !it->second) return;  // nothing to continue
    LoopState st = it->second->state();
    bool busy = st != LoopState::kIdle && st != LoopState::kTurnDone;
    if (!busy) {
      std::lock_guard<std::mutex> wl(wake_mu_);
      if (!wake_inflight_.insert(w.sid).second) busy = true;
    }
    if (busy) {
      // The task is already working: this wake becomes guidance for the next
      // round rather than a second concurrent turn.
      steering_[w.sid].push(SteeringKind::kRoundEnd, note);
      emit("steering.queued", Json{{"sid", w.sid},
                                   {"kind", "round-end"},
                                   {"text", note}});
      return;
    }
  }
  std::shared_ptr<std::atomic<bool> > done(new std::atomic<bool>(false));
  std::string sid = w.sid;
  std::lock_guard<std::mutex> wl(wake_mu_);
  WakeThread job;
  job.done = done;
  job.thread = std::thread([this, sid, note, done]() {
    continue_task(sid, note);
    {
      std::lock_guard<std::mutex> lk(wake_mu_);
      wake_inflight_.erase(sid);
    }
    done->store(true);
  });
  wake_threads_.push_back(std::move(job));
}

void AgentHost::wait_subagents() {
  std::vector<SubagentThread> threads;
  {
    std::lock_guard<std::mutex> lock(subagent_mu_);
    threads.swap(subagent_threads_);
  }
  for (auto& t : threads) {
    if (t.thread.joinable()) t.thread.join();
  }
}

// Reap finished subagent threads.
//
// A std::thread that has run to completion but was never joined still holds its
// OS thread handle and its STACK (megabytes of reserved address space per thread
// on Windows) until join() is called. `subagent_threads_` was only ever swapped
// out in wait_subagents(), which runs at destruction - so every finished
// subagent's stack stayed alive for the life of the process, and the vector grew
// by one entry per spawn.
//
// *** PRECONDITION: THE CALLER MUST NOT HOLD THE HOST LOCK. ***
//
// This function JOINS threads, and a subagent's last acts (todo tick + emit) take
// the host lock. Calling it while holding that lock deadlocks the moment a
// subagent finishes: the joiner waits for the thread, the thread waits for the
// lock the joiner is holding. That is precisely the freeze the user saw "a few
// seconds after spawning a subagent" - the periodic tick fired, reaped, and
// hung the whole app. Every call site therefore calls this OUTSIDE its lock.
//
// The manager's record status is the truth for "this thread is done", so the
// entry carries the subagent id and the finished ones are joined and dropped
// here.
void AgentHost::reap_subagent_threads() {
  // Never reap from a thread that IS a subagent: a nested spawn would otherwise
  // try to join its own ancestor (or itself, once it finishes) and deadlock.
  if (g_in_subagent_thread) return;
  std::vector<SubagentThread> done;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    std::lock_guard<std::mutex> lock(subagent_mu_);
    std::vector<SubagentThread> keep;
    keep.reserve(subagent_threads_.size());
    for (size_t i = 0; i < subagent_threads_.size(); ++i) {
      SubagentThread& st = subagent_threads_[i];
      const SubagentRecord* rec = subagents_.find(st.id);
      bool finished = !rec || rec->status != SubagentStatus::kRunning;
      if (finished) {
        done.push_back(std::move(st));
      } else {
        keep.push_back(std::move(st));
      }
    }
    subagent_threads_.swap(keep);
  }
  // Join with NO lock held (see the precondition above).
  for (auto& t : done) {
    if (t.thread.joinable()) t.thread.join();
  }
}

void AgentHost::emit(const std::string& event, const Json& payload) {
  // Take the host lock ONLY to touch host state. `deps_.event` must run
  // UNLOCKED.
  //
  // This used to deliver the event while holding the host lock, and the turn
  // thread emits on every stream delta. That turned each token into a lock
  // acquisition that every OTHER session's interrupt / loopState / steering
  // push had to queue behind - the "所有开着的会话一起卡" symptom. Events are
  // append-only notifications; they do not need the host's mutable state.
  if (event == "session.keypoint" && payload.contains("points") &&
      payload["points"].is_array()) {
    // sid 需由调用方在 payload 带上；ToolContext.emit 闭包可注入
    std::string sid = jsonutil::get<std::string>(payload, "sid", "");
    if (!sid.empty()) {
      // Subagent worker threads emit into the same map as the main thread.
      std::lock_guard<std::mutex> lock(keypoint_mu_);
      for (auto& kp : payload["points"]) {
        if (kp.is_string()) pending_keypoints_[sid].push_back(kp);
      }
    }
  }
  if (deps_.event) deps_.event(event, payload);
}

void AgentHost::register_builtin_tools(McpRegistry* mcp) {
  register_file_tools(&tools_);
  register_check_dir_tools(&tools_);
  register_term_tools(&tools_);
  register_net_tools(&tools_);
  register_vision_tools(&tools_);
  register_mcp_tools(&tools_, mcp);
  register_ask_tool(&tools_);
  register_regex_tools(&tools_);
  register_todo_tools(&tools_);
  register_lsp_tools(&tools_);
  register_skill_tools(&tools_, &skills_);
  register_summarize_tool(&tools_);
  register_orchestration_tools(&tools_);
}

// The environment a spawn inherits from `owner`.
//
// `session_ctx_` is written per SESSION (send) and, since subagents are told to
// inherit the session they belong to, reading it by the spawning agent's OWN id
// only works for the main agent. A nested spawn used to look itself up, miss,
// and get an empty ContextInput - and an empty model/provider is FINE as far as
// the loop is concerned: routing then falls back to "the first enabled
// connection" and the hard-coded `gpt-4o-mini`. That is how a DeepSeek session's
// research subagent got posted at an unrelated provider under a model nobody
// configured, which is not a cosmetic bug.
//
// So: the direct hit wins; otherwise walk up the subagent records to the session
// that owns the tree and inherit THAT. A hit on an ancestor is stored under the
// child's own id too, so a wide graph does not re-walk for every step.
ContextInput AgentHost::seed_for(const std::string& owner) {
  {
    std::lock_guard<std::mutex> l(session_ctx_mu_);
    auto it = session_ctx_.find(owner);
    if (it != session_ctx_.end()) return it->second;
  }
  // Find the session this owner belongs to, without holding the host lock
  // across the walk (records_ is guarded by it, and this runs on a spawn path
  // that may be called with the lock already held - recursive, so fine, but the
  // loop below is short and must not touch disk).
  std::string cursor = owner;
  std::string session;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    for (int guard = 0; guard < 16 && !cursor.empty(); ++guard) {
      const SubagentRecord* rec = subagents_.find(cursor);
      if (!rec) {
        session = cursor;  // not a subagent: this IS the session id
        break;
      }
      if (rec->parent_sid.empty()) break;
      cursor = rec->parent_sid;
    }
  }
  if (session.empty()) session = cursor;
  {
    std::lock_guard<std::mutex> l(session_ctx_mu_);
    auto it = session_ctx_.find(session);
    if (it != session_ctx_.end()) {
      ContextInput seed = it->second;
      // The subagent's events/records are attributed to the SESSION, never to
      // another agent's id.
      session_ctx_[owner] = seed;
      return seed;
    }
  }
  return ContextInput();
}

AgentLoop* AgentHost::ensure_loop(const std::string& sid, bool auto_mode,
                                  const std::string& permission) {
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    auto it = loops_.find(sid);
    if (it != loops_.end()) return it->second.get();
  }
  // MISS: build the loop with NO host lock held.
  //
  // Construction reads the session head from disk (load_head) and the project
  // settings, then wires a dozen lambdas. It used to run under the host lock,
  // so the FIRST send of a session blocked is_running / loop_state / auto_round
  // - which is what `session.list` enrichment calls per session - for a disk
  // read plus the construction. That is the "一个会话正在启动，其他会话列表加载
  // 不出来" window.
  //
  // `loops_` is only ever inserted into, never erased, so a pointer to a loop
  // stays valid for the life of the host.
  AgentLoop::Options opts;
  opts.sid = sid;
  opts.permission = permission;
  // META ONLY. `load_head` skips the turns; `load_full` is the fallback for a
  // host that was not given one (tests). Parsing the whole transcript here was
  // the per-send cost that delayed the first token by tens of seconds.
  const std::function<FsResult(const std::string&, Json*)>& meta_loader =
      deps_.load_head ? deps_.load_head : deps_.load_full;
  if (meta_loader) {
    Json full;
    if (meta_loader(sid, &full).ok()) {
      if (full.contains("meta") && full["meta"].is_object()) {
        opts.cwd = jsonutil::get<std::string>(full["meta"], "cwd", "");
        opts.pid = jsonutil::get<std::string>(full["meta"], "pid", "");
      }
      Json ss = full.value("sessionSettings", Json::object());
      opts.model = jsonutil::get<std::string>(ss, "model", "");
      opts.provider = jsonutil::get<std::string>(ss, "provider", "");
      opts.thinking = jsonutil::get<std::string>(ss, "thinking", "");
    }
  }
  // Compaction: the threshold triggers a FULL compression of every turn. The
  // old keepTurns suffix was a truncation strategy and is no longer read.
  if (deps_.setting) {
    Json cp = deps_.setting(opts.pid, "history.compressAtPct", Json(80));
    if (cp.is_number()) opts.history.compress_at_pct = static_cast<int>(cp.get<int64_t>());
  }
  // `state.changed` IS THE ONE STATE PUSH, and it must carry EVERYTHING the UI
  // mirrors. The loop's own snapshot has the run state and the config; the
  // steering queue, the checklist, the subagent list, the pending wakes and the
  // plan document live on the HOST, so they are merged in here.
  //
  // Without this the UI learned them from five separate events (steering.queued,
  // todo.updated, subagent.started/done, wake.scheduled, plan.updated) - each
  // one a place to forget, and none of them replayed when a session is opened
  // while the state already exists.
  //
  // Reads happen under the host lock; the EMIT does not. This runs on every
  // stream tick, and delivering an event while holding the lock is the pattern
  // that made every other session wait behind one turn's deltas.
  opts.event = [this](const std::string& e, const Json& p) {
    if (e != "state.changed" || !p.is_object()) {
      emit(e, p);
      return;
    }
    Json merged = p;
    const std::string sid = jsonutil::get<std::string>(p, "sid", "");
    if (!sid.empty()) {
      Json steering = Json::array();
      Json todos = Json::array();
      Json subs = Json::array();
      Json wakes = Json::array();
      {
        std::lock_guard<std::recursive_mutex> host_lock(lock());
        std::map<std::string, SteeringQueue>::iterator sit = steering_.find(sid);
        if (sit != steering_.end()) steering = sit->second.to_json();
        todos = todos_.to_json(sid);
        for (auto& r : subagents_.list_for_sid(sid)) subs.push_back(r.to_json());
        std::vector<PendingWake> pw = wakes_.pending_for_sid(sid);
        for (size_t i = 0; i < pw.size(); ++i) {
          Json w = Json::object();
          w["source"] = wake_source_str(pw[i].source);
          w["atMs"] = pw[i].at_ms;
          w["ref"] = pw[i].ref;
          wakes.push_back(w);
        }
      }
      merged["steering"] = steering;
      merged["todos"] = todos;
      merged["subagents"] = subs;
      merged["wakes"] = wakes;
      // The plan document is a FILE: read it outside the lock (it is a
      // directory scan + JSON parse).
      //
      // THROTTLED. `state.changed` fires at most every 80 ms while a turn
      // streams, and PlanStore::get scans the plans directory and reads the
      // markdown - doing that 12 times a second would put a directory scan in
      // the middle of every streaming tick. The plan is not a per-tick value:
      // it changes when the model writes it, which a todo/plan event already
      // announces. One read per 2 s is plenty for the UI's "规划" link, and the
      // cached copy is reused in between.
      if (deps_.plan_get) {
        const int64_t now = deps_.clock ? deps_.clock->now_ms()
                                        : WallClock().now_ms();
        bool fresh = false;
        {
          std::lock_guard<std::mutex> lk(plan_cache_mu_);
          if (plan_cache_sid_ != sid || now - plan_cache_ms_ > 2000 ||
              now <= 0) {
            plan_cache_ = deps_.plan_get(sid);
            plan_cache_sid_ = sid;
            plan_cache_ms_ = now;
            fresh = true;
          }
          if (plan_cache_.is_object()) merged["plan"] = plan_cache_;
        }
        (void)fresh;
      }
    }
    emit(e, merged);
  };
  opts.external_cancel = [this]() { return shutting_down_.load(); };
  auto loop = std::unique_ptr<AgentLoop>(new AgentLoop(std::move(opts)));
  loop->call_model = [this](const ModelCallRequest& req, ModelCallResult* out,
                            const std::function<void(const std::string&)>& on_delta)
      -> FsResult {
    if (!deps_.call_model) {
      return FsResult::error(ErrCode::kNotSupported, "model not wired");
    }
    return deps_.call_model(req, out, on_delta);
  };
  std::string hist_sid = sid;
  loop->load_history = [this, hist_sid](Json* out) -> FsResult {
    if (!deps_.load_full) return FsResult::error(ErrCode::kNotSupported, "no history");
    return deps_.load_full(hist_sid, out);
  };
  loop->compaction_load = [this, hist_sid](const std::string& s) -> Json {
    if (!deps_.compaction_load) return Json::object();
    return deps_.compaction_load(s.empty() ? hist_sid : s);
  };
  loop->compaction_save = [this](const std::string& s, const Json& state) {
    if (deps_.compaction_save) deps_.compaction_save(s, state);
  };
  // Guidance is HOST-owned so the UI can list/edit/delete it. The NEXT model
  // call carries THE WHOLE QUEUE (the user's requested model: write guidance
  // while the turn runs, all of it lands at the next call). "Send now" is a
  // separate action that interrupts the turn and sends one item.
  std::string steer_sid = sid;
  loop->drain_steering = [this, steer_sid](std::vector<int>* ids) -> std::string {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    std::vector<SteeringItem> drained;
    std::string text = steering_[steer_sid].drain_all('\n', &drained);
    if (ids) {
      ids->clear();
      for (size_t i = 0; i < drained.size(); ++i) ids->push_back(drained[i].id);
    }
    return text;
  };
  loop->persist_turn = [this, hist_sid](const Json& turn) {
    persist_turn(hist_sid, turn);
    // Title upkeep runs after a turn lands: the placeholder appears on the first
    // turn, and the model summary only once there is something to summarise.
    if (deps_.title_upkeep) deps_.title_upkeep(hist_sid);
  };
  // Crash-safe snapshot of the turn in flight (see AgentLoop::maybe_persist_live).
  loop->persist_live = [this](const std::string& sid, const Json& live) {
    if (deps_.write_live) deps_.write_live(sid, live);
  };
  loop->invoke_tool = [this](const ToolContext& in, const std::string& name,
                             const Json& args) -> FsResult {
    // make_ctx reads session_ctx_ and the tool registry, both of which subagent
    // threads mutate; take the host lock for the SETUP only. The tool itself runs
    // unlocked: a slow tool must not block suspend, panel loads or a second
    // subagent.
    ToolContext ctx;
    {
      std::lock_guard<std::recursive_mutex> host_lock(lock());
      ctx = make_ctx(in.sid, in.auto_mode);
      ctx.permission = in.permission;
      ctx.cwd = in.cwd;
      ctx.pid = in.pid;
      ctx.approved = in.approved;
      ctx.thinking_lang = in.thinking_lang;
      ctx.cancel = in.cancel;
      // Carry the model's call id through: a delegation tool forwards it into
      // subagent_spawn so the subagent attaches to its OWN tool row.
      ctx.call_id = in.call_id;
      if (!ctx.call_id.empty() && ctx.subagent_op) {
        // One injection point for every delegation op: the tools pass their
        // args straight through, so the call id rides along in the request.
        std::function<FsResult(const Json&, Json*)> inner = ctx.subagent_op;
        std::string cid = ctx.call_id;
        ctx.subagent_op = [inner, cid](const Json& a, Json* o) -> FsResult {
          Json args = a.is_object() ? a : Json::object();
          if (!args.contains("callId")) args["callId"] = cid;
          return inner(args, o);
        };
      }
      // Rebind because make_ctx cannot see this call's cancel predicate.
      if (deps_.terminal_spawn) {
        std::function<bool()> cancel = in.cancel;
        std::string call_sid = in.sid;
        ctx.terminal_spawn = [this, call_sid, cancel](const Json& a,
                                                      Json* out) -> FsResult {
          Json args = a;
          if (!args.contains("sid")) args["sid"] = call_sid;
          return deps_.terminal_spawn(args, out, cancel);
        };
      }
      // The language server is spawned with the session's cwd as its root; the
      // tool layer does not know it, so it rides along here.
      if (deps_.lsp_call) {
        std::function<FsResult(const Json&, Json*)> inner = deps_.lsp_call;
        std::string call_cwd = ctx.cwd;
        ctx.lsp_call = [inner, call_cwd](const Json& a, Json* out) -> FsResult {
          Json args = a.is_object() ? a : Json::object();
          if (!args.contains("cwd") && !call_cwd.empty()) args["cwd"] = call_cwd;
          return inner(args, out);
        };
      }
    }
    return tools_.invoke(ctx, name, args);
  };
  loop->runtime_state = [this, sid]() { return collect_runtime(sid); };
  AgentLoop* ref = loop.get();
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    auto again = loops_.find(sid);
    if (again != loops_.end()) return again->second.get();  // lost the race
    loops_[sid] = std::move(loop);
  }
  return ref;
}

AgentLoop& AgentHost::loop_for(const std::string& sid, bool auto_mode,
                               const std::string& permission) {
  AgentLoop* loop = ensure_loop(sid, auto_mode, permission);
  loop->set_permission(permission);
  loop->set_auto_mode(auto_mode);
  return *loop;
}

// ---------------------------------------------------------------------------
// context construction
// ---------------------------------------------------------------------------
ContextInput AgentHost::build_context(const std::string& sid, bool auto_mode,
                                      const std::string& permission,
                                      const std::string& model,
                                      const std::string& thinking) {
  ContextInput in;
  in.auto_mode = auto_mode;
  in.permission = permission;
  in.model = model;
  in.thinking = thinking;
  in.agent_name = "FlashSight";
  in.sid = sid;

  // Thinking language: only when the user explicitly set zh/en.
  std::string tl = thinking_lang_;
  if (tl.empty() || tl == "auto") tl = "";
  in.thinking_lang = tl;
  // Output language: the settings page has offered this selector all along, but
  // nothing read the key, so picking a language changed nothing on the wire. It
  // is a real instruction now (empty = the model decides, which is the default).
  if (deps_.setting) {
    Json ol = deps_.setting("", "model.outputLang", Json(""));
    if (ol.is_string()) {
      std::string o = ol.get<std::string>();
      if (o == "zh" || o == "en") in.output_lang = o;
    }
  }
  if (tl == "zh") in.lang = ContextLang::kZh;
  else if (tl == "en") in.lang = ContextLang::kEn;
  else {
    // Follow the UI language when no thinking language is forced: a Chinese
    // user should not get an English system prompt.
    in.lang = i18n::effective_lang() == i18n::Lang::kEn ? ContextLang::kEn
                                                        : ContextLang::kZh;
  }

  in.tools = tools_.neutral_defs();
  // MANUAL MODE (permission=approve) HAS NO WRITABLE SUBAGENTS.
  //
  // A manual round is one exchange the user drives and watches, and every write
  // in it needs their approval - a background agent has nobody to ask. So the
  // delegation tools that spawn a WRITABLE agent are removed: complete_step,
  // emit_steps and research_step (its preset `research` is a fork with the full
  // tool set). `subagent_spawn` stays and the spawn op rejects writable kinds,
  // so `readonly-research` - the one preset that cannot write - is what is left.
  //
  // This used to drop only research_step, which left complete_step / emit_steps
  // (both writable) in the tool list while the prompt said manual mode does not
  // delegate.
  const bool manual_mode = permission == "approve";
  if (auto_mode || manual_mode) {
    Json filtered = Json::array();
    for (auto& t : in.tools) {
      std::string n = jsonutil::get<std::string>(t, "name", "");
      if (auto_mode && n == "ask") continue;
      if (manual_mode &&
          (n == "research_step" || n == "complete_step" || n == "emit_steps")) {
        continue;
      }
      filtered.push_back(t);
    }
    in.tools = filtered;
    if (auto_mode) {
      in.allow_ask = false;
      in.disabled_tools.push_back("ask");
    }
    if (manual_mode) {
      in.disabled_tools.push_back("research_step");
      in.disabled_tools.push_back("complete_step");
      in.disabled_tools.push_back("emit_steps");
    }
  }
  in.skills = skills_.list_json(parse_think_lang(tl.empty() ? "auto" : tl));

  // Session + project facts FIRST: the project id is what scopes every setting
  // lookup below (project value overrides the global one).
  std::string pid;
  Json full;
  // META ONLY (see AgentHostDeps::load_head): this runs on EVERY send, and
  // `load_full` parses the entire transcript - every turns/*.json shard - just to
  // read cwd/pid/title. That is the per-send cost behind "模型 2 秒就开始返回，
  // 界面半分钟到 3 分钟才动".
  const std::function<FsResult(const std::string&, Json*)>& meta_loader =
      deps_.load_head ? deps_.load_head : deps_.load_full;
  if (meta_loader && meta_loader(sid, &full).ok()) {
    if (full.contains("meta") && full["meta"].is_object()) {
      in.cwd = jsonutil::get<std::string>(full["meta"], "cwd", "");
      in.session_title = jsonutil::get<std::string>(full["meta"], "title", "");
      pid = jsonutil::get<std::string>(full["meta"], "pid", "");
    }
  }
  in.pid = pid;
  if (deps_.setting) {
    Json subs = deps_.setting(pid, "subagents.maxParallel", Json(16));
    Json dep = deps_.setting(pid, "subagents.maxDepth", Json(3));
    if (subs.is_number()) in.max_subagent_parallel = static_cast<int>(subs.get<int64_t>());
    if (dep.is_number()) in.max_subagent_depth = static_cast<int>(dep.get<int64_t>());
    Json mem = deps_.setting(pid, "model.longMemory", Json::object());
    if (mem.is_object()) in.memory = mem;
    // 工作偏好：两个轴都从设置读。空/未知值 = 默认（一步步做 + 及时汇报），
    // 与 UI 的默认选项一致。
    Json wd = deps_.setting("", "work.delegation", Json(""));
    if (wd.is_string()) in.work_delegation = wd.get<std::string>();
    Json wc = deps_.setting("", "work.cadence", Json(""));
    if (wc.is_string()) in.work_cadence = wc.get<std::string>();
    Json wds = deps_.setting("", "work.design", Json(""));
    if (wds.is_string()) in.work_design = wds.get<std::string>();
  }
  in.os = platform_name();
  // GIT SUMMARY: CACHED, and never inside the backend lock.
  //
  // This used to run `git rev-parse` + `git status` + `git rev-parse --show-toplevel`
  // (THREE child processes) on EVERY send, while AgentHost::send held the shared
  // backend lock. `model.allEnabled`, `session.turns` and every other panel read
  // therefore queued behind three process spawns per send - which is exactly the
  // "模型列表要等极为夸张的延迟" and "必须等很久才能碰巧开始一轮" the user reported
  // with several instances running.
  //
  // The value is branch/dirty/ahead/behind: it only has to be fresh enough to be
  // useful in the prompt, and the model can always run `git status` itself. A
  // short TTL removes the per-send cost entirely.
  if (deps_.git_summary && !in.cwd.empty()) {
    int64_t now = deps_.clock ? deps_.clock->now_ms() : 0;
    const int64_t kGitTtlMs = 3000;
    // LOOK UP UNDER THE LOCK, COMPUTE OUTSIDE IT.
    //
    // The cache read is two map lookups; the miss path spawns three child
    // processes. Holding ctx_cache_mu_ across the spawns would serialise every
    // session's send behind one `git status` - the very stall this cache exists
    // to remove. So: probe under the lock, release, compute, re-take and store.
    bool git_fresh = false;
    Json git_cached = Json::object();
    {
      std::lock_guard<std::mutex> lk(ctx_cache_mu_);
      std::map<std::string, GitCtx>::iterator git = git_ctx_.find(in.cwd);
      if (git != git_ctx_.end() && now > 0 && now - git->second.at_ms <= kGitTtlMs) {
        git_cached = git->second.summary;
        git_fresh = true;
      }
    }
    if (!git_fresh) {
      Json g = deps_.git_summary(in.cwd);
      git_cached = g.is_object() ? g : Json::object();
      if (git_cached.is_null()) git_cached = Json::object();
      std::lock_guard<std::mutex> lk(ctx_cache_mu_);
      GitCtx gc;
      gc.summary = git_cached;
      gc.at_ms = now;
      git_ctx_[in.cwd] = gc;
    }
    if (git_cached.is_object()) in.git = git_cached;
  }
  if (deps_.project_instructions && !in.cwd.empty()) {
    std::string instr, src;
    bool hit = false;
    {
      std::lock_guard<std::mutex> lk(ctx_cache_mu_);
      auto cit = project_ctx_.find(in.cwd);
      if (cit != project_ctx_.end()) {
        instr = cit->second.instructions;
        src = cit->second.source;
        hit = true;
      }
    }
    if (!hit) {
      instr = deps_.project_instructions(in.cwd);
      if (deps_.instructions_source) src = deps_.instructions_source(in.cwd);
      std::lock_guard<std::mutex> lk(ctx_cache_mu_);
      ProjectCtx pc;
      pc.instructions = instr;
      pc.source = src;
      project_ctx_[in.cwd] = pc;
    }
    in.project_instructions = instr;
    in.instructions_source = src;
  }
  if (deps_.setting) {
    Json tools_map = deps_.setting(pid, "environment.cliTools", Json::object());
    if (tools_map.is_object()) in.cli_tools = tools_map;
    Json vars = deps_.setting(pid, "environment.vars", Json::object());
    if (vars.is_object()) {
      for (auto it2 = vars.begin(); it2 != vars.end(); ++it2) {
        in.env_names.push_back(it2.key());  // names only: values may be secrets
      }
    }
  }
  return in;
}

RuntimeState AgentHost::collect_runtime(const std::string& sid) {
  // DISK READS FIRST, WITHOUT THE LOCK.
  //
  // The plan document and the saved checklist are files. Reading them while
  // holding the host lock (which is shared with FsApi) meant every other
  // session's request - interrupt, loopState, steering - queued behind a
  // directory scan + JSON parse that happens on EVERY round. That is one of the
  // "all open sessions freeze" paths.
  Json plan = Json::object();
  if (deps_.plan_get) {
    plan = deps_.plan_get(sid);
    if (!plan.is_object()) plan = Json::object();
  }
  preload_todos(sid);
  // *** The rest MUST take the host lock. ***
  //
  // This runs on the TURN thread (AgentLoop::runtime_block), while subagent
  // threads concurrently insert into `subagents_.records_` and `todos_`. Reading
  // those std::maps without the lock is a data race: it can corrupt the tree
  // (crash) or spin inside a rebalanced node (hang). It only became likely with
  // TWO subagents, because that is when one thread mutates while another turn
  // reads - which matches "freezes only after spawning a second subagent".
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  RuntimeState st;
  st.now_ms = deps_.clock ? deps_.clock->now_ms() : WallClock().now_ms();
  st.plan = plan;
  st.todos = todos_.to_json(sid);
  for (auto& r : subagents_.list_for_sid(sid)) {
    if (r.status != SubagentStatus::kRunning) continue;  // finished ones already reported
    Json j = Json::object();
    j["id"] = r.id;
    j["kind"] = r.kind;
    j["status"] = subagent_status_str(r.status);
    st.subagents.push_back(j);
  }
  // 工作偏好的变更备注：取一次就清（下一轮不再重复）。
  auto lit = loops_.find(sid);
  if (lit != loops_.end() && lit->second) {
    st.work_pref_note = lit->second->take_work_pref_note();
    // 权限 / 模式是 LOOP 上的当前值（set_permission / set_auto_mode 立即生效），
    // 比上一次 send 的上下文快。
    st.permission = lit->second->context().permission;
    st.auto_mode = lit->second->context().auto_mode;
  }
  // 标题 / 长期记忆 / 工作偏好：直接用 build_context 刚算好的那份上下文。
  // 不在这里读会话文件或设置：collect_runtime 持着 host lock，而 build_context
  // 正是因为这个锁才被挪到锁外的。session_ctx_ 缺失（极少：本会话还没 send 过）
  // 就留空，build_runtime 会退回 ContextInput 的同名字段。
  ContextInput sorig;
  {
    std::lock_guard<std::mutex> l(session_ctx_mu_);
    auto cit = session_ctx_.find(sid);
    if (cit != session_ctx_.end()) sorig = cit->second;
  }
  if (!sorig.sid.empty() || !sorig.cwd.empty()) {
    st.session_title = sorig.session_title;
    st.memory = sorig.memory;
    st.work_delegation = sorig.work_delegation;
    st.work_cadence = sorig.work_cadence;
    st.work_design = sorig.work_design;
  }
  return st;
}

ToolContext AgentHost::make_ctx(const std::string& sid, bool auto_mode) {
  ToolContext ctx;
  ctx.sid = sid;
  ctx.auto_mode = auto_mode;
  ctx.thinking_lang = thinking_lang_;
  // emit 闭包自动注入 sid（session.keypoint 等需要归属会话）
  ctx.emit = [this, sid](const std::string& e, const Json& p) {
    Json pp = p.is_object() ? p : Json::object();
    if (!pp.contains("sid")) pp["sid"] = sid;
    emit(e, pp);
  };
  ctx.invoke_tool = [this, sid, auto_mode](const std::string& name,
                                          const Json& args) -> FsResult {
    ToolContext inner = make_ctx(sid, auto_mode);
    return tools_.invoke(inner, name, args);
  };
  // 进程（todo）：owner = 会话 sid（子代理上下文由 spawn 时另建 ctx 覆盖 owner）
  ctx.todo_op = [this, sid](const Json& args, Json* out) -> FsResult {
    FsResult r = todo_op(sid, args);
    if (r.ok() && out) *out = r.data;
    return r;
  };
  ctx.stop_auto = [this, sid]() -> FsResult {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    auto it = loops_.find(sid);
    if (it == loops_.end() || !it->second) {
      return FsResult::error(ErrCode::kNotFound, "no running loop for session");
    }
    it->second->request_auto_stop();
    return FsResult::success();
  };
  // 终端/网络回调由 FsApi 注入（reproc / NetClient）
  // 终端回调包一层：注入会话 sid（注册表按会话归属终端；工具层不感知）
  ctx.terminal_spawn = [this, sid](const Json& a, Json* out) -> FsResult {
    if (!deps_.terminal_spawn) {
      return FsResult::error(ErrCode::kNotSupported, "terminal spawn not wired");
    }
    Json args = a;
    if (!args.contains("sid")) args["sid"] = sid;
    return deps_.terminal_spawn(args, out, nullptr);
  };
  ctx.terminal_poll = deps_.terminal_poll;
  ctx.terminal_kill = deps_.terminal_kill;
  ctx.net_fetch = deps_.net_fetch;
  // Search is its own callback (own request shape + parsing), not a marker
  // smuggled through net_fetch. The project id comes from the session's context
  // snapshot so a per-project search endpoint is honoured.
  std::string ctx_pid;
  {
    std::lock_guard<std::mutex> l(session_ctx_mu_);
    auto it = session_ctx_.find(sid);
    if (it != session_ctx_.end()) ctx_pid = it->second.pid;
  }
  ctx.web_search = [this, ctx_pid](const Json& a, Json* out) -> FsResult {
    if (!deps_.web_search) {
      return FsResult::error(ErrCode::kNotSupported,
                             "web search is not configured (Settings > Model > Search)");
    }
    Json req = a.is_object() ? a : Json::object();
    if (!req.contains("pid") && !ctx_pid.empty()) req["pid"] = ctx_pid;
    return deps_.web_search(req, out);
  };
  // LSP: the client (process + JSON-RPC) lives in FsApi; this only forwards.
  // cwd is injected by the caller (make_ctx runs before the loop knows it).
  ctx.lsp_call = [this](const Json& a, Json* out) -> FsResult {
    if (!deps_.lsp_call) {
      return FsResult::error(ErrCode::kNotSupported,
                             "lsp not wired (configure language servers in Settings > Environment)");
    }
    return deps_.lsp_call(a, out);
  };
  // Screen capture is a user-facing feature switch (Settings > Computer
  // control). Absent settings mean "allowed", so tests and the embedded build
  // behave like before.
  if (deps_.setting) {
    ctx.computer_enabled = [this, ctx_pid]() -> bool {
      Json v = deps_.setting(ctx_pid, "computer.enabled", Json(true));
      return v.is_boolean() ? v.get<bool>() : true;
    };
  }
  ctx.deny_check = deps_.deny_check;
  // Orchestration tools: plan / subagent / workflow. The tool layer only
  // forwards; the stores live here.
  ctx.plan_op = [this, sid](const Json& args, Json* out) -> FsResult {
    std::string op = jsonutil::get<std::string>(args, "op", "");
    if (op == "update") {
      if (!deps_.plan_update) {
        return FsResult::error(ErrCode::kNotSupported, "plan store not wired");
      }
      // The plan is a DOCUMENT. `content` replaces it; `status` is the one
      // machine-readable fact (active|done) that auto mode follows.
      Json plan = Json::object();
      plan["content"] = jsonutil::get<std::string>(args, "content", "");
      plan["status"] = jsonutil::get<std::string>(args, "status", "");
      plan["newPlan"] = jsonutil::get<bool>(args, "new", false);
      {
        std::lock_guard<std::recursive_mutex> host_lock(lock());
        auto it = loops_.find(sid);
        if (it != loops_.end() && it->second) {
          plan["turnId"] = std::to_string(it->second->current_turn_started_ms());
        }
      }
      FsResult r = deps_.plan_update(sid, plan);
      if (r.ok()) emit("plan.update", Json{{"sid", sid}, {"plan", r.data}});
      if (out) *out = r.data;
      return r;
    }
    if (!deps_.plan_get) return FsResult::error(ErrCode::kNotSupported, "plan store not wired");
    Json cur = deps_.plan_get(sid);
    if (out) *out = cur;
    return FsResult::success(cur);
  };
  // Timer wakes: the model schedules "come back in N seconds" and ENDS its
  // turn. Sleeping inside terminal_exec was the old workaround; it pinned a turn
  // worker (and, before the lock fix, the whole terminal manager) for the wait.
  ctx.wake_op = [this, sid](const Json& args, Json* out) -> FsResult {
    std::string op = jsonutil::get<std::string>(args, "op", "schedule");
    if (op == "cancel") {
      bool had = wakes_.cancel(sid);
      emit("wake.cancelled", Json{{"sid", sid}});
      if (out) *out = Json{{"cancelled", had}};
      return FsResult::success(Json{{"cancelled", had}});
    }
    if (op == "list") {
      std::vector<PendingWake> list = wakes_.pending_for_sid(sid);
      int64_t now = deps_.clock ? deps_.clock->now_ms() : WallClock().now_ms();
      Json arr = Json::array();
      for (size_t i = 0; i < list.size(); ++i) {
        arr.push_back(Json{{"source", wake_source_str(list[i].source)},
                           {"at", list[i].at_ms},
                           {"inMs", list[i].at_ms > 0 ? list[i].at_ms - now : 0},
                           {"ref", list[i].ref}});
      }
      if (out) *out = Json{{"wakes", arr}};
      return FsResult::success(Json{{"wakes", arr}});
    }
    int64_t delay = jsonutil::get_int(args, "delayMs", 0);
    if (delay <= 0) {
      return FsResult::error(ErrCode::kInvalidArg, "delayMs must be > 0");
    }
    // A year-long timer is a typo, not intent; cap it so a bad argument cannot
    // park the task beyond the process lifetime.
    const int64_t kMax = 7LL * 24 * 3600 * 1000;
    if (delay > kMax) delay = kMax;
    std::string note = jsonutil::get<std::string>(args, "note", "");
    int64_t at = (deps_.clock ? deps_.clock->now_ms() : WallClock().now_ms()) + delay;
    wakes_.schedule(sid, WakeSource::kTimer, at, note);
    emit("wake.scheduled", Json{{"sid", sid}, {"at", at}, {"delayMs", delay},
                                {"note", note}});
    Json res = Json{{"at", at}, {"delayMs", delay}, {"note", note}};
    if (out) *out = res;
    return FsResult::success(res);
  };
  std::function<bool()> cancel_flag = ctx.cancel;
  // ONE SPAWN PRIMITIVE, THREE DISTINCT OPERATIONS.
  //
  // `subagent_spawn(kind: ...)` used to be the only entry point, and
  // `research_step` / `complete_step` were aliases that filled `kind` in for the
  // model. They are not one operation with a different label:
  //
  //   * research_step is READ-ONLY and is never a checklist item. It answers a
  //     question and the plan/todo list stay entirely the main agent's job.
  //   * complete_step WRITES code and OWNS one checklist item (it is ticked when
  //     the subagent reports back).
  //   * subagent_spawn is the generic escape hatch for a preset neither of them
  //     is (check-files / explore / round-plan).
  //
  // Encoding that as one op with a `kind` string put the distinction in a value
  // the MODEL could set: a call shaped like complete_step that happened to pass
  // kind:"local-research" produced a read-only agent for work that had to
  // compile, and the checklist item was never ticked. Now each op resolves its
  // own kind and its own guarantees here; the shared body only launches.
  // The model is no longer a tool argument: a role model from settings
  // (model.role.<role>) decides it, falling back to the session model.
  auto do_spawn = [this, sid, cancel_flag](const std::string& kind, const std::string& role,
                                          const Json& args, bool force_wait,
                                          Json* out) -> FsResult {
    std::string task = jsonutil::get<std::string>(args, "task", "");
    if (task.empty()) return FsResult::error(ErrCode::kInvalidArg, "empty task");
    int64_t timeout = jsonutil::get_int(args, "timeoutMs", 0);
    std::string step = jsonutil::get<std::string>(args, "step", "");
    int64_t todo_id = jsonutil::get_int(args, "todoId", 0);
    // `wait` was documented but never read: the call returned "running" no
    // matter what, so "spawn one step, get its answer, then spawn the next"
    // was impossible from the model's side (it had to guess with follow_up).
    bool wait = jsonutil::get<bool>(args, "wait", false);
    // complete-step blocks BY DEFAULT - but only when the caller did not say
    // otherwise. The loop's parallel pre-pass spawns the SAME call with an
    // explicit wait:false and joins it later; forcing wait here made that
    // pre-pass a no-op (every spawn blocked), so N independent steps cost
    // sum(step) instead of max(step).
    if (force_wait) wait = true;
    else if (kind == "complete-step" && !args.contains("wait")) wait = true;
    std::string id;
    // Already spawned by AgentLoop's parallel pre-pass: do NOT spawn a second
    // one, just wait for the existing subagent. This is what makes several
    // independent delegations in one reply actually overlap.
    const std::string prespawned = jsonutil::get<std::string>(args, "prespawnedId", "");
    if (!prespawned.empty()) {
      id = prespawned;
      wait = true;
    } else {
      // The checklist item travels with the spawn so the fork's very first
      // context already knows which step it owns (it used to be stored AFTER
      // the thread started, so the fork raced against it and saw nothing).
      // `callId` is the MODEL's tool call that asked for this spawn: the UI
      // attaches the subagent's rows to THAT tool row (a hard link, not "the
      // last delegation row", which put siblings in each other's place).
      Json extra = Json{{"step", step}, {"todoId", todo_id}};
      std::string call_id = jsonutil::get<std::string>(args, "callId", "");
      if (!call_id.empty()) extra["callId"] = call_id;
      // A COMPLETE-STEP REUSES THE RESEARCH ALREADY DONE.
      //
      // The fork replays the main transcript, so the research_step result is in
      // its seed - but it sits inside a long transcript and the fork kept
      // re-reading the same files and re-running the same checks instead of
      // trusting it. Hand the latest finished research summary over explicitly
      // so the fork's system prompt can say "already investigated, adopt it".
      // Copied under the lock: the record must not be referenced from the
      // worker thread, and the summary is a plain string from here on.
      if (kind == "complete-step") {
        std::string research;
        int64_t newest = -1;
        {
          std::lock_guard<std::recursive_mutex> host_lock(lock());
          for (auto& rec : subagents_.list_for_sid(sid)) {
            if (rec.kind != "research") continue;
            if (rec.status != SubagentStatus::kDone || rec.failed) continue;
            if (rec.summary.empty()) continue;
            if (rec.ended_at < newest) continue;
            newest = rec.ended_at;
            research = rec.summary;
          }
        }
        if (!research.empty()) extra["research"] = research;
      }
      FsResult r = subagent_spawn(sid, kind, task, std::string(), 1, timeout, &id, extra, role);
      if (!r.ok()) return r;
    }
    // A step-scoped subagent: remember which checklist item it implements, so
    // the panel can show "step 3/7" and the item is ticked when it reports
    // back. The link lives here (host state), not in the prompt.
    if (!step.empty() || todo_id > 0) {
      std::lock_guard<std::recursive_mutex> host_lock(lock());
      subagent_steps_[id] = Json{{"step", step}, {"todoId", todo_id}};
      Json p = Json{{"sid", sid}, {"id", id}, {"step", step}, {"todoId", todo_id},
                    {"kind", kind}};
      emit("subagent.step", p);
    }
    // A BLOCKING WAIT ENDS ON COMPLETION, CANCELLATION OR TIMEOUT - NOT ON
    // GUIDANCE.
    //
    // This wait used to return the moment guidance arrived, with `pending:true`,
    // so the turn could carry the user's words into its next model call. From the
    // model's side that is a step that "returned without finishing": it re-did the
    // step (spawning a second subagent for the same todo) or simply reported the
    // work as failed, while the real one was still going. The guidance is consumed
    // by the NEXT model call regardless (`apply_steering` drains the queue right
    // after the tool group), so nothing is lost by waiting - the queue is only
    // reported here as `guidancePending`.
    if (wait) {
      // Poll the record rather than joining the thread: the caller is the model's
      // turn thread, and the completion path takes the host lock - joining here
      // would be the deadlock that froze the tick.
      const int64_t kPollMs = 50;
      int64_t waited = 0;
      std::string summary;
      bool done = false;
      bool failed = false;
      bool cancelled = false;
      bool timed_out = false;
      bool guidance_pending = false;
      for (;;) {
        // Same read-gen-then-check order as waitAll (see there).
        const uint64_t gen = subagent_gen_.load();
        {
          std::lock_guard<std::recursive_mutex> host_lock(lock());
          const SubagentRecord* rec = subagents_.find(id);
          if (rec && rec->status != SubagentStatus::kRunning) {
            summary = rec->summary;
            failed = rec->failed;
            done = true;
          }
          std::map<std::string, SteeringQueue>::iterator sit = steering_.find(sid);
          if (sit != steering_.end() && !sit->second.empty()) guidance_pending = true;
        }
        if (done) break;
        if (cancel_flag && cancel_flag()) {
          // The parent turn was stopped while this step was blocking: cancel
          // the subagent instead of leaving the tool wait pinned to it.
          subagent_cancel(id);
          cancelled = true;
          break;
        }
        int64_t slice = kPollMs;
        if (timeout > 0) {
          const int64_t left = timeout - waited;
          if (left <= 0) {
            timed_out = true;
            break;
          }
          slice = left < kPollMs ? left : kPollMs;
        }
        // Bounded slice, not a busy sleep: the wait ends the moment this record
        // changes (notify_subagent_waiters) or the slice / timeout expires.
        const int64_t t0 = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        wait_for_subagent_change(gen, slice);
        const int64_t t1 = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        waited += (t1 - t0);
      }
      // NO `kind` IN THE RESULT.
      //
      // The preset name is an INTERNAL detail: it decides read-only vs writable
      // and which checklist behaviour applies. Returning it to the model made
      // it look like a parameter the model could set - and a model that sees
      // `kind: complete-step` in a result will try passing it back. The tool
      // layer already erases any caller-supplied `kind` for complete_step /
      // research_step; not echoing it closes the loop.
      Json res = Json{{"id", id},
                      {"status", cancelled ? "cancelled"
                                           : (failed ? "failed"
                                                     : (done ? "done" : "running"))}};
      if (failed) res["failed"] = true;
      if (!summary.empty()) res["summary"] = summary;
      if (!step.empty()) res["step"] = step;
      if (cancelled) res["cancelled"] = true;
      std::string note;
      if (timed_out) {
        // `running` alone reads like a normal spawn result, so an unfinished step
        // would be treated as done. Say what happened.
        res["timedOut"] = true;
        res["timeoutMs"] = timeout;
        res["stillRunning"] = true;
        note += "\u7b49\u5f85\u8d85\u65f6\uff1a\u8fd9\u4e00\u6b65\u8fd8\u5728\u540e\u53f0\u8fd0\u884c\uff0c\u6ca1\u6709\u5b8c\u6210\uff1b\u7528 subagent_waitall \u7ee7\u7eed\u7b49\u3002";
      }
      if (guidance_pending) {
        res["guidancePending"] = true;
        if (!note.empty()) note += "\n";
        note += "\u7528\u6237\u5728\u4f60\u7b49\u5f85\u65f6\u53d1\u4e86\u5f15\u5bfc\uff0c\u5b83\u4f1a\u5728\u672c\u8f6e\u4e0b\u4e00\u6b21\u6a21\u578b\u8c03\u7528\u65f6\u4e00\u8d77\u9001\u5230\uff1b\u5148\u5904\u7406\u5b83\u3002";
      }
      if (!note.empty()) res["note"] = note;
      if (out) *out = res;
      return FsResult::success(res);
    }
    Json res = Json{{"id", id}, {"status", "running"}};
    if (!step.empty()) res["step"] = step;
    if (out) *out = res;
    return FsResult::success(res);
  };
  ctx.subagent_op = [this, sid, cancel_flag, do_spawn](const Json& args,
                                                      Json* out) -> FsResult {
    std::string op = jsonutil::get<std::string>(args, "op", "");
    if (op == "research") {
      // The research fork. Its preset (`research`) inherits the session's full
      // tool set and permission - the read-only variant is `readonly-research`,
      // reached through subagent_spawn. It must never tick a checklist item:
      // the plan and the todo list belong to the caller.
      return do_spawn("research", "researchStep", args, /*force_wait=*/true, out);
    }
    if (op == "complete") {
      // Implementation work: writable, and it owns its checklist item.
      return do_spawn("complete-step", "completeStep", args, /*force_wait=*/false, out);
    }
    if (op == "spawn") {
      // The generic preset spawn. A kind IS meaningful here - that is the whole
      // point.
      //
      // The two INTERNAL presets are rejected: `complete-step` and `step` are
      // the agents behind complete_step / emit_steps, and those tools carry
      // guarantees (checklist ownership, wait semantics) that a raw spawn does
      // not. A model that could spawn them directly would get a subagent that
      // ticks a checklist item it never claimed, or one that looks like a
      // parallel worker but is not tracked by any graph.
      std::string kind = jsonutil::get<std::string>(args, "kind", "research");
      if (kind == "complete-step" || kind == "step") {
        return FsResult::error(
            ErrCode::kInvalidArg,
            "kind \"" + kind +
                "\" is internal to complete_step / emit_steps; use that tool, "
                "or pick local-research / readonly-research / research / explore");
      }
      // MANUAL MODE KEEPS ONLY THE READ-ONLY PRESET.
      //
      // build_context removes complete_step / emit_steps / research_step in
      // manual mode, but subagent_spawn is still there and its `kind` is a free
      // string: without this check the model could hand the write to a
      // background agent that has nobody to approve it. The same gate is
      // checked here rather than in the tool layer, because the tool layer does
      // not know the session's permission.
      const ContextInput env = seed_for(sid);
      if (env.permission == "approve" && !preset_read_only(kind)) {
        return FsResult::error(
            ErrCode::kPermissionDenied,
            "manual mode: only the read-only preset (readonly-research) may be "
            "spawned - a background agent has nobody to approve a write");
      }
      return do_spawn(kind, "main", args, /*force_wait=*/false, out);
    }
    if (op == "waitMany") {
      // Wait for a BATCH of subagents that were spawned together.
      //
      // The model routinely emits several independent `complete_step` calls in
      // one reply ("these four steps do not depend on each other"). Spawning
      // them one at a time with wait=true made that a serial chain: each call
      // blocked for its whole subagent before the next one even started. The
      // batch is spawned first (wait=false) and joined here, so N steps take
      // max(step) instead of sum(step).
      std::vector<std::string> ids;
      if (args.contains("ids") && args["ids"].is_array()) {
        for (auto& v : args["ids"]) {
          if (v.is_string()) ids.push_back(v.get<std::string>());
        }
      }
      const int64_t timeout = jsonutil::get_int(args, "timeoutMs", 0);
      const int64_t kPollMs = 50;
      int64_t waited = 0;
      std::vector<Json> results(ids.size(), Json::object());
      // Same contract as do_spawn / waitAll: only completion, cancellation and
      // timeout end this wait. A steer that arrives meanwhile is reported
      // (`guidancePending`) instead of cutting the batch short - returning early
      // made the parent read a still-running batch as finished and re-issue it.
      bool guidance_pending = false;
      bool cancelled_wait = false;
      bool timed_out = false;
      for (;;) {
        bool all_done = true;
        {
          std::lock_guard<std::recursive_mutex> host_lock(lock());
          for (size_t i = 0; i < ids.size(); ++i) {
            const SubagentRecord* rec = subagents_.find(ids[i]);
            if (rec && rec->status != SubagentStatus::kRunning) {
              results[i] = Json{{"id", ids[i]},
                                {"status", rec->failed ? "failed" : "done"}};
              if (rec->failed) results[i]["failed"] = true;
              if (!rec->summary.empty()) results[i]["summary"] = rec->summary;
            } else {
              all_done = false;
            }
          }
          std::map<std::string, SteeringQueue>::iterator sit = steering_.find(sid);
          if (sit != steering_.end() && !sit->second.empty()) guidance_pending = true;
        }
        if (all_done) break;
        if (cancel_flag && cancel_flag()) {
          for (size_t i = 0; i < ids.size(); ++i) subagent_cancel(ids[i]);
          cancelled_wait = true;
          break;
        }
        if (timeout > 0 && waited >= timeout) {
          timed_out = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kPollMs));
        waited += kPollMs;
      }
      int still_running = 0;
      for (size_t i = 0; i < results.size(); ++i) {
        if (results[i].empty()) {
          results[i] = Json{{"id", ids[i]}, {"status", "running"}};
          ++still_running;
        }
      }
      Json res = Json{{"results", Json::array()}};
      for (size_t i = 0; i < results.size(); ++i) res["results"].push_back(results[i]);
      if (still_running > 0) res["stillRunning"] = still_running;
      if (cancelled_wait) res["cancelled"] = true;
      std::string note;
      if (timed_out) {
        res["timedOut"] = true;
        res["timeoutMs"] = timeout;
        note += "\u7b49\u5f85\u8d85\u65f6\uff1a\u8fd8\u6709\u6b65\u9aa4\u5728\u540e\u53f0\u8fd0\u884c\uff0c\u4e0d\u8981\u5f53\u5b83\u4eec\u5df2\u7ecf\u5b8c\u6210\u3002";
      }
      if (guidance_pending) {
        res["guidancePending"] = true;
        if (!note.empty()) note += "\n";
        note += "\u7528\u6237\u5728\u4f60\u7b49\u5f85\u65f6\u53d1\u4e86\u5f15\u5bfc\uff0c\u5b83\u4f1a\u5728\u672c\u8f6e\u4e0b\u4e00\u6b21\u6a21\u578b\u8c03\u7528\u65f6\u4e00\u8d77\u9001\u5230\uff1b\u5148\u5904\u7406\u5b83\u3002";
      }
      if (!note.empty()) res["note"] = note;
      if (out) *out = res;
      return FsResult::success(res);
    }
    if (op == "emitSteps") {
      // PARALLEL DELEGATION.
      //
      // The model hands over the whole checklist as a dependency graph
      // ({todoId: [depId...]}, the SAME shape as the todo `deps` field). We
      // solve it, launch a normal subagent per todo (in waves, so a step whose
      // dependencies are not done yet waits), then wait for all of them.
      //
      // Only the ids present in the map are emitted: a todo added while this
      // runs is not a key, so a running graph is stable.
      //
      // emit_steps is NOT a parallel complete_step: complete_step is the special
      // one (it behaves like the main agent and shows inline). These are plain
      // subagents, so their work stays in the side panel.
      Json deps = args.contains("deps") && args["deps"].is_object()
                      ? args["deps"] : Json::object();
      if (deps.empty()) {
        return FsResult::error(ErrCode::kInvalidArg,
                               "deps must map todoId -> [dependency ids]");
      }
      // Build the TodoItem list the solver consumes, using the todo texts when
      // we have them so a subagent's task is the real task description.
      preload_todos(sid);  // file IO, outside the lock
      std::vector<TodoItem> items;
      {
        std::lock_guard<std::recursive_mutex> host_lock(lock());
        std::vector<TodoItem> all = todos_.list(sid);
        for (Json::const_iterator it = deps.begin(); it != deps.end(); ++it) {
          TodoItem t;
          t.id = std::atoi(it.key().c_str());
          if (t.id <= 0) continue;
          for (size_t k = 0; k < all.size(); ++k) {
            if (all[k].id == t.id) { t.task = all[k].task; break; }
          }
          if (it.value().is_array()) {
            for (size_t k = 0; k < it.value().size(); ++k) {
              if (it.value()[k].is_number()) {
                t.deps.push_back(static_cast<int>(it.value()[k].get<int64_t>()));
              }
            }
          }
          items.push_back(t);
        }
      }
      if (items.empty()) {
        return FsResult::error(ErrCode::kInvalidArg, "no valid todo ids in deps");
      }
      TodoGraph g = solve_todo_graph(items);
      if (!g.ok()) {
        Json err = Json{{"ok", false}, {"error", "todo dependency graph is invalid"}};
        if (!g.cycle.empty()) err["cycle"] = g.cycle;
        if (!g.unknown_deps.empty()) err["unknownDeps"] = g.unknown_deps;
        err["hint"] = "fix the deps map (a cycle or a non-existent id) and retry";
        return FsResult::error(ErrCode::kInvalidArg, err.dump());
      }
      // The role model is resolved INSIDE subagent_spawn from settings
      // (model.role.emitSteps, empty = session model) before the driver thread
      // starts, so the driver only carries the role name, never a host member.
      const int64_t timeout = jsonutil::get_int(args, "timeoutMs", 0);
      std::map<int, std::string> task_of;
      for (size_t i = 0; i < items.size(); ++i) task_of[items[i].id] = items[i].task;
      // ---- LAUNCH AND RETURN ------------------------------------------------
      //
      // emit_steps used to do the whole graph INSIDE the tool call: launch a
      // wave, block until it finished, launch the next, then block again. That
      // made one tool call last as long as the entire plan, so the model could
      // not react to anything until every step was over - and the UI had no
      // moment where it could show "these N agents are running now".
      //
      // Now the graph is driven by a background thread: the first wave is
      // launched HERE (so the subagents exist and appear nested in the panel the
      // moment the tool returns), and the remaining waves are launched by the
      // driver as their dependencies finish. The tool returns immediately with
      // the ids it started; the model then calls `subagent_waitall` to collect
      // the summaries.
      std::map<int, std::string> sub_of;   // todo id -> subagent id
      std::set<int> launched;
      std::vector<Json> results;
      // The MODEL's call that asked for this graph: every worker is a child of
      // that one tool row in the work log. It was dropped here, so the workers
      // had no parentCallId and emit_steps never nested anything.
      const std::string call_id = jsonutil::get<std::string>(args, "callId", "");
      auto launch_ready = [&](bool first_only) -> int {
        std::vector<int> wave;
        for (size_t i = 0; i < items.size(); ++i) {
          const int id = items[i].id;
          if (launched.count(id)) continue;
          bool ready = true;
          for (size_t k = 0; k < items[i].deps.size(); ++k) {
            std::map<int, std::string>::const_iterator sit =
                sub_of.find(items[i].deps[k]);
            if (sit == sub_of.end()) { ready = false; break; }
            std::lock_guard<std::recursive_mutex> host_lock(lock());
            const SubagentRecord* rec = subagents_.find(sit->second);
            if (!rec || rec->status == SubagentStatus::kRunning) { ready = false; break; }
          }
          if (ready) wave.push_back(id);
        }
        for (size_t i = 0; i < wave.size(); ++i) {
          const int todo_id = wave[i];
          const std::string task = task_of[todo_id].empty()
              ? ("Complete todo #" + std::to_string(todo_id))
              : task_of[todo_id];
          std::string sub_id;
          // `step` is a NORMAL subagent with the full tool set (it is
          // implementation work, not research). It is NOT `complete-step`: that
          // preset is the inline one the main agent uses one at a time, and
          // calling it `research` here was wrong in the other direction - the
          // panel showed "research" for work that edits files.
          FsResult sr = subagent_spawn(
              sid, "step", task, std::string(), 1, timeout, &sub_id,
              Json{{"step", task}, {"todoId", todo_id}, {"callId", call_id}},
              "emitSteps");
          if (!sr.ok()) {
            results.push_back(Json{{"todoId", todo_id},
                                   {"status", "failed"},
                                   {"error", sr.message}});
            launched.insert(todo_id);
            continue;
          }
          {
            std::lock_guard<std::recursive_mutex> host_lock(lock());
            subagent_steps_[sub_id] = Json{{"step", task}, {"todoId", todo_id}};
          }
          sub_of[todo_id] = sub_id;
          launched.insert(todo_id);
        }
        return static_cast<int>(wave.size());
      };
      launch_ready(true);
      // The rest of the graph runs on its own thread. It is NOT a subagent
      // thread (g_in_subagent_thread stays false), so its own spawns are reaped
      // normally.
      std::vector<Json> started;
      {
        std::lock_guard<std::recursive_mutex> host_lock(lock());
        for (std::map<int, std::string>::const_iterator it = sub_of.begin();
             it != sub_of.end(); ++it) {
          started.push_back(Json{{"todoId", it->first}, {"id", it->second},
                                 {"task", task_of[it->first]}});
        }
      }
      {
        std::lock_guard<std::mutex> lk(step_driver_mu_);
        step_drivers_.push_back(std::thread([this, items, task_of, timeout,
                                            sid, launched, sub_of, call_id]() mutable {
          for (;;) {
            if (shutting_down_.load()) return;
            bool any_running = false;
            bool all_launched = true;
            {
              std::lock_guard<std::recursive_mutex> host_lock(lock());
              for (size_t i = 0; i < items.size(); ++i) {
                if (!launched.count(items[i].id)) { all_launched = false; continue; }
              }
              for (std::map<int, std::string>::const_iterator it = sub_of.begin();
                   it != sub_of.end(); ++it) {
                const SubagentRecord* rec = subagents_.find(it->second);
                if (rec && rec->status == SubagentStatus::kRunning) any_running = true;
              }
            }
            if (all_launched && !any_running) return;
            // Launch whatever became ready once something finished.
            if (!any_running) {
              std::vector<int> wave;
              for (size_t i = 0; i < items.size(); ++i) {
                const int id = items[i].id;
                if (launched.count(id)) continue;
                bool ready = true;
                for (size_t k = 0; k < items[i].deps.size(); ++k) {
                  std::map<int, std::string>::const_iterator sit =
                      sub_of.find(items[i].deps[k]);
                  if (sit == sub_of.end()) { ready = false; break; }
                  std::lock_guard<std::recursive_mutex> host_lock(lock());
                  const SubagentRecord* rec = subagents_.find(sit->second);
                  if (!rec || rec->status == SubagentStatus::kRunning) { ready = false; break; }
                }
                if (ready) wave.push_back(id);
              }
              for (size_t i = 0; i < wave.size(); ++i) {
                const int todo_id = wave[i];
                const std::string task = task_of[todo_id].empty()
                    ? ("Complete todo #" + std::to_string(todo_id))
                    : task_of[todo_id];
                std::string sub_id;
                FsResult sr = subagent_spawn(
                    sid, "step", task, std::string(), 1, timeout, &sub_id,
                    Json{{"step", task}, {"todoId", todo_id}, {"callId", call_id}},
                    "emitSteps");
                if (!sr.ok()) { launched.insert(todo_id); continue; }
                {
                  std::lock_guard<std::recursive_mutex> host_lock(lock());
                  subagent_steps_[sub_id] = Json{{"step", task}, {"todoId", todo_id}};
                }
                sub_of[todo_id] = sub_id;
                launched.insert(todo_id);
              }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
          }
        }));
      }
      Json res = Json{{"emitted", static_cast<int64_t>(launched.size())},
                      {"started", started},
                      {"note", "steps are running; call subagent_waitall to collect "
                               "their summaries"}};
      if (out) *out = res;
      return FsResult::success(res);
    }
    if (op == "waitAll") {
      // Wait for EVERY subagent still running for this session.
      //
      // ENDS ON COMPLETION, CANCELLATION OR TIMEOUT ONLY.
      //
      // A steer used to break this wait with `interrupted:true`. From the model's
      // side that reads like "the work stopped", so a still-running wave was
      // treated as finished and the steps got re-issued - while the subagents kept
      // running and their real summaries were never collected. The guidance is
      // consumed by the NEXT model call anyway, so the wait reports it
      // (`guidancePending`) and keeps going.
      const int64_t timeout = jsonutil::get_int(args, "timeoutMs", 0);
      int64_t waited = 0;
      bool guidance_pending = false;
      bool cancelled_wait = false;
      bool timed_out = false;
      for (;;) {
        // READ THE GENERATION FIRST, THEN CHECK.
        //
        // Order matters: a completion that lands between "I looked" and "I
        // sleep" would be lost if we read the counter after checking (the
        // notify would fire while nobody waited, and the predicate's later
        // re-check would already have a stale gen). Reading it before the
        // locked check guarantees any change after the check bumps a number we
        // are not matching yet, so wait() returns immediately.
        const uint64_t gen = subagent_gen_.load();
        bool any_running = false;
        {
          std::lock_guard<std::recursive_mutex> host_lock(lock());
          for (auto& r : subagents_.list_for_sid(sid)) {
            if (r.status == SubagentStatus::kRunning) {
              any_running = true;
              break;
            }
          }
          std::map<std::string, SteeringQueue>::iterator sit = steering_.find(sid);
          if (sit != steering_.end() && !sit->second.empty()) guidance_pending = true;
        }
        if (!any_running) break;
        if (cancel_flag && cancel_flag()) {
          cancelled_wait = true;
          break;
        }
        int64_t slice = 0;
        if (timeout > 0) {
          const int64_t left = timeout - waited;
          if (left <= 0) {
            timed_out = true;
            break;
          }
          // Never sleep past the deadline; wake early on any record change.
          slice = left < 500 ? left : 500;
        }
        const int64_t t0 = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        wait_for_subagent_change(gen, slice);
        const int64_t t1 = static_cast<int64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        waited += (t1 - t0);
      }
      std::string note;
      if (timed_out) note += "\u7b49\u5f85\u8d85\u65f6\uff1a\u8fd8\u6709\u5b50\u4ee3\u7406\u5728\u8fd0\u884c\uff0c\u4e0d\u8981\u5f53\u5b83\u4eec\u5df2\u7ecf\u5b8c\u6210\uff1b\u7a0d\u540e\u518d\u8c03 subagent_waitall\u3002";
      if (guidance_pending) {
        if (!note.empty()) note += "\n";
        note += "\u7528\u6237\u5728\u4f60\u7b49\u5f85\u65f6\u53d1\u4e86\u5f15\u5bfc\uff0c\u5b83\u4f1a\u5728\u672c\u8f6e\u4e0b\u4e00\u6b21\u6a21\u578b\u8c03\u7528\u65f6\u4e00\u8d77\u9001\u5230\uff1b\u5148\u5904\u7406\u5b83\u3002";
      }
      std::lock_guard<std::recursive_mutex> host_lock(lock());
      Json res = Json{{"results", Json::array()}};
      int still_running = 0;
      for (auto& r : subagents_.list_for_sid(sid)) {
        Json row = Json{{"id", r.id}, {"todoId", 0},
                        {"status", r.failed ? "failed"
                                            : (r.status == SubagentStatus::kRunning
                                                   ? "running" : "done")}};
        if (r.failed) row["failed"] = true;
        if (r.status == SubagentStatus::kRunning) ++still_running;
        if (!r.summary.empty()) row["summary"] = r.summary;
        std::map<std::string, Json>::const_iterator sit = subagent_steps_.find(r.id);
        if (sit != subagent_steps_.end()) {
          row["todoId"] = jsonutil::get_int(sit->second, "todoId", 0);
        }
        res["results"].push_back(row);
      }
      if (still_running > 0) res["stillRunning"] = still_running;
      if (cancelled_wait) res["cancelled"] = true;
      if (timed_out) {
        res["timedOut"] = true;
        res["timeoutMs"] = timeout;
      }
      if (guidance_pending) res["guidancePending"] = true;
      if (!note.empty()) res["note"] = note;
      if (out) *out = res;
      return FsResult::success(res);
    }
    if (op == "list") {
      FsResult r = subagent_list(sid);
      if (out) *out = r.data;
      return r;
    }
    std::string id = jsonutil::get<std::string>(args, "id", "");
    if (op == "cancel") return subagent_cancel(id);
    if (op == "steer") {
      // Who is speaking? `g_in_subagent_thread` is true when the caller is a
      // subagent (it can steer a sibling); otherwise the main agent is steering.
      std::string from = g_in_subagent_thread ? ("sub:" + sid) : std::string("main");
      return subagent_steer(id, jsonutil::get<std::string>(args, "text", ""), from);
    }
    if (op == "followUp") {
      // A finished subagent can be continued in its own context. `steer` refuses
      // it (nothing is running), so this is the path the model uses to say
      // "now also do X there" without spawning an unrelated second agent.
      FsResult r = subagent_follow_up(id, jsonutil::get<std::string>(args, "text", ""));
      if (out && r.ok()) *out = r.data;
      return r;
    }
    return FsResult::error(ErrCode::kInvalidArg, "unknown subagent op: " + op);
  };
  ctx.workflow_op = [this, sid](const Json& args, Json* out) -> FsResult {
    std::string op = jsonutil::get<std::string>(args, "op", "");
    if (!deps_.workflow_op) {
      return FsResult::error(ErrCode::kNotSupported, "workflow store not wired");
    }
    Json req = args;
    req["sid"] = sid;
    return deps_.workflow_op(req, out);
  };
  return ctx;
}

// 进程（todo）操作：owner 为会话 sid 或子代理 id（addon2：子代理独立进程树）
//
// STATE UNDER THE LOCK, DISK AND EVENTS OUTSIDE IT.
//
// Every op used to run save_todos() (a file write) and emit() while holding the
// host lock - the host lock. A checklist tweak therefore blocked
// every other session's interrupt / loopState / steering for the duration of a
// disk write, and the UI froze on "请求中". The mutation is O(n) in memory; the
// persistence and the broadcast are not, so they moved out.
FsResult AgentHost::todo_op(const std::string& owner, const Json& args) {
  // The saved list is read once per owner, and that read is file IO: do it
  // before taking the lock.
  preload_todos(owner);
  FsResult out = FsResult::success();
  bool changed = false;  // the persisted list changed -> save + broadcast
  bool cleared = false;  // the list is gone -> broadcast an empty list
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    std::string op = jsonutil::get<std::string>(args, "op", "");
    int64_t now = deps_.clock ? deps_.clock->now_ms() : 0;
    if (op == "add") {
      std::vector<std::string> tasks;
      std::string single = jsonutil::get<std::string>(args, "task", "");
      if (!single.empty()) tasks.push_back(single);
      if (args.contains("tasks") && args["tasks"].is_array()) {
        for (auto& t : args["tasks"]) {
          if (t.is_string() && !t.get<std::string>().empty()) {
            tasks.push_back(t.get<std::string>());
          }
        }
      }
      if (tasks.empty()) return FsResult::error(ErrCode::kInvalidArg, "empty task");
      // Dependencies (ids of earlier items). Empty = start immediately. A batch
      // add shares the same dependency list; per-item deps go through a separate
      // call when the graph is more than "all of these wait for that one".
      std::vector<int> deps;
      if (args.contains("deps") && args["deps"].is_array()) {
        for (auto& d : args["deps"]) {
          if (d.is_number()) deps.push_back(static_cast<int>(d.get<int64_t>()));
        }
      }
      Json ids = Json::array();
      for (size_t i = 0; i < tasks.size(); ++i) {
        ids.push_back(todos_.add(owner, tasks[i], deps));
      }
      // A checklist does NOT touch the plan: they are different layers now. The
      // plan is the document that says what the whole job is; the list is this
      // round's tasks derived from it. (Batch 49 cleared the plan here, which was
      // the "same thing, newer wins" confusion - the user rejected it.)
      changed = true;
      // Compact result: the full list was already returned by every add and ate
      // the context. The model can call todo_list when it actually needs the text.
      Json res = Json{{"ids", ids},
                      {"added", static_cast<int64_t>(ids.size())},
                      {"pending", todos_.pending_count(owner)},
                      {"total", static_cast<int64_t>(todos_.to_json(owner).size())}};
      // Backward-compatible single-id field for direct callers and older tests.
      if (ids.size() > 0) res["id"] = ids[0];
      out = FsResult::success(res);
    } else if (op == "list") {
      out = FsResult::success(
          Json{{"items", todos_.to_json(owner)}, {"pending", todos_.pending_count(owner)}});
    } else if (op == "check") {
      int id = static_cast<int>(jsonutil::get_int(args, "id", 0));
      bool done = jsonutil::get<bool>(args, "done", true);
      if (!todos_.check(owner, id, done, now)) {
        // An OLD id (the list was cleared/erased) is a state, not an error: the
        // model gets done/pending/dismissed instead of "todo item not found".
        std::string last;
        if (todos_.last_status(owner, id, &last)) {
          out = FsResult::success(Json{{"id", id},
                                       {"status", last},
                                       {"done", last == "done"},
                                       {"pending", todos_.pending_count(owner)},
                                       {"total",
                                        static_cast<int64_t>(todos_.to_json(owner).size())}});
        } else {
          out = FsResult::error(ErrCode::kNotFound, "todo item not found");
        }
      } else {
        // A completed list STAYS: the backend keeps the task list for the whole
        // task, and the next round starts from it (all-done is still useful
        // context and the user can see what was done). Only `erase`/`clear`
        // remove it.
        changed = true;
        out = FsResult::success(Json{{"id", id},
                                     {"status", done ? "done" : "pending"},
                                     {"done", done},
                                     {"pending", todos_.pending_count(owner)},
                                     {"total",
                                      static_cast<int64_t>(todos_.to_json(owner).size())}});
      }
    } else if (op == "erase") {
      int id = static_cast<int>(jsonutil::get_int(args, "id", 0));
      if (!todos_.erase(owner, id)) {
        out = FsResult::error(ErrCode::kNotFound, "todo item not found");
      } else {
        // Erasing changes the list too - without the event the panel kept
        // showing the removed row until something else refreshed it.
        changed = true;
        out = FsResult::success(Json{{"removed", id},
                                     {"pending", todos_.pending_count(owner)},
                                     {"total",
                                      static_cast<int64_t>(todos_.to_json(owner).size())}});
      }
    } else if (op == "clear") {
      int dismissed = todos_.pending_count(owner);  // unfinished = dismissed
      todos_.clear(owner);
      changed = true;
      cleared = true;
      out = FsResult::success(Json{{"pending", 0}, {"total", 0},
                                   {"dismissed", dismissed}});
    } else {
      out = FsResult::error(ErrCode::kInvalidArg, "unknown todo op: " + op);
    }
  }
  if (changed) {
    // Snapshot under the lock, persist and broadcast without it.
    Json items = Json::array();
    {
      std::lock_guard<std::recursive_mutex> host_lock(lock());
      items = todos_.to_json(owner);
    }
    if (deps_.todo_save) deps_.todo_save(owner, items);
    emit("todo.updated", Json{{"owner", owner}, {"items", cleared ? Json::array() : items}});
  }
  return out;
}

void AgentHost::preload_todos(const std::string& owner) {
  if (owner.empty()) return;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    if (todos_hydrated_.count(owner)) return;
    // Mark first: an owner with no saved list must not re-read on every call,
    // and two threads must not both read the same file.
    todos_hydrated_.insert(owner);
  }
  if (!deps_.todo_load) return;
  Json items = deps_.todo_load(owner);  // file IO, deliberately unlocked
  if (!items.is_array() || items.empty()) return;
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  todos_.restore(owner, items);
}

void AgentHost::save_todos(const std::string& owner) {
  if (deps_.todo_save) deps_.todo_save(owner, todos_.to_json(owner));
}

int AgentHost::todo_pending(const std::string& owner) const {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  return todos_.pending_count(owner);
}

FsResult AgentHost::request_compress(const std::string& sid) {
  // The flag is host state; the EVENT is a UI callback. Delivering it under the
  // lock blocked every other session on an arbitrary sink.
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    AgentLoop& loop = loop_for(sid, false);
    loop.request_compress();
  }
  emit("context.compressRequested", Json{{"sid", sid}});
  return FsResult::success();
}

FsResult AgentHost::compact_now(const std::string& sid, const std::string& hint) {
  AgentLoop* loop = nullptr;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    if (is_running(sid)) {
      return FsResult::error(ErrCode::kBusy,
                             "stop the running turn before compacting");
    }
    loop = &loop_for(sid, false);
    // Make the water-level inputs honest even for a session that has not run in
    // this process yet. force=true bypasses them, but the event still reports
    // useful numbers.
    if (deps_.last_prompt_tokens) {
      loop->set_last_prompt_tokens(deps_.last_prompt_tokens(sid));
    }
  }
  FsResult r = loop->compact_now(hint);
  if (r.ok()) {
    emit("context.compacted", Json{{"sid", sid}, {"by", "user"}});
  }
  return r;
}

FsResult AgentHost::context_status(const std::string& sid) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  int64_t limit = 0;
  int64_t prompt = 0;
  int pct = 0;
  int at = 80;
  auto it = loops_.find(sid);
  if (it != loops_.end() && it->second) {
    limit = it->second->context_limit;
    prompt = it->second->last_prompt_tokens();
  }
  if (deps_.setting) {
    Json v = deps_.setting("", "history.compressAtPct", Json(80));
    if (v.is_number()) at = static_cast<int>(v.get<int64_t>());
  }
  if (limit > 0 && prompt > 0) {
    pct = static_cast<int>(prompt * 100 / limit);
    if (pct < 0) pct = 0;
  }
  return FsResult::success(Json{{"sid", sid},
                                {"promptTokens", prompt},
                                {"contextLimit", limit},
                                {"pct", pct},
                                {"compressAtPct", at},
                                {"shouldCompress", at > 0 && pct >= at}});
}

FsResult AgentHost::send(const std::string& sid, const std::string& text,
                         const Json& attachments, bool auto_mode,
                         const std::string& permission,
                         const std::string& model,
                         const std::string& thinking,
                         const std::string& provider) {
  (void)attachments;
  // A turn in flight turns `session.send` into GUIDANCE for that turn. Doing
  // this in the caller (the UI's `turn_running` flag) was a race: a missed
  // turn.done made the UI think the old turn had ended, so it opened a new
  // conversation while the backend appended the text to the old one. Decide it
  // here, where the loop's real state lives.
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    std::map<std::string, std::unique_ptr<AgentLoop> >::iterator it = loops_.find(sid);
    if (it != loops_.end() && it->second) {
      // `turn_active()` is the authority, NOT `state()`.
      //
      // state() is only set to kPlanning inside run_turn_impl, which runs AFTER
      // this lock is released. A send arriving in that window saw kIdle and
      // started a SECOND turn on the same loop: two threads owning state_, live_
      // and the transcript. The UI showed a spinner while neither made progress -
      // the "一轮后空转：发送了显示在跑但实际上不动" report. turn_active_ is
      // claimed under this very lock before the turn is dispatched, so the
      // window is gone.
      //
      // A parked loop (ask / permission gate, or a suspend) is NOT busy: run_loop
      // has returned, so nothing would ever drain a queued item. Those sends
      // resume the turn instead (see AgentLoop::send / continue_task).
      bool busy = it->second->turn_active() && !it->second->parked();
      if (busy) {
        FsResult q = steering_push(sid, "round-end", text);
        q.data["queued"] = true;
        q.data["mode"] = "guidance";
        return q;
      }
    }
  }
  // A new user message is also a chance to RECONNECT subagents that died on a
  // transport failure while nobody was watching. continue_task did this, send
  // did not - so "继续" after a dropped connection restarted nothing.
  restart_failed_subagents(sid);
  // Setup under the lock (loop lookup, turn claim), then RELEASE it.
  //
  // The expensive part of a send is `build_context`: it reads the session file,
  // the project instructions and the git summary (THREE child processes). It used
  // to run INSIDE this lock, so every other request - `model.allEnabled`,
  // `session.turns`, a panel load, another session's send - queued behind it.
  // That is the "模型列表要等极为夸张的延迟" and "必须等很久才能碰巧开始一轮" the
  // user reported, and it got worse with more instances because they all append
  // to the same usage log that the water level used to re-read per send.
  //
  // The claim is what must be atomic, not the context build: it is claimed here,
  // under the lock, so a concurrent send sees a turn in flight and queues as
  // guidance instead of starting a second turn on the same loop.
  AgentLoop* loop = nullptr;
  bool was_parked = false;
  // Declared OUTSIDE the lock block: the claim is released when THIS function
  // returns, not when the lock scope ends. See TurnClaim at the top of the file.
  TurnClaim claim;
  // Creating the loop reads the session head from disk; it must not happen
  // under the host lock (see ensure_loop).
  loop = ensure_loop(sid, auto_mode, permission);
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    was_parked = loop->parked();
    if (!model.empty()) loop->set_model(model);
    // Always set it (empty clears): switching from a provider-qualified pick to a
    // plain one must not keep routing through the previous provider.
    loop->set_provider(provider);
    if (!thinking.empty()) loop->set_thinking(thinking);
    loop->set_permission(permission);
    loop->set_auto_mode(auto_mode);
    loop->set_thinking_lang(thinking_lang_);
    // 过拟合检测 is intentionally not enabled: the option was removed (it was
    // never a real behavior and its hint fought auto-continue). A legacy
    // session.overfitEnabled value is ignored.
    loop->set_overfit_enabled(false);
    if (thinking_lang_ == "auto") {
      // "auto" is not a language the model can be told to think in: resolve it
      // against the UI locale so the prompt either says a language or nothing.
      loop->set_thinking_lang("");
    }
    // The claim can FAIL: a turn claimed by another thread (a resume, a
    // continue) wins. In that case this send must become guidance, not a second
    // turn - which is exactly the "空转" symptom if it did not.
    if (!claim.try_claim(loop)) {
      FsResult q = steering_push(sid, "round-end", text);
      q.data["queued"] = true;
      q.data["mode"] = "guidance";
      return q;
    }
  }
  // ---- OUTSIDE the lock: the slow part ----
  // Rebuild the context on EVERY send. Model, permission, tool enablement,
  // project instructions and git state can all change between turns, and the
  // prefix has to describe the request that is about to go out.
  //
  // The model comes from the LOOP (set above), not from the previous context: on
  // a brand-new loop the context is still empty, so reading the model out of it
  // left `ctx.model` - and every subagent seeded from `session_ctx_` - with an
  // empty name. An empty name makes provider routing fall back to "the first
  // enabled connection", which is how a DeepSeek subagent ended up posted at an
  // Anthropic endpoint (403).
  ContextInput ctx = build_context(sid, auto_mode, permission, loop->model(),
                                   loop->context().thinking);
  ctx.provider = loop->provider();  // provider identity travels to subagents
  int64_t water = deps_.last_prompt_tokens ? deps_.last_prompt_tokens(sid) : 0;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    if (!ctx.cwd.empty()) loop->set_cwd(ctx.cwd);
    loop->set_context(ctx);
    {
      // Snapshot under its own mutex: seed_for reads it from spawn paths that do
      // NOT hold the host lock.
      std::lock_guard<std::mutex> sl(session_ctx_mu_);
      session_ctx_[sid] = ctx;  // subagents inherit this session's environment
    }
    // The compaction threshold is a SETTING. It used to be read once at loop
    // creation, so changing it did nothing until the app restarted.
    if (deps_.setting) {
      HistoryBuilder::Options hopts = loop->history_options();
      Json cp = deps_.setting(ctx.pid, "history.compressAtPct", Json(80));
      if (cp.is_number()) hopts.compress_at_pct = static_cast<int>(cp.get<int64_t>());
      loop->set_history_options(hopts);
    }
    if (deps_.context_limit) {
      loop->context_limit = deps_.context_limit(ctx.provider, ctx.model);
    }
    // The water level is the LAST request's prompt tokens.
    loop->set_last_prompt_tokens(water);
    loop->set_tools(ctx.tools);
  }
  if (was_parked) {
    // Resuming a parked task carries the queued guidance: the user wrote it
    // while suspended and expects it on continue.
    std::string queued;
    {
      std::lock_guard<std::recursive_mutex> host_lock(lock());
      queued = steering_[sid].drain_all('\n');
    }
    std::string combined = queued;
    if (!text.empty()) {
      if (!combined.empty()) combined += "\n";
      combined += text;
    }
    return loop->continue_task(combined);
  }
  return loop->send(text);
}

FsResult AgentHost::append(const std::string& sid, const std::string& text) {
  // Host-owned queue: the UI lists/edits/deletes the same items.
  return steering_push(sid, "round-end", text);
}

// addon2 任务健壮性：打断后续接（给原任务发引导，从断点续跑）
FsResult AgentHost::continue_task(const std::string& sid, const std::string& guidance,
                                  bool suppress_queue_once) {
  // Same rule as send(): look the loop up under the lock, then RUN the turn
  // outside it. Holding the host lock across a whole continuation blocked every
  // other call (todos_for, is_running, session.list enrichment) for its entire
  // duration - the UI then looked frozen and its checklist read stale.
  AgentLoop* loop = nullptr;
  TurnClaim claim;  // releases the claim when THIS function returns
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    auto it = loops_.find(sid);
    if (it == loops_.end()) {
      return FsResult::error(ErrCode::kNotFound, "no loop for session: " + sid);
    }
    loop = it->second.get();
    // Claim the loop BEFORE releasing the lock, exactly like send(). Without
    // this a continue issued while the previous turn was still winding down
    // started a second turn on the same loop.
    if (!claim.try_claim(loop)) {
      return FsResult::error(ErrCode::kBusy,
                             "a turn is already running; stop it first");
    }
  }
  // RESTART THE SUBAGENTS THAT DIED WHILE THIS SESSION WAS DOWN.
  //
  // A quota error or a relay drop ends every running subagent at once. When the
  // user continues, those agents are gone from the panel and nothing re-runs
  // them - the steps they were doing are silently lost. Restart them BEFORE the
  // turn starts so their results are waiting when it asks.
  //
  // Unlocked: this spawns threads and emits events, and continue_task itself
  // runs outside the lock.
  restart_failed_subagents(sid);
  return loop->continue_task(guidance, suppress_queue_once);
}

int AgentHost::restart_failed_subagents(const std::string& sid) {
  // Collect the transport-failed records under the lock, then restart outside.
  std::vector<std::string> ids;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    std::vector<SubagentRecord> recs = subagents_.list_for_sid(sid);
    for (size_t i = 0; i < recs.size(); ++i) {
      if (!recs[i].failed) continue;
      // Only transport-shaped failures: a compile error or a permission denial
      // would fail identically on a retry. The code is stored on the record
      // (error_code); the old check parsed "错误码 11/12" out of the summary,
      // which are kSubagentDepth/kCancelled now - it never matched network.
      const int code = recs[i].error_code;
      const std::string& s = recs[i].summary;
      const bool transport =
          code == static_cast<int>(ErrCode::kNetwork) ||
          code == static_cast<int>(ErrCode::kTimeout) ||
          code == static_cast<int>(ErrCode::kRemote) ||
          s.find("network") != std::string::npos ||
          s.find("timeout") != std::string::npos ||
          s.find("quota") != std::string::npos ||
          s.find("balance") != std::string::npos;
      if (!transport) continue;
      ids.push_back(recs[i].id);
    }
  }
  int restarted = 0;
  for (size_t i = 0; i < ids.size(); ++i) {
    // follow_up with the original task re-opens the record and seeds it with
    // its previous transcript, so the panel row continues instead of spawning
    // a second unrelated agent.
    std::string task;
    {
      std::lock_guard<std::recursive_mutex> host_lock(lock());
      const SubagentRecord* rec = subagents_.find(ids[i]);
      if (!rec) continue;
      task = rec->task;
    }
    if (task.empty()) continue;
    // Run on its own thread: follow_up blocks for a whole subagent loop, and
    // continue_task must not wait for it (the main turn is about to start).
    std::string id = ids[i];
    {
      std::lock_guard<std::mutex> lk(subagent_mu_);
      subagent_threads_.push_back(SubagentThread{id, std::thread([this, id, task]() {
        subagent_follow_up(id, task);
      })});
    }
    ++restarted;
  }
  if (restarted > 0) {
    emit("subagent.restarted", Json{{"sid", sid}, {"count", restarted}});
  }
  return restarted;
}

void AgentHost::set_session_model(const std::string& sid, const std::string& model,
                                  const std::string& provider) {
  if (model.empty()) return;
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  auto it = loops_.find(sid);
  if (it != loops_.end() && it->second) {
    it->second->set_model(model);
    it->second->set_provider(provider);
  }
}

void AgentHost::set_session_auto_mode(const std::string& sid, bool on) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  auto it = loops_.find(sid);
  if (it != loops_.end() && it->second) it->second->set_auto_mode(on);
}

// 工作偏好的改动：记一条待追加的备注，下一轮带一次。
//
// This is the append-only half of the preference feature. The setting itself is
// written by the UI (settings.set) and read by build_context on every send, so
// the SYSTEM PROMPT already carries the current value - but the running
// conversation was built with the OLD one, and rewriting the prefix would throw
// away the provider's prompt cache. A one-shot note tells the model what
// changed; the next compaction rebuilds the prompt from the settings and the
// note is no longer needed.
FsResult AgentHost::note_work_pref(const std::string& sid, const std::string& axis,
                                  const std::string& value) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  auto it = loops_.find(sid);
  if (it == loops_.end() || !it->second) {
    // No loop yet: the setting is already stored and the FIRST context built for
    // this session will read it, so nothing is lost.
    return FsResult::success(Json{{"applied", false}});
  }
  const bool zh = it->second->context().lang == ContextLang::kZh;
  std::string label;
  if (axis == "cadence") {
    label = value == "long" ? (zh ? "长时间执行" : "long run")
                             : (zh ? "及时汇报" : "report promptly");
  } else {
    label = value == "none" ? (zh ? "不用子代理" : "no subagents")
            : value == "parallel" ? (zh ? "并行高效完成" : "parallel")
                                   : (zh ? "一步步做" : "one step at a time");
  }
  std::string note = zh
      ? ("SYSTEM: 用户把工作偏好改变成为了「" + label + "」。从本轮开始按这个方式工作。")
      : ("SYSTEM: the user changed the work preference to \"" + label +
         "\". Work that way from this round on.");
  it->second->set_work_pref_note(note);
  return FsResult::success(Json{{"applied", true}, {"note", note}});
}

// 下一轮备注：自动模式下用户留给下一轮的输入。
//
// It is stored on the LOOP (not in the transcript) because it belongs to a round
// that has not started yet: the next `auto.next` consumes it and clears it, so a
// note never leaks into a second round. An empty note clears it.
FsResult AgentHost::set_next_round_note(const std::string& sid,
                                       const std::string& note) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  auto it = loops_.find(sid);
  if (it == loops_.end() || !it->second) {
    return FsResult::error(ErrCode::kNotFound, "no running loop for session");
  }
  it->second->set_next_round_note(note);
  return FsResult::success(Json{{"queued", !note.empty()}});
}
// addon2：子代理引导（子代理没有轮的概念，只需当前引导）
//
// `from` names the sender: the guide says a steer must be readable as coming
// from the main agent, another subagent, the user or the system, so the
// receiving agent can tell instructions apart from its own reasoning. Empty =
// the user (that is who the UI panel speaks for).
FsResult AgentHost::subagent_steer(const std::string& id, const std::string& text,
                                   const std::string& from) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  std::string prefix;
  if (from == "main") prefix = "Main Agent: ";
  else if (from == "system") prefix = "SYSTEM: ";
  else if (from.rfind("sub:", 0) == 0) {
    // A subagent speaking to a sibling. Its number is the session-scoped id, so
    // the receiver sees the same number the panel shows.
    std::string sid_of_from = from.substr(4);
    // The number is the id's number ("sub_3" -> "3"): there is no cross-session
    // design, so the session-scoped id IS the number the panel shows.
    if (sid_of_from.rfind("sub_", 0) == 0) sid_of_from = sid_of_from.substr(4);
    prefix = "Subagent #" + sid_of_from + ": ";
  } else prefix = "User: ";
  FsResult r = subagents_.steer(id, prefix + text);
  if (r.ok()) emit("subagent.steered", Json{{"id", id}, {"from", from}});
  return r;
}

// 权限门批准/拒绝（approve 档）
FsResult AgentHost::approve(const std::string& sid, bool yes) {
  // Approving runs the gated tool AND the rest of the round: approve() ends in
  // run_loop() (see AgentLoop::approve). Doing that under the host lock froze
  // every other session for the whole model round trip - the "中断后点继续，所有
  // 开着的会话一起卡死" report. Same rule as send()/continue_task()/resume().
  AgentLoop* loop = nullptr;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    auto it = loops_.find(sid);
    if (it == loops_.end() || !it->second) {
      return FsResult::error(ErrCode::kNotFound, "no loop for session: " + sid);
    }
    loop = it->second.get();
  }
  return loop->approve(yes);
}

FsResult AgentHost::suspend(const std::string& sid) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  auto it = loops_.find(sid);
  if (it == loops_.end()) return FsResult::success();
  it->second->suspend();
  return FsResult::success();
}

FsResult AgentHost::interrupt(const std::string& sid) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  auto it = loops_.find(sid);
  if (it == loops_.end()) return FsResult::success();
  it->second->interrupt();
  return FsResult::success();
}

void AgentHost::abort_all() {
  shutting_down_.store(true);
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  for (auto& kv : loops_) {
    if (kv.second) kv.second->interrupt();
  }
  // Subagent threads are not in loops_; their loops read shutting_down_ through
  // Options::external_cancel. Wake continuations use a main loop and are covered.
  //
  // Every blocked subagent wait re-checks shutting_down_ on wake, so they must
  // be woken here: a waiter asleep on the condition variable would otherwise
  // only notice the shutdown when its next timeout slice happened to expire.
  notify_subagent_waiters();
}

FsResult AgentHost::resume(const std::string& sid) {
  // Snapshot the loop under the lock, then RUN outside it: continuing a parked
  // turn is a whole model round trip, and holding the host lock across it is the
  // deadlock this design exists to prevent (see send()).
  AgentLoop* loop = nullptr;
  bool parked = false;
  TurnClaim claim;  // releases the claim when THIS function returns
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    auto it = loops_.find(sid);
    if (it == loops_.end()) return FsResult::success();
    loop = it->second.get();
    parked = loop->parked();
    // A request that has not parked yet only needs the flag cleared.
    if (!parked) {
      loop->resume();
      return FsResult::success();
    }
    // A parked resume is a whole turn: claim the loop under the lock first.
    if (!claim.try_claim(loop)) {
      return FsResult::error(ErrCode::kBusy,
                             "a turn is already running; stop it first");
    }
  }
  return loop->resume_task();
}

FsResult AgentHost::cancel_wake(const std::string& sid) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  // ONE source of truth: the WakeScheduler. AgentLoop used to keep a second,
  // never-set copy of the timer flags and emit its own wake.cancelled.
  wakes_.cancel(sid);
  emit("wake.cancelled", Json{{"sid", sid}});
  return FsResult::success();
}

FsResult AgentHost::tool_invoke(const std::string& sid, const std::string& name,
                                const Json& args, bool auto_mode,
                                const std::string& permission) {
  // 自动模式：ask 已从工具列表移除
  if (auto_mode && name == "ask") {
    return FsResult::error(ErrCode::kBusy, "ask not available in auto mode");
  }
  // Build the context under the lock, RUN the tool outside it.
  //
  // A `terminal_exec` can run for minutes. This used to hold the host lock for
  // the whole call, so one session running a command blocked every other
  // session's steering.list / provider.listProviders / loopState - which is
  // exactly what "引导发不出去 / 模型列表不加载 / 前后端像断连" looked like.
  ToolContext ctx;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    ctx = make_ctx(sid, auto_mode);
    ctx.permission = permission;
  }
  FsResult r = tools_.invoke(ctx, name, args);
  // 落库 tool 调用记录（由调用方拼 turn；此处发 tool.update 事件）
  emit("tool.update", Json{{"sid", sid}, {"name", name}, {"ok", r.ok()}});
  return r;
}

FsResult AgentHost::ask_answer(const std::string& sid, int ask_id,
                               const std::string& selection) {
  // Answering the LAST question resumes the turn: answer_ask ends in run_loop,
  // i.e. a whole model round trip. Holding the host lock across it blocked every
  // other session's requests for that whole time.
  AgentLoop* loop = nullptr;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    auto it = loops_.find(sid);
    if (it == loops_.end() || !it->second) {
      return FsResult::error(ErrCode::kNotFound, "no loop for session: " + sid);
    }
    loop = it->second.get();
  }
  return loop->answer_ask(ask_id, selection);
}

FsResult AgentHost::subagent_spawn(const std::string& sid, const std::string& kind,
                                   const std::string& task, const std::string& model,
                                   int depth, int64_t timeout_ms, std::string* out_id,
                                   const Json& extra, const std::string& role) {
  // Reap first: finished threads hold their stacks until joined, and the vector
  // below is appended to on every spawn.
  reap_subagent_threads();
  // WAIT FOR A SLOT OUTSIDE THE HOST LOCK, THEN CLAIM IT.
  //
  // `spawn()` waits when the parallel ceiling is reached. Doing that under the
  // host lock would block every other call (steering, loopState, panel loads) for
  // the whole wait - and the slot is freed by a completion thread that needs that
  // same lock, so it was a real deadlock, not just a stall.
  //
  // So the wait happens here, unlocked. spawn() is then called with
  // wait_for_slot=false: if another thread took the slot in between, it reports
  // kBusy and this loop goes back to waiting instead of sleeping under the lock.
  //
  // The deadline uses WALL time, not the injectable Clock: a test can hand us a
  // clock that never advances, which would make the deadline unreachable.
  const int64_t wait_ms = subagents_.options().spawn_wait_ms;
  // ROLE MODEL FIRST, THEN THE SESSION MODEL.
  //
  // The tool schema no longer has a `model` argument: a subagent's model is a
  // SETTING (model.role.main / completeStep / emitSteps), empty = inherit the
  // session model. An empty `model` used to travel all the way to provider
  // routing, which then substituted a hard-coded gpt-4o-mini on the first enabled
  // connection - so a subagent could silently run at a different vendor and model
  // than the session that asked for it. Resolve it here, where the parent's
  // environment is known, and record the EFFECTIVE model so the panel shows what
  // actually ran.
  const ContextInput env = seed_for(sid);
  std::string eff_model = model;
  // THE PROVIDER IS PART OF THE CHOICE. A role model picked in the settings /
  // picker stores only the model id, so the request went to the SESSION's
  // provider ("模型名称走选择的，供应商走主会话的"). Read the provider that was
  // stored next to the model, and only when the role model is actually in use.
  std::string eff_provider = env.provider;
  if (eff_model.empty() && deps_.setting) {
    const std::string mkey = role_model_key(role);
    Json rv = deps_.setting(env.pid, mkey, Json(""));
    if (rv.is_string()) eff_model = rv.get<std::string>();
    if (!eff_model.empty()) {
      Json pv = deps_.setting(env.pid, mkey + ".provider", Json(""));
      if (pv.is_string()) {
        const std::string p = pv.get<std::string>();
        if (!p.empty()) eff_provider = p;
      }
    }
  }
  if (eff_model.empty()) eff_model = env.model;
  const auto started = std::chrono::steady_clock::now();
  std::string id;
  for (;;) {
    bool slot_free = false;
    {
      std::lock_guard<std::recursive_mutex> host_lock(lock());
      slot_free = subagents_.running_count(sid) < subagents_.options().max_parallel;
    }
    if (slot_free) {
      std::lock_guard<std::recursive_mutex> host_lock(lock());
      FsResult r = subagents_.spawn(sid, kind, task, eff_model, "", depth, timeout_ms, &id,
                                    nullptr, /*wait_for_slot=*/false);
      if (r.ok()) break;
      if (r.code != ErrCode::kBusy) return r;
      // Lost the race for the slot: fall through and wait again.
    }
    if (wait_ms > 0) {
      const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - started)
                              .count();
      if (waited >= wait_ms) {
        return FsResult::error(ErrCode::kBusy,
                               "subagent parallel limit reached (waited " +
                                   std::to_string(wait_ms) + " ms)");
      }
    }
    if (shutting_down_.load()) {
      return FsResult::error(ErrCode::kCancelled, "shutting down");
    }
    // Wait for a slot to be RELEASED rather than re-checking every 20 ms.
    //
    // A slot frees when a subagent finishes, and that path notifies this
    // condition variable, so the spawn starts the moment a slot opens instead
    // of up to 20 ms later. The timeout bounds the wait so shutdown and the
    // caller's budget are still honoured.
    int64_t slice = 20;
    if (wait_ms > 0) {
      const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - started)
                              .count();
      const int64_t left = static_cast<int64_t>(wait_ms - waited);
      if (left > 0 && left < slice) slice = left;
    }
    std::unique_lock<std::mutex> lk(subagent_wait_mu_);
    // Re-check the generation INSIDE the wait so a release between the check
    // above and this call cannot be missed.
    const uint64_t gen = subagent_gen_.load();
    subagent_cv_.wait_for(lk, std::chrono::milliseconds(slice),
                          [this, gen]() { return subagent_gen_.load() != gen; });
  }
  if (out_id) *out_id = id;
  // Snapshot the parent's environment now: a subagent inherits the workspace,
  // model and permission - never the parent's CONVERSATION (that is the whole
  // point of delegating).
  //
  // `sid` is whoever is spawning: a session for the main agent, another AGENT id
  // for a nested spawn. seed_for resolves it to the environment of the nearest
  // ancestor that has one, so a nested agent inherits the session's model and
  // provider instead of falling through to gpt-4o-mini on the first enabled
  // connection.
  ContextInput seed = seed_for(sid);
  // Two different ids, and conflating them broke nested spawns:
  //   * `route` is the SESSION. Every event the UI receives is filed under it,
  //     and the record file lives under it.
  //   * `parent` is the spawnING agent: the session for a top-level spawn, the
  //     agent id for a nested one. That is what the panel draws as the tree.
  const std::string route = seed.sid.empty() ? sid : seed.sid;
  seed.sid = route;
  // The role's provider (when a role model was picked with one) travels with
  // the seed so the subagent's loop posts to the SAME provider as its model.
  if (!eff_provider.empty()) seed.provider = eff_provider;
  // `parentId` + `depth` travel with the event so the panel can draw the
  // nesting: a subagent spawned by a subagent has that agent as its parent.
  std::string parent_agent;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    const SubagentRecord* self = subagents_.find(id);
    if (self) parent_agent = self->parent_sid;
  }
  // A TOP-LEVEL spawn's parent_sid is the SESSION, not an agent. The UI turns
  // parentId into the key `sub:<id>`, and there is no such row for a session -
  // so the row was marked nested against a key that never resolves, which also
  // disqualified it from `by_call` and dropped every agent nested under it.
  // Agent ids are minted as `sub_<n>` (subagent.cpp:117), session ids as `s_`.
  if (parent_agent.rfind("sub_", 0) != 0) parent_agent.clear();
  // Emitted WITHOUT the host lock: deps_.event is the UI/event sink, and
  // delivering it under the lock made every spawn hold the mutex across an
  // arbitrary callback.
  emit("subagent.started", Json{{"sid", route}, {"id", id}, {"kind", kind},
                                {"task", task}, {"parentId", parent_agent},
                                {"depth", depth},
                                {"parentCallId",
                                 jsonutil::get<std::string>(extra, "callId", "")}});
  std::string parent = sid;   // the spawnING agent: session id, or an agent id
  std::string sub_id = id;
  std::string sub_kind = kind;
  std::string sub_task = task;
  std::string sub_model = eff_model;
  int sub_depth = depth;
  Json req = Json::object();
  req["id"] = id;
  req["kind"] = kind;
  req["task"] = task;
  req["model"] = eff_model;
  if (extra.is_object()) {
    for (auto it = extra.begin(); it != extra.end(); ++it) req[it.key()] = it.value();
  }
  // The thread is created WITHOUT holding subagent_mu_: its body takes that same
  // mutex early (to read its step record), so holding it across the spawn is a
  // race against the new thread's first lock acquisition.
  SubagentThread st;
  st.id = id;
  st.thread = std::thread([this, req, seed, parent, route, sub_id, sub_kind, sub_task,
                           sub_model, sub_depth]() mutable {
    g_in_subagent_thread = true;
    Json out = Json::object();
    FsResult rr = FsResult::success();
    // A THROW INSIDE A std::thread TERMINATES THE PROCESS. run_turn is guarded,
    // but a failure before/after it (context build, persistence) must still
    // produce a subagent.done and a failed step instead of a silent hang.
    //
    // RETRY THE TRANSPORT FAILURES. A subagent is UNATTENDED: nobody is there
    // to press 继续, and its failure ends the step (and in auto mode the whole
    // run). The provider layer already retries inside one model call, but a
    // failure that ESCAPES it (the loop gave up, a tool's network call died, a
    // transient 5xx that exhausted the budget) used to end the step on the
    // first occurrence. Re-running the whole step is the only recovery the
    // parent has, so do it here where the parent's intent is still known.
    //
    // Only TRANSPORT failures are retried: a permission denial, a bad argument
    // or an invalid preset will fail identically on every attempt, and retrying
    // them just burns the budget before reporting the same error.
    const int kSubagentRetries = 2;
    for (int attempt = 0;; ++attempt) {
      out = Json::object();
      try {
        rr = run_subagent(req, seed, &out);
      } catch (const std::exception& e) {
        rr = FsResult::error(ErrCode::kInternal,
                             std::string("subagent internal error: ") + e.what());
      } catch (...) {
        rr = FsResult::error(ErrCode::kInternal, "subagent internal error");
      }
      if (rr.ok()) break;
      const bool transport = subagent_transport_error(rr);
      if (!transport || attempt >= kSubagentRetries) break;
      // Cancelled by the user (or shutdown) while failing: do not retry.
      if (shutting_down_.load()) break;
      {
        std::lock_guard<std::recursive_mutex> host_lock(lock());
        const SubagentRecord* rec = subagents_.find(sub_id);
        if (rec && rec->status == SubagentStatus::kCancelled) break;
      }
      // RECONNECT, THEN CONTINUE: keep what the failed attempt already did.
      // Re-running from scratch threw away every completed tool call; the
      // retry now resumes the same conversation from its partial transcript.
      if (out.contains("full") && out["full"].is_object() &&
          out["full"].contains("transcript") &&
          out["full"]["transcript"].is_array() &&
          !out["full"]["transcript"].empty()) {
        req["priorTranscript"] = out["full"]["transcript"];
      }
      // Back off a little: an immediate retry against a relay that just
      // dropped the connection usually drops it again.
      std::this_thread::sleep_for(std::chrono::milliseconds(500 * (attempt + 1)));
    }
    // A FAILED STEP MUST TELL THE PARENT WHY, IN ITS OWN SUMMARY.
    //
    // The parent only ever sees `summary` - that is the whole contract of
    // delegating. A bare "subagent failed" left the main agent with no way to
    // tell "the relay dropped" (retryable, or worth reporting to the user as a
    // network problem) from "the code did not compile". The error code and
    // message are therefore part of the summary, not just of the record.
    std::string summary;
    // A run that finished WITHOUT A SUMMARY produced nothing for the parent:
    // the summary IS the deliverable of a delegation. It used to be replaced by
    // the placeholder text below and then treated as a success, so a subagent
    // that never answered still ticked its checklist item - the todo said done
    // while nothing had been done. An empty result is a failure.
    bool empty_result = false;
    if (rr.ok()) {
      summary = jsonutil::get<std::string>(out, "summary", "");
      // `noReport` is set by the runner when the agent finished without a final
      // report: such a run produced nothing for the parent, and the checklist
      // item it was asked to do must NOT be ticked.
      if (jsonutil::get<bool>(out, "noReport", false)) empty_result = true;
      if (summary.empty()) {
        empty_result = true;
        summary = "subagent finished without a summary";
      }
    } else {
      std::string why = rr.message.empty() ? std::string("unknown error") : rr.message;
      summary = "子代理失败（错误码 " + std::to_string(static_cast<int>(rr.code)) +
                "）：" + why +
                "\n这是这一步的结果，主代理需要知道它没有完成。";
    }
    const bool failed = !rr.ok() || empty_result;
    Json full = out.contains("full") ? out["full"] : Json::object();
    // The completion path mutates host state (subagent records, the step map) and
    // runs a todo_op, all of which the UI thread reads concurrently. Doing it
    // without the lock was a data race on std::map - it can corrupt the tree or
    // crash, and it is what made the freeze intermittent rather than every time.
    Json step_snapshot = Json::object();
    Json record_json = Json::object();
    {
      std::lock_guard<std::recursive_mutex> host_lock(lock());
      // A CANCELLED run is not a failure: it stopped because the user (or the
      // parent turn) asked it to, and its transcript is kept so the record can
      // be read and followed up. Marking it `failed` painted a red row for a
      // deliberate stop.
      const SubagentRecord* before = subagents_.find(sub_id);
      const bool cancelled =
          before && before->status == SubagentStatus::kCancelled;
      subagents_.complete_with_summary(sub_id, summary, full,
                                       failed && !cancelled,
                                       static_cast<int>(rr.code));
      // A waiter is blocked on this exact transition - wake it now. Doing this
      // inside the lock is safe: notify_subagent_waiters only bumps an atomic
      // and notifies, it never takes the host lock.
      notify_subagent_waiters();
      // Snapshot the finished record while holding the lock, then persist it
      // OUTSIDE the lock: this is file IO, and holding the host lock across it
      // would block every other agent call (the same rule that fixed the
      // follow-up deadlock).
      if (const SubagentRecord* rec = subagents_.find(sub_id)) {
        record_json = rec->to_json_full();
      }
      // A step subagent ticks its own checklist item: the model does not have to
      // remember to do it, and the progress bar cannot drift from reality.
      {
        std::lock_guard<std::mutex> l(subagent_mu_);
        auto it = subagent_steps_.find(sub_id);
        if (it != subagent_steps_.end()) {
          step_snapshot = it->second;
          subagent_steps_.erase(it);
        }
      }
    }
    // OUTSIDE the lock: todo_op persists the checklist (file write) and emits,
    // and this thread would otherwise still be holding the host lock while a
    // disk write and a UI callback run - which blocks every other session.
    int64_t todo_id = jsonutil::get_int(step_snapshot, "todoId", 0);
    // A FAILED step must NOT tick its checklist item: the item is not done.
    if (todo_id > 0 && !failed) {
      Json targs = Json{{"op", "check"}, {"id", todo_id}, {"done", true}};
      todo_op(parent, targs);
    }
    Json payload = Json{{"sid", route}, {"id", sub_id}, {"kind", sub_kind},
                        {"summary", summary}, {"task", sub_task},
                        {"parentId", parent},
                        {"status", failed ? "failed" : "done"}};
    if (failed) payload["failed"] = true;
    if (!step_snapshot.empty()) payload["step"] = step_snapshot;
    // Persist AFTER releasing the lock: this is file IO, and holding the host
    // lock across it would block every other agent call. Keyed by SESSION: the
    // record lives under the session that owns the tree, not under a parent
    // agent that may itself be a subagent.
    if (deps_.write_subagent && !record_json.empty()) {
      deps_.write_subagent(route, sub_id, record_json);
    }
    emit("subagent.done", payload);
  });
  {
    std::lock_guard<std::mutex> lock(subagent_mu_);
    subagent_threads_.push_back(std::move(st));
  }
  return FsResult::success(Json{{"id", id}});
}

// Run one subagent to completion on the calling (worker) thread.
//
// A subagent is a full agent loop with:
//   * its own context (role=subagent, the task, no session history),
//   * a restricted tool set (read-only presets cannot write at all),
//   * permission never higher than the parent's,
//   * no persistence: its transcript lives in the record, not in the session.
// The parent only ever sees `summary`, which is what keeps the main context
// small - the entire point of having subagents.
FsResult AgentHost::run_subagent(const Json& req, const ContextInput& seed, Json* out) {
  std::string id = jsonutil::get<std::string>(req, "id", "");
  std::string kind = jsonutil::get<std::string>(req, "kind", "research");
  std::string task = jsonutil::get<std::string>(req, "task", "");
  std::string model = jsonutil::get<std::string>(req, "model", "");
  int depth = static_cast<int>(jsonutil::get_int(req, "depth", 1));

  // TWO DESIGNS, NOT ONE.
  //
  //   * FORK (complete_step / research_step / step): the main agent itself
  //     continuing the main conversation in an isolated context. It replays the
  //     main transcript, has NO delegation tools and NO scheduling guide.
  //   * SUBAGENT (subagent_spawn presets): isolated, task-only, independent.
  const bool fork = subagent_kind_is_fork(kind);
  ContextInput ctx = seed;  // the parent's environment as the base
  ctx.role = fork ? "fork" : "subagent";
  ctx.subagent_kind = kind;
  ctx.subagent_task = task;
  ctx.subagent_step = jsonutil::get<std::string>(req, "step", "");
  // The latest research summary the host attached to a complete-step spawn
  // (see do_spawn). Assigned, not inherited: a fork must only see the summary
  // that was explicitly handed to THIS run.
  ctx.research_summary = jsonutil::get<std::string>(req, "research", "");
  // A subagent's events belong to the parent session (it has no session of its
  // own); seed.sid is the parent id.
  ctx.sid = seed.sid;
  ctx.auto_mode = true;  // a subagent runs to completion without user prompts
  ctx.allow_ask = false;
  ctx.allow_workflow = false;  // no nested pipelines
  ctx.allow_subagents = !fork;
  ctx.disabled_tools.push_back("ask");
  ctx.disabled_tools.push_back("auto_stop");  // only the parent may stop auto
  if (fork) {
    ctx.disabled_tools.push_back("subagent_spawn");
    ctx.disabled_tools.push_back("complete_step");
    ctx.disabled_tools.push_back("research_step");
    ctx.disabled_tools.push_back("emit_steps");
  }
  ctx.model = model.empty() ? seed.model : model;
  if (ctx.cwd.empty()) ctx.cwd = seed.cwd;

  bool read_only = preset_read_only(kind);
  Json tools = Json::array();
  for (auto& t : tools_.neutral_defs()) {
    std::string n = jsonutil::get<std::string>(t, "name", "");
    if (read_only && !read_only_tool(n)) continue;
    if (n == "ask") continue;
    if (n == "auto_stop") continue;  // parent-level brake only
    if (fork) {
      // A fork does the work itself: no delegation, no second pipeline, and no
      // checklist/plan of its own (those belong to the main session).
      if (is_delegation_tool_name(n)) continue;
      if (n == "workflow_plan" || n == "workflow_list") continue;
      if (n == "wake_schedule" || n == "wake_cancel" || n == "wake_list") continue;
      if (n.rfind("todo_", 0) == 0 || n.rfind("plan_", 0) == 0) continue;
    }
    tools.push_back(t);
  }
  ctx.tools = tools;
  // Test hook: the tool set a subagent actually receives. A read-only preset
  // must not be able to write, and that is only checkable from here.
  if (subagent_tool_probe_) subagent_tool_probe_(tools);

  AgentLoop::Options opts;
  opts.sid = id;
  opts.cwd = ctx.cwd;
  opts.model = ctx.model;
  opts.provider = ctx.provider;
  // A subagent's permission never exceeds its parent's. A read-only preset is
  // clamped further: it may not write at all, regardless of the parent.
  opts.permission = read_only ? "permissive" : seed.permission;
  opts.unattended = true;  // no user to answer a permission prompt
  opts.context = ctx;
  opts.history.tools = tools;
  // A SUBAGENT COMPRESSES LIKE THE MAIN AGENT; IT JUST HAS NOBODY TO ASK.
  //
  // Neither of these was set before. A long subagent (a multi-file refactor, a
  // research agent reading twenty files) grew its own transcript until the
  // provider rejected the request, and it then failed with "context length
  // exceeded" - a failure the parent can only report, never fix. The parent's
  // window and the project's threshold now apply verbatim; `unattended` only
  // means no question is asked when the threshold is crossed.
  // `context_limit` is a LOOP field, not an Options one (the parent sets it after
  // construction too), so it is assigned below once the loop exists.
  const int64_t sub_context_limit =
      deps_.context_limit ? deps_.context_limit(ctx.provider, ctx.model) : 0;
  if (deps_.setting) {
    Json cp = deps_.setting(ctx.pid, "history.compressAtPct", Json(80));
    if (cp.is_number()) {
      opts.history.compress_at_pct = static_cast<int>(cp.get<int64_t>());
    }
  }
  // No session history: the task (plus any prior transcript below) IS the context.
  // Setting a turns window here was redundant and is gone with the field.
  // A FOLLOW-UP run carries the previous conversation so the subagent keeps its
  // context ("same area, more work"). It is replayed as history, not pasted into
  // the task text, so the model sees its own earlier turns and the tool results
  // they produced.
  Json prior = req.contains("priorTranscript") && req["priorTranscript"].is_array()
                   ? req["priorTranscript"]
                   : Json::array();
  // CONTEXT IS NOT WORK.
  //
  // A fork replays the main session's transcript as its own prior turns, and a
  // follow-up replays the previous run. Both are CONTEXT for the model - they
  // are not work THIS agent did. The record keeps the whole transcript (the
  // model needs it on a follow-up), but the view that renders "what this agent
  // did" must start at the agent's own task. Without that distinction the detail
  // page showed the main session's entire history above the subagent's own work
  // ("子代理页面渲染的过程还有主代理的历史，这是上下文，不是要渲染的工作历史").
  //
  // The boundary is a per-message `seed` marker rather than an index: the
  // transcript is rebuilt, compacted and replayed on every run, so an index
  // would drift. A message without the marker is work this agent did.
  if (!prior.empty()) {
    opts.history.seed_messages = prior;
  } else if (fork) {
    // THE FORK'S INITIAL CONTEXT = the main session's context.
    //
    // Copy the in-flight request messages from the main loop, drop the system
    // prompt (the fork builds its own, without the scheduling guide) and strip
    // the <runtime>/<user> wrapper from user turns (the fork emits its own
    // runtime block once). The task is appended as the next user message.
    Json main_msgs;
    {
      std::lock_guard<std::recursive_mutex> host_lock(lock());
      auto it = loops_.find(seed.sid);
      if (it != loops_.end() && it->second) {
        main_msgs = it->second->messages_snapshot();
      }
    }
    Json seeded = Json::array();
    if (main_msgs.is_array()) {
      // The LAST assistant message is the reply that requested this delegation:
      // its tool calls have no results yet, and replaying an unanswered tool
      // call is rejected by the provider. Drop the calls, keep its text.
      size_t last = main_msgs.size();
      while (last > 0 && (!main_msgs[last - 1].is_object() ||
                          jsonutil::get<std::string>(main_msgs[last - 1], "role", "") ==
                              "system")) {
        --last;
      }
      for (size_t i = 0; i < main_msgs.size(); ++i) {
        if (!main_msgs[i].is_object()) continue;
        Json m = main_msgs[i];
        std::string role = jsonutil::get<std::string>(m, "role", "");
        if (role.empty() || role == "system") continue;
        if (role == "user" && m.contains("content") && m["content"].is_string()) {
          m["content"] = strip_runtime_wrapper(m["content"].get<std::string>());
        }
        if (i + 1 == last && role == "assistant" && m.contains("toolCalls")) {
          m.erase("toolCalls");
          std::string content = m.contains("content") && m["content"].is_string()
                                    ? m["content"].get<std::string>()
                                    : std::string();
          if (content.empty()) continue;
        }
        // MARKED AS CONTEXT, NOT WORK.
        //
        // The fork replays the main session's history so the model has the
        // context it was delegated from. That history is NOT work this agent
        // did: the record view must start at the agent's own task. The marker
        // travels with the message (the provider adapter rebuilds every message
        // field by field, so it never reaches the wire), and it survives a
        // follow-up because the previous transcript is replayed verbatim.
        m["seed"] = true;
        seeded.push_back(m);
      }
    }
    if (!seeded.empty()) opts.history.seed_messages = seeded;
  }
  // Subagent events go out tagged with the PARENT session + the subagent id.
  // The main chat uses this to show the work in progress (it is the user's
  // window into what the agent is doing) WITHOUT the transcript entering the
  // main conversation's history - that separation is the point of delegating.
  // Cancelled when the PROCESS is shutting down OR when this specific subagent
  // was cancelled.
  //
  // `subagent_cancel` used to only flip the record's status: the loop kept
  // running (a whole model round trip, then every tool), so "cancel" looked
  // like it did nothing and the thread stayed alive. The record's status is now
  // part of the predicate, which makes the loop stop at its next checkpoint.
  std::string cancel_id = id;
  opts.external_cancel = [this, cancel_id]() {
    if (shutting_down_.load()) return true;
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    const SubagentRecord* rec = subagents_.find(cancel_id);
    return rec && rec->status == SubagentStatus::kCancelled;
  };
  opts.event = [this, id, seed, kind]() {
    std::string parent = seed.sid;
    return [this, id, parent, kind](const std::string& e, const Json& p) {
      Json tagged = p.is_object() ? p : Json::object();
      tagged["sid"] = parent;
      tagged["subagentId"] = id;
      // The KIND travels with every event: the UI decides from it whether the
      // work belongs inline in the conversation (a complete-step is the current
      // task advancing) or only in the sidebar (research/explore are side work
      // the user does not need in the transcript).
      tagged["subagentKind"] = kind;
      tagged["fromSubagent"] = true;
      emit(e, tagged);
    };
  }();
  AgentLoop loop(std::move(opts));
  // Same water level the main loop uses: without it a subagent has no idea when
  // its own transcript is about to overflow, so it never compresses.
  if (sub_context_limit > 0) loop.context_limit = sub_context_limit;
  // SUBAGENT STEERING WAS NEVER DRAINED.
  //
  // `subagent_steer` pushes into SubagentManager's per-id queue, and the only
  // reader is `drain_steering(id)` - which nothing called. So a steer sent to a
  // running subagent (from the UI, from the main agent, or from another
  // subagent) sat in the queue forever and the subagent never saw it. Wire the
  // same hook the main loop uses.
  std::string steer_id = id;
  loop.drain_steering = [this, steer_id](std::vector<int>* ids) -> std::string {
    if (ids) ids->clear();
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    return subagents_.drain_steering(steer_id);
  };
  loop.call_model = [this](const ModelCallRequest& r, ModelCallResult* o,
                           const std::function<void(const std::string&)>& d) {
    if (!deps_.call_model) return FsResult::error(ErrCode::kNotSupported, "model not wired");
    return deps_.call_model(r, o, d);
  };
  loop.invoke_tool = [this, id](const ToolContext& in, const std::string& name,
                                const Json& args) -> FsResult {
    ToolContext tctx = make_ctx(id, true);
    tctx.cwd = in.cwd;
    tctx.pid = in.pid;
    tctx.permission = in.permission;
    tctx.approved = true;
    tctx.thinking_lang = in.thinking_lang;
    // Carry the loop's cancel predicate (abort + process shutdown) into the
    // subagent's tools; without it a terminal_exec inside a subagent ignored
    // 中止/shutdown and kept the worker alive.
    tctx.cancel = in.cancel;
    if (deps_.terminal_spawn) {
      std::function<bool()> cancel = tctx.cancel;
      std::string sub_sid = id;
      tctx.terminal_spawn = [this, sub_sid, cancel](const Json& a,
                                                    Json* out) -> FsResult {
        Json args = a;
        if (!args.contains("sid")) args["sid"] = sub_sid;
        return deps_.terminal_spawn(args, out, cancel);
      };
    }
    // A subagent's own todo tree is keyed by its id (make_ctx uses the id as
    // sid, so todo_op already lands on a separate owner).
    // The language server needs the subagent's cwd as its root too.
    if (deps_.lsp_call) {
      std::function<FsResult(const Json&, Json*)> inner = deps_.lsp_call;
      std::string sub_cwd = tctx.cwd;
      tctx.lsp_call = [inner, sub_cwd](const Json& a, Json* out) -> FsResult {
        Json args = a.is_object() ? a : Json::object();
        if (!args.contains("cwd") && !sub_cwd.empty()) args["cwd"] = sub_cwd;
        return inner(args, out);
      };
    }
    return tools_.invoke(tctx, name, args);
  };
  // The task is the whole conversation; no history, no persistence.
  // A fork gets an explicit "you are in an isolated context" instruction so it
  // knows the main transcript it just read is its own prior work, not someone
  // else's, and that it must finish the task here itself.
  std::string send_text = task;
  if (fork) {
    const bool zh = ctx.lang == ContextLang::kZh;
    std::string head = zh
        ? "你已进入独立上下文，请在这里完成任务。\n"
        : "You are now in an isolated context; complete the task here.\n";
    if (!ctx.subagent_step.empty()) {
      head += (zh ? "清单项：" : "Checklist item: ") + ctx.subagent_step + "\n";
    }
    send_text = head + "\n" + (zh ? "任务：\n" : "Task:\n") + task;
  }
  FsResult r = loop.send(send_text);
  if (!r.ok()) {
    // A CANCELLED subagent still has to leave a record.
    //
    // Returning the error here threw away `loop.last_messages()`, so the panel
    // showed a cancelled agent with no transcript and `subagent_follow_up`
    // had nothing to continue from - "中断了进不了记录，也没法继续".
    // Whatever the loop produced before it stopped is the record.
    Json partial = Json::object();
    partial["transcript"] = loop.last_messages();
    std::string partial_text = loop.last_text();
    if (out) {
      (*out)["full"] = partial;
      (*out)["depth"] = depth;
      (*out)["cancelled"] = true;
      if (!partial_text.empty()) (*out)["summary"] = partial_text;
    }
    return r;
  }
  // The loop's final text is the summary. A subagent that ends on a tool call
  // has nothing to report; handing the parent "finished without a summary" made
  // the parent assume the work was not done and redo it. Force ONE final,
  // tool-free report turn instead.
  std::string summary = loop.last_text();
  if (summary.empty()) {
    // The report turn CONTINUES the work transcript, so the model still sees
    // everything it just did. It used to start from a bare system prompt (a
    // subagent has no session file, so the history builder had nothing to
    // replay) - the model read "you produced no report" with no evidence of its
    // own work and answered that it had done nothing. That is the reported
    // "API 断了之后子代理以为自己什么都没干".
    loop.set_auto_mode(false);  // the report is not another work round
    FsResult report = loop.send(
        "Your work has ended but you produced no final report. Do not call any "
        "tools now. Reply with a concise result for the parent agent: what you "
        "did, what you found or changed, key file paths, and anything unresolved "
        "or still needing verification. This report is the only thing the parent "
        "sees.");
    if (report.ok()) summary = loop.last_text();
  }
  if (summary.empty()) {
    // Never hand the parent "finished without a summary": it reads that as "the
    // work was not done" and redoes it. Say what actually happened instead.
    summary = "subagent ended without a final report; its work transcript is in "
              "the record";
    // ...but the caller must still KNOW there was no report: a delegation whose
    // deliverable is its summary produced nothing, and the checklist item it
    // was asked to do must not be ticked. The text above is a message for the
    // parent, not evidence that work happened.
    if (out) (*out)["noReport"] = true;
  }
  Json full = Json::object();
  full["transcript"] = loop.last_messages();
  if (out) {
    (*out)["summary"] = summary;
    (*out)["full"] = full;
    (*out)["depth"] = depth;
  }
  return FsResult::success();
}

FsResult AgentHost::subagent_cancel(const std::string& id) {
  FsResult r;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    r = subagents_.cancel(id);
  }
  // A cancelled record is no longer kRunning: whoever waits on it has to look
  // again. Notified outside the lock because cancel() may report "was not
  // running", in which case no waiter needs a wake, but the extra notify is
  // harmless and keeps the invariant "every status change notifies".
  if (r.ok()) notify_subagent_waiters();
  return r;
}

// Continue a finished subagent with more work.
//
// The user's observation was exact: the model CAN keep guiding a subagent after
// it reported back, but nothing exposed it - `steer` rejects a non-running
// record and there was no "run it again with this instruction" path. This is
// that path, and it is synchronous so the caller (the model via
// subagent_follow_up, or the UI) gets the new summary back.
//
// The new run is seeded with the PREVIOUS transcript: the point of a follow-up
// is "same context, more work", so throwing the transcript away would make it
// indistinguishable from a fresh spawn with a longer task string.
FsResult AgentHost::subagent_follow_up(const std::string& id, const std::string& text) {
  if (text.empty()) {
    return FsResult::error(ErrCode::kInvalidArg, "follow-up text is empty");
  }
  // *** Do NOT hold the host lock across the run. ***
  //
  // This used to take the lock and then run a whole agent loop inside it. That
  // loop emits events (needs the lock) and may spawn a nested subagent whose
  // worker thread also needs it - so with a second subagent alive the app locked
  // up hard, exactly as reported ("spawn 第二个子代理才会出现"). Snapshot what the
  // run needs under the lock, release it, then run.
  std::string kind;
  std::string parent;
  int depth = 1;
  Json prior;
  std::string route;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    const SubagentRecord* rec = subagents_.find(id);
    if (!rec) return FsResult::error(ErrCode::kNotFound, "subagent not found: " + id);
    // Snapshot BEFORE reopening (which clears the summary).
    kind = rec->kind;
    parent = rec->parent_sid;
    depth = rec->depth;
    prior = subagents_.transcript_for(id);
    FsResult ro = subagents_.reopen_for_follow_up(id);
    if (!ro.ok()) return ro;
  }
  // The environment comes from the nearest ancestor that has one, and the
  // SESSION that owns the tree is where events and record files belong. `parent`
  // is the spawnING agent (an agent id for a nested one), which is exactly the
  // key seed_for needs.
  ContextInput seed = seed_for(parent);
  route = seed.sid.empty() ? parent : seed.sid;
  seed.sid = route;
  emit("subagent.started", Json{{"sid", route}, {"id", id}, {"kind", kind},
                                {"task", text}, {"followUp", true},
                                {"parentId",
                                 parent.rfind("sub_", 0) == 0 ? parent
                                                              : std::string()}});

  Json req = Json::object();
  req["id"] = id;
  req["kind"] = kind;
  req["task"] = text;
  req["depth"] = depth;
  req["priorTranscript"] = prior;
  Json out = Json::object();
  // Run inline on the calling thread, with NO host lock held (see above).
  bool prev_flag = g_in_subagent_thread;
  g_in_subagent_thread = true;
  FsResult rr = FsResult::success();
  // A THROW MUST NOT LEAVE THE RECORD RUNNING.
  //
  // reopen_for_follow_up already flipped the record to kRunning. If the run
  // throws - or fails before the loop even builds - nothing below this line ran,
  // so the record stayed kRunning forever: the panel showed a spinning agent
  // that would never finish, and a second follow-up was refused with "subagent
  // still running" (that is the reported 重新唤起卡住). run_subagent's own body
  // is guarded, but the guard is inside it; this call site needs its own.
  // Same retry rule as the spawn path: a follow-up is unattended too, and a
  // transport failure that escaped the provider's own retry budget used to end
  // it on the first occurrence. Only network/timeout are retried - anything
  // else would fail identically.
  for (int attempt = 0;; ++attempt) {
    out = Json::object();
    try {
      rr = run_subagent(req, seed, &out);
    } catch (const std::exception& e) {
      rr = FsResult::error(ErrCode::kInternal,
                           std::string("subagent follow-up threw: ") + e.what());
    } catch (...) {
      rr = FsResult::error(ErrCode::kInternal, "subagent follow-up threw");
    }
    if (rr.ok()) break;
    const bool transport = subagent_transport_error(rr);
    if (!transport || attempt >= 2) break;
    if (shutting_down_.load()) break;
    {
      std::lock_guard<std::recursive_mutex> host_lock(lock());
      const SubagentRecord* rec = subagents_.find(id);
      if (rec && rec->status == SubagentStatus::kCancelled) break;
    }
    // Reconnect and CONTINUE from the partial transcript, not from scratch.
    if (out.contains("full") && out["full"].is_object() &&
        out["full"].contains("transcript") &&
        out["full"]["transcript"].is_array() &&
        !out["full"]["transcript"].empty()) {
      req["priorTranscript"] = out["full"]["transcript"];
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500 * (attempt + 1)));
  }
  g_in_subagent_thread = prev_flag;
  // Same contract as the spawn path: the summary is the ONLY thing the caller
  // sees, so a failure has to carry its code and reason, not a bare message.
  std::string summary;
  if (rr.ok()) {
    summary = jsonutil::get<std::string>(out, "summary", "");
    if (summary.empty()) summary = "subagent finished without a summary";
  } else {
    std::string why = rr.message.empty() ? std::string("unknown error") : rr.message;
    summary = "\u5b50\u4ee3\u7406\u5931\u8d25\uff08\u9519\u8bef\u7801 " +
              std::to_string(static_cast<int>(rr.code)) + "\uff09\uff1a" + why +
              "\n\u8fd9\u662f\u8fd9\u4e00\u6b65\u7684\u7ed3\u679c\uff0c\u4e3b\u4ee3\u7406\u9700\u8981\u77e5\u9053\u5b83\u6ca1\u6709\u5b8c\u6210\u3002";
  }
  Json full = out.contains("full") ? out["full"] : Json::object();
  {
    // complete_with_summary both writes the summary AND moves the record out of
    // kRunning, so it must run on EVERY path - including the failure above.
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    subagents_.complete_with_summary(id, summary, full, !rr.ok(),
                                     static_cast<int>(rr.code));
  }
  // The follow-up ended: a `do_spawn`/`waitAll` blocked on this record must
  // stop waiting.
  notify_subagent_waiters();
  emit("subagent.done", Json{{"sid", route}, {"id", id}, {"kind", kind},
                             {"summary", summary}, {"followUp", true},
                             {"parentId",
                              parent.rfind("sub_", 0) == 0 ? parent
                                                           : std::string()}});
  if (!rr.ok()) return rr;
  return FsResult::success(Json{{"id", id}, {"summary", summary}});
}

FsResult AgentHost::subagent_list(const std::string& sid) {
  // COPY UNDER THE LOCK, SERIALISE OUTSIDE IT.
  //
  // to_json() walks every record's task/summary strings. Doing that while
  // holding the lock shared with FsApi meant a panel refresh queued every other
  // session's interrupt / loopState behind it - and the panel refreshes on every
  // subagent event, i.e. constantly while work is happening.
  std::vector<SubagentRecord> recs;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    recs = subagents_.list_for_sid(sid);
  }
  Json arr = Json::array();
  // to_json() (NOT to_json_full): a list must stay small. Inlining each agent's
  // transcript - which repeats the whole system prompt per message - made a
  // 3-agent list exceed the tool-output cap and the last agent vanished.
  for (size_t i = 0; i < recs.size(); ++i) arr.push_back(recs[i].to_json());
  return FsResult::success(arr);
}

// One agent's full record, transcript included: what the detail tab renders.
FsResult AgentHost::subagent_detail(const std::string& id) {
  SubagentRecord rec;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    const SubagentRecord* p = subagents_.find(id);
    if (!p) return FsResult::error(ErrCode::kNotFound, "subagent not found: " + id);
    rec = *p;
  }
  // A transcript is large (every message, every tool result). Serialising it
  // under the shared lock is the same mistake as the list: the copy is cheap,
  // the JSON is not.
  return FsResult::success(rec.to_json_full());
}

FsResult AgentHost::on_terminal_exit(const std::string& sid, const std::string& tid,
                                     int exit_code) {
  (void)exit_code;
  // terminal.exit itself is emitted by FsApi::terminal_tick (which owns the
  // process registry); this only turns a wakeOnExit terminal's exit into an
  // actual continuation. The old code emitted terminal.exit here TOO and was
  // never called from anywhere - wakeOnExit was a feature that did nothing.
  //
  // THE WAKE GOES TO THE AGENT THAT OWNS THE TERMINAL. A subagent runs a
  // background command with wakeOnExit (a build, a test run) and the terminal is
  // registered under the SUBAGENT's id, so scheduling the continuation on the
  // main session told the main agent to poll a terminal it never started - the
  // subagent itself never learned its command finished. `sid` is the owner as
  // recorded by the terminal registry, so it is already the right target; what
  // was missing is that a wake for a subagent id must steer THAT subagent.
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  const SubagentRecord* rec = subagents_.find(sid);
  if (rec) {
    // A subagent has no loop of its own in `loops_`; it is steered between tool
    // calls through the manager's queue, which its loop drains.
    if (rec->status == SubagentStatus::kRunning) {
      subagents_.steer(sid, "SYSTEM: 后台终端 " + tid +
                                " 已退出。先用 terminal_poll 读取它的输出，再按规划继续。");
      emit("subagent.steered", Json{{"id", sid}, {"from", "system"}});
      return FsResult::success();
    }
    return FsResult::success();
  }
  wakes_.schedule(sid, WakeSource::kTerminalExit, 0, tid);
  wakes_.due(0);
  return FsResult::success();
}

FsResult AgentHost::on_timer_tick() {
  // Reap FIRST, and therefore before taking the lock: reap joins worker
  // threads, whose final act is an emit that needs the host lock. Holding it
  // across the join deadlocked the app a few seconds after a subagent finished
  // (the tick is what made it look like a hang rather than a slow call).
  reap_wake_threads();
  reap_subagent_threads();
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  // Keep the record table bounded: each finished record holds a whole transcript
  // and each message in it carries a copy of the system prompt. Without this the
  // process grows by megabytes per session and eventually dies - the "looks like
  // a memory leak, then the program exits by itself" report.
  //
  // Pruned per SESSION, not globally, and only finished records: a running agent
  // must never be dropped, and one busy session must not evict another's history.
  {
    std::set<std::string> sids;
    for (auto& kv : loops_) {
      if (kv.second) sids.insert(kv.first);
    }
    for (auto& sid : sids) subagents_.prune_finished(sid);
  }
  int64_t now = deps_.clock ? deps_.clock->now_ms() : 0;
  auto due = wakes_.due(now);
  return FsResult::success(Json{{"fired", (int)due.size()}});
}

bool AgentHost::is_running(const std::string& sid) const {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  auto it = loops_.find(sid);
  if (it == loops_.end() || !it->second) return false;
  // `turn_active_` is the AUTHORITY on "is a turn in flight", not `state_`.
  //
  // state_ is set by the turn thread AFTER the claim, and a failed/abandoned
  // turn can leave it non-terminal. Reading it here made the UI show a spinner
  // for a loop with no thread running, and hid a real turn that had not reached
  // kPlanning yet. The claim is taken under the host lock, so it is both atomic
  // and the earliest possible moment - one source of truth for the whole stack.
  return it->second->turn_active();
}

std::string AgentHost::loop_state(const std::string& sid) const {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  auto it = loops_.find(sid);
  if (it == loops_.end() || !it->second) return "idle";
  // A suspend request outranks the coarse state: from the user's point of view
  // the task IS suspended the moment they pressed the button, even if the loop
  // is still winding down the current tool. Reporting "toolCalling" would make
  // the button flip back to "挂起" right after they pressed it.
  //
  // A PARKED turn reports the same thing: it already returned from run_loop, so
  // its state is idle - without this the button flipped back to 挂起 the moment
  // the loop actually parked, and the paused task looked like it had finished.
  if (it->second->suspend_requested() || it->second->parked()) return "suspended";
  // NOT RUNNING is reported as idle regardless of what state_ says: state_ can be
  // left non-terminal by a failed/abandoned turn, and reporting "planning" for a
  // loop with no thread running is what kept the UI's spinner alive ("一直显示
  // 请求中，实际根本没动"). turn_active_ is the authority - one source of truth
  // shared with is_running() and with AgentHost::send's claim.
  if (!it->second->turn_active()) return "idle";
  return loop_state_str(it->second->state());
}

Json AgentHost::todos_for(const std::string& sid) {
  preload_todos(sid);  // file IO outside the lock
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  return todos_.to_json(sid);
}

FsResult AgentHost::live_turn(const std::string& sid) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  auto it = loops_.find(sid);
  if (it == loops_.end() || !it->second) {
    return FsResult::success(Json{{"running", false}});
  }
  return FsResult::success(it->second->live_state());
}

int AgentHost::auto_round(const std::string& sid) const {  std::lock_guard<std::recursive_mutex> host_lock(lock());
  auto it = loops_.find(sid);
  if (it == loops_.end() || !it->second) return 0;
  return it->second->auto_round();
}

AgentHost::LiveStatus AgentHost::live_status(const std::string& sid) const {
  LiveStatus st;
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  auto it = loops_.find(sid);
  if (it == loops_.end() || !it->second) return st;
  AgentLoop* loop = it->second.get();
  st.running = loop->turn_active();
  st.auto_round = loop->auto_round();
  // Same precedence as loop_state(): a suspend request and a parked turn both
  // report "suspended" regardless of state_, and a loop with no turn in flight
  // reports "idle" whatever state_ was left at.
  if (loop->suspend_requested() || loop->parked()) st.loop_state = "suspended";
  else if (!st.running) st.loop_state = "idle";
  else st.loop_state = loop_state_str(loop->state());
  return st;
}

bool AgentHost::any_running() const {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  for (auto& kv : loops_) {
    if (!kv.second) continue;
    LoopState s = kv.second->state();
    if (s != LoopState::kIdle && s != LoopState::kTurnDone) return true;
  }
  return false;
}

FsResult AgentHost::on_subagent_done(const std::string& id, const std::string& summary) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  FsResult r = subagents_.complete_with_summary(id, summary, Json::object());
  if (!r.ok()) return r;
  const SubagentRecord* rec = subagents_.find(id);
  if (rec) {
    wakes_.schedule(rec->parent_sid, WakeSource::kSubagentDone, 0, id);
    wakes_.due(0);
  }
  return FsResult::success();
}

FsResult AgentHost::steering_push(const std::string& sid, const std::string& kind,
                                  const std::string& text) {
  int id = 0;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    SteeringKind k =
        (kind == "round-end") ? SteeringKind::kRoundEnd : SteeringKind::kImmediate;
    id = steering_[sid].push(k, text);
  }
  // EMIT OUTSIDE THE LOCK. `deps_.event` reaches the UI, which answers with a
  // steering.list round trip; delivering that while holding the host lock put a
  // UI callback between the push and the next model call - the "引导队列延迟".
  if (id <= 0) {
    return FsResult::error(
        ErrCode::kInvalidArg,
        "guidance queue is full (" + std::to_string(kMaxSteeringItems) +
            " items); send or delete one first");
  }
  emit("steering.queued", Json{{"sid", sid}, {"id", id}, {"kind", kind}});
  return FsResult::success(Json{{"id", id}});
}

FsResult AgentHost::steering_edit(const std::string& sid, int id, const std::string& text) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  bool ok = steering_[sid].edit(id, text);
  return ok ? FsResult::success()
            : FsResult::error(ErrCode::kNotFound, "steering item not found");
}

FsResult AgentHost::steering_erase(const std::string& sid, int id) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  bool ok = steering_[sid].erase(id);
  return ok ? FsResult::success()
            : FsResult::error(ErrCode::kNotFound, "steering item not found");
}

FsResult AgentHost::steering_take(const std::string& sid, int id) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  std::string text;
  bool ok = steering_[sid].take(id, &text);
  return ok ? FsResult::success(Json{{"text", text}})
            : FsResult::error(ErrCode::kNotFound, "steering item not found");
}

FsResult AgentHost::steering_reorder(const std::string& sid, const std::vector<int>& order) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  bool ok = steering_[sid].reorder(order);
  return ok ? FsResult::success()
            : FsResult::error(ErrCode::kInvalidArg, "bad reorder");
}

FsResult AgentHost::steering_list(const std::string& sid) {
  std::lock_guard<std::recursive_mutex> host_lock(lock());
  return FsResult::success(steering_[sid].to_json());
}

FsResult AgentHost::persist_turn(const std::string& sid, const Json& turn) {
  if (!deps_.append_turn) {
    return FsResult::error(ErrCode::kInternal, "persist not wired");
  }
  // Merge the pending key points under the lock, then WRITE outside it.
  //
  // append_turn is a disk write (and on a long session a shard rewrite). It used
  // to run with the host lock held, so every other session's panel load, loopState
  // probe and steering push queued behind it. The lock protects the in-memory
  // maps, not the file.
  Json t = turn;
  {
    std::lock_guard<std::recursive_mutex> host_lock(lock());
    std::lock_guard<std::mutex> lock(keypoint_mu_);
    auto it = pending_keypoints_.find(sid);
    if (it != pending_keypoints_.end() && !it->second.empty()) {
      Json kps = Json::array();
      if (t.contains("keyPoints") && t["keyPoints"].is_array()) kps = t["keyPoints"];
      for (auto& kp : it->second) kps.push_back(kp);
      t["keyPoints"] = kps;
      it->second.clear();
    }
  }
  return deps_.append_turn(sid, t);
}

}  // namespace fs
