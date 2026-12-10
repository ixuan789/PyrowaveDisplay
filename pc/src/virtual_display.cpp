#include "virtual_display.hpp"

#include <setupapi.h>
#include <cfgmgr32.h>
#include <objbase.h>
#include <winioctl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace usbdisplay {

namespace {

// ============================================================================
// 1. Sunshine Virtual Display Driver (Nonary/libvirtualdisplay protocol v3.6-3.8)
// ============================================================================

struct SunGuid {
    uint32_t data1{};
    uint16_t data2{};
    uint16_t data3{};
    std::array<uint8_t, 8> data4{};
    bool operator==(const SunGuid &o) const = default;
};

constexpr GUID kSunshineInterfaceGuid = {
    0x5f894d6c, 0x3a69, 0x48a2, { 0x86, 0xef, 0xe4, 0xc6, 0x71, 0x93, 0x2d, 0x63 }
};

constexpr SunGuid kSunshineApiNamespace = {
    0xa2864284, 0x77fe, 0x4336, { 0xa8, 0x28, 0x00, 0xfe, 0xec, 0x89, 0xeb, 0xac }
};

constexpr uint16_t kSunProtoMajor = 3;
constexpr uint16_t kSunProtoMinMinor = 6;
constexpr uint32_t kSunDisplayNameChars = 32;
constexpr uint64_t kSunMinOpaqueLeaseId = 0x6000000000000000ull;
constexpr uint32_t kSunFlagEphemeralIdentity = 0x00000001u;
constexpr uint32_t kSunFlagRequestedResolutionOnly = 0x00000002u;

constexpr DWORD kSunIoctlGetProtocolVersion =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kSunIoctlCreateTemporaryDisplay =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x901, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA);
constexpr DWORD kSunIoctlRemoveTemporaryDisplay =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x902, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA);
constexpr DWORD kSunIoctlFeedLease =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x903, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA);
constexpr DWORD kSunIoctlReleaseLease =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x904, METHOD_BUFFERED, FILE_READ_DATA | FILE_WRITE_DATA);
constexpr DWORD kSunIoctlSetRenderAdapter =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x90b, METHOD_BUFFERED, FILE_WRITE_DATA);

struct SunAdapterLuid {
    uint32_t low_part{};
    int32_t high_part{};
};

struct SunProtocolVersion {
    SunGuid api_namespace{kSunshineApiNamespace};
    uint16_t major{};
    uint16_t minor{};
    uint16_t patch{};
    uint16_t reserved{};
};

struct SunCreateTempDisplayReq {
    SunGuid api_namespace{kSunshineApiNamespace};
    uint64_t lease_id{};
    uint64_t display_id{};
    uint32_t width{};
    uint32_t height{};
    uint32_t physical_width_mm{};
    uint32_t physical_height_mm{};
    uint32_t refresh_rate_millihz{};
    uint32_t requested_timeout_ms{};
    char display_name[kSunDisplayNameChars]{};
    uint32_t flags{};
    uint32_t hdr_max_luminance_nits{};
};

struct SunCreateTempDisplayRes {
    SunGuid api_namespace{kSunshineApiNamespace};
    uint64_t lease_id{};
    uint64_t display_id{};
    SunAdapterLuid os_adapter_luid{};
    uint32_t target_id{};
    uint32_t connector_index{};
    uint32_t effective_timeout_ms{};
    uint32_t reserved{};
};

struct SunSetRenderAdapterReq {
    SunGuid api_namespace{kSunshineApiNamespace};
    SunAdapterLuid adapter_luid{};
    uint32_t flags{};
    uint32_t reserved{};
};

struct SunLeaseDisplayReq {
    SunGuid api_namespace{kSunshineApiNamespace};
    uint64_t lease_id{};
    uint64_t display_id{};
};

struct SunLeaseReq {
    SunGuid api_namespace{kSunshineApiNamespace};
    uint64_t lease_id{};
    uint32_t requested_timeout_ms{};
    uint32_t reserved{};
};

// ============================================================================
// 2. SudoVDA (SudoMaker/SudoVDA protocol v0.2+)
// ============================================================================

constexpr GUID kSudoVdaInterfaceGuid = {
    0xe5bcc234, 0x1e0c, 0x418a, { 0xa0, 0xd4, 0xef, 0x8b, 0x75, 0x01, 0x41, 0x4d }
};

