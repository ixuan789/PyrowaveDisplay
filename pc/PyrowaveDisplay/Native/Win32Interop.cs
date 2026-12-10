using System;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;

namespace PyrowaveDisplay.Native;

/// <summary>
/// Consolidated Win32 P/Invoke declarations and native helpers (JobObject, Windowing, DPI, Tray, Icon).
/// Eliminates duplicated P/Invoke definitions across views and services.
/// </summary>
internal static unsafe class Win32Interop
{
    public const int SM_CMONITORS = 80;
    public const int SW_RESTORE = 9;
    public const uint WM_GETMINMAXINFO = 0x0024;
    public const uint WM_DPICHANGED = 0x02E0;
    public const uint WM_APP = 0x8000;
    public const uint WM_LBUTTONUP = 0x0202;
    public const uint WM_LBUTTONDBLCLK = 0x0203;
    public const uint WM_RBUTTONUP = 0x0205;
    public const uint WM_CONTEXTMENU = 0x007B;

    public const uint NIM_ADD = 0x00000000;
    public const uint NIM_MODIFY = 0x00000001;
    public const uint NIM_DELETE = 0x00000002;
    public const uint NIF_MESSAGE = 0x00000001;
    public const uint NIF_ICON = 0x00000002;
    public const uint NIF_TIP = 0x00000004;

    public const int GWL_EXSTYLE = -20;
    public const nint WS_EX_TOOLWINDOW = 0x00000080;
    public const nint WS_EX_LAYERED = 0x00080000;
    public const uint LWA_ALPHA = 0x00000002;
    public const int DWMWA_WINDOW_CORNER_PREFERENCE = 33;
    public const int DWMWCP_DONOTROUND = 1;
    public const uint SWP_NOZORDER = 0x0004;
    public const uint SWP_NOACTIVATE = 0x0010;
    public const uint SWP_SHOWWINDOW = 0x0040;
    public static readonly nint HWND_TOPMOST = -1;
    public static readonly nint HWND_MESSAGE = -3;

    public const uint IDI_APPLICATION = 32512;
    public const uint IMAGE_ICON = 1;
    public const uint LR_LOADFROMFILE = 0x00000010;
    public const uint LR_DEFAULTSIZE = 0x00000040;
    public const uint LR_SHARED = 0x00008000;

    public const uint MONITOR_DEFAULTTONEAREST = 2;
    public const int MDT_EFFECTIVE_DPI = 0;

    private const int JobObjectExtendedLimitInformation = 9;
    private const uint JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x00002000;

    private const uint TOKEN_QUERY = 0x0008;
    private const int TokenElevation = 20;

    private const uint DIGCF_PRESENT = 0x00000002;
    private const uint SPDRP_HARDWAREID = 0x00000001;
    private const uint DN_STARTED = 0x00000008;
    private const int ERROR_SEM_TIMEOUT = 121;
    private const int ERROR_PIPE_BUSY = 231;

    private const uint SIID_SHIELD = 77;
    private const uint SHGSI_ICON = 0x000000100;
    private const uint SHGSI_SMALLICON = 0x000000001;
    private const uint BI_RGB = 0;
    private const uint DIB_RGB_COLORS = 0;

    public static readonly Guid GuidDevClassMedia = new("4d36e96c-e325-11ce-bfc1-08002be10318");
    public static readonly Guid GuidDevClassHidClass = new("745a17a0-74d3-11d0-b6fe-00a0c90f57da");

