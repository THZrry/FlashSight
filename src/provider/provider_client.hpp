// provider_client.hpp - 模型调用客户端（OpenAI Chat / Response / Anthropic / custom）
// 网络走 NetClient（可桩），流式经 stream.delta 事件回调（20-provider.md 流式与用量）
#pragma once

#include <functional>
#include <string>

#include "fs_error.hpp"
#include "fs_json.hpp"
#include "fs_net.hpp"
#include "provider_types.hpp"

namespace fs {

// 一次调用的输入（消息数组已按 provider 形态装配好）
struct ChatRequest {
  std::string model;
  Json messages = Json::array();  // provider 无关的中间格式（P3 HistoryBuilder 产出）
  Json tools = Json::array();     // 工具定义（provider 无关）
  // Anthropic keeps the system prompt out of `messages`; prompt::adapt() returns
  // it separately and it lands here. OpenAI-compatible shapes leave it empty.
  std::string system;
  // Reasoning effort for models that expose levels ("low"|"medium"|"high"|...).
  // Empty = do not send the field at all (a model without levels rejects it).
  std::string thinking;
  double temperature = 0.7;
  // OUTPUT LIMIT COMES FROM THE MODEL, NOT A HARD-CODED CONSTANT.
  //
  // Three wrong answers preceded this one:
  //   * `max_tokens = 4096` hard-coded -> every long answer was truncated by
  //     OUR OWN request ("回答被截断（达到输出长度上限）").
  //   * omitting the field entirely -> the provider applies its OWN default,
  //     which on most relays is 4096 as well, and REASONING TOKENS COUNT
  //     TOWARD IT.
  //   * `output_budget = 32000` hard-coded -> the same truncation for a model
  //     whose real ceiling is larger (65536 / 128000 / 384000), and a 400 for
  //     an endpoint (Anthropic) that rejects max_tokens above the model's.
  //
  // The caller (FsApi::call_model) resolves the model's `max_output`, falling
  // back to its context window as a placeholder, and passes it through
  // `limit_output_tokens`/`max_tokens` (or `output_budget`). 0 means "the
  // caller does not know" - the field is then omitted so the API uses the
  // model's own default instead of a number we invented.
  bool limit_output_tokens = false;
  int64_t max_tokens = 8;      // honoured only when limit_output_tokens
  int64_t output_budget = 0;   // 0 = unknown; omit the field
  bool stream = true;
  // 会话亲和 id（kPlan 套餐自动带 x-opencode-session；opencode 实证：亲和/路由 id，非 token）
  std::string session_id;
  std::function<bool()> cancel;
  // Unattended = nobody is watching (auto mode, a subagent, a wake). A failure
  // here is not something the user can react to, so the retry budget is much
  // larger: giving up after 7 s just fails the turn and the whole run stops.
  bool unattended = false;
  // Reasoning/thinking deltas (DeepSeek `reasoning_content`, OpenAI `reasoning`).
  // Separate from text: it must not be appended to the answer, but it IS token
  // progress and must reach the UI's thinking block / the no-progress watchdog.
  std::function<void(const std::string&)> reasoning_delta;
};

// 一次调用的输出（含用量）
struct ChatResponse {
  std::string text;        // 累积的文本输出
  Json tool_calls = Json::array();  // 工具调用（P3 解析执行）
  int64_t in_tokens = 0;
  int64_t out_tokens = 0;
  int64_t cache_tokens = 0;
  // Whether the endpoint actually REPORTED a cache figure. 0 without this flag
  // means "unknown", not "nothing was cached" - the UI shows "—" for unknown.
  bool cache_known = false;
  double cost = 0.0;
  std::string cost_kind = "unknown";  // "money"|"quota"|"unknown"
  int64_t latency_ms = 0;
  int http_status = 0;
  std::string error;                  // 空 = 成功
  // Appended at the END so aggregate initializers keep their order.
  std::string thinking;
  // WHY THE REPLY ENDED, verbatim from the provider: `finish_reason`
  // ("stop"|"length"|"content_filter"|...) on OpenAI-shaped endpoints,
  // `stop_reason` on Anthropic. Empty = the endpoint reported nothing.
  //
  // This used to be dropped on the floor, so a relay that cut the stream mid
  // answer was indistinguishable from a model that simply finished: the turn
  // looked complete and nothing told the user why it stopped.
  std::string stop_reason;
};

// 流式 delta 回调（text delta；UI P4 接，本阶段先推测试订阅者）
using StreamDeltaFn = std::function<void(const std::string& delta)>;

class ProviderClient {
 public:
  ProviderClient(const ProviderConn& conn, const NetClient* net);

  // 发起一次模型调用（按 conn.kind 选形态；stream=true 时边收边调 on_delta）
  FsResult chat(const ChatRequest& req, ChatResponse* out,
                const StreamDeltaFn& on_delta = nullptr) const;

  // testConnection：连通性 + 延迟 + 能力探测回填（provider.md §2）。
  // `model` is the provider's own model id; the caller resolves it from the
  // model table so a DeepSeek/Anthropic endpoint is not probed with gpt-4o-mini.
  FsResult test_connection(ChatResponse* out,
                           const std::string& model = std::string()) const;

  // 单测可覆盖的形态实现（内部用）
  FsResult chat_openai_chat(const ChatRequest& req, ChatResponse* out,
                            const StreamDeltaFn& on_delta) const;
  FsResult chat_openai_response(const ChatRequest& req, ChatResponse* out,
                                const StreamDeltaFn& on_delta) const;
  FsResult chat_anthropic(const ChatRequest& req, ChatResponse* out,
                          const StreamDeltaFn& on_delta) const;

 private:
  const ProviderConn& conn_;
  const NetClient* net_;

  // 解析 OpenAI Chat 的 tool_calls 与 usage（宽容）
  static void parse_openai_chat_response(const Json& body, ChatResponse* out);
  static void parse_anthropic_response(const Json& body, ChatResponse* out);
};

// 脱敏 trace（fetch_url 脱敏，此处给 key 掩码用）
std::string mask_secret(const std::string& s);

}  // namespace fs