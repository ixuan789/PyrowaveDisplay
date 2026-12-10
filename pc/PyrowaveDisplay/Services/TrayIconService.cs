using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using Microsoft.UI.Dispatching;
using PyrowaveDisplay.Native;

namespace PyrowaveDisplay.Services;

internal sealed class TrayMenuEntry
{
    public bool IsSeparator { get; init; }
    public string Text { get; init; } = "";
    public bool IsEnabled { get; init; } = true;
    public bool IsChecked { get; init; }
    public Action? OnClick { get; init; }
    public IReadOnlyList<TrayMenuEntry>? Children { get; init; }

    public static TrayMenuEntry Separator() => new() { IsSeparator = true };

    public static TrayMenuEntry Item(string text, Action onClick, bool isEnabled = true, bool isChecked = false) =>
        new() { Text = text, OnClick = onClick, IsEnabled = isEnabled, IsChecked = isChecked };

    public static TrayMenuEntry SubMenu(string text, IReadOnlyList<TrayMenuEntry> children, bool isEnabled = true) =>
        new() { Text = text, Children = children, IsEnabled = isEnabled };
}

/// <summary>
/// Native Win32 Shell_NotifyIconW tray icon using Microsoft's documented TrackPopupMenuEx pattern
/// (hidden top-level WS_POPUP owner window + SetForegroundWindow + TrackPopupMenuEx + PostMessage WM_NULL).
/// Automatically handles multi-monitor work areas, taskbar edges, HiDPI scaling, keyboard dismissal,
/// Explorer TaskbarCreated recovery, and Windows 11 native light/dark menu theming.
/// </summary>
internal sealed unsafe class TrayIconService : IDisposable
{
    private const uint WM_TRAYICON = Win32Interop.WM_APP + 101;

    private readonly DispatcherQueue _dispatcher;
    private readonly Action _onRestore;
    private readonly Func<IReadOnlyList<TrayMenuEntry>> _buildMenu;
    private readonly Win32Interop.WndProcDelegate _wndProc;
    private readonly nint _hInstance;
    private readonly string _className;
    private readonly nint _ownerHwnd;
    private readonly uint _taskbarCreatedMsg;
    private readonly nint _hIcon;
    private readonly bool _ownsIcon;

    private string _lastTooltip = "PyrowaveDisplay";
    private bool _iconAdded;
    private bool _menuOpen;
    private bool _disposed;

    public TrayIconService(
        DispatcherQueue dispatcher,
        Action onRestore,
        Func<IReadOnlyList<TrayMenuEntry>> buildMenu,
        int initialThemeMode = 0)
    {
        _dispatcher = dispatcher;
        _onRestore = onRestore;
        _buildMenu = buildMenu;
        _wndProc = MessageWndProc;
        _hInstance = Win32Interop.GetModuleHandleW(null);
        _className = $"PyrowaveDisplay_TrayWnd_{Environment.ProcessId}_{Guid.NewGuid():N}";
        _taskbarCreatedMsg = Win32Interop.RegisterWindowMessageW("TaskbarCreated");

        Win32Interop.ApplyWin32MenuTheme(initialThemeMode);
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

        // Hidden top-level WS_POPUP / WS_EX_TOOLWINDOW owner (NOT HWND_MESSAGE):
        // required by Windows for reliable SetForegroundWindow + TrackPopupMenuEx dismissal
        // and for receiving TaskbarCreated broadcast messages.
        _ownerHwnd = Win32Interop.CreateWindowExW(
            (uint)Win32Interop.WS_EX_TOOLWINDOW,
            _className,
            "PyrowaveDisplayTray",
            Win32Interop.WS_POPUP,
            0, 0, 0, 0,
            0, 0, _hInstance, 0);

        AddTrayIcon();
    }

    public void UpdateTheme(int themeMode)
    {
        if (_disposed) return;
        Win32Interop.ApplyWin32MenuTheme(themeMode);
    }

