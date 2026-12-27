// settings_store.hpp - two-level settings (global + project), source-tagged
// 10-appcore「SettingsStore」；settings.* FsApi 来源标注
#pragma once

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <ghc/filesystem.hpp>

#include "fs_error.hpp"
#include "fs_json.hpp"
#include "fs_types.hpp"

namespace fs {

// 设置键（全局/项目两级；冲突项目优先，可 ignoreGlobal）
// 键组织：使用点分路径，如 "permissions.file.blacklist"、"terminal.shell"
constexpr char kKeyNewSessionModel[] = "session.default.model";
constexpr char kKeyNewSessionThinking[] = "session.default.thinking";
constexpr char kKeyNewSessionFilePerm[] = "session.default.filePerm";
constexpr char kKeyNewSessionAutoMode[] = "session.default.autoMode";
constexpr char kKeyNewSessionEnterSend[] = "session.default.enterSend";
constexpr char kKeyTerminalShell[] = "terminal.shell";           // 显式指定（空=自动探测）
constexpr char kKeyTerminalEncoding[] = "terminal.encoding";     // 空=系统默认
constexpr char kKeyPermNetworkEnabled[] = "permissions.network.enabled";  // 网络总开关
constexpr char kKeyPermNetworkVerifyCert[] = "permissions.network.verifyCert";
constexpr char kKeyPermTerminalEnabled[] = "permissions.terminal.enabled";
constexpr char kKeyPermAutoGitInit[] = "permissions.files.autoGitInit";
constexpr char kKeyPermFileBlacklist[] = "permissions.files.blacklist";   // string[]
constexpr char kKeyPermFileWhitelist[] = "permissions.files.whitelist";   // string[]
constexpr char kKeyEnvVars[] = "environment.vars";               // {name: {value, source}}
constexpr char kKeyCliTools[] = "environment.cliTools";          // {key: {path, source}}
constexpr char kKeyUiLang[] = "ui.language";                     // "auto|zh|en"
// --- P3 补齐（goal.md 设置面；UI 在 P4 落地，键先行）---
// 摘要模型（空=继承会话模型）
constexpr char kKeyModelPrefSummary[] = "model.pref.summary";     // {model} 空=继承会话模型
// 子代理角色模型：值是模型 id，空串=继承会话模型。
//   main          subagent_spawn 原始入口（逃生口）
//   researchStep  research_step（只读调研）
//   completeStep  complete_step / step
//   emitSteps     emit_steps 发射的步骤
// 工具 schema 不再有 model 参数，子代理用哪个模型只由这里决定。
constexpr char kKeyModelRoleMain[] = "model.role.main";
constexpr char kKeyModelRoleResearchStep[] = "model.role.researchStep";
constexpr char kKeyModelRoleCompleteStep[] = "model.role.completeStep";
constexpr char kKeyModelRoleEmitSteps[] = "model.role.emitSteps";
// 逐模型设置（provider.md §4：用户自定义 > API > 预置 > 保守缺省）。
// 形状：{providerId: [ModelEntry...]}；存的是**用户改过**的模型，
// 所以"是否启用/能力标签/思考档位/重试"这些覆盖项都在这里，与 provider 连接分开。
constexpr char kKeyProviderModels[] = "provider.models";
// 上一次从 API 获取到的模型列表。与 provider.models 分开：那是用户改过的覆盖项，
// 这是机器取回的事实（上下文长度/最大输出/思考档位）。必须持久化——只放在内存里
// 的话，重启后 resolve() 拿不到 context_len，上下文水位就静悄悄地不显示了。
constexpr char kKeyProviderApiModels[] = "provider.apiModels";
// Web 服务（远程访问）：监听地址、端口、访问密码。
//   server.host     "127.0.0.1"（默认，仅本机）或 "0.0.0.0"（局域网/远程可达）
//   server.port     0 = 系统分配；>0 = 固定端口
//   server.password 非空时，远程访问需要密码（本机回环始终免密）
// 改动即时生效：FsApi 收到 set 后重启内嵌服务器。
constexpr char kKeyServerHost[] = "server.host";
constexpr char kKeyServerPort[] = "server.port";
constexpr char kKeyServerPassword[] = "server.password";
// 子代理开关/模型（settings-子代理；预置名见 builtin_preset_agents）
constexpr char kKeySubagents[] = "subagents";                     // {name: {enabled, model}}
// 长期记忆（provider.md 5：用户偏好管理）
constexpr char kKeyLongMemory[] = "model.longMemory";             // {key: value}
// 外观（设置-通用-外观）
// 调色板与深浅是两个维度：ui.theme 选"哪套配色"，ui.mode 选"这套配色的浅色/深色"
// （auto = 跟随系统）。拆开之后每套配色都自动有浅深两面。
constexpr char kKeyUiTheme[] = "ui.theme";                        // 调色板名
constexpr char kKeyUiMode[] = "ui.mode";                          // "auto|light|dark"
constexpr char kKeyUiFont[] = "ui.font";                          // {family, size, monoFamily}
constexpr char kKeyUiCodeHighlight[] = "ui.codeHighlight";        // bool
constexpr char kKeyUiTabs[] = "ui.tabs";                          // "top|left" 标签页位置
constexpr char kKeyUiTabTooltip[] = "ui.tabTooltip";              // bool 悬停显示完整会话名
constexpr char kKeyUiMaxTabs[] = "ui.maxTabs";                    // 会话标签上限（0=不限）
// 浏览器控制（设置-通用-浏览器控制）
constexpr char kKeyBrowserEnabled[] = "browser.enabled";
constexpr char kKeyBrowserDriver[] = "browser.driver";            // driver 路径/名
constexpr char kKeyBrowserPerms[] = "browser.permissions";       // {net, certs}
// 电脑控制（设置-通用-电脑控制）
constexpr char kKeyComputerEnabled[] = "computer.enabled";
constexpr char kKeyComputerScreenshot[] = "computer.screenshot";  // 截图开关
// 快捷键（设置-其他-快捷键；v1 只做可配表）
constexpr char kKeyShortcuts[] = "shortcuts";                     // {action: keys}
// 用量保留天数（usage.md 3；默认 90）
constexpr char kKeyUsageRetainDays[] = "usage.retainDays";
// HistoryBuilder 阈值（session-history.md 3；N 与 token 预算进设置）
constexpr char kKeyHistoryRecentTurns[] = "history.recentTurns";  // 默认 20
constexpr char kKeyHistoryTokenBudget[] = "history.tokenBudget";  // 默认 32000
// 压缩阈值：上下文水位（上一次请求的 prompt tokens / 模型窗口）达到该百分比
// 就**全量压缩**（所有轮折成摘要，不保留原文、不截断消息）。短视图只是窗口
// 装不下时把摘要进一步压小的 fallback。
constexpr char kKeyHistoryCompressAtPct[] = "history.compressAtPct";  // 默认 80
// Deprecated: compaction no longer keeps a raw suffix. Kept for old config
// files; the value is ignored.
constexpr char kKeyHistoryKeepTurns[] = "history.keepTurns";  // ignored
// 防过拟合开关（agent-loop.md 5；默认关）
constexpr char kKeyOverfitEnabled[] = "session.overfitEnabled";
// 子代理上限（agent-loop.md 6；默认并行 4/深度 3）
constexpr char kKeySubagentMaxParallel[] = "subagents.maxParallel";
constexpr char kKeySubagentMaxDepth[] = "subagents.maxDepth";
// 思考语言（addon2：工具 skill 中英双语，切换输出语言；"auto|zh|en"）
constexpr char kKeyThinkingLang[] = "model.thinkingLang";
// LSP 服务器表（addon2 依赖特定环境）：{lang: {command, args[]}}；可自动在 PATH 搜索
constexpr char kKeyLspServers[] = "lsp.servers";
// MCP / 外部工具注册表（[{name, dir, enabled}]；重启后恢复）
constexpr char kKeyMcpEntries[] = "mcp.entries";
// 用户 skill 表（[{name,title,description,body,dir,enabled}]；内置 skill 是代码，
// 不进设置，只有用户导入/新建的才需要持久化）
constexpr char kKeySkills[] = "skills.entries";
// 网络代理（httplib 不读系统代理；在此显式设置）
constexpr char kKeyNetworkProxyHost[] = "permissions.network.proxyHost";
constexpr char kKeyNetworkProxyPort[] = "permissions.network.proxyPort";
// Web 搜索后端（search_web 工具）。搜索没有通用协议，各家 API 不同，所以做成
// "可配置的 HTTP 搜索 API"：
//   search.provider  "tavily" | "brave" | "searxng" | "custom" | ""（关闭）
//   search.endpoint  完整 URL（custom 必填；其余留空用预置地址）
//   search.apiKey    Bearer / X-API-Key（searxng 不需要）
//   search.maxResults 默认条数
// 未配置时 search_web 返回明确错误并提示去哪里配置，而不是假装成功。
constexpr char kKeySearchProvider[] = "search.provider";
constexpr char kKeySearchEndpoint[] = "search.endpoint";
constexpr char kKeySearchApiKey[] = "search.apiKey";
constexpr char kKeySearchMaxResults[] = "search.maxResults";

// 返回时带来源标注
struct SettingValue {
  Json value;
  std::string source;  // "global" | "project" | "merged-default"
  bool global_set = false;
  bool project_set = false;
};

class SettingsStore {
 public:
  SettingsStore(const ghc::filesystem::path& global_dir,
                const ghc::filesystem::path& project_dir,
                bool allow_global_read = true);

