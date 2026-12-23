# FlashSight Notes

The process of project: P0 环境搭建 + P1 AppCore

<1>(SOLVED): 网络不可直连 GitHub，本机 v2ray 代理 127.0.0.1:10809（系统代理已启用）。
  所有 curl/git clone 需 `-x http://127.0.0.1:10809`。curl 直连 exit 6/28，走代理后正常。
  经验：环境里 Bash 是 cmd 兼容（无 unix 管道工具），脚本一律 .bat；且每次 Bash 调用是全新进程，
  set 的环境变量不保留，必须写进 .bat 里或每条命令带上。

<2>(SOLVED): mbedtls 4.x development 分支不可用：`build_info.h` include `tf-psa-crypto/build_info.h`，
  且 3rdparty 目录里没有对应子模块。改定稿 3.6.4 LTS（v3.6.4 tag），并需 `git clone` mbedtls-framework
  到 `framework/`（release 包不带该子模块）。CMake 配置时 config.py 依赖 framework 内 mbedtls_framework 模块。
  构建还要 `-DCMAKE_C_FLAGS=-Wno-error=format`（GCC16 对 `%I64d`/long long 的 -Wformat 升为 error），
  链接要 `-lcrypt32 -lbcrypt -lws2_32`。这些已全部验证，写进 temp/environment.md 和 scripts/fetch_3rdparty.bat。

<3>(SOLVED): dtl v1.20 `enableTrivial() const` 内给成员 `trivial` 赋值，GCC16 报 -Wtemplate-body。
  解法：`bool trivial;` → `mutable bool trivial;`（Diff.hpp 第 66 行附近）。已 patch 到 3rdparty 里。

<4>(SOLVED): cpp-httplib(master) 支持 mbedTLS（CPPHTTPLIB_MBEDTLS_SUPPORT），
  与 mbedtls 3.6.4 链接 OK，并实测通过 127.0.0.1:10809 代理请求 raw.githubusercontent.com 返回 200（1.4MB）。
  注意 httplib 不读系统代理环境变量，代理需在应用层 set_proxy（P2/P3 网络工具时注意）。

<5>(SOLVED): xmake 在 Windows 上默认找 VS 工具链，本机没有 VS。配置时 `xmake f -y --toolchain=mingw`，
  之后 `xmake -r` 干净构建。空目录 add_files 的 warning 用 `os.files()` 过滤掉。

<6>(SOLVED): repo 曾误提交 3rdparty_tmp（mbedtls 4.x 解压残留）与诊断 scratch 文件，
  已 git rm --cached 清理并补干净提交。3rdparty/ 不入 git（rules 要求），fetch 脚本可重放。

<7>(SOLVED): P1 AppCore 存储层+核心管理器+FsApi 骨架+M1 单测全过（11 用例 121 断言）。
  - ghc::filesystem 不暴露 `error_code`（用 `std::error_code`），全仓替换过；
  - ifstream/ofstream 不接受 ghc::path 直接构造（用 `.string()`）；
  - Windows 文本模式 CRLF 翻译坑：写入文件与 patch 记录必须统一二进制模式（测试用 std::ios::binary 写盘），
    否则回滚 `cur==after` 比较失败报假冲突——P3 工具层写文件也须遵守；
  - SettingsStore 项目级按 pid 懒构建缓存（FsApi::store_for），避免每次重建；
  - 权限升级（低→高）令牌确认流：后端发令牌，UI 确认后 set_permission_confirm 生效；
  - 回滚语义：删除该 turn 及之后 turns（keep=idx），patch 逆向还原，冲突如实报错不静默；
  - 分叉：复制 full.json 前缀到新 sid，snapshots 按保留 turns 裁剪；
  - 遗忘：full.json 标 forgotten 不物理删。

## 当前状态

- P0+P1 完成，git log e73f384。roadmap 10-appcore.md 已勾选（剩远程入口、spawn/kill/poll 在 P3）。
- 下一步：P2 Provider（src/provider，见 roadmap/20-provider.md）。
<8>(SOLVED): P2 Provider 层完成（FsApi provider.* 真实现，FakeNet 单测不碰真网）。
  - NetClient 真实现（httplib+mbedTLS）：SSLClient 与 Client 无公共基类，用模板 execute() 分发；
    httplib::Headers 不支持 operator[]，用 emplace；Error 枚举是 Success/Timeout/SSLConnection 等。
  - mbedtls 链接：xmake 的 add_links 顺序在 deps 之前导致未解析符号；
    解决：add_ldflags 传完整 .a 路径（追加在链接命令末尾），系统库 -lbcrypt -lcrypt32 也放末尾。
  - ProviderStore：providers.json 读写（600 权限），to_json 不回显 apiKey（防泄漏），save 时补回。
  - ProviderClient：OpenAI Chat/Response/Anthropic 三形态，请求构造+响应解析（usage/tool_calls），
    远程错误原样透出（provider.md §4 不兜底）。
  - ProviderRuntime：用量记录（成功失败都记 JSONL）+ 重试（指数退避）+ 连续失败计数（refreshConfig 清）。
  - ModelTable：四级回退（用户>API>预置>保守缺省），/models 一键获取失败回退提示不清空。
  - 预置模型表 builtin_models_preset：gpt-4o/o4-mini/claude 系列等。

## 当前状态（更新）

- P0+P1+P2 完成。roadmap 20-provider.md 已勾选（剩钥匙串 TODO）。
- 下一步：P3 Agent 引擎（src/agent，见 roadmap/30-agent.md）。

<8>(SOLVED): P2 Provider 层完成（FsApi provider.* 真实现，FakeNet 单测不碰真网，19 用例 169 断言全过）。
  - NetClient 真实现（httplib+mbedTLS）：SSLClient 与 Client 无公共基类，用模板 execute() 分发；
    httplib::Headers 不支持 operator[]，改 emplace；Error 枚举是 Success/Timeout/SSLConnection 等。
  - FakeNet 测试桩：responses 弹出队列 + requests 记录，mutable 兼容 const 接口（const_cast 换 mutable）。
  - mbedtls 链接：add_links 顺序在 deps 之前导致未解析符号；用 add_ldflags 传完整 .a 路径
    （追加在链接命令末尾）+ 系统库 -lbcrypt -lcrypt32 也在末尾；xmake 无 os.absolute，用 projectdir 拼接。
  - ProviderStore：providers.json 读写（600 权限），to_json 不回显 apiKey（脱敏），save 时补回。
  - ProviderClient：OpenAI Chat / Response / Anthropic 三形态，请求构造 + 响应解析（usage/tool_calls），
    远程错误原样透出（provider.md §4，不兜底）。
  - ProviderRuntime：用量 JSONL 记录（成功+失败都记）+ 重试（指数退避）+ 连续失败计数（refreshConfig 清零）。
  - ModelTable：四级回退（用户自定义 > API 获取 > 预置 > 保守缺省），/models 一键获取失败回退并提示。
## 当前状态（更新）

- P0+P1+P2 完成。roadmap 20-provider.md 已勾选（剩钥匙串+套餐 TODO）。
- 下一步：P3 Agent 引擎（src/agent，见 roadmap/30-agent.md）。

<9>(TIPS): rules/addon1.md 补充了 P3 关键设计，必须落实：
  - 预置子代理：/local-research（只读查 bug）、/complete-step（分派完成 step，不支持并行）、
    /return（子代理多轮后输出结束自动执行，只回主代理摘要）、/round-plan（本轮规划，
    阻塞不并行，直接主会话显示）、/check-files（指定文件分析改错返回摘要）。名字可对接行业惯例。
  - 提示词必须显式建议模型用子代理解决问题。
  - 子代理历史不进主会话历史但必须保留（会话存储需相关设计）。
  - 默认子代理嵌套 max 3 层，设置可改。
  - 引导机制：本轮结束传递（显式表达）与当前传递（工具调用完成后输入，不需要显式）；
    auto 模式也有队列（每轮可加备注）；"引导当前"入当前队列；当前队列 >1 合并输入；
    可编辑/拖动排序/删除。这影响 Loop 的输入处理。
  - 界面：滚动优化（底部时自动滚动否则不滚动）、会话进入滚动同步、
    侧边栏项目+会话罗列（无打开标签页概念）、排序/筛选/搜索/折叠、标签页缓存秒开。

<10>(SOLVED): P3 Agent 引擎完成（34 用例 288 断言全过，M3 验收达成）。
  - AgentLoop 状态机：idle/planning/toolCalling/waiting/turnDone；send 运行中进引导队列；
    高风险工具（写/删/网/终端）手动+自动都走 permission.prompt；approve 拒绝回填继续。
  - 工具调用格式兼容：ProviderClient 返回 OpenAI 原生 {function:{name,arguments}}，
    Loop.handle_tool_call 兼容扁平与原生两种格式（arguments 字符串解析为 Json）。
  - AgentHost 宿主：按 sid 管理 Loop；工具回调接线（terminal/net/vision 走宿主回调，
    未接线返回 not-wired）；call_model 无 provider 时回显模式（单测可跑通）。
  - HistoryBuilder：短视图 + token 预算 + 压缩折叠 + forgotten 剔除；
    压缩条件 msgs.size()>1（修过 >2 导致小预算不压缩的 bug）。
  - 引导队列（addon1.md）：immediate/round-end 双队列，合并/编辑/排序/删除/to_json。
  - 子代理：spawn/深度上限/并行上限/cancel/timeout 落库；预置 7 代理
    （addon1.md 5 个：local-research 只读、complete-step 不并行、return 自动摘要、
    round-plan 阻塞、check-files + research/explore）。
  - 文件工具：read 分页 + 二进制守卫 + 路径逃逸检查；diffWrite 精确匹配一次；
    Windows 文本模式 CRLF 坑延续（工具内部统一二进制读写）。
  - 终端/网络/vision/MCP 全部回调式（宿主层实现，工具层只调回调）。
  - 写入干扰教训：本轮输出流频繁注入垃圾 token；全部经"temp 写->扫描->复制->构建验证"
    可靠路径，源码全仓扫描干净。
## 当前状态（更新）

- P0+P1+P2+P3 完成。roadmap 30-agent.md 已勾选（剩 search_web 调研）。
- 下一步：P4 UI（等 WhaleUI；fs_ui 空壳+事件类型先行）或收尾提交。

<11>(SOLVED): P0-P3 回顾审计出的缺口（用户 2026-10-11 提出复查，已全部落地）：
  1. 设置面后端键缺失：模型偏好（model.pref.*）、子代理开关/模型持久化
     （subagents.<name>.enabled/model）、长期记忆（存储+读写 API）、外观主题/字体键、
     浏览器/电脑控制开关（browser.*/computer.*）、快捷键表（shortcuts.*）。
  2. 环境变量合并注入逻辑缺（terminal.md 5：全局+项目合并，spawn 时注入）——只有键，无函数。
  3. Anthropic 会话调不通工具：HistoryBuilder 只产 OpenAI 格式 tool_calls，
     Anthropic 的 tool_use/content-blocks 装配缺失。
  4. x-opencode-session 套餐协议未落地（等调研子代理结果）。
  5. 单会话持久记忆缺：需新增 summarize_session 工具（每轮记要点到 turn 要点字段），
     HistoryBuilder 压缩时把要点附加到上下文（平衡调用与记忆，支持几百轮）。

<12>(SOLVED): 缺口补齐落地细节（39 用例 340 断言全过）：
  1. 设置键：model.pref.*/subagents.*/model.longMemory/ui.theme-font/ui.* 全部键+默认值；
     merged_env()/merged_cli_tools()（全局+项目覆盖，ignoreGlobal 只取项目）。
  2. Anthropic 装配：HistoryBuilder.build_anthropic（system 单独字段 + text/tool_use/tool_result
     blocks；兼容扁平与 OpenAI 原生 toolCalls；tool 结果经 turn.toolResults 回填）。
  3. 持久记忆：summarize_session 工具（points 数组 -> session.keypoint 事件）；
     AgentHost.emit 闭包自动注入 sid；pending_keypoints_ 在 persist_turn 写入 turn.keyPoints；
     build/build_anthropic 压缩时收集被裁 turns 要点（最多 20 条）附加到折叠条。
  4. x-opencode-session（子代理实证 opencode 仓库）：亲和/路由 id 非 token；
     kPlan 自动带 x-opencode-session(+id)/x-opencode-client；解析 .cost（"0"->quota，
     金额串->money）；402（余额零）/429（限流）映射为带语义的 kRemote 错误。
  5. ChatRequest 加 session_id 字段（亲和 id 透传）。
## 当前状态（更新）

- P0-P3 + 缺口补齐全部完成。UI 以外后端全通。
- 下一步：P4 UI（等 WhaleUI；fs_ui 空壳+事件类型先行）或收尾。

<13>(SOLVED): UI 原型 + C++ 响应式框架 + 兼容层 + wasm 分支桩（用户 2026-10-11 指示）。
  - 设计稿分析：temp/design.json 只有 5 种控件（tabs/box/text/button/listItem），
    4 个 frame（主页项目/用量/设置/会话），frames 仅几何，控件全在 groups.items。
  - web/ 纯 HTML+CSS 桌面风原型（非 Material）：标题栏/tabstrip/主页双栏/会话
    （顶栏+规划栏+历史+侧栏+输入+终端）/设置双栏/用量图表占位；tab 用 :target 纯 CSS 切换，无 JS。
  - src/ui 兼容层 ui_dom.hpp：IDom 抽象（create/append/remove/clear/text/attr/visible/on）；
    NullDom 空实现（含调用记录，单测用）；BrowserDom（wasm，经 web/glue.js）。
    WhaleUI 就绪后加 WhaleDom 实现即可，UI 逻辑不动——不预设 WhaleUI API。
  - 响应式 ui_reactive.hpp：Signal<T>（shared_ptr+RAII 退订）/Effect.watch
    （pack 展开重订阅）/bind_text/bind_visible。修过两个真 bug：
    notify 时遍历 map 又 erase 导致访问违例（改快照后调用）；dispose 未退订
    （先 clear subs 再 reset）。
  - UiApp 四页骨架（class 名与原型一致，方便对照），Signal 驱动切页/显隐。
  - xmake fs_ui_wasm target（option(wasm) 默认关；仅 src/ui+common 进 wasm；
    fs_core 进程/网络暂不进）。本机无 llvm/emscripten，只写不编。
  - 单测 tests/test_ui.cpp 5 用例；全量 44 用例 361 断言通过。
## 当前状态（更新）

- P0-P3 + 缺口补齐 + UI 原型/框架/兼容层/wasm 桩全部完成。
- 等：WhaleUI 纯 C API（接 WhaleDom 实现）、llvm/emscripten（编 wasm 验证）。

<14>(SOLVED): Widget 库扩充（用户要求控件多些 + 前端框架思路 + 桌面进程内直调）。
  - ui_widgets.hpp/cpp：Widget 基类 + 21 种控件：展示（Text/CodeBlock/Badge/
    Progress/Spinner/EmptyState）、输入（TextInput/TextArea/SearchBox）、
    选择（Button/Select/Checkbox/RadioGroup/Toggle）、容器导航（Tabs/Accordion/
    ListView/Modal/Tooltip/Splitter）。全部经 IDom 渲染，浏览器与桌面同一套逻辑。
  - ui_backend.hpp：IUiBackend（call/subscribe）+ NullBackend（单测/演示）。
    桌面原生预留 NativeBackend 直接调 FsApi（进程内函数调用，不走 HTTP）；
    以后远端再加 HttpBackend。
  - UiApp 用 widgets 重写：会话页（顶栏 Select/Toggle/挂起Button/刷新、
    规划 Accordion、消息 ListView、右侧 Tabs、TextArea+发送Button、ask Modal、
    终端显隐绑定）、设置页（Select/TextInput/Checkbox/测试连接Button）、
    用量页 Progress 水位；AppState 扩展 9 个信号；Widget 存活期由 own<> 管理。
  - web/style.css 补 widget 样式（badge/progress/modal/toggle 等）。
  - tests/test_ui2.cpp 10 用例；全量 54 用例 390 断言通过。
## 当前状态（更新）

- UI 层：原型 + 兼容层 + 响应式 + 21 控件 + 后端抽象 + wasm 桩全部完成。
- 等：emscripten（用户准备中，到时编 wasm 验证）、WhaleUI 纯 C API（接 WhaleDom）。

<17>(SOLVED): addon2 后端增强全部落地（68 用例 516 断言全过；UI 零改动）。
  - A 工具：A1 工具真执行（execute_tool + run_loop 循环回填，修了原占位 "(tool executed by host)"）；
    A2 check_dir；A3 file_regex（QuickJS 引擎移植，见 <15>）；A4 权限门（full 才可项目外）；
    A5 噪声检测（罕见 script 短串+引号佐证）；A6 list_dir 基础/详细双模式。
  - B 健壮性：B1 中断-继续（saved_messages_ 断点 + session.continue；子代理 steer）；
    B2 进程 todo（TodoStore，owner=sid/子代理 id，独立进程树）；B3 计划评审 revise（评价注入引导）。
  - C 工作流：WorkflowStore（步骤状态机 + graph_json 给侧栏图/嵌套列表）；
    workflow_start/retry/skip/steer；子代理完成经 subagent.done 事件推进步。
  - D 环境：lsp 工具 + ctx.lsp_call 回调 + lsp.servers 键；browser-control skill + browser_load 加载口。
  - skill：SkillRegistry 中英双语，model.thinkingLang（auto/zh/en）切换；工具 description 全双语。
  - 关键坑：libregexp capture 数组下标为 0..capture_count-1（原来 <= 越界导致
    basic_string::_M_create 崩溃）；lre_exec 返回 1=匹配/0=不匹配/<0=错误。
  - 3rdparty/qjs-regex 不入 git；scripts/fetch_3rdparty.* 已补拉取步骤；
    doc-internal/thirdparty.md 记出处/许可；doc-internal/addon2-backend.md 记实现。

## 当前状态（更新 2026-10-12）

- P0-P3 + 缺口补齐 + UI 原型/Widget 库 + addon2 后端增强全部完成。
- 后端 addon2：A/B/C/D 四阶段全落地，68 用例 516 断言通过。
- 等：emscripten（编 wasm 验证）、WhaleUI 纯 C API（接 WhaleDom）。

<18>(SOLVED): UI 跑通（web 原型 + C++ Widget + wasm 内嵌 + 本地 HTTP 服务）。
  - 教训：上一轮把标签页模式与侧边栏模式杂糅、样式做成 Material 风（药丸/大圆角），
    用户明确讨厌 Material Design。重做：顶部标签栏单一导航模式；桌面原生风格
    （直角、1px 边框、标准控件）；prefers-color-scheme 深浅色。
  - web/：index.html（wasm 启动壳：#fs-root + 加载 fs_ui.js）+ style.css（桌面风）+ glue.js
    （DOM 适配层，经 --post-js 打进 fs_ui.js）。
  - src/ui：IDom 兼容层（NullDom/BrowserDom）、Signal/Effect 响应式、21 控件 Widget 库、
    IUiBackend 抽象（桌面 NativeBackend 进程内直调预留）、UiApp（顶部标签页模式）、
    ui_server（httplib 从内存提供内嵌资产）、ui_main_wasm（wasm 入口）。
  - 构建流程（scripts/build_ui.bat，无硬编码路径，只依赖 PATH 里的 emcc/xmake/python）：
    xmake -p wasm 编 fs_ui_wasm -> web/fs_ui.{js,wasm} -> scripts/gen_assets.py 打包成
    src/ui/ui_assets_gen.hpp（C 字节数组）-> xmake -p windows 编 flashsight.exe（内嵌资产，
    运行时起本地 HTTP 服务并开浏览器）。WhaleUI 就位后换 UI 后端即可，逻辑不变。
  - 关键 bug：BrowserDom 的 next_id_ 从 1 起，与 glue.js 保留的 root id=1 冲突，
    首个 create 覆盖 root 映射导致 appendChild 自己 append 自己（HierarchyRequestError，
    页面全空）。改从 2 起 + glue.js 加自环/祖先环防护。
  - emcc 6.0.12 在 C:\Program Files\emscripten（xmake 的 emcc 工具链可用；
    默认 -fvisibility=hidden 会隐藏 extern "C" 入口，需 -fvisibility=default）。
  - 已知：响应式框架较粗糙，后续大概率大规模重构（用户明确）。

<19>(SOLVED): 按 rules/addon3.md 重做 UI 框架 + 构建流程（用户："你做的太烂了"）。
  分层重构为四层（addon3 架构）：
  - DOM Adapter：ui_dom.hpp 重写为完整 IDom（create_element/create_text/append/
    insert_before/remove/clear/set_text/set_attr/remove_attr/set_style/set_visible/
    get_value/on/off/root）。NullDom（带树模型 + dump()，测试断言）供 native/测试；
    WasmDom（ui_dom_wasm.cpp，emscripten/val.h + EM_JS 事件绑定）供 wasm。
    WhaleUI 就绪后加 WhaleDom 即可，上层不动。
  - Framework：ui_vdom.hpp/cpp —— VNode 树 + H 流式构建器 + EventBus（整型 handler id）
    + keyed diff/patch（后向遍历 insertBefore 重排；事件 handler 变化时先 off 再 on，
    否则每次渲染都叠加旧监听器导致一次点击触发多个 handler）。
  - Composers：ui_components.hpp/cpp —— button/title_button（探索/项目/用量：仅颜色+
    下划线，无背景）/tab_strip（可关闭+加号）/panel_tabs（自由侧栏标签）/
    chat_message（user=气泡、assistant=文章无气泡、system=居中浅字）/
    tool_block（折叠流程块）/turn_summary（不折叠无边框）/markdown_blocks（标题/列表/
    围栏代码/行内 code·bold·italic）/modal/menu 等。
  - user：ui_app.cpp 重写 —— 顶部可增删标签条（主页/会话N/设置）；主页居中标题按钮 +
    项目卡片（左信息右可展开会话列表）+ 用量图表/表格；会话页文章式对话 + 自由侧栏
    标签 + 终端选择器抽屉；设置页两栏。整个 AppState 一次性重渲染 + patch。
  - 关键 bug：① xmake 的 io.readfile 是文本模式，会把二进制 wasm 的 UTF-8 字节替换坏
    （header 长度 400466 vs 真实 314151，wasm 魔数被毁）→ 必须 io.open(...,"rb") 读、
    io.open(...,"wb") 写；② val.h 需要 C++17（wasm target 用 c++17，native 仍 c++14）；
    ③ xmake 的 import()/io 只在 target scope 可见，文件顶层用 os.getenv/os.isfile。

<20>(SOLVED): 构建流程改为纯 xmake（删掉 scripts/build_ui.bat 与 gen_assets.py）。
  - fs_ui_wasm 用 set_plat("wasm")+set_toolchains("emcc") 作为 fs_ui 的 dep
    （add_deps("fs_ui_wasm", {link=false})），一条 `xmake` 自动先编 wasm 再编 native。
  - 资源打包在 fs_ui_wasm 的 after_build 里用 Lua 直接生成 src/ui/ui_assets_gen.hpp
    （web/index.html+style.css+fs_ui.js+fs_ui.wasm；glue.js 已由 --post-js 内联，
    不再单独存在）。无硬编码路径、无外部脚本、跨平台。
  - 事件端到端已验证（浏览器）：tab 切换、项目展开、开会话、侧栏切子代理/终端、
    输入+发送、规划面板、用量图表、模态全部有响应；86 用例 578 断言通过。
  - 新增 test_ui.cpp（DOM/diff/组件）+ test_ui_app.cpp（App 集成）替换旧 UI 测试。

<21>(SOLVED): 终端接线（reproc，rules/user.md）。
  - 引入 3rdparty/reproc v14.2.5（MIT，只用 C 源+头；平台文件由 xmake 按 OS 选）。
  - src/core/terminal_manager.{hpp,cpp}：reproc 封装 spawn/poll/kill；前台 exec 超时
    自动转后台；输出累积（上限 1MB）；shell 经 ShellDetector 解析（cmd/pwsh/bash 参数不同）。
  - FsApi 构造 TerminalManager 并注入 AgentHostDeps 的 terminal_spawn/poll/kill；
    make_ctx 补齐 sid（注册表按会话归属终端）+ terminal/net 回调。
  - fetch_url 回调也接上（NetClient，method/headers/body/timeoutMs/sizeCap/verifyCert）。
  - screenshot/readImage 改为明确的 not-supported（之前经 net_fetch 转发是错的：
    net 接线后它会真发网络请求）；需要平台截图/图像解码后端，暂缓。
  - 新增 tests/test_terminal.cpp（真实起 shell 验证输出/kill）；86 用例 578 断言通过。

<22>(SOLVED): 纯 xmake 构建的依赖顺序坑（addon3 §构建的落地修正）。
  - 症状：`xmake` 一条命令时，fs_ui 的编译在 fs_ui_wasm 产出 web/fs_ui.js 之前就开始，
    生成的 ui_assets_gen.hpp 还没写出来 -> `ui_server.cpp:8 fatal error: ui_assets_gen.hpp`。
    原因：xmake 默认跨 target 并行编译（build.across_targets_in_parallel=true），
    add_deps 只保证链接顺序，不保证"依赖目标的产物先于本目标编译"。
  - 解决：`set_policy("build.across_targets_in_parallel", false)` 串行化 target，
    使 add_deps 成为真正的编译顺序边；资源打包仍放在 fs_ui_wasm 的 after_build 里。
  - 另：wasm target 必须 `set_extension(".js")`，否则 emcc 默认产出单个自包含 .html，
    没有独立的 js/wasm 供打包（原来靠手工删掉 .html 才对，现在直接产 .js+.wasm）。
  - 验证：删掉 build/.xmake/web 产物 + ui_assets_gen.hpp 后，单条 `xmake` 从零构建成功，
    86 用例 578 断言通过，浏览器渲染正常。




<23>(SOLVED): 用户反馈第一批（可用性）修复 + 两个底层真 bug。
  反馈项：① 设置项与左侧导航不对应且不全；② 项目卡片给会话的位置太小、两个按钮语义混乱；
  ③ 打开文件夹不该手输路径（要系统选择框/拖拽）；④ 会话 Enter 发送后输入框不清空；
  ⑤ 挂起改普通按钮且挨着发送；⑥ 去掉 switch 工具栏，功能移到输入框下；
  ⑦ 侧栏不能拖拽调宽；⑧ 侧栏“+”不该默认文件页。
  - 设置：导航改为字符串键（kSettingsNav 12 项，nav 与 body 用同一 key，不可能错位）；
    settings.dump 一次拉全量（带来源），sv_bool/sv_int/sv_str 读缓存；子代理/MCP 与 Skill/
    长期记忆/网络/终端/文件/环境/快捷键/关于全部有实体内容。
  - 项目卡片：改为“上信息行 + 下宽会话区”，会话列表占卡片主体；按钮改为
    「在资源管理器中打开」（project.reveal）与「移出列表」；删掉手输路径行。
  - 打开文件夹：新增 core/folder_picker（Windows IFileDialog FOS_PICKFOLDERS；POSIX stub），
    FsApi project.pickFolder/project.resolveDrop/project.reveal；浏览器拖入文件夹只能拿到
    名字（webkitGetAsEntry().name），后端在 USERPROFILE+固定盘 BFS 查找（跳噪音目录，深度6）。
  - 输入框：textarea 的 value 必须用 attr("value")（活属性），发送后对 DOM 节点直接写
    value=""（打字期间不重渲染，状态清空不会反映到真实字段）。
  - 侧栏：新增 .side-splitter 拖拽条（EM_JS mousedown/move/up，220–720px，内联宽度，
    patch 不碰 inline 尺寸所以重渲染不丢）；“+”改为弹出种类菜单（open_or_focus_side_tab
    同类复用，不再默认 files）。
  - 真 bug 1（EventBus::fire 自毁）：handler 里 update()->render()->retain() 会 erase 正在
    执行的 map 条目（闭包捕获随之下析构）→ 后续语句读到悬空捕获，表现为“点了没反应/半执行”。
    修复：fire() 先拷贝 EventFn 再调用。
  - 真 bug 2（session 解析依赖内存映射）：SessionManager::project_store_of 只查 sid_pid_
    内存表，服务重启后（或本进程没开过的会话）一律解析失败 → session.list 静默丢会话、
    session.get 报 not-found。修复：未命中时遍历项目注册表找含该 sid 的项目并回填缓存；
    list_sessions 直接走项目 store，不再 make_store(sid)。
  - 构建：folder_picker.cpp 的注释行尾是反斜杠（`// drive roots C:\..Z:\`）→ 续行把下一行
    的 DWORD drives 声明吞进注释；ole32/uuid 需加入 add_syslinks。
  - 验证：99 用例 642 断言通过；浏览器回归：项目卡片会话区、真实键盘 Enter 发送+清空、
    侧栏拖拽 320→220px、侧栏“+”菜单选择与复用、拖放文件夹 resolveDrop 命中、
    设置 12 节全部渲染、旧会话打开（session.get 修复后）。


<24>(SOLVED): 用户反馈第二批（布局/方向/设置做实）。
  - 项目卡片改双布局：宽屏 grid 左 1/3 信息 + 右 2/3 会话（默认），
    窄屏（@media max-width:900px）自动堆叠为上行信息 + 下全会话区。
  - 侧栏拖拽方向修正：分隔条在侧栏左缘，往左应加宽 -> 位移取负号（原来写反）。
  - 提示（toast）自动消失：AppState 加 toast_deadline_ms，pump()（250ms 定时器）
    过期清除；wasm 下 now_ms 用 emscripten_get_now()（std::chrono::steady_clock
    在 emscripten 上取值不可靠，导致 deadline 永不到期）。
  - 供应商管理做实：FsApi provider.templates/getProvider；provider_add_provider
    编辑时若 apiKey 为空或含 **** 则保留原密钥（否则掩码会覆盖真密钥）；
    UI 左列表 + 右详情，新建先选模板再填表；自定义 header 可增删；格式可选
    （openai-chat/openai-response/anthropic/plan/custom）；测试连接/获取模型列表/删除。
  - x-opencode-session 透传：ModelCallRequest.session_id -> ChatRequest.session_id
    （agent_loop 用 opts_.sid 填充），plan 形态自动作为亲和头发送。
  - MCP/Skill 做实：McpRegistry upsert/set_enabled/remove/dump/load；FsApi mcp_list/
    import/add/setEnabled/remove/detect（探测 ~/.claude/skills、~/.config/opencode/skills 等）；
    注册表持久化到设置 mcp.entries（重启恢复）；UI 列出、启停、新增（含目录浏览）、移除。
  - 设置补齐：新增「会话默认」「浏览器控制」「电脑控制」分区；外观加字体族/字号/等宽字体；
    网络加代理主机/端口（HttplibNetClient::set_default_proxy，设置变更立即生效）；
    文件加黑/白名单多行编辑（DenyList 装载 + 工具层 deny_check 拦截）；
    快捷键改为可编辑输入框。
  - 项目列表带 sessionCount（ProjectManager::list_projects 统计会话目录数）。
  - 验证：102 用例 658 断言通过；浏览器回归：卡片双布局切换、侧栏左拖加宽、
    提示 3.2s 消失、供应商模板向导/编辑/密钥保留、MCP 探测 72 个工具包并持久化启停、
    新设置分区逐项渲染。


<25>(SOLVED): 反馈第二批续 —— 侧栏做实（文件树/操作/调用）、key-value 表可编辑、/ 命令。
  - 长期记忆/环境变量/CLI 工具三张表加「添加/删除」行；sv_obj 读取 {value,source}
    包装形态（此前设置项读不到值、写入后不刷新）；set_setting 后重派生缓存并重渲染。
  - 侧栏文件树接线：FsApi project_files/project_read_file（safe_project_path 拒绝越界，
    >512KB 拒绝预览）；UI 面包屑/上级/刷新、目录进入、文件预览；会话打开记录 active_pid。
  - 操作记录面板读 session.get 的 systemOps；调用记录面板读各 turn 的 toolCalls。
  - 输入框「+ 文件」打开文件树；「/ 命令」弹 skill 列表，选择写入 /<name>。
  - git 面板给出明确未接线说明（git 工具尚未实现）。
  - 注：model_table 的预置表里 Anthropic 三条模型 id 为空（历史遗留），本轮未动。
  - 验证：102 用例 658 断言通过；浏览器实测文件树进出、/ 命令选择、两个新面板。


<26>(SOLVED): 框架层修复（用户反馈第三批）。
  - 会话状态按标签隔离：新增 SessionView + save/load_session_view + switch_tab。
    此前所有会话共用一组扁平字段（messages/side_tabs/文件树/侧栏宽度…），
    开新会话会清空旧会话、切回变空。现在每个会话标签有自己的完整视图，
    切换时把当前视图存回 views_[sid]、恢复目标视图；首次进入才拉历史。
    show()/open_session() 统一走 switch_tab；load_session 回包只写回它自己的
    视图（避免慢响应覆盖别的标签）。
  - 后台会话事件隔离：payload.sid 非当前标签时写进该会话的视图（子代理/终端/
    流式都按 sid 归属），不再污染当前页。
  - 侧栏宽度持久化：bind_splitter 加 on_resize 回调（EM_JS mouseup ->
    fs_ui_split -> C++），拖动结束把宽度写进 state 与当前视图；侧栏宽度由
    状态驱动（inline style），节点重建/切标签都不丢。
  - 动画：H::anim(cls)/add_class + CSS 关键帧。页面切换 anim-page（0.16s
    淡入+微上移），文字/行出现 anim-fade（0.05s 淡入），弹层 anim-pop
    （0.12s）。只挂载时触发（diff 复用节点不会重播），并尊重
    prefers-reduced-motion。
  - skill 选择器：从"输入框下方撑开"改为绝对定位浮层，弹在输入框上方，
    不挤压输入框；新增透明遮罩 + Esc（document 级 keydown，经 fs_ui_key 导出）
    可收回；pump 定时器不再依赖。
  - 框架通用性：IDom 新增 bind_splitter(on_resize) / bind_global_key；
    NullDom 记录并支持 fire_split_for_test/fire_key_for_test，wasm 侧 EM_JS
    实现，两边接口一致（WhaleDom 接入时按同一签名实现即可）。
  - 验证：106 用例 674 断言通过；浏览器实测 A/B 两会话各自的消息与侧栏宽度
    互不干扰、切回 A 保留 history-marker 与 460px 侧栏、Escape/遮罩收回选择器、
    anim-page 生效。


<27>(SOLVED): 反馈第四批 —— 框架作用域通用化、会话页重排、供应商格式、终端后台推送。
  - 框架：新增 KeyedStore<T>（ui_vdom.hpp）——"作用域状态"通用原语：应用只保留
    一份 live 状态（AppState 的扁平字段），其余按 scope key 暂存在 KeyedStore。
    会话标签是第一个使用者（SessionView），后续任何可切换作用域（面板/工作区）
    复用同一机制，不再为每个场景写特判的 save/restore。
  - 会话页重排（按用户要求）：上栏 = [计划浮窗] + [中间历史+输入框] + [分隔条] +
    [右侧栏]，下栏 = 终端。历史区居中 50% 宽（.history-inner），输入框与之对齐；
    计划面板改为绝对定位浮窗贴左上，不再把对话往下推；侧栏可由分隔条上的把手
    收起/展开（side_collapsed 入状态，跨会话保留）。
  - 输入框：内嵌 textarea 去掉自身边框/聚焦环（此前与 composer 的 :focus-within
    双重激活，边框重复）；工具栏按钮 white-space:nowrap 防止文字竖排换行。
  - 供应商：格式改为固定下拉（OpenAI Chat / OpenAI Response / Anthropic / 套餐 /
    自定义）；模板只作 endpoint + 特殊 header 预设，选中后直接跳到表单；
    新增"高级"折叠区（自定义 header + 模型获取，user>api>preset>保守缺省）；
    新建/编辑共用同一表单构建。
  - 终端：后端非阻塞轮询（TerminalManager::tick 只发新增字节 + 退出标记），
    桌面端 FsApi 起后台线程，浏览器端 UI 定时器调 ui.terminal.tick；结果推成
    terminal.output / terminal.exit 事件，UI 不再有"轮询"按钮，输出自动追加。
    两端的差异只在"谁驱动 tick"，推送路径一致（同一 emit_event）。
  - 动画：分三档并只挂载时触发——view 切换 anim-view(.18s)、组件出现
    anim-enter(.14s，消息/卡片/行)、流式文本 anim-fade(.05s)；侧栏展开
    anim-slide-left。H::anim 并入 class 属性（此前会推重复 class 属性，
    浏览器只认第一个，导致元素真实样式被丢——计划浮窗曾因此错位）。
  - 验证：106 用例 679 断言通过；浏览器实测新布局、计划浮窗贴左上、侧栏拖拽
    不再误收起、供应商模板->表单+格式下拉+高级、终端输出自动推送（events 里
    可见 terminal.output/terminal.exit）。


<28>(SOLVED): 反馈第五批 —— 终端高度/交互式终端/拖拽识别/i18n 预留 + 两个真 bug。
  - 终端栏加高 + 垂直拖拽：默认 340px（原来输出区上限 160-220px 太矮），
    顶部新增 .td-resize 拖拽条（IDom::bind_vsplitter，EM_JS fs_dom_vsplitter，
    120px..85% 视口，向上拖变高）；高度入 state/SessionView（term_height），
    节点重建不丢。终端栏右侧状态文字删掉（用户反馈无意义），改成标题旁的小徽标
    （运行数/总数），无终端时不显示。
  - 新建终端 = “设置里的 shell”，不是手输命令：表单改为 shell 下拉
    （settings.detectShells 结果）+ 可选名称，terminal_spawn（interactive=true）
    起交互式会话（cmd /Q、pwsh -NoLogo -NoProfile、bash -i；stdin=pipe）；
    新增 terminal.write 把输入行写进 stdin，输出区下方有输入行
    （仅单终端视图且 running 时可用，Enter 发送、发完清空；聚合视图无单 stdin）。
    TerminalRegistry 加 label 字段（用户命名，to_json 透出，UI 标签显示 #tid 名称）。
  - 拖拽识别：bind_drop_zone 回调改为 (kind, value)。wasm 侧
    webkitGetAsEntry().isDirectory 分目录/文件；text/uri-list 判 URL；
    text/plain 兜底。dir -> 打开项目（resolveDrop）；file -> 输入框插 @名字；
    url/text -> 插入输入框（home/settings 页给出提示不静默）。
  - i18n 预留：fs_i18n 从空表改为可用实现 —— 源码中文即查表 key，
    tr() 中文原样返回、英文查 en 表（缺条目回退中文，不泄漏 key）；
    settings ui.language（auto/zh/en）经 SettingsStore::sync_language +
    UI set_setting/apply_settings 双通道即时生效；系统语言探测
    （Windows GetUserDefaultUILanguage / wasm navigator.language / POSIX LANG）。
    UI 已接入：导航/分组、外观语言项、终端栏/表单、toast、拖拽提示等。
  - 真 bug 3（终端输出非 UTF-8 让 /api/events 500）：cmd.exe 在中文 Windows 按
    OEM 代码页（GBK）输出，字节直进 JSON dump() 抛 type_error.316 →
    /api/events 返回 500，UI 事件流整个断掉。修复：新增 common/fs_encoding
    （decode_output：合法 UTF-8 原样；否则按 OEM/GBK 转；跨 read 的半个多字节
    序列留 pending 下轮补齐；sanitize_utf8 兜底替换符），drain 走它；
    terminal.write 反向 encode_input（中文命令按代码页转回去）；
    ui_server /api/events dump 加 try/catch 兜底（坏 payload 不再能卡死 UI）。
  - 真 bug 4（tick 双驱动数据竞争）：桌面端后台 poller 线程与浏览器 UI 定时器
    都调 terminal.tick → TerminalManager 无锁并发碰同一 reproc 句柄，出现
    重复 terminal.exit、终端假退出。修复：TerminalManager 全部入口
    （spawn/poll/kill/write/tick）加 mu_ 互斥。
  - 真 bug 5（悬空 pid）：项目注册表重建后老会话 meta.pid 悬空 →
    文件面板报 “path escapes project”。修复：session_get 自愈（meta.cwd 反查
    当前 pid 返回）；terminal_spawn 的默认 cwd 同样回退 meta.cwd。
  - 验证：112 用例 702 断言通过（新增交互式终端写读、GBK 解码/跨块、
    输入反向编码、拖拽分派、终端高度持久化、shell 选择表单、栏右侧文字删除）；
    浏览器实测：拖高 338→456px 持久、shell 下拉（自动探测/pwsh/powershell/cmd）
    起终端、输入“echo 交互输出测试”回车出结果、URL 拖入插链接 + toast、
    文件拖入插 @名字、■ 停止后输入禁用、语言切 English（导航/终端标题变英文）
    再切回中文、/api/events 中文输出正常（“版本/交互输出测试”）。


<29>(SOLVED): 反馈第六批 —— 真终端（VT 解析 + ConPTY）、动画框架化、卡片双布局、
  组件视觉重做 + 5 个真 bug。
  - 终端不再是文本流，是「屏幕」：新增 src/term/fs_vt（VT/ANSI 解析器 + 单元格
    网格）。C0/CSI/OSC/DEC 图形字符集/UTF-8（含 CJK 双宽）/备用屏幕/DECCKM/
    bracketed paste/DSR 回包（shell 问光标位置，不回会卡住）全部支持；连续同样式
    单元格合并成 run 再交给 UI，一屏通常几十个节点而不是 cols*rows 个。
    UI 按列定位（left: Nch）画格子 + 光标块，不再 pre 直接贴字节流（以前 
    会漏到界面上）。18 个单测覆盖解析语义（换行不回车、自动换行、滚动区、
    插删行列、SGR 256/真彩、备用屏幕、跨 read 拆包、宽字符、DEC 图形）。
  - 真终端（ConPTY）：新增 src/core/conpty（Windows 伪控制台，Win10 1809+）。
    管道给不了窗口大小、提示符和全屏程序，用户终端改走 ConPTY：子进程拿到真
    控制台，我们拿 VT 字节流 + 按键。可用时 terminal=conpty，否则退回管道
    （输出仍进同一个屏幕模型）。真 bug：**必须设 STARTF_USESTDHANDLES**——
    否则子进程继承父进程的控制台句柄，输出跑到我们自己的控制台，伪控制台只吐
    启动序列、shell 立刻退出。这个是逐项对比试出来的（见 temp/conpty_std.cpp）。
  - 按键是字节，不是文本：IDom 新增 bind_key_input(KeyPress)/focus/bind_cell_size；
    KeyPress 带修饰键。fs_vt::encode_key 负责终端语义（Ctrl+C=0x03、Shift+Tab=
    ESC[Z、方向键按 DECCKM 在 SS3/CSI 间切换、Alt=ESC 前缀）；encode_paste 按
    bracketed paste 包 ESC[200~/201~。终端的 <div> 自己吃键盘并阻止浏览器默认
    行为（否则 Ctrl+W 关标签页）。
    真 bug：**按键乱序** —— 写入走异步 HTTP，快速输入时后一个键会超车前一个
    （实测 "d" 跑到 Enter 后面）。改为客户端队列 + 单飞行（term_key_queue_/
    term_key_inflight_），上一个写完才发下一个。
    真 bug：**光标不对齐** —— 光标是行的兄弟节点、用 top: Nem 定位，而行高是
    1.28em、em 指的是字号、面板还有 padding，必然偏。改为放进它所在的行里。
  - 终端实时刷新：屏幕在后端（解析器在那儿），pump() 每拍重取可见终端的网格
    （带单飞行保护）；不再只靠 terminal.output 事件（漏一个事件面板就停更，
    这正是"只有点进去才刷新"的原因）。运行中的终端才轮询，退出的自动停。
  - 新建终端一键直创：不再有表单（shell 取设置里的默认 shell，名字在标签上改）。
    标签上加 ✎ 重命名；**失焦即提交**（新增 kBlur 事件），输入框不会一直吃键。
  - 终端「所有终端」：不再是拼接的裸文本（以前会显示 ），改成每个终端一张
    卡片（当前屏幕文本 + 状态），**点击即跳到该终端**（之前只能看不能跳）。
  - 终端收起不再撑高度：真 bug —— patch 只设新样式、从不清除被删掉的 inline
    style，收起的抽屉一直保留 open 时写的 height。修复：patch_attrs 对被删除的
    style 显式置空（框架级，任何组件都受益）。
  - 动画框架化：新增 anim 注册表（ui_vdom）——动画按「意图」声明
    （view/enter/list/pop/fade/slide-left/slide-right/drawer），框架映射到 class，
    未注册的意图不生效（拼错不会产生死 class，测试可查）。补齐 CSS：新增
    anim-list（列表逐行出现）与 anim-drawer（抽屉展开），并把列表/行类组件
    （td-all-item/ts-row 等）纳入统一定义，不再靠"谁记得加 class"。
  - 项目卡片双布局（按卡片自身宽度，容器查询）：宽屏**直接显示会话列表**并
    可滚动（max-height 300px，没有展开/收起），卡片不再被 18 个会话撑大、
    左侧也不再空；窄屏才堆叠 + 展开收起。列表改为始终构建（布局交给 CSS），
    项目列表回来后为每张卡片预取会话。修了一个 CSS 优先级坑：基础折叠规则
    比 min-width 容器查询更"晚"生效，导致宽屏也折叠——改为把折叠放进
    max-width 容器查询里。
  - 组件视觉重做（从组件开始，按用户要求）：调色板/圆角/阴影/字体变量重做
    （更中性的灰阶 + 单一强调色 + 6px 圆角 + 真实阴影 + Inter/Cascadia Mono）；
    按钮改扁平填充 + 发丝边框 + 焦点环（去掉渐变和斜面，hover 只变表面不变
    字重，避免光标下跳动）；输入框/下拉加 hover 态与自绘 chevron；开关从胶囊
    改成方形轨道（呼应"不要胶囊"）；顶部标签从文件夹页签改成圆角 chip；
    section-title/field/badge 对齐到新尺度。
  - 验证：141 用例 843 断言通过（新增 VT 18 例、动画注册表 3 例、样式清除 1 例、
    终端网格/按键/尺寸/重命名 4 例）。浏览器实测：终端输入 abc 200ms 内自动
    出现（不点任何地方）、光标与行对齐（cursorInRow=true 且 top 相同）、收起
    340px→29px 且 inline height 清空、所有终端卡片可点击跳转、重命名失焦即
    提交、卡片宽屏 339px 可滚动列表无 toggle / 窄屏 665px 折叠且有展开按钮。


<30>(SOLVED): 反馈第七批 —— 终端跟手、文件上传、终端概览/关闭、侧栏加号页面、
  动画按页面声明。
  - 终端跟手：轮询拆成两条定时器——事件泵仍 250ms，终端网格另起一条 50ms 的
    （tick_terminal）。之前跟事件泵共用 250ms，长按一个键就是"一批批跳出来"。
    桌面端后台 poller 也从 400ms 提到 60ms。加"内容没变就不重渲染"的判断
    （grid 逐字节比较），空转终端不产生渲染。实测连敲 8 个字符逐个出现
    （60ms 采样：a → ab → abc …），顺序正确（abcdefgh 完整）。
  - 「文件」按钮改成上传：新增 IDom::bind_file_picker（点按钮开系统文件选择器，
    JS 侧 multipart POST /api/upload，C++ 只收结果）；服务端新增 /api/upload
    + FsApi::project_save_upload，文件落到 <project>/.flashsight/uploads/
    （放项目里是为了让模型的普通文件工具能按路径读到；同名加 -1/-2 后缀不覆盖，
    文件名只取基名并清洗 Windows 保留字符，防目录穿越）。上传完把相对路径以
    @path 插进输入框并提示。之前这个按钮只是打开侧栏文件树，语义完全不对。
  - 终端概览（所有终端）：每张卡片只显示**最近 5 行**（term_grid_tail），
    卡片小、列表可滚动；概览用 round-robin 每拍刷一个终端（term_grid_rr_），
    终端再多请求速率也有上限。实测两个终端各显示自己的 tail。
  - 终端标签可关闭：新增 × 「关闭标签（终端继续运行）」——只从标签条移除、
    进程照跑（模型可能还在用），并记进 term_hidden 防止刷新又冒出来；
    只有 ■ 停止才真的结束进程。实测关闭后 terminal.list 里进程仍是 running。
  - 侧栏「+」从右侧弹出菜单改成**临时页面**（.side-add）：列出全部面板种类，
    每个带一句说明（"项目文件树与预览"/"模型发起的工具调用"…），已打开的打
    「已打开」标记并点击直接跳过去。菜单塞不下一句话说明，页面可以。
  - 动画按页面声明：新增页面动画表 kPageAnims（page -> 意图），build_shell 按
    page_id 查表应用，不再由某个 builder "记得"加 class；终端抽屉的展开动画
    也改为在构建处声明（anim::kDrawer）。新增测试断言 home/settings/session
    三个页面都带 anim-view（漏声明就红）。
  - 验证：146 用例 1519 断言通过（新增 5 例：页面动画覆盖、关闭标签保留进程、
    文件上传接线、加号页面、概览 tail）。浏览器实测：连敲 8 字符逐个出现且顺序
    正确、× 关闭后进程仍 running、上传落盘（重名得 -1）、概览两卡各显示 tail、
    加号页面 7 张卡 + 3 个「已打开」标记。


<31>(SOLVED): 反馈第八批 —— 终端可滚动（scrollback）+ 切换终端动画补齐。
  - 终端 scrollback：Screen 新增历史缓冲（每行一个 Cell 向量，上限 2000 行），
    滚出顶部的行进历史；只有「滚动区从第 0 行开始」才记历史（DECSTBM 从第 2 行
    开始是程序在窗口里画东西，不算历史），备用屏幕不记（全屏程序自己的画布）。
    total_lines()/line_cell() 把历史 + 可见屏幕拼成一个可寻址缓冲，UI 直接当
    滚动容器用。grid 接口加 from/scrollback/totalLines（可只取一段历史，
    上限 1200 行，避免 50ms 轮询时每次传 2000 行）。UI：.term-screen 改
    overflow:auto，行放进 .ts-lines（keyed by tid）。
    之前终端根本不能滚（overflow:hidden），看不到刚过去的输出。
  - 滚动跟随：新增 IDom::bind_scroll_pin/scroll_to_bottom —— 视图在底部时新输出
    自动跟随，用户往上翻看历史时绝不被拽回底部（实测翻到顶后继续输出 scrollTop
    仍为 0；在底部时跟随成功）。
  - 切换终端动画补齐（用户指出的"切第二个有动画、第一个没有"）：根因是行节点
    被 diff 复用 —— 切换后若新终端行数不更少，节点全部匹配上、没有任何节点被
    创建，挂载动画自然不触发（这是"挂载时才播"的正确行为，但切换场景需要显式
    声明）。修法：给行容器一个按 tid 的 key（term-lines:<tid>），切终端即换子树
    从而重建、动画必然触发。实测 #1/#2 切换后都是 ts-lines anim-enter。
  - 验证：152 用例 1543 断言通过（新增 4 例：scrollback 保留/上限与滚动区、
    reset 清历史、备用屏幕无历史、UI 历史渲染+光标落在合并缓冲的正确行、
    滚动 pin 状态）。浏览器实测：40 行输出后 scrollHeight 690 > clientHeight 307
    可滚动、翻顶后输出不被拽回、底部时自动跟随、切换两个终端都带 anim-enter。


<32>(SOLVED): 反馈第九批 —— 终端列表 keyed（修关闭串扰）、终端搜索、不加终端。
  - 真 bug（关闭标签会"顺手新建一个"）：终端标签条是**无 key 列表**，diff 按位置
    匹配，所以删掉一个标签后它的 DOM 节点被下一个条目复用；而那次点击仍在冒泡，
    于是落在了复用后那个元素（新增）的处理器上 —— 关掉最后一个终端就立刻新建了
    一个。修复：标签条所有条目都加 key（term-tab:all / term-tab:<tid> /
    term-tab:add），删一个不会让别的条目被复用。新增测试断言这些 key 存在
    （key 是框架级身份、不进 DOM，只能从 VNode 树断言，为此加了 tree_for_test()）。
    实测连续关闭 11 个终端，最后剩「所有终端 + 新增」，没有自动新建。
  - 终端搜索：终端数 >= 10 时在「所有终端」页出现筛选框（少的时候不显示，避免
    噪音）。输入实时筛选（每次按键都 update 重渲染）。三种匹配：
      * 名称（始终开）：标签名 / shell / #id
      * 输入匹配（可切）：该终端**敲过的命令**（新增 term_input_log 记录按键，
        退格会删、回车换行）
      * 全文匹配（可切）：整屏内容（含输出）
    带正则元字符的模式按正则（忽略大小写）；正在敲一半的正则（如 "foo["）
    编译失败时把元字符去掉再模糊匹配 —— 半截模式把列表清空是最烦的行为；
    其余按模糊子序列（"bld" 能匹配 "build-log"）。右侧两个模式开关因栏窄只显示
    图标，说明放 title（hover 提示）。无匹配时给明确空状态而不是白板。
  - 验证：155 用例 1549 断言通过（新增 3 例：筛选三模式与阈值、实时筛选、
    标签 key）。浏览器实测：11 个终端时搜索框出现（占位符 + 两个图标开关 title
    正确）、逐字符输入 b/bl/bld/build 卡片数 3→2→2→1 且焦点不丢、清空恢复 11、
    连关 11 个不自动新建。


<33>(SOLVED): 反馈第十批 —— 标签条不再被筛选影响、新建终端一定可见、关闭有回路、
  输入框焦点保护。
  - 真 bug（新建终端没有标签页）：筛选被套用到了**标签条**上，于是新建的终端
    名字不匹配当前筛选时，它的标签就不显示（用户完全测不下去）。修复：标签条
    永远列出全部终端，筛选只作用于「所有终端」页的卡片（那才是搜索的地方）；
    另外新建终端成功后清掉筛选 —— 你刚要求建一个终端，就必须能看见它。
  - 关闭终端不再是无回路操作：关闭只是隐藏（进程还在跑），所以标签条底部新增
    「已关闭 (n)」入口，点一下把关闭的标签全部恢复（term_hidden 清空 + 重新拉
    列表）。之前关掉就再也找不回来。
  - 真 bug（输入框因列表重建失去焦点）：composer 故意不在每次按键时重渲染
    （否则会跟光标打架），所以状态里的值在打字期间是旧的；后台重渲染（终端
    50ms tick）会把这个旧值写回 DOM，光标随之重置。修复在框架层：新增
    IDom::is_focused(node)，patch_attrs 对**获得焦点**的控件的 value 跳过写入
    —— 聚焦控件的值属于用户。这样任何后台重渲染都不会打断打字。
    实测：终端持续刷屏时 composer 与筛选框连续打字，节点身份不变、焦点不丢、
    文本不被打回。
  - 验证：157 用例 1572 断言通过（新增：标签条不受筛选影响、聚焦输入框保留用户
    文本、关闭标签可恢复）。浏览器实测：筛选状态下点新增 → 标签出现且筛选被清、
    标签条列出全部 12 个终端、关闭 3 个后剩 all+新增 且「已关闭 (3)」可恢复、
    输出期间输入焦点稳定。


<34>(SOLVED): 反馈第十一批 —— 关闭的终端并入概览、侧栏去掉终端面板、面板可多开、
  侧栏视觉重做。
  - 关闭的终端不再单独做「已关闭」入口：终端本来就一直在列表里（关闭只移除标签，
    进程照跑），所以「所有终端」页里它照样是一张卡片，只是状态显示「标签已关闭」，
    点它就把标签恢复回来。之前那个独立入口是多余的。
  - 侧栏不再有「终端」面板：终端已经在底部抽屉里（且列出全部终端），侧栏再来一份
    是更差的重复。默认侧栏只留「用量」「子代理」，加号页面也不再列终端。
  - 面板可多开：新增 SideKind 表，带 multi 标记——文件/Git 可多开（两个文件面板
    就是两个目录），用量/子代理是单例（点已打开的直接聚焦，不重复）。为此把文件
    树状态从 AppState 扁平字段挪进 SideTab（path/entries/preview 各面板一份），
    load_files/preview_file 都带 panel id；实测两个文件面板各自进不同目录互不影响
    （一个在 /，另一个在 /.flashsight）。
  - 侧栏视觉重做：面板标签从「文件夹页签 + 底部强调线」改成与顶栏一致的圆角 chip
    （hover 变底色、active 用强调色底）；文件行/操作行/预览头/子代理卡片统一到
    新调色板（圆角、阴影、panel-2 底色），操作/调用行从裸分隔线改成卡片式。
  - 验证：157 用例 1540 断言通过（更新：侧栏标签切换改用 ops 面板、加号页面
    多开/单例两种语义、关闭标签可从概览恢复）。浏览器实测：默认侧栏只有用量/
    子代理、加号页面 6 类且文件/Git 标注可多开、两个文件面板目录各自独立。


<35>(SOLVED): 反馈第十二批 —— 设置页动画、外观做实、通用页补齐、清理解释性文字、
  修侧栏收起后拖拽。
  - 真 bug（侧栏收起后拖拽）：分隔条的 mousedown 监听是"装一次"的，节点跨 patch
    存活，所以收起后旧监听还在，拖动仍会上报宽度——展开时那个宽度就成了面板宽度
    （看起来像"坏了"）。修复：JS 侧每次绑定都更新 bar.__fsSplitCb/__fsSplitSide，
    未绑定时直接 return；收起时不再绑定（并显式解绑），光标也不再是 col-resize。
  - 真 bug（composer 抽搐）：按钮在图标/文字之间切换时高度会变，越过阈值就重排。
    修复：工具条按钮固定行高（28px）+ 容器查询阈值从 700 提到 940（真正的"文字排
    得下"宽度），两个模式不再重叠。发送/挂起改为「有宽度时显示文字、窄时显示图标」
    （text-wide：图标在宽模式隐藏），不再是无条件图标+文字。
  - 动画被加载吞掉：新增 VNode::anim_key（重放令牌）+ IDom::play_animation。
    挂载动画只在节点被创建时播，keyed 节点跨 patch 存活就再也不会播——所以慢加载
    时动画在空页面上放完了，内容到了反而没动画。现在部件在内容就绪时改令牌即可
    重放：会话页在 history 到达后重放，设置页每个分区切换都重放（body 按 section
    做 anim_key）。动画注册表仍是"按意图声明"，未注册的意图不生效。
  - 设置页动画：settings-body 带 anim::kEnter + anim_key("sec:<分区>")，切换分区
    有进场动画（之前设置页整体没有动画）。
  - 外观做实（原来只有三个下拉/输入框）：调色板与深浅拆成两个维度——ui.theme 选
    配色（默认蓝/石板灰/森林绿/紫罗兰/琥珀橙），ui.mode 选浅色/深色/跟随系统，
    所以每套配色自动有浅深两面。CSS 改为变量驱动：data-mode 决定灰阶，palette-*
    覆盖色相，data-mode 由前端解析 auto 后写入（只剩"从未告知"时才用媒体查询）。
    字体/等宽字体/字号也真的生效（--font-user/--mono-user/--font-size-user），
    字号改成 ± 步进（10–24px）。旧值 ui.theme=light/dark 仍兼容（当作模式）。
    真 bug：调色板 class 用 className 字符串拼装，每次调用都追加，累积成一串垃圾
    class（"t palette-fore t palette-forest …"）导致切换失效；改用 classList
    增删（幂等，不会重复）。
  - 通用页补齐（按 rules/goal.md「设置」节）：新增 界面显示（标签位置 顶部/左侧、
    会话名提示开关）、会话历史（保留轮数 / token 预算改 ± 步进，即时保存，去掉
    "保存"按钮）、用量统计（保留天数 ± 步进）。删掉一堆解释性文字（设置键名、
    上游工具路径、"尚未接线"之类）——那些属于 notes，不属于界面；只留真正有信息
    量的提示（优先级、"只影响新会话"、"留空 = 直连"）。关于页也精简为三项。
  - 验证：160 用例 1567 断言通过（新增：外观写入 DOM、分区切换动画重放、加载后
    重放动画）。浏览器实测：调色板逐个切换 accent 跟着变且 class 不再累积、
    字号步进写入 --font-size-user、外观页四个分区（主题/语言/字体/代码）、
    设置分区切换带 anim-enter。


<36>(SOLVED): 反馈第十三批 —— 设置面补齐（模型偏好/浏览器/电脑控制归位）、
  工具条不再换行、资源打包改为构建前（CSS 改动终于生效）。
  - 真 bug（CSS 改了不生效）：web/style.css 由 fs_ui_wasm 的 after_build 打进
    ui_assets_gen.hpp，而 xmake 是在"目标开始构建前"判定源文件新旧的——fs_ui
    检查 ui_assets_gen.hpp 时它刚被写完但已被判为"不新"，于是 CSS 改动永远到不了
    exe（表现为"我改了 CSS 但没用"）。修复：把打包挪到 fs_ui 的 before_build
    （在 fs_ui 自己的新旧判定之前写头文件），并把 web/style.css 等声明为该目标的
    header 输入以获得依赖边。注意 xmake 的 hook 是序列化的，文件级函数在 hook
    里不可见（"attempt to call a nil value"），所以打包代码直接内联在 hook 里。
    现在实测：改 CSS → xmake → 打包内容与 exe 都更新。
  - 工具条不再换行：flex-wrap 从 wrap 改 nowrap。两个档位（文字/仅图标）都按
    实际需要尺寸设计，wrap 只会带来意外换行——尤其是 .grow 这个 flex-grow 占位
    元素，行被判满时它会被挤到第二行，在工具条下方留一道空缝。发送/挂起改成
    text-wide（宽时只显示文字、窄时只显示图标），高度恒为 28px，越过阈值不再
    重排（这就是"抽搐"的来源）。实测 1000–2200px 全档位都是单行 28px。
  - 设置面归位（按 rules/goal.md「设置」节）：浏览器控制/电脑控制从「权限」挪到
    「通用」（文档里它们属于通用）；新增「模型偏好」分区（子代理/摘要模型的默认
    模型与思考档，provider.md §5）；子代理的模型下拉改为从已配置供应商的模型列表
    取（之前硬编码 gpt-4o-mini/claude-sonnet）；并行上限/嵌套深度改 ± 步进；
    关于页精简为版本/构建/界面三项。删掉更多内部解释性文字。
  - 验证：160 用例 1568 断言通过。浏览器实测：1000/1200/1400/1600/2000px 五档
    工具条均为单行 28px 且仅图标档图标齐全；收起侧栏后 composer 1092px 进入文字档
    （7 个标签显示、发送/挂起只显示文字）；设置 16 个分区逐一渲染正常。


<37>(SOLVED): 仓库卫生 —— build_check/ 与 build_whale/ 误入 git。
  - 上一次提交（反馈第十三批）把两个临时构建目录一起提交了：那是用
    `xmake f -o build_check` / `-o build_whale` 做交叉验证时留下的，共 ~480 个
    文件（构建缓存 + 依赖文件）。它们只是构建产物，已从索引移除并在 .gitignore
    里加了 build_*/ 规则（build/ 单独保留，因为它是最常用的那个）。
  - 教训：`git add -A` 在有多个 build 目录时会把它们全带上；临时构建目录一律
    用 build_ 前缀，规则才能覆盖。

<38>(SOLVED): WhaleUI 桌面 UI 接入 —— h/hpp 取回、WhaleDom + 原生入口、开关式编译。
  - 头文件：`3rdparty/whaleui/include/{whaleui.h,whaleui.hpp}`（WhaleUI include/ 副本；
    3rdparty 不入 git）。
  - 新增 `src/ui/ui_dom_whale.cpp`（WhaleDom：用 `whaleui_dom_*` 实现 IDom）与
    `src/ui/ui_main_whale.cpp`（原生入口：建 App/Window、注入 web/style.css +
    图标子集、挂 UiApp、事件循环）。`src/main.cpp` 按 `FS_UI_WHALEUI` 二选一。
  - 开关：`xmake f --whaleui=y [--whaleui_libdir=...] [--whaleui_pkgdir=...]`；
    默认 **关闭**（`ui_dom_whale.cpp`/`ui_main_whale.cpp` 整体在 `#ifdef` 内，
    `ui_server.cpp` 只在默认配置编译）。打开时跳过 fs_ui_wasm、链接
    libwhaleui-full + SDL3/SDL3_ttf 预编译包 + xrepo 的 lexbor/utf8proc/SDL3_image
    （从 xmake 包缓存直接找 .a，不重复 add_requires —— 本机重装 lexbor 需要 VS）。
    after_build 把 DLL 与 web/ 资产拷到 exe 旁边。
  - 关键坑：
    (a) 静态库链接顺序 —— `whaleui_link()` 必须挂在 **fs_ui**（引用 whaleui_* 的
        目标）上，挂 flashsight 会让 -lwhaleui-full 排在 fs_ui.lib 之前，全部符号
        未定义。
    (b) `ui_app.cpp` 一行未改，四个后端（wasm/null/whale/未来）共用同一套上层。
    (c) WhaleUI 没有"改写文本节点"的 API，所以适配层用**槽位下标**做 Node id，
        set_text 换 lexbor 文本节点而 id 不变。
    (d) 布尔属性（checked/disabled/selected）必须按**存在性**处理（"0" 要
        remove_attribute），否则 `:checked` 永远为真。
    (e) 空字符串 style 要 `style_remove_property`（不是写 `prop:`），否则
        diff 的"这轮不再设置"会留下陈旧内联样式。
  - 详细说明与验收清单：`doc-internal/ui-whaleui.md`（含 7 项已知缺口 A-G）。
  - 首次运行发现 WhaleUI 布局缺陷（界面只出标签条）：见 <39>。

<39>(SOLVED): WhaleUI 布局缺陷 —— flex 项的"主轴"尺寸用视口单位时塌成 1px。
  - 现象：桌面 UI 只画出 40px 顶部标签条，页面主体全空；布局 dump 显示应用根容器
    `.window`（`height:100vh;display:flex;flex-direction:column`）被算成 1280x1，
    所有 `flex:1` 后代跟着塌成 0。
  - 根因（只读定位，未改 WhaleUI）：
    `layout_flex` 解析 flex 项假设主轴尺寸走 `len_or_auto`（layout.cpp:3471）
    → `len_px`（layout.cpp:568）→ `len_px_impl(v, base, em, 0, 0)`：**视口宽高硬编码 0**，
    于是 `vh/vw` 全算成 0；随后被"避免 0 尺寸主轴项"的地板兜成 1
    （layout.cpp:3515 `if (main_size[i] < 1 && grow[i] <= 0) main_size[i] = 1`）。
    同一处百分比基数用 `inner_w`，导致 column 里 `height:50%` 按**宽度**解析
    （实测 640 = 1280 的 50%，应为 410）。
    带视口的 `len_or_auto_vp`（layout.cpp:595）已存在且元素自身尺寸已在用
    （layout.cpp:2704-2705），只有 flex 项这条路径没用；`est_node_height`
    （layout.cpp:4091）同病。
  - 复现与报告已交上游：`C:/aaa/WhaleUI/temp/incorrect1/`（`incorrect1.cpp` 15 个变体
    + `README.md`）。实测：单层 flex column + `height:100vh` 即触发；交叉轴不受影响；
    rem/px 正常；`min-height:100vh` 或 `height:100%` 可规避。
  - **2026-10-17 上游已修**（WhaleUI `e87979c` "fix-css-from-api-flex-main-axis-web-api-cpp-facade"）：
    flex 主轴尺寸改走 `len_or_auto_vp`，百分比基数按主轴取（column 用高度），
    `est_node_height` 同步修。重跑 `temp/incorrect1` 15 个变体**全部 ok**
    （app 1280x820、flex-col-vh 1280x820、flex-row-vw 1280x50、flex-col-pct 1280x410）。
  - FlashSight 侧动作：刷新 `3rdparty/whaleui/include/` 头文件、重建 WhaleUI 库、
    `xmake f --whaleui=y` 重编，桌面 UI **完整渲染且可交互**（标签切换、设置页双栏均正常）。
    不需要改应用代码。

<40>(SOLVED): 终端标签与"所有"解耦 + 空间利用 + 常规/上下文归位。
  - 关闭标签 ≠ 移除终端：`close_terminal_tab` 只把 tid 记进 `term_hidden`，
    不再从 `st_.terminals` 删除，所以「所有终端」照旧列出它（标"标签已关闭"），
    进程也不受影响；`reopen_terminal_tab` 从 `term_hidden` 和 `term_order` 里
    去掉再 `push_back`，因此重新打开是**追加到末尾**而不是按 tid 插回中间。
  - 新增 `AppState::term_order`（会话视图同步持久化）：`load_terminals` 保序
    同步（已知保序、新的追加、消失的丢弃），`ordered_terminals()` 统一供标签条
    与筛选后的概览使用，`terminal.output` 事件里也登记新 tid。
  - 输入框去掉「子代理」「终端」按钮（与侧栏「+」和底部终端抽屉重复）；
    `open_or_focus_side_tab` 先清 `side_collapsed`，程序化打开面板时侧栏必弹出。
  - 供应商页：表单改 `.pv-detail-cols` 两栏（`.pv-form` flex 1 1 340px +
    `.pv-models-panel` flex 1 1 260px），模型列表从折叠的「高级」里提出到右栏
    用 `.pv-model-row` 行渲染；模板网格 `auto-fill minmax(260px,1fr)` + 首字母
    徽标 `.pv-tpl-mark`。
  - 设置页空间利用：`.settings-body` 改 grid（`auto-fill minmax(400px,1fr)`），
    只有 `.field` 参与分栏，标题/提示/列表/自带多栏的页跨整行；
    max-width 860 → 1180。`ui.maxTabs`（默认 8，0 = 不限）新增到 settings_store。
  - 依据 rules/goal.md 重排设置：常规 = 界面显示（标签位置/会话名提示/标签上限）
    + 数据保留；新增「模型 · 上下文」承载短视图（history.recentTurns）、
    压缩（history.tokenBudget）、防过拟合（session.overfitEnabled）——这些决定
    **模型看到什么**，不是存储策略，所以归到模型下。
  - 修 CSS：`.field .hint` 改为 `flex 1 1 100%` 换行到控件下方。原先内联时在窄栏
    里与控件抢行并"赢"了，控件被压成 0 宽、提示直接画在 select 上。
  - 测试：161 用例 / 1560 断言通过（`uiapp_terminal_close_tab_keeps_process`
    改为断言终端仍在列表、新增 `uiapp_reopened_tab_appends`、
    `uiapp_settings_page` 加入 `context` 段）。
  - 注意：`.xmake` 里的 builddir 曾被改成 `build_check`，导致测试跑的是旧 exe
    （"改了没生效"）；`xmake f -o build` 复位。改动后务必确认 exe 时间戳。

<41>(SOLVED): 模型一等公民（逐模型设置 + 选择器 + 本地图标集）+ 工具条阈值重测。
  - **模型是独立对象**，不是供应商的属性：能力（视觉/音频/视频/PDF/结构化输出/
    工具调用）、上下文与最大输出长度、思考档位、失败重试都因模型而异。新增
    `ModelEntry` 字段（enabled/user_set/icon/thinking/retry + 多模态能力）、
    `ModelCapabilities` 扩到 8 项、`ThinkingConfig`/`RetryConfig` 两个结构。
  - **思考档位不是固定枚举**，取决于模型本身：`model_naming.cpp` 按家族粗匹配
    （o 系/gpt-5/Claude/Gemini 分 off-low-medium-high，DeepSeek-R1 类只有
    off/high，Qwen3 类 off/medium，普通对话模型**没有**档位 → UI 不渲染控件）。
    档位表在模型设置里可增删、可指定默认；删掉默认档时会自动改指第一个，
    避免存下一个悬空值。
  - **模型名粗匹配品牌图标**：新模型层出不穷，精确表必然过时，所以按家族子串
    判断（gpt-/o1/o3/o4→openai，llama→meta，glm→zhipu…）。认不出来返回空，
    UI 回退到中性圆点（不给错的品牌）。用户显式设的 icon 优先于匹配。
  - **图标集本地化**：Lobe Icons（`@lobehub/icons-static-svg` 1.95.1，MIT）取
    63 个品牌 + material-icon-theme（5.39.0，MIT）取 67 个文件类型图标，三个
    生成脚本 `tools/make_lobe_subset.py` / `make_file_icons.py` /
    `make_icon_css.py`。后者输出 `web/icons/icons.css`（**data URI**，三个后端
    通用，不用新增 DOM 图片 API）和 `src/ui/icon_tables_gen.hpp`（扩展名/文件名
    → 图标类，直接取自上游主题自己的映射，避免手写猜错）。
  - **坑：CSS 背景图不继承颜色**。monochrome 图标的 `currentColor` 会解析成黑色，
    暗色面板上直接看不见。所以 23 个单色图标生成浅/深两套（墨色写死），暗色用
    `[data-mode="dark"]` 与 `prefers-color-scheme` 双保险选中。
  - **坑：逗号拼接的完整规则不是合法 CSS**。`a{...}, b{...}` 里解析器只保留第一条、
    其余整条丢弃，暗色变体因此全部失效。必须每条规则独立一行。
  - 供应商页右栏改成「上=可滚动模型列表（启用圆点/测试/删除/新增，点开编辑）
    + 下=该模型高级设置」。只有列表滚动：同一面板两个滚动区会分不清滚轮打给谁。
  - 会话输入框的模型 `<select>` 换成**真选择器**：左供应商 / 右模型，>20 个时按
    首字母排序 + 分组（分组只有排序后才有意义），带搜索（内存过滤，不来回请求）。
  - **工具条阈值重测**：子代理/终端去掉 + 模型 select 换按钮后，标签行只需
    ~580px，而 940px 的旧阈值让"明显放得下"时仍是图标。新阈值 600px，并且
    `container-type: inline-size` 用的是 composer 的内容盒（1280 窗口下 608px），
    所以标签现在能正常展开。阈值必须跟着行内容重测，不能凭猜。
  - 新增 FsApi：`model.list/save/remove/setEnabled/test/allEnabled`（持久化到设置
    `provider.models`，形状 `{providerId: [ModelEntry]}`；删除必须整份替换写回，
    逐键合并表达不了"删除"）。启动时 `load_user_models` 恢复。
  - `model_naming.cpp` 单独成文件：后端和 wasm UI 都要用它（UI 要在用户还没保存
    新模型时预览它的档位），而 wasm 构建不编译 provider 层，所以它只依赖
    `<string>/<vector>` 并同时进 `ui_shared` 和 `fs_core`。
  - 测试：183 用例 / 1682 断言（新增 6 个模型表用例 + 11 个 UI 用例）。
  - **坑（重要）**：`.xmake` 的 builddir 又漂到 `build_check` 一次；另外有两次
    "改了没生效"是因为 exe 被运行中的服务器占用导致链接失败（ld: cannot open
    output file），必须先 taskkill。排查时先看 exe 时间戳。

<42>(SOLVED): 弹出层归属、文件预览独立标签页、访问栈、顶层"+"新建页、项目卡片。
  - **模型选择器曾经"粘住"**：它被放在 `overlay-layer` 里，而那一层是
    `pointer-events: none` —— 背景遮罩收不到点击，所以点哪儿都关不掉，切标签
    也不会消失。改成和 "/" 菜单一样**锚在输入框上方**（`position: absolute;
    right:0; bottom: calc(100% + 8px)`），遮罩进 composer，点外部/✕/选模型都能关。
    另外 `switch_tab` 里统一清掉所有临时弹层（选择器/skill 菜单/侧栏"+"页）：
    弹层属于它打开时所在的那个标签页。
  - **点文件 = 侧栏新开"预览"标签页**（不再内联在文件树下面）。原来内联的
    小 div 把文件树挤出视野，没法边读边浏览。预览页按**文件名**命名标签
    （一排"预览"分不清谁是谁），同一文件重复打开是聚焦而不是叠标签。
  - **访问栈**：`AppState::tab_history` / `side_history`（最近访问在末尾）。关掉
    当前标签页时回退到"上一个还在的"，栈空了才回 home/第一个面板；切换时记录
    来处，并且会跳过已经关掉的条目。以前关标签固定跳 home，看起来就是"乱跳"。
  - **顶层 "+" 打开"新建"标签页**（`kNewTabId`），内容就是主页·项目那一套卡片：
    点会话即打开、点"新建会话"即建。以前是"直接给第一个项目开会话"——既猜错
    了项目也不给选择。同一时刻只保留一个"新建"页。
  - **项目卡片**：会话行带**状态点**（有回合在跑就是绿的，来自
    `AgentHost::is_running`，不是落盘的历史）+ **相对时间**（"3 分钟前"；>30 天
    给日期），按最近活动排序；hover 显示 ✕ 删除（先弹确认框，删除会连
    patches/terminals 一起删，不可恢复）。左列改为顶部对齐、按钮改成图标+文字
    （"打开"/"移出"，带 tooltip），压缩空白。
  - 新增后端：`SessionFileStore::remove`、`SessionManager::delete_session`
    （先释放锁再删目录，否则残留锁记录会让同名 sid 被误判占用）、
    `SessionManager::full_mtime_ms`（用 `duration_cast` 而不是 `.count()`：
    file_time_type 的周期是平台定义的，Windows 上是 100ns tick，直接乘 1000 会
    差四个数量级）、`AgentHost::is_running`、`FsApi::session_delete`，`session.list`
    现在补 `updatedAt`/`running`。
  - **坑（重要）**：`panel_tabs` 的标签**没有 key**。diff 按位置匹配，关掉中间一个
    面板会让后面的节点整体左移、处理函数跟着槽位走——于是"关一个面板"触发了
    下一个槽位的动作（实际表现是侧栏"+"页自己弹出来了）。给每个面板标签和两个
    "+" 按钮都加了 key。顶栏 `tab_strip` 早就有 key，侧栏漏了。
  - 测试：195 用例 / 1732 断言（新增 8 个：访问栈回退/跳过死条目、切标签关弹层、
    侧栏访问栈、预览标签页复用与回退、顶层"+"页、卡片会话行、删除确认、
    相对时间格式、面板标签 keyed）。

<43>(SOLVED): 设置页按 temp/settings1.md 全面返工 + 设置/新建改为非标签页。
  - **设置与新建不再是标签页**：`AppState::modal_page`（""/"settings"/"new"）盖在
    当前标签页之上，点开即显示、关掉即销毁、**不进访问栈**。否则"关掉一个会话
    标签"会回退到设置页。`switch_tab` 里清空它（导航走了就是不再需要）。设置页
    因此自带标题栏 + ✕；`open_new_tab` 改为 `open_modal_page("new")`。
  - **标签位置真正实现**：`Appearance::tabs` → `data-tabs="left"`（wasm/whale 两个
    适配器都写根元素），CSS `:root[data-tabs="left"] .window{flex-direction:row}` +
    `.tabs{flex-direction:column;width:190px;height:100vh}`。切设置立即生效。
  - **标签条可滚动**：删掉 `ui.maxTabs`（上限只会藏起用户已经打开的标签），
    `.tabs{overflow-x:auto}` 且 tab `flex:none`。
  - 常规：界面显示（标签位置/会话名提示）+ 会话行为（过拟合检测，从原"上下文"
    移来）+ 数据保留。
  - 外观：只留界面语言（思考语言移到模型偏好——它是给模型的指令，不是界面外观）。
  - **删除整个"上下文"段**：短视图轮数/token 预算/防过拟合三项按反馈取消
    （防过拟合改名"过拟合检测"并入常规）。
  - 会话默认：模型改用**共享模型选择器组件**；思考档位取自该模型粗匹配的档位表；
    文件权限/自动模式改为"图标+标题+说明"的 `choice_list`（原来只有 approve/
    permissive/full 三个英文词，没人看得懂），并加"记忆上次"；删除 Enter 行为
    （无实际效果且与快捷键页冲突）。
  - 模型偏好：输出语言（不指定/中文/English，默认不指定）+ 思考语言 + 自动压缩
    阈值（60/70/80/90/关闭）+ 摘要模型（模型选择器）。去掉"子代理默认模型"
    （子代理页每个代理自己选）。
  - 子代理：每行改用共享模型选择器（原来是从 provider_models 拼的下拉，数据还是
    假的）。
  - **MCP 与 Skill 拆成两页**：各自有"自动探测/手动导入/本地搜索 + 卡片列表
    （名称/路径/简介/启用）"，空列表只显示"暂无"提示，不再在下面挂一个表单。
    Skill 页明确写出"Skill 是唯一可以由你输入 /名称 调用的命令"。
    后端新增 `skill.import/create/setEnabled/remove`（`SkillRegistry` 加
    `import_dir` 读 SKILL.md frontmatter、`add/set_enabled/remove/user_json/
    load_user`），持久化到 `skills.entries`；内置 skill 删不掉只能停用。
  - 长期记忆：改成**便签卡片**（模型自己写的提醒），不再是用户维护的 KV 表。
  - 浏览器控制：驱动路径加"选文件"图标按钮；删掉"加载 skill 说明"（加载 skill
    是模型按需决定的事，不是用户动作）。
  - 网络：代理改三态（跟随系统/自定义/关闭），只有"自定义"才显示主机与端口。
  - 终端：探测结果做成可选列表（显示解析到的路径，两个都叫 pwsh 的安装才分得清）
    + "重新探测"。
  - 环境：合并成一张 CLI 工具表 + "自动探测"（`ShellDetector::detect_cli_tools_json`
    在 PATH 上找 100+ 常见工具，只返回找到的）+ 每行/新增行都能"选文件"。
  - 供应商：进入页面自动选中第一个供应商；模板徽标改用本地 Lobe Icons（
    `provider_brand_for_template` 映射模板 id → 品牌键）；模型面板加"全选/全不选"
    与来源标记（内置预置 ≠ API）；能力开关改两列网格、去掉"工具调用"（默认都支持）；
    上下文长度改为必填并在保存时校验；思考档位改成**逗号分隔单行输入** + 默认档
    下拉（off/low/high/xhigh/max 等预置中文翻译，未知档位原样显示）。
  - **修"获取模型列表是假的"**：`provider_list_models` 拿到 API 结果后没存进
    ModelTable，于是 `model.list`（模型面板读的那条路径）每次都回退到内置预置，
    看起来永远只有那几个固定模型。现在会 `set_api_models` 存下来。
  - 新增 `dialog.pickFile`（`pick_file_dialog`：同一个 IFileDialog，不带
    FOS_PICKFOLDERS）+ `environment.detectCliTools`。

  - 补充（同一批收尾）：
    * **opencode 的会话亲和头不再是特殊开关**：模板预填一条普通自定义头
      `x-opencode-session: {{SESSION}}`，`ProviderClient` 在发请求前把
      `{{SESSION}}` 换成会话 id（三种形态都替换）。Azure 的 api-key 走同一条路径
      ——"某种供应商才有的隐藏开关"这个概念被彻底去掉了。
    * 高级里新增**请求体覆盖（JSON）**：与默认请求体浅合并，供应商特有的字段
      （extra_body 之类）不用改代码；保存时校验必须是 JSON 对象。
    * 修一处历史遗留：`agent_loop.cpp` 里一条注释被写成了占位符文本，已改回
      通顺描述。
  - 测试 197 用例 / 1726 断言。

<44>(SOLVED): WhaleUI 二次验收（0243808）—— 布局修好后跑真实 UI，发现 4 个新缺陷。
  - 上游 `e87979c` 修掉 flex 主轴视口单位塌 1px 后，重新拉头文件、重建库、
    `--whaleui=y` 重编，桌面 UI **完整渲染并可交互**（主页/探索/设置、标签切换）。
  - 逐屏对比浏览器版发现 4 处不对，已写成复现交上游：WhaleUI `temp/incorrect2/`
    （`incorrect2.cpp` + `README.md`，用例直接加载 `web/style.css`）：
    * H. flex 项带 `overflow:hidden` 就塌成 1px（1x342 vs 228x18）。触发条件是
      `overflow != visible`，与 `min-width`、样式表都无关。根因：`layout_flex`
      把"可收缩到 0"当成"初始尺寸 0"（`layout.cpp:3550` 地板 + `:3631` 的 1px 兜底）。
      影响：探索页所有描述不可见。
    * I. `<button>` 的显式 `height` 被 UA `min-height` 压掉（34x32 vs 34x19）。
      根因：`theme_css.cpp:179` 的 `min-height: var(--btn-h)`（fluent 32px），
      而 `min-height` 恒优先于 `height`；浏览器 UA 没这条。影响：开关 knob 脱轨、
      所有按钮偏高。
    * J. grid `repeat(auto-fill, minmax(400px,1fr))` 列宽算成 122px（应 ~510）：
      `minmax` 下限未参与列数、`1fr` 没分剩余空间。连带 label 折行、toggle 只剩 8px。
      影响：设置页挤成一列。对照 `display:block` 正常。
    * K. flex 行含 `select` 时可用宽度少 52px（866 vs 918，换成 div 就正常）。
  - 关键方法：复现用例**必须加载真实 style.css**——最初用简化 HTML 测不出来，
    换成真实样式表 + 真实 DOM 结构才复现（grid 缺陷尤其如此）。
  - 详细清单与规避见 `doc-internal/ui-whaleui.md` §5（H/I/J/K）。

<45>(SOLVED): 会话页/主页细节 + 设置整窗 + 图表动画 + 方向感知切换。
  - **上下文水位贴边**：删掉输入框下方那条横贯整行的 3px 进度条（用户说"太丑"），
    改成贴在模型选择按钮**底边**的 2px 细线（`.model-btn-wrap` + `.model-level`，
    absolute 定位，左右各缩进 3px，`pointer-events:none`）。低水位是 55% 透明度的
    中性色，60%+ 变琥珀、85%+ 变红——平时几乎看不见，只在需要时提示。侧栏用量页
    仍保留完整数字。
  - **自动挡 ↔ 批准模式互换**：工具栏左半顺序改为 文件/命令/规划/**自动**/**批准**。
    理由是"先决定谁来做（人/AI），再决定它能自己动手到什么程度"；下拉放在最外侧
    也让它朝外展开。
  - **不再预置 GPT 模型**：`ModelTable::list_models` 删掉"空列表就回退预置表"的
    分支——一个从没连过 API 的供应商下面列着 gpt-4o/claude 会让人以为已经配好，
    实际一个都调不通。`provider.listModels` 失败时也只返回本地已知模型（用户自定义
    + 上次成功获取的），level 从 `preset` 改成 `local`。预置表仍用于 `resolve()`
    （用户手写一个已知 id 时补能力标签）。
  - **默认模型不再写死**：`SessionView::model` / `AppState::model` 的默认值从
    `gpt-4o-mini` 改成空。空值 → 按钮显示"选择模型"，若设置里配了
    `session.default.model` 则用它。同时 `session.send` 现在把当前 model/thinking
    一起带上（后端先 `set_model`/`set_thinking` 再发），修掉"换了模型立刻发送仍用
    旧模型"的竞态。
  - **设置整窗覆盖**：`build_shell` 在 `modal_page=="settings"` 时**不渲染标签条**，
    直接把设置页作为 window 的唯一子节点。设置里改的是整窗的东西（外观/标签位置/
    语言），标签栏在旁边既没用又诱导用户以为能切走。
  - **用量统计动画 + 真实按天柱状图**：后端一直在返回 `byDay` 但没人画。新增
    `.usage-byday` 柱状图：按时间窗补齐空白日（0 高度柱也占位，否则时间轴会骗人），
    按峰值归一化，`grow-y` 从 0 长到 `--grow`，逐根 16ms 错开；窗口/供应商变化时
    整个 plot 重新 key，动画重播。日期轴用同一套 flex 规则（柱子与标签逐列对齐）。
    按模型的 `ub-fill` 改成 `grow-x` 从左铺开 + 行错开进场；总计四项依次淡入；
    左侧 scope 列表用 `anim-list`。柱子最大宽度 72px 且整组居中（7 天窗口不会变成
    1000px 里七根细棍）。
  - **方向感知切页**：`switch_tab(id, dir)`。默认按 `tab_history` 判定——目标正好是
    栈顶（刚离开的那一页）就是"后退"，播 `anim-slide-right`（从左进）；其余都是
    前进，播 `anim-slide-left`。关闭标签时栈已 pop，显式传 `dir=-1`，所以关标签
    永远是后退动画。`open_modal_page/close_modal_page` 清掉方向，modal 不参与。
  - **两个图表 bug（自测发现）**：
    * `IDom::set_style` 在 wasm 后端用 `style[key] = value`，**CSS 自定义属性
      （`--grow`）用这种方式赋不进去**（CSSStyleDeclaration 不暴露 `--x`），于是
      柱子宽度/高度永远是 0，动画等于没跑。改成检测 `--` 前缀走 `setProperty()`。
      这个坑对以后所有自定义属性都适用。
    * 用量行里 `in/out` 全是 0（供应商没回报 usage）时，按天图会是一排 0 高度柱。
      聚合层 `UsageRow` 新增 `calls`，`usage.query` 的 byDay/byProviderModel 带上
      它；前端在 token 全为 0 时改画"调用次数"并在标题里说明。
  - 测试 201 用例 / 1822 断言（新增：贴边水位、自动挡顺序、方向感知、设置覆盖
    标签栏、按天图表、聚合 calls；`model_table_list_merges_and_falls_back` 改为
    断言空列表）。

<46>(SOLVED): 框架双 view + 左栏模式 + 拖拽排序 + 细节修正。
  - **双 view 切换（框架层）**：页面切换时旧页面不再"立刻消失 + 新页面带着两个
    动画进来"。`VNode` 新增 `exit_anim`；`patch` 里被丢弃的子树不立即 `remove`，
    而是加上 `.page-exit`/`.exiting` + `anim-exit-*` 播完再删（`sweep_exits`，
    由 render 与 250ms pump 驱动）。于是旧页面在退、新页面在进，是两棵独立 DOM
    各自播自己的动画。离场前会剥掉 `anim-*` 类，避免同一元素上同时跑进场和离场
    （这正是"看着奇怪"的原因）。方向在 `render()` 里按本次移动盖到旧页面上
    （创建时烘焙的方向是错的：后退时旧页面也该往反方向退）。`IDom` 新增
    `supports_exit_animations()`：NullDom 立即删除（否则单测里关掉的页面还留在
    dump 里），wasm/Whale 返回 true。
  - **大部分组件移出/消失都有动画**：行/卡片/popover 被丢弃时统一淡出
    （`has_visual_class` 白名单），不再只有进场。
  - **侧栏面板切换有动画**：`.side-body` 按 active_side 做 key + anim_key，切面板
    时整块重建并进场。
  - **标签拖拽排序**：`IDom::bind_tab_drag` + `fs_dom_tab_drag`（拖起/悬停/落下
    三段，报告 "from\tto"），`UiApp::move_tab` 移动标签并把 `ui.tabOrder` 写回
    设置；启动时 `apply_saved_tab_order` 恢复。主页固定第一位。
  - **项目卡片 hover 不再改高度**：行高固定 32px，重命名/删除按钮改成绝对定位
    覆盖（原来 display 切换会撑高一行），`:hover` 只改颜色。
  - **用量统计初始加载供应商**：进入用量页（点击或 home_tab=2 直接渲染）都会
    触发 `provider.listProviders`，左侧范围列表不再空白。
  - **左侧栏模式重做**：`ui.tabs=left` 时不再是"竖过来的标签条"，而是项目导航
    （`build_nav_rail`）：按项目列出全部会话、宽度可拖（`bind_nav_splitter`，
    独立回调）、可最小化成 34px 窄条。左右两个分隔条各自独立——拖导航只改
    导航↔内容，拖右侧栏只改内容↔右侧栏。设置与外观在启动时加载
    （`mount()` 调 `load_settings_section("")`），保存的左栏/配色/字体不再要
    等打开设置页才生效。
  - **设置文案与布局**：删掉长期记忆的空状态文字（上面已有 hint）、删掉
    "{{SESSION}} 会被替换…" 与 "与默认请求体浅合并…" 两句；请求体覆盖改成
    标题在上、输入框在下（JSON 需要宽度），`.pv-body-field`。
  - **"记忆上次"可选了**：原来把 `remember` 写进 `session.default.autoMode`
    （布尔）并读同一个键，选择永远匹配不上。改成独立标记
    `session.default.autoModeRemember` / `filePermRemember`；`SessionManager`
    在 set_auto_mode/set_permission 时记下 `session.last.*`，新会话在 remember
    打开时沿用它。
  - **后端接线核对**：`session.send` 带 model/thinking（先落盘再发）；
    `provider.listModels` 失败返回本地已知模型；`usage.query` 的 byDay/
    byProviderModel 带 `calls`；`project.list` 带 sessionCount；`session.rename/
    delete`、`session.setAutoMode/setPermission/setModel/setThinking`、
    `settings.set`、`skill.*`、`model.*` 均已注册。
  - 测试 204 用例 / 1873 断言（新增：标签拖拽排序、左栏导航、双 view 页面槽）。

<47>(SOLVED): 设置/新建改为真正的覆盖层 + 左栏启动即生效。
  - `build_shell` 拆出 `build_shell_into(H&)`：正常 shell 始终挂载，设置/新建作为
    最上层 `.modal-layer`（absolute inset 0，z-index 30）叠上去。关闭时整层播
    `anim-exit-fade` 后再删，所以"关设置"也有退场动画，而不是整个 window 换树。
    这也解释了之前设置关闭没有动画：模态页替换的是 page-slot，框架看到的是容器
    被换掉，根本轮不到页面的 exit_anim。
  - 离场方向改在 `render()` 里按"这一次移动"盖到旧页面上（创建时烘焙的方向在
    后退时是错的）。
  - `mount()` 加载设置：保存的 `ui.tabs=left` / 配色 / 字体在启动时就生效，不再
    等打开设置页。
  - 文件权限的"记忆上次"也用独立标记（`session.default.filePermRemember`），
    新会话按各自开关分别沿用 `session.last.autoMode` / `session.last.filePerm`。
  - 204 用例 / 1878 断言。

<48>(SOLVED): 动画节奏、权限语义、新建页位置、左栏导航、i18n 补齐、拖拽反馈。
  - **动画错开（双 view 的节奏）**：离场与入场同时开始会让两页交错，看着乱。
    现在入场页加 `.page-stagger`（`animation-delay: .18s` + `backwards`，等待
    期间保持不可见），旧页 `.22s` 退到 ~80% 时新页才开始进。页面入场也从
    `translateY(10px)` 改成原地 `scale(.996)`——"从最底下升上来"不是切页的语义。
  - **新建页不再覆盖标签栏**：只有设置是整窗 `modal-layer`；"新建"回到 page-slot
    里（标签栏照常可见可点）。左栏模式下没有标签条，所以导航顶部加了"新建"
    （打开同一个新建页）与"主页"入口。
  - **文件权限语义（后端）**：`AgentLoop::needs_approval` 按档位判定——
    approve=所有写/删/网络/终端都问；permissive=项目内直接放行，项目外路径/
    终端/网络要问；full=不问。`ToolContext::approved` 让"批准过的这一次"真的
    放行（否则问完还拒绝）。`file_tools` 的写门也按"是否逃出项目"判定，
    `list_dir` 走 `resolve_by_perm`。`AgentHost::loop_for` 现在从 full.json 的
    meta 读 cwd/pid（之前 Loop 的 cwd 是空的，项目内外根本无从判断）。
    三档图标也分开：逐次批准=手、宽松=文件夹、完全放行=闪电。
  - **i18n 补齐**：新增 ~295 条英文条目，并把 `ui_app.cpp` 里 200+ 处直接写死的
    中文（`.text()`/`button`/`field`/`hint`/`empty_state`/`title`/`toast`）包进
    `tr()`；`ui_components.cpp` 也接上 i18n（复制/本轮要点）；相对时间、会话
    标题前缀、用量范围标签、主页标题按钮都走 tr。扫描脚本确认剩余未翻译项只有
    动态拼接的片段。
  - **标签拖动反馈**：拖动超过 4px 才进入拖拽（避免把点击当拖动），被拖标签
    变淡、跟随光标的浮动副本、落点标签高亮；拖动结束吞掉随后的 click。
  - **构建流程坑**：`emcc` 不在 PATH 时 `fs_ui_wasm` 会被静默跳过，浏览器里
    一直是旧 UI。构建前需 `set PATH=C:\Program Files\emscripten\emscripten;%PATH%`。
  - 205 用例 / 1888 断言（新增 `loop_permission_levels`）。

<49>(SOLVED): 动画节奏再调、Skill/MCP 归位、搜索与状态、选择器定位。
  - **Skill 页**：删掉"Skill 是唯一可以由你输入 /名称 调用的命令"（没有信息量）。
    内置的 browser-control / lsp 其实是 MCP（模型自主调用，用户敲不了 /lsp），
    现在带 `kind="mcp"` 标记并显示在 MCP 页（带"内置"徽标），Skill 页只剩真正
    可 /调用的条目。
  - **动画**：离场 .26s、入场延迟 .2s（旧页约 80% 时新页才进），滑动时长从
    .16s 提到 .22s——之前"旧的刚走新的就到"是因为两步几乎同时结束。主页三个
    子页（探索/项目/用量）切换改用 `anim-fade`（原来套的是行入场动画，会
    translateY，看起来像"从底部弹上来"）；tab 切页也是同一处根因。
  - **左栏**：主页底部那条 footer 在左栏模式隐藏（栏里已有打开文件夹/设置），
    同时把"新建项目"补进左栏底部。抽搐的原因找到了：`patch_attrs` 每次渲染都
    无条件重写 inline style，把拖拽时直接写在 DOM 上的宽度覆盖回 state 里的旧
    值（4Hz 抖动）；现在只写"值真的变了"的样式。
  - **侧栏标签拖拽排序**：与顶栏同一套（4px 阈值、浮动副本、落点高亮），
    `move_side_tab` 重排 `side_tabs`。
  - **会话状态点**：蓝=已完成、红=上次出错、黄=等待确认、转圈=运行中、空心=空闲。
    后端 `session.list` 现在带 `loopState` 与 `lastError`（`AgentHost::loop_state`
    + 读 full.json 最后一轮），项目卡片、左栏、搜索页共用同一个 `session_dot`。
  - **搜索**：新增全局搜索页（主页标题栏最右的放大镜、左栏搜索图标、新建页的
    搜索框都指向它），跨项目搜会话标题并显示所属项目；新建页输入关键词时直接
    切换成搜索结果。左栏另有本地筛选框 + 最近/名称/状态排序。
  - **模型选择器**：新增 `IDom::place_popup` / `bind_outside_click`。定位改在
    弹层自己的 containing block 里计算（之前用视口坐标，弹层跑到按钮半屏外），
    上方放不下时翻到下方；点击弹层外（及其触发按钮外）关闭，不再依赖全屏
    backdrop（在设置里那个 backdrop 会盖住字段本身）。
  - 210 用例 / 1913 断言（新增搜索页、状态点、左栏筛选排序、侧栏排序、
    选择器关闭）。

<50>(SOLVED): 动画时序根因、侧栏/主页搜索归位、演示会话。
  - **反向动画"淡入没跟着跑"**：离场节点继承了自己入场时的 `animation-delay`
    （.2s stagger），于是旧页先僵住 .2s 才开始退；新页也在等，两边叠成"卡一下
    再跳"。现在离场时显式写 `animation-delay:0s` + `fill:forwards`。
  - **"有概率还是很急促"**：stagger 之前是加 class，而 `render()` 里那次
    "按本次移动盖章"只在 diff 前加一次；任何一次过渡中的重渲染都会重建 VNode
    并丢掉这个 class，入场动画于是从延迟态跳到终点。改成**内联样式**
    （`animation-delay` / `animation-fill-mode`），每次渲染都会重新写上，下一次
    切换直接覆盖，既不丢也不泄漏。
  - **离场节点清理**：原来靠 render pump 的 `sweep_exits`，后台标签页的定时器被
    浏览器节流时节点会滞留数秒（表现是"旧的还在"）。`IDom` 新增 `schedule()`
    （wasm 用 `setTimeout` + `fs_ui_timeout`，Whale 用 `whaleui_set_timeout`，
    Null 队列化供测试触发），离场后按动画时长自己删。`sweep_exits` 保留为空实现。
  - **侧栏搜索**：左栏那个输入框太挤（会把会话标题压没），改成放大镜图标跳到
    全局搜索页；排序（最近/名称/状态）留在栏里。
  - **主页搜索右对齐**：`.home-head` 改成 `position:relative`，搜索按钮
    `position:absolute; right:14px`。之前作为 flex 兄弟节点跟着页签文字宽度浮动。
  - **会话设置回填**：`load_session` 现在读 `sessionSettings`（model / thinking /
    filePerm / autoMode）并写进视图与当前扁平状态——之前打开已有会话时输入框显示
    "选择模型"，发送还会用错模型。顺带修 `switch_tab` 用"有没有 stash 过 view"
    判断是否拉历史的 bug（离开时会 stash 默认 view，导致回到一个从没加载过的
    会话时跳过 `load_session`），现在每次进入都重读，磁盘是事实来源。
  - **思考过程**：`ChatMsg` 增加 `thinking` / `thinking_open`，渲染成回答上方的
    折叠块（默认收起，点标题展开）。后端 turn 里的 `thinking`/`reasoning` 字段
    会带进消息。
  - **工具块按索引折叠**：一个消息里可能有十几个块，之前点击任何一块都切换第一块。
    现在事件值携带 `<index>\t<action>`。
  - **演示会话**：`temp/make_demo_session.py` 生成 `s_d00d000001`（projA），9 轮、
    7 段思考、19 个工具块（read/diffWrite/write/terminal/ask/todo/subagent）、
    5 种语言代码块（cpp/python/rust/ts/go）、1 次失败重试、4 条 systemOps
    （两次 setModel + setThinking + setPermission）、5 步计划。
  - 214 用例 / 1928 断言（新增：会话设置回填、思考折叠、工具块独立折叠、
    自动挡状态）。

<51>(SOLVED): 框架重排 bug（一连串"抽搐/重建/滚动丢失"的总根因）+ 会话页信息设计。
  - **框架根因**：`patch_children` 的 reorder 循环对**每一个**子节点都调用
    `insert_before`，即使它已经在正确位置。DOM 的 insertBefore 会把节点先摘下来
    再插回去，于是：滚动容器位置被重置、CSS 动画重播、节点被"重建"。
    这一条同时解释了"点规划把 chat history 重建了""滚动位置没保存""侧栏动画
    先出现在垂直 50% 再跳位""点 diffWrite 反复切换侧栏"。修复：先判断存活子节点
    是否已是目标顺序的子序列，是则只插入**新建**的节点（append 场景完全不碰
    已有节点）；`WasmDom::insert_before` 也加了"已在位则 no-op"的守卫。
  - **规划面板**：从 `.session-center` 里的 absolute 浮层改成**独立一列**
    （`.plan-col`，258px，chat 与侧栏之间）。它不再是 chat 布局的一部分，开关
    只改变列宽，历史节点与滚动位置都不动。实测：打开后 `.history`/`.history-inner`
    的 DOM 身份不变，9 条消息节点全部保留。
  - **滚动位置**：`hist_scroll` 进 SessionView（每会话独立）。离开标签时读取、
    返回时写回；首次进入（-1）滚到**底部**。历史加载完成后再滚一次（此前滚的
    是空页面）。同时去掉 `.history` 的 `scroll-behavior: smooth`——它让程序化
    `scrollTop` 变成动画，既读不回来也会和恢复互相打架。
  - **宽度**：`.history-inner` 的 `max-width: 50%` 改成
    `min(50%, calc(100% - 20px))`，窄列不再被 50% 卡死。
  - **工作过程**：思考 + 工具调用合并成一个折叠组（`.work-block`），默认收起。
    折叠时显示"N 步 · 完成/有失败 · 时长 · 结束时刻"，展开后分"思考/工具调用"
    两段。`ChatMsg` 增加 `work_open` / `started_at` / `ended_at`；
    `SessionManager::append_turn` 落库时补 `ts` 与 `startedAt`（结束时间与时长
    只能从数据里来，不能靠 mtime 猜）。
  - **代码块**：`.code-wrap` = 语言标签 + 行号槽 + 复制按钮 + `<pre>`。行号是真
    元素（CSS counter 会数到折行后的视觉行）。复制走新的 `IDom::copy_text`
    （浏览器 `navigator.clipboard` + textarea 回退；Whale 暂不支持）。
  - **子代理历史**：`SubagentRow` 增加 transcript / started_at / ended_at /
    model / summary / open；`subagent_list` 本来就带 `full`，现在解析并渲染成
    可展开的对话记录（角色 + 内容），卡片头显示模型、已运行/耗时与结束时刻。
  - **终端**：去掉每行 `.ts-row` 的入场动画（一行终端会"往上抖"，40 行会播 40 次
    动画），改为整块 `.ts-lines` 淡入；同时裁掉网格末尾的空行——新终端只有一行
    输出却有 23 个空行，撑出滚动条。
  - 219 用例 / 1955 断言（新增工作过程分组/时长、代码块行号与复制、规划独立列、
    子代理历史与时长、滚动状态）。

<52>(SOLVED): 语法高亮（不用 re2c，一套手写扫描器 + 语言数据表）
  - **为什么不用 re2c**：一个 C++ lexer 的 DFA 表约 30-60KB（每个状态 256 项），
    几十种语言就是 2-4MB 二进制，只为"上色"；而且每种语言都要维护 .re 源文件、
    加构建规则、保持同步。这里改成**一个手写扫描器 + 每语言一份 LangSpec 数据**
    （注释标记、字符串形态、是否区分大小写、关键字表），加语言 = 表里加一行，
    没有代码生成、没有新状态机。45+ 种语言全部源码约 40KB。
  - **结构**：`src/common/fs_highlight.hpp/.cpp`。`Syntax` 分五个专用扫描器
    （markup / css / json / markdown / diff）+ 通用扫描器；通用扫描器的行为由
    `Flag` 位掩码驱动（块注释、嵌套注释、C 预处理、@注解、三引号、raw string、
    `$变量`、反引号、Rust `#[attr]`）。关键字/类型用**懒建**的 unordered_set，
    没人打开的语言一个字节都不花。
  - **输出是字符串不是 DOM 树**：`to_html()` 直接产出
    `<span class="hl-kw">…</span>`，配合新增的 `VNode::html` + `IDom::set_html`
    （wasm innerHTML / Whale `whaleui_dom_set_inner_html` / Null 存原文供断言）。
    200 行代码块若按 token 建节点是上千个，而且流式输出时 UI 每秒重绘数次，
    每帧重新 diff 上千节点纯属浪费。`to_html_cached` 按 (语言, FNV-1a 内容哈希)
    做 96 条 FIFO 缓存。
  - **正确性靠 round-trip**：所有 span 文本拼接必须逐字节还原输入——高亮是显示层，
    唯一不能做的事就是改变代码内容。测试覆盖未闭合字符串、孤立单引号、CRLF、
    中文注释、非法代码、所有语言的交叉组合。
  - **UI 接入**：`markdown_blocks` 的 `<pre>` 用 innerHTML 写高亮结果；
    文件预览按**扩展名**猜语言（`lang_for_path`：Makefile/Dockerfile/CMakeLists
    走整名匹配），未知扩展名退回纯文本。`ui.codeHighlight` 开关走 CSS
    （`[data-code-highlight="0"] .hl-* { color: inherit }`），切换不需要重绘。
  - **配色**：一套（代码块在浅色模式下也是深色底 `--code-bg`，再做浅色变体只会错），
    12 个 token 类只改颜色，不加粗不变底色，长代码块才不吵。
  - 234 用例 / 2370 断言（新增 14 个高亮用例 + 代码块/预览接入断言）。详见 current.md <52>。


<53>(SOLVED): 历史不重算（业务缓存 + 框架短路）+ Git 面板接真后端 + 用量面板去假数据
  - **为什么历史不能每帧重算**：`build_session` 每次 render 都把整段历史重新解析
    （markdown → VNode），流式输出时每秒重绘数次；几百轮会话等于每秒把整份历史
    重新解析、再 diff 一遍自己。两处修复：
    1) **业务级**：`ChatMsg::rev` 版本号 + `msg_nodes_` 缓存（key = sid+index）。
       未变化的消息交回**同一个 VNode 指针**，只有真正变的那条被重建。校验用
       rev + 轻量签名（长度/折叠位，不做字符串比较）——因为状态也会被 handler
       和测试直接改，只靠调用方自觉 bump 版本号，漏一处就会静默显示旧内容。
       已固化的一轮 rev 永远不变，二次打开会话的代价降到一次 map 查找。
    2) **框架级**：`patch_node` 增加同指针短路。缓存复用同一对象时，diff 否则仍会
       遍历整棵子树和自己比字符串——正是缓存要省掉的那笔开销。
    流式 delta / tool.update / turn.done / 折叠点击都会 bump rev；`turn.done` 还会
    让该会话的用量重新拉取（这一轮花了 token）。
    测试 `uiapp_history_is_not_rebuilt` 断言：追加一条只重建那一条、空渲染零重建、
    改一条只重建那一条。
  - **Git 后端**：新增 `src/common/fs_git.hpp/.cpp`，走 git CLI（零依赖，不引
    libgit2）。`git -C <repo> <args>` 用参数向量 + 平台转义，路径**永远**不能
    被当成选项（`--force`、`../x` 直接拒绝，有测试）。stderr 单独写临时文件，
    不并进 stdout——否则 git 的 "LF will be replaced by CRLF" 警告会污染 diff
    解析。状态用 `--porcelain=v1 -z --branch` 解析（含 ahead/behind、游离 HEAD、
    merge/rebase 进行中标记）。10 个方法：status/diff/showHead/log/branches +
    stage/unstage/stageAll/commit/discard，`FsApi::git_*` 全部按 pid 解析路径，
    UI 不碰仓库路径。
  - **两个真 bug**（都是浏览器实测出来的）：
    * 未跟踪文件点开显示"没有差异"——`git diff` 比的是工作区与**索引**，未跟踪
      文件没有索引项。改为渲染成整文件 `+` 的 diff（就是暂存会记录的内容）。
    * "全部暂存"用的是 `git add -u`，不含未跟踪文件，但面板把它们列出来了。
      改 `-A`，并加测试断言列出的每一项都被暂存。
  - **侧栏 Git 面板**：分支/↑↓/进行中操作、已暂存与未暂存两组、单文件暂存/取消/
    撤销、diff 用 `diff` 语言高亮、仅在暂存非空时出现提交框（提交空内容是个错误，
    摆着按钮只会诱发那次点击）。
  - **用量面板去假数据**：原来写死 `42%` / `¥0.21` / `12.4K / 3.1K`。现在
    `UsageRow` 带 `sid`（provider 调用时从 `req.session_id` 写入），新增
    `usage.session`，侧栏显示真实的累计 tokens/成本；上下文水位由 UI 按模型族
    窗口估算（未知模型显示 "—" 而不是编一个百分比）。
  - 252 用例 / 2509 断言（新增 10 个 git 用例、5 个 UI 用例）。详见 current.md <53>。

<54>(WIP): 界面细节四修 + 历史分页 + 接线盘点
  - **history 宽度**：`max-width: 50%` + 窄容器时切到 `calc(100% - 20px)`。
    注意**不能**写成 `min-width: calc(100% - 20px)`——CSS 的取用宽度是
    `max(min-width, min(max-width, width))`，min-width 永远赢，会变成任何宽度都满宽。
    这个切换本质是不连续的，所以用 `.session-center` 上的 container query
    （它才是真正会变窄的盒子；媒体查询问的是视口，侧栏一开就答错）。
    实测：宽 914px 时列宽 840px（≈100%-20），窄 334px 时列宽 260px（同样 ≈100%-20），
    两者与输入框左右边完全对齐（composer 与 history 的百分比基准差 44px 的 padding）。
  - **规划面板回到悬浮窗**：`.plan-float`（absolute，左上），但仍是 `.history` 的
    **兄弟节点**而不是子节点——放回 history 内部会重建整个聊天子树并丢滚动位置。
    点开它不再改变列宽（列是"第二个侧栏"的观感，已撤掉）。
  - **侧栏标签动画**：body 移入 `.side-content`（absolute inset 0），切换时旧
    body 播 `anim-exit-left` 留在原地、新 body 播 `anim-slide-left` 且延迟 .18s，
    形成真正的双 view 错峰。两个坑：
    * 退出节点不消失：`_fs_ui_timeout` 没在 `-sEXPORTED_FUNCTIONS` 里，`schedule`
      的回调永远不会触发——加了导出，气泡 2 个 → 1 个。
    * 错峰延迟中途被清掉：第二次渲染（面板数据到达）时"上一个 key"已等于当前 key，
      新树不再带 inline delay，`patch_attrs` 就把活动节点的 delay 清成 0s，动画
      从头重播 → 看起来"闪一下就到位"。改为在整个进入窗口内**每帧重写** delay
      （`side_entering_key_` + 480ms 后清除标志）。
  - **历史分页**：
    * 后端新增 `session.turns {sid, before?, limit?}` → `{turns, start, total, hasMore}`，
      以及 `session.info`（除 turns 外的 meta/settings/systemOps），打开会话不再
      传输整份历史只为读模型名。
    * 首屏只取最后 30 轮；滚到顶部（24px 容差）取上一页并**前插**；`hasMore=false`
      后不再请求。
    * 前插保持阅读位置：记录"距底部距离"（`scrollHeight - scrollTop`），插完按新的
      scrollHeight 反算 scrollTop——按 scrollTop 锚定会正好跳动插入内容的高度。
    * **前插不重建**（关键）：消息身份从"向量下标"改成**会话内绝对轮次号** `uid`。
      下标身份会让每次前插把所有 key 整体挪位，整段历史重建，正好违背"固化历史不重建"。
      测试断言前插后旧消息仍是同一批 VNode 对象。
  - **贴底跟随**：`hist_follow` 由滚动边界事件驱动——到底部开、向上滚立刻关；
    流式 delta / tool.update / turn.done 之后（render 之后才有新 scrollHeight）
    若仍在贴底则滚到底。读历史时新内容绝不把视图拽下去。
  - **命令菜单后端化**：新增 `command.list` / `command.run`。
    每条命令 = `name + title + description + action`，action 是 `ui:<x>`（UI 自己处理：
    打开规划/新建会话/打开某个面板）或一个后端方法名（`session.suspend` 等）；
    skill（kind=skill）自动并入同一列表。UI 不再硬编码任何命令，之前只列 skill
    而且把内置 MCP（browser-control / lsp）也列进去了——它们没有 /name 调用形式。
  - **过程高度**：思考与工作过程都限 `min(10 行, 半页)` 并可滚动
    （`.think-body` / `.work-body`），展开过程不会把答案顶出视野。
  - **上下文水位改为精确值**：不再按模型名估算窗口。
    * `/models` 响应里读 `context_length` / `context_window` / `max_context_length` /
      `max_model_len`（含 `top_provider` 嵌套）写入 `caps.context_len`；
    * `usage.query` 返回 `lastIn`（最后一次请求的 prompt tokens）、`contextWindow`、
      `lastModel/lastProvider`（UsageSummary 新增 last 行）；
    * 侧栏 = `lastIn / contextWindow`；任一缺失就显示 "—"，不编造分母。
  - 255 用例 / 2580 断言。
  - **接线盘点**（120 个方法，UI 已用 72 个）：未接的 48 个里，多数是"设计上不该由
    UI 直接调用"的（lock.*、tool.invoke、steering.*、workflow.* 由 agent 侧驱动，
    subagent_spawn 由模型调用）。真正属于"界面应该有、还没做"的见下一轮清单。

<55>(TODO): 下一轮接线清单（按优先级）
  A. 会话生命周期（界面已有入口但没接全）
     1. session.fork（从某一轮分叉）—— 消息 hover 菜单
     2. session.rollback（回滚到某一轮）—— 同上，需确认框
     3. session.continue（中断后带引导续跑）—— loop.interrupted 提示条上的按钮
     4. session.cancelWake + session.suspend/resume 的状态回显（挂起按钮当前只发 suspend）
     5. session.setEnterSend（设置项"Enter 发送"目前只写设置，没下发会话）
  B. 会话列表与历史
     6. session.forget（忘记某会话的哪一级：菜单/记忆）
     7. session.refreshConfig（模型/权限变更后刷新 provider 运行时）
  C. Git 面板续做（后端已就位）
     8. git.log（提交历史列表）
     9. git.branches（分支列表 + 切换提示，切换本身需要新后端方法）
     10. git.showHead（diff 的"旧版本"对照视图）
     11. git.stage / git.unstage 的单文件入口已在用，补"按 hunk 暂存"需要新后端
  D. 用量
     12. usage.exportCsv（用量页的"导出 CSV"按钮）
     13. model.allEnabled 作为模型选择器的数据源（目前用 provider.listModels 聚合）
  E. Skill / MCP 管理
     14. skill.setEnabled / skill.remove / skill.create（设置-Skill 页目前只能导入和加载）
     15. mcp_import（设置-MCP 页缺"从目录导入"）
  F. 设置
     16. settings.unset（"恢复默认"按钮）
     17. settings.setIgnoreGlobal（项目级忽略全局设置）
     18. thinking.setLang（思考语言选择器的写入口）
  G. 其它
     19. workflow.*（工作流页整页未做；后端 define/list/start/get/retryStep/skipStep/steer 全在）
     20. plan_update / plan.review（规划面板只读，不能编辑步骤或评审）
     21. terminal.show / terminal.setEncoding（终端详情与编码切换）

<56>(SOLVED): 接线完成（21 项清单全部接上，UI 覆盖率 122 中 102）
  - **前置缺陷**：`append_turn` 从不写 `turnId`，而 fork/rollback/forget 都按
    turnId 找轮次——三个接口存在但永远返回 "turn not found"。现在落库时补
    `t_<hex>`，并且测试断言 id 唯一、可被 rollback 定位。
  - **A 会话生命周期**：
    * 消息 hover 出「分叉 / 回滚到这里 / 忘记」。分叉后直接打开新会话（分叉完
      还要去项目列表里找它，等于没分叉）；回滚走确认框（会撤销文件改动），
      确认框的按钮文字按动作变化（删除/回滚/撤销/忘记），并且带第二个参数
      `confirm_arg`（turnId）——通用"删除"标签配通用动作正是确认框要防的事。
    * `loop.interrupted` 不再是转瞬即逝的 toast：composer 顶部常驻一条
      「任务已中断 / 继续 / 忽略」，继续走 `session.continue`。
    * 挂起按钮改为等后端确认后再变标签，并 `session.loopState` 回读真实状态；
      `AgentHost::loop_state` 把"已请求挂起"优先报成 `suspended`（否则按钮会
      在用户按下后跳回"挂起"）。挂起时额外出现「取消唤醒」。
    * Enter 行为重新接回：设置项写 `session.default.enterSend` 并下发
      `session.setEnterSend`；textarea 带 `data-enter-send`，DOM 适配器的 keydown
      按它决定 Enter 是发送还是换行（以前这个设置被删掉就是因为"没效果"，
      而没效果的原因是 key 处理器根本不读它）。
    * 切换模型后补 `session.refreshConfig` + 重算上下文水位。
  - **C Git**：面板加了「改动 / 历史 / 分支」三视图（一个 tab，三个问题）。
    历史来自 `git.log`，分支来自 `git.branches`（切换分支会动文件，故意只展示
    并提示去终端执行）；diff 头加「对照 HEAD」用 `git.showHead` 看改动前的整份
    内容。
  - **D 用量**：导出 CSV 按钮（`usage.exportCsv`）。空路径以前会写到进程启动
    目录——没人找得到；现在后端默认写 `<data>/exports/usage-<ts>.csv` 并回传
    路径。模型选择器改用 `model.allEnabled`（跨 provider 一次取全，行上带
    providerId，切换供应商零请求）。
  - **E Skill/MCP**：Skill 卡片有启用开关和删除（仅用户导入的），新增「新建」
    表单（名称/标题/正文 → `skill.create`）；MCP 页「手动导入」改走
    `mcp_import`（整目录导入），不再假装走单条添加。
  - **F 设置**：文件页加「恢复默认」（`settings.unset` 清黑白名单与自动 git
    init）和项目级「忽略全局设置」（`settings.setIgnoreGlobal`，状态从
    settings.dump 的 `ignoreGlobal` 读回，不是猜的）；思考语言写入时同步
    `thinking.setLang`，后端缓存的 skill 描述语言才会立刻变。
  - **G 其它**：
    * 新增「工作流」侧栏面板：运行中的 run + 每步状态 + 失败步的「重试/跳过」
      与运行步的「引导」，以及可启动的定义列表。为此补了 `workflow.runs`
      （按 sid 列 run；之前只有 workflow.get(runId)，UI 无从发现 run）。
    * 规划面板可编辑：逐步内联编辑、删除、添加步骤，均整体写回 `plan_update`；
      底部有评审（通过/驳回/按意见修改 → `plan.review`）。
    * 终端标签加「编码」按钮，循环 系统默认 → UTF-8 → GBK，走
      `terminal.show` + `terminal.setEncoding`。
  - **仍未接的 20 个**（都是"不该由 UI 直接调用"）：`lock.*`（权限门的内部锁）、
    `tool.invoke` / `subagent_spawn` / `steering.*`（模型侧调用）、
    `workflow.define`（定义由内置表提供，暂无编辑器）、`session.get`（已被
    info+turns 取代）、`session.open/close/append`（内部生命周期）、
    `project.get` / `settings.get`（dump 已覆盖）、`browser.load`（skill 加载走
    command.run）。这些保留为接口，不算缺口。
  - 268 用例 / 2667 断言（新增 7 个 wiring 用例 + 6 个 UI 用例）。


<57>(SOLVED): 打磨批：翻页后折叠失效（真根因）+ 中断原因 + 紧凑靠右 + 紫点 +
  文件预览行号 + 主页动画回退
  - **严重 bug：向上翻页后 summary 点不开**。根因不是 id 冲突，而是消息 handler
    捕获的是**数组下标**：缓存的 VNode 保留创建时的闭包，前插 30 条后下标整体
    位移，点第 5 条实际切换的是第 35 条——看起来就是"点了没反应"。修复：handler
    一律用稳定 `uid` 解析（`find_message_by_uid`），渲染循环和解析用同一套
    uid 回退规则（live 消息 = 1e9 + 位置）。复制、折叠、工具块、分叉/回滚/忘记
    全部改走这条路径。
  - **"输入什么就报任务已中断"**：不是误报，是模型调用真的失败（demo 里的
    DeepSeek key 是占位符）。但 UI 只显示"任务已中断"，看起来像界面 bug。
    现在中断条显示后端给的原因（`loop.interrupted.error`，含 HTTP 状态）。
  - **主页四页动画统一**：用户明确要"项目"原本那种纯淡入。四个子页全部恢复
    `anim::kFade`（纯透明度 0.05s，无位移、无退场覆盖层），并删掉用量页自己
    多出来的 `anim-enter`（它覆盖了外层动画，导致那一页单独不一样）。
    中途试过"左上淡入 + 双视图退场"，被否掉，已完整回退。
  - **紧凑时右侧按钮靠右**：600px 以下 `.grow` 被隐藏，左右两组塌在一起。
    改为 `.ct-left { flex:1 }` + `.ct-right { margin-left:auto }`，不再依赖
    那个会被隐藏的 spacer。实测紧凑模式 gapRight=0。
  - **紫点 = 后台在跑**：`session.list` 增加 `terminalCount`（该会话仍运行的
    终端数），`session_dot_with` 在"没有 turn 在跑但有活终端"时输出
    `.background`（紫色 #a06cd5），title 写"后台运行中（终端 N 个）"。
    优先级：等待确认 > 运行中 > 上次出错 > 后台 > 已完成 > 空闲。
  - **文件预览**：加行号槽（与代码同一个滚动容器，行号不会和行错位）+
    「复制相对路径」按钮（模型和终端认的是相对路径）。
  - **`IDom::schedule` 的真 bug**：`sched_cbs()[++sched_seq()] = cb` 之后又
    `fs_dom_timeout(ms, sched_seq())`，自增了两次——回调存在 N、定时器用 N+1，
    永远找不到，退场节点**永远不删**。改为取一次 id。这是"侧栏切换后 DOM 里
    一直有 2 个 body"的根因。
  - 268 用例 / 2672 断言。浏览器实测：翻页后点第 5 条的折叠只开第 5 条；
    紧凑 gapRight=0；紫点正确；文件预览行号 1/2 + 复制按钮；四页均 anim-fade。


<58>(SOLVED): 探索/搜索的卡片动画补回（和"项目"同源）
  - 用户喜欢的是"项目"里**每张卡片各自上浮 6px + 淡入**（`.proj-card` 上的
    `anim-enter`），不是整页动画。上一轮把四个子页统一成纯淡入时，只保留了
    **页面级**的 `anim-fade`，而 探索/搜索 的条目从来没进过那条卡片规则，
    所以看起来"又没动画了"。
  - 修复：`.explore-sec`（区块卡）、`.explore-row`（能力行）、`.search-row`
    （结果行）、`.explore-empty` 加入同一条 `anim-enter` 规则 —— 与 `.proj-card`
    完全同一套动效，不再各写一份。
  - 错开：项目卡片 40ms/张；探索按**区块**错开（0 / 60ms，不按行——能力列表
    可能很长）；搜索 30ms/条，上限 240ms（宽查询不会让最后一条等一秒）。
    延迟走 inline style + `animation-fill-mode: backwards`，避免元素先出现再跳。
  - 页面级仍是纯 `anim-fade`（0.05s，无位移），两套动画分工明确：页面淡入、
    内容卡片上浮。
  - 实测：探索两个区块 delay 0s/0.06s、条目 transform translateY(6px)；
    搜索三条 0/0.03/0.06s。268 用例 2672 断言。

<59>(SOLVED): Web / Desktop 双版本 + WebViewDom 适配器（webview 作为 WhaleUI 的后备）。
  - 三变体共用同一套 UI（ui_app/vdom/components 未改），只换 IDom：
    Web(默认, WasmDom) / Desktop-webview(WebViewDom) / Desktop-WhaleUI(WhaleDom)。
    各自独立构建目录（build_web / build_desktop / build_whale），build.bat 一键切换。
    --webview=y 与 --whaleui=y 互斥（都会替换 ui_server.cpp 并各自提供入口）。
  - 新增 src/ui/ui_dom_webview.cpp（WebViewDom）+ src/ui/ui_main_webview.cpp
    （原生窗口 + 内嵌资源 + NativeBackend）。webview 0.12.0 + WebView2 SDK 放
    3rdparty/webview、3rdparty/mswebview2（脚本已补拉取，见 doc-internal/thirdparty.md）。
  - 三变体都内嵌 web/（xmake 的 pack_web_assets 生成 ui_assets_gen.hpp）。Desktop
    把 CSS 内联进 `<style>`、woff2 转 data: URI —— webview_set_html 用
    NavigateToString，文档没有 base URL，相对路径无法解析。
  - 适配器关键设计：webview_eval 无返回值、绑定是异步 Promise，所以
    (a) 节点 id 由 C++ 分配（JS 按 id 存表，无需回传）；
    (b) get_value/is_focused/scroll_* 走 C++ 镜像，用户改动经 fs_ui_push 回传
    （在事件处理器之前送达，所以处理器里读到的是新值）。
  - 坑：
    * webview_init() 必须在第一次 set_html 之前调用，否则 glue 不进当前文档 → 全黑。
    * webview 绑定是**位置参数**的 JS 函数，C 侧收到 JSON 数组 [a,b,...]，
      不能把数组当单个参数传。
    * insert_before 忘了把 ref 传给 JS → diff 重排全部追加到末尾，点击后整页变空。
    * 链接需要 shlwapi（内置 WebView2 loader 用 PathFindFileNameW）。
    * xmake 只在 target hook 的**函数体内**暴露 io/os/path；打包逻辑若抽成脚本级
      函数会报 nil（"attempt to call a nil value" / "index a nil value"），必须内联。
  - 实测：Web 版编译通过（139 个内嵌资源）；Desktop 版编译通过，窗口渲染正常，
    设置页双栏/表单/开关、主页子标签切换均可用。
  - 文档：doc-internal/ui-webview.md（三变体、适配器设计、踩坑、已知限制）。

<60>(SOLVED): 构建目录归拢到 build/ + 三变体重命名 + GitHub Actions 多平台打包。
  - 变体命名统一为 Web / Webview / WhaleUI（xmake 的 --webview / --whaleui），
    输出目录不再是 build_web/build_desktop/build_whale 三个兄弟目录，而是
    build/web、build/webview、build/whaleui（build.bat 用 -o 指定）。
    .gitignore 补上 build/ 与所有日志/临时文件（*.log、build*.txt、run*.txt、
    probe_*.txt）；仓库根目录清掉 24 个历史日志。
  - 三个变体**都**编译内嵌 HTTP 服务（此前只有 Web 版有）。远程接入入口仍是
    TODO（main.cpp 注释已写明将来 --no-window 只跑服务），但 server 已经先起来，
    桌面版启动时也会打印 "UI server: http://127.0.0.1:PORT/"。
  - 跨平台化的坑（都是 CI 才暴露的）：
    * emcc 检测按 ';' 切 PATH → Linux/macOS 上永远 false，wasm 被静默跳过，
      构建出的 Web 包没有 fs_ui.js。改成按 host 选 ';' / ':'。
    * wasm target 只 set_plat 不 set_arch，--arrm64 会漏进 wasm 平台
      （wasm 只有 wasm32/wasm64）→ arm64 的 CI job 直接配置失败。补 set_arch("wasm32")。
    * mbedtls 此前硬编码 3rdparty/mbedtls-3.6.4/build/*.a（本地 cmake 产物），
      CI 没有。改为：有这个树就按路径链；没有就 add_requires("mbedtls 3.6.7")，
      且此时**不能**把 3.6.4 的头文件放进 include path（否则头是 3.6.4、库是 3.6.7）。
    * -std=c++14 会定义 __STRICT_ANSI__，glibc 下 popen/mkstemp/nanosleep 不声明。
      非 Windows 加 _DEFAULT_SOURCE / _DARWIN_C_SOURCE；并补 -pthread、-ldl。
    * webview 的 Linux 后端要 gtk+-3.0 + webkit2gtk-4.1，用 find_package("pkgconfig::…")
      取结构化 links/linkdirs，别手工 split pkg-config 输出；macOS 只需
      add_frameworks("WebKit") + dl（webview.cc 是纯 C++ 走 objc_msgSend，不用 .mm）。
    * Windows 的 compat-mingw / mswebview2 头文件目录只在 is_plat("windows") 时加。
    * set_policy("build.across_targets_in_parallel", false) 在 xmake 3.x 已废弃，
      改 build.fence（否则每次构建都刷警告）。
  - 依赖脚本统一成一份 Python（scripts/fetch_3rdparty.py），.sh/.bat 只是壳：
    curl+unzip+tar 在干净的 Windows runner 上不齐，urllib+zipfile+tarfile 到处都有。
    幂等（已解压就跳过），支持 PROXY / SKIP_WEBVIEW / WHALEUI_DIR。
  - 打包脚本 scripts/package.py：每个平台每个变体一个包
    flashsight-<version>-<platform>-<variant>.zip|tar.gz。Windows 上按 PE 导入表
    决定要带哪些运行时 DLL（不写死 MinGW 列表，llvm-mingw 的 libc++.dll 也能带上）；
    Windows 出 zip，其他出 tar.gz（保留可执行位）。
  - .github/workflows/build.yml：tag（v*）与 release published 触发，矩阵
    windows-x86_64(MSYS2 mingw64) / windows-arm64(llvm-mingw 交叉) / macos-arm64 /
    linux-x86_64 / linux-aarch64，每个 job 编 Web + Webview 两版并出两个包，
    最后 softprops 挂到 release（tag 推送时建 draft）。WhaleUI 不在 CI 里——
    它需要 WhaleUI 仓库与其引擎构建产物，本地用 build.bat whaleui。
  - 实测：本机 web/webview 两版重新编译通过；打出的两个 zip 解压后直接运行，
    Web 版 200 提供 index/wasm（1,592,654 字节）与 /api/call，Webview 版窗口正常。

<61>(SOLVED): 网络"连不通"的三个真 bug（不是网络问题）+ 多轮对话 + 定时任务。
  - 起因：界面里发消息报 "network io error"，但 curl 与同一进程里的临时请求都正常。
  - 根因 1（最致命）：httplib 的 TLS 宏只定义在 fs_core 上。ui_server.cpp 属于
    fs_ui，也 include 了 httplib.h；没带 CPPHTTPLIB_MBEDTLS_SUPPORT 编出来的那份
    头文件里 SSLClient 的实现退化成普通连接，链接器选中了它，于是所有 HTTPS 请求
    都报 "Could not establish connection"，而单独编译一段同样的请求却能成功。
    修法：把 CPPHTTPLIB_MBEDTLS_SUPPORT 提到项目级（xmake 顶层 add_defines）。
  - 根因 2：mbedtls 链了 MSVC 编的 .a。3rdparty/mbedtls-3.6.4/build 里的归档成员
    是 *.obj（MSVC），链进 MinGW 程序后两套 CRT 混用，请求完成、ClientImpl 析构
    时在 RtlFreeHeap 里 SIGSEGV（gdb 抓到）。修法：mbedtls 一律用 mbedtls_src
    target 从源码编（同一工具链），不再用预编译树。
  - 根因 3：provider 路由只取第一个启用的连接。配了 Anthropic + DeepSeek 时，
    "deepseek-chat" 被发到 api.anthropic.com，回 403。修法：先按"哪个 provider
    的模型表里有这个 model"匹配，认不出再回退第一个启用的。
  - 多轮对话其实是假的：run_turn 只发 [system, 当前 user]，HistoryBuilder 根本没
    被调用；而且 persist_turn 从未被调用，会话文件里从来没有 turn。两者都接上
    （AgentLoop::load_history / persist_turn，Host 注入），现在"我叫 Ada"下一轮能记住。
  - 中断后无法再发消息：AgentLoop::send 用 state_ != kIdle 判断忙，而失败后状态
    停在 kTurnDone（其实是空闲），于是后续每条消息都进引导队列永不发送。
    改为 kIdle 与 kTurnDone 都算空闲。
  - 换模型不生效：loop 只在创建时读一次模型。新增 set_model，并把会话模型从
    sessionSettings 传进 AgentHost::send。
  - 定时任务：WakeScheduler 早就写好，但 (a) 没有任何接口能创建定时唤醒，
    (b) on_timer_tick 从未被调用。补 session.schedule / session.pendingWakes，
    并让终端轮询线程每 60ms 调一次 on_timer_tick。UI 在输入框上方（与中断条
    同一位置）显示倒计时与取消，自动模式下工具条多一个"定时"按钮。
  - 输入框 placeholder 跟着 Enter 设置走（Ctrl+Enter 模式下不再说"Enter 发送"）。
  - 调试开关：FS_NET_DEBUG=1 打印每条请求的 host/path/代理/TLS/结果；
    map_httplib_error 现在带上 httplib 的原始错误文本，不再一律 "network io error"。
  - 验证：web 变体重编通过；268 用例 2672 断言全过；打包后的 exe 直接运行能提供
    index/wasm/API；对话连续两轮且第二轮记得第一轮内容；定时唤醒 2 秒后触发
    wake.fired。

<62>(SOLVED): 重新打开会话看不到自己的输入 + 全局右键菜单。
  - 用户历史不显示：后端返回正常（8 轮都在），是 UI 的 turn_to_message 只读
    `text` / `streamSummary`。user turn 把输入存在 `promptRaw` 里，于是每条用户
    消息都渲染成空白——答案都在、问题全没了。改为依次回退
    text → promptRaw → streamSummary。
  - 右键：浏览器原生菜单是**文档级默认行为**，只在节点上绑 contextmenu 拦不住，
    没绑定的地方照样弹「后退/重新加载/检查」。两个 DOM 适配器启动时装一个
    document 级监听：INPUT/TEXTAREA/contentEditable 放行（剪切复制粘贴是浏览器
    能力，应用做不了），其余 preventDefault。
  - 应用菜单：AppState::ctx_* + overlay 层 fixed 定位，坐标来自指针。适配器把
    contextmenu 的事件值从"元素文本"改成 "x\ty" 视口坐标（三个后端都改了），
    否则菜单没有位置可开。
  - 菜单项按对象给，只留能用的：消息=复制/分叉/回滚/忘记；标签页=重命名/关闭；
    会话行=打开/重命名/删除；输入区=清空/复制输入内容。Esc 与点空白处关闭。
  - 顺手把 placeholder 跟着 Enter 设置走（上一批遗留）：Ctrl+Enter 模式下显示
    "Ctrl+Enter 发送，Enter 换行"，不再硬编码"Enter 发送"。
  - 浏览器实测：会话 s_dec6176ec0d4 的 4 条用户消息全部显示；右键消息出
    "复制/从这里分叉/回滚到这里/忘记这一轮"；右键会话行出"打开/重命名/删除会话"；
    空白处 contextmenu 被 preventDefault，textarea 未被拦截（保留原生菜单）。

<63>(SOLVED): 真流式 + 计时 + 右键补齐 + 上下文水位 + 模型属性自动填充。
  - 流式原来是假的：fs_api 写死 `stream = false`，所以内容整段刷出。现在是真的
    SSE——NetClient 加 request_stream（httplib 的 ContentReceiver，按 read 边界
    回调），ProviderClient 用 SseReader 拼 `data:` 行，每段文本立刻 on_delta →
    AgentLoop 发 stream.delta。非流式仍支持：服务端忽略 stream 只回整段 JSON 时
    saw_sse=false，走正常解析再补发（否则回复直接消失，5 个用例抓到）。
  - UI 端两个真 bug：① delta 判断只 `role != assistant`，上一轮的答案也是
    assistant，于是新一轮文本被追加到旧消息上（两个答案粘一起）；改判
    `!streaming`。② 每条 delta 都 render 会把浏览器事件循环饿死（下一次 poll 发不
    出去，看着像"卡住"）；改为标脏 + pump 每 50ms 重绘一次。另外 poll 加在途保护、
    drain_events 每批上限 128、事件环 512→8192（流式一轮就有几百条）。
  - 计时：后端在 turn.done 里带 startedAt/endedAt（它知道请求何时发出），流式期间
    每秒刷新已用时长；结束后在 hover 那排按钮旁边常显"时长 · 结束时刻"。
  - 右键：左栏会话行没绑（只有项目卡片有）；输入框之前放行原生菜单，现在统一由应用
    菜单接管（剪切/复制/粘贴/全选，粘贴走异步剪贴板 API）。菜单外的**任何**按下都
    关菜单且不吞事件（bind_outside_click），所以右键另一处会直接换成那处的菜单——
    之前用全屏遮罩，第二次右键被吃掉，表现为"什么都没有"。
  - 上下文水位：① 流式响应默认不带 usage，加上 stream_options.include_usage，
    否则每次流式调用的 prompt tokens 都是 0（水位恒 -1）；② 用户只改过 enabled 的
    模型覆盖了 API 的 context_len，resolve() 改为合并而非覆盖；③ 取回的模型列表落盘
    （provider.apiModels），重启后 ctx 不再丢；④ 百分比最低显示 1%，旁边常显数字
    （1M 窗口下几千 token 整除成 0，看起来像没算）。
  - 模型属性自动填充：一次"获取模型列表"就补齐 name / context_len / max_output /
    多模态（input_modalities）/ 思考档位（effort.supported_levels）/ 工具与结构化
    输出能力，用户不必手填。
  - 浏览器实测：流式期间采样到字符数递增（337→959→1587→2299）、实时计时
    1.0s→2.0s→4.0s、贴底跟随正常；右键消息/标签页/左栏会话行/输入框各自的菜单
    都对，且第二次右键会切换菜单；输入框菜单出"剪切/复制/粘贴/全选/清空输入"；
    水位显示 1%。268 用例 2701 断言全过。

<64>(SOLVED): 流式"像是一次性生成完再喂"——根因是浏览器定时器节流。
  - 上一轮虽然做了真 SSE 后端（ProviderClient 解 SSE、AgentLoop 边收边发），但前端
    还是**轮询**取事件。实测：页面里 `setInterval(120ms)` 的真实间隔是 1031ms——
    浏览器把被遮挡/后台页面的定时器压到 ~1Hz。而模型每秒产生约 150 条 delta，
    每次 poll 最多取 128 条，于是前端永远追不上，等生成结束才开始补完。
    这也解释了为什么"后端事件时间戳看着是流式的、界面却像一次性刷出"。
  - 修法：服务端加 `GET /api/stream`（SSE，chunked + condition_variable 唤醒），
    前端改用 `EventSource`；`poll()` 只确保连接打开，不再拉取。
  - 重绘也改成数据驱动：delta 到达时直接 render（SSE 帧是普通任务，不受定时器
    节流），25ms 下限防连发；不再依赖 setInterval 刷帧。计时同样在 delta 里盖章。
  - 验证（浏览器 MutationObserver 采样）：一次 250 词回复产生 47 次重绘，字符数
    4→46→93→142→206→…→1125 平滑增长，实时计时 0.0s→1.6s；结束后常显
    "2.7s · 09:19"，操作按钮仍 hover 才出现。
  - 教训：只要 UI 的刷新节奏由定时器驱动，就必须先确认这个定时器没被浏览器节流。

<65>(SOLVED): 模型可用性校验 + Web 服务设置（远程+密码）+ 密码遮罩/鉴权。
  - 会话记住的模型可能失效（被禁用/供应商被删）：打开会话时核对 model.allEnabled，
    不在列表就清空模型框、按钮标警告、**禁用发送**并提示；send_message 里有同一道
    闸。无后端时跳过（UI 测试/纯预览的演示路径）。真发出去只会失败在 provider 层，
    错误信息里根本不含"模型不存在"。
  - 设置-权限-Web 服务：监听地址（仅本机 / 局域网远程）、端口、访问密码，改动实时
    生效。httplib 不能在 listen 后换绑定地址，只能 stop+start。
  - **重启不能在被服务的那条请求线程上做**：stop() join 监听线程，监听线程退出又
    join 线程池，而当前请求就在池里 → 死锁（浏览器看到请求挂住）。改成 detached
    线程 + 延迟 150ms 让响应先写回。stop() 还会摘掉事件监听器，重启前要重新注册。
  - 鉴权只约束远程：回环始终免密（桌面版自己就通过这个服务器说话）。/api/auth 探测、
    /api/login 换 token、之后 /api/* 带 Bearer。**页面外壳必须公开**——它不含数据，
    且必须先加载出来才能显示密码框；一开始把 `/` 也拦了，远程拿到的是 401 JSON。
  - 密码遮罩是 index.html 里的纯 HTML/JS（wasm 挂载前就要能拦住）。模块可能在遮罩
    期间就加载完，那时 onRuntimeInitialized 会跳过启动 → 登录成功后必须由 startApp()
    补启动，否则登录成功但界面空白。
  - 顺带修：`fs_ui` 没把 web_assets 声明为输入，改 index.html/style.css 不会触发
    重新打包，内嵌资源一直是旧的（这次改 index.html 完全没生效才发现）。
  - 实测：远程访问出密码框、错密码提示且保持遮罩、对密码关遮罩并挂载（3 个项目卡
    渲染出来）；无 token 的 /api/call 回 401、带 token 回 200；/ 与 style.css 公开；
    设置切 127.0.0.1 后局域网连不上、切回 0.0.0.0 又能连。269 用例 2707 断言全过。

<66>(SOLVED): 三种访问方式是并列的 + 端口修改真正生效。
  - 用户指出：本地服务只是和 webview、WhaleUI 并列的访问方式，有原生界面就不该再起
    服务。上一版让桌面版也起服务器，结果是"两个界面、两个端口"的困惑。
    改：只有 Web 版启动内嵌服务（那里服务就是 UI），Webview / WhaleUI 只开窗口。
  - 端口"没生效"的真因：`text_input` 的 on_input 每敲一个字符就 `set_setting`，
    于是"1"→"18"→"189"… 逐位重绑；每次重绑都关掉还在传下一个按键的那条连接，
    最后一次可能落在没人指定的端口上。改成**只在 Enter 提交**，输入过程中只更新
    本地 draft（否则重渲染会用保存值把正在输入的内容抹掉）。
  - 换端口后页面必然失联（Web 版的 UI 就是从这台服务器加载的，无法跟着换源）。
    重绑前先通过 SSE 推 `server.moved`，页面显示"服务已更换地址"卡片 + 新地址链接。
  - `restart()` 现在是异步的（detached 线程 + 400ms 让响应和 server.moved 先送达），
    所以状态查询要能识别"正在重绑"，否则设置页读到的是旧端口。加 `rebinding` 标志
    并延迟重读一次。
  - 实测：webview 版启动后端口 18997 完全不通（无服务）；Web 版改端口 56566→18777
    →18788 每次都真的重新监听，日志逐条打印；旧页面收到"服务已更换地址"并给出正确
    的新链接；新地址打开后 3 个项目卡正常、SSE readyState=1。269 用例全过。

<67>(SOLVED): 重绑不换端口 + 换端口时页面自动跳转。
  - 用户指出：重启（改密码/改地址）不该把端口换掉——刚释放的端口马上就能再绑，不该
    当作"不可用"。真因是重绑走了 `port = 0` 那条路（0 = 启动时自动选），于是每次重绑
    都重新随机。现在只有明确写了不同端口才换，否则沿用当前端口。
  - 重绑顺序改成**先绑新端口、再关旧监听**。原来先 stop 再 start，中间有一段没有任何
    监听的窗口，页面轮询正好落在那里就失败；先绑也顺带验证了新端口可用，绑不上就保留
    原监听并把错误显示在设置页。
  - 路由注册抽成 `configure(Server&)`，重绑对新实例重放（httplib 的 Server 不能改绑定
    地址，必须换实例）。
  - 页面自动跳转：`server.moved` 只带**端口**，URL 由页面用自己的 hostname 拼（之前发
    绝对地址，远程客户端会被送到它自己的 127.0.0.1；而且用的是配置里的 port，自动模式
    下是 0，于是跳到了 `:0`）。收到后先 `no-cors` 探测新端口，通了才 replace —— 立即
    跳会落在浏览器错误页。探测失败 6s 才出"服务已更换端口"卡片；SSE readyState=2 时
    也提示，避免页面无声死掉。
  - 设置页的 "Web 服务" 只在 Web 版显示（`backend_name() == "wasm"`）：桌面版没有服务。
  - 实测：改密码/改地址后端口保持不变（53999 → 53999）；改端口 53888→53999 后旧页面
    自动跳到新地址；绑到被占用端口时保留原监听。269 用例 2707 断言全过。

<68>(SOLVED): Web 服务改端口/改地址真的生效了（根因是 SSE 把 stop() 卡死）。
  - 用户报告："输入端口没有反应"、"改本地/局域网把本地改成了 ::65535"、
    "0.0.0.0 没有服务"。用 curl 直接打 /api/call 验证：改 host、改 port 在 HTTP
    层全都成功——所以问题不在设置写入，而在重绑本身。
  - **真正的根因**：页面永远挂着一条 `/api/stream`（SSE）。SSE 的 chunked 处理器
    不会自己结束，它一直在 `cv.wait_for` 等下一个事件；而 httplib 的 `stop()` 会
    join 监听线程，监听线程退出时 join 线程池，这个 SSE 处理器正占着池里一个线程。
    于是 `stop()` 永远阻塞 → 重绑线程卡死 → 旧监听一直没关、新监听也没起来 =
    "改端口没反应 / 0.0.0.0 没有服务"。HTTP 层单独测（不挂 SSE）时全都正常，就是
    这个原因。
  - 修法：加 `stopping` 标志。`stop()` 先置位并 `notify_all()`；SSE 处理器每次醒来
    先看这个标志，置位就 `return false` 结束这个请求（chunked provider 返回 false
    会让 httplib 以 Canceled 退出循环），线程池才能 join 成功。重绑里换上新实例后
    再清掉标志（重绑不走 `start()`，得手动清）。同时把 SSE 的 keep-alive 等待从
    15s 降到 500ms，让 stop() 最坏也就等半秒。
  - 端口框现在 **Enter 或失焦**都提交（`text_input` 新增 on_blur），提示文案改成
    "回车或点到别处生效"——之前只有 Enter 生效，点了别处就当没改过。
  - 端口输入改成**校验**而不是静默钳位：非数字或超出 0-65535 一律拒绝并 toast
    提示，不再 `p > 65535 → 65535`。配置里那个 65535 就是钳位留下的假端口。
  - 设置页显示了真实的局域网 IP（`UiServer::lan_ip()`：开一个未连接的 UDP socket
    connect 到 8.8.8.8、读 getsockname，跨平台且自动跳过 down/虚拟网卡），不再是
    没法照抄的 `<本机 IP>` 占位符。状态刷新改成 rebinding 时轮询到落定（最多 20
    次），不再只延迟重读一次。
  - 实测：页面挂着 SSE 时改 host/port 都在 10ms 内返回且监听真的搬到新地址
    （0.0.0.0:8850）；SSE 在重绑时被服务端正常关闭（EventSource 会自动重连）。
    270 用例 2710 断言全过；web / webview 两个变体都编译通过。

<69>(SOLVED): 改端口/切地址时闪退 + 页面失联 + 端口"自己变了"。
  - 用户报告：改端口后本地也变了，后面什么操作都做不了；从"Web 服务"切到本地、
    再改端口，程序直接闪退且没有报错。用户猜是 join 监听的处理有问题——判断对了。
  - **闪退根因**：`restart()` 每次调用都 `std::thread(...).detach()` 一个新线程。
    连续两次设置（切地址、再改端口）就有两个线程同时进 `stop()`；第二个线程对
    已经 join 过的 `std::thread` 再次 `join()` 会抛 `std::system_error`，而它在
    detached 线程里没人捕获 → `std::terminate`，进程无声消失。**改成单个常驻
    worker 线程**：`restart()` 只把最新的目标设置放进槽位并唤醒，合并突发的多次
    设置（表单场景就是"最后一次生效"）。worker 在 `~UiServer` 里置 quit 并 join。
  - **页面失联根因**：`server.moved` 在 `restart()` 里就进了事件环，但 `do_rebind`
    随后是「先 stop 旧监听、再起新监听」。中间那段时间旧页面已经连不上、新端口
    还没起来，页面探测失败就停在死页面上——用户看到的"什么操作都做不了"。
    改成**新监听先 accept，再退役旧监听**：换入新实例、起 listen、等 `is_running`，
    然后才给旧实例置 stop 标志并 join。端口变化时旧 socket 再多活 1.2s，给页面
    完成探测 + `location.replace` 的时间。
  - **停止标志必须按"代"区分**：原来 `Impl::stopping` 是一个共享的 atomic。新旧
    监听短暂并存时，旧监听退役会把标志置位，新监听的 SSE 也跟着被杀。改成每次
    `start()`/重绑都新建一个 `shared_ptr<atomic<bool>>`，SSE 处理器捕获自己那一代
    的 flag。
  - **listen 线程不能捕获 `this`**：`std::thread([this]{ impl_->svr->listen... })`
    在线程真正跑起来时读的是**当前**的 `impl_->svr`，重绑换过实例后就会去 listen
    新实例（而它已经有自己的 listen 线程）。改成按值捕获 `httplib::Server*`。
  - **`--port` 与配置不同步导致"端口自己变了"**：启动时 `--port 8930` 只用于本次
    `server.start()`，配置里仍写着旧端口；之后任意一次改地址都会
    `apply_server_settings()` 重新读配置，把端口悄悄改回旧值。现在 `--port` 会写回
    `server.port`（`apply_server_settings` 在服务未运行时直接返回，避免启动前误重绑）。
  - **`/api/conn-lost` 页面兜底**：连接彻底断开时不再只给一个"重新加载"，而是提供
    端口输入框（预填当前端口）+ "打开新端口" + "重试当前地址"。
  - 实测：`--port 8930` 启动后依次 切局域网 → 切本地 → 改端口 8931，进程存活、
    端口正确；10 次快速 host 切换全部 200 无崩溃；页面内改端口 8931→8932 后标签页
    自动跳到新地址、SSE readyState=1、界面正常渲染。270 用例 2710 断言全过，
    web / webview 两个变体都编译通过。

<70>(SOLVED): 变体构建全在 xmake 里 + webview 资源没嵌入 + tool call 没做。
  - 用户指出三件事：① 自己编译时 webview 资源没嵌入；② 选 WhaleUI 却打包成 Web；
    ③ 每次切变体都要全量重编（"把 main 提出来只需要重编一个文件才对"）；④ tool
    call 完全没做。并且明确否掉了外部脚本路线："你不要做 build.bat，明明能在
    xmake 里面完成非要外部搞这些"。
  - **删掉 `build.bat`**。三个变体改成 xmake 的一个单值选项
    `--variant=web|webview|whaleui`。两个布尔开关（`--webview` / `--whaleui`）
    的毛病是它们会一起留在 `.xmake` 缓存里：`xmake f --whaleui=y` 不会清掉
    `--webview`，于是 `variant` 退化成 web —— 这就是"选 WhaleUI 出来 Web 包"。
    单值选项不可能自相矛盾。
  - **产物名带变体**：`flashsight-web[.exe]` / `-webview` / `-whaleui`，同目录
    共存，先编一个再编另一个不会覆盖。`scripts/package.py` 只接受对应变体的名字，
    找不到就报错并提示该编哪个变体，**不再退化成"随便找个 flashsight*"**——正是
    那个 fallback 让错的二进制进了发布包。
  - **切变体只重编 3 个文件**：变体宏不再项目级 `add_defines`（那会进入每个编译
    单元的命令行，改一次就全量重编）。现在拆成 `fs_ui`（共享 UI，无变体宏）+
    `fs_ui_host`（选中变体的两个后端文件，有变体宏）+ `flashsight`（main.cpp，
    有变体宏）。实测 `web ↔ webview` 只重编 `ui_server.cpp` + 2 个后端 +
    `main.cpp`，约 7 秒。
  - **webview 资源没嵌入的真因**：资源头以前写进 `src/ui/ui_assets_gen.hpp`，
    所有变体共用一个文件名，后编的变体覆盖前一个的 pack，桌面版就可能拿到 Web
    版的包（里面没有 `index.html` 的桌面形态）。现在生成头在 `build/gen/`，
    目录跨变体固定（否则 include 路径变化同样会让整个 `fs_ui` 重编），并且只在
    内容真的变化时才写盘（否则每次 build 都刷新 mtime，`ui_server.cpp` 白重编）。
  - **链接顺序**：`fs_core` 现在由 `fs_ui` 自己 `add_deps`，`mbedtls_src` 由
    `fs_core` 自己 `add_deps`。只在 exe 上并列声明三个依赖时，xmake 会把独立的
    依赖按名字排序，`fs_core` 跑到 `fs_ui` 前面 → `fs::highlight::*` 全未定义；
    mbedtls 同理。依赖边决定链接顺序，不是写在哪一行的问题。
  - **tool call 全链路**（之前只有一行 `tool.update {name, ok}`）：
    * `execute_tool` 先发 `tool.start {name, args}`，UI 立刻出现一行"运行中…"；
      工具跑完再发 `tool.update {name, ok, summary, detail}`，**原地补全同一行**
      （旧实现每次新建一个块，于是每个调用显示成"运行中"+"ok"两行）。
    * `ToolBlock` 加 `running`，未完成时显示转圈而不是对勾（还没结论就不该打勾）。
    * 落库的 assistant turn 现在存 `executed_calls_`（真正执行过的调用，含 args /
      summary / detail），不再只存模型"想调"的 `tool_calls`。重开会话时
      `turn_to_message` 优先读 `detail`，所以历史里的工具块也有内容可展开。
    * 工具结果回填时补上 `id`（模型的 tool_call id）。没有它，provider 无法把
      结果对回调用。
    * 新增两个用例：`loop_tool_call_events_and_persist`（事件 + 落库）、
      `uiapp_tool_call_start_and_complete`（start→update 原地补全、失败标红、
      detail 保留）。
  - 实测：三个变体都编译通过；资源断言脚本确认 `flashsight-web.exe` 里有
    `#fs-root` + `fs_ui.wasm` + 样式，`flashsight-webview.exe` 里有 `#fs-root` +
    样式且**没有** wasm（正确）；三个包分别产出，whaleui 包带上 `web/` 资源目录
    （WhaleUI 运行时从磁盘读 CSS，不打进 exe）。272 用例 2735 断言全过。

<71>(SOLVED): GitHub Actions 重写（变体选择、资源断言、可选 WhaleUI job）。
  - 上一批只改了本地构建，workflow 里还是 `--webview=y` / `build/web` 那套，等于
    没做。这次补齐：
  - **构建参数**改成 `--variant=web|webview`，两个变体在同一个 job 里先后编译
    （同一输出目录、切变体只重编 3 个文件，分成两个 job 会把整个项目编两遍）。
  - **可选变体**：`workflow_dispatch` 加 `variant` 输入（all/web/webview），
    迭代时只编一个。
  - **资源断言**（关键）：二进制里必须真的有 `#fs-root`、样式、以及 Web 版的
    `fs_ui.wasm`；webview 版**不能**带 wasm（带了说明用错了变体的 pack）。查找按
    `build/<plat>/<arch>/release` + 平台后缀，所以 macOS/Linux 也适用——上一版
    写死了 `windows/x64/release` 和 `.exe`。
  - **包数量断言**跟着变体选择走（之前固定要求 2 个包，单选变体时会误报）。
  - **WhaleUI 独立可选 job**：它要 clone WhaleUI、先用它自己的 xmake 编
    `libwhaleui-full`、再装 lexbor/utf8proc/SDL3/SDL3_ttf/SDL3_image 这些 xrepo
    依赖，是另一个仓库和更长的构建，所以默认跳过，用仓库变量
    `ENABLE_WHALEUI=true` 打开（`WHALEUI_REPO` 可换 fork）。`libwhaleui-full.a`
    的路径用 `find` 定位而不是写死布局；`--whaleui_dir` 也提成 xmake 选项
    （之前硬编码 `C:/aaa/WhaleUI`）。release job 用 `always()` + result 检查，
    WhaleUI 跳过时不挡发布，跑了就等它并一起挂包。
  - 顺带修掉 workflow 里过期的注释（mbedtls 早就是源码编译，不再是 xmake 包）。
  - 实测：`python -c "yaml.safe_load(...)"` 解析通过，jobs = prepare/build/
    whaleui/release，release needs 正确；把 CI 的资源断言脚本在本地跑了一遍
    （`build/windows/x64/release` 下两个 exe 全部通过）；272 用例 2735 断言全过。


<72>(SOLVED): Agent 上下文重做（三层上下文 + 中性消息 + 三形态适配）。
  - **根因**：`AgentHost::loop_for` 从未给 `AgentLoop` 填 `history.tools / env /
    system_prefix`。模型收到的是 `tools: []` 和空系统提示——"agent core 太简单"的
    真实原因不是提示词写得少，而是**根本没有提示词**（`HistoryBuilder` 只用
    `system_prefix` 拼，而它一直是空串）。上下文设计见 `doc-internal/agent-context.md`。
  - **三层**：
    1. 稳定前缀（system，逐字节稳定）：身份/工作方式/规划与工作流建议/工具索引/
       skills 与 MCP/环境/项目约定/长期偏好/思考语言。
    2. 对话（中性消息数组）：`user` / `assistant(toolCalls)` / `tool(result)`。
    3. 每轮状态块（追加在**最新一条用户消息**里）：时间/规划/清单/子代理/水位。
    易变字段不进前缀，否则前缀每轮都变、前缀缓存全废；状态块包在 `<runtime>` 里，
    落库存原文（`promptRaw`），`unwrap_user_text` 回读。
  - **规划与工作流显式建议**（用户点名要求的那段）：todo 用于"3 步以上或改多个文件"
    的一次性任务；plan 是左侧规划栏、未闭合是自动模式继续的依据；子代理的判断标准
    是**上下文成本**（要读很多文件才得出结论、而你只要结论）；工作流只在"同一条流水线
    要反复跑 / 每步要单独重试跳过"时用。每块都写"什么时候**不用**"。
  - **同时补工具**：`plan_update/get`、`subagent_spawn/list/cancel/steer`、
    `workflow_list/start`（`src/tools/orchestration_tools.*`）。此前 PlanStore /
    SubagentManager / WorkflowStore 在工具表里**一个入口都没有**，提示词等于描述
    模型没有的手。
  - **中性格式 + `provider::prompt::adapt`**：旧实现把 Anthropic 的
    `{type:"tool_result"}` 塞进 user 消息发给所有端点，`[OI]` 端点忽略它 →
    模型看不到结果 → 无限重发同一调用（直到 20 次上限）。现在按
    `[OI]`（`role:"tool"` + `tool_call_id`）/ Anthropic（`tool_use`/`tool_result`
    blocks + 顶层 `system`）/ Responses（`function_call_output`）分别渲染；
    Anthropic 额外修"相邻同角色合并""首条必须是 user"。
  - **整组调用**：一条回复里多个 toolCall 逐个执行，每个结果单独一条 `tool` 消息
    （带 call id）。审批门按**整组**保存（`gate_messages_/gate_calls_/gate_index_`），
    批准后继续执行剩余调用——旧实现只记一个 pending，组里其余调用直接丢掉。
    拒绝时把 `permission-denied` 回填（不静默）。参数 JSON 解析失败**不执行**
    （否则 `write_file` 的坏参数会变成"清空文件"）。
  - **边界**：单轮往返 60、连续相同调用 3、自动续跑 12；触发就结束本轮并在回答里
    注明原因（不再返回错误让 UI 以为 send 失败）。自动续跑前把模型上一条回答放进
    历史，否则看起来像"用户凭空说继续"。
  - **历史**：预算从**最新往回**累加（旧实现正序累加 + 一超预算就 `break`，把最新的
    对话全丢了）；assistant 消息后紧跟它的 tool 结果；折叠摘要带 `prior_summary` 与
    `keyPoints`；工具正文按字符边界截到 8000。
  - **子代理真正执行**：`AgentHost::run_subagent` 起独立 `AgentLoop`——不读父会话历史、
    不落库、只读预置代理只拿只读工具、权限不超过父；worker 线程跑完
    `complete_with_summary` + `subagent.done`；宿主析构 join 所有线程（线程捕获 this）。
  - **UTF-8 坑**（花了最久）：`find_first_of("。.\n")` 匹配的是**字节集合**，`。` 是
    `E3 80 82`，其中 `0x80/0x82` 也是别的汉字的续字节 → 从汉字中间切开 → 非法
    UTF-8 → `json::dump()` 抛 `type_error 316`，整轮崩（`m3_manual_e2e_persist` 就是
    这么挂的）。同理 `substr(0, 4000)`。新增 `common/fs_utf8`（`truncate` 只切字符
    边界、`sanitize` 兜底、`valid` 自检），所有截断改走它；多字节分隔符一律 `find`。
  - 新增 25 个用例：`tests/test_context.cpp`（前缀稳定性、规划/工作流建议存在、
    runtime 不污染前缀、三形态适配、结构修复、参数归一化、历史预算/遗忘/keyPoints）、
    `tests/test_loop_flow.cpp`（整组调用、审批中断续跑、拒绝回填、坏参数不执行、
    重复熔断、自动续跑、宿主接线真的带工具表和非空系统提示）。
  - 实测：297 用例 2891 断言全过；`--variant=web` 与 `--variant=webview` 都编译通过。

<73>(SOLVED): 水位驱动压缩 + edit_file 协议 + 用量口径 + 按步骤派子代理。
  - 用户反馈四条：① 压缩应该看水位（设置里有阈值），不是固定预算；② 侧栏用量
    只给相对水位和输出 token，缺缓存命中、单轮/总成本、钱/额度/未知三态；
    ③ 子代理应该拆解单轮任务、每步单独派 step 子代理，工作过程可显示但不进历史；
    ④ 文件工具应该是 edit_file（行号替换 + 哈希），不是 diffWrite 文本替换；
    另外还要求确认"模型记忆对齐（哈希 + 二次验证）"和"read 防大文件"。
  - **压缩改成水位驱动**：`HistoryBuilder::should_compress()` 是独立可测的决策函数，
    三种触发——水位（`history.compressAtPct` 默认 80，读上一次请求的 prompt tokens /
    模型窗口）、预算（`history.tokenBudget` 默认 32000，窗口未知时兜底）、强制
    （用户点压缩）。**关键修复**：旧实现只是把预算调小，短会话仍然放得下 →
    "点了压缩什么都没发生"。现在决定压缩就必然保留 `keepTurns` 条并折叠其余。
  - **水位跨重启有效**：水位从用量日志读回（`usage.session.lastIn`），不是只存在
    内存里；`deps.last_prompt_tokens` 注入宿主，重开会话第一轮就能正确判断。
  - **edit_file 协议**（`edit_file`，移除 `file.diffWrite`）：读返回整文件 `hash`
    （xxh64 前 12 位），编辑带 `hash` + 每段 `expect`。两道校验各防一种错：
    hash 不符 = 文件被改过（返回 `currentHash` + `stale`）；expect 不符 = 行号对但
    内容不是模型以为的（返回 `actual`）。多段编辑按原始行号解释、从下往上应用；
    区间重叠拒绝；行号越界拒绝（不静默追加）；`newText` 空 = 删行。
  - **行尾与末尾换行**：`split_text` 显式记录 `final_newline`。测试抓到真 bug——
    旧实现每次编辑都会吃掉文件末尾的换行（POSIX 违规 + 整文件 diff）。CRLF 文件
    编辑后仍是 CRLF；插入的多行按文件自己的 EOL 拼接。
  - **read 守卫**：>32MB 拒绝、>1MB 需显式 offset/limit、单行 >4000 字符截断并标记、
    前 4KB 含 NUL 判二进制。`find_files` 的 grep 也跳过超大文件。
  - **用量口径**：`UsageSummary` 加 `cache_hit_ratio`（分母只算**上报过 cache**的行，
    未上报 = -1 而不是 0%）、`cost_kind_by_provider`（一个会话可同时有付费与套餐
    供应商，加在一起是错的）、`recent[]` 最近 50 行（UI 据此算"本轮"）。
    侧栏显示：水位百分比 + 绝对值、缓存命中率 + 命中 token 数、本轮 tokens/成本、
    会话累计成本、调用次数；超阈值直接给"压缩上下文"按钮。设置页补阈值档位、
    保留轮数、token 上限、"立即压缩"，并把键名从不存在的 `history.compressPct`
    统一成 `history.compressAtPct`。
  - **按步骤派子代理**：前缀的规划节明确写"清单建好后逐项 subagent_spawn
    （kind=complete-step、step=标题、todoId=id）"，并写依赖顺序。子代理上下文加
    `subagent_step`："只做这一项，做不了说明原因，不要扩大范围"——不再要求它
    重新规划整个任务。`subagent_steps_` 记录 step↔todo 映射，完成时自动
    `todo_check`（进度条不会和现实漂移）。
  - **上下文隔离**：子代理的 `stream.delta` / `tool.*` 事件现在带
    `sid=父会话` + `subagentId` + `fromSubagent`：主界面能显示"正在做什么"，
    但这些内容**不进 full.json、不进父会话 messages**。这是"工作过程可显示但不
    进入历史"的实现。
  - **unattended 模式**：子代理遇到需要批准的动作直接拒绝并回填
    `howToProceed`，不会挂在 `waiting` 等一个永远没人按的按钮。
  - 新增 `src/common/fs_hash.*`（xxh64，无依赖，附已知向量测试）、
    `tests/test_agent_v2.cpp`（19 个用例）。总计 318 用例 3008 断言全过；
    web / webview 两个变体编译通过。
  - **踩坑**：用 PowerShell 的 `Get-Content`/`Set-Content` 批量改 `.cpp` 会把 UTF-8
    中文按 ANSI 读写、整文件乱码（且 `-replace` 会把 `\n` 吞进注释）。已
    `git checkout` 回滚并改用 Edit 工具。以后批量替换一律走 Edit/脚本文件，
    不要用 PowerShell 文本管道改源码。

<74>(SOLVED): "任务已中断 http 400" 的两个真根因（工具名非法 + 错误体被丢）。
  - 用户报告：接上真 provider 后每轮都失败，UI 只显示"任务已中断 http 400"。
  - **根因一：工具名带点号**。OpenAI 与 Anthropic 都要求工具名匹配
    `^[a-zA-Z0-9_-]{1,64}$`。上一轮我把工具表真正发给了模型（之前根本没发），
    于是 `file.read` / `plan.update` 这类点号名字让**每个请求**在到达模型前就被
    400 拒绝。全部改成下划线风格：`read_file` / `write_file` / `edit_file` /
    `list_dir` / `find_files` / `remove_file` / `terminal_exec` / `fetch_url` /
    `todo_add` / `plan_update` / `subagent_spawn` / `load_skill` …（共 37 个）。
  - **两层防护**：`ToolRegistry::register_tool` 现在调用 `wire_safe_tool_name()`
    规范化（`.`/`/` → `_`、超长截断），并把 `ToolDef.name` 同步成规范名——
    注册表键 / schema / 模型回调三者永远一致；以后新增或导入的工具写错也不会
    再让整个请求 400。新增 `tests/test_wire_names.cpp` 遍历真实注册表断言合法性。
  - **根因二：错误体被丢掉**。`provider_client` 把非 2xx 压成 `"http 400"`，
    而端点其实回了 `tools[2].function.name: does not match pattern ...`。
    现在 `http_error_text()` 解析 `{"error":{"message":...}}`（Anthropic 同形态）、
    非 JSON 用原文、压成单行截 400 字符。这条让以后所有 provider 错误都能直接定位。
  - **注意区分**：事件名（`subagent.done`）、FsApi 路由（`plan.update`）、
    设置键（`history.compressAtPct`）不进请求体，保持点号不变。
  - **批量重命名踩的坑**：`scripts/rename_tools.py` 做纯字符串替换，把
    `subagent.steered`（事件）、`plan_update` 的 FsApi 路由、`deps.plan_update`
    也一起改了。已用 `scripts/fix_event_names.py` 反向修回，并逐条确认剩下的
    点号只出现在事件名/路由/注释里。
  - 顺带修：`file_regex` 曾出现在只读子代理的白名单里（它会写文件），已移除；
    新增 `set_subagent_tool_probe` / `wait_subagents` 测试钩子，
    用例 `read_only_agent_has_no_write_tools` 断言只读代理拿不到
    `write_file`/`edit_file`/`remove_file`/`file_regex`/`terminal_*`。
  - 端到端验证：写了个临时探针打印**真实请求体**（37 工具、三种 provider 形态），
    确认非法名 0 个、`assistant.tool_calls[0].function.name` 与
    `tool.message.tool_call_id` 正确配对、整体是合法 UTF-8。
  - 325 用例 3313 断言全过；web / webview 两个变体编译通过。
  - 详见 doc-internal/agent-context.md §2.5.1（命名表）与 §10.3（错误信息）。

<75>(SOLVED): 图片/搜索真接线 + 桌面端流式卡死（低级错误）。
  - 用户实测三条：① image 两个函数没接线（截图只测过 Win32，要求全平台）；
    ② search 也没接线；③ Webview 下对话不是流式、直接卡死。
  - **卡死根因（最严重）**：`NativeBackend` 没重写 `IUiBackend::call_async`，
    用的是接口默认实现——**同步调用**。于是桌面版每次 `session.send` 都在 UI 线程
    上跑完整个 turn（模型往返 + 所有工具 + 下一轮），窗口冻住、delta 全排队、
    什么都不流式。浏览器版走 HttpBackend 天生异步，所以从没暴露。
    修法：`call_async` 入 FIFO 队列，由**单个**工作线程执行；`FsApi` 不是线程安全
    的（持有 map），多线程会踩数据，单线程既安全又不挡 UI。结果与事件共用一条
    队列，`poll()` 在 UI 线程交付（webview 的 ticker 已经用 `webview_dispatch`
    跳到 UI 线程，所以 DOM 调用仍只在 UI 线程）。析构停线程。
  - **图片链路**：
    * 截图：`common/fs_screen` 三平台实现——Windows GDI `BitBlt`、macOS
      CoreGraphics、Linux X11 `XGetImage`；Wayland 明确报不支持（没有可移植 API）。
    * 解码：`common/fs_image` 自写 PNG 解码（stored/fixed/dynamic Huffman inflate）
      + 32 位 BMP；JPEG/GIF/WebP 不重编码、原字节放行。
    * 缩放/编码：双线性（只缩不放，长边受限）+ 自写 PNG 编码。
    * **模型能看见**：工具返回 `dataUri`，loop 把它从 JSON 里取出变成中性 `parts`
      块，adapter 渲染成 OpenAI `image_url` / Anthropic `image` base64 source。
      只返回路径的话模型根本看不到图——这是"接线"的关键一步。
    * Windows 非交互会话（锁屏/未连接 RDP/服务）BitBlt "成功"但全黑：现在检测
      全黑并报错说明原因，不把黑图喂给视觉模型。
  - **搜索链路**：`tools/search_backend` 支持 tavily/brave/searxng/custom，
    各自请求形态与响应解析；缺 key、未配置、HTTP 错误都给人话；空结果不算错。
    原来 `search_web` 把 `{search:true}` 塞进 `net_fetch`，而那个回调只读 `url`
    → 每次 "empty url"。现在有独立的 `web_search` 回调，设置页在"权限-网络"下
    可选 provider 并填 key/endpoint。
  - 新增 21 个用例（`test_vision_search.cpp` 17 + `test_native_backend.cpp` 4）：
    PNG 往返/坏数据/缩放/base64、read_image 返回 dataUri、screenshot 不再是
    not-supported、电脑控制开关、四种搜索请求形态与解析、异步不阻塞/串行执行。
  - 实测：本机截图能拿到 2048x1280 的真实位图，PNG 往返像素完全一致（用探针验证，
    探针已删）。346 用例 3419 断言全过；web / webview 编译通过。
  - 踩坑：PowerShell 批量改 .cpp 会破坏 UTF-8（上次已记）；这次改用 Python 脚本
    （显式 utf-8）做批量替换，一次性脚本用完即删。

<76>(SOLVED): 桌面端卡死重做（多线程）+ 截图改 DXGI 优先 + 图片改用 stb。
  - 用户指出三条：① Webview 的修法不靠谱（"实在不行开多线程也不是不行"）；
    ② 截图 BitBlt 是旧做法，1909+ 主流是 Modern API（Desktop Duplication），
    建议优先它、全黑时 fallback BitBlt；③ 图片建议用 stb_image + stb_image_resize2。
  - **卡死重做**：上一版用"单个工作线程串行"，能跑但一个长 turn 期间所有其他
    调用（打开面板、点停止）都得排队，仍然不对。现在改成：
    * **工作线程池**（按需增长到 4）：turn 占一个，UI 调用还有别的可用；
    * `FsApi` 非线程安全（持有 map），所以在 UI→后端边界 `UiApi::call` 取
      **一把递归锁**，130 个路由一次覆盖，以后新增的自动受保护；
    * `session.send` / `tool.invoke` **不**在这把锁里（前者整个 turn、后者可能跑
      一条终端命令），各自只锁短前奏，否则等于回到"冻住"；
    * **嵌套调用内联**：turn 回调里再调后端时，`thread_local` 标记识别后直接执行，
      排队会等自己→必然死锁（新增用例 `native_backend_nested_call_does_not_deadlock`）；
    * `AgentLoop` 的 `state_`/`suspend_requested_`/`saved_valid_`/
      `compress_requested_`/`context_limit` 改 `atomic`——UI 每帧读它们画状态点，
      原来是数据竞争。
  - **截图改 DXGI 优先**：`Desktop Duplication`（D3D11 + DXGI）读的是 DWM 合成后的
    表面，锁屏/未连接 RDP/多 GPU/HDR 下 BitBlt 返回全黑而它正常；Duplication 不可用
    （无适配器、被占用）才回落 GDI。`Capture::backend` 报告实际用了哪个。
    实测本机：Duplication 在这台机器上不可用（返回失败），自动落到 GDI 并成功
    截到 2048x1280 —— fallback 路径验证过了。
  - **图片改用 stb**：`3rdparty/stb`（三个单头，MIT/公有领域，已加进
    `scripts/fetch_3rdparty.py`）。`stb_image` 解 PNG/JPEG/GIF/BMP/TGA/PSD/HDR
    （WebP 无解码器，明确报错并给真实尺寸）；`stb_image_resize2` 做 sRGB 感知缩放
    （文字缩到 1600px 仍可读，朴素双线性做不到）；`stb_image_write` 出真压缩 PNG
    （自写的 stored-deflate 会把一张截图撑到几 MB）。解码前用 `stbi_info` 读头部，
    按 `kMaxPixels` 拦解压炸弹。
  - xmake：`3rdparty/stb` 加入 include；Windows 链 `d3d11`/`dxgi`；Linux 链 `X11`。
  - 347 用例 3421 断言全过；web / webview 编译通过。
  - 详见 current.md <76>、doc-internal/agent-context.md §10.4、thirdparty.md。

<77>(SOLVED): ask 静默失败 + 自动轮无预告/无小圆点/混进历史 + 失败轮丢用户输入。
  - 用户实测五条：① ask 不挂起、静默失败；② 自动轮没有任何预告；③ 主页没有
    "后台运行"紫色小圆点；④ 自动轮完全没有界面显示、稀里糊涂；⑤ 输入提示失败但
    后台跑起来了，回来输出在、输入没了；⑥ 冒出 "tool round limit reached (60)"。
  - **ask 静默失败（根因）**：工具自己发 `ask.prompt` 然后返回 `asked:true`，
    于是模型以为"用户已经回答了"，本轮继续跑，用户的选择从未回填。
    现在：工具只返回 `awaiting_user`，**loop 像权限门一样挂起本轮**（state=waiting），
    用户选择由 `answer_ask` 作为该次工具调用的结果回填后 `run_loop` 续跑。
    过期 askId 被拒绝（不会用旧对话框的选择去回答当前问题）。
  - **ask 界面**：原来复用权限确认框（只有"允许/拒绝"两个按钮），选项根本没显示。
    现在单独的 ask 弹窗：问题 + 选项列表（标"推荐"）+ 可选自由输入；关闭弹窗也会
    回填"(dismissed)"，不会把本轮永远挂着。
  - **自动轮预告**：`auto.next` 事件带 round/maxRounds，UI 弹 toast「自动继续（第 N
    轮）：原因」。原来这个事件 UI 根本没处理，所以"没有任何预告"。
  - **紫色小圆点**：`session_dot` 新增 auto_round 参数——有自动轮时走 background
    分支（紫）；`session.list` 也回 `autoRound`，主页/项目卡片不用打开标签页就能看到。
    原来自动轮既不是 running 也不是 terminal，所以显示成"空闲"。
  - **自动轮混进历史**：自动轮的 nudge 文本被当成用户输入存成 user turn，重载后
    渲染成用户气泡、和上一轮粘在一起。现在存档带 `autoRound` + `system:true`，
    `turn_to_message` 把它转成 system 分隔条（带左右横线 + "自动继续 · 第 N 轮"），
    加载时也不再被 `role == user/assistant` 过滤掉。
  - **失败轮丢输入**：`run_loop` 首发失败时只保存了断点、**从不落库 user turn**，
    所以重开会话只看到后来后台跑出来的回答、没有当初的提问。现在失败时先
    `persist_user_turn_only()` 再返回。
  - **"tool round limit reached (60)"**：这是我上一轮自己加的安全上限，用户没设计过。
    现在：默认值 60 → 200（真正的安全网），措辞改成"本轮工具调用达到上限，已暂停，
    可以继续"，事件从 `loop.interrupted`（会弹"失败，可继续"）改成 `loop.paused`
    （只提示，不冒充失败）。
  - 新增 6 个用例（`test_ui_flow.cpp`）：ask 挂起+回填、过期 askId 拒绝、自动轮
    带轮数预告、自动轮存档标记、失败轮仍存输入、工具上限是暂停不是中断。
  - 353 用例 3455 断言全过；web / webview 编译通过。

<78>(SOLVED): ask 面板重做（覆盖输入框/多问题/手动发送）+ SYSTEM 前缀 + round limit 自动开新轮 + 成本估算 + markdown 表格/引用/链接。
  - 用户反馈六条：① ask 弹窗效果差，分辨不出选项，应覆盖输入框区域、显式给出选项、
    手动点击发送；需要标题/问题正文/预置选项+自定义，支持一次多个提问并显示 1/x；
    ② 自动发送的消息要带 `SYSTEM:` 前缀；与用户消息放一起可以，但应是系统消息不是气泡；
    ③ round limit 有道理，但实测 1h8m/93 次工具调用，200 次并非不可达——建议 200 次后
    自动开新的一轮，并要求模型审视工作（**指明是工具自动发的通知**，否则会误导模型
    提前结束超长任务）；④ 成本统计仍无效果（DeepSeek 官方 API 有金额数据）；
    ⑤ markdown 没有引用/TIP/WARNING/表格；⑥ 链接未测，指向文件的应在侧边栏打开。
  - **ask 面板重做**：从浮层对话框改为**占据输入框区域**的 `ask-panel`——标题（含
    `1/3` 计数）+ 问题正文 + 选项行（单选圆点 + 推荐标记）+ 自定义输入 + 发送按钮。
    点选项只是**选中**，必须点"发送回答"才提交（用户明确要求手动发送，避免误点）。
    多个提问按顺序展示，"下一个"切换；一次提交所有已答项，后端收齐才续跑。
  - **多问题**：`run_tool_group` 把同一回复里的所有 ask 调用合并成一个 `ask.prompt`
    （带 `asks[]`），而不是逐条弹出；`answer_ask` 按 askId 收集答案，**全部答完**
    才把每个结果依次回填并 `run_loop`。
  - **SYSTEM 前缀**：自动续跑的 nudge 改为 `SYSTEM: ...`，存档仍是 user turn 但带
    `autoRound`+`system:true`，渲染成系统分隔条（不是气泡）。
  - **round limit 改为自动开新轮**：达到上限不再"暂停等用户"，而是结束本轮、
    发 `auto.next`、开新一轮；nudge 明确写"这是**系统自动切分**，不是用户要求停止，
    也不代表任务完成，请先审视已完成的工作再继续"。默认上限 60→200 保留作为安全网。
  - **成本**：`ModelCapabilities` 加三个单价（每百万 token：in/out/cache）。
    `ProviderClient` 按优先级取：端点回报的 `cost` > `usage.cost` > **单价×token 估算**
    （标 `estimated`）> quota > unknown。缓存字段兼容 `prompt_cache_hit_tokens`
    （DeepSeek）与 `prompt_tokens_details.cached_tokens`。UI 里 `estimated` 显示
    `≈¥x（估算）`，绝不冒充真实账单；预置表补了 deepseek/gemini 的单价。
  - **markdown**：新增 blockquote（`>`，带左侧竖线）、`---` 分隔线、**表格**
    （表头+对齐行+单元格）、`[text](url)` 链接（锚点带 `data-href` 不带真实 href，
    点击由应用决定去向）。
  - **链接打开**：新增 `link.open` 路由 + `FsApi::open_link`：http(s) 交给系统浏览器
    （ShellExecute/xdg-open，白名单协议）；项目内相对路径返回给 UI 打开**侧边栏预览**；
    `file://` 与自定义协议拒绝。两个 DOM 适配器都加了 `data-href` 的点击值提升。
  - 358 用例 3489 断言全过；web / webview 编译通过。

<79>(SOLVED): 子代理 403 + 压缩设置不生效 + MCP/Skill 混淆 + 工具结果要投影 + i18n 补齐 + 快捷键接线 + 弹窗失焦 + 滚动状态。
  - 用户反馈八条：① 子代理被 403，且 step 该显示在主会话、其他该进侧栏；② 设置-模型偏好-压缩里
    的阈值选项"没有意义"；③ MCP 有误（gsd 在 MCP 里启用但指令跑到 Skill）；④ 上下文占用太多，
    工具结果应在下次 API 调用时只给摘要（去掉无用键、紧凑 json）；⑤ placeholder / 侧栏标签说明
    大多没 i18n；⑥ 快捷键尤其是 Enter 相关"就是摆设"；⑦ 所有弹窗都不能失焦自动关闭（右键菜单、
    选择模型）；⑧ 组件状态管理没做好：切换会话不保存滚动状态。
  - **子代理 403 的真根因**：`AgentHost::send` 用 `loop->context().model` 建上下文，而 context 在
    新 loop 上是空的（`set_context` 才填）——于是 `ctx.model` 为空，`session_ctx_` 里存的就是空模型，
    子代理 spawn 时 seed 也是空 → `FsApi` 的 provider 路由"认不出模型就回退到第一个启用的连接"
    → DeepSeek 模型被发到 Anthropic 端点，403。改为读 `loop->model()`（新增访问器），并加
    `AgentLoop::model()`/`live_state()` 的注释说明为什么不能读 context。
  - **压缩设置"没有意义"**：`history.*` 阈值只在 loop 创建时读一次，改设置要重启才生效。
    `AgentHost::send` 现在每轮重读 `recentTurns/tokenBudget/compressAtPct/keepTurns` 并
    `set_history_options`（该 setter 保留 tools，避免把工具表清空）。
  - **MCP/Skill 混淆**：`mcp_detect` 探测的是 `~/.claude/skills`、`~/.claude/commands` 这些
    **Skill 目录**，把每个子目录注册成一条 MCP 条目——用户配置里 72 条 `mcp.entries` 全是
    `gsd-*` 这类 skill 目录，且和 `skills.entries` 完全重复。现在：
    * `mcp_detect` 读**服务器定义**（`mcpServers` / `mcp.servers` / `servers`），新增
      `McpRegistry::import_config_file`；
    * 新增 `skill_detect`（skill 目录探测）+ `skill.detect` 路由，Skill 页的"自动探测"
      不再调用 `mcp_detect`；
    * 条目带 `kind`（server|dir）与 `server`（command/url/args），MCP 卡片显示真实命令行；
    * **启动时迁移**：旧表里 `dir` 落在 skills 目录下的条目，导入 skill 注册表并从 MCP 表移除
      （实测把用户的 72 条 MCP 条目清成 0，skills 仍是 72 条）。
  - **工具结果投影（上下文优化）**：新增 `HistoryBuilder::project_tool_result`——按工具保留
    "能继续干活"的字段（路径/行号/hash/exitCode/todo 项/失败原因），丢掉 bulk（read_file 正文
    压到 900 字符、edit 的 before/after 只留行区间与条数、list_dir 只留名字样本、终端取 **尾部**、
    图片不留 dataUri）。老格式（只有 `detail` 文本）先尝试解析成 JSON，失败则保留截断文本，
    不会把结果整个丢掉。同一轮内（模型还要据此干活）保留原文，只做 16KB 上限。
  - **i18n 补齐**：写了三个静态审计脚本（`temp/i18n_*.ps1`）扫出 tr() 键缺 en 条目 124 条、
    只写中文没套 tr() 的可见文案 7 处。补齐后剩 1 条（头文件里的注释）。特别修了侧栏面板
    标题/说明（`side_title` 现在过 tr()）与 `kSideKinds` 的描述、Web 服务页、压缩页、快捷键页。
  - **快捷键接线**：`bind_global_key` 的值从裸键名改成带修饰符的 `"Ctrl+W"`（wasm/webview/whale
    三个适配器都改；WhaleUI 新增 document 级 keydown 监听，window 回调仅在无它时兜底，
    避免双触发）。`render()` 里按设置表匹配"关闭标签页/新建标签页"；"发送消息"含 Ctrl 时
    输入框切到 Ctrl+Enter 发送（否则尊重会话自己的设置）。快捷键页的说明文字也不再写
    "桌面端接入后生效"。
  - **弹窗失焦关闭**：`comp::modal` 的 backdrop 点击保留，另外在 shell 里对 `modal:*` 绑定
    `bind_outside_click`；**权限门的"关闭"是拒绝**（loop 正停在那里，不表态会挂住整轮），
    confirm 弹窗则只清状态。Esc 的分支顺序改为 模态 > picker > 右键菜单 > 菜单，且模态分支
    同样处理权限门拒绝。同时修了两个适配器里 `outside` 的父容器豁免——原来豁免整个
    parent（`host.contains(t)`），点 popup 的兄弟节点都不关闭，看起来"关不掉"。
  - **滚动状态**：webview 适配器 `set_scroll_top` 现在**同步回写**镜像（它的读是异步的，
    原来切走时读到的是旧值，于是保存的是旧位置）；滚动事件里也顺手更新 `hist_scroll`，
    不再只在切标签那一刻读一次。新增用例覆盖（切走再回来 offset 保持）。
  - **子代理事件分流的落地**：`complete-step` 的 stream/tool 事件进主会话，其余（research/
    explore/check-files）只进侧栏——宿主在每个事件上带 `subagentKind`，`apply_session_event`
    据此过滤。新增用例覆盖两个方向。
  - **ask 自定义行**：补 `.ask-option.custom` / `.ask-custom-wrap` 样式（与其他选项同形、
    选中后在场内展开输入框）。
  - **测试**：新增 6 用例（工具结果投影、弹窗失焦、confirm 不失焦误删、会话滚动 offset、
    快捷键改 Enter 行为、子代理事件分流）。363 用例 3506 断言全过；web / webview 编译通过；
    实测 web 服务起来后 `skill.detect` 能发现 skills 目录、`mcp.detect` 不再返回 skill 目录。

<80>(SOLVED): 子代理线程栈泄漏 + 弹窗失焦（单回调覆盖/僵尸监听）+ 规划不实时/可乱改 +
  子代理看不到内容/引导是摆设/follow-up + 历史分片 + 顶栏主页驻留。
  - 用户反馈：① plan_update 和 todo_add 看着像一回事，实测规划没更新面板、面板里手动添加
    是画蛇添足、完成状态和"据此判断继续"都没落地；② 子代理侧栏只能看到"在运行"和"引导"，
    看不到在跑什么，引导按钮不知道在干什么，工作过程窗口太小、点不进历史；③ agent 工具其实
    可以在返回后继续给子代理引导；④ **疑似严重内存泄漏**（webview 无响应，机器险些重启）；
    ⑤ 弹窗（右键菜单、设置里的模型选择）依然无法失焦关闭；⑥ 顶栏标签多了以后访问不到，
    应做成主页驻留 + 其余滚动。
  - **内存泄漏（最要紧）**：`subagent_threads_` 是个只增不减的 `vector<std::thread>`——
    线裎跑完但没 join 时**仍占着线程栈**（Windows 每个保留 MB 级地址空间），而它只在
    `wait_subagents()`（析构）里被 swap 出去。于是**每个子代理都泄漏一份栈**，长时间会话
    必炸。改为 `SubagentThread{id, thread}`，新增 `reap_subagent_threads()`：按**记录状态**
    判定完成 → 移出 → 在**不持锁**的情况下 join（线程最后一步是 emit，持锁 join 会死锁），
    在每次 spawn 前与 `on_timer_tick` 调用；并用 `thread_local g_in_subagent_thread` 防止
    嵌套 spawn 时 join 自己的祖先/自己。
  - **弹窗失焦（根因有三层）**：
    * 适配器只保留**一个** outside 回调（`outside_cb_` / `outside_cbs().clear()`），多个弹窗
      同时存在时后者覆盖前者；而且**文档级监听器不会随节点移除**，所以旧弹窗的监听器会去调
      **当前**那个回调 → 关错对象/关不掉。改成**按 popup 节点 keyed 的回调表**（webview/wasm/
      whale 三个适配器），并在 JS 侧加 `isConnected` 判断（已脱离 DOM 的弹窗不再生效）。
    * 右键菜单用**缓存的 `ctx_menu_node_`** 绑定，菜单重建后指向已脱离的节点 → 绑定到空气。
      改为渲染时按 key 查 `ctx-menu`。
    * 权限门/确认框的失焦关闭保持（关闭=拒绝，否则挂住整轮）。
  - **规划**：宿主一直发 `plan.update`，**UI 从没监听**（面板只在点按钮时 `plan.get`），所以
    模型写好的规划看不见 → 加事件处理（后台会话落到 stash 视图）。`plan_steps` 从
    `vector<string>` 改为带 `status/note` 的结构（兼容老的 `done` 布尔与裸字符串），面板显示
    状态标记 + `已完成 n/总数`（**与 `should_auto_continue` 同一条件**）。**删掉手动增删改**：
    规划是模型的工作状态，手改等于写一份模型没同意过的树；保留评审（通过/驳回/改）。
  - **子代理面板**：运行中显示 `live_text`（带 `subagentId` 的 delta/tool.start 累积、只留
    尾部 2KB）；转录里补上 tool call 名字（以前工具行整段消失）；「引导」改成**输入框 + 发送**：
    运行中 → `subagent.steer`，**已结束 → `subagent.followUp`**（同一 id、带原转录再跑，
    同步返回新摘要）。为此加 `SubagentManager::reopen_for_follow_up/transcript_for`、
    `AgentHost::subagent_follow_up`、工具 `subagent_follow_up`、路由 `subagent.followUp`，
    以及 `HistoryBuilder::Options::seed_messages`（把上一轮的转录作为历史回放）。
    工作过程展开区从 `min(10*1.55em+3em, 50vh)` 提到 `min(28em, 70vh)`，工具详情 220px → 60vh。
  - **历史分片**：`full.json` 原来**每追加一轮就整份重写**（O(n)/轮，6 轮就 90 KB）。
    改为 `turns/NNN.json`（每片 16 轮）+ full.json 只留 meta/settings/ops；`load_full()` 仍
    返回完整 `turns`（读时拼接），**上层零改动**。所有改写历史的路径走 `save_full()`（`forget`
    原本直接写 full.json，被这次改动抓出来修正）；rollback/trim 后删多余分片（否则被裁的轮次
    会复活）。**兼容旧格式**：老会话内联 turns 照读，下次追加自动迁移；判定用"存在分片文件"
    而非"存在 turns/ 目录"（后者会把老文件误判、丢掉全部历史——用例抓到了）。
  - **顶栏标签**：`tab_strip` 拆成 `tabs-fixed`（主页）+ `tabs-scroll`（会话标签 + "+"），
    开再多会话主页也不会被推出屏幕。
  - **测试**：新增 3 用例（规划实时更新、规划只读+评审、分片读写+回滚删片、老格式兼容），
    改 3 个受影响的旧用例。366 用例 3553 断言全过；web / webview 编译通过。

<81>(SOLVED): 急性卡死（定时器持锁 join + 子代理 delta 每帧重绘）+ spawn wait 无效 +
  list 撑爆 + 子代理记录进独立标签 + 过程说明进工作过程。
  - 用户纠正：卡死**不是慢性泄漏**，而是"生成子代理后几秒内"发生；中途输出不显示；
    子代理应可点卡片跳新标签看历史（工作过程里的"生成子代理"也要能点），否则
    **子代理一结束就永久看不到**，是设计缺陷。附 AI 实测：`spawn(wait=true)` 不阻塞、
    无 summary；`subagent_list` 3 个代理就被截断（每项内嵌 ~10KB system prompt）。
  - **卡死根因（两个，都在子代理路径上）**：
    1. **定时器持锁 join**：`on_timer_tick()` 持 host 锁调 `reap_subagent_threads()`，
       而它 join 已完成的子代理线程；子代理线程最后一步是 `emit()`（要同一把锁）
       → 定时器等线程退出、线程等锁。tick 是 60ms 周期，所以表现为"派完子代理几秒后
       整个应用冻住"。改为 **reap 在取锁之前**（并写进函数注释当契约）。
    2. **子代理 delta 每帧全量重绘**：上一轮我加的"侧栏实时内容"直接 `render()`，
       子代理一开口每秒上百个 delta → 事件循环被饿死（主对话早就用 25ms 下限节流，
       这条路径漏了）。改成只置 `subagent_stream_dirty_`，由 `pump()` 按人类节奏画。
    3. 附带修掉**数据竞争**：子代理线程的收尾块（`complete_with_summary` +
       `subagent_steps_` + `todo_op`）没有 host 锁，而主线程并发读同一批 `std::map`。
  - **`spawn(wait=true)`**：参数以前完全没读。现在**轮询记录状态**直到报回（不是 join
    线程，否则重现死锁），返回值带 `summary`。
  - **`subagent_list` 撑爆**：`to_json()` 不再带 `full`（转录里每条消息都含 system prompt
    副本），只给 `transcriptMessages` 条数；完整记录走新路由 `subagent.detail`。
  - **子代理记录可看**：侧栏卡片**可点击** → 打开独立标签 `sa:<id>`
    （`SessionTab::kind="subagent"` + `build_subagent_page`），页面显示任务/摘要/耗时/
    **完整转录**（不折叠不截断）；`subagent.done` 会刷新已打开的标签。工作过程里
    `subagent_spawn`/`follow_up` 的行从结果里解析出 `id`，加「打开记录」按钮
    → 同一个标签。这解决了"一结束就永久看不到"。
  - **中途输出（过程说明）**：模型在工具调用之间的旁白既不是答案、也没被保存——以前
    只有最后一轮的文本落库，中间说明关掉会话就消失，流式时还被粘在答案气泡里。
    现在每轮发 `assistant.interim`，UI 归入工作过程的"过程说明"一节，并随 turn 落库
    （`turn.interim`），折叠标题也标出 `N 段过程说明`。
  - **高度**：工作过程折叠区 28em/70vh → **78vh**，单次调用详情 60vh → **65vh**
    （工作过程内 70vh）。
  - **cancel** 现在区分"取消了运行中的"与"本来就没在运行"（返回 `cancelled:true/false`）。
  - **测试**：新增 3 用例（tick 与完成中的子代理不死锁——用循环 tick 覆盖"已标记完成、
    线程未退出"的窗口；list 不带转录 + detail 有；interim 事件与落库）。
    369 用例 3572 断言全过；web / webview 编译通过。

<82>(SOLVED): 卡死真因（follow_up 持锁跑 loop + collect_runtime 无锁读）+ 工作过程不显示
  （纯工具轮次没有 assistant 消息）+ 子代理记录改回侧栏 + 记录表上限。
  - 用户补充的关键线索：**"spawn 第二个子代理才会出现"**、完全卡死后程序自己退出
    （既是死锁又像内存问题）。上一轮我只修了 tick 持锁 join，没修到这条路径。
  - **卡死真因 1：`subagent_follow_up` 持着 host 锁跑整轮 agent loop。** 它 emit（要锁）、
    还可能嵌套 spawn（worker 要锁）——第二个子代理一出现就硬锁死。改为锁内只做快照
    （kind/parent/transcript/seed + `reopen_for_follow_up`），**释放后再跑**。
  - **卡死真因 2：`collect_runtime()` 无锁读 `records_` / `todos_`**，而子代理线程在并发写。
    无锁读 `std::map` 是数据竞争：会 corrupt（崩）或自旋（卡）。这解释了"只有第二个
    子代理才出现"——单个代理时没有并发写者。现在持 host 锁。
  - **真因 3（内存）**：`records_` 永不清理，每条记录带整份转录、转录里每条消息又带一份
    system prompt → 每会话几 MB。新增 `prune_finished(sid, 40)`，tick 里按会话调用，
    只删已结束的（运行中永不删）。
  - **工作过程依旧不显示的真因**：模型常常**只发工具调用、不发文本**，于是没有
    `stream.delta` → 没有 assistant 消息；而 `tool.start`/`tool.update` 都要求
    `m.back().role == "assistant"`，于是**工具块被整个丢弃**。同一个原因也解释了
    **计时器不显示**（计时器渲染在那条消息上）。新增 `ensure_turn_message()`，在
    `tool.start`/`tool.update`/`assistant.interim` 里按需创建该轮消息。
    另外工作过程的渲染门槛加上了 `interim`（只有旁白的轮次也要有折叠块）。
  - **高度**：工作过程与工具详情**都不再设上限**（10 行 / 28em / 78vh / 220px / 65vh 都试过，
    都让看长结果变成在小盒子里滚动），随内容增长、由页面滚动。
  - **子代理记录放回侧栏**：上一轮做成了全屏页面（`sa:<id>` 标签），用户指出两点问题——
    子代理就该在侧栏、且全屏页关不回会话。现在是一个 `kind="subagent"` 的**侧栏标签**
    （带 `subagent_id`、可多开、可关闭），卡片点击与工作过程「打开记录」都指向它；
    已结束的代理照样能打开。全屏页面与 `build_subagent_page` 已删除。
  - **测试**：新增 3 用例（两个并发子代理 + 持续 tick/list 不死锁；follow_up 不持锁能返回；
    记录剪枝且运行中永不剪）。372 用例 3589 断言全过；web / webview 编译通过。

<83>(SOLVED): 闪退丢记录（live 快照落盘）+ webview 关闭崩溃（dispatch 悬垂指针）+
  挂起等后端 + 发送变中止 + 模型带供应商 + 思考档位真接线 + 侧栏记录可滚动 + 去掉手动定时。
  - 用户反馈：① `Failed to unregister class Chrome_WidgetWin_0. Error = 1411`，子代理窗口
    似乎不能滚动；② 模型显示要带供应商，"自动唤醒"手动按钮不要，思考强度按钮没做出来；
    ③ 挂起不该点一下就切换（要等后端状态）；④ 发送后按钮应变"中止"；⑤ **闪退的聊天记录
    没记下来**，说明不是真实时（内存缓存没在异常时写盘），上一轮内容丢失。
  - **闪退丢记录（真 bug）**：一轮只在**结束时**才 append 到会话文件，所以进程一崩整轮就没了；
    之前的 live 快照只在内存里——崩溃正好把它一起带走。现在 `maybe_persist_live()` 在**流式期间
    每 ~2s** 把在飞回合写进 `runtime.json` 的 `live`（正文 + **userText** + startedAt），
    落地时写一次 `{running:false}` 清空（否则重开会把已入库的回答当崩溃恢复再显示一遍）。
    `session.liveTurn` 变两级：内存在跑→原样返回；没跑但盘上有 running 快照→
    `{crashed:true, running:false}`，UI 渲染成一条**已完成**消息并提示已恢复。
  - **webview 关闭崩溃（`Chrome_WidgetWin_0`）**：`webview_dispatch` 的任务捕获 `&ui`，
    而 `webview_run()` 返回后队列里可能还有未执行的任务 → 它们在 `webview_destroy()` 期间
    访问已析构的 `UiApp`（Chrome 注销窗口类正好撞上，所以报的是 unregister class）。
    改为 `PumpCtx{app, alive}` + `shared_ptr<atomic<bool>>`（按值进回调），关闭顺序
    `running=false → join → alive=false → app=nullptr`，回调先查 alive。
  - **侧栏记录不能滚动**：`.side-body` 是 flex 列，而 `.sap-msg` / `.subagent-card` 带
    `overflow:hidden` 且默认可收缩 → 内容被裁掉而不是溢出，面板没有可滚动的内容。
    加 `flex:none`（并给长 token `overflow-wrap:anywhere`）。
  - **思考档位"没做"**：合成器用 `thinking_levels_for(模型名)` —— 那是硬编码白名单
    （o1/claude/gemini/deepseek-r…），任何自定义/新模型都返回空 → 控件**根本不渲染**。
    改用 `model.allEnabled` 里该模型的 `thinking.levels`（模型表是权威），猜名只作兜底。
  - **挂起等后端**：点击只发请求，`refresh_loop_state` 回读 `session.loopState` 决定文案；
    请求在飞时按钮禁用（连点会发出 suspend+resume 两条相反请求）。
  - **发送 ↔ 中止同键**：新增 `turn_running`（来自 turn.started / turn.done /
    loop.interrupted / loop.paused / session.loopState），为真显示**中止**
    （走 `session.suspend`：当前工具返回后 park、保留转录、可继续）。
  - **模型按钮带供应商**：`主名 · 供应商`（dim、非等宽），数据来自 `providerName`。
  - **去掉手动"定时唤醒"**：排程是模型的动作（`session.schedule`）；用户唯一相关的操作是
    **取消**一个已排唤醒，只在真有待唤醒时出现在挂起旁边。
  - **测试**：新增 2 用例（流式期间有带正文+问题的快照、落地后最后一次写是清空；
    换一个 FsApi 进程仍能读回快照并标记 crashed）。374 用例 3583 断言全过；
    web / webview 编译通过。
  
 
<84>(SOLVED): 思考档位终于出现（无档位模型回退 disable/enable + 出网归一化）+ 输入框
  补全可用（Tab 真的能接受）+ markdown 提示条从不显示的真因 + ui_app.cpp 批量误删后的恢复。
  - **背景**：上一轮我跑批量文本替换时执行了 `.replace('tr("','"')`，把 `src/ui/ui_app.cpp`
    里约 680 处 `tr()` 调用前缀删掉，还顺带损伤了 `c_str(`→`c_s`、`attr(`→`.at`、`substr(`→`subs(`。
    之后每一版"修复脚本"都让文件更糟。最终收尾办法是 **token 级对齐**：把当前文件与 HEAD
    各做一遍词法切分、都去掉 `tr(` 后做 `difflib.SequenceMatcher`，只对"与 HEAD 唯一对应且
    差异恰好是删除 tr() 包裹"的行按 HEAD 还原（24 行），其余靠编译器逐条修。教训已写进
    this entry 的末尾。
  - **思考档位从来没有渲染（真因）**：用户的模型（`deepseek-flash` / `deepseek-v4-pro`）在
    配置里就是 `caps.thinking=false` + 空档位表，而 UI 的渲染条件是"档位表非空"。于是控件
    永远不出现，跟样式、宽度、CSS 都无关。现在：档位表为空且已选模型时，回退成最粗的两档
    **关 / 开**（`disable` / `enable`），默认项仍是"默认"（= 什么都不发），所以仅仅渲染这个
    控件不会把请求改坏；用户明确选了"开"才发提示。
  - **回退值不能直接出网**：没有哪个厂商接受字面上的 `enable`（OpenAI 认 minimal/low/medium/
    high，Anthropic 根本没有命名档位，其他家把未知 effort 当 400）。新增 `wire_thinking()`
    在**唯一触碰网络的那一层**归一化：`disable/off` → 整个字段省略；`enable` → `medium`；
    其他原样透传。Anthropic 分支同时补齐 minimal/max 的预算映射，OpenAI **Responses** API
    补上 `reasoning.effort`（此前完全没处理，"Responses 供应商上设思考档位毫无作用"）。
  - **输入框补全：Tab 真的能接受了**。`accept_complete()` 只改 `st_.session_input`，而框架
    **故意**不给获得焦点的 textarea 回写 value（否则每次敲键都跳光标）——所以接受的文本从未
    进 DOM，表现就是"按 Tab 菜单关了但一个字没插入"。现在照 `send_message` 清空输入框的做法，
    把新文本**直接写进节点**。同时两个浏览器后端在 `data-keys-capture` 存在时对 Tab/↑/↓/Esc
    调 `preventDefault`：不然浏览器先移焦点/滚页，按键根本轮不到 app；只有补全菜单开着时
    才带这个属性，别处的 Tab 导航与方向键滚动不受影响。
  - **markdown 提示条从不显示（真因）**：检测代码写在 `build_session()` 里，而它只在 `render()`
    期间跑；本 UI 又故意"打字不重绘"。结果检测函数位于唯一永远不会被调用的位置。现在拆出
    `maybe_update_md_hint()` 在**输入回调**里调用，且只在识别集合变化时才安排一次重绘
    （不是每次按键）。实测：输入 `**bold** 和 \`code\`` → 显示 `bold · inline code`，
    原文一字未改。
  - **设置页只剩两个阈值旋钮**：`自动压缩阈值`（60/70/80/90/关闭）与 `保留最近轮数`。
    "最近轮次"窗口和"token 硬上限"已删除——它们是**每轮都会触发**的隐形压缩，跟水位无关。
    新增用例把这两个幸存者钉住，防止以后被悄悄加回来。
  - **测试**：新增 6 用例（无档位回退、有档位优先、wire 归一化三态、Anthropic 预算、
    markdown 提示条打字即现且不改原文、设置页只剩两个旋钮）。380 用例 3611 断言全过；
    web / webview 双变体编译通过。
  - **浏览器实测（127.0.0.1 真实页面）**：思考控件出现且为 `默认/关/开`；输入区仍是**单行**
    28px 无溢出；供应商 `DeepSeek` 存在但在窄宽度下 `display:none`（紧凑模式不显示厂家）；
    开头 `/` 弹技能列表、↑/↓ 移动选中、**Tab 插入 `/new `**；句中 `./sr` 弹 `src/` 候选；
    markdown 提示条显示 `bold · inline code`。
  - **踩坑记录（写给下一次）**：**不要**对源码做"先删再补"式的批量正则替换。字面量
    `.replace('tr("','"')` 这类操作会删掉函数名前缀并留下不成对的括号，而后续每一版修补脚本
    都会在已经损坏的文本上继续猜，越修越坏。正确做法是 token 级比对 + 按行还原，或者
    `git checkout` 后重放编辑。无法用 Edit 工具时，用 `io.open(..., encoding='utf-8', newline='')`
    的 Python 脚本，绝不用 PowerShell 重写含中文的源文件。

<85>(SOLVED): 思考档位按模型配置（去掉伪"默认"）+ 空图标按钮 + 删掉 markdown 提示条 + 子代理记录落盘 + 滚动恢复延后。
  - **用户纠正了我上一轮的设计错误**："你不会以为用'默认'表示模型设置里的吧？应该是模型配置了
    选项这里放上，我说的 enable 那些是作为 fallback 的" —— 完全正确。现在下拉框只列模型表里
    的 `thinking.levels`，并预选模型自己的 `thinking.default`；`disable`/`enable` 仅在该模型
    没有任何档位时才作为 fallback 出现。伪"默认"选项已删除。
  - **"模型选择与思考强度中间的空按钮"真因**：`thinking_icon()` 对"默认/关/未知"返回
    `lightbulb`，而图标子集里**没有** `fa-lightbulb`（只有 `fa-brain`），于是渲染成一个空白
    按钮。改用存在的 `fa-brain`（关档用 `fa-bolt` 区分两端）。
  - **改完模型设置输入框不更新**：`save_model()` / `toggle_model_enabled()` 之后只重载设置页的
    模型列表，从不刷新合成器。两处都补 `refresh_model_availability()`。
  - **markdown 提示条删除**："我输入什么上面给我一个 bold 之类的字样…还不是实时的…甚至显示还会
    让输入框失去焦点"。textarea 无法局部上样式，而"打字不重绘"是硬约束（否则跳光标），所以那
    个提示条既不实时也无用。整套（`md_hint_for_inner` / `maybe_update_md_hint` / 状态字段 /
    `.composer-mdhint` 渲染）已移除。
  - **滚动恢复真因（第二轮）**：之前把 `set_scroll_top` 放在 `render()` 之后**同步**执行。
    render 只是 patch 了 VNode，浏览器还没对新内容做布局——此时赋 `scrollTop` 会被**旧高度**
    钳位（500 → 0），随后该次 scroll 事件又把 0 写回保存值。现在抽出
    `schedule_history_scroll_restore()`，在下一个 tick 执行，并再延一 tick 才松开
    `restoring_scroll_` 守卫。实测：滚到 500 → 切到别的会话 → 切回来，仍是 500。
  - **子代理记录打不开（用户猜对了）**：记录只在内存里，重启即丢；而且 `turn_to_message()`
    重建历史时**没有**恢复 `subagent_id`，所以刷新后"打开记录"按钮本身就消失了。三处修复：
    ① 循环把 `subagentId` 作为正式字段写进 toolCall；② UI 重建历史时优先读该字段、回落到
    解析 detail JSON；③ 记录完成时落盘到 `<session>/subagents/<id>.json`，
    `subagent.detail` 新增 `subagent_detail_in(sid, id)` 在内存 miss 时读盘。
  - **顺手清掉死字段**：`HistoryBuilder::Options::recent_turns` / `token_budget` 已无任何
    读取点（压缩只剩水位 + 强制），连同测试里的赋值一并删除，避免以后再被误当成"有效旋钮"。
  - **测试**：新增/改写 6 用例（档位 fallback、档位用模型配置并预选默认、会话选择优先、
    滚动恢复延后、子代理 id 跨重载存活、记录跨进程存活、id 清洗）。384 用例 3635 断言全过。
  - **构建踩坑**：emcc 的 acorn 压缩步骤偶发崩溃（返回码 3221225477 = 0xC0000005 访问违例），
    重试即可；`-Os` 触发。另注意 wasm 目标是 per-variant 的：切到 webview 后 `fs_ui_wasm`
    不再是有效目标，要 `xmake f --variant=web` 才会回来。

<86>(SOLVED): 思考档位只剩一个控件（每档一个图标 + 未知用灯泡）+ 挂起/恢复真的能继续 + 模型选择器打开在对应页 + 页面切换滚动改同帧恢复。
  - **"思考档位，思考档位（重复！这个按钮按下没反应）"**：合成器里其实是**两个**东西——
    一个 `icon_text_button(..., nullptr, ...)`（没有 handler，按了当然没反应）紧挨着一个
    原生 `<select>`，两者显示同一个值。现在只剩**一个**图标按钮：点开是档位列表，每行带
    自己的图标和勾选。窄容器时 `.it-label` 自动收起 → 只剩图标（容器查询，不是新机制）。
  - **"图标也只有关闭和其他"**：`thinking_icon()` 对除 off 以外的档位一律返回 `brain`。
    现在每一档一个专属字形：关=power-off、最低=feather、低=gauge、中=brain、高=fire、
    超高=gauge-high、最大=infinity、自动=wand-magic-sparkles，**未知档位统一灯泡**
    （"未知的选项就用个通用的灯泡或大脑吧"）。顺手发现图标子集里 `fa-brain` 的码位是
    `f19c`（错的字形），重新生成后是 `f5dc`；`fa-lightbulb`/`fa-fire`/`fa-gauge*`/
    `fa-power-off`/`fa-feather`/`fa-infinity` 一并补进 `tools/make_fa_subset.py` 的
    WANTED + FALLBACK，重新生成 `web/icons/fa-subset.css`（旧图标零丢失，已用脚本对比）。
  - **挂起"功能疑似没做全"**（三处真缺陷）：① 循环真正停车后 `suspend_requested_` 已被清掉，
    `loop_state()` 于是报 "idle"，UI 立刻退回"挂起"按钮——看起来像任务结束；新增
    `AgentLoop::parked_`，停车时置位，`loop_state()` 也认它。② `resume()` 只清标志，停车后
    没有任何线程会再看它，**恢复是空操作**；新增 `resume_task()` 重跑 `saved_messages_`，
    `AgentHost::resume` 在**锁外**调用（同 `send()` 的约束）。③ 空闲会话上常驻一个
    永远无效的 挂起 按钮；现在只有 `turn_running || suspended` 才渲染。另外挂起中发消息
    走 `continue_task(text)`（带引导继续），不再开新轮把停住时的工具结果丢掉。
  - **模型选择器"不会自动放到选择的那一页"**：左列是供应商列表，打开时用
    `provider_selected`/第一个供应商，当前模型常常在别的页。`open_model_picker` 现在记下
    `model_picker_focus`（会话模型 / 设置项当前值），`allEnabled` 回来后再把左列切到该模型
    的供应商。
  - **页面切换滚动（第三轮，这次改机制）**：前两版都错在同一点——**在后面的 tick 里设
    scrollTop**：内联版本按旧高度钳位成 0 并被 scroll 事件写回；延后一拍版本先以 0 画出
    来再跳过去（"这次是到顶上了"）。现在 `request_history_scroll_restore()` 只记目标，
    **同一个 `render()` 里** patch 之后先读 `scroll_height()/client_height()` 强制布局、
    再 `set_scroll_top()`——第一次绘制就是对的。`switch_tab` 也走这条路径（缓存视图
    已有消息，不必等网络）。恢复期间 `restoring_scroll_` 抬起两拍，滚动回调不写回。
  - **测试**：新增/改写 8 个用例（单一思考控件 + 菜单打开/点击选中、每档独立图标、未知档位
    灯泡、挂起后 `resume_task` 真的继续、挂起中发消息续跑而不是开新轮、滚动恢复**同一 render**
    生效）。388 用例 3642 断言全过；web / webview 双变体编译通过。
  - **验证方式的坑**：这次内置浏览器面板起不来（`browser guest not attached (webview not
    ready)`，两次都一样），于是改用 **HTTP 断言**验证产物：服务端 `/style.css` 里
    `.think-menu` 存在、`.thinking-group` 已删除；`/fs_ui.wasm` 里 `think-menu` 出现 4 次、
    `thinking-sel` 0 次。UI 结构本身由 NullDom 用例逐条断言（比肉眼更可靠）。

<87>(SOLVED): 编辑并重发（按钮此前根本不渲染）+ 停止/挂起后消息定格 + webview 滚动三处真因（切页回顶部 / 到顶不加载更早 / 终端不跟随）+ 删除假的浏览器控制 skill。
  - **"4 并没有修好，我试了还是原来那样" 的真因**：`chat_message()` 的 user 分支在拼完
    `bubble + meta` 后直接 `return`，而 `编辑` 按钮只加在 assistant 分支的动作行里——
    按钮**从来没有渲染出来过**（用 CDP 查 `.msg.user .msg-actions` 得空数组）。
    现在 user 气泡 hover 出 `编辑`，且只给**最后一条** user 消息（改更早的问题会让之后的
    回答全悬空，那是 回滚 的活）。
  - **编辑改成"先 arm、发送时才截断"**：点击只把文本放回输入框并记 `edit_turn_id`，转录一行
    不动，合成器上方出现"正在编辑上一条消息 / 取消编辑"条；真正发送时先
    `session.trimHistory`，回调里把本地转录从那一轮截掉，再走原来的 `dispatch_message()`。
    这样点了编辑又改主意、或 trim 失败，都不会丢历史、也不会留下重复的问题。
  - **停止生成/挂起确实没做全**：park 不发 `turn.done`，最后一条 assistant 消息的
    `streaming` 永远为真（转圈 + 计时器继续走）。`loop.state = suspended` 现在自己定格
    （`streaming=false`、补 `ended_at`），一个字都没产出的空消息直接丢弃。顺手删掉一个
    永远走不到的重复 `loop.paused` 分支。
  - **webview 切页回到顶部（真因，三处都在 glue 里）**：
    ① `bind_scroll_edges`/`bind_scroll_pin` 传的是空字符串当"回调 id"，JS 里
    `parseInt("")||0` = 0，监听器开头 `if (!el.__fsEdgeCb) return` 直接退出；
    ② 滚动镜像 `push('scroll', el.__fsEdgeCb, …)` 用回调 id，而宿主 `on_push` 按**节点 id**
    写槽位，于是宿主眼里的滚动位置恒为 0 → 切走保存 0、切回恢复 0；
    ③ 连带 `at_top` 从不触发，回到顶部**不会加载更早的轮次**（终端 at-bottom 也一样死）。
    修法：绑定传 `"1"` 作启用标志、镜像用节点索引 `i`；`at_top` 与 wasm 对齐成 24px。
  - **本地第一次真正验证到原生窗口**：给 WebView2 加
    `WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS=--remote-debugging-port=9229`，直接用 CDP 驱动
    `flashsight-webview.exe` 的页面。结果：长会话滚到 500 → 主页 → 切回仍是 500（修前 0）；
    顶栏标签互切（长会话 700 ↔ 第二个会话 3140）也各自保持；
    滚到顶 30 → 47 条（加载更早一页）；思考菜单在按钮上方 6px、右边缘对齐；
    最后一条 user 消息有 `编辑`、更早的没有；气泡圆角 `10px 2px 10px 10px`。
  - **假完成继续清**：删除内置 skill `browser-control` 和 `browser.load` 路由——它描述
    navigate/query/act/eval，却没有注册任何对应工具，还指向已删除的"设置-浏览器控制"页；
    留着只会让模型照文档编造结果。验证浏览器改走 Playwright/本地引擎 + terminal。
    压缩页只剩 `自动压缩阈值`（`history_keep` 连状态字段一起删了）；`取消唤醒` 用的
    `fa-bell-slash` 之前不在图标子集里（空白图标），已补进 `fa-subset.css` 与生成脚本。
  - **测试**：391 用例 3670 断言全过；web / webview 双变体编译通过。新增
    `uiapp_last_user_message_is_editable`（按钮只在最后一条 + 点击只 arm + 发送才 trim/send）、
    `uiapp_suspend_finalizes_the_live_message`（park 定格、空消息丢弃）；skill 双语用例改用 lsp。

<88>(SOLVED): 会话完整性（失败/异常也落盘 + 工具输入显示 + 发送即现）+ 读文件编码（UTF-8/UTF-16/GBK 自动识别）+ 长文本横向悬浮滚动条 + 打开会话不再残留"中止"。
  - **用户实测的 s_fbaea8c3f7f2（C:/aaa/Sliom）**：磁盘上确实只有 user 轮，assistant 轮
    一个都没有——"重新打开发现真没了"是真的。真因链条：`read_file` 把 GBK 原文当字符串
    返回 → 进 tool result → `nlohmann::json::dump()` 在非法 UTF-8 上抛 type_error.316 →
    异常一路穿出 `run_loop`，**落盘代码根本没执行**。
  - **读文件编码**：新增 `utf8::decode_to_utf8()`（BOM → UTF-8 → 系统 ANSI/GBK →
    GB18030 启发 → Latin-1 兜底，永远返回合法 UTF-8），`read_file`/`find_files` grep/
    侧栏预览/AGENTS.md（系统提示词！）全部先解码；GBK 文件的结果里带 `"encoding":"gbk"`。
    UTF-16 无 BOM 的判定改成"每个 2 字节对有一侧是 NUL"的奇偶性启发（旧的宽松判定把
    `ab\0cd` 这种 5 字节文件当成 UTF-16，二进制检查因此失效）。
  - **序列化永不抛**：`dump_safe()`（`error_handler_t::replace`）用在工具结果、provider
    请求体、历史投影、落盘（`write_atomic`）。`run_loop` 外面包了 try/catch → `fail_turn()`：
    已流出的文本 + 已跑完的工具调用 + 原因写成正式 assistant 轮（`failed:true`/`error`），
    再发 `loop.interrupted`；provider 失败的两个分支也调 `persist_failed_turn()`。
    实测（本地 mock provider，read_file 读 GBK 文件 + 第二轮返回 400）：磁盘上出现了
    `{"error":"http 400: mock provider failure","failed":true,...}` 的一轮。
  - **"history 还显示加载中"**：`loop.interrupted` 同样没有 `turn.done`，UI 现在自己定格
    （`streaming=false`），并把原因放进消息（`.turn-error` 行）。首轮就失败、还没有
    assistant 消息时补一条只有错误的消息——否则问题后面空无一物，像发送被吞了。
  - **"发送以后 history 没有反应，切页面才显示"**：`session.turns` 的回复描述的是**请求
    那一刻的磁盘**，比屏幕旧。整表覆盖会抹掉乐观追加的用户消息和正在流的内容。现在合并：
    保留本地 `turn_id` 为空且文本不在回复里的消息，追加在回复之后。
  - **打开会话还显示"中止"**：`turn_running` 来自切走时暂存的视图，打开会话时没有任何
    地方和后端对一次。`load_session` 现在调 `refresh_loop_state`；同时那条查询加了序号，
    **只认最新一次请求的回复**（否则回合结束后晚到的 "running" 又把按钮改回中止）。
  - **"read_file 只有返回 json 没有输入"**：`tool.start` 的 args 原本写进 `detail`，而
    `tool.update` 会用结果覆盖它。现在 `ToolBlock::input` 是独立字段，展开后是"输入 /
    返回"两段（只有一段时不加标签），历史和实时都恢复；`turn_to_message` 从 `tc[k].args`
    读回来。mock 实测：输入 `{"path":"src/gbk.txt"}`、返回带 `encoding: gbk`。
  - **"长文本 x 轴无法滚动看不全"**：`.tb-body` 是 `overflow: visible` + `pre`，长行被
    `.tool-block { overflow: hidden }` 直接裁掉。现在 `white-space: pre; overflow-x: auto`
    + **悬浮横向滚动条**（透明轨道，hover 才显示拇指），实测 600 字符行 scrollWidth
    4239 > clientWidth 950 且可滚；`.tb-label` 是"输入/返回"的分段标签。
  - **测试**：395 用例 3709 断言全过；web / webview 双变体编译通过。新增
    `utf8_decodes_legacy_encodings`、`throwing_tool_still_persists_the_turn`、
    `uiapp_interrupted_finalizes_and_explains`（含"首轮失败补消息"）、
    `uiapp_turns_reply_keeps_live_messages`、`read_file` 的 GBK 用例。
  - **验证方式**：写了一个本地 OpenAI 兼容 mock（`temp/mock_openai.cjs`：第一轮发
    read_file 工具调用，第二轮给答案；用户文本含 fail 时第二轮返回 400），配合
    `--root temp/mock/data` 跑真实循环，用 CDP 驱动页面断言"发送即出现""输入/返回两段"
    "中断行""重开后仍在"。沙箱 sid 必须是 `s_`+十六进制（`s_mockgbk…` 被 valid_sid 拒绝，
    表现为整页空白 + 选择模型）。

<89>(SOLVED): 横向滚动收拾干净（history 不再横滚 / 表格自己滚 / 工具体限高才够得着）+ 空输入段隐藏 + 状态圆点实时联动（项目·会话·标签·子代理）+ 健壮性补丁。
  - **"history 不应该有横向滚动"**：`.history` 从 `overflow: auto` 改成 `overflow-x: hidden;
    overflow-y: auto`。表格不再是"把整页撑宽"的元凶——markdown 表格现在包一层
    `.md-table-wrap{overflow-x:auto}`，表格本身 `width: max-content; min-width: 100%`，
    宽表自己滚、窄表仍然占满列。顺带：既然历史不再横滚，段落里的超长不可断词（URL/哈希/
    base64）必须 `overflow-wrap: anywhere`，否则会被直接裁掉。
  - **"横向滚动条并没有悬浮，记录过长会被挤到下面"**：`max-height: none` 是我上一版
    的错误决定——条确实存在，但在几千像素的下面。工具体现在是**有界窗口**
    （`max-height: min(40vh, 26em)` + `overflow: auto` + `overscroll-behavior: contain`），
    两轴的滚动条永远贴在可见窗口边缘，拇指 hover 才显现。实测：clientHeight 302 /
    scrollHeight 2247，两轴都能滚且框底在视口内。
  - **"工具调用输入为空没必要显示（{} 可以跳过）"**：组件层把只有括号/空白的输入视为
    没有输入（不再出现一个只有 `{}` 的"输入"段，也不再单独显示"返回"标签）；两个填充点
    （live 的 tool.start、历史的 turn_to_message）也跳过空对象。
  - **状态圆点的链条断裂（用户："项目那里的小圆点没有反应"）**：
    ① session 行状态（running / loopState / terminalCount / autoRound）只来自
       `session.list`，而它**只在加载时取一次** → 新增 `mark_sessions_dirty()`：
       turn.started/turn.done/loop.state/loop.interrupted/loop.paused/auto.next/tool.start/
       terminal.exit 以及"终端刚出现/刚 spawn"时标记，`pump()` 里 800ms 合并刷新。
       注意 terminal **output** 不标记（一直刷屏的终端会让列表每秒请求一次）。
    ② 当前会话那一行用 UI 自己的实时状态覆盖（`live_session_row`：turn_running /
       auto_round / 活动终端数 / interrupted 原因），点下去立刻变色，不用等网络。
    ③ 后台标签的 "dot"（SessionTab::dirty）**从来没有被写过**：后台 turn/流式事件现在
       会点亮它，切到该标签时清除。
    ④ `subagent.started` 后端一直发，UI 从来没处理 —— 面板打开后才启动的子代理没有行，
       它的流式文本按 id 找不到宿主（被丢弃），标签徽标也不涨。现在补行。
  - **健壮性**：`fail_turn()` 里的落盘与快照都包了 try/catch（它在 catch 块里运行，
    再次抛异常就会飞出处理器，连"已中断"的通知都发不出去）；测试覆盖异常落盘。
  - **验证**：CDP 实测 history scrollWidth == clientWidth（938）且 overflow-x hidden；
    宽表 wrap 1134 > 870 单独滚动；nav 圆点 running→done 与 中止/发送 按钮同步（web 与
    原生 webview 都验过）。
  - **测试**：399 用例 3724 断言全过；web / webview 双变体编译通过。新增
    `uiapp_nav_dot_follows_live_state`、`uiapp_background_tab_gets_dirty_dot`、
    `uiapp_empty_tool_input_is_hidden`、`comp_wide_table_gets_its_own_scroller`。

<90>(SOLVED): 操作记录实时刷新 + 蓝点看过后清除（切页也清）+ 侧栏默认打开用量 + 余额/额度按 endpoint 自动查询（每轮结束/进页面/切供应商）+ 供应商预设扩充与自动选中。
  - **操作记录（systemOps）是活的日志，却只在打开会话时取一次**：面板开着改权限/模型，
    列表一动不动。`pump()` 现在在 ops 面板可见时每 2 秒调 `refresh_session_ops()`
    （`session.info` 回来的列表相同就不重绘）。顺带发现"工具调用"面板读的
    `session_calls` **从来没有任何代码填过**——它永远显示"暂无记录"。现在直接从转录里的
    工具块生成（名字+摘要+✓/✗），并把那个死字段整个删掉。
  - **"工作完成会亮蓝点，可查看了不会消失，即使切页面也是"**：`loopState` 在后端一旦变成
    "turnDone" 就永远不变，而圆点把它当成"已完成"永久显示。现在圆点表示"你上次查看之后
    有新动静"：`session_seen_ms_` 在打开会话（以及你正看着的那一轮结束/中断）时记时间，
    行上 `updatedAt <= seen` 的 done/failed 状态不再显示。
    **踩坑**：`now_ms()` 是单调时钟（steady_clock / performance.now），和行里的 epoch
    `updatedAt` 比大小永远不成立——新增 `wall_ms()`（system_clock）专用于这种比较，
    否则"看过了也不消失"照旧。
  - **"侧边栏默认什么都不开却显示用量统计"**：两处原因。① `active_side` 从来没设过默认值，
    面板的 kind 兜底成 "usage"，所以内容在、标签却没一个高亮——`AppState::make()` 和
    `default_session_view()` 都把第一个标签设为激活。② `views_.get_or_create(sid)` 给后台
    事件造的是**裸 SessionView**（没有 side_tabs），切回该会话恢复出来就是"零个面板"——
    `load_session_view` 现在补回默认面板。
  - **余额 / 额度**：新增 `provider.balances`。没有统一标准，所以按 **endpoint** 识别供应商
    （改名成 "我的 API" 也还能认出 api.deepseek.com）：
    DeepSeek `/user/balance`、OpenRouter `/api/v1/credits`（credits−usage）、
    Moonshot `/v1/users/me/balance`、SiliconFlow `/v1/user/info`、
    OpenAI/网关 `/v1/dashboard/billing/credit_grants`。没有公开接口的（Groq/Mistral/xAI/
    通义/智谱/火山…）如实写"不支持 · 该供应商没有公开的余额接口"；请求失败写
    "获取失败：HTTP 401"之类，**绝不补 0**。解析逻辑独立在 `provider/balance_probe.cpp`，
    用 FakeNet 单测（DeepSeek/OpenRouter/Moonshot 的字段、401、坏 JSON、不支持、无 Key）。
    刷新时机：用量页进入（30s 节流）、每轮 `turn.done`（8s 下限，避免连发把供应商打限流）、
    切换用量范围/模型（换供应商）。UI 在用量页顶部加"余额 / 额度"一栏，一行一家，
    带 endpoint 和禁用标记。
  - **供应商预设扩充**：Groq / Mistral / xAI / Together / Fireworks / DeepInfra / Cerebras /
    MiniMax / 阶跃星辰 / 火山方舟（余额识别靠的就是这里填对的 endpoint）。
  - **供应商页**：默认选中第一个（原来就有）；**一个都没有时自动打开新增向导**（一次性，
    关掉后不会再抢）。
  - **测试**：405 用例 3758 断言全过；web / webview 双变体编译通过。新增
    `provider_balance_by_endpoint`（FakeNet）、`uiapp_done_dot_clears_after_viewing`、
    `uiapp_side_panel_defaults_to_usage`、`uiapp_ops_panel_refreshes_while_open`、
    `uiapp_calls_panel_reads_the_transcript`、`uiapp_providers_page_auto_selects`。
  - **实测**：用量页两行——Mock 显示"不支持"，一个指向 `api.deepseek.com.invalid` 的测试
    供应商显示"获取失败：HTTP 401"；侧栏默认 `ptab active`（用量）；一轮结束后圆点
    running→done→（看过后）idle，web 与原生都验过。

<91>(SOLVED): 余额进侧栏（用量页的余额挪到最后）+ 供应商图标（按 endpoint 认品牌，未知用首字母）+ 工作流改成"模型规划 → 用户允许 → 侧栏看进度" + 终端记录落盘（重启后还在）。
  - **余额进侧栏**：用量面板底部新增"余额 / 额度"一栏，一行一家（名称 + 金额 / 不支持 / 获取失败的
    原因，悬停看 endpoint）。打开面板会强制刷新一次（仍有 8s 下限）。用量页里的同一块移到了**最后**
    （先看用了多少，再看还剩多少）。
  - **"新增的供应商没图片"**：供应商列表的每一行原来**根本没有图标元素**（模板网格有，列表没有）。
    现在每行有一个 22px 的品牌标记：`provider_brand_for_endpoint()` 按 **endpoint**（再按名字）
    认品牌——deepseek / moonshot / openrouter / siliconflow / zhipu / dashscope / openai /
    anthropic / gemini / groq / mistral / x.ai / together / fireworks / cerebras / minimax /
    stepfun / volces / :11434 / :1234 / opencode——认不出的用首字母（DeepInfra 就没有 lobe
    图标，显示 "D"，不再是空白方块）。模板网格也补齐了新预设品牌（groq/mistral/xai/together/
    fireworks/cerebras/minimax/stepfun/bytedance）。
  - **工作流：模型规划、用户允许、侧栏看进度**。以前侧栏是"流水线列表 + 启动按钮"（用户发起），
    不符合"模型自己规划"的要求。现在：
    ① 工具 `workflow_plan {goal, steps:[{title, task?, kind?}]}`（取代 `workflow_start`）只
       **提交**计划：后端 `workflow_propose()` 落成 `state="proposed"` 的运行实例，每步交给一个
       complete-step 子代理，然后停下等用户；
    ② 侧栏面板不再是启动器：顶部是"待允许"的卡片（目标 + 编号步骤 + **允许 / 拒绝**），
       下面是运行中/历史的步骤进度（✓/●/○、失败步可重试/跳过、运行步可引导）；
    ③ `workflow.approve`（唯一真正开始执行的地方）/ `workflow.reject`，以及 `workflow_proposed`
       事件 → pump 里节流刷新面板，计划出现不用重开面板。
    实测：API 提交 2 步计划 → 面板显示"模型规划了 2 步，允许后开始执行" + 步骤 → 点允许 →
    "运行中 ✓ 调查现有实现 ● 写测试"。
  - **"打开过的终端没保留，文件夹里也是空的"**：`terminals/` 目录只在建会话时 mkdir，**没有任何
    代码往里写**（`terminal_log_path` / `list_terminal_logs` 是死代码）。现在：
    ① 每次 spawn 把元数据写 `<session>/terminals/<tid>.json`，把 PTY 输出追加到 `<tid>.log`
       （超过 4MB 自动保留最后 1MB，从行首开始）；
    ② 退出时把 status/exitCode 冻结进 json；
    ③ `terminal_list` 先把磁盘记录**装回注册表**（`TerminalRegistry::add_saved`，强制 exited、
       不覆盖活动终端、并抬高 tid 序号避免复用日志文件名），所以重启后列表还在；
    ④ `terminal_grid` 对没有进程的终端**从日志重建**（去掉 ANSI 序列、CRLF 归一、单独的 \r
       按重绘取最后一段，保留最后 2000 行）。
    实测：API spawn 一个 cmd → `terminals/1.json` + `1.log` 落盘 → 杀掉进程重启 → `terminal.list`
    仍返回 tid=1（status=exited、logAttached）→ `terminal.grid` 回放出原来的提示符与命令。
  - **测试**：408 用例 3829 断言全过；web / webview 双变体编译通过。新增
    `addon2_workflow_propose_needs_approval`（提交→待允许→拒绝→再提交→允许）、
    `uiapp_workflow_panel_shows_the_plan_for_approval`（待允许卡片、步骤、允许按钮）、
    `terminal_record_survives_restart`（磁盘记录 → 列表 → 日志回放，ANSI 剥离）。
  - **顺手修的链条**：`ops` 面板在重写工作流面板时被误删，已补回并按时间倒序显示；
    工作流类事件现在也会让会话行刷新（运行中的工作流算后台工作）。

<92>(SOLVED): 终端历史改成轮转（不丢）+ 输入单独记 + 搜索进历史 + 输出按 sink 实时落盘（重建不再缺尾）+ 余额查询并行/5s + 顶栏标签细滚动条。
  - **"过多的历史压缩处理…不主动丢弃"**：上一版把超过 4MB 的日志截成最后 1MB——那是丢弃，不是
    压缩。现在 `1.log` 满 4MB 就**轮转**成 `1.<epoch>.log`，链条一直留着；回放读整条链，搜索
    也扫所有轮转档。
  - **"搜索可能输入还要单独保存"**：用户敲进去的内容单独写 `<tid>.input.log`（程序不一定回显：
    密码提示、全屏程序），新增 `terminal.search {tid,q}` 同时扫输出链 + 输入日志，返回
    `{file,line,text}`。侧栏筛选框对"恢复出来的终端"也能用：回放时把文本折进 `term_outputs`。
  - **"输入命令运行后直接退出，重建不完整"（真因）**：日志原来写在 `terminal_tick()` 里，tick 是
    60ms 一次的轮询——命令跑完立刻关应用，最后一段输出就永远没写进去。现在由
    `TerminalManager::feed_screen` 的 **output sink** 在字节落地的同一刻写盘（sink 是实例成员，
    不是 static：静态版会活过它的 FsApi，单测直接构造 TerminalManager 时会调到已析构对象，
    表现为整个测试挂住）。
    **顺带去掉假报错**：`terminal_grid` 对没有任何记录的 tid 现在返回**空网格**而不是
    "not found"——刚恢复的终端允许是空的。另外 `tick_terminal` 以前只给 running 的终端拉网格，
    恢复出来的终端永远显示"暂无输出"：现在每条记录**拉一次**回放（`term_replay_done_`），
    标签页和"所有终端"卡片都不用先点一下才出内容。
  - **"打开时获取余额导致界面迟迟不更新"**：`provider_balances` 现在**每个供应商一个线程**（每家
    5s 超时），总耗时 ≈ 最慢的一个而不是求和；之前 2 家 × 8s 串行，阻塞感就是这么来的。UI 侧
    本来就是回调式异步（browser= fetch，桌面= worker 池），面板先画"查询中…"再落数据。
  - **顶栏标签太多放不全**：`.tabs-scroll` 原来把滚动条藏了（`scrollbar-width:none`），开十几个
    会话根本看不出还有标签。现在 4px 高、hover 才显拇指的细条（VS Code 做法），只占 2px 高度。
  - **测试**：408 用例 3837 断言全过；web / webview 双变体编译通过。`terminal_record_survives_restart`
    扩展成覆盖轮转档 + 输入日志 + `terminal_search`。实测：起 cmd → 敲 `echo alpha-live` + `dir`
    → **立刻杀进程** → 重启：`terminal.list` 有记录、`terminal.grid` 12 行完整（含中文与两个命令
    的输出）、`terminal.search "alpha-live"` 命中输出 2 处 + 输入日志 1 处。

<93>(SOLVED): cwd 真因（模型的终端工具绕过项目根）+ 工作过程合成一条流并默认展开 + webview 分隔条方向 + 每次 API 调用实时更新用量 + 新项目自动建会话 + 顶栏滚轮/中键。
  - **`git log` 读到的是 FlashSight 自己的提交（严重）**：模型工具走的是
    `deps.terminal_spawn -> TerminalManager::spawn`，**绕过了 `FsApi::terminal_spawn`**，
    而项目根 cwd 的缺省逻辑只写在后者里。于是命令在**应用进程的目录**（release 目录，
    正好在本仓库内）里跑。现在只有一个入口 `FsApi::spawn_terminal(args)`：缺省 cwd =
    会话的项目根（pid → path → meta.cwd 逐级回落）、缺省编码 = 设置里的编码，并且给
    **每个**终端（包括模型起的）分配输出日志。实测：工具调用 `git log --oneline -3` 在
    mock 项目里返回 `57a6a87 mockproj first commit`（修前是 FlashSight 的提交）。
  - **"工作过程的输出保留在外层，重新进入不再显示"**：工作过程折默认是**关**的，重开
    会话时整段过程都看不见；而且里面的"思考 / 过程说明 / 工具调用"被分成三段。现在：
    ① 工作过程**默认展开**（想收起来点头部）；② 三段合成**一条流**——思考在最上，
    过程说明和工具块按顺序交替，不再有"工具调用"这个小标题；③ 工具体**不再限高**
    （之前为了够得着横向滚动条加了 max-height，反而变成里外两层滚动），横向仍然可滚。
  - **"侧边栏拖动方向和实际方向又相反了"**：webview 的 `splitter()` 三个绑定符号全反了
    （`split` +1、`vsplit` +1、`navsplit` -1），而 wasm 适配器是对的（右侧面板分隔条在它
    **左边**，所以拖动向左 = 变宽）。统一成：split -1 / vsplit -1 / navsplit +1。
    实测：右侧面板向左拖 60px，宽度 420 → 480。
  - **上下文/缓存要按每次 API 调用更新**：循环在每次模型返回后发 `loop.usage
    {sid,in,out,cached}`，侧栏据此立刻更新上下文水位、缓存命中、本轮/累计 tokens
    （此前只有 turn.done 之后的一次 usage.session 往返）。实测：回合进行中侧栏已显示
    `上下文水位 1% (100 / 128.0K)`、`本轮 200/40`。
  - **新项目只出现在主页、不在侧边栏**：侧栏按"项目 → 会话"列出，没有会话的项目根本
    不存在。`project.open`/`project.create` 现在会给**没有任何会话**的新项目自动建一个
    空会话（已有会话的项目不动）。实测：打开 freshproj → `session.list` 返回 1 条。
  - **顶栏**：滚轮在标签条上**横向滚动**（纵向滚轮转成 scrollLeft，横向滚轮/触控板保持
    原生），中键**不再触发 Chromium 的自动滚动**（mousedown/auxclick 都 preventDefault），
    同时标签条滚动条是 4px 细条（hover 才显拇指）。
  - **测试**：411 用例 3863 断言全过；web / webview 双变体编译通过。新增
    `terminal_spawn_defaults_to_the_project_root`（缺省 cwd 必须是会话项目根）、
    `project_open_creates_a_first_session`（且重复打开不重复建）、
    `uiapp_per_call_usage_updates_the_panel`；工作过程的两个折叠用例改成"默认展开、
    收起后隐藏"，并断言不再出现"工具调用"分段标题。

<94>(SOLVED): 工作过程"跑着展开、跑完折叠" + 过程解说不再混进答案 + 工作过程滚轮穿透 + 代码预览不换行且行号对齐 + markdown 渲染/源码一键切换 + 图片/二进制预览 + 工具卡死防护（整文件读取无上限、递归 grep 扫生成目录）+ 目录列表上限。
  - **疑似 `edit_file` 卡死程序和系统**：没有找到 `edit_file` 自身的死循环（行替换是线性的、edit 数也有限），
    但找到一类**真的能把机器拖进 swap、连桌面一起卡住**的无界工作，而 `edit_file` 正好是最容易被指到的入口：
    ① `edit_file` / `write_file` / `remove_file` / `regex_replace` 都走 `read_text_file` **整文件读入**，
    **没有任何大小检查**（`read_file` 有 32MB 硬上限，这几个没有）。模型一次路径写错指到构建产物
    （几百 MB 的 exe / 上 GB 的 pdb），内存瞬间翻倍 → 系统换页 → 程序和桌面一起冻。
    ② `find_files` 的 grep 是**整项目递归**，只跳过顶层的 `.git` / `.flashsight`：`build/`、`.xmake/`、
    `.zcode/`、`node_modules/` 全被读进来并逐个解码。whaleui 的 temp 几百个文件 + build 上千个产物，
    一个 grep 就是几百 MB 的读 + 解码，CPU 打满、UI 事件被饿死——这同时解释了"temp 文件夹几百个文件，
    扫描极其卡顿"。
    现在：`read_text_file` 返回 `ReadStatus{kOk,kMissing,kTooLarge}`，默认 32MB 上限；`edit_file` 超限
    明确报"文件太大，改用终端或更小的文件"（不再谎报 not found）；write/remove/regex 同样有界。
    `find_files` 按目录名跳过生成目录（任意深度），单文件 4MB、整次扫描 64MB 预算，结果用
    `truncated` + `note` 如实说明"跳过了 build/.git/..."。`project_files` 单目录最多 2000 项 +
    `truncated`，侧栏显示"目录太大，只列出前 2000 项"。
  - **"正在跑的应该展开工作过程，跑完默认自动折叠"**：上一批把默认改成了"一直展开"，方向过头了。现在
    `ChatMsg::work_open` 默认 false（历史/重开的回合是折叠的）；本轮**新建消息时置 true**，`turn.done`
    和 `loop.interrupted` 折叠；渲染层"运行中 = 展开"（`streaming && !work_touched`），用户自己点过折叠
    后按用户的来，直到本轮结束。折叠头仍然给摘要："工作过程 · 1 步 · 1 段过程说明 完成 5.8s 13:26 ▸"。
  - **"过程输出的文字还显示在总结里，重开/切页就没了"**：同一轮解说先以 `stream.delta` 进了答案，
    轮末又作为 `assistant.interim` 到达；UI 只把它 push 进工作日志，**没有从答案里拿掉**。于是实时记录里
    它出现两遍（还当成了总结），而存储的 turn 只把解说放在 `interim` 里——重载/切页重建后自然"消失"。
    现在 `assistant.interim` 到达时把这段文字从答案尾部移除（ends-with，退化为最后一次出现），
    实时和重载看到的是同一份内容。
  - **"工作过程的小页面鼠标滚动不动，应该整页动"**：`.tb-body` 上的 `overscroll-behavior: contain`，
    而它纵向根本没有可滚内容——滚轮就"消失"在这个块里，页面不动。去掉；`.work-body .think-body` 也
    不再限高（原来 10 行小窗），整个工作过程随页面滚。实测（CDP 真实滚轮事件）：指针停在工具结果上
    滚 320px，`.history` 0 → 759（web）/ 0 → 3501（webview），`tb-body.scrollTop` 保持 0。
  - **"渲染代码有自动换行，但行号没跳"**：`.file-preview-body` 是 `pre-wrap`，行号列是 `pre`——
    长行折行后下面的行号全部错位。现在正文 **`white-space: pre`**（不折行，横向滚动），
    `min-width: max-content` 撑到最长行；行号列 **`position: sticky; left: 0`** 贴住左边。
    实测：2908px 的行宽在 399px 的面板里横向可滚，行号 1..5 始终对齐。
  - **markdown 一键切换渲染/源码**：侧栏预览里 `.md` 默认**渲染**（复用聊天的 `markdown_blocks`：
    标题/列表/代码块/链接/引用都有），头部两个小按钮 `渲染 | 源码`，当前模式是"亮着的标签"而不是按钮。
    实测：渲染下 h1 = "预览测试文档"，点源码显示 `# 预览测试文档`，再点渲染回来。
  - **二进制/图片不再按文本打开**：`project_read_file` 先按**内容**用 `stb_image` sniff 认图片
    （PNG/JPEG/GIF/WebP/BMP…；SVG/ICO/AVIF 按扩展名），返回 `kind=image` + `dataUri`（12MB 上限，
    浏览器直接画，无额外请求）；含 NUL 且不是 UTF-16（按奇偶校验）的是 `kind=binary`，只给大小；
    其余才是 `kind=text`。侧栏按 kind 分别渲染 `<img>` / "二进制文件，没有可显示的文字。 (264 B)" /
    代码视图。实测：`dot.png` → `data:image/png;base64,`，`naturalWidth=1`；`blob.bin` → 二进制提示。
  - **测试**：413 用例 3889 断言全过；web / webview 双变体编译通过。新增
    `project_read_file_kinds`（文本/图片/二进制/UTF-16 四态）、`find_files` 跳过 `build/` 并给出 note、
    `edit_file` 拒绝 33MB 文件、`uiapp_interim_moves_narration_out_of_the_answer`（解说从答案移到工作日志，
    turn.done 后折叠）；两个工作过程折叠用例改成"运行中展开、结束后折叠、点开可见"。

<95>(SOLVED): webview 桥接泄漏与逐节点 IPC（"界面卡死/内存暴涨"的排查结论）+ 侧栏不递归 + 工作过程改成"工具在前、解说与思考在后" + 子代理记录补上工具名 + todo 悬浮清单。
  - **"放了一晚，电脑直接重启了"的排查**：事件日志给出的是 **BugCheck 0x0000010E
    (VIDEO_MEMORY_MANAGEMENT_INTERNAL)**——显卡驱动崩溃，不是用户态 OOM（16:50 异常关机，17:02 重启，
    dump 在 `C:\Windows\Minidump\110326-22062-0*.dmp`）。同一天 9:03/9:08 的 Resource-Exhaustion
    (事件 2004) 把 `flashsight-webview.exe` 报成占用 52GB，但实测那是**固定保留的虚拟地址空间，不是增长**：
    • 一个 hello-world 级 mingw 程序在这台机器上就保留 4.39GB（4GB 的那块区域，工具链/加载器行为）；
    • WebView2 再保留 32GB + 16GB 两个 cage，进程启动即 56GB VirtualSize，私有提交只有 7.5MB；
    • 40 轮工具调用的压力回合里，本进程私有内存 12→16MB、WebView2 进程组 ~2.0→2.1GB 后回落，
      回合结束空闲 60 秒内存不涨。
    结论：2004 事件里的 52GB 是 VirtualSize（Windows 按它报"最大虚拟内存使用者"），不是提交；真正的重启
    是 GPU 驱动 bugcheck。驱动该更新；若再复发，minidump 能指认具体驱动。**但这不代表桥接没问题**：
    同一轮排查找到了三处真实的泄漏，全部修掉：
    ① 每个弹窗都在 document 上装一个 mousedown 监听（`outside`），弹窗节点销毁后监听永远不删，
      闭包把**整棵游离的弹窗子树**留在内存里。现在只有一个全局 dismiss 分发器 + 节点表，断开即清。
    ② `bind_outside_click` 在弹窗/模态开着时**每次 render 都调用**（每秒几十次），旧实现只覆盖
      `node → id` 映射，旧回调永远留在 `outside_cbs_` 里。现在同一 popup 先删后加，`remove()` 时一并清理。
    ③ C++ 的 `Slot` 在 `remove()` 后只置 `valid=false`，**文本/值字符串还留着**；转录里被替换掉的
      节点把最后一版内容带进坟墓。现在直接重置整个 Slot。
    另外把"沟通"本身收紧了：每个 DOM 写原来都是一次 `ExecuteScript`（COM 跨进程），一帧成百上千次；
    现在 adapter 把一帧的结构/内容写**攒成一个脚本**，`UiApp::render` 在 patch 后 flush 一次，
    动效/焦点/滚动这些必须立即可见的操作仍然即时发。
  - **"文件夹搜索为什么递归，如果是侧边栏就过分了"**：全代码库只有一处 `recursive_directory_iterator`，
    就是模型工具 `find_files`（上一批已经加了生成目录跳过 + 单文件 4MB / 整次 64MB 预算）；
    侧栏文件面板走 `project_files`，是**单层 listdir**、最多 2000 项，永远不会递归。可以放心。
  - **工作过程顺序**：之前是"工具块和过程解说交替"。真实的一轮绝大多数是**一堆工具调用 + 一段话**，
    所以现在顺序固定为：工具块（按调用顺序）→ 过程解说 → 思考（最后）。折叠头不变。
  - **子代理记录**：一条 assistant 消息同时有文字和工具调用时，以前只在"没有文字"的情况下显示工具名；
    现在两者都显示（文字 + `工具调用: a, b`）。
  - **todo 悬浮清单**：`todo.updated` 以前只弹一个 toast，UI 根本没有列表——模型能加待办但什么都看不到。
    现在：右上角悬浮"任务清单"（进度 done/total、逐项状态、收起按钮），与左侧"任务规划"浮窗分开；
    composer 里只在存在清单时出现"清单"按钮（可重新打开）；事件实时更新，重开会话由新接口
    `session.todos` 从宿主内存取回（父会话与子代理的清单按 owner 隔离，不会被子代理覆盖）。
  - **测试**：416 用例 3907 断言全过；web / webview 双变体编译通过。新增
    `uiapp_todo_panel_shows_model_checklist`、`uiapp_work_process_puts_thinking_last`（工具 < 解说 < 思考）、
    `uiapp_subagent_transcript_shows_tools_with_text`。实测：浏览器与原生窗口各跑一轮真实回合，
    清单浮窗出现/收起/重开/重载后仍在，工作过程里工具块在解说之前。

<96>(SOLVED): 工作过程顺序按"到达顺序"回正（不是分组）+ 隐藏窗口停止绘制并暂停全部动画 + 流式重绘降到 60ms + 运行中只保留最近 120 步。
  - **顺序是我理解错了，改正**：上一批把"工具 / 解说 / 思考"分成了三段，这不是要的。要的是**一条按到达顺序的流**：
    每轮的过程解说（interim）照旧出现在它那轮工具调用**之前**（loop 就是轮末先发解说、再执行工具），
    思考没有新的工具调用可挂时**追加在流的末尾**，之后若再来工具调用就自然落在它下面。
    现在的实现就是这个顺序（`uiapp_work_process_puts_thinking_last` 断言 解说 < 工具 < 思考）。
    附注：目前 provider 层只**发送** reasoning effort，并不解析响应里的 reasoning 内容，所以界面上看到的"思考"
    其实是模型轮末的过程解说；将来一旦按轮捕获真正的 reasoning，它也会插进同一条流里对应的位置，而不是单独成块。
  - **"跑了任务才卡死、平时不卡"→ 把常驻的 UI 负载压下来**（显卡驱动是否背锅无法在本地证实，但下面这些是
    运行一整晚时真实存在的持续负载，且与"只有跑任务才出事"完全吻合）：
    ① **隐藏/最小化/被完全遮挡时不再绘制**。`IDom::hidden()`（wasm 读 `document.hidden`，webview 由
    可见性事件推送镜像）为真时：`paint()` 只记一个待绘标志、`pump()` 直接返回；`stream.delta` / `tool.*` /
    `interim` 全部走这条路径。以前窗口在后台时仍然按 16fps 全量重建转录并跨越进程发 DOM 写——
    跑一整晚就是几个小时的纯浪费。安全阀：隐藏时仍然 **0.5Hz** 补一帧，防止某个引擎一直报 hidden 把界面冻住。
    ② **CSS 动画在隐藏时全部暂停**（`html.fs-asleep *` 的 `animation-play-state: paused`）：spinner、光标闪烁、
    转圈之类本来会在 GPU 上以 60fps 一直转，看不见却一直消耗显存/合成资源——iGPU 上这正是"纹理无限增生"的
    常见来源。两个 adapter 都在 visibilitychange 时切换这个 class。
    ③ **流式重绘从 25ms 提到 60ms**（约 16fps）：每次重绘都要重新解析增长的 markdown、重新栅格化整列；
    一整轮下来少 4 倍的 DOM/GPU 工作量。文本观感没有区别。
    ④ **运行中只渲染最近 120 步**工具块，更早的显示一行"更早的 N 步已省略（本轮结束后可展开查看全部）"。
    以前一轮几百个工具调用时，转录越来越高、每帧都要走/画整列；结束后（streaming=false）仍然全量渲染，不丢内容。
  - **测试**：416 用例 3907 断言全过；web / webview 双变体编译通过。隐藏窗口行为实测（CDP 覆写 `document.hidden`
    + visibilitychange）：`fs-asleep` 类正确切换，后台时 DOM 只以 0.5Hz 更新（3 秒内只有一次批量变化），
    恢复可见后立刻追平。原生窗口实测：清单浮窗、工具/解说顺序（解说在工具前）都正常。
  - **没改的部分**：<95> 里的三处桥接泄漏修复与逐帧批量 IPC 保持有效（它们才是"跑久了内存涨"的实证部分）；
    如果你的机器还复发，请把 `C:\Windows\Minidump` 里最新的 dmp 与现场的 GPU/驱动版本给我——0x10E 的
    dump 能直接指认是哪个驱动模块挂的。

<97>(SOLVED): 回退 <96> 的渲染侧优化（浏览器本来就会做）+ 修掉 patch_children 的 O(n²)（历史大了进入卡顿/复杂度爆）+ 回到会话时"跟着底部"而不是旧像素 + 桌面事件队列加上限 + 资源日志。
  - **"渲染相关的优化是无用功"**：接受。隐藏窗口的浏览器侧节流/动画暂停本来就由引擎处理，本次把 <96> 里那几条
    回退干净：`IDom::hidden()`、`paint()`/`hidden_paint_`、`fs-asleep` CSS、60ms 重绘地板（回到 25ms）、运行中
    120 步上限。工作过程的**到达顺序**保持（解说在工具前、思考追加末尾）——那是显示语义，不是性能优化。
  - **"history 大了进入会卡，然后在顶上而不是底下"——两个真 bug**：
    ① `patch_children` 里三处"每个旧子节点扫一遍所有新子节点"的嵌套循环（丢节点、子序列判断、插入新节点），
    每次重绘对**任何**子列表都是 O(n²)，转录就是最大的那个。几百条消息时每次重绘要做上百万次节点比较，
    所以"百元素级别的 DOM 不应该卡"——卡的不是 DOM，是这三段。改成 `unordered_set` 按节点 id 判断成员，O(n)。
    实测（600 回合的会话，30 条/页）：打开 356ms 且落在底部；连续加载 8 页旧历史，每页 61→78ms（30→270 条消息，
    基本线性）；270 条消息时展开一个折叠块的重绘 4ms。
    ② 回到会话时，代码无条件用**上次保存的像素偏移**恢复，哪怕离开时视图是"钉在底部"的（`hist_follow`），
    于是会话变长后那个旧偏移只落在中部甚至顶部。现在 `hist_follow` 为真（或没有有效偏移）就滚到底部，
    只有"上次是滚动到中间看历史"才恢复精确偏移。原有同帧恢复用例补上 `hist_follow=false` 的语义。
  - **工具 ↔ UI 的衔接（你怀疑的那条缝）**：先回答 HTTP 的问题——**桌面/webview 版不走 HTTP**：
    `main.cpp` 在 `FS_UI_WEBVIEW` 分支直接 `run_webview_ui`，UI 用进程内 `NativeBackend` 调 FsApi，
    根本不启动本地服务器（注释也写明了这是刻意设计）。所以"某次工具调用把端口挤占"在原生版不成立；
    端口/SSE 只存在于浏览器版。**但这条缝上确实有一个无界缓冲**：`NativeBackend::queue_` 没有任何上限，
    UI 线程一旦被卡住（例如上面那个 O(n²) 让一次重绘变成几秒），工具事件会一直堆积，长得和"工具调用触发的
    内存增长"一模一样。现在队列上限 20000 条，超限时丢弃**最旧的展示类事件**（stream.delta / tool.update /
    interim / terminal.output / subagent.started——回合本身由 loop 落盘，turn.done/切页会重读），
    生命周期事件（turn.done、loop.interrupted、permission.prompt…）永不丢。
  - **下一次复发的取证**：设置 `FS_RES_LOG=1` 启动原生版，每 30 秒往 `%TEMP%\flashsight_res.log` 写一行：
    msgs/tools/msg_nodes/views/details/subagents/ops/todos/terms/term_bytes + `handles=` + `pump_gap_ms=`
    （pump_gap 是两次 50ms tick 的实际间隔，UI 线程被卡住时会暴涨）。下次真出现"跑任务卡死"，
    这行日志会直接指出是句柄涨、某个容器涨，还是 UI 线程被堵住——不用再猜。
  - **测试**：416 用例 3907 断言全过；web / webview 双变体编译通过；大历史实测数据见上。

<98>(SOLVED): 过程解说按"到达时的工具数"落位（多工具轮次不再错位）+ 规划与清单合一 + 子代理引导移到详情页且不再穿透 + 打开记录不再触发折叠 + 历史按消息锚定 + 慢事件日志。
  - **"新的思考跑到了上一个工具下面"的真因**：`assistant.interim` 是"每轮一条"，但一轮里可以有多个工具调用；UI 用
    "解说序号 <= 工具序号"来摆放，于是第二轮的解说明明应该排在第一批工具之后，却被放到了第 2 个工具之前。
    现在循环在发解说时带上**当时已经执行过的工具数**（`assistant.interim {tools:N}`），落盘时存成 `interimAfter`
    数组；UI 按"解说 k 排在工具 anchor[k] 之前"摆放，旧数据没有 `interimAfter` 时退回按序号（兼容）。
    这样就是纯到达顺序：一批工具、解说、又一批工具，解说永远紧跟在它到达时的位置。
  - **规划与 todo 重复**：两者都在回答"这轮在做什么"，同时显示等于把同一批步骤画两遍。现在**只留一个视图**：
    新的规划到达就清掉清单；新的清单到达就关掉规划浮窗（后端的规划树不动，auto-continue 不受影响）；
    composer 里也只有一个按钮（有清单显示"清单"，否则显示"规划"）。
  - **子代理引导移到详情页**：概览卡片是"点一下打开记录"的整卡点击区，输入框放在卡片里必然被点击穿透跳走。
    现在概览卡片只留"取消"，`引导/追加任务` 输入框在**详情页**（运行中用 steer，已结束用 followUp；
    草稿按子代理 id 存在详情状态里）。
  - **卡片内控件不再冒泡**：两个 DOM 适配器在 click 监听里增加一条通用规则——`evt.target.closest('[data-no-bubble]')`
    就直接返回，不执行所在行的点击。已标记：工具行的"打开记录"（它以前同时打开记录并翻转折叠，点一次变两次）、
    子代理卡片的操作区。
  - **历史滚动锚定**：新增 `IDom::scroll_anchor()`（拖动时算出"顶部是哪条消息"）和 `scroll_into_view()`；
    离开会话时同时保存顶部消息的 uid（`hist_anchor_uid`），回来时优先把**这条消息**滚到顶部，像素偏移只作兜底；
    钉在底部时仍然直接到底。浏览器端可同步测量，原生端只有一帧滞后的镜像，因此原生回退到像素（已注明）。
    实测（600 回合会话）：滚到 3522px（顶部是第 13 条消息），切到别的会话再切回来，位置仍是 3522 / 第 13 条。
    **历史分页策略没变**：首选页 30 条，往上滚按需加载，之前的 O(n²) 修复才是"打开就卡"的原因。
  - **慢事件日志**（针对"发出工具调用后立马卡死"）：`FS_RES_LOG=1` 时，任何一次后端事件处理（含其中的重绘）
    超过 500ms 就写一行 `[slow] event=tool.update ms=…` 到 `%TEMP%\flashsight_res.log`，和周期性的
    `[res]`（容器大小 / handles / pump_gap）配合。下次再"刚发完工具调用就卡"，日志会直接指认是哪个事件、
    卡了多久——这比继续猜测可靠。
  - **测试**：419 用例 3922 断言全过；web / webview 双变体编译通过。新增
    `uiapp_work_notes_follow_tool_anchors`（3 个工具 + 锚点 0/2 的解说位置）、`uiapp_plan_and_todo_are_one_checklist`、
    `uiapp_inner_controls_do_not_bubble`。

<99>(SOLVED): 卡片内控件穿透的二次修正 + 挂起改成"跑完当前回合再停"（中止才是硬停）+ edit_file 允许省略 start（不再退回 file_regex）+ 完成的清单直接删掉 + 会话行按 pid 刷、切会话补一次状态刷新 + 慢渲染日志、资源日志默认开启。
  - **子代理记录又点不开**：上一批的 `data-no-bubble` 守卫用了 `closest()`，而 `closest` **也匹配监听绑定的那个元素
    自己**，于是"打开记录"按钮自己的点击被自己吞掉（既没穿透也没动作）。现在只有"祖先带有标记"时才拦截
    （`marked !== el`），按钮自己的处理器正常执行，折叠也不会被连带翻转。
  - **挂起语义**：按你的定义改成分开的两件事——**挂起 = 优雅**：正在进行的那次模型调用照常跑完，它请求的工具照常
    执行，然后在**下一次模型调用之前**停下（`loop.state suspended`，可以恢复）；**中止 = 硬停**：新增
    `session.interrupt`（`AgentLoop::abort_requested_`），它通过 cancel 谓词真正中断流式回复并把已产生的部分
    停车。之前两者用同一个 suspend 标志，所以点挂起看起来像"中断了当前轮"。
  - **edit_file 总是失败**：模型发的是 `{"end":7051,"expect":...,"newText":...}`（**没有 start**），旧校验把缺省
    当成 0 直接拒绝（`bad line range: start=0 end=7051`），模型于是退回用不一定安全的 `file_regex` 改文件。
    现在：省略 start 时按 `expect` 的行数把起点推出来（start = end - lines(expect) + 1；没有 expect 就只改 end
    那一行），`start: 0` 视为第 1 行；schema 里 start 不再是必填，描述写清了这三种情形。
  - **完成的清单**：全部打勾后清单**直接从宿主里删掉**（`todo_op` 检查后 pending==0 就 clear 并广播空列表），
    重进会话不会再把它重建出来；`erase` 之前漏发事件，顺手补上。
  - **"打开别的会话，这个会话的运行中标识就没了"**：切会话后补一次 `mark_sessions_dirty()`，让侧栏立刻按后端的
    `running` 重读（之前要等某个事件碰巧触发刷新）。同时把 `load_sessions` 的回包**按 pid 定位项目**：项目列表按
    活跃度重排过，用旧下标写回会把 A 项目的会话行写到 B 项目上（行上的圆点/运行状态错位）。
  - **卡死取证**：`%TEMP%\flashsight_res.log` 之前只有我测试时的那几行——你那轮没有开 `FS_RES_LOG`，所以没有数据。
    现在原生版**默认就写**这个日志（`FS_RES_LOG=0` 可关）：每 30 秒一行容器大小/handles/pump_gap；并新增
    **慢渲染日志**——任何一次 `render()` 超过 200ms 打印 `[slow] render ms=… msgs=… tab=…`（wasm 里进浏览器
    控制台，原生进 stderr）。下次"点一下卡几秒"，日志会直接说是哪个渲染、多少条消息。
    另外这次针对 600 回合的大会话实测：打开一页（30 条）渲染没有出现 >200ms 的条目，说明 <97> 的 O(n²) 修复
    之后单页渲染是快的；真正需要取证的是你那次的具体现场。
  - **测试**：421 用例 3939 断言全过；web / webview 双变体编译通过。新增
    `loop_suspend_finishes_round_then_parks`（挂起后本轮工具照跑、不发下一次模型调用）、
    `edit_file_derives_missing_start`（省略 start / start=0 两种写法）；两个"停止生成"用例改用 `interrupt()`。

<100>(SOLVED): 卡死的真因（634 个工具行每帧全量重建 → 记忆化）+ edit_file 的 CRLF 校验与默认 LF + 发送后迟迟看不到内容。
  - **资源日志抓到了现场**：`[res] … msgs=22 tools=634 msg_nodes=22 … terms=195 handles=≈470-536
    pump_gap_ms≈60`。也就是**一条消息里 634 个工具块**（WhaleUI 那类任务），而界面在流式输出时每个增量/每个
    工具事件都会重建整条消息 = 复制 634 行的字符串、新建 634 个子树；一轮下来是 O(N²) 的分配。这正是"发完工具
    调用就卡、界面卡死但后台还在跑、那一轮最后跑完"的机制——不是显卡驱动。`pump_gap_ms` 一直 ≈60ms 说明发生
    卡顿时 UI 线程是在做这堆重建，而不是被锁住。
    修复：新增 `tool_block_cached`，按 `(key, rev, 输入/返回/摘要长度, 展开态, running/ok)` 记忆化工具行——没变
    的行直接复用同一个 VNode（和聊天消息的 msg_nodes_ 同一思路），缓存上限 4000 条；`ToolBlock::rev` 在
    tool.start/tool.update 时递增，保证变了的行会重建。每帧成本从"O(工具数) 的字符串拷贝"降为"未变的行 O(1)"。
  - **edit_file 的 "expected text does not match lines 1797-1798"**：`actual` 用**文件自己的换行**拼出来（CRLF），
    模型的 `expect` 用的是 `\n` —— 内容一样也判不符。现在两边**都去掉 \r 再比较**；并且按你的要求把
    `lineEnding` 的默认值从 `preserve` 改成 **`lf`**（编辑/写入后统一成 `\n`，`crlf`/`preserve` 仍可显式指定），
    原来的 `edit_preserves_crlf` 用例改成 `edit_normalises_crlf_to_lf`。
  - **"输入后迟迟看不到结果（包括加载中）"**：发送后用户消息与"运行中"都在 UI 线程上，而 UI 线程正卡在上一轮
    几百行的重建里，所以连"加载中"都出不来。工具行记忆化之后这条路径恢复即时（同样是上面那个根因）。
  - **两个实例同时跑**（webview 跑 WhaleUI、web 跑 WhaleJS）：它们各自是独立进程，但**共用同一个数据根**时，
    同一项目/会话的文件会被两个进程同时读写，持久化会互相覆盖（状态"看起来不对"）。建议两个实例用不同的
    `--root`，或者只开一个。这一条是使用约束，不是代码 bug。
  - **测试**：423 用例 3946 断言全过；web / webview 双变体编译通过。新增
    `uiapp_tool_rows_are_memoised`（未变行返回同一 VNode、变了重建）、
    `edit_file_matches_expect_across_line_endings`（CRLF 文件 + \n expect 能改，且默认写成 LF）。

<101>(SOLVED): 工作过程第二次点不开 / 继续按钮失效（缓存 VNode 复用已销毁的子树）+ 假终端 / 空转 / 首字等待 / 清单与规划。
  - **工作过程只能点开一次**：`tool_block_cached` 记忆化的行在收起时，退场动画会把 DOM 节点从页面移除，而缓存仍持有
    那些 VNode —— diff 以为它们还挂在树上。第二次展开时 patch 的目标已经不在文档里，事件与可见性都失效。修复：新增
    `ChatMsg::work_seq` 作"折叠代"，收起/展开以及 `turn.done`/`loop.interrupted` 都递增；缓存键带代，外层行节点也
    key 成 `"tb:<gen>:<key>"`，旧代的节点不再被复用。**对已移除节点做 patch/绑定在适配器里是未定义行为，这也是闪退的
    候选机制**（闪退本身没复现，这次一并消除该来源；原生版仍默认写资源日志，下次能直接抓现场）。
  - **"任务出错"里的继续点不动**：`continue_task("")` 之前会追加一条空 user 消息、或要求 loop 处于 parked。现在空指令
    直接接着已保存的 transcript 继续（不插空消息），并清掉中止/挂起标志；什么都没保存时才报 "nothing to continue"。
  - **任务规划与清单重复**：新增 todo 时宿主清空 plan（`plan_get`/`plan_update` 写空 + 广播 `plan.update` 空）；界面只
    在没有清单时显示规划浮窗，输入框只留一个控件（有清单显示"清单"，否则"规划"）。完成全部勾选后清单本身也从宿主删掉。
  - **侧栏/清单不响应式**：切标签页后补一次 `load_side_tab(active_side)`（之前只重载会话，侧栏停在旧数据）；
    `mark_sessions_dirty()` 让会话行按后端 `running` 立刻重读；`load_sessions` 回包**按 pid 定位项目**（项目按活跃度
    重排，用旧下标写回会把 A 的会话行写到 B 上）。
  - **自动轮 5 次空转**：`should_auto_continue` 现在清单优先于规划——有未完成项才继续，全完成就停；清单为空时只有模型
    显式要求继续才继续。状态提示跟着循环状态实时刷新。
  - **首字延时像卡死**：发送时立刻插入一条 streaming 占位消息，正文渲染 `.turn-waiting`（spinner + "正在请求模型…"），
    不再等第一个 token 才有反馈；文案入 i18n 表。
  - **WhaleUI 的 195 个假终端**：227 条记录里只有 1 个日志文件。前台命令的输出在 `spawn` 之后立刻被 drain，而日志路径
    是稍后才绑定的，那段输出没有落盘。现在 `TerminalManager::set_log_path_fn` 在 `create` 时就绑定（子进程启动前），
    `append_terminal_log` 在映射里找不到时回查注册表；`terminal_list` 只列活着或日志确实存在的记录（带 `logExists`），
    最多 50 条、新的在前。点进去不会再是空文件。
  - **edit_file 的 "expected text does not match"**：`expect` 两侧去 `\r` 已在 <100> 做了；这批把 schema 的 `required`
    改成 `["newText"]`（`start` 可选，缺省时按 `expect` 行数推导），模型不必再退回不安全的 `file_regex`。
  - **测试**：424 用例 3957 断言全过；web / webview 双变体编译通过。新增 `loop_continue_with_empty_guidance`（出错后
    空指令继续、不插空 user 消息）、更新 `uiapp_tool_rows_are_memoised`（缓存带折叠代）等 3 个受占位消息/缓存影响的用例。

<102>(SOLVED): 事件归属改为框架级 + 规划=文档（三层：任务列表/规划/工作流）+ 首字读秒 + 中转重试 + 缓存命中 + 补全/回底。
  - **事件穿透改成框架规则**：适配器里每个元素自己的 click/dblclick/contextmenu 处理完就 `stopPropagation()`——
    事件属于**最内层**的 handler，外层行不再收到。删掉了所有 `data-no-bubble` 标记和两处 `closest` 补丁：以后任何
    新控件都不需要记得加属性。真实浏览器里工作过程连续开/关 4 次：open/closed/open/closed。
  - **删掉规划小窗**：没有 `plan-float`、没有输入框里的"规划"按钮、没有 `ui:plan` 命令、没有 plan 步骤解析和评审面板。
    唯一进度视图是任务清单悬浮窗（右侧）。
  - **规划重新定义为文档（addon2 三层）**：任务列表(todo，本轮) - 规划(plan，**文档** `<project>/.flashsight/plans/<sid>.md`)
    - 工作流(workflow，流水线，用户批准)。`plan_update` 写整篇 markdown（`content`）或只改状态（`status: active|done`）；
    `plan_get` 返回 {exists,status,content,path}。模型每轮从文档拆出 todo，全部做完必须 `status="done"`；运行时提示块
    只报"文档存在/路径/状态"，正文让模型用 plan_get 读（文档上限 64KB）。删掉了"清单优先于规划""新的清单清空规划"
    这类概念混淆的逻辑——两者是不同层，不是同一个东西的两个视图。
  - **自动轮**：有未完成 todo → 继续；否则规划文档仍 active（且正文非空）→ 继续；都没有 → 停。另加空转保护：
    **自动轮如果一次工具都没执行，就不再继续**（这正是"连续 5 次模型输出当前没有新的指令"的机制）。
  - **首字等待**：删掉"正在请求模型…"这行新提示；发送时立刻插入 streaming 占位消息，消息自带的 spinner+读秒
    立即出现（`turn-live`，每秒刷新）。回车发送后强制贴底（`hist_follow=true` + send 后 scroll_to_bottom）。
  - **中转断联重试**：`RetryPolicy` 默认改为 3 次重试、1s/2s/4s 退避（网络/超时/5xx）；**已经吐出内容的那次不重试**
    （重放会把屏幕上已有的半截回答再打一遍）。流式 usage 的缓存字段补全：DeepSeek `prompt_cache_hit_tokens`、
    OpenAI `prompt_tokens_details.cached_tokens`、Anthropic `cache_read_input_tokens`；只有 miss 时用
    prompt - miss 推导。新增 `cacheKnown` 区分"命中 0%"和"供应商没报"—；命中率 = 缓存输入 / 总输入。
  - **路径补全**：无匹配就关闭（空菜单不再挡在输入框上）；回包只在"当前仍在输入同一个片段"时生效，写完路径去编辑
    别的文字时迟到的回包不会再把它弹出来。
  - **测试**：426 用例 3954 断言全过；web / webview 双变体编译通过。新增
    `provider_stream_usage_reports_cache_hit`（DeepSeek/OpenAI 两种字段）、`provider_retries_a_dropped_relay`（3 次内
    成功）、`provider_does_not_retry_after_partial_output`（已输出不重试）、`loop_auto_stops_after_empty_round`；
    规划用例改为文档形态（写入/只改状态/驳回删文件）。

<103>(SOLVED): 工具行展开/折叠后点不开 + todo 按钮常驻 + 会话打开被余额探测锁住 + 模型用 todo 的短提醒 + 用量环形图/总 token + 供应商面板去壳。
  - **工具行第二次点不开**：工作过程本身已经用折叠代修好了，但**单个工具块**的展开体是另一处：`tool_block_cached`
    把"展开态"的节点缓存起来，折叠时详细体被移出 DOM，再展开又命中那个旧节点，diff 以为 body 还在——于是点不动。
    修复：每次展开/折叠都把该工具行的 `rev` 递增（它本来就是缓存键的一部分，`ToolBlock::rev` 的契约是"每次变更都
    递增"）。浏览器里对同一行连续点 4 次：open/closed/open/closed。
  - **todo 按钮**：之前只在有清单时出现，删掉规划按钮后就彻底找不到了。现在"清单"按钮**常驻**输入框工具栏；空列表
    点开显示"暂无任务（模型会在这里记录本轮步骤）"。
  - **进入会话很久才加载**：真因是后端锁。`UiApi::call` 给除 `session.send`/`tool.invoke` 外的所有方法都套了全局
    递归锁，而 `provider.balances` 会并行探测每个供应商、最长 5 秒——这段时间里 `session.info`/`session.turns`
    全被堵住，界面先显示空会话。修复：`provider.balances` 也从全局锁排除，它只在**快照供应商列表**的瞬间取锁，
    网络探测在锁外跑。实测：余额探测进行中（1.26s），`session.turns` 34ms 返回。
  - **模型不积极建 todo**：长上下文里系统提示会被"遗忘"。运行时块**每轮**追加一行极短提醒：
    "记住以上准则：多步任务先用 todo_add 记步骤，完成一项就 todo_check；长任务维护规划文档。"（中英双语）
  - **用量统计**：按模型从条形改成**环状图**（conic-gradient 圆环 + 中心总 tokens + 右侧图例和百分比，超过 7 个
    模型合并为"其他"）；顶部指标新增"总 tokens"；表格的"缓存"列换成"总 tokens"（输入+输出）。
  - **供应商页**：模型列表外面那层带边框/背景/内边距的卡片 div 和小标题"模型"都去掉了，列表现在和表单/其他表格
    同一宽度、同一基线，不再"小一圈"。
  - **测试**：426 用例 3971 断言全过；web / webview 双变体编译通过。浏览器验证：工具行 4 次开合、清单按钮存在、
    环形图 1 个 + 2 条图例 + 中心 4.0K、表头为 模型/输入/输出/总 tokens/成本（无缓存列）。

<104>(SOLVED): 工具行展开态缓存重开失效 + 用量页余额/额度删除 + 准则单行 SYSTEM 引用 + todo 会话级持久化 + 失败红点按已读持久化 + 侧栏标签中键关闭/拖拽落点。
  - **工具行"展开→折叠→再展开"点不开**：`tool_block_cached` 把展开态的节点也缓存了，而折叠时详细体已经从 DOM 移走；
    第三次展开命中旧节点，diff 以为 body 还在。修复：展开/折叠时把该工具行的 `rev` 也递增（缓存键的一部分），
    每代节点独立。浏览器里同一行连点 4 次：open/closed/open/closed。
  - **余额 / 额度**：从用量页和侧栏一起删掉（连同自动探测），之前那句"小一圈"就是 `.usage-balances` 的 12px 内边距
    把卡片缩进了一圈。现在用量页只有：总计指标（含总 tokens）、按天、按模型环形图、明细表。
  - **准则提醒**：运行时块每轮只加一行 `SYSTEM: 记住上面的【准则】。`（英文 `[RULES]`），指向全局系统提示里带标记
    的一节；不再复述 todo 的具体做法（可能不止 todo，而且两处容易漂移）。
  - **todo 跟随会话**：查满最后一项不再清空列表；列表写 `<session>/todos.json`，重启后 `session.todos` 仍能加载
    （实测：跑一轮 todo_add → 杀进程重启 → 列表仍在）。本轮 todo 在运行时块里仍然逐项列出，全部完成也保留。
  - **失败红点重启后复活**：已读时间以前只存在 UI 进程的内存 map 里。现在写 `<session>/seen.at`（独立小文件，**不碰
    full.json 的 mtime**——红点比较的就是 mtime 与已读时间），`session.list` 返回 `seenAt`，UI 启动时用它初始化；
    打开会话/回合在眼前结束/中断都会写。新增 `addon2_session_seen_survives_restart`（写标记后 updatedAt 不变）。
  - **侧栏标签**：中键关闭（新增框架事件 `kAuxClick`，三套适配器都映射 auxclick 且只认 button=1）；拖拽排序改为
    **按落点在目标标签的左/右半边决定 before/after**——原实现 `ti-1` 让相邻两个标签互拖变成 no-op，所以看起来
    "拖不动"。换行溢出保持原样。浏览器实测：把"用量"拖到"子代理"右半边，顺序变为 [子代理, 用量]；中键关闭后
    只剩 [用量]。上层标签条同样支持中键关闭。
  - **测试**：427 用例 3960 断言全过；web / webview 双变体编译通过。

<105>(SOLVED): 运行中标识被本地状态覆盖 + 继续按钮阻塞/不消失 + 切页面后工具点不开（缓存跨页复用）+ 余额区块恢复并对齐 + 结尾时间/读秒/可选中。
  - **项目列表"运行中"又没了**：`live_session_row` 对当前会话执行 `row.running = 本地 turn_running`，把后端快照里的
    running **覆盖成 false**——从项目列表打开一个正在跑的会话时（UI 没看到 turn.started）就显示空闲。现在本地活状态
    只能**加**（true），不能抹掉后端事实；只有挂起/中断才置 false。这是"瞎耦合"的典型：本地缓存状态盖掉了权威状态。
  - **任务已中断 / 继续**：
    1. `session.continue`（和 `session.resume`）跑的是整轮任务，却没被排除在 UiApi 的全局后端锁之外——点一次继续，
       整个界面被锁到那一轮结束，所以"点很多次才好"。两者已加入排除列表（与 session.send 同规则）。
    2. 中止恰好落在工具轮边界时，loop 原来也发 `loop.state=suspended`，界面只出"恢复"不出"任务已中断"条。现在边界处
       区分 abort（发 `loop.interrupted`，带 resumable）与 suspend。
    3. 继续按钮点下即隐藏（乐观），失败再恢复原条；`loop.resumed` 也会清掉。实测：中断出现条 → 点继续 400ms 后条消失、
       回合已在跑、不再复现。
  - **切页面后工具调用点不开**：不是"绑定/preventDefault"的问题，而是缓存跨页复用：消息 VNode（`msg_nodes_`）和工具行
    （`tool_block_cached`）在切走时 DOM 已被整页移除，切回时把这些"自信还挂着"的旧节点塞进新页面，子节点不会被重新
    插入，事件自然不生效。`load_session` 现在先丢掉该会话的消息缓存并清空工具行缓存（`tool_block_cache_clear()`），
    重新构建页面。浏览器实测：打开工具 → 切到另一个会话 → 切回 → 再点同一条工具，详细体正常展开。
  - **余额/额度恢复**：上一批理解错了——要删的是"小一圈"的外层内边距，不是区块。用量页和侧栏的余额区块都恢复，
    `.usage-balances` 的 12px padding 去掉（只留顶部 12px），卡片与上表左边缘对齐（实测偏移 0px）。
  - **chat 结尾时间**：助手消息不再显示"刚刚"这个发送时间，只显示**结束时间** + 总时长（开始时间在工具调用里有）。
    中断时 `ended_at` 用当前时刻；`fmt_duration` 改为整秒（不再 0.1s）。
  - **那几个时间/状态文字不能选中**：`.msg .meta` 与 `.panel-tabs` 加 `user-select: none`；拖标签时 mousedown
    `preventDefault()`，避免拖动过程选中文字（这可能就是拖动"失败"的来源）。
  - **测试**：427 用例 3991 断言全过；web / webview 双变体编译通过。

<106>(SOLVED): 侧栏标签按文字也能拖 + 运行中状态卡死（后端权威+看门狗）+ 终端只留"标记/长时间"+ 项目卡片宽窄两种溢出策略。
  - **标签拖不动（鼠标在文字上）**：webview 适配器的 mousedown 只接受 `ev.target` 本身就是标签，按在标题文字（span）上直接
    return——所以"放文字上根本拖不了"。现在和 wasm 一样向上爬到 `.tab/.ptab` 再开始拖。选中文字的问题也继续由
    `preventDefault()` + `user-select:none` 兜住。
  - **会话一直显示"运行中"（实际早结束）**：状态是后端权威，但界面只在事件边沿刷新 session.list；漏一个事件，旧的
    running 就一直留着（上一批还改成"本地只能加 true"，放大了这个问题）。现在 pump 里有**看门狗**：只要还有任何一行
    看起来在跑，就每 2 秒重读一次 session.list 和当前会话 loopState；后端说结束了，圆点就自己灭。空闲时零开销。
  - **终端记录太多**：不再把所有模型命令都当记录。规则：用户终端 / 后台终端 / **有 label 的（标记过的）** / 运行 ≥60s
    的才保留；普通前台 `terminal_exec` 快速结束的，退出时删除日志并从列表过滤。`terminal_list` 应用同一规则（旧记录
    也一样）；打开会话不再预加载终端列表，只在终端抽屉打开/新建终端时读取（"不用默认把所有终端都加载上来"）。
  - **主页项目卡片**：左右两栏模式给会话列表固定最大高度（360px）内部滚动；上下两栏（窄容器）保持**展开**显示全部、
    由标题行整体折叠（默认展开）。浏览器实测：宽 360px/auto、窄 none/visible、窄下点头部整块收起、切回宽仍显示。
  - **测试**：427 用例 3995 断言全过（新增：未标记的快速命令不进列表）；web / webview 双变体编译通过。

<107>(FIXED): 标签拖出幽灵但松手不挪（webview 回调 id 传错）+ 项目卡片行被 flex 压缩。
  - **拖出来了、松手不挪**：和 span 不响应是两件事，都已修。webview 适配器的 `bind_tab_drag` 把回调 id 以 **int 0**
    传给 JS，而胶水层是从**字符串参数**里 `parseInt(a)` 取 id，于是 `el.__fsTabCb` 为空，`if (el.__fsTabCb)` 直接
    跳过了 drop 上报——所以幽灵跟着走、松手什么也不发生。另外它只有一个回调槽，第二个标签条（侧栏）会覆盖第一个
    （顶栏）的回调。现在按**标签条节点 id** 建回调表、id 走字符串参数、按 id 分发，两条标签条互不干扰。
    原生 WebView2 + CDP 实测：按在标签**文字**上拖动 → 幽灵出现 → 松手后 `[用量, 子代理]` 变为 `[子代理, 用量]`。
  - **span 不响应**（上一批）：mousedown 只认 target 本身是标签，现在向上爬到 `.tab/.ptab`；与上面的 drop 问题独立。
  - **项目卡片挤压**：会话行是 flex 子项，默认 `flex-shrink:1`，列表一多就被压扁（不是没设高度，是高度被 flex 压缩）。
    现在 `.proj-session { flex: 0 0 32px; min-height:32px }`，`.projects/.proj-card/.proj-sessions/.proj-right-head`
    都是 `flex:none`。实测 18 个会话：列表 clientHeight 360、scrollHeight 576、每行 32px（正常滚动，不压缩）。
  - **测试**：427 用例 3995 断言全过；web / webview 双变体编译通过。

<108>(FIXED/AUDIT): 清单未清空自动轮却停 + 自动轮状态残留（一直显示在跑）+ 模型级重试落地 + 继续/恢复的后端锁与模型同步。
  - **"清单没清空，自动轮却不继续"**：两个原因都修了。
    1. 批次 50 加的"空转保护"（自动轮没执行工具就停）把**清单未完成**驱动的续跑也压掉了。现在只有清单里没有未完成项
       （即仅靠规划文档续跑）时才应用该保护；有未完成 todo 就继续。新增用例
       `loop_auto_continues_with_open_todos_after_empty_round`（3 次模型调用 / 2 个自动轮）。
    2. 前端同步：清单以前只在打开会话时读一次，漏一个 `todo.updated` 就会显示"清单没清空"而宿主里已经完成——正是
       你怀疑的"状态没跟上"。现在 pump 里在回合运行中或清单面板打开时，每 2 秒重读 `session.todos`，UI 与循环看到
       的是同一份清单。
  - **"一直显示在跑，输入框却不在跑"**：自动轮的 `auto.next` 以前不设置 `turn_running`（输入框显示发送），而 `turn.done`
    又不清 `auto_round`——最后一个自动轮结束后圆点仍按 auto_round>0 一直转。现在：`auto.next` 置 `turn_running=true`；
    `turn.done` 清 `auto_round`（若还有下一轮，紧随其后的 auto.next 会重新置位）。`auto.halted` 的提示也改成显示真实原因
    （轮数上限 / 空转停止），不再统一写"达到轮数上限"。
  - **模型级重试**：`Settings > 模型 > 高级` 的 `retry.max` / `retry.backoffMs` 以前只是存下来，从未被读。现在 FsApi 解析
    出实际使用的 ModelEntry 后，把这两个值写进 ProviderRuntime 的 RetryPolicy（0 = 用全局默认）。
  - **后端锁审计**：`AgentHost::continue_task` 原来整轮都持有 host 递归锁，导致这一轮里 `todos_for` / `is_running` /
    session.list 富化全部被堵——正是前端状态同步要用的调用。现在和 `send()` 一样：锁只包住查 loop，回合在锁外跑。
  - **继续/恢复的模型同步**：以前续跑沿用 send 时捕获的模型，挂起期间换过的模型不生效。`session.continue` /
    `session.resume` 现在先读会话当前的 `sessionSettings.model` 再续跑。
  - **测试**：428 用例 3999 断言全过；web / webview 双变体编译通过。

<109>(FIXED): 切会话把上一个会话的输入渲染出来（聚焦控件不写 value）+ 切回滚动静默跳顶/底（恢复回显被当真）+ 清单改为事件广播+按需强制读取。
  - **别的会话的输入跑到当前会话**：不是全局列表——是 diff 的既有规则"聚焦中的控件不写 value"（防止打字时重渲染把光标打回）。
    切换会话时 composer 往往仍是焦点，新会话的状态是空/另一段草稿，但 DOM 里还留着上一个会话的文字。新增
    `sync_composer_textarea()`：切会话（及新建会话清空输入）后，直接把当前会话的草稿值写进 textarea，绕过聚焦保护。
    实测：在 A 输入 SECRET-A → 切到 B，B 的输入框为空；切回 A，A 的草稿仍在。
  - **切回后一下顶部一下底部**：滚动边缘回调在恢复过程中也会收到"恢复自己造成的滚动"——内容还没铺开时被 clamp，可能同时是
    top/bottom；旧代码据此改写 `hist_follow`（甚至触发 load_older_history），于是先按记住的位置恢复、随后又被 follow 拉到
    底部。现在 `restoring_scroll_` 期间整个边缘回调直接忽略（恢复分支自己会显式设置 follow）。实测：滚到 1800 → 切走 →
    切回，位置稳定（内容高度不同 clamp 到 1519），2.5 秒后仍是 1519，不再跳。
  - **清单同步**：按你的意见去掉 2 秒轮询。`todo.updated` 仍然实时广播；另外在**打开会话、打开清单面板、回合结束**
    这三个时刻强制读取一次 `session.todos`，作为丢失广播时的兜底。
  - **测试**：428 用例 3999 断言全过；web / webview 双变体编译通过。滚动分页用例补了"先跑完恢复的两个 schedule tick"，
    与真实时间线一致。

<110>(PARTIAL): 运行中残留/思考档位/用量刷新/上下文档位可选 已修；供应商"新建"在原生 WebView 下仍打不开模板页（已取证，未根治）。
  - **没运行却显示运行中**：自动轮标记 `auto_round` 在两种"没有 turn.done"的结束路径上没清——`loop.interrupted` 与
    看门狗读到的 idle。现在两处都清；后端说不在跑，圆点就不会再按 auto_round>0 转。
  - **有默认思考档位却只有关/开**：`fill_model_defaults` 以前要求 levels 和 default 都为空才补；模型只有 default 时
    levels 一直空，而设置页保存路径会补，所以"去设置点一下保存就好了"。现在只要 levels 为空就按模型名补，并保证
    default 在档位表里；`model.allEnabled` 也对返回的副本跑一次（输入框的思考控件读的就是它），不必先保存。
  - **切页面用量不更新**：主页"用量统计"标签以前只在 `!usage_loaded` 时加载一次。现在每次进入都重读（侧栏用量仍按
    切会话重读）。
  - **模型上下文不再必填**：留空走默认 128000（后端 model.save 同样兜底），提示改为"API 获取优先，留空用默认"；
    不再因为空值拒绝保存。
  - **供应商"新建"（未修复，已定位到一半）**：点击确实触发（日志确认 state 变 creating=1、render 也以 26 个模板构建），
    但在原生 WebView2 里 `.pv-templates` 容器到了 DOM 而它的 26 个子卡片没有——同一页里更早的标题/提示能挂上。排除了
    分支子树键控、常驻页面 + display 切换、整页重建（重建时连 modal 层都不挂）几种方案；判断是 VDOM→webview 适配器
    在"新建深层子节点"这条路径上丢了尾部操作。为此加了可复现的取证：`FS_UI_EVENT_DEBUG=1` 时 EventBus 的缺失 handler、
    webview 的 fire、以及设置页构建状态都写到 `temp/fs_event.log`。下一次专门修这条通路。
  - **附带**：设置页 body 按 section 加 key（切 section 会重建，桥接下不再留旧 handler）；滚动分页用例适配了"恢复期间
    忽略滚动回显"。
  - **测试**：428 用例 4004 断言全过；web / webview 双变体编译通过。

<111>(FIXED): 供应商"新建"真因=webview 适配器的逐帧 DOM 批量写入丢尾；同名模型按供应商路由；统计按模型合并；API 模型列表自动补上下文。
  - **供应商"新建"（上一批未根治）找到真因了**：问题不在供应商页面，也不在事件。11 月 3 日给 webview 适配器加的
    "整帧 DOM 写入合成一条脚本"批量派发，在脚本尾部被截断/某条 op 失败时会**静默丢掉后面的所有操作**——模板页的
    标题和提示在前半段挂上了，26 张模板卡在后半段全没了，页面于是半残、控件也指向旧节点。10 月 23 日的版本在批量
    化之前，所以正常。现在 webview 回到**每条 DOM 操作一次 ExecuteScript**（与浏览器构建的同步 EM_JS 一致）。
    原生 WebView2 实测：设置→供应商→新建，26 个模板卡全部出现。
  - **两家供应商有同名模型却只能选第一家的**：供应商以前根本不是模型身份的一部分（`pick_model` 直接丢掉了
    provider_id）。现在端到端都带上：`sessionSettings.provider`、`session.send` 的 `providerId`、
    `ModelCallRequest.provider`、`AgentLoop::set_provider`；`call_model` 优先用它选连接（空才按名称回退）；
    继续/恢复也会重读 provider。模型选择器存 provider，模型可用性按 (provider, model) 判定，不一致就清空重选。
    新增 `addon2_session_model_provider_is_persisted`。
  - **用量统计按模型合并**：`usage.query` 新增 `byModel`（跨供应商按模型求和）；用量页的环图和明细表改用它，
    不再显示 `pr_xxx / model` 这种内部供应商 id。**路由仍然带供应商**，两件事分开。
  - **API 获取模型列表自动补上下文**：`/models` 大多不报上下文，以前就留 0，UI 要求手填。现在 `fetch_models`
    对每条模型跑 `fill_model_defaults`，其中新增 `default_context_for`：已知家族（gemini 1M、claude 200k、
    gpt-4.1/5 1M、o1/o3/o4 200k、deepseek 128k、qwen 131k、kimi 256k…）给保守值，其余默认 128000；用户仍可覆盖。
  - **测试**：429 用例 4012 断言全过；web / webview 双变体编译通过。原生窗口验证模板页 26 张卡。


<112>(FIXED): 选择器选中态按 (供应商, 模型) 判定 + 选完模型立即刷新思考档位 + 默认上下文改 1M 基线（低配关键词才降到 131K）+ Muse Spark 不再当成讯飞 Spark。
  - **同名模型两页都打勾、还总跳到第一家**：上一批只修了路由，选择页面仍按模型 id 判定选中，`open_model_picker` 也
    默认供应商列表第一家。现在选中态比较 PAIR（`st_.model_provider`），行 key 也带 provider（切换供应商页会重建行，
    不会复用上一家的 active 类）；打开选择器直接定位到当前模型所属供应商。老会话若没记住 provider，则按后端同样的
    解析顺序（第一条启用副本）标记，仍然只打一个勾。原生 WebView2 实测：从 DeepSeek 的 deepseek-flash 打开选择器
    落在 DeepSeek、1 个 active/1 个勾；切到 Happy API 后 0 active/0 勾；关掉重开又回到 DeepSeek。
  - **思考档位必须去供应商设置保存一遍才更新**：选择器里点模型只改了 `model`/`model_provider` 和会话设置，没有重读
    模型表；输入框的档位读的是 `model.allEnabled`，所以直到设置页保存模型（那里会调 `refresh_model_availability`）
    才变成新模型的档位。现在 `pick_model` 选完立即刷新，并校验当前档位：新档位表非空且旧值不在表里（例如从 medium
    换到 off/low/high）时清掉旧值，再选中模型自己的默认档，避免控件显示新默认而请求还带旧档位。档位表为空（模型表
    没有描述该模型）时保留会话记忆值，兼容旧行为。
  - **默认上下文太短**：`default_context_for` 从"按家族给保守值"（claude 200k / deepseek 128k / qwen 131k / 默认
    128k）改成 **1M 基线**（1048576），只有模型名的**独立 token** 明确是低配才降到 131072：mini / nano / flash /
    lite / small / tiny / turbo / haiku / air，以及 7b / 8b / 1.5b 这类裸参数量。按 token 匹配是为了避免 "minimax"
    被当成 "mini"；gemini 家族优先判 1M（Flash 也是 1M）。UI 保存模型不再把空值写成 128000，后端 model.save 也
    交给 `fill_model_defaults`，提示改为"留空按模型名自动匹配（默认 1M）"。实测 Happy API 列表：grok-4.7 / muse 等
    显示 1048K，agnes-2.5-flash / deepseek-v4.1-flash / glm-5.3-flash 等显示 131K。
  - **Meta 的 Muse Spark 被认成讯飞 Spark 星火**：`model_icon_for` 的品牌表里 "spark" 是裸子串，排在前面时把
    "muse_spark_..." 吞掉了。现在 Meta 规则包含 "muse"（UI 的 `brand_for_name` 同步），先于 spark 命中。另外，
    之前按旧逻辑落盘的 API 模型图标（from_api 且非 user_set）会在 `fill_model_defaults` 里按新规则重算，否则配置里
    的 "spark" 会一直留着；用户手改过的图标（user_set）不动。原生窗口实测两条 muse 模型都是 `mi-lobe-meta`。
  - **测试**：433 用例 4034 断言全过；web / webview 双变体编译通过。新增选择器 pair/打开定位、选模型刷新档位、
    1M 上下文基线、Muse 品牌与旧图标重算的用例。


<113>(FIXED): 双会话卡死真因=前台终端等待持锁 + wakeOnExit 从未接线；定时唤醒工具；模型上下文按 2026 资料重排；complete-step 阻塞派活与子代理 UI 重做。
  - **卡死（恶性 bug）真因**：`TerminalManager::spawn` 在**持有终端全局锁 mu_** 的情况下执行前台等待
    （`reproc_wait`）。两个会话同时跑 `terminal_exec sleep 60` 时，第一个 sleep 把 mu_ 拿走 60 秒；第二个
    spawn 的回合线程、每 60ms 一跑的终端 poller（同时负责 `on_timer_tick` 唤醒调度）、UI 的 terminal.grid
    请求全部排队。两个回合 + 余额 + 网格把 4 个 NativeBackend worker 占满后，plan/唤醒/状态请求都只进不出，
    界面看起来完全卡死；后端自己还在跑，所以关掉再开能看到回合已经完成。这就是"plan 不更新、也没能计划唤醒"。
    现在前台等待**释放 mu_**（只把注册/收尾留在锁内），`fg_wait` 标记让 tick 继续收输出但把退出判定留给
    waiter；worker 上限 4→8；SlowEventLog 的开关以前写反了（默认关），现在默认开，慢 render 也写
    `%TEMP%\flashsight_res.log`。新增 `terminal_foreground_wait_does_not_block_the_manager`（前台 4 秒命令
    期间 tick/另一个 spawn 必须 1.5 秒内返回）。
  - **wakeOnExit 是死的**：`AgentHost::on_terminal_exit` 没有任何调用者，`wake.fired` 也没有消费者——
    后台终端退出后不会续跑，模型也没有任何工具能"计划唤醒"。现在：
    - `terminal_tick` 在 justExited 时按 TermEntry.wake_on_exit 调用宿主；`wake.fired` 会真正启动一轮
      （专用可 join 的唤醒线程；任务已在跑则转成 round-end 引导，不并发开第二轮）。
    - 新增模型工具 `wake_schedule` / `wake_cancel` / `wake_list`：安排 delayMs 后自动续跑，**不要再用
      terminal_exec sleep 等待**（那会占一整个回合）。唤醒提示是 `SYSTEM: ...`，要求先看 plan/todo 再继续。
    - WakeScheduler 加锁（schedule 来自工具线程、due 来自 poller）；fire 在锁外执行，避免回调里再调度死锁。
    - UI 收到 wake.scheduled/fired/cancelled 立即刷新唤醒条与 loop 状态。
  - **模型能力印象更新（参考 temp/models.md）**：`default_context_for` 改成按 2026 家族表取值，再回退到
    关键词：DeepSeek V4 Pro/Flash 1M、GLM-5.3 1M / GLM-5 200K、Kimi K3 1M（K3-256k 256K）、MiniMax M3 1M /
    M2 204.8K、MiMo V2.6 1M / V2 256K、Qwen 3.6-3.8/Max 1M、Grok 4.7 500K / 4 Fast 128K、GPT-5 400K /
    GPT-5.6/6 1.05M、Claude 5.x 1M / Claude 4 与 3 200K、Gemini 3.5 Pro 2M。只有**未知家族**才用
    mini/nano/flash/lite/size 这类 token 降档；DeepSeek/Qwen/GLM 的 Flash 不再被误判成小窗。
    原生窗口实测：deepseek-v4.1-flash / glm-5.3-flash 1000K、grok-4.7 500K、muse 1048K、agnes-*-flash 131K。
  - **思考档位首次进入**：首帧先用和后台相同的 `thinking_levels_for()/default_thinking_for()` 兜底，不再先
    渲染关/开对；上一批的"选模型立即刷新 + 非法旧档位清掉"保留。新增 deepseek-v4 / qwen3.6-3.8 / glm-5 /
    kimi-k3 / minimax-m3 / grok-4 / gpt-6 等档位识别。
  - **上下文过限**：核查确认 `HistoryBuilder` 在**上一次请求的 prompt tokens ≥ 窗口 80%**（可设置）时压缩：
    保留最新 `keepTurns`（默认 8）轮，其余折叠成摘要 user 消息（带 priorSummary），发 `context.compressed`
    提示。不是清空重来；单轮就超限时压缩跳过硬上，由 provider 报错。
  - **子代理 = 主会话的隔离工作区**：`complete-step` 现在**强制阻塞**并直接返回摘要（以前 wait 默认 false，
    模型拿到 running 就继续，于是干脆自己把活干完，主上下文仍然被工具输出占满）。提示词改为"规划完就必须
    派活"：清单建好后逐项 spawn complete-step，主会话只保留规划与摘要；子代理工作记录留在自己的会话/侧栏。
    实测主上下文只收到 `{summary}`，完整 transcript 不进主历史。
  - **子代理 UI**：总览卡片任务/结果截断（代码 + 3 行 CSS clamp），不再一条占满侧栏；完成卡片始终显示
    "结果摘要"；运行中卡片有高亮边框 + "运行中"徽标 + 已运行时长；详情页顺序改为
    任务 → 引导 → 过程记录（明确标注按时间顺序、最新在最后）→ 结果摘要（已回传主会话）；运行中详情实时
    追加子代理文本。主输入框在 complete-step 运行时显示"当前步骤在子代理中执行 / 这里的输入发给主会话；
    要引导它请打开记录"，避免引导发错对象。
  - **测试**：437 用例 4085 断言全过；web / webview 双变体编译通过。原生 WebView2 实测首帧思考档、更新后的
    上下文数值、子代理面板均正常。


<114>(FIXED/AUDIT): 自动压缩默认关闭（不再砍旧轮/砸缓存）+ 子代理思考与主回答彻底分流 + 事件分发的会话归属修复 + 删掉重复的唤醒实现。
  - **自动压缩 = 赔本买卖**：后端把 `history.compressAtPct` 默认写成 80，等于用户什么都没设置也在水位到 80% 时
    悄悄把旧轮折叠掉。压缩会改写提示前缀，provider 的前缀缓存全部失效（通常更贵），而且旧轮不再原样进入上下文，
    会话完整性被破坏。现在默认 **0（关闭）**：`HistoryBuilder::Options`、宿主三处读设置、上下文状态、设置页默认
    全部改 0；设置页显示"关闭（推荐）"，并明确写出"完整保留上文与缓存；开启后会改写提示前缀，通常更贵且丢失旧轮"。
    手动/显式阈值仍可用，但必须是用户选择。新增 `compress_defaults_to_off`（99% 水位也不压，所有轮仍在）。
  - **"思考又留在外面"的真因**：UI 的 `apply_session_event` 对 `fromSubagent` 事件只提前处理了 sidebar 的
    live_text，然后让 `complete-step` **继续落入主会话处理器**。于是子代理的 stream.delta 被追加进主回答的
    `msg.text`（正常颜色、正文位置），它的 tool.start 变成主工具行，连它自己的 turn.done 都可能改写主回合状态。
    这就是"修一个坏一个"的来源：一个 agent 的传输事件驱动了另一个 agent 的状态。
    现在所有子代理事件在更新侧栏后**无条件 return**；complete-step 的实时文本只进 `ChatMsg::work_live`，
    在工作过程里用 `.work-note.work-subagent`（更弱的 non-emphasis 色）显示，子代理 done 时清空（完整记录仍在
    子代理面板）。主回答 `text` 只由主模型自己的 stream.delta 写入。新增断言：子代理流文本不能出现在主回答里。
  - **事件数据源/会话归属审计**：
    - `auto.next` / `auto.halted` / `todo.updated` 以前只在活动标签的分支里处理；`todo.updated` 甚至有一段永远
      走不到的 background 分支（因为更外层的 early-return 已返回）。现在它们统一走 `apply_session_event`，
      按 `is_active` 写入 `AppState` 或 `SessionView`；`SessionView` 补了 `auto_round` 并随切标签保存/恢复。
    - 后台会话的 `loop.interrupted` / `loop.paused` 不会清运行态，切过去还显示"运行中"；现在后台 view 也会清
      `turn_running/auto_round` 并记录中断原因。
    - `turn.done` 的后台分支错误地清了**活动会话**的 `st_.auto_round`，现在清 `vp->auto_round`。
    - 事件总线的 session-scoped 列表补上 auto/todo，活动与后台走同一条路，减少"这个事件只在某个页面生效"的特判。
  - **后端重复功能**：`AgentLoop` 里还留着一套从未被置位的 `wake_scheduled_/wake_at_ms_`、`cancel_wake`、
    `on_terminal_exit`、`on_timer`（WakeScheduler 已取代它）。全部删除，`AgentHost::cancel_wake` 只操作唯一的
    WakeScheduler 并发一次事件。
  - **仍存在的架构债（本轮记录，不假装修完）**：webview 适配器胶水里仍硬编码了 `.tab/.ptab/.tab-close`、
    `.model-field`、`.splitter-handle`、`.title-btn` 等业务 CSS 选择器。这些应改为框架级 `data-fs-*` 约定
    （拖拽条/弹出锚点/分割条），让 wasm/webview 两个适配器都不认识业务类名；这是下一轮独立重构，不在本轮
    为赶进度硬塞。
  - **测试**：438 用例 4093 断言全过；web / webview 双变体编译通过。原生窗口冒烟：设置/会话正常渲染。


<115>(FIXED): 阈值与短视图彻底解耦；并找到上一轮“默认关闭”实际没生效的原因（SettingsStore 里还写着 80）。
  - **阈值 ≠ 短视图**：`history.compressAtPct` 只是“某次调用完发现窗口到了 X%”的**触发信号**；达到阈值后
    怎么处理是另一个独立选择。新增 `history.compactAction`：默认 `"warn"` —— 只发
    `context.compactSuggested` 提示，**历史原样完整发送**；只有显式选 `"shortView"` 才折叠旧轮。
    `force_compress`（手动压缩）仍然折叠，因为那是用户主动点的。设置页现在是两个独立控件：
    “上下文水位阈值”（默认关闭）和“达到阈值时”（默认仅提醒）。
  - **上一轮为什么“默认关闭”没生效**：`SettingsStore::default_value` 里 `history.compressAtPct` 的默认值
    仍是 80。宿主和 UI 读取时虽然写了 0，但设置层总会返回 80，所以默认行为其实还是自动压缩。这正是
    “同一事实多处默认值”的重复来源。现在 SettingsStore 默认 0，并新增 `history.compactAction = "warn"`；
    `settings_new_keys_defaults` 用例同步断言。阈值设置不再隐含短视图。
  - **提示**：到水位时 UI toast “上下文已到 X%：历史仍完整保留；可在设置里选择是否压缩”，不再静默折叠。
  - **测试**：440 用例 4109 断言全过。新增 `water_level_warns_without_short_view`（阈值 95% + keepTurns=1
    仍然一轮不丢）和 `loop_warns_at_water_level_without_dropping_history`（发提示事件、请求里仍有最早一轮）；
    原水位折叠用例显式选择 `shortView`。web / webview 双变体编译通过。


<116>(FIXED): 压缩行为按原意重做：只保留水位阈值；到达阈值全量压缩；只有当前窗口装不下才自动短视图并提醒。
  - **删掉多余设置**：`history.compactAction` 和“达到阈值时”整项、以及“只是触发信号/默认关闭”的说明全部删除。
    设置页只剩"上下文水位阈值"一个控件（默认 80%），不新增任何开关。
  - **阈值 = 全量压缩**：达到水位（或手动压缩）时，`build_neutral` 把所有已存轮次折进摘要（`keep=0`，
    `mode="full"`、`droppedTurns=总轮数`），不在阈值路径保留最近几轮原文。之前把阈值和“只留最近轮”绑在
    一起是错的。
  - **窗口不够 = 自动短视图 + 提醒**：如果 `contextLimit` 小于 `max(全量历史估算, 上一次实际 prompt tokens)`
    （典型场景：从 1M 模型切到小窗模型），全量压缩会丢掉刚做的工作上下文，这时才自动保留最近 `keepTurns`
    轮、折叠其余（`mode="short-view"`），事件里带 `keptTurns`/`droppedTurns`/`reason=window-too-small`，
    UI toast 明确提示“上下文窗口不足，已自动改用短视图（保留最近 N 轮）”。正常到阈值不会走短视图。
  - **默认值回到 80**：`HistoryBuilder::Options`、AgentHost 三处读设置、SettingsStore 默认、UI 默认统一为 80，
    避免上一轮“设置层还写着 80/0”那种多处默认值不一致。
  - **测试**：440 用例 4112 断言全过。新增/改写：`compress_defaults_to_full_at_water_level`（默认 80、全量、
    消息只剩 system+摘要）、`compress_water_level_folds_every_turn`、`window_too_small_uses_short_view`、
    `loop_short_views_when_window_too_small`（短视图事件 + 最近轮原文仍在请求里）；设置页测试只允许阈值一个控件。
    web / webview 双变体编译通过。


<117>(FIXED): 全量压缩不能只折 keyPoints——补上逐轮摘要，避免压缩后只剩一句“已压缩”。
  - 复核 `make_fold` 时发现：它只收集 turn 里可选的 `keyPoints`，而 keyPoints 只有在模型主动调用
    keypoint 工具时才存在。没有 keyPoints 的会话一旦压缩，摘要就只有一行 "[Earlier conversation was
    compacted]"，等于把全部上下文抹掉。全量压缩必须先真的“压出内容”。
  - 现在 `make_fold` 在 keyPoints 之外总是追加 `[Turn digest]`：每条 user 轮取 promptRaw、assistant 轮取
    streamSummary（截断到 260 字节、压成一行），assistant 轮附工具名；`forgotten` 轮仍然完全跳过，不进入
    摘要。摘要总字节有上限（全量 32K，短视图 6K），避免摘要自己撑爆小窗。
  - 测试加强：全量压缩的摘要必须包含真实对话（`A: answer 5` / `U: question 5`），短视图摘要必须包含被
    折叠的旧轮内容；`history_forget_and_keypoints` 继续验证 forgotten 轮不出现。
  - **测试**：440 用例 4115 断言全过；web / webview 双变体编译通过。


<118>(FIXED/AUDIT): 框架/适配器这一层的弹层焦点、剪贴板、页面切换状态与实时快照统一修整；不是再单独打症状补丁。
  - **模型选择器盖住输入框（点两次/先失焦）**：选择器是按“模型按钮”定位的，而按钮在输入框下面，于是
    980x590 的弹层向上展开时**盖住了 textarea**。用户点的“外面”其实点在模型行上：第一次只是选中/关闭，
    输入框根本没拿到焦点，看起来要点两次。现在 composer 的选择器以**输入框**为锚点向上展开，弹层底部
    停在输入框上方；`placePopup` 同时给弹层加 `max-height`（上方/下方剩余空间），永远不再覆盖锚点。
    另外删除了 `picker-backdrop`（它吞掉第一次点击），外部关闭统一交给 outside dispatcher。
  - **外部点击关闭的时序**：mousedown 立即 render 会拆掉目标节点，mouseup/click 落到 `<body>`（焦点丢失）。
    两个适配器都改成**收集要关闭的弹层 → setTimeout(0) 后再关闭**；关闭所有不含目标的外层弹层，而不是
    遇到第一个就 return。C++ 的 outside 回调 id 按弹层节点**稳定复用**（原来每帧换新 id，延迟关闭时会
    找不到回调）；wasm 也从“每个弹层一个 document 监听器”改成统一 dispatcher（不再泄漏节点闭包）。
  - **右键粘贴**：WebView2 会拒绝脚本发起的 clipboard 读取（经 C++ 往返后用户手势已丢失），
    且点菜单项后 `document.activeElement` 已不是输入框。现在：
    - contextmenu 捕获阶段记录 `ctxTarget`，编辑命令一律用它（不是 activeElement）；
    - 原生适配器新增 `read_clipboard_text()`（Win32 `CF_UNICODETEXT`）和 `insert_text_at_caret()`，
      粘贴走“C++ 读系统剪贴板 → JS 插入光标处并触发 input”，完全不需要浏览器剪贴板权限；
    - 浏览器构建保留 navigator.clipboard 回退。实测右键→粘贴后 textarea 值为 `PASTE_FINAL`。
  - **同名模型不同供应商看不出变化**：模型按钮在窄宽度下把 provider 标签 `display:none`，切换后文字完全
    一样；现在 provider 始终可见（紧凑模式只缩小），按钮 title 也带 provider。实测 Happy/A6 两个
    `deepseek-v4.1-flash` 单击一次即可切换，按钮显示 `Happy API | …` / `A6API | …`。
  - **切页面状态/错误气泡**：
    - 切换标签会清理**完成菜单**（complete_kind/items/query）和 picker 的 owner/models/loaded；以前它们
      会带到下一个会话，`data-keys-capture` 还留在新 textarea 上。
    - `model_available` 是后端检查结果，不再从 stashed view 恢复 false；打开会话先乐观可用，检查失败也
      不再把发送按钮永久卡死。
    - `call_async` 增加 quiet 模式：模型可用性、usage、todos、loopState、balances 这些**被动刷新**失败
      不再弹全局错误气泡（面板自己显示空状态），用户动作才提示。
    - 选择模型的 setModel→setProvider→refreshConfig 现在**串行**：之前 refreshConfig 可能先于
      setProvider 执行，读回旧 provider，和按钮显示不一致。
    - 子代理 done 事件补 `sid`：以前 background 会话的子代理完成会被当成活动会话（空 sid 视为 active），
      可能清错 transcript 的 work_live。
  - **切页面思考跑到输出**：`live_state()` 的 text 以前累积**所有轮**的流式文本（包括已完成轮的过程解说），
    重新打开运行中的标签就把全部过程当回答。现在每轮结束把该轮解说移入 `live_interim_` 并清空
    `live_text_`；快照带 `interim/interimAfter`，UI 的 attach_live_turn 把它还原到 ChatMsg::interim
    （工作过程，非强调色），text 只剩当前轮回答。
  - **空模型会话的发送/Enter**：以前只 toast 后无动作，看起来像按钮/回车坏了。现在发送时如果没有可用模型，
    会提示并**自动打开模型选择器**（输入保留）。实测空模型会话按 Enter：toast“请先选择模型”+ picker 打开。
  - **测试**：441 用例 4126 断言全过；新增 live snapshot 的 interim 分离断言、切标签清理完成菜单/picker 状态。
    web / webview 双变体编译通过。原生窗口实测：弹层不再盖住输入框、单击外部关闭且焦点留在 textarea、
    单击切换同名校验的供应商、右键粘贴、空模型 Enter 打开选择器。


<119>(FIXED/AUDIT): 供应商路由的活循环同步 + WebView 批量写入的 UTF-8 根因（卡死/模板页） + edit_file 纯区间替换 + 历史精简/缓存 + 切页气泡去重 + 终端显示编号。
  - **A6 会话实际走 Happy（auto 轮仍用旧 provider）**：`session.setModel`/`setProvider` 只写了 sessionSettings，没有更新已经存在的 AgentLoop。用户中途把模型从 Happy 换到 A6 后，正在自动轮的这个 loop 仍用旧 provider；下一条请求去了 Happy（A6 日志为空）。现在新增 `session_set_model_provider(sid, model, provider)`，选择器只发一个 `session.setModel`（带 providerId），后端在同一个锁里写两项并立即 `AgentHost::set_session_model()`；单独的 setModel/setProvider 也会同步活 loop。Provider 标签在紧凑模式也不再隐藏（同名模型切换后按钮必须能看出换了供应商）。
  - **11:00 卡死的现场**：`%TEMP%\flashsight_res.log` 在冻结前出现 pump_gap 186/257ms，随后 10:59:16 后没有 pump；同时该会话 144 条消息、933 个工具块。usage 记录显示 11:01:44 后端仍完成了一次 135s、402k/401k cache 的调用——即 UI 线程卡住、后台继续。根因在 WebView DOM 桥：每帧几万个 ExecuteScript 调用把 WebView2 队列压垮；而且只要**任意一个 op 的字符串含非法 UTF-8**，`widen_string` 会让整批脚本静默不执行。
  - **批量写入的正确实现**：`enqueue` 改成 JSON 元组数组，一次 flush 最多 256KB，由 `__fsDomBatch` 顺序执行且逐 op try/catch；flush 前做 `utf8::valid/sanitize` 兜底。之前“批量丢尾”的真实触发点是供应商模板页的首字母标记：`t.name.substr(0,1)` 把中文名截成单字节 0xE8，整批脚本非法 → 模板页从 26 张变成 0 张。现在取首个 **UTF-8 字符**，并验证 26 张卡恢复。render 的 do/while 也加了 16 次上限，防反馈环把 UI 线程永久占住。
  - **切页 User-User-Assistant-Assistant(running)**：`load_session` 的 keep 逻辑保留了本地无 turn_id 的 streaming assistant，attach_live_turn 又追加一条；自动轮的用户轮在磁盘里渲染成 system 分隔条，live snapshot 的 "SYSTEM: continue" 又被追加成 user。现在 load 时丢弃本地 live assistant（运行/崩溃由 live snapshot 重建，已结束的回合在磁盘上），attach 时若末尾是自动轮 system 分隔条则不再追加 user；live snapshot 的 text 只含当前轮，完成轮的解说进 `live_interim_`（切页后仍在工作过程、非强调色）。
  - **edit_file 改成纯区间替换**：schema/描述去掉 `expect`，`edits:[{start,end,newText}]`，只校验文件 hash，不再因为“引用的旧文本不一致”拒绝；`start` 缺省时 end 视为单行。用户明确说过“区间替换而不是文本替换”，以前的 `expected text does not match lines 25-25` 就是文本校验造成的。
  - **历史重放精简（full.json 仍完整）**：
    - 工具 **参数** 以前原样重放：write_file 的 content、edit_file 的 newText/expect、plan_update 的整篇文档每轮都再发一遍。新增 `project_tool_args`：write_file 只留 path/bytes，edit 只留 path+行区间+newBytes，plan_update 只留 status，terminal 命令截断，其他有界。
    - 工具 **结果** 去掉了 `truncated`/`detail` 这类重放噪声，目录名用逗号紧凑连接；read_file 样本降到 400 字节；plan 结果只留 status/path/exists。
    - 结果 JSON 用紧凑 dump（无缩进空格）。新增用例断言 8000 字符的 write_file content / 4000 字符 edit newText 不会进入历史。
  - **缓存 52% 的中间可变内容是 git**：`build_system` 的环境块里带着 branch/dirty/ahead/behind；模型一编辑/提交，system 前缀就变，provider 的 prefix cache 从这里全部失效。git 状态移到 **runtime 尾块**（追加在最新 user 消息），system 字节稳定；新增用例比较 dirty 前后 system 完全相等、runtime 含 git。
  - **终端编号**：短前台命令即使记录被裁剪也消耗 tid，列表会显示 #107。UI 现在显示终端在用户列表中的序号（1..N），不再显示后端 tid；新增用例。
  - **语义确认**：todo 是列表（未清空自动轮继续），plan 是文档（未 done 自动轮继续，用于产出 todo），workflow 是并行大流水线；WhaleUI 那次 plan_update done 但 todo 还有未完成项，所以自动轮继续是符合规则的，不是把 plan 当成 todo。
  - **测试**：445 用例 4150 断言全过；web / webview 双变体编译通过。原生窗口实测：供应商模板 26 张、选择器单击切换/外部关闭焦点保留、右键粘贴、空模型 Enter 打开选择器。另：清理了此前验证时误写进 new1 会话 111 的两条测试消息。


<120>(FIXED/AUDIT): 切页实时工具/气泡、会话排序与长列表、终端标签、edit_file 读回/撤销/行号、自动轮上限、todo 回收；CI 变体改为布尔开关。
  - **切页后工具调用消失**：运行中的工具行只存在 loop 内存里，切页重建 transcript 时只从磁盘读，于是只剩思考。`live_state()` 现在带 `tools`（每完成一次工具就更新、上限 200），UI `attach_live_turn` 用它重建 ToolBlock（name/summary/detail/args/subagentId），不再依赖本地临时气泡。
  - **SYSTEM: 原文与 User-User**：自动轮的 userText 是 "SYSTEM: continue"；如果末尾没有 system 分隔条，现在创建“自动继续 · 第 N 轮”标记，绝不把它渲染成用户气泡；分隔条存在时不重复追加。
  - **会话排序**：`session_list` 按 `updatedAt` 降序、sid 次序稳定排序，更新的会话回到项目列表顶部。
  - **>10 会话**：项目卡片新增独立的 `sessions_open`，默认只显示 10 行并给“展开/收起”；它和窄屏的整块展开分开，长项目不会再挤掉其他项目。原生窗口实测 17 个会话的 new1 默认 10 行、展开后 17 行。
  - **左键拖动**：wasm/webview 的分隔条与标签拖动只接受 `button === 0`；WhaleUI 的 `bind_drag`/`bind_nav_drag` 加 `whaleui_dom_event_mouse_button(ev) != 0` 拦截。原生窗口实测右键拖动宽度 240→240，左键 240→300。
  - **终端标签**：`terminal.list` 里 model-fg/model-bg 只进“所有终端”，不再自动成为标签；`load_terminals` 只把 user 终端清出 `term_hidden`，并通过 `terminal.output` 先出现的终端先隐藏；tab strip 真正按 `term_hidden` 过滤（之前只收集没消费）；`terminal.exit` 重新拉列表，短记录被裁剪后标签/计数同步；当前标签被隐藏时回退“所有终端”。原生窗口实测修复后只剩“所有终端/新增”，从概览点开才出现标签。另把此前测试写进 whaleui 会话的 6 条测试终端记录（150/257/269/276/335/365）连同日志移到 `temp/whaleui_test_terminals_backup/`，不再污染列表。
  - **终端返回重复**：`terminal_exec` 不再自己 poll，foreground spawn 已返回最终输出，结果里不再出现 `output` + `poll.output` 两份；collapsed 行 summary 是命令前 80 字节。
  - **edit_file 协议重做**：
    - 只接受 `{path,hash,edits:[{start,end,newText}],lineEnding}`；未知字段（count/ranges/expect…）直接报错，不再静默通过；start/end 必须同时出现且有 1-based 整数；hash 必填且校验。
    - 写入后读回文件，按每段实际落盘内容返回 `before/after`（不是只回显 newText）；行数不符或读回文本与 newText 不同会进 `warnings`。`newText` 的括号/花括号不平衡、块注释未闭合也会警告。
    - 返回 `totalLinesBefore/totalLines/hash/beforeHash`；summary 明确提醒“改动以下的编号已移位，下一次编辑前重新读”。
    - read_file 默认返回带真实行号的内容（`N\tline`），`numbers=false` 才是原文；summary 是 `path start-end/total lines`，collapsed 行直接显示路径。
    - 新增 `edit_revert`：一步恢复本进程最近一次对该文件的 write/edit，不用退回 git checkout；用完即失效。
    - 历史重放仍只保留路径+区间（before/after/newText 不进后续上下文），同一内容不会每轮重复。
  - **自动轮 12→50**：`Options::max_auto_continues` 默认 50；空轮/计划完成仍会停，重复守卫不变。
  - **todo**：`todo_list`/`todo_check` 能带出已完成项；新增 `todo_erase` 让模型删除单条不需要的任务（不是只能清空）；新增“重启后已完成项还在、下一 id 接续”用例。
  - **CI 变体选择**：`workflow_dispatch` 从 `variant: all|web|webview` 三选一改成 `web`/`webview`/`whaleui` 三个独立布尔开关；tag/release 仍默认编 web+webview，WhaleUI 额外受 `ENABLE_WHALEUI` 控制。
  - **跨平台**：新逻辑都在共享 UI/工具层；WhaleUI 的拖动加左键判断，`copy_text` 走 `whaleui_clipboard_set_text`（不再空实现）；Win32 剪贴板仍只在 `_WIN32` 分支，非 Windows 保留 `navigator.clipboard` 回退。
  - **测试/构建**：448 用例 4186 断言全过（含严格 edit schema、读回编号、revert、长列表、todo 恢复/erase）。web / webview / whaleui 三变体编译通过；原生窗口实测右键拖动无效左键有效、17 会话默认 10 行、终端只剩“所有终端/新增”。live 工具快照路径未在真实模型回合复测（当时没有可跑的回合），由代码路径与快照用例覆盖。
  - **闪退**：事件日志里没有 FlashSight 的 Application Error；同一时间只有 0x10e GPU bugcheck / BlueScreen 记录，应用侧无崩溃转储，无法本地复现。已保留/加强 WebView 批量与 UTF-8 防护，但没有证据把那次退出归到具体代码路径。


<121>(FIXED/AUDIT): 压缩结果持久化并在重开时复用（修复 16% 却超窗→9% 短视图和缓存重排）、read_file 行号改用 U+2502、自动轮取消硬上限（迭代续跑）、0x10e 崩溃溯源。
  - **重开丢压缩内容**：压缩摘要以前只存在于当轮 `build_neutral` 的内存里，从不落盘。重开会把完整历史重新发一遍，把已经被摘要覆盖的旧轮再算进窗口，于是“打开显示 16%，发送却说超上下文，自动短视图后变 9%”，早期信息被丢。新增会话级 `compaction.json`（`{summary, compactedTurns, lastTurnId}`）：
    - `AgentLoop` 每轮开始前加载；全量压缩后保存，没有全量摘要时短视图也保存（见下）。重开/下一轮直接复用摘要。
    - `build_neutral` 只回放 `summary + turns[compactedTurns..]`，窗口判断用**有效历史**（摘要 + 未折叠轮次），不再用完整 transcript；旧轮不会重复计数。
    - `lastTurnId` 校验 + 折叠区间内 `forgotten` 检查：fork/rollback/forget 后不会把旧摘要套到不同内容上。
    - 短视图在**没有全量摘要**时也落盘（否则已存在的长会话每次重开都会重新生成同一个短视图）；但它不会覆盖全量摘要，且记录 `mode=short-view`，换回大窗口时会被忽略并恢复完整历史。摘要头不会每次压缩都嵌套一层。
    - 复用摘要后 prompt 前缀是 system + summary + 固定边界后的轮次，重开不再重排旧上下文；provider 缓存命中是否恢复需真实回合验证（本次没有可跑的模型回合）。
  - **read_file 行号歧义**：`N\tline` 遇到 tab 缩进文件会变成 `2\t\tcode`，模型无法分辨哪个 tab 是行号。改成 `N│line`（U+2502），返回 `lineFormat`，描述明确“第一个 │ 前是行号，│ 后是原样内容（tab 保留），不要把 N│ 写进 newText”。`numbers=false` 仍是原文。
  - **自动轮硬上限**：`max_auto_continues` 默认改为 0（不设硬上限），停止交给 todo/plan/空轮/重复守卫。直接把 12→无限会让原来的 `return run_loop(next)` 递归无限加深（测试直接 `0xC00000FD` 栈溢出）；现在 `run_loop` 用 trampoline：自动轮把下一轮 messages/model/tools 放进 `auto_pending_*` 并返回，外层循环继续，不递归。测试里会无限产生工具调用的桩显式设 cap。
  - **崩溃溯源**：最新的 `110726-42171-01.dmp` 是 `0x10e`，参数 1 = `0x2D`；按 Microsoft 文档这是 `DdiMapCpuHostAperture` 失败，属于**显卡驱动**不可恢复错误，不是应用异常（Application 日志无 FlashSight Error/WER）。最后一条资源日志 21:23:56：tools 318→359、terms 0→11、handles 478→561（没有失控增长）、pump_gap 53–70ms；21:39:20 系统 bugcheck 后重启。GPU：NVIDIA RTX 4060 Laptop 32.0.15.9174（2025-12-30）/ Intel Iris Xe 32.0.101.7076。建议更新显卡驱动；应用侧无法捕获 kernel bugcheck。资源日志与用户描述的 20:31 有一小时差，以事件日志时间为准。
  - **测试/构建**：454 用例 4223 断言全过（新增压缩持久化/重开不短视图/短视图状态复用/陈旧状态忽略/loop 复用摘要、tab 缩进行号、自动轮 cap 用例）。web / webview / whaleui 三变体编译通过。


<122>(ROOT CAUSE/FIX): 任务完成后的自动轮空转把系统 commit 耗尽；不是“驱动背锅”。
  - **现场数据**：逐轮检查 `s_fdd...` 会话的 12 个 turn shard（182 turns）：**49 条 `SYSTEM: 继续` 用户轮，46 条 assistant 文本为空且 0 工具调用**。任务已经被认为完成，但 open todo 让空轮守卫豁免，自动轮继续反复唤醒/请求/重渲染，直到旧 cap。这正是“每轮结束后迅速卡死”的急性路径。
  - **系统证据**：21:33:10 Resource-Exhaustion Detector 1003：commit limit `68,438,171,648`，commit charge `68,419,985,408`（99.97%）；21:33:16 1007：申请 `582,000` 字节失败，`0x8007000E`（ERROR_NOT_ENOUGH_MEMORY）；21:38:05 再次 1003。系统是**commit 耗尽**，不是单纯驱动故障。`0x10e / 0x2D DdiMapCpuHostAperture` 是后续：内存无法映射/提交时 GPU 驱动报错，所以之前“只说更新驱动”是错的。
  - **自动轮修复**：新增 `empty_auto_streak_`。连续 2 个 auto round 没有任何工具调用就停止，即使 todo 仍未清空；工具轮清零，用户手动发起的新轮也清零。保留无硬 cap + trampoline；旧的“open todo 无限续跑”不再成立。测试把 todo 空轮用例的 cap 改成 10，仍应只剩 2 个 auto.next。
  - **真实内存增长路径**：WebView / WhaleUI / Wasm 三个适配器的 node slot 表原先都是按单调 node id 索引的 vector：节点删除只把值置空，vector 不缩，永远保留“曾经创建过”的每个节点。JS 侧 `__fsNodes`/`__fsHandlers` 也是数组置 null，同样只增不减。改成 map/object + erase/delete，只保留存活节点。长会话/反复自动轮渲染会累积这条路径。
  - **资源记录升级（这次有测量）**：两个 native host 每 30 秒写 `[res]`，字段包括 `mem_ws/peak/private/commit`、`sys_avail/commit/limit`、WebView2 子进程数+commit 总和、`threads`、`handles`、`gdi/user`、render 线程 `stack_peak_kb`、消息/工具/终端字节数、`dom_slots/live/made/handlers`、`auto_round/turn_running`。之前只有函数耗时和 handles，无法验证内存理论；以后崩溃后有 commit/线程/自动轮状态。
  - **基线实测**：原生窗口打开 30 条消息/349 工具块：main private 12→20MB、WebView2 组 1.30→1.40GB、system commit 14.5GB/41.7GB、threads 15、dom_slots 2655（nodes_made 2676）。这是正常基线；下次事件按日志中的 commit/threads/auto_round 判断是否复发。
  - **测试/构建**：454 用例 4223 断言全过；web / webview / whaleui 三变体编译通过。


<123>(ROOT CAUSE/FIX): 发送即卡死 = Markdown 渲染器在流式首字符 `#` 上的死循环，不是内存/GPU。
  - **复现**：从 23:43 的 live snapshot 取出发送中的回答文本，对每个前缀跑 `comp::markdown_blocks`；**前缀长度 1（单个 `#`）就 100% CPU 永不返回**。之前的测试进程就是这样挂着被手动杀掉的。
  - **原因**：标题分支要求 `#` 后面有空格（`n < ln.size() && ln[n]==' '`）。模型流式输出 `#`、`##` 时还没有空格，标题分支不消费；随后段落收集在 `l2[0]=='#'` 时 `break`，但也不 `++i`，`while(i < lines.size())` 永远原地打转。每轮循环还会 `out.push_back(<p>)`，所以既是 100% CPU，也是**无界 VNode 分配**；发送后第一个 delta 就是 `#`，UI 线程立刻开始吃内存，画面/时间/转圈全部冻结。**0:04 那次已经查清：不是 WhaleUI，是我们 23:59 启动的 fs_tests 诊断进程卡在同一个前缀循环里；[res] 显示 app 主进程仅 21MB、WebView2 组 1.37GB 稳定，而 system commit 从 47GB 涨到 65GB、avail 到 0，正是它在每轮分配 `<p>`。已在定位后杀掉，系统随后恢复；这部分是我的测试干扰，抱歉。**
  - **修复**：新增 `is_heading_line()`：`#`..`######` + 行尾/空格都算标题；`#`/`##` 直接消费成空标题，段落收集只在**合法标题**处 break。`#foo` 这种不是标题的行走普通段落。回归用例 `comp_markdown_incomplete_heading_terminates` 覆盖 `#`/`##`/`#foo`/`## ` 以及一条真实流式回答的所有前缀（修复前该用例会挂死）。另加 `max_steps = lines*8+64` 的进度守卫：以后任何分支不漏 `++i` 也只截断，不会无限分配。
  - **md4c 真实情况（回答用户提问）**：仓库里确实 vendored/编译了 `md4c-master`（`md4c.c`/`md4c-html.c`/`entity.c` 在 fs_core 里），但 **src 里没有任何 `md_parse`/`md_html` 调用**；实际 UI 用的是 `ui_components.cpp` 手写的 `markdown_blocks()` + `inline_md()`。所以不存在两套解析器，只有一套手写解析器，md4c 目前是死权重。正常进入能渲染二级标题，是因为完整的 `## 标题`（有空格）走对了手写标题分支；只有流式半截 `#`/`##` 触发死循环。之前要求的“魔改 md4c 输出 diff AST”从未接入实现；这是一笔明确的债，不能把 md4c 的存在当成已实现。
  - **这次不是内存**：23:43:17 的 `[res]` 是 main private 44MB、WebView2 组 1.39GB、system commit 13.7/41.7GB、threads 20；没有 commit 压力。0x10e 崩溃和自动轮空转是另一条线（<122>）。内存日志保留，但本次根因是纯 CPU 死循环。
  - **顺手**：WebView2 子进程/线程枚举移出 UI 线程，改成后台线程每 10 秒刷新原子缓存；避免新加的内存日志本身成为潜在阻塞点。
  - **测试/构建**：455 用例 4285 断言全过；web / webview / whaleui 三变体编译通过。


<124>(FIXED): 终端数量/超时、短视图持久化、空自动轮历史、引导归属、provider 串线、规划直开、todo 规则。
  - **终端列表/计数**：`terminal_list` 和 `terminalCount` 现在同一口径：只列/只数 **user 终端和带 label 的 model 终端**；未标记的 model-fg/bg 记录（891 条里绝大多数）不再进入终端列表，也不再让会话圆点显示“十几个”。标签、概览、计数一致。
  - **terminal timeout**：`timeoutMs` 确实是毫秒，之前超时分支是 `promote_to_background`，所以命令表面“超时”却继续跑半小时。现在前台超时会 terminate→2s→kill，drain 输出、`mark_exited`、返回 `exited/timedOut/exitCode=-1`；新增 `terminal_foreground_timeout_kills`。后台命令仍用 background 显式启动。
  - **短视图一直触发**：`AgentLoop` 读 compaction 时把缺省 `mode` 设成了 `"full"`，导致“没有全量摘要时短视图也要落盘”的守卫条件 `prior_mode != "full"` 永远为假——第一次短视图从来没写过 `compaction.json`，下一次又从头重放完整历史。默认改成 `""`；新增 `loop_persists_first_short_view`。现在首個短视图会留下 `{summary,compactedTurns,lastTurnId,mode}`，下一轮按摘要+未折叠轮次构建。
  - **空自动轮污染历史**：旧会话里存着几十条 `SYSTEM: 继续` + 空 assistant 回合。`HistoryBuilder` 的 token 估算、fold、正常 replay 现在都跳过 `autoRound>0` 的 SYSTEM nudge 和空 assistant；有内容的自动轮保留。新增 `empty_auto_rounds_are_not_replayed`。
  - **引导（steering）**：UI 在一轮运行时发送不再乐观追加 user+assistant 气泡、不再调 `session.send`；改为 `session.append` 进入当前 loop 的引导队列，并在下一次模型调用前以 user 消息注入（工具轮之间/最终回答之后都可再调一次），同时 toast“下一次调用带上”。guidance 写入 assistant turn 的 `guidance`，历史重放会作为 user 消息重新出现。这样旧任务不会被误判结束，terminal/tool 不会跑到新任务的工作过程里；新增 `loop_steering_is_applied_to_the_next_call`。
  - **provider 503 串线**：标题生成请求没有带 `req.provider`，按模型名路由到了第一个匹配连接（HappyAPI 的 selfdeploy...），但主回合仍用 A6；报错来自标题请求，所以会话没停。现在标题请求带 session provider（摘要模型被显式覆盖时才按名字解析）；subagent 继承 `ContextInput.provider`，`AgentLoop::Options.provider` 一起传递。
  - **规划直开**：`plan.get` 在打开会话/plan.update 时读取；工作记录头增加“规划”按钮，点击用 `open_file_preview(".flashsight/plans/<sid>.md")` 直接打开文档。
  - **todo 规则**：全局规则从“3 步以上才建”改成“需要动手或超过一次工具调用就建，尽量让清单一直存在”；运行时块每轮在清单为空时追加提醒，纯问答才可跳过。
  - **测试/构建**：459 用例 4300 断言全过；web / webview / whaleui 三变体编译通过。


<125>(FIXED/AUDIT): 自动轮“拿不准就换活”/auto_stop、auto 关闭即时生效、引导队列 UI、多规划文档、provider 路由、xmake 独立开关与 build_all。
  - **自动轮不让一个未知点停掉整轮**：全局规则新增“拿不准/被阻塞的步骤写进 plan/todo，先做不依赖它的工作；只有确实没有安全下一步才用 auto_stop”。运行时规则每轮也提醒建 todo。新增 `auto_stop` 工具（模型调用，非平常使用）：只结束后续自动续跑，当前回合正常收尾；subagent 工具集不暴露它。`empty_auto_streak`（连续 2 个无工具自动轮停止）继续作为兜底。
  - **关掉自动却继续**：`session.setAutoMode` 以前只写 sessionSettings，没有更新已经存在的 AgentLoop；现在同步 `AgentHost::set_session_auto_mode`，运行中的回合结束时会看到关闭状态。
  - **引导队列 UI**：发送在一轮运行时进入 host 的 `SteeringQueue`，不再产生新气泡；输入框上方显示队列，条目可“发送”（转 immediate，下次调用直接带上）、编辑、删除；后端 loop 在每次模型调用前 drain immediate+round-end，host queue 与 UI 共用同一份数据。`session.append` 现在写 host queue；guidance 仍持久化并在历史重放中作为 user 消息。
  - **多规划文档**：规划改成会话目录 `sessions/<sid>/plans/plan-NNN.md`，头部记录 `status`、`seq`、`turn`（当前轮开始时间）；`plan_update(new=true)` 开下一篇，旧文档保留；`plan_get` 读编号最大的一篇并返回 `plans` 列表。当前同一篇可继续 status/content 更新；reject 会清掉该会话全部规划。工作记录头“规划”按钮打开当前篇。
  - **provider 503**：标题生成请求带 session provider（摘要模型显式覆盖才按名字解析）；subagent 继承 `ContextInput.provider`，不再让标题/子代理按名称落到 HappyAPI 的 selfdeploy 模型。
  - **WhaleJS 卡住**：日志显示该会话 live snapshot `running=true`、`auto_round=3`、13 个工具，provider 是 A6API；usage 里实际 prompt ~180k、cache ~179k，不是低上下文。当前可复现线索不足（可能是 API 长等待/终端工具），但本次已把前台 terminal 超时改成真正 kill、自动轮兜底和 markdown 死循环修好；需要新构建复测。
  - **上下文审计**：usage 行显示 in≈180,892 / cache≈179,456（A6/deepseek-v4.1-flash），说明实际发送并未“异常少”；水位低是因为窗口大（1M 量级），不是提前压缩。历史重放只过滤空自动轮，真实 user/assistant/tool 内容仍保留；新增 `empty_auto_rounds_are_not_replayed` 和 first-short-view 持久化用例。
  - **xmake**：新增 `--web/--webview/--whaleui` 独立开关；单变体仍由 `--variant` 选择（一个 target 不能同时链接两个 host），多选编译用 `scripts/build_all.py`（项目级 xmake.lua 不能注册 task，之前的 `xmake build-all` 已移除）；文档更新。
  - **测试/构建**：460 用例 4313 断言全过；web / webview / whaleui 三变体编译通过。


<126>(FIXUP/AUDIT): 补上一轮漏掉的新反馈：无 todo 时自动轮终止、旧 todo 清理、xmake 多编译的真实边界。
  - **自动轮没有 todo/plan 也继续**：以前 `should_auto_continue` 只看 todo/plan，模型不建清单时自动轮直接结束。现在 AUTO 模式下，一个**实际执行过工具**的回合会继续（`turn_had_tools`，仅主 loop、非 unattended）；下一轮如果只有文本/无工具，空轮守卫停止；不会把纯问答无限续。新增 `loop_auto_continues_after_tool_work_without_todo`。
  - **旧 todo 清理规则**：全局规则新增“开始新任务前先 `todo_clear` 或 `todo_erase` 过时项；只有同一任务延续才复用旧清单”，避免模型把上一任务的完成项留在新清单里。
  - **xmake 的真实边界**：`xmake f` 已新增 `--web/--webview/--whaleui` 三个独立开关，但单个 target 图只能链接一个 host（web exe 和 WebView 窗口是不同二进制）。项目级 `xmake.lua` 不能注册 task，`xmake build-all` 已删除；多选编译用 `scripts/build_all.py --web --webview [--whaleui]`，逐个 configure/build 到同一输出目录。未把它伪装成真正的三 target 同时链接。
  - **WhaleJS 卡住**：现有证据是 `running=true`、`auto_round=3`、13 个工具、provider=A6API，usage `in≈180k/cache≈179k`；没有可复现的阻塞栈。已排除“上下文异常少”；本次已修前台 terminal 真正超时 kill、自动轮空转/无 todo 继续和 markdown 死循环，需用新构建复测。若仍卡，`[res]` 会显示 `turn_running`/`auto_round`/threads/终端状态，可直接区分 API 等待、终端子进程或 UI。
  - **上下文审计**：`[usage]` 的实际 prompt 约 180k（cache 179k），不是漏发/提前压缩；历史过滤只跳过空自动轮，真实 user/assistant/tool 内容保留（`empty_auto_rounds_are_not_replayed`）。水位低是窗口大，不是信息被吞。
  - **测试/构建**：461 用例 4317 断言全过；web / webview / whaleui 三变体编译通过。


<127>(ROOT CAUSE/FIX): 逐条重审上一轮反馈；修掉此前误当成“已解决”的新问题。
  - **终端“十几个点进去变几个”**：真因不是列表过滤，而是 `terminal.output` 事件不带 kind。UI 在第一条输出时把每个 model `terminal_exec` 都注册成 TermItem、塞进 `term_order`（于是有编号），会话圆点计数也把它算进去；下一次 `terminal.list` 按“user 或带 label 的 model 终端”过滤，幽灵记录消失，于是计数/编号与列表对不上。现在 tick 事件带 `kind`/`label`；UI 只注册可打开的终端，旧的幽灵记录在收到同一 tid 的输出时移除；活动会话计数也只数 user/labelled。新增 `uiapp_terminal_output_ghost_is_not_a_terminal`。
  - **timeoutMs 30 分钟不生效**：前台超时已经改为 terminate→2s→kill；但**后台终端根本没有 waiter**，`timeoutMs` 只在 `reproc_wait` 分支读取，`terminal_spawn` 的 60000ms 被完全忽略。现在 Proc 保存 deadline，`tick()` 到期先 terminate、1.5s 后 kill，全程非阻塞；省略 timeoutMs=不限（长构建不会被默认值杀掉）。工具描述同步改为“到时终止，不转后台”。新增 `terminal_background_timeout_kills`。
  - **短视图误判（关键）**：窗口判断用的是**原始 turn JSON** token 数，而实际重放会把 tool `detail`（完整命令输出/编辑 before-after）投影成 2400 字节以内。一个 180k token 的会话在原始 JSON 里可能几十万，窗口没满也会触发短视图，把早期历史换成摘要。现在 `raw_tokens_all`、`effective_tokens`、短视图保留轮的收缩全部用 `replay_tokens()`（真正送出的中性消息）计算；`keepTurns`（默认 8）先保留，只有“摘要 + 最近轮”仍超窗口时才逐轮多折一条。新增 `short_view_uses_projected_history_not_raw_turn_json`。
  - **上下文窗口按错 provider 取**：`deps.context_limit(model)` 遍历所有供应商，返回第一个同名模型的窗口。A6API 的 deepseek-v4.1-flash（1M）可能读到另一家同名条目的 128k，水位和短视图一起错。签名改成 `(provider, model)`；会话 provider 精确优先，provider 已选但模型未知时返回 0（不借别家的窗口）。标题请求也优先用 session provider，摘要模型被覆盖时才按“实际提供该模型的连接”解析。
  - **关自动仍续跑**：`stop_code=="round-limit"` 分支直接 `auto_continue=true`，绕过了 `auto_mode`。之前只修了 `should_auto_continue`，所以工具轮达到上限时仍会继续。现在该分支要求 `auto_mode && !unattended`；新增 `loop_round_limit_does_not_auto_continue_in_manual_mode`。
  - **引导不是双模式**：`AgentLoop::send` 在运行中把文本压进内部 `steering_queue_`，但 host 装了 `drain_steering` 后 `apply_steering` 只读 host queue，内部队列永远不 drain——引导静默消失。现在两处都 drain。更根本的是“发送还是引导”改由后端在真实 loop 状态上决定：`AgentHost::send` 发现回合在跑就 `steering_push(round-end)` 并返回 `{queued:true}`；UI 不再用可能过期的 `st_.turn_running` 预判，先显示乐观气泡，收到 queued 后把 user+空的 assistant 气泡都撤回、刷新队列并提示。这样旧任务不会被误判结束，terminal/tool 不会写进“新任务”，切页也不会恢复错的任务。`turn.started`/`auto.next` 负责保证等待气泡存在。
  - **provider 503 与“同时发两家”**：503 是标题请求（后台独立调用）缺 provider，按名称落到 HappyAPI 的 `selfdeploy/...`，主回合仍走 A6，所以报错但没停。现在标题请求带 session provider；主回合/子代理/标题每次只发一个连接，不存在同一请求并发发两家。残留：真正的多供应商并发只出现在余额探测（设计如此）。
  - **WhaleJS 一直卡住**：现有 `runtime.json` 是 `running=true`、`autoRound=0`、13 个工具、最后一条 usage ~180k，说明不是上下文小；更像 provider 长等待/心跳把回合挂住（旧 HTTP timeout 是 per-read，不是总时长）。新增模型调用**无进展看门狗**：10 分钟没有任何 delta 就通过 `req.cancel` 中止，`ProviderRuntime` 对取消不再重试，回合成失败而不是永远 running。这不是已复现根因，只是把“半小时间一直 running”封住；新构建仍需在 WhaleJS 会话复测。若复现，`[res]` + usage 可区分 API 等待/终端/UI。
  - **todo 规则矛盾**：旧规则一边说“任务小就不建清单”，一边说“尽量保持清单”。删掉前者：只有纯问答可以没有清单，只要动手就先 `todo_add`；开始新任务先清旧清单。
  - **xmake 多编译边界**：`--web/--webview/--whaleui` 三个开关在 `xmake f` 里可见，但单个 target 图只能链接一个 host；`scripts/build_all.py` 逐变体 configure/build 到带变体名的产物。本次已用它实际构建 web/webview/whaleui 三个 exe，但这不是“一个 xmake 调用同时编三个 target”，不伪装成那样。
  - **仍未闭环/诚实边界**：多规划只有“当前篇”直开按钮，`plans[]` 列表在后端可用但 UI 没有历史列表；短视图修复是单元测试+代码路径，未在真实长会话端到端复测；引导队列 UI 未在原生窗口手测；WhaleJS 卡住未复现出新栈，看门狗是缓解不是根因证明。
  - **测试/构建**：465 用例 4328 断言全过；web / webview / whaleui 三变体实际编译通过（`build_all.py`）。


<128>(ROOT CAUSE/FIX): 取消“保留最近 N 轮”的截断式短视图；改为全历史消息压缩；修复 81% 不压缩、自动轮压缩、中止延迟。
  - **首先认错**：上一版把 short-view 的 `keepTurns` 默认设成 8，并把它当成窗口不足时的常规路径。这不是“压缩”，是丢弃最近 8 轮以外的消息，破坏记录也破坏前缀缓存。已删除该策略：`keep_turns` 现在只保留字段兼容，值被忽略（默认改 0）；压缩时**每一轮都折进摘要，不保留任何原文后缀**。
  - **两套窗口**：`full.json` / turn shards 仍然是完整记录；`HistoryBuilder` 只构建“模型请求上下文”。压缩不再截断消息，而是把全部轮次写成逐轮 digest（每轮一小段，按轮数分配预算，保证**最新轮也在**）。只有“摘要 + system/tools”仍超过窗口时才进入 short-view fallback，fallback 只是进一步缩小摘要预算，不是丢消息。
  - **81% 不触发压缩（真因）**：`UsageStore::query` 把最后一行（失败的流，没有 `in/out`）当成 `sum.last`，于是 `last_prompt_tokens=0`，下一次 `should_compress` 永远看不到 81%。UI 的水位来自上一次有 token 的请求，所以显示 81%，压缩却不发生。现在只有 `in>0 || out>0` 的行才能成为 last；新增 `usage_last_skips_rows_without_tokens`。81% 是简单除法（`last_in/context_limit`），没有额外门。
  - **自动轮中途达到水位**：用户回合只在 `run_turn` 开始检查一次；长工具链在回合中途把水位推到 80%+ 时，下一次 auto round 仍带着旧的全量 messages 发出去。现在 auto 续跑前检查水位；达到阈值就从刚持久化的完整历史重建压缩请求（system + 全历史摘要 + 本轮回答 + 继续 nudge），保存 `compaction.json` 并发出 `context.compressed`。新增 `loop_compacts_between_auto_rounds_at_water_level`。
  - **压缩提示**：`context.compressed` 的 toast 改为明确说“全部历史 → 摘要，完整记录仍在会话里，未截断消息”；上下文百分比旁边新增“摘要”badge（tooltip 说明 request context 与完整记录的区别）。`session.loopState` 返回 `compacted`，重开旧会话也显示。
  - **拿不准的步骤**：旧规则让模型把不确定/有风险的步骤写成 todo 继续做，等于鼓励它执行风险行为。改成：**不要写成可执行 todo，不要猜**；把问题/原因/选项留在当前上下文和工作记录里，先做安全且独立的步骤，本轮最终回复明确报告未决点。只有完全没有安全下一步时才 `auto_stop`。
  - **中止延迟**：按钮以前只设 `abort_requested_`，而 cancel 只在 SSE `on_chunk` 里检查；provider 没有数据时读阻塞到 HTTP read timeout，UI 要等几分钟才显示结束。现在两层：
    1. UI 点击立即把当前 assistant 标记结束（streaming=false、ended_at）、`turn_running=false`、显示“正在停止…”，不再等后端回包；收到 `loop.interrupted/suspended` 后再清 `stop_pending`。“继续”在中止完成前不出现，避免和 abort 赛跑。
    2. `HttpRequest` 增加 `cancel` 回调；`HttplibNetClient` 起一个 50ms 轮询的 watcher，取消时直接 `Client::stop()` 关闭 socket。`ProviderRuntime` 对取消不再重试，所以中止是“标记结束 + 断连接”，不需要等流返回。
  - **仍未完成/边界**：webview 变体因用户正在运行 `flashsight-webview.exe`（PID 9480）导致输出文件被占用，`build_all.py` 链接失败；已在 `build_verify` 目录完成同一份代码的 webview 链接，并把新二进制放到 `temp/flashsight-webview-new.exe`。关闭正在运行的窗口后重跑 `build_all.py` 即可覆盖正式产物。中止的 socket watcher 没有自动化网络测试（单测不碰真网），只做了编译与路径审查；需要在真实模型流上复测“点中止→立即停”。
  - **测试/构建**：467 用例 4344 断言全过；web / whaleui 实际编译通过；webview 在备用 builddir 编译链接通过。


<129>(ROOT CAUSE/FIX): 每次调用后判断；模型总结代替逐轮预算；短视图丢工具保留每轮输入/回复；引导队列/立即单条；中止去掉继续；不再向模型报上下文占用。
  - **每次调用后判断**：`run_loop_impl` 在工具轮之间的下一次调用前检查 `last_in_tokens / context_limit`；超过阈值就把当前内存 messages 交给模型总结（`compact_in_memory`），替换成 system + 全历史摘要，并置 `compact_pending_` 使下一次用户轮强制压缩磁盘历史。回合结束时（没有 auto 续跑）再调用 `compress_durable_history`：从刚持久化的完整历史生成摘要、写 `compaction.json`、发 `context.compressed`，不用等下一次手动发送。auto 续跑边界也走同一个 helper。
  - **不再按轮给预算**：压缩摘要由模型生成。`HistoryBuilder::Options::model_summarizer` 接收完整 material（上一条摘要 + 每一轮 user 原文 + assistant 回复 + 工具名/摘要），prompt 明确要求保留：用户长期要求/约束/偏好、当前和近期需求、上一摘要里的未决问题、关键决定/文件/命令/结果。生产路径由 `AgentLoop::summarize_session` 调模型（独立的 `sid#summary` 用量桶，不污染水位）；只有单元测试/嵌入调用没有 summarizer 时才用确定性 digest fallback。
  - **短视图改为丢工具调用**：窗口连摘要都放不下时，`short_view_messages` 保留 system + 每一条 user 输入 + 每一条 assistant 回复，丢掉全部 toolCalls/tool 结果，不按轮截断预算。短视图的 `summary` 也保存这些 U/A 行，重开可复用。
  - **引导队列新语义**：队列里的全部条目在下一次模型调用一次性带上（`drain_all`）；点“立即”只 `take` 这一条，打断当前调用，等 loop park 后用 `session.continue(suppressQueue=true)` 只发送这一条，其余队列保留到后续调用。`AgentHost::send` 在 parked 时会把队列 + 输入一起续跑，所以挂起期间写的引导也会在继续时发送。
  - **引导显示**：`ChatMsg::guidance` + `work-guidance` 独立块，工作过程里用户引导和模型 narration/tool 分开；stored turn 的 `guidance` 重开也恢复。运行中composer 增加“引导”按钮（`comment-dots`，与正常 `paper-plane` 发送不同图标）；正常的发送在运行中仍然按队列处理。
  - **去掉继续按钮**：中止后不再显示“任务已中断 [继续][忽略]”条；仅保留短暂的“正在停止…”，随后正常发送（或队列续跑）即可。`stop_pending` 期间不显示继续，避免和 abort 赛跑。
  - **不向模型报上下文占用**：`build_runtime` 删除 context% / tokens 行。模型无法利用这个数字（压缩由宿主自动做），UI 仍显示给用户。
  - **仍未验证**：中止的 socket watcher 仍无真实网络单测；引导“立即”打断→单条续跑、压缩后的模型摘要、工作过程引导块都需要在新构建里手测。webview 正式产物仍被正在运行的 `flashsight-webview.exe` 占用，最新二进制在 `temp/flashsight-webview-new.exe`；关闭窗口后跑 `build_all.py` 覆盖。
  - **测试/构建**：470 用例 4359 断言全过；web / whaleui 最新代码编译通过；webview 在备用 builddir 编译通过。


<130>(FIX): 引导按钮替换规则/图标；WhaleJS 无进展看门狗；后台事件不再重绘当前页；旧历史渲染路径复核。
  - **引导按钮**：运行中且输入框/附件非空时，主按钮替换成“引导”，图标是 `comments`（与正常 `paper-plane` 不同）；输入框和附件都为空时才显示“中止”。输入框只在 empty↔non-empty 边界触发一次 render，不会每敲一个字重绘。
  - **WhaleJS 01:54 卡住证据**：`runtime.json` 最后工具是 1676（01:48），之后 usage 再也没有记录；`running=true`，autoRound=0，模型调用没有产生任何 token。不是终端进程还在跑，而是**终端结束后的下一次模型调用挂住**（旧 23:19 二进制没有看门狗）。新增 `Options::model_progress_timeout_ms`（默认 10 分钟），`req.cancel` 超时返回 true；`HttplibNetClient` 的 CancelWatch 调 `Client::stop()` 断 socket，`ProviderRuntime` 对取消不重试。新增 `loop_aborts_a_model_call_with_no_progress`（用 30ms 预算验证）。旧进程不会获益，必须用新二进制；正式 webview 仍被运行中的旧实例占用，最新在 `temp\flashsight-webview-new.exe`。
  - **后台会话事件不再重绘当前页**：以前背景会话的 `stream.delta/tool.start/tool.update/assistant.interim/loop.usage/todo.updated/terminal.output` 每个事件都 `render()` 当前页；两个会话并行时，另一个会话 300+ 工具事件会让可见页面反复 build/diff，表现成“无响应”。现在这些 hot 事件只更新该会话的 stashed view，不再重绘当前页；turn/loop/auto/subagent 等生命周期事件仍立即渲染，tab/dot 不延迟。
  - **旧历史 markdown**：复核了路径——`msg_nodes_` 以 (uid,rev,sig) 命中时直接复用同一 VNode，`tool_block_cached` 对每个工具行单独 memo，`markdown_blocks` 只在该消息 rev/sig 变化时重建；固化的旧消息不会在每次 render 重新解析 markdown。真正的重复开销来自上面的后台事件重绘和 streaming 消息的每秒计时。没有再加历史截断或渲染窗口。
  - **仍未验证**：按钮切换、后台不重绘、看门狗都需要在新 webview 手测；`dom_slots` 在旧进程里每 30 秒 +1 的小泄漏仍未处理（不是本次卡死原因）。
  - **测试/构建**：471 用例 4361 断言全过；web / whaleui 最新代码编译通过；webview 在备用 builddir 编译通过。


<131>(FIX/ANALYSIS): 三个变体改为真正的 xmake target；推理流不再被忽略（长请求假死的直接原因）；缓存异常分析。
  - **xmake 三 target**：删除 `scripts/build_all.py` 和 `--variant/--web/--webview/--whaleui` 配置。现在图里就是 `flashsight-web`、`flashsight-webview`、`flashsight-whaleui` 三个可执行 target，外加 `fs_ui_host_webview`/`fs_ui_host_whaleui` 两个宿主静态库；共享 `fs_ui` 只编一次。一条命令 `xmake b flashsight-web flashsight-webview flashsight-whaleui` 在备用目录实测三个 exe 全部链接成功（webview 正式产物被运行中的旧实例占用，不能覆盖）。CI 和 `doc-internal/build.md` 改成按 target 名构建，`package.py` 的提示同步。
  - **长请求“卡住”的直接原因**：ProviderClient 只解析 `delta.content`，完全忽略 DeepSeek 的 `reasoning_content` / OpenAI 的 `reasoning`。`thinking=max` 时模型先流几十万 reasoning token，应用一个 delta 都收不到：UI 看起来完全静止，`model_activity_ms_` 也不更新，原来的看门狗会把它当无进展（甚至误杀）。usage 里那次 `latency=390177ms, out=4096, cache=0` 的调用就是这种长思考；它不是死连接。现在：
    - `ChatRequest::reasoning_delta`；OpenAI SSE 解析 `reasoning_content`/`reasoning`，累积到 `ChatResponse::thinking`；
    - `ModelCallRequest::on_reasoning` → `AgentLoop` 更新活动时间、写 `live_thinking_`、发 `thinking.delta`；UI 把内容放进 `ChatMsg::thinking` 并展开，不混进答案；
    - reasoning 也标记为 `emitted`，中途断流不会重试并重复可见内容；流结束时把 thinking 持久化到 assistant turn；
    - 无 progress 的硬看门狗仍是 10 分钟（`model_progress_timeout_ms`），现在不会被正常长思考误触发。
  - **缓存命中分析**：该会话 usage 的异常不是 80% 的单次命中，而是**少数 `cache=0` 或 `cache=256` 的 30 万 token 请求**把累计命中率拉到约 80%。例如 `in=307640/cache=0`、接着 `in=307405/cache=256`、`309246/256`、`311104/256`、`313077/256`。`256` 意味着上游只命中了开头约 256 token（系统提示），不是普通的缓存 TTL 归零；这更像**中转站把请求路由到了没有该前缀缓存的上游通道**，或该通道只缓存了系统段。应用侧检查：同一 provider/model、system/tools 顺序稳定、runtime 块只在最新 user 消息末尾；`compaction.json` 在这段时间没有更新，因此不是压缩前缀重排。暂未在应用里找到会周期性改写前缀的路径。要彻底区分“应用前缀变了”和“中转站换通道”，下一步应在每次请求记录 prompt 前缀 hash；本次没有伪造这个结论。
  - **测试/构建**：471 用例 4361 断言全过；一条 xmake 命令在 `build_verify` 下实际链接出三个 exe；正式 `flashsight-web.exe`/`flashsight-whaleui.exe` 已更新，`flashsight-webview.exe` 仍被运行中的实例占用，最新在 `temp\flashsight-webview-new.exe`。


<132>(ROOT CAUSE/FIX): WhaleJS 卡住是前台 terminal_exec 里 run.exe 永不退出且 timeout 失效；工作过程思考改为按到达位置插入、可折叠、结束自动折叠。
  - **WhaleJS 16:25 卡住的现场**：gdb attach 到 16720，线程栈停在 `TerminalManager::spawn -> reproc_wait -> WaitForSingleObjectEx`。子进程树：bash -c `gcc ... | tail; echo "=== TRANSLATED ==="; ./temp/emcctest/run.exe | tail`，`run.exe`（PID 26752）从 16:25 一直活着，日志停在 `=== TRANSLATED ===`。模型调用不是阻塞点，是 terminal_exec 命令本身没有退出。
  - **timeout 为什么没生效**：前台等待用 `timeoutMs`；模型可以传 0 表示不限，或传一个很大的值，于是 `reproc_wait` 直接无限等。现在前台命令 `timeoutMs<=0` 按 60000ms，且硬上限 10 分钟；后台 `terminal_spawn` 的 0 仍表示不限（后台有 tick 超时）。
  - **中止也要能杀**：新增 `ToolContext::cancel`，`AgentLoop` 注入 abort 标志；前台等待改成 100ms 切片轮询，cancel 后立即 terminate/kill，返回 `cancelled`，不再等满 timeout。`AgentHost` 的 terminal_spawn 回调带上 cancel。新增 `terminal_foreground_cancel_kills`。
  - **工作过程顺序（按 note <96> 的原始要求回正）**：不是“工具 → 解说 → 思考”三段，也不是把整轮 reasoning 合成一个块丢在最后。现在 `ChatMsg::ThinkBlock{text,after,open,streaming}` 按“到达时已执行工具数”插入同一条流：工具前到达的思考在工具前，工具后的思考在工具后。`thinking.delta` 追加到当前段；`stream.delta`/`tool.start`/`assistant.interim`/`turn.done` 会把当前段标成结束并自动折叠。思考块点击可展开/折叠；旧存储的单个 `thinking` 作为兼容块保留。
  - **持久化/重开**：assistant turn 存 `thoughts`；`live_state`/`attach_live_turn` 也带 `thoughts`，切页/重开还原位置和折叠态；`message_sig`/debug 统计包含 thoughts。
  - **测试/构建**：473 用例 4373 断言全过；新增思考流自动折叠/位置、前台 terminal cancel 用例。


<133>(ROOT CAUSE/FIX): 前台 terminal_exec 的预算由工具强制 60s，到时返回并转后台；终端 UI 与后端重新接上（事件丢字段/列表过滤/计数覆盖）；思考块完全复用工具折叠行。
  - **60s 是工具的预算，不是模型参数**：旧代码允许模型传 0（→60s）或最高 10min；模型传个大值就会“一分钟早过了还不返回”。现在前台 `terminal_exec` 的 wait_ms = min(模型 timeoutMs>0, 60000)，省略/0 也是 60000；再大的值也只等 60s。后台 `terminal_spawn` 的 0 仍是不限（显式 timeoutMs 由 tick 在后台执行）。
  - **到时返回，不是杀死**：60s 到达时 `reproc_wait` 返回 ETIMEDOUT，进程不再 terminate；`promote_to_background` 把它改成 model-bg（wakeOnExit=true），返回 `status:"running"`、`timedOut:true`、`budgetMs:60000` 和已产生的输出，模型自己决定 terminal_poll / terminal_kill / 继续等。用户中止仍立即 terminate→2s→kill，两个分支分开。工具结果 summary 明确写“超时（60000ms），命令已转后台（终端 #N）”，不再看起来像普通完成。
  - **为什么 UI 看不到终端（两条断链）**：
    1) `FsApi::terminal_tick` 重新构造了 `{sid,tid,text}` 事件，把 manager 已经带上的 `kind/label/timedOut` 全部丢掉，UI 只能把 model 终端当 ghost 隐藏；
    2) `terminal_list` 只显示 user 或“带 label 的 model 终端”，无标签的 `terminal_spawn`/晋升后台终端永远不出现；`terminal.output` 的 UI 分支用同一错误谓词，`live_session_row` 又用未加载的空本地表覆盖后端 terminalCount。
    现在事件 payload 原样透传；`terminal_list` 的谓词是 user / model-bg / 带 label，且必须（运行中或日志存在）；UI 输出分支同一谓词；会话圆点取 max(后端计数, 本地计数)；terminal 工具的 `tool.update` 后主动 `load_terminals`。无标签的 model-bg 在“所有终端”里可见，并新增“超时·后台 / 超时退出”状态。
  - **日志事件还有一处断链**：`tick()` 用“本次 tick 开始时 p.out 的大小”判断新输出，而前台 spawn/poll 在 tick 之前已经把输出 drain 完，导致 foreground 的 terminal.output 从不发出。改为和 `p.reported` 比较（1MB 截断时同步 reported 的旧逻辑保留）。新增 FsApi 用例断言事件带 kind，以及超时记录出现在 terminal.list 且仍 running。
  - **思考块复用工具折叠组件**：删除自定义 `think-block/think-head/think-body`，`thoughts[i]` 和旧的单个 `thinking` 都渲染成 `ToolBlock{name:"思考", detail:text, expanded:open, running:streaming, plain:true}`，走 `tool_block_cached`（流式时不缓存，否则每个 token 的完整 growing text 都会进 4000 条 row cache）；点 `tb-head` 发 `think:<idx>`/`legacy-think`，与工具行完全同一套折叠。`plain` 关掉 JSON 高亮，`tb-prose` 让正文换行而不是横向滚动。
  - **为什么整组不显示**：`chat_message` 的 `has_work` 只看 thinking/tools/interim/work_live，漏了 `thoughts`；纯 reasoning 的第一轮会整块不渲染。已加入 `!m.thoughts.empty()`。旧存储的 thinking 现在默认折叠（`thinking_open` 默认 false），点开可见；测试同步改成点开后再断言文本。
  - **测试/构建**：480 用例 4419 断言全过；新增 `terminal_foreground_timeout_detaches`、`terminal_foreground_budget_is_capped`、`terminal_registry_timed_out_roundtrip`、`uiapi_terminal_output_event_carries_kind`、`uiapi_terminal_timeout_is_listed_and_running`、`uiapp_thinking_row_uses_tool_fold`、`uiapp_terminal_output_background_model_terminal_is_visible`、`uiapp_backend_terminal_count_survives_empty_live_list`。`xmake b flashsight-web flashsight-webview flashsight-whaleui fs_tests` 一条命令重编三变体并通过。


<134>(ROOT CAUSE/FIX): 两个会话同时工作时的假死不是模型/上下文，而是终端 poller 在 `reproc_wait` 里持锁永久阻塞，随后全局 UI 锁与终端锁交叉锁死；同时修正思考/解说顺序、思考图标与空思考、引导乐观气泡和队列上界。
  - **现场（gdb 21684，2026-11-10 01:21）**：线程 2（终端 poller）在 `TerminalManager::tick -> reproc_wait -> process_wait -> WaitForSingleObjectEx`；线程 8（`terminal.grid`）持有 UiApi 全局锁等终端 `mu_`；线程 9（WhaleJS 的 `terminal_exec`）和线程 5（WhaleUI 的 `terminal_poll`）都在等 `mu_`；线程 6/7/10/12/13 都在等 UiApi 全局锁；主线程在 `~NativeBackend` join 这些 worker。两个会话共享的正是这一条链：poller → `mu_`，UI 终端路由 → 全局锁 → `mu_`。
  - **为什么 60s 兜底没生效**：`reproc_wait(handle, 0)` 在 Windows 上不是非阻塞检查。它的 `pipe_poll` 把 exit pipe 可读当成“进程已退出”，随后 `process_wait` 调 `WaitForSingleObject(INFINITE)`；BusyBox 起子进程（这次是 `run.exe`）时会提前关闭继承的 exit pipe 句柄，于是 pipe 可读但 shell 还活着，等待永不返回。前台 60s 切片、tick、poll、kill 全踩同一个坑；取消/看门狗也救不了，因为 turn 线程卡在获取 `mu_`，根本没进入模型调用。
  - **修复**：`Proc` 自己保存 `pid` + `OpenProcess(SYNCHRONIZE|QUERY_LIMITED_INFORMATION)` 句柄（POSIX 用 `waitpid(WNOHANG)`），`try_wait` 真正非阻塞；`spawn/poll/tick/kill` 不再调用 `reproc_wait`。kill 在锁内 terminate，释放 `mu_` 后再等退出（2s+2s），不会把其他会话按在锁上；析构也不再使用 NULL stop actions（以前只是关管道，子进程会变孤儿），改为 terminate+kill。新增 `terminal_foreground_timeout_with_a_shell_child`（`sleep 5 & wait`）复现 BusyBox 子进程形态，并断言 tick 在 1s 内返回。
  - **共享注册表竞态**：`TerminalRegistry` 没有锁，`terminal_list/session_list/terminal_show/terminal_tick/spawn` 在 worker 上直接读写 map。现在 manager 的 `mu_` 改成 recursive，新增 `entry_snapshot/entries_for_session/add_saved_entry`，所有 FsApi 读都拿锁拷副本；UI 的 `terminal.grid/poll/kill/tick` 从 UiApi 全局锁排除（它们只碰 manager 自己的锁），避免“全局锁 → 终端锁”的交叉等待。
  - **思考与正文顺序**：同一轮里 reasoning 在模型调用过程中流出，`assistant.interim` 在调用返回后才发出，两者带同一个 tool anchor；旧渲染器先 flush interim 再 flush thought，导致后到的解说排在先到的思考上面。现在同一 anchor 先思考后解说，尾部的思考也排在同轮解说之前。新增 `uiapp_thought_precedes_narration_at_same_anchor`。
  - **思考图标/空思考**：思考行改用 `fa-brain`，不再显示工具的成功勾；`text_is_blank()` 过滤只有空格/换行的 reasoning（不建行、不算 has_work、不参与未读工作块），存储 turn 和 live snapshot 读取时也跳过。新增 `uiapp_blank_thought_is_not_rendered`，`uiapp_thinking_row_uses_tool_fold` 断言没有 `tb-ico ok`。
  - **引导气泡与队列**：`dispatch_message` 在 `turn_running || auto_round>0` 时不再先画用户气泡/等待占位符再撤销，只清空输入并发送；后端回 `queued` 即只刷新队列。若 UI 状态过期而后端实际开了新轮，则由 `turn.started`（携带用户文本）在回答前插入问题气泡和占位符（文本不会丢）；发送失败恢复输入。队列硬上限 `kMaxSteeringItems=20`，满了返回错误而不是静默顶掉旧项；`.steer-queue` 增加 `max-height:min(220px,32vh)` + 滚动，不再把输入框顶出窗口。新增 `uiapp_guidance_send_draws_no_bubble`、`uiapp_guidance_race_draws_turn_from_reply`、`steering_queue_is_bounded`。
  - **测试/构建**：486 用例 4465 断言全过。主 build 的 `flashsight-web` 和 `flashsight-whaleui` 已重链；正式 `flashsight-webview.exe` 被卡死的旧实例占用，最新用独立 builddir 构建后复制到 `temp\flashsight-webview-new.exe`（该临时 builddir 已删除）。**旧进程不会获益，必须关掉重开新二进制。**


<135>(ROOT CAUSE/FIX): 压缩摘要没有进入会话正文，54% 是压缩后新长出来的 312 轮；真正的问题是“摘要”标签常驻 + 后台压缩事件未按会话隔离 + 关窗不中止 agent 导致控制台不退；引导按 tool anchor 落在工具后并截断。
  - **压缩没有漏进正文**：扫描 WhaleUI 会话 030-037 全部 turn，没有任何 assistant/user 文本包含 `[Earlier conversation was compacted]` 或 `[Key points]`；摘要只作为 `prior_summary` 拼在模型请求里。可见的“压缩漏出来”是模型行上的常驻“摘要”标签，已删除。
  - **54% 不是压缩失败**：`compaction.json` 的 savedAt=1794159114361（283 轮），之后 usage 的前几次请求是 19,184 / 19,850 / 20,165 / 20,474 tokens（1M 窗口约 2%），说明摘要确实把上下文降回清爽水平；当前 551,903 tokens / 54% 是压缩后又积累了 **312 轮**，达到 80% 阈值（`history.compressAtPct=80`）前不会再次全量压缩。边界处还看到 814k 整段请求与 20k 请求交替（814575/815371，cache≈814k），像是同一会话曾有第二个执行者/实例；本次没有加跨进程会话锁，先记录证据。
  - **水位立即反映下一次请求**：`HistoryResult` 新增 `projected_tokens`（system+tools overhead + summary），`context.compressed` 增加 `estTokens`；UI 收到后把 `context_tokens/context_pct` 直接改为下一次请求的估算值，不再停留在触发压缩的 80%/54%。`est_tokens` 保持“不含 system 的对话内容”语义，`compress_actually_shrinks_messages` 继续成立。`context.compressed` 与 `steering.applied` 移入 `apply_session_event`，后台会话的压缩/引导不再丢，也不会把 toast/标签打到当前会话上。
  - **关窗后控制台不退出**：`NativeBackend::~NativeBackend` 以前直接 join 8 个 worker，正在跑的 turn/subagent 会把主线程一直按在 join 上。现在顺序是：退订事件监听（`FsApi` 的事件表加 recursive mutex，remove 会等 in-flight emit）→ `abort_all_agents()`（`AgentHost::abort_all` 置 `shutting_down_`、interrupt 所有主 loop；子代理 loop 不在 loops_，通过新增 `Options::external_cancel` 在模型/工具/摘要请求里读到同一标志）→ 停终端 poller → 再 join worker。子代理工具现在继承 `ctx.cancel` 并重绑 `terminal_spawn` 的 cancel；标题/摘要这类 post-turn 网络调用也检查 shutdown/取消，不再拖住退出。
  - **引导位置/长度**：`apply_steering` 记录 `executed_calls_.size()`，落盘为 `guidanceAfter`，`steering.applied` 事件带 `tools`；UI 按这个 tool anchor 在已经跑过的工具**之后**渲染引导（与 thought/interim 同一到达流），不再固定放在工作过程顶部。工作日志中的引导正文截到 240 字节（完整文本在存储轮里，title 可悬停查看）；队列仍是 20 条上限 + max-height 滚动。
  - **测试/构建**：489 用例 4474 断言全过；新增 `uiapp_guidance_uses_its_tool_anchor`、`uiapp_compaction_is_session_scoped`、`loop_external_cancel_aborts_a_blocked_call`。三变体重链；webview 正式 exe 仍被运行中的旧实例占用，新二进制在 `temp\flashsight-webview-new.exe`（没有动用户正在跑的任务）。


<136>(ROOT CAUSE/FIX): WhaleJS 运行中切页上下抽搐/渲染进程崩溃是单个 auto 轮累积 2387 条工具行、每帧全量绘制导致（WebView 19GB、render 2543ms）；同时修 read_image 的图片请求体、edit_file 的 after/入参兼容、输入法/路径提示、项目卡片滚动与左栏收起、缓存单次值、todo/plan 状态与批量添加。
  - **现场（[res] + 运行数据）**：活动会话 msgs=119、tools=2387、tool_bytes=3.3MB、auto_round=46/47、dom_slots=1,416,359、webview_mb=19,296、30 个 WebView 进程、`[slow] render ms=2543`。一个 auto 轮把 47 轮的工具全堆在**同一条 streaming assistant 消息**里；work 折叠在运行中保持打开，每次 tool/stream 事件都重建/补丁全部 2387 行，布局和滚动反馈互相触发，最后渲染进程被内存压死。存储层没有问题，危险的是“把完整工具日志每帧都画出来”。
  - **修复**：`chat_message` 的工作过程只渲染最近 120 行（streaming）/300 行（已完成且用户展开），前面显示“更早的 N 步已省略；完整记录保存在会话中”；thought/interim/guidance 的 anchor 同步跳过隐藏前缀。完整工具记录仍在 turn 里，工具面板/重开可查。新增 `uiapp_huge_work_log_is_sliced`。
  - **read_image 真正进入视觉请求**：OpenAI Chat 的 `tool` 消息不能带 image content；适配器现在把 tool 结果里的图片抽成**紧随工具组之后的一条 user 消息**（`image_url` data URI），Anthropic 保留在 `tool_result` 的 image block，Responses 用 `input_image`。历史回放仍然只带 path/width/height 元数据（project_tool_result 丢掉 dataUri），不会把 base64 每轮重发。新增 `adapter_openai_tool_image_becomes_user_part`（同时验证 Anthropic）。
  - **edit_file**：结果 `changes` 不再回显 `after`（它就是调用方刚发送的 newText；read-back warning 改成提示重新读取）。入参同时接受 canonical `{edits:[{start,end,newText}]}`、flat `{path,hash,start,end,newText}` 和已知别名 `startLine/endLine/text`；JSON 对象 key 顺序无关，未知字段仍拒绝。`edit_file` 描述写明这一点。
  - **输入法/路径提示**：wasm/webview 的 input 监听在 `evt.isComposing` 时不再把半成品拼音送进应用（compositionend 的最终 input 仍会到）；keydown/keyenter 在组合中也不处理。caret 不依赖 DOM：由新旧文本的公共前缀/后缀推导。路径提示围绕 **caret 所在的 token**（不是整段最后一个 `/`），只认含 `/`/`\`、非 URL、非 `-flag` 的 token；接受时替换整个 token（含 caret 后的后缀）并用新增的 `IDom::set_text_caret` 恢复 caret，不再跳到末尾。后台 `complete_path` 支持 `./`（approve 档也允许，`../` 和绝对路径才需要 outside 权限）、Windows drive 绝对路径、以及以**项目文件夹名**开头的 token（`WhaleJS/src/` 按项目根解析，但替换保持用户拼写）。
  - **主页/左栏**：两栏项目卡片在 10 条处截断，**展开控制放在列表最后一行**（“展开剩余 N 个 ▾” / “收起 ▴”），不是标题栏开关，也不是内部滚动盒；展开后显示全部会话。左栏每个项目同样在会话列表末尾放“收起/展开（N）”，收起只隐藏该项目自己的会话，不影响其他项目。新增 i18n `收起/展开`。
  - **输入框 Enter/点击发送无反应**：现场同时满足“2387 行工作过程 + 每帧 2.5s render + WebView 19GB”，UI 线程被渲染占满/渲染进程死亡后，输入事件自然全部失效——不是监听器丢失。行数 cap 是根因修复；另外 IME 改成显式 `compositionstart/end` 状态，compositionend 主动把最终文本交给应用（有些 WebView2/IME 组合在最终 input 上仍报 isComposing=true，单靠 input 判断会吞掉中文和 Enter）。
  - **缓存命中**：`usage.session.cacheHit` 不再用整个会话的累计 cache/in（冷压缩请求会把命中率拖歪），改用**最近一次报告了 cache 的请求**；UI 的命中 tokens 也取该次。`loop.usage` 本来就是单次。
  - **todo/plan**：runtime 增加一行 `状态: todo x/y, plan: active|done|none`；有未完成项时明确“不要提前总结收尾”，全部完成提示 `todo_clear`，plan active 也不能总结。全局规则同步中英文。`todo_add` 支持一次 `tasks:[...]`；add/check/erase/clear 只返回 ids/pending/total，不再每次回传整张清单（`todo_list` 才返回全文）。
  - **测试/构建**：491 用例 4491 断言全过。`flashsight-web`/`flashsight-whaleui` 已重链；正式 `flashsight-webview.exe` 仍被正在跑的任务占用，新二进制在 `temp\flashsight-webview-new.exe`。**没有关闭用户的 FlashSight**；当前进程还是旧二进制，崩溃/输入/界面修复要等任务结束重启后生效。


<137>(ROOT CAUSE/FIX): “启动时点不了”的按钮/Enter 是 VDOM 每帧 unbind/rebind 监听器与异步 DOM 批次的竞态；主页改为整表滚动、左栏改为 10 条后收起；路径提示改为整串贪心路径区间 + caret 命中；错误会话不再显示运行中。
  - **按钮/Enter 启动丢了（结构性根因）**：`patch_events` 以前发现 handler id 变了就 `dom.off` + `dom.on`。桌面适配器的 DOM 写入走 `ExecuteScript`，是**异步**的；一次启动要连续 render（项目列表、设置、会话列表），浏览器可能还持有上一代监听器，而 C++ 这边 `retain()` 已经把它丢了：点击/输入事件打到 dead id，`fire()` 找不到 handler，于是“按了没反应”。`FS_UI_EVENT_DEBUG` 的批次日志也直接显示同一节点每帧 `unbind ... / bind ...`。现在**活下来的节点保留原监听器 id**：`EventBus::rebind(old_id, new_id)` 把新闭包放进旧 id，`patch_events` 不再对已匹配的 kind 做 off/on，新 id 从 bus 移除。DOM 监听器从创建起永久有效，无论浏览器应用到了哪一批；输入框的 input/keyenter 同样受益。新增 `vdom_surviving_node_keeps_its_listener_id`、`vdom_removed_kind_is_unbound`。重建后的 web 与隔离 webview 实测“新建”能打开新页；原生 `FS_UI_EVENT_DEBUG` 日志里“新建”节点只在创建时 bind 一次，后续 render 不再出现 unbind/bind。
  - **主页/左栏（纠正 <136> 的反向实现）**：主页两栏项目卡片**渲染全部会话**，由 `.proj-right .proj-sessions { max-height:352px; overflow-y:auto }` 直接滚动；没有“展开剩余”行。左栏才是“大于 10 个隐藏”：每个项目最多 10 行，列表末尾显示 `展开剩余 N 个 ▸` / `收起 ▾`，展开只影响该项目。1500px 宽实测：46 行全在 DOM、卡片 `scrollHeight=800/clientHeight=352`、无 more 行；左栏 10 行 + `展开剩余 14 个`，点开后 24 行 + `收起`。
  - **路径提示按位置（用户给的算法）**：新增 `src/ui/ui_path_range.{hpp,cpp}`：`parse_path_ranges()` 贪心解析整串里的路径区间（`./`、`../`、`~/`、POSIX 绝对、Windows drive、`看下./src` 这种中文粘连，以及 `src/ui` 被中文前缀粘住时从 ASCII 段起算；URL/CLI flag 不当作路径，中文标点/引号结束区间），`path_range_at()` 对 caret 做命中测试。UI 只用命中区间作为 `typed` 和替换范围，接受时替换 `[start,end)` 并把 caret 放回插入点之后。实测隔离 webview：输入 `看下./sr` → 菜单 `src/`，Tab 后 `看下./src/`、caret=8，菜单继续列出子目录。新增 `path_ranges_glued_to_cjk_prose`、`path_ranges_find_ascii_path_inside_cjk_prefix`、`path_ranges_windows_drive_and_spaces`、`path_ranges_drive_glued_to_cjk`、`path_ranges_skip_urls`、`path_ranges_stop_at_quotes_and_punctuation`、`path_ranges_multiple_and_caret_hit` 等。
  - **错误会话仍显示运行中**：三处一起收口。① `run_turn` 现在包住整个实现（`run_turn_impl`），`persist_user_turn_only`/历史构建等在任何位置抛异常都会走 `fail_turn()`，loop 落到 `kTurnDone` 并发出 `loop.interrupted`，不会再停在 `kPlanning` 让 `is_running()` 永远为真；新增 `loop_exception_in_turn_start_is_terminal`。② 发送被后端拒绝时，UI 立即撤掉自己画的空回答占位、清 `turn_running/auto_round`、在消息上写错误并刷新 loopState（否则没有 turn.done 来收尾）。③ 切回会话时 `load_session_view` 不再复活 `interrupted` 视图里的 running/auto_round；`refresh_loop_state` 的 `idle` 回包若比 `turn.started` 旧（epoch 变了）就不再生效。
  - **测试/构建**：502 用例 4454 断言全过。`flashsight-web.exe` 已重链并在无头 Edge 里验证“新建”、主页 46 行滚动、左栏 10 条+展开；`flashsight-whaleui.exe` 已重链（本 shell 里 `whaleui_app_run` 立即返回，未做 UI 断言）。正式 `flashsight-webview.exe` 仍被用户正在跑的实例占用，最新二进制在 `build\windows\x64\release\flashsight-webview-new.exe`（隔离 `--root` 下已实测“新建”、路径提示、监听器只 bind 一次）。**没有关闭用户的 FlashSight**，旧进程仍是旧代码，需重启后生效。


<138>(ROOT CAUSE/FIX): 状态改为后端推送并加双时钟防护；工具 summary 从模型输出移到前端生成；complete_step 主界面内联→结束后进子代理；自动轮尊重已完成的 plan/todo；工作事件进历史；主页固定 10 行、左栏 >10 才折叠；WhaleJS 进入不再二次布局/重播动画。
  - **侧边栏状态**：以前 running/error 主要靠 800ms 合并的 `session.list` 与 2s 看门狗，失败显示慢，切走再切回还可能是旧运行态。后端现在在 turn.started/done、loop.interrupted/resumed/state、auto.next/halted、loop.paused、permission/ask 时推 `session.status{sid,running,state,autoRound,error}`；UI 同时更新 active 状态、stashed view 和侧边栏行。仍有两套时钟，所以 `session.list` 回复按 pid 加序号，并记录请求时的 `status_epoch_`：期间有推送就保留推送的状态字段，旧快照不能把“运行中”写回来。切换标签时进入/离开都主动查询：离开会话 `loopState` + 全项目 `session.list`，进入由 `load_session` 再查一次。顺带修了一个真实断链：active 事件的 dispatch 白名单漏了 `subagent.started`，所以前台会话永远收不到子代理行（后台反而正常）。
  - **压缩泄漏**：`turn_to_message` / live snapshot 现在丢弃 role=user 且以 `[Earlier conversation was compacted]`、`[Key points]`、`[Short view:` 开头的内部消息。这类文本只是模型上下文；旧构建若把它写进轮次，重开会显示成用户问题气泡。
  - **WhaleJS 进入抽搐**：切回会话时 stashed 内容和刚取回的历史经常完全相同，旧代码仍无条件替换并再 render 一次；加上 `session_loaded` 每次都被置 true，页面入场动画在已有内容的页面上重播——原生渲染器上就是二次布局/抽搐。现在先逐条比较（role/uid/turnId/text/thinking/streaming/work_open/tools/interim/notices），相同就不替换不重绘；页面动画 token 只在**首次**内容到达时翻转。WhaleUI 的 `scroll_to_bottom` 仍是 no-op（宿主没有 scrollTop API），这是剩余限制，不是这次能补的。
  - **toast → 工作历史**：ChatMsg 新增 `notices`，工作过程末尾以 info 注释行显示。自动继续/停止原因、中断原因、模型（或 provider）切换不再只弹 toast；自动轮的 `autoReason` 随 synthetic user turn 落盘，重开仍是“自动继续 · 第 N 轮：原因”。中断错误本身仍写在 assistant 消息上。模型切换/部分临时事件只在当前工作日志里（未持久化），这是有意的取舍。
  - **中断栏**：恢复“继续”（`session.continue` 空 guidance；失败会还原中断栏），新增“忽略”“复制”。窄 composer（<560px）隐藏文案只留图标，`ib-text` 永不换行，不会再压成两三行。
  - **展开规则**：主页项目卡片全部渲染、`max-height:320px` 正好 10 行，自身滚动（无折叠行）；左栏每项目最多 10 行，`rows>10` 才在末尾放“展开剩余 N 个/收起”，少于 10 不出现。
  - **自动轮**：`plan/todo 都 done` 时不再因为“本轮调用了工具”而续跑。fallback 只在**完全没有 plan 且没有 todo**时启用；只要存在跟踪且 `should_auto_continue` 为 false，就停止。
  - **list_dir / 工具 summary**：list_dir 只返回 `{entries,path,detail}`，删除 `names` / `entriesCsv` 两份字符串副本。工具不再把 `summary` 写进模型内容；`agent_loop` 在序列化前 erase（`subagent_*` 的 summary 是交付物，保留）。行摘要由 `ui_tool_display.cpp` 从 name/args/detail 生成：read_file 路径+行段、edit_file 编辑数+warning 数、list_dir 路径、terminal 命令、subagent id·状态、todo 数量/操作、plan 用 seq、其余 ok/failed；旧轮次回退到存储里的 summary。
  - **complete_step**：全局规则加强“任何需要多文件/多命令的实现步骤都主动派 complete-step，不要留在主会话”。运行中该子代理行 `pending=true`：主界面工具行 + live 文本可见、composer 说明“主界面内联执行”，子代理侧栏暂时隐藏；done 时解 pending 并打包进侧栏。`subagent.done` 带 `status`/`task`，子代理 record 增加 `failed`，失败时工具行红色、摘要显示 id·failed，不再把失败当 done。阻塞等待会轮询父 turn 的 cancel，用户中止时取消子代理而不是把父 turn 钉住。线程入口对 run_subagent 包 try/catch，异常也走 complete+done。
  - **架构自查（本轮发现并处理）**：① 状态“推送 + 轮询”并存 → 用 per-sid/per-pid 序号 + status_epoch 防旧回复；② 显示摘要与模型数据混在一起 → 模型侧 erase、UI 生成；③ complete_step 生命周期跨 UI/子代理/工具三处 → pending 字段 + done 事件统一打包；④ active 事件白名单漏项 → 已补，并在 audit map 记下“事件必须同时进 emit 和 dispatch 白名单”；⑤ 转录相同仍重绘 → 字段级比较，避免动画/布局二次触发。仍需后续处理：WhaleUI 无滚动 API（`scroll_to_bottom` 空实现）、模型切换等工作事件未持久化、list_dir 的 `detail` 参数已无实际作用但为兼容保留。
  - **测试/构建**：509 用例 4493 断言全过；新增 `uiapp_session_status_push_clears_running`、`uiapp_auto_round_reason_is_a_work_note`、`uiapp_complete_step_moves_to_panel_when_done`、`loop_auto_stops_when_tracking_done_despite_tools`、`tool_display_*`、list_dir JSON 断言等。`flashsight-web.exe`（1440px 宽验证 maxHeight=320/overflow=auto）与 `flashsight-whaleui.exe` 已重链；正式 `flashsight-webview.exe` 仍被用户运行中的实例占用，最新在 `build\windows\x64\release\flashsight-webview-new.exe`。**没有关闭用户的 FlashSight**，旧进程仍是旧代码。


<139>(ROOT CAUSE/FIX): 进入会话闪退是 **旧 `fs_ui_host_webview.lib` 与新 `fs_ui.lib` 的 ABI 不一致**，不是渲染/块类型；子代理记录补 markdown+工具查看；大历史按工具行剪枝；本机服务仅 Web 版、0.0.0.0 全版本可开；改端口后的网页重连/网址一致。
  - **闪退现场与根因**：用隔离 `--root` 构造 1 条 user 的最小会话和 83 条/含 7 类工具的压力会话，都能稳定复现 `0xc0000005`；gdb 栈为 `basic_string::_M_construct <- ChatMsg::ChatMsg(const&) <- vector<ChatMsg>::_realloc_append <- UiApp::load_session`。`fs_ui_host_webview.lib` 是 11-12 的旧库（`ui_main_webview.cpp` 用旧的 `AppState`/`ChatMsg` 布局编译），而 `fs_ui.lib` 是当天新库；手工链接 `flashsight-webview-new.exe` 把这套不一致的组合装进了 exe。**这不是本次源码逻辑错误**，而是“手动 relink 绕过了 xmake 的头文件依赖”：头文件变了，host 库没重编。修复：`xmake b fs_ui_host_webview`（及 whaleui host）后重新链接；最小会话与 83 条压力会话均不再崩溃。以后改 `ui_app.hpp`/`ui_components.hpp`/`ui_dom.hpp` 必须重编对应的 `fs_ui_host_*`，测试通过不能证明 ABI 一致。
  - **complete_step**：确认按用户理解工作——运行中留在主代理界面（工具行 + live 文本 + “主界面内联执行”提示），结束后才解 `pending` 打包为子代理面板记录；`subagent.done` 带 `status`/`task`，失败显示 failed；阻塞等待轮询父 turn 的 cancel。
  - **子代理 UI**：记录里的 assistant 文本改用 `markdown_blocks` 渲染（标题/列表/代码/表格），不再是 `<pre>` 原文；assistant 的每个 `toolCalls` 与 `role:"tool"` 结果按 id 配对成 `ToolBlock`（摘要、输入、结果），头部新增“显示/收起工具详情”开关；失败状态显示红色 ✕/“失败”。
  - **性能剪枝（不动可见 DOM 状态）**：`turn_to_message` 对单条 assistant 的工具行只加载最近 300 条（`tools_omitted` 记录省略数），同时按被裁掉的偏移修正 thoughts/interim/guidance 的 anchor 并丢弃被裁前缀里的 note；工作日志提示“更早的 N 步已省略”按 `visible_cap + tools_omitted` 计算。完整工具记录仍在磁盘；可见行的属性/文本/事件照常 patch，不会被剪掉。消息节点/工具行缓存和 120/300 行渲染上限继续保留。
  - **Web 服务监听规则**：所有变体都在 `main` 里 attach `UiServer`；**native 的 127.0.0.1 不启动**（本机服务只属于 Web 版），**0.0.0.0 在三个版本都允许**并会启动（供局域网/远程浏览器）。切换 native 0.0.0.0 → 127 时通过共享 `UiServer` 的异步 stop 线程停掉，不会死锁远程设置请求；设置页显示 `localAllowed` 并在 native 里明确“本机服务只在 Web 版启动”。
  - **重连/网址一致性**：端口变化由 `server.moved` 通知页面；页面脚本先探测新端口再 `location.replace`。UI 侧新增 `IDom::location_host/location_port/navigate`，状态刷新时若发现服务器端口与当前页面端口不同会兜底跳转；host 保持页面原始 hostname（127 仍是 127，手机用的 LAN IP 不变），0.0.0.0 只作为绑定地址，不作为访问地址。设置页的 LAN URL/错误/端口统一从 `server.status` 回读。
  - **测试/构建**：512 用例 4509 断言全过；新增 `uiapp_stored_tool_rows_are_trimmed_at_load`、`uiapi_server_host_rules_by_variant`、`uiapi_server_loopback_allowed_for_web`，子代理测试改为断言 markdown 与 tool-block。`flashsight-web.exe`、`flashsight-whaleui.exe`、正式 `flashsight-webview.exe` 均已用新 host 库重链；实机验证 native 0.0.0.0 端口可访问、切 127 后端口关闭且进程存活。**用户当前的 FlashSight 已不在运行**（本次未主动结束它）；重启后即为修复版。


<140>(ROOT CAUSE/FIX): 修正剪枝语义（保留完整数据、只延迟渲染；markdown 解析缓存）；complete_step 确认；删除过拟合检测与 MCP 假查看；新增 /compact；Enter 行为与快捷键统一；native 也显示 Web 服务页并允许 0.0.0.0。
  - **剪枝语义**：上一批把工具行在加载时直接裁到 300，属于“去掉应该处理的”。现在 `turn_to_message` 保留完整 `toolCalls`；工作日志默认只渲染最近 120（流式）/300（完成），顶部是可点击的“显示更早的 N 步（共 N 步未显示）”，每点一次扩大 100 行（`ChatMsg::tools_shown`）。完整数据在内存和磁盘，只是不主动构建 DOM；可见行的文本/属性/事件照常 patch。
  - **旧历史 markdown 不重复解析**：`markdown_blocks` 增加进程级解析缓存（key = text + 是否带 copy/link 回调），首次构建后保存**detached clone** 作为模板；之后每次使用 `clone_vnode` 生成新 VNode（新 DOM 句柄），缓存 handler id 由 `UiApp::render` 的 retain 集合一直保活，代码复制/链接事件仍可用。复制回调改为使用传入的 code body，避免缓存来自另一条消息时复制错内容。页面重建仍需建 DOM，但不再重新解析 markdown。
  - **complete_step**：确认“运行中留在主代理、结束后打包进子代理 UI”就是目标；上一批的 `pending` / 失败 / cancel 逻辑保留。子代理详情现在用 markdown 渲染 assistant 文本，并把 `toolCalls` 与 `tool` 结果按 callId 配对成可展开的 ToolBlock（上一批已加）。
  - **过拟合检测**：设置页选项和“会话行为”空分组删除；`AgentHost` 不再读取 `session.overfitEnabled`，即使旧配置为 true 也强制关闭（它从未真正实现，且提示与自动轮冲突）。检测器类和单测保留但不会被业务启用。
  - **MCP 假查看**：MCP 设置卡片的 “eye/查看内容” 按钮删除（它只调用 `skill.load` 然后弹 toast，并不显示任何内容）。Skill 的查看仍保留（确实加载 skill）。
  - **/compact 内置命令**：`command.list` 增加 `compact`，命令菜单选中后把 `/compact ` 放进输入框，用户可追加要求再回车。`send_message` 在模型可用性检查之前识别 `/compact [hint]`：不发给模型，直接 `session.compact{sid,hint}` → `AgentHost::compact_now` → `AgentLoop::compact_now` 强制压缩 durable history，hint 拼进 summarizer 的 user 输入；成功写 `compaction.json`、发 `context.compressed`，并记录 system op。运行中的 turn 会返回 busy，避免并发压缩。
  - **Enter 行为 vs 快捷键**：Enter 行为的两个选项现在调用 `apply_enter_binding`，一次同步写 `session.default.enterSend`、`shortcuts.发送消息`、`shortcuts.换行` 和当前会话 `session.setEnterSend`。快捷键页把“发送/换行”改成同一个二选一 choice：只有 (Enter, Shift+Enter) 或 (Ctrl+Enter, Enter) 会选中；旧的自定义绑定不属于二者之一时两个都不选中，点一个即恢复一致。关闭/新建标签页仍是可编辑输入。
  - **native 的 Web 服务选项**：设置导航以前用 `backend_name()=="wasm"` 隐藏整页，所以 WebView 看不到。已删除这个过滤：所有变体都显示 Web 服务页。native 的 127.0.0.1 仍不启动（本机界面已由原生窗口承担），0.0.0.0 会启动并允许局域网访问；设置页用 `localAllowed` 说明差异。Web 构建在首选本机端口被占用时会自动换一个临时端口（`server.status` 显示真实端口）；0.0.0.0 保持配置端口，避免远程书签/手机地址漂移。
  - **测试/构建**：514 用例 4514 断言全过；新增 `markdown_parse_cache_clones_and_keeps_handlers`、`loop_compact_now_uses_hint_and_saves` 等。`flashsight-web.exe`、`flashsight-whaleui.exe` 已重链；用户此刻又启动了 `flashsight-webview.exe`，正式文件被占用，最新在 `build\windows\x64\release\flashsight-webview-new.exe`（用新 host 库、新 fs_core 链接；压力会话实测不崩溃）。**没有关闭用户的 FlashSight**。


<141>(ROOT CAUSE/FIX): 点“Web 服务”卡死是**渲染期间发起 I/O、I/O 回调又触发 render** 的无限渲染环；改为打开页面/点导航时才加载、状态回包仅在字段变化时重绘；设置表述统一为“开启局域网服务”开关；设置值未变不再重绑。
  - **卡死现场**：隔离 `--root`（`server.host=0.0.0.0`、`server.port=8972`）打开设置 → Web 服务后，C++ UI 完全无响应；进程 CPU 累计 ~236s、内存涨到 ~530MB；gdb 多次采样都在 `render → build_settings → i18n::tr` / `H::on`，不是死锁而是持续渲染。原因链：`build_settings` 每次 render 都调用 `load_settings_section(sec)`；webserver 分支又无条件 `refresh_server_status()`；`server.status` 回包调用 `update()` 再 render → 下一次 build 再次请求状态。服务器运行时接口成功，环一直转；没开服务时请求失败，所以只在服务运行时复现。
  - **结构性修复**：`build_settings` 恢复为纯渲染函数（删掉 build 内的 `load_settings_section`）。数据加载只发生在两个显式动作：`open_modal_page("settings")`（打开时加载当前分区）和设置导航点击（切换分区）。状态刷新加 `server_status_inflight_` 单飞；回包逐字段比较，只有真的变化才 `render()`，轮询期间的重复值不再重绘。即使以后有人在渲染路径里误加加载，也不会再形成无界环。
  - **设置值变了才重载**：`FsApi::settings_set` 对 `server.host/port/password` 先读旧值，值相同直接跳过 `apply_server_settings`。打开页面、重复点当前选项、回写草稿都不会拆掉监听器；`uiapi_server_host_rules_by_variant` 断言第二次写 `0.0.0.0` 的 restart 次数不变。
  - **表述与语义**：Web 服务页从“仅本机 / 局域网（监听地址二选一）”改成单个 **“开启局域网服务”** 开关：关闭 = `127.0.0.1`（Web 版仍提供本机界面；native 没有本机服务），开启 = 三个版本都监听 `0.0.0.0`。说明文字、状态行、关闭态提示同步改写，不再暗示“本机 vs 局域网”是两种模式。
  - **状态时序**：开关/端口/密码写入后不再立刻读状态（那时 `settings.set` 还没到后端，读到的是旧监听器），而是 `set_setting(..., after)` 在写入被接受后刷新。`refresh_server_status(wait_for_change)` 除了看 `rebinding`，还按保存的 host/port 判断是否达到目标（native 关 LAN 是 **stop**，没有 rebinding 标志），最多 20 次 ×250ms，遇到错误即停止。实测 native：开 LAN 后显示“正在监听 0.0.0.0:8972”和真实局域网地址；关 LAN 后状态行变成“局域网服务已关闭”，`config.json` 回到 `127.0.0.1`，进程 CPU 平稳、页面继续可点。Web 版经 `/api/call` 实测：`0.0.0.0` ↔ `127.0.0.1` 双向重绑后本机页面仍 200；端口 9461→9463 后旧端口关闭、新端口 200、`server.status.port=9463`。
  - **顺手收口**：WebView 的 `bind_drop_zone` / `bind_global_key` 每个根节点只绑一次（callback 仍每次刷新），DOM 监听器不再每帧重新 `ExecuteScript`。
  - **测试/构建**：515 用例 4518 断言全过；新增 `uiapp_webserver_does_not_reload_on_every_render`（记录 `server.status` 调用数：打开页面 1 次，之后连续 6 次 render 不再请求）。三变体全部重链；隔离 webview 实测开关、状态、CPU 均正常。**没有关闭用户的 FlashSight**；本次运行的是隔离 `--root` 测试实例，已退出。


<142>(ROOT CAUSE/FIX): 内存暴涨来自“已离开的会话/已消失页面的 VNode 树 + 无字节上限的解析缓存 + 每轮无上限工具数据”；子代理实时工具行与 complete_step 独立工具；框架级 keyed 滚动记忆；权限/自动统一三模式；重试与系统代理真正接线；远程访问不再被状态轮询强制跳端口。**供应商套餐 OAuth（GPT/Claude/Gemini/Z.ai/火山/阿里/腾讯）本轮未实现**（需要各家 OAuth 应用与协议/额度接口，未凭空编造）。
  - **内存（现场证据）**：用户长跑进程 `[res]` 为 `tools=2477 tool_bytes=3.6MB views=8 dom_slots=270477 mem_ws=430MB`，而隔离 300 条历史（2.5MB turn JSON、全部分页加载）最终 private 仅 26MB。说明主要不是 turn 文本，而是被反复保留的 DOM/VNode 与旧会话缓存。修复：① 每次 `load_session` 只保留**当前 sid** 的 `msg_nodes_`，其他会话的树直接丢弃；`switch_tab` 后 `prune_inactive_views` 对除“刚离开/刚进入”外的 view 调用 `release_heavy()`（清 messages/subagents/session_ops/todos/term_outputs/term_grids/term_input_log，保留滚动/草稿/模型/面板选择），再次进入由 `load_session` 重新取；② 正常结束的主 loop 清掉 `saved_messages_`/`last_messages_`/gate 现场（中断/等待/子代理保留），不再每个会话常驻两份完整对话 JSON；③ markdown 解析缓存改为按**源文本字节**上限（512KB/64 条，单条 >64KB 不缓存），key 用双哈希而不是把全文再存一遍，**流式消息一律不缓存**（每个 delta 都是新文档，缓存前缀纯浪费）；④ 工具行 VNode 缓存 4000→256 条 + 12MB 文本上限，覆盖单轮 200 次调用即可；⑤ `turn_to_message` 不再在 detail 为空时把 input 复制成 detail。`[res]` 新增 `view_msgs/view_tools/view_terms/md_cache_bytes/tool_cache_bytes`，可直接验证。
  - **去掉折叠式优化**：删除工作日志 120/300 行窗口和“显示更早的 N 步”控件，完整渲染每一行；真正的上限放在源头：`AgentLoop` 每轮最多 **200 次工具调用**（超出部分丢弃并在工具提示中说明本轮已切分，auto 模式按 round-limit 正常续下一轮）。测试改为 `uiapp_work_log_renders_all_tools` + `markdown_streaming_does_not_fill_the_cache`。
  - **子代理实时工作**：`SubagentRow.live_tools` 由 tagged `tool.start/tool.update` 直接构建真实 ToolBlock（name/input/detail/ok/running），详情页在运行中显示“实时过程（运行中，最新在最后）”，结束后丢弃 live 数据并加载落盘 transcript；不再等跑完才一次性出现。complete-step 在主会话的工具行用同一套真实行（key `sub:<id>:<callId>`），`subagent.done` 时从主消息移除、只保留子代理记录，避免主上下文被工作过程污染。
  - **complete_step 独立工具**：新增同名工具 `complete_step{task,step,todoId,model,timeoutMs}`，内部 spawn `kind=complete-step, wait=true`；全局规则改成“规划完默认逐项调用 `complete_step`，不要用 `subagent_spawn(kind=...)` 代替”，并保留阻塞、失败、取消处理。工具摘要显示 step/id·status。
  - **挂起后发送**：发送会 resume parked loop，文本进入**同一轮**的 guidance；UI 现在识别 `suspended` 为“继续发送”，不再追加新的 user/assistant 气泡（顺序错乱根因），同时清 `suspended`、置 `turn_running`，挂起按钮立即变回“挂起”。`loop.resumed` 与“继续”按钮都主动把最后一条 assistant 标为 streaming 并补 `started_at`，秒表从点击开始计时。
  - **框架级滚动状态**：新增 `scroll:` 前缀的 keyed 滚动记忆。`render` 在 patch 前快照所有 `scroll:` 节点的 `scrollTop`（key→dom id/top），patch 后仅当该 key 的 DOM 节点是**新建**时恢复；同一节点原地 patch 不重设，避免与用户滚动打架。侧栏 body key 改为 `scroll:side-body:<tab>`，切标签页各自恢复位置；webview glue 增加 document 级 capture 滚动监听，持续更新 C++ 的 scrollTop 镜像（之前只有绑定 scroll 事件的 chat-history 有值，所以侧栏读数永远是 0）。实测 120 行文件面板滚到 300 → 切“用量” → 切回，仍为 300。
  - **输入框光标/失焦**：WebView glue 从不推送 focus 事件（NAMES 里没有 focus），`focused_` 镜像永远是 0，导致每次后台 render 都把 state 的 value 写回聚焦输入框、光标跳到末尾。现在 document 级 focusin/focusout 维护镜像；值写入保护恢复生效。实测输入 `heXllo` 光标在 3，打开/关闭模式菜单触发多次 render 后值/焦点仍在（点击按钮本身会移焦，这是正常行为）。Tab 补全用**过滤后的可见行**索引（之前 Tab 用未过滤的 command_menu[0]，所以输入 `/ne` 后总插入 `/new`），实测两次 ↓ 后 Tab 插入 `/git`。
  - **引导框宽度**：`.steer-queue` 与 composer 同宽（`width:100%; max-width:calc(50% - 22px); margin:0 auto`），不再是 50% 输入框上方的全宽横幅。
  - **时间显示**：`fmt_clock` 当天只显示 `HH:MM`，跨天显示 `MM-DD HH:MM`，跨年显示 `YYYY-MM-DD HH:MM`。
  - **终端列表**：`terminal.list` 支持 `before/limit` 游标分页（默认 200/页），前端“所有终端”在还有更旧记录时显示“加载更多终端”；不再把第 51 条以后直接截掉。`TermItem.started_at` 作为游标，`term_has_more` 随 SessionView 保存。
  - **plan/todo**：`PlanStore::get` 不再附带 `plans`（所有历史 plan 路径），`update` 只返回 `{exists,status,path,seq,turnId}`，不再回显整篇文档；状态-only 更新仍保留正文。`todo_clear`/`todo_erase` 记录被移除项的最终状态，`todo_check` 对旧 id 返回 `{status: done|pending|dismissed}`（dismissed=未完成就被清掉）而不是报错；`todo_clear` 结果带 `dismissed` 数量。
  - **权限/自动统一三模式**：设置页把“文件权限 + 自动模式”合并为“默认模式”（手动=approve+auto off；半自动=permissive+auto off；自动=full+auto on；另保留“记忆上次”）。会话 composer 用一个带图标+名称+说明的下拉（`mode-wrap`/`mode-menu`）替代原“自动按钮 + 权限 select”，选择后同时写 `session.setPermission` 与 `session.setAutoMode`（升级仍走 confirm token）。
  - **重试真正生效**：`ProviderRuntime::should_retry` 从“只重试 timeout/network/5xx”改为默认重试，排除 400/401/403/404/422、余额/额度/账单、DNS/连接拒绝/无路由/离线/连接超时、用户取消；429/5xx/其他 remote/IO 在未输出任何字节前都会重试。全局 `model.retry.max`（默认 3）/`model.retry.backoffMs`（默认 1000）在模型偏好页可见并真正读取，per-model 非 0 值覆盖全局。
  - **代理**：网络页恢复“无 / 跟随系统 / 自定义”，默认跟随系统；`apply_proxy_settings` 按 `permissions.network.proxyMode` 执行，system 模式在 Windows 读 WinHTTP/IE 代理（`WinHttpGetIEProxyConfigForCurrentUser`，新增 `winhttp` 链接），其他平台/回退读 `HTTPS_PROXY/HTTP_PROXY/ALL_PROXY`。自定义时才显示主机/端口。旧配置有 host/port 无 mode 时按 custom 迁移。
  - **Web 远程不停刷新**：状态刷新里的“端口不一致就跳转”兜底原本对远程也生效；远程经端口映射/反代/默认 80 访问时，bind port 与 location port 永远不同，于是每次状态读取都导航一次。现在该兜底只对 loopback 页面且只尝试一次；真实端口变化仍由 `server.moved` 驱动页面跳转。
  - **i18n**：新增模式、重试、代理、终端分页、实时过程等英文条目；缺条目仍回退中文（但不再只显示中文的已知新提示）。
  - **测试/构建**：516 用例 4510 断言全过；新增/更新 `markdown_streaming_does_not_fill_the_cache`、`uiapp_work_log_renders_all_tools`、todo dismissed/done 断言、plan 紧凑返回断言。web/whaleui 已重链；用户正在运行 `flashsight-webview.exe`（旧二进制，525MB），正式文件被占用，最新为 `build\windows\x64\release\flashsight-webview-new.exe`（含新 host 库），隔离 `--root temp\fsroot3` 实测模式菜单、Tab 当前候选、侧栏滚动、300 条历史加载（private 26MB）。**没有关闭用户的 FlashSight**。
  - **未完成**：供应商套餐 OAuth（GPT Plus/Claude/Gemini/Z.ai/火山/阿里/腾讯 Coding Plan）需要各家的 OAuth 应用标识、授权/刷新协议与额度接口；本轮没有可据以实现和验证的协议资料，未做假入口。需要用户提供各家 OAuth 客户端信息或允许按“导入官方 CLI 凭据”的方案实现。


<143>(FOLLOW-UP): 引导即时显示/即时进历史、complete-step 输出与“打开记录”、终端自动引导抢焦点、子代理实时页、WebView 复制。参考 `temp/codingplans/reference1.md` 已收到，套餐 OAuth 按用户要求放到这批之后再做。
  - **引导时序**：发送后立即在队列里插入本地占位项（id=-1，kind=round-end），不再等 `steering.queued` → `steering.list` 的两次往返（忙轮时那几秒看起来像消息被吞了）；`session.send` 回复的 id 立刻回填到占位项，失败/变成新轮则移除。`steering.applied` 到达时在**同一事件**里把对应项从队列移除、追加到当前 assistant 的 guidance（带 tool anchor）并立即 render，不等 `steering.list`；之后只做一次后台 reconcile。新增 `uiapp_guidance_send_draws_no_bubble` 的 id/即时队列/移动断言。
  - **complete-step 输出**：`subagent.done` 后把 summary 追加到主消息的“本轮要点”摘要块（“步骤输出：…”，始终显示；工作日志在完成轮默认折叠，之前输出就藏在那里）；重新打开会话时 `turn_to_message` 从 complete_step 的工具 detail 里解析 kind/summary，同样重建这段输出。主 tool.update/加载路径也把 `complete_step` 纳入 subagentId 提取，所以“打开记录”只出现在这一条 complete-step 行上；子代理内部的每一条 live 工具行不再带 subagent_id（之前每个工具都长出“打开记录”）。
  - **子代理实时页**：`load_subagents` 的轮询刷新现在保留 `live_tools`（之前只保留 live_text，列表一刷新工具行就被清空，看起来在更新但不显示）；打开详情时把内存里正在运行的 `live_text/live_tools` 合并进 detail row（记录接口只有已完成的 transcript）；详情页/子代理总览可见时 tool.start/update 立即 render，流式文本最多 150ms 一次 render；总览卡片新增最近 3 条真实工具行（名称+摘要+状态）。
  - **终端自动引导焦点**：根因是 guidance queue 在 composer **前面插入/删除**，两者都没有 key，按位置 diff 时 composer 子树（含 textarea）被重建。`steer-queue` 与 `composer` 现在都有稳定 key；另外增加框架级 focus 快照/恢复：render 前记录唯一聚焦的 keyed input/textarea（key+dom id），patch 后仅当该 key 的 DOM 节点被重建时重新 focus，同节点 patch 不动（不会跟用户点击抢焦点）。
  - **WebView 复制**：`copy_text` 改为在 C++ 进程内直接写 Win32 剪贴板（OpenClipboard/SetClipboardData CF_UNICODETEXT），不再依赖 WebView2 里缺少用户手势的 `navigator.clipboard.writeText`（其 Promise 拒绝还未被 catch）；glue 的 `copy` 顺序改为先同步 execCommand，失败再 async API 且 catch。隔离 webview 实测点击消息“复制”后剪贴板从 SENTINEL 变成正文 24 字符。
  - **构建**：516 用例 4517 断言全过；web/whaleui 重链；用户仍在运行旧 `flashsight-webview.exe`，最新在 `build\windows\x64\release\flashsight-webview-new.exe`。**没有关闭用户的 FlashSight**。


<144>(FEATURE/PERF): 订阅套餐（7 家 + 额度 + 远程禁用 + 自动限额唤醒）；Linux 改用 GTK4/WebKitGTK 6.0；历史不再整篇重写/整篇读取；VNode 每节点减 64 字节并合并状态遍历。
  - **套餐实现**：新增 `core/plan_manager.{hpp,cpp}` + `plans.json` + `plan.*` API + 供应商页顶部“订阅套餐”框 + 小登录窗（地址 + 复制/打开/关闭/验证）。目录 7 家：Claude Code（PKCE，回调 54545）、OpenAI Codex（PKCE，固定 1455/auth/callback）、Gemini Code Assist（Google OAuth，8085）、Z.ai GLM（ZCode CLI init/poll + 业务 JWT + 创建 `zcode-api-key`）、火山方舟/阿里百炼/腾讯混元（订阅 API Key）。连接成功后自动创建 `plan_<provider>` ProviderConn 和模型表（Claude 用 Anthropic + OAuth Bearer；Codex 用 Responses + originator/version/account headers；Gemini 用 OpenAI 兼容端点；其余用各自 coding 网关）。token 过期前在模型调用线程刷新（Claude/Codex/Gemini），GLM 无 refresh 需重登。
  - **额度**：`plan.usage` 刷新并缓存到连接；Claude `api/oauth/usage`（5h/week/utilization）、Codex `wham/usage`（primary/secondary + reset credits）、Gemini `loadCodeAssist`+`retrieveUserQuota`、GLM monitor/usage quota（TOKENS/CREDIT，unit 3=5h、6=week）。火山/阿里/腾讯没有可验证的公开额度 API，界面明确写“额度：quota API is not available”，不编数字。
  - **远程禁用**：`ui_remote()` 用页面 location host 判断（native 空 host = 本地）；远程页面的“连接/使用 API Key”直接拒绝并提示“授权回调需要本机浏览器”。后端 `plan.start` 和 `plan.addKey` 都带 `remote` 参数兜底，远程也不能写入套餐密钥。
  - **自动限额唤醒**：`session_send` 失败且 autoMode、错误像 quota/limit/429 时，查缓存的 5h/week 配额；有重置时间就 `wakes.schedule(resetAt + 5min)`，本次停住，到点再续。Claude 的 ISO reset 时间和 Codex/GLM 的 epoch 都解析。
  - **Linux**：webview host 从 GTK3+WebKitGTK 4.1 改为 GTK4+WebKitGTK 6.0；删除错误的 `find_package("pkgconfig::...")` 手动拼链接，改为顶层 `add_requires("pkgconfig::gtk4", "pkgconfig::webkitgtk-6.0", {system=true, optional=true})` + target `add_packages(...)`。要求 `libgtk-4-dev`/`libwebkitgtk-6.0-dev`。
  - **历史磁盘**：`SessionFileStore` 新增 HEAD-ONLY `load_head/update_head` + `turnCount` + `load_turns_range`。`update_session_settings`（每次 send 都会写 model/provider/thinking/permission）、`rename_session`、`set_meta_flag`、`refresh_config`、`append_system_op` 不再 load_full + save_full（那会**重写所有 turns shard**）；`append_turn` 用 head 的 turnCount，只读写最后一个 shard；`session_info` 只读 head，`session_turns` 只读覆盖 [start,end) 的 shard（16 条/片）。老会话首次自动补 turnCount。
  - **VNode 内存**：协议里 `anim`/`exit_anim` 从 `std::string` 改为静态 intent 的 `const char*`（每节点省 64B），`css_class`/`same_intent` 支持 const char*；`H::attr` 不再存 `type=text`、空 class/title/placeholder，`H::style` 跳过空值。`snapshot_scroll`+`snapshot_focus` 合并为一次 `snapshot_ui_state`，恢复也合并为一次 `restore_ui_state`，长会话每帧少两次全树遍历（卡顿来源之一）。
  - **测试/构建**：518 用例 4548 断言全过；新增 `addon2_plan_catalog_key_and_remote_guard`（7 家目录、远程 OAuth 与 API key 写入都拒绝、API key 连接后镜像 provider + 模型）和 `addon2_session_turns_range_paging`。


<145>(SECURITY/CI): Google OAuth client secret 不能入库；4 个本地提交已清洗，远端未受影响；GitHub Actions 更新 Linux GTK4/WebKitGTK6.0 + AppImage + 打包。
  - **结论**：Google “已安装应用”的 client secret 不是强安全边界，但仍是凭据，GitHub push protection 拦截是正确行为。原值出现在本地 4 个提交（远端 `master` 仍停在 `85a224c`，未推送），用 `git filter-branch` 只改写 `85a224c..HEAD` 四个提交，当前 `master` 历史中已无该字符串；写入时改为运行时 `FLASHSIGHT_GOOGLE_CLIENT_SECRET`，缺失时 Gemini token 交换返回明确错误，不再回退到硬编码值。建议在 Google Cloud Console 轮换/删除这个 OAuth client secret，因为本地对象库/旧构建产物可能仍留有副本。
  - **历史清理**：`backup/before-secret-redact` 分支 + `git reflog expire --expire=now --all && git gc --prune=now` 清掉旧对象；远端不需要 force push（旧提交从未推送，当前 master 与 origin/master 是正常 ahead）。
  - **Actions**：`.github/workflows/build.yml` 已覆盖 Windows x64（MSYS2 mingw64）与 arm64（llvm-mingw cross）、Linux x64/aarch64（GTK4+WebKitGTK6.0，两个 runner）、macOS arm64；每个平台默认构建 web + webview，`workflow_dispatch` 可分别开关。Linux 额外产出两个 AppImage（web/webview），内部只含 exe、desktop、icon、README；Windows 用 package.py 按导入表带 MinGW/llvm-mingw 运行库，Linux/macOS 包只含 exe+README。`scripts/make_appimage.sh` 新增；package.py 补 `MINGW_DIR` 搜索，避免 arm64 交叉包漏 libc++/libunwind。
  - **需注意**：Linux AppImage 不带 GTK4/WebKitGTK（和 Windows 依赖 WebView2 Runtime 同理），README 写明 `libgtk-4-1 libwebkitgtk-6.0-4`；如需完全自包含需要额外做 WebKit 进程/库打包，本轮没有做。macOS 只出 arm64（Intel 可自行用 macos-13 加 matrix 条目）。三变体重链；隔离 webview 实测供应商页套餐框、API key 小窗、连接后卡片“已连接”与 provider 列表、额度不可用提示。**OAuth 真授权未在无账号环境实测**；Codex/Gemini 的模型走各自网关属最佳努力。用户仍运行旧 `flashsight-webview.exe`，最新在 `flashsight-webview-new.exe`。


<146>(UX/PLANS/CI): Actions 的 `xmake -y b` 修正；套餐连接移到“新建”页顶部并改成卡片；额度/套餐信息/重置链路补齐；启动镜像与 token 刷新修复。
  - **Actions**：用户报的 `error: invalid argument: flashsight-web` 是 `xmake -y b` 的写法问题；改为 `xmake build "${targets[@]}"`（whaleui job 同样改 `xmake build flashsight-whaleui`），YAML 已用 `yaml.safe_load` 验证。矩阵注释同步为 GTK4 + WebKitGTK 6.0。
  - **新建页套餐卡片**：连接区从设置-供应商移到“新建”页最上面；`build_plan_box` 改为“已连接=整行摘要卡（左身份/中额度条+重置时间/右重置与操作），未连接=3 列目录卡”。卡片保留点击连接、远程禁用、API Key 弹窗；连接成功后自动刷新该连接的额度。名称不再和 `grow` 平分宽度（原来 “Claude Code (Pro/Max)” 被截断）。窄屏（<980px）已连接卡改成单列。
  - **左侧供应商列表**：FsApi 启动时用 `mirror_connections()` 把 `plans.json` 里所有连接重新镜像成 `plan_<provider>`；之前只有登录回调会镜像，重启后卡片显示“已连接”但供应商列表/模型选择器没有。供应商行加“套餐”徽标。连接/重登/换 key 都走 `upsert_connection`，每个 provider 只保留一条（旧代码会追加重复连接，卡片读第一条、provider 镜像读最后一条）。
  - **额度正确性**：Codex `reset_at` 是秒、GLM `nextResetTime` 是毫秒，统一 `epoch_ms`（否则重置时间 1970、自动唤醒错误）；Codex 按 `limit_window_seconds` 区分 5h/week 并跳过空的 secondary；GLM 新响应没有 `percentage` 时用 `currentValue/usage` 推导；Claude 补 `seven_day_opus/sonnet` 与 `limits[]` 的 weekly_scoped 窗口；火山/阿里/腾讯没有公开额度接口时显示可翻译的“该套餐没有公开的额度接口…”，不编数字。
  - **重置额度**：`PlanManager::reset_credit`（Claude `/api/organizations/{org}/reset_rate_limits` + cedar_ember，Codex `/wham/rate-limit-reset-credits/consume`）接上 `plan.reset` 和 UI 确认框；Claude 优先 `next_grant_id` 并校验 grant id，Codex 把 `already_redeemed` 视为成功、`nothing_to_reset` 明确报错；成功后重新读额度并镜像。确认框用现有 `confirm_kind="plan-reset"`，避免误触即消耗。
  - **token 刷新**：`touch_provider` 原来拿 `conn.id`（`plan_claude`）去比连接的 `provider`（`claude`），永远匹配不上，模型调用前从不刷新 OAuth access token；现在两种 id 都接受，且只在过期前 5 分钟内刷新。额度读取的 `refresh_conn` 也只在临近过期时刷新，避免每次轮询都轮换 refresh token。
  - **i18n**：套餐卡片/弹窗/重置/额度提示补齐英文条目，并新增 `addon2_plan_ui_strings_are_translated`。
  - **测试/构建**：520 用例 4572 断言全过；`addon2_plan_catalog_key_and_remote_guard` 增加重复 key 只留一条、未知连接 reset 报错、重启后仍镜像 `plan_qwen`；`uiapp_new_page_shows_plan_cards_and_quota` 验证新建页套餐卡/额度/重置次数。web + whaleui 已重链；正式 `flashsight-webview.exe` 仍被用户运行中的实例占用，最新为 `flashsight-webview-new.exe`。隔离 webview（`--root C:\aaa\FlashSight\temp\fsplanui`）实测新建页卡片、3 条额度、重置按钮、供应商列表“Claude Code + 套餐”徽标与镜像模型。**没有关闭用户的 FlashSight**；OAuth 真授权与 AppImage 未在无账号/Linux 环境复测。


<147>(BUILD/CI/SVG): 修正 xmake 调用方式与 3rdparty JSON 依赖；CI 逐 target 构建；logo 转成 SVG。
  - **CI 根因**：`xmake -y b target` 的选项在任务名前面，xmake 会把 `b` 当成 target（本地复现 `'b' is not a valid target name`）；同时当前 pinned 的 build 任务一次只接受一个 target，第二个名字会报 `invalid argument: flashsight-webview`。现在 CI 用 `for t in ...; do xmake build "$t"; done`，每次一个 target；WhaleUI job 的 `xmake b -y whaleui-full` 改为 `xmake build whaleui-full`。`doc-internal/build.md` 与 `xmake.lua` 里“多个 target 一起传”的旧说明同步改掉；YAML 重新用 `yaml.safe_load` 校验。
  - **nlohmann/json**：源码 include 的是 `nlohmann/json.hpp`，但 `scripts/fetch_3rdparty.py` 只下载 `3rdparty/json/json.hpp`；本地能编是因为有人手工建过一个 38 字节的 `nlohmann/json.hpp` shim，这个 shim 既不在 fetch 脚本也不在 git，另一台机器必然找不到。现在 `fs_json.hpp`/`fs_error.hpp` 直接 include `"json.hpp"`（用 vendored 单头文件），fetch 脚本仍生成 `nlohmann/json.hpp` shim 供外部片段使用。
  - **configure 检查**：xmake 在描述阶段检查 `json/httplib/dtl/filesystem/md4c/reproc/mbedtls/stb/qjs` 的核心文件，缺失时打印完整缺失清单和 `python scripts/fetch_3rdparty.py` 并中止，不再等到第一个编译单元才报 include 错。project-description 沙箱没有 `assert/error/raise/os.exit`，所以用 `print` + 故意 nil 调用中止（正常依赖齐全时不会走到）。
  - **验证**：临时移走 `3rdparty/json/json.hpp` 时 `xmake f` 打印 missing 清单；恢复后 configure 成功。`g++ -fsyntax-only fs_json.cpp` 只靠 vendored include 通过。520 用例 4572 断言全过；web/whaleui 重链，webview 正式文件仍被占用，最新 `flashsight-webview-new.exe`。
  - **SVG**：`temp/flashsight.jpg` 实际是 2048×2048 PNG（扩展名不对）；用临时 potrace 转成 `temp/flashsight.svg`：2048 viewBox、白底、`#2d70a7`、平滑 Bézier、约 5KB，保留原图留白。转换用的 node_modules、中间截图和测试 root 已清理，temp 里只留原 jpg 和最终 svg。


<148>(CI/GTK/ICON): Linux webview 补 pkg-config 包到实际编译/链接 target；Windows 补 PATH/CC；SVG/ICO 进仓库并嵌进 exe。
  - **Linux `gtk/gtk.h`**：`webview.h` 在 `ui_dom_webview.cpp` 里被 include，但这个文件属于 `fs_ui_host_webview`，不是 `webview_host`；xmake 的 `add_packages` include/link 值不会通过 `add_deps` 传给消费者。现在 `webview_host`、`fs_ui_host_webview`、`flashsight-webview` 三个 target 都声明 `pkgconfig::gtk4` / `pkgconfig::webkitgtk-6.0`，最终 exe 也拿到 GTK/WebKit 链接行。`add_requires` 去掉与 `pkgconfig::` 冲突的 `system=true`，保留 `optional=true`，Web/WhaleUI-only 仍然可配置。
  - **Windows `cannot get program for cc`**：给 MSYS2 x64 和 llvm-mingw arm64 两条路径都把 `mingw64/bin` / llvm-mingw `bin` 加入 `GITHUB_PATH`，并设置 `CC`/`CXX` 为目标前缀编译器；避免 webview target 在第二个 `xmake build` 里回退找不存在的裸 `cc`。
  - **图标**：`packaging/flashsight.svg` 换成新 logo；新增 `packaging/flashsight.ico`（单条 256×256 PNG-compressed ICO，Windows 能读）和 `packaging/flashsight.rc`（`1 ICON "packaging/flashsight.ico"`）。Windows 的 web/webview/whaleui 三个 exe 都通过 xmake 编译 `.rc` 并链接资源；本地 `ExtractAssociatedIcon` 能取到图标。AppImage 继续使用 `packaging/flashsight.svg`。
  - **验证**：xmake configure 成功；web/whaleui 带资源重链，webview 正式文件仍被运行实例占用，最新 `flashsight-webview-new.exe`（带 rc.obj）；520 用例 4572 断言全过。Linux 交叉编译与 Windows arm64 的 windres 路径没有本地环境实测，需要在 CI 验证。


<149>(CI/LINUX/ICON): Linux 的 X11 `KeyPress` 宏冲突改为 `KeyInput`；Windows 改用 `-p mingw` 平台；图标透明并放大。
  - **Linux 编译错误的真因**：`ui_dom.hpp` 的结构体叫 `KeyPress`，而 X11 的 `X.h` 有 `#define KeyPress 2`；Windows 不包含 Xlib 所以一直能编，Linux 的 GTK/WebKit 头把 Xlib 带进来后，`const KeyPress&` 变成 `const 2&`，GCC 报 “ISO C++ forbids declaration of parameter with no type”。全部 22 处重命名为 `KeyInput`（`ui_dom.hpp`、wasm/webview/whale/null adapter、ui_app）。这不是把宏 undef 掉，而是从根上避开系统头命名空间。
  - **Windows `cannot get program for cc`**：改用 xmake 的 MinGW **平台** `-p mingw`，不再只在默认 windows 平台上加 `--toolchain=mingw`；同时保留 `mingw64/bin`/llvm-mingw `bin` 的 PATH 和 `CC`/`CXX`。`xmake.lua` 里所有 Windows 条件改成 `is_plat("windows", "mingw")`，因此 `-p mingw` 仍拿到 WebView2 头/系统库。本机实测 `xmake f -p mingw -a x86_64 --mingw=...` 后 web/webview/whaleui 三个 exe 都能链接（输出在 `build/mingw/x86_64/release`，webview 不再被正在运行的旧 exe 占用）。
  - **图标**：`packaging/flashsight.svg` 去掉白底、viewBox 裁成 `349 347.5 1355 1355`（logo 横向约 98%），透明背景；重新生成 256×256 ICO（PNG 压缩、alpha 透明，约 8KB）。`packaging/flashsight.rc` 继续把 ICO 嵌入三个 Windows exe；本地 `ExtractAssociatedIcon` 角像素 alpha=0。
  - **验证**：520 用例 4572 断言全过（mingw 平台）；`build/mingw/x86_64/release` 下 web/webview/whaleui 均带资源重链；`is_plat("windows","mingw")` 同时保留默认 windows 平台兼容。Linux GTK 编译和 Windows arm64 的 `llvm-rc` 仍需 CI 实测。


<150>(CI/PLATFORM): Linux 非 Windows 诊断代码、Windows 两次构建状态隔离、macOS runner、WhaleUI CI 定位。
  - **Linux `DWORD`**：`ui_main_webview.cpp` 的 `[res]` 资源日志在所有平台都用了 `DWORD/GetProcessHandleCount/GetCurrentProcess/%TEMP%\\...`。现在 Windows 分支保留句柄数，Linux/macOS 用 `handles=0` + `$TMPDIR`/`/tmp`，不再编译失败；`std::system` 的 `warn_unused_result` 也显式接收返回值。macOS 同样走非 Windows 分支。
  - **Windows 第一遍/第二遍**：CI 改成每个 target 前都重新 `xmake f`，让两次 `xmake build` 完全独立；Windows 使用 `-p mingw`（不是 windows 平台 + mingw toolchain），并且**不再全局导出 CC/CXX**（全局 CC/CXX 会被 xmake 当成显式 host 工具，后续 target 反而回退找裸 `cc`）。CI 仍把 mingw bin 放进 PATH。本机按相同顺序（configure → build web → configure → build webview）验证通过；Windows arm64 仍需 CI 实跑。
  - **macOS**：`macos-14` 托管 runner 已被 GitHub 退役，排队即报 `configuration 'macos-14-arm64-us-default' is not supported`；矩阵改为 `macos-15`，Linux 依赖条件的 macOS 排除改成 `startsWith(matrix.os, 'macos-')`。
  - **WhaleUI**：删掉独立的 `whaleui` job 和 dispatch 开关。`flashsight-whaleui` 是同一应用的第三个 target，本来就在所有平台存在，只要求 `--whaleui_libdir`；因为 WhaleUI 引擎不在本仓库且当前已知不可用，CI 在所有平台禁用（不是只支持 x64），release 不再等待一个单独 job。将来引擎可用时把它加回 main build 的 targets 即可。
  - **验证**：YAML 重新解析通过；mingw 平台下 web/webview/whaleui 均能构建；520 用例 4572 断言全过。Linux GTK 实际编译与 macOS Xcode 构建仍需 CI 验证。


<151>(CI/MAC/WIN): macOS 多字节字符字面量、Linux aarch64 AppImage 404、Windows 两构建隔离与 -v 诊断。
  - **macOS**：clang 拒绝 `'「'`/`'」'`/`'。'` 这种多字节 char literal（`character too large for enclosing character literal type`）。标题清理改为 UTF-8 string 比较数组（前后引号/括号/句号），按完整字节序列 erase；全仓再扫一遍非 ASCII char literal，剩余只在注释里。
  - **Linux aarch64 404**：`make_appimage.sh` 还在用旧 `AppImage/AppImageKit/releases/.../appimagetool-aarch64.AppImage`，该仓库没有 aarch64 资产。改用当前官方 `AppImage/appimagetool/releases/download/continuous/appimagetool-$arch.AppImage`（x86_64/aarch64 都有）。
  - **Windows 两次构建**：CI 在**每个 target 前执行 `xmake f -c`**（清配置缓存后重新写入 `-p mingw --mingw`），再做 `xmake build -v`；`-v` 是用户要求的诊断，下一次失败会打印具体 target/工具探测。并继续不导出全局 `CC`/`CXX`（会被 xmake 当成显式 host 工具，后续回退裸 `cc`）。本机按 configure(-c) → build web → configure(-c) → build webview 顺序通过；仍未复现 CI 的 cc 失败，需要新日志定位是哪个 target/资源规则触发。
  - **验证**：520 用例 4572 断言全过；mingw 下三变体重链；YAML 解析通过。macOS Xcode、Linux aarch64 实际构建仍需 CI。


<152>(CI/MAC/WIN/UI): MSYS2 编译器显式路径、Mac regex 回调签名、aarch64 AppImage 命名、窗口图标/favicon。
  - **Windows `cc` 真因**：MSYS2 的 mingw64 工具链常只有 `x86_64-w64-mingw32-gcc.exe`，没有裸 `gcc.exe`；`xmake --mingw=C:/msys64/mingw64` 的探测只试 `x86_64-w64-mingw32-gcc`（PATH，未加入）和 `<prefix>/bin/gcc`（不存在），于是 web target 已缓存时显示 0.0s，webview 第一次真正编译才报 `cannot get program for cc`。现在 configure 显式传 `--cc=<prefix>/bin/x86_64-w64-mingw32-gcc.exe --cxx=...-g++.exe`（arm64 用 aarch64 前缀），MSYS2 改装完整 toolchain 并在步骤里先断言 gcc/g++ 存在；每次 target 前仍 `xmake f -c`，构建加 `-v`。
  - **MAC regex**：`lre_check_stack_overflow` 的宿主实现写成 `bool`，qjs 头声明 `int`；clang 报 “functions that differ only in their return type cannot be overloaded”。改为 `int` 返回 0。多字节字符字面量（`'「'` 等）已在 5b0fc01 改为 UTF-8 string 比较。
  - **Linux aarch64 404**：矩阵 arch 是 `arm64`，`make_appimage.sh` 直接拿它拼 `appimagetool-arm64.AppImage`；官方资产名是 `aarch64`。脚本现在把 `arm64 → aarch64`、`x64 → x86_64` 归一化，URL 仍用新的 `AppImage/appimagetool`。
  - **窗口图标/favicon**：Windows webview 创建窗口后用 `webview_get_window` 取 HWND，`WM_SETICON` 设置 BIG/SMALL 图标（资源 ID 1）；新增 `web/favicon.svg`，`index.html` 加了 `<link rel="icon">`，asset packer 把 favicon 嵌入，`/favicon.svg` 实测 HTTP 200（image/svg+xml, 5034 bytes）。Windows exe 图标、ICO 透明 alpha 仍保留。
  - **验证**：520 用例 4572 断言全过；mingw 下 web/webview/whaleui 均链接；YAML 与 shell 语法校验通过；测试 webview 进程已停止，用户正在运行的正式 FlashSight 未关闭。


<153>(CI/MAC/WIN/UI): Windows x64 改用 llvm-mingw、Mac sstream、Linux aarch64 emsdk；窗口图标实际生效。
  - **Windows 真因**：CI 的 MSYS2 `C:/msys64/mingw64/bin` 实测是空目录（`total 0`），所以 `--mingw` 和显式 gcc 路径都不可能找到编译器。现在 x64 与 arm64 **都下载同一个官方 llvm-mingw zip**（x86_64 host，包含 x86_64/aarch64 前缀 gcc/g++ wrapper），用 matrix.arch 选 `x86_64-w64-mingw32` / `aarch64-w64-mingw32`，显式传 `--cc/--cxx`；不再依赖 MSYS2。MSYS2 job 步骤删除。
  - **Mac**：`fs_patch.cpp` 使用了 `std::stringstream` 但只 include `<fstream>`；libstdc++ 间接带入，libc++ 不保证，clang 报 undefined template。补 `<sstream>`；全仓检查 stringstream 用户都已有该 include。
  - **Linux aarch64 404**：除了 `make_appimage.sh` 的 `arm64→aarch64` 归一化，另一个 404 来自 **emsdk 3.1.61 没有 linux-arm64 二进制**。矩阵新增 `emsdk` 字段：linux-aarch64 用 3.1.47（已知有 arm64 构建），其余 3.1.61；setup-emsdk 读 `matrix.emsdk || env.EMSDK_VERSION`。
  - **窗口图标**：`WM_SETICON` 现在在创建后设置一次，并在 WebView2 消息循环内再设置一次（避免 WebView2 初始化覆盖）；实测 `WM_GETICON` 的 0/1/2 都返回非零 HICON。favicon `/favicon.svg` 仍返回 200；ICO alpha=0。
  - **验证**：520 用例 4572 断言全过；web/webview/whaleui 重链；YAML 解析通过。Windows llvm-mingw x64/arm64、Linux aarch64 和 macOS 仍需 CI 实跑。


<154>(WIN/WEB): llvm-mingw 旧头缺 HPCON；旧 WebKit/Firefox 的 container query 与 file://。
  - **Windows HPCON**：llvm-mingw 20240417 的 headers 没有 `HPCON` 和 `PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE`。`conpty.cpp` 只用 GetProcAddress 调 ConPTY，`HPCON` 本质是 `VOID*`，所以函数指针/Impl 全改成 `void*`；缺宏时定义标准值 `0x00020016`（ProcThreadAttributePseudoConsole=22 | INPUT）。不再依赖新版 SDK 头。
  - **WebKit/Firefox 布局**：`@container` 在这些引擎不生效，补了 `@supports not (container-type: inline-size)` 下的 viewport 媒体查询 fallback（项目卡折叠、阅读列宽、composer 图标化），现代浏览器继续走 container query。
  - **file://**：直接打开 `web/index.html` 是 opaque origin，`sessionStorage` 会抛 SecurityError，wasm fetch 也被禁。页面在 file:// 下改为显示“请用 flashsight-web 启动”的说明并提前返回，不再在 token 初始化处抛异常。
  - **打包**：Windows 现在用 llvm-mingw，`package.py` 的导入表检查补 `llvm-objdump`/target-prefixed objdump fallback，避免漏带 `libc++.dll`/`libunwind.dll`。
  - **验证**：520 用例 4572 断言全过；web/webview/whaleui 重链；窗口图标此前实测 WM_GETICON 0/1/2 非零；favicon 200。


<155>(MAC/CI): macOS 15 废弃 CGWindowListCreateImage；改用系统 screencapture。
  - **编译错误**：macOS 15 SDK 把 `CGWindowListCreateImage`（以及 `CGDisplayCreateImage*`）标为 unavailable，Xcode 16 直接编译失败。纯 C++ 接 ScreenCaptureKit 需要 ObjC shim/blocks，代价高；改用系统 `screencapture` CLI（`-R` 区域、`-l<windowid>` 窗口、无参数桌面），输出 PNG 后用现有 stb `image::decode` 解成 RGBA。保留 `CGWindowListCopyWindowInfo` 枚举窗口 id（这个 API 未被 obsolete），backend 标为 “screencapture”，权限提示仍是系统 Screen Recording。
  - **file://**：用户直接打开 `web/index.html` 时是 opaque origin，`sessionStorage`/wasm fetch 必失败；页面现在先检测 `location.protocol === 'file:'` 并显示“请用 flashsight-web 启动”，不再抛 SecurityError。Web 版必须通过内置 HTTP 服务访问；远程访问同理，资源都是相对 HTTP 路径，不应使用 file://。
  - **容器查询**：旧 WebKitGTK/Firefox 不支持 `@container`，已加 `@supports not (container-type: inline-size)` 的 viewport fallback；现代引擎保留 container 行为。
  - **验证**：520 用例 4572 断言全过；web/webview/whaleui 重链；YAML 与 shell 语法通过。macOS 实际编译仍需 CI。


<156>(MAC/LINUX): macOS 链接框架；WebView/Firefox 首次空白改为页面加载后挂载。
  - **macOS 链接**：`fs_core` 用到 `CFConstantString`、`kCGWindowLayer/kCGWindowNumber`、`kSecPolicy*`，静态库上的 framework 不会传到最终 exe。给 `flashsight-web`、`flashsight-webview`、`flashsight-whaleui`、`fs_tests` 在 macOS 下统一加 `Foundation/CoreFoundation/CoreGraphics/Security`，webview 额外 `WebKit`。
  - **WebView 首次空白**：根因是 `ui.mount()` 在 `webview_set_html` 后立刻执行，慢引擎（Linux/aarch64 WebKit）还在加载预导航文档，真实页面随后把已建 DOM 替换掉。现在 JS glue 在 DOMContentLoaded 调用 `fs_ui_ready` binding，C++ ticker 在 message loop 里等到该标志后再 `ui.mount()`；Windows 实机（独立 exe/user-data，避免和正式实例共用 WebView2）验证 `document.body.innerText` 正常。
  - **Web/Firefox 首次空白/警告**：`startApp()` 改为等 `window.load` 后再 `_fs_ui_start()`，且用 `__fsUiStarted` 防重入；wasm runtime 先 ready 也只会排队，不再在样式表加载前强制布局。file:// 仍是明确的“请用 flashsight-web 启动”提示。
  - **验证**：520 用例 4572 断言全过；web/webview/whaleui 已按最新 index/CSS/asset 重链；webview 独立实例实测 UI 渲染。macOS 链接仍需 CI。


<157>(WEB/WEBVIEW): 启动失败可见化 + WebView 挂载兜底。
  - **Firefox 无任何 fetch**：`web/index.html` 的 auth IIFE 直接读 `sessionStorage`；在禁用 storage 的 Firefox（或异常隐私配置）会先抛 SecurityError，导致后面的 `/api/auth` fetch 根本不执行。现在读取/写入都 try/catch，并在窗口级 error/unhandledrejection 上显示右下角红色 `fs-fatal` 面板，不再只留空白 DOM。启动仍在 `window.load` 后执行。
  - **WebView 空白**：正常路径等 DOMContentLoaded 的 `fs_ui_ready`；如果某些 WebKitGTK 不执行 webview_init 用户脚本，3 秒后 ticker 兜底挂载 UI，避免永久空白。Windows 独立实例仍正常；Linux 实机需要下一次 CI/机器验证。
  - **验证**：520 用例 4572 断言全过；web/webview 已重链。

<158>(ROOT CAUSE/FIX): Linux/aarch64 全黑的三个独立根因：Web 在 wasm 实例化前调用导出 stub；Webview 在预导航文档注册 root + 3 秒超时提前挂载；启动时的假 server.moved 与同 URL 导航造成整页重载环。附带 Linux 下 `git branch` 的 shell 引号错误。
  - **Web（Firefox）一个 /api/call 都不发**：`web/index.html` 以 `typeof Module._fs_ui_start === 'function'` 判断 wasm 就绪。emscripten 在 `fs_ui.js` 解析时就把导出函数装成转发 stub；实例化前调用它先执行 `Module[name] = wasmExports[name]`（此时 `wasmExports` 还是 `{}`）再调用，于是 `Module._fs_ui_start` 被写成 undefined 并抛 `Module["_fs_ui_start"] is not a function`，随后真正的 `onRuntimeInitialized` 看到导出没了直接 return。`window.load` 在慢机器（Linux/aarch64 + 2MB wasm）上先到，Windows 上通常先就绪（未在实机复现），所以只在 Linux 暴露。
  - **修复**：`onRuntimeInitialized` 的注册移到加载 `fs_ui.js` **之前**（缓存/同步初始化也不会漏），`startApp` 只看 `__fsRuntimeReady`，未就绪时只置 `__fsStartWhenReady` 等回调，绝不调用 stub。用 CI 产物的 wasm（emsdk 3.1.47）+ 修好的 index.html 经代理在 Firefox 161.0 实测：`runtimeReady=true`、`startType=function`、`/api/call` 正常、主页渲染。
  - **Webview（WebKitGTK 6.0）全黑**：`WebViewDom` 在 `webview_set_html()` 之后立刻构造，构造函数 `call("root")` 把节点 1 注册成 `#fs-root`；导航还没提交，这次 eval 落在预导航文档（或 document-start 脚本之前），真实文档里 root 永远是空。mount 的 `append` 全部丢失，节点只留在 JS 表里（`bind` 仍建立，所以表现为“有 11 个绑定但页面空白”）。Windows/WebView2 上未复现（其 ExecuteScript 时机不同，推测执行时导航已提交）。
  - **修复 1（root）**：glue 的 `N(1)` 每次从当前文档取 root（`isConnected` 失效即重取），`DOMContentLoaded` 的 `ready()` 也重新绑定 root。独立 webview 小程序复现：旧 glue mount 后 `#fs-root.innerHTML` 为空，新 glue 为 `HELLO-FROM-MOUNT`。
  - **修复 2（挂载时机）**：3 秒超时兜底其实是“把时间当就绪”：本机 ~900KB 内联 shell 的 DOMContentLoaded 要 3s 以上，超时每次先到，UI 必然建进预导航文档。现在 ticker 每 300ms 用 `webview_eval` 检查 `document.readyState!=='loading' && __fsDom && #fs-root`，满足才调 `fs_ui_ready('fallback')`；`on_page_ready` 只接受带 `root=1` 的载荷（预导航文档的 DCL 被忽略）。实测 `page_ready has_root=1` → `mounting (page ready)` → `probe -4: nodes=39 binds=11 rootChildren=1 bodyLen=1227 text=主页 + 探索 项目 用量统计 …`，截图也可见完整主页。
  - **Web 重载环（修好启动后才暴露）**：`--port N` 时 `main.cpp` 在 `attach_server` 之后写 `server.port`，触发 `apply_server_settings → UiServer::restart`；`old_port=0` 让 `restart` 认为端口变了，向事件环塞 `server.moved(N)`，随后 `start()` 又绑定同一端口。页面每次连上 SSE 都回放这条事件，`UiApp::on_backend_event` 里的 `dom_.navigate(同一 URL)` 等于 `location.href =` 自己 → 整页重载 → 再回放，约 1s 一次。实测 `performance.timeOrigin` 每秒变化、`document.referrer` 是自己。
  - **修复**：`restart()` 只在“已经在运行且端口真的变化”时发 `server.moved`；`--port` 的持久化移到 `attach_server` 之前（没有 restart 回调时写设置不会重绑）；`UiApp` 不再从 C++ 导航 moved，跟随由页面 `__fsServerMoved` 负责（先比较当前 URL，再探测新端口后 `location.replace`），C++ 只更新状态/刷新 server.status。实测启动后 `/api/stream` 只有 keep-alive、无 moved 帧；页面 6s 内 timeOrigin 不变；`settings.set server.port=18998` 后页面跟到新端口并重新挂载，旧端口关闭。
  - **Linux `git branch`**：`quote_arg` 的 POSIX 分支只在参数含空白时才加引号，`--format=%(HEAD)%1f%(refname:short)` 的括号被 shell 当成子 shell，`git branch` 直接语法错误（Windows cmd.exe 没这种解析，所以只在 Linux 的测试里暴露）。现在 POSIX 一律单引号。`git_branches` 用例通过。
  - **构建**：本机 GCC 16 需要 `fs_highlight.cpp` 显式 `#include <cstddef>`（`ptrdiff_t`），否则 `flashsight-web` 直接编译失败（CI 的较旧 GCC 通过间接包含没事）。
  - **验证**：Linux aarch64 全量构建（emcc 4.24.2，`EM_CACHE` 指到 temp/）通过；520 用例 4569 检查，只剩 2 条 GBK 用例失败（`fs_encoding.cpp` 的 GBK 解码只在 `_WIN32` 下实现，Linux 上“返回中文”的断言本来就过不了，与本轮无关）。Firefox 161.0 headless + Marionette 实测 Web 变体；WebKitGTK 6.0 实测 Webview 变体（`FS_UI_WEBVIEW_DEBUG=1` 的 probe + 截图）。CI aarch64 产物需下一轮 Actions 重新构建验证。

<159>(FEATURE): 无边框窗口 + 应用内标题栏：`设置-通用-常规-窗口-移除标题栏`（`ui.removeTitlebar`，Windows/Linux 默认开，浏览器/macOS 不提供）。顺带记录一次"构建中改头文件 → vtable 错位 → std::bad_alloc"的教训。
  - **设置与生效**：宿主在 `webview_create` 之后、第一次 `set_html` 之前读设置并去掉系统装饰（GTK `gtk_window_set_decorated(FALSE)`；Win32 去掉 `WS_CAPTION`，换成 `WS_POPUP|WS_THICKFRAME`）。UI 第一次 render 通过新加的 `IDom::window_caps()` 决定画不画自己的标题栏；设置页里切换走 `IDom::set_frameless()` 立即生效（GTK 重设装饰；Win32 改 style + `SWP_FRAMECHANGED`，最大化时先还原再恢复）。浏览器/NullDom/WhaleDom 的 caps 默认不支持，所以 Web 版和 macOS 不显示这一项、也不会画标题栏。
  - **标题栏**：`.titlebar` 放在 `.shell` 顶部（顶栏/左侧栏两种模式都在最上面），高 36px（`kTitleBarHeight`），右侧三个 36px 按钮（`kTitleBarButtonsWidth = 108`）。C++ 与 `web/style.css` 必须同步：宿主的拖动命中区按这些数划分。按钮走 `IDom::window_action(kMinimize/kToggleMaximize/kClose)`，双击拖动区切最大化；`pump()` 每秒 8 次里多查一次 `window_caps().is_maximized`，外部最大化（Windows caption 双击）也会刷新 □/❐ 图标。
  - **拖动（Windows）**：WebView2 内容在子窗口里，子窗口 `WM_NCHITTEST` 返回 HTCLIENT，顶层窗口收不到标题栏区域的 hit test（WebView2Feedback #446）。所以放弃顶层 WM_NCHITTEST，改为页面命中拖动区：`mousedown`（新增 `EventKind::kMouseDown`，追加在枚举末尾避免既有索引漂移；两个 JS glue 的 NAMES 表同步追加）→ `IDom::begin_window_move()` → 宿主 `ReleaseCapture(); SendMessage(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0)`，移动/双击最大化交给系统 caption 行为。
  - **拖动（GTK）**：宿主在 WebKit 控件上装 capture 阶段 `GtkGestureDrag`；drag-begin 且起点在顶部 36px、不在右侧 108px 时调 `gdk_toplevel_begin_move()`（带手势事件时间戳）。X11 走 `_NET_WM_MOVERESIZE`，Wayland 是 `xdg_toplevel.move` hint；单击/双击不会被手势吃掉，双击由页面 `dblclick` 切最大化。macOS 不支持（设置项不显示）。
  - **模态页**：无边框时 `.window[data-frameless="1"] > .modal-layer { top: var(--titlebar-h) }`，设置/套餐页不再盖住标题栏（否则窗口按钮消失——用户指出的问题），标题栏始终可点。
  - **踩坑（bad_alloc）**：新增 IDom 虚函数后，本机出现 mount 时 `std::bad_alloc`。用 `LD_PRELOAD` 的 malloc 钩子抓到一次 `std::string::reserve` 申请 5.6TB，backtrace 指向 `WebViewDom::set_appearance` 的字符串拼接——典型的 **vtable 错位**：构建正在跑时改了 `ui_dom.hpp`，`ui_app.cpp.o` 在头文件写盘前已被编译器读取，且对象 mtime 比头文件新，xmake 之后认为它是最新的、没有重编；于是 ui_app 用旧 vtable 调 `set_appearance`，落到新虚函数槽，读出垃圾字符串。清掉 `build/.objs/fs_ui` + `libfs_ui.a` 重编即恢复。**教训**：不要在构建进行中改头文件；加了虚函数后如果出现莫名的 bad_alloc/崩溃，先清受影响 target 的对象。另外给 mount 加了 `try/catch` + 日志，这类问题不再静默退出。
  - **验证**：523 用例 4583 检查（新增 3 条：frameless 标题栏/按钮、无 caps 不画标题栏、设置项按平台显示），只剩 2 条已知的 GBK Windows-only 用例失败。WebKitGTK 实测：`frameless=1` 时 probe 文本以 `FlashSight − □ ✕ 主页 …` 开头、`rootChildren=1`，截图无 CSD；`ui.removeTitlebar=false` 时回到系统标题栏、无应用标题栏；Web 版（浏览器）caps 不支持，标题栏不出现、页面照常。本机没有 mingw 交叉编译器，Windows 分支未编译/未实测；下一次 CI（llvm-mingw）需确认编译，并在实机确认拖动、caption 双击最大化与无边框样式。
<160>(UX/FIX): 无边框标题栏按模式区分（顶栏模式把标题栏+标签栏合并成 46px band）+ 设置页改左上返回/分区标题 + Wayland 最大化还原尺寸；说明位置为什么不自己存。
  - **顶栏合并**：`ui.tabs=top` 时不再画 36px 标题栏 + 40px 标签条两行，而是一条 46px 的 `.topbar`：`[FlashSight 拖动柄 132px][标签条(含 +/侧栏开关)][最小化 最大化 关闭]`；左栏模式保持原来的整宽 36px `.titlebar` + nav-rail。常量 `kTopBarHeight=46` / `kDragHandleWidth=132` 与 CSS `--topbar-h` / `--drag-handle-w` 同步；`.window` 的 `data-frameless` 从 "1" 改成 "top"/"left"，模态层按模式下移 46/36。
  - **标签条抽离**：`build_tab_strip()` 从 `build_shell_into` 抽出，顶栏模式把它放进 band；`build_drag_handle()` / `add_window_buttons()` 复用到两种布局。拖动柄只绑 mousedown/dblclick，标签和按钮不受影响。
  - **拖动命中区改为页面报告**：GTK 手势原来假设“顶部 36px 都能拖”，合并后会把标签拖动当窗口移动。新增 `IDom::set_window_drag_region(x,y,w,h)`，UI 每帧按模式报告：顶栏 `0,0,132,46`，左栏 `0,0,<=0,36`（`w<=0` = 除右侧 108px 按钮外全宽）；手势只在这个矩形内 begin_move。Windows 不受影响（mousedown 只绑在拖动柄上）。
  - **设置页头**：左上角改成返回箭头（`arrow-left` → `close_modal_page()`），标题直接用当前分区的 label（不再是固定的“设置”），去掉右上角关闭叉。验证：Web 版点 Settings 后 `.settings-head-title` = "General"、header 里只有 Back 按钮。i18n 补“返回/Back”。
  - **Wayland 最大化还原**：`gtk_window_unmaximize()` 后合成器可能保留最大化尺寸；现在最大化前记住浮动尺寸，Wayland 上还原时 `gtk_window_set_default_size(saved)`（immediate + idle 各一次；GTK 文档说明该 API 对 Wayland 已显示窗口有效、X11 反而无效）。X11/Windows 的 WM/系统自己还原尺寸和位置，所以只在 Wayland 加这一手。
  - **位置**：不自己保存/恢复窗口几何。Wayland 客户端没有设置窗口位置的能力（合成器拥有布局），X11/Windows 在 unmaximize 时由 WM / `SW_RESTORE` 同时恢复 size+position；应用没有持久化 x/y。用户提醒的“位置也要处理”在当前方案里由系统负责，不重复实现。
  - **Wayland 头文件**：`GDK_IS_WAYLAND_DISPLAY` 在 `<gdk/wayland/gdkwayland.h>` 里（`gdk.h` 不带），按 `GDK_WINDOWING_WAYLAND` 条件 include，否则 Linux 编译失败。
  - **诊断**：新增 `FS_UI_WEBVIEW_MAX_TEST=1`（webview）在启动后 2s/4s/6s 打印 `[max-test] 宽x高 maximized` 并切换最大化，用于验证 floating 环境；本机测试窗口被 tiling 合成器当成平铺窗口，maximize 被忽略（三次数值相同），需在用户已设浮动规则的环境复测。
  - **验证**：524 用例 4591 检查（新增左栏模式 titlebar 用例），只剩 2 条 GBK Windows-only 失败；WebKitGTK 实测顶栏 band（截图：FlashSight + 主页 + 最小化/最大化/关闭 同一行，无 CSD）；Web 版设置头 title=General / 只有 Back；Wayland 还原尺寸待浮动环境确认。Windows 分支仍未在本机编译（无 mingw）。
<161>(UX): 顶栏 band 回到 40px、拖动柄收到 100px；设置页彻底去掉自己的头部栏，返回箭头+分区标题并入程序标题栏（设置打开时 chrome 取代标签条）。
  - 用户澄清：“二合一”指设置不要单独一条栏，而不是把设置标题做得更大。现在无边框时打开设置，chrome 变成 `[← 返回][分区标题 拖动区][窗口按钮]`，设置页从导航/内容直接开始；关闭后恢复 `[FlashSight][标签…][窗口按钮]`。浏览器 / 有系统标题栏的窗口没有这条 chrome，设置页仍保留自带头部行（返回+标题）。
  - `build_settings_chrome(caps, top)`：返回按钮在拖动区外（GTK 命中区从 x=36 开始），标题/空白处可拖；`build_shell` 按 `modal_page=="settings"` 报告 `36,0,-1,h`。设置页 builder 在 frameless 时不再生成 `.settings-head`；分区标题由 `settings_nav_title()` 统一。
  - 顶栏高度 46 → **40**（原标签条高度）。用户当初加高只是为了拖动的横向空间；现在有专用拖动柄，不需要加高。`kTopBarHeight=40`、`kDragHandleWidth=100`（原 132，“FlashSight”右侧空白过大）。
  - 验证：WebKitGTK 截图确认普通顶栏（FlashSight+主页+−□✕ 同一 40px band）和设置 chrome（← 常规 + −□✕ 同一 band，下面直接是设置导航/内容）；设置态 probe 文本以“常规 − □ ✕ …”开头（返回箭头是图标、无文本，不在 innerText）。Web 版（浏览器）设置页仍有自己的头部行（无 chrome），后退按钮可用。
  - 测试：524 用例 4596 检查，只剩 2 条 GBK Windows-only 失败；frameless 设置态断言 settings-chrome 存在/settings-head 不存在/返回存在，decorated 设置态断言 settings-head 存在。
  - Windows 分支仍未在本机编译（无 mingw）。
<162>(UX/FIX): chrome 高度统一 40；设置页彻底没有自己的栏（返回+分区标题就在标题栏）；修 GTK 拖动区 x 起点导致返回按钮被当拖动；去掉 GDK Wayland 头依赖。
  - **高度统一**：`kTitleBarHeight` 也是 40（`kTopBarHeight = kTitleBarHeight`，CSS `--titlebar-h: 40px`）。左栏标题栏、顶栏 band、设置 chrome 三处同高，切换布局/打开设置不再变高；窗口按钮同高。
  - **设置 chrome**：无边框时打开设置，chrome = `[← 返回][分区标题 拖动区][−□✕]`，设置页从导航/内容直接开始；浏览器/有系统标题栏的窗口仍用 `.settings-head`。返回按钮在拖动区外。
  - **返回按钮不响应的根因**：`set_window_drag_region(36,0,-1,h)` 的 `w=-1` 只表示“到右边按钮前”，但手势代码只在 `w>0` 时检查 x，导致 x<36 的返回按钮也落在拖动区内，一按就变成窗口拖动。现在 x 起点无条件检查（`sx < g_drag_x` 直接 return），设置态只有 36px 之后可拖。
  - **去掉 Wayland 依赖**：删掉 `<gdk/wayland/gdkwayland.h>` 和 `GDK_IS_WAYLAND_DISPLAY`；unmaximize 后所有平台都 `gtk_window_set_default_size(saved)`——Wayland 生效，X11 对已显示窗口忽略、由 WM 还原。位置仍交给合成器/WM，不自己存。
  - **调试钩子清除**：移除 `FS_UI_WEBVIEW_MAX_TEST` / `FS_UI_WEBVIEW_SETTINGS_TEST` 和 `webview_debug_window_info`（它们只在验证时用，避免把平台相关测试代码带进产物）。
  - **验证**：524 用例 4596 检查（仅 2 条 GBK）；WebKitGTK 截图确认普通顶栏与设置 chrome 都是 40px；设置 chrome 的返回用 DOM 点击验证 `settings=closed chrome=0`；Web 版设置头返回正常。
  - **CI（49 批）**：failed run 46288149034，`Build selected targets` 约 38s 失败，三平台 exit 127/255；本机用 CI 同版本 emsdk 3.1.61 重建 96aef60 的 `fs_ui_wasm` 成功（exit 0），本地全目标/测试通过。已移除唯一新增的系统头依赖；若仍失败需要日志里第一条 `error:`（或失败前 30 行）定位，可能是 CI 工具链/emsdk 环境而非源码。


<163>(CI/UI): mbedTLS 线程层；顶栏回到 32px + 空白拖动区；标签 hover 不再 grab。
  - **httplib/mbedTLS 编译错误**：新版 cpp-httplib 要求 mbedTLS 带 `MBEDTLS_THREADING_C`。应用确实从 server/provider/plan 多线程用 TLS，所以没有用 `CPPHTTPLIB_MBEDTLS_SINGLE_THREADED` 掩盖；改为全局 `MBEDTLS_THREADING_C` + `MBEDTLS_THREADING_ALT`，新增 `src/common/threading_alt.h`（C 兼容 `void*`），`fs_net_http.cpp` 用 `std::mutex` 实现四个回调并在第一个 TLS client 前调用 `mbedtls_threading_set_alt`。MinGW/llvm-mingw/POSIX 同一实现。
  - **顶栏高度**：按用户要求从 40 回到 32px（`kTitleBarHeight` 与 CSS `--titlebar-h/--topbar-h` 同步），标签 26px；普通标题栏、topbar、设置 chrome 统一。
  - **标签栏拖动窗口**：topbar 的 tabs 改为内容宽度，后面新增 `topbar-drag-fill`（剩余空白）作为真正的拖动区，双击最大化；拖动 tab 仍是重排，fill 不覆盖 tab。GTK `begin_move` 也实现了 pointer→`gdk_toplevel_begin_move`，并跳过已有 gesture 的矩形避免双移动。
  - **cursor**：`.tabs .tab` 从 `grab` 改为 `default`，只有 `.dragging` 才是 `grabbing`；不再 hover 就出现抓手。
  - **验证**：524 用例 4599 断言全过；web/webview/whaleui 重链；Windows 独立 webview 实例确认 topbar=32px、fill 存在、body 正常。Mac 链接仍待 CI。
<164>(UI/CI): 套餐卡片移入“设置>供应商>新建”；Windows 无边框去掉空白边框并恢复系统动画；tag/release 发布 AppImage+zsync / dmg。
  - **套餐位置**：`build_new_tab` 不再渲染 `build_plan_box`；卡片现在在 `设置 > 供应商 > 新建` 的右栏顶部（模板选择器之前）。三个入口都会 `load_plans()`：供应商标头的「新建」、无供应商时自动打开的创建页、点模板进入表单。会话新建页只剩项目卡片。测试改名 `uiapp_provider_new_shows_plan_cards_and_quota`，并断言 New 页没有 `plan-section`。
  - **Windows 空白边框**：`WS_POPUP|WS_THICKFRAME` 仍保留（resize 需要），但子类化 `WM_NCCALCSIZE` 在 `wParam=true` 时返回 0，让客户区覆盖整个窗口；5px 边缘带由页面 `fs_ui_resize` → `WM_NCLBUTTONDOWN HTLEFT..HTBOTTOMRIGHT` 触发。最大化时 `WS_THICKFRAME` 会把窗口放大到工作区之外（实测 2061x1293 @ -6,-6，工作区 2048x1232），所以最大化分支把 `rgrc[0]` 夹到 `MONITORINFO::rcWork`；实测客户区正好等于工作区，内容不被裁切。
  - **窗口动画**：最小化/最大化/还原改走 `PostMessage(WM_SYSCOMMAND, SC_MINIMIZE/SC_MAXIMIZE/SC_RESTORE)`，DWM 动画恢复（`ShowWindow` 不触发）。
  - **双击最大化**：标题栏第一次 mousedown 已进入系统拖动循环，JS 的 `dblclick` 不可靠；`begin_move` 自己按 `GetDoubleClickTime()` 识别第二次按下并发送 `SC_MAXIMIZE/SC_RESTORE`，同时设 400ms 抑制窗，避免随后的 JS dblclick 再切回去。
  - **边缘 resize 的平台边界**：边缘带只在 Windows/GTK 注入（`__fsEdgeResize`），且 `__fsFrameless !== 0` 时才生效；macOS 保留原生边框，不安装，避免吞掉客户区边缘 5px 的点击。光标用 `html[data-fs-edge="w"] * { cursor: w-resize !important }`，否则标签页自己的 `cursor:default` 会盖掉提示。GTK 新增真正的 `begin_resize`：HT 码映射 `GdkSurfaceEdge`，调用 `gdk_toplevel_begin_resize`。
  - **GitHub 发布**：tag push 与 release 都发布（`draft:false`，tag 自动生成 release notes）。Linux 产出 AppImage + `zsyncmake` 生成的 `.zsync` 并删除 tar.gz；macOS 用 `hdiutil` 从暂存目录生成 web/webview 两个 dmg；上传前删除暂存目录，release 只挂载 zip/AppImage/.zsync/dmg。WhaleUI 全平台支持仍在，但 CI 矩阵继续禁用。
  - **验证**：web/webview/whaleui 三目标重编，524 用例 4600 检查全过；workflow YAML 解析通过；独立数据根启动 webview，CDP 实测 topbar=32px、供应商新建页套餐卡片在顶部、New 页 `plan-section=false`、左右边缘光标与 `data-fs-edge` 正确翻转、最大化客户区=工作区。GTK/macOS 编译与动画观感仍需 CI/真机确认。
<163>(FIX): Linux 文件夹/文件选择器改走 xdg-desktop-portal（GDBus）+ Webview 原生 GtkDropTarget + POSIX 名字搜索；修“打开文件夹/新建项目”在 Linux 上完全没反应、文件夹 DnD 丢绝对路径。
  - **根因**：`src/core/folder_picker.cpp` 的非 Windows 分支 `pick_folder_dialog` 直接 `return false`，`find_folder_by_name` 直接 `return ""`；`project.pickFolder` 永远 `{cancelled:true}`，UI 静默返回。DnD glue 只取 `entry.name`/`files[0].name`，WebKit 的目录在 DOM 里拿不到路径，所以 strata 拖入也没反应/只得到名字。
  - **文件夹/文件选择器**：Linux 用 GDBus 调 `org.freedesktop.portal.FileChooser.OpenFile`（`directory=true/false`，`handle_token`、`modal`），订阅 `org.freedesktop.portal.Request.Response`，解析 `uris` 得到绝对路径；GMainContext 用私有 thread-default，worker 线程/主线程都可调。Webview 导出 Wayland parent（`gdk_wayland_toplevel_export_handle` → `wayland:<handle>`）并通过 `set_portal_parent_provider` 传给 portal，strata 弹框正常、有 parent。Web 端没有窗口，parent 为空；portal 仍会弹 host 的框（远程用户看不到，这是语义/部署问题，不是浏览器选择器）。
  - **xmake**：Linux 给 `fs_core` 和 `flashsight-web`/`flashsight-webview`/`fs_tests`/whaleui 加 `pkgconfig::glib-2.0`/`gio-2.0`（静态库的包链接不传播，exe 也要加）。
  - **Webview DnD**：`ui_main_webview.cpp` 在 WebKit 子 widget 上装 capture 阶段 `GtkDropTarget`（`G_TYPE_FILE`/`GDK_TYPE_FILE_LIST`），`g_file_get_path` 得到绝对路径，目录判断后调新 public `UiApp::handle_native_drop`：目录 `project.open`，文件复用 `handle_drop("file", abs_path)`。
  - **POSIX 名字搜索**：`find_folder_by_name` 有界 BFS（HOME + Desktop/Documents/Downloads/Projects/src/code，20000 项上限，跳过 build/node_modules 等），Web 端按名字 drop 不再必然 `notFound`。
  - **实测**：strata → GTK4 probe：`ENTER formats=(null)`，`DROP type=GFile`（文件和目录都带绝对路径）→ 合成器/原生 DnD 正常，不是 compositor 缺失；应用内“打开文件夹”触发 `[portal] parent='wayland:...'` 并弹出 strata 框（截图 temp/wv-pick3.png）。524 用例 4597 检查，仅 2 条 GBK Windows-only 失败。
  - **仍有限制**：Web DnD 只有浏览器给的 name（客户端文件不在 host 上时需上传）；附件 `<input type=file>` 仍只传 `f.name`；远程访问的 portal 框在 host 屏幕；Windows/macOS 未在本机编译（Linux-only 代码已用 `__linux__`/GTK guard 包住）。
<165>(FIX): Windows 最大化恢复系统动画/任务栏；DeepSeek 官方 API 的 Content-Type 400。
  - **动画/任务栏根因**：上一版为了无边框用了 `WS_POPUP|WS_THICKFRAME`。Windows 把 WS_POPUP 的最大化当成全屏：隐藏任务栏（工作区位置留下空白条），并且不走 DWM 的最小化/最大化动画。现在无论是否移除标题栏都保留 `WS_OVERLAPPEDWINDOW` 的样式位（`WS_CAPTION|WS_SYSMENU|WS_THICKFRAME|WS_MINIMIZEBOX|WS_MAXIMIZEBOX`，不再设置 WS_POPUP），无边框只靠 `WM_NCCALCSIZE` 子类实现；最大化时窗口矩形保持系统原生值（任务栏可见、动画原生），只把客户区 `rgrc[0]` 夹到 `MONITORINFO::rcWork`，避免 caption 高度把 UI 往下推 24px。实测：普通窗口 client=window；最大化窗口 2062x1246 @ -7,-7、client=2048x1232=工作区、style 无 WS_POPUP、Shell_TrayWnd 可见且位于工作区下沿。
  - **DeepSeek 400 根因**：`provider_client` 在 `http.headers` 里设置了 Content-Type，`fs_net_http::execute` 又把 `"application/json"` 传给 `httplib::Post`；vendor 版 httplib 的 `Request::set_header` 只 `emplace` 不替换，于是每个模型请求都带**两条** `Content-Type: application/json`。OpenAI 容忍，DeepSeek 网关直接 400（用户看到的 application/json 相关错误）。新增 `take_content_type()`：拷贝 header 时剔除大小写不敏感的 Content-Type，把它的值作为唯一的 content_type 参数传给 Post/Put，普通请求和 SSE 请求共用。独立 probe 实测：修复前 `count=2`，修复后 `count=1`；本地 echo server 收到的真实请求只有一条 Content-Type。
  - **测试连接模型**：`provider.testConnection` 原来固定用 `gpt-4o-mini`，DeepSeek/Anthropic 官方端点即使连通也会报模型不存在。现在先取该供应商模型表里第一个启用的模型，没有再按形态/端点兜底（claude-3-5-haiku-latest / deepseek-chat / gpt-4o-mini）。本地验证：provider 测试发出 `model=deepseek-chat`、单条 Content-Type、HTTP 200。
  - **验证**：fs_core/fs_tests/web/webview/whaleui 重编；524 用例 4600 检查全过；独立数据根启动 webview，CDP 截图确认无原生标题栏、topbar=32px；最大化客户区=工作区；edge 光标仍正常。GTK/macOS 编译与 DWM 动画观感仍需 CI/真机确认。
<166>(FIX/UI): 流式回复重复渲染根因（双重 mount）；标题栏双击原生；Responses 流式；套餐/新建统一；自动模式不再询问。
  - **回复每个词渲染两次**：webview host 的 page-ready 路径里 `c->app->mount()` 被复制成了两份，两次 mount 各自 `backend_->subscribe`，于是每个 `stream.delta` 都被投递两遍，UI 状态里的 `msg.text` 每个片段加两次；stored turn 是后端自己写的所以重进会话正常。删掉重复的 mount 块，并给 `UiApp::mount()` 加 `mounted_` 一次性保护（即使宿主再次重复也不会重复订阅）；新增 `uiapp_mount_is_idempotent` 测试。
  - **双击标题栏**：原来 mousedown 直接 `WM_NCLBUTTONDOWN HTCAPTION`，进入系统 modal move loop，第二次点击被吞掉。现在按下只记录起点并起 10ms timer，指针移动超过 `SM_CXDRAG/SM_CYDRAG` 才交给系统拖动；未移动的按下保持普通 click，第二次按下按 `GetDoubleClickTime()` 发送 `SC_MAXIMIZE/SC_RESTORE`（同时 400ms 抑制 JS dblclick 再切回）。实测真实双击设置页拖动区：窗口 `zoomed=True`，最大化客户区=工作区。
  - **Responses API 流式**：`chat_openai_response` 原来即使 `stream=true` 也走一次性 request，DeepSeek 官方 `/responses` 返回 SSE，整段 body 不是 JSON，于是报 `response parse failed`。现在走 `request_stream` + SSE 解析：`response.output_text.delta` 增量、reasoning delta、`response.completed` 里的 usage/tool calls；服务端忽略 stream 时回退整包 JSON。usage 同时识别 input/output_tokens、cached_input_tokens/input_tokens_details。新增 SSE 单测。
  - **套餐/新建统一**：未连接套餐不再单独一页，和 API 模板放在同一个 `pv-templates` 网格、同一种 `pv-tpl` 卡片（品牌图标 + 名称 + OAuth/API Key + 下一步说明 + 连接/添加密钥）；已连接套餐只作为上方“已连接的套餐”状态卡片。套餐图标补齐：glm→zhipu（原来 zai 不存在）、volc→bytedance、qwen→qwen、tencent→hunyuan；保存的供应商 endpoint 也识别 hunyuan/qwencloud。
  - **半自动图标**：Font Awesome subset 没有 `fa-user-shield`，改用已打包的 `fa-shield-halved`（模式按钮、模式菜单、权限档共用）。
  - **自动模式不再询问**：`needs_approval` 对 `opts_.context.auto_mode` 直接放行，不再只依赖 stored permission=full（升级确认失败时仍会弹文件权限）；半自动仍是项目内放行/系统操作询问，手动仍逐次询问。测试补 auto + approve + 项目外写 不弹 permission.prompt。
  - **验证**：526 用例 4610 检查全过；web/webview/whaleui 重编（官方 exe 已解锁并重链）；CDP 实测双击最大化、统一供应商页截图无原生标题栏；DeepSeek 真实 key 仍未在本机测试，但 SSE 单测覆盖了该响应形态。GTK/macOS 仍待 CI。
<167>(FIX): 标题栏拖动/双击最终实现（capture + 移动阈值 + 第二次释放时最大化）。
  - **timer 方案拖动失效**：WM_TIMER 在 WebView2 鼠标事件流里被延迟，真实拖动时 timer 几乎在松手前才触发，窗口不动。改为 mousedown 时对顶层 `SetCapture`，顶层直接收到 WebView 子窗口上方的 `WM_MOUSEMOVE`；移动超过 `SM_CXDRAG/SM_CYDRAG` 才 `ReleaseCapture` 并发送 `WM_NCLBUTTONDOWN HTCAPTION`。实测真实鼠标拖动窗口从 (154,154) 移到 (264,176)。
  - **双击最大化改为第二次释放时执行**：capture 会吞掉第一次 mouseup，但第二次 JS mousedown 仍会到达；在第二次按下时只记录 `g_title_dblclick` 并继续 capture，`WM_LBUTTONUP` 时再发 `WM_SYSCOMMAND SC_MAXIMIZE/SC_RESTORE`。之前按下时就发会被 Windows 忽略（按钮仍按下 + WebView 子窗口持有 capture），日志里看到 `double click` 但 `zoomed=0`。实测 `zoomed=True`。
  - **重链**：webview host 与官方 `flashsight-webview.exe` 已重编；debug 日志（`FS_UI_WEBVIEW_DEBUG`）保留 begin_move/drag/zoomed 便于下次定位。
<168>(UI/PLATFORM): 原生圆角/原生双击消息、GUI 子系统、权限三档统一、remount 安全。
  - **标题栏跟随原生**：双击分支不再自己发 `WM_SYSCOMMAND`，改为发 Windows 原生 caption 双击消息 `WM_NCLBUTTONDBLCLK HTCAPTION`，由 DefWindowProc 完成最大化/还原与动画。真实输入实测 `zoomed=True`。拖动仍是 `WM_NCLBUTTONDOWN HTCAPTION`（原生 move loop）。
  - **原生圆角**：`apply_frameless` 通过 `dwmapi!DwmSetWindowAttribute(DWMWA_WINDOW_CORNER_PREFERENCE=33, DWMWCP_ROUND=2)` 让 DWM 画 Win11 圆角，不再依赖客户端自绘；Win10 上该属性不存在，调用失败即忽略。实测 `DwmGetWindowAttribute` 返回 2。
  - **release 无 cmd 窗口**：三个可执行目标（web/webview/whaleui）在 Windows 加 `-mwindows`，PE 子系统实测全部为 `Windows GUI`。诊断输出仍可在重定向到文件时保留。
  - **权限三档统一**：手动 = 写/删/终端/网络逐次询问；半自动 = 放手（permission full），轮次手动触发（autoMode=false）；自动 = 放手 + 自动连续执行到完成（autoMode=true）。旧 permissive 仅作为半自动的遗留存储值，`needs_approval` 只在 manual(approve) 时询问，不再按“项目内/外”二次判断；默认模式设置也写 full；旧会话里的 permissive 立刻表现为半自动。
  - **mount 重入**：检查确认普通会话切换/重新进入走 `switch_tab/load_session/render`，不会调用 mount。为防页面真正重载，`mount()` 第二次调用不再订阅，而是清空 tree/消息缓存、清空新 root 后重新 render（新文档可重建，事件不会重复订阅）。
  - **验证**：526 用例 4609 检查全过；三变体重链；真实鼠标拖动/双击、DWM 圆角、GUI 子系统均已实测。
<169>(FIX/UX): GUI 子系统后的控制台窗口、侧栏按钮位置、fetch 证书设置、子代理强制返回、摘要/引导、提示词。
  - **大量 cmd 窗口根因**：GUI 子系统的进程没有控制台，`_popen`（git）、`system()`（打开目录/URL）、shell 探测等子进程各自分配新的控制台窗口。现在 `main()` 启动时若无控制台，`AllocConsole()` 后立即 `SW_HIDE`，并保存/恢复重定向的 stdin/stdout/stderr（调试输出不受影响）。所有 console 子进程继承这个隐藏控制台。实测启动后和跑完 `git.status`（走 `_popen`）可见 ConsoleWindowClass 窗口数都是 0。
  - **侧栏按钮**：从内容宽度的 `.tabs` 里移出，放到 topbar 的 drag-fill 之后、窗口按钮之前（右侧）；左侧栏模式也放在标题栏右侧、窗口按钮前；原生标题栏模式放在标签条最右。新增测试断言 `topbar-drag-fill < tabbar-side-toggle < titlebar-btn close`。
  - **fetch SSL**：`permissions.network.verifyCert` 之前是“存了没人读”的设置；`fetch_url` 的 verifyCert 默认值现在读它（单次参数仍优先）。企业代理/自签证书用户可以真正关掉校验，而不是只能看 SSL 错误。
  - **子代理返回**：子代理结束但没有文本时，不再把 “finished without a summary” 交给主代理；先 `set_auto_mode(false)`，再追加一轮“不要再调用工具，立即给出最终报告（做了什么/发现或改动/关键文件/未决点）”，强制生成返回。主代理拿到的是结果而不是空话，避免重做。
  - **本轮摘要**：删掉 ChatMsg 下的“本轮要点”块及 `turn_summary` 组件/测试；keyPoints 仍供压缩使用，但不再作为第二段文字显示。
  - **中途引导**：work log 与引导队列都不再 `utf8::truncate(...,240)`；完整显示（CSS pre-wrap/自动换行），队列仍用 max-height 滚动。
  - **提示词（实战总结）**：在准则里加入“正确性优先”“交付前检查”“时刻注意工作方向是否正确”“一次精准的思考代替十次无用的思考”，并明确“修改文件只用 edit_file/write_file，terminal 只跑命令，禁止 sed/awk/python 重定向/heredoc 改文件”。每轮 SYSTEM 提醒同步压缩成一句关键约束，压缩后仍能约束工具选择。
  - **验证**：527 用例 4615 检查全过；web/whaleui 重链；webview 官方 exe 被用户正在运行的实例锁定，已链接最新的 `temp\flashsight-webview-new.exe`；隐藏控制台/可见窗口已实测。
<170>(FIX/PERF): 最新消息丢失、Linux fd 泄漏、切页状态错误、内存过高、侧栏按钮偏高。
  - **最新消息丢失根因**：`SessionFileStore::save_full` 重写了 shard，却没有把 `turnCount` 写回头文件；`turn_count()` 又盲信这个缓存。任何 rollback/fork/forget/trim/settings 全量保存之后，`session.turns` 会按旧 count 取“最后一页”，最新几轮明明在盘上却不显示。现在：`save_full` 按 turns.size() 更新 turnCount；`turn_count()` 从实际 shard 文件推导（(files-1)*16 + 最后一个 shard 长度），与头文件不一致时自愈写回；`append_turn` 也使用这个真实 count 选 shard。新增 `wiring_turn_count_heals_from_shards`（把 head 的 count 人为改 0，仍能取回 3 轮且最后一轮正确）。
  - **Linux 打开文件过多**：`TerminalManager` 每个 terminal_exec 的 `Proc` 永远留在 `procs_`，退出后 reproc 管道/ConPTY/进程句柄从不释放，一次命令泄漏 2–3 个 fd。现在子进程一退出就 `release_handles()`（reproc_destroy / ConPty terminate+delete / CloseHandle），`Proc` 析构也兜底；`kill` 同样释放。模型终端（非用户终端）退出 60 秒后或超过 48 个即从 `procs_` 移除（输出早已在工具结果里），用户终端保留到关闭。
  - **切页状态错误**：`load_session` 的注释说要丢掉切页后的 message 缓存，代码却只删“其他 session”的 key、保留目标 session 的——而目标 session 的节点正是上一页被拆掉的 DOM，复用后工具行点不开/页面状态错。现在切页清空全部 `msg_nodes_` 和 tool-block 缓存，页面从真实 VNode 重建。
  - **内存**：`msg_nodes_` 的缓存上限从 4000 降到 160，并按 uid 淘汰最旧（4000 个完整 VNode 树足以到数百 MB）；工具结果在 UI 保存的 `detail` 截到 64 KB（完整体仍在存储/turn 里），输入仍 6000。加上终端 Proc 清理，常驻内存和 DOM 增长都有明确上界。
  - **侧栏按钮**：`.icon-btn` 是固定 28x26，而 topbar 的 `align-items: stretch` 让它在 32px 带子里贴顶（“视觉有点偏高”）。给 topbar/titlebar 内的 `.tabbar-side-toggle` 加 `align-self: center`，与窗口按钮垂直居中。
  - **内存续**：活动会话的 `st_.messages` 和 stashed `SessionView.messages` 不再各存一份（切页时只保留一份，离开时 `save_session_view` 再写回 view）；空闲的已离开 view 继续保留以便快速切回，其他已访问会话 `release_heavy`，后台仍在跑的会话保留。`terminal.kill` 后 Proc 从 `procs_` 移除，不再积累屏幕/输出。\n  - **验证**：529 用例 4634 检查全过；web/whaleui 重链；webview 官方 exe 被运行中的实例锁定，已重链 temp 副本。Linux 的 fd 修复只能通过代码审计+CI/真机验证。
<171>(PERF/FEATURE): 节点数量与终端留存：终端屏幕单 HTML、只保留可见网格/输出尾巴、终端列表倒序。
  - **终端屏幕的节点爆炸**：原来一行一个 `ts-row`、每个样式 run 一个 `ts-run` span、再加 cursor div；一个 1200 行的终端就是数万 VNode/DOM 节点，一次任务后内存跳 10MB 级别。现在整屏生成**一个 innerHTML 字符串**（文本 escape，样式仍按 run 生成），VNode 只剩 `ts-lines` 一个节点；网格内容不变，节点数下降几个数量级。
  - **不再留存看不见的终端数据**：`terminal.output` 对 `model-fg` 直接丢弃（输出已经在工具结果里）；用户/后台终端只保留最后 16KB 文本尾巴（overview 只显示最后 5 行）。`term_grids` 不再为每个终端累积完整 1200 行 JSON：只保留当前显示的那个，关闭终端抽屉时清空，重新打开再拉。
  - **终端列表 200 与倒序**：`terminal.list` 新增 `oldestFirst`（游标语义对应 newest/oldest），UI 标题栏加 ⇅ 切换“最新在前/最早在前”，切换后重置列表并从对应方向分页；原来的 200 是分页页大小（有「加载更多终端」），不是硬截断；现在两个方向都能走完。`term_newest_first` 随会话视图保存。
  - **诊断**：`[res]` 增加 `vnodes` / `vnode_bytes`（VNode 数量与估算堆占用：结构体 + string capacity + vector capacity + 属性表），以后能直接判断是节点太多还是单体属性表太大，而不是只看进程 RSS。
  - **验证**：529 用例 4643 检查全过；web/whaleui 重链；webview 官方 exe 被运行中的实例锁定，已重链 temp 副本。
<172>(FIX): 多会话状态彻底按会话隔离：后台中断/运行标识/引导判定/切页真实状态 + 引导队列宽度。
  - **全局 turn_epoch 是跨会话污染的根**：原来一个会话的 turn.started/turn.done/auto.next 会改变全局 epoch，导致另一个会话的 `session.loopState` 回包被丢弃，stashed view 永远停在旧的 running/interrupted。现在 `turn_epoch_by_sid_[sid]` 每会话独立；turn.done、loop.interrupted 也推进本会话 epoch，旧回包不能复活状态。
  - **auto_round 没有随视图恢复**：切换会话时 `st_.auto_round` 保留上一个会话的值（viewport 初始渲染就带 spinner/运行中圆点），直到 session.info 到达才被覆盖。`load_session_view` 现在恢复 `v.auto_round`，并在 view 未运行/已中断时归零。
  - **后台中断只改了标志，没关消息**：background 分支现在调用 `close_session_turn(v.messages, ...)`，关闭该视图里所有 streaming assistant、思考段和仍 running 的工具行（标记“已中断”），写入错误原因；旧气泡不会再一直转。所有“立即”引导造成的多条 streaming 气泡在同一会话内统一关闭，不再只关 `back()`。
  - **新输入误判为引导**：`dispatch_message` 的 likely_guidance 现在要求 `!st_.interrupted`；中断后的发送按新 turn 处理，清掉恢复条并乐观设置 running。切到会话时立即 `refresh_loop_state(sid)`（不等 session.info），真实状态尽快覆盖陈旧视图。
  - **后台流事件不再画前台**：thinking.delta / stream.delta / tool.start / tool.update / assistant.interim 只有 active 才 render/follow；旧代码让后台任务把前台滚动拉到底并反复重绘，也是切页“不一致”的来源。background `loop.state` 现在也更新 view 的 suspended/interrupted。
  - **引导队列宽度**：`.steer-queue` 在容器查询断点（container ≤1119）和 `@supports not container` 回退里此前仍是 50% 基准，而 `.composer` 已切到 `calc(100% - 64px)`。现在两个断点都复制 composer 的 max-width，队列和输入框/气泡同宽。
  - **验证**：530 用例 4655 检查全过；新增 `uiapp_background_interrupt_is_per_session`（A 后台中断不污染前台 B，切回 A 后错误、streaming=false、auto_round=0、turn_running=false）。web/whaleui 重链；webview 官方 exe 被运行实例锁定，已重链 temp 副本。
<173>(FIX): 停止/继续/状态查询不再排在整轮 turn 后面；双实例不再互毁 JSON；切页不再闪空；终端工具条合并；会话级模型不再继承。
  - **停止无效的根因是队列**：`NativeBackend` 的 `call_async` 全部进同一个 `jobs_` 队列（8 个 worker），而 `session.send` 会占住一个 worker 整整一轮（几分钟）。于是 `session.interrupt` 排在它后面——用户按下中止，UI 打出“正在停止…”，而真正能停下来的那条请求正等着这一轮自己结束（最长等满 120s HTTP 读超时，空闲流上则是永久）。`session.loopState` 同样排队，`turn_running` 拿不到新值，于是“请求中”一直挂着；`session.continue` 也一样“点了没反应”。这与“两个会话同时跑时更严重”完全吻合（worker 更快被占满）。现在 `is_control_method()` 把 interrupt / loopState / suspend / liveTurn / todos / setModel|setProvider|setThinking|setAutoMode|setPermission|setEnterSend / refreshConfig / markSeen / approve / askAnswer / steering.* 全部划到独立的 control 车道（自己的队列 + 自己的 worker），永不排在 turn 后面。
  - **loopState 回包被永久丢弃**：`refresh_loop_state` 发出时记 epoch，回包时 `if (epoch != turn_epoch_by_sid_[sid]) return;` 直接扔掉且**不重试**；而 `turn_running` / `stop_pending` 只在这个回包里清。期间任何一个 turn 生命周期事件 bump 了 epoch，状态就永久卡住（该调用还是 `quiet=true`，失败连提示都没有）。现在 epoch 变了就把这次查询按新 epoch 重发（最多 3 次），后端永远是权威。
  - **pump 的忙碌判据漏了 stop_pending**：`looks_running = turn_running || auto_round > 0` 不含 `stop_pending`，所以按下中止后没有任何东西再轮询，而“正在停止…”只能由一条 `!running` 的 loopState 回包清掉 → 横幅永远挂在那儿。现在 `stop_pending` 也算忙碌。
  - **双实例互毁 config.json**：`write_atomic` 的临时文件名是 `<path>.tmp`，不带 pid。两个 FlashSight 共用 `~/.flashsight`，于是抢同一个临时文件：一方 rename 走了另一方还在写；而 rename 失败的重试路径会**先删掉目标文件**再改名，等于删掉对方刚发布的好文件。另一实例读到空 provider 表 → 回退“第一个启用连接” → 请求发错供应商 → 表现为“模型列表有时不加载 / 思考到一半被掐”。现在临时名带 pid + 进程内自增序号（`unique_tmp_name`），rename 只重试、绝不删除目标；`plan_store`、`session_store` 的原子写也改用它。
  - **切页闪空**：有后端时 transcript 一定来自 `session.turns`，所以 `load_session_view` 里不再把上一个会话的 `messages` 铺上去（先照原样显示一帧、再被替换 → 全部消失 → 再重新显示）。只把**磁盘还没有的**乐观消息（`pending_messages`，空 turnId）带回来，让 `session.turns` 回包把已持久化的垫在下面。
  - **终端工具条**：排序按钮原本是 `td-head` 的子节点，而 `td-head` 整体绑了“切换抽屉”——点排序 = 排序 + 关抽屉，所以“没有真正生效”。现在筛选框、排序、匹配模式合并到列表上方的 `td-tools` 工具条（抽屉打开就一直在），不再需要 ≥10 个终端才出现；`term_filter` 的三档（名称 / 输入 / 全文）与正则/模糊回退都在这里。
  - **终端 200 上限**：`load_terminals` 的 `kLimit` 从 200 提到 500，`term_loading_more` 在回包里无条件复位（旧代码失败路径不清就一直“加载中…”）。
  - **会话级模型不再继承**：`v.model = m` 改为无条件赋值（旧的 `if (!m.empty())` 在会话没有自己的模型时保留 view 里的旧值，而 view 是跨会话共享的 → 空会话继承了“上一个会话”的模型和供应商）；`load_session_view` 去掉了用全局 `session.default.model` 给老会话兜底（后端在建会话时已经把默认值写进 sessionSettings，这个兜底只能复活陈旧全局值）；`model_provider` 与 `model` 一起走。
  - **自动续跑提示彻底移除**：`agent_loop` 里“本轮执行过工具 → 即使没建 todo/plan 也继续”的分支删掉，改由 `loop_auto_stops_after_tool_work_without_todo` 钉住（原测试名是 `..._continues_...`）。
  - **内存**：`prune_inactive_views` 对非运行会话调 `release_heavy()`（messages / pending_messages / subagents / session_ops / todos / term_outputs / term_grids 全部 swap 掉），切回来时按需重新拉。
  - **验证**：533 用例 4714 检查全过；新增 `native_backend_control_methods_have_their_own_lane`、`native_backend_control_call_runs_while_pool_is_saturated`（8 个 worker 全被 turn 占死时，control 调用仍在毫秒级返回）、`write_atomic_survives_concurrent_writers`（两个写者各 200 轮 + 一个读者，0 失败 0 撕裂、无 tmp 残留）、`uiapp_terminal_toolbar_always_visible`、`uiapp_terminal_filter_modes`、`loop_auto_stops_after_tool_work_without_todo`。

<174>(FIX): 全局锁范围是“所有会话一起卡”的唯一根因 + 引导链路 + 终端序号与布局。
  - **根因：`AgentHost` 与 `FsApi` 共用同一把 `recursive_mutex`，而四个方法把整把锁握着跑整轮模型请求**。用户的原话是“同时开两个实例更严重”“所有开着的会话都卡死”“引导发不出去”“模型列表不加载”——这些不是四个 bug，是同一个：
    - `AgentHost::tool_invoke`：`terminal_exec` 能跑几分钟，整段时间其他会话的 `steering.list` / `provider.listProviders` / `loopState` 全部排队。改成锁内只建 `ToolContext`，`tools_.invoke` 在锁外跑。
    - `AgentHost::approve`：`AgentLoop::approve` 末尾是 `run_loop(...)`，即一整个模型往返。改成锁内取 loop 指针，`approve` 在锁外跑（与 `send`/`continue_task`/`resume` 同一规则）。
    - `AgentHost::ask_answer`：同样以 `run_loop` 收尾（最后一问答完就恢复本轮）。同上改法。
    - `AgentHost::persist_turn`：`deps_.append_turn` 是磁盘写（长会话还要重写 shard）。改成锁内合并 keyPoints，锁外落盘。
    - `AgentHost::emit`：**每个 stream delta 都会走这里**，而它在持锁状态下调 `deps_.event`。于是每个 token 都是一次锁获取，其他会话的“停止/继续/引导”全排在这些 token 后面。现在只在 `session.keypoint` 分支持锁，事件分发在锁外。
  - **引导不生效**（三处叠加）：`AgentHost::send` 用 `ls != kIdle && ls != kTurnDone && !parked()` 判“本轮在跑”，但停在 ask/权限门时 `state_ == kWaiting`、`run_loop` 已返回、没有线程会 drain → 文字被塞进 `steering_[sid]` 并返回成功，永远没人取。`kWaiting` 不再算 busy。另加：turn 收尾时主动 drain 一次残留引导（否则“最后一轮流式期间写的引导”要等到下一次无关发送才被带走）；UI 补上 `steering.applied` 分支（原来根本没有，队列行一直挂着“下一次调用带上”）。
  - **中断后点继续卡死**：`AgentLoop::send` 先判 `state_` 再判 `parked_`，而停在门上的 loop 是 `kWaiting` → 文字进 `steering_queue_` 返回 success，但 parked 的 loop 没有线程 drain，UI 乐观置上的 `turn_running` 永远等不到结果。`parked_ && saved_valid_` 的判断提到最前。
  - **切页气泡显示错误**：`history_total` 只在 `if (!same)` 里更新。乐观消息 uid = `history_total + messages.size()`，`msg_nodes_` 以 `(sid, uid)` 为键缓存 VNode，所以磁盘 turn 数变了但可见内容没变时，下一条消息拿到一个已被某个存储 turn 占用的 uid → 直接命中别人的缓存节点。改成无条件跟随磁盘。
  - **模型列表不加载**：`load_picker_models` 失败分支只写 status，没把 `model_picker_loaded` 置 true，渲染端用 `!loaded` 决定画“加载中…”，于是一次失败之后选择器永远转圈且无重试路径。
  - **终端序号与内容脱钩**：`term_display_no` 用的是**当前显示顺序的下标**，所以一按排序所有 # 整体位移，而终端内容没动。改为**创建顺序排名**：既不会出现 #107（短命令消耗 tid），排序也不会改变编号。`uiapp_terminal_numbers_are_list_ordinals` 补上“反转后 #1 仍标 one”的断言。
  - **终端布局回退**：第 44 批把筛选框和排序塞进新的 `td-tools` 盒子（用户：“莫名其妙给终端按钮多搞个盒子”）。恢复原布局：筛选条 `td-search` 回到 `所有终端` 列表内部（它过滤的就是这个列表），排序回 `td-head`，但放在 `td-head-toggle` 的点击区**之外**（在里面时点排序会连带关抽屉）。`.td-search .text-input` 用 `flex: 1 1 auto`（固定 320px basis 在窄窗口被压到 min-width，“输入框缩成一坨”）。`.td-head-toggle` 补 `flex: 1 1 auto` + `align-self: stretch`，整行可点。
  - **验证**：535 用例 4723 检查全过。新增 `uiapp_terminal_no_is_identity_not_position`。

<176>(FIX): 进程残留 + 模型列表永久转圈 + 上下文窗口不传播 + 终端布局按用户原话重做。
  - **进程残留（构建时被锁的元凶）**：`start_child_probe()` 起了一个 **`for(;;)` 的 detached 线程**（[res] 内存诊断采样），窗口关掉后它还在跑，进程因此永不退出 —— 表现为“点关闭后后台还在”，而它持有 build 输出目录的句柄，所以重新链接时报文件被占用。现在改成 `g_child_probe_quit` 标志 + `std::thread` 成员，`stop_child_probe()` 在 `UiApp::~UiApp()` 里 join；睡眠拆成 100ms 片，关窗口不必等 10 秒。全仓 `detach()` 只剩 `main.cpp` 的 server stop 一处（对象由 shared_ptr 保活，安全）。
  - **模型列表永久“加载中”**：`load_picker_models("")` 在**没有供应商**时直接 `return`，而渲染端用 `!model_picker_loaded` 决定画“加载中…”。于是**根本没有请求在飞**，标志却永远不置位 —— 这就是“匪夷所思”的那个现象。上一批只修了请求失败分支，漏了这条空参数提前返回。现在置 `loaded=true` 并给可操作提示“没有可用的供应商，请先在设置里添加”。
  - **改了上下文窗口，同模型的会话不更新**：`context_window` 来自 `usage.session`（经模型表解析）并按会话缓存。`save_model` 后只刷新了当前会话的思考档位，没重读用量，其它会话的 `session_usage_loaded` 还留着旧值。现在保存模型后立刻 `load_session_usage(active)`，并把其它会话的 `session_usage_loaded` 置 false，下次进入时重取。
  - **终端布局（按用户原话）**：排序按钮从 `td-head` 移到 **`td-search` 筛选条里，和筛选/两个匹配开关并列**（“把排序按钮放到输入框旁边和筛选按钮并列”）。`td-head` 的点击处理回到**整行**（排序走了，header 里没有会被吞的控件了），`.td-head { cursor: pointer }` + `:hover`，不再只有 label 可点。删掉 `.td-head-toggle .badge { margin-left: auto }` —— 正是它把运行计数推到了栏中间（“数字标签搞到了中间”）。
  - **验证**：536 用例 4725 检查全过。`uiapp_terminal_toolbar_always_visible` 改为断言 `term-sort` 在 `term-search` 内、且不在 `term-head-toggle` 内；新增 `uiapp_model_picker_without_provider_is_not_stuck_loading`。

<177>(FIX): 终端栏 hover 回退、列表提前加载、筛选条不随内容滚动、序号改用模型可见的 tid。
  - **hover 回退**：上一批给 `.td-head` 加了 `:hover { background: #26262c }`（当时为了让“整行可点”看得出来）。用户明确不要：标题栏一悬停就变色读起来像按钮。删掉 hover，保留 `cursor: pointer`；顺手把之前误删的 `.terminal-bar.open .td-head { border-bottom }`、`.td-caret`、`.td-title`、`.td-head .fa` 四条样式补回。
  - **终端列表点开才加载**：`load_terminals` 只在抽屉打开、`terminal.*` 工具事件、`terminal.exit`、`新建` 时调用，所以 header 的“运行中/总数”徽章在首次点开前是空的，第一次点开还要等一个往返才出列表（“点开才会加载终端数，表现效果不好”）。现在 `load_session` 里直接 `load_terminals(sid)`（一次便宜请求），抽屉打开只补 `load_terminal_grid`。
  - **输入框跟着滚**：`td-search` 是滚动容器 `.td-all` 的第一个子节点，但没定位，卡片一多输入框就随内容滚走。加 `position: sticky; top: 0; z-index: 1`。
  - **序号与模型看到的对不上**：这是第三次改这个数字。第一版是**当前显示顺序的下标**（排序就重编号）；第二版是**创建排名 1..N**（排序稳定了，但**仍然不是模型读到的那个 id** —— 工具结果写“（终端 #5）”，抽屉里显示 #2）。用户的原话是“序号依旧不是模型看到的那个序号”，所以唯一正确答案就是 **tid 本身**：它永不变、就是 `terminal_exec`/`terminal_poll`/`terminal_kill` 的入参、也是工具结果里回显的那个数。`term_display_no` 现在直接返回 tid。
  - **验证**：536 用例 4724 检查全过。`uiapp_terminal_numbers_are_list_ordinals` 改名为 `uiapp_terminal_no_is_the_tid_the_model_sees`，并反转断言（现在 `#107` 必须出现、`#1` 必须不出现）；`uiapp_terminal_no_is_identity_not_position` 仍守着“排序不重编号”。
  - **未验证**：多实例。`write_atomic` 已带 pid + 序号，但 `providers.json` / `config.json` 仍是各进程独立读入内存、各自覆盖写，两个实例同时改设置会互相覆盖。这是独立的一条线。
<179>(FIX): 空转 + steering not found 的共同根因（两个都是状态机的竞态）。
  - **空转（发送了显示在跑但实际不动）**：`AgentHost::send` 用 `loop->state()` 判断“本轮在不在跑”，但 `state_` 只在 `run_turn_impl` 里才置 `kPlanning`，而 `run_turn_impl` 是在**释放 host 锁之后**才执行的。于是这个窗口里到达的第二次发送看到 `kIdle/kTurnDone`，就在**同一个 AgentLoop 上开了第二个 turn**：两个线程同时写 `state_`/`live_`/transcript。UI 显示转圈，两个 turn 都不推进。修法：新增 `AgentLoop::turn_active_`（atomic），由 `AgentHost` 在**持锁期间**用 `begin_turn()`（CAS）认领，`run_turn`/`continue_task`/`resume_task` 各自用 `TurnActiveGuard` 在**所有退出路径**（含异常、早退）释放。`AgentHost::send` 的 busy 判据改成 `turn_active() && !parked()`。
  - **steering not found**：UI 在“本轮在跑”时先插一行占位引导（`id = -1`），等 `session.send` 回包再把真实 id 填进去。回包没带 id 时 `-1` 就永久留着，点“立即/编辑/删除”就拿 `-1` 去调 `steering.take/edit/erase` —— 队列里从来没有这个 id，于是报 not found。修法：三个按钮在 `id <= 0` 时不再发请求，改为 `refresh_steering()` 重读；回包无 id 时删掉占位行并重读，让权威行带着真 id 回来。
  - **`AgentLoop::send` 的 kWaiting 分支**：停在 ask/权限门的 loop 是 `state_ == kWaiting` 但 `parked_` 可能还没置位，原逻辑会把文字塞进 loop 自己的私有队列（`steering.list` 只读 host 队列，UI 永远看不到），而 run_loop 已返回、没人 drain。现在 `kWaiting && saved_valid_` 直接 `continue_task`。
  - **切会话历史消失加剧**：`prune_inactive_views` 只跳过 `turn_running`/`auto_round` 的 view，但 `pending_messages`（磁盘还没有的乐观消息 + 正在流式的回答）在别处不存在，`release_heavy()` 一清就永久丢失。现在 `pending_messages` 非空也跳过。
  - **多会话并发发送失败**：`AgentHost::continue_task` / `resume` 也没在锁内认领 loop，和 send 同样的窗口。已补 `begin_turn()`。
  - **验证**：538 用例 4737 检查全过。新增 `loop_turn_active_is_claimed_before_dispatch`（CAS 只能成功一次）和 `loop_turn_active_cleared_after_failed_turn`（失败路径必须释放，否则永久 busy）。
  - **未验证**：没有 GUI 手动验证。并发时序是单元测试造不出来的，需要实机开两个会话交叉发送确认。

<179>(FIX): 子代理上下文丢失 + 查询请求排队 + 切页历史游标 + 轮次 id + 引导占位行。
  - **子代理上下文丢失（最严重）**：`run_subagent` 在 work round 结束后如果没拿到最终文本，会再发一轮“报告你做了什么”。子代理**没有会话文件**，`load_history` 没接，于是 `have_history == false`，历史构建器从**一个空 system prompt** 开始 —— 模型看到的是“你没产出报告”且**看不到自己刚做的任何事**，于是回答“我什么都没做”。这就是“子代理跑了很久 API 断了之后以为自己什么都没干”。修法：`run_loop_impl` 在无磁盘历史但 `last_messages_` 非空时，用后者继续（丢掉它自己的 system 消息，用当前前缀）。`last_messages_` 本来就在 `unattended` 时保留，只是没人读。
  - **模型列表不加载 / 子代理加载慢**：`NativeBackend` 只有 turn 池和 control 池，**只读查询走 turn 池**。一个 turn 占住 worker 几分钟，`model.allEnabled` / `session.turns` / `subagent.list` 全排在它后面 → 模型选择器一直“加载中”、子代理几分钟才出现、切页空白。新增 **query lane**（`is_query_method` + `enqueue_query`/`query_main`，`kMaxQueryWorkers = 4`），与 control lane 分开，慢查询（`git.status` 起进程）不会拖住中止。
  - **切会话历史消失（旧消息）**：`prune_inactive_views` 调 `release_heavy()`，后者把 `history_total`/`history_start`/`history_has_more` 一起清零。重进会话时分页游标归零，滚到顶也加载不出更早的轮次 —— 磁盘上还在，UI 里没了。现在只释放大对象，三个游标字段原样保留。
  - **“无可用轮次id”**：`turn_id` 只在 turn 落盘时由 `SessionManager::append_turn` 盖章。乐观发送 / 正在流式的气泡没有 id，分支/回滚/忘记按钮直接报“没有可用的轮次 id”。改为说明真实原因（“还没写进历史，等它结束后再操作”），不再像坏了。
  - **引导偶发不插入**：`refresh_steering` 用后端列表**整体替换** `steering_items`，把还在飞的乐观占位行（`id = -1`）冲掉 —— 用户看到引导出现又消失，而按钮拿着 `-1` 去调 `steering.take` 就是“steering not found”。改为**合并**：真实项优先，占位行保留到自己的回包替换它。
  - **complete_step 输出位置**：步骤输出原本追加到 `ChatMsg::summary`，而 summary 渲染在回答正下方，读起来像主代理说的话。改为 `notices`（工作日志）。
  - **验证**：539 用例 4750 检查全过。新增 `native_backend_read_queries_have_their_own_lane`；`uiapp_stored_tool_rows_are_kept_and_windowed` 改为断言步骤输出**不在** summary 而在 notices。
  - **未验证**：没有 GUI 手动验证。多实例仍未充分验证。

<180>(FIX): 五实例串行排队 + 模型列表夸张延迟 + 全局配置去锁。
  - **根因一：`build_context` 在全局锁里跑**。`AgentHost::send` 持锁期间调 `build_context`，而它做两件极慢的事：(a) `git_summary` 起 **3 个子进程**（`rev-parse` + `status` + `rev-parse --show-toplevel`），(b) `last_prompt_tokens` 全量读并解析 `calls.jsonl`。每次发送都跑一遍，而 `model.allEnabled` / `session.turns` / 所有面板读都要排同一把锁。五实例同时往一个 usage 日志追加，日志越大每次发送越慢——这就是“必须等很久才能碰巧开始一轮”和“模型列表夸张延迟”。
  - **修法**：`send` 只在锁内做认领（`begin_turn`），`build_context` 和 `last_prompt_tokens` 移到锁外，回来再持锁写回 loop。
  - **根因二：`last_prompt_tokens` 是 O(file)**。改为 `UsageStore::last_prompt_tokens(sid)`：进程内首次扫一遍建 `sid -> in` 映射，之后 `record()` 就地更新，每次发送 O(1)。失败行（无 `in`）不清水位。
  - **根因三：`git_summary` 每次发送起 3 个子进程**。加 3 秒 TTL 缓存（`git_ctx_`）。分支/dirty/ahead/behind 不需要秒级新鲜，模型自己也能跑 `git status`。
  - **根因四：`UiApi::call` 给只读方法加锁**。`model.allEnabled` / `provider.listProviders` / `settings.dump` / `usage.session` / `subagent.list` / `steering.list` / `session.loopState` 等纯读请求原本要排在一个整轮后面。这些只读自己 store 的状态（各自无锁只读安全），已移出全局锁。用户的原话：“API 请求是阻塞的，而界面功能是异步的”——读不该等写。
  - **全局配置去锁只监听**：`ProviderStore` / `SettingsStore` 新增 `reload_if_changed()`（500ms stat 节流，对比 mtime+size），`list()`/`get()`/`get_value()` 先调它。两个实例改设置不再互相看不见，也不再需要跨进程锁；写仍是 `write_atomic`（pid+序号临时名 + rename）的 last-writer-wins。
  - **验证**：541 用例 4760 检查全过。新增 `usage_last_prompt_tokens_is_cached`（含“失败行不清水位”）、`provider_store_reloads_other_instance_edits`（A 改名，B 读到）。
  - **未验证**：五实例真实并发未复测；没有 GUI 手动验证。`config.json` 的写仍是 last-writer-wins，两个实例同时改**不同**键会丢一个——要彻底解决需要读-改-写版本号，是独立一轮。

<181>(FIX): 旧气泡分支报“无轮次 id” + thinking/thoughts 重复 + turn 存储版本化 + stop_reason 中断原因。
  - **旧气泡没有 turnId**：`append_turn` 才给 turn 盖 `turnId`，所以**旧会话里所有历史轮次都没有 id**，点旧气泡的 分支/回滚/忘记 必然报“没有可用的轮次 id”（用户点的正是之前的气泡）。`session_turns` 现在为缺 id 的 turn 合一个 `t_legacy_<绝对下标>`：稳定（同一轮每次都一样）、不重写文件、新轮仍用真 `t_xxxxxx`。
  - **uid 两套编号空间重叠（vdom 缓存的真因）**：已加载 turn 的 uid = 它在存储数组里的**绝对下标**；而乐观/流式消息用 `history_total + messages.size()`——**另一个编号空间**。磁盘 3 轮 + 屏幕 2 条时，下一条 live 消息拿到 uid 5，正好也是第 5 个存储 turn 的 uid；`msg_nodes_` 以 `(sid, uid)` 为键，于是新气泡直接拿到那一轮的缓存 VNode（渲染出别人的文字，分支按钮带着别人的 id 或没有 id）。新增 `next_live_uid_`（从 1e9 起、单调），与存储下标永不重叠；`history_total` 回归纯计数，不再当 id 基数（`+= 1` / `-= dropped` 全部移除）。
  - **thinking 与 thoughts 重复**：写入侧同时写 `thinking`（provider 返回的整块）和 `thoughts`（同一段思考按轮切分），读取侧两者都读，渲染在 `thoughts` 为空时回退到 `thinking`，于是同一段思考显示两遍。现在**只写一份**（有分段就写 `thoughts`，否则写 `thinking`），读取侧 `if (!m.thoughts.empty()) m.thinking.clear();` 兼容旧会话。
  - **turn 存储版本化（向后兼容）**：会话 meta 加 `schemaVersion: 2`；每个新 turn 加 `v: 2`；新增有序 `blocks` 数组（`kind: thinking|interim|tool` + `after`），把“按 after 重建顺序”变成“直接声明顺序”，以后加新块类型不必再加平行数组。旧会话没有这两个字段 → 读作 v1，按原样加载，**不重写任何旧文件**。
  - **stop_reason 中断原因**：provider 的 `finish_reason` / `stop_reason` 之前**完全没有解析**，中转站中途断流和模型正常结束无法区分。现在 OpenAI 流式/非流式、Anthropic 流式/非流式四处都解析到 `ChatResponse::stop_reason` → `ModelCallResult` → turn 的 `stopReason` → `turn.done` 事件。UI 在气泡下方渲染 `turn-stop` 信息条（“回答被截断（达到输出长度上限）”等），**不是**红色错误条；`stop`/`end_turn` 等正常结束不显示。消息菜单新增 `retry`：找到这条回答对应的用户问题**重新发送**，旧（截断的）轮次留在历史里作为记录，UI 不写任何东西。
  - **验证**：547 用例 4789 检查全过。新增 `provider_client_records_stop_reason`（OpenAI + Anthropic）、`session_and_turn_carry_schema_version`、`uiapp_live_uid_never_collides_with_stored_index`、`uiapp_reasoning_is_not_rendered_twice`、`uiapp_stop_reason_is_informational_not_an_error`、`uiapp_normal_stop_reason_is_silent`。
  - **过程中自己引入并修掉的 bug**：`ensure_turn_message` 被误删 `m.push_back(a);` → 返回空 vector 的 `back()`，`uiapp_background_session_events_are_isolated` SEGV；`turn_to_message` 末尾重复 `return m;` 让清理代码变死代码；`provider_client.cpp` 的 Anthropic 非流式分支误删 `Json u = ...` 导致 `u` 未声明。

<182>(FIX): 并行子代理真并行 + 客户端不再自己截断 + 服务端截断自动续跑 + 子代理侧边栏复用主会话渲染 + hover 停住进度条。
  - **并行子代理变串行（根因）**：`run_tool_group` 是**严格顺序**的 for 循环，而 `complete_step` 强制 `wait=true`。模型在一轮里发出 4 个独立步骤时，步骤 2 要等步骤 1 的整个子代理跑完才**开始**，所以 N 步的成本是 sum(step) 而不是 max(step)。这不是队列问题，是执行模型问题。
    修法：`run_tool_group` 增加**并行预派**（pre-pass）。当一组里有多于一个调用时，先把所有**阻塞型**委派（`complete_step` / `subagent_spawn(wait:true)`）以 `wait=false` 全部 spawn 出来，按 `callId -> subagentId` 记在 `prespawned`；随后仍按原顺序执行，执行到这些调用时把 `prespawnedId` 传给工具层，工具层**不再 spawn**、只等待已有的那个。其它工具保持严格顺序（写必须跟在产出它的读之后）。`AgentHost` 新增 `subagent_op(op="waitMany")` 供批量等待。
  - **客户端自己截断（用户明确反对）**：`ChatRequest::max_tokens` 默认 4096 并且**无条件发给服务端**，所以每个长回答都被自己的请求截断——"回答被截断（达到输出长度上限）"是客户端造成的。
    修法：新增 `limit_output_tokens` 开关，**默认 false = 根本不发这个字段**，由服务端用模型自己的默认值。唯一需要上限的是连接测试（`req.limit_output_tokens = true; req.max_tokens = 8`）。Anthropic 的 `max_tokens` 是必填字段，无上限时发 64000（API 允许的最大值），让模型自己停；thinking 预算的钳制也改为只在 `limit_output_tokens` 时生效。
  - **服务端截断不续跑**：`stop_reason` 是 `length`/`max_tokens` 时只显示一条信息，回答仍然是断的。
    修法：`run_loop_impl` 在首次调用后检查 `stop_reason_is_truncation()`，命中就**在同一轮内**把已产出的文本作为 assistant 消息压回上下文，追加一条"从断点继续、不要复述"的 user 指令再请求，最多 3 次；文本/思考/tool_calls/usage 累加。中止或外部取消时立即停止。
  - **子代理侧边栏与主会话不一致**：子代理页自己手搓了一套行（role 标签 + `<pre>` + 平铺的 tool_block），和主会话的渲染是两套代码。
    修法：把存储的每条 transcript 条目构造成 `comp::ChatMsg` 后交给 `comp::chat_message`，于是气泡、工作日志折叠、思考块、markdown、工具行全部与主会话同一套；子代理用不到的 `fork`/`rollback`/右键菜单传 null。`SubagentDetail::tools_open` 默认改为 **true**（这个页面存在的意义就是审计过程，默认折叠反而看不到工具）。
  - **hover 停住运行中工具的滚动进度条**：`.tb-body` 的滚动条 thumb 原本是 `transparent`、只在 `:hover` 变可见。指针进入时 8px 的滚动条**突然占位**，`white-space: pre` 的正文重新折行、`scrollTop` 被钳制，自动跟随就停了。
    修法：`scrollbar-gutter: stable` 始终预留槽位，thumb 常态用 `--border`（暗但可见）、hover 只**换颜色**。布局在两个状态下完全相同，滚动位置不再被改变。
  - **验证**：549 用例 4802 检查全过。新增 `loop_parallel_subagents_overlap`（断言顺序是 spawn×3 再 wait×3，而不是交替的 spawn/wait）。
  - **过程中自己引入并修掉的 bug**：`agent_loop.cpp` 用了 `std::map` 但没 `#include <map>`；子代理页改造时残留 `row_h` 引用导致编译失败；`loop_parallel_subagents_overlap` 的断言一开始写成 `order.size()==3`（漏算执行阶段的 wait）。
  - **未验证**：没有 GUI 手动验证。并行预派只覆盖 `complete_step` / `subagent_spawn(wait:true)`，其它工具仍是严格顺序；`subagent_op(waitMany)` 已实现但当前没有调用方（预派路径用的是逐个等待）。

<183>(FIX): 并行写文件的全局锁 + todo 依赖图求解器 + 子代理页逐条展开 + 进会话的额度查询挪到 query lane。
  - **全局文件锁**：新增 `src/tools/file_lock.hpp/.cpp`（一个 `std::recursive_mutex`）。`write_file` / `edit_file` / `remove_file` / `file_regex` 四个写工具在入口处取锁，把「读-校验-写」变成原子操作；读工具不取锁。并行的子代理同时改同一个文件时不再丢编辑。
  - **提示词**：`agent_context.cpp` 中英各加一条「并行写文件会互相踩」：锁只保证一次一个写操作，跨调用的读-改-写仍不是原子的，所以并行步骤必须碰不同文件、改同一文件的步骤用 todo `deps` 串行；hash 不匹配=别人改过，重读再改。
  - **todo 依赖**：`TodoItem` 增加 `std::vector<int> deps`，`TodoStore::add(owner, task, deps)`，`to_json`/`restore` 往返保留；`todo_add` 工具接受 `deps` 数组。自依赖与重复依赖在 `add` 时丢掉。
  - **图求解器**：新增 `src/agent/todo_graph.hpp/.cpp` 的 `solve_todo_graph(items)`。虚拟 START 节点（id 0）：无依赖项挂 START，有依赖项挂它的**所有**依赖。输出 `nodes`/`order`（拓扑序）/`ready`（可立即开始）/`cycle`/`unknown_deps`。Kahn 算法，环和未知依赖都如实报告而不是死循环。
    - **过程中修掉的自己的 bug**：Kahn 入度把 START 的边也算了，导致所有无依赖项入度=1、队列为空、整图被误报成环。已改成只统计 i>=1 的节点出边。
  - **子代理页逐条展开**：`SubagentDetail` 的单个 `tools_open` 布尔换成 `std::map<size_t,bool> work_open`（每条 transcript 消息各自的折叠）+ `std::map<std::string,bool> tool_open`（每个工具行各自展开，key "msg:tool"）。默认折叠；展开一条不再影响别的。live 过程用哨兵 key `kLiveWorkKey`。
  - **进会话卡在额度查询**：`provider.balances`（逐个供应商网络探测，最长 5s）原来不在 query lane，进会话/切面板时会排在 turn 池后面。已加入 `is_query_method`，并把 query 池从 4 提到 8 个 worker（进会话会同时发 info+turns+terminals+todos+balances）。
  - **验证**：556 用例 4837 检查全过。新增 6 个求解器/store 测试（无依赖挂 START、有依赖挂所有依赖、环、未知依赖、deps JSON 往返、自/重复依赖丢弃）和 2 个 UI 测试（子代理折叠默认收起且逐条独立）。
  - **未验证**：没有 GUI 手动验证。

<184>(FEAT): emit_steps 并行发射 + subagent_waitall + 子代理引导真的送达 + 嵌套关系。
  - **`emit_steps` 工具**：入参是 `{todoId: [依赖 id...]}`（和 todo 的 `deps` 同一写法）。宿主用 `solve_todo_graph` 求解，然后**按波次**发射：一波里所有依赖已完成的 todo 同时 `subagent_spawn`（kind=`research`，普通子代理，全工具集），等这一波全部结束再发下一波——这就是 DAG 允许的最大并行度。只发射 `deps` 里出现过的 id，所以运行中新增的 todo 不会被发射（图是稳定的）。`complete_step` 仍是特殊的那个（表现像主代理、内联显示），`emit_steps` 是普通子代理。
  - **`subagent_waitall`**：等本会话所有仍在跑的子代理。`emit_steps` 内部自动等待；用户引导到达时等待**被打断**（返回 `interrupted:true` + 提示），模型处理完引导后调 `subagent_waitall` 继续等，而不是自己动手做那些步骤。
  - **子代理引导从来没被消费（真 bug）**：`subagent_steer` 往 `SubagentManager` 的 per-id 队列里 push，唯一读者是 `drain_steering(id)`，而**没有任何地方调用它**——`run_subagent` 建 loop 时没接 `drain_steering`。所以发给运行中子代理的引导（UI、主代理、兄弟代理）永远躺在队列里。现在子代理 loop 接上了同一个 hook。
  - **引导带说话人前缀**：`Main Agent:` / `Subagent #N:` / `User:` / `SYSTEM:`。`subagent_steer` 新增 `from` 参数（`""`=用户、`main`、`system`、`sub:<id>`=兄弟代理），编号取自 `sub_<n>` 的 n（会话内唯一，没有跨会话设计）。
  - **terminal_spawn 的结束提示发给对应代理**：`on_terminal_exit` 原来无条件 `wakes_.schedule(sid, ...)`，而 `sid` 是终端注册表的 owner——子代理跑的后台命令 owner 是**子代理 id**。现在先查 `subagents_.find(sid)`：命中且仍在跑 → 直接 `steer` 那个子代理（"SYSTEM: 后台终端 X 已退出…"），否则才走主会话的 wake。
  - **嵌套关系**：`list_for_sid` 原来是 `parent_sid == sid` 平铺过滤，**嵌套子代理（parent 是另一个子代理）全部丢失**。改成沿 parent 链遍历返回所有后代；`to_json` 增加 `parentId`，`subagent.started` 带 `parentId`/`depth`；侧栏卡片按 `depth` 缩进（`margin-left: (depth-1)*14px`），像嵌套列表。
  - **提示词**：中英各加一条「要并行就用 emit_steps」，说明 deps 写法、与 complete_step 的分工、发射期间不要改 todo、等待被打断后调 subagent_waitall。
  - **验证**：559 用例 4862 检查全过。新增 `addon2_emit_steps_rejects_a_cycle`、`addon2_emit_steps_launches_in_waves`（1、2 独立同波，3 等两者）、`addon2_emit_steps_and_waitall_are_registered`。
  - **未验证**：没有 GUI 手动验证；emit_steps 的波次发射只用求解器单测覆盖，没有跑真实模型。

<185>(FIX): 模型列表要等“极为夸张的延迟”的真根因——网络请求握着全局锁。
  - **根因**：`provider.listModels` / `provider.testConnection` 不在 `UiApi::call` 的免锁名单里，于是整个 `fetch_models()`（真实 HTTP，**15s 超时**）都在 FsApi 的全局 `recursive_mutex` 里跑。一个连不上的供应商会让**进程内所有调用**（session.info / session.turns / 模型选择器）排在它后面。上一轮加的 query lane 只解决了“worker 被 turn 占住”，没解决这把锁。
  - **修法**：两个方法自己只在**短的 store 读写**上取锁（`providers_->get` / `model_table_->set_api_models` / `settings_->set_global`），网络往返完全在锁外；同时把它们加入 `UiApi::call` 的免锁名单。
  - **第三条 lane（NETWORK）**：`provider.balances`（逐个供应商探测，每个最长 5s）和 `provider.listModels`/`testConnection` 从 query lane 拆出，走新的 `is_net_method` + `enqueue_net`/`net_main`（`kMaxNetWorkers = 2`）。原来它们和纯内存读共用一个池，供应商一多就把 query worker 占满，模型选择器只能排在探测后面。三条 lane 现在互不重叠，有测试守着。
  - **`ModelTable` 内部锁**：这是上面改动**新引入**的竞态，必须一起修。`model.allEnabled`/`model.list` 本来就在全局锁外跑（否则 turn 会卡住选择器），而 net lane 现在真的并发跑 `fetch_models` + `set_api_models`。`set_api_models` 是 `vector::push_back`，`list_models` 读同一个 vector —— 这是 std::vector 上的数据竞争，即堆破坏，不只是列表过期。给 `ModelTable` 加 `std::recursive_mutex`（每个访问器取锁；`fetch_models` 的 HTTP 部分不取锁）。递归是因为访问器互相调用 helper。
  - **顺带修掉的编译错误**：`src/main.cpp` 有一行重复的 `bool local_allowed) {`（`fs_tests` 不编译它，所以之前一直没暴露）；`src/tools/file_tools.cpp` 的 `edit_file` 描述丢了 `def.description =`，留下悬空字符串字面量。
  - **验证**：564 用例 4894 检查全过（注意：真正的产物在 `build/mingw/x86_64/release/fs_tests.exe`，`build/windows/...` 是 11 月的旧 exe，跑它只会得到过期的 520 用例）。新增 `native_backend_network_probes_have_their_own_lane`（三条 lane 互不重叠）、`model_table_survives_concurrent_reads_and_writes`（写线程 + 读线程并发，无锁会崩）。
  - **未验证**：没有 GUI 手动验证；没有在真实“连不上的供应商”下测过延迟改善。

<186>(FIX): 无人值守下的重试 —— 预算按时间而非次数 + 瞬态错误真的会重试 + 中途断流续写。
  - **`unattended_max_retries` 是死代码**：`call()` 按 `unattended` 选了 8 次预算，但 `should_retry()` 内部又按 `policy_.max_retries`(3) 截断。`should_retry` 不再管次数（次数由 `call` 决定，两种模式不同），并恢复 `max_retries` 的“重试次数”语义（3 = 1 首发 + 3 重试 = 4 次调用）。
  - **最常发生的网络失败从不重试**：`kNoRetry` 里写着 `could not establish connection` / `connection refused` / `network is unreachable` —— 这些正是 httplib 对“中转站重启/负载均衡换机/链路闪断”的报告，是瞬态的。现在只排除真正确定性的失败（余额/额度、DNS 解析不了、TLS 证书），传输失败默认重试，由次数 + 总时间预算兜住。
  - **中途断流 = 整轮失败**：中转站在回答中途掉线时屏幕已有半截文本，重放会重复，所以以前直接报错 —— 但报错会结束本轮，自动模式下还结束整个运行。现在把半截回答作为可续写的 `stop_reason="interrupted"` 交回 loop，走服务端截断同一条续写路径。带 `tool_calls` 的断流不能这样续（参数是半截 JSON），仍然失败。
  - **新增**：`retry_budget_ms`（总时间预算，0=不限）、`max_backoff_ms`（单次上限）、`jitter_ms`（多会话同时失败时错开）、`sleep_fn`（测试注入，预算按时间算，测试只能靠推进假时钟覆盖）、`ChatRequest::unattended` 一路传到 provider。
  - **验证**：574 用例 4933 检查全过。新增 9 个测试覆盖无人值守预算、有人值守次数、瞬态 vs 终态分类、中途断流续写/不可续写、无可见输出时重试、时间预算上限、退避可取消。并逐个把修复回退验证过测试确实会红（回退次数上限 → 2 个红；回退错误分类 → 4 个红）。

<187>(REFACTOR): 去掉 `UiApi::call` 的全局锁 + 免锁白名单 —— 每个管理器自己保护自己的状态。
  - **根因**：`UiApi::call` 默认对每个路由取 `FsApi::mu_`（一个 recursive_mutex），再列一个 40 多项的“免锁名单”豁免长阻塞路由。白名单是这个设计的症状：锁保护的是**整个 FsApi**，而不是它真正保护的共享状态。用户原话：“给锁单独开白名单是愚蠢的行为”。
  - **每个管理器自带锁**（细粒度，保护自己的可变状态）：
    - `SessionManager`：新增 `mutable std::recursive_mutex mu_`，34 个公开方法入口加锁（`sid_pid_`、`upgrade_tokens_` + 全部文件读写）。
    - `SettingsStore`：新增 `mu_`，get/set/load/reload/dump 等 13 处加锁（`global_doc_`/`project_doc_` 的 Json + 文件状态）。
    - `ProviderStore`：新增 `mu_`，list/get/upsert/remove/save 加锁。
    - `ProjectManager` + `ProjectRegistry`：各新增 `mu_`（`ProjectManager::registry()` 直接暴露 registry，`SessionManager`/`FsApi` 会绕过它调）。
    - `UsageStore`：新增 `mu_`（现有 `cache_mu_` 只保护缓存，不够）；锁顺序固定 `mu_` → `cache_mu_`。
    - `TerminalManager`、`ModelTable`、`AgentHost` 本来就各有自己的锁。
  - **`FsApi::mu_` 收窄**：删掉 14 处多余的 `mu_`（只转调管理器的路由）；新增 `project_settings_mu_` 保护 `store_for` 的懒构建（**没有复用 `mu_`**：`deps.setting` 会在 `AgentHost` 持锁时被回调，复用会形成反向锁序）。`FsApi::mutex()` 访问器和 `mu_` 成员最终删除（无调用方）。
  - **`UiApi::call` 不再取任何锁**：删掉整个 `if (method == "..." || ...)` 白名单和末尾的 `lock_guard`，改为直接 `return it->second(args);`。注释改为“每个路由自己负责同步”。
  - **锁顺序**：`FsApi::mu_` → 管理器锁 → `ProjectRegistry`/`SettingsStore`，单向，无反向调用（已核实）。
  - **验证**：577 用例 4953 检查全过。新增 3 个并发测试：`uiapi_routes_run_concurrently_without_a_global_lock`（4 读线程 + 1 写线程同时调 UI 路由）、`uiapi_concurrent_settings_writes_do_not_tear`、`settings_store_survives_concurrent_read_write`。
  - **未验证 / 局限**：并发测试只验证“多线程调用不崩溃、数据最终可读”，**不能证明锁是必要的** —— 我试过两次去掉 `SettingsStore` 的锁，测试都没变红（`set_global` 每次写盘，磁盘 I/O 把竞争窗口压得极小）。没有 GUI 手动验证；没有在真实多会话并发下测过吞吐改善。

<188>(FEATURE/FIX): 工作偏好 + research_step + 侧栏/状态显示共 11 项
  - **删掉「步骤输出」**：complete_step 的 summary 是工具 RESULT，不是主代理说的话。它被同时写进 live 路径（subagent.done）和重进路径（turn_to_message）的 `notices`，所以一份报告显示两遍、且读起来像主代理说的。两处都删；内容仍可从工具行（带 subagent id）和子代理记录打开。
  - **research_step 工具**：写 todo 之前的只读调研委派（kind=local-research, wait=true），结果回主代理，由主代理写 plan/todo。schema 里没有 todoId/step —— 它不能当步用。手动模式从工具列表移除（build_context 按 permission=="approve" 过滤）。
  - **系统提示词**：中英各加两条 —— 三个派活工具的分工（research_step 建清单之前 / complete_step 建清单之后 / emit_steps 多项独立时），以及反模式「别把 research 当成 complete_step 用」。其他会话是概率性调用，规范必须写在提示词里。
  - **工作偏好 popup**：输入框模式按钮后面，两个轴（delegation: none/step/parallel，默认 step；cadence: report/long，默认 report），手动模式不显示，带图标，按钮标签显示当前 delegation。设置键 work.delegation / work.cadence。
  - **上下文仅追加**：改偏好不重建 system prompt（会丢 prompt 缓存、改写模型已推理的规则）。AgentHost::note_work_pref 记一条「改变成为 xxx」，AgentLoop 的 runtime block 带一次就清；下一次压缩后由 build_system 里的当前值接管。**测试发现的缺口**：work_delegation 为空时四个分支都不匹配，默认偏好根本不会进提示词 —— 中英两处都补了空值归一。
  - **侧栏移除触发式入口**：子代理记录/预览/操作/调用/工作流从「+」选择器移除（它们自己会弹出来，列进选择器等于让人手动添加本来就会自动出现的东西）。
  - **下一轮备注**：自动模式下给下一轮的输入，提交后清空。走 session.nextNote → AgentLoop::set_next_round_note，下一轮 auto.next 消费（替换通用 nudge 正文，保留 SYSTEM 框架）。UI 里以 system 消息显示「下一轮备注（自动触发）」——不是用户气泡。用自己的 CSS 类，不借 interrupt-bar（否则空闲会话看起来像中断了）。
  - **标题栏抢焦点**：begin_move 的 SetCapture 把键盘焦点从 WebView 子窗口拉走，输入框失焦。按下前记录 GetFocus()==child，松开/取消时 SetFocus 还回去。
  - **实时 UI 与重进不一致**：auto.next 以前写进当前轮的 notices（工作日志，默认折叠），而 turn_to_message 把存储的自动轮渲染成独立 system 分隔条 —— 同一轮实时看是隐藏日志行、重进看是分隔条。现在两条路径产出同一种消息。
  - **输入过长折叠**：超过 10 行加 long-input 类（滚动 + 底部强调线 + 10 行 max-height），10 行以内保持自然高度。
  - **状态显示不正确（明明在跑却显示已完成）**：live_session_row 里 interrupted/suspended 是粘性标志（下次发送才清），却无条件把 row.running 置 false —— 违反该函数自己的注释（live state 只能加信息，不能抹掉后端事实）。一次中断之后所有后续轮次都显示已完成。现在 row.running 为真时直接返回。
  - **打开文件夹**：panel_tabs 的「+」后面加文件夹按钮（reveal_active_project → project.reveal），不是选目录。
  - **并行上限 4 → 16**（UI 设置默认值和后端 build_context 默认值一起改，上限放到 32）。
  - **验证**：584 用例 5050 检查全过。新增 uiapp_sticky_interrupt_flag_does_not_hide_a_running_turn、uiapp_work_pref_hidden_in_manual_mode、uiapp_work_pref_popup_lists_both_axes、uiapp_next_round_note_is_auto_triggered、uiapp_long_input_is_marked_for_folding、main_context_carries_work_preferences、main_context_explains_the_three_delegation_tools；更新 uiapp_side_add_page_lists_kinds（触发式入口不在选择器里）、uiapp_panel_tabs_are_keyed（4 个 key：2 面板 + "+" + 文件夹）、uiapp_auto_round_reason_is_a_work_note（现在是 system 分隔条）、uiapp_stored_tool_rows_are_kept_and_windowed（步骤输出不在 notices）。
  - **未验证**：没有 GUI 手动验证。标题栏焦点恢复依赖 WebView2 子窗口是 GW_CHILD，多实例/多窗口场景未测。

<189>(ROOT CAUSE/FIX): 长任务断线 + 上下文仅追加审计
  - **长任务断线真根因**：`ProviderRuntime::call` 里 `emitted`（流式已输出过 token）为真时，`resumable` 要求 `tool_calls.empty()`。长任务几乎总在带 tool_calls 的轮次里断线，于是直接整轮失败、无人值守下整个 run 结束 —— 这就是"又是 network io error 导致长任务中断"。修法：断流时**丢弃不完整的 tool_calls**（只保留 name 非空且 arguments 可解析的调用），把已有文字作为可续写的 `stop_reason="interrupted"` 交回 loop，走服务端截断同一条续写路径。半截参数不可执行，但不该因此丢掉整轮。
  - **上下文仅追加审计**（用户要求"审计其他可能影响上下文的内容是否也是如此"）：`build_system` 里 5 类会变的内容全部移到 `build_runtime` —— permission / auto_mode / session_title / memory / work_delegation+work_cadence。它们每轮追加到最新 user 消息，系统前缀保持字节稳定，provider 的 prompt 缓存不会因为用户中途切模式/改标题/改偏好而失效（代码里 git 状态早就因为同样原因在 runtime，这次把规则推广到全部可变项）。`RuntimeState` 新增对应字段，`collect_runtime` 从 `loop->context()` 和 `session_ctx_[sid]` 填充（不在持锁路径上重读会话文件/设置）。
  - **新增测试**：`system_prefix_is_stable_across_session_changes`（不同 permission/auto_mode/title/work_* 下 `build_system` 输出字节相等，`build_runtime` 不同）；`provider_midstream_drop_with_tool_calls_is_resumable`（原 `..._is_not_resumable` 断言的行为已被推翻：现在断言文字保留、半截调用被丢弃、stop_reason=interrupted、不重放）。
  - **提示词英文同步**：用户重写了中文准则（Agnet工作准则 / 核心概念 round-step-todo-plan / 以 plan 驱动轮次 / 三个派活工具的简洁版），英文段同步成同一结构。旧断言 `more than one tool call`、`Do not use research as a step` 改为新锚点。
  - **验证**：585 用例 5072 检查全过。
  - **未验证**：没有真实中转站断线复现。另外子代理报告 `agent_context.cpp` 期间被另一个进程（用户的编辑）反复改写，它"恢复"过一段工作流段落——我把那句注释改成中性的，保留与否由用户决定，没有替用户做取舍。

<190>(FIX): 标题栏双击分支丢失 `if (dbl) {`，整个 wndproc 编译不过
  - **现象**：用户贴的构建错误 `ui_dom_webview.cpp:1243: expected unqualified-id before 'if'`，随后 1248/1267/1270 连锁报错、`kResizeInitJs` 找不到（报错把后面的函数体吞进了上一个函数）。
  - **根因**：`WM_LBUTTONUP` 分支里 `const bool dbl = g_title_dblclick;` 之后直接跟 `g_suppress_toggle_until = ...`，`if (dbl) {` 这一行在上一批编辑中丢了；末尾的 `} else if (...)` 因此多出一个右括号，把 `frameless_wndproc` 提前闭合，后面所有 `if (msg == ...)` 都成了文件作用域的非法语句。`git show HEAD` 确认坏代码已经进了提交（工作区与 HEAD 一致），不是本地未保存状态。
  - **修法**：补回 `if (dbl) {`。双击路径（`g_suppress_toggle_until` + `WM_NCLBUTTONDBLCLK`）和单击 debug 分支恢复成互斥的两支。
  - **验证**：`xmake build -r flashsight-web` 链接成功（`flashsight-web.exe`，71.9s）；`xmake build fs_tests` + 跑 `build/mingw/x86_64/release/fs_tests.exe` → 585 用例 5072 检查 0 失败。
  - **教训**：上一批的“全量测试通过”不含 `flashsight-web` 目标 —— `fs_tests` 不编译 `ui_dom_webview.cpp`（它属于 `fs_ui_host_webview`），所以这个语法错误在测试里完全看不见。改 UI 层文件后必须同时构建 `flashsight-web`。

<191>(FIX): 提示词四条（调研≠完成 / parallel 补 complete_step / step 补 research / 委派工具索引 hint）
  - **「调研不等于完成」硬规则（中英各一条）**：`work_guidance` 里紧跟“写 todo 之前先 research_step”那一条。反复出现“调研完了”就收尾的报告，而 todo 一项没动 —— 所以写成硬规则：research_step 回来的是**情报不是交付物**，读完摘要必须写 todo 并用 complete_step / emit_steps 真正实现；用“已经调研过”“主会话读过文件了”收尾等于什么都没做。
  - **parallel 模式补 `complete_step`**（runtime block）：原文只说“互不依赖的用 emit_steps、每一步都用 emit_steps”，有依赖或改同一个文件必须串行的项没有出路，模型把它读成“parallel 模式不许用 complete_step”。现在写明这类项走 complete_step（或用 emit_steps 的依赖映射串行），并补上“先用 research_step 调研再建 todo”。
  - **step 模式补 `research_step`**：原文只有“逐项 complete_step”，第一项常常是照猜写的。现在写明先 research_step 调研需求（只读，结论回给自己）再逐项 complete_step。
  - **委派工具索引 hint**：`tool_hint_zh/en` 补 `research_step` / `complete_step` / `emit_steps` / `subagent_spawn` 四条。此前这四个都落到“description 首句”，首句全是“在子代理里跑…”，索引里四条读起来一样，而索引是唯一说 WHEN 用它的地方。hint 分别强调：写 todo 前的只读调研且不代表做完 / 逐项实现一个清单项（阻塞回摘要）/ 按依赖图并行发射 / 原始预置（逃生口，优先用前三个）。
  - **验证**：601 用例 5168 检查全过。新增 `context_tool_index_describes_the_delegation_tools`（中英 hint 都在、`in.tools` 里没有的工具不出现在索引）；`main_context_carries_work_preferences` 增补 parallel 含 complete_step/research_step、step 含 research_step；`main_context_explains_the_three_delegation_tools` 增补中英“调研不等于完成”锚点。
  - **未验证**：没有真实模型调用来确认这几条改写后行为真的变了（提示词效果只能靠使用中观察）。另：测试里“disabled 工具不出现在索引”不能用 `disabled_tools` 断言 —— 索引只遍历 `in.tools`，禁用是宿主从 tools 列表里移除后才生效的；断言改成“不在 in.tools 里”后通过。
