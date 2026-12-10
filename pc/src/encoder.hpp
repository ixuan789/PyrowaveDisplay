#pragma once

#include <windows.h>

#include <vulkan/vulkan.h>
#include "pyrowave.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace usbdisplay {

struct CpuYuvFrame;

struct EncodedFrame {
    const pyrowave_packet *packets = nullptr;
    size_t num_packets = 0;
    const uint8_t *bitstream = nullptr;
    size_t bitstream_size = 0;
};

class PyroEncoder {
public:
    PyroEncoder() = default;
    ~PyroEncoder();

    PyroEncoder(const PyroEncoder &) = delete;
    PyroEncoder &operator=(const PyroEncoder &) = delete;

    // Initializes Vulkan PyroWave device & encoder.
    // If shared_tex_handle and shared_fence_handle are non-null and interop is supported,
    // attaches zero-copy D3D11->Vulkan GPU interop automatically.
    bool init(LUID adapter_luid,
              int src_width,
              int src_height,
              int out_width,
              int out_height,
              bool chroma444,
              bool hdr_output,
              bool input_fp16,
              bool force_linear_scale,
              HANDLE shared_tex_handle,
              HANDLE shared_fence_handle,
              std::string &error_out);

    void shutdown();

    bool using_gpu_interop() const { return gpu_interop_; }
    int out_width() const { return out_w_; }
    int out_height() const { return out_h_; }
    bool chroma444() const { return chroma444_; }

    // Encodes directly from the imported D3D11 shared texture (zero-copy GPU scaled path).
    bool encode_gpu(uint64_t fence_wait_value,
                    size_t max_bitstream_bytes,
                    EncodedFrame &out,
                    std::string &error_out);

    // Encodes from CPU planar YUV444P/YUV420P buffers (fallback path).
    bool encode_cpu(const CpuYuvFrame &frame,
                    size_t max_bitstream_bytes,
                    EncodedFrame &out,
                    std::string &error_out);

private:
    bool packetize(size_t max_bitstream_bytes, EncodedFrame &out, std::string &error_out);

    pyrowave_device device_ = nullptr;
    pyrowave_encoder encoder_ = nullptr;
    pyrowave_image shared_image_ = nullptr;
    pyrowave_image_view shared_view_{};
    pyrowave_sync_object shared_sync_ = nullptr;

    int src_w_ = 0;
    int src_h_ = 0;
    int out_w_ = 0;
    int out_h_ = 0;
    bool chroma444_ = true;
    bool hdr_output_ = false;
    bool input_fp16_ = false;
    bool force_linear_ = false;
    bool gpu_interop_ = false;

    std::vector<pyrowave_packet> packets_;
    std::vector<uint8_t> bitstream_;
};

} // namespace usbdisplay
