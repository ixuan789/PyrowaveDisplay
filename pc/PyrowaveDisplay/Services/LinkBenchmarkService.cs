using System;
using System.Buffers.Binary;
using System.Diagnostics;
using System.Net.Sockets;
using System.Text;
using System.Threading;
using System.Threading.Tasks;

namespace PyrowaveDisplay.Services;

internal readonly record struct LinkBenchResult(
    bool Success,
    double ThroughputMbps,
    double RttMs,
    long BytesTransferred,
    double ElapsedSeconds,
    string MethodLabel,
    string Error);

/// <summary>
/// Measures real end-to-end ADB channel throughput and RTT (works identically over Wireless ADB and USB ADB).
/// Primary path uses PWC1 (adb forward tcp:47102) with zero-allocation receive-side timing on Android APK v1.6+.
/// Fallback path uses native ADB daemon transport (127.0.0.1:5037 -> exec:dd of=/dev/null) for older APKs.
/// </summary>
internal static class LinkBenchmarkService
{
    private const int Pwc1Port = 47102;
    private const byte MsgLinkBenchCtrl = 0x07;
    private const byte MsgLinkBenchData = 0x08;
    private const byte MsgLinkBenchResult = 0x85;

    private const byte PhasePing = 0;
    private const byte PhaseMark = 1;
    private const byte PhaseEnd = 2;

    private const int ChunkPayloadBytes = 256 * 1024;
    private const int WarmupMs = 400;
    private const int MeasureMs = 2000;

    public static async Task<LinkBenchResult> RunAdbLinkSpeedTestAsync(
        string serial,
        bool preferPwc1,
        Action<double, double>? onProgress,
        CancellationToken ct)
    {
        if (string.IsNullOrWhiteSpace(serial))
            return new LinkBenchResult(false, 0, 0, 0, 0, "", "未指定目标设备");

        if (preferPwc1)
        {
            var pwcRes = await TryRunPwc1BenchAsync(serial, onProgress, ct).ConfigureAwait(false);
            if (pwcRes.Success || ct.IsCancellationRequested)
            {
                return pwcRes;
            }
        }

        // Seamless fallback: pure ADB transport sink (works even with older APKs or when client UI is closed).
        return await RunAdbExecSinkBenchAsync(serial, onProgress, ct).ConfigureAwait(false);
    }

