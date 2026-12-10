using System;

namespace PyrowaveDisplay.Models;

public enum FeasibilityLevel
{
    Available,
    Marginal,
    Exceeded
}

public readonly record struct LoadEstimate(
    double RawMPixPerSec,
    double EquivalentMPixPerSec,
    double RecommendedBitrateMbps,
    double EffectiveBitrateMbps,
    double FrameBudgetKiB,
    double HostLoadPercent,
    double ClientLoadPercent,
    double UsbLoadPercent,
    double EstimatedFrameMs,
    double FrameBudgetMs,
    FeasibilityLevel Feasibility,
    string BottleneckReason,
    double ReservedUsbMbps = 17.0,
    double VideoUsbCapMbps = 243.0,
    bool CappedByUsbHeadroom = false,
    bool ExceedsSafeBudget = false,
    double LinkCapacityMbps = 260.0,
    bool IsWireless = false);

/// <summary>
/// Fitted PyroWave bitrate, logarithmic manual slider mapping, and feasibility model.
/// </summary>
public static class PerformanceModel
{
    public const double BaseBpp420Sdr = 0.58;
    public const double ReferencePixels1080p = 1920.0 * 1080.0;
    public const double MinManualMbps = 10.0;
    public const double MaxManualMbps = 3200.0;

    // Reserved link headroom so video bursts never starve PWA1 audio (1.54 Mbps steady PCM + burst margin)
    // or PWC1 input/control backchannel (~0.2-1 Mbps) on the shared ADB transport (USB or Wi-Fi).
    public const double AudioReservedMbps = 16.0;
    public const double ControlReservedMbps = 1.0;

    public static double GetReservedUsbMbps(bool enableAudio) =>
        (enableAudio ? AudioReservedMbps : 0.0) + ControlReservedMbps;

    public static double GetVideoUsbBudgetMbps(double linkMaxMbps, bool enableAudio)
    {
        double effLink = linkMaxMbps > 0 ? linkMaxMbps : 260.0;
        double reserved = GetReservedUsbMbps(enableAudio);
        return Math.Max(MinManualMbps, effLink - reserved);
    }

    // 8K 240Hz 4:2:0 SDR = 7680 * 4320 * 240 / 1e6 = 7962.624 MPix/s
    public const double MaxBenchmarkTargetEqMPix = 7962.624;

    public static double ApplyOffsetPercent(double recommendedMbps, double offsetPercent)
    {
        double clamped = Math.Clamp(offsetPercent, -100.0, 100.0);
        double factor = clamped >= 0.0
            ? (1.0 + clamped / 100.0)
            : (1.0 + 0.65 * (clamped / 100.0));
        return Math.Clamp(recommendedMbps * factor, MinManualMbps, MaxManualMbps);
    }

    public static double SliderToManualMbps(double sliderValue)
    {
        double t = Math.Clamp(sliderValue, 0.0, 1000.0) / 1000.0;
        double raw = MinManualMbps * Math.Pow(MaxManualMbps / MinManualMbps, t);
        if (raw < 50.0) return Math.Round(raw);
        if (raw < 200.0) return Math.Round(raw / 5.0) * 5.0;
        return Math.Round(raw / 10.0) * 10.0;
    }

    public static double ManualMbpsToSlider(double mbps)
    {
        double clamped = Math.Clamp(mbps, MinManualMbps, MaxManualMbps);
        return Math.Log(clamped / MinManualMbps) / Math.Log(MaxManualMbps / MinManualMbps) * 1000.0;
    }

