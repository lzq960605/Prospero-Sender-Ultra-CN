# Prospero Sender Ultra 中文修改版

基于 [Sloppysteaks / Prospero Sender Ultra](https://gitea.com/Sloppysteaks/Prospero-Sender-Ultra) 0.57 的非官方中文修改合集。

## 上游简介

Prospero Sender Ultra 是 Windows 与 PS5 之间的文件传输和存储管理工具。上游由 Windows 发送端和 PS5 接收端组成，支持多链路传输、文件浏览、流式安装和链路监测。具体要求与许可见 [上游源码快照](upstream-0.57/README.md)。

## 我们的修改

- **CN** 改进中文界面、双端链路显示、大文件分块调度及测速预热。
- **R3.1** 增加可选流量监测面板，使用独立本地地址和有线速率识别候选链路，取消绑定特定主机地址。
- **R3.2** 继续汉化安装及传输提示，补充相关自测。保留双网卡候选链路判断与监测脚本。
- **exit-diagnostics** 提供接收端画面关闭排查补丁与配置，用于隔离退出异常。无法保证退出安全。

## 最新发行版

[下载 R3.2 Windows 版](https://github.com/lzq960605/Prospero-Sender-Ultra-CN/releases/tag/v0.57-cn-r3.2)

解压后运行 `PC/Prospero-R3.2.exe`。建议使用 Windows 10/11 和 .NET Framework 4.8。源码位于 `Source`，可运行 `Source/Build.cmd` 重新编译。

可选监测面板通过 `PC/Monitor.cmd` 启动，需要 Python 3.10+ 和 PowerShell 7。双链路在线后，请用有权传输的大文件观察两条链路的累计字节是否同时增长。

发行包不含 PS5 接收端，请从上游获取兼容版本。仅在可信局域网使用，接收端服务没有身份验证。R3.2 已通过本地离线自测，尚未验证实际双网卡吞吐。

## 许可与致谢

上游作者和第三方保留各自权利。许可文本保存在上游及各版本的 licenses 目录中。接收端预编译包、个人配置和运行日志未收录。
