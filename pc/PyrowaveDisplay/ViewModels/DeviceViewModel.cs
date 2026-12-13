using System;
using System.Collections.Generic;
using System.Linq;
using System.Runtime.CompilerServices;
using System.Threading.Tasks;
using System.Windows.Input;
using PyrowaveDisplay.Models;
using PyrowaveDisplay.Native;
using PyrowaveDisplay.Services;

namespace PyrowaveDisplay.ViewModels;

internal sealed class DeviceViewModel : ObservableObject
{
    public static readonly string[] OrientationLabels =
    [
        "自动 (传感器)",
        "横屏 (0°)",
        "横屏倒置 (180°)",
        "竖屏 (90°)",
        "竖屏倒置 (270°)"
    ];

    public static readonly string[] DisplayModeLabels = ["扩展副屏", "镜像主屏", "仅音频", "音频与外设回传"];
    public static readonly string[] ChromaLabels = ["4:4:4 Full", "4:2:0 Full"];
    public static readonly string[] ColorGamutLabels = ["标准 (sRGB / BT.709)", "广色域 (P3 / BT.2020)"];
    public static readonly string[] GammaLabels = ["标准 (sRGB / PQ)", "Gamma 2.2 (暗部校正)"];
    public static readonly string[] VddBackendLabels = ["自动", "SudoVDA", "Sunshine VDD"];
    public static readonly string[] InFlightLabels = ["1 帧", "2 帧"];
    public static readonly ushort[] AudioBufferMsTable = [15, 25, 40, 65, 100, 130, 165, 200];
    public static readonly string[] AudioBufferLabels =
    [
        "1 档 · 15 ms（极低延迟）",
        "2 档 · 25 ms（超低延迟）",
        "3 档 · 40 ms（低延迟）",
        "4 档 · 65 ms（较低延迟）",
        "5 档 · 100 ms（默认平衡）",
        "6 档 · 130 ms（稳定抗抖动）",
        "7 档 · 165 ms（强缓冲）",
        "8 档 · 200 ms（最大稳态）"
    ];

    private readonly MainViewModel _main;
    private readonly AsyncRelayCommand _toggleStreamCommand;
    private readonly AsyncRelayCommand _applyAndReconnectCommand;
    private readonly RelayCommand _toggleBitrateModeCommand;
    private readonly AsyncRelayCommand _sendTestPatternCommand;
    private readonly RelayCommand _saveDisplayNameCommand;
    private readonly RelayCommand _removeDeviceCommand;

    private bool _isStreaming;
    private bool _isTestPattern;
    private bool _isBusy;
    private bool _isInstallingApk;
    private bool _dismissedOutdatedApkBanner;
    private string? _apkBannerNote;
    private bool _hasPendingChanges;
    private string _statusSubtitle = "";
    private string _perfMonitorSummary = "连接后查看本机编码、链路传输、设备解码延迟与实时码率曲线";

    private int _chromaIndex = 1; // 0 = 4:4:4 Full, 1 = 4:2:0 Full (default)
    private int _vddBackendIndex;
    private int _inFlightIndex = 1;
    private string _editableDisplayName;

    private string _bitrateSummary = "";
    private string _feasibilityBadgeText = "可用";
    private FeasibilityLevel _feasibilityLevel = FeasibilityLevel.Available;
    private string _feasibilitySummary = "";

    public DeviceProfile Model { get; }

    public DeviceViewModel(DeviceProfile model, MainViewModel main)
    {
        Model = model;
        _main = main;
        _editableDisplayName = model.DisplayName;

        _toggleStreamCommand = new AsyncRelayCommand(() => _main.ToggleStreamingAsync(this), () => CanConnect);
        _applyAndReconnectCommand = new AsyncRelayCommand(async () =>
        {
            HasPendingChanges = false;
            await _main.StartStreamingAsync(this, testPattern: false);
        }, () => IsConnected && !IsBusy && !IsInstallingApk);
        _toggleBitrateModeCommand = new RelayCommand(ToggleBitrateMode, () => CanSelectVideoOptions);
        _sendTestPatternCommand = new AsyncRelayCommand(async () =>
        {
            _main.Settings.AppendLog($"发送校准测试图 -> {ShortTitle}");
            await _main.StartStreamingAsync(this, testPattern: true);
        }, () => IsConnected && !IsBusy && !IsInstallingApk);
        _saveDisplayNameCommand = new RelayCommand(SaveDisplayName);
        _removeDeviceCommand = new RelayCommand(() => _main.RemoveDevice(this));

        _statusSubtitle = BuildIdleSubtitle();
        RecalculateEstimate();
    }

    public string Serial => Model.Serial;
    public string ShortTitle => Model.ShortTitle;
    public bool IsConnected => Model.IsConnected;
    public bool IsWireless => Model.IsWireless;
    public bool SupportsHdr => Model.SupportsHdr;

    public string LinkSpeedSummary
    {
        get
        {
            if (Model.MeasuredLinkMbps >= 10.0)
            {
                string prefix = Model.IsWireless
                    ? (string.IsNullOrWhiteSpace(Model.WifiStandard) ? "无线 ADB" : $"无线 ADB · {Model.WifiStandard}")
                    : (string.IsNullOrWhiteSpace(Model.UsbSpeed) ? "USB" : Model.UsbSpeed.Split('(')[0].Trim());
                string rtt = Model.MeasuredLinkRttMs > 0 ? $" · RTT {Model.MeasuredLinkRttMs:0.0} ms" : "";
                return $"{prefix} · 实测 {Model.MeasuredLinkMbps:0} Mbps{rtt}";
            }
            return Model.UsbSpeed;
        }
    }