  // 读取：项目覆盖全局（除非 ignoreGlobal），未设返回 merged-default
  SettingValue get(const std::string& key) const;
  Json get_value(const std::string& key,
                           const Json& def) const;

  // 环境变量合并（terminal.md 5：全局 + 项目覆盖，ignoreGlobal 时只取项目）
  // 返回 {name: value}；附带来源标注版本见 merged_env_sourced
  std::map<std::string, std::string> merged_env() const;
  // CLI 工具路径合并（同规则；返回 {key: path}）
  std::map<std::string, std::string> merged_cli_tools() const;

  // 写入全局或项目级
  FsResult set_global(const std::string& key, const Json& value);
  FsResult set_project(const std::string& key, const Json& value);
  // 删除（恢复默认）
  FsResult unset_global(const std::string& key);
  FsResult unset_project(const std::string& key);

  // 项目级 ignoreGlobal 开关
  FsResult set_ignore_global(bool ignore);
  bool ignore_global() const {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    return ignore_global_;
  }

  // 持久化（加载与保存；保存 = 原子写）
  void load() const;
  // Re-read config.json / project.json if another instance changed them.
  //
  // The user's requirement: "全局配置可以不持锁只监听". Reads go through get() /
  // get_value(), which call this first; writes stay last-writer-wins through
  // write_atomic (pid-tagged temp + rename). No cross-process lock is taken, so
  // five instances never serialise on a settings read.
  void reload_if_changed() const;
  FsResult save_global();
  FsResult save_project();  // 项目级为空也可写

