using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading.Tasks;
using Microsoft.UI.Text;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;
using PyrowaveDisplay.Models;
using PyrowaveDisplay.Services;

namespace PyrowaveDisplay.Views;

/// <summary>
/// Clean Fluent dialog for connecting Android devices over Wireless ADB:
/// direct IP:port connect, LAN mDNS discovery, Android 11+ pairing, and 1-click USB -> Wireless tcpip switch.
/// </summary>
internal static class WirelessConnectDialog
{
    public static async Task<bool> ShowAsync(
        XamlRoot xamlRoot,
        IReadOnlyList<DeviceProfile> connectedUsbDevices,
        Action<string> log)
    {
        bool connectedAny = false;

        var statusBar = new InfoBar
        {
            IsClosable = false,
            IsOpen = false,
            Visibility = Visibility.Collapsed
        };

        void ShowStatus(InfoBarSeverity severity, string title, string msg)
        {
            statusBar.Severity = severity;
            statusBar.Title = title;
            statusBar.Message = msg;
            statusBar.IsOpen = true;
            statusBar.Visibility = Visibility.Visible;
        }

        // ---- 1. Direct IP:Port Connect ----
        var addrBox = new TextBox
        {
            PlaceholderText = "例如 192.168.1.100:5555 或设备无线调试 IP:端口",
            HorizontalAlignment = HorizontalAlignment.Stretch
        };
        var connectBtn = new Button { Content = "连接", Width = 88 };
        AppTheme.ApplyAccentButton(connectBtn);

        var directRow = new Grid
        {
            ColumnSpacing = 8,
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                new ColumnDefinition { Width = GridLength.Auto }
            }
        };
        Grid.SetColumn(addrBox, 0);
        Grid.SetColumn(connectBtn, 1);
        directRow.Children.Add(addrBox);
        directRow.Children.Add(connectBtn);

        var directStack = new StackPanel { Spacing = 6 };
        directStack.Children.Add(new TextBlock { Text = "直接连接无线 ADB", FontSize = 14, FontWeight = FontWeights.SemiBold });
        directStack.Children.Add(new TextBlock { Text = "支持 Android 11+ 无线调试（IP:端口）或 tcpip 5555 模式，建议连接后在「配置向导」中测速", FontSize = 12, Opacity = 0.68, TextWrapping = TextWrapping.Wrap });
        directStack.Children.Add(directRow);

        var directCard = new Border
        {
            CornerRadius = new CornerRadius(6),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(14, 12, 14, 12),
            Child = directStack
        };
        AppTheme.ApplyCardSurface(directCard);

