#include "capture.hpp"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace usbdisplay {

namespace {

std::string hr_str(const char *op, HRESULT hr) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s (HRESULT 0x%08X)", op, static_cast<unsigned>(hr));
    return buf;
}

const char *kCursorVS = R"(
struct VSOut {
    float4 pos : SV_Position;
};
VSOut main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}
)";

// Composites DXGI cursor onto background rect:
// cursor_type == 1 (MONOCHROME): shape.r = AND mask (0 or 1), shape.g = XOR mask (0 or 1)
// cursor_type == 2 (COLOR):      standard BGRA straight alpha over bg
// cursor_type == 4 (MASKED_COLOR): alpha == 0 => replace rgb; alpha > 0 => bg ^ rgb
const char *kCursorPS = R"(
cbuffer CursorParams : register(b0) {
    int clip_left;
    int clip_top;
    int shape_off_x;
    int shape_off_y;
    uint cursor_type;
    uint is_fp16;
    float sdr_white_scale;
    uint pad0;
};

Texture2D<float4> bg_tex : register(t0);
Texture2D<float4> shape_tex : register(t1);

float3 srgb_to_scrgb(float3 c, float scale) {
    return pow(max(c, 0.0), 2.2) * scale;
}

float4 main(float4 pos : SV_Position) : SV_Target {
    int2 local = int2(pos.xy) - int2(clip_left, clip_top);
    float4 bg = bg_tex.Load(int3(local, 0));
    float4 sh = shape_tex.Load(int3(local + int2(shape_off_x, shape_off_y), 0));

    if (is_fp16 != 0u) {
        if (cursor_type == 1u) {
            bool and_m = sh.r > 0.5;
            bool xor_m = sh.g > 0.5;
            if (!and_m && !xor_m) return float4(0.0, 0.0, 0.0, 1.0);
            if (!and_m &&  xor_m) return float4(sdr_white_scale.xxx, 1.0);
            if ( and_m &&  xor_m) return float4(max(sdr_white_scale.xxx - bg.rgb, 0.0), 1.0);
            return float4(bg.rgb, 1.0);
        } else if (cursor_type == 4u) {
            float3 sh_lin = srgb_to_scrgb(sh.rgb, sdr_white_scale);
            if (sh.a > 0.5) return float4(abs(bg.rgb - sh_lin), 1.0);
            return float4(sh_lin, 1.0);
        } else {
            float3 sh_lin = srgb_to_scrgb(sh.rgb, sdr_white_scale);
            return float4(lerp(bg.rgb, sh_lin, sh.a), 1.0);
        }
    }

    if (cursor_type == 1u) {
        uint3 bg8 = uint3(round(saturate(bg.rgb) * 255.0));
        uint and_m = sh.r > 0.5 ? 255u : 0u;
        uint xor_m = sh.g > 0.5 ? 255u : 0u;
        uint3 res = (bg8 & and_m) ^ xor_m;
        return float4(float3(res) / 255.0, 1.0);
    } else if (cursor_type == 4u) {
        if (sh.a > 0.5) {
            uint3 bg8 = uint3(round(saturate(bg.rgb) * 255.0));
            uint3 sh8 = uint3(round(saturate(sh.rgb) * 255.0));
            uint3 res = bg8 ^ sh8;
            return float4(float3(res) / 255.0, 1.0);
        }
        return float4(sh.rgb, 1.0);
    } else {
        float3 rgb = lerp(bg.rgb, sh.rgb, sh.a);
        return float4(rgb, 1.0);
    }
}
)";

// Rescales BGRA8 input and converts to full-range BT.709 planar YUV (chroma midpoint 128/255).
// Exact inverse of Android decoder.c full-range BT.709 matrix.
const char *kYuvCS = R"(
cbuffer YuvParams : register(b0) {
    uint out_w;
    uint out_h;
    uint chroma_w;
    uint chroma_h;
    uint is_444;
    uint pad0, pad1, pad2;
};

Texture2D<float4> src_tex : register(t0);
SamplerState lin_samp : register(s0);

RWTexture2D<unorm float> out_y : register(u0);
RWTexture2D<unorm float> out_cb : register(u1);
RWTexture2D<unorm float> out_cr : register(u2);

static const float CHROMA_MID = 128.0 / 255.0;

[numthreads(16, 16, 1)]
void main(uint3 tid : SV_DispatchThreadID) {
    uint x = tid.x;
    uint y = tid.y;
    if (x < out_w && y < out_h) {
        float2 uv = (float2(x, y) + 0.5) / float2(out_w, out_h);
        float3 rgb = src_tex.SampleLevel(lin_samp, uv, 0).rgb;
        float luma = saturate(0.2126 * rgb.r + 0.7152 * rgb.g + 0.0722 * rgb.b);
        out_y[uint2(x, y)] = luma;

        if (is_444 != 0u) {
            float cb = saturate(-0.11457211 * rgb.r - 0.38542789 * rgb.g + 0.5 * rgb.b + CHROMA_MID);
            float cr = saturate( 0.5 * rgb.r - 0.45415291 * rgb.g - 0.04584709 * rgb.b + CHROMA_MID);
            out_cb[uint2(x, y)] = cb;
            out_cr[uint2(x, y)] = cr;
        }
    }

    if (is_444 == 0u && x < chroma_w && y < chroma_h) {
        // Center-sited 4:2:0: sample midpoint of each 2x2 output block.
        float2 uv = (float2(x, y) + 0.5) / float2(chroma_w, chroma_h);
        float3 rgb = src_tex.SampleLevel(lin_samp, uv, 0).rgb;
        float cb = saturate(-0.11457211 * rgb.r - 0.38542789 * rgb.g + 0.5 * rgb.b + CHROMA_MID);
        float cr = saturate( 0.5 * rgb.r - 0.45415291 * rgb.g - 0.04584709 * rgb.b + CHROMA_MID);
        out_cb[uint2(x, y)] = cb;
        out_cr[uint2(x, y)] = cr;
    }
}
)";

// Animated GPU calibration pattern: 1px white border, 8 color bars, gray ramp, 1px RGB lines, moving box.
const char *kPatternPS = R"(
cbuffer PatternParams : register(b0) {
    uint width;
    uint height;
    uint frame_idx;
    uint is_hdr;
};

