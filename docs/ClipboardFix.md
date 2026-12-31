# 跨设备剪贴板修复版

这个分支以 Deskflow v1.27.0 为基础，处理另一款同步工具也在两台电脑之间传送文本时可能出现的空行增长和重复回传。未改动网络协议。可参考上游 [问题 #10139](https://github.com/deskflow/deskflow/issues/10139)、[换行处理 #10521](https://github.com/deskflow/deskflow/pull/10521) 和 [macOS 去重讨论 #10435](https://github.com/deskflow/deskflow/pull/10435)。

## 下载和试用

在 [Clipboard packages](https://github.com/i-mufeng/deskflow/actions/workflows/clipboard-packages.yml) 打开最近一次成功的构建，在 Artifacts 下载同一次运行生成的文件。每次推送到 `clipboard-fix` 都会构建，也可以选择 **Run workflow** 手动触发。产物保留 7 天。

| 设备 | 选择与使用 |
| --- | --- |
| Windows x64 | 解压 `deskflow-windows-x64`。先试用里面的便携 ZIP，完整解压后运行 `deskflow.exe`。如需系统服务再考虑 MSI，安装程序沿用原项目的产品信息，可能升级现有安装。 |
| macOS 14 及以上 | 默认的 `Deskflow-macOS-universal.zip` 同时支持 Intel 和 Apple Silicon。手动选择 ARM 运行器时只构建 `Deskflow-macOS-arm64.zip`。解压后保留完整的 `Deskflow.app`。应用使用临时签名，未经 Apple 公证。首次运行时系统可能要求重新授予辅助功能权限。 |

自用构建没有发行者证书签名。切换前请保留原版、备份配置并停止原版 GUI 和核心进程。请使用同一构建中的完整程序及依赖，避免混用新旧核心、界面和服务。便携版使用独立设置，可能需要重新配对。恢复时退出测试版，再启动原版。上游更新不会自动包含本分支的补丁。

## 验证方法

1. 两端打开 Deskflow 剪贴板共享。先停用其他跨设备剪贴板，再打开微信输入法的跨设备复制粘贴重复测试。
2. 在 Windows 复制下方三行文本一次，切到 Mac 粘贴。保持 30 秒不再复制，然后再粘贴一次。两次内容应相同，中间只有一个空白行，剪贴板历史不应持续增加。

   ```text
   第一行

   第三行
   ```

3. 反向从 Mac 复制到 Windows，测试末尾换行、带格式文本、紧接着复制不同内容。再测一张截图，确认正文保护没有拦住新图片。
4. 若仍循环，先在服务端 **Configure Server → Advanced** 关闭 **Enable clipboard sharing**。记录两端版本、复制方向和发生时间。调试日志中的 `ignored clipboard rewrite` 表示识别到相同内容，`clipboard feedback detected` 表示触发了异常保护。

## 行为与边界

- 读取 CRLF、单独 CR 和 LF 时每个逻辑换行只算一次。输出沿用 Deskflow 对应平台的格式，保留连续空行与末尾换行。
- 本机检测到变化时，先比较文本和 HTML 的摘要，再决定是否通知对端。相同内容 5 秒内被持续重写时，不会反复通知。另一个设备取得所有权后，允许用户再次复制相同文本。
- 在同一段正文上，换行数连续两次至少翻倍，或 12 秒内出现 5 次相关变动时，暂停该文本的自动回传。新的正文立即放行，连续 5 秒无相关变化后自动恢复。刻意快速反复修改同一段文字的格式或空行也可能触发保护。
- 保护只针对带文字且不含位图的剪贴板变化，保留普通图片和文件处理逻辑。手动切屏仍按 Deskflow 原有逻辑读取剪贴板。新检测逻辑只在内存中保留摘要、计数和时间，不记录正文。
- 构建会检查 Windows 或 macOS 的原生转换器，运行换行与循环保护单测、原有单测，并在打包后验证解压出的程序。实际的跨设备行为仍需用两台机器验证。
