#pragma once

#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

namespace usbdisplay {

struct DisplayInfo {
    int index = 0;
    uint32_t adapter_index = 0;
    uint32_t output_index = 0;
    std::wstring adapter_name;
    std::wstring output_name;
    int width = 0;
    int height = 0;
    int left = 0;
    int top = 0;
    bool primary = false;
    bool hdr_active = false;
    LUID adapter_luid{};
};

struct GpuAdapterInfo {
    int index = 0;
    uint32_t dxgi_adapter_index = 0;
    std::wstring name;
    LUID luid{};
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint64_t dedicated_vram_bytes = 0;
    uint32_t output_count = 0;
    bool has_primary_display = false;
};

std::vector<DisplayInfo> enumerate_displays();
std::vector<GpuAdapterInfo> enumerate_gpu_adapters();
bool is_secure_desktop_active();

enum class CaptureStatus {
    FrameReady,   // Desktop or cursor changed; desktop texture updated
    NoChange,     // Timeout with no visual change
    AccessLost,   // Mode switch, UAC, desktop switch, or display topology change
    Error         // Unrecoverable error
};

struct CpuYuvFrame {
    int width = 0;
    int height = 0;
    bool chroma444 = true;
    std::vector<uint8_t> y;
    std::vector<uint8_t> cb;
    std::vector<uint8_t> cr;
    size_t y_stride = 0;
    size_t c_stride = 0;
};

class DesktopCapture {
public:
    DesktopCapture() = default;
    ~DesktopCapture();

    DesktopCapture(const DesktopCapture &) = delete;
    DesktopCapture &operator=(const DesktopCapture &) = delete;

    bool init(const DisplayInfo &display,
              bool enable_shared_interop,
              bool draw_cursor,
              bool capture_hdr_fp16,
              std::string &error_out);

    // Initializes D3D11 device + shared texture/fence + GPU test pattern generator
    // (no DXGI desktop duplication needed; exercises the exact same GPU/CPU encode pipeline).
    bool init_test_pattern(const DisplayInfo &display,
                           int width,
                           int height,
                           bool enable_shared_interop,
                           bool hdr_pattern,
                           std::string &error_out);

    // Same as init_test_pattern, targeting any hardware GPU adapter directly by LUID
    // (works even for discrete GPUs with zero attached monitors).
    bool init_test_pattern_on_adapter(LUID adapter_luid,
                                      int width,
                                      int height,
                                      bool enable_shared_interop,
                                      bool hdr_pattern,
                                      std::string &error_out);

    // Renders an animated calibration pattern (color bars, gray ramp, 1px borders, moving bar)
    // onto desktop_tex_.
    void render_test_pattern(uint64_t frame_index);

    void shutdown();

    // Acquires the latest desktop frame (up to timeout_ms).
    // If force_redraw is true and a previous frame exists, re-composites and returns FrameReady immediately.
    CaptureStatus acquire(uint32_t timeout_ms, bool force_redraw, std::string &error_out);

    // Releases the stale IDXGIOutputDuplication and attempts to recreate it in-place on the existing
    // D3D11 device & shared textures (e.g. after full-screen UAC / Secure Desktop dismissal).
    // Returns true if duplication was restored or if a full pipeline rebuild is required (mode_changed_out = true).
    // Returns false if capture is still temporarily blocked (e.g. UAC / lock screen still active).
    bool reacquire_duplication(const DisplayInfo &display,
                               bool capture_hdr_fp16,
                               bool &mode_changed_out,
                               std::string &error_out);

    // Signals the D3D11 shared fence and flushes so Vulkan can safely read desktop_tex_.
    // Returns the fence value Vulkan should wait on (0 if fence unavailable).
    uint64_t signal_gpu_fence();

    // Initializes the D3D11 compute shader + staging pipeline for CPU YUV upload fallback.
    bool init_cpu_yuv_pipeline(int out_w, int out_h, bool chroma444, std::string &error_out);

    // Converts the latest captured desktop_tex_ to planar full-range BT.709 YUV on GPU and reads back.
    bool readback_cpu_yuv(CpuYuvFrame &out, std::string &error_out);

    int source_width() const { return src_w_; }
    int source_height() const { return src_h_; }
    bool is_hdr_fp16() const { return is_fp16_; }
    LUID adapter_luid() const { return adapter_luid_; }
    bool has_shared_interop() const { return shared_tex_handle_ != nullptr && shared_fence_handle_ != nullptr; }
    HANDLE shared_texture_handle() const { return shared_tex_handle_; }
    HANDLE shared_fence_handle() const { return shared_fence_handle_; }
    bool has_frame() const { return has_clean_frame_; }

private:
    bool init_cursor_pipeline(std::string &error_out);
    void update_cursor_texture(const DXGI_OUTDUPL_POINTER_SHAPE_INFO &info, const std::vector<uint8_t> &raw);
    void render_composite_frame();

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx_;
    Microsoft::WRL::ComPtr<ID3D11Device5> device5_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext4> ctx4_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;

    // Clean desktop texture (without cursor) and output texture (with cursor, optionally shared NT handle).
    Microsoft::WRL::ComPtr<ID3D11Texture2D> clean_tex_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> desktop_tex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> desktop_srv_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> desktop_rtv_;

    // Shared interop resources (owned by DesktopCapture, duplicated when handing to Vulkan).
    HANDLE shared_tex_handle_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11Fence> fence_;
    HANDLE shared_fence_handle_ = nullptr;
    uint64_t fence_value_ = 0;

    // Cursor compositing state & shaders.
    bool draw_cursor_ = true;
    bool cursor_visible_ = false;
    int cursor_x_ = 0;
    int cursor_y_ = 0;
    int cursor_w_ = 0;
    int cursor_h_ = 0;
    uint32_t cursor_type_ = 0;
    std::vector<uint8_t> cursor_raw_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cursor_shape_tex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cursor_shape_srv_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> cursor_bg_tex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> cursor_bg_srv_;
    int cursor_bg_cap_w_ = 0;
    int cursor_bg_cap_h_ = 0;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> cursor_vs_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> cursor_ps_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> cursor_cb_;

    // Animated GPU calibration test pattern shader.
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pattern_ps_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> pattern_cb_;

    // CPU fallback BGRA->YUV compute shader + staging textures.
    int yuv_w_ = 0;
    int yuv_h_ = 0;
    bool yuv_444_ = true;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> yuv_cs_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linear_sampler_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> yuv_cb_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> y_uav_tex_, u_uav_tex_, v_uav_tex_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> y_uav_, u_uav_, v_uav_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> y_stage_, u_stage_, v_stage_;

    int src_w_ = 0;
    int src_h_ = 0;
    bool is_fp16_ = false;
    DXGI_FORMAT tex_format_ = DXGI_FORMAT_B8G8R8A8_UNORM;
    LUID adapter_luid_{};
    bool has_clean_frame_ = false;
};

} // namespace usbdisplay