float4 main(float4 pos : SV_Position) : SV_Target {
    uint x = uint(pos.x);
    uint y = uint(pos.y);

    float u = (float(x) + 0.5) / float(width);
    float v = (float(y) + 0.5) / float(height);

    if (is_hdr != 0u) {
        // scRGB linear (1.0 = 80 nits). 2.5 = 200 nits, 7.5 = 600 nits, 12.5 = 1000 nits.
        if (x == 0u || y == 0u || x + 1u == width || y + 1u == height) {
            return float4(2.5, 2.5, 2.5, 1.0);
        }
        if (v >= 0.80) {
            if (u < 0.25) {
                uint c = x % 3u;
                float3 stripe = (c == 0u) ? float3(2.5, 0, 0) : (c == 1u ? float3(0, 2.5, 0) : float3(0, 0, 2.5));
                return float4((y & 1u) ? stripe : float3(0, 0, 0), 1.0);
            }
            float t = frac(float(frame_idx) / 120.0);
            float box_x = 0.27 + t * 0.65;
            if (u >= box_x && u <= box_x + 0.06 && v >= 0.83 && v <= 0.97) {
                return float4(10.0, 10.0, 10.0, 1.0); // 800 nits moving marker
            }
            // 4 HDR reference luminance steps: 80 / 200 / 500 / 1000 nits
            if (v >= 0.85 && v <= 0.95) {
                float nits = (u < 0.43) ? 1.0 : (u < 0.61) ? 2.5 : (u < 0.79) ? 6.25 : 12.5;
                return float4(nits, nits, nits, 1.0);
            }
            return float4(0.02, 0.02, 0.02, 1.0);
        }
        // 60%-80%: smooth 10-bit PQ-like ramp from 0 to 1000 nits (0..12.5 scRGB)
        if (v >= 0.60) {
            float lin = pow(u, 2.4) * 12.5;
            return float4(lin, lin, lin, 1.0);
        }
        // Top 60%: 8 HDR 600-nit color bars
        uint bar = min(7u, uint(u * 8.0));
        float3 colors[8] = {
            float3(7.5, 7.5, 7.5),
            float3(7.5, 7.5, 0.0),
            float3(0.0, 7.5, 7.5),
            float3(0.0, 7.5, 0.0),
            float3(7.5, 0.0, 7.5),
            float3(7.5, 0.0, 0.0),
            float3(0.0, 0.0, 7.5),
            float3(0.0, 0.0, 0.0)
        };
        return float4(colors[bar], 1.0);
    }

    // 1-pixel pure white outer border on all four edges
    if (x == 0u || y == 0u || x + 1u == width || y + 1u == height) {
        return float4(1.0, 1.0, 1.0, 1.0);
    }

    // Bottom 20%: dark track with moving white box + 1px RGB sharpness patch on left
    if (v >= 0.80) {
        if (u < 0.25) {
            uint c = x % 3u;
            float3 stripe = (c == 0u) ? float3(1, 0, 0) : (c == 1u ? float3(0, 1, 0) : float3(0, 0, 1));
            return float4((y & 1u) ? stripe : float3(0, 0, 0), 1.0);
        }
        float t = frac(float(frame_idx) / 120.0);
        float box_x = 0.27 + t * 0.65;
        if (u >= box_x && u <= box_x + 0.06 && v >= 0.83 && v <= 0.97) {
            return float4(1.0, 1.0, 1.0, 1.0);
        }
        return float4(0.08, 0.08, 0.08, 1.0);
    }

    // 60%-80%: pure neutral gray ramp (check neutral chroma midpoint)
    if (v >= 0.60) {
        return float4(u, u, u, 1.0);
    }

    // Top 60%: 8 full-range color bars
    uint bar = min(7u, uint(u * 8.0));
    float3 colors[8] = {
        float3(1, 1, 1),
        float3(1, 1, 0),
        float3(0, 1, 1),
        float3(0, 1, 0),
        float3(1, 0, 1),
        float3(1, 0, 0),
        float3(0, 0, 1),
        float3(0, 0, 0)
    };
    return float4(colors[bar], 1.0);
}
)";

struct CursorCB {
    int32_t clip_left;
    int32_t clip_top;
    int32_t shape_off_x;
    int32_t shape_off_y;
    uint32_t cursor_type;
    uint32_t is_fp16;
    float sdr_white_scale;
    uint32_t pad0;
};

struct PatternCB {
    uint32_t width;
    uint32_t height;
    uint32_t frame_idx;
    uint32_t is_hdr;
};

struct YuvCB {
    uint32_t out_w;
    uint32_t out_h;
    uint32_t chroma_w;
    uint32_t chroma_h;
    uint32_t is_444;
    uint32_t pad[3];
};

bool compile_shader(const char *src, const char *target, ComPtr<ID3DBlob> &blob, std::string &err) {
    ComPtr<ID3DBlob> err_blob;
    HRESULT hr = D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr,
                            "main", target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                            &blob, &err_blob);
    if (FAILED(hr)) {
        err = hr_str("D3DCompile failed", hr);
        if (err_blob && err_blob->GetBufferPointer()) {
            err += ": ";
            err.append(static_cast<const char *>(err_blob->GetBufferPointer()), err_blob->GetBufferSize());
        }
        return false;
    }
    return true;
}

// Queries the OS primary monitor (Windows Settings "显示器 1" / DISPLAY_DEVICE_PRIMARY_DEVICE)
// and its true WDDM CCD adapter LUID ("已连接到 <GPU>"), unaffected by per-app DXGI GPU overrides.
void query_windows_primary_display(std::wstring &primary_gdi_out, LUID &ccd_luid_out, bool &has_ccd_luid_out) {
    primary_gdi_out.clear();
    ccd_luid_out = {};
    has_ccd_luid_out = false;

    for (DWORD i = 0;; i++) {
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof(dd);
        if (!EnumDisplayDevicesW(nullptr, i, &dd, 0)) break;
        if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
            (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)) {
            primary_gdi_out = dd.DeviceName;
            break;
        }
    }

    UINT32 path_count = 0, mode_count = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS || path_count == 0) {
        return;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) != ERROR_SUCCESS) {
        return;
    }

    for (UINT32 i = 0; i < path_count; i++) {
        const auto &p = paths[i];
        bool is_primary = false;

        DISPLAYCONFIG_SOURCE_DEVICE_NAME src_name{};
        src_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        src_name.header.size = sizeof(src_name);
        src_name.header.adapterId = p.sourceInfo.adapterId;
        src_name.header.id = p.sourceInfo.id;
        std::wstring gdi;
        if (DisplayConfigGetDeviceInfo(&src_name.header) == ERROR_SUCCESS && src_name.viewGdiDeviceName[0] != L'\0') {
            gdi = src_name.viewGdiDeviceName;
        }

        if (!primary_gdi_out.empty() && !gdi.empty()) {
            is_primary = (_wcsicmp(gdi.c_str(), primary_gdi_out.c_str()) == 0);
        } else if (p.sourceInfo.modeInfoIdx < mode_count &&
                   modes[p.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            const auto &pos = modes[p.sourceInfo.modeInfoIdx].sourceMode.position;
            is_primary = (pos.x == 0 && pos.y == 0);
        }

        if (is_primary) {
            if (primary_gdi_out.empty() && !gdi.empty()) primary_gdi_out = gdi;
            ccd_luid_out = p.sourceInfo.adapterId;
            has_ccd_luid_out = true;
            break;
        }
    }
}

} // namespace

std::vector<DisplayInfo> enumerate_displays() {
    std::vector<DisplayInfo> result;
    std::wstring primary_gdi;
    LUID ccd_primary_luid{};
    bool has_ccd_primary_luid = false;
    query_windows_primary_display(primary_gdi, ccd_primary_luid, has_ccd_primary_luid);

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return result;

    for (UINT a = 0;; a++) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 ad{};
        adapter->GetDesc1(&ad);

        for (UINT o = 0;; o++) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC od{};
            output->GetDesc(&od);
            if (!od.AttachedToDesktop) continue;

            DisplayInfo info;
            info.adapter_index = a;
            info.output_index = o;
            info.adapter_name = ad.Description;
            info.output_name = od.DeviceName;
            info.left = od.DesktopCoordinates.left;
            info.top = od.DesktopCoordinates.top;
            info.width = od.DesktopCoordinates.right - od.DesktopCoordinates.left;
            info.height = od.DesktopCoordinates.bottom - od.DesktopCoordinates.top;
            info.primary = !primary_gdi.empty()
                               ? (_wcsicmp(od.DeviceName, primary_gdi.c_str()) == 0)
                               : (info.left == 0 && info.top == 0);
            ComPtr<IDXGIOutput6> output6;
            if (SUCCEEDED(output.As(&output6))) {
                DXGI_OUTPUT_DESC1 od1{};
                if (SUCCEEDED(output6->GetDesc1(&od1))) {
                    info.hdr_active = (od1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                }
            }
            info.adapter_luid = ad.AdapterLuid;
            result.push_back(std::move(info));
        }
    }

    std::stable_sort(result.begin(), result.end(), [](const DisplayInfo &x, const DisplayInfo &y) {
        if (x.primary != y.primary) return x.primary > y.primary;
        if (x.adapter_index != y.adapter_index) return x.adapter_index < y.adapter_index;
        return x.output_index < y.output_index;
    });
    for (size_t i = 0; i < result.size(); i++) {
        result[i].index = static_cast<int>(i);
    }
    return result;
}

