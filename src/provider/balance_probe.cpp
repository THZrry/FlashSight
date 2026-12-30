// balance_probe.cpp - see header
#include "balance_probe.hpp"

#include <cstdio>
#include <cstring>

#include "common/fs_json.hpp"

namespace fs {
namespace {

std::string lower_ascii(std::string s) {
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] >= 'A' && s[i] <= 'Z') s[i] = static_cast<char>(s[i] - 'A' + 'a');
  }
  return s;
}

// scheme://host[:port] -> host (lowercase)
std::string url_host_of(const std::string& url) {
  size_t p = url.find("://");
  std::string rest = p == std::string::npos ? url : url.substr(p + 3);
  size_t slash = rest.find('/');
  std::string host = slash == std::string::npos ? rest : rest.substr(0, slash);
  size_t at = host.find('@');
  if (at != std::string::npos) host = host.substr(at + 1);
  size_t colon = host.find(':');
  if (colon != std::string::npos) host = host.substr(0, colon);
  return lower_ascii(host);
}

bool host_contains(const std::string& host, const char* needle) {
  return host.find(needle) != std::string::npos;
}

// The vendor's API root: the configured base URL without a trailing /v1 or
// /v1beta (their account endpoints live at the root, not under the chat path).
std::string api_root_of(const std::string& base_url) {
  std::string u = base_url;
  while (!u.empty() && u[u.size() - 1] == '/') u.erase(u.size() - 1);
  const char* tails[] = {"/v1beta", "/v1"};
  for (size_t t = 0; t < 2; ++t) {
    size_t n = std::strlen(tails[t]);
    if (u.size() >= n && u.compare(u.size() - n, n, tails[t]) == 0) {
      u.erase(u.size() - n);
      break;
    }
  }
  return u;
}

std::string num_to_str(const Json& v) {
  if (v.is_string()) return v.get<std::string>();
  if (v.is_number()) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.2f", v.get<double>());
    return std::string(buf);
  }
  return std::string();
}

BalanceProbe fail(const std::string& why) {
  BalanceProbe p;
  p.status = "failed";
  p.note = "获取失败：" + why;
  return p;
}

BalanceProbe unsupported() {
  BalanceProbe p;
  p.status = "unsupported";
  p.note = "该供应商没有公开的余额接口";
  return p;
}

// One HTTP round trip, shared by every shape. `shape` is only used to pick the
// parser; `url` is already complete.
struct RawReply {
  bool ok = false;
  Json body;
  std::string why;
};

RawReply fetch_balance_json(const ProviderConn& conn, const NetClient* net,
                            const std::string& url) {
  RawReply out;
  HttpRequest req;
  req.method = "GET";
  req.url = url;
  req.timeout_ms = 5000;  // a balance check must not hold the UI hostage
  req.size_cap = 256 * 1024;
  req.headers["Accept"] = "application/json";
  req.headers["Authorization"] = "Bearer " + conn.api_key;
  for (std::map<std::string, std::string>::const_iterator it =
           conn.custom_headers.begin();
       it != conn.custom_headers.end(); ++it) {
    req.headers[it->first] = it->second;
  }
  HttpResponse resp;
  FsResult nr = net->request(req, &resp);
  if (!nr.ok()) {
    out.why = resp.error.empty() ? nr.message : resp.error;
    return out;
  }
  if (resp.status < 200 || resp.status >= 300) {
    out.why = "HTTP " + std::to_string(resp.status);
    return out;
  }
  try {
    out.body = Json::parse(resp.body);
  } catch (...) {
    out.why = "返回内容不是 JSON";
    return out;
  }
  out.ok = true;
  return out;
}

// ---- parsers, one per JSON SHAPE ----------------------------------------
// A shape is shared by many services, so the parsers never look at the host.

// DeepSeek /v1/user/balance and the many gateways that copied it:
// {"is_available":true,"balance_infos":[{"currency":"CNY","total_balance":"1.00"}]}
// Some clones skip the array and put total_balance at the top level.
BalanceProbe parse_balance_infos(const Json& j) {
  const Json& infos = j.contains("balance_infos") ? j["balance_infos"] : Json();
  BalanceProbe p;
  if (infos.is_array() && !infos.empty()) {
    p.status = "ok";
    p.currency = jsonutil::get<std::string>(infos[0], "currency", "");
    p.balance = num_to_str(infos[0].contains("total_balance")
                               ? infos[0]["total_balance"] : Json());
    if (p.balance.empty()) p.balance = "0.00";
    p.used = num_to_str(infos[0].contains("granted_balance")
                            ? infos[0]["granted_balance"] : Json());
    return p;
  }
  if (j.is_object() && j.contains("total_balance")) {
    p.status = "ok";
    p.currency = jsonutil::get<std::string>(j, "currency", "");
    p.balance = num_to_str(j["total_balance"]);
    return p;
  }
  return fail("返回里没有余额字段");
}

