using System;
using System.ComponentModel;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.IO.Compression;
using System.Net;
using System.Net.Http;
using System.Reflection;
using System.Text;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;
using PyrowaveDisplay.Models;

namespace PyrowaveDisplay.Services;

internal enum UpdateChannel
{
    GitHub = 0,
    Ghfast = 1
}

internal sealed class UpdateCheckResult
{
    public bool Success { get; init; }
    public bool HasUpdate { get; init; }
    public string CurrentVersion { get; init; } = UpdateService.CurrentVersionString;
    public string LatestVersion { get; init; } = "";
    public string TagName { get; init; } = "";
    public string ReleaseName { get; init; } = "";
    public string ReleaseNotes { get; init; } = "";
    public string HtmlUrl { get; init; } = UpdateService.ReleasesPageUrl;
    public string PublishedAtText { get; init; } = "";
    public string DownloadUrl { get; init; } = "";
    public string AssetName { get; init; } = "";
    public long AssetSizeBytes { get; init; }
    public string ErrorMessage { get; init; } = "";

    public bool HasDownloadAsset => !string.IsNullOrWhiteSpace(DownloadUrl);
    public string LatestDisplayVersion => string.IsNullOrWhiteSpace(LatestVersion) ? TagName : $"v{LatestVersion}";
}

internal readonly record struct UpdateDownloadProgress(
    string Phase,
    long BytesReceived,
    long TotalBytes,
    double BytesPerSecond);

internal static class UpdateService
{
    public const string RepoOwner = "ixuan789";
    public const string RepoName = "PyrowaveDisplay";
    public const string RepoUrl = "https://github.com/ixuan789/PyrowaveDisplay";
    public const string ReleasesPageUrl = "https://github.com/ixuan789/PyrowaveDisplay/releases";
    public const string LatestReleaseApiUrl = "https://api.github.com/repos/ixuan789/PyrowaveDisplay/releases/latest";
    public const string GhfastPrefix = "https://ghfast.top/";
    public const string LatestReleaseWebUrl = "https://github.com/ixuan789/PyrowaveDisplay/releases/latest";

    private static readonly Lazy<string> s_currentVersionString = new(ReadAssemblyVersionString);
    private static readonly HttpClient s_http = CreateHttpClient(allowAutoRedirect: true);
    private static readonly HttpClient s_httpNoRedirect = CreateHttpClient(allowAutoRedirect: false);

    public static string CurrentVersionString => s_currentVersionString.Value;
    public static string DisplayVersion => $"v{CurrentVersionString}";

    public static string ResolveDownloadUrl(string rawDownloadUrl, UpdateChannel channel)
    {
        if (string.IsNullOrWhiteSpace(rawDownloadUrl)) return "";
        if (channel == UpdateChannel.Ghfast &&
            !rawDownloadUrl.StartsWith(GhfastPrefix, StringComparison.OrdinalIgnoreCase) &&
            (rawDownloadUrl.StartsWith("https://github.com/", StringComparison.OrdinalIgnoreCase) ||
             rawDownloadUrl.StartsWith("http://github.com/", StringComparison.OrdinalIgnoreCase)))
        {
            return GhfastPrefix + rawDownloadUrl;
        }
        return rawDownloadUrl;
    }

    public static string GetChannelDisplayName(UpdateChannel channel) => channel switch
    {
        UpdateChannel.Ghfast => "ghfast.top 镜像加速",
        _ => "GitHub 官方"
    };

    private static string ReadAssemblyVersionString()
    {
        var asm = typeof(UpdateService).Assembly;
        var info = asm.GetCustomAttribute<AssemblyInformationalVersionAttribute>()?.InformationalVersion;
        if (!string.IsNullOrWhiteSpace(info))
        {
            int plus = info.IndexOf('+');
            string cleaned = (plus >= 0 ? info[..plus] : info).Trim();
            if (cleaned.StartsWith("v", StringComparison.OrdinalIgnoreCase))
                cleaned = cleaned[1..];
            if (!string.IsNullOrWhiteSpace(cleaned))
                return cleaned;
        }

        var v = asm.GetName().Version;
        if (v is not null)
        {
            return v.Build >= 0 ? $"{v.Major}.{v.Minor}.{v.Build}" : $"{v.Major}.{v.Minor}.0";
        }
        return "1.1.0";
    }

