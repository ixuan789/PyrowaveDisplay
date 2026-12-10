# PyrowaveDisplay

基于 **PyroWave 小波视频编码**、**Vulkan 全 GPU 零拷贝管线** 与 **WinUI 3 NativeAOT 单进程桌面端** 构建的 Windows → Android 超低延迟 USB 有线副屏方案。

## 架构总览

```text
Windows 桌面 / 临时虚拟扩展副屏 (SudoVDA)
  │  DXGI Desktop Duplication + D3D11 GPU 光标合成
  │  + D3D11 Shared NT Texture & Timeline Fence
  ▼
PyrowaveDisplay.exe (WinUI 3 NativeAOT 单进程 Fluent 桌面端)
  ├── 驱动状态自动探测 + 常驻/可关闭引导横幅 + 按需 UAC 提权安装
  └── 进程内直调 pyrowave_core.dll (C++20 / blittable C ABI，零子进程 IPC)
       ├── PyroWave Vulkan 编码器 (1–3 ms 硬件缩放 + BT.709 / BT.2020 小波编码)
       ├── WASAPI 音频捕获 → PWA1 (TCP 47101，48 kHz 16-bit 无损立体声)
       ├── PWC1 双向控制与输入注入 (触控 / 手写笔 / 键鼠 / VirtualPTP / 手柄，TCP 47102)
       └── PWD1 视频流 (4096 B 包边界，1–2 帧流水线，TCP 47100)
  ▼  USB (adb forward)
Android 接收端 (org.pyrowave.usbdisplay)
  ├── Receiver / AudioReceiver / ControlServer (多通道低延迟流水线)
  ├── Vulkan 1.3 Swapchain 零回读直渲 (SPIR-V YUV→RGB 着色器直出 SurfaceView)
  └── InputDispatcher + pw-input-grab (可选 Linux evdev 独占输入抓包)
```

## 核心特性

- **单进程 NativeAOT 架构**：WinUI 3 Fluent 桌面应用 `PyrowaveDisplay.exe` 进程内直调 `pyrowave_core.dll`（强类型 blittable C ABI），零子进程拼参与 stdout 文本解析开销，支持系统托盘驻留、PerMonitorV2 动态 HiDPI 缩放及浅色/深色主题无缝跟随。
- **开箱即用的驱动检测与按需 UAC 安装**：
  - 主程序以标准用户权限（`asInvoker`）运行，需要管理员权限时（安装驱动、配置高权限开机自启）自动通过 Windows UAC 提权执行。
  - 未安装 **SudoVDA** 虚拟显示器驱动时，顶部显示不可关闭的 Error 引导横幅，自动将设备限制为「镜像主屏」模式；通过横幅右侧 UAC 按钮一键安装后立即解锁独立扩展副屏。
  - 未安装 **Steam Streaming Speakers**（独立虚拟音频路由）或 **VirtualPTP**（Windows 原生精密触控板）时，以可关闭的 Warning 横幅叠加提示，同样支持一键 UAC 离线安装。
- **免重连实时热更新**：投屏过程中修改屏幕方向、色域（BT.709 / P3-BT.2020）、伽马/HDR 峰值亮度或输入回传掩码，通过 PWC1 通道即时生效，无需断流重建。
- **临时虚拟扩展副屏**：基于 SudoVDA（免管理员日常建屏，亦保留 Sunshine VDD 高级选项）按 Android 设备物理分辨率自动建屏，退出或异常断开时自动销毁，不留幽灵显示器。
- **全通道低延迟输入回传**：支持多点触控、压感手写笔、键盘、鼠标、精确式触控板（VirtualPTP）与游戏手柄回传。
- **实测性能基线**（USB 2.0 480 Mbps + AMD Radeon 780M）：
  - 骁龙 8 Gen 3（1920×1080 4:4:4 120 fps）：**119.8 fps（161 Mbps）/ 端到端 11.0–11.4 ms**（移动端解码渲染 ~3.0 ms）
  - 联发科 MT8786（960×720 4:4:4 60 fps）：**59.8 fps 满帧 / 端到端 11.3 ms**

## 目录结构