// OpenAI-style credit grants (legacy /v1/dashboard/billing/credit_grants and
// gateways that kept the shape): {"total_available":4.2,"total_granted":10}
BalanceProbe parse_credit_grants(const Json& j) {
  BalanceProbe p;
  std::string avail =
      num_to_str(j.contains("total_available") ? j["total_available"] : Json());
  if (avail.empty()) return fail("返回里没有余额字段");
  p.status = "ok";
  p.currency = "USD";
  p.balance = avail;
  p.used = num_to_str(j.contains("total_used") ? j["total_used"] : Json());
  p.limit = num_to_str(j.contains("total_granted") ? j["total_granted"] : Json());
  return p;
}

// new-api / one-api / most "OpenAI-compatible" relays:
//   /api/usage/token  -> {"code":true,"data":{"total_available":5.00,
//                        "total_granted":10.00,"total_used":5.00}}
//   /v1/dashboard/billing/subscription -> {"hard_limit_usd":10,"object":"billing_subscription"}
BalanceProbe parse_newapi_token(const Json& j) {
  const Json& d = j.contains("data") && j["data"].is_object() ? j["data"] : j;
  if (!d.is_object()) return fail("返回里没有余额字段");
  BalanceProbe p;
  // total_available first (new-api), then hard_limit_usd (one-api subscription).
  if (d.contains("total_available")) {
    p.status = "ok";
    p.balance = num_to_str(d["total_available"]);
    p.used = num_to_str(d.contains("total_used") ? d["total_used"] : Json());
    p.limit = num_to_str(d.contains("total_granted") ? d["total_granted"] : Json());
    p.currency = "USD";
    return p;
  }
  if (d.contains("hard_limit_usd")) {
    p.status = "ok";
    p.limit = num_to_str(d["hard_limit_usd"]);
    p.currency = "USD";
    return p;
  }
  if (d.contains("balance")) {
    p.status = "ok";
    p.balance = num_to_str(d["balance"]);
    p.currency = jsonutil::get<std::string>(d, "currency", "");
    return p;
  }
  return fail("返回里没有余额字段");
}

// /v1/user/info style (SiliconFlow and clones):
// {"data":{"balance":"1.00","totalBalance":"10.00"}}
BalanceProbe parse_user_info(const Json& j) {
  const Json& d = j.contains("data") && j["data"].is_object() ? j["data"] : j;
  if (!d.is_object()) return fail("返回里没有余额字段");
  std::string bal = num_to_str(d.contains("totalBalance")
                                   ? d["totalBalance"]
                                   : (d.contains("balance") ? d["balance"] : Json()));
  if (bal.empty()) return fail("返回里没有余额字段");
  BalanceProbe p;
  p.status = "ok";
  p.currency = "CNY";
  p.balance = bal;
  return p;
}

// Moonshot /v1/users/me/balance: {"data":{"available_balance":12.34}}
BalanceProbe parse_available_balance(const Json& j) {
  const Json& d = j.contains("data") && j["data"].is_object() ? j["data"] : j;
  if (!d.is_object()) return fail("返回里没有余额字段");
  std::string bal = num_to_str(d.contains("available_balance")
                                   ? d["available_balance"] : Json());
  if (bal.empty()) return fail("返回里没有余额字段");
  BalanceProbe p;
  p.status = "ok";
  p.currency = "CNY";
  p.balance = bal;
  return p;
}

// OpenRouter /api/v1/credits: {"data":{"total_credits":10,"total_usage":2.5}}
BalanceProbe parse_openrouter_credits(const Json& j) {
  const Json& d = j.contains("data") ? j["data"] : Json();
  double credits = d.is_object() ? jsonutil::get_number(d, "total_credits", -1) : -1;
  double used = d.is_object() ? jsonutil::get_number(d, "total_usage", -1) : -1;
  if (credits < 0) return fail("返回里没有 credits 字段");
  BalanceProbe p;
  p.status = "ok";
  p.currency = "USD";
  p.limit = num_to_str(Json(credits));
  if (used >= 0) {
    p.used = num_to_str(Json(used));
    p.balance = num_to_str(Json(credits - used));
  } else {
    p.balance = num_to_str(Json(credits));
  }
  return p;
}

