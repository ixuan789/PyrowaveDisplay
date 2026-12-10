using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.UI;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using PyrowaveDisplay.Models;
using PyrowaveDisplay.Native;
using PyrowaveDisplay.Services;
using Windows.UI;

namespace PyrowaveDisplay.Views;

/// <summary>
/// 4-step Fluent Configuration Wizard (配置向导):
/// 1. Client APK  2. Display Registration  3. ADB Link Speed & Decode Benchmark  4. Recommended Profile
/// </summary>
internal static class NewDeviceWizardDialog
{
    private sealed class CancelBox
    {
        public int CancelFlag;
    }

    private readonly record struct DecodeResultSnapshot(
        bool Ok,
        bool Passed,
        uint FramesDecoded,
        uint ElapsedMs,
        double AvgMs,
        double P95Ms,
        double BudgetMs,
        double EqMpix,
        string Error);

    private static Grid BuildStepper(int currentStep, string[] labels)
    {
        var grid = new Grid { Margin = new Thickness(0, 0, 0, 6) };
        for (int i = 0; i < labels.Length; i++)
        {
            grid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
            bool done = i < currentStep;
            bool active = i == currentStep;

            var circle = new Border
            {
                Width = 24,
                Height = 24,
                CornerRadius = new CornerRadius(12),
                Background = new SolidColorBrush(done ? AppTheme.SuccessGreen : (active ? AppTheme.AccentBlue : Color.FromArgb(55, 140, 140, 140))),
                Child = new TextBlock
                {
                    Text = done ? "✓" : (i + 1).ToString(),
                    FontSize = 12,
                    FontWeight = FontWeights.SemiBold,
                    Foreground = new SolidColorBrush(done || active ? Colors.White : Color.FromArgb(200, 180, 180, 180)),
                    HorizontalAlignment = HorizontalAlignment.Center,
                    VerticalAlignment = VerticalAlignment.Center
                }
            };

            var lbl = new TextBlock
            {
                Text = labels[i],
                FontSize = 12,
                FontWeight = active ? FontWeights.SemiBold : FontWeights.Normal,
                Opacity = active ? 1.0 : (done ? 0.85 : 0.52),
                HorizontalAlignment = HorizontalAlignment.Center
            };

            var col = new StackPanel { Spacing = 4, HorizontalAlignment = HorizontalAlignment.Center };
            col.Children.Add(circle);
            col.Children.Add(lbl);
            Grid.SetColumn(col, i);
            grid.Children.Add(col);
        }
        return grid;
    }

    private static StackPanel BuildLoadMeter(string label, double pct, string detail)
    {
        Color barColor = pct <= 80 ? AppTheme.SuccessGreen : (pct <= 105 ? AppTheme.WarningAmber : AppTheme.DangerRed);
        var topRow = new Grid
        {
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                new ColumnDefinition { Width = GridLength.Auto }
            }
        };
        var leftTb = new TextBlock { Text = label, FontSize = 12, FontWeight = FontWeights.SemiBold };
        var rightTb = new TextBlock { Text = $"{pct:0}% · {detail}", FontSize = 12, Opacity = 0.72 };
        Grid.SetColumn(leftTb, 0);
        Grid.SetColumn(rightTb, 1);
        topRow.Children.Add(leftTb);
        topRow.Children.Add(rightTb);

        var bar = new ProgressBar
        {
            Minimum = 0,
            Maximum = 100,
            Value = Math.Clamp(pct, 0, 100),
            Foreground = new SolidColorBrush(barColor),
            HorizontalAlignment = HorizontalAlignment.Stretch
        };

