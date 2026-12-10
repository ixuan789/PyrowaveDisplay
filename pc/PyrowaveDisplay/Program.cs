using System;
using System.ComponentModel;
using System.Linq;
using System.Threading;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Markup;
using Microsoft.UI.Xaml.XamlTypeInfo;
using PyrowaveDisplay.Services;
using PyrowaveDisplay.ViewModels;
using PyrowaveDisplay.Views;

namespace PyrowaveDisplay;

internal static class Program
{
    private const string SingleInstanceMutexName = "Local\\PyrowaveDisplay_SingleInstance_Mutex";
    private const string ActivateEventName = "Local\\PyrowaveDisplay_Activate_Event";

    [STAThread]
    private static void Main(string[] args)
    {
        if (ElevationService.TryHandleElevatedCli(args, out int elevatedExitCode))
        {
            Environment.ExitCode = elevatedExitCode;
            return;
        }

        using var mutex = new Mutex(initiallyOwned: true, SingleInstanceMutexName, out bool isFirstInstance);
        if (!isFirstInstance)
        {
            try
            {
                using var evt = EventWaitHandle.OpenExisting(ActivateEventName);
                evt.Set();
            }
            catch { }
            return;
        }

        using var activateEvent = new EventWaitHandle(false, EventResetMode.AutoReset, ActivateEventName);
        bool startMinimized = args.Any(a => string.Equals(a, "--minimized", StringComparison.OrdinalIgnoreCase));
        WinRT.ComWrappersSupport.InitializeComWrappers();
        Application.Start(_ =>
        {
            var context = new DispatcherQueueSynchronizationContext(DispatcherQueue.GetForCurrentThread());
            SynchronizationContext.SetSynchronizationContext(context);
            new App(startMinimized, activateEvent);
        });
    }
}

internal sealed partial class App : Application, IXamlMetadataProvider
{
    private readonly XamlControlsXamlMetaDataProvider _provider = new();
    private readonly bool _startMinimized;
    private readonly EventWaitHandle? _activateEvent;
    private readonly ManualResetEventSlim _shutdownSignal = new(false);

    private DispatcherQueue? _dispatcher;
    private MainViewModel? _vm;
    private TrayIconService? _tray;
    private MainWindow? _window;
    private bool _forceExit;
    private bool _recreatingWindow;
    private bool _exited;

    public App(bool startMinimized = false, EventWaitHandle? activateEvent = null)
    {
        _startMinimized = startMinimized;
        _activateEvent = activateEvent;
    }

    public IXamlType GetXamlType(Type type) => _provider.GetXamlType(type);
    public IXamlType GetXamlType(string fullName) => _provider.GetXamlType(fullName);
    public XmlnsDefinition[] GetXmlnsDefinitions() => _provider.GetXmlnsDefinitions();

    protected override void OnLaunched(LaunchActivatedEventArgs args)
    {
        Resources.MergedDictionaries.Add(new XamlControlsResources());
        AppTheme.Register(Resources);

        _dispatcher = DispatcherQueue.GetForCurrentThread();
        _vm = new MainViewModel(action => _dispatcher.TryEnqueue(() => action()));
        _vm.PropertyChanged += OnMainViewModelPropertyChanged;

        _tray = new TrayIconService(_dispatcher, ShowOrActivateMainWindow, BuildTrayMenuFlyout);

        if (_activateEvent is not null)
        {
            var watchThread = new Thread(() =>
            {
                WaitHandle[] handles = [_activateEvent, _shutdownSignal.WaitHandle];
                while (WaitHandle.WaitAny(handles) == 0)
                {
                    _dispatcher.TryEnqueue(ShowOrActivateMainWindow);
                }
            })
            {
                IsBackground = true,
                Name = "SingleInstanceWatcher"
            };
            watchThread.Start();
        }

        _ = _vm.RefreshAllAsync(isStartup: true);

        // Keep a hidden MainWindow when --minimized so WinUI 3's Application message loop stays alive in tray.
        ShowOrActivateMainWindow(startHidden: _startMinimized);
    }

    private void OnMainViewModelPropertyChanged(object? sender, PropertyChangedEventArgs e)
    {
        if (e.PropertyName == nameof(MainViewModel.TrayTooltip) && _vm is not null)
        {
            _tray?.UpdateTooltip(_vm.TrayTooltip);
        }
    }

    private void ShowOrActivateMainWindow() => ShowOrActivateMainWindow(startHidden: false);

