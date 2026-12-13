using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Linq;
using System.Threading.Tasks;
using System.Windows.Input;
using Microsoft.UI;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Text;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using Microsoft.UI.Xaml.Media;
using PyrowaveDisplay.Models;
using PyrowaveDisplay.Native;
using PyrowaveDisplay.Services;
using PyrowaveDisplay.ViewModels;
using Win32Interop = PyrowaveDisplay.Native.Win32Interop;
using Windows.Foundation;
using Windows.Graphics;
using Windows.UI;
using WinRT.Interop;

namespace PyrowaveDisplay.Views;

internal sealed class MainWindow : Window
{
    private const int MinLogicalWidth = 720;
    private const int MinLogicalHeight = 540;
    private const int MaxLogicalWidth = 1120;
    private const int MaxLogicalHeight = 920;

    private static readonly SolidColorBrush s_streamingBrush = new(Color.FromArgb(255, 0, 120, 212));
    private static readonly SolidColorBrush s_connectedBrush = new(Color.FromArgb(255, 16, 163, 74));
    private static readonly SolidColorBrush s_offlineBrush = new(Color.FromArgb(140, 130, 130, 130));
    private static readonly SolidColorBrush s_availBrush = new(Color.FromArgb(255, 16, 124, 16));
    private static readonly SolidColorBrush s_marginalBrush = new(Color.FromArgb(255, 180, 110, 0));
    private static readonly SolidColorBrush s_exceededBrush = new(Color.FromArgb(255, 196, 43, 28));
    private static readonly SolidColorBrush s_whiteBrush = new(Colors.White);

    private readonly MainViewModel _vm;
    private readonly Action _requestAppExit;
    private readonly Grid _rootGrid;
    private readonly NavigationView _nav;
    private readonly Grid _bannerHost;
    private readonly InfoBar _sudoVdaBanner;
    private readonly InfoBar _steamAudioBanner;
    private readonly InfoBar _virtualPtpBanner;
    private readonly InfoBar _updateBanner;
    private readonly Button _installSudoVdaBtn;
    private readonly Button _installSteamAudioBtn;
    private readonly Button _installVirtualPtpBtn;
    private readonly Button _viewUpdateBtn;
    private readonly ScrollViewer _contentScroll;
    private readonly Dictionary<string, (NavigationViewItem Item, DeviceViewModel Vm, PropertyChangedEventHandler Handler)> _sidebarItems = new();
    private readonly nint _hwnd;
    private readonly Win32Interop.SubclassProcDelegate _minMaxSubclass;

    private XamlRoot? _subscribedXamlRoot;
    private TypedEventHandler<XamlRoot, XamlRootChangedEventArgs>? _xamlRootChangedHandler;
    private double _currentDpiScale;
    private bool _suppressNavSelection;
    private bool _suppressBannerEvents;
    private bool _isSettingsPageOpen;
    private bool _isTroubleshootDialogOpen;
    private bool _isClosed;

    private Action? _detachPageBindings;
    private DeviceViewModel? _displayedDevice;
    private PerformanceMonitorPanel? _perfMonitor;

