# Web / Webview / WhaleUI 三个版本

> 状态：**已实现并编译通过**（2026-10-20）。Web 与 Webview 已进 CI；WhaleUI 仍只在本地构建。

## 1. 三个构建变体

UI 层（`ui_app.cpp` / `ui_vdom.cpp` / `ui_components.cpp`）完全共享，只有最底层的
`IDom` 实现不同：

| 变体 | 命令 | DOM 后端 | 窗口 |
|---|---|---|---|
| **Web**（默认） | `xmake f --variant=web` | `WasmDom`（emscripten/val） | 用户浏览器标签页 |
| **Webview** | `xmake f --variant=webview` | `WebViewDom`（webview + 注入 JS） | 原生窗口（WebView2 / WebKitGTK / WKWebView） |
| **WhaleUI** | `xmake f --variant=whaleui` | `WhaleDom`（WhaleUI C DOM） | WhaleUI 自绘窗口 |

三个变体共用一个输出目录，**可执行文件名带变体**
（`flashsight-web` / `flashsight-webview` / `flashsight-whaleui`），所以先编
一个再编另一个不会互相覆盖。`--variant` 是单值选项，不可能出现"两个开关同时
为真"的矛盾（以前 `--whaleui=y` 不会清掉 `--webview`，于是选了 WhaleUI 却
出来 Web 包）。

变体宏只加在 `fs_ui_host`（两个后端文件）和 `flashsight`（`main.cpp`）上，
`fs_ui` 本身没有变体宏，所以切变体只重编三个文件、再链接。

**显示方式由编译期决定**：Web 版就是浏览器，Webview / WhaleUI 版就是原生窗口，
启动时必定按这个方式显示，没有运行时开关去换一个。

**三者是并列的访问方式，不是叠加的**：只有 **Web 版**启动内嵌 HTTP 服务（`ui_server.cpp`），
因为那里服务就是 UI。Webview / WhaleUI 版有原生窗口，**不启动服务** —— 起一个没人
需要的服务器只会造成"两个界面、两个端口"的困惑：

```
Web 版:      UI server: http://127.0.0.1:18925/        (默认，仅本机)
             UI server: http://127.0.0.1:18925/ (password required remotely)
Webview 版:  UI: webview (native window)               (无服务)
WhaleUI 版:  UI: WhaleUI (native window)               (无服务)
```

## 1.1 远程访问（设置-权限-Web 服务，仅 Web 版）

| 设置键 | 默认 | 含义 |
|---|---|---|
| `server.host` | `127.0.0.1` | 监听地址。`0.0.0.0` = 局域网/远程可达 |
| `server.port` | `0` | 0 = 系统分配空闲端口；>0 = 固定端口 |
| `server.password` | `""` | 非空时远程连接需要密码 |

改动**实时生效**：`settings.set` 收到这三个键就重新绑定监听器，不用重启进程。
实现要点（都是踩过的坑）：

- **端口默认保持不变**：`server.port = 0` 表示"启动时自动选"，不是"每次重绑都重新
  随机"。以前只改密码或监听地址也会换到一个全新端口，因为重绑走了 `port = 0` 那条
  路。现在只有用户明确写了不同的端口才换。
- httplib 的 `Server` 不能在 listen 之后换绑定地址，只能换一个新实例。
- **先绑定新端口，再关旧监听**：反过来的顺序会留下一段"没有任何监听"的窗口，那期间
  的请求（包括页面自己的轮询）都会失败。先绑成功也顺带证明了新端口确实可用；绑不上
  就保留原监听并把错误显示在设置页。
- **重启不能在被服务的那条请求线程上做**：`stop()` 要 join 监听线程，而监听线程
  退出时又会 join 线程池，当前请求本身就在池里 → 死锁（浏览器看到的是请求挂住）。
