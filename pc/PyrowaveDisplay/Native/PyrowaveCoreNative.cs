using System;
using System.IO;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;

namespace PyrowaveDisplay.Native;

internal enum PwErrorCode : int
{
    Ok = 0,
    InvalidArg = -1,
    AbiMismatch = -2,
    AlreadyRunning = -3,
    NotRunning = -4,
    NotConnected = -5,
    Cancelled = -6,
    Internal = -7
}

internal enum PwSessionState : int
{
    Idle = 0,
    Starting = 1,
    Connecting = 2,
    Streaming = 3,
    Reconnecting = 4,
    Stopping = 5,
    Stopped = 6,
    Error = 7
}

internal enum PwLogLevel : int
{
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3
}

internal enum PwVddBackend : int
{
    Auto = 0,
    Sunshine = 1,
    SudoVda = 2
}

/// <summary>
/// Byte-for-byte NativeAOT-safe C ABI bindings for pyrowave_core.dll (pc/src/pw_core.h).
/// All structs are strictly blittable with LayoutKind.Sequential and uint struct_size.
/// </summary>
internal static unsafe class PyrowaveCoreNative
{
    public const string DllName = "pyrowave_core.dll";
    public const uint ExpectedAbiVersion = 3;

    // ---- 1. Host capability probing ----