    [StructLayout(LayoutKind.Sequential)]
    public struct POINT
    {
        public int X;
        public int Y;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct RECT
    {
        public int Left;
        public int Top;
        public int Right;
        public int Bottom;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct MINMAXINFO
    {
        public POINT ptReserved;
        public POINT ptMaxSize;
        public POINT ptMaxPosition;
        public POINT ptMinTrackSize;
        public POINT ptMaxTrackSize;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct NOTIFYICONDATAW
    {
        public uint cbSize;
        public nint hWnd;
        public uint uID;
        public uint uFlags;
        public uint uCallbackMessage;
        public nint hIcon;
        public fixed char szTip[128];
        public uint dwState;
        public uint dwStateMask;
        public fixed char szInfo[256];
        public uint uTimeoutOrVersion;
        public fixed char szInfoTitle[64];
        public uint dwInfoFlags;
        public Guid guidItem;
        public nint hBalloonIcon;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct WNDCLASSEXW
    {
        public uint cbSize;
        public uint style;
        public nint lpfnWndProc;
        public int cbClsExtra;
        public int cbWndExtra;
        public nint hInstance;
        public nint hIcon;
        public nint hCursor;
        public nint hbrBackground;
        public char* lpszMenuName;
        public char* lpszClassName;
        public nint hIconSm;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct JOBOBJECT_BASIC_LIMIT_INFORMATION
    {
        public long PerProcessUserTimeLimit;
        public long PerJobUserTimeLimit;
        public uint LimitFlags;
        public nuint MinimumWorkingSetSize;
        public nuint MaximumWorkingSetSize;
        public uint ActiveProcessLimit;
        public nuint Affinity;
        public uint PriorityClass;
        public uint SchedulingClass;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct IO_COUNTERS
    {
        public ulong ReadOperationCount;
        public ulong WriteOperationCount;
        public ulong OtherOperationCount;
        public ulong ReadTransferCount;
        public ulong WriteTransferCount;
        public ulong OtherTransferCount;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct JOBOBJECT_EXTENDED_LIMIT_INFORMATION
    {
        public JOBOBJECT_BASIC_LIMIT_INFORMATION BasicLimitInformation;
        public IO_COUNTERS IoInfo;
        public nuint ProcessMemoryLimit;
        public nuint JobMemoryLimit;
        public nuint PeakProcessMemoryUsed;
        public nuint PeakJobMemoryUsed;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct SP_DEVINFO_DATA
    {
        public uint cbSize;
        public Guid ClassGuid;
        public uint DevInst;
        public nuint Reserved;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct SHSTOCKICONINFO
    {
        public uint cbSize;
        public nint hIcon;
        public int iSysImageIndex;
        public int iIcon;
        public fixed char szPath[260];
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct ICONINFO
    {
        public int fIcon;
        public uint xHotspot;
        public uint yHotspot;
        public nint hbmMask;
        public nint hbmColor;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct BITMAP
    {
        public int bmType;
        public int bmWidth;
        public int bmHeight;
        public int bmWidthBytes;
        public ushort bmPlanes;
        public ushort bmBitsPixel;
        public nint bmBits;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct BITMAPINFOHEADER
    {
        public uint biSize;
        public int biWidth;
        public int biHeight;
        public ushort biPlanes;
        public ushort biBitCount;
        public uint biCompression;
        public uint biSizeImage;
        public int biXPelsPerMeter;
        public int biYPelsPerMeter;
        public uint biClrUsed;
        public uint biClrImportant;
    }

    [UnmanagedFunctionPointer(CallingConvention.StdCall)]
    public delegate nint WndProcDelegate(nint hWnd, uint uMsg, nint wParam, nint lParam);

    [UnmanagedFunctionPointer(CallingConvention.StdCall)]
    public delegate nint SubclassProcDelegate(nint hWnd, uint uMsg, nint wParam, nint lParam, nuint uIdSubclass, nuint dwRefData);

    // kernel32
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    public static extern nint GetModuleHandleW(string? lpModuleName);

    [DllImport("kernel32.dll")]
    private static extern nint GetCurrentProcess();

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool CloseHandle(nint hObject);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool WaitNamedPipeW(string lpNamedPipeName, uint nTimeOut);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern nint CreateJobObjectW(nint lpJobAttributes, string? lpName);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool SetInformationJobObject(nint hJob, int infoType, JOBOBJECT_EXTENDED_LIMIT_INFORMATION* lpJobObjectInfo, uint cbJobObjectInfoLength);

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool AssignProcessToJobObject(nint hJob, nint hProcess);

    // advapi32
    [DllImport("advapi32.dll", SetLastError = true)]
    private static extern bool OpenProcessToken(nint processHandle, uint desiredAccess, out nint tokenHandle);

    [DllImport("advapi32.dll", SetLastError = true)]
    private static extern bool GetTokenInformation(nint tokenHandle, int tokenInformationClass, void* tokenInformation, uint tokenInformationLength, out uint returnLength);

    // setupapi / cfgmgr32
    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern nint SetupDiGetClassDevsW(Guid* classGuid, string? enumerator, nint hwndParent, uint flags);

    [DllImport("setupapi.dll", SetLastError = true)]
    private static extern bool SetupDiEnumDeviceInfo(nint deviceInfoSet, uint memberIndex, ref SP_DEVINFO_DATA deviceInfoData);

    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool SetupDiGetDeviceRegistryPropertyW(
        nint deviceInfoSet, ref SP_DEVINFO_DATA deviceInfoData, uint property,
        out uint propertyRegDataType, byte* propertyBuffer, uint propertyBufferSize, out uint requiredSize);

    [DllImport("setupapi.dll", SetLastError = true)]
    private static extern bool SetupDiDestroyDeviceInfoList(nint deviceInfoSet);

    [DllImport("cfgmgr32.dll")]
    private static extern uint CM_Get_DevNode_Status(out uint pulStatus, out uint pulProblemNumber, uint dnDevInst, uint ulFlags);

    // gdi32 / icon extraction
    [DllImport("user32.dll", SetLastError = true)]
    private static extern bool GetIconInfo(nint hIcon, out ICONINFO piconinfo);

    [DllImport("gdi32.dll", SetLastError = true)]
    private static extern int GetObjectW(nint h, int c, void* pv);

    [DllImport("gdi32.dll", SetLastError = true)]
    private static extern nint CreateCompatibleDC(nint hdc);

    [DllImport("gdi32.dll", SetLastError = true)]
    private static extern bool DeleteDC(nint hdc);

    [DllImport("gdi32.dll", SetLastError = true)]
    private static extern bool DeleteObject(nint ho);

    [DllImport("gdi32.dll", SetLastError = true)]
    private static extern int GetDIBits(nint hdc, nint hbm, uint start, uint cLines, void* lpvBits, BITMAPINFOHEADER* lpbmi, uint usage);

    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    private static extern int SHGetStockIconInfo(uint siid, uint uFlags, ref SHSTOCKICONINFO psii);

    // user32
    [DllImport("user32.dll")]
    public static extern int GetSystemMetrics(int nIndex);

    [DllImport("user32.dll")]
    public static extern uint GetDpiForWindow(nint hwnd);

    [DllImport("user32.dll")]
    public static extern bool SetForegroundWindow(nint hWnd);

    [DllImport("user32.dll")]
    public static extern bool ShowWindow(nint hWnd, int nCmdShow);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern bool SetWindowPos(nint hWnd, nint hWndInsertAfter, int X, int Y, int cx, int cy, uint uFlags);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern ushort RegisterClassExW(WNDCLASSEXW* lpwcx);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern bool UnregisterClassW(string lpClassName, nint hInstance);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern nint CreateWindowExW(
        uint dwExStyle, string lpClassName, string lpWindowName, uint dwStyle,
        int x, int y, int nWidth, int nHeight,
        nint hWndParent, nint hMenu, nint hInstance, nint lpParam);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern bool DestroyWindow(nint hWnd);

    [DllImport("user32.dll")]
    public static extern nint DefWindowProcW(nint hWnd, uint uMsg, nint wParam, nint lParam);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern uint RegisterWindowMessageW(string lpString);

    [DllImport("user32.dll")]
    public static extern nint LoadIconW(nint hInstance, nint lpIconName);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern nint LoadImageW(nint hInst, string name, uint type, int cx, int cy, uint fuLoad);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern bool DestroyIcon(nint hIcon);

    [DllImport("user32.dll")]
    public static extern bool GetCursorPos(out POINT lpPoint);

    [DllImport("user32.dll")]
    public static extern nint MonitorFromPoint(POINT pt, uint dwFlags);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern bool SetLayeredWindowAttributes(nint hwnd, uint crKey, byte bAlpha, uint dwFlags);

    [DllImport("user32.dll", EntryPoint = "GetWindowLongPtrW")]
    public static extern nint GetWindowLongPtr(nint hWnd, int nIndex);

    [DllImport("user32.dll", EntryPoint = "SetWindowLongPtrW")]
    public static extern nint SetWindowLongPtr(nint hWnd, int nIndex, nint dwNewLong);

    // shell32 / shcore / dwmapi / comctl32
    [DllImport("shell32.dll", CharSet = CharSet.Unicode)]
    public static extern bool Shell_NotifyIconW(uint dwMessage, NOTIFYICONDATAW* lpData);

    [DllImport("shcore.dll")]
    public static extern int GetDpiForMonitor(nint hmonitor, int dpiType, out uint dpiX, out uint dpiY);

    [DllImport("dwmapi.dll")]
    public static extern int DwmSetWindowAttribute(nint hwnd, int dwAttribute, ref int pvAttribute, int cbAttribute);

    [DllImport("comctl32.dll", SetLastError = true)]
    public static extern bool SetWindowSubclass(nint hWnd, SubclassProcDelegate pfnSubclass, nuint uIdSubclass, nuint dwRefData);

    [DllImport("comctl32.dll", SetLastError = true)]
    public static extern bool RemoveWindowSubclass(nint hWnd, SubclassProcDelegate pfnSubclass, nuint uIdSubclass);

    [DllImport("comctl32.dll")]
    public static extern nint DefSubclassProc(nint hWnd, uint uMsg, nint wParam, nint lParam);

    // ---- Shared JobObject for short-lived helper subprocesses (adb / schtasks) ----

    private static readonly nint s_jobHandle = CreateKillOnCloseJob();

    private static nint CreateKillOnCloseJob()
    {
        nint hJob = CreateJobObjectW(0, null);
        if (hJob == 0) return 0;
        var info = new JOBOBJECT_EXTENDED_LIMIT_INFORMATION();
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(hJob, JobObjectExtendedLimitInformation, &info, (uint)sizeof(JOBOBJECT_EXTENDED_LIMIT_INFORMATION));
        return hJob;
    }

    public static void AttachChildProcess(Process proc)
    {
        if (s_jobHandle == 0) return;
        try { AssignProcessToJobObject(s_jobHandle, proc.Handle); } catch { }
    }

    // ---- App Icon resolution helper ----

    public static string? FindAppIconPath()
    {
        var p1 = Path.Combine(AppContext.BaseDirectory, "Assets", "PyrowaveDisplay.ico");
        if (File.Exists(p1)) return p1;
        var p2 = Path.Combine(AppContext.BaseDirectory, "PyrowaveDisplay.ico");
        if (File.Exists(p2)) return p2;
        return null;
    }

    /// <summary>
    /// Loads a tray HICON from Assets/PyrowaveDisplay.ico (preferred) or embedded exe resource.
    /// Returns (hIcon, ownsHandle) so the caller destroys only owned handles.
    /// </summary>
    public static (nint Handle, bool OwnsHandle) LoadTrayIconHandle()
    {
        var icoPath = FindAppIconPath();
        if (!string.IsNullOrEmpty(icoPath))
        {
            nint h = LoadImageW(0, icoPath, IMAGE_ICON, 32, 32, LR_LOADFROMFILE);
            if (h != 0) return (h, true);
        }

        // Fallback to embedded ApplicationIcon resource (#32512 / first icon in exe)
        nint hMod = GetModuleHandleW(null);
        if (hMod != 0)
        {
            nint hRes = LoadIconW(hMod, (nint)32512);
            if (hRes != 0) return (hRes, false);
        }

        return (LoadIconW(0, (nint)IDI_APPLICATION), false);
    }

    public static void CopyToFixedChar(string text, char* dest, int capacity)
    {
        if (dest is null || capacity <= 0) return;
        int len = Math.Min(text.Length, capacity - 1);
        for (int i = 0; i < len; i++) dest[i] = text[i];
        dest[len] = '\0';
    }

    // ---- UAC / Privilege helpers ----

    public static bool IsProcessElevated()
    {
        nint hToken = 0;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, out hToken) || hToken == 0)
            return false;
        try
        {
            uint elevated = 0;
            if (GetTokenInformation(hToken, TokenElevation, &elevated, sizeof(uint), out _))
                return elevated != 0;
            return false;
        }
        finally
        {
            CloseHandle(hToken);
        }
    }

    // ---- PnP / Named Pipe driver probing helpers ----

    public static bool IsNamedPipeAvailable(string pipeName)
    {
        if (WaitNamedPipeW(pipeName, 0)) return true;
        int err = Marshal.GetLastWin32Error();
        return err == ERROR_SEM_TIMEOUT || err == ERROR_PIPE_BUSY;
    }

    public static (bool Present, bool Started, uint ProblemCode) ProbePnpDriverByHardwareId(Guid classGuid, string targetHardwareId)
    {
        Guid g = classGuid;
        nint hDevInfo = SetupDiGetClassDevsW(&g, null, 0, DIGCF_PRESENT);
        if (hDevInfo == 0 || hDevInfo == -1) return (false, false, 0);

        bool foundPresent = false;
        uint lastProblem = 0;
        try
        {
            var devInfo = new SP_DEVINFO_DATA { cbSize = (uint)sizeof(SP_DEVINFO_DATA) };
            byte[] buf = new byte[2048];
            for (uint i = 0; SetupDiEnumDeviceInfo(hDevInfo, i, ref devInfo); i++)
            {
                uint regType = 0;
                uint reqSize = 0;
                bool ok;
                fixed (byte* pBuf = buf)
                {
                    ok = SetupDiGetDeviceRegistryPropertyW(
                        hDevInfo, ref devInfo, SPDRP_HARDWAREID,
                        out regType, pBuf, (uint)buf.Length, out reqSize);
                }
                if (!ok || reqSize < 2) continue;

                string raw = System.Text.Encoding.Unicode.GetString(buf, 0, (int)Math.Min(reqSize, (uint)buf.Length));
                bool matched = false;
                foreach (var entry in raw.Split('\0', StringSplitOptions.RemoveEmptyEntries))
                {
                    if (string.Equals(entry.Trim(), targetHardwareId, StringComparison.OrdinalIgnoreCase))
                    {
                        matched = true;
                        break;
                    }
                }
                if (!matched) continue;

                foundPresent = true;
                if (CM_Get_DevNode_Status(out uint status, out uint problem, devInfo.DevInst, 0) == 0)
                {
                    lastProblem = problem;
                    if ((status & DN_STARTED) != 0 && problem == 0)
                    {
                        return (true, true, 0);
                    }
                }
            }
        }
        finally
        {
            SetupDiDestroyDeviceInfoList(hDevInfo);
        }

        return (foundPresent, false, lastProblem);
    }

    // ---- Native Windows UAC Shield Icon (BGRA premultiplied for WinUI 3 WriteableBitmap) ----

    public static bool TryLoadUacShieldBgra(out int width, out int height, out byte[] bgraPixels)
    {
        width = 0;
        height = 0;
        bgraPixels = Array.Empty<byte>();

        var sii = new SHSTOCKICONINFO { cbSize = (uint)sizeof(SHSTOCKICONINFO) };
        if (SHGetStockIconInfo(SIID_SHIELD, SHGSI_ICON | SHGSI_SMALLICON, ref sii) != 0 || sii.hIcon == 0)
            return false;

        nint hIcon = sii.hIcon;
        nint hbmColor = 0;
        nint hbmMask = 0;
        nint hdc = 0;
        try
        {
            if (!GetIconInfo(hIcon, out var iconInfo)) return false;
            hbmColor = iconInfo.hbmColor;
            hbmMask = iconInfo.hbmMask;
            if (hbmColor == 0) return false;

            BITMAP bm = default;
            if (GetObjectW(hbmColor, sizeof(BITMAP), &bm) == 0 || bm.bmWidth <= 0 || bm.bmHeight <= 0)
                return false;

            int w = bm.bmWidth;
            int h = bm.bmHeight;
            var pixels = new byte[w * h * 4];

            var bmi = new BITMAPINFOHEADER
            {
                biSize = (uint)sizeof(BITMAPINFOHEADER),
                biWidth = w,
                biHeight = -h, // top-down DIB
                biPlanes = 1,
                biBitCount = 32,
                biCompression = BI_RGB
            };

            hdc = CreateCompatibleDC(0);
            if (hdc == 0) return false;

            fixed (byte* pPixels = pixels)
            {
                if (GetDIBits(hdc, hbmColor, 0, (uint)h, pPixels, &bmi, DIB_RGB_COLORS) == 0)
                    return false;
            }

            bool hasAlpha = false;
            for (int i = 3; i < pixels.Length; i += 4)
            {
                if (pixels[i] != 0) { hasAlpha = true; break; }
            }
            if (!hasAlpha) return false;

            // WinUI WriteableBitmap expects premultiplied BGRA8
            for (int i = 0; i < pixels.Length; i += 4)
            {
                byte a = pixels[i + 3];
                if (a < 255)
                {
                    pixels[i + 0] = (byte)((pixels[i + 0] * a + 127) / 255);
                    pixels[i + 1] = (byte)((pixels[i + 1] * a + 127) / 255);
                    pixels[i + 2] = (byte)((pixels[i + 2] * a + 127) / 255);
                }
            }

            width = w;
            height = h;
            bgraPixels = pixels;
            return true;
        }
        finally
        {
            if (hdc != 0) DeleteDC(hdc);
            if (hbmColor != 0) DeleteObject(hbmColor);
            if (hbmMask != 0) DeleteObject(hbmMask);
            DestroyIcon(hIcon);
        }
    }
}
