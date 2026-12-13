using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using PyrowaveDisplay.Models;
using PyrowaveDisplay.Native;

namespace PyrowaveDisplay.Services;

internal sealed class StreamLaunchOptions
{
    public required DeviceProfile Device { get; init; }
    public int Width { get; init; }
    public int Height { get; init; }
    public int Fps { get; init; }
    public bool Chroma444 { get; init; } = false;
    public double BitrateMbps { get; init; } = 150.0;
    public bool Hdr10 { get; init; }
    public int ColorGamutMode { get; init; } = 1;
    public int GammaMode { get; init; }
    public bool MirrorMode { get; init; }
    public PwSessionMode SessionMode { get; init; } = PwSessionMode.Video;
    public PwVddBackend VddBackend { get; init; } = PwVddBackend.Auto;
    public int InFlight { get; init; } = 2;
    public int OrientationMode { get; init; }
    public byte InputMask { get; init; } = 15;
    public bool EnableAudio { get; init; } = true;
    public ushort AudioBufferMs { get; init; } = 100;
    public string? AudioDevice { get; init; }
    public bool TestPattern { get; init; }
    public bool HasGpuLuid { get; init; }
    public uint GpuLuidLow { get; init; }
    public int GpuLuidHigh { get; init; }
}

/// <summary>
/// Single-process streaming controller backed directly by pyrowave_core.dll via NativeAOT-safe P/Invoke.
/// Supports zero-reconnect hot updates (orientation, input mask, color gamut, gamma) and strongly-typed callbacks.
/// </summary>
internal sealed class StreamerService : IDisposable
{
    private const int MaxLogLines = 500;

    private readonly SemaphoreSlim _gate = new(1, 1);
    private readonly object _sessionLock = new();
    private readonly object _logLock = new();
    private readonly Queue<string> _recentLogs = new(MaxLogLines);
    private readonly GCHandle _selfHandle;

    private nint _sessionHandle;
    private string? _activeSerial;
    private bool _stoppingIntentional;
    private bool _disposed;

    public StreamerService()
    {
        _selfHandle = GCHandle.Alloc(this);
    }

    public bool IsStreaming
    {
        get
        {
            lock (_sessionLock)
            {
                if (_sessionHandle == 0) return false;
                var state = (PwSessionState)PyrowaveCoreNative.pw_session_get_state(_sessionHandle);
                return state is PwSessionState.Starting or PwSessionState.Connecting
                    or PwSessionState.Streaming or PwSessionState.Reconnecting;
            }
        }
    }

    public string? ActiveSerial
    {
        get
        {
            lock (_sessionLock)
            {
                return _sessionHandle != 0 ? _activeSerial : null;
            }
        }
    }

    public event Action<TelemetrySample>? TelemetryReceived;
    public event Action<string>? LogLineReceived;
    public event Action<string, PwSessionState, int, string>? SessionStateChanged;

    /// <summary>
    /// Converts UI/profile OrientationMode (0=auto, 1=land0, 2=land180, 3=port90, 4=port270)
    /// to the PWC1 wire / pw_core.h protocol enum (0=auto, 1=land, 2=port, 3=rev-land, 4=rev-port).
    /// </summary>
    public static byte MapOrientationToProtocol(int uiMode) => uiMode switch
    {
        1 => 1, // Landscape 0°
        2 => 3, // Reverse-landscape 180°
        3 => 2, // Portrait 90°
        4 => 4, // Reverse-portrait 270°
        _ => 0  // Auto (sensor)
    };

    public static byte ComputeInputMask(DeviceProfile dev)
    {
        int mask = 0;
        if (dev.EnableTouchInput) mask |= 1;
        if (dev.EnableStylusInput) mask |= 2;
        if (dev.EnableKeyboardInput) mask |= 4;
        if (dev.EnableMouseTrackpadInput) mask |= 8;
        if (dev.EnableGamepadInput) mask |= 16;
        return (byte)mask;
    }

    public string GetRecentLogs()
    {
        lock (_logLock)
        {
            return string.Join(Environment.NewLine, _recentLogs);
        }
    }

    private void PushLog(string line)
    {
        if (string.IsNullOrWhiteSpace(line)) return;
        string stamped = $"[{DateTime.Now:HH:mm:ss}] {line}";
        lock (_logLock)
        {
            if (_recentLogs.Count >= MaxLogLines) _recentLogs.Dequeue();
            _recentLogs.Enqueue(stamped);
        }
        LogLineReceived?.Invoke(line);
    }

