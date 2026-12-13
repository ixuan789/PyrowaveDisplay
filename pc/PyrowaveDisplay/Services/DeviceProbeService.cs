using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading.Tasks;
using PyrowaveDisplay.Models;
using PyrowaveDisplay.Native;

namespace PyrowaveDisplay.Services;

internal static partial class DeviceProbeService
{
    public const string BundledApkVersionName = "1.8";
    public const int BundledApkVersionCode = 9;

    [GeneratedRegex(@"versionCode=(\d+)")]
    private static partial Regex VersionCodeRegex();

    [GeneratedRegex(@"versionName=([^\s]+)")]
    private static partial Regex VersionNameRegex();

    [GeneratedRegex(@"(\d+)x(\d+)")]
    private static partial Regex SizeRegex();

    [GeneratedRegex(@"(\d+)")]
    private static partial Regex DigitsRegex();

    [GeneratedRegex(@"fps=([\d\.]+)")]
    private static partial Regex FpsRegex();

    [GeneratedRegex(@"supportedHdrTypes=\[([^\]]+)\]")]
    private static partial Regex HdrTypesRegex();

    [GeneratedRegex(@"mBrightnessLevelsNits=\s*\[([^\]]+)\]")]
    private static partial Regex BrightnessArrayRegex();

    [GeneratedRegex(@"(\d+(?:\.\d+)?)")]
    private static partial Regex DecimalRegex();

    [GeneratedRegex(@"(?:Rx\s+Link\s+speed|Link\s+speed|Tx\s+Link\s+speed)\s*:\s*(\d+)\s*Mbps", RegexOptions.IgnoreCase)]
    private static partial Regex WifiLinkSpeedRegex();

    [GeneratedRegex(@"Rx\s+Link\s+speed\s*:\s*(\d+)\s*Mbps", RegexOptions.IgnoreCase)]
    private static partial Regex WifiRxSpeedRegex();

    [GeneratedRegex(@"Wi-?Fi\s+standard\s*:\s*([A-Za-z0-9\._\-]+)", RegexOptions.IgnoreCase)]
    private static partial Regex WifiStandardRegex();

    [GeneratedRegex(@"Frequency\s*:\s*(\d+)\s*MHz", RegexOptions.IgnoreCase)]
    private static partial Regex WifiFreqRegex();

    [GeneratedRegex(@"\b(\d{1,3}(?:\.\d{1,3}){3})\b")]
    private static partial Regex Ipv4Regex();

    public static bool IsWirelessAdbSerial(string? serial)
    {
        if (string.IsNullOrWhiteSpace(serial)) return false;
        string s = serial.Trim();
        if (s.Contains("._adb-tls-connect._tcp", StringComparison.OrdinalIgnoreCase) ||
            s.Contains("._adb._tcp", StringComparison.OrdinalIgnoreCase))
            return true;
        int colon = s.LastIndexOf(':');
        if (colon > 0 && colon < s.Length - 1 &&
            int.TryParse(s[(colon + 1)..], NumberStyles.Integer, CultureInfo.InvariantCulture, out int port) &&
            port > 0 && port <= 65535)
        {
            return true;
        }
        return false;
    }

    public static async Task<bool> ForwardAdbPortAsync(string serial, int port)
    {
        if (string.IsNullOrWhiteSpace(serial) || port <= 0 || port > 65535) return false;
        var (rc, _) = await RunProcessAsync(
            FindAdbExecutable(),
            $"-s \"{serial}\" forward tcp:{port} tcp:{port}",
            6000).ConfigureAwait(false);
        return rc == 0;
    }

    public static async Task<(bool Success, string Message)> ConnectWirelessAdbAsync(string address)
    {
        string target = address.Trim();
        if (string.IsNullOrWhiteSpace(target)) return (false, "请输入设备 IP 和端口（如 192.168.1.100:5555）");
        if (!target.Contains(':')) target += ":5555";
        var (rc, output) = await RunProcessAsync(FindAdbExecutable(), $"connect \"{target}\"", 8000).ConfigureAwait(false);
        string text = output.Trim();
        bool ok = rc == 0 &&
                  (text.Contains("connected to", StringComparison.OrdinalIgnoreCase) ||
                   text.Contains("already connected", StringComparison.OrdinalIgnoreCase)) &&
                  !text.Contains("failed", StringComparison.OrdinalIgnoreCase) &&
                  !text.Contains("cannot connect", StringComparison.OrdinalIgnoreCase);
        return (ok, string.IsNullOrEmpty(text) ? (ok ? $"已连接 {target}" : "连接失败") : text);
    }

    public static async Task<(bool Success, string Message)> PairWirelessAdbAsync(string address, string code)
    {
        string target = address.Trim();
        string pin = code.Trim();
        if (string.IsNullOrWhiteSpace(target) || string.IsNullOrWhiteSpace(pin))
            return (false, "请输入配对地址 (IP:端口) 与 6 位配对码");
        var (rc, output) = await RunProcessAsync(FindAdbExecutable(), $"pair \"{target}\" \"{pin}\"", 10000).ConfigureAwait(false);
        string text = output.Trim();
        bool ok = rc == 0 && text.Contains("Successfully paired", StringComparison.OrdinalIgnoreCase);
        return (ok, string.IsNullOrEmpty(text) ? (ok ? "配对成功" : "配对失败") : text);
    }

