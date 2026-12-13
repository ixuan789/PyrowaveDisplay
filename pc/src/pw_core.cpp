#ifndef PW_CORE_EXPORTS
#define PW_CORE_EXPORTS
#endif
#include "pw_core.h"

#include "adb.hpp"
#include "audio.hpp"
#include "capture.hpp"
#include "control.hpp"
#include "encoder.hpp"
#include "evdev_grab.hpp"
#include "input_inject.hpp"
#include "log.hpp"
#include "pwd1.hpp"
#include "virtual_display.hpp"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// ---- Compile-time ABI layout verification (x64 MSVC <-> C# NativeAOT Sequential) ----
static_assert(sizeof(PwDisplayInfo) == 220, "PwDisplayInfo size mismatch");
static_assert(sizeof(PwAudioDeviceInfo) == 392, "PwAudioDeviceInfo size mismatch");
static_assert(sizeof(PwGpuAdapterInfo) == 168, "PwGpuAdapterInfo size mismatch");
static_assert(offsetof(PwGpuAdapterInfo, dedicated_vram_bytes) == 24, "PwGpuAdapterInfo.dedicated_vram_bytes alignment mismatch");
static_assert(sizeof(PwVddStatus) == 16, "PwVddStatus size mismatch");
static_assert(sizeof(PwTelemetry) == 80, "PwTelemetry size mismatch");
static_assert(offsetof(PwTelemetry, enc_ms) == 16, "PwTelemetry.enc_ms alignment mismatch");
static_assert(sizeof(PwSessionCallbacks) == 40, "PwSessionCallbacks size mismatch");
static_assert(offsetof(PwSessionConfig, bitrate_mbps) == 112, "PwSessionConfig.bitrate_mbps alignment mismatch");
static_assert(offsetof(PwSessionConfig, gpu_luid_low) == 136, "PwSessionConfig.gpu_luid_low alignment mismatch");
static_assert(offsetof(PwSessionConfig, audio_buffer_ms) == 144, "PwSessionConfig.audio_buffer_ms alignment mismatch");
static_assert(sizeof(PwSessionConfig) == 152, "PwSessionConfig size mismatch");
static_assert(offsetof(PwBenchEncodeConfig, gpu_luid_low) == 16, "PwBenchEncodeConfig.gpu_luid_low alignment mismatch");
static_assert(sizeof(PwBenchEncodeConfig) == 24, "PwBenchEncodeConfig size mismatch");
static_assert(offsetof(PwBenchTierResult, avg_ms) == 24, "PwBenchTierResult.avg_ms alignment mismatch");
static_assert(sizeof(PwBenchTierResult) == 80, "PwBenchTierResult size mismatch");
static_assert(offsetof(PwBenchDecodeConfig, gpu_luid_low) == 64, "PwBenchDecodeConfig.gpu_luid_low alignment mismatch");
static_assert(sizeof(PwBenchDecodeConfig) == 72, "PwBenchDecodeConfig size mismatch");
static_assert(offsetof(PwBenchDecodeResult, avg_ms) == 16, "PwBenchDecodeResult.avg_ms alignment mismatch");
static_assert(sizeof(PwBenchDecodeResult) == 304, "PwBenchDecodeResult size mismatch");

namespace {

using Clock = std::chrono::steady_clock;

std::string wide_to_utf8(const std::wstring &w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string &s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

void copy_utf8_trunc(char *dst, size_t dst_cap, const std::string &src) {
    if (!dst || dst_cap == 0) return;
    size_t n = std::min(src.size(), dst_cap - 1);
    if (n > 0) std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

bool parse_uuid_to_guid(const std::string &s, GUID &out) {
    std::string clean = s;
    if (!clean.empty() && clean.front() == '{') clean.erase(clean.begin());
    if (!clean.empty() && clean.back() == '}') clean.pop_back();
    unsigned int d1 = 0, d2 = 0, d3 = 0;
    unsigned int d4[8]{};
    int n = std::sscanf(clean.c_str(),
                        "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x",
                        &d1, &d2, &d3,
                        &d4[0], &d4[1], &d4[2], &d4[3],
                        &d4[4], &d4[5], &d4[6], &d4[7]);
    if (n != 11) return false;
    out.Data1 = static_cast<unsigned long>(d1);
    out.Data2 = static_cast<unsigned short>(d2);
    out.Data3 = static_cast<unsigned short>(d3);
    for (int i = 0; i < 8; i++) out.Data4[i] = static_cast<unsigned char>(d4[i]);
    return true;
}

uint64_t guid_to_stable_display_id(const GUID &g) {
    uint64_t lo = 0, hi = 0;
    std::memcpy(&lo, &g, 8);
    std::memcpy(&hi, reinterpret_cast<const uint8_t *>(&g) + 8, 8);
    uint64_t h = lo ^ (hi * 0x9E3779B97F4A7C15ull);
    return h != 0 ? h : 0x5553424449535031ull;
}

void write_be32_local(uint8_t *dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xff);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xff);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xff);
    dst[3] = static_cast<uint8_t>(v & 0xff);
}

int round_even(int v) {
    v = std::clamp(v, 16, 4096);
    v &= ~1;
    return std::max(16, v);
}

bool find_display_by_name(const std::vector<usbdisplay::DisplayInfo> &displays,
                          const std::wstring &gdi_name,
                          usbdisplay::DisplayInfo &out) {
    for (const auto &d : displays) {
        if (_wcsicmp(d.output_name.c_str(), gdi_name.c_str()) == 0) {
            out = d;
            return true;
        }
    }
    return false;
}

struct SessionOptions {
    int display_index = 0;
    bool use_virtual = false;
    usbdisplay::VirtualDisplayBackend vdd_backend = usbdisplay::VirtualDisplayBackend::Auto;
    bool portrait = false;
    int width = 0;
    int height = 0;
    bool native_res = false;
    bool chroma444 = false;
    int hdr_mode = -1;
    int fps = 60;
    double bitrate_mbps = 0.0;
    int frame_kb = 0;
    uint16_t port = usbdisplay::PWD1_DEFAULT_PORT;
    std::string host = "127.0.0.1";
    std::string serial;
    std::wstring adb_exe = L"adb.exe";
    std::wstring pw_input_grab_path;
    bool use_adb = true;
    bool launch_app = true;
    bool force_cpu_upload = false;
    bool draw_cursor = true;
    bool force_linear = false;
    bool test_pattern = false;
    bool enable_audio = true;
    std::string audio_device;
    int max_in_flight = 1;
    std::string device_name;
    bool has_device_guid = false;
    GUID device_guid{};
    uint32_t phys_width_mm = 0;
    uint32_t phys_height_mm = 0;
    uint16_t hdr_max_nits = 1000;
    uint8_t orientation = 0;
    uint8_t input_mask = 0x1F;
    uint8_t color_gamut = 1;
    uint8_t gamma_mode = 0;
    bool has_gpu_luid = false;
    LUID gpu_luid{};
    uint16_t audio_buffer_ms = 100;
    uint8_t session_mode = PW_SESSION_VIDEO;
};

void compute_virtual_size(const SessionOptions &opt, int dev_w, int dev_h, int &vdd_w, int &vdd_h) {
    if (opt.width > 0 && opt.height > 0) {
        vdd_w = opt.width;
        vdd_h = opt.height;
    } else if (opt.width > 0) {
        double aspect = (dev_w > 0 && dev_h > 0) ? (static_cast<double>(std::min(dev_w, dev_h)) / std::max(dev_w, dev_h)) : (9.0 / 16.0);
        if (opt.portrait) aspect = 1.0 / aspect;
        vdd_w = opt.width;
        vdd_h = static_cast<int>(std::lround(opt.width * aspect));
    } else if (opt.height > 0) {
        double aspect = (dev_w > 0 && dev_h > 0) ? (static_cast<double>(std::max(dev_w, dev_h)) / std::min(dev_w, dev_h)) : (16.0 / 9.0);
        if (opt.portrait) aspect = 1.0 / aspect;
        vdd_h = opt.height;
        vdd_w = static_cast<int>(std::lround(opt.height * aspect));
    } else if (dev_w > 0 && dev_h > 0) {
        int lo = std::min(dev_w, dev_h);
        int hi = std::max(dev_w, dev_h);
        vdd_w = opt.portrait ? lo : hi;
        vdd_h = opt.portrait ? hi : lo;
    } else {
        vdd_w = opt.portrait ? 1080 : 1920;
        vdd_h = opt.portrait ? 1920 : 1080;
    }

    vdd_w = std::clamp(vdd_w, 320, 4096) & ~1;
    vdd_h = std::clamp(vdd_h, 200, 4096) & ~1;
    while (static_cast<int64_t>(vdd_w) * vdd_h > 3840LL * 2160LL) {
        vdd_w = std::max(320, vdd_w - 2);
        vdd_h = std::max(200, vdd_h - 2);
    }
}

void compute_output_size(const SessionOptions &opt,
                         int src_w,
                         int src_h,
                         int dev_w,
                         int dev_h,
                         int &out_w,
                         int &out_h) {
    if (opt.width > 0 && opt.height > 0) {
        if (!opt.use_virtual && !opt.test_pattern && src_w > 0 && src_h > 0) {
            // Mirror mode: preserve exact source aspect ratio inside (opt.width, opt.height)
            // without upscaling or encoding black bars; Android Vulkan viewport handles zero-cost letterboxing.
            int box_w = opt.width;
            int box_h = opt.height;
            if ((src_w >= src_h && box_w < box_h) || (src_w < src_h && box_w > box_h)) {
                std::swap(box_w, box_h);
            }
            double scale = std::min(1.0, std::min(
                static_cast<double>(box_w) / static_cast<double>(src_w),
                static_cast<double>(box_h) / static_cast<double>(src_h)));
            out_w = static_cast<int>(std::lround(src_w * scale));
            out_h = static_cast<int>(std::lround(src_h * scale));
        } else {
            out_w = opt.width;
            out_h = opt.height;
        }
    } else if (opt.width > 0) {
        out_w = opt.width;
        out_h = static_cast<int>(std::lround(static_cast<double>(src_h) * opt.width / std::max(1, src_w)));
    } else if (opt.height > 0) {
        out_h = opt.height;
        out_w = static_cast<int>(std::lround(static_cast<double>(src_w) * opt.height / std::max(1, src_h)));
    } else if (!opt.native_res && dev_w > 0 && dev_h > 0) {
        int box_w = dev_w;
        int box_h = dev_h;
        if ((src_w >= src_h && box_w < box_h) || (src_w < src_h && box_w > box_h)) {
            std::swap(box_w, box_h);
        }
        double scale = std::min(1.0, std::min(static_cast<double>(box_w) / std::max(1, src_w),
                                              static_cast<double>(box_h) / std::max(1, src_h)));
        out_w = static_cast<int>(std::lround(src_w * scale));
        out_h = static_cast<int>(std::lround(src_h * scale));
    } else {
        out_w = src_w;
        out_h = src_h;
    }

    double limit_scale = 1.0;
    if (out_w > 4096) limit_scale = std::min(limit_scale, 4096.0 / out_w);
    if (out_h > 4096) limit_scale = std::min(limit_scale, 4096.0 / out_h);
    const double max_pixels = 3840.0 * 2160.0;
    if (static_cast<double>(out_w) * out_h > max_pixels) {
        limit_scale = std::min(limit_scale, std::sqrt(max_pixels / (static_cast<double>(out_w) * out_h)));
    }
    if (limit_scale < 1.0) {
        out_w = static_cast<int>(std::floor(out_w * limit_scale));
        out_h = static_cast<int>(std::floor(out_h * limit_scale));
    }

    out_w = round_even(out_w);
    out_h = round_even(out_h);
    while (static_cast<int64_t>(out_w) * out_h > 3840LL * 2160LL) {
        out_w = std::max(16, out_w - 2);
        out_h = std::max(16, out_h - 2);
    }
}

size_t compute_frame_budget(int frame_kb, double bitrate_mbps, int fps, bool chroma444, int out_w, int out_h) {
    if (frame_kb > 0) {
        return static_cast<size_t>(frame_kb) * 1024u;
    }
    size_t budget = 0;
    if (bitrate_mbps > 0.0) {
        double bytes_per_frame = (bitrate_mbps * 1e6 / 8.0) / std::max(1, fps);
        budget = static_cast<size_t>(bytes_per_frame);
    } else {
        double pixels = static_cast<double>(out_w) * out_h;
        double bpp = chroma444 ? 0.90 : 0.60;
        budget = static_cast<size_t>((pixels * bpp) / 8.0);
    }
    budget = std::clamp<size_t>(budget, 48 * 1024, 4 * 1024 * 1024);
    return (budget + 4095u) & ~size_t(4095u);
}

struct ScopedTimerResolution {
    ScopedTimerResolution() { timeBeginPeriod(1); }
    ~ScopedTimerResolution() { timeEndPeriod(1); }
};

} // namespace

