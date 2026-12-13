using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Text;
using System.Threading.Tasks;
using PyrowaveDisplay.Native;

namespace PyrowaveDisplay.Services;

internal enum DriverKind
{
    SudoVda,
    SteamAudio,
    VirtualPtp
}

internal readonly record struct ElevatedActionResult(
    bool Success,
    bool Cancelled,
    bool RebootRequired,
    string Message,
    string DetailLog);

/// <summary>
/// Handles on-demand UAC elevation by re-invoking the current executable with --elevated-action
/// via ShellExecute "runas" (so the Windows UAC dialog clearly attributes the request to PyrowaveDisplay),
/// or executing directly when already running elevated.
/// </summary>
internal static class ElevationService
{
    private const string ElevatedFlag = "--elevated-action";
    private const string ActionInstallDriver = "install-driver";
    private const string ActionAutoStartEnable = "autostart-enable";
    private const string ActionAutoStartDisable = "autostart-disable";
    private const string AutoStartTaskName = "PyrowaveDisplayAutoStart";
    private const int ErrorCancelled = 1223;

    public static bool IsElevated => Win32Interop.IsProcessElevated();

    public static string GetDriverDisplayName(DriverKind kind) => kind switch
    {
        DriverKind.SudoVda => "SudoVDA 虚拟显示器驱动",
        DriverKind.SteamAudio => "Steam 虚拟音频驱动",
        DriverKind.VirtualPtp => "VirtualPTP 精密触控板驱动",
        _ => "驱动"
    };

    public static string? FindDriverInstallScript(DriverKind kind)
    {
        string subPath = kind switch
        {
            DriverKind.SudoVda => Path.Combine("drivers", "sudovda", "install.ps1"),
            DriverKind.SteamAudio => Path.Combine("drivers", "steam-audio", "install.ps1"),
            DriverKind.VirtualPtp => Path.Combine("drivers", "virtualptp", "install.ps1"),
            _ => ""
        };
        if (string.IsNullOrEmpty(subPath)) return null;

        var dir = new DirectoryInfo(AppContext.BaseDirectory);
        for (int depth = 0; depth < 8 && dir is not null; depth++, dir = dir.Parent)
        {
            var candidate = Path.Combine(dir.FullName, subPath);
            if (File.Exists(candidate)) return candidate;
        }
        return null;
    }

    /// <summary>
    /// Invoked at the very start of Program.Main before acquiring the single-instance mutex.
    /// Returns true if this process was launched as an elevated helper worker and has finished.
    /// </summary>
    public static bool TryHandleElevatedCli(string[] args, out int exitCode)
    {
        exitCode = 0;
        if (args.Length < 2 || !string.Equals(args[0], ElevatedFlag, StringComparison.OrdinalIgnoreCase))
            return false;

        string action = args[1];
        string? resultFile = GetArgValue(args, "--result-file");
        string? scriptPath = GetArgValue(args, "--script");
        string? targetExe = GetArgValue(args, "--target-exe");

        ElevatedActionResult result = action switch
        {
            ActionInstallDriver => ExecuteInstallScriptSync(scriptPath),
            ActionAutoStartEnable => ExecuteAutoStartTaskSync(enable: true, targetExe),
            ActionAutoStartDisable => ExecuteAutoStartTaskSync(enable: false, targetExe),
            _ => new ElevatedActionResult(false, false, false, $"未知管理员任务: {action}", "")
        };

        if (!string.IsNullOrWhiteSpace(resultFile))
        {
            WriteResultFile(resultFile, result);
        }

        exitCode = result.Success ? 0 : 1;
        return true;
    }

    public static Task<ElevatedActionResult> InstallDriverAsync(DriverKind kind)
    {
        string name = GetDriverDisplayName(kind);
        string? scriptPath = FindDriverInstallScript(kind);
        if (string.IsNullOrEmpty(scriptPath))
        {
            return Task.FromResult(new ElevatedActionResult(
                false, false, false,
                $"未找到 {name} 安装脚本（请检查 drivers 目录是否完整）",
                ""));
        }

        return RunPrivilegedAsync(
            ActionInstallDriver,
            inProcessAction: () => ExecuteInstallScriptSync(scriptPath),
            extraArgs: ["--script", scriptPath]);
    }

