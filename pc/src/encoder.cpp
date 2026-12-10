#include "encoder.hpp"
#include "capture.hpp"
#include "pwd1.hpp"

#include <algorithm>
#include <cstring>

namespace usbdisplay {

namespace {

std::string pw_err(const char *op, pyrowave_result res) {
    return std::string(op) + " (pyrowave_result " + std::to_string(static_cast<int>(res)) + ")";
}

HANDLE dup_handle(HANDLE h) {
    if (!h) return nullptr;
    HANDLE dup = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        return nullptr;
    }
    return dup;
}

} // namespace

PyroEncoder::~PyroEncoder() {
    shutdown();
}

void PyroEncoder::shutdown() {
    if (encoder_) {
        pyrowave_encoder_destroy(encoder_);
        encoder_ = nullptr;
    }
    if (shared_image_) {
        pyrowave_image_destroy(shared_image_);
        shared_image_ = nullptr;
    }
    if (shared_sync_) {
        pyrowave_sync_object_destroy(shared_sync_);
        shared_sync_ = nullptr;
    }
    if (device_) {
        pyrowave_device_destroy(device_);
        device_ = nullptr;
    }
    gpu_interop_ = false;
}

bool PyroEncoder::init(LUID adapter_luid,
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
                       std::string &error_out) {
    shutdown();
    src_w_ = src_width;
    src_h_ = src_height;
    out_w_ = out_width;
    out_h_ = out_height;
    chroma444_ = chroma444;
    hdr_output_ = hdr_output;
    input_fp16_ = input_fp16;
    force_linear_ = force_linear_scale;

    pyrowave_luid pw_luid{};
    static_assert(sizeof(LUID) == VK_LUID_SIZE, "LUID size mismatch");
    std::memcpy(pw_luid.luid, &adapter_luid, VK_LUID_SIZE);

    bool matched_luid = true;
    pyrowave_result res = pyrowave_create_device_by_compat(
        0, 0, nullptr, nullptr, &pw_luid, VK_QUEUE_GLOBAL_PRIORITY_MEDIUM, &device_);
    if (res != PYROWAVE_SUCCESS) {
        matched_luid = false;
        res = pyrowave_create_default_device(&device_);
        if (res != PYROWAVE_SUCCESS) {
            error_out = pw_err("pyrowave_create_default_device failed (check Vulkan 1.3 driver)", res);
            return false;
        }
    }

    pyrowave_encoder_create_info eci{};
    eci.device = device_;
    eci.width = out_w_;
    eci.height = out_h_;
    eci.chroma = chroma444_ ? PYROWAVE_CHROMA_SUBSAMPLING_444 : PYROWAVE_CHROMA_SUBSAMPLING_420;
    res = pyrowave_encoder_create(&eci, &encoder_);
    if (res != PYROWAVE_SUCCESS) {
        error_out = pw_err("pyrowave_encoder_create failed", res);
        shutdown();
        return false;
    }

    // Try attaching zero-copy D3D11->Vulkan external memory + timeline fence interop
    // ONLY when Vulkan device matches the D3D11 capture adapter LUID (never cross-GPU).
    if (matched_luid && shared_tex_handle && shared_fence_handle && pyrowave_device_confirm_interop_support(device_)) {
        HANDLE tex_dup = dup_handle(shared_tex_handle);
        HANDLE fence_dup = dup_handle(shared_fence_handle);
        if (tex_dup && fence_dup) {
            VkImageCreateInfo vk_img{};
            vk_img.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            vk_img.imageType = VK_IMAGE_TYPE_2D;
            vk_img.format = input_fp16_ ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_B8G8R8A8_UNORM;
            vk_img.extent = { static_cast<uint32_t>(src_w_), static_cast<uint32_t>(src_h_), 1u };
            vk_img.mipLevels = 1;
            vk_img.arrayLayers = 1;
            vk_img.samples = VK_SAMPLE_COUNT_1_BIT;
            vk_img.tiling = VK_IMAGE_TILING_OPTIMAL;
            vk_img.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
            vk_img.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            vk_img.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

            pyrowave_image_create_info ici{};
            ici.device = device_;
            ici.external_handle = reinterpret_cast<pyrowave_os_handle>(tex_dup);
            ici.handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
            ici.image_create_info = &vk_img;

            pyrowave_result r_img = pyrowave_image_create(&ici, &shared_image_);
            if (r_img == PYROWAVE_SUCCESS) {
                r_img = pyrowave_image_get_image_view(
                    shared_image_, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_USAGE_SAMPLED_BIT, &shared_view_);
            } else {
                CloseHandle(tex_dup);
            }

            pyrowave_sync_object_create_info sci{};
            sci.device = device_;
            sci.external_handle = reinterpret_cast<pyrowave_os_handle>(fence_dup);
            sci.handle_type = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
            sci.semaphore_type = VK_SEMAPHORE_TYPE_TIMELINE;
            sci.import_flags = 0;

            pyrowave_result r_sync = PYROWAVE_ERROR_GENERIC;
            if (r_img == PYROWAVE_SUCCESS) {
                r_sync = pyrowave_sync_object_create(&sci, &shared_sync_);
            }
            if (r_sync != PYROWAVE_SUCCESS) {
                CloseHandle(fence_dup);
            }

            if (r_img == PYROWAVE_SUCCESS && r_sync == PYROWAVE_SUCCESS) {
                gpu_interop_ = true;
            } else {
                if (shared_image_) { pyrowave_image_destroy(shared_image_); shared_image_ = nullptr; }
                if (shared_sync_) { pyrowave_sync_object_destroy(shared_sync_); shared_sync_ = nullptr; }
            }
        } else {
            if (tex_dup) CloseHandle(tex_dup);
            if (fence_dup) CloseHandle(fence_dup);
        }
    }

    return true;
}