    public bool IsPhoneFormFactor
    {
        get
        {
            int hi = Math.Max(Model.NativeWidth, Model.NativeHeight);
            int lo = Math.Min(Model.NativeWidth, Model.NativeHeight);
            return lo > 0 && (double)hi / lo > (17.0 / 9.0);
        }
    }

    public List<int> SortedRefreshRates => Model.SupportedRefreshRates.OrderByDescending(x => x).ToList();
    public IReadOnlyList<string> ResolutionItems => Model.Resolutions.Select(r => r.ToString()).ToList();
    public IReadOnlyList<string> RefreshRateItems => SortedRefreshRates.Select(hz => $"{hz} Hz").ToList();

    public string RefreshRateHint
    {
        get
        {
            var rates = SortedRefreshRates;
            return rates.Count > 1
                ? $"设备支持 {rates.Min()}–{rates.Max()} Hz"
                : $"设备刷新率 {rates.FirstOrDefault(60)} Hz";
        }
    }

    public string HdrHint => Model.SupportsHdr
        ? $"支持 {string.Join(" / ", Model.HdrFormats)} · 峰值 {Model.MaxLuminanceNits} nits"
        : "当前设备不支持 HDR，使用 SDR 全范围输出";

    public string DeviceArchiveDescription => $"序列号 {Model.Serial} · 共 {Model.Resolutions.Count} 项分辨率";

    public bool IsStreaming
    {
        get => _isStreaming;
        internal set
        {
            if (SetProperty(ref _isStreaming, value))
            {
                if (!value)
                {
                    _isTestPattern = false;
                    HasPendingChanges = false;
                }
                OnPropertyChanged(nameof(StatusTitle));
                OnPropertyChanged(nameof(PrimaryActionText));
                OnPropertyChanged(nameof(CanRunWizard));
                NotifyCommands();
            }
        }
    }

    public bool IsTestPattern
    {
        get => _isTestPattern;
        internal set
        {
            if (SetProperty(ref _isTestPattern, value))
            {
                OnPropertyChanged(nameof(StatusTitle));
            }
        }
    }

    public bool IsBusy
    {
        get => _isBusy;
        internal set
        {
            if (SetProperty(ref _isBusy, value))
            {
                OnPropertyChanged(nameof(StatusTitle));
                OnPropertyChanged(nameof(CanConnect));
                OnPropertyChanged(nameof(CanRunWizard));
                NotifyCommands();
            }
        }
    }

    public bool IsInstallingApk
    {
        get => _isInstallingApk;
        private set
        {
            if (SetProperty(ref _isInstallingApk, value))
            {
                OnPropertyChanged(nameof(StatusTitle));
                OnPropertyChanged(nameof(CanConnect));
                OnPropertyChanged(nameof(CanRunWizard));
                OnPropertyChanged(nameof(ApkBannerButtonText));
                NotifyCommands();
            }
        }
    }

    public bool ClientApkInstalled => Model.ClientApkInstalled;
    public bool IsClientApkOutdated => Model.ClientApkInstalled && Model.ClientApkVersionCode < DeviceProbeService.BundledApkVersionCode;
    public bool ApkBannerVisible => IsConnected && (!ClientApkInstalled || (IsClientApkOutdated && !_dismissedOutdatedApkBanner));
    public bool ApkBannerIsWarning => !ClientApkInstalled;

    public string ApkBannerTitle => !ClientApkInstalled
        ? "设备尚未安装 Pyrowave 客户端"
        : "检测到客户端可更新";

    public string ApkBannerMessage
    {
        get
        {
            if (!string.IsNullOrEmpty(_apkBannerNote)) return _apkBannerNote;
            if (!ClientApkInstalled)
                return $"请先在设备上安装 Android 接收端客户端（v{DeviceProbeService.BundledApkVersionName}），否则无法建立投屏连接。";
            return $"设备当前客户端为 v{Model.ClientApkVersionName}，内置版本为 v{DeviceProbeService.BundledApkVersionName}，建议更新以获得最佳兼容性。";
        }
    }

    public string ApkBannerButtonText => IsInstallingApk
        ? "正在安装..."
        : (!ClientApkInstalled ? "一键安装客户端" : "更新客户端");

    public void DismissOutdatedApkBanner()
    {
        if (_dismissedOutdatedApkBanner) return;
        _dismissedOutdatedApkBanner = true;
        OnPropertyChanged(nameof(ApkBannerVisible));
    }

    public void ApplyApkProbeResult(bool installed, string verName, int verCode)
    {
        Model.ClientApkInstalled = installed;
        Model.ClientApkVersionName = verName;
        Model.ClientApkVersionCode = verCode;
        if (installed && verCode >= DeviceProbeService.BundledApkVersionCode)
        {
            _apkBannerNote = null;
        }
        _main.SaveRegistry();
        NotifyApkStateChanged();
        RecalculateEstimate();
    }