    public static Task<ElevatedActionResult> SetAutoStartTaskAsync(bool enable, string? targetExe)
    {
        string action = enable ? ActionAutoStartEnable : ActionAutoStartDisable;
        string[] extra = enable && !string.IsNullOrWhiteSpace(targetExe)
            ? ["--target-exe", targetExe]
            : [];

        return RunPrivilegedAsync(
            action,
            inProcessAction: () => ExecuteAutoStartTaskSync(enable, targetExe),
            extraArgs: extra);
    }

    private static async Task<ElevatedActionResult> RunPrivilegedAsync(
        string action,
        Func<ElevatedActionResult> inProcessAction,
        string[] extraArgs)
    {
        if (IsElevated)
        {
            return await Task.Run(inProcessAction).ConfigureAwait(false);
        }

        var exePath = Environment.ProcessPath;
        if (string.IsNullOrWhiteSpace(exePath) || !File.Exists(exePath))
        {
            return new ElevatedActionResult(false, false, false, "无法定位当前可执行文件以发起 UAC 提权", "");
        }

        string resultFile = Path.Combine(Path.GetTempPath(), $"pyrowave-uac-{Guid.NewGuid():N}.txt");
        try
        {
            var argList = new List<string> { ElevatedFlag, action, "--result-file", resultFile };
            argList.AddRange(extraArgs);

            var psi = new ProcessStartInfo
            {
                FileName = exePath,
                Arguments = BuildCommandLine(argList),
                UseShellExecute = true,
                Verb = "runas",
                WindowStyle = ProcessWindowStyle.Hidden
            };

            Process? proc;
            try
            {
                proc = Process.Start(psi);
            }
            catch (Win32Exception ex) when (ex.NativeErrorCode == ErrorCancelled)
            {
                return new ElevatedActionResult(false, Cancelled: true, false, "已取消管理员权限授权", "");
            }
            catch (Exception ex)
            {
                return new ElevatedActionResult(false, false, false, $"无法发起管理员权限请求：{ex.Message}", "");
            }

            if (proc is null)
            {
                return new ElevatedActionResult(false, false, false, "无法启动管理员提权进程", "");
            }

            using (proc)
            {
                await proc.WaitForExitAsync().ConfigureAwait(false);
                if (TryReadResultFile(resultFile, out var parsed))
                {
                    return parsed;
                }

                return proc.ExitCode == 0
                    ? new ElevatedActionResult(true, false, false, "管理员操作已完成", "")
                    : new ElevatedActionResult(false, false, false, $"管理员操作失败（退出码 {proc.ExitCode}）", "");
            }
        }
        finally
        {
            try { if (File.Exists(resultFile)) File.Delete(resultFile); } catch { }
        }
    }

    private static ElevatedActionResult ExecuteInstallScriptSync(string? scriptPath)
    {
        if (string.IsNullOrWhiteSpace(scriptPath) || !File.Exists(scriptPath))
        {
            return new ElevatedActionResult(false, false, false, "驱动安装脚本不存在", "");
        }

        string workDir = Path.GetDirectoryName(scriptPath) ?? AppContext.BaseDirectory;
        bool isSudoVda = scriptPath.Contains("sudovda", StringComparison.OrdinalIgnoreCase);

        if (isSudoVda)
        {
            return ExecuteSudoVdaInstallOrRepairSync(scriptPath, workDir);
        }

        string psArgs = $"-NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"{scriptPath}\"";
        var (exitCode, output) = RunHiddenToolSync("powershell.exe", psArgs, workDir, timeoutMs: 180_000);

        bool rebootRequired = exitCode == 3010
            || output.Contains("reboot is required", StringComparison.OrdinalIgnoreCase)
            || output.Contains("需要重启", StringComparison.OrdinalIgnoreCase);

        if (exitCode == 0 || exitCode == 3010)
        {
            string msg = rebootRequired ? "驱动安装完成，重启电脑后生效" : "驱动安装成功";
            return new ElevatedActionResult(true, false, rebootRequired, msg, output);
        }

        string tail = ExtractErrorSummary(output, $"安装脚本退出码 {exitCode}");
        return new ElevatedActionResult(false, false, false, tail, output);
    }

