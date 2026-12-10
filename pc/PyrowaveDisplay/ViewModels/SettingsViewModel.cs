using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Threading.Tasks;
using System.Windows.Input;
using PyrowaveDisplay.Models;
using PyrowaveDisplay.Services;

namespace PyrowaveDisplay.ViewModels;

internal sealed class SettingsViewModel : ObservableObject
{
    public static readonly string[] ThemeLabels = ["跟随系统", "浅色", "深色"];
    public static readonly string[] UpdateChannelLabels = ["GitHub 官方", "ghfast.top 镜像加速"];

    private readonly MainViewModel _main;
    private readonly Queue<string> _logLines = new(500);
    private readonly RelayCommand _openRegistryFolderCommand;

    private DeviceRegistryFile _registry = new();
    private HostEnvironmentInfo _hostEnv = new();
    private List<string> _gpuDeviceItems = ["自动（跟随主屏）"];
    private int _selectedGpuIndex;
    private List<string> _audioDeviceItems = ["跟随系统默认"];
    private int _selectedAudioIndex;
    private int _selectedThemeIndex;
    private bool _isAutoStartBusy;
    private bool _isCheckingUpdate;
    private UpdateCheckResult? _latestUpdateResult;
    private string _diagnosticsTopology = "";
    private string _diagnosticsLogs = "";

    public SettingsViewModel(MainViewModel main)
    {
        _main = main;
        _openRegistryFolderCommand = new RelayCommand(OpenRegistryFolder);
    }

    public IReadOnlyList<string> GpuDeviceItems => _gpuDeviceItems;
    public IReadOnlyList<string> AudioDeviceItems => _audioDeviceItems;
    public IReadOnlyList<string> ThemeItems => ThemeLabels;
    public IReadOnlyList<string> UpdateChannelItems => UpdateChannelLabels;

    public int SelectedGpuIndex
    {
        get => _selectedGpuIndex;
        set
        {
            int clamped = Math.Clamp(value, 0, Math.Max(0, _gpuDeviceItems.Count - 1));
            if (!SetProperty(ref _selectedGpuIndex, clamped)) return;
            var gpu = SelectedGpuAdapter;
            string prefName = gpu?.Name ?? "";
            if (!string.Equals(_registry.PreferredGpuName, prefName, StringComparison.Ordinal))
            {
                _registry.PreferredGpuName = prefName;
                _main.SaveRegistry();
                AppendLog(gpu is null
                    ? "渲染/编码显卡已设为：自动（跟随主屏）"
                    : $"渲染/编码显卡已指定：{gpu.DisplayLabel} (LUID {gpu.LuidHigh:X8}:{gpu.LuidLow:X8})");
            }
        }
    }

    public GpuAdapterItem? SelectedGpuAdapter =>
        _selectedGpuIndex > 0 && (_selectedGpuIndex - 1) < _hostEnv.GpuAdapters.Count
            ? _hostEnv.GpuAdapters[_selectedGpuIndex - 1]
            : null;

    public int SelectedAudioIndex
    {
        get => _selectedAudioIndex;
        set
        {
            int clamped = Math.Clamp(value, 0, Math.Max(0, _audioDeviceItems.Count - 1));
            SetProperty(ref _selectedAudioIndex, clamped);
        }
    }

    public string? SelectedAudioDeviceName =>
        _selectedAudioIndex > 0 && (_selectedAudioIndex - 1) < _hostEnv.AudioDevices.Count
            ? _hostEnv.AudioDevices[_selectedAudioIndex - 1]
            : null;

    public int SelectedThemeIndex
    {
        get => _selectedThemeIndex;
        set => SetProperty(ref _selectedThemeIndex, Math.Clamp(value, 0, ThemeLabels.Length - 1));
    }

    public bool AutoStartElevated => _registry.AutoStartElevated;

    public bool IsAutoStartBusy
    {
        get => _isAutoStartBusy;
        private set => SetProperty(ref _isAutoStartBusy, value);
    }

    public bool AutoStartHeadless
    {
        get => _registry.AutoStartHeadless;
        set
        {
            if (_registry.AutoStartHeadless == value) return;
            _registry.AutoStartHeadless = value;
            OnPropertyChanged();
            _main.SaveRegistry();
            _main.SyncHotplugTracker();
            AppendLog($"无头模式自动开始：{(value ? "开" : "关")}");
        }
    }

    public bool MinimizeToTray
    {
        get => _registry.MinimizeToTray;
        set
        {
            if (_registry.MinimizeToTray == value) return;
            _registry.MinimizeToTray = value;
            OnPropertyChanged();
            _main.SaveRegistry();
            AppendLog($"关闭窗口最小化到托盘：{(value ? "开" : "关")}");
        }
    }

    public string AppVersionText => UpdateService.DisplayVersion;