constexpr DWORD kSudoIoctlAddDisplay =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kSudoIoctlRemoveDisplay =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kSudoIoctlSetRenderAdapter =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kSudoIoctlGetWatchdog =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kSudoIoctlDriverPing =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x888, METHOD_BUFFERED, FILE_ANY_ACCESS);
constexpr DWORD kSudoIoctlGetProtocolVersion =
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x8FF, METHOD_BUFFERED, FILE_ANY_ACCESS);

struct SudoProtocolVersion {
    uint8_t major;
    uint8_t minor;
    uint8_t incremental;
    bool test_build;
};

struct SudoAddParams {
    UINT width;
    UINT height;
    UINT refresh_rate;
    GUID monitor_guid;
    CHAR device_name[14];
    CHAR serial_number[14];
};

struct SudoRemoveParams {
    GUID monitor_guid;
};

struct SudoAddOut {
    LUID adapter_luid;
    UINT target_id;
};

struct SudoSetRenderAdapterParams {
    LUID adapter_luid;
};

struct SudoWatchdogOut {
    UINT timeout;
    UINT countdown;
};

struct SudoProtocolVersionOut {
    SudoProtocolVersion version;
};

// ============================================================================
// Shared Win32 DeviceInterface + Overlapped IOCTL helpers
// ============================================================================

std::vector<std::wstring> enum_interface_paths(const GUID &guid, DWORD &last_err) {
    last_err = ERROR_FILE_NOT_FOUND;
    std::vector<std::wstring> paths;
    HDEVINFO info = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (info == INVALID_HANDLE_VALUE) {
        last_err = GetLastError();
        return paths;
    }

    for (DWORD i = 0;; i++) {
        SP_DEVICE_INTERFACE_DATA if_data{};
        if_data.cbSize = sizeof(if_data);
        if (!SetupDiEnumDeviceInterfaces(info, nullptr, &guid, i, &if_data)) {
            DWORD err = GetLastError();
            if (err == ERROR_NO_MORE_ITEMS) {
                last_err = paths.empty() ? ERROR_FILE_NOT_FOUND : ERROR_SUCCESS;
            } else {
                last_err = err;
            }
            break;
        }

        DWORD detail_size = 0;
        SetupDiGetDeviceInterfaceDetailW(info, &if_data, nullptr, 0, &detail_size, nullptr);
        if (detail_size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;

        std::vector<uint8_t> buf(detail_size, 0);
        auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(info, &if_data, detail, detail_size, &detail_size, nullptr)) {
            paths.emplace_back(detail->DevicePath);
            last_err = ERROR_SUCCESS;
        }
    }

    SetupDiDestroyDeviceInfoList(info);
    return paths;
}

HANDLE open_interface_device(const GUID &guid, DWORD flags, DWORD &last_err) {
    auto paths = enum_interface_paths(guid, last_err);
    if (paths.empty()) return INVALID_HANDLE_VALUE;

    for (const auto &path : paths) {
        HANDLE h = CreateFileW(
            path.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            flags,
            nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            last_err = ERROR_SUCCESS;
            return h;
        }
        last_err = GetLastError();
    }
    return INVALID_HANDLE_VALUE;
}

bool send_ioctl(HANDLE h,
                DWORD code,
                const void *in_buf,
                DWORD in_size,
                void *out_buf,
                DWORD out_size,
                DWORD &bytes_returned,
                DWORD &err_out,
                DWORD timeout_ms = 15000) {
    bytes_returned = 0;
    err_out = ERROR_SUCCESS;
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        err_out = ERROR_INVALID_HANDLE;
        return false;
    }

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ev) {
        err_out = GetLastError();
        return false;
    }

    OVERLAPPED ov{};
    ov.hEvent = ev;
    BOOL ok = DeviceIoControl(
        h,
        code,
        const_cast<void *>(in_buf),
        in_size,
        out_buf,
        out_size,
        &bytes_returned,
        &ov);

    if (!ok) {
        DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            CloseHandle(ev);
            err_out = err;
            return false;
        }
        DWORD wr = WaitForSingleObject(ev, timeout_ms);
        if (wr != WAIT_OBJECT_0) {
            CancelIoEx(h, &ov);
            WaitForSingleObject(ev, 1000);
            CloseHandle(ev);
            err_out = (wr == WAIT_TIMEOUT) ? ERROR_TIMEOUT : GetLastError();
            return false;
        }
    }

    BOOL res = GetOverlappedResult(h, &ov, &bytes_returned, FALSE);
    DWORD final_err = res ? ERROR_SUCCESS : GetLastError();
    CloseHandle(ev);
    err_out = final_err;
    return res != FALSE;
}

