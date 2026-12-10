using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using PyrowaveDisplay.Models;
using PyrowaveDisplay.Native;

namespace PyrowaveDisplay.Views;

/// <summary>
/// Host GPU maximum PyroWave encode benchmark dialog (up to 8K 240 Hz),
/// invoking pyrowave_core.dll pw_bench_encode directly with instant volatile cancel support.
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

    public static async Task<bool> ShowAsync(
        XamlRoot xamlRoot,
        DeviceRegistryFile registry,
        HostEnvironmentInfo hostEnv,
        Action<string> log,
        GpuAdapterItem? preferredGpu = null)
    {
        var dispatcher = DispatcherQueue.GetForCurrentThread();
        GpuAdapterItem? selectedGpu = preferredGpu ?? hostEnv.GpuAdapters.Find(g => g.HasPrimaryDisplay) ?? (hostEnv.GpuAdapters.Count > 0 ? hostEnv.GpuAdapters[0] : null);
        string gpuName = selectedGpu?.Name ?? (!string.IsNullOrWhiteSpace(hostEnv.PrimaryGpuName) ? hostEnv.PrimaryGpuName : "本机显卡");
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
        gpuStack.Children.Add(new TextBlock { Text = "Vulkan PyroWave 自适应跑分（500 EQ 起步倍增 + 二分收敛，精度 ≤ 100 EQ）", FontSize = 12, Opacity = 0.65 });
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

        var startBtn = new Button { Content = measuredEqMPix > 0 ? "重新检测" : "开始检测", Width = 110 };
        AppTheme.ApplyAccentButton(startBtn);
        Grid.SetColumn(startBtn, 1);
        headerGrid.Children.Add(gpuStack);
        headerGrid.Children.Add(startBtn);

        var rowsStack = new StackPanel { Spacing = 4 };
        var rowsScroll = new ScrollViewer
        {
            MaxHeight = 280,
            VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
            HorizontalScrollMode = ScrollMode.Disabled,
            HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
            Content = rowsStack
        };
        void ShowIdlePreview()
        {
            rowsStack.Children.Clear();
            var preview = new BenchmarkRowUI(
                "500 EQ-MPix/s · 起始探测",
                "通过则倍增压力，超时后二分回退收敛，误差控制在 100 EQ 内");
            rowsStack.Children.Add(preview.Root);
        }
        ShowIdlePreview();

        static string FormatPhaseLabel(string id)
        {
            if (id.StartsWith("start", StringComparison.OrdinalIgnoreCase)) return "起始探测";
            if (id.StartsWith("up", StringComparison.OrdinalIgnoreCase)) return "倍增探测";
            if (id.StartsWith("down", StringComparison.OrdinalIgnoreCase)) return "回退探测";
            if (id.StartsWith("bisect", StringComparison.OrdinalIgnoreCase)) return "二分收敛";
            return "编码探测";
        }

        var resultTitle = new TextBlock
        {
            Text = measuredEqMPix > 0 ? $"{measuredEqMPix:0} EQ-MPix/s" : "尚未检测",
            FontSize = 20,
            FontWeight = FontWeights.SemiBold
        };
        var resultSub = new TextBlock
        {
            Text = measuredEqMPix > 0
                ? $"理论帧数（4:2:0）：{PerformanceModel.FormatTheoreticalFps(measuredEqMPix)}"
                : "点击右上角「开始检测」开始显卡自适应跑分",
            FontSize = 12,
            Opacity = 0.68,
            TextWrapping = TextWrapping.Wrap
        };
        var resultStack = new StackPanel { Spacing = 2 };
        resultStack.Children.Add(resultTitle);
        resultStack.Children.Add(resultSub);
        var resultCard = new Border
        {
            CornerRadius = new CornerRadius(6),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(14, 12, 14, 12),
            Child = resultStack
        };
        AppTheme.ApplyCardSurface(resultCard);

        var body = new StackPanel { Spacing = 12, Width = 480 };
        body.Children.Add(headerGrid);
        if (gpuPicker is not null) body.Children.Add(gpuPicker);
        body.Children.Add(rowsScroll);
        body.Children.Add(resultCard);

        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            Title = "本机编码性能检测",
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
                resultTitle.Text = File.Exists(dllPath) ? "核心库加载失败" : "未找到核心库";
                resultSub.Text = dllErr;
                log($"[本机编码检测] {resultTitle.Text}: {dllErr}");
                return;
            }

            running = true;
            startBtn.IsEnabled = false;
            if (gpuPicker is not null) gpuPicker.IsEnabled = false;
            dialog.IsPrimaryButtonEnabled = false;
            rowsStack.Children.Clear();
            var pendingRow = new BenchmarkRowUI("正在探测下一档压力...", "Vulkan 实时编码采样中");
            pendingRow.SetRunning();
            rowsStack.Children.Add(pendingRow.Root);
            resultTitle.Text = "正在运行自适应跑分...";
            resultSub.Text = $"测试显卡：{gpuName} · 500 EQ 起步倍增 + 二分收敛（精度 ≤ 100 EQ）";
            log($"[本机编码跑分] 开始测试显卡: {gpuName}{(selectedGpu is not null ? $" (LUID {selectedGpu.LuidHigh:X8}:{selectedGpu.LuidLow:X8})" : "")}");

            double bestEq = 0;
            int stepCount = 0;
            BenchState? state = null;
            state = new BenchState(dispatcher, snap =>
            {
                if (Volatile.Read(ref state!.CancelFlag) != 0) return;

                stepCount++;
                string phase = FormatPhaseLabel(snap.Id);
                var rowUi = new BenchmarkRowUI(
                    $"#{stepCount} · {snap.EqMpix:0} EQ-MPix/s（{phase}）",
                    $"{snap.Width}×{snap.Height} @ {snap.Fps} Hz {(snap.Chroma444 ? "4:4:4" : "4:2:0")} · 帧预算 {snap.BudgetMs:0.0} ms");

                string summary = snap.AvgMs > 0
                    ? $"{(snap.Passed ? "通过" : "超时")} · {snap.AvgMs:0.0} / {snap.BudgetMs:0.0} ms"
                    : (snap.Passed ? "通过" : "超出显卡限制");
                rowUi.SetDone(snap.Passed, summary);

                int insertIdx = Math.Max(0, rowsStack.Children.Count - 1);
                rowsStack.Children.Insert(insertIdx, rowUi.Root);
                rowsScroll.UpdateLayout();
                rowsScroll.ChangeView(null, rowsScroll.ScrollableHeight, null, disableAnimation: true);

                if (snap.Passed && snap.EqMpix > bestEq)
                {
                    bestEq = snap.EqMpix;
                    resultTitle.Text = $"当前通过 {bestEq:0} EQ-MPix/s";
                    resultSub.Text = $"测试显卡：{gpuName} · 正在继续收敛显卡极限...";
                }
                log($"[本机编码跑分] #{stepCount} {phase}: {snap.EqMpix:0} EQ ({snap.Width}x{snap.Height}@{snap.Fps}Hz) -> {summary}");
            });
            activeState = state;

            var gpuSnapshot = selectedGpu;
            var (rc, doneEq, errDetail) = await Task.Run(() => RunEncodeBenchNative(state, gpuSnapshot));

            rowsStack.Children.Remove(pendingRow.Root);

            if (Volatile.Read(ref state.CancelFlag) != 0)
            {
                running = false;
                return;
            }

            double finalEq = doneEq > 0 ? doneEq : bestEq;
            if (finalEq > 0)
            {
                measuredEqMPix = Math.Round(finalEq);
                resultTitle.Text = $"{measuredEqMPix:0} EQ-MPix/s";
                resultSub.Text = $"理论帧数（4:2:0）：{PerformanceModel.FormatTheoreticalFps(measuredEqMPix)}";
                dialog.IsPrimaryButtonEnabled = true;
                log($"[本机编码跑分] 完成：{gpuName} 最终得分 {measuredEqMPix:0} EQ-MPix/s（{PerformanceModel.FormatTheoreticalFps(measuredEqMPix)}，共 {stepCount} 轮）");
            }
            else
            {
                resultTitle.Text = "检测未完成";
                resultSub.Text = !string.IsNullOrEmpty(errDetail)
                    ? errDetail
                    : (rc == (int)PwErrorCode.Cancelled ? "检测已取消" : $"未能获取到有效编码基准数据 (code {rc})");
            }

            running = false;
            startBtn.Content = "重新检测";
            startBtn.IsEnabled = true;
            if (gpuPicker is not null) gpuPicker.IsEnabled = true;
        };

        var result = await dialog.ShowAsync();
        CancelBench();

        if (result == ContentDialogResult.Primary && measuredEqMPix > 0)
        {
            registry.HostGpuName = gpuName;
            registry.HostMaxEncodeEqMPix = measuredEqMPix;
            ProfileHelper.SaveRegistry(registry);
            log($"已保存本机编码性能上限：{gpuName} ({measuredEqMPix:0} EQ-MPix/s)");
            return true;
        }
        return false;
    }
}