- **但也不能每次调用都起一个 detached 线程**（这是曾经的闪退根因）：连续两次设置
  （先切地址、再改端口）会让两个 helper 同时进 `stop()`；第二次 `join()` 一个已经
  join 过的 `std::thread` 会抛 `std::system_error`，detached 线程里无人捕获 →
  `std::terminate`，进程无任何输出直接消失。现在只有**一个常驻 rebind worker**：
  `restart()` 把最新目标写进槽位并 `notify`，worker 串行执行并合并突发请求（表单
  语义：最后一次生效）。worker 在 `~UiServer` 里置 quit 并 join。
- **`stop()` 必须先关掉正在进行的 SSE**：页面常挂一条 `/api/stream`，它的 chunked
  处理器要一直跑（等下一个事件）才不会结束；它占着池里一个 worker，`stop()` 的
  join 就永远等不到它 → 重绑卡死、旧监听不释放。**停止标志必须按"代"隔离**：每次
  `start()` / 重绑都新建一个 `shared_ptr<atomic<bool>>`，SSE 处理器捕获自己那一代
  的 flag。用一个共享标志时，退役旧监听会顺带杀掉新监听的 SSE。keep-alive 等待
  0.5s，保证 `stop()` 最坏只等半秒。**这是"改端口没反应 / 0.0.0.0 没有服务"的最后
  一层根因**——HTTP 层不挂 SSE 单独测时重绑全都正常。
- **新监听先 accept，再退役旧监听**：换入新实例 → 起 `listen_after_bind` → 等
  `is_running()` → 才给旧实例置 stop 并 join。反过来的顺序会留下空窗，旧页面探测
  新端口失败就停在死地址上（"后面什么操作都做不了"）。端口变化时旧 socket 再多活
  1.2s，给页面完成探测 + `location.replace`。
- **listen 线程要按值捕获 `httplib::Server*`**，不能 `[this]{ impl_->svr->... }`：
  线程真正运行时读的是**当前**的 `impl_->svr`，重绑换过实例后就会去 listen 新实例，
  而它已经有自己的 listen 线程了。
- **`--port` 要写回 `server.port`**：命令行端口原来只影响本次 `server.start()`，
  配置里还是旧值；之后任意一次改地址都会 `apply_server_settings()` 读配置，把端口
  悄悄搬回旧值——这就是"本地的也变了"。`apply_server_settings()` 在服务未运行时
  直接返回，避免启动前误触发重绑。
- `stop()` 会摘掉 FsApi 的事件监听器，重启前要重新注册，否则 UI 再也收不到事件。
- 所有路由 + 鉴权门的注册抽到 `configure(httplib::Server&)`，重绑时对新实例重放一遍。
- **端口/密码输入框在 Enter 或失焦时提交**，不是每敲一个字符。按字符提交会逐位重绑
  （"1" → "18" → "189"…），每次重绑都关掉还在传下一个按键的那条连接，最后一次可能
  落在没人指定的端口上——这正是"改端口好像没生效"的原因。失焦也提交是因为多数人改完
  就点别处。**非法值（非数字 / 超出 0-65535）直接拒绝并 toast**，绝不静默钳位：以前
  `p > 65535 → 65535` 会把一个笔误变成端口 65535 存进配置。
- 监听 `0.0.0.0` 时设置页显示**真实局域网 IP**（`UiServer::lan_ip()`：开一个未连接的
  UDP socket connect 到 8.8.8.8，再 `getsockname` 读本端地址；跨平台、自动跳过
  down/虚拟网卡），而不是没法照抄的 `<本机 IP>` 占位符。
- **换端口时页面自动跳转**：重绑前通过 SSE 推 `server.moved`（只带**端口**，URL 由
  页面用自己的 `location.hostname` 拼——发绝对地址会把远程客户端送到它自己的
  127.0.0.1）。页面收到后先用 `no-cors` 请求探测新端口，**通了才 `location.replace`**；
  立即跳会落在浏览器错误页（那时新监听还没起来）。探测约 6s 仍失败才显示"服务已更换
  端口"卡片。SSE 彻底断开（readyState=2）时也会提示，防止页面无声死掉。

**鉴权**：只约束远程来源。回环（`127.0.0.1` / `::1`）始终免密。

