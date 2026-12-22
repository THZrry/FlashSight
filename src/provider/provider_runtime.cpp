// provider_runtime.cpp - usage recording + retry + failure counting
#include "provider_runtime.hpp"

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#else
#include <ctime>
#endif

namespace fs {

namespace {
WallClock g_default_clock;
}  // namespace

ProviderRuntime::ProviderRuntime(const ProviderConn& conn, const NetClient* net,
                                 UsageStore* usage, const Clock* clock)
    : conn_(conn), net_(net), usage_(usage), clock_(clock) {
  if (!clock_) clock_ = &g_default_clock;
}

bool ProviderRuntime::should_retry(const FsResult& r, const ChatResponse& resp,
                                   int attempt) const {
  // NO ATTEMPT CAP HERE. The attempt budget is decided by the caller
  // (ProviderRuntime::call), because it differs between an attended and an
  // unattended run. Capping here at policy_.max_retries made
  // unattended_max_retries dead code: `call` raised the budget but this
  // predicate still said no after the third attempt.
  (void)attempt;
  if (r.code == ErrCode::kCancelled) return false;
  // Retry is the DEFAULT for a failed request, not an opt-in for three codes.
  // A relay that answers 502, 429, a truncated stream or an empty_error reply is
  // exactly the unstable case the setting exists for; the old predicate only
  // retried timeout/network/5xx, so "3 retries" did nothing for most failures.
  //
  //   * insufficient balance or quota (waiting cannot add credit);
  //   * DNS / TLS (deterministic: the same request cannot start working).
  const int status = resp.http_status;
  if (status == 400 || status == 401 || status == 403 || status == 404 ||
      status == 422) {
    return false;
  }
  std::string msg = r.message;
  if (!resp.error.empty()) {
    if (!msg.empty()) msg += " ";
    msg += resp.error;
  }
  for (size_t i = 0; i < msg.size(); ++i) {
    if (msg[i] >= 'A' && msg[i] <= 'Z') msg[i] = static_cast<char>(msg[i] - 'A' + 'a');
  }
  // ONLY GENUINELY TERMINAL ANSWERS ARE EXCLUDED.
  //
  // A transport failure is TRANSIENT by default: a relay that flaps, a link
  // that drops for a second, a load balancer that refuses one connection. Those
  // used to be listed here ("could not establish connection", "connection
  // refused", "network is unreachable"), which meant the most common relay
  // failure was never retried at all - the "Network io failed 出现的太频繁了"
  // report. Retrying them is bounded by the attempt count and the total time
  // budget (see RetryPolicy::retry_budget_ms), so a truly dead host costs a few
  // seconds and then fails anyway.
  // BLACKLIST, NOT A WHITELIST: retry everything except what provably cannot
  // start working by waiting.
  //
  // Only two classes qualify:
  //   * credit / quota / balance — waiting cannot add credit;
  //   * the NAME does not resolve, or the machine is offline — the same request
  //     cannot reach the same host a second later.
  //
  // TLS and "host unreachable" are NOT on this list. Both are ordinary transport
  // failures: a relay restarts, a load balancer serves a stale cert for a moment,
  // a middlebox drops the ClientHello or one route. Treating them as terminal
  // killed a whole session on one bad handshake ("SSL connection failed 又断掉了
  // 一整个会话"). They are retried, and the attempt/time budget bounds them.
  static const char* kNoRetry[] = {
      // credit / quota: waiting cannot add credit
      "insufficient", "balance", "quota", "credit", "billing",
      "余额", "额度",
      // name resolution / offline: deterministic, the host cannot be reached
      "could not resolve", "name or service not known", "getaddrinfo",
      "no address associated", "unsupported address family",
      "failed to bind ip address", "offline",
  };
  for (size_t k = 0; k < sizeof(kNoRetry) / sizeof(kNoRetry[0]); ++k) {
    if (msg.find(kNoRetry[k]) != std::string::npos) return false;
  }
  // failure that produced no output (the caller checks `emitted` separately).
  (void)policy_.retry_on_network;
  (void)policy_.retry_on_5xx;
  return true;
}

void ProviderRuntime::record_usage(const ChatRequest& req, const ChatResponse& resp,
                                   bool ok) {
  if (!usage_) return;
  UsageRow row;
  row.ts = clock_->now_ms();
  row.sid = req.session_id;
  row.provider = conn_.id;
  row.model = req.model;
  row.in = resp.in_tokens;
  row.out = resp.out_tokens;
  row.cache = resp.cache_tokens;
  row.cache_known = resp.cache_known;
  row.cost = resp.cost;
  row.cost_kind = resp.cost_kind;
  row.latency_ms = resp.latency_ms;
  row.tool_calls = static_cast<int64_t>(resp.tool_calls.size());
  row.error = ok ? "" : resp.error;
  usage_->record(row);
}

namespace {
// Did the stream produce anything the user can SEE? A drop during reasoning
// leaves only the UI's zero-width "typing" placeholder in `text`; treating that
// as a partial answer made the provider return a RESUMABLE stop ("interrupted")
// for a reply that had no content at all, and the loop then ended the turn as a
// normal, successful one carrying the raw token - the "结束原因：interrupted"
// report. No visible text means the same thing as no text: a failure.
bool has_visible_text(const std::string& s) {
  for (size_t i = 0; i < s.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    // U+200B..U+200D (E2 80 8B..8D) and U+FEFF (EF BB BF).
    if (c == 0xE2 && i + 2 < s.size() &&
        static_cast<unsigned char>(s[i + 1]) == 0x80 &&
        (static_cast<unsigned char>(s[i + 2]) == 0x8B ||
         static_cast<unsigned char>(s[i + 2]) == 0x8C ||
         static_cast<unsigned char>(s[i + 2]) == 0x8D)) {
      i += 2;
      continue;
    }
    if (c == 0xEF && i + 2 < s.size() &&
        static_cast<unsigned char>(s[i + 1]) == 0xBB &&
        static_cast<unsigned char>(s[i + 2]) == 0xBF) {
      i += 2;
      continue;
    }
    return true;
  }
  return false;
}

void sleep_ms(int64_t ms) {
  if (ms <= 0) return;
#if defined(_WIN32)
  Sleep(static_cast<DWORD>(ms));
#else
  struct timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (ms % 1000) * 1000000L;
  nanosleep(&ts, nullptr);
#endif
}

// Sleep in short slices so a 中止 during backoff returns at once instead of
// sitting out the remaining wait. Returns false when cancelled.
bool sleep_interruptible(int64_t ms, const std::function<bool()>& cancel,
                         const std::function<void(int64_t)>& sleep_fn) {
  const int64_t kSlice = 50;
  int64_t left = ms;
  while (left > 0) {
    if (cancel && cancel()) return false;
    const int64_t step = left < kSlice ? left : kSlice;
    if (sleep_fn) {
      sleep_fn(step);
    } else {
      sleep_ms(step);
    }
    left -= step;
  }
  return !(cancel && cancel());
}
}  // namespace

FsResult ProviderRuntime::call(const ChatRequest& req, ChatResponse* out,
                               const StreamDeltaFn& on_delta) {
  if (!out) return FsResult::error(ErrCode::kInvalidArg, "null response");
  ProviderClient client(conn_, net_);
  ++failures_.total_calls;
  // A FAILURE BUDGET, NOT JUST A RETRY COUNT.
  //
  // `max_retries` alone is the wrong knob for an unattended run: three attempts
  // with 1/2/4 s of backoff give up after 7 seconds, which is nothing against a
  // relay that flaps for a minute. A failure here ends the whole turn and (in
  // auto mode) the whole run, so the budget is measured in TIME as well.
  const int64_t started = clock_->now_ms();
  // An unattended run gets the LONG budget: nobody is there to press 继续, and a
  // relay that flaps for ten minutes must not end the whole run.
  const int64_t budget = req.unattended ? policy_.unattended_retry_budget_ms
                                        : policy_.retry_budget_ms;
  // max_retries counts RETRIES, not attempts: 3 means one initial call plus
  // three more. The old predicate (`attempt >= max_retries`) had that shape, and
  // the attended budget must keep it.
  const int max_attempts =
      (req.unattended ? policy_.unattended_max_retries : policy_.max_retries) + 1;
  for (int attempt = 0;; ++attempt) {
    ChatResponse attempt_out;
    // Has this attempt already shown the user something? A relay that dies
    // MID-STREAM leaves those bytes on screen, and replaying the reply from the
    // start would duplicate the visible half of the answer. Retry only while
    // nothing has been emitted.
    bool emitted = false;
    StreamDeltaFn attempt_delta;
    if (on_delta) {
      const StreamDeltaFn& cb = on_delta;
      attempt_delta = [&emitted, cb](const std::string& piece) {
        emitted = true;
        cb(piece);
      };
    }
    ChatRequest attempt_req = req;
    if (req.reasoning_delta) {
      const auto& cb = req.reasoning_delta;
      attempt_req.reasoning_delta = [&emitted, cb](const std::string& piece) {
        emitted = true;
        cb(piece);
      };
    }
    FsResult r = client.chat(attempt_req, &attempt_out, attempt_delta);
    record_usage(req, attempt_out, r.ok() && attempt_out.error.empty());
    // A cancelled transfer (user 中止, or the no-progress watchdog) must not be
    // retried: the caller asked to stop, and retrying a hung relay just restarts
    // the same ten-minute wait.
    if (req.cancel && req.cancel()) {
      out->error = attempt_out.error.empty()
                       ? std::string("request cancelled or made no progress")
                       : attempt_out.error;
      return r.ok() ? FsResult::error(ErrCode::kCancelled, out->error) : r;
    }
    if (r.ok() && attempt_out.error.empty()) {
      failures_.consecutive_failures = 0;
      *out = std::move(attempt_out);
      return r;
    }
    ++failures_.consecutive_failures;
    if (emitted) {
      // The visible half is already on screen; replaying would duplicate it.
      //
      // But a mid-stream drop is NOT a finished answer, and in an unattended
      // run reporting it as a failure ends the turn AND the whole run. So the
      // partial answer goes back as a RESUMABLE stop: the loop pushes it into
      // the context and asks the model to continue from there (the same path a
      // server-side truncation takes).
      //
      // TOOL CALLS DO NOT MAKE THIS UNSAFE. They used to: a half-built argument
      // cannot be executed, so a drop during a tool call failed the whole turn -
      // which is why LONG tasks (the ones that always have tool calls in flight)
      // died on every "Network io failed". The fix is to DROP the incomplete
      // calls and resume from the text: the model re-emits them on the
      // continuation, and an unexecutable fragment is never worth losing the run.
      // A call is complete only when it has a name AND parseable arguments.
      if (!attempt_out.tool_calls.empty()) {
        Json complete = Json::array();
        for (size_t i = 0; i < attempt_out.tool_calls.size(); ++i) {
          const Json& c = attempt_out.tool_calls[i];
          std::string name = jsonutil::get<std::string>(c, "name", "");
          if (name.empty() && c.contains("function")) {
            name = jsonutil::get<std::string>(c["function"], "name", "");
          }
          if (name.empty()) continue;
          std::string args = jsonutil::get<std::string>(c, "arguments", "");
          if (args.empty() && c.contains("function")) {
            args = jsonutil::get<std::string>(c["function"], "arguments", "");
          }
          // An empty argument string is legitimate (a no-arg tool); anything
          // else must parse, or it is a fragment of a stream that was cut.
          if (!args.empty()) {
            bool ok_args = false;
            try {
              Json::parse(args);
              ok_args = true;
            } catch (...) {
              ok_args = false;
            }
            if (!ok_args) continue;
          }
          complete.push_back(c);
        }
        attempt_out.tool_calls = complete;
      }
      const bool resumable = has_visible_text(attempt_out.text) &&
                             should_retry(r, attempt_out, attempt);
      if (resumable) {
        *out = std::move(attempt_out);
        out->error.clear();
        out->stop_reason = "interrupted";
        return FsResult::success();
      }
      out->error = attempt_out.error.empty() ? r.message : attempt_out.error;
      return r.ok() ? r : FsResult::error(r.code, out->error);
    }
    if (attempt + 1 >= max_attempts || !should_retry(r, attempt_out, attempt)) {
      out->error = attempt_out.error.empty() ? r.message : attempt_out.error;
      return r.ok() ? r : FsResult::error(r.code, out->error);
    }
    // Exponential backoff, capped, and bounded by the TOTAL budget. Jitter
    // spreads several sessions that failed at the same moment instead of
    // retrying them in lockstep against the same relay.
    int64_t wait = policy_.backoff_ms;
    for (int i = 0; i < attempt && wait < policy_.max_backoff_ms; ++i) {
      wait *= 2;
    }
    if (wait > policy_.max_backoff_ms) wait = policy_.max_backoff_ms;
    if (policy_.jitter_ms > 0) {
      // Deterministic per attempt, so a test can predict it.
      const int64_t j = (policy_.jitter_ms * ((attempt * 37) % 100)) / 100;
      wait += j;
    }
    if (budget > 0) {
      const int64_t elapsed = clock_->now_ms() - started;
      if (elapsed + wait > budget) {
        out->error = attempt_out.error.empty() ? r.message : attempt_out.error;
        return r.ok() ? r : FsResult::error(r.code, out->error);
      }
    }
    if (!sleep_interruptible(wait, req.cancel, policy_.sleep_fn)) {
      out->error = "request cancelled while waiting to retry";
      return FsResult::error(ErrCode::kCancelled, out->error);
    }
    // The wait itself is time spent: a fake clock only advances if the sleep
    // hook does it, and the budget below must see that time.
  }
}

}  // namespace fs