    public async Task<(bool Success, string Message)> InstallClientApkAsync()
    {
        if (!IsConnected)
            return (false, "设备未连接");
        if (IsInstallingApk)
            return (false, "正在安装客户端");

        string apkPath = DeviceProbeService.FindBundledApk();
        if (string.IsNullOrEmpty(apkPath))
        {
            const string err = "未在程序目录找到 usb-display-debug.apk";
            _apkBannerNote = $"安装失败：{err}";
            NotifyApkStateChanged();
            _main.Settings.AppendLog($"安装客户端失败 ({ShortTitle})：{err}");
            return (false, err);
        }

        IsInstallingApk = true;
        _apkBannerNote = "正在通过 ADB 推送并安装客户端，如手机弹出安装确认请在设备上允许...";
        NotifyApkStateChanged();
        _main.Settings.AppendLog($"正在为 {ShortTitle} 安装客户端...");

        try
        {
            var (ok, msg) = await DeviceProbeService.InstallOrUpdateApkAsync(
                Serial,
                apkPath,
                status => _main.DispatchToUi(() =>
                {
                    _apkBannerNote = status;
                    OnPropertyChanged(nameof(ApkBannerMessage));
                }));

            if (ok)
            {
                var (installed, verName, verCode) = await DeviceProbeService.ProbeApkVersionAsync(Serial);
                if (!installed)
                {
                    installed = true;
                    verName = DeviceProbeService.BundledApkVersionName;
                    verCode = DeviceProbeService.BundledApkVersionCode;
                }
                _apkBannerNote = null;
                ApplyApkProbeResult(installed, verName, verCode);
                _main.Settings.AppendLog($"{ShortTitle} 客户端安装成功 (v{Model.ClientApkVersionName})");
                return (true, $"安装成功 (v{Model.ClientApkVersionName})");
            }
            else
            {
                _apkBannerNote = $"安装失败：{msg}";
                NotifyApkStateChanged();
                _main.Settings.AppendLog($"{ShortTitle} 客户端安装失败：{msg}");
                return (false, msg);
            }
        }
        finally
        {
            IsInstallingApk = false;
            NotifyApkStateChanged();
        }
    }

    private void NotifyApkStateChanged()
    {
        OnPropertyChanged(nameof(ClientApkInstalled));
        OnPropertyChanged(nameof(IsClientApkOutdated));
        OnPropertyChanged(nameof(ApkBannerVisible));
        OnPropertyChanged(nameof(ApkBannerIsWarning));
        OnPropertyChanged(nameof(ApkBannerTitle));
        OnPropertyChanged(nameof(ApkBannerMessage));
        OnPropertyChanged(nameof(ApkBannerButtonText));
        OnPropertyChanged(nameof(WizardButtonText));
    }

    public bool CanConnect => IsConnected && !IsBusy && !IsInstallingApk;
    public bool CanRunWizard => !IsStreaming && !IsBusy && !IsInstallingApk;

    public string StatusTitle
    {
        get
        {
            if (IsInstallingApk) return "正在安装客户端...";
            if (IsBusy && !IsStreaming) return "正在连接...";
            if (!IsConnected) return "未连接";
            if (IsStreaming)
            {
                if (IsTestPattern) return "正在输出测试图";
                if (IsAudioOnlyMode) return "正在音频传输";
                if (IsAudioAndPeripheralsMode) return "正在音频与外设回传";
                return "正在投屏";
            }
            return "已就绪";
        }
    }

    public string PrimaryActionText => IsStreaming ? "断开" : "连接";

    public string StatusSubtitle
    {
        get => _statusSubtitle;
        private set => SetProperty(ref _statusSubtitle, value);
    }

    public string PerfMonitorSummary
    {
        get => _perfMonitorSummary;
        private set => SetProperty(ref _perfMonitorSummary, value);
    }

    public bool HasPendingChanges
    {
        get => _hasPendingChanges;
        set => SetProperty(ref _hasPendingChanges, value);
    }

    public bool CanUseVirtualDisplay => _main.IsSudoVdaReady;
    public bool IsAudioOnlyMode => DisplayModeIndex == 2;
    public bool IsAudioAndPeripheralsMode => DisplayModeIndex == 3;
    public bool IsHeadlessAudioMode => DisplayModeIndex is 2 or 3;
    public bool CanSelectVideoOptions => !IsHeadlessAudioMode;

    public string DisplayModeDescription
    {
        get
        {
            if (IsAudioOnlyMode)
                return "无画面模式：仅传输 48 kHz 无损音频，支持 Android 后台与锁屏持续播放（零 GPU 占用）";
            if (IsAudioAndPeripheralsMode)
                return "无画面模式：后台/锁屏播放无损音频，并后台独占设备外接键盘、鼠标与触控板";
            return CanUseVirtualDisplay
                ? "作为独立扩展显示器、镜像主屏，或仅传输音频与外设"
                : "SudoVDA 未就绪（扩展副屏不可用）；可使用镜像主屏、仅音频或音频与外设回传";
        }
    }

    public string VddBackendDescription => CanUseVirtualDisplay
        ? "创建虚拟扩展屏使用的驱动后端"
        : "需先安装 SudoVDA 驱动后才能使用虚拟扩展屏";

    public int DisplayModeIndex
    {
        get
        {
            int raw = Math.Clamp(Model.DisplayModeIndex, 0, DisplayModeLabels.Length - 1);
            if (raw == 0 && !CanUseVirtualDisplay) return 1;
            return raw;
        }
        set
        {
            int clamped = Math.Clamp(value, 0, DisplayModeLabels.Length - 1);
            if (clamped == 0 && !CanUseVirtualDisplay)
            {
                OnPropertyChanged();
                return;
            }
            if (Model.DisplayModeIndex == clamped) return;
            Model.DisplayModeIndex = clamped;
            OnPropertyChanged();
            OnPropertyChanged(nameof(IsAudioOnlyMode));
            OnPropertyChanged(nameof(IsAudioAndPeripheralsMode));
            OnPropertyChanged(nameof(IsHeadlessAudioMode));
            OnPropertyChanged(nameof(CanSelectVideoOptions));
            OnPropertyChanged(nameof(DisplayModeDescription));
            OnPropertyChanged(nameof(StatusTitle));
            _toggleBitrateModeCommand.NotifyCanExecuteChanged();
            _main.SaveRegistry();
            RecalculateEstimate();
            MarkPendingIfStreaming();
        }
    }