  // 全量导出（设置页用，带来源）
  Json dump_global() const {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    return global_->doc;
  }
  Json dump_project() const {
    std::lock_guard<std::recursive_mutex> lk(mu_);
    return project_->doc;
  }

 private:
  // 递归锁：公开方法会互相调用（get -> reload_if_changed -> load；get_value -> get）。
  // 保护 doc、ignore_global_、seen_* 与 last_reload_check_ms_。
  mutable std::recursive_mutex mu_;
  struct Doc {
    ghc::filesystem::path path;
    // `mutable`: load()/reload_if_changed() are const (called from get()), and
    // they refresh this from disk. A read path may refresh a cache.
    mutable Json doc = Json::object();
  };

  ghc::filesystem::path global_dir_;
  ghc::filesystem::path project_dir_;
  bool allow_global_read_ = true;
  mutable bool ignore_global_ = false;
  Doc* global_ = nullptr;
  Doc* project_ = nullptr;

  mutable Doc global_doc_;
  mutable Doc project_doc_;
  // File state when each doc was read (0 = never). reload_if_changed() compares
  // them so an edit made by ANOTHER instance is picked up without a lock.
  mutable int64_t global_seen_ms_ = 0;
  mutable uint64_t global_seen_size_ = 0;
  mutable int64_t project_seen_ms_ = 0;
  mutable uint64_t project_seen_size_ = 0;
  mutable int64_t last_reload_check_ms_ = 0;
  void note_doc_state(Doc& d, int64_t* ms, uint64_t* size) const;
  bool doc_changed(const Doc& d, int64_t ms, uint64_t size) const;
  ghc::filesystem::path global_file() const;
  ghc::filesystem::path project_file() const;

  // 把 ui.language 推给 i18n 层（load 之后与 set_global 时各调一次）
  void sync_language() const;

  FsResult persist(Doc& d);
  void load_doc(Doc& d) const;
};

// 取得差值键列表（调试用）
std::vector<std::string> diff_keys(const Json& a, const Json& b);

}  // namespace fs