std::vector<GpuAdapterInfo> enumerate_gpu_adapters() {
    std::vector<GpuAdapterInfo> result;
    std::vector<GpuAdapterInfo> software_fallback;
    std::wstring primary_gdi;
    LUID ccd_primary_luid{};
    bool has_ccd_primary_luid = false;
    query_windows_primary_display(primary_gdi, ccd_primary_luid, has_ccd_primary_luid);

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return result;

    auto already_seen = [](const std::vector<GpuAdapterInfo> &list, LUID luid) {
        for (const auto &item : list) {
            if (item.luid.LowPart == luid.LowPart && item.luid.HighPart == luid.HighPart) return true;
        }
        return false;
    };

    // Query WDDM adapter type via gdi32.dll D3DKMT so Indirect Display Driver (IDD) proxy adapters
    // (SudoVDA, Sunshine VDD, Parsec, etc.) are excluded from the physical render GPU list.
    struct KmtOpenAdapterFromLuid {
        LUID AdapterLuid;
        uint32_t hAdapter;
    };
    struct KmtQueryAdapterInfo {
        uint32_t hAdapter;
        uint32_t Type;
        void *pPrivateDriverData;
        uint32_t PrivateDriverDataSize;
    };
    struct KmtCloseAdapter {
        uint32_t hAdapter;
    };
    using FnOpenLuid = LONG(NTAPI *)(KmtOpenAdapterFromLuid *);
    using FnQueryInfo = LONG(NTAPI *)(const KmtQueryAdapterInfo *);
    using FnCloseAd = LONG(NTAPI *)(const KmtCloseAdapter *);

    HMODULE hGdi32 = GetModuleHandleW(L"gdi32.dll");
    auto fnOpenLuid = hGdi32 ? reinterpret_cast<FnOpenLuid>(GetProcAddress(hGdi32, "D3DKMTOpenAdapterFromLuid")) : nullptr;
    auto fnQueryInfo = hGdi32 ? reinterpret_cast<FnQueryInfo>(GetProcAddress(hGdi32, "D3DKMTQueryAdapterInfo")) : nullptr;
    auto fnCloseAd = hGdi32 ? reinterpret_cast<FnCloseAd>(GetProcAddress(hGdi32, "D3DKMTCloseAdapter")) : nullptr;

    auto is_indirect_or_non_render = [&](LUID luid) -> bool {
        if (!fnOpenLuid || !fnQueryInfo || !fnCloseAd) return false;
        KmtOpenAdapterFromLuid open_req{luid, 0};
        if (fnOpenLuid(&open_req) != 0 || open_req.hAdapter == 0) return false;
        uint32_t adapter_type_bits = 0;
        // KMTQAITYPE_ADAPTERTYPE = 15; D3DKMT_ADAPTERTYPE bitfields (d3dkmthk.h):
        // bit 0: RenderSupported, bit 2: SoftwareDevice, bit 6: IndirectDisplayDevice
        KmtQueryAdapterInfo q{open_req.hAdapter, 15u, &adapter_type_bits, sizeof(adapter_type_bits)};
        LONG qrc = fnQueryInfo(&q);
        KmtCloseAdapter close_req{open_req.hAdapter};
        fnCloseAd(&close_req);
        if (qrc != 0) return false;
        const bool render_supported = (adapter_type_bits & (1u << 0)) != 0;
        const bool software_dev = (adapter_type_bits & (1u << 2)) != 0;
        const bool indirect_display = (adapter_type_bits & (1u << 6)) != 0;
        return indirect_display || software_dev || !render_supported;
    };

    for (UINT a = 0;; a++) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(a, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 ad{};
        if (FAILED(adapter->GetDesc1(&ad))) continue;

        const bool is_sw = (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        if (!is_sw && is_indirect_or_non_render(ad.AdapterLuid)) continue;
        auto &target_list = is_sw ? software_fallback : result;
        if (already_seen(target_list, ad.AdapterLuid)) continue;

        GpuAdapterInfo info;
        info.dxgi_adapter_index = a;
        info.name = ad.Description;
        info.luid = ad.AdapterLuid;
        info.vendor_id = ad.VendorId;
        info.device_id = ad.DeviceId;
        info.dedicated_vram_bytes = static_cast<uint64_t>(ad.DedicatedVideoMemory);

        bool dxgi_owns_primary = false;
        for (UINT o = 0;; o++) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(o, &output) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC od{};
            if (SUCCEEDED(output->GetDesc(&od)) && od.AttachedToDesktop) {
                info.output_count++;
                bool is_prim = !primary_gdi.empty()
                                   ? (_wcsicmp(od.DeviceName, primary_gdi.c_str()) == 0)
                                   : (od.DesktopCoordinates.left == 0 && od.DesktopCoordinates.top == 0);
                if (is_prim) dxgi_owns_primary = true;
            }
        }
        info.has_primary_display = dxgi_owns_primary;
        target_list.push_back(std::move(info));
    }

    if (result.empty()) {
        result = std::move(software_fallback);
    }

    // Prefer the true WDDM CCD adapter that physically drives Windows Settings "显示器 1"
    // ("已连接到 <GPU>"), overriding DXGI per-app GPU preference reordering when applicable.
    // If the primary display is an IDD virtual adapter, ccd_primary_luid won't match a physical GPU
    // and we preserve the DXGI render-adapter match from above.
    if (has_ccd_primary_luid) {
        bool ccd_matched = false;
        for (const auto &g : result) {
            if (g.luid.LowPart == ccd_primary_luid.LowPart && g.luid.HighPart == ccd_primary_luid.HighPart) {
                ccd_matched = true;
                break;
            }
        }
        if (ccd_matched) {
            for (auto &g : result) {
                g.has_primary_display =
                    (g.luid.LowPart == ccd_primary_luid.LowPart && g.luid.HighPart == ccd_primary_luid.HighPart);
            }
        }
    }

    for (size_t i = 0; i < result.size(); i++) {
        result[i].index = static_cast<int>(i);
    }
    return result;
}