bool PyroEncoder::packetize(size_t max_bitstream_bytes, EncodedFrame &out, std::string &error_out) {
    size_t num_packets = 0;
    pyrowave_result res = pyrowave_encoder_compute_num_packets(encoder_, PWD1_PACKET_BOUNDARY, &num_packets);
    if (res != PYROWAVE_SUCCESS) {
        error_out = pw_err("pyrowave_encoder_compute_num_packets failed", res);
        return false;
    }
    if (num_packets == 0) {
        error_out = "PyroWave computed 0 packets";
        return false;
    }

    packets_.resize(num_packets);
    const size_t min_buf = std::max(num_packets * PWD1_PACKET_BOUNDARY, max_bitstream_bytes + 65536);
    if (bitstream_.size() < min_buf) {
        bitstream_.resize(min_buf);
    }

    size_t out_packets = 0;
    res = pyrowave_encoder_packetize(
        encoder_, packets_.data(), PWD1_PACKET_BOUNDARY, &out_packets, bitstream_.data(), bitstream_.size());
    if (res != PYROWAVE_SUCCESS) {
        error_out = pw_err("pyrowave_encoder_packetize failed", res);
        return false;
    }

    out.packets = packets_.data();
    out.num_packets = out_packets;
    out.bitstream = bitstream_.data();
    out.bitstream_size = bitstream_.size();
    return true;
}

bool PyroEncoder::encode_gpu(uint64_t fence_wait_value,
                             size_t max_bitstream_bytes,
                             EncodedFrame &out,
                             std::string &error_out) {
    if (!gpu_interop_ || !shared_image_ || !shared_sync_) {
        error_out = "GPU interop not initialized";
        return false;
    }

    pyrowave_gpu_external_reference ext_ref{};
    ext_ref.image = shared_image_;
    ext_ref.queue_family_index = VK_QUEUE_FAMILY_EXTERNAL;

    pyrowave_gpu_sync_operation acquire{};
    acquire.images = &ext_ref;
    acquire.num_images = 1;
    acquire.sync.semaphore = pyrowave_sync_object_get_semaphore(shared_sync_);
    acquire.sync.value = fence_wait_value;

    pyrowave_gpu_sync_operation release{};
    release.images = &ext_ref;
    release.num_images = 1;
    release.sync.semaphore = VK_NULL_HANDLE;
    release.sync.value = 0;

    pyrowave_scaled_encode_info scale{};
    scale.view = shared_view_;
    if (hdr_output_) {
        scale.input_color_space = input_fp16_ ? VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        scale.output_color_space = VK_COLOR_SPACE_HDR10_ST2084_EXT;
        scale.intermediate_plane_format = VK_FORMAT_R16_UNORM;
        scale.ycbcr_chroma_midpoint = 0.5f;
        scale.ycbcr_range = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
        scale.ycbcr_range_bit_depth = 10;
    } else {
        scale.input_color_space = input_fp16_ ? VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        scale.output_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        scale.intermediate_plane_format = VK_FORMAT_R8_UNORM;
        scale.ycbcr_chroma_midpoint = 128.0f / 255.0f;
        scale.ycbcr_range = VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
        scale.ycbcr_range_bit_depth = 8;
    }
    scale.force_linear_filtering = force_linear_;
    scale.skip_dither = false;
    scale.crop_rect = nullptr;

    pyrowave_rate_control rc{};
    rc.maximum_bitstream_size = max_bitstream_bytes;

    pyrowave_result res = pyrowave_encoder_encode_gpu_scaled(
        encoder_, &acquire, &release, &scale, &rc);
    if (res != PYROWAVE_SUCCESS) {
        error_out = pw_err("pyrowave_encoder_encode_gpu_scaled failed", res);
        return false;
    }

    return packetize(max_bitstream_bytes, out, error_out);
}

bool PyroEncoder::encode_cpu(const CpuYuvFrame &frame,
                             size_t max_bitstream_bytes,
                             EncodedFrame &out,
                             std::string &error_out) {
    pyrowave_cpu_buffer buf{};
    buf.width = frame.width;
    buf.height = frame.height;
    buf.format = frame.chroma444 ? PYROWAVE_CPU_BUFFER_FORMAT_YUV444P : PYROWAVE_CPU_BUFFER_FORMAT_YUV420P;
    buf.data[0] = const_cast<uint8_t *>(frame.y.data());
    buf.data[1] = const_cast<uint8_t *>(frame.cb.data());
    buf.data[2] = const_cast<uint8_t *>(frame.cr.data());
    buf.row_stride_in_bytes[0] = frame.y_stride;
    buf.row_stride_in_bytes[1] = frame.c_stride;
    buf.row_stride_in_bytes[2] = frame.c_stride;
    buf.plane_size_in_bytes[0] = frame.y.size();
    buf.plane_size_in_bytes[1] = frame.cb.size();
    buf.plane_size_in_bytes[2] = frame.cr.size();

    pyrowave_rate_control rc{};
    rc.maximum_bitstream_size = max_bitstream_bytes;

    pyrowave_result res = pyrowave_encoder_encode_cpu(encoder_, &buf, &rc);
    if (res != PYROWAVE_SUCCESS) {
        error_out = pw_err("pyrowave_encoder_encode_cpu failed", res);
        return false;
    }

    return packetize(max_bitstream_bytes, out, error_out);
}

} // namespace usbdisplay