    public static LoadEstimate Estimate(
        int width,
        int height,
        int fps,
        bool chroma444,
        bool hdr10,
        double hostMaxEqMPix,
        double clientMaxEqMPix,
        double linkMaxMbps,
        int inFlight = 2,
        bool manualBitrate = false,
        double bitrateOffsetPercent = 0.0,
        double manualBitrateMbps = 150.0,
        bool enableAudio = true,
        bool isWireless = false)
    {
        double pixels = Math.Max(1.0, (double)width * height);
        int safeFps = Math.Max(1, fps);
        double rawMPix = (pixels * safeFps) / 1_000_000.0;

        double kChroma = chroma444 ? 1.45 : 1.00;
        double kHdr = hdr10 ? 1.20 : 1.00;
        double spatialFactor = Math.Pow(pixels / ReferencePixels1080p, -0.06);
        double rawRecMbps = Math.Clamp(BaseBpp420Sdr * rawMPix * spatialFactor * kChroma * kHdr, MinManualMbps, MaxManualMbps);

        double effHostMax = hostMaxEqMPix > 0 ? hostMaxEqMPix : 3600.0;
        double effClientMax = clientMaxEqMPix > 0 ? clientMaxEqMPix : 1400.0;
        double effLinkMax = linkMaxMbps > 0 ? linkMaxMbps : (isWireless ? 800.0 : 260.0);
        double reservedMbps = GetReservedUsbMbps(enableAudio);
        double videoLinkCapMbps = GetVideoUsbBudgetMbps(effLinkMax, enableAudio);

        // Recommended bitrate automatically leaves audio + control reserved bandwidth on the link.
        double recMbps = Math.Min(rawRecMbps, videoLinkCapMbps);

        double requestedMbps = manualBitrate
            ? Math.Clamp(manualBitrateMbps, MinManualMbps, MaxManualMbps)
            : ApplyOffsetPercent(rawRecMbps, bitrateOffsetPercent);

        // Auto mode respects the safe link budget (reserving audio + control bandwidth);
        // Manual mode honors the user's explicit bitrate (no artificial hard lock) while warning if it exceeds safe budget.
        bool exceedsSafeBudget = requestedMbps > videoLinkCapMbps + 0.5;
        bool cappedByLink = !manualBitrate && exceedsSafeBudget;
        double effMbps = manualBitrate ? requestedMbps : Math.Min(requestedMbps, videoLinkCapMbps);
        double frameKiB = (effMbps * 1_000_000.0 / 8.0) / safeFps / 1024.0;

        double cChroma = chroma444 ? 1.35 : 1.00;
        double cHdr = hdr10 ? 1.15 : 1.00;
        double eqMPix = rawMPix * cChroma * cHdr;

        double hostPct = (eqMPix / effHostMax) * 100.0;
        double clientPct = (eqMPix / effClientMax) * 100.0;
        double linkPct = (requestedMbps / videoLinkCapMbps) * 100.0;

        double frameBudgetMs = 1000.0 / safeFps;
        double encMs = frameBudgetMs * (eqMPix / effHostMax);
        double decMs = frameBudgetMs * (eqMPix / effClientMax);
        double linkMs = frameBudgetMs * (effMbps / videoLinkCapMbps);
        double estFrameMs = inFlight >= 2
            ? Math.Max(encMs + 0.6, Math.Max(linkMs + 0.5, decMs + 0.8))
            : (encMs + linkMs + decMs + 1.0);
        double timePct = (estFrameMs / frameBudgetMs) * 100.0;

        double peak = hostPct;
        string reason = "本机编码";
        if (clientPct > peak) { peak = clientPct; reason = "设备解码"; }
        if (linkPct > peak) { peak = linkPct; reason = isWireless ? "无线带宽" : "USB 带宽"; }
        if (timePct > peak) { peak = timePct; reason = inFlight <= 1 ? "出帧耗时 (建议 2 帧队列)" : "出帧耗时"; }

        FeasibilityLevel level = peak <= 80.0
            ? FeasibilityLevel.Available
            : (peak <= 105.0 ? FeasibilityLevel.Marginal : FeasibilityLevel.Exceeded);

        return new LoadEstimate(
            rawMPix, eqMPix, recMbps, effMbps, frameKiB,
            hostPct, clientPct, linkPct,
            estFrameMs, frameBudgetMs, level, reason,
            reservedMbps, videoLinkCapMbps, cappedByLink, exceedsSafeBudget, effLinkMax, isWireless);
    }

