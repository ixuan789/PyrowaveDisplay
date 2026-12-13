using System;
using System.Collections.Generic;
using System.Collections.ObjectModel;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Input;
using PyrowaveDisplay.Models;
using PyrowaveDisplay.Native;
using PyrowaveDisplay.Services;

namespace PyrowaveDisplay.ViewModels;

internal enum MissingApkPromptChoice
{
    Cancel,
    InstallAndConnect,
    OpenWizard
}

internal sealed class MainViewModel : ObservableObject, IDisposable
{
    private readonly Action<Action> _dispatchToUi;
    private readonly StreamerService _streamer = new();
    private readonly AdbDeviceTracker _tracker = new();
    private readonly SemaphoreSlim _refreshGate = new(1, 1);
    private readonly Dictionary<string, DeviceViewModel> _deviceCache = new(StringComparer.OrdinalIgnoreCase);
    private readonly List<string> _currentSessionLogs = new(128);
    private readonly AsyncRelayCommand _refreshCommand;

    private DeviceRegistryFile _registry = new();
    private bool _registryLoaded;
    private HostEnvironmentInfo _hostEnv = new();
    private DeviceViewModel? _selectedDevice;
    private string? _streamingSerial;
    private string _trayTooltip = "PyrowaveDisplay";
    private bool _dismissedSteamAudioWarning;
    private bool _dismissedVirtualPtpWarning;
    private bool _dismissedUpdateBanner;
    private bool _startupUpdateCheckStarted;
    private DriverKind? _installingDriver;
    private string? _sudoVdaBannerNote;
    private string? _steamAudioBannerNote;
    private string? _virtualPtpBannerNote;
    private bool _disposed;

    public MainViewModel(Action<Action> dispatchToUi)
    {
        _dispatchToUi = dispatchToUi;

        Settings = new SettingsViewModel(this);
        ConnectedDevices = [];
        SavedDevices = [];
        _refreshCommand = new AsyncRelayCommand(() => RefreshAllAsync(isStartup: false));

        _streamer.TelemetryReceived += OnStreamerTelemetry;
        _streamer.LogLineReceived += OnStreamerLog;
        _streamer.SessionStateChanged += OnStreamerStateChanged;

        _tracker.OnlineDevicesChanged += OnTrackerOnlineChanged;
        _tracker.DevicesBecameOnline += OnTrackerBecameOnline;
    }

    public DeviceRegistryFile Registry => _registry;
    public HostEnvironmentInfo HostEnv => _hostEnv;
    public double HostMaxEncodeEqMPix => _registry.HostMaxEncodeEqMPix;
    public SettingsViewModel Settings { get; }
    public ObservableCollection<DeviceViewModel> ConnectedDevices { get; }
    public ObservableCollection<DeviceViewModel> SavedDevices { get; }
    public ICommand RefreshCommand => _refreshCommand;

    public DeviceViewModel? SelectedDevice
    {
        get => _selectedDevice;
        set => SetProperty(ref _selectedDevice, value);
    }

    public string TrayTooltip
    {
        get => _trayTooltip;
        private set => SetProperty(ref _trayTooltip, value);
    }

    public DeviceViewModel? PreferredTrayDevice =>
        SelectedDevice
        ?? ConnectedDevices.FirstOrDefault()
        ?? SavedDevices.FirstOrDefault();

    public bool HasHostProbed => _hostEnv.HasProbed;
    public bool IsStreaming => _streamer.IsStreaming;
    public bool IsSudoVdaReady => _hostEnv.SudoVdaReady;
    public bool ShowSudoVdaErrorBanner => _hostEnv.HasProbed && _hostEnv.CoreDllAvailable && !_hostEnv.SudoVdaReady;
    public bool ShowSteamAudioWarningBanner => _hostEnv.HasProbed && _hostEnv.CoreDllAvailable && !_hostEnv.SteamAudioInstalled && !_dismissedSteamAudioWarning;
    public bool ShowVirtualPtpWarningBanner => _hostEnv.HasProbed && _hostEnv.CoreDllAvailable && !_hostEnv.VirtualPtpInstalled && !_dismissedVirtualPtpWarning;
    public bool ShowUpdateBanner => Settings.HasAvailableUpdate && !_dismissedUpdateBanner;
    public string UpdateBannerTitle => Settings.LatestUpdateResult is { HasUpdate: true } u
        ? $"发现新版本 {u.LatestDisplayVersion}"
        : "发现新版本";
    public string UpdateBannerMessage => Settings.LatestUpdateResult is { HasUpdate: true } u
        ? $"当前版本 {UpdateService.DisplayVersion}，可更新至 {u.LatestDisplayVersion}。"
        : "";
    public DriverKind? InstallingDriver => _installingDriver;
    public bool IsAnyDriverInstalling => _installingDriver is not null;