    public async Task<(bool Success, string Message)> StartAsync(StreamLaunchOptions opt)
    {
        await _gate.WaitAsync().ConfigureAwait(false);
        try
        {
            if (_disposed) return (false, "服务已释放");

            await Task.Run(StopInternalLocked).ConfigureAwait(false);

            if (!PyrowaveCoreNative.TryCheckDllLoaded(out var dllErr))
            {
                PushLog(dllErr);
                return (false, dllErr);
            }

            // Wake Android background media service for headless audio modes, or Activity for video display modes.
            if (opt.SessionMode != PwSessionMode.Video)
            {
                await DeviceProbeService.WakeAndroidAudioServiceAsync(opt.Device.Serial, 3500).ConfigureAwait(false);
            }
            else
            {
                await DeviceProbeService.WakeAndroidClientAsync(opt.Device.Serial, 2500).ConfigureAwait(false);
            }

            string? cleanAudio = null;
            if (opt.EnableAudio && !string.IsNullOrWhiteSpace(opt.AudioDevice))
            {
                cleanAudio = opt.AudioDevice.Replace(" [默认]", "", StringComparison.Ordinal).Trim();
                if (cleanAudio.Length == 0) cleanAudio = null;
            }

            string? grabPath = DeviceProbeService.FindBundledInputGrab();

            var (handle, startRc) = CreateAndStartNative(opt, cleanAudio, grabPath);

            if (handle == 0)
            {
                const string err = "pw_session_create 失败（参数或初始化错误）";
                PushLog(err);
                return (false, err);
            }

            if (startRc != (int)PwErrorCode.Ok)
            {
                await Task.Run(StopInternalLocked).ConfigureAwait(false);
                string err = $"pw_session_start 失败 (code {startRc})";
                PushLog(err);
                return (false, err);
            }

            string modeDesc = opt.SessionMode switch
            {
                PwSessionMode.AudioOnly => "仅音频模式 (48 kHz 无损 · 后台/锁屏)",
                PwSessionMode.AudioPeripherals => "音频与外设回传 (48 kHz 无损 + 后台键鼠/触控板独占)",
                _ => $"{opt.Width}×{opt.Height} @ {opt.Fps} Hz, {(opt.Chroma444 ? "4:4:4" : "4:2:0")}, {(opt.Hdr10 ? "HDR10" : "SDR")}"
            };
            PushLog($"单进程核心会话已启动: {opt.Device.ShortTitle} ({modeDesc})");
            return (true, "已启动");
        }
        catch (Exception ex)
        {
            PushLog($"启动核心会话异常: {ex.Message}");
            return (false, ex.Message);
        }
        finally
        {
            _gate.Release();
        }
    }

    public async Task StopAsync()
    {
        await _gate.WaitAsync().ConfigureAwait(false);
        try
        {
            await Task.Run(StopInternalLocked).ConfigureAwait(false);
        }
        finally
        {
            _gate.Release();
        }
    }

    public void StopSync()
    {
        StopInternalLocked();
    }

    private void StopInternalLocked()
    {
        nint handle;
        lock (_sessionLock)
        {
            _stoppingIntentional = true;
            handle = _sessionHandle;
            _sessionHandle = 0;
            _activeSerial = null;
        }

        if (handle != 0)
        {
            try
            {
                PyrowaveCoreNative.pw_session_stop(handle);
            }
            catch { }
            try
            {
                PyrowaveCoreNative.pw_session_destroy(handle);
            }
            catch { }
        }
    }

    // ---- Zero-reconnect live hot-update APIs ----

    public bool TryUpdateOrientation(int uiOrientationMode)
    {
        lock (_sessionLock)
        {
            if (_sessionHandle == 0) return false;
            byte proto = MapOrientationToProtocol(uiOrientationMode);
            int rc = PyrowaveCoreNative.pw_session_set_orientation(_sessionHandle, proto);
            return rc == (int)PwErrorCode.Ok;
        }
    }

    public bool TryUpdateInputMask(byte inputMask)
    {
        lock (_sessionLock)
        {
            if (_sessionHandle == 0) return false;
            int rc = PyrowaveCoreNative.pw_session_set_input_mask(_sessionHandle, inputMask);
            return rc == (int)PwErrorCode.Ok;
        }
    }

