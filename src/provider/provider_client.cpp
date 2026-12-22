// provider_client.cpp - 按形态构造请求 + 解析响应（网络走 NetClient，可桩）
#include "provider_client.hpp"

#include <chrono>

namespace fs {

namespace {

// Build the error string for a non-2xx response.
//
// The status code alone is not actionable: every provider explains the problem
// in the body ({"error":{"message":"tools[3].function.name: string does not
// match pattern..."}}), and the UI shows this string to the user. Keeping a
// readable excerpt turns "http 400" into "http 400: tools[3]... invalid name",
// which is the difference between a guess and a fix.
std::string http_error_text(const HttpResponse& resp) {
  std::string text = "http " + std::to_string(resp.status);
  std::string body = resp.body;
  if (body.empty()) return text;
  // Prefer the provider's structured message when there is one.
  try {
    Json j = Json::parse(body);
    if (j.is_object()) {
      if (j.contains("error")) {
        const Json& e = j["error"];
        if (e.is_object()) {
          std::string m = jsonutil::get<std::string>(e, "message", "");
          if (!m.empty()) body = m;
        } else if (e.is_string()) {
          body = e.get<std::string>();
        }
      } else if (j.contains("message") && j["message"].is_string()) {
        body = j["message"].get<std::string>();
      }
    }
  } catch (...) {
    // Not JSON (a proxy's HTML error page): use the raw body.
  }
  // One line, bounded: the toast is not a log viewer.
  std::string flat;
  for (char c : body) flat.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
  size_t start = flat.find_first_not_of(' ');
  if (start != std::string::npos) flat = flat.substr(start);
  const size_t kMax = 400;
  if (flat.size() > kMax) flat = flat.substr(0, kMax) + "…";
  if (flat.empty()) return text;
  return text + ": " + flat;
}

// Apply a `usage` object to the response. ONE place reads these numbers, so the
// streamed tail chunk, the final content chunk and the plain JSON body cannot
// disagree - the streamed path used to read only `prompt_tokens_cached`, which
// no real provider sends, so the cache-hit rate stayed empty forever.
void apply_usage(const Json& u, ChatResponse* out) {
  if (!out || !u.is_object()) return;
  // Chat Completions says prompt/completion_tokens; the Responses API says
  // input/output_tokens. Both reach the same fields so the water level and the
  // cache-hit rate work for either shape.
  int64_t pin = jsonutil::get_int(u, "prompt_tokens", 0);
  if (pin <= 0) pin = jsonutil::get_int(u, "input_tokens", 0);
  int64_t pout = jsonutil::get_int(u, "completion_tokens", 0);
  if (pout <= 0) pout = jsonutil::get_int(u, "output_tokens", 0);
  if (pin > 0) out->in_tokens = pin;
  if (pout > 0) out->out_tokens = pout;
  // Any of these keys means the endpoint reports caching at all. The flag is
  // what separates "0% cached" from "the provider never said".
  bool any_cache_field = u.contains("prompt_tokens_cached") ||
                         u.contains("prompt_cache_hit_tokens") ||
                         u.contains("prompt_cache_miss_tokens") ||
                         u.contains("cache_read_input_tokens") ||
                         u.contains("cached_input_tokens") ||
                         (u.contains("prompt_tokens_details") &&
                          u["prompt_tokens_details"].is_object() &&
                          u["prompt_tokens_details"].contains("cached_tokens")) ||
                         (u.contains("input_tokens_details") &&
                          u["input_tokens_details"].is_object() &&
                          u["input_tokens_details"].contains("cached_tokens"));
  if (any_cache_field) out->cache_known = true;
  int64_t pcache = jsonutil::get_int(u, "prompt_tokens_cached", 0);
  if (pcache == 0 && u.contains("cached_input_tokens")) {
    pcache = jsonutil::get_int(u, "cached_input_tokens", 0);  // Responses API
  }
  if (pcache == 0 && u.contains("prompt_cache_hit_tokens")) {
    pcache = jsonutil::get_int(u, "prompt_cache_hit_tokens", 0);  // DeepSeek
  }
  if (pcache == 0 && u.contains("prompt_tokens_details") &&
      u["prompt_tokens_details"].is_object()) {
    pcache = jsonutil::get_int(u["prompt_tokens_details"], "cached_tokens", 0);
  }
  if (pcache == 0 && u.contains("input_tokens_details") &&
      u["input_tokens_details"].is_object()) {
    pcache = jsonutil::get_int(u["input_tokens_details"], "cached_tokens", 0);
  }
  if (pcache == 0 && u.contains("cache_read_input_tokens")) {  // Anthropic
    pcache = jsonutil::get_int(u, "cache_read_input_tokens", 0);
  }
  if (pcache > 0) out->cache_tokens = pcache;
  // "Cached input / total input" is the only honest hit rate. When a provider
  // reports a MISS count but no hit count, derive the hit side.
  if (pcache == 0 && pin > 0 && u.contains("prompt_cache_miss_tokens")) {
    int64_t miss = jsonutil::get_int(u, "prompt_cache_miss_tokens", 0);
    if (miss > 0 && miss < pin) out->cache_tokens = pin - miss;
  }
}

// Fill text / usage / tool calls from an OpenAI Responses API object. `body`
// is either the plain /responses JSON or a streamed `response.completed` frame
// (which nests the real object under "response"). When `take_text` is false the
// text was already delivered as `response.output_text.delta` events and only
// usage/tool calls are wanted.
void apply_response_payload(const Json& body, ChatResponse* out, bool take_text) {
  if (!out || !body.is_object()) return;
  const Json& r = (body.contains("response") && body["response"].is_object())
                      ? body["response"] : body;
  if (r.contains("usage")) apply_usage(r["usage"], out);
  Json output = r.contains("output") && r["output"].is_array()
                    ? r["output"] : Json::array();
  for (size_t i = 0; i < output.size(); ++i) {
    const Json& item = output[i];
    if (!item.is_object()) continue;
    std::string type = jsonutil::get<std::string>(item, "type", "");
    if (type == "function_call") {
      Json call = Json::object();
      std::string id = jsonutil::get<std::string>(item, "call_id", "");
      if (id.empty()) id = jsonutil::get<std::string>(item, "id", "");
      call["id"] = id;
      call["name"] = jsonutil::get<std::string>(item, "name", "");
      // Arguments are a JSON string in the Responses API; normalize_tool_call
      // parses a string top-level "args" too.
      call["args"] = jsonutil::get<std::string>(item, "arguments", "");
      if (!call["name"].get<std::string>().empty()) out->tool_calls.push_back(call);
      continue;
    }
    if (!take_text) continue;
    Json content = item.contains("content") && item["content"].is_array()
                       ? item["content"] : Json::array();
    for (size_t c = 0; c < content.size(); ++c) {
      if (!content[c].is_object()) continue;
      std::string ct = jsonutil::get<std::string>(content[c], "type", "");
      if (ct == "output_text" || ct == "text") {
        out->text += jsonutil::get<std::string>(content[c], "text", "");
      }
    }
  }
}

}  // namespace

std::string mask_secret(const std::string& s) {
  if (s.size() <= 8) return std::string(s.size(), '*');
  return s.substr(0, 4) + "****" + s.substr(s.size() - 4);
}

ProviderClient::ProviderClient(const ProviderConn& conn, const NetClient* net)
    : conn_(conn), net_(net) {}

FsResult ProviderClient::chat(const ChatRequest& req, ChatResponse* out,
                              const StreamDeltaFn& on_delta) const {
  if (!out) return FsResult::error(ErrCode::kInvalidArg, "null response");
  auto t0 = std::chrono::steady_clock::now();
  FsResult r;
  switch (conn_.kind) {
    case ApiKind::kOpenAIChat:
    case ApiKind::kCustom:
    case ApiKind::kPlan:  // legacy value: same chat shape, session header set
      r = chat_openai_chat(req, out, on_delta);
      break;
    case ApiKind::kOpenAIResponse:
      r = chat_openai_response(req, out, on_delta);
      break;
    case ApiKind::kAnthropic:
      r = chat_anthropic(req, out, on_delta);
      break;
    default:
      r = FsResult::error(ErrCode::kNotSupported, "unknown api kind");
      break;
  }
  out->latency_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
  return r;
}

// ----- OpenAI Chat Completions -----
// 自定义头的值里可以写 {{SESSION}}，替换成当前会话 id。这样 opencode 系的
// 会话亲和头和 Azure 的 api-key 走同一条路径：都是"模板预填的一条普通头"，
// 没有"某种供应商才有的隐藏开关"。
namespace {
std::string subst_session(const std::string& v, const std::string& sid) {
  std::string out = v;
  const std::string k = "{{SESSION}}";
  size_t p = 0;
  while ((p = out.find(k, p)) != std::string::npos) {
    out.replace(p, k.size(), sid);
    p += sid.size();
  }
  return out;
}

// ---- SSE (text/event-stream) line splitter -------------------------------
// The body arrives in arbitrary read-sized chunks, so a `data:` line can be cut
// in half. Buffer until a newline, and keep the remainder for the next chunk.
class SseReader {
 public:
  // Returns each complete `data:` payload (the JSON after "data: ").
  void feed(const char* data, size_t len, std::vector<std::string>* out) {
    buf_.append(data, len);
    size_t start = 0;
    for (;;) {
      size_t nl = buf_.find('\n', start);
      if (nl == std::string::npos) break;
      std::string line = buf_.substr(start, nl - start);
      start = nl + 1;
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.compare(0, 5, "data:") != 0) continue;   // event:/id:/comments
      std::string payload = line.substr(5);
      if (!payload.empty() && payload[0] == ' ') payload.erase(0, 1);
      out->push_back(payload);
    }
    buf_.erase(0, start);
  }

