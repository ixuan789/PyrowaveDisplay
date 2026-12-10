#pragma once

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace usbdisplay {

enum class VirtualDisplayBackend {
    Auto,
    Sunshine,
    SudoVda
};

struct VirtualDisplayConfig {
    VirtualDisplayBackend backend = VirtualDisplayBackend::Auto;
    int width = 1920;
    int height = 1080;
    int refresh_hz = 60;
    uint32_t physical_width_mm = 0;   // 0 = auto (~300mm proportional)
    uint32_t physical_height_mm = 0;
    LUID render_adapter_luid{};
    bool has_render_adapter = false;
    bool enable_hdr = false;
    uint32_t hdr_max_nits = 1000;
    bool has_stable_identity = false;
    GUID monitor_guid{};
    uint64_t stable_display_id = 0;
    std::string display_name = "USB Display";
    std::string serial_number = "USBDISP0001";
};

struct VirtualDisplayProbeInfo {
    bool sunshine_present = false;
    bool sunshine_openable = false;
    DWORD sunshine_error = 0;
    bool sudovda_present = false;
    bool sudovda_openable = false;
    DWORD sudovda_error = 0;
};

// Probes installed Sunshine VDD and SudoVDA drivers without creating any display.
VirtualDisplayProbeInfo probe_virtual_display_drivers();

// Best-effort toggle of Windows Advanced Color (HDR) on a specific display target.
bool set_display_hdr_enabled(LUID adapter_luid, uint32_t target_id, bool enable);

// Manages the lifetime of a temporary virtual extended display.
// Runs a background watchdog/lease heartbeat thread and removes the display on destroy().
class VirtualDisplaySession {
public:
    VirtualDisplaySession() = default;
    ~VirtualDisplaySession();

    VirtualDisplaySession(const VirtualDisplaySession &) = delete;
    VirtualDisplaySession &operator=(const VirtualDisplaySession &) = delete;

    // Creates a temporary virtual display and waits up to wait_ms for Windows to expose
    // its active GDI device name (e.g. \\.\DISPLAY2).
    // Optional log_fn receives detailed driver/CCD diagnostic lines.
    bool create(const VirtualDisplayConfig &cfg,
                int wait_ms,
                std::string &error_out,
                const std::function<void(const std::string &)> &log_fn = nullptr);

    // Explicitly stops heartbeat, removes the temporary virtual display, and closes the driver handle.
    void destroy();

    bool active() const { return active_; }
    const std::wstring &gdi_device_name() const { return gdi_device_name_; }
    const char *backend_name() const;
    LUID output_adapter_luid() const { return output_adapter_luid_; }
    uint32_t output_target_id() const { return output_target_id_; }

private:
    struct CcdTargetKey {
        uint32_t adapter_low = 0;
        int32_t adapter_high = 0;
        uint32_t target_id = 0;
        bool operator==(const CcdTargetKey &o) const {
            return adapter_low == o.adapter_low && adapter_high == o.adapter_high && target_id == o.target_id;
        }
    };

    bool create_sunshine(const VirtualDisplayConfig &cfg,
                         std::string &error_out,
                         const std::function<void(const std::string &)> &log_fn);
    bool create_sudovda(const VirtualDisplayConfig &cfg,
                        std::string &error_out,
                        const std::function<void(const std::string &)> &log_fn);
    bool wait_for_gdi_name(int wait_ms,
                           const std::vector<CcdTargetKey> &pre_available_targets,
                           const std::vector<std::wstring> &pre_active_gdis,
                           const std::string &expected_name,
                           std::string &error_out,
                           const std::function<void(const std::string &)> &log_fn);
    void start_heartbeat(uint32_t interval_ms);
    void stop_heartbeat();

    bool active_ = false;
    VirtualDisplayBackend active_backend_ = VirtualDisplayBackend::Auto;
    HANDLE device_ = INVALID_HANDLE_VALUE;

    // Sunshine VDD session state
    uint64_t sunshine_lease_id_ = 0;
    uint64_t sunshine_display_id_ = 0;
    uint32_t sunshine_timeout_ms_ = 10000;

    // SudoVDA session state
    GUID sudovda_guid_{};

    // Returned output identity
    LUID output_adapter_luid_{};
    uint32_t output_target_id_ = 0;
    std::wstring gdi_device_name_;

    // Watchdog / lease feeder thread
    std::atomic<bool> stop_hb_{false};
    std::mutex hb_mu_;
    std::condition_variable hb_cv_;
    std::thread hb_thread_;
};

} // namespace usbdisplay