    public bool TryUpdateColorConfig(int colorGamutMode, int gammaMode, int hdrMaxNits = 0)
    {
        lock (_sessionLock)
        {
            if (_sessionHandle == 0) return false;
            int rc = PyrowaveCoreNative.pw_session_set_color_config(
                _sessionHandle,
                (byte)Math.Clamp(colorGamutMode, 0, 1),
                (byte)Math.Clamp(gammaMode, 0, 1),
                (ushort)Math.Clamp(hdrMaxNits, 0, 10000));
            return rc == (int)PwErrorCode.Ok;
        }
    }

    public bool TryUpdateAudioBufferMs(ushort bufferMs)
    {
        lock (_sessionLock)
        {
            if (_sessionHandle == 0) return false;
            int rc = PyrowaveCoreNative.pw_session_set_audio_buffer_ms(
                _sessionHandle,
                (ushort)Math.Clamp(bufferMs, (ushort)15, (ushort)200));
            return rc == (int)PwErrorCode.Ok;
        }
    }

    private unsafe (nint Handle, int StartRc) CreateAndStartNative(StreamLaunchOptions opt, string? cleanAudio, string? grabPath)
    {
        byte[]? serialBytes = PyrowaveCoreNative.ToNullTerminatedUtf8(opt.Device.Serial);
        byte[]? adbBytes = PyrowaveCoreNative.ToNullTerminatedUtf8(DeviceProbeService.FindAdbExecutable());
        byte[]? grabBytes = PyrowaveCoreNative.ToNullTerminatedUtf8(grabPath);
        byte[]? devNameBytes = PyrowaveCoreNative.ToNullTerminatedUtf8(opt.Device.ShortTitle);
        byte[]? devGuidBytes = PyrowaveCoreNative.ToNullTerminatedUtf8(opt.Device.MonitorGuid);
        byte[]? audioBytes = PyrowaveCoreNative.ToNullTerminatedUtf8(cleanAudio);

        fixed (byte* pSerial = serialBytes)
        fixed (byte* pAdb = adbBytes)
        fixed (byte* pGrab = grabBytes)
        fixed (byte* pDevName = devNameBytes)
        fixed (byte* pDevGuid = devGuidBytes)
        fixed (byte* pAudio = audioBytes)
        {
            var cfg = new PyrowaveCoreNative.PwSessionConfig
            {
                StructSize = (uint)sizeof(PyrowaveCoreNative.PwSessionConfig),
                SerialUtf8 = pSerial,
                AdbExeUtf8 = pAdb,
                PwInputGrabUtf8 = pGrab,
                DeviceNameUtf8 = pDevName,
                DeviceGuidUtf8 = pDevGuid,
                AudioDeviceUtf8 = pAudio,
                HostUtf8 = null,

                Port = 0,
                HdrMaxNits = (ushort)(opt.Hdr10 && opt.Device.MaxLuminanceNits > 0
                    ? Math.Clamp(opt.Device.MaxLuminanceNits, 100, 10000)
                    : 0),
                DisplayIndex = 0,
                Width = opt.Width,
                Height = opt.Height,
                Fps = opt.Fps,
                FrameKb = 0,
                PhysWidthMm = (uint)Math.Max(0, opt.Device.PhysicalWidthMm),
                PhysHeightMm = (uint)Math.Max(0, opt.Device.PhysicalHeightMm),
                VddBackend = (int)opt.VddBackend,
                HdrMode = opt.Hdr10 ? 1 : -1,
                MaxInFlight = Math.Clamp(opt.InFlight, 1, 2),
                BitrateMbps = opt.BitrateMbps,

                Chroma444 = (byte)(opt.Chroma444 ? 1 : 0),
                UseVirtual = (byte)(opt.MirrorMode ? 0 : 1),
                Portrait = 0,
                NativeRes = 0,
                UseAdb = 1,
                LaunchApp = 0,
                ForceCpuUpload = 0,
                DrawCursor = 1,
                ForceLinear = 0,
                TestPattern = (byte)(opt.TestPattern ? 1 : 0),
                EnableAudio = (byte)(opt.EnableAudio ? 1 : 0),
                Orientation = MapOrientationToProtocol(opt.OrientationMode),
                InputMask = opt.InputMask,
                ColorGamut = (byte)Math.Clamp(opt.ColorGamutMode, 0, 1),
                GammaMode = (byte)Math.Clamp(opt.GammaMode, 0, 1),
                HasGpuLuid = (byte)(opt.HasGpuLuid ? 1 : 0),
                GpuLuidLow = opt.GpuLuidLow,
                GpuLuidHigh = opt.GpuLuidHigh,
                AudioBufferMs = opt.AudioBufferMs,
                SessionMode = (byte)opt.SessionMode
            };

            var cbs = new PyrowaveCoreNative.PwSessionCallbacks
            {
                StructSize = (uint)sizeof(PyrowaveCoreNative.PwSessionCallbacks),
                OnTelemetry = &OnNativeTelemetry,
                OnStateChanged = &OnNativeStateChanged,
                OnLog = &OnNativeLog,
                UserData = GCHandle.ToIntPtr(_selfHandle)
            };

            nint handle;
            lock (_sessionLock)
            {
                _stoppingIntentional = false;
                _activeSerial = opt.Device.Serial;
                handle = PyrowaveCoreNative.pw_session_create(&cfg, &cbs);
                _sessionHandle = handle;
            }

            if (handle == 0)
            {
                lock (_sessionLock) { _activeSerial = null; }
                return (0, (int)PwErrorCode.Internal);
            }

            int startRc = PyrowaveCoreNative.pw_session_start(handle);
            return (handle, startRc);
        }
    }