std::string win_err_str(const char *op, DWORD err) {
    char buf[160];
    if (err == ERROR_ACCESS_DENIED) {
        std::snprintf(buf, sizeof(buf), "%s (ERROR_ACCESS_DENIED=5，请以管理员身份运行终端)", op);
    } else if (err == ERROR_FILE_NOT_FOUND) {
        std::snprintf(buf, sizeof(buf), "%s (未找到已安装的虚拟显示器驱动)", op);
    } else {
        std::snprintf(buf, sizeof(buf), "%s (Win32 error %lu)", op, static_cast<unsigned long>(err));
    }
    return buf;
}

bool query_gdi_name_for_target(LUID adapter_luid, uint32_t target_id, std::wstring &gdi_name_out) {
    UINT32 path_count = 0, mode_count = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS) {
        return false;
    }
    if (path_count == 0) return false;

    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(),
                           &mode_count, modes.data(), nullptr) != ERROR_SUCCESS) {
        return false;
    }

    const DISPLAYCONFIG_PATH_INFO *found = nullptr;
    for (UINT32 i = 0; i < path_count; i++) {
        const auto &p = paths[i];
        if (p.targetInfo.id == target_id &&
            p.targetInfo.adapterId.LowPart == adapter_luid.LowPart &&
            p.targetInfo.adapterId.HighPart == adapter_luid.HighPart) {
            found = &p;
            break;
        }
    }
    if (!found) return false;

    DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{};
    src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    src_name.header.size = sizeof(src_name);
    src_name.header.adapterId = found->sourceInfo.adapterId;
    src_name.header.id = found->sourceInfo.id;
    if (DisplayConfigGetDeviceInfo(&src_name.header) != ERROR_SUCCESS) {
        return false;
    }
    if (src_name.viewGdiDeviceName[0] == L'\0') return false;
    gdi_name_out = src_name.viewGdiDeviceName;
    return true;
}

} // namespace

VirtualDisplayProbeInfo probe_virtual_display_drivers() {
    VirtualDisplayProbeInfo info{};

    auto check_driver = [](const GUID &guid, bool &present, bool &openable, DWORD &err_out) {
        DWORD enum_err = ERROR_SUCCESS;
        auto paths = enum_interface_paths(guid, enum_err);
        present = !paths.empty();
        if (!present) {
            openable = false;
            err_out = enum_err;
            return;
        }
        HANDLE h = open_interface_device(guid, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, err_out);
        if (h != INVALID_HANDLE_VALUE) {
            openable = true;
            CloseHandle(h);
        } else {
            openable = false;
        }
    };

    check_driver(kSunshineInterfaceGuid, info.sunshine_present, info.sunshine_openable, info.sunshine_error);
    check_driver(kSudoVdaInterfaceGuid, info.sudovda_present, info.sudovda_openable, info.sudovda_error);
    return info;
}

bool set_display_hdr_enabled(LUID adapter_luid, uint32_t target_id, bool enable) {
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO get_info{};
    get_info.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
    get_info.header.size = sizeof(get_info);
    get_info.header.adapterId = adapter_luid;
    get_info.header.id = target_id;
    if (DisplayConfigGetDeviceInfo(&get_info.header) != ERROR_SUCCESS) {
        return false;
    }
    if (!get_info.advancedColorSupported) {
        return false;
    }
    if (static_cast<bool>(get_info.advancedColorEnabled) == enable) {
        return true;
    }
    DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE set_state{};
    set_state.header.type = DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_STATE;
    set_state.header.size = sizeof(set_state);
    set_state.header.adapterId = adapter_luid;
    set_state.header.id = target_id;
    set_state.enableAdvancedColor = enable ? 1u : 0u;
    return DisplayConfigSetDeviceInfo(&set_state.header) == ERROR_SUCCESS;
}

VirtualDisplaySession::~VirtualDisplaySession() {
    destroy();
}

const char *VirtualDisplaySession::backend_name() const {
    switch (active_backend_) {
        case VirtualDisplayBackend::Sunshine: return "Sunshine Virtual Display Driver";
        case VirtualDisplayBackend::SudoVda:  return "SudoVDA";
        default:                              return "None";
    }
}