    public void NotifyHostCapabilitiesChanged()
    {
        OnPropertyChanged(nameof(CanUseVirtualDisplay));
        OnPropertyChanged(nameof(DisplayModeIndex));
        OnPropertyChanged(nameof(IsAudioOnlyMode));
        OnPropertyChanged(nameof(IsAudioAndPeripheralsMode));
        OnPropertyChanged(nameof(IsHeadlessAudioMode));
        OnPropertyChanged(nameof(CanSelectVideoOptions));
        OnPropertyChanged(nameof(DisplayModeDescription));
        OnPropertyChanged(nameof(VddBackendDescription));
        RecalculateEstimate();
    }

    public int SelectedResolutionIndex
    {
        get => Model.Resolutions.Count > 0 ? Math.Clamp(Model.SelectedResolutionIndex, 0, Model.Resolutions.Count - 1) : 0;
        set
        {
            int clamped = Model.Resolutions.Count > 0 ? Math.Clamp(value, 0, Model.Resolutions.Count - 1) : 0;
            if (Model.SelectedResolutionIndex == clamped) return;
            Model.SelectedResolutionIndex = clamped;
            OnPropertyChanged();
            _main.SaveRegistry();
            RecalculateEstimate();
            MarkPendingIfStreaming();
        }
    }

    public int SelectedRefreshIndex
    {
        get
        {
            var rates = SortedRefreshRates;
            if (rates.Count == 0) return 0;
            int savedHz = Model.SelectedRefreshHz > 0 ? Model.SelectedRefreshHz : Model.CurrentRefreshHz;
            int idx = rates.IndexOf(savedHz);
            return idx >= 0 ? idx : 0;
        }
        set
        {
            var rates = SortedRefreshRates;
            if (value < 0 || value >= rates.Count) return;
            int hz = rates[value];
            if (Model.SelectedRefreshHz == hz) return;
            Model.SelectedRefreshHz = hz;
            OnPropertyChanged();
            _main.SaveRegistry();
            RecalculateEstimate();
            MarkPendingIfStreaming();
        }
    }

    public int ActiveRefreshHz
    {
        get
        {
            var rates = SortedRefreshRates;
            int idx = SelectedRefreshIndex;
            return idx >= 0 && idx < rates.Count ? rates[idx] : (Model.CurrentRefreshHz > 0 ? Model.CurrentRefreshHz : 60);
        }
    }

    public bool EnableHdr
    {
        get => Model.SupportsHdr && (Model.EnableHdr ?? false);
        set
        {
            bool effective = Model.SupportsHdr && value;
            if (Model.EnableHdr == effective) return;
            Model.EnableHdr = effective;
            OnPropertyChanged();
            _main.SaveRegistry();
            RecalculateEstimate();
            MarkPendingIfStreaming();
        }
    }

    public bool EnableAudio
    {
        get => Model.EnableAudio;
        set
        {
            if (Model.EnableAudio == value) return;
            Model.EnableAudio = value;
            OnPropertyChanged();
            _main.SaveRegistry();
            RecalculateEstimate();
            MarkPendingIfStreaming();
        }
    }

    // Zero-reconnect live hot-update: 8-level Audio Buffer
    public int AudioBufferLevel
    {
        get => Math.Clamp(Model.AudioBufferLevel, 0, AudioBufferLabels.Length - 1);
        set
        {
            int clamped = Math.Clamp(value, 0, AudioBufferLabels.Length - 1);
            if (Model.AudioBufferLevel == clamped) return;
            Model.AudioBufferLevel = clamped;
            OnPropertyChanged();
            OnPropertyChanged(nameof(AudioBufferMs));
            _main.SaveRegistry();
            if (!_main.TryHotUpdateAudioBuffer(this))
            {
                MarkPendingIfStreaming();
            }
        }
    }

    public ushort AudioBufferMs => AudioBufferMsTable[AudioBufferLevel];

    // Zero-reconnect live hot-update: Color Gamut
    public int ColorGamutIndex
    {
        get => Math.Clamp(Model.ColorGamutMode, 0, ColorGamutLabels.Length - 1);
        set
        {
            int clamped = Math.Clamp(value, 0, ColorGamutLabels.Length - 1);
            if (Model.ColorGamutMode == clamped) return;
            Model.ColorGamutMode = clamped;
            OnPropertyChanged();
            _main.SaveRegistry();
            if (!_main.TryHotUpdateColorConfig(this))
            {
                MarkPendingIfStreaming();
            }
        }
    }

    // Zero-reconnect live hot-update: Gamma
    public int GammaIndex
    {
        get => Math.Clamp(Model.GammaMode, 0, GammaLabels.Length - 1);
        set
        {
            int clamped = Math.Clamp(value, 0, GammaLabels.Length - 1);
            if (Model.GammaMode == clamped) return;
            Model.GammaMode = clamped;
            OnPropertyChanged();
            _main.SaveRegistry();
            if (!_main.TryHotUpdateColorConfig(this))
            {
                MarkPendingIfStreaming();
            }
        }
    }

    public bool ManualBitrateMode
    {
        get => Model.ManualBitrateMode;
        private set
        {
            if (Model.ManualBitrateMode == value) return;
            Model.ManualBitrateMode = value;
            OnPropertyChanged();
            OnPropertyChanged(nameof(BitrateSliderMinimum));
            OnPropertyChanged(nameof(BitrateSliderMaximum));
            OnPropertyChanged(nameof(BitrateSliderValue));
            OnPropertyChanged(nameof(BitrateModeButtonText));
            OnPropertyChanged(nameof(BitrateModeTooltip));
        }
    }