// ============================================================================
// PwSession implementation (zero global state, thread-safe, live hot-updates)
// ============================================================================

struct PwSession {
    SessionOptions opt_;
    PwSessionCallbacks cbs_{};

    std::mutex lifecycle_mu_;
    std::mutex sleep_mu_;
    std::condition_variable sleep_cv_;
    std::mutex log_cb_mu_;

    std::atomic<bool> stop_flag_{false};
    std::atomic<bool> running_{false};
    std::atomic<int32_t> state_{PW_STATE_IDLE};
    std::thread worker_;

    // Live hot-update state (updated lock-free/mutex-safe from any thread, applied by worker_)
    std::mutex hot_mu_;
    uint8_t live_orientation_ = 0;
    uint8_t live_input_mask_ = 0x1F;
    uint8_t live_color_gamut_ = 0;
    uint8_t live_gamma_mode_ = 0;
    uint16_t live_hdr_max_nits_ = 1000;
    uint16_t live_audio_buffer_ms_ = 100;
    bool dirty_orientation_ = false;
    bool dirty_input_mask_ = false;
    bool dirty_color_config_ = false;
    bool dirty_audio_buffer_ = false;

    PwSession(const SessionOptions &opt, const PwSessionCallbacks &cbs)
        : opt_(opt),
          cbs_(cbs),
          live_orientation_(opt.orientation),
          live_input_mask_(opt.input_mask),
          live_color_gamut_(opt.color_gamut),
          live_gamma_mode_(opt.gamma_mode),
          live_hdr_max_nits_(opt.hdr_max_nits),
          live_audio_buffer_ms_(opt.audio_buffer_ms) {}

    ~PwSession() {
        stop();
    }

    void log(int32_t level, const std::string &msg) {
        if (!cbs_.on_log) return;
        std::lock_guard<std::mutex> lk(log_cb_mu_);
        cbs_.on_log(level, msg.c_str(), cbs_.user_data);
    }

    void set_state(int32_t new_state, int32_t err_code, const std::string &msg) {
        state_.store(new_state, std::memory_order_release);
        if (cbs_.on_state_changed) {
            cbs_.on_state_changed(new_state, err_code, msg.c_str(), cbs_.user_data);
        }
    }

    void sleep_ms(int ms) {
        std::unique_lock<std::mutex> lk(sleep_mu_);
        sleep_cv_.wait_for(lk, std::chrono::milliseconds(ms), [this]() {
            return stop_flag_.load(std::memory_order_acquire);
        });
    }

    int32_t start() {
        std::lock_guard<std::mutex> lk(lifecycle_mu_);
        if (running_.load(std::memory_order_acquire)) {
            return PW_ERR_ALREADY_RUNNING;
        }
        if (worker_.joinable()) {
            worker_.join();
        }
        stop_flag_.store(false, std::memory_order_release);
        running_.store(true, std::memory_order_release);
        state_.store(PW_STATE_STARTING, std::memory_order_release);
        worker_ = std::thread(&PwSession::run, this);
        return PW_OK;
    }

    int32_t stop() {
        std::lock_guard<std::mutex> lk(lifecycle_mu_);
        {
            std::lock_guard<std::mutex> slk(sleep_mu_);
            stop_flag_.store(true, std::memory_order_release);
        }
        sleep_cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
        running_.store(false, std::memory_order_release);
        return PW_OK;
    }

    int32_t set_orientation(uint8_t orientation) {
        if (orientation > 4) return PW_ERR_INVALID_ARG;
        std::lock_guard<std::mutex> lk(hot_mu_);
        live_orientation_ = orientation;
        dirty_orientation_ = true;
        return PW_OK;
    }

    int32_t set_input_mask(uint8_t input_mask) {
        std::lock_guard<std::mutex> lk(hot_mu_);
        live_input_mask_ = static_cast<uint8_t>(input_mask & 0x1Fu);
        dirty_input_mask_ = true;
        return PW_OK;
    }

    int32_t set_color_config(uint8_t color_gamut, uint8_t gamma_mode, uint16_t hdr_max_nits) {
        if (color_gamut > 1 || gamma_mode > 1) return PW_ERR_INVALID_ARG;
        std::lock_guard<std::mutex> lk(hot_mu_);
        live_color_gamut_ = color_gamut;
        live_gamma_mode_ = gamma_mode;
        if (hdr_max_nits > 0) {
            live_hdr_max_nits_ = static_cast<uint16_t>(std::clamp<int>(hdr_max_nits, 100, 10000));
        }
        dirty_color_config_ = true;
        return PW_OK;
    }

    int32_t set_audio_buffer_ms(uint16_t buffer_ms) {
        uint16_t clamped = static_cast<uint16_t>(std::clamp<int>(buffer_ms > 0 ? buffer_ms : 100, 15, 200));
        std::lock_guard<std::mutex> lk(hot_mu_);
        live_audio_buffer_ms_ = clamped;
        dirty_audio_buffer_ = true;
        return PW_OK;
    }