 private:
  std::string buf_;
};

// Streaming tool calls arrive as fragments: {index, id?, function{name?,
// arguments?}} where only the FIRST fragment carries id/name and the arguments
// are concatenated across fragments. Merge them into the same shape as a
// non-streaming response so the rest of the loop cannot tell the difference.
void merge_tool_call_deltas(const Json& deltas, Json* acc) {
  if (!acc) return;
  if (!acc->is_array()) *acc = Json::array();
  for (size_t i = 0; i < deltas.size(); ++i) {
    const Json& d = deltas[i];
    if (!d.is_object()) continue;
    int64_t idx = jsonutil::get_int(d, "index", -1);
    if (idx < 0) idx = static_cast<int64_t>(acc->size());
    while (static_cast<int64_t>(acc->size()) <= idx) acc->push_back(Json::object());
    Json& slot = (*acc)[static_cast<size_t>(idx)];
    if (!slot.is_object()) slot = Json::object();
    std::string id = jsonutil::get<std::string>(d, "id", "");
    if (!id.empty()) slot["id"] = id;
    std::string type = jsonutil::get<std::string>(d, "type", "");
    if (!type.empty()) slot["type"] = type;
    if (d.contains("function") && d["function"].is_object()) {
      const Json& f = d["function"];
      if (!slot.contains("function") || !slot["function"].is_object()) {
        slot["function"] = Json::object();
      }
      std::string name = jsonutil::get<std::string>(f, "name", "");
      if (!name.empty()) slot["function"]["name"] = name;
      std::string args = jsonutil::get<std::string>(f, "arguments", "");
      if (!args.empty()) {
        std::string prev = jsonutil::get<std::string>(slot["function"],
                                                      "arguments", "");
        slot["function"]["arguments"] = prev + args;
      }
    }
  }
}
}  // namespace

