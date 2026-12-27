// lsp_client.cpp - LSP 客户端实现（reproc stdio + JSON-RPC 2.0 分帧）。
#include "core/lsp_client.hpp"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>
#include <vector>

#include <ghc/filesystem.hpp>
#include <reproc/reproc.h>

#include "common/fs_path.hpp"

namespace fs {

namespace {

int64_t now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// 把 "clangd --stdio" 拆成 argv。引号包住的段当一个参数（Windows 路径带空格）。
std::vector<std::string> split_command(const std::string& cmd) {
  std::vector<std::string> out;
  std::string cur;
  bool in_quote = false;
  for (size_t i = 0; i < cmd.size(); ++i) {
    char c = cmd[i];
    if (c == '"') {
      in_quote = !in_quote;
      continue;
    }
    if (!in_quote && (c == ' ' || c == '\t')) {
      if (!cur.empty()) {
        out.push_back(cur);
        cur.clear();
      }
      continue;
    }
    cur.push_back(c);
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

// 路径 -> file:// URI。Windows 盘符要写成 file:///C:/...，反斜杠转正斜杠。
std::string to_uri(const std::string& path) {
  std::string p = path;
  for (size_t i = 0; i < p.size(); ++i) {
    if (p[i] == '\\') p[i] = '/';
  }
  if (p.empty()) return "";
  std::string out = "file://";
  if (p[0] != '/') out += "/";
  out += p;
  return out;
}

// 按 UTF-8 码点数出前 n 个字符占了多少 UTF-16 code unit：LSP 的 character 是
// UTF-16 偏移，CJK 在 UTF-16 里是 1 个 unit 但在 UTF-8 里是 3 个字节。
int utf16_offset(const std::string& line, int chars) {
  int units = 0;
  int seen = 0;
  for (size_t i = 0; i < line.size() && seen < chars; ++i) {
    unsigned char c = static_cast<unsigned char>(line[i]);
    if ((c & 0x80) == 0) {
      ++units;
    } else if ((c & 0xE0) == 0xC0) {
      ++units;
      i += 1;
    } else if ((c & 0xF0) == 0xE0) {
      ++units;
      i += 2;
    } else if ((c & 0xF8) == 0xF0) {
      units += 2;  // 补充平面：代理对
      i += 3;
    }
    ++seen;
  }
  return units;
}

std::string language_id(const std::string& lang) {
  if (lang == "cpp" || lang == "c++" || lang == "cxx" || lang == "c") return "cpp";
  if (lang == "py" || lang == "python") return "python";
  if (lang == "js" || lang == "javascript") return "javascript";
  if (lang == "ts" || lang == "typescript") return "typescript";
  if (lang == "rs" || lang == "rust") return "rust";
  if (lang == "go" || lang == "golang") return "go";
  if (lang == "java") return "java";
  if (lang == "cs" || lang == "csharp") return "csharp";
  if (lang == "json") return "json";
  if (lang == "html") return "html";
  if (lang == "css") return "css";
  if (lang == "md" || lang == "markdown") return "markdown";
  return lang;
}

// 语言 -> 默认服务器命令（设置里没配时用）。找不到就由 reproc_start 报错。
std::string default_command(const std::string& lang) {
  const std::string l = language_id(lang);
  if (l == "cpp") return "clangd";
  if (l == "python") return "pyright-langserver --stdio";
  if (l == "go") return "gopls";
  if (l == "rust") return "rust-analyzer";
  if (l == "javascript" || l == "typescript")
    return "typescript-language-server --stdio";
  return "";
}

// cmd -> LSP method。认得的走映射，带 '/' 的原样当方法名，其余报错。
std::string method_for(const std::string& cmd) {
  if (cmd == "rename") return "textDocument/rename";
  if (cmd == "findReferences" || cmd == "references") return "textDocument/references";
  if (cmd == "hover") return "textDocument/hover";
  if (cmd == "definition" || cmd == "gotoDefinition") return "textDocument/definition";
  if (cmd == "documentSymbol") return "textDocument/documentSymbol";
  if (cmd == "workspaceSymbol") return "workspace/symbol";
  if (cmd == "completion") return "textDocument/completion";
  if (cmd == "diagnostics") return "textDocument/diagnostic";
  if (cmd.find('/') != std::string::npos) return cmd;
  return "";
}

// 从缓冲区里切出一个完整的 LSP 帧（Content-Length 分帧）。
bool try_parse_frame(std::string& buf, Json* out) {
  size_t head_end = buf.find("\r\n\r\n");
  if (head_end == std::string::npos) return false;
  std::string head = buf.substr(0, head_end);
  size_t len = 0;
  bool have_len = false;
  // 头是 "Name: value\r\n" 多行；只认 Content-Length（大小写不敏感）。
  size_t pos = 0;
  while (pos < head.size()) {
    size_t eol = head.find("\r\n", pos);
    std::string line = head.substr(pos, eol == std::string::npos ? std::string::npos
                                                                 : eol - pos);
    size_t colon = line.find(':');
    if (colon != std::string::npos) {
      std::string name = line.substr(0, colon);
      for (size_t i = 0; i < name.size(); ++i) {
        if (name[i] >= 'A' && name[i] <= 'Z') name[i] = static_cast<char>(name[i] + 32);
      }
      if (name == "content-length") {
        len = static_cast<size_t>(std::strtoul(line.c_str() + colon + 1, nullptr, 10));
        have_len = true;
      }
    }
    if (eol == std::string::npos) break;
    pos = eol + 2;
  }
  if (!have_len) return false;
  const size_t body_start = head_end + 4;
  if (buf.size() < body_start + len) return false;
  std::string body = buf.substr(body_start, len);
  buf.erase(0, body_start + len);
  Json j;
  if (!jsonutil::parse(body, &j)) return false;
  *out = j;
  return true;
}

}  // namespace

struct LspClient::Server {
  reproc_t* h = nullptr;
  std::string key;      // lang + "|" + cwd
  std::string root_uri;
  std::string buf;      // 未消费的 stdout 字节
  int64_t next_id = 1;
  bool initialized = false;
  std::string opened_uri;
  bool dead = false;

  ~Server() {
    if (h) {
      reproc_terminate(h);
      reproc_wait(h, 200);
      reproc_kill(h);
      reproc_wait(h, 200);
      reproc_destroy(h);
      h = nullptr;
    }
  }
};

LspClient::LspClient() {}
LspClient::~LspClient() { shutdown(); }

void LspClient::set_servers(const Json& servers) {
  std::lock_guard<std::mutex> lk(mu_);
  servers_ = servers.is_object() ? servers : Json::object();
}

void LspClient::shutdown() {
  std::lock_guard<std::mutex> lk(mu_);
  servers_running_.clear();
}

namespace {

// 写一帧到服务器 stdin。nonblocking 下可能部分写，循环到写完或超时。
bool write_all(reproc_t* h, const std::string& data, int timeout_ms, std::string* err) {
  int64_t deadline = now_ms() + timeout_ms;
  size_t off = 0;
  while (off < data.size()) {
    int n = reproc_write(h, reinterpret_cast<const uint8_t*>(data.data() + off),
                         data.size() - off);
    if (n > 0) {
      off += static_cast<size_t>(n);
      continue;
    }
    if (n == REPROC_EPIPE) {
      *err = "language server closed stdin";
      return false;
    }
    if (n != REPROC_EWOULDBLOCK) {
      *err = std::string("write failed: ") + reproc_strerror(n);
      return false;
    }
    if (now_ms() >= deadline) {
      *err = "write timed out";
      return false;
    }
    reproc_event_source src;
    src.process = h;
    src.interests = REPROC_EVENT_IN;
    src.events = 0;
    reproc_poll(&src, 1, 50);
  }
  return true;
}

bool send_frame(reproc_t* h, const Json& msg, int timeout_ms, std::string* err) {
  std::string body = dump_safe(msg);
  std::string frame = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  return write_all(h, frame, timeout_ms, err);
}

// 读一帧。跳过通知和服务器发来的请求（后者要回一个空 result，否则有的服务器会等）。
bool read_frame(reproc_t* h, std::string& buf, Json* out, int timeout_ms,
                std::string* err) {
  int64_t deadline = now_ms() + timeout_ms;
  for (;;) {
    if (try_parse_frame(buf, out)) return true;
    uint8_t tmp[4096];
    int n = reproc_read(h, REPROC_STREAM_OUT, tmp, sizeof(tmp));
    if (n > 0) {
      buf.append(reinterpret_cast<const char*>(tmp), static_cast<size_t>(n));
      continue;
    }
    if (n == REPROC_EPIPE) {
      *err = "language server closed stdout";
      return false;
    }
    if (n < 0 && n != REPROC_EWOULDBLOCK) {
      *err = std::string("read failed: ") + reproc_strerror(n);
      return false;
    }
    int64_t left = deadline - now_ms();
    if (left <= 0) {
      *err = "language server timed out";
      return false;
    }
    reproc_event_source src;
    src.process = h;
    src.interests = REPROC_EVENT_OUT;
    src.events = 0;
    int pr = reproc_poll(&src, 1, static_cast<int>(left));
    if (pr == 0) {
      *err = "language server timed out";
      return false;
    }
    if (pr < 0) {
      *err = std::string("poll failed: ") + reproc_strerror(pr);
      return false;
    }
  }
}

}  // namespace

FsResult LspClient::call(const Json& args, Json* out) {
  const std::string lang = jsonutil::get<std::string>(args, "lang", "");
  const std::string cmd = jsonutil::get<std::string>(args, "cmd", "");
  if (lang.empty()) {
    return FsResult::error(ErrCode::kInvalidArg, "lsp: lang is required");
  }
  if (cmd.empty()) {
    return FsResult::error(ErrCode::kInvalidArg, "lsp: cmd is required");
  }
  const std::string method = method_for(cmd);
  if (method.empty()) {
    return FsResult::error(ErrCode::kInvalidArg,
                           "lsp: unknown command '" + cmd +
                               "' (use rename/findReferences/hover/definition "
                               "or a raw JSON-RPC method like textDocument/hover)");
  }
  Json a = args.contains("args") && args["args"].is_object() ? args["args"] : Json::object();
  const std::string path = jsonutil::get<std::string>(a, "path", "");
  const std::string cwd = jsonutil::get<std::string>(args, "cwd", "");
  const int timeout_ms =
      static_cast<int>(jsonutil::get_int(args, "timeoutMs", 15000));

  std::lock_guard<std::mutex> lk(mu_);

  // ---- 服务器命令：设置优先，否则按语言猜 ----
  std::string command;
  std::vector<std::string> extra_args;
  if (servers_.is_object() && servers_.contains(lang)) {
    const Json& v = servers_[lang];
    if (v.is_string()) {
      command = v.get<std::string>();
    } else if (v.is_object()) {
      command = jsonutil::get<std::string>(v, "command", "");
      if (v.contains("args") && v["args"].is_array()) {
        for (size_t i = 0; i < v["args"].size(); ++i) {
          if (v["args"][i].is_string()) extra_args.push_back(v["args"][i].get<std::string>());
        }
      }
    }
  }
  if (command.empty()) command = default_command(lang);
  if (command.empty()) {
    return FsResult::error(
        ErrCode::kNotSupported,
        "no LSP server configured for '" + lang +
            "'; set it in Settings > Environment (lsp.servers)");
  }
  std::vector<std::string> argv = split_command(command);
  for (size_t i = 0; i < extra_args.size(); ++i) argv.push_back(extra_args[i]);
  if (argv.empty()) {
    return FsResult::error(ErrCode::kInvalidArg, "empty LSP command");
  }

  // ---- 复用或启动进程 ----
  const std::string key = lang + "|" + cwd;
  std::unique_ptr<Server>& slot = servers_running_[key];
  if (slot && slot->dead) slot.reset();
  if (!slot) {
    std::unique_ptr<Server> s(new Server());
    s->key = key;
    s->root_uri = to_uri(cwd.empty() ? ghc::filesystem::current_path().string() : cwd);
    std::vector<const char*> cargv;
    for (size_t i = 0; i < argv.size(); ++i) cargv.push_back(argv[i].c_str());
    cargv.push_back(nullptr);
    reproc_t* h = reproc_new();
    reproc_options opts;
    std::memset(&opts, 0, sizeof(opts));
    opts.working_directory = cwd.empty() ? nullptr : cwd.c_str();
    opts.redirect.in.type = REPROC_REDIRECT_PIPE;
    opts.redirect.out.type = REPROC_REDIRECT_PIPE;
    // stderr 丢掉：clangd 的日志会写在这里，混进 stdout 会破坏分帧。
    opts.redirect.err.type = REPROC_REDIRECT_DISCARD;
    opts.stop = (reproc_stop_actions)REPROC_STOP_ACTIONS_NULL;
    opts.nonblocking = true;
    int rc = reproc_start(h, cargv.data(), opts);
    if (rc < 0) {
      std::string msg = reproc_strerror(rc);
      reproc_destroy(h);
      return FsResult::error(ErrCode::kNotFound,
                             "cannot start LSP server '" + command + "': " + msg);
    }
    s->h = h;
    slot = std::move(s);
  }
  Server& s = *slot;

  std::string err;
  // ---- initialize 握手（首次）----
  if (!s.initialized) {
    Json init = Json::object();
    init["jsonrpc"] = "2.0";
    init["id"] = s.next_id++;
    init["method"] = "initialize";
    Json params = Json::object();
    params["processId"] = nullptr;
    params["rootUri"] = s.root_uri;
    params["capabilities"] = Json::object();
    init["params"] = params;
    if (!send_frame(s.h, init, timeout_ms, &err)) {
      s.dead = true;
      return FsResult::error(ErrCode::kIo, "lsp initialize: " + err);
    }
    const int64_t want = init["id"].get<int64_t>();
    bool got = false;
    for (;;) {
      Json msg;
      if (!read_frame(s.h, s.buf, &msg, timeout_ms, &err)) {
        s.dead = true;
        return FsResult::error(ErrCode::kIo, "lsp initialize: " + err);
      }
      // 服务器发来的请求（有 method + id）：回空 result，别让它干等。
      if (msg.contains("method") && msg.contains("id")) {
        Json reply = Json::object();
        reply["jsonrpc"] = "2.0";
        reply["id"] = msg["id"];
        reply["result"] = nullptr;
        std::string werr;
        send_frame(s.h, reply, timeout_ms, &werr);
        continue;
      }
      if (msg.contains("id") && msg["id"].is_number() &&
          msg["id"].get<int64_t>() == want) {
        if (msg.contains("error")) {
          s.dead = true;
          return FsResult::error(ErrCode::kRemote,
                                 "lsp initialize failed: " + dump_safe(msg["error"]));
        }
        got = true;
        break;
      }
    }
    if (!got) {
      s.dead = true;
      return FsResult::error(ErrCode::kRemote, "lsp initialize: no response");
    }
    Json inited = Json::object();
    inited["jsonrpc"] = "2.0";
    inited["method"] = "initialized";
    inited["params"] = Json::object();
    if (!send_frame(s.h, inited, timeout_ms, &err)) {
      s.dead = true;
      return FsResult::error(ErrCode::kIo, "lsp initialized: " + err);
    }
    s.initialized = true;
  }

  // ---- didOpen：把文件内容推给服务器（否则 clangd 对未打开的文件回空）----
  std::string uri;
  if (!path.empty()) {
    uri = to_uri(path);
    if (s.opened_uri != uri) {
      std::ifstream in(path, std::ios::binary);
      if (!in) {
        return FsResult::error(ErrCode::kNotFound, "cannot read file: " + path);
      }
      std::string text((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
      Json open = Json::object();
      open["jsonrpc"] = "2.0";
      open["method"] = "textDocument/didOpen";
      Json tp = Json::object();
      tp["uri"] = uri;
      tp["languageId"] = language_id(lang);
      tp["version"] = 1;
      tp["text"] = text;
      Json op = Json::object();
      op["textDocument"] = tp;
      open["params"] = op;
      if (!send_frame(s.h, open, timeout_ms, &err)) {
        s.dead = true;
        return FsResult::error(ErrCode::kIo, "lsp didOpen: " + err);
      }
      s.opened_uri = uri;
    }
  }

  // ---- 真正的请求 ----
  Json req = Json::object();
  req["jsonrpc"] = "2.0";
  const int64_t id = s.next_id++;
  req["id"] = id;
  req["method"] = method;
  Json params = Json::object();
  if (!uri.empty()) {
    Json td = Json::object();
    td["uri"] = uri;
    params["textDocument"] = td;
  }
  // line/column 是 1-based（和 edit_file 一致），LSP 要 0-based。
  const int line1 = static_cast<int>(jsonutil::get_int(a, "line", 0));
  const int col1 = static_cast<int>(jsonutil::get_int(a, "column", 0));
  if (line1 > 0 || col1 > 0) {
    int line0 = line1 > 0 ? line1 - 1 : 0;
    int char0 = col1 > 0 ? col1 - 1 : 0;
    // UTF-16 偏移：读一下那一行，按码点换算。
    if (!path.empty() && char0 > 0) {
      std::ifstream in(path, std::ios::binary);
      std::string text;
      if (in) {
        std::string all((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
        size_t start = 0;
        for (int i = 0; i < line0 && start != std::string::npos; ++i) {
          size_t nl = all.find('\n', start);
          start = nl == std::string::npos ? std::string::npos : nl + 1;
        }
        if (start != std::string::npos) {
          size_t nl = all.find('\n', start);
          text = all.substr(start, nl == std::string::npos ? std::string::npos
                                                           : nl - start);
          if (!text.empty() && text.back() == '\r') text.pop_back();
          char0 = utf16_offset(text, char0);
        }
      }
    }
    Json pos = Json::object();
    pos["line"] = line0;
    pos["character"] = char0;
    params["position"] = pos;
  }
  if (method == "textDocument/rename") {
    params["newName"] = jsonutil::get<std::string>(a, "newName", "");
  }
  if (method == "textDocument/references") {
    Json ctx = Json::object();
    ctx["includeDeclaration"] = jsonutil::get<bool>(a, "includeDeclaration", true);
    params["context"] = ctx;
  }
  if (method == "workspace/symbol") {
    params["query"] = jsonutil::get<std::string>(a, "query", "");
  }
  // 原始 method：把 args 里剩下的键原样带上（path/line/column 已经消费过）。
  if (cmd.find('/') != std::string::npos) {
    for (Json::const_iterator it = a.begin(); it != a.end(); ++it) {
      if (it.key() == "path" || it.key() == "line" || it.key() == "column") continue;
      if (!params.contains(it.key())) params[it.key()] = it.value();
    }
  }
  req["params"] = params;
  if (!send_frame(s.h, req, timeout_ms, &err)) {
    s.dead = true;
    return FsResult::error(ErrCode::kIo, "lsp request: " + err);
  }

  // ---- 等这个 id 的响应（跳过通知 / 服务器请求）----
  Json result = nullptr;
  for (;;) {
    Json msg;
    if (!read_frame(s.h, s.buf, &msg, timeout_ms, &err)) {
      s.dead = true;
      return FsResult::error(ErrCode::kTimeout, "lsp " + cmd + ": " + err);
    }
    if (msg.contains("method") && msg.contains("id")) {
      Json reply = Json::object();
      reply["jsonrpc"] = "2.0";
      reply["id"] = msg["id"];
      reply["result"] = nullptr;
      std::string werr;
      send_frame(s.h, reply, timeout_ms, &werr);
      continue;
    }
    if (!msg.contains("id") || !msg["id"].is_number()) continue;
    if (msg["id"].get<int64_t>() != id) continue;
    if (msg.contains("error")) {
      return FsResult::error(ErrCode::kRemote,
                             "lsp " + cmd + ": " + dump_safe(msg["error"]));
    }
    result = msg.contains("result") ? msg["result"] : Json(nullptr);
    break;
  }

  Json o = Json::object();
  o["lang"] = lang;
  o["cmd"] = cmd;
  o["method"] = method;
  o["result"] = result;
  if (out) *out = o;
  return FsResult::success(o);
}

}  // namespace fs