    private static async Task<LinkBenchResult> TryRunPwc1BenchAsync(
        string serial,
        Action<double, double>? onProgress,
        CancellationToken ct)
    {
        try
        {
            await DeviceProbeService.WakeAndroidClientAsync(serial, 2000).ConfigureAwait(false);
            if (!await DeviceProbeService.ForwardAdbPortAsync(serial, Pwc1Port).ConfigureAwait(false))
            {
                return new LinkBenchResult(false, 0, 0, 0, 0, "PWC1", "ADB 端口转发失败");
            }

            using var client = new TcpClient
            {
                NoDelay = true,
                SendBufferSize = 2 * 1024 * 1024,
                ReceiveBufferSize = 256 * 1024
            };

            using var connectCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            connectCts.CancelAfter(3000);
            await client.ConnectAsync("127.0.0.1", Pwc1Port, connectCts.Token).ConfigureAwait(false);

            using var stream = client.GetStream();
            await stream.WriteAsync("PWC1"u8.ToArray(), connectCts.Token).ConfigureAwait(false);
            await stream.FlushAsync(connectCts.Token).ConfigureAwait(false);

            // 1. RTT probe (3 pings; first ping also verifies APK supports MSG_LINK_BENCH_CTRL).
            double rttSum = 0;
            const int pingCount = 3;
            for (int i = 0; i < pingCount; i++)
            {
                var swPing = Stopwatch.StartNew();
                await SendPwc1CtrlAsync(stream, PhasePing, ct).ConfigureAwait(false);
                var reply = await ReadLinkBenchResultAsync(stream, i == 0 ? 1200 : 2500, ct).ConfigureAwait(false);
                swPing.Stop();
                if (!reply.Ok || reply.Phase != PhasePing)
                {
                    return new LinkBenchResult(false, 0, 0, 0, 0, "PWC1", "设备客户端暂不支持 PWC1 测速");
                }
                rttSum += swPing.Elapsed.TotalMilliseconds;
            }
            double avgRttMs = rttSum / pingCount;

            // Pre-build one reusable 256 KiB PWC1 MSG_LINK_BENCH_DATA frame (zero per-chunk alloc).
            var dataFrame = new byte[5 + ChunkPayloadBytes];
            dataFrame[0] = MsgLinkBenchData;
            BinaryPrimitives.WriteUInt32BigEndian(dataFrame.AsSpan(1, 4), ChunkPayloadBytes);
            for (int i = 5; i < dataFrame.Length; i += 64)
            {
                dataFrame[i] = (byte)(i & 0xFF);
            }

            // 2. TCP slow-start warmup (400 ms) so gigabit Wi-Fi 7 / USB 3.x ramps congestion window.
            var warmupSw = Stopwatch.StartNew();
            while (!ct.IsCancellationRequested && warmupSw.ElapsedMilliseconds < WarmupMs)
            {
                await stream.WriteAsync(dataFrame, ct).ConfigureAwait(false);
            }

            // 3. Mark start on Android receiver, then stream continuously for 2.0 s.
            await SendPwc1CtrlAsync(stream, PhaseMark, ct).ConfigureAwait(false);

            long sentBytes = 0;
            var measureSw = Stopwatch.StartNew();
            long lastReportMs = 0;
            while (!ct.IsCancellationRequested && measureSw.ElapsedMilliseconds < MeasureMs)
            {
                await stream.WriteAsync(dataFrame, ct).ConfigureAwait(false);
                sentBytes += dataFrame.Length;

                long elapsedMs = measureSw.ElapsedMilliseconds;
                if (elapsedMs - lastReportMs >= 150 && elapsedMs > 0)
                {
                    lastReportMs = elapsedMs;
                    double liveMbps = (sentBytes * 8.0) / (elapsedMs * 1000.0);
                    double pct = Math.Clamp((double)elapsedMs / MeasureMs * 100.0, 5.0, 95.0);
                    onProgress?.Invoke(pct, liveMbps);
                }
            }

            if (ct.IsCancellationRequested)
                return new LinkBenchResult(false, 0, avgRttMs, 0, 0, "PWC1", "已取消");

            // 4. Signal end and read exact Android receive-side timing.
            await SendPwc1CtrlAsync(stream, PhaseEnd, ct).ConfigureAwait(false);
            await stream.FlushAsync(ct).ConfigureAwait(false);

            var final = await ReadLinkBenchResultAsync(stream, 5000, ct).ConfigureAwait(false);
            if (!final.Ok || final.Phase != PhaseEnd || final.BytesReceived <= 0 || final.ElapsedUs <= 0)
            {
                return new LinkBenchResult(false, 0, avgRttMs, 0, 0, "PWC1", "未收到有效链路测速结果");
            }

            double mbps = (final.BytesReceived * 8.0) / final.ElapsedUs;
            double sec = final.ElapsedUs / 1_000_000.0;
            onProgress?.Invoke(100.0, mbps);
            return new LinkBenchResult(true, mbps, avgRttMs, final.BytesReceived, sec, "ADB 通道 (PWC1)", "");
        }
        catch (OperationCanceledException)
        {
            return new LinkBenchResult(false, 0, 0, 0, 0, "PWC1", "已取消");
        }
        catch (Exception ex)
        {
            return new LinkBenchResult(false, 0, 0, 0, 0, "PWC1", ex.Message);
        }
    }

    private static async Task SendPwc1CtrlAsync(NetworkStream stream, byte phase, CancellationToken ct)
    {
        byte[] frame = [MsgLinkBenchCtrl, 0, 0, 0, 1, phase];
        await stream.WriteAsync(frame, ct).ConfigureAwait(false);
    }

    private static async Task<(bool Ok, byte Phase, long BytesReceived, long ElapsedUs)> ReadLinkBenchResultAsync(
        NetworkStream stream,
        int timeoutMs,
        CancellationToken ct)
    {
        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
        timeoutCts.CancelAfter(timeoutMs);
        var hdr = new byte[5];
        while (!timeoutCts.IsCancellationRequested)
        {
            if (!await ReadExactAsync(stream, hdr, 5, timeoutCts.Token).ConfigureAwait(false))
                return (false, 0, 0, 0);

            byte msgType = hdr[0];
            uint plen = BinaryPrimitives.ReadUInt32BigEndian(hdr.AsSpan(1, 4));
            if (plen > 16 * 1024 * 1024) return (false, 0, 0, 0);

            byte[] payload = plen > 0 ? new byte[plen] : [];
            if (plen > 0 && !await ReadExactAsync(stream, payload, (int)plen, timeoutCts.Token).ConfigureAwait(false))
                return (false, 0, 0, 0);

            if (msgType == MsgLinkBenchResult && payload.Length >= 17)
            {
                byte phase = payload[0];
                long bytes = BinaryPrimitives.ReadInt64BigEndian(payload.AsSpan(1, 8));
                long us = BinaryPrimitives.ReadInt64BigEndian(payload.AsSpan(9, 8));
                return (true, phase, bytes, us);
            }
        }
        return (false, 0, 0, 0);
    }