    // ---- NativeAOT-safe UnmanagedCallersOnly callbacks ----

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnNativeTelemetry(PyrowaveCoreNative.PwTelemetry* t, nint userData)
    {
        if (t is null || userData == 0) return;
        try
        {
            if (GCHandle.FromIntPtr(userData).Target is not StreamerService self) return;
            var sample = new TelemetrySample(
                t->OutWidth,
                t->OutHeight,
                t->IsHdr != 0,
                t->IsGpuInterop != 0,
                t->ExclusiveMode,
                t->EncMs,
                t->LinkMs,
                t->DecMs,
                t->TotalMs,
                t->Fps,
                t->Mbps,
                t->EncLoad,
                t->DecLoad);
            self.TelemetryReceived?.Invoke(sample);
        }
        catch { }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnNativeStateChanged(int stateRaw, int errorCode, byte* messageUtf8, nint userData)
    {
        if (userData == 0) return;
        try
        {
            if (GCHandle.FromIntPtr(userData).Target is not StreamerService self) return;
            var state = (PwSessionState)stateRaw;
            string msg = PyrowaveCoreNative.ReadNullTerminatedUtf8(messageUtf8);

            string? serial;
            bool intentional;
            lock (self._sessionLock)
            {
                serial = self._activeSerial;
                intentional = self._stoppingIntentional;
            }

            if (intentional && state is PwSessionState.Stopping or PwSessionState.Stopped)
            {
                return;
            }

            if (!string.IsNullOrEmpty(msg))
            {
                self.PushLog($"[state:{state}] {msg}");
            }

            if (!string.IsNullOrEmpty(serial))
            {
                self.SessionStateChanged?.Invoke(serial, state, errorCode, msg);
            }
        }
        catch { }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnNativeLog(int levelRaw, byte* messageUtf8, nint userData)
    {
        if (userData == 0 || messageUtf8 is null) return;
        try
        {
            if (GCHandle.FromIntPtr(userData).Target is not StreamerService self) return;
            string msg = PyrowaveCoreNative.ReadNullTerminatedUtf8(messageUtf8);
            if (string.IsNullOrWhiteSpace(msg)) return;
            var level = (PwLogLevel)levelRaw;
            string formatted = level switch
            {
                PwLogLevel.Error => $"[ERR] {msg}",
                PwLogLevel.Warn => $"[WARN] {msg}",
                PwLogLevel.Debug => $"[DBG] {msg}",
                _ => msg
            };
            self.PushLog(formatted);
        }
        catch { }
    }

    public void Dispose()
    {
        if (_disposed) return;
        _disposed = true;
        StopInternalLocked();
        _gate.Dispose();
        if (_selfHandle.IsAllocated)
        {
            _selfHandle.Free();
        }
    }
}