    public double BitrateOffsetPercent
    {
        get => Model.BitrateOffsetPercent;
        set
        {
            double rounded = Math.Clamp(Math.Round(value / 5.0) * 5.0, -100.0, 100.0);
            if (Math.Abs(Model.BitrateOffsetPercent - rounded) < 0.001) return;
            Model.BitrateOffsetPercent = rounded;
            OnPropertyChanged();
            OnPropertyChanged(nameof(BitrateSliderValue));
            _main.SaveRegistry();
            RecalculateEstimate();
            MarkPendingIfStreaming();
        }
    }

    public double ManualBitrateMbps
    {
        get => Model.ManualBitrateMbps;
        set
        {
            double clamped = Math.Clamp(value, PerformanceModel.MinManualMbps, PerformanceModel.MaxManualMbps);
            if (Math.Abs(Model.ManualBitrateMbps - clamped) < 0.001) return;
            Model.ManualBitrateMbps = clamped;
            OnPropertyChanged();
            OnPropertyChanged(nameof(BitrateSliderValue));
            _main.SaveRegistry();
            RecalculateEstimate();
            MarkPendingIfStreaming();
        }
    }

    public double BitrateSliderMinimum => ManualBitrateMode ? 0.0 : -100.0;
    public double BitrateSliderMaximum => ManualBitrateMode ? 1000.0 : 100.0;

    public double BitrateSliderValue
    {
        get => ManualBitrateMode
            ? PerformanceModel.ManualMbpsToSlider(Model.ManualBitrateMbps)
            : Math.Clamp(Model.BitrateOffsetPercent, -100.0, 100.0);
        set
        {
            if (ManualBitrateMode)
                ManualBitrateMbps = PerformanceModel.SliderToManualMbps(value);
            else
                BitrateOffsetPercent = value;
        }
    }

    public string BitrateModeButtonText => ManualBitrateMode ? "按推荐" : "自定义";
    public string BitrateModeTooltip => ManualBitrateMode
        ? "切换回按推荐值百分比偏移调节"
        : "切换为 10–3200 Mbps 对数手动码率滑块";

    public string BitrateSummary
    {
        get => _bitrateSummary;
        private set => SetProperty(ref _bitrateSummary, value);
    }

    public string FeasibilityBadgeText
    {
        get => _feasibilityBadgeText;
        private set => SetProperty(ref _feasibilityBadgeText, value);
    }

    public FeasibilityLevel FeasibilityLevel
    {
        get => _feasibilityLevel;
        private set => SetProperty(ref _feasibilityLevel, value);
    }

    public string FeasibilitySummary
    {
        get => _feasibilitySummary;
        private set => SetProperty(ref _feasibilitySummary, value);
    }

    public string WizardButtonText => !Model.ClientApkInstalled
        ? "安装客户端并配置"
        : (Model.ClientApkVersionCode < DeviceProbeService.BundledApkVersionCode ? "更新客户端并配置" : "配置向导");

    public string InputForwardingSummary
    {
        get
        {
            var on = new List<string>();
            if (Model.EnableTouchInput) on.Add("多点触控");
            if (Model.EnableStylusInput) on.Add("手写笔");
            if (Model.EnableKeyboardInput) on.Add("键盘");
            if (Model.EnableMouseTrackpadInput) on.Add("鼠标/触控板");
            if (Model.EnableGamepadInput) on.Add("手柄");
            return on.Count > 0 ? $"已启用：{string.Join(" · ", on)}" : "已全部关闭";
        }
    }

    // Zero-reconnect live hot-update: Input Forwarding
    public bool EnableTouchInput
    {
        get => Model.EnableTouchInput;
        set { if (Model.EnableTouchInput != value) { Model.EnableTouchInput = value; OnInputPreferenceChanged(); } }
    }

    public bool EnableStylusInput
    {
        get => Model.EnableStylusInput;
        set { if (Model.EnableStylusInput != value) { Model.EnableStylusInput = value; OnInputPreferenceChanged(); } }
    }

    public bool EnableKeyboardInput
    {
        get => Model.EnableKeyboardInput;
        set { if (Model.EnableKeyboardInput != value) { Model.EnableKeyboardInput = value; OnInputPreferenceChanged(); } }
    }

    public bool EnableMouseTrackpadInput
    {
        get => Model.EnableMouseTrackpadInput;
        set { if (Model.EnableMouseTrackpadInput != value) { Model.EnableMouseTrackpadInput = value; OnInputPreferenceChanged(); } }
    }

    public bool EnableGamepadInput
    {
        get => Model.EnableGamepadInput;
        set { if (Model.EnableGamepadInput != value) { Model.EnableGamepadInput = value; OnInputPreferenceChanged(); } }
    }

    public bool AutoConnectOnPlug
    {
        get => Model.AutoConnectOnPlug;
        set
        {
            if (Model.AutoConnectOnPlug == value) return;
            Model.AutoConnectOnPlug = value;
            OnPropertyChanged();
            _main.SaveRegistry();
            _main.SyncHotplugTracker();
            _main.Settings.AppendLog($"{ShortTitle} 连接后自动投屏：{(value ? "开" : "关")}");
        }
    }

    public int ChromaIndex
    {
        get => _chromaIndex;
        set
        {
            if (SetProperty(ref _chromaIndex, Math.Clamp(value, 0, ChromaLabels.Length - 1)))
            {
                RecalculateEstimate();
                MarkPendingIfStreaming();
            }
        }
    }