- `GET /api/auth` → `{required, authed}`：页面挂载前先问一次。
- `POST /api/login {password}` → `{token}`；密码错回 401。
- 之后所有 `/api/*` 请求带 `Authorization: Bearer <token>`。
- **页面外壳本身是公开的**（`/`、`style.css`、`fs_ui.js`/`.wasm`）：它不含任何数据，
  而且必须先加载出来才能显示密码框。数据全在 `/api/*` 下，那部分仍然受保护。
- 令牌只存内存，进程重启即失效（密码可能刚改过，旧的远程会话不该继续有效）。

**密码遮罩**是 `web/index.html` 里的纯 HTML/CSS/JS，不是 C++ UI 的一部分：它必须在
wasm 挂载**之前**就能拦住页面。`startApp()` 是唯一的启动入口——模块可能在遮罩期间
就加载完了，那时 `onRuntimeInitialized` 会跳过启动，密码通过后必须由 `startApp()`
补上，否则登录成功但界面空白。

**启动条件必须是 runtime 就绪，不是"导出函数存在"**：emscripten 在 `fs_ui.js`
解析时就把导出函数装成了转发 stub，wasm 实例化完成前它不是 undefined。此时调用
stub 会把 `wasmExports[name]`（实例化前是 undefined）写回 `Module[name]` 再抛错，
之后真正的 `onRuntimeInitialized` 看到导出函数没了直接返回——页面永久空白，连一个
`/api/call` 都不会发。`index.html` 现在把 `onRuntimeInitialized` 注册放在加载
`fs_ui.js` **之前**，并用 `__fsRuntimeReady` 而不是 `typeof Module._fs_ui_start`
判断；`window.load` 在慢引擎（Linux/aarch64）上先到正是全黑的直接原因。

**端口变化只由页面跟随**：`server.moved` 在 C++ 里只更新状态并刷新 `server.status`，
**不再** `dom_.navigate()`。给 `location.href` 赋一个和当前相同的 URL 会整页重载；
`--port N` 启动时如果先写设置再 attach 服务器，`restart()` 会把"从停止到启动"误判成
端口变化并发出一条 `server.moved(N)`，页面每次连上 SSE 都回放它，于是每秒重载一次。
现在：`--port` 的持久化在 `attach_server` 之前（没有 restart 回调就不会重绑）；
`UiServer::restart` 只在监听器**已经在运行**且端口真的变化时才发 moved；跟随动作由
`__fsServerMoved` 负责（先比较当前 URL，相同直接返回；不同则先探测新端口再
`location.replace`）。

## 1.2 无边框窗口（移除标题栏）

`设置-通用-常规-窗口` 里的 **移除标题栏**（`ui.removeTitlebar`）只在 **Webview 变体、
Windows / Linux** 上出现；浏览器（Web 变体）和 macOS 不显示这一项（macOS 的窗口装饰
不归应用管，按用户要求先不做）。支持平台的默认值是**开启**，只有用户写过 false 才关。

- **应用时机**：宿主在 `webview_create` 之后、第一次 `set_html` 之前读设置并去掉系统
  装饰（GTK：`gtk_window_set_decorated(FALSE)`；Win32：去掉 `WS_CAPTION`，换成
  `WS_POPUP | WS_THICKFRAME`）。UI 的第一次 render 通过 `IDom::window_caps()` 知道
  该不该画自己的标题栏；设置页切换时 `IDom::set_frameless()` 立即生效，下一次 render
  增删标题栏。
- **两种 chrome 布局**（按 `ui.tabs`）：
  - **顶栏模式**：标题栏和标签栏**融为一条 40px 的 `.topbar`**（就是原标签条的高度，
    不再额外加高——拖动空间由左侧拖动柄横向提供）：
    `[FlashSight 拖动柄 100px] [标签条（含 +、侧栏开关）] [最小化 最大化 关闭]`。
    标签条不再是单独一行，内容紧接 band 下方。
  - **左侧栏模式**：顶栏保持一条 36px 的 `.titlebar`（名称 + 右侧三个按钮），下面是
    nav-rail。
  常量：`kTopBarHeight=40`、`kDragHandleWidth=100`、`kTitleBarHeight=36`、
  `kTitleBarButtonsWidth=3*36`，C++ 与 `web/style.css` 的 `--topbar-h` /
  `--drag-handle-w` / `--titlebar-h` 必须一致。