// The composer's fallback ladder is disable/enable, because a model with no
// configured levels has no known vocabulary. No provider accepts those words
// verbatim: OpenAI wants minimal/low/medium/high, Anthropic has no named levels
// at all, and anything else treats an unknown effort as a 400. Normalise here,
// at the single place that talks to the wire:
//   disable -> omit the field entirely (off means "no reasoning hint")
//   enable  -> a middling named level, the safest thing a reasoning model accepts
// It returns "" when the field should be omitted.
std::string wire_thinking(const std::string& v) {
  if (v.empty()) return "";
  if (v == "disable" || v == "disabled" || v == "off" || v == "none") return "";
  if (v == "enable" || v == "enabled" || v == "on") return "medium";
  return v;
}

FsResult ProviderClient::chat_openai_chat(const ChatRequest& req, ChatResponse* out,
                                          const StreamDeltaFn& on_delta) const {
  Json body = Json::object();
  body["model"] = req.model;
  body["messages"] = req.messages;
  if (!req.tools.is_null() && !req.tools.empty()) body["tools"] = req.tools;
  // Reasoning effort: only sent when the caller picked a level. Sending it to a
  // model that has no levels is a 400, so an empty value must mean "omit".
  std::string effort = wire_thinking(req.thinking);
  if (!effort.empty()) body["reasoning_effort"] = effort;
  body["temperature"] = req.temperature;
  // Only sent when the caller knows a real limit (the model's max_output or
  // its context window). 0 = unknown -> omit, so the API uses the model's own
  // default instead of a number we invented.
  const int64_t out_limit =
      req.limit_output_tokens ? req.max_tokens : req.output_budget;
  if (out_limit > 0) body["max_tokens"] = out_limit;
  body["stream"] = req.stream;
  if (req.stream) {
    // Without this a streamed reply carries no usage block, so every streamed
    // call recorded 0 prompt tokens - which is what made the context water
    // level disappear (-1%) after the first streamed turn. Supported by
    // [OI]-compatible endpoints (DeepSeek included).
    body["stream_options"] = Json{{"include_usage", true}};
  }
  // 供应商特有的请求体字段（浅合并；不覆盖上面构造好的标准字段，除非用户
  // 明确写了同名字段——那正是"自定义 body"的意义）
  if (conn_.body_override.is_object()) {
    for (auto it = conn_.body_override.begin(); it != conn_.body_override.end(); ++it) {
      body[it.key()] = it.value();
    }
  }

  HttpRequest http;
  http.method = "POST";
  http.url = conn_.base_url + "/chat/completions";
  http.headers["Content-Type"] = "application/json";
  http.headers["Authorization"] = "Bearer " + conn_.api_key;
  // 会话亲和头：这是供应商的一个开关（opencode 系端点需要），不是请求形态
  if (conn_.send_session) {
    if (!req.session_id.empty()) {
      http.headers["x-opencode-session"] = req.session_id;
      http.headers["x-opencode-session-id"] = req.session_id;
    }
    http.headers["x-opencode-client"] = "flashsight";
  }
  for (auto& kv : conn_.custom_headers) {
    http.headers[kv.first] = subst_session(kv.second, req.session_id);
  }
  http.body = dump_safe(body);  // bad bytes in history must not abort the request
  http.timeout_ms = 120000;
  http.cancel = req.cancel;

  HttpResponse resp;
  FsResult nr;
  // Some servers ignore "stream": true and answer with one complete JSON body.
  // The SSE reader sees no "data:" lines at all in that case, so fall back to
  // parsing the body as a normal response - otherwise the reply silently
  // vanished (the tests caught exactly this).
  bool saw_sse = false;
  if (req.stream) {
    // Real streaming: each SSE delta is parsed as it arrives and handed to
    // on_delta immediately, so the UI renders while the model is still talking.
    SseReader reader;
    nr = net_->request_stream(http, [&](const char* data, size_t len) {
      // 停止生成: drop the connection instead of reading an answer nobody wants.
      // Returning false aborts the transfer (NetClient::request_stream contract).
      if (req.cancel && req.cancel()) return false;
      std::vector<std::string> payloads;
      reader.feed(data, len, &payloads);
      if (!payloads.empty()) saw_sse = true;
      for (size_t i = 0; i < payloads.size(); ++i) {
        if (payloads[i] == "[DONE]") continue;
        try {
          Json d = Json::parse(payloads[i]);
          Json choices = d.contains("choices") && d["choices"].is_array()
                             ? d["choices"] : Json::array();
          if (choices.empty()) {
            // A usage-only tail chunk (stream_options.include_usage, or a
            // provider that appends it after [DONE]). This is the ONLY place a
            // streamed reply reports prompt tokens, so it feeds the context
            // water level AND the cache-hit rate.
            if (d.contains("usage")) apply_usage(d["usage"], out);
            continue;
          }
          const Json& ch = choices[0];
          // Some endpoints attach usage to the final content chunk instead.
          if (d.contains("usage")) apply_usage(d["usage"], out);
          // finish_reason arrives on the LAST content chunk (and is null on all
          // the others). Recording it is what lets the UI say WHY a reply ended
          // instead of pretending a truncated stream was a finished answer.
          std::string fr = jsonutil::get<std::string>(ch, "finish_reason", "");
          if (!fr.empty()) out->stop_reason = fr;
          Json delta = ch.contains("delta") && ch["delta"].is_object()
                           ? ch["delta"] : Json::object();
          std::string reasoning =
              jsonutil::get<std::string>(delta, "reasoning_content", "");
          if (reasoning.empty()) {
            reasoning = jsonutil::get<std::string>(delta, "reasoning", "");
          }
          if (!reasoning.empty()) {
            out->thinking += reasoning;
            if (req.reasoning_delta) req.reasoning_delta(reasoning);
          }
          std::string piece = jsonutil::get<std::string>(delta, "content", "");
          if (!piece.empty()) {
            out->text += piece;
            if (on_delta) on_delta(piece);
          }
          // Tool calls also arrive incrementally (index + partial arguments).
          // They are accumulated but NOT forwarded: the UI shows them once the
          // turn ends, and a half-built JSON argument is not renderable.
          if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
            merge_tool_call_deltas(delta["tool_calls"], &out->tool_calls);
          }
        } catch (...) {
          // A malformed delta must not kill the stream.
        }
      }
      return true;
    }, &resp);
    if (!nr.ok()) {
      // A transfer WE aborted is not a network failure: report it as a
      // cancellation so the loop can park the turn instead of calling it broken.
      if (req.cancel && req.cancel()) {
        return FsResult::error(ErrCode::kCancelled, "stopped by user");
      }
      return nr;
    }
  } else {
    nr = net_->request(http, &resp);
  }
  if (!nr.ok()) return nr;
  out->http_status = resp.status;
  if (resp.status == 402) {
    out->error = "quota exhausted (402 balance-zero)";
    return FsResult::error(ErrCode::kRemote, out->error);
  }
  if (resp.status == 429) {
    out->error = "rate limited (429)";
    return FsResult::error(ErrCode::kRemote, out->error);
  }
  if (resp.status != 200) {
    // Keep the server's own message. "http 400" alone is undiagnosable: the
    // reason (an illegal tool name, an unsupported field, a bad model id) is
    // only ever in the response body, and dropping it turned a one-line fix
    // into a guessing game.
    out->error = http_error_text(resp);
    return FsResult::error(ErrCode::kRemote, out->error);
  }
  // Streaming already accumulated the text - unless the server ignored
  // "stream": true and sent one plain JSON body, in which case saw_sse is false
  // and the normal parse below is the only way to get the reply.
  if (req.stream && saw_sse) return FsResult::success();
  try {
    Json j = Json::parse(resp.body);
    // text 累积
    Json choices = j.contains("choices") && j["choices"].is_array()
                       ? j["choices"] : Json::array();
    if (!choices.empty()) {
      Json msg = choices[0].contains("message") ? choices[0]["message"] : Json::object();
      out->text = jsonutil::get<std::string>(msg, "content", "");
      out->thinking = jsonutil::get<std::string>(msg, "reasoning_content", "");
      if (out->thinking.empty()) {
        out->thinking = jsonutil::get<std::string>(msg, "reasoning", "");
      }
      // Non-streaming replies carry the reason on the choice, not the message.
      std::string fr = jsonutil::get<std::string>(choices[0], "finish_reason", "");
      if (!fr.empty()) out->stop_reason = fr;
      // tool_calls（P3 解析执行）
      if (msg.contains("tool_calls") && msg["tool_calls"].is_array()) {
        out->tool_calls = msg["tool_calls"];
      }
    }
    // usage (also fills the cache-hit side: prompt_cache_hit_tokens,
    // prompt_tokens_details.cached_tokens, cache_read_input_tokens)
    Json u = j.contains("usage") && j["usage"].is_object() ? j["usage"] : Json::object();
    apply_usage(u, out);
    // Cost. Only what the ENDPOINT reports is shown: a number computed from
    // hard-coded list prices looks exactly like a bill, and reconciling it
    // against a real invoice is a losing game (prices change, discounts exist,
    // cache billing differs per provider). So:
    //   * a `cost` field (opencode/Zen style) or `usage.cost` (OpenRouter),
    //   * otherwise quota / unknown - never a guess.
    double reported = -1.0;
    std::string cost_str = jsonutil::get<std::string>(j, "cost", "");
    if (!cost_str.empty()) {
      if (cost_str == "0" || cost_str == "0.0" || cost_str == "0.00000000") {
        out->cost_kind = "quota";
        out->cost = 0.0;
        reported = 0.0;
      } else {
        try {
          reported = std::stod(cost_str);
        } catch (...) {
          reported = -1.0;
        }
      }
    }
    if (reported < 0 && u.contains("cost") && u["cost"].is_number()) {
      reported = u["cost"].get<double>();
    }
    if (reported >= 0) {
      out->cost = reported;
      if (out->cost_kind != "quota") out->cost_kind = "money";
    } else if (conn_.has_quota) {
      out->cost_kind = conn_.quota_kind;
      out->cost = conn_.quota_value;
    } else {
      out->cost_kind = "unknown";
      out->cost = 0.0;
    }
    // The server ignored "stream": true and sent one complete body. Push it as
    // a single delta so a streaming consumer still renders it.
    if (req.stream && on_delta && !out->text.empty()) on_delta(out->text);
    return FsResult::success();
  } catch (...) {
    out->error = "response parse failed";
    return FsResult::error(ErrCode::kParse, out->error);
  }
}

