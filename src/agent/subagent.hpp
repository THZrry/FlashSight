// subagent.hpp - 子代理管理（agent-loop.md 6, addon1.md）
// 预置：local-research / complete-step / return / round-plan / check-files
#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "fs_clock.hpp"
#include "fs_error.hpp"
#include "fs_json.hpp"

namespace fs {

// 子代理状态
enum class SubagentStatus {
  kRunning,
  kDone,
  kCancelled,
  kTimeout,
};

const char* subagent_status_str(SubagentStatus s);

// 子代理记录（全文保留在侧栏"子代理会话历史"，不进主会话历史 - addon1.md）
struct SubagentRecord {
  std::string id;
  std::string parent_sid;
  std::string kind;          // 预置代理名 / custom
  std::string task;
  std::string model;         // 空=继承父
  std::string cwd;
  int depth = 1;             // 深度（上限 3）
  SubagentStatus status = SubagentStatus::kRunning;
  // The task finished but its agent loop failed (provider error, tool crash).
  // Distinct from "done": the parent must see a failed step, not a successful
  // one with an error sentence inside the summary.
  bool failed = false;
  // The ErrCode of the failure that ended this run (0 = none). Stored instead
  // of parsing the summary text: the old restart check matched "错误码 11/12",
  // which are kSubagentDepth/kCancelled now, not network/timeout.
  int error_code = 0;
  int64_t started_at = 0;
  int64_t ended_at = 0;
  std::string summary;       // 回父的 summary（/return 自动执行后只给这个）
  Json full = Json::object();  // 全文（侧栏可查）
  bool timeout_at_ms = false;
  int64_t timeout_ms = 0;

  Json to_json() const;
  // Same, plus `full` (the transcript). Only for a SINGLE agent's detail view:
  // a list with transcripts inlined blows past the tool-output cap.
  Json to_json_full() const;
};

using SubagentDoneFn = std::function<void(const SubagentRecord&)>;

// A FORK is the main agent itself continuing the main conversation in an
// isolated context (complete_step / research_step / step). It is NOT the same
// design as a spawned subagent: it inherits the main transcript, has no
// delegation tools and no scheduling guide. Independent subagents
// (subagent_spawn presets) stay isolated with their own task only.
bool subagent_kind_is_fork(const std::string& kind);

class SubagentManager {
 public:
  struct Options {
    int max_parallel = 16;     // 单会话并行上限（设置可调）
    int max_depth = 3;         // 递归深度上限（默认 3，设置可改 - addon1.md）
    int64_t default_timeout_ms = 0;  // 0=不限
    // How long spawn() waits for a free slot at max_parallel. 0 = wait forever.
    // 120 s is long enough for a wave of real subagents to finish and short
    // enough that a wedged pool reports an error instead of hanging the turn.
    int64_t spawn_wait_ms = 120000;
  };

  explicit SubagentManager(const Clock* clock = nullptr);

  // spawn{task, model|inherit, cwd, permission<=父, timeout, depth+1}
  // permission 由调用方保证 <= 父（P3 v1 在 FsApi 层检查）
  //
  // `cancel` is polled while waiting for a free slot at the parallel ceiling.
  // Null = never cancelled.
  //
  // `wait_for_slot` = false makes spawn() return kBusy instead of waiting when
  // the ceiling is reached. AgentHost uses that: it waits for a slot OUTSIDE the
  // host lock (spawn's own wait under the lock is a deadlock - the slot is freed
  // by a thread that needs the same lock), then calls spawn() with the slot
  void set_options(Options opts) { opts_ = opts; }
  const Options& options() const { return opts_; }

  FsResult spawn(const std::string& parent_sid, const std::string& kind,
                 const std::string& task, const std::string& model,
                 const std::string& cwd, int depth, int64_t timeout_ms,
                 std::string* out_id,
                 const std::function<bool()>& cancel = nullptr,
                 bool wait_for_slot = true);

  // /return：子代理输出结束后自动执行（只给主代理返回摘要）
  FsResult complete_with_summary(const std::string& id, const std::string& summary,
                                 const Json& full, bool failed = false,
                                 int error_code = 0);

  // cancel：取消与超时落库
  FsResult cancel(const std::string& id);

  // steer：向运行中的子代理发送引导（addon2 任务健壮性：打断后续接；
  // 子代理没有轮的概念，只需要当前引导）。文本进入该子代理的引导队列。
  FsResult steer(const std::string& id, const std::string& text);
  // follow-up：给一个已经结束的子代理追加任务，让它带着原对话继续跑。
  //
  // A finished subagent is not a dead end: the parent often wants "now also do
  // X in that same context". `steer` refuses a finished agent (nothing is
  // running to steer), so a follow-up re-opens the record and the host starts a
  // NEW run seeded with the previous transcript. The record keeps its id, so the
  // panel row continues instead of appearing as an unrelated second agent.
  FsResult reopen_for_follow_up(const std::string& id);
  // The transcript of a subagent (to seed a follow-up run).
  Json transcript_for(const std::string& id) const;
  // 取出并清空该子代理的引导（子代理执行器在工具调用间隙消费）
  std::string drain_steering(const std::string& id);
  std::vector<std::string> steering_for(const std::string& id) const;

  // 查询
  const SubagentRecord* find(const std::string& id) const;
  std::vector<SubagentRecord> list_for_sid(const std::string& sid) const;
  int running_count(const std::string& sid) const;

  // 超时检查（时钟注入；返回超时的 id 列表）
  std::vector<std::string> check_timeouts(int64_t now_ms);

  // Drop the oldest FINISHED records of a session once there are more than
  // `keep`. A record keeps the whole transcript, and every message in it carries
  // a copy of the system prompt - so an unbounded `records_` grows by megabytes
  // per session. Finished records stay viewable, just not forever.
  int prune_finished(const std::string& sid, size_t keep = 40);

  void set_done_fn(SubagentDoneFn fn) { done_fn_ = std::move(fn); }

 private:
  Options opts_;
  const Clock* clock_;
  WallClock default_clock_;
  std::map<std::string, SubagentRecord> records_;
  std::map<std::string, std::vector<std::string>> steering_;
  int next_id_ = 1;
  SubagentDoneFn done_fn_;
};

// 预置代理定义（addon1.md 5 个 + research/explore）
struct PresetAgent {
  std::string name;         // 如 local-research
  std::string description;  // 模型可见的说明
  bool parallel = true;     // 是否支持并行（complete-step/round-plan 不支持）
  bool blocking = false;    // 是否阻塞主会话（round-plan 阻塞，主会话直接显示）
  bool read_only = false;   // local-research 只读
  bool enabled = true;      // 用户开关
  std::string model;        // 空=继承
};

// 内置预置表
std::vector<PresetAgent> builtin_preset_agents();

}  // namespace fs