    public string SudoVdaBannerTitle => _hostEnv.SudoVdaPresent && !_hostEnv.SudoVdaOpenable
        ? "SudoVDA 虚拟显示器驱动异常"
        : "未安装 SudoVDA 虚拟显示器驱动";

    public string SudoVdaActionLabel => _hostEnv.SudoVdaPresent && !_hostEnv.SudoVdaOpenable
        ? "修复 SudoVDA"
        : "安装 SudoVDA";

    public string SudoVdaBannerMessage
    {
        get
        {
            if (!string.IsNullOrEmpty(_sudoVdaBannerNote)) return _sudoVdaBannerNote;
            if (_hostEnv.SudoVdaPresent && !_hostEnv.SudoVdaOpenable)
            {
                if (_hostEnv.SudoVdaProblemCode == 43)
                    return "检测到 SudoVDA 驱动已安装但因用户模式驱动崩溃已脱机（代码 43），点击右侧按钮可自动重启或修复；修复前仅支持镜像主屏。";
                if (_hostEnv.SudoVdaProblemCode == 22)
                    return "检测到 SudoVDA 驱动已在设备管理器中被禁用（代码 22），点击右侧按钮可自动启用；启用前仅支持镜像主屏。";
                return $"检测到 SudoVDA 驱动已安装但当前无法打开（{_hostEnv.SudoVdaStatus}），点击右侧按钮可自动重启或修复；未就绪前仅支持镜像主屏。";
            }
            return "未安装 SudoVDA 虚拟显示器驱动，扩展副屏功能不可用，设备仅支持镜像主屏。建议立即安装以解锁独立副屏。";
        }
    }

    public string SteamAudioBannerMessage => !string.IsNullOrEmpty(_steamAudioBannerNote)
        ? _steamAudioBannerNote
        : "未安装 Steam Streaming Speakers 虚拟音频驱动，安装后可将音频独立路由至副屏播放（可选）。";

    public string VirtualPtpBannerMessage => !string.IsNullOrEmpty(_virtualPtpBannerNote)
        ? _virtualPtpBannerNote
        : "未安装 VirtualPTP 精密触控板驱动，安装后可将触控板手势映射为 Windows 原生精密触控板（可选）。";

    public void DismissSteamAudioWarning()
    {
        if (_dismissedSteamAudioWarning) return;
        _dismissedSteamAudioWarning = true;
        OnPropertyChanged(nameof(ShowSteamAudioWarningBanner));
    }

    public void DismissVirtualPtpWarning()
    {
        if (_dismissedVirtualPtpWarning) return;
        _dismissedVirtualPtpWarning = true;
        OnPropertyChanged(nameof(ShowVirtualPtpWarningBanner));
    }

    public void DismissUpdateBanner()
    {
        if (_dismissedUpdateBanner) return;
        _dismissedUpdateBanner = true;
        OnPropertyChanged(nameof(ShowUpdateBanner));
    }

    internal void NotifyUpdateStateChanged(bool resetDismissed = false)
    {
        if (resetDismissed) _dismissedUpdateBanner = false;
        OnPropertyChanged(nameof(ShowUpdateBanner));
        OnPropertyChanged(nameof(UpdateBannerTitle));
        OnPropertyChanged(nameof(UpdateBannerMessage));
    }