- **拖动（Windows）**：WebView2 的内容在**子窗口**里，子窗口的 `WM_NCHITTEST` 返回
  `HTCLIENT`，顶层窗口收不到标题栏区域的 hit test（WebView2Feedback #446）。所以由页面
  自己命中拖动区：`mousedown` → `IDom::begin_window_move()` → 宿主
  `ReleaseCapture(); SendMessage(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, 0)`，移动与 caption
  双击最大化交给系统。只有拖动柄绑定了 mousedown，标签/按钮不受影响。
- **拖动（GTK / X11 + Wayland）**：宿主在 WebKit 控件上装 capture 阶段的
  `GtkGestureDrag`。手势不能假设“整个顶栏都能拖”（顶栏模式里有标签），所以 UI 通过
  `IDom::set_window_drag_region(x,y,w,h)` 报告**可拖矩形**：顶栏模式是左侧 100×40，
  左栏模式是整宽×36（`w <= 0` 表示除右侧按钮外全宽）；设置 chrome 从返回按钮之后
  （x=36）开始，到窗口按钮之前。命中后调
  `gdk_toplevel_begin_move()`（带手势事件的时间戳）。X11 下 GDK 走
  `_NET_WM_MOVERESIZE`，Wayland 下是 `xdg_toplevel.move` 这个 compositor hint。单击/双击
  不会被手势吃掉，双击由页面 `dblclick` 切最大化。
- **模态页不被 chrome 盖住**：设置/套餐是整窗 `modal-layer`。无边框时
  `.window[data-frameless="left"] > .modal-layer { top: var(--titlebar-h); }`、
  `.window[data-frameless="top"] > .modal-layer { top: var(--topbar-h); }`，否则打开的
  设置页会盖住窗口按钮（用户明确指出的问题）。
- **设置没有自己的头部栏**（无边框时）：打开设置后 chrome 取代标签条，变成
  `[← 返回][分区标题 拖动区][窗口按钮]`，设置页直接从设置导航/内容开始；返回箭头在
  拖动区之外（GTK 的命中区从 `kWindowButtonWidth` 开始），点击不会被当成拖窗口。浏览器 /
  有系统标题栏的窗口没有这条 chrome，设置页仍保留自己的头部行（返回 + 分区标题）。
  分区标题用左栏那个 label；文字本身不重要，只是沿用当前条目。
- **Wayland 最大化还原**：`gtk_window_unmaximize()` 之后 Wayland 合成器可能仍保持
  最大化时的尺寸；宿主在最大化前记住浮动尺寸，还原时在 Wayland 上
  `gtk_window_set_default_size(saved_w, saved_h)`（GTK 文档：Wayland 上对已显示的窗口
  有效，X11 反而无效），并在一次 idle 后再设一遍。**位置不自己保存**：Wayland 客户端
  没有设置窗口位置的能力（合成器拥有布局），X11/Windows 的 WM/系统本来就会在还原时
  同时恢复位置和尺寸；应用没有持久化窗口几何。
- **限制**：无边框后 X11 没有 WM 的缩放边框，边缘缩放交给 tiling WM / 合成器；浮动 WM
  下可能只能靠最大化/还原。macOS 不提供该设置。

## 2. 静态资源内嵌

三个变体都内嵌 `web/`（xmake 的 `pack_web_assets` 在 `fs_ui` 的 `before_build`
里生成 `build/gen/ui_assets_gen.hpp`）：

- **Web**：`ui_server.cpp` 从内嵌表里按 URL 路径取字节（含 `fs_ui.js` / `fs_ui.wasm`）。
- **Webview**：`ui_main_webview.cpp` 把 `style.css` + 两个图标 CSS 内联进
  `<style>`，字体 `fa-solid-900.woff2` 转成 `data:font/woff2;base64,...` 填进
  `@font-face`（因为 `webview_set_html` 用的是 `NavigateToString`，文档没有 base URL，
  相对路径无法解析）。