    private void AddTrayIcon()
    {
        if (_ownerHwnd == 0 || _disposed) return;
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
            hWnd = _ownerHwnd,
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
                _dispatcher.TryEnqueue(() => ShowNativeContextMenu(pt.X, pt.Y));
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

    private void ShowNativeContextMenu(int screenX, int screenY)
    {
        if (_disposed || _menuOpen || _ownerHwnd == 0) return;
        _menuOpen = true;
        nint hMenu = 0;
        try
        {
            var entries = _buildMenu();
            hMenu = Win32Interop.CreatePopupMenu();
            if (hMenu == 0) return;

            var actions = new Dictionary<uint, Action>();
            uint nextCmdId = 1001;
            PopulateMenu(hMenu, entries, actions, ref nextCmdId);

            // Official Microsoft Shell_NotifyIcon / TrackPopupMenuEx pattern:
            // 1. Bring owner window to foreground so clicking outside dismisses the menu.
            Win32Interop.SetForegroundWindow(_ownerHwnd);

            uint alignFlag = Win32Interop.GetSystemMetrics(Win32Interop.SM_MENUDROPALIGNMENT) != 0
                ? Win32Interop.TPM_RIGHTALIGN
                : Win32Interop.TPM_LEFTALIGN;
            uint flags = Win32Interop.TPM_RIGHTBUTTON | Win32Interop.TPM_RETURNCMD | Win32Interop.TPM_NONOTIFY | alignFlag;

            // 2. Let Windows OS compute exact multi-monitor / taskbar-aware placement.
            uint chosenId = Win32Interop.TrackPopupMenuEx(hMenu, flags, screenX, screenY, _ownerHwnd, 0);

            // 3. Post WM_NULL to clear Windows shell focus state so the next right-click works cleanly.
            Win32Interop.PostMessageW(_ownerHwnd, Win32Interop.WM_NULL, 0, 0);

            if (chosenId != 0 && actions.TryGetValue(chosenId, out var handler))
            {
                handler();
            }
        }
        catch { }
        finally
        {
            if (hMenu != 0) Win32Interop.DestroyMenu(hMenu);
            _menuOpen = false;
        }
    }

    private static void PopulateMenu(
        nint hMenu,
        IReadOnlyList<TrayMenuEntry> entries,
        Dictionary<uint, Action> actions,
        ref uint nextCmdId)
    {
        foreach (var entry in entries)
        {
            if (entry.IsSeparator)
            {
                Win32Interop.AppendMenuW(hMenu, Win32Interop.MF_SEPARATOR, 0, null);
                continue;
            }

            if (entry.Children is not null)
            {
                nint hSub = Win32Interop.CreatePopupMenu();
                if (hSub == 0) continue;
                PopulateMenu(hSub, entry.Children, actions, ref nextCmdId);
                uint subFlags = Win32Interop.MF_POPUP | Win32Interop.MF_STRING;
                if (!entry.IsEnabled || entry.Children.Count == 0) subFlags |= Win32Interop.MF_GRAYED;
                Win32Interop.AppendMenuW(hMenu, subFlags, (nuint)hSub, entry.Text);
                continue;
            }

            uint id = nextCmdId++;
            uint itemFlags = Win32Interop.MF_STRING;
            if (!entry.IsEnabled) itemFlags |= Win32Interop.MF_GRAYED;
            if (entry.IsChecked) itemFlags |= Win32Interop.MF_CHECKED;
            Win32Interop.AppendMenuW(hMenu, itemFlags, id, entry.Text);
            if (entry.OnClick is not null)
            {
                actions[id] = entry.OnClick;
            }
        }
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        if (_iconAdded)
        {
            var nid = CreateNid("", 0);
            Win32Interop.Shell_NotifyIconW(Win32Interop.NIM_DELETE, &nid);
            _iconAdded = false;
        }
        if (_ownerHwnd != 0)
        {
            Win32Interop.DestroyWindow(_ownerHwnd);
            Win32Interop.UnregisterClassW(_className, _hInstance);
        }
        if (_ownsIcon && _hIcon != 0)
        {
            Win32Interop.DestroyIcon(_hIcon);
        }
    }
}
