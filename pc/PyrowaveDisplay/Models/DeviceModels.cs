using System;
using System.Collections.Generic;
using System.IO;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace PyrowaveDisplay.Models;

public sealed class ResolutionPreset
{
    public int Width { get; set; }
    public int Height { get; set; }
    public string Category { get; set; } = "";
    public string Label { get; set; } = "";

    public override string ToString() =>
        string.IsNullOrEmpty(Label) ? $"{Width} × {Height}" : $"{Width} × {Height} ({Label})";
}

public sealed class DeviceProfile
{
    public string Serial { get; set; } = "";
    public string Model { get; set; } = "";
    public string MarketName { get; set; } = "";
    public string DisplayName { get; set; } = "";
    public string MonitorGuid { get; set; } = "";
    public string AndroidVersion { get; set; } = "";
    public string UsbSpeed { get; set; } = "";
    public bool IsWireless { get; set; }
    public int WifiPhyMbps { get; set; }
    public string WifiStandard { get; set; } = "";
    public int WifiFrequencyMhz { get; set; }
    public double MeasuredLinkMbps { get; set; }
    public double MeasuredLinkRttMs { get; set; }

    public int NativeWidth { get; set; }   // Landscape width (max)
    public int NativeHeight { get; set; }  // Landscape height (min)
    public int DensityDpi { get; set; } = 320;
    public int PhysicalWidthMm { get; set; }
    public int PhysicalHeightMm { get; set; }

    public int CurrentRefreshHz { get; set; } = 60;
    public List<int> SupportedRefreshRates { get; set; } = [60];

    public bool SupportsHdr { get; set; }
    public bool? EnableHdr { get; set; }
    public bool EnableAudio { get; set; } = true;
    // 0..7 -> 15/25/40/65/100/130/165/200 ms (default 4 = 100 ms)
    public int AudioBufferLevel { get; set; } = 4;
    // 0 = Standard (sRGB / BT.709), 1 = Wide (P3 / BT.2020)
    public int ColorGamutMode { get; set; } = 1;
    // 0 = Standard (sRGB / PQ), 1 = Gamma 2.2 (shadow correction)
    public int GammaMode { get; set; } = 0;
    public List<string> HdrFormats { get; set; } = [];
    public int MaxLuminanceNits { get; set; }
    public int ColorDepthBits { get; set; } = 8;

    public bool WizardCompleted { get; set; }
    public double MaxDecodeEqMPix { get; set; } // 0 = not benchmarked yet
    public bool AutoConnectOnPlug { get; set; }
    public bool ManualBitrateMode { get; set; }
    public double BitrateOffsetPercent { get; set; } = 0.0; // -100 .. +100
    public double ManualBitrateMbps { get; set; } = 150.0;  // 10 .. 2000 (log slider)
    public int SelectedResolutionIndex { get; set; } = 0;
    public int SelectedRefreshHz { get; set; } = 0;
    // 0=Extended virtual display, 1=Mirror primary, 2=Audio-only (background), 3=Audio + peripherals (background)
    public int DisplayModeIndex { get; set; } = 0;
    // UI/profile index: 0=Auto, 1=Landscape (0°), 2=Landscape flipped (180°), 3=Portrait (90°), 4=Portrait flipped (270°)
    public int OrientationMode { get; set; } = 0;

    // Input forwarding preferences (per-device)
    public bool EnableTouchInput { get; set; } = true;
    public bool EnableStylusInput { get; set; } = true;
    public bool EnableKeyboardInput { get; set; } = true;
    public bool EnableMouseTrackpadInput { get; set; } = true;
    public bool EnableGamepadInput { get; set; } = false;

    [JsonIgnore]
    public bool ClientApkInstalled { get; set; }
    [JsonIgnore]
    public string ClientApkVersionName { get; set; } = "";
    [JsonIgnore]
    public int ClientApkVersionCode { get; set; }

    public DateTime LastSeenUtc { get; set; } = DateTime.UtcNow;
    public List<ResolutionPreset> Resolutions { get; set; } = [];

    [JsonIgnore]
    public bool IsConnected { get; set; }

    public string ShortTitle => string.IsNullOrWhiteSpace(DisplayName)
        ? (string.IsNullOrWhiteSpace(MarketName) ? Model : MarketName)
        : DisplayName;
}