    public async Task InstallDriverAsync(DriverKind kind)
    {
        if (_disposed || _installingDriver is not null) return;

        string name = ElevationService.GetDriverDisplayName(kind);
        _installingDriver = kind;
        SetDriverBannerNote(kind, null);
        NotifyDriverStateChanged();
        Settings.AppendLog($"请求管理员权限安装 {name}...");

        try
        {
            var res = await ElevationService.InstallDriverAsync(kind);
            if (!string.IsNullOrWhiteSpace(res.DetailLog))
            {
                foreach (var line in res.DetailLog.Split(['\r', '\n'], StringSplitOptions.RemoveEmptyEntries))
                {
                    Settings.AppendLog($"[{kind}] {line.Trim()}");
                }
            }

            if (res.Success)
            {
                Settings.AppendLog($"{name}：{res.Message}");
                if (res.RebootRequired)
                {
                    SetDriverBannerNote(kind, $"{name} 已安装完成，重启电脑后生效。");
                }
                else
                {
                    SetDriverBannerNote(kind, null);
                }

                // Wait briefly for Windows PnP / WASAPI endpoints to finish registering.
                await Task.Delay(700);
                await RefreshAllAsync(isStartup: false);
            }
            else if (res.Cancelled)
            {
                Settings.AppendLog($"已取消安装 {name}（用户未通过 UAC 授权）");
                SetDriverBannerNote(kind, "已取消管理员权限授权，可随时点击右侧按钮重新安装。");
            }
            else
            {
                Settings.AppendLog($"{name} 安装失败：{res.Message}");
                SetDriverBannerNote(kind, $"安装失败：{res.Message}");
            }
        }
        finally
        {
            _installingDriver = null;
            NotifyDriverStateChanged();
        }
    }

    private void SetDriverBannerNote(DriverKind kind, string? note)
    {
        switch (kind)
        {
            case DriverKind.SudoVda: _sudoVdaBannerNote = note; break;
            case DriverKind.SteamAudio: _steamAudioBannerNote = note; break;
            case DriverKind.VirtualPtp: _virtualPtpBannerNote = note; break;
        }
    }

    private void NotifyDriverStateChanged()
    {
        OnPropertyChanged(nameof(HasHostProbed));
        OnPropertyChanged(nameof(IsSudoVdaReady));
        OnPropertyChanged(nameof(ShowSudoVdaErrorBanner));
        OnPropertyChanged(nameof(ShowSteamAudioWarningBanner));
        OnPropertyChanged(nameof(ShowVirtualPtpWarningBanner));
        OnPropertyChanged(nameof(InstallingDriver));
        OnPropertyChanged(nameof(IsAnyDriverInstalling));
        OnPropertyChanged(nameof(SudoVdaBannerTitle));
        OnPropertyChanged(nameof(SudoVdaActionLabel));
        OnPropertyChanged(nameof(SudoVdaBannerMessage));
        OnPropertyChanged(nameof(SteamAudioBannerMessage));
        OnPropertyChanged(nameof(VirtualPtpBannerMessage));

        foreach (var vm in _deviceCache.Values)
        {
            vm.NotifyHostCapabilitiesChanged();
        }
    }

    public event Action<DeviceViewModel, TelemetrySample>? LiveTelemetrySampled;
    public event Action<DeviceViewModel>? TelemetryResetRequested;
    public event Action? DeviceListRebuilt;
    public event Action<DeviceViewModel, string, string>? StreamFailureReported;
    public Func<DeviceViewModel, Task<MissingApkPromptChoice>>? PromptMissingApkAsync { get; set; }

    internal void DispatchToUi(Action action) => _dispatchToUi(action);

    public void SaveRegistry() => ProfileHelper.SaveRegistry(_registry);

    public async Task RefreshAllAsync(bool isStartup = false)
    {
        if (_disposed) return;
        await _refreshGate.WaitAsync();
        try
        {
            if (_disposed) return;
            var preferSerial = SelectedDevice?.Serial;

            if (!_registryLoaded)
            {
                _registry = ProfileHelper.LoadRegistry();
                _registryLoaded = true;
            }

            var hostTask = DeviceProbeService.ProbeHostAsync();
            var devTask = DeviceProbeService.ProbeAndMergeDevicesAsync(_registry);
            await Task.WhenAll(hostTask, devTask);

            _hostEnv = hostTask.Result;
            if (_hostEnv.SudoVdaReady) _sudoVdaBannerNote = null;
            if (_hostEnv.SteamAudioInstalled) _steamAudioBannerNote = null;
            if (_hostEnv.VirtualPtpInstalled) _virtualPtpBannerNote = null;
            Settings.RefreshHostInfo(_registry, _hostEnv);
            NotifyDriverStateChanged();
            Settings.AppendLog($"扫描完成：{_registry.Devices.Count(d => d.IsConnected)} 台在线，{_registry.Devices.Count} 台已保存");

            RebuildDeviceCollections(preferSerial);
            SyncHotplugTracker();

            if (isStartup && !_streamer.IsStreaming)
            {
                await TryHeadlessAutoConnectAsync();
            }

            if (isStartup && !_startupUpdateCheckStarted)
            {
                _startupUpdateCheckStarted = true;
                if (_registry.AutoCheckUpdates)
                {
                    _ = RunStartupUpdateCheckAsync();
                }
            }
        }
        finally
        {
            _refreshGate.Release();
        }
    }