// ----- OpenAI Response API -----
FsResult ProviderClient::chat_openai_response(const ChatRequest& req, ChatResponse* out,
                                              const StreamDeltaFn& on_delta) const {
  Json body = Json::object();
  body["model"] = req.model;
  body["input"] = req.messages;  // Response API 用 input 数组
  if (!req.tools.is_null() && !req.tools.empty()) body["tools"] = req.tools;
  // The Responses API names the same knob `reasoning.effort`, as a nested object.
  // It was simply missing here, so picking a thinking level on an
  // OpenAI-Responses provider did nothing.
  std::string effort = wire_thinking(req.thinking);
  if (!effort.empty()) body["reasoning"] = Json{{"effort", effort}};
  const int64_t out_limit =
      req.limit_output_tokens ? req.max_tokens : req.output_budget;
  if (out_limit > 0) body["max_output_tokens"] = out_limit;
  body["stream"] = req.stream;

  HttpRequest http;
  http.method = "POST";
  http.url = conn_.base_url + "/responses";
  http.headers["Content-Type"] = "application/json";
  http.headers["Authorization"] = "Bearer " + conn_.api_key;
  for (auto& kv : conn_.custom_headers) {
    http.headers[kv.first] = subst_session(kv.second, req.session_id);
  }
  http.body = dump_safe(body);  // bad bytes in history must not abort the request
  http.timeout_ms = 120000;
  http.cancel = req.cancel;

  HttpResponse resp;
  // The Responses API streams as SSE too. The old code always used the plain
  // request path, so stream=true returned `event: response.output_text.delta`
  // lines and the JSON parse of the whole body failed - the "response parse
  // failed" the user saw on DeepSeek's official /responses endpoint.
  if (req.stream) {
    bool saw_sse = false;
    bool streamed_text = false;
    SseReader reader;
    FsResult nr = net_->request_stream(http, [&](const char* data, size_t len) {
      if (req.cancel && req.cancel()) return false;
      std::vector<std::string> payloads;
      reader.feed(data, len, &payloads);
      for (size_t i = 0; i < payloads.size(); ++i) {
        if (payloads[i] == "[DONE]") continue;
        try {
          Json d = Json::parse(payloads[i]);
          std::string type = jsonutil::get<std::string>(d, "type", "");
          if (type == "response.output_text.delta") {
            std::string piece = jsonutil::get<std::string>(d, "delta", "");
            if (!piece.empty()) {
              saw_sse = true;
              streamed_text = true;
              out->text += piece;
              if (on_delta) on_delta(piece);
            }
          } else if (type == "response.reasoning_text.delta" ||
                     type == "response.reasoning_summary_text.delta") {
            std::string piece = jsonutil::get<std::string>(d, "delta", "");
            if (!piece.empty()) {
              out->thinking += piece;
              if (req.reasoning_delta) req.reasoning_delta(piece);
            }
          } else if (type == "response.completed") {
            saw_sse = true;
            // Text already arrived as deltas; take only usage/tool calls.
            apply_response_payload(d, out, !streamed_text);
          } else if (type == "response.failed" || type == "error") {
            saw_sse = true;
            Json err = d.contains("error") && d["error"].is_object()
                           ? d["error"] : Json::object();
            std::string msg = jsonutil::get<std::string>(err, "message", "");
            if (msg.empty() && d.contains("response") &&
                d["response"].is_object() && d["response"].contains("error")) {
              Json e2 = d["response"]["error"];
              if (e2.is_object()) {
                msg = jsonutil::get<std::string>(e2, "message", "");
              } else if (e2.is_string()) {
                msg = e2.get<std::string>();
              }
            }
            if (!msg.empty()) out->error = msg;
          }
        } catch (...) {
          // A malformed/partial event must not kill the stream.
        }
      }
      return true;
    }, &resp);
    if (!nr.ok()) return nr;
    out->http_status = resp.status;
    if (resp.status != 200) {
      out->error = http_error_text(resp);
      return FsResult::error(ErrCode::kRemote, out->error);
    }
    if (!saw_sse) {
      // The endpoint ignored "stream": true and answered with one JSON body.
      try {
        Json j = Json::parse(resp.body);
        apply_response_payload(j, out, true);
      } catch (...) {
        out->error = "response parse failed";
        return FsResult::error(ErrCode::kParse, out->error);
      }
    }
    if (on_delta && !streamed_text && !out->text.empty()) on_delta(out->text);
    out->cost_kind = conn_.has_quota ? conn_.quota_kind : "unknown";
    out->cost = conn_.has_quota ? conn_.quota_value : 0.0;
    if (!out->error.empty()) {
      return FsResult::error(ErrCode::kRemote, out->error);
    }
    return FsResult::success();
  }

  FsResult nr = net_->request(http, &resp);
  if (!nr.ok()) return nr;
  out->http_status = resp.status;
  if (resp.status != 200) {
    out->error = http_error_text(resp);
    return FsResult::error(ErrCode::kRemote, out->error);
  }
  try {
    Json j = Json::parse(resp.body);
    // Response API 输出在 output[].content[].text; tool calls are function_call
    // items. apply_response_payload owns both shapes.
    apply_response_payload(j, out, true);
    out->cost_kind = conn_.has_quota ? conn_.quota_kind : "unknown";
    out->cost = conn_.has_quota ? conn_.quota_value : 0.0;
    return FsResult::success();
  } catch (...) {
    out->error = "response parse failed";
    return FsResult::error(ErrCode::kParse, out->error);
  }
}