        // ---- 2. mDNS LAN Discovery ----
        var scanBtn = new Button { Content = "扫描局域网", Width = 96 };
        var mdnsListPanel = new StackPanel { Spacing = 6 };
        var mdnsHeader = new Grid
        {
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                new ColumnDefinition { Width = GridLength.Auto }
            }
        };
        var mdnsTitle = new StackPanel { Spacing = 2 };
        mdnsTitle.Children.Add(new TextBlock { Text = "局域网自动发现 (mDNS)", FontSize = 13, FontWeight = FontWeights.SemiBold });
        mdnsTitle.Children.Add(new TextBlock { Text = "查找同一局域网中已开启「无线调试」且已配对的设备", FontSize = 12, Opacity = 0.65 });
        Grid.SetColumn(mdnsTitle, 0);
        Grid.SetColumn(scanBtn, 1);
        mdnsHeader.Children.Add(mdnsTitle);
        mdnsHeader.Children.Add(scanBtn);

        var mdnsStack = new StackPanel { Spacing = 8 };
        mdnsStack.Children.Add(mdnsHeader);
        mdnsStack.Children.Add(mdnsListPanel);
        var mdnsCard = new Border
        {
            CornerRadius = new CornerRadius(6),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(14, 10, 14, 10),
            Child = mdnsStack
        };
        AppTheme.ApplyCardSurface(mdnsCard);

        // ---- 3. Android 11+ Wireless Pairing (Expander) ----
        var pairAddrBox = new TextBox { Header = "配对 IP 与端口", PlaceholderText = "如 192.168.1.100:37123" };
        var pairCodeBox = new TextBox { Header = "6 位配对码", PlaceholderText = "如 123456" };
        var pairBtn = new Button { Content = "执行配对", HorizontalAlignment = HorizontalAlignment.Right, Width = 96 };
        var pairStack = new StackPanel { Spacing = 8 };
        pairStack.Children.Add(pairAddrBox);
        pairStack.Children.Add(pairCodeBox);
        pairStack.Children.Add(pairBtn);

        var pairExpander = new Expander
        {
            Header = "Android 11+ 首次配对（配对码）",
            HorizontalAlignment = HorizontalAlignment.Stretch,
            HorizontalContentAlignment = HorizontalAlignment.Stretch,
            Content = pairStack
        };

        var root = new StackPanel { Spacing = 10, Width = 460 };
        root.Children.Add(statusBar);
        root.Children.Add(directCard);

        // ---- 4. 1-Click USB -> Wireless ADB (shown if USB device is currently plugged in) ----
        if (connectedUsbDevices.Count > 0)
        {
            var usbNames = connectedUsbDevices.Select(d => $"{d.ShortTitle} ({d.Serial})").ToArray();
            var usbCombo = AppTheme.CreateComboBox(usbNames);
            usbCombo.Width = 280;
            usbCombo.SelectedIndex = 0;
            var switchBtn = new Button { Content = "转为无线", Width = 96 };
            var usbRow = new Grid
            {
                ColumnSpacing = 8,
                ColumnDefinitions =
                {
                    new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                    new ColumnDefinition { Width = GridLength.Auto }
                }
            };
            Grid.SetColumn(usbCombo, 0);
            Grid.SetColumn(switchBtn, 1);
            usbRow.Children.Add(usbCombo);
            usbRow.Children.Add(switchBtn);

            var usbStack = new StackPanel { Spacing = 6 };
            usbStack.Children.Add(new TextBlock { Text = "从已连接的 USB 设备一键切换无线", FontSize = 13, FontWeight = FontWeights.SemiBold });
            usbStack.Children.Add(new TextBlock { Text = "自动开启 tcpip 5555 并连接设备 Wi-Fi IP，成功后即可拔掉 USB 线", FontSize = 12, Opacity = 0.65, TextWrapping = TextWrapping.Wrap });
            usbStack.Children.Add(usbRow);

            var usbCard = new Border
            {
                CornerRadius = new CornerRadius(6),
                BorderThickness = new Thickness(1),
                Padding = new Thickness(14, 10, 14, 10),
                Child = usbStack
            };
            AppTheme.ApplyCardSurface(usbCard);
            root.Children.Add(usbCard);

            switchBtn.Click += async (_, _) =>
            {
                int idx = Math.Clamp(usbCombo.SelectedIndex, 0, connectedUsbDevices.Count - 1);
                var targetDev = connectedUsbDevices[idx];
                switchBtn.IsEnabled = false;
                connectBtn.IsEnabled = false;
                ShowStatus(InfoBarSeverity.Informational, "正在切换为无线 ADB...", $"正在为 {targetDev.ShortTitle} 开启 tcpip 5555 并探测局域网 IP...");

                var (ok, addr, msg) = await DeviceProbeService.EnableWirelessFromUsbAsync(targetDev.Serial);
                switchBtn.IsEnabled = true;
                connectBtn.IsEnabled = true;

                if (ok)
                {
                    connectedAny = true;
                    addrBox.Text = addr;
                    ShowStatus(InfoBarSeverity.Success, "无线 ADB 已连接", msg);
                    log($"USB 一键切换无线 ADB 成功 ({targetDev.ShortTitle} -> {addr})");
                }
                else
                {
                    ShowStatus(InfoBarSeverity.Warning, "切换失败", msg);
                    log($"USB 切换无线 ADB 失败 ({targetDev.ShortTitle})：{msg}");
                }
            };
        }

        root.Children.Add(mdnsCard);
        root.Children.Add(pairExpander);

        connectBtn.Click += async (_, _) =>
        {
            string target = addrBox.Text.Trim();
            connectBtn.IsEnabled = false;
            ShowStatus(InfoBarSeverity.Informational, "正在连接...", $"正在通过 ADB 连接 {target}...");
            var (ok, msg) = await DeviceProbeService.ConnectWirelessAdbAsync(target);
            connectBtn.IsEnabled = true;
            if (ok)
            {
                connectedAny = true;
                ShowStatus(InfoBarSeverity.Success, "连接成功", msg);
                log($"无线 ADB 连接成功：{target}");
            }
            else
            {
                ShowStatus(InfoBarSeverity.Error, "连接失败", msg);
                log($"无线 ADB 连接失败 ({target})：{msg}");
            }
        };

        pairBtn.Click += async (_, _) =>
        {
            string addr = pairAddrBox.Text.Trim();
            string code = pairCodeBox.Text.Trim();
            pairBtn.IsEnabled = false;
            ShowStatus(InfoBarSeverity.Informational, "正在配对...", $"正在向 {addr} 提交配对码...");
            var (ok, msg) = await DeviceProbeService.PairWirelessAdbAsync(addr, code);
            pairBtn.IsEnabled = true;
            if (ok)
            {
                ShowStatus(InfoBarSeverity.Success, "配对成功", "配对已完成，请在上方输入设备「无线调试」页面显示的 IP 与连接端口进行连接。");
                log($"无线 ADB 配对成功：{addr}");
            }
            else
            {
                ShowStatus(InfoBarSeverity.Error, "配对失败", msg);
                log($"无线 ADB 配对失败 ({addr})：{msg}");
            }
        };

        scanBtn.Click += async (_, _) =>
        {
            scanBtn.IsEnabled = false;
            mdnsListPanel.Children.Clear();
            mdnsListPanel.Children.Add(new TextBlock { Text = "正在扫描局域网 mDNS 服务...", FontSize = 12, Opacity = 0.65 });

            var services = await DeviceProbeService.DiscoverMdnsWirelessServicesAsync();
            mdnsListPanel.Children.Clear();
            scanBtn.IsEnabled = true;

            if (services.Count == 0)
            {
                mdnsListPanel.Children.Add(new TextBlock
                {
                    Text = "未发现无线调试设备（请确认手机与电脑在同一局域网并已开启「无线调试」）",
                    FontSize = 12,
                    Opacity = 0.65,
                    TextWrapping = TextWrapping.Wrap
                });
                return;
            }

            foreach (var (name, addr) in services)
            {
                var row = new Grid
                {
                    ColumnSpacing = 8,
                    ColumnDefinitions =
                    {
                        new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                        new ColumnDefinition { Width = GridLength.Auto }
                    }
                };
                var info = new TextBlock
                {
                    Text = $"{addr}  ({name})",
                    FontSize = 12,
                    VerticalAlignment = VerticalAlignment.Center,
                    TextTrimming = TextTrimming.CharacterEllipsis
                };
                var quickBtn = new Button { Content = "连接", Padding = new Thickness(12, 4, 12, 5) };
                quickBtn.Click += async (_, _) =>
                {
                    quickBtn.IsEnabled = false;
                    addrBox.Text = addr;
                    var (ok, msg) = await DeviceProbeService.ConnectWirelessAdbAsync(addr);
                    quickBtn.IsEnabled = true;
                    if (ok)
                    {
                        connectedAny = true;
                        ShowStatus(InfoBarSeverity.Success, "连接成功", msg);
                        log($"mDNS 无线 ADB 连接成功：{addr}");
                    }
                    else
                    {
                        ShowStatus(InfoBarSeverity.Error, "连接失败", msg);
                    }
                };
                Grid.SetColumn(info, 0);
                Grid.SetColumn(quickBtn, 1);
                row.Children.Add(info);
                row.Children.Add(quickBtn);
                mdnsListPanel.Children.Add(row);
            }
        };

        var dialog = new ContentDialog
        {
            XamlRoot = xamlRoot,
            Title = "连接无线 ADB 设备",
            Content = new ScrollViewer
            {
                MaxHeight = 520,
                VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
                HorizontalScrollMode = ScrollMode.Disabled,
                Content = root
            },
            CloseButtonText = "完成"
        };

        await dialog.ShowAsync();
        return connectedAny;
    }
}