    public static async Task<(bool Success, string TargetAddress, string Message)> EnableWirelessFromUsbAsync(string usbSerial, int port = 5555)
    {
        if (string.IsNullOrWhiteSpace(usbSerial))
            return (false, "", "未指定 USB 设备");

        string adb = FindAdbExecutable();
        var (_, ipOut) = await RunProcessAsync(
            adb,
            $"-s \"{usbSerial}\" shell \"ip -4 route get 1.1.1.1 2>/dev/null; ip -4 addr show wlan0 2>/dev/null\"",
            5000).ConfigureAwait(false);

        string? deviceIp = null;
        foreach (var rawLine in ipOut.Split('\n'))
        {
            var line = rawLine.Trim();
            if (line.Contains(" src "))
            {
                int idx = line.IndexOf(" src ", StringComparison.Ordinal);
                var m = Ipv4Regex().Match(line[(idx + 5)..]);
                if (m.Success && !m.Groups[1].Value.StartsWith("127.", StringComparison.Ordinal))
                {
                    deviceIp = m.Groups[1].Value;
                    break;
                }
            }
            if (line.StartsWith("inet ", StringComparison.Ordinal))
            {
                var m = Ipv4Regex().Match(line);
                if (m.Success && !m.Groups[1].Value.StartsWith("127.", StringComparison.Ordinal))
                {
                    deviceIp = m.Groups[1].Value;
                    break;
                }
            }
        }

        if (string.IsNullOrEmpty(deviceIp))
            return (false, "", "未能获取设备的 Wi-Fi IP 地址，请确认设备与电脑处于同一局域网");

        var (rcTcp, tcpOut) = await RunProcessAsync(adb, $"-s \"{usbSerial}\" tcpip {port}", 6000).ConfigureAwait(false);
        if (rcTcp != 0)
            return (false, "", string.IsNullOrWhiteSpace(tcpOut) ? "开启 tcpip 模式失败" : tcpOut.Trim());

        await Task.Delay(1200).ConfigureAwait(false);
        string addr = $"{deviceIp}:{port}";
        var (ok, msg) = await ConnectWirelessAdbAsync(addr).ConfigureAwait(false);
        return (ok, addr, ok ? $"已切换为无线 ADB ({addr})，现在可以拔下 USB 线" : msg);
    }

