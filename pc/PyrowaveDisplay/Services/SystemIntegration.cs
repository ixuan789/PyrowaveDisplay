using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Net.Sockets;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using PyrowaveDisplay.Native;

namespace PyrowaveDisplay.Services;

internal static class SystemIntegration
{
    public static bool IsHeadless() => Win32Interop.GetSystemMetrics(Win32Interop.SM_CMONITORS) <= 0;

    public static async Task<(bool Success, string Message)> SetAutoStartElevatedAsync(bool enable)
    {
        var exePath = Environment.ProcessPath;
        if (enable && string.IsNullOrWhiteSpace(exePath))
            return (false, "无法获取当前程序路径");

        var res = await ElevationService.SetAutoStartTaskAsync(enable, exePath).ConfigureAwait(false);
        return (res.Success, res.Message);
    }
}

/// <summary>
/// Real-time ADB hotplug listener speaking the native ADB server TCP protocol (127.0.0.1:5037,
/// "host:track-devices") directly for sub-millisecond USB plug/unplug events.
/// </summary>
internal sealed class AdbDeviceTracker : IDisposable
{
    private readonly object _lock = new();
    private CancellationTokenSource? _cts;
    private TcpClient? _activeClient;
    private bool _enabled;
    private bool _disposed;

    public event Action<IReadOnlyList<string>>? DevicesBecameOnline;
    public event Action<IReadOnlyCollection<string>>? OnlineDevicesChanged;

    public bool IsRunning => _enabled;

    public void UpdateRequirement(bool shouldRun)
    {
        lock (_lock)
        {
            if (_disposed) return;
            if (shouldRun == _enabled) return;
            _enabled = shouldRun;

            if (shouldRun)
            {
                _cts = new CancellationTokenSource();
                var token = _cts.Token;
                _ = Task.Run(() => RunLoopAsync(token), token);
            }
            else
            {
                StopLocked();
            }
        }
    }

    private void StopLocked()
    {
        try { _cts?.Cancel(); } catch { }
        try { _cts?.Dispose(); } catch { }
        _cts = null;

        if (_activeClient is not null)
        {
            try { _activeClient.Close(); } catch { }
            try { _activeClient.Dispose(); } catch { }
            _activeClient = null;
        }
    }

    private static async Task EnsureAdbServerAsync(CancellationToken ct)
    {
        try
        {
            var psi = new ProcessStartInfo
            {
                FileName = DeviceProbeService.FindAdbExecutable(),
                Arguments = "start-server",
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true
            };
            using var proc = Process.Start(psi);
            if (proc is not null)
            {
                Win32Interop.AttachChildProcess(proc);
                await Task.WhenAny(proc.WaitForExitAsync(ct), Task.Delay(5000, ct)).ConfigureAwait(false);
            }
        }
        catch { }
    }

    private async Task RunLoopAsync(CancellationToken ct)
    {
        var prevOnline = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        bool hasBaseline = false;

        while (!ct.IsCancellationRequested)
        {
            TcpClient? client = null;
            try
            {
                client = new TcpClient { NoDelay = true };
                try
                {
                    await client.ConnectAsync("127.0.0.1", 5037, ct).ConfigureAwait(false);
                }
                catch
                {
                    client.Dispose();
                    client = null;
                    await EnsureAdbServerAsync(ct).ConfigureAwait(false);
                    await Task.Delay(500, ct).ConfigureAwait(false);
                    continue;
                }

                lock (_lock)
                {
                    if (ct.IsCancellationRequested || !_enabled)
                    {
                        try { client.Dispose(); } catch { }
                        return;
                    }
                    _activeClient = client;
                }

                using var stream = client.GetStream();
                byte[] req = Encoding.ASCII.GetBytes("0012host:track-devices");
                await stream.WriteAsync(req, ct).ConfigureAwait(false);
                await stream.FlushAsync(ct).ConfigureAwait(false);

                byte[] statusBuf = new byte[4];
                if (!await ReadExactAsync(stream, statusBuf, 4, ct).ConfigureAwait(false) ||
                    Encoding.ASCII.GetString(statusBuf) != "OKAY")
                {
                    await Task.Delay(1500, ct).ConfigureAwait(false);
                    continue;
                }

                var lenBuf = new byte[4];
                while (!ct.IsCancellationRequested)
                {
                    if (!await ReadExactAsync(stream, lenBuf, 4, ct).ConfigureAwait(false))
                        break;

                    string hexLen = Encoding.ASCII.GetString(lenBuf);
                    if (!int.TryParse(hexLen, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out int payloadLen) ||
                        payloadLen < 0 || payloadLen > 1024 * 1024)
                    {
                        break;
                    }

                    string payload = "";
                    if (payloadLen > 0)
                    {
                        var dataBuf = new byte[payloadLen];
                        if (!await ReadExactAsync(stream, dataBuf, payloadLen, ct).ConfigureAwait(false))
                            break;
                        payload = Encoding.UTF8.GetString(dataBuf);
                    }

                    var currentOnline = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
                    foreach (var rawLine in payload.Split('\n'))
                    {
                        var line = rawLine.Trim();
                        if (line.Length == 0) continue;
                        var parts = line.Split(['\t', ' '], StringSplitOptions.RemoveEmptyEntries);
                        if (parts.Length >= 2 && parts[1] == "device")
                        {
                            currentOnline.Add(parts[0]);
                        }
                    }

                    var newlyOnline = new List<string>();
                    foreach (var s in currentOnline)
                    {
                        if (!prevOnline.Contains(s)) newlyOnline.Add(s);
                    }

                    bool changed = !currentOnline.SetEquals(prevOnline);
                    prevOnline = currentOnline;

                    if (hasBaseline)
                    {
                        if (newlyOnline.Count > 0)
                            DevicesBecameOnline?.Invoke(newlyOnline);
                        else if (changed)
                            OnlineDevicesChanged?.Invoke(currentOnline);
                    }
                    else
                    {
                        hasBaseline = true;
                    }
                }
            }
            catch (OperationCanceledException)
            {
                break;
            }
            catch
            {
                // Transient adb server restart; retry after delay
            }
            finally
            {
                if (client is not null)
                {
                    lock (_lock)
                    {
                        if (ReferenceEquals(_activeClient, client)) _activeClient = null;
                    }
                    try { client.Close(); } catch { }
                    try { client.Dispose(); } catch { }
                }
            }

            if (!ct.IsCancellationRequested)
            {
                try { await Task.Delay(1500, ct).ConfigureAwait(false); } catch (OperationCanceledException) { break; }
            }
        }
    }

    private static async Task<bool> ReadExactAsync(Stream stream, byte[] buffer, int count, CancellationToken ct)
    {
        int offset = 0;
        while (offset < count)
        {
            int n = await stream.ReadAsync(buffer.AsMemory(offset, count - offset), ct).ConfigureAwait(false);
            if (n <= 0) return false;
            offset += n;
        }
        return true;
    }

    public void Dispose()
    {
        lock (_lock)
        {
            if (_disposed) return;
            _disposed = true;
            _enabled = false;
            StopLocked();
        }
    }
}