    void run() {
        ScopedTimerResolution timer_guard;
        usbdisplay::WsaSession wsa;
        if (!wsa.ok()) {
            log(PW_LOG_ERROR, "Winsock 初始化失败。");
            set_state(PW_STATE_ERROR, PW_ERR_INTERNAL, "Winsock init failed");
            running_.store(false, std::memory_order_release);
            return;
        }

        usbdisplay::LogFn sub_logger = [this](int level, const std::string &msg) {
            log(level, msg);
        };

        set_state(PW_STATE_STARTING, PW_OK, "正在初始化会话...");

        if (opt_.session_mode == PW_SESSION_AUDIO_ONLY || opt_.session_mode == PW_SESSION_AUDIO_PERIPHERALS) {
            run_headless_audio_session(sub_logger);
            return;
        }

        auto initial_displays = usbdisplay::enumerate_displays();
        auto gpu_adapters = usbdisplay::enumerate_gpu_adapters();
        if (initial_displays.empty() && (!opt_.use_virtual || gpu_adapters.empty())) {
            log(PW_LOG_ERROR, "未检测到任何活动的 DXGI 显示器。");
            set_state(PW_STATE_ERROR, PW_ERR_INTERNAL, "未检测到活动显示器");
            running_.store(false, std::memory_order_release);
            return;
        }

        // Log detected GPUs and resolve target GPU LUID (user-selected vs Auto primary).
        LUID target_gpu_luid{};
        bool has_target_gpu = false;
        std::string target_gpu_name;
        for (const auto &g : gpu_adapters) {
            char gmsg[256];
            std::snprintf(gmsg, sizeof(gmsg),
                          "[GPU %d] %s (VRAM %.1f GB, LUID %08lX:%08lX, outputs=%u%s)",
                          g.index,
                          wide_to_utf8(g.name).c_str(),
                          static_cast<double>(g.dedicated_vram_bytes) / (1024.0 * 1024.0 * 1024.0),
                          static_cast<unsigned long>(g.luid.HighPart),
                          static_cast<unsigned long>(g.luid.LowPart),
                          g.output_count,
                          g.has_primary_display ? ", 主屏" : "");
            log(PW_LOG_DEBUG, gmsg);
            if (opt_.has_gpu_luid &&
                g.luid.LowPart == opt_.gpu_luid.LowPart &&
                g.luid.HighPart == opt_.gpu_luid.HighPart) {
                target_gpu_luid = g.luid;
                has_target_gpu = true;
                target_gpu_name = wide_to_utf8(g.name);
            }
        }
        if (opt_.has_gpu_luid && !has_target_gpu) {
            log(PW_LOG_WARN, "指定的显卡 LUID 未在当前 DXGI 适配器中找到，回退自动选择。");
        }
        if (!has_target_gpu) {
            for (const auto &g : gpu_adapters) {
                if (g.has_primary_display) {
                    target_gpu_luid = g.luid;
                    target_gpu_name = wide_to_utf8(g.name);
                    has_target_gpu = true;
                    break;
                }
            }
        }
        if (!has_target_gpu) {
            if (!initial_displays.empty()) {
                target_gpu_luid = initial_displays[0].adapter_luid;
                target_gpu_name = wide_to_utf8(initial_displays[0].adapter_name);
                has_target_gpu = true;
            } else if (!gpu_adapters.empty()) {
                target_gpu_luid = gpu_adapters[0].luid;
                target_gpu_name = wide_to_utf8(gpu_adapters[0].name);
                has_target_gpu = true;
            }
        }
        if (has_target_gpu) {
            char msg[240];
            std::snprintf(msg, sizeof(msg), "目标渲染/编码显卡 (%s): %s (LUID %08lX:%08lX)",
                          opt_.has_gpu_luid ? "手动指定" : "自动跟随主屏",
                          target_gpu_name.c_str(),
                          static_cast<unsigned long>(target_gpu_luid.HighPart),
                          static_cast<unsigned long>(target_gpu_luid.LowPart));
            log(PW_LOG_INFO, msg);
        }

        const auto frame_interval = std::chrono::microseconds(1000000 / std::max(1, opt_.fps));
        bool force_cpu = opt_.force_cpu_upload;

        usbdisplay::VirtualDisplaySession vdd;
        if (opt_.use_virtual && !opt_.test_pattern) {
            int dev_w = 0, dev_h = 0;
            if (opt_.use_adb) {
                usbdisplay::query_device_screen_size(opt_.adb_exe, opt_.serial, dev_w, dev_h, &stop_flag_);
            }
            if (stop_flag_.load(std::memory_order_acquire)) {
                set_state(PW_STATE_STOPPED, PW_OK, "已停止");
                running_.store(false, std::memory_order_release);
                return;
            }

            int vdd_w = 0, vdd_h = 0;
            compute_virtual_size(opt_, dev_w, dev_h, vdd_w, vdd_h);

            const int vdd_refresh_hz = std::clamp(opt_.fps * 2, 1, 480);

            usbdisplay::VirtualDisplayConfig vcfg{};
            vcfg.backend = opt_.vdd_backend;
            vcfg.width = vdd_w;
            vcfg.height = vdd_h;
            vcfg.refresh_hz = vdd_refresh_hz;
            vcfg.physical_width_mm = opt_.phys_width_mm;
            vcfg.physical_height_mm = opt_.phys_height_mm;
            vcfg.render_adapter_luid = target_gpu_luid;
            vcfg.has_render_adapter = has_target_gpu;
            vcfg.enable_hdr = (opt_.hdr_mode > 0);
            vcfg.hdr_max_nits = opt_.hdr_max_nits;
            vcfg.display_name = opt_.device_name.empty() ? "USB Display" : opt_.device_name;
            if (opt_.has_device_guid) {
                vcfg.has_stable_identity = true;
                vcfg.monitor_guid = opt_.device_guid;
                vcfg.stable_display_id = guid_to_stable_display_id(opt_.device_guid);
            }

            {
                char msg[180];
                std::snprintf(msg, sizeof(msg), "正在新建虚拟扩展副屏 (%dx%d @ %dHz 声明 / %dfps 推流)...",
                              vdd_w, vdd_h, vcfg.refresh_hz, opt_.fps);
                log(PW_LOG_INFO, msg);
            }

            auto vdd_logger = [this](const std::string &m) { log(PW_LOG_DEBUG, m); };
            std::string vdd_err;
            if (!vdd.create(vcfg, 8000, vdd_err, vdd_logger)) {
                if (vcfg.refresh_hz > opt_.fps) {
                    char msg[320];
                    std::snprintf(msg, sizeof(msg),
                                  "以 %dHz 声明虚拟副屏失败（%s），等待拓扑释放后回退到 %dHz 重试...",
                                  vcfg.refresh_hz, vdd_err.c_str(), opt_.fps);
                    log(PW_LOG_WARN, msg);
                    sleep_ms(350);
                    vcfg.refresh_hz = opt_.fps;
                    vdd_err.clear();
                    if (!vdd.create(vcfg, 8000, vdd_err, vdd_logger)) {
                        log(PW_LOG_ERROR, "创建虚拟扩展屏失败: " + vdd_err);
                        set_state(PW_STATE_ERROR, PW_ERR_INTERNAL, vdd_err);
                        running_.store(false, std::memory_order_release);
                        return;
                    }
                } else {
                    log(PW_LOG_ERROR, "创建虚拟扩展屏失败: " + vdd_err);
                    set_state(PW_STATE_ERROR, PW_ERR_INTERNAL, vdd_err);
                    running_.store(false, std::memory_order_release);
                    return;
                }
            }

            {
                char msg[256];
                std::snprintf(msg, sizeof(msg), "已通过 [%s] 创建虚拟副屏: %s (%dx%d @ %dHz)",
                              vdd.backend_name(), wide_to_utf8(vdd.gdi_device_name()).c_str(),
                              vdd_w, vdd_h, vcfg.refresh_hz);
                log(PW_LOG_INFO, msg);
            }

            if (opt_.hdr_mode > 0) {
                if (usbdisplay::set_display_hdr_enabled(vdd.output_adapter_luid(), vdd.output_target_id(), true)) {
                    log(PW_LOG_INFO, "已为虚拟副屏开启 Windows HDR 模式。");
                    sleep_ms(400);
                } else {
                    log(PW_LOG_WARN, "当前虚拟屏驱动未能自动开启 Windows HDR（可尝试 Sunshine VDD 或系统设置手动开启）。");
                }
            } else if (opt_.hdr_mode < 0) {
                // Hard rule: explicitly turn off Windows HDR on virtual display when --sdr / hdr_mode == -1.
                if (usbdisplay::set_display_hdr_enabled(vdd.output_adapter_luid(), vdd.output_target_id(), false)) {
                    log(PW_LOG_INFO, "已为虚拟副屏关闭 Windows HDR 模式（强制 SDR）。");
                    sleep_ms(350);
                }
            }
        }

        const uint16_t audio_port = opt_.enable_audio ? static_cast<uint16_t>(opt_.port + 1) : 0;
        const uint16_t control_port = static_cast<uint16_t>(opt_.port + 2);
        usbdisplay::AudioStreamer audio_streamer;
        usbdisplay::InputInjector input_injector;
        input_injector.set_log_callback(sub_logger);

        // Hard rule: 10-second unresponsive / disconnect auto-teardown timer.
        bool has_disconnect_timer = true;
        auto disconnect_since = Clock::now();
        bool ever_connected = false;
        bool timed_out_disconnect = false;
        bool logged_secure_desktop_wait = false;

        auto check_disconnect_timeout = [&]() -> bool {
            if (!has_disconnect_timer) return false;
            double secs = std::chrono::duration<double>(Clock::now() - disconnect_since).count();
            if (secs >= 10.0) {
                log(PW_LOG_WARN, "设备超过 10 秒无响应或已断开，自动结束投屏会话。");
                timed_out_disconnect = true;
                stop_flag_.store(true, std::memory_order_release);
                return true;
            }
            return false;
        };

        while (!stop_flag_.load(std::memory_order_acquire)) {
            if (check_disconnect_timeout()) break;

            set_state(ever_connected ? PW_STATE_RECONNECTING : PW_STATE_CONNECTING,
                      PW_OK,
                      ever_connected ? "正在重连设备..." : "正在连接设备...");

            auto displays = usbdisplay::enumerate_displays();
            if (displays.empty()) {
                log(PW_LOG_WARN, "未找到活动显示器，1 秒后重试...");
                sleep_ms(1000);
                continue;
            }

            usbdisplay::DisplayInfo disp{};
            audio_streamer.stop();
            if (vdd.active()) {
                bool found = false;
                auto wait_deadline = Clock::now() + std::chrono::seconds(4);
                while (!stop_flag_.load(std::memory_order_acquire) && Clock::now() < wait_deadline) {
                    if (find_display_by_name(displays, vdd.gdi_device_name(), disp)) {
                        found = true;
                        break;
                    }
                    sleep_ms(150);
                    displays = usbdisplay::enumerate_displays();
                }
                if (!found) {
                    std::string avail;
                    for (const auto &d : displays) {
                        if (!avail.empty()) avail += ", ";
                        avail += wide_to_utf8(d.output_name) + "(" + wide_to_utf8(d.adapter_name) + ")";
                    }
                    log(PW_LOG_WARN, "未在 DXGI 枚举中找到新建虚拟屏 " + wide_to_utf8(vdd.gdi_device_name()) +
                                     "（当前 DXGI: " + avail + "），1 秒后重试...");
                    sleep_ms(1000);
                    continue;
                }
            } else {
                int sel = opt_.display_index;
                if (sel < 0 || sel >= static_cast<int>(displays.size())) {
                    sel = 0;
                }
                disp = displays[static_cast<size_t>(sel)];
            }

            RECT target_rect{};
            target_rect.left = disp.left;
            target_rect.top = disp.top;
            target_rect.right = disp.left + disp.width;
            target_rect.bottom = disp.top + disp.height;
            input_injector.set_target_rect(target_rect);

            std::string err;
            int dev_w = 0, dev_h = 0;
            if (opt_.use_adb) {
                if (!usbdisplay::setup_adb_session(
                        opt_.adb_exe, opt_.serial, opt_.port, audio_port, control_port, opt_.launch_app, err, &stop_flag_)) {
                    if (!stop_flag_.load(std::memory_order_acquire)) {
                        if (!has_disconnect_timer) {
                            has_disconnect_timer = true;
                            disconnect_since = Clock::now();
                        }
                        log(PW_LOG_WARN, "等待 ADB 设备: " + err);
                        sleep_ms(1000);
                    }
                    continue;
                }
                if (!opt_.native_res && opt_.width == 0 && opt_.height == 0) {
                    usbdisplay::query_device_screen_size(opt_.adb_exe, opt_.serial, dev_w, dev_h, &stop_flag_);
                }
            }
            if (stop_flag_.load(std::memory_order_acquire)) break;

            if (opt_.enable_audio) {
                uint16_t cur_audio_ms = 100;
                {
                    std::lock_guard<std::mutex> hlk(hot_mu_);
                    cur_audio_ms = live_audio_buffer_ms_;
                }
                audio_streamer.start(opt_.host, audio_port, opt_.audio_device, sub_logger, cur_audio_ms);
            }

            usbdisplay::DesktopCapture capture;
            int out_w = 0, out_h = 0;
            bool use_hdr = (opt_.hdr_mode > 0) || (opt_.hdr_mode == 0 && !opt_.test_pattern && disp.hdr_active);
            if (opt_.test_pattern) {
                int pat_w = opt_.width;
                int pat_h = opt_.height;
                if (pat_w == 0 && pat_h == 0 && dev_w > 0 && dev_h > 0) {
                    int lo = std::min(dev_w, dev_h);
                    int hi = std::max(dev_w, dev_h);
                    pat_w = opt_.portrait ? lo : hi;
                    pat_h = opt_.portrait ? hi : lo;
                } else {
                    if (pat_w == 0) pat_w = disp.width;
                    if (pat_h == 0) pat_h = disp.height;
                }
                compute_output_size(opt_, pat_w, pat_h, dev_w, dev_h, out_w, out_h);
                bool pat_ok = has_target_gpu
                                  ? capture.init_test_pattern_on_adapter(target_gpu_luid, out_w, out_h, !force_cpu, use_hdr, err)
                                  : capture.init_test_pattern(disp, out_w, out_h, !force_cpu, use_hdr, err);
                if (!pat_ok) {
                    log(PW_LOG_WARN, "测试图初始化失败: " + err);
                    sleep_ms(1000);
                    continue;
                }
            } else {
                if (usbdisplay::is_secure_desktop_active()) {
                    if (!logged_secure_desktop_wait) {
                        log(PW_LOG_INFO, "当前处于系统安全桌面（如全屏 UAC 或锁屏），等待返回桌面后继续投屏...");
                        logged_secure_desktop_wait = true;
                    }
                    if (has_disconnect_timer) {
                        disconnect_since = Clock::now();
                    }
                    sleep_ms(250);
                    continue;
                }
                if (!capture.init(disp, !force_cpu, opt_.draw_cursor, use_hdr, err)) {
                    if (usbdisplay::is_secure_desktop_active()) {
                        if (!logged_secure_desktop_wait) {
                            log(PW_LOG_INFO, "当前处于系统安全桌面（如全屏 UAC 或锁屏），等待返回桌面后继续投屏...");
                            logged_secure_desktop_wait = true;
                        }
                        if (has_disconnect_timer) {
                            disconnect_since = Clock::now();
                        }
                        sleep_ms(250);
                        continue;
                    }
                    log(PW_LOG_WARN, "抓取初始化失败: " + err);
                    sleep_ms(1000);
                    continue;
                }
                logged_secure_desktop_wait = false;
                compute_output_size(opt_, capture.source_width(), capture.source_height(), dev_w, dev_h, out_w, out_h);
            }

            const LUID encode_luid = (opt_.has_gpu_luid && has_target_gpu) ? target_gpu_luid : capture.adapter_luid();
            const bool same_gpu = (encode_luid.LowPart == capture.adapter_luid().LowPart &&
                                   encode_luid.HighPart == capture.adapter_luid().HighPart);
            if (!same_gpu) {
                char msg[240];
                std::snprintf(msg, sizeof(msg),
                              "[GPU] 跨卡模式: 抓取显卡 LUID=%08lX:%08lX (%s) != 编码显卡 LUID=%08lX:%08lX (%s)，将使用 CPU 平面中转",
                              static_cast<unsigned long>(capture.adapter_luid().HighPart),
                              static_cast<unsigned long>(capture.adapter_luid().LowPart),
                              wide_to_utf8(disp.adapter_name).c_str(),
                              static_cast<unsigned long>(encode_luid.HighPart),
                              static_cast<unsigned long>(encode_luid.LowPart),
                              target_gpu_name.c_str());
                log(PW_LOG_INFO, msg);
            }

            usbdisplay::PyroEncoder encoder;
            if (!encoder.init(encode_luid,
                              capture.source_width(),
                              capture.source_height(),
                              out_w,
                              out_h,
                              opt_.chroma444,
                              use_hdr,
                              capture.is_hdr_fp16(),
                              opt_.force_linear,
                              (!force_cpu && same_gpu) ? capture.shared_texture_handle() : nullptr,
                              (!force_cpu && same_gpu) ? capture.shared_fence_handle() : nullptr,
                              err)) {
                log(PW_LOG_ERROR, "PyroWave 编码器初始化失败: " + err);
                set_state(PW_STATE_ERROR, PW_ERR_INTERNAL, err);
                break;
            }

            if (!encoder.using_gpu_interop()) {
                use_hdr = false;
                if (!capture.init_cpu_yuv_pipeline(out_w, out_h, opt_.chroma444, err)) {
                    log(PW_LOG_ERROR, "CPU YUV 管线初始化失败: " + err);
                    set_state(PW_STATE_ERROR, PW_ERR_INTERNAL, err);
                    break;
                }
            }

            const size_t max_frame_bytes =
                compute_frame_budget(opt_.frame_kb, opt_.bitrate_mbps, opt_.fps, opt_.chroma444, out_w, out_h);
            // Dynamic audio-headroom budget: starts at full target max_frame_bytes, and only backs off
            // if real-time link_ms indicates genuine ADB pipe saturation while audio is enabled.
            size_t active_frame_bytes = max_frame_bytes;
            const size_t min_audio_guard_bytes =
                std::max<size_t>(48 * 1024, (max_frame_bytes / 2 + 4095u) & ~size_t(4095u));
            bool audio_guard_active = false;

            {
                char msg[320];
                std::snprintf(msg, sizeof(msg),
                              "抓取 [%d] %s (%dx%d %s) -> 输出 %dx%d %s %s | 路径: %s | 帧上限: %zu KiB (~%.0f Mbps @ %dfps)",
                              disp.index,
                              wide_to_utf8(disp.output_name).c_str(),
                              capture.source_width(),
                              capture.source_height(),
                              capture.is_hdr_fp16() ? "FP16-scRGB" : "BGRA8",
                              out_w,
                              out_h,
                              opt_.chroma444 ? "4:4:4" : "4:2:0",
                              use_hdr ? "HDR10 Full" : "SDR Full",
                              encoder.using_gpu_interop() ? "D3D11->Vulkan GPU零拷贝" : "D3D11->CPU平面上传",
                              max_frame_bytes / 1024,
                              (static_cast<double>(max_frame_bytes) * 8.0 * opt_.fps) / 1e6,
                              opt_.fps);
                log(PW_LOG_INFO, msg);
            }

            bool got_initial = false;
            bool init_need_rebuild = false;
            uint64_t pattern_frame_idx = 0;
            if (opt_.test_pattern) {
                capture.render_test_pattern(pattern_frame_idx++);
                got_initial = true;
            } else {
                auto init_deadline = Clock::now() + std::chrono::seconds(5);
                int init_access_lost_count = 0;
                while (!stop_flag_.load(std::memory_order_acquire) && Clock::now() < init_deadline) {
                    auto st = capture.acquire(100, false, err);
                    if (st == usbdisplay::CaptureStatus::FrameReady) {
                        got_initial = true;
                        break;
                    }
                    if (st == usbdisplay::CaptureStatus::AccessLost) {
                        init_access_lost_count++;
                        log(PW_LOG_DEBUG, "[DXGI] 首帧抓取遇到 AccessLost（" + err +
                                          "，secure_desktop=" + (usbdisplay::is_secure_desktop_active() ? "1" : "0") +
                                          "，第 " + std::to_string(init_access_lost_count) + " 次），尝试原地重建抓取...");
                        if (init_access_lost_count > 3) {
                            init_need_rebuild = true;
                            break;
                        }
                        bool mode_changed = false;
                        std::string re_err;
                        bool reacquired = false;
                        auto re_deadline = Clock::now() + std::chrono::milliseconds(1500);
                        while (!stop_flag_.load(std::memory_order_acquire) && Clock::now() < re_deadline) {
                            if (capture.reacquire_duplication(disp, use_hdr, mode_changed, re_err)) {
                                if (mode_changed) {
                                    err = re_err;
                                    init_need_rebuild = true;
                                } else {
                                    reacquired = true;
                                }
                                break;
                            }
                            if (usbdisplay::is_secure_desktop_active()) {
                                // Pause disconnect timer while local UAC/Lock screen is active.
                                if (has_disconnect_timer) disconnect_since = Clock::now();
                                re_deadline = Clock::now() + std::chrono::milliseconds(1500);
                                init_deadline = Clock::now() + std::chrono::seconds(5);
                            }
                            sleep_ms(150);
                        }
                        if (reacquired) {
                            continue;
                        }
                        if (!re_err.empty()) err = re_err;
                        init_need_rebuild = true;
                        break;
                    }
                    if (st == usbdisplay::CaptureStatus::Error) {
                        break;
                    }
                }
            }
            if (stop_flag_.load(std::memory_order_acquire)) break;
            if (!got_initial) {
                log(PW_LOG_WARN, "未获取到首帧画面（" + (err.empty() ? std::string("超时") : err) + "），重试...");
                sleep_ms(init_need_rebuild ? 250 : 500);
                continue;
            }

            usbdisplay::CpuYuvFrame cpu_yuv;
            usbdisplay::EncodedFrame encoded{};
            auto encode_current = [&]() -> bool {
                if (encoder.using_gpu_interop()) {
                    uint64_t fval = capture.signal_gpu_fence();
                    if (fval == 0) {
                        err = "D3D11 fence signal failed";
                        return false;
                    }
                    return encoder.encode_gpu(fval, active_frame_bytes, encoded, err);
                } else {
                    if (!capture.readback_cpu_yuv(cpu_yuv, err)) return false;
                    return encoder.encode_cpu(cpu_yuv, active_frame_bytes, encoded, err);
                }
            };

            if (!encode_current()) {
                if (encoder.using_gpu_interop()) {
                    log(PW_LOG_WARN, "GPU 零拷贝编码失败（" + err + "），自动回退到 CPU 平面上传路径。");
                    force_cpu = true;
                    continue;
                }
                log(PW_LOG_WARN, "首帧编码失败: " + err);
                sleep_ms(1000);
                continue;
            }

            usbdisplay::Pwd1Client client;
            bool connected = false;
            auto conn_deadline = Clock::now() + std::chrono::seconds(4);
            if (has_disconnect_timer) {
                auto max_dl = disconnect_since + std::chrono::seconds(10);
                if (max_dl < conn_deadline) conn_deadline = max_dl;
            }
            size_t first_wire_bytes = 0;
            while (!stop_flag_.load(std::memory_order_acquire) && !check_disconnect_timeout() && Clock::now() < conn_deadline) {
                if (client.connect(opt_.host, opt_.port, out_w, out_h, opt_.chroma444, use_hdr, 2000, err, &stop_flag_)) {
                    if (client.send_frame(encoded.packets, encoded.num_packets,
                                          encoded.bitstream, encoded.bitstream_size,
                                          &first_wire_bytes, err)) {
                        connected = true;
                        break;
                    }
                    client.close();
                }
                sleep_ms(250);
            }

            if (stop_flag_.load(std::memory_order_acquire) || check_disconnect_timeout()) break;
            if (!connected) {
                if (!has_disconnect_timer) {
                    has_disconnect_timer = true;
                    disconnect_since = Clock::now();
                }
                log(PW_LOG_WARN, "无法连上平板接收端（" + err + "），重试...");
                sleep_ms(500);
                continue;
            }

            has_disconnect_timer = false;
            ever_connected = true;

            usbdisplay::ControlClient control_client;
            usbdisplay::EvdevGrabber evdev_grabber;
            uint8_t active_exclusive_mode = 0;

            auto apply_input_mask_and_exclusive = [&](uint8_t mask) {
                std::string send_err;
                control_client.send_input_mask(mask, send_err);
                if ((mask & 0x0C) != 0) {
                    if (opt_.use_adb) {
                        std::string grab_reason;
                        if (evdev_grabber.start(opt_.adb_exe, opt_.serial, mask,
                                                &input_injector, &control_client, grab_reason,
                                                opt_.pw_input_grab_path, &stop_flag_, sub_logger)) {
                            active_exclusive_mode = 2;
                            control_client.send_exclusive_mode(2, send_err);
                            log(PW_LOG_INFO, "[input] Layer 2 内核级键鼠独占已启用 (" + grab_reason + ")");
                        } else {
                            active_exclusive_mode = 1;
                            control_client.send_exclusive_mode(1, send_err);
                            log(PW_LOG_INFO, "[input] Layer 2 回退到 Layer 1 应用级键鼠独占 (" + grab_reason + ")");
                        }
                    } else {
                        active_exclusive_mode = 1;
                        control_client.send_exclusive_mode(1, send_err);
                    }
                } else {
                    evdev_grabber.stop();
                    active_exclusive_mode = 0;
                    control_client.send_exclusive_mode(0, send_err);
                }
            };

            {
                std::string ctrl_err;
                if (control_client.connect(opt_.host, control_port, 2000, ctrl_err, &stop_flag_)) {
                    uint8_t cur_orient = 0, cur_mask = 0, cur_gamut = 0, cur_gamma = 0;
                    uint16_t cur_nits = 1000, cur_audio_ms = 100;
                    {
                        std::lock_guard<std::mutex> hlk(hot_mu_);
                        cur_orient = live_orientation_;
                        cur_mask = live_input_mask_;
                        cur_gamut = live_color_gamut_;
                        cur_gamma = live_gamma_mode_;
                        cur_nits = live_hdr_max_nits_;
                        cur_audio_ms = live_audio_buffer_ms_;
                        dirty_orientation_ = false;
                        dirty_input_mask_ = false;
                        dirty_color_config_ = false;
                        dirty_audio_buffer_ = false;
                    }
                    std::string send_err;
                    control_client.send_session_mode(PW_SESSION_VIDEO, send_err);
                    control_client.send_orientation(cur_orient, send_err);
                    control_client.send_color_config(cur_gamut, cur_gamma, cur_nits, send_err);
                    control_client.send_audio_buffer_ms(cur_audio_ms, send_err);
                    audio_streamer.set_buffer_ms(cur_audio_ms);
                    control_client.start_reader(&input_injector);
                    apply_input_mask_and_exclusive(cur_mask);
                } else {
                    log(PW_LOG_WARN, "PWC1 控制通道未连接（" + ctrl_err + "），继续仅视频/音频串流。");
                }
            }

            {
                char msg[160];
                std::snprintf(msg, sizeof(msg), "已连接平板并出图！首帧 %.1f KiB", first_wire_bytes / 1024.0);
                log(PW_LOG_INFO, msg);
            }
            set_state(PW_STATE_STREAMING, PW_OK, "正在实时投屏");

            auto next_frame_time = Clock::now() + frame_interval;
            auto stats_window_start = Clock::now();
            uint64_t win_frames = 1;
            uint64_t win_bytes = first_wire_bytes;
            double win_enc_ms = 0.0;
            double win_ack_ms = 0.0;
            uint64_t win_acks = 0;
            std::deque<Clock::time_point> pending_sends;
            bool stream_broken = false;
            bool need_pipeline_rebuild = false;
            int consecutive_access_lost = 0;

            auto apply_pending_hot_updates = [&]() {
                bool do_orient = false, do_mask = false, do_color = false, do_audio_buf = false;
                uint8_t orient = 0, mask = 0, gamut = 0, gamma = 0;
                uint16_t nits = 1000, audio_ms = 100;
                {
                    std::lock_guard<std::mutex> hlk(hot_mu_);
                    if (dirty_audio_buffer_) {
                        do_audio_buf = true;
                        audio_ms = live_audio_buffer_ms_;
                        dirty_audio_buffer_ = false;
                    }
                    if (control_client.is_connected()) {
                        if (dirty_orientation_) {
                            do_orient = true;
                            orient = live_orientation_;
                            dirty_orientation_ = false;
                        }
                        if (dirty_input_mask_) {
                            do_mask = true;
                            mask = live_input_mask_;
                            dirty_input_mask_ = false;
                        }
                        if (dirty_color_config_) {
                            do_color = true;
                            gamut = live_color_gamut_;
                            gamma = live_gamma_mode_;
                            nits = live_hdr_max_nits_;
                            dirty_color_config_ = false;
                        }
                    }
                }
                std::string send_err;
                if (do_audio_buf) {
                    audio_streamer.set_buffer_ms(audio_ms);
                    if (control_client.is_connected()) {
                        control_client.send_audio_buffer_ms(audio_ms, send_err);
                    }
                }
                if (do_orient) {
                    control_client.send_orientation(orient, send_err);
                }
                if (do_color) {
                    control_client.send_color_config(gamut, gamma, nits, send_err);
                }
                if (do_mask) {
                    apply_input_mask_and_exclusive(mask);
                }
            };

            auto emit_stats_window = [&](double win_sec) {
                // Keep touch/stylus target rect synced even if the user drags monitor layout in Windows Settings.
                if (!disp.output_name.empty()) {
                    DEVMODEW dm{};
                    dm.dmSize = sizeof(dm);
                    if (EnumDisplaySettingsExW(disp.output_name.c_str(), ENUM_CURRENT_SETTINGS, &dm, 0) &&
                        dm.dmPelsWidth > 0 && dm.dmPelsHeight > 0) {
                        RECT live_rect{};
                        live_rect.left = dm.dmPosition.x;
                        live_rect.top = dm.dmPosition.y;
                        live_rect.right = dm.dmPosition.x + static_cast<LONG>(dm.dmPelsWidth);
                        live_rect.bottom = dm.dmPosition.y + static_cast<LONG>(dm.dmPelsHeight);
                        input_injector.set_target_rect(live_rect);
                    }
                }
                if (!cbs_.on_telemetry) return;
                double fps_now = win_frames > 0 ? (win_frames / win_sec) : 0.0;
                double mbps = (win_bytes * 8.0) / (win_sec * 1e6);
                double avg_enc = win_frames > 0 ? (win_enc_ms / win_frames) : 0.0;
                double avg_ack = win_acks > 0 ? (win_ack_ms / win_acks) : 0.0;

                auto ct = control_client.get_telemetry();
                double dec_ms = 0.0;
                double link_ms = 0.0;
                double dec_load = 0.0;
                double fps_for_load = fps_now > 0.1 ? fps_now : static_cast<double>(std::max(1, opt_.fps));

                if (ct.fresh && ct.dec_avg_us > 0) {
                    dec_ms = ct.dec_avg_us / 1000.0;
                    dec_load = std::clamp(ct.dec_load_pct_x10 / 10.0, 0.0, 100.0);
                    link_ms = std::max(0.0, avg_ack - dec_ms);
                } else if (avg_ack > 0.0) {
                    link_ms = avg_ack * 0.4;
                    dec_ms = std::max(0.0, avg_ack - link_ms);
                    dec_load = std::min(100.0, dec_ms / (1000.0 / fps_for_load) * 100.0);
                }
                double total_ms = avg_enc + link_ms + dec_ms;
                double enc_load = std::min(100.0, avg_enc / (1000.0 / fps_for_load) * 100.0);

                // Real-time audio-headroom bandwidth guard: when audio is enabled and the shared ADB pipe
                // actually saturates (link_ms > 90% of frame budget), dynamically trim video frame budget
                // so PWA1 audio (1.54 Mbps PCM + burst margin) and PWC1 control never starve; smoothly recover
                // back to full target bitrate once link_ms drops below 65% of frame budget.
                if (opt_.enable_audio && !opt_.test_pattern && win_acks >= 4 && max_frame_bytes > min_audio_guard_bytes) {
                    const double target_budget_ms = 1000.0 / static_cast<double>(std::max(1, opt_.fps));
                    if (link_ms > target_budget_ms * 0.90) {
                        size_t next_bytes = static_cast<size_t>(active_frame_bytes * 0.90);
                        next_bytes = std::max(min_audio_guard_bytes, (next_bytes + 4095u) & ~size_t(4095u));
                        if (next_bytes < active_frame_bytes) {
                            active_frame_bytes = next_bytes;
                            if (!audio_guard_active) {
                                audio_guard_active = true;
                                char gmsg[180];
                                std::snprintf(gmsg, sizeof(gmsg),
                                              "[音频带宽保护] 检测到链路拥塞 (link %.1f ms / %.1f ms)，动态回退视频帧预算至 %zu KiB 以保障音频",
                                              link_ms, target_budget_ms, active_frame_bytes / 1024);
                                log(PW_LOG_DEBUG, gmsg);
                            }
                        }
                    } else if (active_frame_bytes < max_frame_bytes && link_ms < target_budget_ms * 0.65) {
                        size_t next_bytes = static_cast<size_t>(active_frame_bytes * 1.05) + 4096u;
                        next_bytes = std::min(max_frame_bytes, (next_bytes + 4095u) & ~size_t(4095u));
                        active_frame_bytes = next_bytes;
                        if (active_frame_bytes >= max_frame_bytes && audio_guard_active) {
                            audio_guard_active = false;
                            log(PW_LOG_DEBUG, "[音频带宽保护] 链路余量恢复，已还原目标视频码率。");
                        }
                    }
                }

                PwTelemetry tel{};
                tel.struct_size = sizeof(PwTelemetry);
                tel.out_width = static_cast<uint32_t>(out_w);
                tel.out_height = static_cast<uint32_t>(out_h);
                tel.is_hdr = use_hdr ? 1u : 0u;
                tel.is_gpu_interop = encoder.using_gpu_interop() ? 1u : 0u;
                tel.exclusive_mode = evdev_grabber.active() ? 2u : active_exclusive_mode;
                tel.enc_ms = avg_enc;
                tel.link_ms = link_ms;
                tel.dec_ms = dec_ms;
                tel.total_ms = total_ms;
                tel.fps = fps_now;
                tel.mbps = mbps;
                tel.enc_load = enc_load;
                tel.dec_load = dec_load;
                cbs_.on_telemetry(&tel, cbs_.user_data);
            };

            auto drain_ready_acks = [&](int poll_ms) -> bool {
                while (!pending_sends.empty() && client.poll_ack_ready(poll_ms)) {
                    poll_ms = 0;
                    if (!client.wait_ack(err)) {
                        log(PW_LOG_WARN, "连接中断（" + err + "），准备重连...");
                        stream_broken = true;
                        return false;
                    }
                    auto now_ack = Clock::now();
                    win_ack_ms += std::chrono::duration<double, std::milli>(now_ack - pending_sends.front()).count();
                    win_acks++;
                    pending_sends.pop_front();
                }
                return true;
            };

            while (!stop_flag_.load(std::memory_order_acquire) && !stream_broken) {
                apply_pending_hot_updates();

                if (control_client.take_reconnect_request()) {
                    log(PW_LOG_INFO, "收到平板主动重连请求，正在重建会话...");
                    has_disconnect_timer = true;
                    disconnect_since = Clock::now();
                    break;
                }

                if (control_client.was_connected() && !control_client.is_connected()) {
                    log(PW_LOG_WARN, "控制通道已断开（平板端可能已退出或拔线），准备重连...");
                    has_disconnect_timer = true;
                    disconnect_since = Clock::now();
                    break;
                }

                if (!drain_ready_acks(0)) break;

                auto now = Clock::now();
                if (now < next_frame_time) {
                    auto wait_ms = std::chrono::duration_cast<std::chrono::milliseconds>(next_frame_time - now).count();
                    if (wait_ms > 1) {
                        if (!pending_sends.empty()) {
                            if (!drain_ready_acks(static_cast<int>(wait_ms - 1))) break;
                        } else {
                            sleep_ms(static_cast<int>(wait_ms - 1));
                        }
                    }
                    while (Clock::now() < next_frame_time && !stop_flag_.load(std::memory_order_acquire)) {
                        std::this_thread::yield();
                    }
                }
                if (stop_flag_.load(std::memory_order_acquire)) break;

                usbdisplay::CaptureStatus st = usbdisplay::CaptureStatus::FrameReady;
                if (opt_.test_pattern) {
                    capture.render_test_pattern(pattern_frame_idx++);
                } else {
                    st = capture.acquire(pending_sends.empty() ? 50 : 10, false, err);
                }
                if (st == usbdisplay::CaptureStatus::NoChange) {
                    if (!drain_ready_acks(5)) break;
                    next_frame_time = Clock::now();
                    auto now_idle = Clock::now();
                    double win_sec = std::chrono::duration<double>(now_idle - stats_window_start).count();
                    if (win_sec >= 0.5) {
                        emit_stats_window(win_sec);
                        stats_window_start = now_idle;
                        win_frames = 0;
                        win_bytes = 0;
                        win_enc_ms = 0.0;
                        win_ack_ms = 0.0;
                        win_acks = 0;
                    }
                    continue;
                }
                if (st == usbdisplay::CaptureStatus::AccessLost) {
                    // Full-screen UAC / Secure Desktop / lock screen / display mode switch:
                    // Keep the TCP video/control/audio connections and virtual display alive and
                    // attempt in-place DXGI duplication recovery instead of dropping the session.
                    input_injector.reset_all();
                    consecutive_access_lost++;
                    const bool on_secure_desk = usbdisplay::is_secure_desktop_active();
                    if (!on_secure_desk && consecutive_access_lost >= 3) {
                        log(PW_LOG_INFO, "连续多次遇到显示访问重置（" + err + "），正在重建 D3D11 抓取与编码管线...");
                        need_pipeline_rebuild = true;
                        break;
                    }
                    log(PW_LOG_INFO, "检测到系统安全桌面（如全屏 UAC）或显示切换（" + err + "），保持连接并等待恢复画面...");

                    bool recovered = false;
                    bool has_non_uac_fail_since = false;
                    auto non_uac_fail_since = Clock::now();
                    std::string last_re_err;

                    while (!stop_flag_.load(std::memory_order_acquire) && !stream_broken) {
                        if (control_client.take_reconnect_request()) {
                            log(PW_LOG_INFO, "收到平板主动重连请求，正在重建会话...");
                            has_disconnect_timer = true;
                            disconnect_since = Clock::now();
                            stream_broken = true;
                            break;
                        }
                        if (control_client.was_connected() && !control_client.is_connected()) {
                            log(PW_LOG_WARN, "控制通道已断开（平板端可能已退出或拔线），准备重连...");
                            has_disconnect_timer = true;
                            disconnect_since = Clock::now();
                            stream_broken = true;
                            break;
                        }
                        if (!drain_ready_acks(0)) break;

                        bool mode_changed = false;
                        std::string re_err;
                        if (capture.reacquire_duplication(disp, use_hdr, mode_changed, re_err)) {
                            if (mode_changed) {
                                log(PW_LOG_INFO, "显示分辨率或色彩模式已变化（" + re_err + "），正在无缝重建编码管线...");
                                need_pipeline_rebuild = true;
                            } else {
                                log(PW_LOG_INFO, "桌面抓取已无缝恢复，继续实时投屏。");
                                recovered = true;
                            }
                            break;
                        }

                        last_re_err = re_err;
                        if (usbdisplay::is_secure_desktop_active()) {
                            // Still on UAC / Lock screen: wait patiently without timing out.
                            has_non_uac_fail_since = false;
                        } else {
                            if (!has_non_uac_fail_since) {
                                has_non_uac_fail_since = true;
                                non_uac_fail_since = Clock::now();
                            } else if (std::chrono::duration<double>(Clock::now() - non_uac_fail_since).count() >= 2.5) {
                                log(PW_LOG_INFO, "显示拓扑已变化（" + last_re_err + "），正在重新探测显示器并重建抓取...");
                                need_pipeline_rebuild = true;
                                break;
                            }
                        }

                        auto now_wait = Clock::now();
                        double win_sec = std::chrono::duration<double>(now_wait - stats_window_start).count();
                        if (win_sec >= 0.5) {
                            emit_stats_window(win_sec);
                            stats_window_start = now_wait;
                            win_frames = 0;
                            win_bytes = 0;
                            win_enc_ms = 0.0;
                            win_ack_ms = 0.0;
                            win_acks = 0;
                        }

                        sleep_ms(150);
                    }

                    if (recovered) {
                        next_frame_time = Clock::now();
                        stats_window_start = Clock::now();
                        win_frames = 0;
                        win_bytes = 0;
                        win_enc_ms = 0.0;
                        win_ack_ms = 0.0;
                        win_acks = 0;
                        continue;
                    }
                    break;
                }
                if (st == usbdisplay::CaptureStatus::Error) {
                    log(PW_LOG_ERROR, "抓取错误: " + err);
                    break;
                }

                consecutive_access_lost = 0;
                next_frame_time = Clock::now() + frame_interval;

                auto t0 = Clock::now();
                if (!encode_current()) {
                    if (encoder.using_gpu_interop()) {
                        log(PW_LOG_WARN, "GPU 零拷贝编码异常（" + err + "），回退到 CPU 平面上传路径。");
                        force_cpu = true;
                    } else {
                        log(PW_LOG_ERROR, "编码失败: " + err);
                    }
                    break;
                }
                auto t1 = Clock::now();

                while (static_cast<int>(pending_sends.size()) >= opt_.max_in_flight) {
                    if (!client.wait_ack(err)) {
                        log(PW_LOG_WARN, "连接中断（" + err + "），准备重连...");
                        stream_broken = true;
                        break;
                    }
                    auto now_ack = Clock::now();
                    win_ack_ms += std::chrono::duration<double, std::milli>(now_ack - pending_sends.front()).count();
                    win_acks++;
                    pending_sends.pop_front();
                }
                if (stream_broken) break;

                size_t wire_bytes = 0;
                auto send_start = Clock::now();
                if (!client.send_frame_only(encoded.packets, encoded.num_packets,
                                            encoded.bitstream, encoded.bitstream_size,
                                            &wire_bytes, err)) {
                    log(PW_LOG_WARN, "连接中断（" + err + "），准备重连...");
                    break;
                }
                pending_sends.push_back(send_start);

                if (opt_.max_in_flight <= 1) {
                    if (!client.wait_ack(err)) {
                        log(PW_LOG_WARN, "连接中断（" + err + "），准备重连...");
                        break;
                    }
                    auto now_ack = Clock::now();
                    win_ack_ms += std::chrono::duration<double, std::milli>(now_ack - pending_sends.front()).count();
                    win_acks++;
                    pending_sends.pop_front();
                } else {
                    if (!drain_ready_acks(0)) break;
                }
                auto t2 = Clock::now();

                win_frames++;
                win_bytes += wire_bytes;
                win_enc_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();

                double win_sec = std::chrono::duration<double>(t2 - stats_window_start).count();
                if (win_sec >= 0.5) {
                    emit_stats_window(win_sec);
                    stats_window_start = t2;
                    win_frames = 0;
                    win_bytes = 0;
                    win_enc_ms = 0.0;
                    win_ack_ms = 0.0;
                    win_acks = 0;
                }
            }

            evdev_grabber.stop();
            if (control_client.is_connected()) {
                std::string stop_ex_err;
                control_client.send_exclusive_mode(0, stop_ex_err);
            }
            control_client.close();
            client.close();
            input_injector.reset_all();

            if (!stop_flag_.load(std::memory_order_acquire)) {
                if (!need_pipeline_rebuild) {
                    if (!has_disconnect_timer) {
                        has_disconnect_timer = true;
                        disconnect_since = Clock::now();
                    }
                    if (!check_disconnect_timeout()) {
                        sleep_ms(500);
                    }
                } else {
                    sleep_ms(150);
                }
            }
        }

        audio_streamer.stop();
        input_injector.reset_all();
        if (vdd.active()) {
            log(PW_LOG_INFO, "正在销毁临时虚拟副屏 (" + wide_to_utf8(vdd.gdi_device_name()) + ")...");
            vdd.destroy();
        }
        log(PW_LOG_INFO, "已停止投屏。");

        if (state_.load(std::memory_order_acquire) != PW_STATE_ERROR) {
            if (timed_out_disconnect) {
                set_state(PW_STATE_STOPPED, PW_ERR_NOT_CONNECTED, "设备超过 10 秒无响应或已断开");
            } else {
                set_state(PW_STATE_STOPPED, PW_OK, "已停止投屏");
            }
        }
        running_.store(false, std::memory_order_release);
    }