    public static async Task<List<(string Name, string Address)>> DiscoverMdnsWirelessServicesAsync()
    {
        var list = new List<(string, string)>();
        var (rc, output) = await RunProcessAsync(FindAdbExecutable(), "mdns services", 4000).ConfigureAwait(false);
        if (rc != 0 || string.IsNullOrWhiteSpace(output)) return list;

        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var rawLine in output.Split('\n'))
        {
            var line = rawLine.Trim();
            if (string.IsNullOrEmpty(line) || line.StartsWith("List of", StringComparison.OrdinalIgnoreCase)) continue;
            if (!line.Contains("_adb-tls-connect._tcp", StringComparison.OrdinalIgnoreCase)) continue;
            var parts = line.Split(['\t', ' '], StringSplitOptions.RemoveEmptyEntries);
            if (parts.Length >= 3)
            {
                string name = parts[0];
                string addr = parts[^1];
                if (addr.Contains(':') && seen.Add(addr))
                {
                    list.Add((name, addr));
                }
            }
        }
        return list;
    }

    public static string FindBundledApk() => FindBundledFile("usb-display-debug.apk");

    public static string? FindBundledInputGrab()
    {
        var p = FindBundledFile("pw-input-grab");
        return string.IsNullOrEmpty(p) ? null : p;
    }

    /// <summary>
    /// Resolves bundled adb.exe (adb\adb.exe, platform-tools\adb.exe, or adb.exe), falling back to "adb" on PATH.
    /// </summary>
    public static string FindAdbExecutable()
    {
        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        for (int depth = 0; depth < 8 && dir is not null; depth++, dir = dir.Parent)
        {
            var bundledSub = Path.Combine(dir.FullName, "adb", "adb.exe");
            if (File.Exists(bundledSub)) return bundledSub;
            var ptSub = Path.Combine(dir.FullName, "platform-tools", "adb.exe");
            if (File.Exists(ptSub)) return ptSub;
            var direct = Path.Combine(dir.FullName, "adb.exe");
            if (File.Exists(direct)) return direct;
        }
        return "adb";
    }

    private static string FindBundledFile(string fileName)
    {
        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        for (int depth = 0; depth < 8 && dir is not null; depth++, dir = dir.Parent)
        {
            var direct = Path.Combine(dir.FullName, fileName);
            if (File.Exists(direct)) return direct;
        }
        return "";
    }

    public static async Task WakeAndroidClientAsync(string serial, int timeoutMs = 2500)
    {
        if (string.IsNullOrWhiteSpace(serial)) return;
        await RunProcessAsync(FindAdbExecutable(), $"-s \"{serial}\" shell am start -n org.pyrowave.usbdisplay/.MainActivity", timeoutMs).ConfigureAwait(false);
    }

    /// <summary>
    /// Starts Android's foreground media playback service directly in the background (works even on lock screen).
    /// Falls back to launching MainActivity with background_audio=true on OEM ROMs or older APKs.
    /// </summary>
    public static async Task WakeAndroidAudioServiceAsync(string serial, int timeoutMs = 3500)
    {
        if (string.IsNullOrWhiteSpace(serial)) return;
        string adb = FindAdbExecutable();
        // Best-effort grant POST_NOTIFICATIONS and whitelist from Doze / OEM background freezers
        // (e.g. Xiaomi HyperOS GreezeManager) so headless audio stays active in background & lock screen.
        await RunProcessAsync(
            adb,
            $"-s \"{serial}\" shell \"pm grant org.pyrowave.usbdisplay android.permission.POST_NOTIFICATIONS 2>/dev/null || true; " +
            "dumpsys deviceidle whitelist +org.pyrowave.usbdisplay 2>/dev/null || true; " +
            "cmd appops set org.pyrowave.usbdisplay RUN_ANY_IN_BACKGROUND allow 2>/dev/null || true; " +
            "cmd appops set org.pyrowave.usbdisplay RUN_IN_BACKGROUND allow 2>/dev/null || true\"",
            2000).ConfigureAwait(false);

        var (rc, output) = await RunProcessAsync(
            adb,
            $"-s \"{serial}\" shell am start-foreground-service -n org.pyrowave.usbdisplay/.AudioBridgeService --ez background_mode true",
            timeoutMs).ConfigureAwait(false);

        bool startedOk = rc == 0
            && !output.Contains("Error:", StringComparison.OrdinalIgnoreCase)
            && !output.Contains("Not allowed", StringComparison.OrdinalIgnoreCase)
            && !output.Contains("Exception", StringComparison.OrdinalIgnoreCase);

        if (!startedOk)
        {
            await RunProcessAsync(
                adb,
                $"-s \"{serial}\" shell am start -n org.pyrowave.usbdisplay/.MainActivity --ez background_audio true",
                timeoutMs).ConfigureAwait(false);
        }
    }

    public static async Task<(bool Installed, string VersionName, int VersionCode)> ProbeApkVersionAsync(string serial)
    {
        var (rc, output) = await RunProcessAsync(
            FindAdbExecutable(),
            $"-s \"{serial}\" shell \"dumpsys package org.pyrowave.usbdisplay | grep -E 'versionCode=|versionName=' | head -n 2\"",
            6000).ConfigureAwait(false);
        if (rc != 0 && string.IsNullOrWhiteSpace(output)) return (false, "", 0);

        bool installed = false;
        string verName = "";
        int verCode = 0;
        foreach (var rawLine in output.Split('\n'))
        {
            var line = rawLine.Trim();
            if (line.Contains("versionCode="))
            {
                var mc = VersionCodeRegex().Match(line);
                if (mc.Success)
                {
                    installed = true;
                    verCode = int.Parse(mc.Groups[1].Value, CultureInfo.InvariantCulture);
                }
            }
            else if (line.Contains("versionName="))
            {
                var mv = VersionNameRegex().Match(line);
                if (mv.Success)
                {
                    installed = true;
                    verName = mv.Groups[1].Value.Trim();
                }
            }
        }
        return (installed, verName, verCode);
    }

    public static async Task<(bool Success, string Message)> InstallOrUpdateApkAsync(
        string serial,
        string apkPath,
        Action<string>? onStatus = null)
    {
        if (string.IsNullOrWhiteSpace(apkPath) || !File.Exists(apkPath))
            return (false, "未找到 usb-display-debug.apk");

        onStatus?.Invoke("正在通过 ADB 安装客户端...");
        string adb = FindAdbExecutable();
        var (rc, output) = await RunProcessAsync(adb, $"-s \"{serial}\" install -r \"{apkPath}\"", 45000).ConfigureAwait(false);
        if (rc == 0 && output.Contains("Success", StringComparison.OrdinalIgnoreCase))
            return (true, "安装成功");

        if (output.Contains("INSTALL_FAILED_UPDATE_INCOMPATIBLE", StringComparison.OrdinalIgnoreCase))
        {
            onStatus?.Invoke("签名不一致，正在卸载旧版并重新安装...");
            await RunProcessAsync(adb, $"-s \"{serial}\" uninstall org.pyrowave.usbdisplay", 20000).ConfigureAwait(false);
            var (rc2, out2) = await RunProcessAsync(adb, $"-s \"{serial}\" install \"{apkPath}\"", 45000).ConfigureAwait(false);
            if (rc2 == 0 && out2.Contains("Success", StringComparison.OrdinalIgnoreCase))
                return (true, "卸载旧版并重装成功");
            return (false, string.IsNullOrWhiteSpace(out2) ? $"安装失败 (exit {rc2})" : out2.Trim());
        }

        return (false, string.IsNullOrWhiteSpace(output) ? $"安装失败 (exit {rc})" : output.Trim());
    }

    private static async Task<(int ExitCode, string Output)> RunProcessAsync(string exe, string args, int timeoutMs = 8000)
    {
        try
        {
            var psi = new ProcessStartInfo
            {
                FileName = exe,
                Arguments = args,
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                CreateNoWindow = true,
                StandardOutputEncoding = Encoding.UTF8,
                StandardErrorEncoding = Encoding.UTF8
            };
            using var proc = Process.Start(psi);
            if (proc is null) return (-1, "");
            Win32Interop.AttachChildProcess(proc);

            var stdoutTask = proc.StandardOutput.ReadToEndAsync();
            var stderrTask = proc.StandardError.ReadToEndAsync();
            var waitTask = proc.WaitForExitAsync();

            var completed = await Task.WhenAny(waitTask, Task.Delay(timeoutMs)).ConfigureAwait(false);
            if (completed != waitTask)
            {
                try { proc.Kill(true); } catch { }
                // Observe stream tasks so no unobserved task exceptions escape
                _ = stdoutTask.ContinueWith(static _ => { }, TaskContinuationOptions.ExecuteSynchronously);
                _ = stderrTask.ContinueWith(static _ => { }, TaskContinuationOptions.ExecuteSynchronously);
                return (-2, "");
            }

            var output = await stdoutTask.ConfigureAwait(false);
            var err = await stderrTask.ConfigureAwait(false);
            return (proc.ExitCode, string.IsNullOrEmpty(err) ? output : output + "\n" + err);
        }
        catch (Exception ex)
        {
            return (-1, ex.Message);
        }
    }

    // ---- Native host capability probing via pyrowave_core.dll ----

    private sealed class HostProbeCollector
    {
        public readonly HostEnvironmentInfo Info = new();
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnDisplayEnumerated(PyrowaveCoreNative.PwDisplayInfo* d, nint userData)
    {
        if (d is null || userData == 0) return;
        try
        {
            if (GCHandle.FromIntPtr(userData).Target is not HostProbeCollector col) return;
            string output = PyrowaveCoreNative.ReadFixedUtf8(d->OutputNameUtf8, 64);
            string adapter = PyrowaveCoreNative.ReadFixedUtf8(d->AdapterNameUtf8, 128);
            string prim = d->IsPrimary != 0 ? " [主屏]" : "";
            string hdr = d->HdrActive != 0 ? " HDR" : "";
            col.Info.Displays.Add($"[{d->Index}] {d->Width}×{d->Height} ({d->Left},{d->Top}){prim}{hdr} · {output} · GPU: {adapter}");
            if (d->Width > 0 && d->Height > 0 && (d->IsPrimary != 0 || col.Info.PrimaryDisplayWidth == 0))
            {
                col.Info.PrimaryDisplayWidth = d->Width;
                col.Info.PrimaryDisplayHeight = d->Height;
            }
            if (string.IsNullOrEmpty(col.Info.PrimaryGpuName) && !string.IsNullOrEmpty(adapter))
            {
                col.Info.PrimaryGpuName = adapter;
            }
        }
        catch { }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnAudioDeviceEnumerated(PyrowaveCoreNative.PwAudioDeviceInfo* a, nint userData)
    {
        if (a is null || userData == 0) return;
        try
        {
            if (GCHandle.FromIntPtr(userData).Target is not HostProbeCollector col) return;
            string name = PyrowaveCoreNative.ReadFixedUtf8(a->NameUtf8, 256);
            if (!string.IsNullOrEmpty(name))
            {
                col.Info.AudioDevices.Add(a->IsDefault != 0 ? $"{name} [默认]" : name);
            }
        }
        catch { }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnGpuAdapterEnumerated(PyrowaveCoreNative.PwGpuAdapterInfo* g, nint userData)
    {
        if (g is null || userData == 0) return;
        try
        {
            if (GCHandle.FromIntPtr(userData).Target is not HostProbeCollector col) return;
            string name = PyrowaveCoreNative.ReadFixedUtf8(g->NameUtf8, 128);
            if (string.IsNullOrEmpty(name)) name = $"GPU #{g->Index}";
            var item = new GpuAdapterItem
            {
                Index = g->Index,
                Name = name,
                LuidLow = g->LuidLow,
                LuidHigh = g->LuidHigh,
                VendorId = g->VendorId,
                DeviceId = g->DeviceId,
                DedicatedVramBytes = g->DedicatedVramBytes,
                OutputCount = g->OutputCount,
                HasPrimaryDisplay = g->HasPrimaryDisplay != 0
            };
            col.Info.GpuAdapters.Add(item);
            if (string.IsNullOrEmpty(col.Info.PrimaryGpuName) && item.HasPrimaryDisplay)
            {
                col.Info.PrimaryGpuName = item.Name;
            }
        }
        catch { }
    }

    private static string FormatVddStatus(byte present, byte openable, uint error)
    {
        if (present == 0) return "未安装";
        if (openable != 0) return "已就绪";
        return error == 5 ? "已安装（需管理员权限）" : $"已安装（错误码 {error}）";
    }

    public static Task<HostEnvironmentInfo> ProbeHostAsync() => Task.Run(ProbeHostNative);

    private static unsafe HostEnvironmentInfo ProbeHostNative()
    {
        var collector = new HostProbeCollector();
        collector.Info.HasProbed = true;
        if (!PyrowaveCoreNative.TryCheckDllLoaded(out var err))
        {
            collector.Info.CoreDllAvailable = false;
            collector.Info.CoreDllStatus = err;
            collector.Info.SunshineVddStatus = "核心库未加载";
            collector.Info.SudoVdaStatus = "核心库未加载";
            ProbeOptionalHostDrivers(collector.Info);
            return collector.Info;
        }

        collector.Info.CoreDllAvailable = true;
        collector.Info.CoreDllStatus = $"pyrowave_core.dll (ABI v{PyrowaveCoreNative.ExpectedAbiVersion})";

        var gch = GCHandle.Alloc(collector);
        try
        {
            nint ptr = GCHandle.ToIntPtr(gch);
            PyrowaveCoreNative.pw_probe_gpu_adapters(&OnGpuAdapterEnumerated, ptr);
            PyrowaveCoreNative.pw_probe_displays(&OnDisplayEnumerated, ptr);
            PyrowaveCoreNative.pw_probe_audio_devices(&OnAudioDeviceEnumerated, ptr);
            if (string.IsNullOrEmpty(collector.Info.PrimaryGpuName) && collector.Info.GpuAdapters.Count > 0)
            {
                collector.Info.PrimaryGpuName = collector.Info.GpuAdapters[0].Name;
            }

            var vdd = new PyrowaveCoreNative.PwVddStatus
            {
                StructSize = (uint)sizeof(PyrowaveCoreNative.PwVddStatus)
            };
            if (PyrowaveCoreNative.pw_probe_vdd_status(&vdd) == (int)PwErrorCode.Ok)
            {
                collector.Info.SunshinePresent = vdd.SunshinePresent != 0;
                collector.Info.SunshineOpenable = vdd.SunshineOpenable != 0;
                collector.Info.SunshineVddStatus = FormatVddStatus(vdd.SunshinePresent, vdd.SunshineOpenable, vdd.SunshineError);

                collector.Info.SudoVdaPresent = vdd.SudoVdaPresent != 0;
                collector.Info.SudoVdaOpenable = vdd.SudoVdaOpenable != 0;
                collector.Info.SudoVdaError = vdd.SudoVdaError;
                collector.Info.SudoVdaStatus = FormatVddStatus(vdd.SudoVdaPresent, vdd.SudoVdaOpenable, vdd.SudoVdaError);
            }
        }
        catch (Exception ex)
        {
            collector.Info.CoreDllStatus = $"探测异常: {ex.Message}";
        }
        finally
        {
            gch.Free();
        }

        ProbeOptionalHostDrivers(collector.Info);
        return collector.Info;
    }

    private static void ProbeOptionalHostDrivers(HostEnvironmentInfo info)
    {
        // SudoVDA PnP fallback: when the UMDF device node is crashed (Code 43) or disabled (Code 22),
        // its device interface disappears so pw_probe_vdd_status reports Present=0. Check Display PnP
        // nodes directly so the UI can distinguish "not installed" vs "installed but offline/errored".
        if (!info.SudoVdaReady)
        {
            var (present, started, problem) = Win32Interop.ProbePnpDriverByHardwareId(
                Win32Interop.GuidDevClassDisplay, "root\\sudomaker\\sudovda");
            if (present)
            {
                info.SudoVdaPresent = true;
                info.SudoVdaProblemCode = problem;
                if (!started)
                {
                    info.SudoVdaStatus = problem switch
                    {
                        22 => "已安装但已被禁用（设备管理器代码 22）",
                        43 => "已安装但已脱机/崩溃（错误代码 43）",
                        > 0 => $"已安装但异常（错误代码 {problem}）",
                        _ => "已安装但未启动"
                    };
                }
                else if (info.SudoVdaStatus == "未安装")
                {
                    info.SudoVdaStatus = "已安装但接口未就绪";
                }
            }
        }

        // Steam Streaming Speakers: check active WASAPI render endpoint or started PnP device node.
        bool steamEndpoint = info.AudioDevices.Any(a =>
            a.Contains("Steam Streaming Speakers", StringComparison.OrdinalIgnoreCase));
        if (steamEndpoint)
        {
            info.SteamAudioInstalled = true;
            info.SteamAudioStatus = "已就绪";
        }
        else
        {
            var (present, started, problem) = Win32Interop.ProbePnpDriverByHardwareId(
                Win32Interop.GuidDevClassMedia, "ROOT\\SteamStreamingSpeakers");
            info.SteamAudioInstalled = present && started;
            info.SteamAudioStatus = !present
                ? "未安装"
                : (started ? "已就绪" : $"已安装但未启用（状态码 {problem}）");
        }

        // VirtualPTP: check named pipe or started UMDF HID device node.
        if (Win32Interop.IsNamedPipeAvailable(@"\\.\pipe\T650VirtualPtpPipe"))
        {
            info.VirtualPtpInstalled = true;
            info.VirtualPtpStatus = "已就绪";
        }
        else
        {
            var (present, started, problem) = Win32Interop.ProbePnpDriverByHardwareId(
                Win32Interop.GuidDevClassHidClass, "Root\\T650VirtualPtp");
            info.VirtualPtpInstalled = present && started;
            info.VirtualPtpStatus = !present
                ? "未安装"
                : (started ? "已就绪" : $"已安装但未就绪（状态码 {problem}）");
        }
    }

    // ---- ADB Android device probing (in-place merge preserves existing DeviceProfile instances) ----

    public static async Task<List<DeviceProfile>> ProbeAndMergeDevicesAsync(DeviceRegistryFile registry)
    {
        foreach (var d in registry.Devices) d.IsConnected = false;

        var (rc, devOut) = await RunProcessAsync(FindAdbExecutable(), "devices -l", 6000).ConfigureAwait(false);
        if (rc != 0) return registry.Devices;

        var serials = new List<string>();
        foreach (var rawLine in devOut.Split('\n'))
        {
            var line = rawLine.Trim();
            if (string.IsNullOrEmpty(line) || line.StartsWith("List of") || line.StartsWith("*")) continue;
            var parts = line.Split(' ', StringSplitOptions.RemoveEmptyEntries);
            if (parts.Length >= 2 && parts[1] == "device")
            {
                serials.Add(parts[0]);
            }
        }

        var hostUsbSpeeds = await Task.Run(Win32Interop.ProbeUsbDeviceSpeedsBySerial).ConfigureAwait(false);

        foreach (var serial in serials)
        {
            hostUsbSpeeds.TryGetValue(serial, out var hostSpeed);
            var probed = await ProbeSingleDeviceAsync(serial, hostSpeed).ConfigureAwait(false);
            if (probed is null) continue;

            var existing = registry.Devices.FirstOrDefault(d =>
                string.Equals(d.Serial, serial, StringComparison.OrdinalIgnoreCase));

            if (existing is not null)
            {
                existing.Model = probed.Model;
                existing.MarketName = probed.MarketName;
                if (string.IsNullOrWhiteSpace(existing.DisplayName)) existing.DisplayName = probed.DisplayName;
                if (string.IsNullOrWhiteSpace(existing.MonitorGuid)) existing.MonitorGuid = probed.MonitorGuid;
                existing.AndroidVersion = probed.AndroidVersion;
                existing.UsbSpeed = probed.UsbSpeed;
                existing.IsWireless = probed.IsWireless;
                existing.WifiPhyMbps = probed.WifiPhyMbps;
                existing.WifiStandard = probed.WifiStandard;
                existing.WifiFrequencyMhz = probed.WifiFrequencyMhz;
                existing.NativeWidth = probed.NativeWidth;
                existing.NativeHeight = probed.NativeHeight;
                existing.DensityDpi = probed.DensityDpi;
                existing.PhysicalWidthMm = probed.PhysicalWidthMm;
                existing.PhysicalHeightMm = probed.PhysicalHeightMm;
                existing.CurrentRefreshHz = probed.CurrentRefreshHz;
                existing.SupportedRefreshRates = probed.SupportedRefreshRates;
                existing.SupportsHdr = probed.SupportsHdr;
                existing.HdrFormats = probed.HdrFormats;
                existing.MaxLuminanceNits = probed.MaxLuminanceNits;
                existing.ColorDepthBits = probed.ColorDepthBits;
                existing.Resolutions = probed.Resolutions;
                existing.LastSeenUtc = DateTime.UtcNow;
                existing.IsConnected = true;
                existing.ClientApkInstalled = probed.ClientApkInstalled;
                existing.ClientApkVersionName = probed.ClientApkVersionName;
                existing.ClientApkVersionCode = probed.ClientApkVersionCode;
            }
            else
            {
                probed.IsConnected = true;
                registry.Devices.Insert(0, probed);
            }
        }

        ProfileHelper.SaveRegistry(registry);
        return registry.Devices;
    }

    private static async Task<DeviceProfile?> ProbeSingleDeviceAsync(
        string serial,
        Win32Interop.UsbConnectionSpeed hostUsbSpeed = Win32Interop.UsbConnectionSpeed.Unknown)
    {
        bool isWireless = IsWirelessAdbSerial(serial);
        string linkProbeSnippet = isWireless
            ? "dumpsys wifi 2>/dev/null | grep -E 'mWifiInfo|Link speed|Wi-?Fi standard|Frequency' | head -n 4; "
            : "for f in /sys/class/udc/*/current_speed; do s=$(cat \\\"$f\\\" 2>/dev/null); case \\\"$s\\\" in super-speed*|high-speed*|full-speed*|low-speed*) echo SPEED=$s; break;; esac; done; ";

        var cmd = $"-s \"{serial}\" shell \"" +
                  "echo MARKET=$(getprop ro.product.marketname); " +
                  "echo MODEL=$(getprop ro.product.model); " +
                  "echo BRAND=$(getprop ro.product.manufacturer); " +
                  "echo ANDROID=$(getprop ro.build.version.release); " +
                  linkProbeSnippet +
                  "wm size; wm density; " +
                  "dumpsys package org.pyrowave.usbdisplay | grep -E 'versionCode=|versionName=' | head -n 2; " +
                  "dumpsys display | grep -E 'DisplayModeRecord|desiredMaxLuminance|mHdrCapabilities|mBrightnessLevelsNits' | head -n 14\"";

        var (rc, output) = await RunProcessAsync(FindAdbExecutable(), cmd, 8000).ConfigureAwait(false);
        if (rc != 0 && string.IsNullOrWhiteSpace(output)) return null;

        string market = "", model = "", brand = "", android = "", speed = "";
        int wifiPhyMbps = 0, wifiRxMbps = 0, wifiFreqMhz = 0;
        string wifiStdRaw = "";
        int physW = 1920, physH = 1080, dpi = 320;
        bool apkInstalled = false;
        string apkVerName = "";
        int apkVerCode = 0;
        var rates = new SortedSet<int>();
        var hdrFormats = new HashSet<string>();
        int maxNits = 0;

        foreach (var rawLine in output.Split('\n'))
        {
            var line = rawLine.Trim();
            if (line.StartsWith("MARKET=")) market = line["MARKET=".Length..].Trim();
            else if (line.StartsWith("MODEL=")) model = line["MODEL=".Length..].Trim();
            else if (line.StartsWith("BRAND=")) brand = line["BRAND=".Length..].Trim();
            else if (line.StartsWith("ANDROID=")) android = line["ANDROID=".Length..].Trim();
            else if (line.StartsWith("SPEED=")) speed = line["SPEED=".Length..].Trim();
            else if (isWireless && (line.Contains("mWifiInfo") || line.Contains("Link speed", StringComparison.OrdinalIgnoreCase) || line.Contains("Frequency", StringComparison.OrdinalIgnoreCase)))
            {
                var mRx = WifiRxSpeedRegex().Match(line);
                if (mRx.Success && int.TryParse(mRx.Groups[1].Value, NumberStyles.Integer, CultureInfo.InvariantCulture, out var rxVal) && rxVal > 0)
                {
                    wifiRxMbps = Math.Max(wifiRxMbps, rxVal);
                }
                foreach (Match mSpd in WifiLinkSpeedRegex().Matches(line))
                {
                    if (int.TryParse(mSpd.Groups[1].Value, NumberStyles.Integer, CultureInfo.InvariantCulture, out var spdVal) && spdVal > 0)
                    {
                        wifiPhyMbps = Math.Max(wifiPhyMbps, spdVal);
                    }
                }
                var mStd = WifiStandardRegex().Match(line);
                if (mStd.Success && string.IsNullOrEmpty(wifiStdRaw))
                {
                    wifiStdRaw = mStd.Groups[1].Value.Trim().TrimEnd(',');
                }
                var mFreq = WifiFreqRegex().Match(line);
                if (mFreq.Success && int.TryParse(mFreq.Groups[1].Value, NumberStyles.Integer, CultureInfo.InvariantCulture, out var fVal) && fVal > 0)
                {
                    wifiFreqMhz = fVal;
                }
            }
            else if (line.Contains("versionCode="))
            {
                var mc = VersionCodeRegex().Match(line);
                if (mc.Success)
                {
                    apkInstalled = true;
                    apkVerCode = int.Parse(mc.Groups[1].Value, CultureInfo.InvariantCulture);
                }
            }
            else if (line.Contains("versionName="))
            {
                var mv = VersionNameRegex().Match(line);
                if (mv.Success)
                {
                    apkInstalled = true;
                    apkVerName = mv.Groups[1].Value.Trim();
                }
            }
            else if (line.Contains("Physical size:"))
            {
                var m = SizeRegex().Match(line);
                if (m.Success)
                {
                    physW = int.Parse(m.Groups[1].Value, CultureInfo.InvariantCulture);
                    physH = int.Parse(m.Groups[2].Value, CultureInfo.InvariantCulture);
                }
            }
            else if (line.Contains("Physical density:"))
            {
                var m = DigitsRegex().Match(line);
                if (m.Success) dpi = int.Parse(m.Groups[1].Value, CultureInfo.InvariantCulture);
            }
            else if (line.Contains("DisplayModeRecord"))
            {
                var mf = FpsRegex().Match(line);
                if (mf.Success && double.TryParse(mf.Groups[1].Value, CultureInfo.InvariantCulture, out var f))
                {
                    int hz = (int)Math.Round(f);
                    if (hz >= 24 && hz <= 240) rates.Add(hz);
                }
                var mhdr = HdrTypesRegex().Match(line);
                if (mhdr.Success)
                {
                    foreach (var tok in mhdr.Groups[1].Value.Split(',', StringSplitOptions.RemoveEmptyEntries))
                    {
                        if (int.TryParse(tok.Trim(), out var t))
                        {
                            if (t == 1) hdrFormats.Add("Dolby Vision");
                            else if (t == 2) hdrFormats.Add("HDR10");
                            else if (t == 3) hdrFormats.Add("HLG");
                            else if (t == 4) hdrFormats.Add("HDR10+");
                        }
                    }
                }
            }
            else if (line.Contains("mBrightnessLevelsNits="))
            {
                var mArr = BrightnessArrayRegex().Match(line);
                if (mArr.Success)
                {
                    foreach (Match m in DecimalRegex().Matches(mArr.Groups[1].Value))
                    {
                        if (double.TryParse(m.Value, CultureInfo.InvariantCulture, out var nits) && nits <= 10000)
                        {
                            maxNits = Math.Max(maxNits, (int)Math.Round(nits));
                        }
                    }
                }
            }
        }

        if (rates.Count == 0) rates.Add(60);
        int landW = Math.Max(physW, physH);
        int landH = Math.Min(physW, physH);
        int physWidthMm = dpi > 0 ? (int)Math.Round(landW / (double)dpi * 25.4) : 260;
        int physHeightMm = dpi > 0 ? (int)Math.Round(landH / (double)dpi * 25.4) : 170;

        string friendly = !string.IsNullOrWhiteSpace(market)
            ? market
            : (!string.IsNullOrWhiteSpace(brand) && !model.StartsWith(brand, StringComparison.OrdinalIgnoreCase)
                ? $"{brand} {model}"
                : model);
        if (string.IsNullOrWhiteSpace(friendly)) friendly = $"Android ({serial})";

        bool supportsHdr = hdrFormats.Count > 0;
        if (supportsHdr && maxNits < 400) maxNits = 800;

        int effectiveWifiPhy = wifiRxMbps > 0 ? wifiRxMbps : wifiPhyMbps;
        string wifiStandard = isWireless ? FormatWifiStandard(wifiStdRaw, wifiFreqMhz) : "";
        string usbLabel = isWireless
            ? FormatWirelessSpeedLabel(wifiStandard, effectiveWifiPhy, wifiFreqMhz)
            : FormatUsbSpeedLabel(hostUsbSpeed, speed);

        return new DeviceProfile
        {
            Serial = serial,
            Model = model,
            MarketName = friendly,
            DisplayName = friendly,
            MonitorGuid = ProfileHelper.DeriveStableGuid(serial).ToString("D"),
            AndroidVersion = android,
            UsbSpeed = usbLabel,
            IsWireless = isWireless,
            WifiPhyMbps = effectiveWifiPhy,
            WifiStandard = wifiStandard,
            WifiFrequencyMhz = wifiFreqMhz,
            NativeWidth = landW,
            NativeHeight = landH,
            DensityDpi = dpi,
            PhysicalWidthMm = physWidthMm,
            PhysicalHeightMm = physHeightMm,
            CurrentRefreshHz = rates.Contains(120) ? 120 : rates.Max,
            SupportedRefreshRates = rates.ToList(),
            SupportsHdr = supportsHdr,
            HdrFormats = hdrFormats.OrderBy(x => x).ToList(),
            MaxLuminanceNits = supportsHdr ? maxNits : 0,
            ColorDepthBits = supportsHdr ? 10 : 8,
            LastSeenUtc = DateTime.UtcNow,
            ClientApkInstalled = apkInstalled,
            ClientApkVersionName = apkVerName,
            ClientApkVersionCode = apkVerCode,
            Resolutions = ProfileHelper.BuildResolutions(landW, landH)
        };
    }

    private static string FormatWifiStandard(string raw, int freqMhz)
    {
        string s = raw.Trim().ToLowerInvariant();
        if (s is "11be" or "8" or "eht") return "Wi-Fi 7";
        if (s is "11ax" or "6" or "he") return freqMhz >= 5925 ? "Wi-Fi 6E" : "Wi-Fi 6";
        if (s is "11ac" or "5" or "vht") return "Wi-Fi 5";
        if (s is "11n" or "4" or "ht") return "Wi-Fi 4";
        if (s is "11a" or "11g" or "11b" or "1") return "Wi-Fi";
        if (freqMhz >= 5925) return "Wi-Fi 6E/7";
        return "Wi-Fi";
    }

    private static string FormatWirelessSpeedLabel(string wifiStandard, int phyMbps, int freqMhz)
    {
        string std = string.IsNullOrWhiteSpace(wifiStandard) ? "Wi-Fi" : wifiStandard;
        string band = freqMhz >= 5925 ? "6GHz" : (freqMhz >= 4900 ? "5GHz" : (freqMhz >= 2400 ? "2.4GHz" : ""));
        if (phyMbps > 0)
        {
            return string.IsNullOrEmpty(band)
                ? $"无线 ADB · {std} ({phyMbps} Mbps PHY)"
                : $"无线 ADB · {std} {band} ({phyMbps} Mbps PHY)";
        }
        return string.IsNullOrEmpty(band)
            ? $"无线 ADB ({std})"
            : $"无线 ADB · {std} {band}";
    }

    private static string FormatUsbSpeedLabel(Win32Interop.UsbConnectionSpeed hostSpeed, string androidUdcSpeed)
    {
        if (hostSpeed != Win32Interop.UsbConnectionSpeed.Unknown)
        {
            return hostSpeed switch
            {
                Win32Interop.UsbConnectionSpeed.SuperSpeedPlus => "USB 3.2 (10+ Gbps)",
                Win32Interop.UsbConnectionSpeed.SuperSpeed => "USB 3.x (5 Gbps)",
                Win32Interop.UsbConnectionSpeed.HighSpeed => "USB 2.0 (480 Mbps)",
                Win32Interop.UsbConnectionSpeed.FullSpeed => "USB 1.1 (12 Mbps)",
                Win32Interop.UsbConnectionSpeed.LowSpeed => "USB 1.0 (1.5 Mbps)",
                _ => "USB 已连接"
            };
        }

        string s = androidUdcSpeed.Trim();
        if (s.StartsWith("super-speed-plus", StringComparison.OrdinalIgnoreCase)) return "USB 3.2 (10+ Gbps)";
        if (s.StartsWith("super-speed", StringComparison.OrdinalIgnoreCase)) return "USB 3.x (5 Gbps)";
        if (s.StartsWith("high-speed", StringComparison.OrdinalIgnoreCase)) return "USB 2.0 (480 Mbps)";
        if (s.StartsWith("full-speed", StringComparison.OrdinalIgnoreCase)) return "USB 1.1 (12 Mbps)";
        if (s.StartsWith("low-speed", StringComparison.OrdinalIgnoreCase)) return "USB 1.0 (1.5 Mbps)";
        return string.IsNullOrEmpty(s) ? "USB 已连接" : s;
    }
}