    private static HttpClient CreateHttpClient(bool allowAutoRedirect)
    {
        var handler = new SocketsHttpHandler
        {
            AutomaticDecompression = DecompressionMethods.GZip | DecompressionMethods.Deflate,
            AllowAutoRedirect = allowAutoRedirect,
            UseProxy = true,
            PooledConnectionLifetime = TimeSpan.FromMinutes(2)
        };
        var client = new HttpClient(handler)
        {
            Timeout = Timeout.InfiniteTimeSpan
        };
        client.DefaultRequestHeaders.UserAgent.ParseAdd($"PyrowaveDisplay/{CurrentVersionString}");
        client.DefaultRequestHeaders.Accept.ParseAdd("application/vnd.github+json");
        client.DefaultRequestHeaders.TryAddWithoutValidation("X-GitHub-Api-Version", "2022-11-28");
        return client;
    }

    public static bool TryParseSemVer(string raw, out Version version, out string prerelease)
    {
        version = new Version(0, 0, 0, 0);
        prerelease = "";
        if (string.IsNullOrWhiteSpace(raw)) return false;

        string s = raw.Trim();
        if (s.StartsWith("v", StringComparison.OrdinalIgnoreCase))
            s = s[1..];

        int plusIdx = s.IndexOf('+');
        if (plusIdx >= 0) s = s[..plusIdx];

        int dashIdx = s.IndexOf('-');
        if (dashIdx >= 0)
        {
            prerelease = s[(dashIdx + 1)..].Trim();
            s = s[..dashIdx];
        }

        string[] parts = s.Split('.');
        if (parts.Length < 2 || parts.Length > 4) return false;

        int[] nums = new int[4];
        for (int i = 0; i < parts.Length; i++)
        {
            if (!int.TryParse(parts[i], NumberStyles.None, CultureInfo.InvariantCulture, out int val) || val < 0)
                return false;
            nums[i] = val;
        }

        version = new Version(nums[0], nums[1], nums[2], nums[3]);
        return true;
    }

    public static bool IsNewerVersion(string remoteTagOrVersion, string? currentVersionOverride = null)
    {
        string current = currentVersionOverride ?? CurrentVersionString;
        if (!TryParseSemVer(remoteTagOrVersion, out var remoteVer, out var remotePre)) return false;
        if (!TryParseSemVer(current, out var curVer, out var curPre)) return false;

        int cmp = remoteVer.CompareTo(curVer);
        if (cmp != 0) return cmp > 0;

        // Same numeric version: stable > prerelease
        if (string.IsNullOrEmpty(remotePre) && !string.IsNullOrEmpty(curPre)) return true;
        if (!string.IsNullOrEmpty(remotePre) && string.IsNullOrEmpty(curPre)) return false;
        return string.Compare(remotePre, curPre, StringComparison.OrdinalIgnoreCase) > 0;
    }

    public static string NormalizeVersionLabel(string tag)
    {
        string t = (tag ?? "").Trim();
        if (t.StartsWith("v", StringComparison.OrdinalIgnoreCase)) t = t[1..];
        return t;
    }

    public static async Task<UpdateCheckResult> CheckForUpdateAsync(UpdateChannel channel = UpdateChannel.GitHub, CancellationToken ct = default)
    {
        var apiResult = await CheckViaGitHubApiAsync(ct);
        if (apiResult.Success)
            return apiResult;

        if (channel == UpdateChannel.Ghfast && !ct.IsCancellationRequested)
        {
            var mirrorResult = await CheckViaGhfastRedirectFallbackAsync(ct);
            if (mirrorResult.Success)
                return mirrorResult;
        }

        return apiResult;
    }