bool VirtualDisplaySession::create_sunshine(const VirtualDisplayConfig &cfg, std::string &error_out) {
    DWORD err = 0;
    HANDLE h = open_interface_device(
        kSunshineInterfaceGuid,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED,
        err);
    if (h == INVALID_HANDLE_VALUE) {
        error_out = win_err_str("打开 Sunshine 虚拟显示器驱动失败", err);
        return false;
    }

    SunProtocolVersion ver{};
    DWORD ret = 0;
    if (!send_ioctl(h, kSunIoctlGetProtocolVersion, nullptr, 0, &ver, sizeof(ver), ret, err) ||
        ret != sizeof(ver) ||
        !(ver.api_namespace == kSunshineApiNamespace) ||
        ver.major != kSunProtoMajor ||
        ver.minor < kSunProtoMinMinor) {
        CloseHandle(h);
        error_out = win_err_str("Sunshine 虚拟显示器协议版本不兼容或读取失败", err);
        return false;
    }

    if (cfg.has_render_adapter) {
        SunSetRenderAdapterReq sra{};
        sra.adapter_luid.low_part = cfg.render_adapter_luid.LowPart;
        sra.adapter_luid.high_part = cfg.render_adapter_luid.HighPart;
        DWORD sra_ret = 0, sra_err = 0;
        // Best-effort; continue if driver ignores or already bound to this GPU.
        send_ioctl(h, kSunIoctlSetRenderAdapter, &sra, sizeof(sra), nullptr, 0, sra_ret, sra_err);
    }

    // Build opaque lease ID >= kSunMinOpaqueLeaseId + stable display ID.
    const uint64_t tick = static_cast<uint64_t>(GetTickCount64());
    const uint64_t pid = static_cast<uint64_t>(GetCurrentProcessId());
    const uint64_t lease_id = kSunMinOpaqueLeaseId | ((pid & 0xFFFFull) << 32) | (tick & 0xFFFFFFFFull);
    const uint64_t display_id = (cfg.has_stable_identity && cfg.stable_display_id != 0)
                                    ? cfg.stable_display_id
                                    : 0x5553424449535031ull; // "USBDISP1"

    const int w = std::clamp(cfg.width, 320, 4096);
    const int h_px = std::clamp(cfg.height, 200, 4096);
    const int fps = std::clamp(cfg.refresh_hz, 1, 480);

    // Physical dimensions in mm (from device DPI when available, else proportional ~300mm).
    const uint32_t phys_w_mm = cfg.physical_width_mm >= 20 ? std::clamp<uint32_t>(cfg.physical_width_mm, 20, 2550) : 300u;
    const uint32_t phys_h_mm = cfg.physical_height_mm >= 20
        ? std::clamp<uint32_t>(cfg.physical_height_mm, 20, 2550)
        : static_cast<uint32_t>(std::clamp<int>(static_cast<int>(std::lround(static_cast<double>(phys_w_mm) * h_px / w)), 10, 2550));

    SunCreateTempDisplayReq req{};
    req.lease_id = lease_id;
    req.display_id = display_id;
    req.width = static_cast<uint32_t>(w);
    req.height = static_cast<uint32_t>(h_px);
    req.physical_width_mm = phys_w_mm;
    req.physical_height_mm = phys_h_mm;
    req.refresh_rate_millihz = static_cast<uint32_t>(fps) * 1000u;
    req.requested_timeout_ms = 10000u;
    std::strncpy(req.display_name, cfg.display_name.c_str(), kSunDisplayNameChars - 1);
    req.flags = cfg.has_stable_identity ? 0u : kSunFlagEphemeralIdentity;
    req.hdr_max_luminance_nits = cfg.enable_hdr ? cfg.hdr_max_nits : 0;

    SunCreateTempDisplayRes res{};
    if (!send_ioctl(h, kSunIoctlCreateTemporaryDisplay, &req, sizeof(req), &res, sizeof(res), ret, err) ||
        ret != sizeof(res)) {
        CloseHandle(h);
        error_out = win_err_str("Sunshine CreateTemporaryDisplay 失败", err);
        return false;
    }

    device_ = h;
    active_backend_ = VirtualDisplayBackend::Sunshine;
    sunshine_lease_id_ = res.lease_id ? res.lease_id : lease_id;
    sunshine_display_id_ = res.display_id ? res.display_id : display_id;
    sunshine_timeout_ms_ = res.effective_timeout_ms >= 3000u ? res.effective_timeout_ms : 10000u;
    output_adapter_luid_.LowPart = res.os_adapter_luid.low_part;
    output_adapter_luid_.HighPart = res.os_adapter_luid.high_part;
    output_target_id_ = res.target_id;
    active_ = true;

    start_heartbeat(std::max<uint32_t>(1000u, sunshine_timeout_ms_ / 3u));
    return true;
}

