# PyrowaveDisplay Windows PC 端

Windows PC 端采用 **单进程 NativeAOT WinUI 3 前端（`PyrowaveDisplay.exe`）+ 原生 C++20 核心动态库（`pyrowave_core.dll`）** 架构，零子进程 IPC 开销，通过 C ABI 实现进程内直调、强类型遥测回调与免重连实时热更新。

## 模块结构

- `pc/src/` — `pyrowave_core.dll` 核心实现：
  - `pw_core.h` / `pw_core.cpp`：无全局状态的 `PwSession` 会话状态机与 blittable C ABI（探测、会话生命周期、免重连热更新、编码/解码压测）。
  - `capture.{hpp,cpp}`：DXGI Desktop Duplication + D3D11 光标合成（Color / Masked / Monochrome XOR）。
  - `encoder.{hpp,cpp}`：D3D11↔Vulkan 零拷贝共享 NT 纹理与 Timeline Fence → PyroWave 小波编码（跨 GPU 或驱动不支持时自动回退 D3D11 Compute Shader CPU 上传）。
  - `virtual_display.{hpp,cpp}`：SudoVDA / Sunshine VDD 双后端虚拟扩展副屏管理（自动绑定主渲染 GPU、看门狗续租、退出/崩溃自动清理）。
  - `audio.{hpp,cpp}`：WASAPI 音频捕获与 PWA1 低延迟流式转发。
  - `control.{hpp,cpp}`、`input_inject.{hpp,cpp}`、`evdev_grab.{hpp,cpp}`：PWC1 控制通道、多点触控/手写笔/键鼠/VirtualPTP 触控板/手柄注入与 Layer 2 evdev 独占抓包。
  - `main.cpp`：极薄 CLI 调试壳（`usb-display-pc.exe`，直接调用 `pyrowave_core.dll`）。
- `pc/PyrowaveDisplay/` — WinUI 3 NativeAOT 桌面应用：
  - `Native/`：`PyrowaveCoreNative.cs`（`[LibraryImport]` + `[UnmanagedCallersOnly]` 零反射绑定）与统一 `Win32Interop.cs`。
  - `Models/`、`Services/`、`ViewModels/`、`Views/`、`Assets/PyrowaveDisplay.ico`。
- `pc/third_party/pyrowave/` — 内置与 Android 端一致的 PyroWave 1.0.0 源码（完全离线编译，无需额外安装 Vulkan SDK）。

## 驱动安装（可选）

驱动安装包位于仓库 `drivers/` 目录（管理员 PowerShell 执行）：

- **虚拟扩展副屏**：`..\drivers\sudovda\install.ps1`（免管理员权限调用，推荐）或 `..\drivers\sunshine\install.ps1`。
- **精确式触控板回传**：`..\drivers\virtualptp\install.ps1`。

## 编译与发布

### 1. 编译原生核心 `pyrowave_core.dll`
需要 Visual Studio 2022+ C++ 构建工具（MSVC + Windows SDK + 内置 CMake/Ninja）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\pc\build.ps1
```

产物输出至 `pc\build\pyrowave_core.dll` 与 `pc\build\usb-display-pc.exe`。

### 2. 发布 WinUI 3 NativeAOT 桌面端
需要 .NET 10 SDK 及 Visual Studio C++ NativeAOT 链接工具链：

```powershell
dotnet publish .\pc\PyrowaveDisplay\PyrowaveDisplay.csproj -c Release -r win-x64
```

`.csproj` 会自动将 `pyrowave_core.dll` 随应用输出至发布目录；运行 `PyrowaveDisplay.exe` 即可使用（同目录附带 `usb-display-debug.apk`、`pw-input-grab` 与 `drivers\` 即可形成完全自包含便携包）。

## CLI 调试壳用法（可选）

`pc\build\usb-display-pc.exe` 作为 `pyrowave_core.dll` 的薄命令行封装保留，便于无 GUI 联调与脚本测试：

```powershell
.\pc\build\usb-display-pc.exe --list
.\pc\build\usb-display-pc.exe --virtual --width 1920 --height 1080 --fps 60
.\pc\build\usb-display-pc.exe --test-pattern
```