    private static ElevatedActionResult ExecuteSudoVdaInstallOrRepairSync(string scriptPath, string workDir)
    {
        const string sudoHwId = "root\\sudomaker\\sudovda";
        const string displayClassGuid = "{4D36E968-E325-11CE-BFC1-08002BE10318}";
        var log = new StringBuilder();

        static bool IsSudoVdaHealthy(out bool present, out uint problem)
        {
            var (p, started, prob) = Win32Interop.ProbePnpDriverByHardwareId(Win32Interop.GuidDevClassDisplay, sudoHwId);
            present = p;
            problem = prob;
            return p && started && prob == 0;
        }

        // Case 1: SudoVDA device node already exists but is crashed (Code 43) or disabled (Code 22).
        // Upstream install.ps1 skips when Driver Store already has >=1.10.9.289, so repair the PnP node directly.
        if (!IsSudoVdaHealthy(out bool prePresent, out uint preProblem) && prePresent)
        {
            log.AppendLine($"[SudoVDA] 检测到已有设备节点异常 (problem={preProblem})，尝试启用并重启设备节点...");
            string restartScript = """
                $devs = @(Get-PnpDevice -Class Display -ErrorAction SilentlyContinue | Where-Object {
                    $hw = (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName 'DEVPKEY_Device_HardwareIds' -ErrorAction SilentlyContinue).Data
                    $hw -and (($hw -join ',') -match 'sudomaker\\sudovda')
                })
                foreach ($d in $devs) {
                    Write-Output ("Restarting " + $d.InstanceId + " (Status=" + $d.Status + ")")
                    pnputil /enable-device $d.InstanceId 2>&1 | Out-String | Write-Output
                    pnputil /restart-device $d.InstanceId 2>&1 | Out-String | Write-Output
                }
                """;
            string encoded = Convert.ToBase64String(Encoding.Unicode.GetBytes(restartScript));
            var (_, restartOut) = RunHiddenToolSync(
                "powershell.exe",
                $"-NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand {encoded}",
                workDir,
                timeoutMs: 30_000);
            if (!string.IsNullOrWhiteSpace(restartOut)) log.AppendLine(restartOut);

            System.Threading.Thread.Sleep(1500);
            if (IsSudoVdaHealthy(out _, out _))
            {
                return new ElevatedActionResult(true, false, false, "已重启并修复 SudoVDA 虚拟显示器驱动", log.ToString());
            }

            log.AppendLine("[SudoVDA] 仅重启节点未能恢复，尝试通过 nefconc 重建设备节点...");
            if (TryRebuildSudoVdaNode(workDir, sudoHwId, displayClassGuid, log))
            {
                System.Threading.Thread.Sleep(1500);
                if (IsSudoVdaHealthy(out _, out _))
                {
                    return new ElevatedActionResult(true, false, false, "已重建并修复 SudoVDA 虚拟显示器驱动", log.ToString());
                }
            }
        }

        // Case 2: Standard upstream install.ps1 flow.
        string psArgs = $"-NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"{scriptPath}\"";
        var (exitCode, output) = RunHiddenToolSync("powershell.exe", psArgs, workDir, timeoutMs: 180_000);
        if (!string.IsNullOrWhiteSpace(output)) log.AppendLine(output);

        bool rebootRequired = exitCode == 3010
            || output.Contains("reboot is required", StringComparison.OrdinalIgnoreCase)
            || output.Contains("需要重启", StringComparison.OrdinalIgnoreCase);

        if (exitCode == 0 || exitCode == 3010)
        {
            System.Threading.Thread.Sleep(1000);
            if (IsSudoVdaHealthy(out _, out _))
            {
                string msg = rebootRequired ? "驱动安装完成，重启电脑后生效" : "驱动安装成功";
                return new ElevatedActionResult(true, false, rebootRequired, msg, log.ToString());
            }

            // If install.ps1 skipped because Driver Store already had an equal/newer INF while the
            // device node is missing or broken, force-rebuild the device node with nefconc.
            if (!rebootRequired)
            {
                log.AppendLine("[SudoVDA] 安装脚本完成但设备节点仍未就绪，尝试重建虚拟显示器设备节点...");
                if (TryRebuildSudoVdaNode(workDir, sudoHwId, displayClassGuid, log))
                {
                    System.Threading.Thread.Sleep(1500);
                    if (IsSudoVdaHealthy(out _, out _))
                    {
                        return new ElevatedActionResult(true, false, false, "已重建并修复 SudoVDA 虚拟显示器驱动", log.ToString());
                    }
                }
            }

            if (rebootRequired)
            {
                return new ElevatedActionResult(true, false, true, "驱动已安装，请重启电脑以激活 SudoVDA", log.ToString());
            }

            IsSudoVdaHealthy(out bool postPresent, out uint postProb);
            string failMsg = postPresent
                ? $"SudoVDA 驱动节点仍处于异常状态（错误代码 {postProb}），建议重启电脑后再试"
                : "SudoVDA 驱动包已在系统存储中，但虚拟显示设备节点未能启动，建议重启电脑后再试";
            return new ElevatedActionResult(false, false, false, failMsg, log.ToString());
        }

        string tail = ExtractErrorSummary(output, $"安装脚本退出码 {exitCode}");
        return new ElevatedActionResult(false, false, false, tail, log.ToString());
    }

