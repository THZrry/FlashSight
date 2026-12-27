// lsp_client.hpp - LSP 客户端：起语言服务器进程（stdio）+ JSON-RPC 2.0 握手 + 请求。
//
// 工具层（tools/lsp_tools.cpp）只转发 ctx.lsp_call；进程、分帧、握手都在这里。
// 一个 (lang, cwd) 一个进程，第一次调用时启动并 initialize，之后复用。
#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "fs_error.hpp"
#include "fs_json.hpp"

namespace fs {

class LspClient {
 public:
  LspClient();
  ~LspClient();
  LspClient(const LspClient&) = delete;
  LspClient& operator=(const LspClient&) = delete;

  // args: {lang, cmd, args:{path,line,column,newName,...}, cwd?}
  // lang 决定用哪个服务器；cmd 是 rename/findReferences/hover/... 或原始
  // JSON-RPC method。line/column 是 1-based（和 edit_file 一致），这里转 0-based。
  FsResult call(const Json& args, Json* out);

  // lsp.servers 设置的值：{lang: "命令 参数..."} 或 {lang: {command, args[]}}。
  // 每次调用前由宿主刷新，所以改设置不用重启。
  void set_servers(const Json& servers);

  // 结束所有语言服务器（退出 / 测试）。
  void shutdown();

 private:
  struct Server;
  std::mutex mu_;
  Json servers_ = Json::object();
  std::map<std::string, std::unique_ptr<Server> > servers_running_;
};

}  // namespace fs