    // Headless Audio-Only / Audio + Peripherals session (zero GPU capture/encode, zero VDD).
    void run_headless_audio_session(const usbdisplay::LogFn &sub_logger) {
        const bool with_peripherals = (opt_.session_mode == PW_SESSION_AUDIO_PERIPHERALS);
        const uint16_t audio_port = static_cast<uint16_t>(opt_.port + 1);
        const uint16_t control_port = static_cast<uint16_t>(opt_.port + 2);

        log(PW_LOG_INFO, with_peripherals
                             ? "启动无画面模式：音频与外设回传（后台/锁屏音频 + 内核级键鼠/触控板独占）..."
                             : "启动无画面模式：仅音频传输（48 kHz 16-bit 无损立体声，支持后台与锁屏播放）...");

        usbdisplay::AudioStreamer audio_streamer;
        usbdisplay::InputInjector input_injector;
        input_injector.set_log_callback(sub_logger);

        // Set primary display rect for any fallback absolute mouse events.
        auto displays = usbdisplay::enumerate_displays();
        if (!displays.empty()) {
            const auto &d = displays[0];
            RECT r{d.left, d.top, d.left + d.width, d.top + d.height};
            input_injector.set_target_rect(r);
        }

        bool has_disconnect_timer = true;
        auto disconnect_since = Clock::now();
        bool ever_connected = false;
        bool timed_out_disconnect = false;

        auto check_disconnect_timeout = [&]() -> bool {
            if (!has_disconnect_timer) return false;
            double secs = std::chrono::duration<double>(Clock::now() - disconnect_since).count();
            if (secs >= 10.0) {
                log(PW_LOG_WARN, "设备超过 10 秒无响应或已断开，自动结束会话。");
                timed_out_disconnect = true;
                stop_flag_.store(true, std::memory_order_release);
                return true;
            }
            return false;
        };

        while (!stop_flag_.load(std::memory_order_acquire)) {
            if (check_disconnect_timeout()) break;

            set_state(ever_connected ? PW_STATE_RECONNECTING : PW_STATE_CONNECTING,
                      PW_OK,
                      ever_connected ? "正在重连设备音频服务..." : "正在连接设备音频服务...");

            std::string err;
            if (opt_.use_adb) {
                if (!usbdisplay::setup_adb_session(
                        opt_.adb_exe, opt_.serial, 0, audio_port, control_port, false, err, &stop_flag_)) {
                    if (!stop_flag_.load(std::memory_order_acquire)) {
                        if (!has_disconnect_timer) {
                            has_disconnect_timer = true;
                            disconnect_since = Clock::now();
                        }
                        log(PW_LOG_WARN, "等待 ADB 设备: " + err);
                        sleep_ms(800);
                    }
                    continue;
                }
            }
            if (stop_flag_.load(std::memory_order_acquire)) break;

            uint16_t cur_audio_ms = 100;
            uint8_t cur_mask = 0;
            {
                std::lock_guard<std::mutex> hlk(hot_mu_);
                cur_audio_ms = live_audio_buffer_ms_;
                cur_mask = with_peripherals ? static_cast<uint8_t>(live_input_mask_ & 0x1Cu) : 0u;
                dirty_audio_buffer_ = false;
                dirty_input_mask_ = false;
            }

            audio_streamer.start(opt_.host, audio_port, opt_.audio_device, sub_logger, cur_audio_ms);

            usbdisplay::ControlClient control_client;
            usbdisplay::EvdevGrabber evdev_grabber;
            uint8_t active_exclusive_mode = 0;

            auto apply_peripheral_mask = [&](uint8_t mask) {
                uint8_t eff_mask = with_peripherals ? static_cast<uint8_t>(mask & 0x1Cu) : 0u;
                std::string send_err;
                if (control_client.is_connected()) {
                    control_client.send_input_mask(eff_mask, send_err);
                }
                if (with_peripherals && (eff_mask & 0x0Cu) != 0) {
                    if (opt_.use_adb) {
                        // Bit 0x80 enables hotplug watch mode in pw-input-grab so Bluetooth/USB
                        // keyboard/mouse/trackpad can connect, sleep, or wake while in background/lock-screen.
                        std::string grab_reason;
                        if (evdev_grabber.start(opt_.adb_exe, opt_.serial,
                                                static_cast<uint8_t>(eff_mask | 0x80u),
                                                &input_injector, &control_client, grab_reason,
                                                opt_.pw_input_grab_path, &stop_flag_, sub_logger)) {
                            active_exclusive_mode = 2;
                            if (control_client.is_connected()) control_client.send_exclusive_mode(2, send_err);
                            log(PW_LOG_INFO, "[input] 后台外设内核级独占已启用 (" + grab_reason + ")");
                        } else {
                            active_exclusive_mode = 1;
                            if (control_client.is_connected()) control_client.send_exclusive_mode(1, send_err);
                            log(PW_LOG_WARN, "[input] 内核级外设独占不可用 (" + grab_reason + ")，打开客户端前台窗口可使用应用级回传");
                        }
                    } else {
                        active_exclusive_mode = 1;
                        if (control_client.is_connected()) control_client.send_exclusive_mode(1, send_err);
                    }
                } else {
                    evdev_grabber.stop();
                    active_exclusive_mode = 0;
                    if (control_client.is_connected()) control_client.send_exclusive_mode(0, send_err);
                }
            };

            // Wait up to 4s for either audio stream or PWC1 control channel to come online.
            bool connected = false;
            auto conn_deadline = Clock::now() + std::chrono::seconds(4);
            while (!stop_flag_.load(std::memory_order_acquire) && !check_disconnect_timeout() && Clock::now() < conn_deadline) {
                if (!control_client.is_connected()) {
                    std::string ctrl_err;
                    if (control_client.connect(opt_.host, control_port, 1200, ctrl_err, &stop_flag_)) {
                        std::string send_err;
                        control_client.send_session_mode(opt_.session_mode, send_err);
                        control_client.send_audio_buffer_ms(cur_audio_ms, send_err);
                        control_client.start_reader(&input_injector);
                    }
                }
                if (audio_streamer.is_streaming() || control_client.is_connected()) {
                    connected = true;
                    break;
                }
                sleep_ms(200);
            }

            if (stop_flag_.load(std::memory_order_acquire) || check_disconnect_timeout()) {
                evdev_grabber.stop();
                control_client.close();
                audio_streamer.stop();
                break;
            }

            if (!connected) {
                if (!has_disconnect_timer) {
                    has_disconnect_timer = true;
                    disconnect_since = Clock::now();
                }
                audio_streamer.stop();
                control_client.close();
                log(PW_LOG_WARN, "无法连上设备后台音频服务，重试...");
                sleep_ms(400);
                continue;
            }

            has_disconnect_timer = false;
            ever_connected = true;
            apply_peripheral_mask(cur_mask);

            set_state(PW_STATE_STREAMING, PW_OK,
                      with_peripherals ? "正在音频与外设回传" : "正在传输无损音频");

            auto last_tel = Clock::now();
            bool lost_link = false;
            while (!stop_flag_.load(std::memory_order_acquire)) {
                // Apply hot-updates (audio buffer & peripheral mask)
                bool do_audio_buf = false, do_mask = false;
                uint16_t next_audio_ms = 100;
                uint8_t next_mask = 0;
                {
                    std::lock_guard<std::mutex> hlk(hot_mu_);
                    if (dirty_audio_buffer_) {
                        do_audio_buf = true;
                        next_audio_ms = live_audio_buffer_ms_;
                        dirty_audio_buffer_ = false;
                    }
                    if (dirty_input_mask_) {
                        do_mask = true;
                        next_mask = live_input_mask_;
                        dirty_input_mask_ = false;
                    }
                }
                if (do_audio_buf) {
                    audio_streamer.set_buffer_ms(next_audio_ms);
                    if (control_client.is_connected()) {
                        std::string send_err;
                        control_client.send_audio_buffer_ms(next_audio_ms, send_err);
                    }
                }
                if (do_mask) {
                    apply_peripheral_mask(next_mask);
                }

                if (control_client.take_reconnect_request()) {
                    log(PW_LOG_INFO, "收到设备主动重连/断开请求...");
                    lost_link = true;
                    break;
                }

                bool audio_ok = audio_streamer.is_streaming();
                bool ctrl_ok = control_client.is_connected();
                if (!audio_ok && !ctrl_ok) {
                    log(PW_LOG_WARN, "音频与控制通道均已断开，准备重连...");
                    lost_link = true;
                    break;
                }
                if (control_client.was_connected() && !ctrl_ok) {
                    log(PW_LOG_WARN, "控制通道已断开（设备端可能已停止或断开连接），准备重连...");
                    lost_link = true;
                    break;
                }

                auto now = Clock::now();
                if (std::chrono::duration<double>(now - last_tel).count() >= 0.5) {
                    last_tel = now;
                    if (cbs_.on_telemetry) {
                        PwTelemetry tel{};
                        tel.struct_size = sizeof(PwTelemetry);
                        tel.exclusive_mode = evdev_grabber.active() ? 2u : active_exclusive_mode;
                        tel.mbps = audio_ok ? 1.54 : 0.0;
                        cbs_.on_telemetry(&tel, cbs_.user_data);
                    }
                }

                sleep_ms(100);
            }

            evdev_grabber.stop();
            if (control_client.is_connected()) {
                std::string send_err;
                control_client.send_exclusive_mode(0, send_err);
                control_client.send_session_mode(PW_SESSION_VIDEO, send_err);
            }
            control_client.close();
            audio_streamer.stop();
            input_injector.reset_all();

            if (!stop_flag_.load(std::memory_order_acquire) && lost_link) {
                if (!has_disconnect_timer) {
                    has_disconnect_timer = true;
                    disconnect_since = Clock::now();
                }
                if (!check_disconnect_timeout()) {
                    sleep_ms(500);
                }
            }
        }

        audio_streamer.stop();
        input_injector.reset_all();
        log(PW_LOG_INFO, "已停止无画面音频会话。");

        if (state_.load(std::memory_order_acquire) != PW_STATE_ERROR) {
            if (timed_out_disconnect) {
                set_state(PW_STATE_STOPPED, PW_ERR_NOT_CONNECTED, "设备超过 10 秒无响应或已断开");
            } else {
                set_state(PW_STATE_STOPPED, PW_OK, "已断开连接");
            }
        }
        running_.store(false, std::memory_order_release);
    }
};