    private static async Task<UpdateCheckResult> CheckViaGitHubApiAsync(CancellationToken ct)
    {
        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
        timeoutCts.CancelAfter(TimeSpan.FromSeconds(5));

        try
        {
            using var resp = await s_http.GetAsync(LatestReleaseApiUrl, HttpCompletionOption.ResponseContentRead, timeoutCts.Token);

            if (resp.StatusCode == HttpStatusCode.NotFound)
            {
                return new UpdateCheckResult
                {
                    Success = true,
                    HasUpdate = false,
                    LatestVersion = CurrentVersionString,
                    HtmlUrl = ReleasesPageUrl
                };
            }

            if (resp.StatusCode is HttpStatusCode.Forbidden or HttpStatusCode.TooManyRequests)
            {
                return new UpdateCheckResult
                {
                    Success = false,
                    ErrorMessage = "GitHub API 请求频率受限，请稍后再试或直接打开 Release 页面查看"
                };
            }

            if (!resp.IsSuccessStatusCode)
            {
                return new UpdateCheckResult
                {
                    Success = false,
                    ErrorMessage = $"GitHub 返回异常状态 ({(int)resp.StatusCode})"
                };
            }

            string json = await resp.Content.ReadAsStringAsync(timeoutCts.Token);
            var dto = JsonSerializer.Deserialize(json, AppJsonContext.Default.GitHubReleaseDto);
            if (dto is null || string.IsNullOrWhiteSpace(dto.TagName))
            {
                return new UpdateCheckResult
                {
                    Success = false,
                    ErrorMessage = "未能解析 GitHub 发行版信息"
                };
            }

            GitHubReleaseAssetDto? bestAsset = null;
            foreach (var asset in dto.Assets)
            {
                if (string.IsNullOrWhiteSpace(asset.BrowserDownloadUrl)) continue;
                if (asset.Name.EndsWith(".zip", StringComparison.OrdinalIgnoreCase) &&
                    asset.Name.Contains("win-x64", StringComparison.OrdinalIgnoreCase))
                {
                    bestAsset = asset;
                    break;
                }
            }
            if (bestAsset is null)
            {
                foreach (var asset in dto.Assets)
                {
                    if (!string.IsNullOrWhiteSpace(asset.BrowserDownloadUrl) &&
                        asset.Name.EndsWith(".zip", StringComparison.OrdinalIgnoreCase))
                    {
                        bestAsset = asset;
                        break;
                    }
                }
            }

            string publishedText = "";
            if (DateTimeOffset.TryParse(dto.PublishedAt, CultureInfo.InvariantCulture, DateTimeStyles.AssumeUniversal, out var dtoTime))
            {
                publishedText = dtoTime.ToLocalTime().ToString("yyyy-MM-dd HH:mm", CultureInfo.InvariantCulture);
            }

            string normLatest = NormalizeVersionLabel(dto.TagName);
            bool hasUpdate = !dto.Draft && IsNewerVersion(dto.TagName);

            return new UpdateCheckResult
            {
                Success = true,
                HasUpdate = hasUpdate,
                CurrentVersion = CurrentVersionString,
                LatestVersion = normLatest,
                TagName = dto.TagName,
                ReleaseName = string.IsNullOrWhiteSpace(dto.Name) ? dto.TagName : dto.Name,
                ReleaseNotes = (dto.Body ?? "").Trim(),
                HtmlUrl = string.IsNullOrWhiteSpace(dto.HtmlUrl) ? ReleasesPageUrl : dto.HtmlUrl,
                PublishedAtText = publishedText,
                DownloadUrl = bestAsset?.BrowserDownloadUrl ?? "",
                AssetName = bestAsset?.Name ?? "",
                AssetSizeBytes = bestAsset?.Size ?? 0
            };
        }
        catch (OperationCanceledException) when (!ct.IsCancellationRequested)
        {
            return new UpdateCheckResult
            {
                Success = false,
                ErrorMessage = "连接 GitHub 超时（5 秒），请检查网络或切换更新渠道"
            };
        }
        catch (HttpRequestException ex)
        {
            return new UpdateCheckResult
            {
                Success = false,
                ErrorMessage = $"无法连接 GitHub：{ex.Message}"
            };
        }
        catch (Exception ex)
        {
            return new UpdateCheckResult
            {
                Success = false,
                ErrorMessage = $"检查更新失败：{ex.Message}"
            };
        }
    }

