// usage_store.hpp - UsageStore: JSONL append + aggregation (usage.md)
#pragma once

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <ghc/filesystem.hpp>

#include "fs_error.hpp"
#include "fs_json.hpp"

namespace fs {

struct UsageFilter {
  std::string provider;  // 空 = 不筛
  std::string model;
  // 只看某个会话的记录。侧栏"用量"问的是"这次对话花了多少"，全局总计答不了。
  std::string sid;
  int64_t from = 0;     // 0 = 不限
  int64_t to = 0;       // 0 = 不限
  std::string provider_model;  // 以 "provider:model" 保留，聚合按 provider+model 两组分开
};

struct UsageRow {
  int64_t ts = 0;
  // The session this call belongs to. Recorded with the row so the side panel
  // can answer "what has THIS conversation cost" without a second index.
  std::string sid;
  std::string provider;
  std::string model;
  int64_t in = 0, out = 0, cache = 0;
  // Whether the endpoint reported a cache figure at all. Without it a row with
  // cache=0 is indistinguishable from a provider that never reports caching, and
  // the hit-rate denominator would silently drop real misses.
  bool cache_known = false;
  double cost = 0;
  std::string cost_kind;  // "money"|"quota"|"unknown"
  int64_t latency_ms = 0;
  int64_t tool_calls = 0;
  // 聚合时按天/按模型计的行数。token 为 0（供应商没回报 usage）时，调用次数
  // 仍然是真实的，图表要用它，否则整张图全是 0 高度。
  int64_t calls = 0;
  std::string error;
};

// 聚合结果（供图表）
struct UsageSummary {
  int64_t total_in = 0, total_out = 0, total_cache = 0;
  double total_cost = 0;
  std::string cost_kind;  // 依占比最高的列
  // The most recent row matching the filter. The context water level is the
  // LAST request's prompt tokens (that is what "how full is the window" means),
  // not the sum over the whole session - so the aggregate keeps it separately.
  UsageRow last;
  bool has_last = false;
  // Cache efficiency over the filtered set: cached prompt tokens / all prompt
  // tokens. -1 = the provider never reported a cache field, which is different
  // from a real 0% hit rate.
  double cache_hit_ratio = -1.0;
  bool cache_reported = false;
  // Per-provider cost kinds present. A session can mix a money provider with a
  // quota one; collapsing that into one "cost" number would be a lie.
  std::map<std::string, std::string> cost_kind_by_provider;
  // provider×model 聚合阶梯（key = "provider::model"）
  std::map<std::string, UsageRow> by_provider_model;
  // model-only 聚合（跨供应商合并，key = model id). The stats page answers "how
  // much did this MODEL cost/consume", not "which internal provider id"; routing
  // still uses provider×model.
  std::map<std::string, UsageRow> by_model;
  // time 桶（按天 ts/86400000）
  std::map<int64_t, UsageRow> by_day;
  // Newest rows, oldest-first (bounded). The side panel shows "this turn" and a
  // short recent-call list; keeping the tail avoids re-reading the log.
  std::vector<UsageRow> recent;
  uint64_t calls = 0;
  uint64_t bad_lines = 0;
};

class UsageStore {
 public:
  explicit UsageStore(const ghc::filesystem::path& calls_file)
      : calls_file_(calls_file) {}

  // 记一行（宽字段，缺省容忍）
  FsResult record(const UsageRow& row);
  FsResult record(const Json& row);  // 直接 JSON 行（宽松）

  // 聚合
  UsageSummary query(const UsageFilter& filter) const;

  // The LAST request's prompt tokens for one session (the context water level).
  //
  // This used to be `query({sid})`, which READS AND PARSES THE WHOLE calls.jsonl
  // on every single send - and the file only grows. With several instances
  // appending to the same log it grows fast, so every send paid an O(file) disk
  // read while holding the backend lock: "必须等很久才能碰巧开始一轮". The log is
  // now scanned ONCE per process and kept in sync by record().
  int64_t last_prompt_tokens(const std::string& sid) const;

  // 导出 CSV 到指定文件
  FsResult export_csv(const UsageFilter& filter, const ghc::filesystem::path& out_path) const;

  // 90 天清理（usage.md §3；保留天数可配）
  FsResult purge_older_than_days(int days);

 private:
  // 递归锁：record(UsageRow) -> record(Json)。串行化对 calls.jsonl 的追加/重读/重写
  // （record 追加与 purge 的 tmp+rename 不能交错），cache_mu_ 只保护水位缓存。
  mutable std::recursive_mutex mu_;
  ghc::filesystem::path calls_file_;
  // sid -> prompt tokens of that session's most recent row that reported `in`.
  // Filled once by last_prompt_tokens(), then updated by record().
  void ensure_last_cache() const;
  mutable std::mutex cache_mu_;
  mutable std::map<std::string, int64_t> last_in_cache_;
  mutable bool cache_loaded_ = false;
};

// 将 UsageRow 转成宽松 JSON 行（有值才写）
Json usage_row_to_json(const UsageRow& r);
UsageRow usage_row_from_json(const Json& j);

}  // namespace fs