namespace {

void ensure_thread_per_monitor_dpi() {
    using SetThreadDpiAwarenessContextFn = DPI_AWARENESS_CONTEXT(WINAPI *)(DPI_AWARENESS_CONTEXT);
    static SetThreadDpiAwarenessContextFn fn = []() -> SetThreadDpiAwarenessContextFn {
        HMODULE u32 = GetModuleHandleW(L"user32.dll");
        return u32 ? reinterpret_cast<SetThreadDpiAwarenessContextFn>(
                         GetProcAddress(u32, "SetThreadDpiAwarenessContext"))
                   : nullptr;
    }();
    if (fn) {
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
}

HRESULT create_duplication_for_output(ID3D11Device *device,
                                      IDXGIOutput *output,
                                      IDXGIOutput1 *output1,
                                      bool capture_hdr_fp16,
                                      ComPtr<IDXGIOutputDuplication> &dupl_out) {
    dupl_out.Reset();
    if (capture_hdr_fp16) {
        ComPtr<IDXGIOutput5> output5;
        if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&output5)))) {
            static const DXGI_FORMAT hdr_formats[] = {
                DXGI_FORMAT_R16G16B16A16_FLOAT,
                DXGI_FORMAT_B8G8R8A8_UNORM,
            };
            HRESULT hr = output5->DuplicateOutput1(
                device, 0, static_cast<UINT>(std::size(hdr_formats)), hdr_formats, &dupl_out);
            if (SUCCEEDED(hr)) return hr;
        }
    }
    // For SDR (and as HDR fallback), IDXGIOutput1::DuplicateOutput lets DWM convert any 8/10-bit/WCG/ACM
    // desktop surface cleanly to B8G8R8A8_UNORM without DuplicateOutput1 strict-format ACCESS_LOST kicks.
    return output1->DuplicateOutput(device, &dupl_out);
}

} // namespace

bool is_secure_desktop_active() {
    HDESK hdesk = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!hdesk) {
        // Non-SYSTEM processes receive ERROR_ACCESS_DENIED when Windows switches to the
        // Winlogon Secure Desktop (full-screen UAC prompt, Ctrl+Alt+Del, Lock screen).
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    wchar_t name[128] = {};
    DWORD needed = 0;
    bool is_default = true;
    if (GetUserObjectInformationW(hdesk, UOI_NAME, name, sizeof(name), &needed)) {
        is_default = (_wcsicmp(name, L"Default") == 0);
    }
    CloseDesktop(hdesk);
    return !is_default;
}

DesktopCapture::~DesktopCapture() {
    shutdown();
}

void DesktopCapture::shutdown() {
    if (shared_tex_handle_) {
        CloseHandle(shared_tex_handle_);
        shared_tex_handle_ = nullptr;
    }
    if (shared_fence_handle_) {
        CloseHandle(shared_fence_handle_);
        shared_fence_handle_ = nullptr;
    }
    fence_.Reset();
    duplication_.Reset();
    y_stage_.Reset(); u_stage_.Reset(); v_stage_.Reset();
    y_uav_.Reset(); u_uav_.Reset(); v_uav_.Reset();
    y_uav_tex_.Reset(); u_uav_tex_.Reset(); v_uav_tex_.Reset();
    yuv_cb_.Reset(); linear_sampler_.Reset(); yuv_cs_.Reset();
    cursor_cb_.Reset(); cursor_ps_.Reset(); cursor_vs_.Reset();
    pattern_cb_.Reset(); pattern_ps_.Reset();
    cursor_bg_srv_.Reset(); cursor_bg_tex_.Reset();
    cursor_shape_srv_.Reset(); cursor_shape_tex_.Reset();
    desktop_rtv_.Reset(); desktop_srv_.Reset(); desktop_tex_.Reset();
    clean_tex_.Reset();
    ctx4_.Reset(); device5_.Reset();
    ctx_.Reset(); device_.Reset();
    has_clean_frame_ = false;
    fence_value_ = 0;
    cursor_visible_ = false;
    cursor_raw_.clear();
    cursor_bg_cap_w_ = 0;
    cursor_bg_cap_h_ = 0;
    yuv_w_ = 0;
    yuv_h_ = 0;
}

bool DesktopCapture::init(const DisplayInfo &display,
                          bool enable_shared_interop,
                          bool draw_cursor,
                          bool capture_hdr_fp16,
                          std::string &error_out) {
    shutdown();
    ensure_thread_per_monitor_dpi();
    draw_cursor_ = draw_cursor;
    is_fp16_ = false;
    tex_format_ = DXGI_FORMAT_B8G8R8A8_UNORM;

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        error_out = hr_str("CreateDXGIFactory1 failed", hr);
        return false;
    }

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;

    // Resolve output by GDI DeviceName first (immune to adapter/output index shifts during setup).
    if (!display.output_name.empty()) {
        for (UINT a = 0;; a++) {
            ComPtr<IDXGIAdapter1> cand_adapter;
            if (factory->EnumAdapters1(a, &cand_adapter) == DXGI_ERROR_NOT_FOUND) break;
            for (UINT o = 0;; o++) {
                ComPtr<IDXGIOutput> cand_out;
                if (cand_adapter->EnumOutputs(o, &cand_out) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_OUTPUT_DESC od{};
                if (SUCCEEDED(cand_out->GetDesc(&od)) &&
                    _wcsicmp(od.DeviceName, display.output_name.c_str()) == 0) {
                    adapter = cand_adapter;
                    output = cand_out;
                    break;
                }
            }
            if (output) break;
        }
    }

    if (!adapter || !output) {
        hr = factory->EnumAdapters1(display.adapter_index, &adapter);
        if (FAILED(hr)) {
            error_out = hr_str("EnumAdapters1 failed", hr);
            return false;
        }
        hr = adapter->EnumOutputs(display.output_index, &output);
        if (FAILED(hr)) {
            error_out = hr_str("EnumOutputs failed", hr);
            return false;
        }
    }

    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    adapter_luid_ = ad.AdapterLuid;

    ComPtr<IDXGIOutput1> output1;
    hr = output.As(&output1);
    if (FAILED(hr)) {
        error_out = hr_str("IDXGIOutput1 unavailable", hr);
        return false;
    }

    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };
    D3D_FEATURE_LEVEL achieved = D3D_FEATURE_LEVEL_11_0;
    hr = D3D11CreateDevice(
        adapter.Get(),
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels,
        static_cast<UINT>(std::size(levels)),
        D3D11_SDK_VERSION,
        &device_,
        &achieved,
        &ctx_);
    if (FAILED(hr)) {
        error_out = hr_str("D3D11CreateDevice failed", hr);
        return false;
    }

    device_.As(&device5_);
    ctx_.As(&ctx4_);

    hr = create_duplication_for_output(device_.Get(), output.Get(), output1.Get(), capture_hdr_fp16, duplication_);
    if (FAILED(hr)) {
        error_out = hr_str("DuplicateOutput failed (ensure running on active interactive desktop, not lock screen/UAC)", hr);
        return false;
    }

    DXGI_OUTDUPL_DESC dupl_desc{};
    duplication_->GetDesc(&dupl_desc);
    is_fp16_ = (dupl_desc.ModeDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
    tex_format_ = is_fp16_ ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
    src_w_ = static_cast<int>(dupl_desc.ModeDesc.Width);
    src_h_ = static_cast<int>(dupl_desc.ModeDesc.Height);
    if (src_w_ <= 0 || src_h_ <= 0) {
        src_w_ = display.width;
        src_h_ = display.height;
    }

    // Clean copy of acquired desktop (always non-shared).
    D3D11_TEXTURE2D_DESC clean_desc{};
    clean_desc.Width = static_cast<UINT>(src_w_);
    clean_desc.Height = static_cast<UINT>(src_h_);
    clean_desc.MipLevels = 1;
    clean_desc.ArraySize = 1;
    clean_desc.Format = tex_format_;
    clean_desc.SampleDesc.Count = 1;
    clean_desc.Usage = D3D11_USAGE_DEFAULT;
    clean_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    hr = device_->CreateTexture2D(&clean_desc, nullptr, &clean_tex_);
    if (FAILED(hr)) {
        error_out = hr_str("CreateTexture2D (clean_tex) failed", hr);
        return false;
    }

    // Composite desktop texture (optionally shared NT handle for zero-copy Vulkan import).
    D3D11_TEXTURE2D_DESC desk_desc = clean_desc;
    desk_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (enable_shared_interop && device5_ && ctx4_) {
        desk_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        hr = device_->CreateTexture2D(&desk_desc, nullptr, &desktop_tex_);
        if (SUCCEEDED(hr)) {
            ComPtr<IDXGIResource1> res1;
            if (SUCCEEDED(desktop_tex_.As(&res1))) {
                hr = res1->CreateSharedHandle(
                    nullptr,
                    DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                    nullptr,
                    &shared_tex_handle_);
            }
            if (SUCCEEDED(hr) && shared_tex_handle_) {
                hr = device5_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_));
                if (SUCCEEDED(hr)) {
                    hr = fence_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &shared_fence_handle_);
                }
            }
            if (!shared_tex_handle_ || !shared_fence_handle_) {
                if (shared_tex_handle_) { CloseHandle(shared_tex_handle_); shared_tex_handle_ = nullptr; }
                if (shared_fence_handle_) { CloseHandle(shared_fence_handle_); shared_fence_handle_ = nullptr; }
                fence_.Reset();
                desktop_tex_.Reset();
            }
        }
    }

    if (!desktop_tex_) {
        desk_desc.MiscFlags = 0;
        hr = device_->CreateTexture2D(&desk_desc, nullptr, &desktop_tex_);
        if (FAILED(hr)) {
            error_out = hr_str("CreateTexture2D (desktop_tex) failed", hr);
            return false;
        }
    }

    hr = device_->CreateShaderResourceView(desktop_tex_.Get(), nullptr, &desktop_srv_);
    if (FAILED(hr)) {
        error_out = hr_str("CreateShaderResourceView (desktop) failed", hr);
        return false;
    }
    hr = device_->CreateRenderTargetView(desktop_tex_.Get(), nullptr, &desktop_rtv_);
    if (FAILED(hr)) {
        error_out = hr_str("CreateRenderTargetView (desktop) failed", hr);
        return false;
    }

    if (draw_cursor_) {
        if (!init_cursor_pipeline(error_out)) {
            // Non-fatal: continue without software cursor compositing.
            draw_cursor_ = false;
        }
    }

    return true;
}

