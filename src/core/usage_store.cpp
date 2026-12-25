// usage_store.cpp - UsageStore implementation
#include "usage_store.hpp"

#include <algorithm>
#include <ctime>
#include <fstream>
#include <mutex>

#include "fs_json.hpp"
#include "fs_jsonl.hpp"

namespace fs {

Json usage_row_to_json(const UsageRow& r) {
  Json j = Json::object();
  j["ts"] = r.ts;
  if (!r.sid.empty()) j["sid"] = r.sid;
  if (!r.provider.empty()) j["provider"] = r.provider;
  if (!r.model.empty()) j["model"] = r.model;
  if (r.in) j["in"] = r.in;
  if (r.out) j["out"] = r.out;
  // A reported 0 must be written: "the endpoint said 0 cached" is a fact, and the
  // hit-rate denominator needs it. Absent = no cache figure was reported.
  if (r.cache_known || r.cache) j["cache"] = r.cache;
  if (r.cost) j["cost"] = r.cost;
  j["cost_kind"] = r.cost_kind.empty() ? "unknown" : r.cost_kind;
  if (r.latency_ms) j["latency"] = r.latency_ms;
  if (r.tool_calls) j["toolCalls"] = r.tool_calls;
  if (!r.error.empty()) j["error"] = r.error;
  return j;
}

UsageRow usage_row_from_json(const Json& j) {
  UsageRow r;
  r.ts = jsonutil::get_int(j, "ts", 0);
  r.sid = jsonutil::get<std::string>(j, "sid", "");
  r.provider = jsonutil::get<std::string>(j, "provider", "");
  r.model = jsonutil::get<std::string>(j, "model", "");
  r.in = jsonutil::get_int(j, "in", 0);
  r.out = jsonutil::get_int(j, "out", 0);
  r.cache = jsonutil::get_int(j, "cache", 0);
  r.cache_known = j.contains("cache") && !j["cache"].is_null();
  r.cost = jsonutil::get_number(j, "cost", 0.0);
  r.cost_kind = jsonutil::get<std::string>(j, "cost_kind", "unknown");
  r.latency_ms = jsonutil::get_int(j, "latency", 0);
  r.tool_calls = jsonutil::get_int(j, "toolCalls", 0);
  r.error = jsonutil::get<std::string>(j, "error", "");
  return r;
}

FsResult UsageStore::record(const UsageRow& row) {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  return record(usage_row_to_json(row));
}

FsResult UsageStore::record(const Json& row) {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  std::string err;
  JsonlWriter w(calls_file_.string());
  if (!w.append(row, &err)) return FsResult::error(ErrCode::kIo, err);
  // Keep the water-level cache in sync WITHOUT another disk read: the row we
  // just wrote is the newest one for its session.
  {
    std::lock_guard<std::mutex> lk(cache_mu_);
    std::string sid = jsonutil::get<std::string>(row, "sid", "");
    int64_t in = jsonutil::get_int(row, "in", 0);
    if (!sid.empty() && in > 0) last_in_cache_[sid] = in;
  }
  return FsResult::success();
}

// One-time scan of the log's TAIL, then a map lookup per call.
//
// The water level only needs the most recent row WITH `in` for a session, so the
// scan is a single pass that overwrites as it goes. `cache_loaded_` means "we
// have seen the file as it was at startup"; rows appended later arrive through
// record(). A row written by ANOTHER INSTANCE is not picked up until the next
// process start - acceptable, because the water level is a display/compaction
// hint and the compaction decision also re-reads the real usage when it matters.
//
// TAIL ONLY. calls.jsonl grows without bound (20 MB on this machine) and the
// old full scan parsed every line at startup - that is a big part of the
// reported "启动要等 30 秒". A session that is actually being sent to has a row
// near the end of the file; a session with no row in the tail returns 0 and the
// loop estimates from its history instead (which is what it did before the
// cache existed).
void UsageStore::ensure_last_cache() const {
  if (cache_loaded_) return;
  const size_t kTailBytes = 512 * 1024;
  std::ifstream ifs(calls_file_.string(), std::ios::binary);
  if (!ifs) {
    cache_loaded_ = true;
    return;
  }
  ifs.seekg(0, std::ios::end);
  const std::streamoff size = ifs.tellg();
  std::streamoff from = size > static_cast<std::streamoff>(kTailBytes)
                            ? size - static_cast<std::streamoff>(kTailBytes)
                            : 0;
  ifs.seekg(from, std::ios::beg);
  std::string chunk;
  chunk.resize(static_cast<size_t>(size - from));
  ifs.read(&chunk[0], static_cast<std::streamsize>(chunk.size()));
  chunk.resize(static_cast<size_t>(ifs.gcount()));
  // A tail cut can land mid-line: drop the first (partial) line unless we read
  // from the very beginning.
  size_t pos = 0;
  if (from > 0) {
    size_t nl = chunk.find('\n');
    pos = (nl == std::string::npos) ? chunk.size() : nl + 1;
  }
  while (pos < chunk.size()) {
    size_t nl = chunk.find('\n', pos);
    if (nl == std::string::npos) nl = chunk.size();
    std::string line = chunk.substr(pos, nl - pos);
    pos = nl + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;
    try {
      Json j = Json::parse(line);
      std::string sid = jsonutil::get<std::string>(j, "sid", "");
      int64_t in = jsonutil::get_int(j, "in", 0);
      if (!sid.empty() && in > 0) last_in_cache_[sid] = in;
    } catch (...) {
    }
  }
  cache_loaded_ = true;
}

int64_t UsageStore::last_prompt_tokens(const std::string& sid) const {
  if (sid.empty()) return 0;
  std::lock_guard<std::recursive_mutex> lk(mu_);
  std::lock_guard<std::mutex> lk_cache(cache_mu_);
  ensure_last_cache();
  std::map<std::string, int64_t>::const_iterator it = last_in_cache_.find(sid);
  return it == last_in_cache_.end() ? 0 : it->second;
}

UsageSummary UsageStore::query(const UsageFilter& filter) const {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  UsageSummary sum;
  std::vector<Json> lines;
  uint64_t bad = 0;
  read_jsonl(calls_file_.string(), &lines, &bad);
  sum.bad_lines = bad;
  int64_t cache_reported_in = 0;  // prompt tokens for rows that reported cache
  for (auto& j : lines) {
    UsageRow r = usage_row_from_json(j);
    if (!filter.provider.empty() && r.provider != filter.provider) continue;
    if (!filter.model.empty() && r.model != filter.model) continue;
    if (!filter.sid.empty() && r.sid != filter.sid) continue;
    if (filter.from && r.ts < filter.from) continue;
    if (filter.to && r.ts > filter.to) continue;
    ++sum.calls;
    // The water level / last-model panel need the last call that actually
    // reported usage. A failed call is written without `in`/`out` (provider
    // error or aborted stream); letting it become `sum.last` made the next
    // compaction check read 0 tokens even though the session sat at 81% - the
    // UI showed 81% while no compression ever fired.
    if (r.in > 0 || r.out > 0) {
      if (!sum.has_last || r.ts >= sum.last.ts) {
        sum.last = r;
        sum.has_last = true;
      }
    }
    sum.total_in += r.in;
    sum.total_out += r.out;
    sum.total_cache += r.cache;
    sum.total_cost += r.cost;
    // Cache hit rate. A row that never reported `cache` (older provider, no
    // prompt caching) must not be counted as a miss: only rows with a cache
    // value contribute to the denominator.
    if (j.contains("cache") && !j["cache"].is_null()) {
      sum.cache_reported = true;
      cache_reported_in += r.in;
    }
    if (sum.cost_kind.empty()) sum.cost_kind = r.cost_kind;
    else if (r.cost_kind == "money") sum.cost_kind = "money";  // money 优先
    if (!r.provider.empty() && !r.cost_kind.empty()) {
      sum.cost_kind_by_provider[r.provider] = r.cost_kind;
    }
    std::string key = r.provider + "::" + r.model;
    UsageRow& e = sum.by_provider_model[key];
    e.ts = std::max(e.ts, r.ts);
    e.provider = r.provider;
    e.model = r.model;
    e.in += r.in; e.out += r.out; e.cache += r.cache;
    e.cost += r.cost;
    e.calls += 1;
    if (e.cost_kind.empty()) e.cost_kind = r.cost_kind;
    // Cross-provider rollup by MODEL: the stats page groups by model (the same
    // model served by two providers is one line), while requests are still routed
    // by the provider recorded in the row.
    UsageRow& bm = sum.by_model[r.model];
    bm.ts = std::max(bm.ts, r.ts);
    bm.model = r.model;
    bm.in += r.in; bm.out += r.out; bm.cache += r.cache;
    bm.cost += r.cost;
    bm.calls += 1;
    if (bm.cost_kind.empty()) bm.cost_kind = r.cost_kind;
    int64_t day = r.ts / 86400000;
    UsageRow& d = sum.by_day[day];
    d.in += r.in; d.out += r.out; d.cache += r.cache;
    d.cost += r.cost;
    d.calls += 1;
    if (d.cost_kind.empty()) d.cost_kind = r.cost_kind;
    d.ts = r.ts;
    sum.recent.push_back(r);
  }
  if (sum.cache_reported && cache_reported_in > 0) {
    sum.cache_hit_ratio = static_cast<double>(sum.total_cache) /
                          static_cast<double>(cache_reported_in);
    if (sum.cache_hit_ratio > 1.0) sum.cache_hit_ratio = 1.0;
  }
  // Keep only the newest 50 rows: the panel shows a short tail, and a session
  // with thousands of calls must not be copied wholesale into every response.
  const size_t kRecentMax = 50;
  if (sum.recent.size() > kRecentMax) {
    sum.recent.erase(sum.recent.begin(), sum.recent.end() - kRecentMax);
  }
  return sum;
}

namespace {
std::string csv_escape(std::string s) {
  bool need = false;
  for (char c : s) {
    if (c == '"' || c == ',' || c == '\n' || c == '\r') { need = true; break; }
  }
  std::string out;
  if (need) {
    out.push_back('"');
    for (char c : s) {
      if (c == '"') out += "\"\"";
      else out.push_back(c);
    }
    out.push_back('"');
  } else {
    out = s;
  }
  return out;
}
}  // namespace

FsResult UsageStore::export_csv(const UsageFilter& filter,
                                const ghc::filesystem::path& out_path) const {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  std::vector<Json> lines;
  read_jsonl(calls_file_.string(), &lines, nullptr);
  std::string csv = "provider,model,ts,in,out,cache,cost,cost_kind,latency,toolCalls,error\n";
  for (auto& j : lines) {
    UsageRow r = usage_row_from_json(j);
    if (!filter.provider.empty() && r.provider != filter.provider) continue;
    if (!filter.model.empty() && r.model != filter.model) continue;
    if (!filter.sid.empty() && r.sid != filter.sid) continue;
    if (filter.from && r.ts < filter.from) continue;
    if (filter.to && r.ts > filter.to) continue;
    csv += csv_escape(r.provider) + "," + csv_escape(r.model) + "," +
           std::to_string(r.ts) + "," + std::to_string(r.in) + "," +
           std::to_string(r.out) + "," + std::to_string(r.cache) + "," +
           std::to_string(r.cost) + "," + csv_escape(r.cost_kind) + "," +
           std::to_string(r.latency_ms) + "," + std::to_string(r.tool_calls) + "," +
           csv_escape(r.error) + "\n";
  }
  ghc::filesystem::path parent = out_path.parent_path();
  if (!parent.empty() && !ghc::filesystem::exists(parent)) {
    ghc::filesystem::create_directories(parent);
  }
  std::ofstream ofs(out_path.string(), std::ios::binary | std::ios::trunc);
  if (!ofs) return FsResult::error(ErrCode::kIo, "cannot open csv: " + out_path.string());
  ofs << csv;
  ofs.flush();
  if (!ofs) return FsResult::error(ErrCode::kIo, "csv write failed: " + out_path.string());
  return FsResult::success();
}

FsResult UsageStore::purge_older_than_days(int days) {
  std::lock_guard<std::recursive_mutex> lk(mu_);
  if (days <= 0) return FsResult::success();
  if (!ghc::filesystem::exists(calls_file_)) return FsResult::success();
  int64_t now = static_cast<int64_t>(std::time(nullptr)) * 1000;
  int64_t cutoff = now - static_cast<int64_t>(days) * 86400000;
  std::vector<Json> lines;
  read_jsonl(calls_file_.string(), &lines, nullptr);
  std::string err;
  ghc::filesystem::path tmp = ghc::filesystem::path(calls_file_.string() + ".tmp");
  JsonlWriter w(tmp.string());
  bool ok = true;
  for (auto& j : lines) {
    int64_t ts = jsonutil::get_int(j, "ts", 0);
    if (ts > 0 && ts < cutoff) continue;  // 太旧删除
    if (!w.append(j, &err)) { ok = false; break; }
  }
  w.close();
  if (!ok) {
    ghc::filesystem::remove(tmp);
    return FsResult::error(ErrCode::kIo, "purge rewrite failed: " + err);
  }
  std::error_code ec;
  ghc::filesystem::rename(tmp, calls_file_, ec);
  if (ec) {
    ghc::filesystem::remove(tmp);
    return FsResult::error(ErrCode::kIo, "purge rename failed: " + ec.message());
  }
  return FsResult::success();
}

}  // namespace fs