- **WhaleUI**：`ui_main_whale.cpp` 通过 WhaleUI 的 VFS 按相对路径读 `web/`，
  所以构建后会把 `web/` 拷到 exe 旁边。

**注意**：`pack_web_assets` 的**函数体必须内联在 `before_build` 回调里**。
xmake 只在 target hook 自己的函数体内暴露 `io`/`os`/`path`；调用脚本级的函数
会报 `attempt to call a nil value` 或 `attempt to index a nil value (local 'io_lib')`。
这个坑在改这段代码时很容易再踩一次。

## 3. WebViewDom 适配器

`src/ui/ui_dom_webview.cpp`，`#ifdef FS_UI_WEBVIEW`。

### 为什么不能复用 WasmDom

`WasmDom` 走 `emscripten/val.h`，只在 emscripten 模块内存在。桌面进程要跨引擎边界，
webview 只给两个原语：`webview_eval(w, js)`（无返回值）和
`webview_bind(w, name, fn, ud)`（把 C 回调暴露成 JS 函数）。

这决定了整个适配器的形态：

1. **节点 id 由 C++ 分配**。JS 侧把节点存进以该 id 为下标的表，所以没有任何调用
   需要返回值。
2. **读操作靠镜像**。`get_value()` / `is_focused()` / `scroll_top()` 必须立即返回，
   所以适配器维护一份镜像：我们自己写入时更新，用户改动时由 JS 通过
   `fs_ui_push` 回调更新（在事件处理器之前送达，所以处理器里读到的已是新值）。

### 通信格式

单向调用统一走 `globalThis.__fsDomCall(op, i, j, a, b)`（一个 switch）。
回调方向每个用途一个绑定（`fs_ui_fire` / `fs_ui_push` / `fs_ui_split` / ...）。

**关键**：webview 的绑定是**位置参数**的 JS 函数（内部
`params = [name].concat(arguments)`），所以 C 侧收到的是 JSON **数组**，
形如 `[hid, "value"]`。不能把数组当作单个参数传。

### 踩过的坑

| 现象 | 原因 |
|---|---|
| 窗口全黑，但事件绑定已建立 | `WebViewDom` 构造（`set_html` 之后、新文档尚未提交）就把节点 1 注册成 root，这次注册落在预导航文档里；真实文档里没有 root，所有 `append` 静默丢失（`bind` 仍会在游离节点上建立）。现在 glue 在 `DOMContentLoaded` 重新绑定 `#fs-root`，且 `N(1)` 每次从当前文档解析 root（`isConnected` 失效即重取），不再依赖那一次注册 |
| 节点计数正常但页面全黑 | 3 秒超时兜底把“时间”当成“就绪”：本机约 900KB 内联 shell 的 DOMContentLoaded 要 3s 以上，超时每次先到，UI 被建进预导航文档。现在 ticker 每 300ms 用 `webview_eval` 问页面 `readyState!=='loading' && __fsDom && #fs-root`，只有页面报告就绪才挂载；`on_page_ready` 也只接受带 `root=1` 的载荷（预导航文档的 DCL 会被忽略） |
| 窗口全黑，什么都不显示 | `webview_init()`（注册文档创建脚本）必须在**第一次 `set_html` 之前**调用，否则 glue 不会进入当前文档 |
| 页面能渲染但点击无反应 | 用 PowerShell 模拟点击时坐标算错（窗口实际 1600x1025，脚本按 1294 算）。程序内 `webview_eval` 触发 `.click()` 是正常的，可用 `FS_UI_WEBVIEW_DEBUG=1` 验证 |
| 点击后整页变空 | `insert_before` 没把 `ref` 传给 JS，导致 diff 重排时全部追加到末尾。现在 ref 走 `a` 槽位 |

### 诊断

`FS_UI_WEBVIEW_DEBUG=1` 会：
- 探测 glue 是否就位（`typeof __fsDomCall`）；
- 打印节点数/监听器数/标题按钮数；
- 程序化点击第一个标题按钮并回报结果；
- 之后每次事件都打印 `hid` 与 value。

## 4. webview 依赖