    private void ShowOrActivateMainWindow(bool startHidden)
    {
        if (_exited || _vm is null) return;

        if (_window is not null)
        {
            if (!_window.HasDpiChangedSinceCreate())
            {
                if (!startHidden) _window.BringToFront();
                return;
            }
            // Create the fresh MainWindow at the new DPI first, then close the stale one
            // so the WinUI 3 Application message loop never drops to zero windows and exits.
        }

        var win = new MainWindow(_vm);
        var staleToClose = _window;
        _window = win;

        win.AppWindow.Closing += (_, e) =>
        {
            if (!_forceExit && !_recreatingWindow && _vm.Settings.MinimizeToTray)
            {
                e.Cancel = true;
                win.AppWindow.Hide();
            }
        };

        win.Closed += (_, _) =>
        {
            if (ReferenceEquals(_window, win))
            {
                _window = null;
            }
            if (!_recreatingWindow && (_forceExit || !_vm.Settings.MinimizeToTray))
            {
                ExitApplication();
            }
        };

        if (startHidden)
        {
            win.AppWindow.Hide();
        }
        else
        {
            win.Activate();
        }

        if (staleToClose is not null && !ReferenceEquals(staleToClose, win))
        {
            _recreatingWindow = true;
            try { staleToClose.Close(); } catch { }
            finally { _recreatingWindow = false; }
        }
    }

    private MenuFlyout BuildTrayMenuFlyout()
    {
        var flyout = new MenuFlyout();
        if (_vm is not null && _vm.Settings.SelectedThemeIndex != 0)
        {
            flyout.SystemBackdrop = null;
        }

        var openItem = new MenuFlyoutItem { Text = "打开 PyrowaveDisplay", Icon = new SymbolIcon(Symbol.OpenPane) };
        openItem.Click += (_, _) => ShowOrActivateMainWindow();
        flyout.Items.Add(openItem);

        var dev = _vm?.PreferredTrayDevice;
        if (dev is not null)
        {
            var toggleItem = new MenuFlyoutItem
            {
                Text = dev.IsStreaming ? $"断开 {dev.ShortTitle}" : $"连接 {dev.ShortTitle}",
                Icon = new SymbolIcon(dev.IsStreaming ? Symbol.Stop : Symbol.Play),
                IsEnabled = dev.ToggleStreamCommand.CanExecute(null)
            };
            toggleItem.Click += (_, _) =>
            {
                if (dev.ToggleStreamCommand.CanExecute(null))
                    dev.ToggleStreamCommand.Execute(null);
            };
            flyout.Items.Add(toggleItem);

            flyout.Items.Add(new MenuFlyoutSeparator());

            var resSub = new MenuFlyoutSubItem { Text = "分辨率", Icon = new SymbolIcon(Symbol.FullScreen) };
            var resItems = dev.ResolutionItems;
            for (int i = 0; i < resItems.Count; i++)
            {
                int idx = i;
                var mi = new ToggleMenuFlyoutItem
                {
                    Text = resItems[i],
                    IsChecked = dev.SelectedResolutionIndex == idx
                };
                mi.Click += async (_, _) => await dev.ApplyTrayResolutionAsync(idx);
                resSub.Items.Add(mi);
            }
            flyout.Items.Add(resSub);

            var fpsSub = new MenuFlyoutSubItem { Text = "刷新率", Icon = new SymbolIcon(Symbol.Sync) };
            var sortedRates = dev.SortedRefreshRates;
            int activeHz = dev.ActiveRefreshHz;
            for (int i = 0; i < sortedRates.Count; i++)
            {
                int hz = sortedRates[i];
                var mi = new ToggleMenuFlyoutItem
                {
                    Text = $"{hz} Hz",
                    IsChecked = activeHz == hz
                };
                mi.Click += async (_, _) => await dev.ApplyTrayRefreshRateAsync(hz);
                fpsSub.Items.Add(mi);
            }
            flyout.Items.Add(fpsSub);

            var orientSub = new MenuFlyoutSubItem { Text = "方向", Icon = new SymbolIcon(Symbol.Rotate) };
            for (int i = 0; i < DeviceViewModel.OrientationLabels.Length; i++)
            {
                int modeIdx = i;
                var mi = new ToggleMenuFlyoutItem
                {
                    Text = DeviceViewModel.OrientationLabels[i],
                    IsChecked = dev.OrientationMode == modeIdx
                };
                mi.Click += async (_, _) => await dev.ApplyTrayOrientationAsync(modeIdx);
                orientSub.Items.Add(mi);
            }
            flyout.Items.Add(orientSub);
        }

        flyout.Items.Add(new MenuFlyoutSeparator());

        var exitItem = new MenuFlyoutItem { Text = "退出", Icon = new SymbolIcon(Symbol.Cancel) };
        exitItem.Click += (_, _) => ExitApplication();
        flyout.Items.Add(exitItem);

        return flyout;
    }

    private void ExitApplication()
    {
        if (_exited) return;
        _exited = true;
        _forceExit = true;
        _shutdownSignal.Set();

        var win = _window;
        _window = null;
        try { win?.Close(); } catch { }

        if (_vm is not null)
        {
            _vm.PropertyChanged -= OnMainViewModelPropertyChanged;
            _vm.Shutdown();
        }
        _tray?.Dispose();
        _shutdownSignal.Dispose();
    }
}