    public int VddBackendIndex
    {
        get => _vddBackendIndex;
        set
        {
            if (SetProperty(ref _vddBackendIndex, Math.Clamp(value, 0, VddBackendLabels.Length - 1)))
            {
                MarkPendingIfStreaming();
            }
        }
    }

    public int InFlightIndex
    {
        get => _inFlightIndex;
        set
        {
            if (SetProperty(ref _inFlightIndex, Math.Clamp(value, 0, InFlightLabels.Length - 1)))
            {
                RecalculateEstimate();
                MarkPendingIfStreaming();
            }
        }
    }

    // Zero-reconnect live hot-update: Orientation
    public int OrientationMode
    {
        get => Math.Clamp(Model.OrientationMode, 0, OrientationLabels.Length - 1);
        set
        {
            int clamped = Math.Clamp(value, 0, OrientationLabels.Length - 1);
            if (Model.OrientationMode == clamped) return;
            Model.OrientationMode = clamped;
            OnPropertyChanged();
            _main.SaveRegistry();
            if (!_main.TryHotUpdateOrientation(this))
            {
                MarkPendingIfStreaming();
            }
        }
    }

    public string EditableDisplayName
    {
        get => _editableDisplayName;
        set => SetProperty(ref _editableDisplayName, value);
    }

    public ICommand ToggleStreamCommand => _toggleStreamCommand;
    public ICommand ApplyAndReconnectCommand => _applyAndReconnectCommand;
    public ICommand ToggleBitrateModeCommand => _toggleBitrateModeCommand;
    public ICommand SendTestPatternCommand => _sendTestPatternCommand;
    public ICommand SaveDisplayNameCommand => _saveDisplayNameCommand;
    public ICommand RemoveDeviceCommand => _removeDeviceCommand;

    private void OnInputPreferenceChanged([CallerMemberName] string? prop = null)
    {
        OnPropertyChanged(prop);
        OnPropertyChanged(nameof(InputForwardingSummary));
        _main.SaveRegistry();
        if (!_main.TryHotUpdateInputMask(this))
        {
            MarkPendingIfStreaming();
        }
    }

    private void ToggleBitrateMode()
    {
        if (!Model.ManualBitrateMode)
        {
            var est = ComputeEstimate();
            Model.ManualBitrateMbps = est.EffectiveBitrateMbps;
            ManualBitrateMode = true;
        }
        else
        {
            ManualBitrateMode = false;
        }
        _main.SaveRegistry();
        RecalculateEstimate();
        MarkPendingIfStreaming();
    }

    private void SaveDisplayName()
    {
        var next = _editableDisplayName.Trim();
        if (string.IsNullOrEmpty(next)) return;
        Model.DisplayName = next;
        _editableDisplayName = next;
        OnPropertyChanged(nameof(EditableDisplayName));
        OnPropertyChanged(nameof(ShortTitle));
        _main.SaveRegistry();
        _main.Settings.AppendLog($"更新设备名称：{next}");
        _main.NotifyDeviceMetadataChanged(this);
    }

    private void MarkPendingIfStreaming()
    {
        if (IsStreaming) HasPendingChanges = true;
    }

    private void NotifyCommands()
    {
        _toggleStreamCommand.NotifyCanExecuteChanged();
        _applyAndReconnectCommand.NotifyCanExecuteChanged();
        _sendTestPatternCommand.NotifyCanExecuteChanged();
    }

    public LoadEstimate ComputeEstimate()
    {
        var res = (Model.SelectedResolutionIndex >= 0 && Model.SelectedResolutionIndex < Model.Resolutions.Count)
            ? Model.Resolutions[Model.SelectedResolutionIndex]
            : new ResolutionPreset { Width = Model.NativeWidth, Height = Model.NativeHeight };

        int effW = res.Width;
        int effH = res.Height;
        bool mirrorMode = !CanUseVirtualDisplay || DisplayModeIndex == 1;
        if (mirrorMode && _main.HostEnv.PrimaryDisplayWidth > 0 && _main.HostEnv.PrimaryDisplayHeight > 0)
        {
            int srcW = _main.HostEnv.PrimaryDisplayWidth;
            int srcH = _main.HostEnv.PrimaryDisplayHeight;
            int boxW = res.Width;
            int boxH = res.Height;
            if ((srcW >= srcH && boxW < boxH) || (srcW < srcH && boxW > boxH))
            {
                (boxW, boxH) = (boxH, boxW);
            }
            double scale = Math.Min(1.0, Math.Min((double)boxW / srcW, (double)boxH / srcH));
            effW = Math.Max(16, ((int)Math.Round(srcW * scale)) & ~1);
            effH = Math.Max(16, ((int)Math.Round(srcH * scale)) & ~1);
        }

        int fps = ActiveRefreshHz;
        bool c444 = ChromaIndex == 0;
        bool hdr = EnableHdr;
        int inFlight = InFlightIndex == 1 ? 2 : 1;

        double linkMax = PerformanceModel.EstimateLinkMbps(Model);
        return PerformanceModel.Estimate(
            effW, effH, fps, c444, hdr,
            _main.HostMaxEncodeEqMPix, Model.MaxDecodeEqMPix, linkMax,
            inFlight, Model.ManualBitrateMode, Model.BitrateOffsetPercent, Model.ManualBitrateMbps,
            EnableAudio, Model.IsWireless);
    }