    private static async Task<UpdateCheckResult> CheckViaGhfastRedirectFallbackAsync(CancellationToken ct)
    {
        using var timeoutCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
        timeoutCts.CancelAfter(TimeSpan.FromSeconds(5));

        try
        {
            using var req = new HttpRequestMessage(HttpMethod.Get, GhfastPrefix + LatestReleaseWebUrl);
            using var resp = await s_httpNoRedirect.SendAsync(req, HttpCompletionOption.ResponseHeadersRead, timeoutCts.Token);
            if (resp.StatusCode is not (HttpStatusCode.Found or HttpStatusCode.MovedPermanently or HttpStatusCode.RedirectKeepVerb or HttpStatusCode.TemporaryRedirect))
                return new UpdateCheckResult { Success = false, ErrorMessage = $"镜像检查失败（HTTP {(int)resp.StatusCode}）" };

            string location = resp.Headers.Location?.OriginalString ?? "";
            const string marker = "/releases/tag/";
            int idx = location.IndexOf(marker, StringComparison.OrdinalIgnoreCase);
            if (idx < 0)
                return new UpdateCheckResult { Success = false, ErrorMessage = "未能从镜像解析最新版本号" };

            string tag = location[(idx + marker.Length)..].Trim().TrimEnd('/');
            int q = tag.IndexOfAny(['?', '#']);
            if (q >= 0) tag = tag[..q];
            if (string.IsNullOrWhiteSpace(tag))
                return new UpdateCheckResult { Success = false, ErrorMessage = "未能从镜像解析最新版本号" };

            string normLatest = NormalizeVersionLabel(tag);
            bool hasUpdate = IsNewerVersion(tag);
            string htmlUrl = $"{RepoUrl}/releases/tag/{tag}";
            string downloadUrl = "";
            string assetName = "";
            long assetSize = 0;

            if (hasUpdate)
            {
                string[] candidates =
                [
                    $"PyrowaveDisplay-win-x64-{normLatest}.zip",
                    $"PyrowaveDisplay-win-x64-{tag}.zip",
                    "PyrowaveDisplay-win-x64.zip"
                ];
                foreach (var cand in candidates)
                {
                    string rawCandUrl = $"{RepoUrl}/releases/download/{tag}/{cand}";
                    try
                    {
                        using var headReq = new HttpRequestMessage(HttpMethod.Head, GhfastPrefix + rawCandUrl);
                        using var headResp = await s_http.SendAsync(headReq, HttpCompletionOption.ResponseHeadersRead, timeoutCts.Token);
                        if (headResp.IsSuccessStatusCode)
                        {
                            downloadUrl = rawCandUrl;
                            assetName = cand;
                            assetSize = headResp.Content.Headers.ContentLength ?? 0;
                            break;
                        }
                    }
                    catch { }
                }
            }

            return new UpdateCheckResult
            {
                Success = true,
                HasUpdate = hasUpdate,
                CurrentVersion = CurrentVersionString,
                LatestVersion = normLatest,
                TagName = tag,
                ReleaseName = tag,
                ReleaseNotes = "",
                HtmlUrl = htmlUrl,
                PublishedAtText = "",
                DownloadUrl = downloadUrl,
                AssetName = assetName,
                AssetSizeBytes = assetSize
            };
        }
        catch
        {
            return new UpdateCheckResult { Success = false, ErrorMessage = "ghfast.top 镜像检查超时" };
        }
    }

