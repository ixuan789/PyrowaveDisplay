using System;
using System.Runtime.InteropServices;
using Microsoft.UI.Dispatching;
using Microsoft.UI.Windowing;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Controls.Primitives;
using PyrowaveDisplay.Native;
using Windows.Foundation;
using Windows.Graphics;
using WinRT.Interop;

namespace PyrowaveDisplay.Services;

/// <summary>
/// Native Win32 Shell_NotifyIconW tray icon owned by a pure Win32 HWND_MESSAGE window
/// (so no hidden off-screen WinUI Window exists to interfere with MainWindow's DPI context).
/// Loads the real PyrowaveDisplay.ico once, handles Explorer TaskbarCreated recovery, and
/// shows the WinUI 3 MenuFlyout via an ephemeral transparent host Window at the cursor's live DPI.
/// </summary>
internal sealed unsafe class TrayIconService : IDisposable
{
    private const uint WM_TRAYICON = Win32Interop.WM_APP + 101;

    private readonly DispatcherQueue _dispatcher;
    private readonly Action _onRestore;
    private readonly Func<MenuFlyout> _buildMenu;
    private readonly Win32Interop.WndProcDelegate _wndProc;
    private readonly nint _hInstance;
    private readonly string _className;
    private readonly nint _messageHwnd;
    private readonly uint _taskbarCreatedMsg;
    private readonly nint _hIcon;
    private readonly bool _ownsIcon;

    private string _lastTooltip = "PyrowaveDisplay";
    private bool _iconAdded;
    private bool _disposed;
    private Window? _activeMenuHost;

    public TrayIconService(DispatcherQueue dispatcher, Action onRestore, Func<MenuFlyout> buildMenu)
    {
        _dispatcher = dispatcher;
        _onRestore = onRestore;
        _buildMenu = buildMenu;
        _wndProc = MessageWndProc;
        _hInstance = Win32Interop.GetModuleHandleW(null);
        _className = $"PyrowaveDisplay_TrayMsg_{Environment.ProcessId}_{Guid.NewGuid():N}";
        _taskbarCreatedMsg = Win32Interop.RegisterWindowMessageW("TaskbarCreated");

        (_hIcon, _ownsIcon) = Win32Interop.LoadTrayIconHandle();

        fixed (char* pClass = _className)
        {
            var wc = new Win32Interop.WNDCLASSEXW
            {
                cbSize = (uint)sizeof(Win32Interop.WNDCLASSEXW),
                lpfnWndProc = Marshal.GetFunctionPointerForDelegate(_wndProc),
                hInstance = _hInstance,
                lpszClassName = pClass
            };
            Win32Interop.RegisterClassExW(&wc);
        }

        _messageHwnd = Win32Interop.CreateWindowExW(
            0, _className, "PyrowaveDisplayTray", 0,
            0, 0, 0, 0,
            Win32Interop.HWND_MESSAGE, 0, _hInstance, 0);

        AddTrayIcon();
    }

    private void AddTrayIcon()
    {
        if (_messageHwnd == 0 || _disposed) return;
        var nid = CreateNid(_lastTooltip, Win32Interop.NIF_MESSAGE | Win32Interop.NIF_ICON | Win32Interop.NIF_TIP);
        _iconAdded = Win32Interop.Shell_NotifyIconW(Win32Interop.NIM_ADD, &nid);
    }

    public void UpdateTooltip(string tip)
    {
        _lastTooltip = tip.Length > 120 ? tip[..120] : tip;
        if (!_iconAdded || _disposed) return;
        var nid = CreateNid(_lastTooltip, Win32Interop.NIF_TIP);
        Win32Interop.Shell_NotifyIconW(Win32Interop.NIM_MODIFY, &nid);
    }

    private Win32Interop.NOTIFYICONDATAW CreateNid(string tip, uint flags)
    {
        var nid = new Win32Interop.NOTIFYICONDATAW
        {
            cbSize = (uint)sizeof(Win32Interop.NOTIFYICONDATAW),
            hWnd = _messageHwnd,
            uID = 1,
            uFlags = flags,
            uCallbackMessage = WM_TRAYICON,
            hIcon = _hIcon
        };
        Win32Interop.CopyToFixedChar(tip, nid.szTip, 128);
        return nid;
    }

    private nint MessageWndProc(nint hWnd, uint uMsg, nint wParam, nint lParam)
    {
        if (uMsg == WM_TRAYICON)
        {
            uint mouseMsg = (uint)(lParam & 0xFFFF);
            if (mouseMsg is Win32Interop.WM_LBUTTONUP or Win32Interop.WM_LBUTTONDBLCLK)
            {
                _dispatcher.TryEnqueue(() => _onRestore());
                return 0;
            }
            if (mouseMsg is Win32Interop.WM_RBUTTONUP or Win32Interop.WM_CONTEXTMENU)
            {
                Win32Interop.GetCursorPos(out var pt);
                _dispatcher.TryEnqueue(() => ShowWinUiContextMenu(pt.X, pt.Y));
                return 0;
            }
        }
        else if (_taskbarCreatedMsg != 0 && uMsg == _taskbarCreatedMsg)
        {
            // Explorer restarted; re-register the tray icon automatically.
            AddTrayIcon();
            return 0;
        }
        return Win32Interop.DefWindowProcW(hWnd, uMsg, wParam, lParam);
    }