    public static double EstimateLinkMbps(DeviceProfile dev)
    {
        if (dev.MeasuredLinkMbps >= 10.0)
        {
            return Math.Clamp(dev.MeasuredLinkMbps, MinManualMbps, MaxManualMbps);
        }

        if (dev.IsWireless)
        {
            if (dev.WifiPhyMbps > 0)
            {
                // Practical TCP/ADB goodput over Wi-Fi is typically ~55% of negotiated PHY rate.
                return Math.Clamp(Math.Round(dev.WifiPhyMbps * 0.55), 40.0, MaxManualMbps);
            }
            return 800.0;
        }

        return EstimateUsbLinkMbps(dev.UsbSpeed);
    }

    public static double EstimateUsbLinkMbps(string usbSpeed)
    {
        if (string.IsNullOrEmpty(usbSpeed)) return 260.0;
        if (usbSpeed.Contains("无线", StringComparison.OrdinalIgnoreCase) ||
            usbSpeed.Contains("Wi-Fi", StringComparison.OrdinalIgnoreCase)) return 800.0;
        if (usbSpeed.Contains("3.2", StringComparison.OrdinalIgnoreCase) ||
            usbSpeed.Contains("super-speed-plus", StringComparison.OrdinalIgnoreCase)) return 3200.0;
        if (usbSpeed.Contains("3.", StringComparison.OrdinalIgnoreCase) ||
            usbSpeed.Contains("super-speed", StringComparison.OrdinalIgnoreCase)) return 1800.0;
        if (usbSpeed.Contains("1.1", StringComparison.OrdinalIgnoreCase) ||
            usbSpeed.Contains("1.0", StringComparison.OrdinalIgnoreCase) ||
            usbSpeed.Contains("full-speed", StringComparison.OrdinalIgnoreCase) ||
            usbSpeed.Contains("low-speed", StringComparison.OrdinalIgnoreCase)) return 8.0;
        return 260.0;
    }

    public static string FormatTierEquivalent(double eqMPix)
    {
        if (eqMPix >= 7900) return "约 8K 240 Hz";
        if (eqMPix >= 3980) return "约 8K 120 Hz";
        if (eqMPix >= 1990) return "约 8K 60 Hz / 4K 240 Hz";
        if (eqMPix >= 995)  return "约 4K 120 Hz";
        if (eqMPix >= 497)  return "约 4K 60 Hz";
        if (eqMPix >= 248)  return "约 1080p 120 Hz";
        return "约 1080p 60 Hz";
    }

    public static int EstimateTheoreticalFps(double eqMPix, int width, int height, bool chroma444)
    {
        if (eqMPix <= 0 || width <= 0 || height <= 0) return 0;
        double mpixPerFrame = (width * (double)height) / 1_000_000.0;
        double chromaMul = chroma444 ? 1.35 : 1.0;
        return (int)Math.Round(eqMPix / (mpixPerFrame * chromaMul));
    }

    public static string FormatTheoreticalFps(double eqMPix, bool chroma444 = false)
    {
        if (eqMPix <= 0) return "";
        int fps1080 = EstimateTheoreticalFps(eqMPix, 1920, 1080, chroma444);
        int fps1440 = EstimateTheoreticalFps(eqMPix, 2560, 1440, chroma444);
        int fps4k = EstimateTheoreticalFps(eqMPix, 3840, 2160, chroma444);
        int fps8k = EstimateTheoreticalFps(eqMPix, 7680, 4320, chroma444);
        return $"1080p {fps1080} fps · 1440p {fps1440} fps · 4K {fps4k} fps · 8K {fps8k} fps";
    }
}