    private async Task RunStartupUpdateCheckAsync()
    {
        try
        {
            await Task.Delay(2500);
            if (_disposed || !_registry.AutoCheckUpdates) return;
            await Settings.CheckForUpdateAsync(isAutomatic: true);
        }
        catch { }
    }

    public async Task TryHeadlessAutoConnectAsync()
    {
        if (_streamer.IsStreaming) return;

        if (_registry.AutoStartHeadless && SystemIntegration.IsHeadless())
        {
            if (!IsSudoVdaReady)
            {
                Settings.AppendLog("检测到无头模式，但未安装 SudoVDA 驱动，已跳过自动创建虚拟副屏");
                return;
            }
            var dev = ConnectedDevices.FirstOrDefault();
            if (dev is not null)
            {
                Settings.AppendLog($"检测到无物理显示器（无头模式），自动连接：{dev.ShortTitle}");
                await StartStreamingAsync(dev, testPattern: false);
                return;
            }
        }

        var autoDev = ConnectedDevices.FirstOrDefault(d => d.AutoConnectOnPlug);
        if (autoDev is not null)
        {
            Settings.AppendLog($"自动连接已就绪设备：{autoDev.ShortTitle}");
            await StartStreamingAsync(autoDev, testPattern: false);
        }
    }

    public async Task StartStreamingAsync(DeviceViewModel dev, bool testPattern = false)
    {
        if (!dev.IsConnected)
        {
            Settings.AppendLog($"无法启动投屏：{dev.ShortTitle} 未连接");
            return;
        }

        if (dev.IsBusy || dev.IsInstallingApk) return;

        if (!dev.ClientApkInstalled)
        {
            dev.IsBusy = true;
            var (installed, verName, verCode) = await DeviceProbeService.ProbeApkVersionAsync(dev.Serial);
            dev.ApplyApkProbeResult(installed, verName, verCode);
            dev.IsBusy = false;

            if (!dev.IsConnected) return;

            if (!dev.ClientApkInstalled)
            {
                if (PromptMissingApkAsync is not null)
                {
                    var choice = await PromptMissingApkAsync(dev);
                    if (choice != MissingApkPromptChoice.InstallAndConnect)
                    {
                        return;
                    }
                }
                else
                {
                    Settings.AppendLog($"检测到 {dev.ShortTitle} 未安装客户端，尝试通过 ADB 自动安装...");
                }

                if (!dev.IsConnected) return;

                var (instOk, instMsg) = await dev.InstallClientApkAsync();
                if (!instOk)
                {
                    dev.ResetTelemetryStatus(overrideSubtitle: $"客户端安装失败：{instMsg}");
                    return;
                }
            }
        }

        if (!dev.IsConnected) return;

        if (_streamingSerial is not null &&
            !string.Equals(_streamingSerial, dev.Serial, StringComparison.OrdinalIgnoreCase) &&
            _deviceCache.TryGetValue(_streamingSerial, out var prevDev))
        {
            prevDev.ResetTelemetryStatus();
            TelemetryResetRequested?.Invoke(prevDev);
        }

        dev.IsBusy = true;
        _currentSessionLogs.Clear();

        var opt = dev.BuildLaunchOptions(Settings.SelectedAudioDeviceName, testPattern, Settings.SelectedGpuAdapter);
        var (ok, msg) = await _streamer.StartAsync(opt);

        if (ok)
        {
            _streamingSerial = dev.Serial;
            dev.SetStreamingStartedState(testPattern);
            TelemetryResetRequested?.Invoke(dev);
            TrayTooltip = opt.SessionMode switch
            {
                PwSessionMode.AudioOnly => $"PyrowaveDisplay · 仅音频 ({dev.ShortTitle})",
                PwSessionMode.AudioPeripherals => $"PyrowaveDisplay · 音频与外设 ({dev.ShortTitle})",
                _ => $"PyrowaveDisplay · 投屏中 ({dev.ShortTitle})"
            };
            Settings.AppendLog(opt.SessionMode switch
            {
                PwSessionMode.AudioOnly => $"已启动仅音频模式：{dev.ShortTitle} (48 kHz 无损 · 后台/锁屏)",
                PwSessionMode.AudioPeripherals => $"已启动音频与外设回传：{dev.ShortTitle} (48 kHz 无损 + 后台外设独占)",
                _ => $"已启动投屏：{dev.ShortTitle} ({opt.Width}×{opt.Height} @ {opt.Fps} Hz)"
            });
        }
        else
        {
            _streamingSerial = null;
            dev.ResetTelemetryStatus(overrideSubtitle: msg);
            TrayTooltip = "PyrowaveDisplay";
            Settings.AppendLog($"启动投屏失败 ({dev.ShortTitle})：{msg}");
            StreamFailureReported?.Invoke(dev, msg, string.Join("\n", _currentSessionLogs));
        }
    }