    [StructLayout(LayoutKind.Sequential)]
    public struct PwDisplayInfo
    {
        public uint StructSize;
        public int Index;
        public int Width;
        public int Height;
        public int Left;
        public int Top;
        public byte IsPrimary;
        public byte HdrActive;
        private byte _pad0;
        private byte _pad1;
        public fixed byte OutputNameUtf8[64];
        public fixed byte AdapterNameUtf8[128];
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct PwAudioDeviceInfo
    {
        public uint StructSize;
        public byte IsDefault;
        private byte _pad0;
        private byte _pad1;
        private byte _pad2;
        public fixed byte IdUtf8[128];
        public fixed byte NameUtf8[256];
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct PwGpuAdapterInfo
    {
        public uint StructSize;
        public int Index;
        public uint LuidLow;
        public int LuidHigh;
        public uint VendorId;
        public uint DeviceId;
        public ulong DedicatedVramBytes;
        public uint OutputCount;
        public byte HasPrimaryDisplay;
        private byte _pad0;
        private byte _pad1;
        private byte _pad2;
        public fixed byte NameUtf8[128];
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct PwVddStatus
    {
        public uint StructSize;
        public byte SunshinePresent;
        public byte SunshineOpenable;
        public byte SudoVdaPresent;
        public byte SudoVdaOpenable;
        public uint SunshineError;
        public uint SudoVdaError;
    }

    // ---- 2. Session config, telemetry, and callbacks ----

    [StructLayout(LayoutKind.Sequential)]
    public struct PwTelemetry
    {
        public uint StructSize;
        public uint OutWidth;
        public uint OutHeight;
        public byte IsHdr;
        public byte IsGpuInterop;
        public byte ExclusiveMode;
        private byte _pad;
        public double EncMs;
        public double LinkMs;
        public double DecMs;
        public double TotalMs;
        public double Fps;
        public double Mbps;
        public double EncLoad;
        public double DecLoad;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct PwSessionCallbacks
    {
        public uint StructSize;
        private uint _pad;
        public delegate* unmanaged[Cdecl]<PwTelemetry*, nint, void> OnTelemetry;
        public delegate* unmanaged[Cdecl]<int, int, byte*, nint, void> OnStateChanged;
        public delegate* unmanaged[Cdecl]<int, byte*, nint, void> OnLog;
        public nint UserData;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct PwSessionConfig
    {
        public uint StructSize;
        private uint _pad0;
        public byte* SerialUtf8;
        public byte* AdbExeUtf8;
        public byte* PwInputGrabUtf8;
        public byte* DeviceNameUtf8;
        public byte* DeviceGuidUtf8;
        public byte* AudioDeviceUtf8;
        public byte* HostUtf8;

        public ushort Port;
        public ushort HdrMaxNits;
        public int DisplayIndex;
        public int Width;
        public int Height;
        public int Fps;
        public int FrameKb;
        public uint PhysWidthMm;
        public uint PhysHeightMm;
        public int VddBackend;
        public int HdrMode;
        public int MaxInFlight;
        private uint _padRate;
        public double BitrateMbps;

        public byte Chroma444;
        public byte UseVirtual;
        public byte Portrait;
        public byte NativeRes;
        public byte UseAdb;
        public byte LaunchApp;
        public byte ForceCpuUpload;
        public byte DrawCursor;
        public byte ForceLinear;
        public byte TestPattern;
        public byte EnableAudio;
        public byte Orientation;
        public byte InputMask;
        public byte ColorGamut;
        public byte GammaMode;
        public byte HasGpuLuid;
        public uint GpuLuidLow;
        public int GpuLuidHigh;
        public ushort AudioBufferMs;
        private ushort _padAudio;
        private uint _padEnd;
    }

    // ---- 3. Benchmarks ----

    [StructLayout(LayoutKind.Sequential)]
    public struct PwBenchEncodeConfig
    {
        public uint StructSize;
        public int DisplayIndex;
        public int HdrMode;
        public byte ForceCpuUpload;
        public byte ForceLinear;
        public byte HasGpuLuid;
        private byte _pad0;
        public uint GpuLuidLow;
        public int GpuLuidHigh;
        public ushort AudioBufferMs;
        private ushort _padAudio;
        private uint _padEnd;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct PwBenchTierResult
    {
        public uint StructSize;
        public int Width;
        public int Height;
        public int Fps;
        public byte Chroma444;
        public byte Passed;
        private byte _pad0;
        private byte _pad1;
        private uint _padAlign;
        public double AvgMs;
        public double BudgetMs;
        public double EqMpix;
        public fixed byte IdUtf8[32];
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct PwBenchDecodeConfig
    {
        public uint StructSize;
        private uint _pad0;
        public byte* SerialUtf8;
        public byte* AdbExeUtf8;
        public byte* HostUtf8;
        public ushort ControlPort;
        public ushort DurationMs;
        public int DisplayIndex;
        public int Width;
        public int Height;
        public int Fps;
        public int HdrMode;
        public byte Chroma444;
        public byte UseAdb;
        public byte ForceCpuUpload;
        public byte ForceLinear;
        public byte HasGpuLuid;
        private byte _pad1;
        private byte _pad2;
        private byte _pad3;
        public uint GpuLuidLow;
        public int GpuLuidHigh;
        public ushort AudioBufferMs;
        private ushort _padAudio;
        private uint _padEnd;
    }

    [StructLayout(LayoutKind.Sequential)]
    public struct PwBenchDecodeResult
    {
        public uint StructSize;
        public uint FramesDecoded;
        public uint ElapsedMs;
        public byte Ok;
        public byte Passed;
        private byte _pad0;
        private byte _pad1;
        public double AvgMs;
        public double P95Ms;
        public double BudgetMs;
        public double EqMpix;
        public fixed byte ErrorUtf8[256];
    }

    // ---- Native entry points ----

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern uint pw_core_abi_version();

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_probe_displays(
        delegate* unmanaged[Cdecl]<PwDisplayInfo*, nint, void> cb,
        nint userData);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_probe_audio_devices(
        delegate* unmanaged[Cdecl]<PwAudioDeviceInfo*, nint, void> cb,
        nint userData);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_probe_gpu_adapters(
        delegate* unmanaged[Cdecl]<PwGpuAdapterInfo*, nint, void> cb,
        nint userData);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_probe_vdd_status(PwVddStatus* outStatus);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern nint pw_session_create(PwSessionConfig* cfg, PwSessionCallbacks* cbs);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_session_start(nint session);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_session_stop(nint session);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern void pw_session_destroy(nint session);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_session_get_state(nint session);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_session_set_orientation(nint session, byte orientation);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_session_set_input_mask(nint session, byte inputMask);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_session_set_color_config(nint session, byte colorGamut, byte gammaMode, ushort hdrMaxNits);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_session_set_audio_buffer_ms(nint session, ushort bufferMs);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_bench_encode(
        PwBenchEncodeConfig* cfg,
        delegate* unmanaged[Cdecl]<PwBenchTierResult*, nint, void> onTier,
        int* cancelFlag,
        nint userData,
        double* outMaxEqMpix);

    [DllImport(DllName, CallingConvention = CallingConvention.Cdecl)]
    public static extern int pw_bench_decode(
        PwBenchDecodeConfig* cfg,
        int* cancelFlag,
        PwBenchDecodeResult* outResult);

    // ---- UTF-8 marshaling helpers (zero reflection) ----

    public static string ReadFixedUtf8(byte* buf, int maxLen)
    {
        if (buf is null || maxLen <= 0) return "";
        int len = 0;
        while (len < maxLen && buf[len] != 0) len++;
        return len == 0 ? "" : Encoding.UTF8.GetString(buf, len);
    }

    public static string ReadNullTerminatedUtf8(byte* ptr)
    {
        if (ptr is null) return "";
        int len = 0;
        while (ptr[len] != 0) len++;
        return len == 0 ? "" : Encoding.UTF8.GetString(ptr, len);
    }

    public static byte[]? ToNullTerminatedUtf8(string? s)
    {
        if (string.IsNullOrEmpty(s)) return null;
        int byteCount = Encoding.UTF8.GetByteCount(s);
        var buf = new byte[byteCount + 1];
        Encoding.UTF8.GetBytes(s, buf);
        buf[byteCount] = 0;
        return buf;
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern nint LoadLibraryExW(string lpLibFileName, nint hFile, uint dwFlags);

    private const uint LOAD_WITH_ALTERED_SEARCH_PATH = 0x00000008;
    private static bool _preloaded;

    public static bool TryCheckDllLoaded(out string errorMessage)
    {
        string fullPath = Path.Combine(AppContext.BaseDirectory, DllName);
        if (!_preloaded && File.Exists(fullPath))
        {
            nint h = LoadLibraryExW(fullPath, 0, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (h != 0)
            {
                _preloaded = true;
            }
            else
            {
                int win32Err = Marshal.GetLastWin32Error();
                string hint = win32Err switch
                {
                    126 => "缺少系统依赖 DLL（如 Vulkan/VC++ 运行库）或被安全软件拦截",
                    127 => "系统依赖 DLL 版本过旧（缺少入口点）",
                    193 => "DLL 架构不匹配（需要 x64 版本）",
                    5 => "权限不足或被安全软件阻止访问",
                    _ => "请检查文件完整性或安全软件拦截记录"
                };
                errorMessage = $"pyrowave_core.dll 存在但加载失败 (Win32 error {win32Err} / 0x{win32Err:X}：{hint})";
                return false;
            }
        }

        try
        {
            uint ver = pw_core_abi_version();
            if (ver != ExpectedAbiVersion)
            {
                errorMessage = $"pyrowave_core.dll ABI 版本不匹配（期望 {ExpectedAbiVersion}，实际 {ver}）";
                return false;
            }
            errorMessage = "";
            return true;
        }
        catch (DllNotFoundException)
        {
            errorMessage = File.Exists(fullPath)
                ? "pyrowave_core.dll 存在但依赖加载失败，请确认已完整解压压缩包"
                : $"未找到 {DllName}，请确认已将压缩包内全部文件解压至同一目录";
            return false;
        }
        catch (Exception ex)
        {
            errorMessage = $"加载 pyrowave_core.dll 失败: {ex.Message}";
            return false;
        }
    }
}