bool DesktopCapture::init_test_pattern(const DisplayInfo &display,
                                       int width,
                                       int height,
                                       bool enable_shared_interop,
                                       bool hdr_pattern,
                                       std::string &error_out) {
    return init_test_pattern_on_adapter(
        display.adapter_luid, width, height, enable_shared_interop, hdr_pattern, error_out);
}

bool DesktopCapture::init_test_pattern_on_adapter(LUID target_luid,
                                                  int width,
                                                  int height,
                                                  bool enable_shared_interop,
                                                  bool hdr_pattern,
                                                  std::string &error_out) {
    shutdown();
    draw_cursor_ = false;
    src_w_ = width;
    src_h_ = height;
    is_fp16_ = hdr_pattern;
    tex_format_ = hdr_pattern ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) { error_out = hr_str("CreateDXGIFactory1 failed", hr); return false; }

    ComPtr<IDXGIAdapter1> adapter;
    const bool has_luid = (target_luid.LowPart != 0 || target_luid.HighPart != 0);
    if (has_luid) {
        ComPtr<IDXGIFactory4> factory4;
        if (SUCCEEDED(factory.As(&factory4))) {
            factory4->EnumAdapterByLuid(target_luid, IID_PPV_ARGS(&adapter));
        }
        if (!adapter) {
            for (UINT i = 0;; i++) {
                ComPtr<IDXGIAdapter1> cand;
                if (factory->EnumAdapters1(i, &cand) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(cand->GetDesc1(&desc)) &&
                    desc.AdapterLuid.LowPart == target_luid.LowPart &&
                    desc.AdapterLuid.HighPart == target_luid.HighPart) {
                    adapter = cand;
                    break;
                }
            }
        }
    }
    if (!adapter) {
        for (UINT i = 0;; i++) {
            ComPtr<IDXGIAdapter1> cand;
            if (factory->EnumAdapters1(i, &cand) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(cand->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                adapter = cand;
                break;
            }
        }
    }
    if (!adapter) {
        hr = factory->EnumAdapters1(0, &adapter);
        if (FAILED(hr)) { error_out = hr_str("EnumAdapters1 failed", hr); return false; }
    }

    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    adapter_luid_ = ad.AdapterLuid;

    static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL achieved = D3D_FEATURE_LEVEL_11_0;
    hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, static_cast<UINT>(std::size(levels)),
                           D3D11_SDK_VERSION, &device_, &achieved, &ctx_);
    if (FAILED(hr)) { error_out = hr_str("D3D11CreateDevice failed", hr); return false; }

    device_.As(&device5_);
    ctx_.As(&ctx4_);

    D3D11_TEXTURE2D_DESC desk_desc{};
    desk_desc.Width = static_cast<UINT>(src_w_);
    desk_desc.Height = static_cast<UINT>(src_h_);
    desk_desc.MipLevels = 1;
    desk_desc.ArraySize = 1;
    desk_desc.Format = tex_format_;
    desk_desc.SampleDesc.Count = 1;
    desk_desc.Usage = D3D11_USAGE_DEFAULT;
    desk_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    if (enable_shared_interop && device5_ && ctx4_) {
        desk_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        hr = device_->CreateTexture2D(&desk_desc, nullptr, &desktop_tex_);
        if (SUCCEEDED(hr)) {
            ComPtr<IDXGIResource1> res1;
            if (SUCCEEDED(desktop_tex_.As(&res1))) {
                hr = res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                              nullptr, &shared_tex_handle_);
            }
            if (SUCCEEDED(hr) && shared_tex_handle_) {
                hr = device5_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_));
                if (SUCCEEDED(hr)) {
                    hr = fence_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &shared_fence_handle_);
                }
            }
            if (!shared_tex_handle_ || !shared_fence_handle_) {
                if (shared_tex_handle_) { CloseHandle(shared_tex_handle_); shared_tex_handle_ = nullptr; }
                if (shared_fence_handle_) { CloseHandle(shared_fence_handle_); shared_fence_handle_ = nullptr; }
                fence_.Reset();
                desktop_tex_.Reset();
            }
        }
    }

    if (!desktop_tex_) {
        desk_desc.MiscFlags = 0;
        hr = device_->CreateTexture2D(&desk_desc, nullptr, &desktop_tex_);
        if (FAILED(hr)) { error_out = hr_str("CreateTexture2D (pattern desktop_tex) failed", hr); return false; }
    }

    hr = device_->CreateShaderResourceView(desktop_tex_.Get(), nullptr, &desktop_srv_);
    if (FAILED(hr)) { error_out = hr_str("CreateShaderResourceView failed", hr); return false; }
    hr = device_->CreateRenderTargetView(desktop_tex_.Get(), nullptr, &desktop_rtv_);
    if (FAILED(hr)) { error_out = hr_str("CreateRenderTargetView failed", hr); return false; }

    ComPtr<ID3DBlob> vs_blob, ps_blob;
    if (!compile_shader(kCursorVS, "vs_5_0", vs_blob, error_out)) return false;
    if (!compile_shader(kPatternPS, "ps_5_0", ps_blob, error_out)) return false;

    hr = device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &cursor_vs_);
    if (FAILED(hr)) { error_out = hr_str("CreateVertexShader failed", hr); return false; }
    hr = device_->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &pattern_ps_);
    if (FAILED(hr)) { error_out = hr_str("CreatePixelShader (pattern) failed", hr); return false; }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(PatternCB);
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = device_->CreateBuffer(&cbd, nullptr, &pattern_cb_);
    if (FAILED(hr)) { error_out = hr_str("CreateBuffer (pattern_cb) failed", hr); return false; }

    has_clean_frame_ = true;
    return true;
}