    public async Task StopStreamingAsync(DeviceViewModel? dev = null)
    {
        var target = dev ?? (_streamingSerial is not null && _deviceCache.TryGetValue(_streamingSerial, out var cur) ? cur : SelectedDevice);
        if (target is not null) target.IsBusy = true;

        await _streamer.StopAsync();
        _streamingSerial = null;

        if (target is not null)
        {
            target.ResetTelemetryStatus();
            TelemetryResetRequested?.Invoke(target);
        }

        TrayTooltip = "PyrowaveDisplay";
        Settings.AppendLog(target is not null ? $"已断开投屏：{target.ShortTitle}" : "已断开投屏");
    }

    public async Task ToggleStreamingAsync(DeviceViewModel dev)
    {
        if (dev.IsStreaming)
            await StopStreamingAsync(dev);
        else
            await StartStreamingAsync(dev, testPattern: false);
    }

    // ---- Zero-reconnect live hot-update forwarders ----

    public bool TryHotUpdateOrientation(DeviceViewModel dev)
    {
        if (!IsActiveStreamingDevice(dev)) return false;
        if (_streamer.TryUpdateOrientation(dev.OrientationMode))
        {
            Settings.AppendLog($"已热更新屏幕方向：{DeviceViewModel.OrientationLabels[dev.OrientationMode]}");
            return true;
        }
        return false;
    }

    public bool TryHotUpdateInputMask(DeviceViewModel dev)
    {
        if (!IsActiveStreamingDevice(dev)) return false;
        byte mask = StreamerService.ComputeInputMask(dev.Model);
        if (_streamer.TryUpdateInputMask(mask))
        {
            Settings.AppendLog($"已热更新输入回传掩码：0x{mask:X2}（{dev.InputForwardingSummary}）");
            return true;
        }
        return false;
    }

    public bool TryHotUpdateColorConfig(DeviceViewModel dev)
    {
        if (!IsActiveStreamingDevice(dev)) return false;
        int nits = dev.EnableHdr && dev.Model.MaxLuminanceNits > 0 ? dev.Model.MaxLuminanceNits : 0;
        if (_streamer.TryUpdateColorConfig(dev.ColorGamutIndex, dev.GammaIndex, nits))
        {
            Settings.AppendLog($"已热更新色彩参数：{DeviceViewModel.ColorGamutLabels[dev.ColorGamutIndex]} · {DeviceViewModel.GammaLabels[dev.GammaIndex]}");
            return true;
        }
        return false;
    }

    public bool TryHotUpdateAudioBuffer(DeviceViewModel dev)
    {
        if (!IsActiveStreamingDevice(dev)) return false;
        ushort ms = dev.AudioBufferMs;
        if (_streamer.TryUpdateAudioBufferMs(ms))
        {
            Settings.AppendLog($"已热更新音频缓冲：{DeviceViewModel.AudioBufferLabels[dev.AudioBufferLevel]}");
            return true;
        }
        return false;
    }