// ----- Anthropic Messages -----
FsResult ProviderClient::chat_anthropic(const ChatRequest& req, ChatResponse* out,
                                        const StreamDeltaFn& on_delta) const {
  Json body = Json::object();
  body["model"] = req.model;
  body["messages"] = req.messages;  // role/user/assistant；system 单独字段
  // Anthropic requires `system` at the top level, never as a message. It used to
  // be dropped entirely, so the model ran with no instructions at all.
  if (!req.system.empty()) body["system"] = req.system;
  const int64_t out_limit =
      req.limit_output_tokens ? req.max_tokens : req.output_budget;
  // Anthropic REQUIRES max_tokens. The caller normally supplies the model's
  // own ceiling (max_output, else its context window); 8192 is only the
  // last-resort value when nothing is known about the model at all.
  const int64_t wire_max = out_limit > 0 ? out_limit : 8192;
  if (!req.thinking.empty()) {
    // Extended thinking: budget must be below max_tokens and above the API
    // minimum. Levels map to budgets because Anthropic has no named levels.
    // disable/off mean "omit the field" (see wire_thinking).
    std::string lvl = wire_thinking(req.thinking);
    if (lvl.empty()) {
      // reasoning explicitly disabled: send nothing at all
    } else {
      int64_t budget = 4096;  // enable/medium and anything unknown
      if (lvl == "minimal") budget = 1024;
      else if (lvl == "low") budget = 2048;
      else if (lvl == "high") budget = 8192;
      else if (lvl == "max" || lvl == "xhigh" || lvl == "extra-high") budget = 16384;
      // The budget counts toward max_tokens: it must stay strictly below it,
      // whatever the source of the limit (a low max_output or a small window).
      if (budget >= wire_max) budget = wire_max / 2;
      if (budget > 0) {
        body["thinking"] = Json{{"type", "enabled"}, {"budget_tokens", budget}};
      }
    }
  }
  // Anthropic REQUIRES max_tokens, and its `thinking.budget_tokens` counts
  // toward it.
  body["max_tokens"] = wire_max;
  if (!req.tools.is_null() && !req.tools.empty()) body["tools"] = req.tools;
  body["stream"] = req.stream;

  HttpRequest http;
  http.method = "POST";
  http.url = conn_.base_url + "/messages";
  http.headers["Content-Type"] = "application/json";
  if (conn_.oauth) {
    // Plan connections carry an OAuth access token, not an API key.
    http.headers["Authorization"] = "Bearer " + conn_.api_key;
  } else {
    http.headers["x-api-key"] = conn_.api_key;
  }
  http.headers["anthropic-version"] = "2023-06-01";
  for (auto& kv : conn_.custom_headers) {
    http.headers[kv.first] = subst_session(kv.second, req.session_id);
  }
  http.body = dump_safe(body);  // bad bytes in history must not abort the request
  http.timeout_ms = 120000;
  http.cancel = req.cancel;

  HttpResponse resp;
  FsResult nr;
  bool saw_sse = false;
  if (req.stream) {
    // Anthropic's SSE events: content_block_delta carries {delta:{type:
    // text_delta, text}}; message_delta carries the final usage numbers.
    SseReader reader;
    nr = net_->request_stream(http, [&](const char* data, size_t len) {
      // 停止生成: same abort contract as the OpenAI shape above.
      if (req.cancel && req.cancel()) return false;
      std::vector<std::string> payloads;
      reader.feed(data, len, &payloads);
      if (!payloads.empty()) saw_sse = true;
      for (size_t i = 0; i < payloads.size(); ++i) {
        if (payloads[i] == "[DONE]") continue;
        try {
          Json d = Json::parse(payloads[i]);
          std::string type = jsonutil::get<std::string>(d, "type", "");
          if (type == "content_block_delta" && d.contains("delta") &&
              d["delta"].is_object()) {
            const Json& dl = d["delta"];
            if (jsonutil::get<std::string>(dl, "type", "") == "text_delta") {
              std::string piece = jsonutil::get<std::string>(dl, "text", "");
              if (!piece.empty()) {
                out->text += piece;
                if (on_delta) on_delta(piece);
              }
            }
          } else if (type == "message_start" && d.contains("message") &&
                     d["message"].is_object()) {
            const Json& m = d["message"];
            if (m.contains("usage") && m["usage"].is_object()) {
              out->in_tokens = jsonutil::get_int(m["usage"], "input_tokens", 0);
            }
          } else if (type == "message_delta") {
            // Anthropic reports the reason here: {delta:{stop_reason:"end_turn"}}
            // ("max_tokens", "stop_sequence", "tool_use", "refusal").
            if (d.contains("delta") && d["delta"].is_object()) {
              std::string sr = jsonutil::get<std::string>(d["delta"], "stop_reason", "");
              if (!sr.empty()) out->stop_reason = sr;
            }
            if (d.contains("usage") && d["usage"].is_object()) {
              out->out_tokens = jsonutil::get_int(d["usage"], "output_tokens",
                                                  out->out_tokens);
            }
          } else if (type == "error" && d.contains("error") &&
                     d["error"].is_object()) {
            out->error = jsonutil::get<std::string>(d["error"], "message",
                                                    "stream error");
          }
        } catch (...) {
          // A malformed event must not kill the stream.
        }
      }
      return true;
    }, &resp);
    if (!nr.ok()) {
      // A transfer WE aborted is not a network failure: report it as a
      // cancellation so the loop can park the turn instead of calling it broken.
      if (req.cancel && req.cancel()) {
        return FsResult::error(ErrCode::kCancelled, "stopped by user");
      }
      return nr;
    }
  } else {
    nr = net_->request(http, &resp);
  }
  if (!nr.ok()) return nr;
  out->http_status = resp.status;
  if (resp.status != 200) {
    out->error = http_error_text(resp);
    return FsResult::error(ErrCode::kRemote, out->error);
  }
  if (!out->error.empty()) return FsResult::error(ErrCode::kRemote, out->error);
  // Same fallback as the OpenAI path: a server that ignores "stream": true sends
  // one plain JSON body, and the SSE parser saw nothing.
  if (req.stream && saw_sse) return FsResult::success();
  try {
    Json j = Json::parse(resp.body);
    Json content = j.contains("content") && j["content"].is_array()
                       ? j["content"] : Json::array();
    std::string text;
    // The non-streaming body carries the reason too; without it a truncated
    // answer looked identical to a finished one.
    std::string sr = jsonutil::get<std::string>(j, "stop_reason", "");
    if (!sr.empty()) out->stop_reason = sr;
    for (auto& c : content) {
      if (c.is_object() && jsonutil::get<std::string>(c, "type", "") == "text") {
        text += jsonutil::get<std::string>(c, "text", "");
      }
    }
    out->text = text;
    Json u = j.contains("usage") && j["usage"].is_object() ? j["usage"] : Json::object();
    out->in_tokens = jsonutil::get_int(u, "input_tokens", 0);
    out->out_tokens = jsonutil::get_int(u, "output_tokens", 0);
    out->cache_tokens = jsonutil::get_int(u, "cache_read_input_tokens", 0);
    out->cost_kind = conn_.has_quota ? conn_.quota_kind : "unknown";
    out->cost = conn_.has_quota ? conn_.quota_value : 0.0;
    if (req.stream && on_delta && !out->text.empty()) on_delta(out->text);
    return FsResult::success();
  } catch (...) {
    out->error = "response parse failed";
    return FsResult::error(ErrCode::kParse, out->error);
  }
}