    private static bool TryRebuildSudoVdaNode(string workDir, string hardwareId, string classGuid, StringBuilder log)
    {
        string nefconc = Path.Combine(workDir, "nefconc.exe");
        string infPath = Path.Combine(workDir, "SudoVDA.inf");
        if (!File.Exists(nefconc) || !File.Exists(infPath))
        {
            log.AppendLine("[SudoVDA] 缺少 nefconc.exe 或 SudoVDA.inf，无法重建设备节点");
            return false;
        }

        var (rmRc, rmOut) = RunHiddenToolSync(
            nefconc,
            $"--remove-device-node --hardware-id {hardwareId} --class-guid {classGuid}",
            workDir,
            timeoutMs: 30_000);
        log.AppendLine($"[nefconc remove rc={rmRc}] {rmOut}");

        System.Threading.Thread.Sleep(500);

        var (crRc, crOut) = RunHiddenToolSync(
            nefconc,
            $"--create-device-node --class-name Display --class-guid {classGuid} --hardware-id {hardwareId}",
            workDir,
            timeoutMs: 30_000);
        log.AppendLine($"[nefconc create rc={crRc}] {crOut}");
        if (crRc != 0) return false;

        var (inRc, inOut) = RunHiddenToolSync(
            nefconc,
            "--install-driver --inf-path SudoVDA.inf",
            workDir,
            timeoutMs: 60_000);
        log.AppendLine($"[nefconc install rc={inRc}] {inOut}");
        return inRc == 0 || inRc == 3010;
    }

    private static ElevatedActionResult ExecuteAutoStartTaskSync(bool enable, string? targetExe)
    {
        string args;
        if (enable)
        {
            if (string.IsNullOrWhiteSpace(targetExe))
                return new ElevatedActionResult(false, false, false, "无法获取当前程序路径", "");

            string tr = $"\\\"{targetExe}\\\" --minimized";
            args = $"/Create /TN {AutoStartTaskName} /TR \"{tr}\" /SC ONLOGON /RL HIGHEST /F";
        }
        else
        {
            args = $"/Delete /TN {AutoStartTaskName} /F";
        }

        var (exitCode, output) = RunHiddenToolSync("schtasks.exe", args, AppContext.BaseDirectory, timeoutMs: 15_000);
        if (exitCode == 0)
        {
            return new ElevatedActionResult(true, false, false,
                enable ? "已创建高权限开机自启任务" : "已移除开机自启任务", output);
        }

        if (!enable && (output.Contains("cannot find", StringComparison.OrdinalIgnoreCase) ||
                        output.Contains("找不到", StringComparison.OrdinalIgnoreCase)))
        {
            return new ElevatedActionResult(true, false, false, "未发现已有自启任务", output);
        }

        string detail = ExtractErrorSummary(output, $"schtasks 退出码 {exitCode}");
        return new ElevatedActionResult(false, false, false, detail, output);
    }