    private void CloseActiveMenuHost()
    {
        var old = _activeMenuHost;
        _activeMenuHost = null;
        if (old is not null)
        {
            try { old.Close(); } catch { }
        }
    }

    private void ShowWinUiContextMenu(int screenX, int screenY)
    {
        if (_disposed) return;
        try
        {
            CloseActiveMenuHost();

            double scale = 1.0;
            var hMon = Win32Interop.MonitorFromPoint(
                new Win32Interop.POINT { X = screenX, Y = screenY },
                Win32Interop.MONITOR_DEFAULTTONEAREST);
            if (hMon != 0 &&
                Win32Interop.GetDpiForMonitor(hMon, Win32Interop.MDT_EFFECTIVE_DPI, out uint dpiX, out _) == 0 &&
                dpiX > 0)
            {
                scale = dpiX / 96.0;
            }

            int estMenuWidthPx = (int)Math.Ceiling(220 * scale);
            var area = DisplayArea.GetFromPoint(new PointInt32(screenX, screenY), DisplayAreaFallback.Primary);
            int anchorX = screenX;
            int anchorY = screenY;
            if (area is not null)
            {
                int maxX = area.WorkArea.X + Math.Max(0, area.WorkArea.Width - estMenuWidthPx);
                anchorX = Math.Clamp(screenX, area.WorkArea.X, maxX);
                anchorY = Math.Clamp(screenY, area.WorkArea.Y, area.WorkArea.Y + area.WorkArea.Height);
            }

            var root = new Grid { Width = 1, Height = 1, Background = null };
            var host = new Window { Content = root };
            _activeMenuHost = host;

            if (host.AppWindow.Presenter is OverlappedPresenter p)
            {
                p.SetBorderAndTitleBar(false, false);
                p.IsResizable = false;
                p.IsMaximizable = false;
                p.IsMinimizable = false;
                p.IsAlwaysOnTop = true;
            }
            host.AppWindow.IsShownInSwitchers = false;

            var hostHwnd = WindowNative.GetWindowHandle(host);
            var ex = Win32Interop.GetWindowLongPtr(hostHwnd, Win32Interop.GWL_EXSTYLE);
            Win32Interop.SetWindowLongPtr(hostHwnd, Win32Interop.GWL_EXSTYLE, ex | Win32Interop.WS_EX_TOOLWINDOW | Win32Interop.WS_EX_LAYERED);
            Win32Interop.SetLayeredWindowAttributes(hostHwnd, 0, 0, Win32Interop.LWA_ALPHA);
            int corner = Win32Interop.DWMWCP_DONOTROUND;
            Win32Interop.DwmSetWindowAttribute(hostHwnd, Win32Interop.DWMWA_WINDOW_CORNER_PREFERENCE, ref corner, sizeof(int));

            // Position the 1x1 invisible anchor directly on the cursor's monitor before activating,
            // so XamlRoot initializes at that monitor's live DPI.
            Win32Interop.SetWindowPos(hostHwnd, Win32Interop.HWND_TOPMOST, anchorX, anchorY, 1, 1, Win32Interop.SWP_SHOWWINDOW);

            bool shown = false;
            root.Loaded += (_, _) =>
            {
                if (shown || _disposed || !ReferenceEquals(_activeMenuHost, host) || root.XamlRoot is null)
                    return;
                shown = true;

                Win32Interop.SetWindowPos(hostHwnd, Win32Interop.HWND_TOPMOST, anchorX, anchorY, 1, 1, Win32Interop.SWP_SHOWWINDOW);
                Win32Interop.SetForegroundWindow(hostHwnd);

                var flyout = _buildMenu();
                flyout.Closed += (_, _) =>
                {
                    if (ReferenceEquals(_activeMenuHost, host))
                    {
                        _activeMenuHost = null;
                    }
                    try { host.Close(); } catch { }
                };
                flyout.ShowAt(root, new FlyoutShowOptions
                {
                    Position = new Point(0, 0),
                    Placement = FlyoutPlacementMode.TopEdgeAlignedLeft
                });
            };

            host.Activate();
        }
        catch
        {
            CloseActiveMenuHost();
        }
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        CloseActiveMenuHost();
        if (_iconAdded)
        {
            var nid = CreateNid("", 0);
            Win32Interop.Shell_NotifyIconW(Win32Interop.NIM_DELETE, &nid);
            _iconAdded = false;
        }
        if (_messageHwnd != 0)
        {
            Win32Interop.DestroyWindow(_messageHwnd);
            Win32Interop.UnregisterClassW(_className, _hInstance);
        }
        if (_ownsIcon && _hIcon != 0)
        {
            Win32Interop.DestroyIcon(_hIcon);
        }
    }
}