    private static async Task<LinkBenchResult> RunAdbExecSinkBenchAsync(
        string serial,
        Action<double, double>? onProgress,
        CancellationToken ct)
    {
        try
        {
            using var client = new TcpClient
            {
                NoDelay = true,
                SendBufferSize = 2 * 1024 * 1024
            };
            using var connCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            connCts.CancelAfter(3000);
            await client.ConnectAsync("127.0.0.1", 5037, connCts.Token).ConfigureAwait(false);

            using var stream = client.GetStream();

            var swPing = Stopwatch.StartNew();
            if (!await SendAdbRequestAsync(stream, $"host:transport:{serial}", connCts.Token).ConfigureAwait(false))
            {
                return new LinkBenchResult(false, 0, 0, 0, 0, "ADB", "无法切换到目标 ADB 传输通道");
            }
            if (!await SendAdbRequestAsync(stream, "exec:sh -c 'dd bs=262144 of=/dev/null 2>/dev/null || cat >/dev/null'", connCts.Token).ConfigureAwait(false))
            {
                return new LinkBenchResult(false, 0, 0, 0, 0, "ADB", "无法启动 ADB 通道测速接收端");
            }
            swPing.Stop();
            double approxRttMs = Math.Max(0.2, swPing.Elapsed.TotalMilliseconds / 2.0);

            var chunk = new byte[ChunkPayloadBytes];
            for (int i = 0; i < chunk.Length; i += 64) chunk[i] = (byte)(i & 0xFF);

            long totalBytes = 0;
            var sw = Stopwatch.StartNew();
            long lastReportMs = 0;
            while (!ct.IsCancellationRequested && sw.ElapsedMilliseconds < MeasureMs)
            {
                await stream.WriteAsync(chunk, ct).ConfigureAwait(false);
                totalBytes += chunk.Length;
                long elapsedMs = sw.ElapsedMilliseconds;
                if (elapsedMs - lastReportMs >= 150 && elapsedMs > 0)
                {
                    lastReportMs = elapsedMs;
                    double liveMbps = (totalBytes * 8.0) / (elapsedMs * 1000.0);
                    double pct = Math.Clamp((double)elapsedMs / MeasureMs * 100.0, 5.0, 92.0);
                    onProgress?.Invoke(pct, liveMbps);
                }
            }

            if (ct.IsCancellationRequested)
                return new LinkBenchResult(false, 0, approxRttMs, 0, 0, "ADB", "已取消");

            await stream.FlushAsync(ct).ConfigureAwait(false);
            // Half-close write side and wait for Android shell to exit, ensuring all buffered bytes reached the device.
            client.Client.Shutdown(SocketShutdown.Send);
            using var drainCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            drainCts.CancelAfter(5000);
            var drainBuf = new byte[256];
            try
            {
                while (await stream.ReadAsync(drainBuf, drainCts.Token).ConfigureAwait(false) > 0) { }
            }
            catch { }
            sw.Stop();

            double elapsedSec = Math.Max(0.05, sw.Elapsed.TotalSeconds);
            double mbps = (totalBytes * 8.0) / (elapsedSec * 1_000_000.0);
            onProgress?.Invoke(100.0, mbps);
            return new LinkBenchResult(true, mbps, approxRttMs, totalBytes, elapsedSec, "ADB 原生通道", "");
        }
        catch (OperationCanceledException)
        {
            return new LinkBenchResult(false, 0, 0, 0, 0, "ADB", "已取消");
        }
        catch (Exception ex)
        {
            return new LinkBenchResult(false, 0, 0, 0, 0, "ADB", ex.Message);
        }
    }

    private static async Task<bool> SendAdbRequestAsync(NetworkStream stream, string command, CancellationToken ct)
    {
        byte[] payload = Encoding.UTF8.GetBytes(command);
        byte[] framed = Encoding.ASCII.GetBytes($"{payload.Length:X4}");
        await stream.WriteAsync(framed, ct).ConfigureAwait(false);
        await stream.WriteAsync(payload, ct).ConfigureAwait(false);
        await stream.FlushAsync(ct).ConfigureAwait(false);

        byte[] status = new byte[4];
        if (!await ReadExactAsync(stream, status, 4, ct).ConfigureAwait(false)) return false;
        return status[0] == (byte)'O' && status[1] == (byte)'K' && status[2] == (byte)'A' && status[3] == (byte)'Y';
    }

    private static async Task<bool> ReadExactAsync(NetworkStream stream, byte[] buffer, int count, CancellationToken ct)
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
}
