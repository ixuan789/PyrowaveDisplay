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

    private readonly MainViewModel _main;
    private readonly Queue<string> _logLines = new(240);
    private readonly RelayCommand _openRegistryFolderCommand;

    private DeviceRegistryFile _registry = new();
    private HostEnvironmentInfo _hostEnv = new();
    private List<string> _audioDeviceItems = ["跟随系统默认"];
    private int _selectedAudioIndex;
    private int _selectedThemeIndex;
    private bool _isAutoStartBusy;
    private string _diagnosticsTopology = "";
    private string _diagnosticsLogs = "";

    public SettingsViewModel(MainViewModel main)
    {
        _main = main;
        _openRegistryFolderCommand = new RelayCommand(OpenRegistryFolder);
    }

    public IReadOnlyList<string> AudioDeviceItems => _audioDeviceItems;
    public IReadOnlyList<string> ThemeItems => ThemeLabels;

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

    public string HostEncodeButtonText => _registry.HostMaxEncodeEqMPix > 0 ? "重新检测" : "开始检测";

    public string HostEncodeSummary => _registry.HostMaxEncodeEqMPix > 0
        ? $"{_registry.HostGpuName} · {_registry.HostMaxEncodeEqMPix:0} EQ-MPix/s（{PerformanceModel.FormatTierEquivalent(_registry.HostMaxEncodeEqMPix)}）"
        : "测试本机显卡极限编码能力（最高 8K 240 Hz）";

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

        var items = new List<string> { "跟随系统默认" };
        items.AddRange(hostEnv.AudioDevices);
        _audioDeviceItems = items;
        if (_selectedAudioIndex >= _audioDeviceItems.Count) _selectedAudioIndex = 0;

        var diagLines = new List<string>();
        if (!string.IsNullOrEmpty(hostEnv.CoreDllStatus))
            diagLines.Add($"核心引擎: {hostEnv.CoreDllStatus}");
        diagLines.AddRange(hostEnv.Displays);
        diagLines.Add($"SudoVDA: {hostEnv.SudoVdaStatus}");
        diagLines.Add($"Sunshine VDD: {hostEnv.SunshineVddStatus}");
        diagLines.Add($"Steam 虚拟音频: {hostEnv.SteamAudioStatus}");
        diagLines.Add($"VirtualPTP 触控板: {hostEnv.VirtualPtpStatus}");
        diagLines.Add($"管理员权限: {(ElevationService.IsElevated ? "已提权" : "标准用户（按需 UAC）")}");
        DiagnosticsTopology = string.Join("\n", diagLines);

        OnPropertyChanged(nameof(AudioDeviceItems));
        OnPropertyChanged(nameof(SelectedAudioIndex));
        OnPropertyChanged(nameof(AutoStartElevated));
        OnPropertyChanged(nameof(AutoStartHeadless));
        OnPropertyChanged(nameof(MinimizeToTray));
        NotifyHostBenchmarkUpdated();
    }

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
        if (_logLines.Count >= 240) _logLines.Dequeue();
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