    public void RecalculateEstimate()
    {
        string apkTag = !Model.IsConnected
            ? "离线档案"
            : (!Model.ClientApkInstalled
                ? "未安装客户端"
                : (Model.ClientApkVersionCode < DeviceProbeService.BundledApkVersionCode
                    ? $"客户端 v{Model.ClientApkVersionName} (可更新)"
                    : $"客户端 v{Model.ClientApkVersionName}"));

        if (IsHeadlessAudioMode)
        {
            BitrateSummary = IsAudioAndPeripheralsMode
                ? "无画面模式 · 48 kHz 无损音频 (~1.54 Mbps) + 后台外设回传"
                : "无画面模式 · 仅传输 48 kHz 无损音频 (~1.54 Mbps)";
            FeasibilityLevel = FeasibilityLevel.Available;
            FeasibilityBadgeText = "可用";
            FeasibilitySummary = $"无画面模式 · 零 GPU 占用 · 仅约 1.6 Mbps 音频带宽 · {apkTag}";
            OnPropertyChanged(nameof(WizardButtonText));
            return;
        }

        var est = ComputeEstimate();
        string linkLabel = Model.IsWireless ? "无线" : "USB";
        string reserveTag = $"为{(EnableAudio ? "音频/控制" : "控制")}预留 {est.ReservedUsbMbps:0} Mbps";

        if (est.CappedByUsbHeadroom)
        {
            BitrateSummary = $"{linkLabel}链路推荐上限 {est.EffectiveBitrateMbps:0} Mbps（{reserveTag} · 约 {est.FrameBudgetKiB:0} KiB/帧）";
        }
        else if (Model.ManualBitrateMode && est.ExceedsSafeBudget)
        {
            BitrateSummary = $"自定义 {est.EffectiveBitrateMbps:0} Mbps（超出{linkLabel}安全余量 {est.VideoUsbCapMbps:0} Mbps，可能影响音频 · 约 {est.FrameBudgetKiB:0} KiB/帧）";
        }
        else if (Model.ManualBitrateMode)
        {
            BitrateSummary = $"自定义 {est.EffectiveBitrateMbps:0} Mbps（推荐 {est.RecommendedBitrateMbps:0} Mbps · 约 {est.FrameBudgetKiB:0} KiB/帧 · {reserveTag}）";
        }
        else
        {
            string sign = Model.BitrateOffsetPercent >= 0 ? "+" : "";
            BitrateSummary = $"推荐偏移 {sign}{Model.BitrateOffsetPercent:0}% · {est.EffectiveBitrateMbps:0} Mbps（约 {est.FrameBudgetKiB:0} KiB/帧 · {reserveTag}）";
        }

        FeasibilityLevel = est.Feasibility;
        FeasibilityBadgeText = est.Feasibility switch
        {
            FeasibilityLevel.Available => "可用",
            FeasibilityLevel.Marginal => "边缘",
            _ => "不可用"
        };

        var parts = new List<string>
        {
            $"预计 {est.EstimatedFrameMs:0.0} / {est.FrameBudgetMs:0.0} ms",
            $"本机 {est.HostLoadPercent:0}% · {linkLabel} {est.UsbLoadPercent:0}% · 设备 {est.ClientLoadPercent:0}%"
        };
        if (est.Feasibility != FeasibilityLevel.Available)
        {
            parts.Add($"瓶颈：{est.BottleneckReason}");
        }
        parts.Add(apkTag);
        FeasibilitySummary = string.Join(" · ", parts);
        OnPropertyChanged(nameof(WizardButtonText));
    }

    public void RefreshFromModel()
    {
        _editableDisplayName = Model.DisplayName;
        OnPropertyChanged(nameof(ShortTitle));
        OnPropertyChanged(nameof(EditableDisplayName));
        OnPropertyChanged(nameof(IsConnected));
        OnPropertyChanged(nameof(IsWireless));
        OnPropertyChanged(nameof(LinkSpeedSummary));
        OnPropertyChanged(nameof(CanConnect));
        OnPropertyChanged(nameof(StatusTitle));
        OnPropertyChanged(nameof(SupportsHdr));
        OnPropertyChanged(nameof(EnableHdr));
        OnPropertyChanged(nameof(HdrHint));
        OnPropertyChanged(nameof(EnableAudio));
        OnPropertyChanged(nameof(AudioBufferLevel));
        OnPropertyChanged(nameof(ColorGamutIndex));
        OnPropertyChanged(nameof(GammaIndex));
        OnPropertyChanged(nameof(AutoConnectOnPlug));
        OnPropertyChanged(nameof(ResolutionItems));
        OnPropertyChanged(nameof(RefreshRateItems));
        OnPropertyChanged(nameof(RefreshRateHint));
        OnPropertyChanged(nameof(SelectedResolutionIndex));
        OnPropertyChanged(nameof(SelectedRefreshIndex));
        OnPropertyChanged(nameof(DeviceArchiveDescription));
        if (ClientApkInstalled && !IsClientApkOutdated)
        {
            _apkBannerNote = null;
        }
        NotifyApkStateChanged();
        if (!IsStreaming)
        {
            StatusSubtitle = BuildIdleSubtitle();
        }
        RecalculateEstimate();
        NotifyCommands();
    }

    public void UpdateConnectionStatus(string subtitle)
    {
        if (IsStreaming)
        {
            StatusSubtitle = subtitle;
        }
    }