    public MainWindow(MainViewModel vm, Action? requestAppExit = null)
    {
        _vm = vm;
        _requestAppExit = requestAppExit ?? (() => Close());

        Title = "PyrowaveDisplay";
        SystemBackdrop = new MicaBackdrop();
        ExtendsContentIntoTitleBar = true;

        if (Win32Interop.FindAppIconPath() is string iconPath)
        {
            try { AppWindow.SetIcon(iconPath); } catch { }
        }

        _hwnd = WindowNative.GetWindowHandle(this);
        uint dpi = Win32Interop.GetDpiForWindow(_hwnd);
        double scale = dpi > 0 ? dpi / 96.0 : 1.0;
        _currentDpiScale = scale;

        if (AppWindow.Presenter is OverlappedPresenter presenter)
        {
            presenter.IsMaximizable = false;
        }
        AppWindow.Resize(new SizeInt32((int)(920 * scale), (int)(660 * scale)));

        // Enforce DPI-dynamic min/max bounds via WM_GETMINMAXINFO instead of OverlappedPresenter.PreferredMinimum/Maximum,
        // avoiding WindowsAppSDK clamping WM_DPICHANGED to stale-DPI pixel bounds.
        _minMaxSubclass = OnWindowMessage;
        Win32Interop.SetWindowSubclass(_hwnd, _minMaxSubclass, 2, 0);

        var titleBar = new Grid
        {
            Height = 40,
            Padding = new Thickness(16, 0, 140, 0)
        };
        titleBar.Children.Add(new TextBlock
        {
            Text = "PyrowaveDisplay",
            VerticalAlignment = VerticalAlignment.Center,
            FontSize = 12,
            Opacity = 0.85
        });
        SetTitleBar(titleBar);

        _contentScroll = new ScrollViewer
        {
            Padding = new Thickness(32, 12, 32, 32),
            HorizontalScrollMode = ScrollMode.Disabled,
            HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
            HorizontalContentAlignment = HorizontalAlignment.Stretch,
            VerticalScrollBarVisibility = ScrollBarVisibility.Auto
        };

        // Persistent top driver banners (Error: SudoVDA non-closable; Warnings: Steam Audio & VirtualPTP closable)
        _installSudoVdaBtn = AppTheme.CreateUacButton("安装 SudoVDA", accent: true);
        _installSudoVdaBtn.Click += async (_, _) => await _vm.InstallDriverAsync(DriverKind.SudoVda);
        _sudoVdaBanner = new InfoBar
        {
            Severity = InfoBarSeverity.Error,
            Title = "未安装 SudoVDA 虚拟显示器驱动",
            Message = _vm.SudoVdaBannerMessage,
            IsClosable = false,
            IsOpen = false,
            ActionButton = _installSudoVdaBtn
        };

        _installSteamAudioBtn = AppTheme.CreateUacButton("安装音频驱动", accent: false);
        _installSteamAudioBtn.Click += async (_, _) => await _vm.InstallDriverAsync(DriverKind.SteamAudio);
        _steamAudioBanner = new InfoBar
        {
            Severity = InfoBarSeverity.Warning,
            Title = "未安装 Steam 虚拟音频驱动",
            Message = _vm.SteamAudioBannerMessage,
            IsClosable = true,
            IsOpen = false,
            ActionButton = _installSteamAudioBtn
        };
        _steamAudioBanner.Closed += (_, _) =>
        {
            if (!_suppressBannerEvents) _vm.DismissSteamAudioWarning();
        };

        _installVirtualPtpBtn = AppTheme.CreateUacButton("安装触控板驱动", accent: false);
        _installVirtualPtpBtn.Click += async (_, _) => await _vm.InstallDriverAsync(DriverKind.VirtualPtp);
        _virtualPtpBanner = new InfoBar
        {
            Severity = InfoBarSeverity.Warning,
            Title = "未安装 VirtualPTP 精密触控板驱动",
            Message = _vm.VirtualPtpBannerMessage,
            IsClosable = true,
            IsOpen = false,
            ActionButton = _installVirtualPtpBtn
        };
        _virtualPtpBanner.Closed += (_, _) =>
        {
            if (!_suppressBannerEvents) _vm.DismissVirtualPtpWarning();
        };

        _viewUpdateBtn = new Button
        {
            Content = "查看更新",
            Padding = new Thickness(12, 5, 14, 6),
            VerticalAlignment = VerticalAlignment.Center
        };
        AppTheme.ApplyAccentButton(_viewUpdateBtn);
        _viewUpdateBtn.Click += async (_, _) =>
        {
            if (_vm.Settings.LatestUpdateResult is { HasUpdate: true } update)
                await ShowUpdateDialogAsync(update);
        };
        _updateBanner = new InfoBar
        {
            Severity = InfoBarSeverity.Informational,
            Title = _vm.UpdateBannerTitle,
            Message = _vm.UpdateBannerMessage,
            IsClosable = true,
            IsOpen = false,
            ActionButton = _viewUpdateBtn
        };
        _updateBanner.Closed += (_, _) =>
        {
            if (!_suppressBannerEvents) _vm.DismissUpdateBanner();
        };

        var bannerStack = new StackPanel
        {
            Spacing = 6,
            HorizontalAlignment = HorizontalAlignment.Stretch
        };
        bannerStack.Children.Add(_sudoVdaBanner);
        bannerStack.Children.Add(_steamAudioBanner);
        bannerStack.Children.Add(_virtualPtpBanner);
        bannerStack.Children.Add(_updateBanner);

        _bannerHost = new Grid
        {
            Padding = new Thickness(32, 10, 32, 2),
            HorizontalAlignment = HorizontalAlignment.Stretch,
            Visibility = Visibility.Collapsed,
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star), MaxWidth = 1000 }
            }
        };
        Grid.SetColumn(bannerStack, 0);
        _bannerHost.Children.Add(bannerStack);

        var navContentHost = new Grid
        {
            RowDefinitions =
            {
                new RowDefinition { Height = GridLength.Auto },
                new RowDefinition { Height = new GridLength(1, GridUnitType.Star) }
            }
        };
        Grid.SetRow(_bannerHost, 0);
        Grid.SetRow(_contentScroll, 1);
        navContentHost.Children.Add(_bannerHost);
        navContentHost.Children.Add(_contentScroll);

        var wirelessFooterItem = new NavigationViewItem
        {
            Tag = "__wireless__",
            Content = "无线连接",
            Icon = new FontIcon { FontFamily = new FontFamily("Segoe Fluent Icons"), Glyph = "\uE701", FontSize = 16 },
            SelectsOnInvoked = false
        };

        var refreshFooterItem = new NavigationViewItem
        {
            Tag = "__refresh__",
            Content = "刷新设备",
            Icon = new SymbolIcon(Symbol.Refresh),
            SelectsOnInvoked = false
        };

        _nav = new NavigationView
        {
            IsBackButtonVisible = NavigationViewBackButtonVisible.Collapsed,
            IsSettingsVisible = true,
            PaneDisplayMode = NavigationViewPaneDisplayMode.Auto,
            CompactModeThresholdWidth = 520,
            ExpandedModeThresholdWidth = 820,
            CompactPaneLength = 48,
            OpenPaneLength = 224,
            Content = navContentHost
        };
        _nav.FooterMenuItems.Add(wirelessFooterItem);
        _nav.FooterMenuItems.Add(refreshFooterItem);

        _nav.ItemInvoked += async (_, e) =>
        {
            if (e.IsSettingsInvoked)
            {
                if (!_isSettingsPageOpen) ShowSettingsPage();
                return;
            }
            if (e.InvokedItemContainer is NavigationViewItem { Tag: "__wireless__" })
            {
                await ShowWirelessConnectDialogAsync();
                return;
            }
            if (e.InvokedItemContainer is NavigationViewItem { Tag: "__refresh__" })
            {
                if (_vm.RefreshCommand.CanExecute(null))
                    _vm.RefreshCommand.Execute(null);
            }
        };

        _nav.SelectionChanged += (_, e) =>
        {
            if (_suppressNavSelection) return;
            if (e.IsSettingsSelected)
            {
                ShowSettingsPage();
            }
            else if (e.SelectedItem is NavigationViewItem { Tag: string serial })
            {
                var dev = _vm.FindDeviceBySerial(serial);
                if (dev is not null)
                {
                    _vm.SelectedDevice = dev;
                    ShowDevicePage(dev);
                }
            }
        };

        _rootGrid = new Grid
        {
            RowDefinitions =
            {
                new RowDefinition { Height = GridLength.Auto },
                new RowDefinition { Height = new GridLength(1, GridUnitType.Star) }
            }
        };
        Grid.SetRow(titleBar, 0);
        Grid.SetRow(_nav, 1);
        _rootGrid.Children.Add(titleBar);
        _rootGrid.Children.Add(_nav);

        _rootGrid.RequestedTheme = _vm.Settings.SelectedThemeIndex switch
        {
            1 => ElementTheme.Light,
            2 => ElementTheme.Dark,
            _ => ElementTheme.Default
        };

        _rootGrid.Loaded += (_, _) =>
        {
            if (_subscribedXamlRoot is null && _rootGrid.XamlRoot is not null)
            {
                _subscribedXamlRoot = _rootGrid.XamlRoot;
                _xamlRootChangedHandler = (_, _) => OnXamlRootChanged();
                _subscribedXamlRoot.Changed += _xamlRootChangedHandler;
            }
            RebuildDeviceSidebar();
            SyncDriverBanners();
        };

        Content = _rootGrid;

        _vm.PropertyChanged += OnMainViewModelChanged;
        _vm.DeviceListRebuilt += RebuildDeviceSidebar;
        _vm.Settings.PropertyChanged += OnGlobalSettingsChanged;
        _vm.LiveTelemetrySampled += OnLiveTelemetrySampled;
        _vm.TelemetryResetRequested += OnTelemetryResetRequested;
        _vm.StreamFailureReported += OnStreamFailureReported;
        _vm.PromptMissingApkAsync = ShowMissingApkDialogAsync;

        Closed += (_, _) => OnWindowClosed();
    }

    public bool HasDpiChangedSinceCreate()
    {
        if (_isClosed) return true;
        uint curDpi = Win32Interop.GetDpiForWindow(_hwnd);
        double curScale = curDpi > 0 ? curDpi / 96.0 : 1.0;
        return Math.Abs(curScale - _currentDpiScale) > 0.01;
    }

    private void OnXamlRootChanged()
    {
        if (_isClosed || _rootGrid.XamlRoot is null) return;
        double scale = _rootGrid.XamlRoot.RasterizationScale;
        if (scale > 0.1 && Math.Abs(scale - _currentDpiScale) > 0.01)
        {
            _currentDpiScale = scale;
            _rootGrid.InvalidateMeasure();
            _rootGrid.InvalidateArrange();
            _rootGrid.UpdateLayout();
        }
    }

    public void BringToFront()
    {
        if (_isClosed) return;
        AppWindow.Show(true);
        Win32Interop.ShowWindow(_hwnd, Win32Interop.SW_RESTORE);
        Activate();
        Win32Interop.SetForegroundWindow(_hwnd);
    }

    private void OnLiveTelemetrySampled(DeviceViewModel dev, TelemetrySample sample)
    {
        if (_isClosed || _displayedDevice != dev) return;
        _perfMonitor?.PushSample(
            sample.EncMs, sample.LinkMs, sample.DecMs,
            sample.Mbps, sample.Fps,
            Math.Clamp(sample.EncLoad, 0, 100),
            Math.Clamp(sample.DecLoad, 0, 100));
    }

    private void OnTelemetryResetRequested(DeviceViewModel dev)
    {
        if (_isClosed || _displayedDevice != dev) return;
        _perfMonitor?.Reset();
    }

    private void OnGlobalSettingsChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (_isClosed) return;
        if (e.PropertyName == nameof(SettingsViewModel.SelectedThemeIndex))
        {
            _rootGrid.RequestedTheme = _vm.Settings.SelectedThemeIndex switch
            {
                1 => ElementTheme.Light,
                2 => ElementTheme.Dark,
                _ => ElementTheme.Default
            };
        }
    }

    private void OnMainViewModelChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (_isClosed) return;
        if (e.PropertyName is nameof(MainViewModel.HasHostProbed)
            or nameof(MainViewModel.IsSudoVdaReady)
            or nameof(MainViewModel.ShowSudoVdaErrorBanner)
            or nameof(MainViewModel.ShowSteamAudioWarningBanner)
            or nameof(MainViewModel.ShowVirtualPtpWarningBanner)
            or nameof(MainViewModel.InstallingDriver)
            or nameof(MainViewModel.IsAnyDriverInstalling)
            or nameof(MainViewModel.SudoVdaBannerTitle)
            or nameof(MainViewModel.SudoVdaActionLabel)
            or nameof(MainViewModel.SudoVdaBannerMessage)
            or nameof(MainViewModel.SteamAudioBannerMessage)
            or nameof(MainViewModel.VirtualPtpBannerMessage)
            or nameof(MainViewModel.ShowUpdateBanner)
            or nameof(MainViewModel.UpdateBannerTitle)
            or nameof(MainViewModel.UpdateBannerMessage))
        {
            SyncDriverBanners();
        }
    }

    private async Task ShowWirelessConnectDialogAsync()
    {
        if (_isClosed || _rootGrid.XamlRoot is null) return;
        var usbDevices = _vm.ConnectedDevices
            .Where(d => !d.IsWireless)
            .Select(d => d.Model)
            .ToList();
        try
        {
            bool connected = await WirelessConnectDialog.ShowAsync(_rootGrid.XamlRoot, usbDevices, _vm.Settings.AppendLog);
            if (connected && !_isClosed)
            {
                await _vm.RefreshAllAsync(isStartup: false);
            }
        }
        catch { }
    }

    private async Task ShowUpdateDialogAsync(UpdateCheckResult update)
    {
        if (_isClosed || _rootGrid.XamlRoot is null) return;
        await UpdateDialog.ShowAsync(
            _rootGrid.XamlRoot,
            update,
            _vm.IsStreaming,
            _vm.Settings.SelectedUpdateChannel,
            ch => _vm.Settings.SelectedUpdateChannelIndex = (int)ch,
            _vm.Settings.AppendLog,
            () => _vm.StopStreamingAsync(),
            _requestAppExit);
    }

    private void CopyDiagnosticsToClipboard()
    {
        try
        {
            var dp = new Windows.ApplicationModel.DataTransfer.DataPackage();
            dp.SetText(_vm.Settings.DiagnosticsTopology + "\n\n--- DEBUG LOGS ---\n" + _vm.Settings.DiagnosticsLogs);
            Windows.ApplicationModel.DataTransfer.Clipboard.SetContent(dp);
        }
        catch { }
    }

    private void OnStreamFailureReported(DeviceViewModel dev, string message, string sessionLogs)
    {
        _ = ShowStreamTroubleshootDialogAsync(dev, message, sessionLogs);
    }

    private async Task ShowStreamTroubleshootDialogAsync(DeviceViewModel dev, string message, string sessionLogs)
    {
        if (_isClosed || _isTroubleshootDialogOpen || _rootGrid.XamlRoot is null || !AppWindow.IsVisible)
            return;

        _isTroubleshootDialogOpen = true;
        try
        {
            var action = await StreamTroubleshootDialog.ShowAsync(
                _rootGrid.XamlRoot,
                dev.ShortTitle,
                message,
                sessionLogs,
                CopyDiagnosticsToClipboard);

            if (action == StreamFailureAction.OpenSettings && !_isClosed)
            {
                _suppressNavSelection = true;
                _nav.SelectedItem = _nav.SettingsItem;
                _suppressNavSelection = false;
                ShowSettingsPage();
            }
        }
        catch
        {
            // Ignore if another ContentDialog is currently active on this XamlRoot
        }
        finally
        {
            _isTroubleshootDialogOpen = false;
        }
    }

    private void SyncDriverBanners()
    {
        if (_isClosed) return;
        _suppressBannerEvents = true;
        try
        {
            bool showSudo = _vm.ShowSudoVdaErrorBanner;
            bool showSteam = _vm.ShowSteamAudioWarningBanner;
            bool showPtp = _vm.ShowVirtualPtpWarningBanner;
            bool showUpdate = _vm.ShowUpdateBanner;

            _sudoVdaBanner.Title = _vm.SudoVdaBannerTitle;
            _sudoVdaBanner.Message = _vm.SudoVdaBannerMessage;
            _sudoVdaBanner.IsOpen = showSudo;
            _sudoVdaBanner.Visibility = showSudo ? Visibility.Visible : Visibility.Collapsed;

            _steamAudioBanner.Message = _vm.SteamAudioBannerMessage;
            _steamAudioBanner.IsOpen = showSteam;
            _steamAudioBanner.Visibility = showSteam ? Visibility.Visible : Visibility.Collapsed;

            _virtualPtpBanner.Message = _vm.VirtualPtpBannerMessage;
            _virtualPtpBanner.IsOpen = showPtp;
            _virtualPtpBanner.Visibility = showPtp ? Visibility.Visible : Visibility.Collapsed;

            _updateBanner.Title = _vm.UpdateBannerTitle;
            _updateBanner.Message = _vm.UpdateBannerMessage;
            _updateBanner.IsOpen = showUpdate;
            _updateBanner.Visibility = showUpdate ? Visibility.Visible : Visibility.Collapsed;

            bool anyBusy = _vm.IsAnyDriverInstalling;
            var installing = _vm.InstallingDriver;

            _installSudoVdaBtn.IsEnabled = !anyBusy;
            AppTheme.SetUacButtonContent(_installSudoVdaBtn,
                installing == DriverKind.SudoVda
                    ? (_vm.HostEnv.SudoVdaPresent ? "正在修复..." : "正在安装...")
                    : _vm.SudoVdaActionLabel,
                isBusy: installing == DriverKind.SudoVda);

            _installSteamAudioBtn.IsEnabled = !anyBusy;
            AppTheme.SetUacButtonContent(_installSteamAudioBtn,
                installing == DriverKind.SteamAudio ? "正在安装..." : "安装音频驱动",
                isBusy: installing == DriverKind.SteamAudio);

            _installVirtualPtpBtn.IsEnabled = !anyBusy;
            AppTheme.SetUacButtonContent(_installVirtualPtpBtn,
                installing == DriverKind.VirtualPtp ? "正在安装..." : "安装触控板驱动",
                isBusy: installing == DriverKind.VirtualPtp);

            _bannerHost.Visibility = (showSudo || showSteam || showPtp || showUpdate)
                ? Visibility.Visible
                : Visibility.Collapsed;
        }
        finally
        {
            _suppressBannerEvents = false;
        }
    }

    private unsafe nint OnWindowMessage(nint hWnd, uint uMsg, nint wParam, nint lParam, nuint uIdSubclass, nuint dwRefData)
    {
        if (uMsg == Win32Interop.WM_GETMINMAXINFO && lParam != 0)
        {
            Win32Interop.DefSubclassProc(hWnd, uMsg, wParam, lParam);
            uint curDpi = Win32Interop.GetDpiForWindow(hWnd);
            double scale = curDpi > 0 ? curDpi / 96.0 : 1.0;
            var mmi = (Win32Interop.MINMAXINFO*)lParam;
            mmi->ptMinTrackSize.X = (int)Math.Ceiling(MinLogicalWidth * scale);
            mmi->ptMinTrackSize.Y = (int)Math.Ceiling(MinLogicalHeight * scale);
            mmi->ptMaxTrackSize.X = (int)Math.Ceiling(MaxLogicalWidth * scale);
            mmi->ptMaxTrackSize.Y = (int)Math.Ceiling(MaxLogicalHeight * scale);
            return 0;
        }

        if (uMsg == Win32Interop.WM_DPICHANGED && lParam != 0)
        {
            int newDpi = (int)(wParam & 0xFFFF);
            double newScale = newDpi > 0 ? newDpi / 96.0 : 1.0;
            var suggested = *(Win32Interop.RECT*)lParam;
            int targetW = Math.Clamp(suggested.Right - suggested.Left,
                (int)Math.Ceiling(MinLogicalWidth * newScale),
                (int)Math.Ceiling(MaxLogicalWidth * newScale));
            int targetH = Math.Clamp(suggested.Bottom - suggested.Top,
                (int)Math.Ceiling(MinLogicalHeight * newScale),
                (int)Math.Ceiling(MaxLogicalHeight * newScale));

            var res = Win32Interop.DefSubclassProc(hWnd, uMsg, wParam, lParam);
            Win32Interop.SetWindowPos(hWnd, 0, suggested.Left, suggested.Top, targetW, targetH,
                Win32Interop.SWP_NOZORDER | Win32Interop.SWP_NOACTIVATE);
            _currentDpiScale = newScale;

            DispatcherQueue.TryEnqueue(DispatcherQueuePriority.Low, () =>
            {
                if (_isClosed) return;
                _rootGrid.InvalidateMeasure();
                _rootGrid.InvalidateArrange();
                _rootGrid.UpdateLayout();

                if (_rootGrid.XamlRoot is not null)
                {
                    var client = AppWindow.ClientSize;
                    double rootScale = _rootGrid.XamlRoot.RasterizationScale;
                    double expectedW = client.Width / Math.Max(0.5, rootScale);
                    if (_rootGrid.ActualWidth > 0 && Math.Abs(_rootGrid.ActualWidth - expectedW) > 12)
                    {
                        var cur = AppWindow.Size;
                        AppWindow.Resize(new SizeInt32(cur.Width + 1, cur.Height));
                        AppWindow.Resize(cur);
                    }
                }
            });

            return res;
        }

        return Win32Interop.DefSubclassProc(hWnd, uMsg, wParam, lParam);
    }

    private void OnWindowClosed()
    {
        if (_isClosed) return;
        _isClosed = true;
        Win32Interop.RemoveWindowSubclass(_hwnd, _minMaxSubclass, 2);

        if (_subscribedXamlRoot is not null && _xamlRootChangedHandler is not null)
        {
            try { _subscribedXamlRoot.Changed -= _xamlRootChangedHandler; } catch { }
            _subscribedXamlRoot = null;
            _xamlRootChangedHandler = null;
        }

        _vm.PropertyChanged -= OnMainViewModelChanged;
        _vm.DeviceListRebuilt -= RebuildDeviceSidebar;
        _vm.Settings.PropertyChanged -= OnGlobalSettingsChanged;
        _vm.LiveTelemetrySampled -= OnLiveTelemetrySampled;
        _vm.TelemetryResetRequested -= OnTelemetryResetRequested;
        _vm.StreamFailureReported -= OnStreamFailureReported;
        if (_vm.PromptMissingApkAsync == ShowMissingApkDialogAsync)
        {
            _vm.PromptMissingApkAsync = null;
        }
        DetachCurrentPage();
        ClearSidebarSubscriptions();
    }

    private async Task<MissingApkPromptChoice> ShowMissingApkDialogAsync(DeviceViewModel dev)
    {
        if (_isClosed || _rootGrid.XamlRoot is null)
            return MissingApkPromptChoice.Cancel;

        var body = new TextBlock
        {
            Text = $"检测到设备「{dev.ShortTitle}」尚未安装 Pyrowave Android 接收端客户端，直接连接将无法建立画面传输。\n\n你可以立即通过 ADB 一键推送安装客户端并继续投屏，或打开「配置向导」完成安装与链路/性能测试。",
            TextWrapping = TextWrapping.Wrap,
            MaxWidth = 420
        };

        var dialog = new ContentDialog
        {
            XamlRoot = _rootGrid.XamlRoot,
            Title = "设备尚未安装客户端",
            Content = body,
            PrimaryButtonText = "一键安装并连接",
            SecondaryButtonText = "打开配置向导",
            CloseButtonText = "取消",
            DefaultButton = ContentDialogButton.Primary
        };

        ContentDialogResult result;
        try
        {
            result = await dialog.ShowAsync();
        }
        catch
        {
            return MissingApkPromptChoice.Cancel;
        }

        if (result == ContentDialogResult.Primary)
        {
            return MissingApkPromptChoice.InstallAndConnect;
        }

        if (result == ContentDialogResult.Secondary)
        {
            if (!_isClosed && _rootGrid.XamlRoot is not null)
            {
                bool saved = await NewDeviceWizardDialog.ShowAsync(_rootGrid.XamlRoot, dev.Model, _vm.Registry, _vm.Settings.AppendLog, _vm.Settings.SelectedGpuAdapter);
                _vm.OnWizardCompleted(dev, saved);
            }
            return MissingApkPromptChoice.OpenWizard;
        }

        return MissingApkPromptChoice.Cancel;
    }

    private void DetachCurrentPage()
    {
        _detachPageBindings?.Invoke();
        _detachPageBindings = null;
        _displayedDevice = null;
        _isSettingsPageOpen = false;
        _perfMonitor = null;
    }

    private void ClearSidebarSubscriptions()
    {
        foreach (var entry in _sidebarItems.Values)
        {
            entry.Vm.PropertyChanged -= entry.Handler;
        }
        _sidebarItems.Clear();
    }

    private static Grid CreatePageRoot(string title, out StackPanel contentStack)
    {
        contentStack = new StackPanel
        {
            Spacing = 0,
            HorizontalAlignment = HorizontalAlignment.Stretch
        };
        contentStack.Children.Add(AppTheme.CreatePageTitle(title));

        var wrapper = new Grid
        {
            HorizontalAlignment = HorizontalAlignment.Stretch,
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star), MaxWidth = 1000 }
            }
        };
        Grid.SetColumn(contentStack, 0);
        wrapper.Children.Add(contentStack);
        return wrapper;
    }

    // Segoe Fluent Icons: E8EA = CellPhone, E70A = Tablet
    private static FontIcon CreateDeviceIcon(DeviceViewModel dev, double fontSize = 16) => new()
    {
        FontFamily = new FontFamily("Segoe Fluent Icons"),
        Glyph = dev.IsPhoneFormFactor ? "\uE8EA" : "\uE70A",
        FontSize = fontSize
    };

    private static InfoBadge CreateStatusBadge(bool connected, bool streaming) => new()
    {
        Width = 8,
        Height = 8,
        Background = streaming ? s_streamingBrush : (connected ? s_connectedBrush : s_offlineBrush)
    };

    private static SolidColorBrush GetFeasibilityBrush(FeasibilityLevel level) => level switch
    {
        FeasibilityLevel.Available => s_availBrush,
        FeasibilityLevel.Marginal => s_marginalBrush,
        _ => s_exceededBrush
    };

    // ---- Sidebar: Device List ----

    private void RebuildDeviceSidebar()
    {
        if (_isClosed) return;
        bool stayOnSettings = _isSettingsPageOpen || ReferenceEquals(_nav.SelectedItem, _nav.SettingsItem);
        _suppressNavSelection = true;
        _nav.MenuItems.Clear();
        ClearSidebarSubscriptions();

        NavigationViewItem? itemToSelect = null;

        void AddGroup(string header, IReadOnlyList<DeviceViewModel> group, bool offlineStyle)
        {
            if (group.Count == 0) return;
            _nav.MenuItems.Add(new NavigationViewItemHeader { Content = header });
            foreach (var d in group)
            {
                string navTitle = d.IsWireless ? $"{d.ShortTitle} (无线)" : d.ShortTitle;
                var item = new NavigationViewItem
                {
                    Tag = d.Serial,
                    Content = navTitle,
                    Icon = CreateDeviceIcon(d, 16),
                    InfoBadge = CreateStatusBadge(d.IsConnected, d.IsStreaming),
                    Opacity = offlineStyle ? 0.68 : 1.0
                };
                ToolTipService.SetToolTip(item, offlineStyle ? $"{navTitle} (未连接)" : $"{navTitle} · {d.LinkSpeedSummary}");

                PropertyChangedEventHandler handler = (_, e) =>
                {
                    if (e.PropertyName is nameof(DeviceViewModel.IsConnected) or nameof(DeviceViewModel.IsStreaming))
                    {
                        item.InfoBadge = CreateStatusBadge(d.IsConnected, d.IsStreaming);
                    }
                    else if (e.PropertyName is nameof(DeviceViewModel.ShortTitle) or nameof(DeviceViewModel.LinkSpeedSummary))
                    {
                        string t = d.IsWireless ? $"{d.ShortTitle} (无线)" : d.ShortTitle;
                        item.Content = t;
                        ToolTipService.SetToolTip(item, d.IsConnected ? $"{t} · {d.LinkSpeedSummary}" : $"{t} (未连接)");
                    }
                };
                d.PropertyChanged += handler;
                _sidebarItems[d.Serial] = (item, d, handler);
                _nav.MenuItems.Add(item);

                if (d == _vm.SelectedDevice) itemToSelect = item;
            }
        }

        AddGroup("已就绪", _vm.ConnectedDevices, offlineStyle: false);
        AddGroup("已保存", _vm.SavedDevices, offlineStyle: true);

        if (stayOnSettings)
        {
            _nav.SelectedItem = _nav.SettingsItem;
            _suppressNavSelection = false;
            if (!_isSettingsPageOpen)
            {
                ShowSettingsPage();
            }
            return;
        }

        if (itemToSelect is not null && _vm.SelectedDevice is not null)
        {
            _nav.SelectedItem = itemToSelect;
            _suppressNavSelection = false;
            ShowDevicePage(_vm.SelectedDevice);
        }
        else
        {
            _nav.SelectedItem = null;
            _suppressNavSelection = false;
            ShowEmptyPage();
        }
    }

    // NativeAOT-safe command binding (never uses WinRT Button.Command =)
    private static Action BindCommand(ButtonBase btn, ICommand cmd)
    {
        void Sync() => btn.IsEnabled = cmd.CanExecute(null);
        EventHandler canExecHandler = (_, _) => Sync();
        RoutedEventHandler clickHandler = (_, _) =>
        {
            if (cmd.CanExecute(null)) cmd.Execute(null);
        };
        btn.Click += clickHandler;
        cmd.CanExecuteChanged += canExecHandler;
        Sync();
        return () =>
        {
            btn.Click -= clickHandler;
            cmd.CanExecuteChanged -= canExecHandler;
        };
    }

    private void ShowEmptyPage()
    {
        DetachCurrentPage();
        var root = CreatePageRoot("设备", out var page);
        var wirelessBtn = new Button { Content = "无线连接" };
        wirelessBtn.Click += async (_, _) => await ShowWirelessConnectDialogAsync();
        var refreshBtn = new Button { Content = "重新扫描" };
        AppTheme.ApplyAccentButton(refreshBtn);
        var unbindRefresh = BindCommand(refreshBtn, _vm.RefreshCommand);
        _detachPageBindings = unbindRefresh;

        var actionRow = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8 };
        actionRow.Children.Add(wirelessBtn);
        actionRow.Children.Add(refreshBtn);

        page.Children.Add(AppTheme.CreateSettingsCard(
            Symbol.CellPhone,
            "未检测到设备",
            "通过 USB 调试连接 Android 设备，或点击「无线连接」通过无线 ADB 接入",
            actionRow));
        _contentScroll.Content = root;
    }

    // ---- Device Detail Page ----

    private void ShowDevicePage(DeviceViewModel dev)
    {
        DetachCurrentPage();
        _displayedDevice = dev;

        var root = CreatePageRoot(dev.ShortTitle, out var page);

        var heroGrid = new Grid
        {
            ColumnSpacing = AppTheme.IconGap,
            ColumnDefinitions =
            {
                new ColumnDefinition { Width = GridLength.Auto },
                new ColumnDefinition { Width = new GridLength(1, GridUnitType.Star) },
                new ColumnDefinition { Width = GridLength.Auto }
            }
        };

        var iconBox = new Border
        {
            Width = 44,
            Height = 44,
            CornerRadius = new CornerRadius(8),
            VerticalAlignment = VerticalAlignment.Center,
            Child = CreateDeviceIcon(dev, 20)
        };
        if (Application.Current.Resources.TryGetValue("SubtleFillColorSecondaryBrush", out var subBg) && subBg is Brush subBrush)
            iconBox.Background = subBrush;
        Grid.SetColumn(iconBox, 0);
        heroGrid.Children.Add(iconBox);

        var heroTitle = new TextBlock
        {
            Text = dev.StatusTitle,
            FontSize = 16,
            FontWeight = FontWeights.SemiBold,
            TextTrimming = TextTrimming.CharacterEllipsis
        };
        var heroSubtitle = new TextBlock
        {
            Text = dev.StatusSubtitle,
            Style = AppTheme.GetStyle(AppTheme.KeyCardDesc),
            TextTrimming = TextTrimming.CharacterEllipsis
        };
        var heroText = new StackPanel { VerticalAlignment = VerticalAlignment.Center, Spacing = 2 };
        heroText.Children.Add(heroTitle);
        heroText.Children.Add(heroSubtitle);
        Grid.SetColumn(heroText, 1);
        heroGrid.Children.Add(heroText);

        var primaryBtn = new Button
        {
            Content = dev.PrimaryActionText,
            Padding = new Thickness(22, 8, 22, 9),
            FontWeight = FontWeights.SemiBold
        };
        AppTheme.ApplyAccentButton(primaryBtn);
        var unbindPrimary = BindCommand(primaryBtn, dev.ToggleStreamCommand);
        Grid.SetColumn(primaryBtn, 2);
        heroGrid.Children.Add(primaryBtn);

        var heroCard = new Border
        {
            HorizontalAlignment = HorizontalAlignment.Stretch,
            CornerRadius = new CornerRadius(6),
            BorderThickness = new Thickness(1),
            Padding = new Thickness(18, 16, 18, 16),
            Child = heroGrid
        };
        AppTheme.ApplyCardSurface(heroCard);
        page.Children.Add(heroCard);

        bool suppressApkBarEvents = false;
        var apkActionBtn = new Button
        {
            Padding = new Thickness(14, 5, 14, 6),
            FontWeight = FontWeights.SemiBold
        };
        apkActionBtn.Click += async (_, _) => await dev.InstallClientApkAsync();

        var apkStatusBar = new InfoBar
        {
            ActionButton = apkActionBtn,
            Margin = new Thickness(0, 6, 0, 0)
        };
        apkStatusBar.Closed += (_, _) =>
        {
            if (!suppressApkBarEvents && !dev.ApkBannerIsWarning)
                dev.DismissOutdatedApkBanner();
        };

        void SyncApkStatusBar()
        {
            suppressApkBarEvents = true;
            try
            {
                bool show = dev.ApkBannerVisible;
                apkStatusBar.Severity = dev.ApkBannerIsWarning ? InfoBarSeverity.Warning : InfoBarSeverity.Informational;
                apkStatusBar.Title = dev.ApkBannerTitle;
                apkStatusBar.Message = dev.ApkBannerMessage;
                apkStatusBar.IsClosable = !dev.ApkBannerIsWarning;
                apkStatusBar.IsOpen = show;
                apkStatusBar.Visibility = show ? Visibility.Visible : Visibility.Collapsed;

                if (dev.ApkBannerIsWarning)
                    AppTheme.ApplyAccentButton(apkActionBtn);
                else
                    apkActionBtn.ClearValue(FrameworkElement.StyleProperty);

                apkActionBtn.IsEnabled = dev.IsConnected && !dev.IsBusy && !dev.IsInstallingApk;
                if (dev.IsInstallingApk)
                {
                    var busyRow = new StackPanel
                    {
                        Orientation = Orientation.Horizontal,
                        Spacing = 6,
                        VerticalAlignment = VerticalAlignment.Center
                    };
                    busyRow.Children.Add(new ProgressRing { Width = 14, Height = 14, IsActive = true });
                    busyRow.Children.Add(new TextBlock { Text = dev.ApkBannerButtonText, VerticalAlignment = VerticalAlignment.Center });
                    apkActionBtn.Content = busyRow;
                }
                else
                {
                    apkActionBtn.Content = dev.ApkBannerButtonText;
                }
            }
            finally
            {
                suppressApkBarEvents = false;
            }
        }
        SyncApkStatusBar();
        page.Children.Add(apkStatusBar);

        var applyReconnectBtn = new Button
        {
            Content = "应用并重连",
            Padding = new Thickness(14, 5, 14, 6),
            FontWeight = FontWeights.SemiBold
        };
        AppTheme.ApplyAccentButton(applyReconnectBtn);
        var unbindApply = BindCommand(applyReconnectBtn, dev.ApplyAndReconnectCommand);
        var pendingReconnectBar = new InfoBar
        {
            Severity = InfoBarSeverity.Informational,
            Title = "配置已更改",
            Message = "重新连接后生效",
            IsClosable = true,
            IsOpen = dev.HasPendingChanges,
            Visibility = dev.HasPendingChanges ? Visibility.Visible : Visibility.Collapsed,
            ActionButton = applyReconnectBtn,
            Margin = new Thickness(0, 6, 0, 0)
        };
        pendingReconnectBar.Closed += (_, _) => dev.HasPendingChanges = false;
        page.Children.Add(pendingReconnectBar);

        // Section: 显示
        page.Children.Add(AppTheme.CreateSectionHeader("显示"));

        bool suppressModeSelection = false;
        var modeCombo = AppTheme.CreateComboBox(DeviceViewModel.DisplayModeLabels);
        modeCombo.SelectedIndex = dev.DisplayModeIndex;
        modeCombo.IsEnabled = true;
        ToolTipService.SetToolTip(modeCombo, dev.CanUseVirtualDisplay ? null : "SudoVDA 未就绪（扩展副屏不可用），仍可选择镜像主屏、仅音频或音频与外设回传");
        modeCombo.SelectionChanged += (_, _) =>
        {
            if (suppressModeSelection) return;
            dev.DisplayModeIndex = modeCombo.SelectedIndex;
            if (modeCombo.SelectedIndex != dev.DisplayModeIndex)
            {
                suppressModeSelection = true;
                modeCombo.SelectedIndex = dev.DisplayModeIndex;
                suppressModeSelection = false;
            }
        };
        page.Children.Add(AppTheme.CreateSettingsCard(Symbol.SlideShow, "显示模式", dev.DisplayModeDescription, modeCombo, out var modeDesc));

        var resCombo = AppTheme.CreateComboBox(dev.ResolutionItems.ToArray());
        if (dev.SelectedResolutionIndex >= 0 && dev.SelectedResolutionIndex < resCombo.Items.Count)
            resCombo.SelectedIndex = dev.SelectedResolutionIndex;
        resCombo.IsEnabled = dev.CanSelectVideoOptions;
        resCombo.SelectionChanged += (_, _) => dev.SelectedResolutionIndex = Math.Max(0, resCombo.SelectedIndex);
        page.Children.Add(AppTheme.CreateSettingsCard(Symbol.FullScreen, "分辨率", "原生点对点分辨率，含同比例缩放与常见比例", resCombo));

        var fpsCombo = AppTheme.CreateComboBox(dev.RefreshRateItems.ToArray());
        if (dev.SelectedRefreshIndex >= 0 && dev.SelectedRefreshIndex < fpsCombo.Items.Count)
            fpsCombo.SelectedIndex = dev.SelectedRefreshIndex;
        fpsCombo.IsEnabled = dev.CanSelectVideoOptions;
        fpsCombo.SelectionChanged += (_, _) => dev.SelectedRefreshIndex = Math.Max(0, fpsCombo.SelectedIndex);
        page.Children.Add(AppTheme.CreateSettingsCard(Symbol.Sync, "刷新率", dev.RefreshRateHint, fpsCombo));

        // Section: 色彩与音频
        page.Children.Add(AppTheme.CreateSectionHeader("色彩与音频"));

        var hdrToggle = AppTheme.CreateToggle(isOn: dev.EnableHdr, isEnabled: dev.SupportsHdr && dev.CanSelectVideoOptions);
        hdrToggle.Toggled += (_, _) => dev.EnableHdr = hdrToggle.IsOn;
        page.Children.Add(AppTheme.CreateSettingsCard(Symbol.OutlineStar, "HDR10", dev.HdrHint, hdrToggle));

        bool suppressAudioToggle = false;
        var audioToggle = AppTheme.CreateToggle(isOn: dev.IsHeadlessAudioMode || dev.EnableAudio, isEnabled: !dev.IsHeadlessAudioMode);
        audioToggle.Toggled += (_, _) =>
        {
            if (suppressAudioToggle) return;
            dev.EnableAudio = audioToggle.IsOn;
        };
        page.Children.Add(AppTheme.CreateSettingsCard(Symbol.Volume, "同步音频", "传输 48 kHz 16-bit 无损立体声至设备", audioToggle));

        bool suppressBitrateSlider = false;
        var bitrateSlider = new Slider
        {
            Width = 148,
            StepFrequency = 5,
            VerticalAlignment = VerticalAlignment.Center,
            IsThumbToolTipEnabled = false,
            IsEnabled = dev.CanSelectVideoOptions
        };
        var bitrateModeBtn = new Button
        {
            Width = 64,
            Padding = new Thickness(6, 5, 6, 6),
            FontSize = 12,
            VerticalAlignment = VerticalAlignment.Center,
            IsEnabled = dev.CanSelectVideoOptions
        };
        var unbindBitrateMode = BindCommand(bitrateModeBtn, dev.ToggleBitrateModeCommand);

        void SyncBitrateControl()
        {
            suppressBitrateSlider = true;
            bitrateSlider.Minimum = dev.BitrateSliderMinimum;
            bitrateSlider.Maximum = dev.BitrateSliderMaximum;
            bitrateSlider.Value = dev.BitrateSliderValue;
            bitrateModeBtn.Content = dev.BitrateModeButtonText;
            ToolTipService.SetToolTip(bitrateModeBtn, dev.BitrateModeTooltip);
            suppressBitrateSlider = false;
        }
        SyncBitrateControl();

        bitrateSlider.ValueChanged += (_, e) =>
        {
            if (suppressBitrateSlider) return;
            dev.BitrateSliderValue = e.NewValue;
        };

        var bitrateCtrlRow = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            Spacing = 8,
            Width = AppTheme.ControlWidth,
            VerticalAlignment = VerticalAlignment.Center
        };
        bitrateCtrlRow.Children.Add(bitrateSlider);
        bitrateCtrlRow.Children.Add(bitrateModeBtn);

        page.Children.Add(AppTheme.CreateSettingsCard(
            Symbol.Manage, "串流码率", dev.BitrateSummary, bitrateCtrlRow, out var bitrateDesc));

        // Input Forwarding Expander (hot-updates live while streaming)
        var touchToggle = AppTheme.CreateToggle(isOn: dev.EnableTouchInput);
        touchToggle.Toggled += (_, _) => dev.EnableTouchInput = touchToggle.IsOn;

        var stylusToggle = AppTheme.CreateToggle(isOn: dev.EnableStylusInput);
        stylusToggle.Toggled += (_, _) => dev.EnableStylusInput = stylusToggle.IsOn;

        var kbToggle = AppTheme.CreateToggle(isOn: dev.EnableKeyboardInput);
        kbToggle.Toggled += (_, _) => dev.EnableKeyboardInput = kbToggle.IsOn;

        var mouseToggle = AppTheme.CreateToggle(isOn: dev.EnableMouseTrackpadInput);
        mouseToggle.Toggled += (_, _) => dev.EnableMouseTrackpadInput = mouseToggle.IsOn;

        var padToggle = AppTheme.CreateToggle(isOn: dev.EnableGamepadInput);
        padToggle.Toggled += (_, _) => dev.EnableGamepadInput = padToggle.IsOn;

        var inputRows = AppTheme.CreateExpanderRowStack(
        [
            AppTheme.CreateExpanderRow("多点触控", "模拟为 Windows 原生多点触控输入（实时生效）", touchToggle),
            AppTheme.CreateExpanderRow("手写笔", "透传手写笔坐标、压感与悬停（实时生效）", stylusToggle),
            AppTheme.CreateExpanderRow("键盘", "回传设备外接或软键盘按键（实时生效）", kbToggle),
            AppTheme.CreateExpanderRow("鼠标与触控板", "回传设备连接的鼠标或键盘套触控板（实时生效）", mouseToggle),
            AppTheme.CreateExpanderRow("游戏手柄", "将设备连接的手柄映射为本机控制器（实时生效）", padToggle)
        ]);

        page.Children.Add(AppTheme.CreateSettingsExpander(
            Symbol.TouchPointer, "输入回传", dev.InputForwardingSummary, inputRows, out var inputSummaryDesc));

        // Section: 性能与自动化
        page.Children.Add(AppTheme.CreateSectionHeader("性能与自动化"));

        var wizardBtn = new Button
        {
            Content = dev.WizardButtonText,
            Width = AppTheme.ControlWidth,
            IsEnabled = dev.CanRunWizard
        };
        ToolTipService.SetToolTip(wizardBtn, dev.CanRunWizard ? null : "投屏中不可用，请先断开连接");
        wizardBtn.Click += async (_, _) =>
        {
            if (_rootGrid.XamlRoot is null) return;
            bool saved = await NewDeviceWizardDialog.ShowAsync(_rootGrid.XamlRoot, dev.Model, _vm.Registry, _vm.Settings.AppendLog, _vm.Settings.SelectedGpuAdapter);
            _vm.OnWizardCompleted(dev, saved);
        };

        var perfCard = AppTheme.CreateSettingsCard(
            Symbol.FourBars, "可行性与配置向导", dev.FeasibilitySummary, wizardBtn,
            out var perfTextStack, out var perfSummaryDesc);

        var feasibilityText = new TextBlock
        {
            Text = dev.FeasibilityBadgeText,
            FontSize = 11,
            FontWeight = FontWeights.SemiBold,
            Foreground = s_whiteBrush
        };
        var feasibilityBadge = new Border
        {
            Padding = new Thickness(7, 1, 7, 2),
            CornerRadius = new CornerRadius(4),
            VerticalAlignment = VerticalAlignment.Center,
            Background = GetFeasibilityBrush(dev.FeasibilityLevel),
            Child = feasibilityText
        };
        var titleOrig = perfTextStack.Children[0];
        perfTextStack.Children.RemoveAt(0);
        var titleRow = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, VerticalAlignment = VerticalAlignment.Center };
        titleRow.Children.Add(titleOrig);
        titleRow.Children.Add(feasibilityBadge);
        perfTextStack.Children.Insert(0, titleRow);
        page.Children.Add(perfCard);

        var autoConnectToggle = AppTheme.CreateToggle(isOn: dev.AutoConnectOnPlug);
        autoConnectToggle.Toggled += (_, _) => dev.AutoConnectOnPlug = autoConnectToggle.IsOn;
        page.Children.Add(AppTheme.CreateSettingsCard(
            Symbol.Play,
            "连接后自动投屏",
            "检测到此设备上线（USB 或无线 ADB）时自动启动客户端并开始投屏",
            autoConnectToggle));

        // Advanced Expander
        var chromaCombo = AppTheme.CreateComboBox(DeviceViewModel.ChromaLabels);
        chromaCombo.SelectedIndex = dev.ChromaIndex;
        chromaCombo.SelectionChanged += (_, _) => dev.ChromaIndex = chromaCombo.SelectedIndex;

        var colorGamutCombo = AppTheme.CreateComboBox(DeviceViewModel.ColorGamutLabels);
        colorGamutCombo.SelectedIndex = dev.ColorGamutIndex;
        colorGamutCombo.SelectionChanged += (_, _) => dev.ColorGamutIndex = colorGamutCombo.SelectedIndex;

        var gammaCombo = AppTheme.CreateComboBox(DeviceViewModel.GammaLabels);
        gammaCombo.SelectedIndex = dev.GammaIndex;
        gammaCombo.SelectionChanged += (_, _) => dev.GammaIndex = gammaCombo.SelectedIndex;

        var vddCombo = AppTheme.CreateComboBox(DeviceViewModel.VddBackendLabels);
        vddCombo.SelectedIndex = dev.VddBackendIndex;
        vddCombo.IsEnabled = dev.CanUseVirtualDisplay;
        ToolTipService.SetToolTip(vddCombo, dev.CanUseVirtualDisplay ? null : "未安装 SudoVDA 驱动，扩展副屏功能不可用");
        vddCombo.SelectionChanged += (_, _) => dev.VddBackendIndex = vddCombo.SelectedIndex;

        var inFlightCombo = AppTheme.CreateComboBox(DeviceViewModel.InFlightLabels);
        inFlightCombo.SelectedIndex = dev.InFlightIndex;
        inFlightCombo.SelectionChanged += (_, _) => dev.InFlightIndex = inFlightCombo.SelectedIndex;

        var audioBufCombo = AppTheme.CreateComboBox(DeviceViewModel.AudioBufferLabels);
        audioBufCombo.SelectedIndex = dev.AudioBufferLevel;
        audioBufCombo.SelectionChanged += (_, _) => dev.AudioBufferLevel = audioBufCombo.SelectedIndex;

        var orientCombo = AppTheme.CreateComboBox(DeviceViewModel.OrientationLabels);
        orientCombo.SelectedIndex = dev.OrientationMode;
        orientCombo.SelectionChanged += (_, _) => dev.OrientationMode = orientCombo.SelectedIndex;

        var nameBox = new TextBox { Text = dev.EditableDisplayName, Width = 152 };
        nameBox.TextChanged += (_, _) => dev.EditableDisplayName = nameBox.Text;
        var saveNameBtn = new Button { Content = "保存", Width = 60 };
        var unbindSaveName = BindCommand(saveNameBtn, dev.SaveDisplayNameCommand);
        var nameRow = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 8, Width = AppTheme.ControlWidth };
        nameRow.Children.Add(nameBox);
        nameRow.Children.Add(saveNameBtn);

        var testBtn = new Button { Content = "发送测试图", Width = AppTheme.ControlWidth };
        var unbindTest = BindCommand(testBtn, dev.SendTestPatternCommand);
        var removeBtn = new Button { Content = "移除设备", Width = AppTheme.ControlWidth };
        var unbindRemove = BindCommand(removeBtn, dev.RemoveDeviceCommand);

        var advContent = AppTheme.CreateExpanderRowStack(
        [
            AppTheme.CreateExpanderRow("色度采样", "4:4:4 文字更清晰，4:2:0 占用带宽更低", chromaCombo),
            AppTheme.CreateExpanderRow("色域", "标准 sRGB / BT.709 或广色域 P3 / BT.2020 输出（实时生效）", colorGamutCombo),
            AppTheme.CreateExpanderRow("伽马", "标准传递函数或 Gamma 2.2 暗部阴影校正（实时生效）", gammaCombo),
            AppTheme.CreateExpanderRow("虚拟屏驱动", dev.VddBackendDescription, vddCombo),
            AppTheme.CreateExpanderRow("帧队列", "高刷新率建议 2 帧，60 Hz 建议 1 帧", inFlightCombo),
            AppTheme.CreateExpanderRow("音频缓冲", "8 档可调：档位越高越抗链路抖动与满载断音，档位越低延迟越小（实时生效）", audioBufCombo),
            AppTheme.CreateExpanderRow("屏幕方向", "自动跟随设备传感器，或强制锁定四个方向之一（实时生效）", orientCombo),
            AppTheme.CreateExpanderRow("显示名称", "注册到 Windows 显示设置中的设备名称", nameRow),
            AppTheme.CreateExpanderRow("校准画面", "输出彩条与灰阶测试画面", testBtn),
            AppTheme.CreateExpanderRow("设备档案", dev.DeviceArchiveDescription, removeBtn)
        ]);

        page.Children.Add(AppTheme.CreateSettingsExpander(
            Symbol.Setting,
            "高级选项",
            "色度、色域、伽马、驱动、帧队列、方向与校准",
            advContent));

        // Bottom entry: Live Performance Monitor
        _perfMonitor = new PerformanceMonitorPanel();
        var perfMonExpander = AppTheme.CreateSettingsExpander(
            Symbol.FourBars,
            "实时性能监视器",
            dev.PerfMonitorSummary,
            _perfMonitor.Root,
            out var perfMonitorDesc);
        perfMonExpander.IsExpanded = dev.IsStreaming;
        page.Children.Add(perfMonExpander);

        PropertyChangedEventHandler devHandler = (_, e) =>
        {
            switch (e.PropertyName)
            {
                case nameof(DeviceViewModel.StatusTitle):
                    heroTitle.Text = dev.StatusTitle;
                    break;
                case nameof(DeviceViewModel.StatusSubtitle):
                    heroSubtitle.Text = dev.StatusSubtitle;
                    break;
                case nameof(DeviceViewModel.PrimaryActionText):
                    primaryBtn.Content = dev.PrimaryActionText;
                    break;
                case nameof(DeviceViewModel.HasPendingChanges):
                    pendingReconnectBar.IsOpen = dev.HasPendingChanges;
                    pendingReconnectBar.Visibility = dev.HasPendingChanges ? Visibility.Visible : Visibility.Collapsed;
                    break;
                case nameof(DeviceViewModel.IsConnected):
                case nameof(DeviceViewModel.IsBusy):
                case nameof(DeviceViewModel.IsInstallingApk):
                case nameof(DeviceViewModel.ClientApkInstalled):
                case nameof(DeviceViewModel.IsClientApkOutdated):
                case nameof(DeviceViewModel.ApkBannerVisible):
                case nameof(DeviceViewModel.ApkBannerIsWarning):
                case nameof(DeviceViewModel.ApkBannerTitle):
                case nameof(DeviceViewModel.ApkBannerMessage):
                case nameof(DeviceViewModel.ApkBannerButtonText):
                    SyncApkStatusBar();
                    break;
                case nameof(DeviceViewModel.CanUseVirtualDisplay):
                case nameof(DeviceViewModel.DisplayModeIndex):
                case nameof(DeviceViewModel.IsHeadlessAudioMode):
                case nameof(DeviceViewModel.CanSelectVideoOptions):
                case nameof(DeviceViewModel.DisplayModeDescription):
                    suppressModeSelection = true;
                    modeCombo.IsEnabled = true;
                    if (modeCombo.SelectedIndex != dev.DisplayModeIndex)
                        modeCombo.SelectedIndex = dev.DisplayModeIndex;
                    modeDesc.Text = dev.DisplayModeDescription;
                    ToolTipService.SetToolTip(modeCombo, dev.CanUseVirtualDisplay ? null : "SudoVDA 未就绪（扩展副屏不可用），仍可选择镜像主屏、仅音频或音频与外设回传");
                    vddCombo.IsEnabled = dev.CanUseVirtualDisplay && dev.CanSelectVideoOptions;
                    ToolTipService.SetToolTip(vddCombo, dev.CanUseVirtualDisplay ? null : "未安装 SudoVDA 驱动，扩展副屏功能不可用");
                    resCombo.IsEnabled = dev.CanSelectVideoOptions;
                    fpsCombo.IsEnabled = dev.CanSelectVideoOptions;
                    hdrToggle.IsEnabled = dev.SupportsHdr && dev.CanSelectVideoOptions;
                    bitrateSlider.IsEnabled = dev.CanSelectVideoOptions;
                    bitrateModeBtn.IsEnabled = dev.CanSelectVideoOptions;
                    suppressAudioToggle = true;
                    audioToggle.IsOn = dev.IsHeadlessAudioMode || dev.EnableAudio;
                    audioToggle.IsEnabled = !dev.IsHeadlessAudioMode;
                    suppressAudioToggle = false;
                    suppressModeSelection = false;
                    break;
                case nameof(DeviceViewModel.SelectedResolutionIndex):
                    if (dev.SelectedResolutionIndex >= 0 && dev.SelectedResolutionIndex < resCombo.Items.Count && resCombo.SelectedIndex != dev.SelectedResolutionIndex)
                        resCombo.SelectedIndex = dev.SelectedResolutionIndex;
                    break;
                case nameof(DeviceViewModel.SelectedRefreshIndex):
                    if (dev.SelectedRefreshIndex >= 0 && dev.SelectedRefreshIndex < fpsCombo.Items.Count && fpsCombo.SelectedIndex != dev.SelectedRefreshIndex)
                        fpsCombo.SelectedIndex = dev.SelectedRefreshIndex;
                    break;
                case nameof(DeviceViewModel.OrientationMode):
                    if (orientCombo.SelectedIndex != dev.OrientationMode)
                        orientCombo.SelectedIndex = dev.OrientationMode;
                    break;
                case nameof(DeviceViewModel.AudioBufferLevel):
                    if (audioBufCombo.SelectedIndex != dev.AudioBufferLevel)
                        audioBufCombo.SelectedIndex = dev.AudioBufferLevel;
                    break;
                case nameof(DeviceViewModel.ColorGamutIndex):
                    if (colorGamutCombo.SelectedIndex != dev.ColorGamutIndex)
                        colorGamutCombo.SelectedIndex = dev.ColorGamutIndex;
                    break;
                case nameof(DeviceViewModel.GammaIndex):
                    if (gammaCombo.SelectedIndex != dev.GammaIndex)
                        gammaCombo.SelectedIndex = dev.GammaIndex;
                    break;
                case nameof(DeviceViewModel.ManualBitrateMode):
                    SyncBitrateControl();
                    break;
                case nameof(DeviceViewModel.BitrateSummary):
                    bitrateDesc.Text = dev.BitrateSummary;
                    break;
                case nameof(DeviceViewModel.InputForwardingSummary):
                    inputSummaryDesc.Text = dev.InputForwardingSummary;
                    break;
                case nameof(DeviceViewModel.FeasibilityBadgeText):
                    feasibilityText.Text = dev.FeasibilityBadgeText;
                    break;
                case nameof(DeviceViewModel.FeasibilityLevel):
                    feasibilityBadge.Background = GetFeasibilityBrush(dev.FeasibilityLevel);
                    break;
                case nameof(DeviceViewModel.FeasibilitySummary):
                    perfSummaryDesc.Text = dev.FeasibilitySummary;
                    break;
                case nameof(DeviceViewModel.WizardButtonText):
                    wizardBtn.Content = dev.WizardButtonText;
                    break;
                case nameof(DeviceViewModel.CanRunWizard):
                    wizardBtn.IsEnabled = dev.CanRunWizard;
                    ToolTipService.SetToolTip(wizardBtn, dev.CanRunWizard ? null : "投屏中不可用，请先断开连接");
                    break;
                case nameof(DeviceViewModel.PerfMonitorSummary):
                    perfMonitorDesc.Text = dev.PerfMonitorSummary;
                    break;
            }
        };

        dev.PropertyChanged += devHandler;
        _detachPageBindings = () =>
        {
            dev.PropertyChanged -= devHandler;
            unbindPrimary();
            unbindApply();
            unbindBitrateMode();
            unbindSaveName();
            unbindTest();
            unbindRemove();
        };

        _contentScroll.Content = root;
        _contentScroll.ChangeView(null, 0, null, true);
    }

    // ---- Global Settings Page ----

    private void ShowSettingsPage()
    {
        DetachCurrentPage();
        _isSettingsPageOpen = true;
        var settings = _vm.Settings;
        var root = CreatePageRoot("设置", out var page);

        bool suppressGpu = false;
        var gpuCombo = AppTheme.CreateComboBox(settings.GpuDeviceItems.ToArray());
        gpuCombo.SelectedIndex = Math.Clamp(settings.SelectedGpuIndex, 0, Math.Max(0, gpuCombo.Items.Count - 1));
        gpuCombo.SelectionChanged += (_, _) =>
        {
            if (suppressGpu) return;
            settings.SelectedGpuIndex = gpuCombo.SelectedIndex;
        };
        page.Children.Add(AppTheme.CreateSettingsCard(
            Symbol.Video,
            "渲染与编码显卡",
            "多显卡设备可手动指定用于虚拟副屏渲染与 PyroWave 编码的 GPU",
            gpuCombo));

        bool suppressAudio = false;
        var audioDeviceCombo = AppTheme.CreateComboBox(settings.AudioDeviceItems.ToArray());
        audioDeviceCombo.SelectedIndex = Math.Clamp(settings.SelectedAudioIndex, 0, Math.Max(0, audioDeviceCombo.Items.Count - 1));
        audioDeviceCombo.SelectionChanged += (_, _) =>
        {
            if (suppressAudio) return;
            settings.SelectedAudioIndex = audioDeviceCombo.SelectedIndex;
        };
        page.Children.Add(AppTheme.CreateSettingsCard(Symbol.Audio, "音频采集源", "选择要同步到副屏的 Windows 播放设备", audioDeviceCombo));

        var themeCombo = AppTheme.CreateComboBox(settings.ThemeItems.ToArray());
        themeCombo.SelectedIndex = settings.SelectedThemeIndex;
        themeCombo.SelectionChanged += (_, _) => settings.SelectedThemeIndex = themeCombo.SelectedIndex;
        page.Children.Add(AppTheme.CreateSettingsCard(Symbol.Highlight, "应用主题", "切换浅色、深色或跟随系统外观", themeCombo));

        page.Children.Add(AppTheme.CreateSectionHeader("启动与自动化"));

        bool suppressAutoStart = false;
        var autoStartToggle = AppTheme.CreateToggle(isOn: settings.AutoStartElevated, isEnabled: !settings.IsAutoStartBusy);
        autoStartToggle.Toggled += async (_, _) =>
        {
            if (suppressAutoStart) return;
            await settings.SetAutoStartElevatedAsync(autoStartToggle.IsOn);
        };
        page.Children.Add(AppTheme.CreateSettingsCard(
            Symbol.Admin,
            "开机高权限自启动",
            "通过系统任务计划以管理员权限随开机启动（支持 Sunshine 虚拟屏）",
            autoStartToggle));

        var headlessToggle = AppTheme.CreateToggle(isOn: settings.AutoStartHeadless);
        headlessToggle.Toggled += (_, _) => settings.AutoStartHeadless = headlessToggle.IsOn;
        page.Children.Add(AppTheme.CreateSettingsCard(
            Symbol.Remote,
            "无头模式自动开始",
            "本机未连接物理显示器时，自动为接入设备创建虚拟副屏并开始投屏",
            headlessToggle));

        var trayToggle = AppTheme.CreateToggle(isOn: settings.MinimizeToTray);
        trayToggle.Toggled += (_, _) => settings.MinimizeToTray = trayToggle.IsOn;
        page.Children.Add(AppTheme.CreateSettingsCard(
            Symbol.DockBottom,
            "关闭窗口时最小化到托盘",
            "在后台保持托盘驻留，配合自动投屏与无头模式使用",
            trayToggle));

        page.Children.Add(AppTheme.CreateSectionHeader("性能与诊断"));

        var hostBenchBtn = new Button { Content = settings.HostEncodeButtonText, Width = AppTheme.ControlWidth };
        hostBenchBtn.Click += async (_, _) =>
        {
            if (_rootGrid.XamlRoot is null) return;
            bool saved = await HostBenchmarkDialog.ShowAsync(_rootGrid.XamlRoot, _vm.Registry, _vm.HostEnv, settings.AppendLog, settings.SelectedGpuAdapter);
            _vm.OnHostBenchmarkCompleted(saved);
        };
        page.Children.Add(AppTheme.CreateSettingsCard(
            Symbol.FourBars, "本机编码性能", settings.HostEncodeSummary, hostBenchBtn, out var hostBenchDesc));

        var openBtn = new Button { Content = "打开目录", Width = AppTheme.ControlWidth };
        var unbindOpen = BindCommand(openBtn, settings.OpenRegistryFolderCommand);
        page.Children.Add(AppTheme.CreateSettingsCard(Symbol.Folder, "设备注册档案", "本地保存的设备固定身份与分辨率配置", openBtn));

        var diagText = new TextBlock
        {
            FontFamily = new FontFamily("Consolas"),
            FontSize = 12,
            TextWrapping = TextWrapping.Wrap,
            IsTextSelectionEnabled = true,
            Opacity = 0.85,
            Text = settings.DiagnosticsTopology
        };

        var logText = new TextBlock
        {
            FontFamily = new FontFamily("Consolas"),
            FontSize = 12,
            TextWrapping = TextWrapping.Wrap,
            IsTextSelectionEnabled = true,
            Opacity = 0.85,
            Text = settings.DiagnosticsLogs
        };

        var copyLogBtn = new Button { Content = "复制诊断与调试日志", HorizontalAlignment = HorizontalAlignment.Left };
        copyLogBtn.Click += (_, _) =>
        {
            try
            {
                var dp = new Windows.ApplicationModel.DataTransfer.DataPackage();
                dp.SetText(settings.DiagnosticsTopology + "\n\n--- DEBUG LOGS ---\n" + settings.DiagnosticsLogs);
                Windows.ApplicationModel.DataTransfer.Clipboard.SetContent(dp);
                copyLogBtn.Content = "已复制到剪贴板";
            }
            catch { }
        };

        var diagStack = new StackPanel { Spacing = 8 };
        diagStack.Children.Add(diagText);
        diagStack.Children.Add(copyLogBtn);
        diagStack.Children.Add(new ScrollViewer { MaxHeight = 280, Content = logText });

        page.Children.Add(AppTheme.CreateSettingsExpander(
            Symbol.Repair,
            "诊断与日志",
            "查看本机显卡、显示拓扑、驱动状态与详细调试日志",
            diagStack));

        page.Children.Add(AppTheme.CreateSectionHeader("关于与更新"));

        var updateBtn = new Button
        {
            Content = settings.UpdateActionButtonText,
            Width = AppTheme.ControlWidth,
            IsEnabled = !settings.IsCheckingUpdate
        };
        if (settings.HasAvailableUpdate) AppTheme.ApplyAccentButton(updateBtn);
        updateBtn.Click += async (_, _) =>
        {
            if (settings.HasAvailableUpdate && settings.LatestUpdateResult is { HasUpdate: true } cached)
            {
                await ShowUpdateDialogAsync(cached);
                return;
            }
            var res = await settings.CheckForUpdateAsync(isAutomatic: false);
            if (res is { Success: true, HasUpdate: true })
            {
                await ShowUpdateDialogAsync(res);
            }
        };
        page.Children.Add(AppTheme.CreateSettingsCard(
            Symbol.Sync,
            $"PyrowaveDisplay {settings.AppVersionText}",
            settings.UpdateStatusSummary,
            updateBtn,
            out var updateStatusDesc));

        bool suppressUpdateChannel = false;
        var updateChannelCombo = AppTheme.CreateComboBox(settings.UpdateChannelItems.ToArray());
        updateChannelCombo.SelectedIndex = Math.Clamp(settings.SelectedUpdateChannelIndex, 0, Math.Max(0, updateChannelCombo.Items.Count - 1));
        updateChannelCombo.SelectionChanged += (_, _) =>
        {
            if (suppressUpdateChannel) return;
            settings.SelectedUpdateChannelIndex = updateChannelCombo.SelectedIndex;
        };
        page.Children.Add(AppTheme.CreateSettingsCard(
            Symbol.Download,
            "更新渠道",
            "选择下载更新包所使用的渠道（国内网络建议使用 ghfast.top 镜像加速）",
            updateChannelCombo));

        bool suppressAutoUpdate = false;
        var autoUpdateToggle = AppTheme.CreateToggle(isOn: settings.AutoCheckUpdates);
        autoUpdateToggle.Toggled += (_, _) =>
        {
            if (suppressAutoUpdate) return;
            settings.AutoCheckUpdates = autoUpdateToggle.IsOn;
        };
        page.Children.Add(AppTheme.CreateSettingsCard(
            Symbol.Globe,
            "启动时自动检查更新",
            "在启动应用时通过 GitHub Releases 检查新版本",
            autoUpdateToggle));

        var releasesBtn = new Button { Content = "打开 Release 页面", Width = AppTheme.ControlWidth };
        releasesBtn.Click += (_, _) => settings.OpenGitHubReleases();
        page.Children.Add(AppTheme.CreateSettingsCard(
            Symbol.Link,
            "项目与发行版",
            UpdateService.RepoUrl,
            releasesBtn));

        PropertyChangedEventHandler settingsHandler = (_, e) =>
        {
            switch (e.PropertyName)
            {
                case nameof(SettingsViewModel.GpuDeviceItems):
                case nameof(SettingsViewModel.SelectedGpuIndex):
                    suppressGpu = true;
                    gpuCombo.Items.Clear();
                    foreach (var gItem in settings.GpuDeviceItems) gpuCombo.Items.Add(gItem);
                    gpuCombo.SelectedIndex = Math.Clamp(settings.SelectedGpuIndex, 0, Math.Max(0, gpuCombo.Items.Count - 1));
                    suppressGpu = false;
                    break;
                case nameof(SettingsViewModel.AudioDeviceItems):
                case nameof(SettingsViewModel.SelectedAudioIndex):
                    suppressAudio = true;
                    audioDeviceCombo.Items.Clear();
                    foreach (var aItem in settings.AudioDeviceItems) audioDeviceCombo.Items.Add(aItem);
                    audioDeviceCombo.SelectedIndex = Math.Clamp(settings.SelectedAudioIndex, 0, Math.Max(0, audioDeviceCombo.Items.Count - 1));
                    suppressAudio = false;
                    break;
                case nameof(SettingsViewModel.AutoStartElevated):
                    suppressAutoStart = true;
                    autoStartToggle.IsOn = settings.AutoStartElevated;
                    suppressAutoStart = false;
                    break;
                case nameof(SettingsViewModel.IsAutoStartBusy):
                    autoStartToggle.IsEnabled = !settings.IsAutoStartBusy;
                    break;
                case nameof(SettingsViewModel.HostEncodeButtonText):
                    hostBenchBtn.Content = settings.HostEncodeButtonText;
                    break;
                case nameof(SettingsViewModel.HostEncodeSummary):
                    hostBenchDesc.Text = settings.HostEncodeSummary;
                    break;
                case nameof(SettingsViewModel.DiagnosticsTopology):
                    diagText.Text = settings.DiagnosticsTopology;
                    break;
                case nameof(SettingsViewModel.DiagnosticsLogs):
                    logText.Text = settings.DiagnosticsLogs;
                    break;
                case nameof(SettingsViewModel.IsCheckingUpdate):
                case nameof(SettingsViewModel.HasAvailableUpdate):
                case nameof(SettingsViewModel.UpdateActionButtonText):
                case nameof(SettingsViewModel.UpdateStatusSummary):
                    updateBtn.IsEnabled = !settings.IsCheckingUpdate;
                    updateBtn.Content = settings.UpdateActionButtonText;
                    updateStatusDesc.Text = settings.UpdateStatusSummary;
                    if (settings.HasAvailableUpdate)
                        AppTheme.ApplyAccentButton(updateBtn);
                    else
                        updateBtn.ClearValue(FrameworkElement.StyleProperty);
                    break;
                case nameof(SettingsViewModel.AutoCheckUpdates):
                    suppressAutoUpdate = true;
                    autoUpdateToggle.IsOn = settings.AutoCheckUpdates;
                    suppressAutoUpdate = false;
                    break;
                case nameof(SettingsViewModel.SelectedUpdateChannelIndex):
                    suppressUpdateChannel = true;
                    updateChannelCombo.SelectedIndex = Math.Clamp(settings.SelectedUpdateChannelIndex, 0, Math.Max(0, updateChannelCombo.Items.Count - 1));
                    suppressUpdateChannel = false;
                    break;
            }
        };

        settings.PropertyChanged += settingsHandler;
        _detachPageBindings = () =>
        {
            settings.PropertyChanged -= settingsHandler;
            unbindOpen();
        };

        _contentScroll.Content = root;
        _contentScroll.ChangeView(null, 0, null, true);
    }
}
