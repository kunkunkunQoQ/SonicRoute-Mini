# SonicRoute Mini

轻量级 Windows 分应用音频路由工具，纯 **C++20 / Win32 / Direct2D** 编写，零第三方依赖，单文件免安装（标准版约 847 KB / 精简版约 695 KB）。

> 需要分组路由、跨设备音频互联、插件等完整功能，请查看主版 [SonicRoute](https://github.com/kunkunkunQoQ/SonicRoute)。

## 功能

- **快速面板**：按应用独立调节音量、静音与实时电平，展开设备胶囊切换输出或同时转发到多个设备（`Ctrl+单击` / 右键）
- **独立设备音量**：智能停靠（设备少自动置顶、多设备自动左侧等高），支持 `Ctrl+单击` 多选设备联动调音与同步静音
- **独立迷你设置**：隐藏/重命名设备、外观主题与强调色、亚克力/云母/纯色材质与背景不透明度、全局快捷键（默认 `Ctrl+Alt+Space`）与开机自启
- **极低占用**：免装 VC++ 运行库；冷启动零图形库加载、零显存占用，收起后自动回收显存，闲时 `0%` CPU

## 使用

前往 [Releases](https://github.com/kunkunkunQoQ/SonicRoute-Mini/releases) 下载对应版本直接运行即可（两个版本功能完全一致，均无需安装 VC++ 运行库）：

- **标准版**：`SonicRouteMini-v1.01-x64.exe`（全静态 `/MT` 链接）
- **精简版**：`SonicRouteMini-v1.01-x64-slim.exe`（复用 Windows 10/11 系统内置 UCRT，体积更小）

- 在程序所在的可写目录新建空文件 `portable.flag`，下次启动时即可使用便携配置
- 多设备转发需要 Windows 内部版本 20348 或更高。应用运行期间，断开的转发设备以相同设备 ID 重新接入后会自动恢复。若应用已经在该设备上直接播放，Mini 会先暂停这一路转发，避免重复播放
- 托盘左键或 `Ctrl+Alt+Space` 开关快速面板，托盘中键静音默认输出

## 从源码构建

需要 Windows 10/11、MSVC（Visual Studio 2022）与 CMake 3.25+：

```powershell
.\scripts\Build-Mini.ps1 -Preset x64-release -RunTests
.\scripts\Build-Mini.ps1 -Preset x64-release-hybrid-ucrt
.\scripts\Verify-MiniGates.ps1
```