    public void UpdateLiveTelemetry(TelemetrySample sample)
    {
        if (IsHeadlessAudioMode)
        {
            string audioTag = sample.Mbps > 0.1 ? $"48 kHz 无损音频 ({sample.Mbps:0.2} Mbps)" : "等待音频流";
            if (IsAudioAndPeripheralsMode)
            {
                string exclTag = sample.ExclusiveMode == 2
                    ? "外设内核独占中 (Ctrl+Alt+Shift+Q 切换)"
                    : (sample.ExclusiveMode == 1 ? "前台应用级外设回传" : "外设回传就绪");
                PerfMonitorSummary = $"{audioTag} · {exclTag} · 缓冲 {AudioBufferMs} ms";
                StatusSubtitle = $"{audioTag} · {exclTag}";
            }
            else
            {
                PerfMonitorSummary = $"{audioTag} · 后台/锁屏播放就绪 · 缓冲 {AudioBufferMs} ms";
                StatusSubtitle = $"{audioTag} · 后台/锁屏可用 · 缓冲 {AudioBufferMs} ms";
            }
            return;
        }
        double totalMs = sample.TotalMs > 0 ? sample.TotalMs : (sample.EncMs + sample.LinkMs + sample.DecMs);
        PerfMonitorSummary = $"{sample.Fps:0.0} fps · 编码 {sample.EncMs:0.0} ms · 链路 {sample.LinkMs:0.0} ms · 解码 {sample.DecMs:0.0} ms · {sample.Mbps:0} Mbps";
        StatusSubtitle = $"{sample.Fps:0.0} fps · {totalMs:0.0} ms · {sample.Mbps:0} Mbps";
    }

    public void SetStreamingStartedState(bool testPattern)
    {
        IsBusy = false;
        IsTestPattern = testPattern;
        IsStreaming = true;
        HasPendingChanges = false;
        StatusSubtitle = "正在等待实时遥测...";
        PerfMonitorSummary = "正在采集编码、链路与解码延迟曲线";
    }

    public void ResetTelemetryStatus(string? overrideSubtitle = null)
    {
        IsBusy = false;
        IsStreaming = false;
        IsTestPattern = false;
        HasPendingChanges = false;
        StatusSubtitle = overrideSubtitle ?? BuildIdleSubtitle();
        PerfMonitorSummary = "连接后查看本机编码、链路传输、设备解码延迟与实时码率曲线";
    }

    private string BuildIdleSubtitle()
    {
        int maxHz = Model.SupportedRefreshRates.Count > 0 ? Model.SupportedRefreshRates.Max() : 60;
        return $"{Model.NativeWidth} × {Model.NativeHeight} · 最高 {maxHz} Hz · {LinkSpeedSummary}";
    }

    public StreamLaunchOptions BuildLaunchOptions(string? audioDevice, bool testPattern, GpuAdapterItem? preferredGpu = null)
    {
        var res = (Model.SelectedResolutionIndex >= 0 && Model.SelectedResolutionIndex < Model.Resolutions.Count)
            ? Model.Resolutions[Model.SelectedResolutionIndex]
            : new ResolutionPreset { Width = Model.NativeWidth, Height = Model.NativeHeight };

        int fps = ActiveRefreshHz;
        bool c444 = ChromaIndex == 0;
        bool hdr10 = EnableHdr;
        PwSessionMode sessionMode = (!testPattern && IsAudioOnlyMode)
            ? PwSessionMode.AudioOnly
            : ((!testPattern && IsAudioAndPeripheralsMode) ? PwSessionMode.AudioPeripherals : PwSessionMode.Video);
        bool mirrorMode = sessionMode == PwSessionMode.Video && (!CanUseVirtualDisplay || DisplayModeIndex == 1);
        int inFlight = InFlightIndex == 1 ? 2 : 1;
        bool enableAudio = sessionMode != PwSessionMode.Video || EnableAudio;

        PwVddBackend vddBackend = VddBackendIndex switch
        {
            1 => PwVddBackend.SudoVda,
            2 => PwVddBackend.Sunshine,
            _ => PwVddBackend.Auto
        };

        var est = ComputeEstimate();

        return new StreamLaunchOptions
        {
            Device = Model,
            Width = res.Width,
            Height = res.Height,
            Fps = fps,
            Chroma444 = c444,
            BitrateMbps = est.EffectiveBitrateMbps,
            Hdr10 = hdr10,
            ColorGamutMode = ColorGamutIndex,
            GammaMode = GammaIndex,
            MirrorMode = mirrorMode,
            SessionMode = sessionMode,
            VddBackend = vddBackend,
            InFlight = inFlight,
            OrientationMode = OrientationMode,
            InputMask = sessionMode == PwSessionMode.AudioOnly
                ? (byte)0
                : (sessionMode == PwSessionMode.AudioPeripherals
                    ? (byte)(StreamerService.ComputeInputMask(Model) & 0x1C)
                    : StreamerService.ComputeInputMask(Model)),
            EnableAudio = enableAudio,
            AudioBufferMs = AudioBufferMs,
            AudioDevice = enableAudio ? audioDevice : null,
            TestPattern = testPattern,
            HasGpuLuid = preferredGpu is not null,
            GpuLuidLow = preferredGpu?.LuidLow ?? 0,
            GpuLuidHigh = preferredGpu?.LuidHigh ?? 0
        };
    }

    public async Task ApplyTrayResolutionAsync(int index)
    {
        SelectedResolutionIndex = index;
        if (IsStreaming)
        {
            HasPendingChanges = false;
            await _main.StartStreamingAsync(this, testPattern: false);
        }
    }

    public async Task ApplyTrayRefreshRateAsync(int hz)
    {
        var rates = SortedRefreshRates;
        int idx = rates.IndexOf(hz);
        if (idx >= 0) SelectedRefreshIndex = idx;
        if (IsStreaming)
        {
            HasPendingChanges = false;
            await _main.StartStreamingAsync(this, testPattern: false);
        }
    }

    public Task ApplyTrayOrientationAsync(int modeIdx)
    {
        // OrientationMode setter already hot-updates pyrowave_core.dll without reconnecting!
        OrientationMode = modeIdx;
        return Task.CompletedTask;
    }
}