见 `doc-internal/thirdparty.md`：`3rdparty/webview`（0.12.0，MIT）+
`3rdparty/mswebview2`（WebView2 SDK 头文件）。

平台差异（`xmake.lua` 的 `webview_host` target）：

| 平台 | 编译期 | 运行期 |
|---|---|---|
| Windows | `3rdparty/mswebview2/include` + `compat-mingw`（补 `EventToken.h`），链 `shlwapi`（内置 loader 用 `PathFindFileNameW`） | WebView2 Runtime |
| macOS | `add_frameworks("WebKit")` + `dl`（`webview.cc` 是纯 C++ 走 `objc_msgSend`，不需要 .mm） | 系统自带 |
| Linux | `pkgconfig::gtk4` + `pkgconfig::webkitgtk-6.0`（webview 0.12 的 GTK4 分支由 `GTK_MAJOR_VERSION` 选择） | `libgtk-4-1` + `libwebkitgtk-6.0-4` |

pkg-config 的结果按 `links` / `linkdirs` / `includedirs` 结构化传给 xmake，不要手工
split 输出（会丢链接顺序，且路径含空格时会断）。

## 5. 发布包

`scripts/package.py` 出包，命名 `flashsight-<version>-<platform>-<variant>.zip|tar.gz`
（Windows 用 zip，其他用 tar.gz 以保留可执行位）。CI 见 `.github/workflows/build.yml`。

Windows 上按 PE 导入表决定要带哪些运行时 DLL：MinGW 链的是 `libstdc++-6.dll` +
`libgcc_s_seh-1.dll`，llvm-mingw 链的是 `libc++.dll` + `libunwind.dll`，写死一份
列表一定会漏。

## 6. 已知限制

- **WebView2 Runtime** 是运行期依赖（Win11 / 较新 Win10 自带）。
- **文件选择器**：`bind_file_picker` 目前只把文件名回传（`{"names":[...]}`），
  没有实现真正的字节上传。桌面版需要后续用平台对话框 + 直接读文件。
- **镜像读取**的时序边界：`get_value()` 在用户输入后、`input` 事件处理器内是准确的；
  但在 DOM 被脚本外部修改（本适配器之外）时不会同步。
- **桌面版没有远程访问**：Webview / WhaleUI 版不启动服务，所以它们不能被远程连接。
  这是"三种方式并列"的直接后果——需要远程就用 Web 版。
- **远程是明文 HTTP**：密码和令牌都不加密。局域网/内网可用，公网请走隧道
  （SSH 端口转发 / Tailscale 之类），不要在公网直接暴露端口。
- **密码设置向导**还没做；遮罩层已经就位，将来加向导（首次启动配置模型等）复用同一层。

## 7. 窗口关闭时的 use-after-free（`Chrome_WidgetWin_0` 崩溃）

用户看到过 `Failed to unregister class Chrome_WidgetWin_0. Error = 1411`。

根因不在 webview 库，在本进程：驱动器线程用 `webview_dispatch` 把 `UiApp::pump()` 投递到
UI 线程，**回调里捕获的是 `&ui`**。`webview_run()` 在窗口关闭后返回，但**队列里可能还有
已投递、尚未执行的任务**——它们随后在 `webview_destroy()` 期间（以及 `UiApp` 已经析构之后）
执行，于是访问了已销毁的对象；Chrome 注销窗口类正好撞在这个时间窗上，因此报的是
"unregister class"。

修法（`ui_main_webview.cpp`）：

1. 投递的任务改用一个 `PumpCtx{app, alive}`，`alive` 是 `shared_ptr<atomic<bool>>`，
   **按值**进入回调（按引用会是被捕获对象本身的 use-after-free）；
2. 关闭顺序固定：`running=false` → `ticker.join()` → `alive=false` → `ctx.app=nullptr`；
3. 回调先看 `alive`：已置假就直接返回，**不碰 `UiApp`**。

这条规则适用于任何"把任务投到别的线程 / 事件循环"的适配器：**跨线程投递的 lambda
不能捕获指向栈对象（或任何会先于队列被销毁的对象）的裸指针**。