        var sp = new StackPanel { Spacing = 4 };
        sp.Children.Add(topRow);
        sp.Children.Add(bar);
        return sp;
    }

    private static Task<DecodeResultSnapshot> RunSingleDecodeTierAsync(
        string serial,
        int width,
        int height,
        int fps,
        bool chroma444,
        bool hdr,
        GpuAdapterItem? preferredGpu,
        CancelBox cancelBox) => Task.Run(() => RunSingleDecodeTierNative(serial, width, height, fps, chroma444, hdr, preferredGpu, cancelBox));

    private static unsafe DecodeResultSnapshot RunSingleDecodeTierNative(
        string serial,
        int width,
        int height,
        int fps,
        bool chroma444,
        bool hdr,
        GpuAdapterItem? preferredGpu,
        CancelBox cancelBox)
    {
        byte[]? serialBytes = PyrowaveCoreNative.ToNullTerminatedUtf8(serial);
        byte[]? adbBytes = PyrowaveCoreNative.ToNullTerminatedUtf8(DeviceProbeService.FindAdbExecutable());
        fixed (byte* pSerial = serialBytes)
        fixed (byte* pAdb = adbBytes)
        fixed (int* pCancel = &cancelBox.CancelFlag)
        {
            var cfg = new PyrowaveCoreNative.PwBenchDecodeConfig
            {
                StructSize = (uint)sizeof(PyrowaveCoreNative.PwBenchDecodeConfig),
                SerialUtf8 = pSerial,
                AdbExeUtf8 = pAdb,
                HostUtf8 = null,
                ControlPort = 0,
                DurationMs = 3000,
                DisplayIndex = 0,
                Width = width,
                Height = height,
                Fps = fps,
                HdrMode = hdr ? 1 : -1,
                Chroma444 = (byte)(chroma444 ? 1 : 0),
                UseAdb = 1,
                ForceCpuUpload = 0,
                ForceLinear = 0,
                HasGpuLuid = (byte)(preferredGpu is not null ? 1 : 0),
                GpuLuidLow = preferredGpu?.LuidLow ?? 0,
                GpuLuidHigh = preferredGpu?.LuidHigh ?? 0
            };

            var res = new PyrowaveCoreNative.PwBenchDecodeResult
            {
                StructSize = (uint)sizeof(PyrowaveCoreNative.PwBenchDecodeResult)
            };

            try
            {
                int rc = PyrowaveCoreNative.pw_bench_decode(&cfg, pCancel, &res);
                string err = PyrowaveCoreNative.ReadFixedUtf8(res.ErrorUtf8, 256);
                if (rc != (int)PwErrorCode.Ok && string.IsNullOrEmpty(err))
                {
                    err = rc == (int)PwErrorCode.Cancelled ? "已取消" : $"解码评估失败 (code {rc})";
                }
                return new DecodeResultSnapshot(
                    res.Ok != 0,
                    res.Passed != 0,
                    res.FramesDecoded,
                    res.ElapsedMs,
                    res.AvgMs,
                    res.P95Ms,
                    res.BudgetMs,
                    res.EqMpix,
                    err);
            }
            catch (Exception ex)
            {
                return new DecodeResultSnapshot(false, false, 0, 0, 0, 0, 0, 0, ex.Message);
            }
        }
    }

    public static async Task<bool> ShowAsync(
        XamlRoot xamlRoot,
        DeviceProfile dev,
        DeviceRegistryFile registry,
        Action<string> log,
        GpuAdapterItem? preferredGpu = null)
    {
        var dispatcher = DispatcherQueue.GetForCurrentThread();
        int step = 0;
        double measuredDecodeEq = dev.MaxDecodeEqMPix;
        double measuredLinkMbps = dev.MeasuredLinkMbps;
        double measuredLinkRttMs = dev.MeasuredLinkRttMs;
        string editedName = dev.DisplayName;
        bool autoConnectChecked = dev.AutoConnectOnPlug;
        bool apkDone = dev.ClientApkInstalled && dev.ClientApkVersionCode >= DeviceProbeService.BundledApkVersionCode;

        string[] stepLabels = ["客户端", "显示注册", "链路与解码", "推荐配置"];
        var stepperHost = new ContentControl { HorizontalAlignment = HorizontalAlignment.Stretch, HorizontalContentAlignment = HorizontalAlignment.Stretch };
        var bodyHost = new ContentControl
        {
            HorizontalAlignment = HorizontalAlignment.Stretch,
            HorizontalContentAlignment = HorizontalAlignment.Stretch,
            MinHeight = 330
        };

        var prevBtn = new Button { Content = "上一步", Width = 92 };
        var cancelBtn = new Button { Content = "取消", Width = 84 };
        var nextBtn = new Button { Content = "下一步", Width = 112 };
        AppTheme.ApplyAccentButton(nextBtn);

        var footer = new Grid
        {
            Margin = new Thickness(0, 8, 0, 0),
            ColumnSpacing = 8,
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = GridLength.Auto },
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                new ColumnDefinition { Width = GridLength.Auto },
                new ColumnDefinition { Width = GridLength.Auto }
            }
        };
        Grid.SetColumn(prevBtn, 0);
        Grid.SetColumn(cancelBtn, 2);
        Grid.SetColumn(nextBtn, 3);
        footer.Children.Add(prevBtn);
        footer.Children.Add(cancelBtn);
        footer.Children.Add(nextBtn);

        var divider = new Border { Height = 1, Opacity = 0.5, Margin = new Thickness(0, 4, 0, 4) };
        if (Application.Current.Resources.TryGetValue("DividerStrokeColorDefaultBrush", out var divBrush) && divBrush is Brush db)
            divider.Background = db;

        var root = new StackPanel { Spacing = 10, Width = 500 };
        root.Children.Add(stepperHost);
        root.Children.Add(divider);
        root.Children.Add(bodyHost);
        root.Children.Add(footer);

        bool completed = false;
        CancelBox? activeCancel = null;
        CancellationTokenSource? activeLinkCts = null;

        void CancelAllBenchmarks()
        {
            var box = activeCancel;
            if (box is not null) Interlocked.Exchange(ref box.CancelFlag, 1);
            var cts = Interlocked.Exchange(ref activeLinkCts, null);
            if (cts is not null)
            {
                try { cts.Cancel(); } catch { }
                try { cts.Dispose(); } catch { }
            }
        }

        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            Title = $"配置向导 · {dev.ShortTitle}",
            Content = root
        };
        dialog.Closing += (_, _) => CancelAllBenchmarks();

        void RenderStep()
        {
            stepperHost.Content = BuildStepper(step, stepLabels);
            prevBtn.IsEnabled = step > 0;
            nextBtn.Content = step == 3 ? "完成并保存" : "下一步";

            if (step == 0)
            {
                bool isPhone = Math.Max(dev.NativeWidth, dev.NativeHeight) / (double)Math.Max(1, Math.Min(dev.NativeWidth, dev.NativeHeight)) > (17.0 / 9.0);
                var heroIcon = new Border
                {
                    Width = 52,
                    Height = 52,
                    CornerRadius = new CornerRadius(12),
                    HorizontalAlignment = HorizontalAlignment.Center,
                    Child = new FontIcon
                    {
                        FontFamily = new FontFamily("Segoe Fluent Icons"),
                        Glyph = isPhone ? "\uE8EA" : "\uE70A",
                        FontSize = 24
                    }
                };
                if (Application.Current.Resources.TryGetValue("SubtleFillColorSecondaryBrush", out var sb) && sb is Brush sbb)
                    heroIcon.Background = sbb;

                var apkBadge = AppTheme.CreatePill(
                    !dev.ClientApkInstalled ? "未安装" : (apkDone ? "已是最新" : "可更新"),
                    !dev.ClientApkInstalled ? AppTheme.DangerRed : (apkDone ? AppTheme.SuccessGreen : AppTheme.WarningAmber));

                var verTitle = new TextBlock
                {
                    Text = !dev.ClientApkInstalled
                        ? "设备尚未安装 PyrowaveDisplay 客户端"
                        : $"已安装 v{dev.ClientApkVersionName} (code {dev.ClientApkVersionCode})",
                    FontSize = 14,
                    FontWeight = FontWeights.SemiBold
                };
                var verSub = new TextBlock
                {
                    Text = $"随包内置版本：v{DeviceProbeService.BundledApkVersionName} (code {DeviceProbeService.BundledApkVersionCode})",
                    FontSize = 12,
                    Opacity = 0.65
                };

                var installBtn = new Button
                {
                    Content = !dev.ClientApkInstalled ? "立即安装" : (apkDone ? "重新安装" : "更新至最新"),
                    Width = 112,
                    VerticalAlignment = VerticalAlignment.Center
                };
                if (!apkDone) AppTheme.ApplyAccentButton(installBtn);

                var cardGrid = new Grid
                {
                    ColumnSpacing = 12,
                    ColumnDefinitions =
                    {
                        new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                        new ColumnDefinition { Width = GridLength.Auto }
                    }
                };
                var topLine = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
                topLine.Children.Add(verTitle);
                topLine.Children.Add(apkBadge);
                var leftStack = new StackPanel { Spacing = 4 };
                leftStack.Children.Add(topLine);
                leftStack.Children.Add(verSub);
                Grid.SetColumn(leftStack, 0);
                Grid.SetColumn(installBtn, 1);
                cardGrid.Children.Add(leftStack);
                cardGrid.Children.Add(installBtn);

                var installBar = new ProgressBar { Minimum = 0, Maximum = 100, Visibility = Visibility.Collapsed };
                var cardInner = new StackPanel { Spacing = 10 };
                cardInner.Children.Add(cardGrid);
                cardInner.Children.Add(installBar);

                var apkCard = new Border
                {
                    CornerRadius = new CornerRadius(6),
                    BorderThickness = new Thickness(1),
                    Padding = new Thickness(16, 14, 16, 14),
                    Margin = new Thickness(0, 8, 0, 0),
                    Child = cardInner
                };
                AppTheme.ApplyCardSurface(apkCard);

                installBtn.Click += async (_, _) =>
                {
                    var apkPath = DeviceProbeService.FindBundledApk();
                    if (string.IsNullOrEmpty(apkPath))
                    {
                        verTitle.Text = "未找到安装包";
                        verSub.Text = "请确认 usb-display-debug.apk 位于程序目录或项目根目录";
                        log("APK 安装失败：未找到 usb-display-debug.apk");
                        return;
                    }

                    installBtn.IsEnabled = false;
                    installBar.Visibility = Visibility.Visible;
                    installBar.IsIndeterminate = true;
                    verTitle.Text = "正在通过 ADB 推送并安装客户端...";

                    var (ok, msg) = await DeviceProbeService.InstallOrUpdateApkAsync(
                        dev.Serial,
                        apkPath,
                        status => dispatcher.TryEnqueue(() => verTitle.Text = status));

                    installBar.IsIndeterminate = false;
                    if (ok)
                    {
                        installBar.Value = 100;
                        var (installed, verName, verCode) = await DeviceProbeService.ProbeApkVersionAsync(dev.Serial);
                        dev.ClientApkInstalled = installed || true;
                        dev.ClientApkVersionName = !string.IsNullOrEmpty(verName) ? verName : DeviceProbeService.BundledApkVersionName;
                        dev.ClientApkVersionCode = verCode > 0 ? verCode : DeviceProbeService.BundledApkVersionCode;
                        apkDone = dev.ClientApkInstalled && dev.ClientApkVersionCode >= DeviceProbeService.BundledApkVersionCode;
                        log($"客户端 APK 安装完成：{dev.ShortTitle} -> v{dev.ClientApkVersionName} (code {dev.ClientApkVersionCode})");
                        RenderStep();
                    }
                    else
                    {
                        installBar.Visibility = Visibility.Collapsed;
                        verTitle.Text = "客户端安装失败";
                        verSub.Text = msg;
                        installBtn.IsEnabled = true;
                        log($"客户端 APK 安装失败 ({dev.ShortTitle})：{msg}");
                    }
                };

                var sp = new StackPanel { Spacing = 8, Padding = new Thickness(0, 12, 0, 0) };
                sp.Children.Add(heroIcon);
                sp.Children.Add(new TextBlock { Text = "检查设备客户端应用", FontSize = 18, FontWeight = FontWeights.SemiBold, HorizontalAlignment = HorizontalAlignment.Center });
                sp.Children.Add(new TextBlock { Text = "客户端用于接收 Vulkan 零拷贝视频流、48 kHz 无损音频与触控输入", FontSize = 12, Opacity = 0.68, HorizontalAlignment = HorizontalAlignment.Center });
                sp.Children.Add(apkCard);
                bodyHost.Content = sp;
            }
            else if (step == 1)
            {
                var nameBox = new TextBox
                {
                    Header = "Windows 显示器名称",
                    Text = editedName,
                    PlaceholderText = "例如 Xiaomi Pad 8 Pro",
                    HorizontalAlignment = HorizontalAlignment.Stretch
                };
                nameBox.TextChanged += (_, _) => editedName = nameBox.Text;

                var specGrid = new Grid { ColumnSpacing = 8, RowSpacing = 8 };
                specGrid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
                specGrid.ColumnDefinitions.Add(new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) });
                specGrid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
                specGrid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });

                var t0 = AppTheme.CreateInfoTile("原生分辨率", $"{dev.NativeWidth} × {dev.NativeHeight}", $"物理 {dev.PhysicalWidthMm}×{dev.PhysicalHeightMm} mm · {dev.DensityDpi} DPI");
                var t1 = AppTheme.CreateInfoTile("刷新率", $"最高 {dev.SupportedRefreshRates.Max()} Hz", $"支持 {string.Join("/", dev.SupportedRefreshRates)} Hz");
                var t2 = AppTheme.CreateInfoTile("色彩与 HDR", dev.SupportsHdr ? $"HDR10 · {dev.ColorDepthBits}-bit" : "SDR · 8-bit Full", dev.SupportsHdr ? $"峰值 {dev.MaxLuminanceNits} nits · {string.Join("/", dev.HdrFormats)}" : "标准 sRGB 全范围");
                string linkTileTitle = dev.IsWireless ? "无线 ADB 连接" : "USB 与模式表";
                string linkTileVal = measuredLinkMbps >= 10.0 ? $"实测 {measuredLinkMbps:0} Mbps" : dev.UsbSpeed;
                string linkTileSub = dev.IsWireless
                    ? $"{dev.UsbSpeed} · 共 {dev.Resolutions.Count} 项分辨率"
                    : $"固定身份注册 · 共 {dev.Resolutions.Count} 项分辨率";
                var t3 = AppTheme.CreateInfoTile(linkTileTitle, linkTileVal, linkTileSub);

                Grid.SetRow(t0, 0); Grid.SetColumn(t0, 0);
                Grid.SetRow(t1, 0); Grid.SetColumn(t1, 1);
                Grid.SetRow(t2, 1); Grid.SetColumn(t2, 0);
                Grid.SetRow(t3, 1); Grid.SetColumn(t3, 1);
                specGrid.Children.Add(t0); specGrid.Children.Add(t1);
                specGrid.Children.Add(t2); specGrid.Children.Add(t3);

                var sp = new StackPanel { Spacing = 12 };
                sp.Children.Add(nameBox);
                sp.Children.Add(specGrid);
                bodyHost.Content = sp;
            }
            else if (step == 2)
            {
                int maxHz = dev.SupportedRefreshRates.Max();
                int[] fpsLadder = [320, 280, 240, 200, 180, 165, 144, 120, 90, 60, 30];
                var candidateFps = new List<int> { maxHz };
                foreach (var f in fpsLadder)
                {
                    if (f < maxHz) candidateFps.Add(f);
                }

                var topGrid = new Grid
                {
                    ColumnSpacing = 8,
                    ColumnDefinitions =
                    {
                        new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                        new ColumnDefinition { Width = GridLength.Auto }
                    }
                };
                var topStack = new StackPanel { Spacing = 2 };
                topStack.Children.Add(new TextBlock { Text = "链路测速与解码评估", FontSize = 15, FontWeight = FontWeights.SemiBold });
                topStack.Children.Add(new TextBlock
                {
                    Text = dev.IsWireless
                        ? "通过无线 ADB 通道实测可用带宽与设备解码能力，用于推荐最佳码率与帧率"
                        : "通过 ADB 通道实测链路带宽与设备解码能力，用于匹配最佳分辨率、码率与帧率",
                    FontSize = 12,
                    Opacity = 0.65,
                    TextWrapping = TextWrapping.Wrap
                });
                Grid.SetColumn(topStack, 0);

                var runBtn = new Button { Content = (measuredDecodeEq > 0 || measuredLinkMbps > 0) ? "重新评估" : "开始评估", Width = 104 };
                AppTheme.ApplyAccentButton(runBtn);
                Grid.SetColumn(runBtn, 1);
                topGrid.Children.Add(topStack);
                topGrid.Children.Add(runBtn);

                // ---- Card 1: ADB Channel Link Speed Probe ----
                var linkVal = new TextBlock
                {
                    Text = measuredLinkMbps >= 10.0
                        ? $"实测 {measuredLinkMbps:0} Mbps" + (measuredLinkRttMs > 0 ? $" · RTT {measuredLinkRttMs:0.0} ms" : "")
                        : (dev.IsWireless ? "无线链路尚未测速（推荐探测以解锁高速码率）" : "链路尚未测速（将默认按 USB 规格估算）"),
                    FontSize = 14,
                    FontWeight = FontWeights.SemiBold
                };
                var linkSub = new TextBlock
                {
                    Text = measuredLinkMbps >= 10.0
                        ? $"{dev.UsbSpeed} · 为音频/控制预留 {PerformanceModel.GetReservedUsbMbps(dev.EnableAudio):0} Mbps 后视频可用 {PerformanceModel.GetVideoUsbBudgetMbps(measuredLinkMbps, dev.EnableAudio):0} Mbps"
                        : $"{dev.UsbSpeed} · 约 2.5 秒完成 ADB 通道吞吐探测",
                    FontSize = 12,
                    Opacity = 0.65,
                    TextWrapping = TextWrapping.Wrap
                };
                var linkOnlyBtn = new Button { Content = "仅测链路", Width = 88, VerticalAlignment = VerticalAlignment.Center };
                var linkBar = new ProgressBar { Minimum = 0, Maximum = 100, Visibility = Visibility.Collapsed };

                var linkHeader = new Grid
                {
                    ColumnSpacing = 10,
                    ColumnDefinitions =
                    {
                        new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                        new ColumnDefinition { Width = GridLength.Auto }
                    }
                };
                var linkTextStack = new StackPanel { Spacing = 2 };
                linkTextStack.Children.Add(linkVal);
                linkTextStack.Children.Add(linkSub);
                Grid.SetColumn(linkTextStack, 0);
                Grid.SetColumn(linkOnlyBtn, 1);
                linkHeader.Children.Add(linkTextStack);
                linkHeader.Children.Add(linkOnlyBtn);

                var linkInner = new StackPanel { Spacing = 6 };
                linkInner.Children.Add(linkHeader);
                linkInner.Children.Add(linkBar);
                var linkCard = new Border
                {
                    CornerRadius = new CornerRadius(6),
                    BorderThickness = new Thickness(1),
                    Padding = new Thickness(14, 10, 14, 10),
                    Child = linkInner
                };
                AppTheme.ApplyCardSurface(linkCard);

                // ---- Card 2: Decode Benchmark ----
                var rowsStack = new StackPanel { Spacing = 4 };
                var rowsScroll = new ScrollViewer
                {
                    MaxHeight = 136,
                    VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                    HorizontalScrollMode = ScrollMode.Disabled,
                    HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
                    Content = rowsStack
                };

                double firstEq = PerformanceModel.Estimate(dev.NativeWidth, dev.NativeHeight, maxHz, true, dev.SupportsHdr, 1, 1, 1).EquivalentMPixPerSec;
                var previewRow = new BenchmarkRowUI(
                    $"{dev.NativeWidth} × {dev.NativeHeight} · {maxHz} Hz · 4:4:4",
                    $"压力 {firstEq:0} EQ-MPix/s · 帧预算 {1000.0 / maxHz:0.0} ms");
                rowsStack.Children.Add(previewRow.Root);

                var resVal = new TextBlock
                {
                    Text = measuredDecodeEq > 0 ? $"解码上限 {measuredDecodeEq:0} EQ-MPix/s" : "解码尚未评估（可直接跳过或点击开始评估）",
                    FontSize = 14,
                    FontWeight = FontWeights.SemiBold
                };
                var resSub = new TextBlock
                {
                    Text = measuredDecodeEq > 0 ? $"等效解码能力：{PerformanceModel.FormatTierEquivalent(measuredDecodeEq)}" : "评估完成后将自动匹配适合该设备的参数",
                    FontSize = 12,
                    Opacity = 0.65,
                    TextWrapping = TextWrapping.Wrap
                };
                var resInner = new StackPanel { Spacing = 2 };
                resInner.Children.Add(resVal);
                resInner.Children.Add(resSub);
                var resCard = new Border
                {
                    CornerRadius = new CornerRadius(6),
                    BorderThickness = new Thickness(1),
                    Padding = new Thickness(14, 10, 14, 10),
                    Child = resInner
                };
                AppTheme.ApplyCardSurface(resCard);

                async Task<bool> RunLinkProbeAsync(CancellationToken ct)
                {
                    linkBar.Visibility = Visibility.Visible;
                    linkBar.IsIndeterminate = false;
                    linkBar.Value = 4;
                    linkVal.Text = "正在通过 ADB 通道测速...";
                    linkVal.Foreground = null;
                    linkSub.Text = "预热连接并测试持续传输吞吐（约 2.5 秒）";

                    bool preferPwc1 = dev.ClientApkInstalled && dev.ClientApkVersionCode >= 7;
                    var linkRes = await LinkBenchmarkService.RunAdbLinkSpeedTestAsync(
                        dev.Serial,
                        preferPwc1,
                        (pct, liveMbps) => dispatcher.TryEnqueue(() =>
                        {
                            if (ct.IsCancellationRequested) return;
                            linkBar.Value = pct;
                            linkVal.Text = $"测速中 · 实时 {liveMbps:0} Mbps";
                        }),
                        ct);

                    if (ct.IsCancellationRequested) return false;

                    linkBar.Visibility = Visibility.Collapsed;
                    if (linkRes.Success && linkRes.ThroughputMbps >= 10.0)
                    {
                        measuredLinkMbps = Math.Round(linkRes.ThroughputMbps);
                        measuredLinkRttMs = Math.Round(linkRes.RttMs, 1);
                        double videoAvail = PerformanceModel.GetVideoUsbBudgetMbps(measuredLinkMbps, dev.EnableAudio);
                        double reserved = PerformanceModel.GetReservedUsbMbps(dev.EnableAudio);
                        linkVal.Text = $"实测 {measuredLinkMbps:0} Mbps · RTT {measuredLinkRttMs:0.0} ms";
                        linkVal.Foreground = new SolidColorBrush(AppTheme.SuccessGreen);
                        linkSub.Text = $"{linkRes.MethodLabel} · 视频可用 {videoAvail:0} Mbps（已为音频/控制预留 {reserved:0} Mbps）";
                        log($"ADB 链路测速完成 ({dev.ShortTitle}, {linkRes.MethodLabel})：{measuredLinkMbps:0} Mbps, RTT {measuredLinkRttMs:0.0} ms");
                        return true;
                    }

                    linkVal.Text = "链路测速未成功";
                    linkVal.Foreground = new SolidColorBrush(AppTheme.WarningAmber);
                    linkSub.Text = string.IsNullOrEmpty(linkRes.Error) ? "请确认 ADB 连接稳定后重试" : linkRes.Error;
                    log($"ADB 链路测速失败 ({dev.ShortTitle})：{linkRes.Error}");
                    return false;
                }

                linkOnlyBtn.Click += async (_, _) =>
                {
                    CancelAllBenchmarks();
                    var cts = new CancellationTokenSource();
                    activeLinkCts = cts;
                    runBtn.IsEnabled = false;
                    linkOnlyBtn.IsEnabled = false;
                    try
                    {
                        await RunLinkProbeAsync(cts.Token);
                    }
                    finally
                    {
                        if (!cts.IsCancellationRequested)
                        {
                            runBtn.IsEnabled = true;
                            linkOnlyBtn.IsEnabled = true;
                        }
                    }
                };

                runBtn.Click += async (_, _) =>
                {
                    CancelAllBenchmarks();
                    var cancelBox = new CancelBox();
                    activeCancel = cancelBox;
                    var cts = new CancellationTokenSource();
                    activeLinkCts = cts;

                    runBtn.IsEnabled = false;
                    linkOnlyBtn.IsEnabled = false;

                    // Phase 1: ADB Channel Link Speed Test (~2.5s, works on both Wireless & USB ADB)
                    await RunLinkProbeAsync(cts.Token);
                    if (cts.IsCancellationRequested || Volatile.Read(ref cancelBox.CancelFlag) != 0) return;

                    // Phase 2: Native Client Decode Benchmark over ADB PWC1
                    if (!PyrowaveCoreNative.TryCheckDllLoaded(out var dllErr))
                    {
                        string dllPath = System.IO.Path.Combine(AppContext.BaseDirectory, PyrowaveCoreNative.DllName);
                        resVal.Text = System.IO.File.Exists(dllPath) ? "核心库加载失败" : "未找到核心库";
                        resSub.Text = dllErr;
                        log($"[设备解码评估] {resVal.Text}: {dllErr}");
                        runBtn.IsEnabled = true;
                        linkOnlyBtn.IsEnabled = true;
                        return;
                    }

                    rowsStack.Children.Clear();
                    resVal.Text = "正在启动设备客户端进行解码评估...";
                    resVal.Foreground = null;
                    resSub.Text = "每档测试 3 秒，通过即自动停止";

                    await DeviceProbeService.WakeAndroidClientAsync(dev.Serial, 2500);
                    if (Volatile.Read(ref cancelBox.CancelFlag) != 0) return;
                    await Task.Delay(350);
                    if (Volatile.Read(ref cancelBox.CancelFlag) != 0) return;

                    bool foundPassing = false;
                    double derivedEq = 0;
                    string? lastError = null;

                    foreach (var hz in candidateFps)
                    {
                        foreach (var c444 in new[] { true, false })
                        {
                            if (Volatile.Read(ref cancelBox.CancelFlag) != 0) break;

                            string chromaLabel = c444 ? "4:4:4" : "4:2:0";
                            double eq = PerformanceModel.Estimate(dev.NativeWidth, dev.NativeHeight, hz, c444, dev.SupportsHdr, 1, 1, 1).EquivalentMPixPerSec;
                            double budgetMs = 1000.0 / hz;

                            var rowUi = new BenchmarkRowUI(
                                $"{dev.NativeWidth} × {dev.NativeHeight} · {hz} Hz · {chromaLabel}",
                                $"压力 {eq:0} EQ-MPix/s · 帧预算 {budgetMs:0.0} ms");
                            rowsStack.Children.Add(rowUi.Root);
                            rowUi.SetRunning();

                            var snap = await RunSingleDecodeTierAsync(
                                dev.Serial, dev.NativeWidth, dev.NativeHeight, hz, c444, dev.SupportsHdr, preferredGpu, cancelBox);

                            if (Volatile.Read(ref cancelBox.CancelFlag) != 0) break;

                            if (!snap.Ok)
                            {
                                lastError = string.IsNullOrEmpty(snap.Error) ? "设备未返回有效解码基准结果" : snap.Error;
                                rowUi.SetDone(false, "通信或解码失败");
                                log($"解码评估失败 ({hz} Hz {chromaLabel}): {lastError}");
                                continue;
                            }

                            double stepBudget = snap.BudgetMs > 0 ? snap.BudgetMs : budgetMs;
                            double stepEq = snap.EqMpix > 0 ? snap.EqMpix : eq;
                            derivedEq = snap.AvgMs > 0
                                ? Math.Max(derivedEq, stepEq * (stepBudget / Math.Max(0.5, snap.AvgMs)))
                                : Math.Max(derivedEq, stepEq);

                            string summary = snap.Passed
                                ? $"通过 · {snap.AvgMs:0.0} ms (P95 {snap.P95Ms:0.0} ms)"
                                : $"超时 · {snap.AvgMs:0.0} ms (P95 {snap.P95Ms:0.0} ms)";
                            rowUi.SetDone(snap.Passed, summary);

                            if (snap.Passed)
                            {
                                foundPassing = true;
                                measuredDecodeEq = Math.Round(Math.Max(stepEq, derivedEq));
                                resVal.Text = $"解码上限 {measuredDecodeEq:0} EQ-MPix/s";
                                resVal.Foreground = null;
                                resSub.Text = $"已通过 {dev.NativeWidth}×{dev.NativeHeight} @ {hz} Hz {chromaLabel}（等效上限：{PerformanceModel.FormatTierEquivalent(measuredDecodeEq)}）";
                                log($"解码评估通过 ({dev.ShortTitle})：{hz} Hz {chromaLabel}, avg {snap.AvgMs:0.0} ms -> {measuredDecodeEq:0} EQ-MPix/s");
                                break;
                            }
                        }
                        if (foundPassing || Volatile.Read(ref cancelBox.CancelFlag) != 0) break;
                    }

                    if (Volatile.Read(ref cancelBox.CancelFlag) == 0)
                    {
                        if (!foundPassing)
                        {
                            if (derivedEq > 0)
                            {
                                measuredDecodeEq = Math.Max(60.0, Math.Round(derivedEq));
                                resVal.Text = $"设备性能受限（约 {measuredDecodeEq:0} EQ-MPix/s）";
                                resVal.Foreground = new SolidColorBrush(AppTheme.WarningAmber);
                                resSub.Text = "原生分辨率即使在 30 Hz 4:2:0 下仍可能掉帧，建议在主页选用 50% / 75% 缩放分辨率以获得流畅体验。";
                            }
                            else
                            {
                                resVal.Text = "解码评估未成功";
                                resVal.Foreground = new SolidColorBrush(AppTheme.WarningAmber);
                                resSub.Text = string.IsNullOrEmpty(lastError)
                                    ? "请确认设备客户端已打开且 ADB 调试已授权后重试"
                                    : lastError;
                            }
                        }

                        runBtn.Content = "重新评估";
                        runBtn.IsEnabled = true;
                        linkOnlyBtn.IsEnabled = true;
                    }
                };

                var sp = new StackPanel { Spacing = 8 };
                sp.Children.Add(topGrid);
                sp.Children.Add(linkCard);
                sp.Children.Add(rowsScroll);
                sp.Children.Add(resCard);
                bodyHost.Content = sp;
            }
            else
            {
                double hostMax = registry.HostMaxEncodeEqMPix > 0 ? registry.HostMaxEncodeEqMPix : 4000.0;
                double clientMax = measuredDecodeEq > 0 ? measuredDecodeEq : 1650.0;
                double linkMax = measuredLinkMbps >= 10.0
                    ? Math.Clamp(measuredLinkMbps, PerformanceModel.MinManualMbps, PerformanceModel.MaxManualMbps)
                    : PerformanceModel.EstimateLinkMbps(dev);

                var est = PerformanceModel.Estimate(
                    dev.NativeWidth, dev.NativeHeight, dev.CurrentRefreshHz,
                    chroma444: false, hdr10: false,
                    hostMax, clientMax, linkMax, inFlight: 2,
                    enableAudio: dev.EnableAudio, isWireless: dev.IsWireless);

                var pillColor = est.Feasibility switch
                {
                    FeasibilityLevel.Available => AppTheme.SuccessGreen,
                    FeasibilityLevel.Marginal => AppTheme.WarningAmber,
                    _ => AppTheme.DangerRed
                };
                var pillLabel = est.Feasibility switch
                {
                    FeasibilityLevel.Available => "推荐 · 可用",
                    FeasibilityLevel.Marginal => "边缘",
                    _ => "高负载"
                };

                var summaryTop = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
                summaryTop.Children.Add(new TextBlock
                {
                    Text = $"{dev.NativeWidth} × {dev.NativeHeight} · {dev.CurrentRefreshHz} Hz · 4:2:0 · SDR 广色域",
                    FontSize = 15,
                    FontWeight = FontWeights.SemiBold
                });
                summaryTop.Children.Add(AppTheme.CreatePill(pillLabel, pillColor));

                var summarySub = new TextBlock
                {
                    Text = $"推荐视频码率 {est.EffectiveBitrateMbps:0} Mbps（约 {est.FrameBudgetKiB:0} KiB/帧 · 已为音频/控制预留 {est.ReservedUsbMbps:0} Mbps）· 预计管线延迟 {est.EstimatedFrameMs:0.0} ms",
                    FontSize = 12,
                    Opacity = 0.7,
                    TextWrapping = TextWrapping.Wrap
                };

                var recStack = new StackPanel { Spacing = 4 };
                recStack.Children.Add(summaryTop);
                recStack.Children.Add(summarySub);
                var recCard = new Border
                {
                    CornerRadius = new CornerRadius(6),
                    BorderThickness = new Thickness(1),
                    Padding = new Thickness(14, 12, 14, 12),
                    Child = recStack
                };
                AppTheme.ApplyCardSurface(recCard);

                string linkMeterTitle = dev.IsWireless ? "无线 ADB 链路带宽" : "USB 链路带宽";
                string linkMeterDetail = measuredLinkMbps >= 10.0
                    ? $"实测 {linkMax:0} Mbps（视频可用 {est.VideoUsbCapMbps:0} Mbps）"
                    : $"估算 {linkMax:0} Mbps（视频可用 {est.VideoUsbCapMbps:0} Mbps）";

                var metersCardInner = new StackPanel { Spacing = 10 };
                metersCardInner.Children.Add(BuildLoadMeter("本机编码负载", est.HostLoadPercent, $"上限 {hostMax:0} EQ-MPix/s"));
                metersCardInner.Children.Add(BuildLoadMeter(linkMeterTitle, est.UsbLoadPercent, linkMeterDetail));
                metersCardInner.Children.Add(BuildLoadMeter("设备解码负载", est.ClientLoadPercent, $"上限 {clientMax:0} EQ-MPix/s"));
                var metersCard = new Border
                {
                    CornerRadius = new CornerRadius(6),
                    BorderThickness = new Thickness(1),
                    Padding = new Thickness(14, 12, 14, 12),
                    Child = metersCardInner
                };
                AppTheme.ApplyCardSurface(metersCard);

                var autoCheck = new CheckBox
                {
                    Content = "此设备上线（USB 或无线 ADB）时自动启动客户端并开始投屏",
                    IsChecked = autoConnectChecked
                };
                autoCheck.Checked += (_, _) => autoConnectChecked = true;
                autoCheck.Unchecked += (_, _) => autoConnectChecked = false;

                var sp = new StackPanel { Spacing = 10 };
                sp.Children.Add(recCard);
                sp.Children.Add(metersCard);
                sp.Children.Add(autoCheck);
                bodyHost.Content = sp;
            }
        }

        prevBtn.Click += (_, _) => { CancelAllBenchmarks(); if (step > 0) { step--; RenderStep(); } };
        nextBtn.Click += (_, _) =>
        {
            CancelAllBenchmarks();
            if (step < 3)
            {
                step++;
                RenderStep();
            }
            else
            {
                if (!string.IsNullOrWhiteSpace(editedName)) dev.DisplayName = editedName.Trim();
                if (measuredDecodeEq > 0) dev.MaxDecodeEqMPix = measuredDecodeEq;
                if (measuredLinkMbps >= 10.0) dev.MeasuredLinkMbps = measuredLinkMbps;
                if (measuredLinkRttMs > 0) dev.MeasuredLinkRttMs = measuredLinkRttMs;
                dev.AutoConnectOnPlug = autoConnectChecked;
                dev.WizardCompleted = true;
                ProfileHelper.SaveRegistry(registry);
                log($"完成配置向导：{dev.ShortTitle}（链路 {(dev.MeasuredLinkMbps >= 10 ? $"{dev.MeasuredLinkMbps:0} Mbps 实测" : dev.UsbSpeed)}，解码上限 {dev.MaxDecodeEqMPix:0} EQ-MPix/s）");
                completed = true;
                dialog.Hide();
            }
        };
        cancelBtn.Click += (_, _) => { CancelAllBenchmarks(); dialog.Hide(); };

        RenderStep();
        await dialog.ShowAsync();
        CancelAllBenchmarks();
        return completed;
    }
}
