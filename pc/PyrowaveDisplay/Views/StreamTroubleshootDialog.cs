using System;
using System.Collections.Generic;
using System.Threading.Tasks;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;

namespace PyrowaveDisplay.Views;

internal enum StreamFailureAction
{
    Close,
    CopyDiagnostics,
    OpenSettings
}

internal static class StreamTroubleshootDialog
{
    private readonly record struct FailureGuidance(
        string Title,
        string Summary,
        string DetailLine,
        string[] Suggestions);

    private static FailureGuidance Classify(string stateMessage, string recentSessionLogs)
    {
        string combined = (stateMessage ?? "") + "\n" + (recentSessionLogs ?? "");

        string detailLine = ExtractMostRelevantDetail(stateMessage, recentSessionLogs);

        bool isDxgiCapture =
            combined.Contains("0x887A0026", StringComparison.OrdinalIgnoreCase) ||
            combined.Contains("0x80070005", StringComparison.OrdinalIgnoreCase) ||
            combined.Contains("DXGI duplication access lost", StringComparison.OrdinalIgnoreCase) ||
            combined.Contains("DuplicateOutput failed", StringComparison.OrdinalIgnoreCase) ||
            combined.Contains("未获取到首帧画面", StringComparison.OrdinalIgnoreCase) ||
            combined.Contains("抓取初始化失败", StringComparison.OrdinalIgnoreCase);

        if (isDxgiCapture)
        {
            return new FailureGuidance(
                "无法抓取画面（DXGI 访问受阻）",
                "系统阻止了桌面画面抓取，或目标显示器的输出模式被外部环境持续重置。",
                detailLine,
                [
                    "检查其他远程桌面或隐私屏软件：若正在使用 GameViewer、Parsec、向日葵、ToDesk 等软件的隐私黑屏/独占模式，或电脑处于锁屏/屏保状态，请先关闭后再连接。",
                    "检查 Windows 系统级显卡覆写（多显卡笔记本常见）：打开「Windows 设置 → 系统 → 屏幕 → 显示卡」，如曾为 PyrowaveDisplay.exe 手动指定过特定显卡，请移除该覆写，改用本软件「设置 → 渲染与编码显卡」切换。",
                    "尝试切换显卡或显示模式：前往「设置 → 渲染与编码显卡」切换另一张 GPU 重试，或暂时切换为「镜像主屏」确认是否由虚拟屏驱动引起。"
                ]);
        }

        bool isVddFailure =
            combined.Contains("虚拟显示器", StringComparison.OrdinalIgnoreCase) ||
            combined.Contains("虚拟扩展屏", StringComparison.OrdinalIgnoreCase) ||
            combined.Contains("未在 DXGI 枚举中找到新建虚拟屏", StringComparison.OrdinalIgnoreCase) ||
            combined.Contains("SudoVDA", StringComparison.OrdinalIgnoreCase) ||
            combined.Contains("Sunshine 虚拟显示器", StringComparison.OrdinalIgnoreCase);

        if (isVddFailure)
        {
            return new FailureGuidance(
                "虚拟扩展副屏未能激活",
                "虚拟显示器未能进入活动扩展拓扑，或未能在超时时间内就绪。",
                detailLine,
                [
                    "确认 Windows 投影模式：按 Win + P 并选择「扩展」，确保系统未停留在「仅电脑屏幕」。",
                    "检查 Windows 显示设置：打开「Windows 设置 → 系统 → 屏幕」，确认未将新建的虚拟显示器设为「断开此显示器」。",
                    "多显卡设备请尝试在「设置 → 渲染与编码显卡」中手动指定主屏所连接的显卡或独立显卡后再重试。"
                ]);
        }

        bool isDeviceTimeout =
            combined.Contains("设备超过 10 秒无响应或已断开", StringComparison.OrdinalIgnoreCase) ||
            combined.Contains("无法连上平板接收端", StringComparison.OrdinalIgnoreCase) ||
            combined.Contains("等待 USB 设备", StringComparison.OrdinalIgnoreCase);

        if (isDeviceTimeout)
        {
            return new FailureGuidance(
                "未能连接到设备客户端",
                "电脑端在超时时间内未收到设备端接收程序响应。",
                detailLine,
                [
                    "请解锁设备屏幕，确认 Android 端 Pyrowave 客户端已打开并停留在前台，然后重新点击连接。",
                    "检查 USB 数据线与接口连接，确认设备上未弹出「允许 USB 调试」授权提示。",
                    "若刚刚更新了电脑端，请在设备页点击「更新客户端」同步安装最新 APK 后重试。"
                ]);
        }

        return new FailureGuidance(
            "投屏未能建立",
            "投屏会话异常中止，请参考以下错误信息与建议进行排查。",
            detailLine,
            [
                "尝试重新插拔 USB 数据线或重启 Android 端 Pyrowave 客户端后再次连接。",
                "若为多显卡或高分辨率配置，可在「设置 → 渲染与编码显卡」切换显卡，或先降低分辨率/刷新率测试。",
                "点击下方「复制诊断日志」可将完整拓扑与调试信息发给开发者以快速定位。"
            ]);
    }