bool VirtualDisplaySession::create_sudovda(const VirtualDisplayConfig &cfg, std::string &error_out) {
    DWORD err = 0;
    HANDLE h = open_interface_device(
        kSudoVdaInterfaceGuid,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED | FILE_FLAG_WRITE_THROUGH,
        err);
    if (h == INVALID_HANDLE_VALUE) {
        error_out = win_err_str("打开 SudoVDA 驱动失败", err);
        return false;
    }

    SudoProtocolVersionOut ver{};
    DWORD ret = 0;
    if (!send_ioctl(h, kSudoIoctlGetProtocolVersion, nullptr, 0, &ver, sizeof(ver), ret, err) ||
        ver.version.major != 0 || ver.version.minor < 2) {
        CloseHandle(h);
        error_out = win_err_str("SudoVDA 协议版本不兼容或读取失败", err);
        return false;
    }

    if (cfg.has_render_adapter) {
        SudoSetRenderAdapterParams sra{cfg.render_adapter_luid};
        DWORD sra_ret = 0, sra_err = 0;
        send_ioctl(h, kSudoIoctlSetRenderAdapter, &sra, sizeof(sra), nullptr, 0, sra_ret, sra_err);
    }

    GUID mon_guid{};
    if (cfg.has_stable_identity) {
        mon_guid = cfg.monitor_guid;
    } else if (FAILED(CoCreateGuid(&mon_guid))) {
        // Fallback deterministic-unique GUID using PID & tick
        mon_guid.Data1 = GetCurrentProcessId();
        mon_guid.Data2 = static_cast<uint16_t>(GetTickCount64() & 0xFFFF);
        mon_guid.Data3 = 0x4B55;
        std::memcpy(mon_guid.Data4, "USBDISP1", 8);
    }

    SudoAddParams params{};
    params.width = static_cast<UINT>(std::clamp(cfg.width, 320, 4096));
    params.height = static_cast<UINT>(std::clamp(cfg.height, 200, 4096));
    params.refresh_rate = static_cast<UINT>(std::clamp(cfg.refresh_hz, 1, 480));
    params.monitor_guid = mon_guid;
    std::strncpy(params.device_name, cfg.display_name.c_str(), sizeof(params.device_name) - 1);
    std::strncpy(params.serial_number,
                 cfg.serial_number.empty() ? "USBDISP0001" : cfg.serial_number.c_str(),
                 sizeof(params.serial_number) - 1);

    SudoAddOut out{};
    if (!send_ioctl(h, kSudoIoctlAddDisplay, &params, sizeof(params), &out, sizeof(out), ret, err)) {
        CloseHandle(h);
        error_out = win_err_str("SudoVDA AddVirtualDisplay 失败", err);
        return false;
    }

    uint32_t ping_interval_ms = 2000;
    SudoWatchdogOut wd{};
    DWORD wd_ret = 0, wd_err = 0;
    if (send_ioctl(h, kSudoIoctlGetWatchdog, nullptr, 0, &wd, sizeof(wd), wd_ret, wd_err) && wd.timeout > 0) {
        // SudoVDA timeout is in seconds.
        ping_interval_ms = std::clamp<uint32_t>(wd.timeout * 1000u / 3u, 500u, 3000u);
    }

    device_ = h;
    active_backend_ = VirtualDisplayBackend::SudoVda;
    sudovda_guid_ = mon_guid;
    output_adapter_luid_ = out.adapter_luid;
    output_target_id_ = out.target_id;
    active_ = true;

    // Immediate first ping + periodic watchdog thread.
    DWORD p_ret = 0, p_err = 0;
    send_ioctl(device_, kSudoIoctlDriverPing, nullptr, 0, nullptr, 0, p_ret, p_err);
    start_heartbeat(ping_interval_ms);
    return true;
}

