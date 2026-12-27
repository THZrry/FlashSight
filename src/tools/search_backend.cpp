// search_backend.cpp - request/response shapes for the supported search APIs
// search_backend.cpp - request/response shapes for the supported search APIs
#include "search_backend.hpp"

#include <cstring>
namespace fs {
namespace search {

namespace {

std::string get_str(const Json& j, const char* k, const char* def = "") {
  return jsonutil::get<std::string>(j, k, def);
}

// Percent-encode a query for a URL. Everything outside [A-Za-z0-9-_.~] is
// escaped, which is what both Brave and SearXNG expect for `q=`.
std::string url_encode(const std::string& s) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() * 3);
  for (unsigned char c : s) {
    bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                c == '~';
    if (safe) {
      out.push_back(static_cast<char>(c));
    } else if (c == ' ') {
      out.push_back('+');
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

// The default endpoint for each provider. Kept here (not in settings) so a user
// only has to pick a provider and paste a key.
std::string default_endpoint(const std::string& provider) {
  if (provider == "tavily") return "https://api.tavily.com/search";
  if (provider == "brave") return "https://api.search.brave.com/res/v1/web/search";
  // Keyless fallbacks: these scrape the public result page, which is fragile by
  // nature (a layout change breaks the parse). That is the trade for needing no
  // key, and it is why tavily/brave are still the recommended backends.
  if (provider == "bing") return "https://www.bing.com/search";
  if (provider == "google") return "https://www.google.com/search";
  // DeepSeek has no standalone search endpoint; its chat API with a forced
  // tool call answers with sourced text (built in build_request below).
  if (provider == "deepseek") return "https://api.deepseek.com/chat/completions";
  return "";
}

}  // namespace

std::string provider_hint(const std::string& provider) {
  if (provider == "tavily") {
    return "Tavily: needs an API key (https://tavily.com). Endpoint defaults to "
           "api.tavily.com/search.";
  }
  if (provider == "brave") {
    return "Brave Search: needs an API key (https://brave.com/search/api). "
           "Endpoint defaults to api.search.brave.com.";
  }
  if (provider == "bing") {
    return "Bing: no API key needed (scrapes the public result page). Handy as a "
           "fallback, but it breaks whenever Bing changes its markup, and heavy "
           "use gets blocked - prefer tavily/brave for real work.";
  }
  if (provider == "google") {
    return "Google: no API key needed (scrapes the public result page). Off by "
           "default on purpose - Google's consent wall and bot detection make it "
           "the least reliable option, and it is the most likely to fail from a "
           "new IP. Use it only as a last resort.";
  }
  if (provider == "deepseek") {
    return "DeepSeek: needs an API key (https://platform.deepseek.com). Uses the "
           "chat API with its built-in web_search tool, so the results are a "
           "sourced ANSWER (title + url + snippet) rather than a result list.";
  }
  if (provider == "searxng") {
    return "SearXNG: a self-hosted instance. Endpoint is required (e.g. "
           "https://searx.example.org/search); no API key.";
  }
  if (provider == "custom") {
    return "Custom: any endpoint that accepts {query, count} and returns a JSON "
           "list of results. Endpoint is required.";
  }
  return "No search backend configured. Pick one in Settings > Model > Search.";
}

Config config_from_settings(const Json& provider, const Json& endpoint,
                            const Json& api_key, const Json& max_results) {
  Config c;
  if (provider.is_string()) c.provider = provider.get<std::string>();
  if (endpoint.is_string()) c.endpoint = endpoint.get<std::string>();
  if (api_key.is_string()) c.api_key = api_key.get<std::string>();
  if (max_results.is_number()) {
    c.max_results = static_cast<int>(max_results.get<int64_t>());
  }
  if (c.max_results <= 0) c.max_results = 5;
  if (c.max_results > 20) c.max_results = 20;
  if (c.endpoint.empty()) c.endpoint = default_endpoint(c.provider);
  return c;
}

HttpCall build_request(const Config& cfg, const std::string& query, int count) {
  HttpCall call;
  if (cfg.provider.empty()) {
    call.error = provider_hint("");
    return call;
  }
  if (cfg.endpoint.empty()) {
    call.error = "search endpoint is empty. " + provider_hint(cfg.provider);
    return call;
  }
  if (query.empty()) {
    call.error = "empty query";
    return call;
  }
  if (count <= 0) count = cfg.max_results;

  if (cfg.provider == "tavily") {
    if (cfg.api_key.empty()) {
      call.error = "Tavily needs an API key. " + provider_hint("tavily");
      return call;
    }
    call.ok = true;
    call.method = "POST";
    call.url = cfg.endpoint;
    call.headers["Content-Type"] = "application/json";
    call.headers["Authorization"] = "Bearer " + cfg.api_key;
    Json body = Json::object();
    body["query"] = query;
    body["max_results"] = count;
    body["include_answer"] = false;
    call.body = body.dump();
    return call;
  }

  if (cfg.provider == "brave") {
    if (cfg.api_key.empty()) {
      call.error = "Brave Search needs an API key. " + provider_hint("brave");
      return call;
    }
    call.ok = true;
    call.method = "GET";
    call.url = cfg.endpoint + "?q=" + url_encode(query) + "&count=" +
               std::to_string(count);
    call.headers["Accept"] = "application/json";
    call.headers["X-Subscription-Token"] = cfg.api_key;
    return call;
  }

  if (cfg.provider == "searxng") {
    // SearXNG: GET /search?q=...&format=json
    call.ok = true;
    call.method = "GET";
    call.url = cfg.endpoint + (cfg.endpoint.find('?') == std::string::npos ? "?" : "&") +
               "q=" + url_encode(query) + "&format=json";
    call.headers["Accept"] = "application/json";
    if (!cfg.api_key.empty()) call.headers["Authorization"] = "Bearer " + cfg.api_key;
    return call;
  }
  if (cfg.provider == "google" || cfg.provider == "bing") {
    // Keyless scrape of the public result page. Two details matter:
    //   * a desktop UA is NOT optional - the mobile markup has a different
    //     structure and Google answers a bare request with a consent wall;
    //   * `num`/`count` make the page carry enough results to parse.
    // The response is HTML, so parse_response handles it separately.
    call.ok = true;
    call.method = "GET";
    call.url = cfg.endpoint + (cfg.endpoint.find('?') == std::string::npos ? "?" : "&") +
               "q=" + url_encode(query) +
               (cfg.provider == "google" ? "&num=" : "&count=") +
               std::to_string(count < 10 ? 10 : count) + "&hl=en";
    call.headers["Accept"] =
        "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8";
    call.headers["Accept-Language"] = "en-US,en;q=0.9";
    call.headers["User-Agent"] =
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/122.0 Safari/537.36";
    return call;
  }

  if (cfg.provider == "deepseek") {
    // DeepSeek's chat API with its built-in web_search tool. The MODEL does the
    // searching and answers with sources in the text; there is no result array,
    // so parse_response reads the answer and any `citations` it returns.
    if (cfg.api_key.empty()) {
      call.error = "DeepSeek search needs an API key. " +
                   provider_hint("deepseek");
      return call;
    }
    call.ok = true;
    call.method = "POST";
    call.url = cfg.endpoint;
    call.headers["Content-Type"] = "application/json";
    call.headers["Authorization"] = "Bearer " + cfg.api_key;
    Json body = Json::object();
    body["model"] = "deepseek-chat";
    Json msg = Json::object();
    msg["role"] = "user";
    msg["content"] = std::string("Search the web and answer concisely, "
                                 "listing the sources you used: ") + query;
    Json messages = Json::array();
    messages.push_back(msg);
    body["messages"] = messages;
    // The tool definition is what makes DeepSeek actually search instead of
    // answering from its own weights; built field by field because the nested
    // brace form was unreadable (and miscounted once already).
    Json qprop = Json::object();
    qprop["type"] = "string";
    Json props = Json::object();
    props["query"] = qprop;
    Json schema = Json::object();
    schema["type"] = "object";
    schema["properties"] = props;
    Json required = Json::array();
    required.push_back("query");
    schema["required"] = required;
    Json fn = Json::object();
    fn["name"] = "web_search";
    fn["description"] = "Search the web";
    fn["parameters"] = schema;
    Json tool = Json::object();
    tool["type"] = "function";
    tool["function"] = fn;
    Json tools = Json::array();
    tools.push_back(tool);
    body["tools"] = tools;
    body["max_tokens"] = 1200;
    call.body = body.dump();
    return call;
  }

  // custom: POST {query, count}; the user's endpoint decides the rest.
  call.ok = true;
  call.method = "POST";
  call.url = cfg.endpoint;
  call.headers["Content-Type"] = "application/json";
  if (!cfg.api_key.empty()) call.headers["Authorization"] = "Bearer " + cfg.api_key;
  {
    Json body = Json::object();
    body["query"] = query;
    body["count"] = count;
    call.body = body.dump();
  }
  return call;
}

namespace {

// Drop every `<...>` tag and collapse whitespace runs. A result page's text
// nodes are all we want; the markup between them is noise.
std::string strip_tags(const std::string& s) {
  std::string o;
  o.reserve(s.size());
  bool in_tag = false;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (c == '<') {
      in_tag = true;
      continue;
    }
    if (c == '>') {
      in_tag = false;
      // A tag boundary is word separation: "a<b>b" text is "a b".
      if (!o.empty() && o.back() != ' ') o.push_back(' ');
      continue;
    }
    if (!in_tag) o.push_back(c);
  }
  return o;
}

// Collapse runs of whitespace into single spaces and trim the ends.
std::string squeeze_ws(const std::string& s) {
  std::string o;
  o.reserve(s.size());
  bool space = true;  // leading whitespace is dropped by starting "in a space"
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    const bool ws = c == ' ' || c == '\t' || c == '\r' || c == '\n';
    if (ws) {
      if (!space) o.push_back(' ');
      space = true;
      continue;
    }
    o.push_back(c);
    space = false;
  }
  while (!o.empty() && o.back() == ' ') o.pop_back();
  return o;
}

// Decode the handful of HTML entities a search result title/snippet contains.

// Decode the handful of HTML entities a search result title/snippet contains.
// A full entity table is not needed: the goal is readable text, not fidelity.
std::string html_unescape(const std::string& s) {
  std::string o;
  o.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    if (s[i] != '&') {
      o.push_back(s[i++]);
      continue;
    }
    struct Ent { const char* name; const char* repl; };
    static const Ent kEnts[] = {
        {"&amp;", "&"}, {"&lt;", "<"},  {"&gt;", ">"}, {"&quot;", "\""},
        {"&#39;", "'"}, {"&apos;", "'"}, {"&nbsp;", " "}, {"&middot;", "·"},
        {"&#x27;", "'"}, {"&#x2F;", "/"}, {"&#47;", "/"},
    };
    bool done = false;
    for (size_t k = 0; k < sizeof(kEnts) / sizeof(kEnts[0]); ++k) {
      const size_t n = std::strlen(kEnts[k].name);
      if (s.compare(i, n, kEnts[k].name) != 0) continue;
      o += kEnts[k].repl;
      i += n;
      done = true;
      break;
    }
    if (!done) o.push_back(s[i++]);
  }
  return o;
}

// WHERE a hook sits inside `html`. Each engine wraps a result's url, title and
// snippet in its own markup; these are the class/tag anchors that have been
// stable for years. A miss is not fatal - the caller skips that result.
struct HtmlHooks {
  std::string url_attr;   // attribute name carrying the target url
  std::string block_open; // start of one result
};

// base64url 解码（`-`→`+`, `_`→`/`, 自动补 `=`）。解码失败返回空串。
// Bing 的结果链接把真实 URL 放在 `u=a1<base64url>` 里，不先解开就只能看到
// 一个 bing.com/ck 跳转壳，而壳又会被 junk 表当垃圾丢掉 - 结果全丢。
std::string b64url_decode(const std::string& s) {
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
  };
  std::string out;
  out.reserve(s.size() * 3 / 4 + 3);
  int acc = 0, bits = 0;
  for (char c : s) {
    if (c == '=') break;
    const int v = val(c);
    if (v < 0) return std::string();
    acc = (acc << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<char>((acc >> bits) & 0xFF));
    }
  }
  return out;
}