void DesktopCapture::render_test_pattern(uint64_t frame_index) {
    if (!pattern_ps_ || !cursor_vs_ || !desktop_rtv_) return;
    PatternCB cb{};
    cb.width = static_cast<uint32_t>(src_w_);
    cb.height = static_cast<uint32_t>(src_h_);
    cb.frame_idx = static_cast<uint32_t>(frame_index);
    cb.is_hdr = is_fp16_ ? 1u : 0u;
    ctx_->UpdateSubresource(pattern_cb_.Get(), 0, nullptr, &cb, 0, 0);

    D3D11_VIEWPORT vp{};
    vp.Width = static_cast<float>(src_w_);
    vp.Height = static_cast<float>(src_h_);
    vp.MaxDepth = 1.0f;

    ID3D11RenderTargetView *rtv = desktop_rtv_.Get();
    ID3D11Buffer *cbs[1] = { pattern_cb_.Get() };
    ctx_->IASetInputLayout(nullptr);
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx_->VSSetShader(cursor_vs_.Get(), nullptr, 0);
    ctx_->PSSetShader(pattern_ps_.Get(), nullptr, 0);
    ctx_->PSSetConstantBuffers(0, 1, cbs);
    ctx_->RSSetViewports(1, &vp);
    ctx_->OMSetRenderTargets(1, &rtv, nullptr);
    ctx_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    ctx_->Draw(3, 0);

    ID3D11RenderTargetView *null_rtv = nullptr;
    ctx_->OMSetRenderTargets(1, &null_rtv, nullptr);
}

bool DesktopCapture::init_cursor_pipeline(std::string &error_out) {
    ComPtr<ID3DBlob> vs_blob, ps_blob;
    if (!compile_shader(kCursorVS, "vs_5_0", vs_blob, error_out)) return false;
    if (!compile_shader(kCursorPS, "ps_5_0", ps_blob, error_out)) return false;

    HRESULT hr = device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &cursor_vs_);
    if (FAILED(hr)) { error_out = hr_str("CreateVertexShader failed", hr); return false; }

    hr = device_->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &cursor_ps_);
    if (FAILED(hr)) { error_out = hr_str("CreatePixelShader failed", hr); return false; }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(CursorCB);
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = device_->CreateBuffer(&cbd, nullptr, &cursor_cb_);
    if (FAILED(hr)) { error_out = hr_str("CreateBuffer (cursor_cb) failed", hr); return false; }

    return true;
}

void DesktopCapture::update_cursor_texture(const DXGI_OUTDUPL_POINTER_SHAPE_INFO &info,
                                           const std::vector<uint8_t> &raw) {
    cursor_type_ = info.Type;
    cursor_w_ = static_cast<int>(info.Width);
    cursor_h_ = (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME)
                    ? static_cast<int>(info.Height / 2)
                    : static_cast<int>(info.Height);
    if (cursor_w_ <= 0 || cursor_h_ <= 0) {
        cursor_shape_srv_.Reset();
        cursor_shape_tex_.Reset();
        return;
    }

    std::vector<uint8_t> rgba(static_cast<size_t>(cursor_w_) * cursor_h_ * 4, 0);
    if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        const uint32_t pitch = info.Pitch;
        const size_t xor_base = static_cast<size_t>(cursor_h_) * pitch;
        for (int y = 0; y < cursor_h_; y++) {
            for (int x = 0; x < cursor_w_; x++) {
                const size_t byte_idx = static_cast<size_t>(y) * pitch + (x >> 3);
                const uint8_t mask = static_cast<uint8_t>(0x80u >> (x & 7));
                uint8_t and_bit = (byte_idx < raw.size() && (raw[byte_idx] & mask)) ? 255 : 0;
                uint8_t xor_bit = (xor_base + byte_idx < raw.size() && (raw[xor_base + byte_idx] & mask)) ? 255 : 0;
                size_t dst = (static_cast<size_t>(y) * cursor_w_ + x) * 4;
                rgba[dst + 0] = and_bit; // R: AND mask
                rgba[dst + 1] = xor_bit; // G: XOR mask
                rgba[dst + 2] = 0;
                rgba[dst + 3] = 255;
            }
        }
    } else {
        // COLOR or MASKED_COLOR: source is BGRA8; upload as B8G8R8A8_UNORM directly.
        const uint32_t pitch = info.Pitch;
        for (int y = 0; y < cursor_h_; y++) {
            const size_t src_off = static_cast<size_t>(y) * pitch;
            const size_t copy_bytes = static_cast<size_t>(cursor_w_) * 4;
            if (src_off + copy_bytes <= raw.size()) {
                std::memcpy(rgba.data() + static_cast<size_t>(y) * copy_bytes, raw.data() + src_off, copy_bytes);
            }
        }
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(cursor_w_);
    td.Height = static_cast<UINT>(cursor_h_);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME)
                    ? DXGI_FORMAT_R8G8B8A8_UNORM
                    : DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init_data{};
    init_data.pSysMem = rgba.data();
    init_data.SysMemPitch = static_cast<UINT>(cursor_w_ * 4);

    cursor_shape_srv_.Reset();
    cursor_shape_tex_.Reset();
    if (SUCCEEDED(device_->CreateTexture2D(&td, &init_data, &cursor_shape_tex_))) {
        device_->CreateShaderResourceView(cursor_shape_tex_.Get(), nullptr, &cursor_shape_srv_);
    }
}

void DesktopCapture::render_composite_frame() {
    ctx_->CopyResource(desktop_tex_.Get(), clean_tex_.Get());

    if (!draw_cursor_ || !cursor_visible_ || !cursor_shape_srv_ || !cursor_vs_ || !cursor_ps_) {
        return;
    }

    int left = std::max(0, cursor_x_);
    int top = std::max(0, cursor_y_);
    int right = std::min(src_w_, cursor_x_ + cursor_w_);
    int bottom = std::min(src_h_, cursor_y_ + cursor_h_);
    int w = right - left;
    int h = bottom - top;
    if (w <= 0 || h <= 0) return;

    if (w > cursor_bg_cap_w_ || h > cursor_bg_cap_h_) {
        cursor_bg_cap_w_ = std::max(w, std::max(64, cursor_bg_cap_w_));
        cursor_bg_cap_h_ = std::max(h, std::max(64, cursor_bg_cap_h_));
        D3D11_TEXTURE2D_DESC bd{};
        bd.Width = static_cast<UINT>(cursor_bg_cap_w_);
        bd.Height = static_cast<UINT>(cursor_bg_cap_h_);
        bd.MipLevels = 1;
        bd.ArraySize = 1;
        bd.Format = tex_format_;
        bd.SampleDesc.Count = 1;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        cursor_bg_srv_.Reset();
        cursor_bg_tex_.Reset();
        if (FAILED(device_->CreateTexture2D(&bd, nullptr, &cursor_bg_tex_)) ||
            FAILED(device_->CreateShaderResourceView(cursor_bg_tex_.Get(), nullptr, &cursor_bg_srv_))) {
            return;
        }
    }

    D3D11_BOX box{};
    box.left = static_cast<UINT>(left);
    box.top = static_cast<UINT>(top);
    box.front = 0;
    box.right = static_cast<UINT>(right);
    box.bottom = static_cast<UINT>(bottom);
    box.back = 1;
    ctx_->CopySubresourceRegion(cursor_bg_tex_.Get(), 0, 0, 0, 0, desktop_tex_.Get(), 0, &box);

    CursorCB cb{};
    cb.clip_left = left;
    cb.clip_top = top;
    cb.shape_off_x = left - cursor_x_;
    cb.shape_off_y = top - cursor_y_;
    cb.cursor_type = cursor_type_;
    cb.is_fp16 = is_fp16_ ? 1u : 0u;
    cb.sdr_white_scale = 2.5f;
    ctx_->UpdateSubresource(cursor_cb_.Get(), 0, nullptr, &cb, 0, 0);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = static_cast<float>(left);
    vp.TopLeftY = static_cast<float>(top);
    vp.Width = static_cast<float>(w);
    vp.Height = static_cast<float>(h);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;

    ID3D11RenderTargetView *rtv = desktop_rtv_.Get();
    ID3D11ShaderResourceView *srvs[2] = { cursor_bg_srv_.Get(), cursor_shape_srv_.Get() };
    ID3D11Buffer *cbs[1] = { cursor_cb_.Get() };

    ctx_->IASetInputLayout(nullptr);
    ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx_->VSSetShader(cursor_vs_.Get(), nullptr, 0);
    ctx_->PSSetShader(cursor_ps_.Get(), nullptr, 0);
    ctx_->PSSetConstantBuffers(0, 1, cbs);
    ctx_->PSSetShaderResources(0, 2, srvs);
    ctx_->RSSetViewports(1, &vp);
    ctx_->OMSetRenderTargets(1, &rtv, nullptr);
    ctx_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    ctx_->Draw(3, 0);

    // Unbind so desktop_tex_ can later be read as SRV without D3D11 hazard warnings.
    ID3D11RenderTargetView *null_rtv = nullptr;
    ID3D11ShaderResourceView *null_srvs[2] = { nullptr, nullptr };
    ctx_->OMSetRenderTargets(1, &null_rtv, nullptr);
    ctx_->PSSetShaderResources(0, 2, null_srvs);
}