    public bool AutoCheckUpdates
    {
        get => _registry.AutoCheckUpdates;
        set
        {
            if (_registry.AutoCheckUpdates == value) return;
            _registry.AutoCheckUpdates = value;
            OnPropertyChanged();
            _main.SaveRegistry();
            AppendLog($"启动时自动检查更新：{(value ? "开" : "关")}");
        }
    }

    public int SelectedUpdateChannelIndex
    {
        get => Math.Clamp(_registry.UpdateChannel, 0, UpdateChannelLabels.Length - 1);
        set
        {
            int clamped = Math.Clamp(value, 0, UpdateChannelLabels.Length - 1);
            if (_registry.UpdateChannel == clamped) return;
            _registry.UpdateChannel = clamped;
            OnPropertyChanged();
            OnPropertyChanged(nameof(SelectedUpdateChannel));
            _main.SaveRegistry();
            AppendLog($"更新渠道已切换：{UpdateChannelLabels[clamped]}");
        }
    }

    public UpdateChannel SelectedUpdateChannel => (UpdateChannel)SelectedUpdateChannelIndex;

    public bool IsCheckingUpdate
    {
        get => _isCheckingUpdate;
        private set
        {
            if (!SetProperty(ref _isCheckingUpdate, value)) return;
            OnPropertyChanged(nameof(UpdateStatusSummary));
            OnPropertyChanged(nameof(UpdateActionButtonText));
        }
    }

    public UpdateCheckResult? LatestUpdateResult => _latestUpdateResult;

    public bool HasAvailableUpdate => _latestUpdateResult is { Success: true, HasUpdate: true };

    public string UpdateStatusSummary
    {
        get
        {
            if (_isCheckingUpdate) return "正在从 GitHub 检查更新...";
            if (_latestUpdateResult is null) return $"当前版本 {UpdateService.DisplayVersion}";
            if (!_latestUpdateResult.Success) return _latestUpdateResult.ErrorMessage;
            if (_latestUpdateResult.HasUpdate)
                return $"发现新版本 {_latestUpdateResult.LatestDisplayVersion}（当前 {UpdateService.DisplayVersion}）";
            return $"当前已是最新版本（{UpdateService.DisplayVersion}）";
        }
    }

    public string UpdateActionButtonText
    {
        get
        {
            if (_isCheckingUpdate) return "检查中...";
            if (HasAvailableUpdate) return $"更新到 {_latestUpdateResult!.LatestDisplayVersion}";
            return "检查更新";
        }
    }

    public string HostEncodeButtonText => _registry.HostMaxEncodeEqMPix > 0 ? "查看 / 重测" : "开始测试";

    public string HostEncodeSummary => _registry.HostMaxEncodeEqMPix > 0
        ? $"{_registry.HostGpuName} · {_registry.HostMaxEncodeEqMPix:0} EQ-MPix/s（{PerformanceModel.FormatTheoreticalFps(_registry.HostMaxEncodeEqMPix)}）"
        : "评估本机显卡编码性能与各分辨率理论帧数";

    public string DiagnosticsTopology
    {
        get => _diagnosticsTopology;
        private set => SetProperty(ref _diagnosticsTopology, value);
    }

    public string DiagnosticsLogs
    {
        get => _diagnosticsLogs;
        private set => SetProperty(ref _diagnosticsLogs, value);
    }

    public ICommand OpenRegistryFolderCommand => _openRegistryFolderCommand;

    public void RefreshHostInfo(DeviceRegistryFile registry, HostEnvironmentInfo hostEnv)
    {
        _registry = registry;
        _hostEnv = hostEnv;

        var gpuItems = new List<string> { "自动（跟随主屏）" };
        foreach (var g in hostEnv.GpuAdapters) gpuItems.Add(g.DisplayLabel);
        _gpuDeviceItems = gpuItems;

        int matchedGpuIdx = 0;
        if (!string.IsNullOrWhiteSpace(registry.PreferredGpuName))
        {
            for (int i = 0; i < hostEnv.GpuAdapters.Count; i++)
            {
                if (string.Equals(hostEnv.GpuAdapters[i].Name, registry.PreferredGpuName, StringComparison.OrdinalIgnoreCase))
                {
                    matchedGpuIdx = i + 1;
                    break;
                }
            }
        }
        _selectedGpuIndex = matchedGpuIdx;

        var items = new List<string> { "跟随系统默认" };
        items.AddRange(hostEnv.AudioDevices);
        _audioDeviceItems = items;
        if (_selectedAudioIndex >= _audioDeviceItems.Count) _selectedAudioIndex = 0;

        var diagLines = new List<string>
        {
            $"版本: PyrowaveDisplay {UpdateService.DisplayVersion}"
        };
        if (!string.IsNullOrEmpty(hostEnv.CoreDllStatus))
            diagLines.Add($"核心引擎: {hostEnv.CoreDllStatus}");
        if (hostEnv.GpuAdapters.Count > 0)
        {
            foreach (var g in hostEnv.GpuAdapters) diagLines.Add(g.DiagLine);
            diagLines.Add($"当前显卡策略: {(SelectedGpuAdapter is { } selGpu ? $"手动指定 -> {selGpu.DisplayLabel}" : "自动（跟随主屏）")}");
        }
        diagLines.AddRange(hostEnv.Displays);
        diagLines.Add($"SudoVDA: {hostEnv.SudoVdaStatus}");
        diagLines.Add($"Sunshine VDD: {hostEnv.SunshineVddStatus}");
        diagLines.Add($"Steam 虚拟音频: {hostEnv.SteamAudioStatus}");
        diagLines.Add($"VirtualPTP 触控板: {hostEnv.VirtualPtpStatus}");
        diagLines.Add($"管理员权限: {(ElevationService.IsElevated ? "已提权" : "标准用户（按需 UAC）")}");
        DiagnosticsTopology = string.Join("\n", diagLines);

        OnPropertyChanged(nameof(GpuDeviceItems));
        OnPropertyChanged(nameof(SelectedGpuIndex));
        OnPropertyChanged(nameof(AudioDeviceItems));
        OnPropertyChanged(nameof(SelectedAudioIndex));
        OnPropertyChanged(nameof(AutoStartElevated));
        OnPropertyChanged(nameof(AutoStartHeadless));
        OnPropertyChanged(nameof(MinimizeToTray));
        OnPropertyChanged(nameof(AutoCheckUpdates));
        OnPropertyChanged(nameof(SelectedUpdateChannelIndex));
        OnPropertyChanged(nameof(SelectedUpdateChannel));
        NotifyHostBenchmarkUpdated();
    }