    public static async Task<(bool Ok, string PayloadDir, string ErrorMessage)> DownloadAndPrepareUpdateAsync(
        UpdateCheckResult update,
        UpdateChannel channel,
        IProgress<UpdateDownloadProgress>? progress,
        CancellationToken ct)
    {
        if (!update.HasDownloadAsset)
            return (false, "", "当前发行版未提供可自动下载的 Windows 压缩包");

        string effectiveUrl = ResolveDownloadUrl(update.DownloadUrl, channel);

        string safeTag = SanitizePathSegment(string.IsNullOrWhiteSpace(update.TagName) ? "latest" : update.TagName);
        string updateRoot = Path.Combine(Path.GetTempPath(), "PyrowaveDisplay-Update", safeTag);
        string assetFileName = string.IsNullOrWhiteSpace(update.AssetName) ? $"PyrowaveDisplay-{safeTag}.zip" : SanitizePathSegment(update.AssetName);
        string partPath = Path.Combine(updateRoot, assetFileName + ".part");
        string zipPath = Path.Combine(updateRoot, assetFileName);
        string stagingDir = Path.Combine(updateRoot, "staging");

        try
        {
            Directory.CreateDirectory(updateRoot);
            if (File.Exists(partPath)) File.Delete(partPath);
            if (File.Exists(zipPath)) File.Delete(zipPath);

            using var connectTimeoutCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            connectTimeoutCts.CancelAfter(TimeSpan.FromSeconds(15));
            using var resp = await s_http.GetAsync(effectiveUrl, HttpCompletionOption.ResponseHeadersRead, connectTimeoutCts.Token);
            if (!resp.IsSuccessStatusCode)
                return (false, "", $"下载更新包失败（HTTP {(int)resp.StatusCode}）");

            long totalBytes = resp.Content.Headers.ContentLength ?? update.AssetSizeBytes;
            long received = 0;
            var sw = Stopwatch.StartNew();
            long lastReportMs = -500;

            await using (var remote = await resp.Content.ReadAsStreamAsync(ct))
            await using (var local = new FileStream(partPath, FileMode.Create, FileAccess.Write, FileShare.None, 81920, useAsync: true))
            {
                byte[] buffer = new byte[81920];
                int read;
                while ((read = await remote.ReadAsync(buffer, ct)) > 0)
                {
                    await local.WriteAsync(buffer.AsMemory(0, read), ct);
                    received += read;

                    long nowMs = sw.ElapsedMilliseconds;
                    if (nowMs - lastReportMs >= 100 || (totalBytes > 0 && received >= totalBytes))
                    {
                        lastReportMs = nowMs;
                        double bps = nowMs > 0 ? received * 1000.0 / nowMs : 0;
                        progress?.Report(new UpdateDownloadProgress("Downloading", received, totalBytes, bps));
                    }
                }
            }

            if (received == 0)
                return (false, "", "下载的更新包为空，请重试或前往 GitHub 手动下载");

            File.Move(partPath, zipPath, overwrite: true);

            progress?.Report(new UpdateDownloadProgress("Extracting", received, totalBytes > 0 ? totalBytes : received, 0));

            string payloadDir = await Task.Run(() =>
            {
                if (Directory.Exists(stagingDir)) Directory.Delete(stagingDir, recursive: true);
                Directory.CreateDirectory(stagingDir);
                ZipFile.ExtractToDirectory(zipPath, stagingDir, overwriteFiles: true);
                return ResolveExtractedPayloadRoot(stagingDir);
            }, ct);

            if (string.IsNullOrEmpty(payloadDir) || !File.Exists(Path.Combine(payloadDir, "PyrowaveDisplay.exe")))
            {
                return (false, "", "更新包中未找到 PyrowaveDisplay.exe，请前往 GitHub 页面手动下载");
            }

            return (true, payloadDir, "");
        }
        catch (OperationCanceledException) when (!ct.IsCancellationRequested)
        {
            TryDeleteFile(partPath);
            return (false, "", "连接下载服务器超时，建议切换更新渠道后重试");
        }
        catch (OperationCanceledException)
        {
            TryDeleteFile(partPath);
            return (false, "", "已取消下载");
        }
        catch (Exception ex)
        {
            TryDeleteFile(partPath);
            return (false, "", $"下载或解压更新包失败：{ex.Message}");
        }
    }