// ----- testConnection：轻量探活（发一条最小 chat 或 /models）-----
FsResult ProviderClient::test_connection(ChatResponse* out,
                                         const std::string& model) const {
  ChatRequest req;
  // A generic OpenAI model name made the DeepSeek/Anthropic official endpoints
  // fail with "model not found" even when the connection was fine. The caller
  // passes one of the provider's own model ids; gpt-4o-mini remains the last
  // resort for an unconfigured OpenAI-compatible provider.
  req.model = model.empty() ? "gpt-4o-mini" : model;
  Json msg = Json::object();
  msg["role"] = "user";
  msg["content"] = "ping";
  req.messages = Json::array({msg});
  req.limit_output_tokens = true;
  req.max_tokens = 8;
  req.stream = false;
  return chat(req, out, nullptr);
}

void ProviderClient::parse_openai_chat_response(const Json& body, ChatResponse* out) {
  Json choices = body.contains("choices") && body["choices"].is_array()
                     ? body["choices"] : Json::array();
  if (!choices.empty()) {
    Json msg = choices[0].contains("message") ? choices[0]["message"] : Json::object();
    out->text = jsonutil::get<std::string>(msg, "content", "");
    if (msg.contains("tool_calls") && msg["tool_calls"].is_array()) {
      out->tool_calls = msg["tool_calls"];
    }
  }
}

void ProviderClient::parse_anthropic_response(const Json& body, ChatResponse* out) {
  Json content = body.contains("content") && body["content"].is_array()
                     ? body["content"] : Json::array();
  std::string text;
  for (auto& c : content) {
    if (c.is_object() && jsonutil::get<std::string>(c, "type", "") == "text") {
      text += jsonutil::get<std::string>(c, "text", "");
    }
  }
  out->text = text;
}

}  // namespace fs