// ============================================================================
// Exported C ABI functions
// ============================================================================

extern "C" {

PW_CORE_API uint32_t PW_CALL pw_core_abi_version(void) {
    return PW_CORE_ABI_VERSION;
}

PW_CORE_API int32_t PW_CALL pw_probe_displays(PwDisplayCallback cb, void *user_data) {
    auto displays = usbdisplay::enumerate_displays();
    if (cb) {
        for (const auto &d : displays) {
            PwDisplayInfo info{};
            info.struct_size = sizeof(PwDisplayInfo);
            info.index = d.index;
            info.width = d.width;
            info.height = d.height;
            info.left = d.left;
            info.top = d.top;
            info.is_primary = d.primary ? 1u : 0u;
            info.hdr_active = d.hdr_active ? 1u : 0u;
            copy_utf8_trunc(info.output_name_utf8, sizeof(info.output_name_utf8), wide_to_utf8(d.output_name));
            copy_utf8_trunc(info.adapter_name_utf8, sizeof(info.adapter_name_utf8), wide_to_utf8(d.adapter_name));
            cb(&info, user_data);
        }
    }
    return static_cast<int32_t>(displays.size());
}

PW_CORE_API int32_t PW_CALL pw_probe_audio_devices(PwAudioDeviceCallback cb, void *user_data) {
    auto devs = usbdisplay::enumerate_audio_render_devices();
    if (cb) {
        for (const auto &d : devs) {
            PwAudioDeviceInfo info{};
            info.struct_size = sizeof(PwAudioDeviceInfo);
            info.is_default = d.is_default ? 1u : 0u;
            copy_utf8_trunc(info.id_utf8, sizeof(info.id_utf8), wide_to_utf8(d.id));
            copy_utf8_trunc(info.name_utf8, sizeof(info.name_utf8), wide_to_utf8(d.name));
            cb(&info, user_data);
        }
    }
    return static_cast<int32_t>(devs.size());
}

PW_CORE_API int32_t PW_CALL pw_probe_gpu_adapters(PwGpuAdapterCallback cb, void *user_data) {
    auto gpus = usbdisplay::enumerate_gpu_adapters();
    if (cb) {
        for (const auto &g : gpus) {
            PwGpuAdapterInfo info{};
            info.struct_size = sizeof(PwGpuAdapterInfo);
            info.index = g.index;
            info.luid_low = g.luid.LowPart;
            info.luid_high = g.luid.HighPart;
            info.vendor_id = g.vendor_id;
            info.device_id = g.device_id;
            info.dedicated_vram_bytes = g.dedicated_vram_bytes;
            info.output_count = g.output_count;
            info.has_primary_display = g.has_primary_display ? 1u : 0u;
            copy_utf8_trunc(info.name_utf8, sizeof(info.name_utf8), wide_to_utf8(g.name));
            cb(&info, user_data);
        }
    }
    return static_cast<int32_t>(gpus.size());
}

PW_CORE_API int32_t PW_CALL pw_probe_vdd_status(PwVddStatus *out_status) {
    if (!out_status) return PW_ERR_INVALID_ARG;
    if (out_status->struct_size != 0 && out_status->struct_size != sizeof(PwVddStatus)) {
        return PW_ERR_ABI_MISMATCH;
    }
    auto p = usbdisplay::probe_virtual_display_drivers();
    out_status->struct_size = sizeof(PwVddStatus);
    out_status->sunshine_present = p.sunshine_present ? 1u : 0u;
    out_status->sunshine_openable = p.sunshine_openable ? 1u : 0u;
    out_status->sudovda_present = p.sudovda_present ? 1u : 0u;
    out_status->sudovda_openable = p.sudovda_openable ? 1u : 0u;
    out_status->sunshine_error = static_cast<uint32_t>(p.sunshine_error);
    out_status->sudovda_error = static_cast<uint32_t>(p.sudovda_error);
    return PW_OK;
}

PW_CORE_API PwSessionHandle PW_CALL pw_session_create(const PwSessionConfig *cfg, const PwSessionCallbacks *cbs) {
    if (!cfg || cfg->struct_size != sizeof(PwSessionConfig)) return nullptr;
    PwSessionCallbacks local_cbs{};
    if (cbs) {
        if (cbs->struct_size != sizeof(PwSessionCallbacks)) return nullptr;
        local_cbs = *cbs;
    }

    SessionOptions opt{};
    opt.display_index = cfg->display_index;
    opt.use_virtual = (cfg->use_virtual != 0);
    if (cfg->vdd_backend == PW_VDD_SUNSHINE) opt.vdd_backend = usbdisplay::VirtualDisplayBackend::Sunshine;
    else if (cfg->vdd_backend == PW_VDD_SUDOVDA) opt.vdd_backend = usbdisplay::VirtualDisplayBackend::SudoVda;
    else opt.vdd_backend = usbdisplay::VirtualDisplayBackend::Auto;

    opt.portrait = (cfg->portrait != 0);
    opt.width = cfg->width;
    opt.height = cfg->height;
    opt.native_res = (cfg->native_res != 0);
    opt.chroma444 = (cfg->chroma444 != 0);
    opt.hdr_mode = cfg->hdr_mode;
    opt.fps = std::clamp(cfg->fps > 0 ? cfg->fps : 60, 1, 240);
    opt.bitrate_mbps = cfg->bitrate_mbps > 0.0 ? std::clamp(cfg->bitrate_mbps, 5.0, 3200.0) : 0.0;
    opt.frame_kb = cfg->frame_kb > 0 ? std::clamp(cfg->frame_kb, 16, 15360) : 0;
    opt.port = cfg->port != 0 ? cfg->port : usbdisplay::PWD1_DEFAULT_PORT;
    opt.host = (cfg->host_utf8 && cfg->host_utf8[0] != '\0') ? std::string(cfg->host_utf8) : std::string("127.0.0.1");
    if (cfg->serial_utf8 && cfg->serial_utf8[0] != '\0') opt.serial = cfg->serial_utf8;
    if (cfg->adb_exe_utf8 && cfg->adb_exe_utf8[0] != '\0') {
        opt.adb_exe = utf8_to_wide(cfg->adb_exe_utf8);
    } else {
        opt.adb_exe = usbdisplay::resolve_default_adb_exe();
    }
    if (cfg->pw_input_grab_utf8 && cfg->pw_input_grab_utf8[0] != '\0') {
        opt.pw_input_grab_path = utf8_to_wide(cfg->pw_input_grab_utf8);
    }
    opt.use_adb = (cfg->use_adb != 0);
    opt.launch_app = (cfg->launch_app != 0);
    opt.force_cpu_upload = (cfg->force_cpu_upload != 0);
    opt.draw_cursor = (cfg->draw_cursor != 0);
    opt.force_linear = (cfg->force_linear != 0);
    opt.test_pattern = (cfg->test_pattern != 0);
    opt.enable_audio = (cfg->enable_audio != 0);
    if (cfg->audio_device_utf8 && cfg->audio_device_utf8[0] != '\0') opt.audio_device = cfg->audio_device_utf8;
    opt.max_in_flight = std::clamp(cfg->max_in_flight > 0 ? cfg->max_in_flight : 1, 1, 2);
    if (cfg->device_name_utf8 && cfg->device_name_utf8[0] != '\0') opt.device_name = cfg->device_name_utf8;
    if (cfg->device_guid_utf8 && cfg->device_guid_utf8[0] != '\0') {
        if (parse_uuid_to_guid(cfg->device_guid_utf8, opt.device_guid)) {
            opt.has_device_guid = true;
        }
    }
    opt.phys_width_mm = cfg->phys_width_mm;
    opt.phys_height_mm = cfg->phys_height_mm;
    opt.hdr_max_nits = cfg->hdr_max_nits != 0
                           ? static_cast<uint16_t>(std::clamp<int>(cfg->hdr_max_nits, 100, 10000))
                           : 1000u;
    opt.orientation = cfg->orientation <= 4 ? cfg->orientation : 0u;
    opt.input_mask = static_cast<uint8_t>(cfg->input_mask & 0x1Fu);
    opt.color_gamut = cfg->color_gamut <= 1 ? cfg->color_gamut : 1u;
    opt.gamma_mode = cfg->gamma_mode <= 1 ? cfg->gamma_mode : 0u;
    opt.has_gpu_luid = (cfg->has_gpu_luid != 0);
    opt.gpu_luid.LowPart = cfg->gpu_luid_low;
    opt.gpu_luid.HighPart = cfg->gpu_luid_high;
    opt.audio_buffer_ms = cfg->audio_buffer_ms != 0
                              ? static_cast<uint16_t>(std::clamp<int>(cfg->audio_buffer_ms, 15, 200))
                              : 100u;
    opt.session_mode = cfg->session_mode <= PW_SESSION_AUDIO_PERIPHERALS ? cfg->session_mode : PW_SESSION_VIDEO;

    return new PwSession(opt, local_cbs);
}

PW_CORE_API int32_t PW_CALL pw_session_start(PwSessionHandle session) {
    if (!session) return PW_ERR_INVALID_ARG;
    return session->start();
}

PW_CORE_API int32_t PW_CALL pw_session_stop(PwSessionHandle session) {
    if (!session) return PW_ERR_INVALID_ARG;
    return session->stop();
}

PW_CORE_API void PW_CALL pw_session_destroy(PwSessionHandle session) {
    if (!session) return;
    session->stop();
    delete session;
}

PW_CORE_API int32_t PW_CALL pw_session_get_state(PwSessionHandle session) {
    if (!session) return PW_STATE_IDLE;
    return session->state_.load(std::memory_order_acquire);
}

PW_CORE_API int32_t PW_CALL pw_session_set_orientation(PwSessionHandle session, uint8_t orientation) {
    if (!session) return PW_ERR_INVALID_ARG;
    return session->set_orientation(orientation);
}

PW_CORE_API int32_t PW_CALL pw_session_set_input_mask(PwSessionHandle session, uint8_t input_mask) {
    if (!session) return PW_ERR_INVALID_ARG;
    return session->set_input_mask(input_mask);
}

PW_CORE_API int32_t PW_CALL pw_session_set_color_config(PwSessionHandle session,
                                                        uint8_t color_gamut,
                                                        uint8_t gamma_mode,
                                                        uint16_t hdr_max_nits) {
    if (!session) return PW_ERR_INVALID_ARG;
    return session->set_color_config(color_gamut, gamma_mode, hdr_max_nits);
}

PW_CORE_API int32_t PW_CALL pw_session_set_audio_buffer_ms(PwSessionHandle session, uint16_t buffer_ms) {
    if (!session) return PW_ERR_INVALID_ARG;
    return session->set_audio_buffer_ms(buffer_ms);
}

PW_CORE_API int32_t PW_CALL pw_bench_encode(const PwBenchEncodeConfig *cfg,
                                            PwBenchTierCallback on_tier,
                                            const volatile int32_t *cancel_flag,
                                            void *user_data,
                                            double *out_max_eq_mpix) {
    if (!cfg || cfg->struct_size != sizeof(PwBenchEncodeConfig)) return PW_ERR_ABI_MISMATCH;
    if (out_max_eq_mpix) *out_max_eq_mpix = 0.0;

    LUID bench_luid{};
    if (cfg->has_gpu_luid != 0) {
        bench_luid.LowPart = cfg->gpu_luid_low;
        bench_luid.HighPart = cfg->gpu_luid_high;
    } else {
        auto displays = usbdisplay::enumerate_displays();
        if (!displays.empty()) {
            int sel = std::clamp(cfg->display_index, 0, static_cast<int>(displays.size()) - 1);
            bench_luid = displays[static_cast<size_t>(sel)].adapter_luid;
        } else {
            auto gpus = usbdisplay::enumerate_gpu_adapters();
            if (gpus.empty()) return PW_ERR_INTERNAL;
            bench_luid = gpus[0].luid;
        }
    }

    struct BenchProbeSpec {
        const char *phase; // "start", "up", "down", "bisect"
        int step_num;
        int w;
        int h;
        int fps;
        bool chroma444;
        double eq_mpix;
        double budget_ms;
    };

    auto make_probe_spec = [](double target_eq, const char *phase, int step_num) -> BenchProbeSpec {
        const double clamped_eq = std::clamp(target_eq, 80.0, 16000.0);
        const bool chroma444 = true;
        const double chroma_mul = chroma444 ? 1.35 : 1.0;
        int fps = 120;
        if (clamped_eq > 10750.0) fps = 360;
        else if (clamped_eq > 5200.0) fps = 240;

        const double pixels_needed = (clamped_eq * 1e6) / (static_cast<double>(fps) * chroma_mul);
        const double h_exact = std::sqrt(pixels_needed * 9.0 / 16.0);
        const double w_exact = h_exact * 16.0 / 9.0;

        int w = static_cast<int>(std::lround(w_exact / 8.0)) * 8;
        int h = static_cast<int>(std::lround(h_exact / 8.0)) * 8;
        w = std::clamp(w, 320, 7680);
        h = std::clamp(h, 184, 4320);

        const double actual_eq = (static_cast<double>(w) * h * fps / 1e6) * chroma_mul;
        return BenchProbeSpec{
            phase,
            step_num,
            w,
            h,
            fps,
            chroma444,
            actual_eq,
            1000.0 / static_cast<double>(fps)
        };
    };

    const bool force_cpu = (cfg->force_cpu_upload != 0);
    const bool force_linear = (cfg->force_linear != 0);
    const bool use_hdr = (cfg->hdr_mode > 0);
    const int warmup_frames = 3;
    const int measure_frames = 16;
    double max_eq_mpix = 0.0;
    bool cancelled = false;

    auto run_probe = [&](const BenchProbeSpec &spec, bool &passed_out) -> bool {
        passed_out = false;
        if (cancel_flag && *cancel_flag != 0) {
            cancelled = true;
            return false;
        }

        bool ok = false;
        double avg_ms = 0.0;
        std::string err;

        usbdisplay::DesktopCapture cap;
        usbdisplay::PyroEncoder enc;

        if (cap.init_test_pattern_on_adapter(bench_luid, spec.w, spec.h, !force_cpu, use_hdr, err) &&
            enc.init(cap.adapter_luid(),
                     cap.source_width(),
                     cap.source_height(),
                     spec.w,
                     spec.h,
                     spec.chroma444,
                     use_hdr,
                     cap.is_hdr_fp16(),
                     force_linear,
                     force_cpu ? nullptr : cap.shared_texture_handle(),
                     force_cpu ? nullptr : cap.shared_fence_handle(),
                     err)) {
            bool cpu_ready = true;
            if (!enc.using_gpu_interop()) {
                cpu_ready = cap.init_cpu_yuv_pipeline(spec.w, spec.h, spec.chroma444, err);
            }

            if (cpu_ready) {
                const double pixels = static_cast<double>(spec.w) * spec.h;
                const double bpp = spec.chroma444 ? 0.90 : 0.60;
                size_t budget_bytes = static_cast<size_t>((pixels * bpp) / 8.0);
                budget_bytes = std::clamp<size_t>(budget_bytes, 48 * 1024, 8 * 1024 * 1024);
                budget_bytes = (budget_bytes + 4095u) & ~size_t(4095u);

                usbdisplay::CpuYuvFrame cpu_yuv;
                usbdisplay::EncodedFrame encoded{};
                bool failed = false;
                double total_ms = 0.0;
                int measured = 0;

                for (int f = 0; f < warmup_frames + measure_frames; f++) {
                    if (cancel_flag && *cancel_flag != 0) {
                        cancelled = true;
                        failed = true;
                        break;
                    }
                    cap.render_test_pattern(static_cast<uint64_t>(f));

                    auto t0 = Clock::now();
                    bool enc_ok = false;
                    if (enc.using_gpu_interop()) {
                        uint64_t fval = cap.signal_gpu_fence();
                        if (fval != 0) {
                            enc_ok = enc.encode_gpu(fval, budget_bytes, encoded, err);
                        }
                    } else {
                        if (cap.readback_cpu_yuv(cpu_yuv, err)) {
                            enc_ok = enc.encode_cpu(cpu_yuv, budget_bytes, encoded, err);
                        }
                    }
                    auto t1 = Clock::now();

                    if (!enc_ok) {
                        failed = true;
                        break;
                    }
                    if (f >= warmup_frames) {
                        total_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
                        measured++;
                        // Fast-fail if clearly over budget (>1.8x) after 4 measured frames.
                        if (measured == 4 && (total_ms / 4.0) > spec.budget_ms * 1.8) {
                            break;
                        }
                    }
                }

                if (!failed && measured > 0) {
                    avg_ms = total_ms / static_cast<double>(measured);
                    ok = true;
                }
            }
        }

        if (cancelled) return false;

        const bool passed = ok && (avg_ms <= spec.budget_ms * 0.85);
        passed_out = passed;
        if (passed && spec.eq_mpix > max_eq_mpix) {
            max_eq_mpix = spec.eq_mpix;
        }

        if (on_tier) {
            PwBenchTierResult res{};
            res.struct_size = sizeof(PwBenchTierResult);
            res.width = spec.w;
            res.height = spec.h;
            res.fps = spec.fps;
            res.chroma444 = spec.chroma444 ? 1u : 0u;
            res.passed = passed ? 1u : 0u;
            res.avg_ms = avg_ms;
            res.budget_ms = spec.budget_ms;
            res.eq_mpix = spec.eq_mpix;
            char id_buf[32];
            std::snprintf(id_buf, sizeof(id_buf), "%s_%d", spec.phase, spec.step_num);
            copy_utf8_trunc(res.id_utf8, sizeof(res.id_utf8), id_buf);
            on_tier(&res, user_data);
        }
        return true;
    };

    // Adaptive GPU benchmark: start at 500 EQ-MPix/s, double upward (or halve downward)
    // to bracket the hardware limit, then bisect until precision <= 100 EQ-MPix/s.
    constexpr double kStartEq = 500.0;
    constexpr double kMinEq = 100.0;
    constexpr double kMaxEq = 16000.0;
    constexpr double kToleranceEq = 100.0;

    int step = 0;
    double lo_pass = 0.0;
    double hi_fail = 0.0;

    bool start_passed = false;
    auto start_spec = make_probe_spec(kStartEq, "start", ++step);
    if (run_probe(start_spec, start_passed)) {
        if (start_passed) {
            lo_pass = start_spec.eq_mpix;
            double next_eq = kStartEq * 2.0;
            while (!cancelled && next_eq <= kMaxEq + 1.0) {
                auto spec = make_probe_spec(next_eq, "up", ++step);
                bool passed = false;
                if (!run_probe(spec, passed)) break;
                if (passed) {
                    lo_pass = std::max(lo_pass, spec.eq_mpix);
                    if (next_eq >= kMaxEq) break;
                    next_eq = std::min(kMaxEq, next_eq * 2.0);
                } else {
                    hi_fail = spec.eq_mpix;
                    break;
                }
            }
        } else {
            hi_fail = start_spec.eq_mpix;
            double next_eq = kStartEq * 0.5;
            while (!cancelled && next_eq >= kMinEq - 1.0) {
                auto spec = make_probe_spec(next_eq, "down", ++step);
                bool passed = false;
                if (!run_probe(spec, passed)) break;
                if (passed) {
                    lo_pass = spec.eq_mpix;
                    break;
                } else {
                    hi_fail = std::min(hi_fail, spec.eq_mpix);
                    if (next_eq <= kMinEq) break;
                    next_eq = std::max(kMinEq, next_eq * 0.5);
                }
            }
        }

        // Binary search between [lo_pass, hi_fail] until interval <= 100 EQ-MPix/s.
        while (!cancelled && lo_pass > 0.0 && hi_fail > lo_pass && (hi_fail - lo_pass) > kToleranceEq && step < 18) {
            double mid_eq = (lo_pass + hi_fail) * 0.5;
            if (mid_eq <= lo_pass + 20.0 || mid_eq >= hi_fail - 20.0) break;

            auto spec = make_probe_spec(mid_eq, "bisect", ++step);
            if (spec.eq_mpix <= lo_pass + 10.0 || spec.eq_mpix >= hi_fail - 10.0) break;

            bool passed = false;
            if (!run_probe(spec, passed)) break;
            if (passed) {
                lo_pass = std::max(lo_pass, spec.eq_mpix);
            } else {
                hi_fail = std::min(hi_fail, spec.eq_mpix);
            }
        }
    }

    if (out_max_eq_mpix) *out_max_eq_mpix = max_eq_mpix;
    return cancelled ? PW_ERR_CANCELLED : PW_OK;
}

PW_CORE_API int32_t PW_CALL pw_bench_decode(const PwBenchDecodeConfig *cfg,
                                            const volatile int32_t *cancel_flag,
                                            PwBenchDecodeResult *out_result) {
    if (!cfg || !out_result) return PW_ERR_INVALID_ARG;
    if (cfg->struct_size != sizeof(PwBenchDecodeConfig)) return PW_ERR_ABI_MISMATCH;
    if (out_result->struct_size != 0 && out_result->struct_size != sizeof(PwBenchDecodeResult)) {
        return PW_ERR_ABI_MISMATCH;
    }

    std::memset(out_result, 0, sizeof(PwBenchDecodeResult));
    out_result->struct_size = sizeof(PwBenchDecodeResult);

    const int w = cfg->width > 0 ? round_even(cfg->width) : 1920;
    const int h = cfg->height > 0 ? round_even(cfg->height) : 1080;
    const int fps = std::clamp(cfg->fps > 0 ? cfg->fps : 60, 1, 240);
    const bool chroma444 = (cfg->chroma444 != 0);
    const bool use_hdr = (cfg->hdr_mode > 0);
    const bool force_cpu = (cfg->force_cpu_upload != 0);
    const bool force_linear = (cfg->force_linear != 0);
    const uint16_t duration_ms = cfg->duration_ms != 0
                                     ? static_cast<uint16_t>(std::clamp<int>(cfg->duration_ms, 250, 60000))
                                     : 3000u;
    const uint16_t ctrl_port = cfg->control_port != 0 ? cfg->control_port : usbdisplay::PWC1_DEFAULT_PORT;
    const std::string host = (cfg->host_utf8 && cfg->host_utf8[0] != '\0') ? cfg->host_utf8 : "127.0.0.1";
    const std::string serial = (cfg->serial_utf8 && cfg->serial_utf8[0] != '\0') ? cfg->serial_utf8 : "";
    const std::wstring adb_exe =
        (cfg->adb_exe_utf8 && cfg->adb_exe_utf8[0] != '\0') ? utf8_to_wide(cfg->adb_exe_utf8)
                                                            : usbdisplay::resolve_default_adb_exe();

    const double budget_ms = 1000.0 / static_cast<double>(fps);
    const double eq_mpix = (static_cast<double>(w) * h * fps / 1e6) * (chroma444 ? 1.35 : 1.0);
    out_result->budget_ms = budget_ms;
    out_result->eq_mpix = eq_mpix;

    auto fail = [&](int32_t code, const std::string &reason) -> int32_t {
        copy_utf8_trunc(out_result->error_utf8, sizeof(out_result->error_utf8), reason);
        return code;
    };

    if (cancel_flag && *cancel_flag != 0) return fail(PW_ERR_CANCELLED, "Cancelled");

    usbdisplay::WsaSession wsa;
    if (!wsa.ok()) return fail(PW_ERR_INTERNAL, "Winsock init failed");

    LUID bench_luid{};
    if (cfg->has_gpu_luid != 0) {
        bench_luid.LowPart = cfg->gpu_luid_low;
        bench_luid.HighPart = cfg->gpu_luid_high;
    } else {
        auto displays = usbdisplay::enumerate_displays();
        if (!displays.empty()) {
            int sel = std::clamp(cfg->display_index, 0, static_cast<int>(displays.size()) - 1);
            bench_luid = displays[static_cast<size_t>(sel)].adapter_luid;
        } else {
            auto gpus = usbdisplay::enumerate_gpu_adapters();
            if (gpus.empty()) return fail(PW_ERR_INTERNAL, "No active DXGI displays or GPUs");
            bench_luid = gpus[0].luid;
        }
    }

    std::string err;
    usbdisplay::DesktopCapture cap;
    if (!cap.init_test_pattern_on_adapter(bench_luid, w, h, !force_cpu, use_hdr, err)) {
        return fail(PW_ERR_INTERNAL, "init_test_pattern: " + err);
    }

    usbdisplay::PyroEncoder enc;
    if (!enc.init(cap.adapter_luid(),
                  cap.source_width(),
                  cap.source_height(),
                  w,
                  h,
                  chroma444,
                  use_hdr,
                  cap.is_hdr_fp16(),
                  force_linear,
                  force_cpu ? nullptr : cap.shared_texture_handle(),
                  force_cpu ? nullptr : cap.shared_fence_handle(),
                  err)) {
        return fail(PW_ERR_INTERNAL, "encoder.init: " + err);
    }

    if (!enc.using_gpu_interop()) {
        if (!cap.init_cpu_yuv_pipeline(w, h, chroma444, err)) {
            return fail(PW_ERR_INTERNAL, "init_cpu_yuv_pipeline: " + err);
        }
    }

    const size_t max_frame_bytes = compute_frame_budget(0, 0.0, fps, chroma444, w, h);
    cap.render_test_pattern(1);

    usbdisplay::CpuYuvFrame cpu_yuv;
    usbdisplay::EncodedFrame encoded{};
    bool enc_ok = false;
    if (enc.using_gpu_interop()) {
        uint64_t fval = cap.signal_gpu_fence();
        if (fval == 0) return fail(PW_ERR_INTERNAL, "D3D11 fence signal failed");
        enc_ok = enc.encode_gpu(fval, max_frame_bytes, encoded, err);
    } else {
        if (!cap.readback_cpu_yuv(cpu_yuv, err)) return fail(PW_ERR_INTERNAL, "readback_cpu_yuv: " + err);
        enc_ok = enc.encode_cpu(cpu_yuv, max_frame_bytes, encoded, err);
    }
    if (!enc_ok || encoded.num_packets == 0) {
        return fail(PW_ERR_INTERNAL, "encode failed: " + err);
    }

    size_t body_bytes = 0;
    for (size_t i = 0; i < encoded.num_packets; i++) {
        body_bytes += 4 + encoded.packets[i].size;
    }
    std::vector<uint8_t> body(body_bytes);
    uint8_t *dst = body.data();
    for (size_t i = 0; i < encoded.num_packets; i++) {
        const auto &pkt = encoded.packets[i];
        write_be32_local(dst, static_cast<uint32_t>(pkt.size));
        dst += 4;
        std::memcpy(dst, encoded.bitstream + pkt.offset, pkt.size);
        dst += pkt.size;
    }

    if (cancel_flag && *cancel_flag != 0) return fail(PW_ERR_CANCELLED, "Cancelled");

    std::atomic<bool> adb_cancel{false};
    if (cfg->use_adb != 0) {
        if (!usbdisplay::forward_adb_port(adb_exe, serial, ctrl_port, err, &adb_cancel)) {
            return fail(PW_ERR_NOT_CONNECTED, "adb forward: " + err);
        }
    }

    if (cancel_flag && *cancel_flag != 0) return fail(PW_ERR_CANCELLED, "Cancelled");

    usbdisplay::ControlClient ctrl;
    if (!ctrl.connect(host, ctrl_port, 5000, err)) {
        return fail(PW_ERR_NOT_CONNECTED, "PWC1 connect: " + err);
    }

    usbdisplay::DecodeBenchResult res{};
    if (!ctrl.run_decode_bench(static_cast<uint16_t>(w),
                               static_cast<uint16_t>(h),
                               static_cast<uint16_t>(fps),
                               chroma444,
                               use_hdr,
                               duration_ms,
                               body.data(),
                               body.size(),
                               res,
                               err,
                               cancel_flag)) {
        if (cancel_flag && *cancel_flag != 0) return fail(PW_ERR_CANCELLED, "Cancelled");
        return fail(PW_ERR_INTERNAL, "run_decode_bench: " + err);
    }

    const double avg_ms = res.avg_decode_us / 1000.0;
    const double p95_ms = res.p95_decode_us / 1000.0;
    const bool passed = res.ok && (avg_ms <= budget_ms * 0.90);

    out_result->frames_decoded = res.frames_decoded;
    out_result->elapsed_ms = res.elapsed_ms;
    out_result->ok = res.ok ? 1u : 0u;
    out_result->passed = passed ? 1u : 0u;
    out_result->avg_ms = avg_ms;
    out_result->p95_ms = p95_ms;
    return res.ok ? PW_OK : PW_ERR_INTERNAL;
}

} // extern "C"