    private static string ExtractMostRelevantDetail(string? stateMessage, string? recentSessionLogs)
    {
        if (!string.IsNullOrWhiteSpace(recentSessionLogs))
        {
            var lines = recentSessionLogs.Split(['\r', '\n'], StringSplitOptions.RemoveEmptyEntries);
            for (int i = lines.Length - 1; i >= 0; i--)
            {
                string line = lines[i].Trim();
                if (line.Contains("0x887A0026", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains("0x80070005", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains("DXGI duplication access lost", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains("DuplicateOutput failed", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains("未获取到首帧画面", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains("创建虚拟扩展屏失败", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains("未在 DXGI 枚举中找到新建虚拟屏", StringComparison.OrdinalIgnoreCase) ||
                    line.Contains("无法连上平板接收端", StringComparison.OrdinalIgnoreCase))
                {
                    return line;
                }
            }
        }
        return string.IsNullOrWhiteSpace(stateMessage) ? "未知错误" : stateMessage.Trim();
    }

    public static async Task<StreamFailureAction> ShowAsync(
        XamlRoot xamlRoot,
        string deviceTitle,
        string stateMessage,
        string recentSessionLogs,
        Action copyDiagnosticsAction)
    {
        var g = Classify(stateMessage, recentSessionLogs);

        var root = new StackPanel { Spacing = 12, MinWidth = 430 };

        root.Children.Add(new TextBlock
        {
            Text = $"{deviceTitle}：{g.Summary}",
            FontSize = 13,
            TextWrapping = TextWrapping.Wrap,
            Opacity = 0.9
        });

        var errBox = new Border
        {
            CornerRadius = new CornerRadius(6),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(12, 8, 12, 8),
            Child = new TextBlock
            {
                Text = g.DetailLine,
                FontFamily = new FontFamily("Consolas"),
                FontSize = 12,
                TextWrapping = TextWrapping.Wrap,
                IsTextSelectionEnabled = true,
                Foreground = new SolidColorBrush(AppTheme.DangerRed)
            }
        };
        AppTheme.ApplyCardSurface(errBox);
        root.Children.Add(errBox);

        root.Children.Add(new TextBlock
        {
            Text = "建议尝试以下排查步骤",
            FontSize = 13,
            FontWeight = FontWeights.SemiBold,
            Margin = new Thickness(0, 2, 0, 0)
        });

        var listStack = new StackPanel { Spacing = 8 };
        for (int i = 0; i < g.Suggestions.Length; i++)
        {
            var row = new Grid
            {
                ColumnSpacing = 8,
                ColumnDefinitions =
                {
                    new ColumnDefinition { Width = GridLength.Auto },
                    new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) }
                }
            };
            var num = new TextBlock
            {
                Text = $"{i + 1}.",
                FontSize = 12.5,
                FontWeight = FontWeights.SemiBold,
                Opacity = 0.75
            };
            var body = new TextBlock
            {
                Text = g.Suggestions[i],
                FontSize = 12.5,
                TextWrapping = TextWrapping.Wrap,
                Opacity = 0.88
            };
            Grid.SetColumn(num, 0);
            Grid.SetColumn(body, 1);
            row.Children.Add(num);
            row.Children.Add(body);
            listStack.Children.Add(row);
        }

        var listCard = new Border
        {
            CornerRadius = new CornerRadius(6),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(14, 10, 14, 10),
            Child = listStack
        };
        AppTheme.ApplyCardSurface(listCard);
        root.Children.Add(listCard);

        var copiedHint = new TextBlock
        {
            Text = "已将完整诊断与调试日志复制到剪贴板。",
            FontSize = 12,
            Foreground = new SolidColorBrush(AppTheme.SuccessGreen),
            Visibility = Visibility.Collapsed
        };
        root.Children.Add(copiedHint);

        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            Title = g.Title,
            Content = root,
            PrimaryButtonText = "复制诊断日志",
            SecondaryButtonText = "前往设置",
            CloseButtonText = "知道了",
            DefaultButton = ContentDialogButton.Close
        };

        var action = StreamFailureAction.Close;
        dialog.PrimaryButtonClick += (_, args) =>
        {
            args.Cancel = true;
            copyDiagnosticsAction();
            copiedHint.Visibility = Visibility.Visible;
            dialog.PrimaryButtonText = "已复制日志";
        };
        dialog.SecondaryButtonClick += (_, _) =>
        {
            action = StreamFailureAction.OpenSettings;
        };

        await dialog.ShowAsync();
        return action;
    }
}