    public async Task<UpdateCheckResult?> CheckForUpdateAsync(bool isAutomatic)
    {
        if (_isCheckingUpdate) return _latestUpdateResult;
        IsCheckingUpdate = true;
        var channel = SelectedUpdateChannel;
        if (!isAutomatic)
            AppendLog($"正在检查更新（当前 {UpdateService.DisplayVersion}，渠道：{UpdateService.GetChannelDisplayName(channel)}）...");

        try
        {
            var result = await UpdateService.CheckForUpdateAsync(channel);
            if (!isAutomatic || result.HasUpdate)
            {
                _latestUpdateResult = result;
            }
            else if (result.Success)
            {
                _latestUpdateResult = result;
            }

            OnPropertyChanged(nameof(LatestUpdateResult));
            OnPropertyChanged(nameof(HasAvailableUpdate));
            OnPropertyChanged(nameof(UpdateStatusSummary));
            OnPropertyChanged(nameof(UpdateActionButtonText));
            _main.NotifyUpdateStateChanged(resetDismissed: !isAutomatic && result.HasUpdate);

            if (result.Success)
            {
                if (result.HasUpdate)
                    AppendLog($"发现新版本：{result.LatestDisplayVersion}（{result.HtmlUrl}）");
                else if (!isAutomatic)
                    AppendLog($"检查更新完成：当前 {UpdateService.DisplayVersion} 已是最新版本（GitHub 最新：{result.LatestDisplayVersion}）");
            }
            else
            {
                AppendLog(isAutomatic
                    ? $"[自动更新检查] {result.ErrorMessage}"
                    : $"检查更新失败：{result.ErrorMessage}");
            }

            return result;
        }
        finally
        {
            IsCheckingUpdate = false;
        }
    }

    public void OpenGitHubReleases() => UpdateService.OpenUrl(UpdateService.ReleasesPageUrl);

    public void NotifyHostBenchmarkUpdated()
    {
        OnPropertyChanged(nameof(HostEncodeButtonText));
        OnPropertyChanged(nameof(HostEncodeSummary));
    }

    public async Task SetAutoStartElevatedAsync(bool wantOn)
    {
        if (IsAutoStartBusy || _registry.AutoStartElevated == wantOn) return;
        IsAutoStartBusy = true;
        try
        {
            var (ok, msg) = await SystemIntegration.SetAutoStartElevatedAsync(wantOn);
            if (ok)
            {
                _registry.AutoStartElevated = wantOn;
                _main.SaveRegistry();
                AppendLog($"开机高权限自启动：{(wantOn ? "开" : "关")}（{msg}）");
            }
            else
            {
                AppendLog($"开机高权限自启动设置失败：{msg}");
            }
        }
        finally
        {
            IsAutoStartBusy = false;
            OnPropertyChanged(nameof(AutoStartElevated));
        }
    }

    public void AppendLog(string message)
    {
        if (_logLines.Count >= 500) _logLines.Dequeue();
        _logLines.Enqueue($"[{DateTime.Now:HH:mm:ss}] {message}");
        DiagnosticsLogs = string.Join(Environment.NewLine, _logLines);
    }

    private static void OpenRegistryFolder()
    {
        try
        {
            Process.Start(new ProcessStartInfo("explorer.exe", $"/select,\"{ProfileHelper.RegistryPath}\"")
            {
                UseShellExecute = true
            });
        }
        catch { }
    }
}