bool VirtualDisplaySession::wait_for_gdi_name(int wait_ms, std::string &error_out) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(500, wait_ms));
    while (std::chrono::steady_clock::now() < deadline) {
        if (query_gdi_name_for_target(output_adapter_luid_, output_target_id_, gdi_device_name_)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    error_out = "虚拟显示器已创建，但在超时内未出现在活动显示拓扑中（请检查 Windows 显示设置是否为扩展模式）";
    return false;
}

bool VirtualDisplaySession::create(const VirtualDisplayConfig &cfg, int wait_ms, std::string &error_out) {
    destroy();

    std::string sun_err, sudo_err;
    bool ok = false;

    if (cfg.backend == VirtualDisplayBackend::Sunshine) {
        ok = create_sunshine(cfg, sun_err);
        if (!ok) error_out = sun_err;
    } else if (cfg.backend == VirtualDisplayBackend::SudoVda) {
        ok = create_sudovda(cfg, sudo_err);
        if (!ok) error_out = sudo_err;
    } else {
        // Auto: try Sunshine VDD first (exact resolution catalog), fall back to SudoVDA.
        ok = create_sunshine(cfg, sun_err);
        if (!ok) {
            ok = create_sudovda(cfg, sudo_err);
            if (!ok) {
                error_out = "未能打开任意虚拟显示器驱动：\n"
                            "  - Sunshine VDD: " + sun_err + "\n"
                            "  - SudoVDA:      " + sudo_err;
            }
        }
    }

    if (!ok) return false;

    if (!wait_for_gdi_name(wait_ms, error_out)) {
        destroy();
        return false;
    }

    return true;
}

void VirtualDisplaySession::start_heartbeat(uint32_t interval_ms) {
    stop_heartbeat();
    {
        std::lock_guard<std::mutex> lk(hb_mu_);
        stop_hb_.store(false);
    }
    hb_thread_ = std::thread([this, interval_ms]() {
        while (true) {
            {
                std::unique_lock<std::mutex> lk(hb_mu_);
                hb_cv_.wait_for(lk, std::chrono::milliseconds(interval_ms), [this]() { return stop_hb_.load(); });
                if (stop_hb_.load()) break;
            }

            DWORD ret = 0, err = 0;
            if (active_backend_ == VirtualDisplayBackend::Sunshine) {
                SunLeaseReq req{};
                req.lease_id = sunshine_lease_id_;
                req.requested_timeout_ms = sunshine_timeout_ms_;
                send_ioctl(device_, kSunIoctlFeedLease, &req, sizeof(req), nullptr, 0, ret, err, 5000);
            } else if (active_backend_ == VirtualDisplayBackend::SudoVda) {
                send_ioctl(device_, kSudoIoctlDriverPing, nullptr, 0, nullptr, 0, ret, err, 5000);
            }
        }
    });
}

void VirtualDisplaySession::stop_heartbeat() {
    {
        std::lock_guard<std::mutex> lk(hb_mu_);
        stop_hb_.store(true);
    }
    hb_cv_.notify_all();
    if (hb_thread_.joinable()) {
        hb_thread_.join();
    }
}

void VirtualDisplaySession::destroy() {
    stop_heartbeat();

    if (device_ != INVALID_HANDLE_VALUE) {
        DWORD ret = 0, err = 0;
        if (active_ && active_backend_ == VirtualDisplayBackend::Sunshine) {
            SunLeaseDisplayReq rm{};
            rm.lease_id = sunshine_lease_id_;
            rm.display_id = sunshine_display_id_;
            send_ioctl(device_, kSunIoctlRemoveTemporaryDisplay, &rm, sizeof(rm), nullptr, 0, ret, err, 5000);

            SunLeaseReq rel{};
            rel.lease_id = sunshine_lease_id_;
            send_ioctl(device_, kSunIoctlReleaseLease, &rel, sizeof(rel), nullptr, 0, ret, err, 5000);
        } else if (active_ && active_backend_ == VirtualDisplayBackend::SudoVda) {
            SudoRemoveParams rm{sudovda_guid_};
            send_ioctl(device_, kSudoIoctlRemoveDisplay, &rm, sizeof(rm), nullptr, 0, ret, err, 5000);
        }
        CloseHandle(device_);
        device_ = INVALID_HANDLE_VALUE;
    }

    active_ = false;
    active_backend_ = VirtualDisplayBackend::Auto;
    sunshine_lease_id_ = 0;
    sunshine_display_id_ = 0;
    output_adapter_luid_ = {};
    output_target_id_ = 0;
    gdi_device_name_.clear();
}

} // namespace usbdisplay
