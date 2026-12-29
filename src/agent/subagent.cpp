// subagent.cpp - SubagentManager implementation
#include "subagent.hpp"

#include <algorithm>
#include <set>

#include "fs_serialize.hpp"

namespace fs {

const char* subagent_status_str(SubagentStatus s) {
  switch (s) {
    case SubagentStatus::kRunning: return "running";
    case SubagentStatus::kDone: return "done";
    case SubagentStatus::kCancelled: return "cancelled";
    case SubagentStatus::kTimeout: return "timeout";
  }
  return "running";
}

bool subagent_kind_is_fork(const std::string& kind) {
  return kind == "complete-step" || kind == "research" || kind == "step";
}

Json SubagentRecord::to_json() const {
  Json j = Json::object();
  j["id"] = id;
  // Events are routed by `sid`. Without it, subagent.done from a BACKGROUND
  // session landed on the active tab (empty sid counts as active) and could
  // clear/fold the wrong transcript.
  j["sid"] = parent_sid;
  j["parentSid"] = parent_sid;
  j["kind"] = kind;
  j["task"] = task;
  j["model"] = model;
  j["cwd"] = cwd;
  j["depth"] = depth;
  j["parentId"] = parent_sid;
  j["status"] = subagent_status_str(status);
  if (failed) j["failed"] = true;
  if (error_code != 0) j["errorCode"] = error_code;
  j["startedAt"] = started_at;
  j["endedAt"] = ended_at;
  j["summary"] = summary;
  // `full` holds the whole transcript, INCLUDING each assistant message's system
  // prompt copy. It is what the side panel renders, but it must not ride along in
  // a LIST: three subagents made `subagent_list` exceed the tool-output cap and
  // the last entry was cut off entirely. Lists carry a size; the transcript is
  // fetched per agent (`subagent.transcript`).
  int messages = 0;
  if (full.is_object() && full.contains("transcript") && full["transcript"].is_array()) {
    messages = static_cast<int>(full["transcript"].size());
  }
  j["transcriptMessages"] = messages;
  return j;
}

// The full record (transcript included) for ONE agent, for the detail view.
Json SubagentRecord::to_json_full() const {
  Json j = to_json();
  j["full"] = full;
  return j;
}

SubagentManager::SubagentManager(const Clock* clock)
    : clock_(clock), default_clock_() {
  if (!clock_) clock_ = &default_clock_;
}

FsResult SubagentManager::spawn(const std::string& parent_sid, const std::string& kind,
                                const std::string& task, const std::string& model,
                                const std::string& cwd, int depth, int64_t timeout_ms,
                                std::string* out_id,
                                const std::function<bool()>& cancel,
                                bool wait_for_slot) {
  if (depth > opts_.max_depth) {
    return FsResult::error(ErrCode::kSubagentDepth, "subagent depth exceeded");
  }
  // AT THE CEILING: WAIT, DO NOT FAIL.
  //
  // This used to return kBusy, which made a wide graph fail outright: a 20-step
  // `emit_steps` on a 16-slot ceiling lost four steps to "parallel limit
  // reached". Waiting is what the caller actually wants - the work is already
  // planned, it just has to queue for a slot.
  //
  // The deadline uses STEADY_CLOCK, not the injectable Clock: a test (or a
  // simulated run) can hand us a clock that never advances, and a deadline on
  // that clock is unreachable - the wait then spins forever. The budget is wall
  // time by definition, so it is measured with wall time.
  if (running_count(parent_sid) >= opts_.max_parallel) {
    // The caller already waited for a slot outside its own lock: it must not
    // wait again here (this call is made while that lock is held).
    if (!wait_for_slot) {
      return FsResult::error(ErrCode::kBusy, "subagent parallel limit reached");
    }
    const auto started = std::chrono::steady_clock::now();
    const int64_t budget = opts_.spawn_wait_ms;
    for (;;) {
      if (cancel && cancel()) {
        return FsResult::error(ErrCode::kCancelled,
                               "cancelled while waiting for a subagent slot");
      }
      if (running_count(parent_sid) < opts_.max_parallel) break;
      if (budget > 0) {
        const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
        if (waited >= budget) {
          return FsResult::error(ErrCode::kBusy,
                                 "subagent parallel limit reached (waited " +
                                     std::to_string(budget) + " ms)");
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }
  std::string id = "sub_" + std::to_string(next_id_++);
  SubagentRecord r;
  r.id = id;
  r.parent_sid = parent_sid;
  r.kind = kind;
  r.task = task;
  r.model = model;
  r.cwd = cwd;
  r.depth = depth;
  r.status = SubagentStatus::kRunning;
  r.started_at = clock_->now_ms();
  r.timeout_ms = timeout_ms > 0 ? timeout_ms : opts_.default_timeout_ms;
  records_[id] = r;
  if (out_id) *out_id = id;
  return FsResult::success(Json{{"id", id}});
}

FsResult SubagentManager::complete_with_summary(const std::string& id,
                                               const std::string& summary,
                                               const Json& full, bool failed,
                                               int error_code) {
  auto it = records_.find(id);
  if (it == records_.end()) {
    return FsResult::error(ErrCode::kNotFound, "subagent not found: " + id);
  }
  // A CANCELLED record keeps its status: the run stopped on purpose, and the
  // panel must say 已取消 rather than 完成. The transcript and summary are still
  // stored, so the record stays readable and `follow_up` can continue it.
  if (it->second.status != SubagentStatus::kCancelled) {
    it->second.status = SubagentStatus::kDone;
  }
  it->second.failed = failed;
  it->second.error_code = failed ? error_code : 0;
  it->second.ended_at = clock_->now_ms();
  it->second.summary = summary;
  it->second.full = full;
  if (done_fn_) done_fn_(it->second);
  return FsResult::success();
}

FsResult SubagentManager::cancel(const std::string& id) {
  auto it = records_.find(id);
  if (it == records_.end()) {
    return FsResult::error(ErrCode::kNotFound, "subagent not found: " + id);
  }
  // Report whether anything was actually cancelled. Returning a bare {ok:true}
  // for an already-finished agent made "cancel" look like it did something when
  // it was a no-op - and the caller cannot tell the two apart.
  bool was_running = it->second.status == SubagentStatus::kRunning;
  if (!was_running) {
    return FsResult::success(Json{{"id", id}, {"cancelled", false},
                                 {"status", subagent_status_str(it->second.status)},
                                 {"note", "already finished; nothing to cancel"}});
  }
  it->second.status = SubagentStatus::kCancelled;
  it->second.ended_at = clock_->now_ms();
  return FsResult::success(Json{{"id", id}, {"cancelled", true}, {"status", "cancelled"}});
}

const SubagentRecord* SubagentManager::find(const std::string& id) const {
  auto it = records_.find(id);
  return it == records_.end() ? nullptr : &it->second;
}

// steer：向子代理发引导（addon2：子代理只需当前引导，无轮概念）
FsResult SubagentManager::steer(const std::string& id, const std::string& text) {
  auto it = records_.find(id);
  if (it == records_.end()) {
    return FsResult::error(ErrCode::kNotFound, "subagent not found: " + id);
  }
  if (it->second.status != SubagentStatus::kRunning) {
    return FsResult::error(ErrCode::kBusy, "subagent not running: " + id);
  }
  steering_[id].push_back(text);
  return FsResult::success(Json{{"queued", (int)steering_[id].size()}});
}

// Re-open a finished record so a follow-up run can be started for the SAME id.
// The transcript is kept (transcript_for() hands it to the new run) and the
// summary is cleared, because it will be replaced when the follow-up finishes.
FsResult SubagentManager::reopen_for_follow_up(const std::string& id) {
  auto it = records_.find(id);
  if (it == records_.end()) {
    return FsResult::error(ErrCode::kNotFound, "subagent not found: " + id);
  }
  if (it->second.status == SubagentStatus::kRunning) {
    // Already running: a follow-up is just steering it.
    return FsResult::error(ErrCode::kBusy, "subagent still running: " + id);
  }
  it->second.status = SubagentStatus::kRunning;
  it->second.summary.clear();
  it->second.ended_at = 0;
  it->second.started_at = clock_->now_ms();
  return FsResult::success();
}

Json SubagentManager::transcript_for(const std::string& id) const {
  auto it = records_.find(id);
  if (it == records_.end()) return Json::array();
  if (it->second.full.is_object() && it->second.full.contains("transcript")) {
    return it->second.full["transcript"];
  }
  return Json::array();
}

std::string SubagentManager::drain_steering(const std::string& id) {  auto it = steering_.find(id);
  if (it == steering_.end() || it->second.empty()) return "";
  std::string out;
  for (size_t i = 0; i < it->second.size(); ++i) {
    if (i) out += "\n";
    out += it->second[i];
  }
  it->second.clear();
  return out;
}

std::vector<std::string> SubagentManager::steering_for(const std::string& id) const {
  auto it = steering_.find(id);
  return it == steering_.end() ? std::vector<std::string>() : it->second;
}

// A session's subagent list is a TREE, not a flat list.
//
// A subagent may spawn its own subagents; their `parent_sid` is the PARENT
// SUBAGENT's id, so a plain `parent_sid == sid` filter dropped every nested
// agent - it existed, ran, and never appeared in the panel. Walk the parent
// chain instead and return descendants (each record already carries `depth`,
// which the panel uses to indent the row like a nested list).
std::vector<SubagentRecord> SubagentManager::list_for_sid(const std::string& sid) const {
  std::vector<SubagentRecord> out;
  std::set<std::string> seen;
  std::vector<std::string> frontier;
  frontier.push_back(sid);
  while (!frontier.empty()) {
    std::string cur = frontier.back();
    frontier.pop_back();
    for (auto& kv : records_) {
      if (kv.second.parent_sid != cur) continue;
      if (!seen.insert(kv.second.id).second) continue;
      out.push_back(kv.second);
      frontier.push_back(kv.second.id);
    }
  }
  return out;
}

int SubagentManager::running_count(const std::string& sid) const {
  int n = 0;
  for (auto& kv : records_) {
    if (kv.second.parent_sid == sid && kv.second.status == SubagentStatus::kRunning) ++n;
  }
  return n;
}

std::vector<std::string> SubagentManager::check_timeouts(int64_t now_ms) {
  std::vector<std::string> out;
  for (auto& kv : records_) {
    auto& r = kv.second;
    if (r.status == SubagentStatus::kRunning && r.timeout_ms > 0 &&
        now_ms - r.started_at > r.timeout_ms) {
      r.status = SubagentStatus::kTimeout;
      r.ended_at = now_ms;
      out.push_back(r.id);
    }
  }
  return out;
}

int SubagentManager::prune_finished(const std::string& sid, size_t keep) {
  // Collect this session's finished records, oldest first.
  std::vector<std::pair<int64_t, std::string> > done;
  for (auto& kv : records_) {
    if (kv.second.parent_sid != sid) continue;
    if (kv.second.status == SubagentStatus::kRunning) continue;
    done.push_back(std::make_pair(kv.second.started_at, kv.first));
  }
  if (done.size() <= keep) return 0;
  std::sort(done.begin(), done.end());
  size_t drop = done.size() - keep;
  for (size_t i = 0; i < drop; ++i) {
    records_.erase(done[i].second);
    steering_.erase(done[i].second);
  }
  return static_cast<int>(drop);
}

std::vector<PresetAgent> builtin_preset_agents() {
  std::vector<PresetAgent> v;
  // local-research: a NORMAL subagent. In practice it has to read files, write
  // scratch scripts and run them, so it inherits the session's permission like
  // any other agent. The read-only variant is `readonly-research` below.
  v.push_back(PresetAgent{"local-research", "本地调研（可读写、可执行命令）",
                          true, false, false, true, ""});
  // The ORIGINAL local-research: cannot write at all (see read_only_tool).
  v.push_back(PresetAgent{"readonly-research", "只读检查本地代码库（找 bug、代码分析、文件行数据）",
                          true, false, true, true, ""});
  // research_step's own agent. It is a FORK (the main agent continuing in an
  // isolated context), so it inherits the session's full tool set and
  // permission: a research agent that cannot run a command or write a scratch
  // script has to guess about what it was asked to inspect. The read-only
  // variant is `readonly-research` below; that is where the permission is
  // narrowed, and it is the only preset that is narrowed.
  v.push_back(PresetAgent{"research", "调研（子代理，结果回主代理）",
                          true, false, false, true, ""});
  v.push_back(PresetAgent{"explore", "通用探索（预置）", true, false, false, true, ""});
  // complete_step's agent and emit_steps' parallel worker. Both are INTERNAL:
  // the tools that use them are the public interface, so they are hidden from
  // the settings list (see ui_api subagent.presets) and rejected by
  // subagent_spawn.
  v.push_back(PresetAgent{"complete-step", "分派完成本轮对话的 step，返回结果+摘要，不支持并行",
                          false, false, false, true, ""});
  v.push_back(PresetAgent{"step", "并行发射的一个清单项（emit_steps）",
                          false, false, false, true, ""});
  return v;
}

}  // namespace fs