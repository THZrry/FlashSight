# FlashSight: 让编码真正变成闪电

> 愿世界上没有优化的垃圾到切换会话都能卡掉几分钟的Agent工具

FlashSight目标是打造一款真正能放开手脚使用的Agent，不用担心过长的会话或者随便切换一下就卡死。

同时，`FlashSight` 还是 [WhaleUI](https://github.com/ProjectWhale/WhaleUI) 的试点项目，旨在使用实战项目为UI库Debug。

> [!WARNING]
> 本项目为Vibe Coding项目，大部分代码由DeepSeek V4.1Flash编写。早期还包括GLM 5.3 Flash和Muse Spark 1.3。尽管我已经多轮优化+大量测试，仍然不能为生产级项目的稳定性作保证，因此请谨慎使用！

> [!TIP]
> 用AI写让AI写代码的项目，很合理吧~

## 机制

本项目初衷是做一个快的Agent，但瞄准当时Agent工具的痛点，本项目有以下机制：

- **断连重启**：现在的中转站稳定性远强于2026年10月我使用的那些。但当时断连是很常见的事。因此当Plan和Todo没有完成时，会自动启动下一轮。
- **完善的轮次驱动机制**：由上一条延申，轮由todo驱动，而plan规划每一轮
- **并行高效完成任务**：有了todo，就能取得它们的依赖关系并准确发射子代理

而主会话现在更多作为调度，这样上下文的增长会放缓，有利于省钱。

## 如何做到高性能
> 现在大部分Agent的界面是用Electron和ReactJS做的，两个性能猛兽放在一起，想不卡都难

FlashSight为了高性能和适应不支持JS的`WhaleUI`，实现了一套C++的响应式前端框架（虽然实现估计还是类React+Vue形式）通过wasm或原生（WhaleUI）调用。

## 兼容性警告

目前项目自用，仅测试了 `Windows x64` 和 `ArchLinux aarch64` 的 `Webview` 和 `Web` 目标。由于我不使用Skills和MCP，不能保证能很好的兼容。

`WhaleUI` 目标作为原生渲染的桌面客户端暂不受支持，效果暂时不达标，无法作为正常应用使用。

当你使用遇到问题，欢迎提交 Issue。

项目以MIT协议开源。
