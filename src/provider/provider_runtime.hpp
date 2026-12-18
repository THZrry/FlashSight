// provider_runtime.hpp - ProviderRuntime：用量记录 + 超时/重试/失败计数（roadmap 20-provider 流式与用量）
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>

#include "fs_clock.hpp"
#include "fs_error.hpp"
#include "provider_client.hpp"
#include "provider_store.hpp"
#include "provider_types.hpp"
#include "usage_store.hpp"

namespace fs {

// 失败计数（refreshConfig 清零；P3 状态机接行为）
struct FailCounters {
  int64_t consecutive_failures = 0;
  int64_t total_calls = 0;
};

// 超时/重试策略（定死可测；roadmap: 策略定死并单测）
struct RetryPolicy {
  // A flaky relay is the normal case this exists for: three retries, 1s/2s/4s.
  // Attempts that already emitted text are NOT retried (the visible half would
  // be duplicated) - see ProviderRuntime::call.
  int max_retries = 3;        // 首次 + 3 次重试（有人看着时）
  // UNATTENDED (auto mode, a subagent, a wake) has nobody to react to a
  // failure: giving up after 7 s just ends the turn and stops the whole run.
  int unattended_max_retries = 20;
  int64_t backoff_ms = 1000;  // 退避基数（指数：1000, 2000, 4000 ...）
  int64_t max_backoff_ms = 30000;    // 单次等待上限
  // Total time the retry phase may spend. 0 = unlimited. Without it the attempt
  // count alone decides, and 3 attempts is 7 seconds - nothing against a relay
  // that flaps for a minute.
  int64_t retry_budget_ms = 180000;  // 3 分钟
  // An unattended run (auto mode, a subagent, a wake) has nobody to press 继续,
  // so a relay that flaps for ten minutes must not end the whole run: the
  // budget is the same order as a human's patience, not a few seconds.
  int64_t unattended_retry_budget_ms = 600000;  // 10 分钟
  // Spreads several sessions that failed at the same moment instead of
  // retrying them in lockstep against the same relay.
  int64_t jitter_ms = 500;
  // Test seam: when set, the backoff wait goes through this instead of the real
  // sleep. The retry budget is measured in TIME, so a test can only exercise it
  // by driving the clock forward - which needs to happen where the wait does.
  std::function<void(int64_t)> sleep_fn;
  int64_t timeout_ms = 120000;
  bool retry_on_timeout = true;
  bool retry_on_network = true;
  bool retry_on_5xx = true;
};

class ProviderRuntime {
 public:
  ProviderRuntime(const ProviderConn& conn, const NetClient* net,
                  UsageStore* usage, const Clock* clock);

  // 发起一次调用：自动用量记录 + 重试/失败计数 + 流式回调
  // 返回：成功时 out 填好；失败时 out->error 非空
  FsResult call(const ChatRequest& req, ChatResponse* out,
                const StreamDeltaFn& on_delta = nullptr);

  // 失败计数查询/清零（refreshConfig 清）
  const FailCounters& failures() const { return failures_; }
  void reset_failures() { failures_.consecutive_failures = 0; }
  RetryPolicy& retry_policy() { return policy_; }
  const RetryPolicy& retry_policy() const { return policy_; }

 private:
  ProviderConn conn_;
  const NetClient* net_;
  UsageStore* usage_;
  const Clock* clock_;
  RetryPolicy policy_;
  FailCounters failures_;

  // 是否应重试
  bool should_retry(const FsResult& r, const ChatResponse& resp, int attempt) const;
  void record_usage(const ChatRequest& req, const ChatResponse& resp, bool ok);
};

}  // namespace fs