// 从 `?a=1&u=a1<blob>` 里取 `u` 参数并解包成真实 URL。
// 返回空串 = 不是这种壳。
std::string unwrap_bing_ck(const std::string& url) {
  const size_t ck = url.find("bing.com/ck");
  if (ck == std::string::npos) return std::string();
  const size_t u = url.find("u=a1", ck);
  if (u == std::string::npos) return std::string();
  size_t start = u + 4;  // 跳过 "u=a1"
  size_t end = url.find('&', start);
  std::string blob = url.substr(start, end == std::string::npos
                                          ? std::string::npos
                                          : end - start);
  if (blob.empty()) return std::string();
  // 百分号编码的 blob 先还原（`%3D` → `=`）。
  std::string dec;
  dec.reserve(blob.size());
  for (size_t i = 0; i < blob.size(); ++i) {
    if (blob[i] == '%' && i + 2 < blob.size()) {
      auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      const int hi = hex(blob[i + 1]), lo = hex(blob[i + 2]);
      if (hi >= 0 && lo >= 0) {
        dec.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    dec.push_back(blob[i]);
  }
  std::string real = b64url_decode(dec);
  if (real.compare(0, 4, "http") == 0) return real;
  return std::string();
}

// 把引擎的跳转壳还原成目标 URL。两个引擎都把自己的结果包一层：
//   Google: /url?q=<real>
//   Bing:   bing.com/ck/a?...&u=a1<base64url>
// 解不开就返回原值，让后面的 junk/协议检查去处理。
std::string unwrap_result_url(const std::string& raw) {
  // Google's /url?q=<real> wrapper.
  const size_t q = raw.find("/url?q=");
  if (q != std::string::npos) {
    std::string rest = raw.substr(q + 7);
    const size_t amp = rest.find('&');
    if (amp != std::string::npos) rest = rest.substr(0, amp);
    if (rest.compare(0, 4, "http") == 0) return rest;
  }
  const std::string bing = unwrap_bing_ck(raw);
  if (!bing.empty()) return bing;
  return raw;
}

// Pull every `<a href="...">TITLE</a>` plus the following snippet text out of a
// result page. Intentionally simple: no DOM, no nesting rules - a result page is
// a flat sequence of anchors, and the noise between them is what we drop.
Parsed parse_html(const Config& cfg, const std::string& html) {
  Parsed out;
  const bool google = cfg.provider == "google";
  // Google and Bing both put the target in href; Google redirects through
  // /url?q=..., Bing through a ?u=a1... blob. Unwrap the plain ones.
  size_t at = 0;
  while (out.hits.size() < 10) {
    size_t a = html.find("<a ", at);
    if (a == std::string::npos) break;
    size_t a_end = html.find('>', a);
    if (a_end == std::string::npos) break;
    at = a_end + 1;
    const std::string tag = html.substr(a, a_end - a);
    // href="..."
    size_t h = tag.find("href=\"");
    if (h == std::string::npos) continue;
    h += 6;
    size_t h_end = tag.find('"', h);
    if (h_end == std::string::npos) continue;
    std::string url = tag.substr(h, h_end - h);
    if (url.empty() || url[0] == '#') continue;
    // HTML 属性里的 `&` 是 `&amp;`。不还原的话带多个查询参数的真实
    // 链接（微软文档站、备案站都是）会变成带字面 `&amp;` 的死链。
    url = html_unescape(url);
    // 先解包再过滤：Bing 的每条结果都是一个 bing.com/ck 壳，把壳当垃圾
    // 丢掉等于把全部结果丢掉。
    url = unwrap_result_url(url);
    // Drop the engine's own chrome: navigation, login, "more results".
    // microsoft.com 不在这里：它是真实站点，之前误杀了它的结果。
    static const char* kJunk[] = {"/preferences", "/accounts", "/policies",
                                  "javascript:", "bing.com/ck",
                                  "support.google.com", "google.com/advanced"};
    bool junk = false;
    for (size_t k = 0; k < sizeof(kJunk) / sizeof(kJunk[0]); ++k) {
      if (url.find(kJunk[k]) != std::string::npos) { junk = true; break; }
    }
    if (junk) continue;
    if (url.compare(0, 4, "http") != 0) continue;
    // Title = the anchor's inner text, tags stripped.
    size_t close = html.find("</a>", a_end);
    if (close == std::string::npos) continue;
    std::string title = strip_tags(html.substr(a_end + 1, close - a_end - 1));
    title = html_unescape(title);
    if (title.empty()) continue;
    // Snippet: the text between this anchor and the next one, tags stripped and
    // cut to a readable length. That IS the snippet on both engines.
    size_t next_a = html.find("<a ", close);
    std::string between = html.substr(close, next_a == std::string::npos
                                                 ? std::string::npos
                                                 : next_a - close);
    std::string snippet = html_unescape(strip_tags(between));
    snippet = squeeze_ws(snippet);
    if (snippet.size() > 300) snippet = snippet.substr(0, 300) + "...";
    if (snippet.empty() && google) snippet = title;
    Hit hit;
    hit.title = title;
    hit.url = url;
    hit.snippet = snippet;
    out.hits.push_back(hit);
  }
  if (out.hits.empty()) {
    // A page with no parsable result is almost always a consent wall or a
    // block page; saying that is more useful than "no results".
    out.error = cfg.provider +
                " returned a page with no parsable results (consent wall or bot "
                "check - try bing, or configure an API backend)";
    return out;
  }
  out.ok = true;
  return out;
}

}  // namespace

Parsed parse_response(const Config& cfg, int http_status, const std::string& body) {
  Parsed out;
  if (http_status < 200 || http_status >= 300) {
    out.error = "search backend returned http " + std::to_string(http_status);
    if (!body.empty()) {
      std::string flat = body.substr(0, 300);
      out.error += ": " + flat;
    }
    return out;
  }
  // THE KEYLESS BACKENDS DO NOT RETURN JSON.
  //
  // google/bing answer with a result PAGE, so they get their own parser instead
  // of falling into the JSON one (which reported "non-JSON (is the endpoint
  // right?)" - a misleading message, since the endpoint was exactly right).
  if (cfg.provider == "google" || cfg.provider == "bing") {
    return parse_html(cfg, body);
  }
  Json j;
  try {
    j = Json::parse(body);
  } catch (...) {
    out.error = "search backend returned non-JSON (is the endpoint right?)";
    return out;
  }
  // DEEPSEEK answers with a CHAT COMPLETION, not a result list: the model
  // searched and wrote prose, and any sources are in `citations`. One Hit whose
  // snippet is the answer is the honest shape - pretending to have a ranked list
  // of URLs would be a lie the model then quotes.
  if (cfg.provider == "deepseek") {
    std::string answer;
    if (j.contains("choices") && j["choices"].is_array() && !j["choices"].empty()) {
      const Json& c0 = j["choices"][0];
      if (c0.contains("message") && c0["message"].is_object()) {
        answer = get_str(c0["message"], "content");
      }
    }
    if (answer.empty()) {
      out.error = "deepseek returned no answer";
      return out;
    }
    Hit h;
    h.title = "DeepSeek web answer";
    h.snippet = answer;
    out.hits.push_back(h);
    // Sources, when the API returns them.
    if (j.contains("citations") && j["citations"].is_array()) {
      for (auto& c : j["citations"]) {
        Hit src;
        if (c.is_string()) {
          src.url = c.get<std::string>();
        } else if (c.is_object()) {
          src.title = get_str(c, "title");
          src.url = get_str(c, "url");
          src.snippet = get_str(c, "snippet");
        }
        if (src.url.empty() && src.title.empty()) continue;
        out.hits.push_back(src);
      }
    }
    out.ok = true;
    return out;
  }
  // Each provider nests results differently; try the known shapes in order and
  // fall back to a generic scan so a custom endpoint usually still works.
  Json list = Json::array();
  if (j.contains("results") && j["results"].is_array()) {
    list = j["results"];                       // tavily, searxng
  } else if (j.contains("web") && j["web"].is_object() &&
             j["web"].contains("results") && j["web"]["results"].is_array()) {
    list = j["web"]["results"];                // brave
  } else if (j.contains("data") && j["data"].is_array()) {
    list = j["data"];                          // common REST wrapper
  } else if (j.is_array()) {
    list = j;                                  // bare array
  } else if (j.contains("items") && j["items"].is_array()) {
    list = j["items"];
  }
  if (list.empty()) {
    // A valid response with no hits is not an error: the query may simply have
    // no results, and the model should see that rather than a failure.
    out.ok = true;
    return out;
  }
  for (auto& r : list) {
    if (!r.is_object()) continue;
    Hit h;
    h.title = get_str(r, "title");
    if (h.title.empty()) h.title = get_str(r, "name");
    h.url = get_str(r, "url");
    if (h.url.empty()) h.url = get_str(r, "link");
    if (h.url.empty()) h.url = get_str(r, "href");
    h.snippet = get_str(r, "content");
    if (h.snippet.empty()) h.snippet = get_str(r, "snippet");
    if (h.snippet.empty()) h.snippet = get_str(r, "description");
    if (h.snippet.empty()) h.snippet = get_str(r, "text");
    if (h.title.empty() && h.url.empty() && h.snippet.empty()) continue;
    out.hits.push_back(h);
  }
  out.ok = true;
  return out;
}

}  // namespace search
}  // namespace fs
