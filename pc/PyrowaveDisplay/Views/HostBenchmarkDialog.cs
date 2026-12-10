using System;
using System.IO;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using PyrowaveDisplay.Models;
using PyrowaveDisplay.Native;
using Windows.UI;

namespace PyrowaveDisplay.Views;

/// <summary>
/// Host GPU PyroWave encode benchmark dialog with a clean result page
/// showing overall score and theoretical FPS across 1080p/1440p/4K/8K in 4:2:0 and 4:4:4.
/// </summary>
internal static class HostBenchmarkDialog
{
    private readonly record struct EncodeTierSnapshot(
        string Id,
        int Width,
        int Height,
        int Fps,
        bool Chroma444,
        bool Passed,
        double AvgMs,
        double BudgetMs,
        double EqMpix);

    private sealed class BenchState
    {
        public readonly DispatcherQueue Dispatcher;
        public readonly Action<EncodeTierSnapshot> OnTierUi;
        public int CancelFlag;

        public BenchState(DispatcherQueue dispatcher, Action<EncodeTierSnapshot> onTierUi)
        {
            Dispatcher = dispatcher;
            OnTierUi = onTierUi;
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnNativeEncodeTier(PyrowaveCoreNative.PwBenchTierResult* r, nint userData)
    {
        if (r is null || userData == 0) return;
        try
        {
            if (GCHandle.FromIntPtr(userData).Target is not BenchState state) return;
            var snap = new EncodeTierSnapshot(
                PyrowaveCoreNative.ReadFixedUtf8(r->IdUtf8, 32),
                r->Width,
                r->Height,
                r->Fps,
                r->Chroma444 != 0,
                r->Passed != 0,
                r->AvgMs,
                r->BudgetMs,
                r->EqMpix);
            state.Dispatcher.TryEnqueue(() => state.OnTierUi(snap));
        }
        catch { }
    }

    private static unsafe (int Rc, double MaxEq, string? ErrDetail) RunEncodeBenchNative(
        BenchState state,
        GpuAdapterItem? targetGpu)
    {
        var gch = GCHandle.Alloc(state);
        try
        {
            var cfg = new PyrowaveCoreNative.PwBenchEncodeConfig
            {
                StructSize = (uint)sizeof(PyrowaveCoreNative.PwBenchEncodeConfig),
                DisplayIndex = 0,
                HdrMode = -1,
                ForceCpuUpload = 0,
                ForceLinear = 0,
                HasGpuLuid = (byte)(targetGpu is not null ? 1 : 0),
                GpuLuidLow = targetGpu?.LuidLow ?? 0,
                GpuLuidHigh = targetGpu?.LuidHigh ?? 0
            };
            double maxEq = 0;
            fixed (int* pCancel = &state.CancelFlag)
            {
                int r = PyrowaveCoreNative.pw_bench_encode(
                    &cfg,
                    &OnNativeEncodeTier,
                    pCancel,
                    GCHandle.ToIntPtr(gch),
                    &maxEq);
                return (r, maxEq, null);
            }
        }
        catch (Exception ex)
        {
            return ((int)PwErrorCode.Internal, 0.0, ex.Message);
        }
        finally
        {
            gch.Free();
        }
    }

    private static UIElement BuildResultPage(string gpuName, double eqMPix)
    {
        var page = new StackPanel { Spacing = 12 };

        // ---- Top: Score Summary Card ----
        var scoreRow = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            Spacing = 6,
            VerticalAlignment = VerticalAlignment.Bottom
        };
        scoreRow.Children.Add(new TextBlock
        {
            Text = $"{eqMPix:0}",
            FontSize = 30,
            FontWeight = FontWeights.SemiBold,
            Foreground = new SolidColorBrush(AppTheme.AccentBlue)
        });
        scoreRow.Children.Add(new TextBlock
        {
            Text = "EQ-MPix/s",
            FontSize = 13,
            Opacity = 0.68,
            Margin = new Thickness(0, 0, 0, 5),
            VerticalAlignment = VerticalAlignment.Bottom
        });

        var topGrid = new Grid
        {
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                new ColumnDefinition { Width = GridLength.Auto }
            }
        };
        var leftSummary = new StackPanel { Spacing = 2 };
        leftSummary.Children.Add(new TextBlock
        {
            Text = "跑分详情",
            FontSize = 12,
            Opacity = 0.62
        });
        leftSummary.Children.Add(scoreRow);
        leftSummary.Children.Add(new TextBlock
        {
            Text = gpuName,
            FontSize = 13,
            Opacity = 0.85,
            TextTrimming = TextTrimming.CharacterEllipsis
        });
        Grid.SetColumn(leftSummary, 0);
        topGrid.Children.Add(leftSummary);