| 路径 | 说明 |
|---|---|
| `pc/src/` | `pyrowave_core.dll` 原生 C++20 核心、`pw_core.h` C ABI 与薄 CLI 调试壳 `usb-display-pc.exe` |
| `pc/PyrowaveDisplay/` | WinUI 3 NativeAOT 桌面端（`Models/`、`Native/`、`Services/`、`ViewModels/`、`Views/`、`Assets/`） |
| `pc/third_party/pyrowave/` | 内置与 Android 端码流一致的 PyroWave 1.0.0 + Granite 源码（离线编译，无需额外 Vulkan SDK） |
| `app/` | Android 接收端源码（Java + JNI Vulkan 1.3 `decoder.c` + `pw_input_grab.c` + 预编译 `libpyrowave-shared.so`） |
| `drivers/` | 随包离线驱动与安装脚本：`sudovda/`、`steam-audio/`、`virtualptp/`、`sunshine/` |
| `adb/` | 随包内置 Windows Platform-Tools ADB（`adb.exe`、`AdbWinApi.dll`、`AdbWinUsbApi.dll`，开箱即用无需单独配置 `PATH`） |
| `tools/` | WSL2 Android 最小工具链初始化与秒级构建脚本（`wsl-setup-android.sh`、`wsl-build-apk.sh`） |
| `PROTOCOL.md` | PWD1（视频）/ PWA1（音频）/ PWC1（控制与输入回传）接线协议说明 |

## 运行环境要求

- **Windows 主机**：Windows 10 19041+ / Windows 11 x64（发布包已内置 `adb/`，无需手动安装 Android Platform-Tools 或配置环境变量）。
- **Android 设备**：Android 10+（`arm64-v8a`，支持 Vulkan 1.1+），开启 USB 调试并授权当前电脑。
- **驱动**：首次打开 `PyrowaveDisplay.exe` 后可直接通过顶部横幅的 UAC 安装按钮一键离线安装 SudoVDA、Steam 虚拟音频驱动与 VirtualPTP 触控板驱动（也可手动以管理员身份运行 `drivers/<驱动名>/install.ps1`）。

## 从源码构建

### 1. 构建 Windows 原生核心与 WinUI 3 NativeAOT 桌面端

环境要求：
- Visual Studio 2022 / 2026（含 MSVC C++ x64 工具集、Windows SDK 及内置 CMake/Ninja，**无需单独安装 Vulkan SDK**）
- .NET 10 SDK（含 NativeAOT 支持）

```powershell
# 1. 编译 pyrowave_core.dll 与薄 CLI 调试壳 usb-display-pc.exe
powershell -NoProfile -ExecutionPolicy Bypass -File .\pc\build.ps1

# 2. 发布 WinUI 3 NativeAOT 自包含桌面端（自动附带 pyrowave_core.dll）
dotnet publish .\pc\PyrowaveDisplay\PyrowaveDisplay.csproj -c Release -r win-x64
```

发布产物输出至 `pc\PyrowaveDisplay\bin\Release\net10.0-windows10.0.22621.0\win-x64\publish\`。更多 PC 端模块与 CLI 用法见 [pc/README.md](pc/README.md)。

### 2. 构建 Android APK 与 `pw-input-grab`

- **方式 A：WSL2 快速构建（国内镜像源，推荐）**

  ```powershell
  # 首次初始化最小工具链（JDK 17 + Android SDK 35 + NDK 28c）
  wsl -e bash ./tools/wsl-setup-android.sh

  # 编译 SPIR-V 着色器、libusbdisplay.so、pw-input-grab 并打包签名 APK
  wsl -e bash ./tools/wsl-build-apk.sh
  ```

  生成产物位于仓库根目录的 `usb-display-debug.apk` 与 `pw-input-grab`（已纳入 `.gitignore`）。

- **方式 B：Windows / Android Studio（Gradle）**

  安装 JDK 17、Android Platform 35、Build-Tools 35.0.0、NDK `28.2.13676358` 与 CMake `3.22.1` 后运行：

  ```powershell
  .\gradlew.bat :app:assembleDebug
  ```

### 3. 组装便携发布目录

将以下内容放入同一发布目录（如 `dist\`）即可开箱即用：
1. `pc\PyrowaveDisplay\bin\Release\net10.0-windows10.0.22621.0\win-x64\publish\` 中的全部文件（可移除 `.pdb`）
2. 构建生成的 `usb-display-debug.apk` 与 `pw-input-grab`
3. 仓库中的 `drivers\` 与 `adb\` 目录

## 开源协议与致谢

本项目基于 [GNU General Public License v3.0](LICENSE) 发布。第三方组件版权与来源说明详见：
- PyroWave / Granite：[pc/third_party/pyrowave/CREDITS.md](pc/third_party/pyrowave/CREDITS.md) 与 [app/src/main/assets/pyrowave-notices.txt](app/src/main/assets/pyrowave-notices.txt)
- SudoVDA / Sunshine Virtual Display Driver / VirtualPTP / Steam Streaming Speakers：见 `drivers/` 各对应子目录许可文件。