BalanceProbe parse_by_id(const std::string& id, const Json& j) {
  if (id == "user-balance") return parse_balance_infos(j);
  if (id == "credit-grants") return parse_credit_grants(j);
  if (id == "newapi-token") return parse_newapi_token(j);
  if (id == "user-info") return parse_user_info(j);
  if (id == "available-balance") return parse_available_balance(j);
  if (id == "openrouter-credits") return parse_openrouter_credits(j);
  return fail("未知的余额接口：" + id);
}

}  // namespace

const std::vector<BalanceApiOption>& balance_api_options() {
  static const std::vector<BalanceApiOption> kOpts = {
      {"user-balance", "余额接口：/v1/user/balance（DeepSeek 及其克隆）",
       "/user/balance", "{\"balance_infos\":[{total_balance}]}"},
      {"newapi-token", "余额接口：/api/usage/token（new-api / one-api 网关）",
       "/api/usage/token", "{\"data\":{total_available, total_used, total_granted}}"},
      {"credit-grants", "余额接口：/v1/dashboard/billing/credit_grants（OpenAI 旧接口）",
       "/v1/dashboard/billing/credit_grants", "{\"total_available\",\"total_granted\"}"},
      {"user-info", "余额接口：/v1/user/info（SiliconFlow 及其克隆）",
       "/v1/user/info", "{\"data\":{balance, totalBalance}}"},
      {"available-balance", "余额接口：/v1/users/me/balance（Moonshot）",
       "/v1/users/me/balance", "{\"data\":{available_balance}}"},
      {"openrouter-credits", "余额接口：/api/v1/credits（OpenRouter）",
       "/api/v1/credits", "{\"data\":{total_credits, total_usage}}"},
  };
  return kOpts;
}

BalanceProbe probe_balance(const ProviderConn& conn, const NetClient* net) {
  if (!net) return fail("network unavailable");
  std::string host = url_host_of(conn.base_url);
  std::string root = api_root_of(conn.base_url);
  if (conn.api_key.empty()) return fail("未配置 API Key");

  // A SHAPE THE USER PICKED WINS. Many gateways (new-api, one-api, custom
  // relays) expose a balance endpoint with no way to tell from the host name;
  // guessing left them on "不支持" forever. The choice is stored on the
  // provider (balance_api) and is the only thing needed here.
  if (!conn.balance_api.empty()) {
    if (conn.balance_api == "none") return unsupported();
    const std::vector<BalanceApiOption>& opts = balance_api_options();
    const BalanceApiOption* hit = nullptr;
    for (size_t i = 0; i < opts.size(); ++i) {
      if (conn.balance_api == opts[i].id) hit = &opts[i];
    }
    if (!hit) return fail("未知的余额接口：" + conn.balance_api);
    // `path` is absolute from the ROOT (it already carries its own /v1 or
    // /api/v1), because the option table is written the way the services
    // document them.
    RawReply raw = fetch_balance_json(conn, net, root + hit->path);
    if (!raw.ok) return fail(raw.why);
    return parse_by_id(conn.balance_api, raw.body);
  }

  // AUTO-DETECT from the endpoint (the historical behaviour).
  std::string url;
  std::string shape;
  if (host_contains(host, "deepseek")) {
    url = "https://api.deepseek.com/user/balance";
    shape = "user-balance";
  } else if (host_contains(host, "openrouter")) {
    url = root + "/api/v1/credits";
    shape = "openrouter-credits";
  } else if (host_contains(host, "moonshot")) {
    url = root + "/v1/users/me/balance";
    shape = "available-balance";
  } else if (host_contains(host, "siliconflow")) {
    url = root + "/v1/user/info";
    shape = "user-info";
  } else if (host_contains(host, "openai.com") || host_contains(host, "api2d") ||
             host_contains(host, "ohmygpt")) {
    // OpenAI's legacy billing endpoint; it is being retired, so a 404 is
    // reported as a failure rather than pretended away.
    url = root + "/v1/dashboard/billing/credit_grants";
    shape = "credit-grants";
  } else {
    return unsupported();
  }
  RawReply raw = fetch_balance_json(conn, net, url);
  if (!raw.ok) return fail(raw.why);
  return parse_by_id(shape, raw.body);
}

}  // namespace fs