public sealed class GpuAdapterItem
{
    public int Index { get; init; }
    public string Name { get; init; } = "";
    public uint LuidLow { get; init; }
    public int LuidHigh { get; init; }
    public uint VendorId { get; init; }
    public uint DeviceId { get; init; }
    public ulong DedicatedVramBytes { get; init; }
    public uint OutputCount { get; init; }
    public bool HasPrimaryDisplay { get; init; }

    public string DisplayLabel
    {
        get
        {
            double gb = DedicatedVramBytes / (1024.0 * 1024.0 * 1024.0);
            string vram = gb >= 0.5 ? $"{gb:0.0} GB" : $"{DedicatedVramBytes / (1024.0 * 1024.0):0} MB";
            string tag = HasPrimaryDisplay ? " [主屏]" : "";
            return $"{Name} ({vram}){tag}";
        }
    }

    public string DiagLine =>
        $"GPU [{Index}] {DisplayLabel} · LUID {LuidHigh:X8}:{LuidLow:X8} · 输出 {OutputCount}";
}

public sealed class DeviceRegistryFile
{
    public int SchemaVersion { get; set; } = 1;
    public string HostGpuName { get; set; } = "";
    public string PreferredGpuName { get; set; } = "";
    public double HostMaxEncodeEqMPix { get; set; } // 0 = not benchmarked yet
    public bool AutoStartElevated { get; set; }
    public bool AutoStartHeadless { get; set; }
    public bool MinimizeToTray { get; set; } = true;
    public bool AutoCheckUpdates { get; set; } = true;
    // 0 = GitHub Official, 1 = ghfast.top mirror
    public int UpdateChannel { get; set; } = 0;
    public List<DeviceProfile> Devices { get; set; } = [];
}

public sealed class GitHubReleaseDto
{
    [JsonPropertyName("tag_name")]
    public string TagName { get; set; } = "";

    [JsonPropertyName("name")]
    public string Name { get; set; } = "";

    [JsonPropertyName("body")]
    public string Body { get; set; } = "";

    [JsonPropertyName("html_url")]
    public string HtmlUrl { get; set; } = "";

    [JsonPropertyName("published_at")]
    public string PublishedAt { get; set; } = "";

    [JsonPropertyName("draft")]
    public bool Draft { get; set; }

    [JsonPropertyName("prerelease")]
    public bool Prerelease { get; set; }

    [JsonPropertyName("assets")]
    public List<GitHubReleaseAssetDto> Assets { get; set; } = [];
}

public sealed class GitHubReleaseAssetDto
{
    [JsonPropertyName("name")]
    public string Name { get; set; } = "";

    [JsonPropertyName("size")]
    public long Size { get; set; }

    [JsonPropertyName("browser_download_url")]
    public string BrowserDownloadUrl { get; set; } = "";
}

/// <summary>
/// Zero-allocation value type populated directly from native PwTelemetry struct callback.
/// </summary>
public readonly record struct TelemetrySample(
    uint OutWidth,
    uint OutHeight,
    bool IsHdr,
    bool IsGpuInterop,
    byte ExclusiveMode,
    double EncMs,
    double LinkMs,
    double DecMs,
    double TotalMs,
    double Fps,
    double Mbps,
    double EncLoad,
    double DecLoad);

public sealed class HostEnvironmentInfo
{
    public bool HasProbed { get; set; }
    public bool CoreDllAvailable { get; set; }
    public string CoreDllStatus { get; set; } = "";
    public string PrimaryGpuName { get; set; } = "";
    public int PrimaryDisplayWidth { get; set; }
    public int PrimaryDisplayHeight { get; set; }
    public List<GpuAdapterItem> GpuAdapters { get; set; } = [];
    public List<string> Displays { get; set; } = [];
    public bool SunshinePresent { get; set; }
    public bool SunshineOpenable { get; set; }
    public string SunshineVddStatus { get; set; } = "未检测";
    public bool SudoVdaPresent { get; set; }
    public bool SudoVdaOpenable { get; set; }
    public uint SudoVdaError { get; set; }
    public uint SudoVdaProblemCode { get; set; }
    public bool SudoVdaReady => CoreDllAvailable && SudoVdaPresent && SudoVdaOpenable;
    public string SudoVdaStatus { get; set; } = "未检测";
    public bool SteamAudioInstalled { get; set; }
    public string SteamAudioStatus { get; set; } = "未检测";
    public bool VirtualPtpInstalled { get; set; }
    public string VirtualPtpStatus { get; set; } = "未检测";
    public List<string> AudioDevices { get; set; } = [];
}