    public static (bool Started, bool Cancelled, string ErrorMessage) LaunchSelfUpdateHelper(string payloadDir)
    {
        string targetDir = Path.TrimEndingDirectorySeparator(Path.GetFullPath(AppContext.BaseDirectory));
        string srcDir = Path.TrimEndingDirectorySeparator(Path.GetFullPath(payloadDir));
        int currentPid = Environment.ProcessId;

        string helperRoot = Path.Combine(Path.GetTempPath(), "PyrowaveDisplay-Update");
        Directory.CreateDirectory(helperRoot);
        string scriptPath = Path.Combine(helperRoot, "apply-update.ps1");
        string logPath = Path.Combine(helperRoot, "last-update.log");

        bool needsElevation = !IsDirectoryWritable(targetDir);

        string script = $$"""
param(
    [int]$WaitPid,
    [string]$SourceDir,
    [string]$TargetDir,
    [string]$LogPath
)

$ErrorActionPreference = 'Continue'
function Write-Log([string]$msg) {
    $line = "[$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')] $msg"
    try { Add-Content -LiteralPath $LogPath -Value $line -Encoding UTF8 } catch {}
}

Write-Log "Starting update: PID=$WaitPid Source=$SourceDir Target=$TargetDir"

$deadline = (Get-Date).AddSeconds(20)
while ((Get-Date) -lt $deadline) {
    $p = Get-Process -Id $WaitPid -ErrorAction SilentlyContinue
    if (-not $p) { break }
    Start-Sleep -Milliseconds 250
}

# Release any bundled adb.exe inside target directory so robocopy can overwrite it cleanly
try {
    $targetPrefix = $TargetDir.TrimEnd('\') + '\'
    Get-CimInstance Win32_Process -Filter "Name='adb.exe'" -ErrorAction SilentlyContinue | ForEach-Object {
        if ($_.ExecutablePath -and $_.ExecutablePath.StartsWith($targetPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
            Write-Log "Stopping bundled adb.exe (PID $($_.ProcessId))"
            Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue
        }
    }
} catch {}

Start-Sleep -Milliseconds 300

& robocopy $SourceDir $TargetDir /E /R:12 /W:1 /NFL /NDL /NJH /NJS /NP /XF "usb-display-devices.json" | Out-Null
$rc = $LASTEXITCODE
Write-Log "Robocopy exit code: $rc"

$exePath = Join-Path $TargetDir "PyrowaveDisplay.exe"
if ($rc -lt 8 -and (Test-Path -LiteralPath $exePath)) {
    Write-Log "Update succeeded, relaunching $exePath"
    try {
        Start-Process -FilePath $exePath -WorkingDirectory $TargetDir
    } catch {
        Write-Log "Relaunch failed: $($_.Exception.Message)"
    }
    try {
        $updateRoot = Join-Path ([System.IO.Path]::GetTempPath()) "PyrowaveDisplay-Update"
        $cur = $SourceDir
        while ($cur -and (Split-Path -Path $cur -Parent)) {
            $pDir = Split-Path -Path $cur -Parent
            if ($pDir.TrimEnd('\').Equals($updateRoot.TrimEnd('\'), [System.StringComparison]::OrdinalIgnoreCase)) {
                Remove-Item -LiteralPath $cur -Recurse -Force -ErrorAction SilentlyContinue
                break
            }
            $cur = $pDir
        }
    } catch {}
    exit 0
}

Write-Log "Update failed (rc=$rc)"
try {
    $ws = New-Object -ComObject WScript.Shell
    $ws.Popup("PyrowaveDisplay 自动更新失败（代码 $rc），请查看日志：$LogPath", 0, "PyrowaveDisplay 更新失败", 16) | Out-Null
} catch {}
exit 1
""";

        try
        {
            File.WriteAllText(scriptPath, script, new UTF8Encoding(encoderShouldEmitUTF8Identifier: true));

            string psArgs =
                $"-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden " +
                $"-File \"{scriptPath}\" -WaitPid {currentPid} -SourceDir \"{srcDir}\" -TargetDir \"{targetDir}\" -LogPath \"{logPath}\"";

            var psi = new ProcessStartInfo("powershell.exe", psArgs)
            {
                UseShellExecute = true,
                WindowStyle = ProcessWindowStyle.Hidden
            };
            if (needsElevation)
            {
                psi.Verb = "runas";
            }

            Process.Start(psi);
            return (true, false, "");
        }
        catch (Win32Exception ex) when (ex.NativeErrorCode == 1223)
        {
            return (false, true, "已取消管理员权限授权");
        }
        catch (Exception ex)
        {
            return (false, false, $"启动更新程序失败：{ex.Message}");
        }
    }

    public static void OpenUrl(string url)
    {
        if (string.IsNullOrWhiteSpace(url)) return;
        try
        {
            Process.Start(new ProcessStartInfo(url) { UseShellExecute = true });
        }
        catch { }
    }

    public static string FormatBytes(long bytes)
    {
        if (bytes <= 0) return "0 B";
        if (bytes < 1024) return $"{bytes} B";
        if (bytes < 1024 * 1024) return $"{bytes / 1024.0:0.0} KB";
        return $"{bytes / (1024.0 * 1024.0):0.0} MB";
    }

    private static string ResolveExtractedPayloadRoot(string stagingDir)
    {
        if (File.Exists(Path.Combine(stagingDir, "PyrowaveDisplay.exe")))
            return stagingDir;

        var subDirs = Directory.GetDirectories(stagingDir);
        if (subDirs.Length == 1 && File.Exists(Path.Combine(subDirs[0], "PyrowaveDisplay.exe")))
            return subDirs[0];

        foreach (var dir in Directory.EnumerateDirectories(stagingDir, "*", SearchOption.AllDirectories))
        {
            if (File.Exists(Path.Combine(dir, "PyrowaveDisplay.exe")))
                return dir;
        }
        return "";
    }

    private static bool IsDirectoryWritable(string dirPath)
    {
        string probe = Path.Combine(dirPath, $".pw_update_probe_{Guid.NewGuid():N}.tmp");
        try
        {
            using (File.Create(probe)) { }
            File.Delete(probe);
            return true;
        }
        catch
        {
            return false;
        }
    }

    private static string SanitizePathSegment(string input)
    {
        var invalid = Path.GetInvalidFileNameChars();
        var sb = new StringBuilder(input.Length);
        foreach (char c in input)
        {
            sb.Append(Array.IndexOf(invalid, c) >= 0 ? '_' : c);
        }
        string s = sb.ToString().Trim('.', ' ');
        return string.IsNullOrEmpty(s) ? "update" : s;
    }

    private static void TryDeleteFile(string path)
    {
        try { if (File.Exists(path)) File.Delete(path); } catch { }
    }
}
