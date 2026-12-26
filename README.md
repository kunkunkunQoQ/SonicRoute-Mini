# SonicRoute Mini

轻量级 Windows 分应用音频路由工具，纯 **C++20 / Win32 / Direct2D** 编写，零第三方依赖，单文件免安装（约 810 KB）。

> 需要分组路由、跨设备音频互联、插件等完整功能，请查看主版 [SonicRoute](https://github.com/kunkunkunQoQ/SonicRoute)。

## 功能

- **快速面板**：按应用独立调节音量、静音与实时电平，展开设备胶囊切换输出或同时转发到多个设备（`Ctrl+单击` / 右键）
- **独立设备音量**：智能停靠（设备少自动置顶、多设备自动左侧等高），支持 `Ctrl+单击` 多选设备联动调音与同步静音
- **独立迷你设置**：隐藏/重命名设备、外观主题与强调色、亚克力/云母/纯色材质与背景不透明度、全局快捷键（默认 `Ctrl+Alt+Space`）与开机自启
- **极低占用**：纯静态单文件免运行库；冷启动零图形库加载、零显存占用，收起后自动回收显存，闲时 `0%` CPU

## 使用

前往 [Releases](https://github.com/kunkunkunQoQ/SonicRoute-Mini/releases) 下载 `SonicRouteMini-v1.00-x64.exe` 直接运行即可。

- 同目录新建名为 `portable` 的空文件即可切换便携配置模式
- 托盘左键或 `Ctrl+Alt+Space` 开关快速面板，托盘中键静音默认输出

## 从源码构建

需要 Windows 10/11、MSVC（Visual Studio 2022）与 CMake 3.25+：

```powershell
.\scripts\Build-Mini.ps1 -Preset x64-release -RunTests
.\scripts\Verify-MiniGates.ps1
```