CaptureStatus DesktopCapture::acquire(uint32_t timeout_ms, bool force_redraw, std::string &error_out) {
    if (!duplication_) {
        error_out = "DesktopCapture not initialized";
        return CaptureStatus::Error;
    }

    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> res;
    HRESULT hr = duplication_->AcquireNextFrame(timeout_ms, &info, &res);

    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        if (force_redraw && has_clean_frame_) {
            render_composite_frame();
            return CaptureStatus::FrameReady;
        }
        return CaptureStatus::NoChange;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST ||
        hr == DXGI_ERROR_DEVICE_RESET ||
        hr == DXGI_ERROR_DEVICE_REMOVED ||
        hr == DXGI_ERROR_SESSION_DISCONNECTED ||
        hr == E_ACCESSDENIED ||
        hr == DXGI_ERROR_INVALID_CALL) {
        error_out = hr_str("DXGI duplication access lost", hr);
        return CaptureStatus::AccessLost;
    }
    if (FAILED(hr)) {
        error_out = hr_str("AcquireNextFrame failed", hr);
        return CaptureStatus::Error;
    }

    bool desktop_changed = (info.AccumulatedFrames > 0) || (info.LastPresentTime.QuadPart != 0) || !has_clean_frame_;
    bool cursor_changed = (info.LastMouseUpdateTime.QuadPart != 0);

    if (desktop_changed && res) {
        ComPtr<ID3D11Texture2D> acquired_tex;
        if (SUCCEEDED(res.As(&acquired_tex))) {
            D3D11_TEXTURE2D_DESC ad{};
            acquired_tex->GetDesc(&ad);
            if (static_cast<int>(ad.Width) != src_w_ || static_cast<int>(ad.Height) != src_h_) {
                duplication_->ReleaseFrame();
                error_out = "Desktop resolution changed";
                return CaptureStatus::AccessLost;
            }
            ctx_->CopyResource(clean_tex_.Get(), acquired_tex.Get());
            has_clean_frame_ = true;
        }
    }

    if (draw_cursor_ && cursor_changed) {
        cursor_visible_ = (info.PointerPosition.Visible != FALSE);
        cursor_x_ = info.PointerPosition.Position.x;
        cursor_y_ = info.PointerPosition.Position.y;
        if (info.PointerShapeBufferSize > 0) {
            cursor_raw_.resize(info.PointerShapeBufferSize);
            UINT req_size = 0;
            DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info{};
            HRESULT shr = duplication_->GetFramePointerShape(
                info.PointerShapeBufferSize, cursor_raw_.data(), &req_size, &shape_info);
            if (SUCCEEDED(shr)) {
                update_cursor_texture(shape_info, cursor_raw_);
            }
        }
    }

    duplication_->ReleaseFrame();

    if (!has_clean_frame_) return CaptureStatus::NoChange;
    if (!desktop_changed && !cursor_changed && !force_redraw) return CaptureStatus::NoChange;

    render_composite_frame();
    return CaptureStatus::FrameReady;
}