[JsonSourceGenerationOptions(WriteIndented = true, PropertyNamingPolicy = JsonKnownNamingPolicy.CamelCase)]
[JsonSerializable(typeof(DeviceRegistryFile))]
[JsonSerializable(typeof(DeviceProfile))]
[JsonSerializable(typeof(ResolutionPreset))]
[JsonSerializable(typeof(GitHubReleaseDto))]
[JsonSerializable(typeof(GitHubReleaseAssetDto))]
internal sealed partial class AppJsonContext : JsonSerializerContext
{
}

public static class ProfileHelper
{
    public static string RegistryPath =>
        Path.Combine(AppContext.BaseDirectory, "usb-display-devices.json");

    public static Guid DeriveStableGuid(string serial)
    {
        var input = Encoding.UTF8.GetBytes("PyrowaveDisplay:Monitor:" + serial.Trim());
        var hash = SHA256.HashData(input);
        var bytes = new byte[16];
        Array.Copy(hash, bytes, 16);
        bytes[6] = (byte)((bytes[6] & 0x0F) | 0x50);
        bytes[8] = (byte)((bytes[8] & 0x3F) | 0x80);
        return new Guid(bytes);
    }

    public static List<ResolutionPreset> BuildResolutions(int nativeW, int nativeH)
    {
        int w = Math.Max(nativeW, nativeH);
        int h = Math.Min(nativeW, nativeH);
        if (w < 320 || h < 200)
        {
            w = 1920;
            h = 1080;
        }

        long maxPixels = (long)w * h;
        var list = new List<ResolutionPreset>();
        var seen = new HashSet<(int, int)>();

        void TryAdd(int rw, int rh, string category, string label)
        {
            rw = Math.Clamp(rw & ~1, 320, 4096);
            rh = Math.Clamp(rh & ~1, 200, 4096);
            if ((long)rw * rh > 3840L * 2160L) return;
            if (seen.Add((rw, rh)))
            {
                list.Add(new ResolutionPreset { Width = rw, Height = rh, Category = category, Label = label });
            }
        }

        TryAdd(w, h, "原生", "推荐");

        var sameAspectScales = new (double Factor, string Name)[]
        {
            (0.75, "75%"),
            (2.0 / 3.0, "67%"),
            (0.50, "50%"),
            (1.0 / 3.0, "33%"),
            (0.25, "25%")
        };
        foreach (var (factor, name) in sameAspectScales)
        {
            int sw = (int)Math.Round(w * factor) & ~1;
            int sh = (int)Math.Round(h * factor) & ~1;
            if (sw >= 320 && sh >= 200)
            {
                TryAdd(sw, sh, "同比例", name);
            }
        }

        var common = new (int W, int H, string Aspect)[]
        {
            (2560, 1440, "16:9"),
            (1920, 1080, "16:9"),
            (1600, 900,  "16:9"),
            (1280, 720,  "16:9"),
            (2560, 1600, "16:10"),
            (1920, 1200, "16:10"),
            (1680, 1050, "16:10"),
            (1440, 900,  "16:10"),
            (1280, 800,  "16:10"),
            (2048, 1536, "4:3"),
            (1600, 1200, "4:3"),
            (1400, 1050, "4:3"),
            (1280, 960,  "4:3"),
            (1024, 768,  "4:3"),
        };

        foreach (var (cw, ch, aspect) in common)
        {
            if ((long)cw * ch < maxPixels)
            {
                TryAdd(cw, ch, aspect, aspect);
            }
        }

        return list;
    }

    public static DeviceRegistryFile LoadRegistry()
    {
        try
        {
            if (File.Exists(RegistryPath))
            {
                var json = File.ReadAllText(RegistryPath, Encoding.UTF8);
                var data = JsonSerializer.Deserialize(json, AppJsonContext.Default.DeviceRegistryFile);
                if (data is not null) return data;
            }
        }
        catch
        {
            // Ignore corrupt registry file and fall back to fresh defaults
        }
        return new DeviceRegistryFile();
    }

    public static void SaveRegistry(DeviceRegistryFile registry)
    {
        try
        {
            var json = JsonSerializer.Serialize(registry, AppJsonContext.Default.DeviceRegistryFile);
            File.WriteAllText(RegistryPath, json, new UTF8Encoding(false));
        }
        catch
        {
            // Best-effort persistence
        }
    }
}