    private bool IsActiveStreamingDevice(DeviceViewModel dev) =>
        dev.IsStreaming &&
        _streamingSerial is not null &&
        string.Equals(_streamingSerial, dev.Serial, StringComparison.OrdinalIgnoreCase);

    public void SyncHotplugTracker()
    {
        bool wasRunning = _tracker.IsRunning;
        _tracker.UpdateRequirement(true);
        if (!wasRunning)
        {
            Settings.AppendLog("已开启实时设备连接监听 (ADB host:track-devices)");
        }
    }

    public void RemoveDevice(DeviceViewModel dev)
    {
        if (dev.IsStreaming)
        {
            _ = StopStreamingAsync(dev);
        }
        _registry.Devices.Remove(dev.Model);
        _deviceCache.Remove(dev.Serial);
        SaveRegistry();
        SyncHotplugTracker();
        Settings.AppendLog($"移除设备档案：{dev.ShortTitle}");
        RebuildDeviceCollections(preferSerial: null);
    }

    public void NotifyDeviceMetadataChanged(DeviceViewModel dev)
    {
        RebuildDeviceCollections(preferSerial: dev.Serial);
    }

    public void OnWizardCompleted(DeviceViewModel dev, bool saved)
    {
        SyncHotplugTracker();
        dev.RefreshFromModel();
        if (saved)
        {
            RebuildDeviceCollections(preferSerial: dev.Serial);
        }
    }

    public void OnHostBenchmarkCompleted(bool saved)
    {
        if (!saved) return;
        Settings.NotifyHostBenchmarkUpdated();
        foreach (var vm in _deviceCache.Values)
        {
            vm.RecalculateEstimate();
        }
    }

    public DeviceViewModel? FindDeviceBySerial(string serial) =>
        _deviceCache.TryGetValue(serial, out var vm) ? vm : null;

    private void RebuildDeviceCollections(string? preferSerial)
    {
        var activeSerials = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        ConnectedDevices.Clear();
        SavedDevices.Clear();

        foreach (var model in _registry.Devices)
        {
            activeSerials.Add(model.Serial);
            if (!_deviceCache.TryGetValue(model.Serial, out var vm) || !ReferenceEquals(vm.Model, model))
            {
                bool wasStreaming = string.Equals(_streamingSerial, model.Serial, StringComparison.OrdinalIgnoreCase);
                vm = new DeviceViewModel(model, this);
                if (wasStreaming) vm.SetStreamingStartedState(testPattern: false);
                _deviceCache[model.Serial] = vm;
            }
            else
            {
                vm.RefreshFromModel();
            }

            if (model.IsConnected)
                ConnectedDevices.Add(vm);
            else
                SavedDevices.Add(vm);
        }

        foreach (var key in _deviceCache.Keys.Where(k => !activeSerials.Contains(k)).ToList())
        {
            _deviceCache.Remove(key);
        }

        DeviceViewModel? nextSelected = null;
        if (!string.IsNullOrEmpty(preferSerial) && _deviceCache.TryGetValue(preferSerial, out var preferred))
        {
            nextSelected = preferred;
        }
        nextSelected ??= ConnectedDevices.FirstOrDefault() ?? SavedDevices.FirstOrDefault();

        SelectedDevice = nextSelected;
        DeviceListRebuilt?.Invoke();
    }

    private void OnStreamerTelemetry(TelemetrySample sample) =>
        _dispatchToUi(() => OnLiveTelemetry(sample));

    private void OnStreamerLog(string line) =>
        _dispatchToUi(() =>
        {
            if (_currentSessionLogs.Count >= 120) _currentSessionLogs.RemoveAt(0);
            _currentSessionLogs.Add(line);
            Settings.AppendLog(line);
        });

    private void OnStreamerStateChanged(string serial, PwSessionState state, int errorCode, string message) =>
        _dispatchToUi(() => HandleSessionStateChanged(serial, state, errorCode, message));

    private void OnTrackerOnlineChanged(IReadOnlyCollection<string> online) =>
        _dispatchToUi(() => _ = OnOnlineDevicesChangedAsync(online));