bool DesktopCapture::reacquire_duplication(const DisplayInfo &display,
                                           bool capture_hdr_fp16,
                                           bool &mode_changed_out,
                                           std::string &error_out) {
    mode_changed_out = false;
    duplication_.Reset();
    ensure_thread_per_monitor_dpi();

    if (!device_) {
        mode_changed_out = true;
        error_out = "D3D11 device unavailable";
        return true;
    }
    if (device_->GetDeviceRemovedReason() != S_OK) {
        mode_changed_out = true;
        error_out = "D3D11 device reset/removed";
        return true;
    }

    if (is_secure_desktop_active()) {
        error_out = "Secure desktop active (UAC/Lock screen)";
        return false;
    }

    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        error_out = hr_str("CreateDXGIFactory1 failed", hr);
        return false;
    }

    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIFactory4> factory4;
    if (SUCCEEDED(factory.As(&factory4))) {
        factory4->EnumAdapterByLuid(adapter_luid_, IID_PPV_ARGS(&adapter));
    }
    if (!adapter) {
        for (UINT i = 0;; i++) {
            ComPtr<IDXGIAdapter1> cand;
            if (factory->EnumAdapters1(i, &cand) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(cand->GetDesc1(&desc)) &&
                desc.AdapterLuid.LowPart == adapter_luid_.LowPart &&
                desc.AdapterLuid.HighPart == adapter_luid_.HighPart) {
                adapter = cand;
                break;
            }
        }
    }
    if (!adapter) {
        error_out = "DXGI adapter temporarily unavailable";
        return false;
    }

    ComPtr<IDXGIOutput> output;
    if (!display.output_name.empty()) {
        for (UINT j = 0;; j++) {
            ComPtr<IDXGIOutput> cand;
            if (adapter->EnumOutputs(j, &cand) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_OUTPUT_DESC od{};
            if (SUCCEEDED(cand->GetDesc(&od)) &&
                _wcsicmp(od.DeviceName, display.output_name.c_str()) == 0) {
                output = cand;
                break;
            }
        }
    }
    if (!output) {
        adapter->EnumOutputs(display.output_index, &output);
    }
    if (!output) {
        error_out = "DXGI output temporarily unavailable";
        return false;
    }

    ComPtr<IDXGIOutput1> output1;
    hr = output.As(&output1);
    if (FAILED(hr)) {
        error_out = hr_str("IDXGIOutput1 unavailable", hr);
        return false;
    }

    hr = create_duplication_for_output(device_.Get(), output.Get(), output1.Get(), capture_hdr_fp16, duplication_);
    if (FAILED(hr)) {
        error_out = hr_str("DuplicateOutput retry failed", hr);
        return false;
    }

    DXGI_OUTDUPL_DESC dupl_desc{};
    duplication_->GetDesc(&dupl_desc);
    const bool new_fp16 = (dupl_desc.ModeDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
    const int new_w = static_cast<int>(dupl_desc.ModeDesc.Width);
    const int new_h = static_cast<int>(dupl_desc.ModeDesc.Height);

    if ((new_w > 0 && new_w != src_w_) || (new_h > 0 && new_h != src_h_) || (new_fp16 != is_fp16_)) {
        duplication_.Reset();
        mode_changed_out = true;
        error_out = "Display mode or color format changed";
        return true;
    }

    // Force the first AcquireNextFrame after recovery to immediately refresh clean_tex_.
    has_clean_frame_ = false;
    return true;
}

uint64_t DesktopCapture::signal_gpu_fence() {
    if (!fence_ || !ctx4_) return 0;
    ++fence_value_;
    if (FAILED(ctx4_->Signal(fence_.Get(), fence_value_))) {
        return 0;
    }
    ctx_->Flush();
    return fence_value_;
}

bool DesktopCapture::init_cpu_yuv_pipeline(int out_w, int out_h, bool chroma444, std::string &error_out) {
    if (yuv_cs_ && yuv_w_ == out_w && yuv_h_ == out_h && yuv_444_ == chroma444) {
        return true;
    }

    if (!yuv_cs_) {
        ComPtr<ID3DBlob> cs_blob;
        if (!compile_shader(kYuvCS, "cs_5_0", cs_blob, error_out)) return false;
        HRESULT hr = device_->CreateComputeShader(cs_blob->GetBufferPointer(), cs_blob->GetBufferSize(), nullptr, &yuv_cs_);
        if (FAILED(hr)) { error_out = hr_str("CreateComputeShader (yuv) failed", hr); return false; }

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        hr = device_->CreateSamplerState(&sd, &linear_sampler_);
        if (FAILED(hr)) { error_out = hr_str("CreateSamplerState failed", hr); return false; }

        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(YuvCB);
        cbd.Usage = D3D11_USAGE_DEFAULT;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        hr = device_->CreateBuffer(&cbd, nullptr, &yuv_cb_);
        if (FAILED(hr)) { error_out = hr_str("CreateBuffer (yuv_cb) failed", hr); return false; }
    }

    auto make_plane = [&](int w, int h,
                          ComPtr<ID3D11Texture2D> &uav_tex,
                          ComPtr<ID3D11UnorderedAccessView> &uav,
                          ComPtr<ID3D11Texture2D> &stage_tex) -> bool {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(w);
        td.Height = static_cast<UINT>(h);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        HRESULT hr = device_->CreateTexture2D(&td, nullptr, &uav_tex);
        if (FAILED(hr)) { error_out = hr_str("CreateTexture2D (yuv uav) failed", hr); return false; }

        hr = device_->CreateUnorderedAccessView(uav_tex.Get(), nullptr, &uav);
        if (FAILED(hr)) { error_out = hr_str("CreateUnorderedAccessView (yuv) failed", hr); return false; }

        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = device_->CreateTexture2D(&td, nullptr, &stage_tex);
        if (FAILED(hr)) { error_out = hr_str("CreateTexture2D (yuv stage) failed", hr); return false; }
        return true;
    };

    const int cw = chroma444 ? out_w : (out_w / 2);
    const int ch = chroma444 ? out_h : (out_h / 2);
    if (!make_plane(out_w, out_h, y_uav_tex_, y_uav_, y_stage_)) return false;
    if (!make_plane(cw, ch, u_uav_tex_, u_uav_, u_stage_)) return false;
    if (!make_plane(cw, ch, v_uav_tex_, v_uav_, v_stage_)) return false;

    yuv_w_ = out_w;
    yuv_h_ = out_h;
    yuv_444_ = chroma444;
    return true;
}

bool DesktopCapture::readback_cpu_yuv(CpuYuvFrame &out, std::string &error_out) {
    if (!yuv_cs_ || yuv_w_ <= 0 || yuv_h_ <= 0) {
        error_out = "CPU YUV pipeline not initialized";
        return false;
    }

    const int cw = yuv_444_ ? yuv_w_ : (yuv_w_ / 2);
    const int ch = yuv_444_ ? yuv_h_ : (yuv_h_ / 2);

    YuvCB cb{};
    cb.out_w = static_cast<uint32_t>(yuv_w_);
    cb.out_h = static_cast<uint32_t>(yuv_h_);
    cb.chroma_w = static_cast<uint32_t>(cw);
    cb.chroma_h = static_cast<uint32_t>(ch);
    cb.is_444 = yuv_444_ ? 1u : 0u;
    ctx_->UpdateSubresource(yuv_cb_.Get(), 0, nullptr, &cb, 0, 0);

    ID3D11ShaderResourceView *srvs[1] = { desktop_srv_.Get() };
    ID3D11SamplerState *samps[1] = { linear_sampler_.Get() };
    ID3D11UnorderedAccessView *uavs[3] = { y_uav_.Get(), u_uav_.Get(), v_uav_.Get() };
    ID3D11Buffer *cbs[1] = { yuv_cb_.Get() };

    ctx_->CSSetShader(yuv_cs_.Get(), nullptr, 0);
    ctx_->CSSetConstantBuffers(0, 1, cbs);
    ctx_->CSSetShaderResources(0, 1, srvs);
    ctx_->CSSetSamplers(0, 1, samps);
    ctx_->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
    ctx_->Dispatch((static_cast<UINT>(yuv_w_) + 15u) / 16u, (static_cast<UINT>(yuv_h_) + 15u) / 16u, 1u);

    ID3D11UnorderedAccessView *null_uavs[3] = { nullptr, nullptr, nullptr };
    ID3D11ShaderResourceView *null_srvs[1] = { nullptr };
    ctx_->CSSetUnorderedAccessViews(0, 3, null_uavs, nullptr);
    ctx_->CSSetShaderResources(0, 1, null_srvs);

    ctx_->CopyResource(y_stage_.Get(), y_uav_tex_.Get());
    ctx_->CopyResource(u_stage_.Get(), u_uav_tex_.Get());
    ctx_->CopyResource(v_stage_.Get(), v_uav_tex_.Get());

    auto copy_plane = [&](ID3D11Texture2D *stage, int w, int h, std::vector<uint8_t> &dst) -> bool {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr = ctx_->Map(stage, 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr)) {
            error_out = hr_str("Map staging plane failed", hr);
            return false;
        }
        dst.resize(static_cast<size_t>(w) * h);
        const uint8_t *src_ptr = static_cast<const uint8_t *>(mapped.pData);
        for (int row = 0; row < h; row++) {
            std::memcpy(dst.data() + static_cast<size_t>(row) * w,
                        src_ptr + static_cast<size_t>(row) * mapped.RowPitch,
                        static_cast<size_t>(w));
        }
        ctx_->Unmap(stage, 0);
        return true;
    };

    out.width = yuv_w_;
    out.height = yuv_h_;
    out.chroma444 = yuv_444_;
    out.y_stride = static_cast<size_t>(yuv_w_);
    out.c_stride = static_cast<size_t>(cw);

    if (!copy_plane(y_stage_.Get(), yuv_w_, yuv_h_, out.y)) return false;
    if (!copy_plane(u_stage_.Get(), cw, ch, out.cb)) return false;
    if (!copy_plane(v_stage_.Get(), cw, ch, out.cr)) return false;
    return true;
}

} // namespace usbdisplay