    private static (int ExitCode, string Output) RunHiddenToolSync(
        string fileName, string arguments, string workingDirectory, int timeoutMs)
    {
        try
        {
            var psi = new ProcessStartInfo
            {
                FileName = fileName,
                Arguments = arguments,
                WorkingDirectory = workingDirectory,
                UseShellExecute = false,
                CreateNoWindow = true,
                RedirectStandardOutput = true,
                RedirectStandardError = true
            };

            using var proc = Process.Start(psi);
            if (proc is null) return (-1, $"无法启动 {fileName}");

            var stdoutTask = proc.StandardOutput.ReadToEndAsync();
            var stderrTask = proc.StandardError.ReadToEndAsync();

            if (!proc.WaitForExit(timeoutMs))
            {
                try { proc.Kill(true); } catch { }
                return (-2, $"{fileName} 执行超时");
            }

            string stdout = stdoutTask.GetAwaiter().GetResult().Trim();
            string stderr = stderrTask.GetAwaiter().GetResult().Trim();
            string combined = string.IsNullOrEmpty(stderr)
                ? stdout
                : (string.IsNullOrEmpty(stdout) ? stderr : stdout + Environment.NewLine + stderr);
            return (proc.ExitCode, combined);
        }
        catch (Exception ex)
        {
            return (-1, ex.Message);
        }
    }

    private static string ExtractErrorSummary(string output, string fallback)
    {
        if (string.IsNullOrWhiteSpace(output)) return fallback;
        var lines = output.Split(['\r', '\n'], StringSplitOptions.RemoveEmptyEntries);
        for (int i = lines.Length - 1; i >= 0; i--)
        {
            string line = lines[i].Trim();
            if (line.Length == 0 || line.StartsWith("At ", StringComparison.Ordinal) || line.StartsWith("+ ", StringComparison.Ordinal))
                continue;
            return line.Length > 180 ? line[..180] + "..." : line;
        }
        return fallback;
    }

    private static string? GetArgValue(string[] args, string flag)
    {
        for (int i = 0; i < args.Length - 1; i++)
        {
            if (string.Equals(args[i], flag, StringComparison.OrdinalIgnoreCase))
                return args[i + 1];
        }
        return null;
    }

    private static string BuildCommandLine(IEnumerable<string> args)
    {
        var sb = new StringBuilder();
        foreach (var a in args)
        {
            if (sb.Length > 0) sb.Append(' ');
            AppendQuotedWindowsArg(sb, a);
        }
        return sb.ToString();
    }

    private static void AppendQuotedWindowsArg(StringBuilder sb, string arg)
    {
        sb.Append('"');
        int backslashes = 0;
        foreach (char ch in arg)
        {
            if (ch == '\\')
            {
                backslashes++;
            }
            else if (ch == '"')
            {
                sb.Append('\\', backslashes * 2 + 1);
                sb.Append('"');
                backslashes = 0;
            }
            else
            {
                if (backslashes > 0)
                {
                    sb.Append('\\', backslashes);
                    backslashes = 0;
                }
                sb.Append(ch);
            }
        }
        if (backslashes > 0)
        {
            sb.Append('\\', backslashes * 2);
        }
        sb.Append('"');
    }

    private static void WriteResultFile(string path, ElevatedActionResult result)
    {
        try
        {
            var sb = new StringBuilder();
            sb.AppendLine(result.Success ? "OK" : "ERR");
            sb.AppendLine(result.RebootRequired ? "REBOOT=1" : "REBOOT=0");
            sb.AppendLine(result.Message.Replace('\r', ' ').Replace('\n', ' '));
            if (!string.IsNullOrEmpty(result.DetailLog))
            {
                sb.Append(result.DetailLog);
            }
            File.WriteAllText(path, sb.ToString(), new UTF8Encoding(false));
        }
        catch { }
    }

    private static bool TryReadResultFile(string path, out ElevatedActionResult result)
    {
        result = default;
        try
        {
            if (!File.Exists(path)) return false;
            var lines = File.ReadAllLines(path, Encoding.UTF8);
            if (lines.Length < 3) return false;
            bool ok = string.Equals(lines[0].Trim(), "OK", StringComparison.Ordinal);
            bool reboot = string.Equals(lines[1].Trim(), "REBOOT=1", StringComparison.Ordinal);
            string msg = lines[2].Trim();
            string detail = lines.Length > 3 ? string.Join(Environment.NewLine, lines[3..]) : "";
            result = new ElevatedActionResult(ok, false, reboot, msg, detail);
            return true;
        }
        catch
        {
            return false;
        }
    }
}