    private void OnTrackerBecameOnline(IReadOnlyList<string> serials) =>
        _dispatchToUi(() => _ = OnDevicesBecameOnlineAsync(serials));

    private void OnLiveTelemetry(TelemetrySample sample)
    {
        if (_disposed || _streamingSerial is null || !_deviceCache.TryGetValue(_streamingSerial, out var dev)) return;
        dev.UpdateLiveTelemetry(sample);
        LiveTelemetrySampled?.Invoke(dev, sample);
    }

    private void HandleSessionStateChanged(string serial, PwSessionState state, int errorCode, string message)
    {
        if (_disposed || !string.Equals(_streamingSerial, serial, StringComparison.OrdinalIgnoreCase)) return;

        if (!_deviceCache.TryGetValue(serial, out var dev)) return;

        switch (state)
        {
            case PwSessionState.Connecting:
                dev.UpdateConnectionStatus("正在连接设备客户端...");
                break;
            case PwSessionState.Reconnecting:
                dev.UpdateConnectionStatus("连接中断，正在重连...");
                break;
            case PwSessionState.Streaming:
                dev.UpdateConnectionStatus("已连接，等待实时遥测...");
                break;
            case PwSessionState.Stopped:
            case PwSessionState.Error:
                _streamingSerial = null;
                string? subtitle = state == PwSessionState.Error
                    ? (string.IsNullOrWhiteSpace(message) ? $"投屏异常结束 (code {errorCode})" : message)
                    : (string.IsNullOrWhiteSpace(message) ? null : message);
                dev.ResetTelemetryStatus(overrideSubtitle: subtitle);
                TelemetryResetRequested?.Invoke(dev);
                TrayTooltip = "PyrowaveDisplay";
                bool isFailure = state == PwSessionState.Error ||
                                 (state == PwSessionState.Stopped && errorCode == (int)PwErrorCode.NotConnected);
                if (isFailure)
                {
                    StreamFailureReported?.Invoke(dev, subtitle ?? message, string.Join("\n", _currentSessionLogs));
                }
                break;
        }
    }

    private async Task OnOnlineDevicesChangedAsync(IReadOnlyCollection<string> currentOnline)
    {
        if (_streamingSerial is not null && !currentOnline.Contains(_streamingSerial, StringComparer.OrdinalIgnoreCase))
        {
            Settings.AppendLog($"检测到设备断开：{_streamingSerial}");
            await StopStreamingAsync();
        }
        await RefreshAllAsync(isStartup: false);
    }

    private async Task OnDevicesBecameOnlineAsync(IReadOnlyList<string> newlyOnlineSerials)
    {
        Settings.AppendLog($"检测到设备接入：{string.Join(", ", newlyOnlineSerials)}");
        await RefreshAllAsync(isStartup: false);

        if (_streamer.IsStreaming) return;
        bool headless = _registry.AutoStartHeadless && SystemIntegration.IsHeadless() && IsSudoVdaReady;

        foreach (var serial in newlyOnlineSerials)
        {
            var dev = ConnectedDevices.FirstOrDefault(d =>
                string.Equals(d.Serial, serial, StringComparison.OrdinalIgnoreCase));
            if (dev is not null && (dev.AutoConnectOnPlug || headless))
            {
                Settings.AppendLog(headless
                    ? $"无头模式触发自动投屏：{dev.ShortTitle}"
                    : $"热插拔自动投屏：{dev.ShortTitle}");
                await StartStreamingAsync(dev, testPattern: false);
                break;
            }
        }
    }

    public void Shutdown()
    {
        if (_disposed) return;
        _disposed = true;

        _streamer.TelemetryReceived -= OnStreamerTelemetry;
        _streamer.LogLineReceived -= OnStreamerLog;
        _streamer.SessionStateChanged -= OnStreamerStateChanged;
        _tracker.OnlineDevicesChanged -= OnTrackerOnlineChanged;
        _tracker.DevicesBecameOnline -= OnTrackerBecameOnline;

        _tracker.Dispose();
        _streamer.StopSync();
        _streamer.Dispose();
        _refreshGate.Dispose();
    }

    public void Dispose() => Shutdown();
}