        var scoreCard = new Border
        {
            CornerRadius = new CornerRadius(8),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(16, 14, 16, 14),
            Child = topGrid
        };
        AppTheme.ApplyCardSurface(scoreCard);
        page.Children.Add(scoreCard);

        // ---- Bottom: Theoretical FPS Table (4:2:0 & 4:4:4) ----
        var tableStack = new StackPanel { Spacing = 0 };

        var headerRow = new Grid
        {
            Padding = new Thickness(14, 10, 14, 8),
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                new ColumnDefinition { Width = new GridLength(104) },
                new ColumnDefinition { Width = new GridLength(104) }
            }
        };
        var hRes = new TextBlock { Text = "分辨率", FontSize = 12, FontWeight = FontWeights.SemiBold, Opacity = 0.65 };
        var h420 = new TextBlock { Text = "4:2:0 理论帧率", FontSize = 12, FontWeight = FontWeights.SemiBold, Opacity = 0.65, HorizontalAlignment = HorizontalAlignment.Right };
        var h444 = new TextBlock { Text = "4:4:4 理论帧率", FontSize = 12, FontWeight = FontWeights.SemiBold, Opacity = 0.65, HorizontalAlignment = HorizontalAlignment.Right };
        Grid.SetColumn(hRes, 0);
        Grid.SetColumn(h420, 1);
        Grid.SetColumn(h444, 2);
        headerRow.Children.Add(hRes);
        headerRow.Children.Add(h420);
        headerRow.Children.Add(h444);
        tableStack.Children.Add(headerRow);

        var resolutions = new (string Label, string Dims, int W, int H)[]
        {
            ("1080p", "1920 × 1080", 1920, 1080),
            ("1440p", "2560 × 1440", 2560, 1440),
            ("4K",    "3840 × 2160", 3840, 2160),
            ("8K",    "7680 × 4320", 7680, 4320)
        };

        var dividerBrush = new SolidColorBrush(Color.FromArgb(26, 128, 128, 128));
        foreach (var r in resolutions)
        {
            tableStack.Children.Add(new Border { Height = 1, Background = dividerBrush });

            int fps420 = PerformanceModel.EstimateTheoreticalFps(eqMPix, r.W, r.H, chroma444: false);
            int fps444 = PerformanceModel.EstimateTheoreticalFps(eqMPix, r.W, r.H, chroma444: true);

            var row = new Grid
            {
                Padding = new Thickness(14, 10, 14, 10),
                ColumnDefinitions =
                {
                    new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                    new ColumnDefinition { Width = new GridLength(104) },
                    new ColumnDefinition { Width = new GridLength(104) }
                }
            };

            var namePanel = new StackPanel
            {
                Orientation = Orientation.Horizontal,
                Spacing = 8,
                VerticalAlignment = VerticalAlignment.Center
            };
            namePanel.Children.Add(new TextBlock { Text = r.Label, FontSize = 14, FontWeight = FontWeights.SemiBold });
            namePanel.Children.Add(new TextBlock { Text = r.Dims, FontSize = 12, Opacity = 0.55, VerticalAlignment = VerticalAlignment.Center });

            var val420 = new TextBlock
            {
                Text = $"{fps420} fps",
                FontSize = 14,
                FontWeight = FontWeights.SemiBold,
                HorizontalAlignment = HorizontalAlignment.Right,
                VerticalAlignment = VerticalAlignment.Center
            };
            var val444 = new TextBlock
            {
                Text = $"{fps444} fps",
                FontSize = 14,
                Opacity = 0.85,
                HorizontalAlignment = HorizontalAlignment.Right,
                VerticalAlignment = VerticalAlignment.Center
            };

            Grid.SetColumn(namePanel, 0);
            Grid.SetColumn(val420, 1);
            Grid.SetColumn(val444, 2);
            row.Children.Add(namePanel);
            row.Children.Add(val420);
            row.Children.Add(val444);
            tableStack.Children.Add(row);
        }

