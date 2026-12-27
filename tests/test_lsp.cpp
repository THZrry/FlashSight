// test_lsp.cpp - LSP 客户端：进程启动 + JSON-RPC 握手 + didOpen + 请求。
//
// 真的起一个语言服务器太慢也不可移植（clangd 要几秒、CI 上不一定装），所以
// 这里用一个"假服务器"：一个用系统 shell 跑的小脚本，读 Content-Length 分帧
// 的 JSON-RPC，按真实 LSP 的流程回答 initialize / didOpen / 请求。
#include "test_framework.hpp"

#include "core/lsp_client.hpp"

#include <fstream>
#include <string>

using namespace fs;

namespace {

// 假服务器：一个 Python 脚本，实现最小的 LSP 握手。
// 用 python 是因为它在测试环境里一定有（Windows 上是 python.exe）。
std::string write_fake_server(const std::string& dir) {
  const std::string path = dir + "/fake_lsp.py";
  std::ofstream out(path, std::ios::binary);
  out << R"PY(import json, sys

def read_frame():
    length = 0
    while True:
        line = sys.stdin.buffer.readline()
        if not line:
            return None
        line = line.decode('utf-8', 'replace').strip()
        if not line:
            break
        if line.lower().startswith('content-length:'):
            length = int(line.split(':', 1)[1].strip())
    body = sys.stdin.buffer.read(length)
    if not body:
        return None
    return json.loads(body.decode('utf-8'))

def write_frame(obj):
    body = json.dumps(obj).encode('utf-8')
    sys.stdout.buffer.write(b'Content-Length: %d\r\n\r\n' % len(body))
    sys.stdout.buffer.write(body)
    sys.stdout.buffer.flush()

opened = []
while True:
    msg = read_frame()
    if msg is None:
        break
    method = msg.get('method', '')
    mid = msg.get('id')
    if method == 'initialize':
        write_frame({'jsonrpc': '2.0', 'id': mid,
                     'result': {'capabilities': {'hoverProvider': True}}})
    elif method == 'initialized':
        pass
    elif method == 'textDocument/didOpen':
        opened.append(msg['params']['textDocument']['uri'])
    elif method == 'textDocument/hover':
        write_frame({'jsonrpc': '2.0', 'id': mid,
                     'result': {'contents': {'kind': 'plaintext',
                                             'value': 'opened=%d' % len(opened)}}})
    elif method == 'textDocument/rename':
        write_frame({'jsonrpc': '2.0', 'id': mid,
                     'result': {'changes': {}}})
    elif method == 'test/error':
        write_frame({'jsonrpc': '2.0', 'id': mid,
                     'error': {'code': -32601, 'message': 'no such method'}})
    else:
        write_frame({'jsonrpc': '2.0', 'id': mid, 'result': None})
)PY";
  out.close();
  return path;
}

}  // namespace

// 参数校验：缺 lang / 缺 cmd / 未知命令都在起进程之前就被拒掉。
FS_TEST(lsp_rejects_bad_arguments) {
  LspClient lsp;
  Json out;
  {
    Json a = Json::object();
    a["cmd"] = "hover";
    FsResult r = lsp.call(a, &out);
    EXPECT_TRUE(!r.ok());
    EXPECT_TRUE(r.message.find("lang") != std::string::npos);
  }
  {
    Json a = Json::object();
    a["lang"] = "cpp";
    FsResult r = lsp.call(a, &out);
    EXPECT_TRUE(!r.ok());
    EXPECT_TRUE(r.message.find("cmd") != std::string::npos);
  }
  {
    Json a = Json::object();
    a["lang"] = "cpp";
    a["cmd"] = "notARealCommand";
    FsResult r = lsp.call(a, &out);
    EXPECT_TRUE(!r.ok());
    EXPECT_TRUE(r.message.find("unknown command") != std::string::npos);
  }
}

// 没有设置服务器、语言也没有内置默认值时，给出可读的错误（而不是崩）。
FS_TEST(lsp_unknown_language_has_no_default_server) {
  LspClient lsp;
  Json a = Json::object();
  a["lang"] = "brainfuck";
  a["cmd"] = "hover";
  Json out;
  FsResult r = lsp.call(a, &out);
  EXPECT_TRUE(!r.ok());
  EXPECT_TRUE(r.message.find("no LSP server configured") != std::string::npos);
}

// 完整的握手链路：起进程 -> initialize -> initialized -> didOpen -> hover。
// 走的是真实的 reproc stdio 和 Content-Length 分帧。
FS_TEST(lsp_full_handshake_and_request) {
  fstest::TempDir tmp("lsp");
  const std::string script = write_fake_server(tmp.path());
  // 目标文件：didOpen 要读它的内容。
  const std::string src = tmp.path() + "/sample.cpp";
  {
    std::ofstream f(src, std::ios::binary);
    f << "int main() { return 0; }\n";
  }
  LspClient lsp;
  Json servers = Json::object();
  servers["cpp"] = "python \"" + script + "\"";
  lsp.set_servers(servers);

  Json a = Json::object();
  a["lang"] = "cpp";
  a["cmd"] = "hover";
  a["cwd"] = tmp.path();
  a["timeoutMs"] = 20000;
  Json args = Json::object();
  args["path"] = src;
  args["line"] = 1;
  args["column"] = 5;
  a["args"] = args;
  Json out;
  FsResult r = lsp.call(a, &out);
  ASSERT_TRUE(r.ok());
  EXPECT_EQ(out["method"].get<std::string>(), std::string("textDocument/hover"));
  // 假服务器把 didOpen 的次数写进 hover 结果：1 说明 didOpen 真的发出去了。
  std::string dumped = out.dump();
  EXPECT_TRUE(dumped.find("opened=1") != std::string::npos);

  // 第二次调用复用同一个进程，不重新 didOpen（同一个文件）。
  FsResult r2 = lsp.call(a, &out);
  EXPECT_TRUE(r2.ok());
  EXPECT_TRUE(out.dump().find("opened=1") != std::string::npos);
  lsp.shutdown();
}

// 服务器回 JSON-RPC error 时，错误要带上服务器给的消息。
FS_TEST(lsp_server_error_is_reported) {
  fstest::TempDir tmp("lsp");
  const std::string script = write_fake_server(tmp.path());
  LspClient lsp;
  Json servers = Json::object();
  servers["cpp"] = "python \"" + script + "\"";
  lsp.set_servers(servers);

  Json a = Json::object();
  a["lang"] = "cpp";
  a["cmd"] = "test/error";
  a["cwd"] = tmp.path();
  a["timeoutMs"] = 20000;
  Json out;
  FsResult r = lsp.call(a, &out);
  EXPECT_TRUE(!r.ok());
  EXPECT_TRUE(r.message.find("no such method") != std::string::npos);
  lsp.shutdown();
}

// 命令不存在时 reproc_start 失败，错误要说明是哪个命令。
FS_TEST(lsp_missing_server_binary_is_reported) {
  LspClient lsp;
  Json servers = Json::object();
  servers["cpp"] = "definitely-not-a-real-lsp-binary-xyz";
  lsp.set_servers(servers);
  Json a = Json::object();
  a["lang"] = "cpp";
  a["cmd"] = "hover";
  a["timeoutMs"] = 5000;
  Json out;
  FsResult r = lsp.call(a, &out);
  EXPECT_TRUE(!r.ok());
  EXPECT_TRUE(r.message.find("cannot start LSP server") != std::string::npos);
  EXPECT_TRUE(r.message.find("definitely-not-a-real-lsp-binary-xyz") !=
              std::string::npos);
}