        var tableCard = new Border
        {
            CornerRadius = new CornerRadius(8),
            BorderThickness = new Thickness(1),
            Child = tableStack
        };
        AppTheme.ApplyCardSurface(tableCard);
        page.Children.Add(tableCard);

        return page;
    }

    private static UIElement BuildMessageCard(string title, string subtitle, bool isBusy = false)
    {
        var inner = new StackPanel
        {
            Spacing = 10,
            HorizontalAlignment = HorizontalAlignment.Center,
            Padding = new Thickness(16, 26, 16, 26)
        };
        if (isBusy)
        {
            inner.Children.Add(new ProgressRing
            {
                IsActive = true,
                Width = 32,
                Height = 32,
                HorizontalAlignment = HorizontalAlignment.Center
            });
        }
        inner.Children.Add(new TextBlock
        {
            Text = title,
            FontSize = 16,
            FontWeight = FontWeights.SemiBold,
            HorizontalAlignment = HorizontalAlignment.Center,
            TextAlignment = TextAlignment.Center
        });
        inner.Children.Add(new TextBlock
        {
            Text = subtitle,
            FontSize = 12,
            Opacity = 0.68,
            HorizontalAlignment = HorizontalAlignment.Center,
            TextAlignment = TextAlignment.Center,
            TextWrapping = TextWrapping.Wrap
        });

        var card = new Border
        {
            CornerRadius = new CornerRadius(8),
            BorderThickness = new Thickness(1),
            Child = inner
        };
        AppTheme.ApplyCardSurface(card);
        return card;
    }

    public static async Task<bool> ShowAsync(
        XamlRoot xamlRoot,
        DeviceRegistryFile registry,
        HostEnvironmentInfo hostEnv,
        Action<string> log,
        GpuAdapterItem? preferredGpu = null)
    {
        var dispatcher = DispatcherQueue.GetForCurrentThread();
        GpuAdapterItem? selectedGpu = preferredGpu
            ?? hostEnv.GpuAdapters.Find(g => g.HasPrimaryDisplay)
            ?? (hostEnv.GpuAdapters.Count > 0 ? hostEnv.GpuAdapters[0] : null);
        string gpuName = selectedGpu?.Name
            ?? (!string.IsNullOrWhiteSpace(hostEnv.PrimaryGpuName) ? hostEnv.PrimaryGpuName : "本机显卡");
        string resultGpuName = !string.IsNullOrWhiteSpace(registry.HostGpuName) ? registry.HostGpuName : gpuName;

        bool running = false;
        double measuredEqMPix = registry.HostMaxEncodeEqMPix;
        BenchState? activeState = null;

        var headerGrid = new Grid
        {
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                new ColumnDefinition { Width = GridLength.Auto }
            }
        };
        var gpuStack = new StackPanel { Spacing = 2 };
        var gpuTitleText = new TextBlock { Text = gpuName, FontSize = 15, FontWeight = FontWeights.SemiBold };
        gpuStack.Children.Add(gpuTitleText);
        gpuStack.Children.Add(new TextBlock { Text = "评估本机显卡编码上限与理论帧率", FontSize = 12, Opacity = 0.65 });
        Grid.SetColumn(gpuStack, 0);

        ComboBox? gpuPicker = null;
        if (hostEnv.GpuAdapters.Count > 1)
        {
            var labels = new string[hostEnv.GpuAdapters.Count];
            int initIdx = 0;
            for (int i = 0; i < hostEnv.GpuAdapters.Count; i++)
            {
                labels[i] = hostEnv.GpuAdapters[i].DisplayLabel;
                if (selectedGpu is not null &&
                    hostEnv.GpuAdapters[i].LuidLow == selectedGpu.LuidLow &&
                    hostEnv.GpuAdapters[i].LuidHigh == selectedGpu.LuidHigh)
                {
                    initIdx = i;
                }
            }
            gpuPicker = AppTheme.CreateComboBox(labels);
            gpuPicker.HorizontalAlignment = HorizontalAlignment.Stretch;
            gpuPicker.Width = double.NaN;
            gpuPicker.SelectedIndex = initIdx;
            gpuPicker.SelectionChanged += (_, _) =>
            {
                int idx = gpuPicker.SelectedIndex;
                if (idx >= 0 && idx < hostEnv.GpuAdapters.Count)
                {
                    selectedGpu = hostEnv.GpuAdapters[idx];
                    gpuName = selectedGpu.Name;
                    gpuTitleText.Text = gpuName;
                }
            };
        }

        var startBtn = new Button { Content = measuredEqMPix > 0 ? "重新测试" : "开始测试", Width = 104 };
        AppTheme.ApplyAccentButton(startBtn);
        Grid.SetColumn(startBtn, 1);
        headerGrid.Children.Add(gpuStack);
        headerGrid.Children.Add(startBtn);

        var contentHost = new Grid();
        void ShowView(UIElement view)
        {
            contentHost.Children.Clear();
            contentHost.Children.Add(view);
        }

        if (measuredEqMPix > 0)
        {
            ShowView(BuildResultPage(resultGpuName, measuredEqMPix));
        }
        else
        {
            ShowView(BuildMessageCard("尚未测试", "点击右上角「开始测试」评估显卡编码性能"));
        }

        var body = new StackPanel { Spacing = 12, Width = 460 };
        body.Children.Add(headerGrid);
        if (gpuPicker is not null) body.Children.Add(gpuPicker);
        body.Children.Add(contentHost);

        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            Title = "本机编码性能",
            Content = body,
            PrimaryButtonText = "保存结果",
            CloseButtonText = "关闭",
            DefaultButton = ContentDialogButton.Primary,
            IsPrimaryButtonEnabled = measuredEqMPix > 0
        };

        void CancelBench()
        {
            var st = activeState;
            if (st is not null) Interlocked.Exchange(ref st.CancelFlag, 1);
        }
        dialog.Closing += (_, _) => CancelBench();

        startBtn.Click += async (_, _) =>
        {
            if (running) return;
            if (!PyrowaveCoreNative.TryCheckDllLoaded(out var dllErr))
            {
                string dllPath = Path.Combine(AppContext.BaseDirectory, PyrowaveCoreNative.DllName);
                string title = File.Exists(dllPath) ? "核心库加载失败" : "未找到核心库";
                ShowView(BuildMessageCard(title, dllErr));
                log($"[本机编码跑分] {title}: {dllErr}");
                return;
            }

            running = true;
            startBtn.IsEnabled = false;
            if (gpuPicker is not null) gpuPicker.IsEnabled = false;
            dialog.IsPrimaryButtonEnabled = false;

            var testingStatusSub = new TextBlock
            {
                Text = "正在测试，通常需要数秒...",
                FontSize = 12,
                Opacity = 0.68,
                HorizontalAlignment = HorizontalAlignment.Center,
                TextAlignment = TextAlignment.Center
            };
            var testingInner = new StackPanel
            {
                Spacing = 10,
                HorizontalAlignment = HorizontalAlignment.Center,
                Padding = new Thickness(16, 28, 16, 28)
            };
            testingInner.Children.Add(new ProgressRing { IsActive = true, Width = 32, Height = 32, HorizontalAlignment = HorizontalAlignment.Center });
            testingInner.Children.Add(new TextBlock
            {
                Text = "正在评估显卡编码性能",
                FontSize = 16,
                FontWeight = FontWeights.SemiBold,
                HorizontalAlignment = HorizontalAlignment.Center
            });
            testingInner.Children.Add(testingStatusSub);
            var testingCard = new Border
            {
                CornerRadius = new CornerRadius(8),
                BorderThickness = new Thickness(1),
                Child = testingInner
            };
            AppTheme.ApplyCardSurface(testingCard);
            ShowView(testingCard);

            log($"[本机编码跑分] 开始测试显卡: {gpuName}{(selectedGpu is not null ? $" (LUID {selectedGpu.LuidHigh:X8}:{selectedGpu.LuidLow:X8})" : "")}");

            double bestEq = 0;
            int stepCount = 0;
            BenchState? state = null;
            state = new BenchState(dispatcher, snap =>
            {
                if (Volatile.Read(ref state!.CancelFlag) != 0) return;
                stepCount++;
                if (snap.Passed && snap.EqMpix > bestEq)
                {
                    bestEq = snap.EqMpix;
                    testingStatusSub.Text = $"已测得 {bestEq:0} EQ-MPix/s，正在精确测量上限...";
                }
                string summary = snap.AvgMs > 0
                    ? $"{(snap.Passed ? "PASS" : "FAIL")} {snap.AvgMs:0.0}/{snap.BudgetMs:0.0}ms"
                    : (snap.Passed ? "PASS" : "FAIL");
                log($"[本机编码跑分] #{stepCount} ({snap.Id}): {snap.EqMpix:0} EQ ({snap.Width}x{snap.Height}@{snap.Fps}Hz) -> {summary}");
            });
            activeState = state;

            var gpuSnapshot = selectedGpu;
            var testedGpuName = gpuName;
            var (rc, doneEq, errDetail) = await Task.Run(() => RunEncodeBenchNative(state, gpuSnapshot));

            if (Volatile.Read(ref state.CancelFlag) != 0)
            {
                running = false;
                return;
            }

            double finalEq = doneEq > 0 ? doneEq : bestEq;
            if (finalEq > 0)
            {
                measuredEqMPix = Math.Round(finalEq);
                resultGpuName = testedGpuName;
                ShowView(BuildResultPage(resultGpuName, measuredEqMPix));
                dialog.IsPrimaryButtonEnabled = true;
                log($"[本机编码跑分] 完成：{resultGpuName} 得分 {measuredEqMPix:0} EQ-MPix/s（4:2:0 {PerformanceModel.FormatTheoreticalFps(measuredEqMPix, false)} | 4:4:4 {PerformanceModel.FormatTheoreticalFps(measuredEqMPix, true)}）");
            }
            else
            {
                string detail = !string.IsNullOrEmpty(errDetail)
                    ? errDetail
                    : (rc == (int)PwErrorCode.Cancelled ? "测试已取消" : $"未能获取有效性能结果 (code {rc})");
                ShowView(BuildMessageCard("测试未完成", detail));
            }

            running = false;
            startBtn.Content = "重新测试";
            startBtn.IsEnabled = true;
            if (gpuPicker is not null) gpuPicker.IsEnabled = true;
        };

        var result = await dialog.ShowAsync();
        CancelBench();

        if (result == ContentDialogResult.Primary && measuredEqMPix > 0)
        {
            registry.HostGpuName = resultGpuName;
            registry.HostMaxEncodeEqMPix = measuredEqMPix;
            ProfileHelper.SaveRegistry(registry);
            log($"已保存本机编码性能：{resultGpuName} ({measuredEqMPix:0} EQ-MPix/s)");
            return true;
        }
        return false;
    }
}
