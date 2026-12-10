#define VK_USE_PLATFORM_ANDROID_KHR
#include <android/data_space.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>

// NDK r28's Vulkan headers use the KHR name of this Vulkan 1.4 type.
#ifndef VK_VERSION_1_4
typedef VkQueueGlobalPriorityKHR VkQueueGlobalPriority;
#endif
#include "pyrowave.h"
#include "blit_shaders.h"

#define FRAME_LIMIT (16 * 1024 * 1024)
#define GPU_SLOTS 2
#define BENCH_SLOTS 2
#define MAX_SWAPCHAIN_IMAGES 8
#define MAX_DEV_EXTS 16
#define VK_WAIT_TIMEOUT_NS 2000000000ULL

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "UsbDisplay", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "UsbDisplay", __VA_ARGS__)

static _Atomic int g_default_gamut = 0;
static _Atomic int g_default_gamma = 0;
static _Atomic int g_default_hdr_max_nits = 800;

typedef struct {
    VkPhysicalDeviceFeatures2 feat2;
    VkPhysicalDeviceVulkan11Features feat11;
    VkPhysicalDeviceVulkan12Features feat12;
    VkPhysicalDeviceVulkan13Features feat13;
    VkPhysicalDeviceSubgroupSizeControlFeatures feat_ssc;
    VkPhysicalDevice8BitStorageFeatures feat_8bit;
    VkPhysicalDevice16BitStorageFeatures feat_16bit;
    VkPhysicalDeviceShaderFloat16Int8Features feat_f16i8;
    VkPhysicalDeviceTimelineSemaphoreFeatures feat_tl;
    VkPhysicalDeviceSynchronization2Features feat_sync2;
} VkFeatureChain;

typedef struct {
    VkImage planes[3];
    VkDeviceMemory plane_mem[3];
    VkImageView plane_views[3];
    pyrowave_gpu_buffers gpu_buffers;
    VkDescriptorSet desc_set;
    VkCommandPool cmd_pool;
    VkCommandBuffer cmd;
    VkSemaphore acquire_sem;
    VkSemaphore render_done_sem;
    VkFence fence;
} GpuSlot;

// One receiver thread owns the handle through open, draw and close.
typedef struct {
    ANativeWindow *window;
    int width;
    int height;
    int subsample;
    int hdr;
    int use_gpu_path;
    bool fragment_path;

    // Borrowed Vulkan CreateInfos (must outlive pyrowave_device per pyrowave.h).
    VkApplicationInfo app_info;
    const char *inst_exts[3];
    int has_colorspace_ext;
    VkInstanceCreateInfo inst_ci;
    float queue_prio;
    VkDeviceQueueCreateInfo queue_ci;
    const char *dev_exts[MAX_DEV_EXTS];
    VkFeatureChain features;
    VkDeviceCreateInfo dev_ci;
    pyrowave_device_create_queue_info pw_queue;

    // Owned Vulkan GPU direct presentation objects.
    VkInstance vk_instance;
    VkSurfaceKHR vk_surface;
    VkPhysicalDevice vk_phys;
    VkDevice vk_device;
    VkQueue vk_queue;
    uint32_t queue_family;

    VkFormat swap_format;
    VkColorSpaceKHR swap_color_space;
    int swap_is_hdr10;
    int has_hdr_metadata_ext;
    PFN_vkSetHdrMetadataEXT pfn_set_hdr_metadata;
    _Atomic int color_gamut;
    _Atomic int gamma_mode;
    _Atomic int hdr_max_nits;
    _Atomic int color_recreate;
    _Atomic int hdr_meta_dirty;
    VkFormat plane_format;
    VkExtent2D swap_extent;
    VkSwapchainKHR swapchain;
    uint32_t swap_image_count;
    VkImage swap_images[MAX_SWAPCHAIN_IMAGES];
    VkImageView swap_views[MAX_SWAPCHAIN_IMAGES];
    VkFramebuffer swap_fbs[MAX_SWAPCHAIN_IMAGES];
    int need_swapchain_recreate;
    _Atomic int surface_changed;

    VkSampler sampler;
    VkDescriptorSetLayout desc_layout;
    VkDescriptorPool desc_pool;
    VkPipelineLayout pipe_layout;
    VkRenderPass render_pass;
    VkPipeline pipeline;

    GpuSlot slots[GPU_SLOTS];
    uint32_t slot_idx;

    // PyroWave codec handles.
    pyrowave_device device;
    pyrowave_decoder codec;

    // CPU fallback planes.
    pyrowave_cpu_buffer planes;

    // Reusable input packet staging buffer.
    uint8_t *packet_data;
    size_t packet_capacity;
} Decoder;

static void io_error(JNIEnv *env, const char *message) {
    if ((*env)->ExceptionCheck(env)) return;
    jclass type = (*env)->FindClass(env, "java/io/IOException");
    if (type) (*env)->ThrowNew(env, type, message);
}

static void status_error(JNIEnv *env, const char *operation, int status) {
    char message[180];
    snprintf(message, sizeof(message), "%s (%d)", operation, status);
    io_error(env, message);
}

static int has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) return 1;
    }
    return 0;
}

static void add_dev_ext(const char **exts, uint32_t *n_ext, const char *name) {
    if (*n_ext < MAX_DEV_EXTS) {
        exts[(*n_ext)++] = name;
    }
}

static uint32_t find_memory_type(VkPhysicalDevice phys, uint32_t type_bits, VkMemoryPropertyFlags req) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) {
            return i;
        }
    }
    return UINT32_MAX;
}

static int select_physical_device(
        VkInstance inst, VkSurfaceKHR surface, uint32_t inst_ver,
        VkPhysicalDevice *phys_out, uint32_t *qfam_out, uint32_t *eff_api_out) {
    uint32_t gpu_count = 0;
    vkEnumeratePhysicalDevices(inst, &gpu_count, NULL);
    if (gpu_count == 0) return 0;
    if (gpu_count > 8) gpu_count = 8;
    VkPhysicalDevice gpus[8];
    vkEnumeratePhysicalDevices(inst, &gpu_count, gpus);

    for (uint32_t i = 0; i < gpu_count; i++) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(gpus[i], &props);
        if (props.apiVersion < VK_API_VERSION_1_1) continue;

        uint32_t qcount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qcount, NULL);
        if (qcount > 16) qcount = 16;
        VkQueueFamilyProperties qprops[16];
        vkGetPhysicalDeviceQueueFamilyProperties(gpus[i], &qcount, qprops);

        for (uint32_t q = 0; q < qcount; q++) {
            if ((qprops[q].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) !=
                (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
                continue;
            }
            if (surface != VK_NULL_HANDLE) {
                VkBool32 present_ok = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(gpus[i], q, surface, &present_ok);
                if (!present_ok) continue;
            }
            *phys_out = gpus[i];
            *qfam_out = q;
            *eff_api_out = props.apiVersion < inst_ver ? props.apiVersion : inst_ver;
            return 1;
        }
    }
    return 0;
}

static int build_device_features_and_exts(
        VkPhysicalDevice phys, uint32_t eff_api, bool need_swapchain,
        VkFeatureChain *fc, const char **dev_exts, uint32_t *n_ext_out, int *has_hdr_meta_out) {
    memset(fc, 0, sizeof(*fc));
    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &ext_count, NULL);
    VkExtensionProperties *avail = calloc(ext_count ? ext_count : 1, sizeof(*avail));
    if (!avail) return 0;
    if (ext_count > 0) vkEnumerateDeviceExtensionProperties(phys, NULL, &ext_count, avail);

    uint32_t n_ext = 0;
    if (need_swapchain) {
        if (!has_ext(avail, ext_count, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) {
            free(avail);
            return 0;
        }
        add_dev_ext(dev_exts, &n_ext, VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        if (has_hdr_meta_out) *has_hdr_meta_out = 0;
        if (has_ext(avail, ext_count, VK_EXT_HDR_METADATA_EXTENSION_NAME)) {
            add_dev_ext(dev_exts, &n_ext, VK_EXT_HDR_METADATA_EXTENSION_NAME);
            if (has_hdr_meta_out) *has_hdr_meta_out = 1;
        }
    }

    // Build version-matched pNext feature query chain (no duplicate core+ext feature structs).
    fc->feat2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    void **tail = &fc->feat2.pNext;

    if (eff_api >= VK_API_VERSION_1_3) {
        fc->feat11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        fc->feat12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        fc->feat13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        *tail = &fc->feat11; tail = &fc->feat11.pNext;
        *tail = &fc->feat12; tail = &fc->feat12.pNext;
        *tail = &fc->feat13; tail = &fc->feat13.pNext;
    } else if (eff_api >= VK_API_VERSION_1_2) {
        fc->feat11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
        fc->feat12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        *tail = &fc->feat11; tail = &fc->feat11.pNext;
        *tail = &fc->feat12; tail = &fc->feat12.pNext;
        if (has_ext(avail, ext_count, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME)) {
            add_dev_ext(dev_exts, &n_ext, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
            fc->feat_ssc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES;
            *tail = &fc->feat_ssc; tail = &fc->feat_ssc.pNext;
        }
        if (has_ext(avail, ext_count, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)) {
            add_dev_ext(dev_exts, &n_ext, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
            fc->feat_sync2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
            *tail = &fc->feat_sync2; tail = &fc->feat_sync2.pNext;
        }
    } else {
        if (has_ext(avail, ext_count, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME))
            add_dev_ext(dev_exts, &n_ext, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
        if (has_ext(avail, ext_count, VK_KHR_MULTIVIEW_EXTENSION_NAME))
            add_dev_ext(dev_exts, &n_ext, VK_KHR_MULTIVIEW_EXTENSION_NAME);
        if (has_ext(avail, ext_count, VK_KHR_MAINTENANCE2_EXTENSION_NAME))
            add_dev_ext(dev_exts, &n_ext, VK_KHR_MAINTENANCE2_EXTENSION_NAME);
        if (has_ext(avail, ext_count, VK_KHR_STORAGE_BUFFER_STORAGE_CLASS_EXTENSION_NAME))
            add_dev_ext(dev_exts, &n_ext, VK_KHR_STORAGE_BUFFER_STORAGE_CLASS_EXTENSION_NAME);
        if (has_ext(avail, ext_count, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME))
            add_dev_ext(dev_exts, &n_ext, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME);
        if (has_ext(avail, ext_count, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME)) {
            add_dev_ext(dev_exts, &n_ext, VK_EXT_SUBGROUP_SIZE_CONTROL_EXTENSION_NAME);
            fc->feat_ssc.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES;
            *tail = &fc->feat_ssc; tail = &fc->feat_ssc.pNext;
        }
        if (has_ext(avail, ext_count, VK_KHR_8BIT_STORAGE_EXTENSION_NAME)) {
            add_dev_ext(dev_exts, &n_ext, VK_KHR_8BIT_STORAGE_EXTENSION_NAME);
            fc->feat_8bit.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES;
            *tail = &fc->feat_8bit; tail = &fc->feat_8bit.pNext;
        }
        if (has_ext(avail, ext_count, VK_KHR_16BIT_STORAGE_EXTENSION_NAME)) {
            add_dev_ext(dev_exts, &n_ext, VK_KHR_16BIT_STORAGE_EXTENSION_NAME);
            fc->feat_16bit.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;
            *tail = &fc->feat_16bit; tail = &fc->feat_16bit.pNext;
        }
        if (has_ext(avail, ext_count, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME)) {
            add_dev_ext(dev_exts, &n_ext, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME);
            fc->feat_f16i8.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES;
            *tail = &fc->feat_f16i8; tail = &fc->feat_f16i8.pNext;
        }
        if (has_ext(avail, ext_count, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME)) {
            add_dev_ext(dev_exts, &n_ext, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
            fc->feat_tl.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
            *tail = &fc->feat_tl; tail = &fc->feat_tl.pNext;
        }
        if (has_ext(avail, ext_count, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)) {
            add_dev_ext(dev_exts, &n_ext, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
            fc->feat_sync2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
            *tail = &fc->feat_sync2; tail = &fc->feat_sync2.pNext;
        }
    }
    free(avail);

    vkGetPhysicalDeviceFeatures2(phys, &fc->feat2);
    // Avoid runtime bounds-check overhead from robustness features.
    fc->feat2.features.robustBufferAccess = VK_FALSE;
    fc->feat13.robustImageAccess = VK_FALSE;
    *n_ext_out = n_ext;
    return 1;
}

static VkFormat choose_plane_format(VkPhysicalDevice phys, int hdr, bool fragment_path) {
    if (!hdr) return VK_FORMAT_R8_UNORM;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R16_UNORM, &fp);
    VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        (fragment_path ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
    return ((fp.optimalTilingFeatures & need) == need) ? VK_FORMAT_R16_UNORM : VK_FORMAT_R8_UNORM;
}

static int create_plane_image(
        VkDevice dev, VkPhysicalDevice phys,
        uint32_t pw, uint32_t ph, VkFormat fmt, VkImageUsageFlags usage, VkImageLayout decode_layout,
        VkImage *img_out, VkDeviceMemory *mem_out, pyrowave_image_view *pw_view_out) {
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt,
        .extent = { pw, ph, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    if (vkCreateImage(dev, &ici, NULL, img_out) != VK_SUCCESS) return 0;

    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(dev, *img_out, &mr);
    uint32_t mt = find_memory_type(phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) return 0;

    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = mt,
    };
    if (vkAllocateMemory(dev, &mai, NULL, mem_out) != VK_SUCCESS) return 0;
    if (vkBindImageMemory(dev, *img_out, *mem_out, 0) != VK_SUCCESS) return 0;

    *pw_view_out = (pyrowave_image_view){
        .image = *img_out,
        .width = pw,
        .height = ph,
        .image_format = fmt,
        .view_format = fmt,
        .mip_level = 0,
        .layer = 0,
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .swizzle = VK_COMPONENT_SWIZZLE_IDENTITY,
        .layout = decode_layout,
    };
    return 1;
}

static int record_decode_gpu_frame(
        VkCommandBuffer cmd, pyrowave_device pw_dev, pyrowave_decoder codec,
        const VkImage planes[3], const pyrowave_gpu_buffers *gpu_buffers, bool fragment_path) {
    VkImageLayout dec_layout = fragment_path ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    VkPipelineStageFlags dec_stage = fragment_path ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkAccessFlags dec_access = fragment_path ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : VK_ACCESS_SHADER_WRITE_BIT;

    VkImageMemoryBarrier pre[3];
    for (int p = 0; p < 3; p++) {
        pre[p] = (VkImageMemoryBarrier){
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = dec_access,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = dec_layout,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = planes[p],
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
    }
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, dec_stage, 0, 0, NULL, 0, NULL, 3, pre);

    pyrowave_device_set_command_buffer(pw_dev, cmd);
    int pw_status = pyrowave_decoder_decode_gpu_buffer(codec, NULL, NULL, gpu_buffers);
    pyrowave_device_set_command_buffer(pw_dev, VK_NULL_HANDLE);
    if (pw_status != PYROWAVE_SUCCESS) {
        return pw_status;
    }

    VkImageMemoryBarrier post[3];
    for (int p = 0; p < 3; p++) {
        post[p] = (VkImageMemoryBarrier){
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = dec_access,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = dec_layout,
            .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = planes[p],
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
    }
    vkCmdPipelineBarrier(cmd, dec_stage, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 3, post);
    return PYROWAVE_SUCCESS;
}

static void apply_hdr_metadata(Decoder *d) {
    if (!d->swap_is_hdr10 || !d->pfn_set_hdr_metadata || !d->swapchain) return;
    int nits_i = atomic_load(&d->hdr_max_nits);
    float max_nits = (nits_i > 0) ? (float)nits_i : 800.0f;
    VkHdrMetadataEXT meta = {
        .sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT,
        .displayPrimaryRed   = { 0.708f, 0.292f },
        .displayPrimaryGreen = { 0.170f, 0.797f },
        .displayPrimaryBlue  = { 0.131f, 0.046f },
        .whitePoint          = { 0.3127f, 0.3290f },
        .maxLuminance = max_nits,
        .minLuminance = 0.05f,
        .maxContentLightLevel = max_nits,
        .maxFrameAverageLightLevel = max_nits * 0.5f,
    };
    d->pfn_set_hdr_metadata(d->vk_device, 1, &d->swapchain, &meta);
    LOGI("Applied VK_EXT_hdr_metadata: max=%.0f nits, fall=%.0f nits",
         max_nits, max_nits * 0.5f);
}

static void destroy_swapchain_resources(Decoder *d) {
    if (!d->vk_device) return;
    for (uint32_t i = 0; i < MAX_SWAPCHAIN_IMAGES; i++) {
        if (d->swap_fbs[i]) vkDestroyFramebuffer(d->vk_device, d->swap_fbs[i], NULL);
        if (d->swap_views[i]) vkDestroyImageView(d->vk_device, d->swap_views[i], NULL);
        d->swap_fbs[i] = VK_NULL_HANDLE;
        d->swap_views[i] = VK_NULL_HANDLE;
    }
    d->swap_image_count = 0;
    if (d->swapchain) {
        vkDestroySwapchainKHR(d->vk_device, d->swapchain, NULL);
        d->swapchain = VK_NULL_HANDLE;
    }
}

static void destroy_gpu_resources(Decoder *d) {
    if (d->vk_device) {
        vkDeviceWaitIdle(d->vk_device);
    }
    // PyroWave codec & device must be destroyed before the borrowed VkDevice/VkInstance.
    if (d->codec) {
        pyrowave_decoder_destroy(d->codec);
        d->codec = NULL;
    }
    if (d->device) {
        pyrowave_device_destroy(d->device);
        d->device = NULL;
    }
    if (d->vk_device) {
        destroy_swapchain_resources(d);
        for (int s = 0; s < GPU_SLOTS; s++) {
            GpuSlot *slot = &d->slots[s];
            for (int p = 0; p < 3; p++) {
                if (slot->plane_views[p]) vkDestroyImageView(d->vk_device, slot->plane_views[p], NULL);
                if (slot->planes[p]) vkDestroyImage(d->vk_device, slot->planes[p], NULL);
                if (slot->plane_mem[p]) vkFreeMemory(d->vk_device, slot->plane_mem[p], NULL);
                slot->plane_views[p] = VK_NULL_HANDLE;
                slot->planes[p] = VK_NULL_HANDLE;
                slot->plane_mem[p] = VK_NULL_HANDLE;
            }
            if (slot->fence) vkDestroyFence(d->vk_device, slot->fence, NULL);
            if (slot->acquire_sem) vkDestroySemaphore(d->vk_device, slot->acquire_sem, NULL);
            if (slot->render_done_sem) vkDestroySemaphore(d->vk_device, slot->render_done_sem, NULL);
            if (slot->cmd_pool) vkDestroyCommandPool(d->vk_device, slot->cmd_pool, NULL);
            memset(slot, 0, sizeof(*slot));
        }
        if (d->pipeline) vkDestroyPipeline(d->vk_device, d->pipeline, NULL);
        if (d->render_pass) vkDestroyRenderPass(d->vk_device, d->render_pass, NULL);
        if (d->pipe_layout) vkDestroyPipelineLayout(d->vk_device, d->pipe_layout, NULL);
        if (d->desc_pool) vkDestroyDescriptorPool(d->vk_device, d->desc_pool, NULL);
        if (d->desc_layout) vkDestroyDescriptorSetLayout(d->vk_device, d->desc_layout, NULL);
        if (d->sampler) vkDestroySampler(d->vk_device, d->sampler, NULL);
        d->pipeline = VK_NULL_HANDLE;
        d->render_pass = VK_NULL_HANDLE;
        d->pipe_layout = VK_NULL_HANDLE;
        d->desc_pool = VK_NULL_HANDLE;
        d->desc_layout = VK_NULL_HANDLE;
        d->sampler = VK_NULL_HANDLE;

        vkDestroyDevice(d->vk_device, NULL);
        d->vk_device = VK_NULL_HANDLE;
    }
    if (d->vk_surface && d->vk_instance) {
        vkDestroySurfaceKHR(d->vk_instance, d->vk_surface, NULL);
        d->vk_surface = VK_NULL_HANDLE;
    }
    if (d->vk_instance) {
        vkDestroyInstance(d->vk_instance, NULL);
        d->vk_instance = VK_NULL_HANDLE;
    }
    d->use_gpu_path = 0;
}

static void destroy(Decoder *d) {
    if (!d) return;
    destroy_gpu_resources(d);
    if (d->window) ANativeWindow_release(d->window);
    free(d->planes.data[0]);
    free(d->packet_data);
    free(d);
}

static int create_render_pass_and_pipeline(Decoder *d) {
    VkAttachmentDescription att = {
        .format = d->swap_format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
    };
    VkAttachmentReference color_ref = {
        .attachment = 0,
        .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    };
    VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &color_ref,
    };
    VkSubpassDependency dep = {
        .srcSubpass = VK_SUBPASS_EXTERNAL,
        .dstSubpass = 0,
        .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &att,
        .subpassCount = 1,
        .pSubpasses = &subpass,
        .dependencyCount = 1,
        .pDependencies = &dep,
    };
    if (vkCreateRenderPass(d->vk_device, &rpci, NULL, &d->render_pass) != VK_SUCCESS) return 0;

    VkShaderModule vert_mod = VK_NULL_HANDLE, frag_mod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(kBlitVertSpv),
        .pCode = kBlitVertSpv,
    };
    VkShaderModuleCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(kBlitFragSpv),
        .pCode = kBlitFragSpv,
    };
    if (vkCreateShaderModule(d->vk_device, &vci, NULL, &vert_mod) != VK_SUCCESS ||
        vkCreateShaderModule(d->vk_device, &fci, NULL, &frag_mod) != VK_SUCCESS) {
        if (vert_mod) vkDestroyShaderModule(d->vk_device, vert_mod, NULL);
        if (frag_mod) vkDestroyShaderModule(d->vk_device, frag_mod, NULL);
        return 0;
    }

    VkPipelineShaderStageCreateInfo stages[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = vert_mod,
            .pName = "main",
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = frag_mod,
            .pName = "main",
        },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_CLOCKWISE,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineColorBlendAttachmentState cba = {
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1,
        .pAttachments = &cba,
    };
    VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = dyn_states,
    };
    VkGraphicsPipelineCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = stages,
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pColorBlendState = &cb,
        .pDynamicState = &dyn,
        .layout = d->pipe_layout,
        .renderPass = d->render_pass,
        .subpass = 0,
    };
    VkResult vr = vkCreateGraphicsPipelines(d->vk_device, VK_NULL_HANDLE, 1, &pci, NULL, &d->pipeline);
    vkDestroyShaderModule(d->vk_device, vert_mod, NULL);
    vkDestroyShaderModule(d->vk_device, frag_mod, NULL);
    return vr == VK_SUCCESS;
}

static int recreate_swapchain(Decoder *d, const char **present_mode_name_out) {
    vkDeviceWaitIdle(d->vk_device);
    destroy_swapchain_resources(d);

    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(d->vk_phys, d->vk_surface, &caps) != VK_SUCCESS) {
        return 0;
    }

    uint32_t fmt_count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(d->vk_phys, d->vk_surface, &fmt_count, NULL);
    if (fmt_count == 0) return 0;
    VkSurfaceFormatKHR fmts[64];
    if (fmt_count > 64) fmt_count = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(d->vk_phys, d->vk_surface, &fmt_count, fmts);

    VkSurfaceFormatKHR chosen = fmts[0];
    int found_hdr10 = 0;
    if (d->hdr && d->has_colorspace_ext) {
        for (uint32_t i = 0; i < fmt_count; i++) {
            if (fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT &&
                fmts[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) {
                chosen = fmts[i];
                found_hdr10 = 1;
                break;
            }
        }
        if (!found_hdr10) {
            for (uint32_t i = 0; i < fmt_count; i++) {
                if (fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT &&
                    fmts[i].format == VK_FORMAT_R16G16B16A16_SFLOAT) {
                    chosen = fmts[i];
                    found_hdr10 = 1;
                    break;
                }
            }
        }
    }
    if (!found_hdr10) {
        int want_wide = (!d->hdr && atomic_load(&d->color_gamut) == 1 && d->has_colorspace_ext);
        int found = 0;
        if (want_wide) {
            for (uint32_t i = 0; i < fmt_count; i++) {
                if ((fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM || fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) &&
                    fmts[i].colorSpace == VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT) {
                    chosen = fmts[i];
                    found = 1;
                    break;
                }
            }
            if (!found) {
                for (uint32_t i = 0; i < fmt_count; i++) {
                    if ((fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM || fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) &&
                        fmts[i].colorSpace == VK_COLOR_SPACE_PASS_THROUGH_EXT) {
                        chosen = fmts[i];
                        found = 1;
                        break;
                    }
                }
            }
        }
        if (!found) {
            for (uint32_t i = 0; i < fmt_count; i++) {
                if ((fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM || fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) &&
                    fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                    chosen = fmts[i];
                    found = 1;
                    break;
                }
            }
        }
        if (!found) {
            for (uint32_t i = 0; i < fmt_count; i++) {
                if (fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM || fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) {
                    chosen = fmts[i];
                    break;
                }
            }
        }
    }
    d->swap_color_space = chosen.colorSpace;
    d->swap_is_hdr10 = found_hdr10;

    uint32_t pm_count = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(d->vk_phys, d->vk_surface, &pm_count, NULL);
    VkPresentModeKHR pms[16];
    if (pm_count > 16) pm_count = 16;
    if (pm_count > 0) vkGetPhysicalDeviceSurfacePresentModesKHR(d->vk_phys, d->vk_surface, &pm_count, pms);

    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    const char *pm_name = "FIFO";
    for (uint32_t i = 0; i < pm_count; i++) {
        if (pms[i] == VK_PRESENT_MODE_MAILBOX_KHR) {
            present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
            pm_name = "MAILBOX";
            break;
        }
    }
    if (present_mode == VK_PRESENT_MODE_FIFO_KHR) {
        for (uint32_t i = 0; i < pm_count; i++) {
            if (pms[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) {
                present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
                pm_name = "IMMEDIATE";
                break;
            }
        }
    }
    if (present_mode_name_out) *present_mode_name_out = pm_name;

    VkExtent2D ext = caps.currentExtent;
    if (ext.width == UINT32_MAX || ext.width == 0 || ext.height == 0) {
        int32_t ww = ANativeWindow_getWidth(d->window);
        int32_t wh = ANativeWindow_getHeight(d->window);
        if (ww <= 0) ww = d->width;
        if (wh <= 0) wh = d->height;
        ext.width = (uint32_t)ww;
        ext.height = (uint32_t)wh;
        if (ext.width < caps.minImageExtent.width) ext.width = caps.minImageExtent.width;
        if (ext.width > caps.maxImageExtent.width) ext.width = caps.maxImageExtent.width;
        if (ext.height < caps.minImageExtent.height) ext.height = caps.minImageExtent.height;
        if (ext.height > caps.maxImageExtent.height) ext.height = caps.maxImageExtent.height;
    }

    uint32_t img_count = caps.minImageCount < 3 ? 3 : caps.minImageCount;
    if (caps.maxImageCount > 0 && img_count > caps.maxImageCount) img_count = caps.maxImageCount;

    VkSurfaceTransformFlagBitsKHR pre_transform =
        (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
            ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
            : caps.currentTransform;

    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & alpha)) {
        if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        else if (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR) alpha = VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;
        else alpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    }

    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = d->vk_surface,
        .minImageCount = img_count,
        .imageFormat = chosen.format,
        .imageColorSpace = chosen.colorSpace,
        .imageExtent = ext,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = pre_transform,
        .compositeAlpha = alpha,
        .presentMode = present_mode,
        .clipped = VK_TRUE,
    };
    if (vkCreateSwapchainKHR(d->vk_device, &sci, NULL, &d->swapchain) != VK_SUCCESS) return 0;

    apply_hdr_metadata(d);
    atomic_store(&d->hdr_meta_dirty, 0);

    d->swap_extent = ext;
    if (d->render_pass == VK_NULL_HANDLE || d->swap_format != chosen.format) {
        if (d->pipeline) { vkDestroyPipeline(d->vk_device, d->pipeline, NULL); d->pipeline = VK_NULL_HANDLE; }
        if (d->render_pass) { vkDestroyRenderPass(d->vk_device, d->render_pass, NULL); d->render_pass = VK_NULL_HANDLE; }
        d->swap_format = chosen.format;
        if (!create_render_pass_and_pipeline(d)) {
            destroy_swapchain_resources(d);
            return 0;
        }
    }

    uint32_t count = 0;
    if (vkGetSwapchainImagesKHR(d->vk_device, d->swapchain, &count, NULL) != VK_SUCCESS ||
        count == 0 || count > MAX_SWAPCHAIN_IMAGES) {
        destroy_swapchain_resources(d);
        return 0;
    }
    if (vkGetSwapchainImagesKHR(d->vk_device, d->swapchain, &count, d->swap_images) != VK_SUCCESS || count == 0) {
        destroy_swapchain_resources(d);
        return 0;
    }
    d->swap_image_count = count;

    for (uint32_t i = 0; i < count; i++) {
        VkImageViewCreateInfo ivci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = d->swap_images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = d->swap_format,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        if (vkCreateImageView(d->vk_device, &ivci, NULL, &d->swap_views[i]) != VK_SUCCESS) {
            destroy_swapchain_resources(d);
            return 0;
        }

        VkFramebufferCreateInfo fbci = {
            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = d->render_pass,
            .attachmentCount = 1,
            .pAttachments = &d->swap_views[i],
            .width = d->swap_extent.width,
            .height = d->swap_extent.height,
            .layers = 1,
        };
        if (vkCreateFramebuffer(d->vk_device, &fbci, NULL, &d->swap_fbs[i]) != VK_SUCCESS) {
            destroy_swapchain_resources(d);
            return 0;
        }
    }

    d->need_swapchain_recreate = 0;
    const char *fmt_name =
        (d->swap_format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) ? "A2B10G10R10" :
        (d->swap_format == VK_FORMAT_R16G16B16A16_SFLOAT) ? "RGBA16F" :
        (d->swap_format == VK_FORMAT_B8G8R8A8_UNORM) ? "BGRA8" : "RGBA8";
    const char *cs_name =
        d->swap_is_hdr10 ? "HDR10-PQ" :
        (d->hdr ? "HDR->SDR" :
         (d->swap_color_space == VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT ? "SDR-P3" :
          (d->swap_color_space == VK_COLOR_SPACE_PASS_THROUGH_EXT ? "SDR-PassThrough" : "SDR-sRGB")));
    LOGI("Vulkan swapchain ready: %ux%u (video=%dx%d, %s/%s, present=%s)",
         d->swap_extent.width, d->swap_extent.height, d->width, d->height,
         cs_name, fmt_name, pm_name);
    return 1;
}

static int init_gpu_path(Decoder *d) {
    uint32_t inst_ver = VK_API_VERSION_1_1;
    vkEnumerateInstanceVersion(&inst_ver);
    if (inst_ver < VK_API_VERSION_1_1) return 0;
    if (inst_ver > VK_API_VERSION_1_3) inst_ver = VK_API_VERSION_1_3;

    uint32_t iext_count = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &iext_count, NULL);
    VkExtensionProperties *iexts = calloc(iext_count ? iext_count : 1, sizeof(*iexts));
    if (iexts && iext_count > 0) {
        vkEnumerateInstanceExtensionProperties(NULL, &iext_count, iexts);
    }
    d->has_colorspace_ext = (iexts && has_ext(iexts, iext_count, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) ? 1 : 0;
    free(iexts);

    d->app_info = (VkApplicationInfo){
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "usb-display",
        .apiVersion = inst_ver,
    };
    uint32_t n_iext = 0;
    d->inst_exts[n_iext++] = VK_KHR_SURFACE_EXTENSION_NAME;
    d->inst_exts[n_iext++] = VK_KHR_ANDROID_SURFACE_EXTENSION_NAME;
    if (d->has_colorspace_ext) {
        d->inst_exts[n_iext++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME;
    }
    d->inst_ci = (VkInstanceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &d->app_info,
        .enabledExtensionCount = n_iext,
        .ppEnabledExtensionNames = d->inst_exts,
    };
    VkResult vr;
    if ((vr = vkCreateInstance(&d->inst_ci, NULL, &d->vk_instance)) != VK_SUCCESS) {
        LOGW("GPU init failed: vkCreateInstance=%d (ver=0x%x)", vr, inst_ver);
        return 0;
    }

    VkAndroidSurfaceCreateInfoKHR surf_ci = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
        .window = d->window,
    };
    if ((vr = vkCreateAndroidSurfaceKHR(d->vk_instance, &surf_ci, NULL, &d->vk_surface)) != VK_SUCCESS) {
        LOGW("GPU init failed: vkCreateAndroidSurfaceKHR=%d", vr);
        return 0;
    }

    uint32_t eff_api = VK_API_VERSION_1_1;
    if (!select_physical_device(d->vk_instance, d->vk_surface, inst_ver,
                                &d->vk_phys, &d->queue_family, &eff_api)) {
        return 0;
    }

    uint32_t n_ext = 0;
    if (!build_device_features_and_exts(d->vk_phys, eff_api, true,
                                        &d->features, d->dev_exts, &n_ext, &d->has_hdr_metadata_ext)) {
        return 0;
    }

    d->queue_prio = 1.0f;
    d->queue_ci = (VkDeviceQueueCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = d->queue_family,
        .queueCount = 1,
        .pQueuePriorities = &d->queue_prio,
    };
    d->dev_ci = (VkDeviceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &d->features.feat2,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &d->queue_ci,
        .enabledExtensionCount = n_ext,
        .ppEnabledExtensionNames = d->dev_exts,
    };
    if ((vr = vkCreateDevice(d->vk_phys, &d->dev_ci, NULL, &d->vk_device)) != VK_SUCCESS) {
        LOGW("GPU init failed: vkCreateDevice=%d (eff_api=0x%x, n_ext=%u)", vr, eff_api, n_ext);
        return 0;
    }
    vkGetDeviceQueue(d->vk_device, d->queue_family, 0, &d->vk_queue);
    if (d->has_hdr_metadata_ext) {
        d->pfn_set_hdr_metadata = (PFN_vkSetHdrMetadataEXT)vkGetDeviceProcAddr(
                d->vk_device, "vkSetHdrMetadataEXT");
    }

    d->pw_queue = (pyrowave_device_create_queue_info){
        .queue = d->vk_queue,
        .familyIndex = d->queue_family,
        .index = 0,
    };
    pyrowave_device_create_info pw_dev_ci = {
        .GetInstanceProcAddr = vkGetInstanceProcAddr,
        .instance = d->vk_instance,
        .physical_device = d->vk_phys,
        .device = d->vk_device,
        .instance_create_info = &d->inst_ci,
        .device_create_info = &d->dev_ci,
        .queue_info = &d->pw_queue,
        .queue_info_count = 1,
    };
    int pw_res;
    if ((pw_res = pyrowave_create_device(&pw_dev_ci, &d->device)) != PYROWAVE_SUCCESS) {
        LOGW("GPU init failed: pyrowave_create_device=%d (eff_api=0x%x)", pw_res, eff_api);
        return 0;
    }

    d->fragment_path = d->width >= 256 && d->height >= 256 &&
                       pyrowave_decoder_device_prefers_fragment_path(d->device);
    pyrowave_device_set_queue_type(d->device, d->fragment_path ? VK_QUEUE_GRAPHICS_BIT : VK_QUEUE_COMPUTE_BIT);

    pyrowave_decoder_create_info dec_ci = {
        .device = d->device,
        .width = d->width,
        .height = d->height,
        .chroma = d->subsample ? PYROWAVE_CHROMA_SUBSAMPLING_420 : PYROWAVE_CHROMA_SUBSAMPLING_444,
        .fragment_path = d->fragment_path,
    };
    if ((pw_res = pyrowave_decoder_create(&dec_ci, &d->codec)) != PYROWAVE_SUCCESS) {
        LOGW("GPU init failed: pyrowave_decoder_create=%d (fragment_path=%d)", pw_res, (int)d->fragment_path);
        return 0;
    }
    pyrowave_decoder_set_output_view_cache(d->codec, true);

    VkSamplerCreateInfo smpci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR,
        .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    if (vkCreateSampler(d->vk_device, &smpci, NULL, &d->sampler) != VK_SUCCESS) return 0;

    VkDescriptorSetLayoutBinding bindings[3];
    for (uint32_t i = 0; i < 3; i++) {
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        };
    }
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 3,
        .pBindings = bindings,
    };
    if (vkCreateDescriptorSetLayout(d->vk_device, &dslci, NULL, &d->desc_layout) != VK_SUCCESS) return 0;

    VkDescriptorPoolSize pool_size = {
        .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 3 * GPU_SLOTS,
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = GPU_SLOTS,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_size,
    };
    if (vkCreateDescriptorPool(d->vk_device, &dpci, NULL, &d->desc_pool) != VK_SUCCESS) return 0;

    VkPushConstantRange pc_range = {
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
        .offset = 0,
        .size = 2 * sizeof(uint32_t),
    };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &d->desc_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pc_range,
    };
    if (vkCreatePipelineLayout(d->vk_device, &plci, NULL, &d->pipe_layout) != VK_SUCCESS) return 0;

    // Allocate 2 double-buffered GPU decode slots (R16_UNORM for HDR10, R8_UNORM for SDR).
    VkImageUsageFlags plane_usage = VK_IMAGE_USAGE_SAMPLED_BIT |
        (d->fragment_path ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_STORAGE_BIT);
    VkImageLayout decode_layout = d->fragment_path ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    d->plane_format = choose_plane_format(d->vk_phys, d->hdr, d->fragment_path);

    for (int s = 0; s < GPU_SLOTS; s++) {
        GpuSlot *slot = &d->slots[s];
        for (int p = 0; p < 3; p++) {
            uint32_t pw = (uint32_t)(p == 0 ? d->width : (d->width >> d->subsample));
            uint32_t ph = (uint32_t)(p == 0 ? d->height : (d->height >> d->subsample));
            if (!create_plane_image(d->vk_device, d->vk_phys, pw, ph, d->plane_format,
                                    plane_usage, decode_layout,
                                    &slot->planes[p], &slot->plane_mem[p],
                                    &slot->gpu_buffers.planes[p])) {
                return 0;
            }
            VkImageViewCreateInfo ivci = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = slot->planes[p],
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = d->plane_format,
                .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
            };
            if (vkCreateImageView(d->vk_device, &ivci, NULL, &slot->plane_views[p]) != VK_SUCCESS) return 0;
        }

        VkDescriptorSetAllocateInfo dsai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = d->desc_pool,
            .descriptorSetCount = 1,
            .pSetLayouts = &d->desc_layout,
        };
        if (vkAllocateDescriptorSets(d->vk_device, &dsai, &slot->desc_set) != VK_SUCCESS) return 0;

        VkDescriptorImageInfo dii[3];
        VkWriteDescriptorSet writes[3];
        for (int p = 0; p < 3; p++) {
            dii[p] = (VkDescriptorImageInfo){
                .sampler = d->sampler,
                .imageView = slot->plane_views[p],
                .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            };
            writes[p] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = slot->desc_set,
                .dstBinding = (uint32_t)p,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &dii[p],
            };
        }
        vkUpdateDescriptorSets(d->vk_device, 3, writes, 0, NULL);

        VkCommandPoolCreateInfo cpci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = d->queue_family,
        };
        if (vkCreateCommandPool(d->vk_device, &cpci, NULL, &slot->cmd_pool) != VK_SUCCESS) return 0;

        VkCommandBufferAllocateInfo cbai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = slot->cmd_pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        if (vkAllocateCommandBuffers(d->vk_device, &cbai, &slot->cmd) != VK_SUCCESS) return 0;

        VkSemaphoreCreateInfo semci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        VkFenceCreateInfo fci = {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,
        };
        if (vkCreateSemaphore(d->vk_device, &semci, NULL, &slot->acquire_sem) != VK_SUCCESS ||
            vkCreateSemaphore(d->vk_device, &semci, NULL, &slot->render_done_sem) != VK_SUCCESS ||
            vkCreateFence(d->vk_device, &fci, NULL, &slot->fence) != VK_SUCCESS) {
            return 0;
        }
    }

    const char *pm_name = "FIFO";
    if (!recreate_swapchain(d, &pm_name)) {
        LOGW("GPU init failed: recreate_swapchain");
        return 0;
    }

    d->use_gpu_path = 1;
    LOGI("Opened zero-copy Vulkan GPU decoder: %dx%d %s %s (planes=%s, fragment_path=%d, swapchain=%ux%u, present=%s)",
         d->width, d->height, d->subsample ? "4:2:0" : "4:4:4",
         d->hdr ? (d->swap_is_hdr10 ? "HDR10-PQ" : "HDR10->SDR") : "SDR",
         d->plane_format == VK_FORMAT_R16_UNORM ? "R16" : "R8",
         (int)d->fragment_path, d->swap_extent.width, d->swap_extent.height, pm_name);
    return 1;
}

static int allocate_planes(pyrowave_cpu_buffer *p, int width, int height, int subsample) {
    int chroma_width = width >> subsample;
    size_t y_size = (size_t)width * height;
    size_t c_size = (size_t)chroma_width * (height >> subsample);
    uint8_t *y = malloc(y_size + 2 * c_size);
    if (!y) return 0;
    p->width = width;
    p->height = height;
    p->format = subsample ? PYROWAVE_CPU_BUFFER_FORMAT_YUV420P : PYROWAVE_CPU_BUFFER_FORMAT_YUV444P;
    p->data[0] = y;
    p->data[1] = y + y_size;
    p->data[2] = y + y_size + c_size;
    p->row_stride_in_bytes[0] = width;
    p->row_stride_in_bytes[1] = p->row_stride_in_bytes[2] = chroma_width;
    p->plane_size_in_bytes[0] = y_size;
    p->plane_size_in_bytes[1] = p->plane_size_in_bytes[2] = c_size;
    return 1;
}

static int init_cpu_fallback(JNIEnv *env, Decoder *d) {
    int status = pyrowave_create_default_device(&d->device);
    if (status != PYROWAVE_SUCCESS) {
        status_error(env, "Could not open PyroWave Vulkan device", status);
        return 0;
    }
    pyrowave_decoder_create_info info = {
        .device = d->device,
        .width = d->width,
        .height = d->height,
        .chroma = d->subsample ? PYROWAVE_CHROMA_SUBSAMPLING_420 : PYROWAVE_CHROMA_SUBSAMPLING_444,
        .fragment_path = d->width >= 256 && d->height >= 256 &&
                         pyrowave_decoder_device_prefers_fragment_path(d->device),
    };
    status = pyrowave_decoder_create(&info, &d->codec);
    if (status != PYROWAVE_SUCCESS) {
        status_error(env, "Could not create PyroWave decoder (check Vulkan subgroup support)", status);
        return 0;
    }
    if (!allocate_planes(&d->planes, d->width, d->height, d->subsample)) {
        io_error(env, "Out of memory allocating decoded planes");
        return 0;
    }
    status = ANativeWindow_setBuffersGeometry(d->window, d->width, d->height, WINDOW_FORMAT_RGBA_8888);
    if (status == 0) status = ANativeWindow_setBuffersDataSpace(d->window, ADATASPACE_SRGB);
    if (status != 0) {
        status_error(env, "Could not configure RGBA Surface", status);
        return 0;
    }
    LOGW("Fell back to CPU readback decoder path (%dx%d)", d->width, d->height);
    return 1;
}

JNIEXPORT jlong JNICALL Java_org_pyrowave_usbdisplay_Decoder_open(
        JNIEnv *env, jclass type, jobject surface, jbyteArray sequence) {
    (void)type;
    uint8_t s[8];
    if (!surface || !sequence || (*env)->GetArrayLength(env, sequence) != sizeof(s)) {
        io_error(env, "Expected a Surface and an 8-byte PWD1 sequence");
        return 0;
    }
    (*env)->GetByteArrayRegion(env, sequence, 0, sizeof(s), (jbyte *)s);
    if ((*env)->ExceptionCheck(env)) return 0;
    int w = (s[0] << 8) | s[1];
    int h = (s[2] << 8) | s[3];
    int subsample = s[4] == 0;
    if (w < 16 || w > 4096 || h < 16 || h > 4096 || w * h > 3840 * 2160 ||
        s[4] > 1 || (subsample && ((w | h) & 1)) || s[5] > 1 || s[6] || s[7]) {
        io_error(env, "Unsupported PWD1 dimensions, chroma or reserved fields");
        return 0;
    }
    Decoder *d = calloc(1, sizeof(*d));
    if (!d) {
        io_error(env, "Out of memory creating decoder");
        return 0;
    }
    d->width = w;
    d->height = h;
    d->subsample = subsample;
    d->hdr = (s[5] == 1);
    atomic_store(&d->color_gamut, atomic_load(&g_default_gamut));
    atomic_store(&d->gamma_mode, atomic_load(&g_default_gamma));
    atomic_store(&d->hdr_max_nits, atomic_load(&g_default_hdr_max_nits));
    d->window = ANativeWindow_fromSurface(env, surface);
    if (!d->window) {
        io_error(env, "Could not acquire Android Surface");
        goto fail;
    }

    if (!init_gpu_path(d)) {
        destroy_gpu_resources(d);
        if (!init_cpu_fallback(env, d)) goto fail;
    }
    return (jlong)(intptr_t)d;
fail:
    destroy(d);
    return 0;
}

static uint32_t load_le32(const uint8_t *p) {
    uint32_t word;
    memcpy(&word, p, sizeof(word));
    return word;
}

static int block_fits(const uint8_t *p, size_t size, unsigned ballot) {
    unsigned count = (unsigned)__builtin_popcount(ballot);
    size_t pos = 8 + 3 * count;
    if (pos > size) return 0;
    unsigned signs = 0;
    for (unsigned i = 0; i < count; i++) {
        unsigned code = p[8 + 2*i] | (p[9 + 2*i] << 8);
        unsigned base = p[8 + 2*count + i] & 15;
        for (int group = 0; group < 8; group++, code >>= 2) {
            unsigned planes = base + (code & 3);
            if (planes > size - pos) return 0;
            unsigned nonzero = 0;
            for (unsigned j = 0; j < planes; j++) nonzero |= p[pos++];
            signs += (unsigned)__builtin_popcount(nonzero);
        }
    }
    return (signs + 7) / 8 <= size - pos;
}

typedef struct {
    int sequence;
    int has_start;
    uint32_t start_metadata;
} Frame;

static int valid_packet_dims(int width, int height, int subsample, Frame *frame, const uint8_t *p, size_t size) {
    while (size >= 8) {
        uint32_t header = load_le32(p);
        uint32_t meta = load_le32(p + 4);
        int seq = (int)((header >> 28) & 7);
        if (frame->sequence >= 0 && seq != frame->sequence) return 0;
        frame->sequence = seq;
        size_t record_size = 8;
        if (header >> 31) {
            int w = 1 + (int)(header & 0x3fff);
            int h = 1 + (int)((header >> 14) & 0x3fff);
            int is_444 = !subsample;
            if (w != width || h != height ||
                ((meta >> 26) & 1) != (unsigned)is_444 || ((meta >> 24) & 3) != 0 ||
                (frame->has_start && meta != frame->start_metadata)) return 0;
            frame->has_start = 1;
            frame->start_metadata = meta;
        } else {
            record_size = ((header >> 16) & 0xfff) * 4;
            if (record_size < 8 || record_size > size ||
                !block_fits(p, record_size, header & 0xffff)) return 0;
        }
        p += record_size;
        size -= record_size;
    }
    return size == 0;
}

static int valid_packet(const Decoder *d, Frame *frame, const uint8_t *p, size_t size) {
    return valid_packet_dims(d->width, d->height, d->subsample, frame, p, size);
}

static int push_frame(JNIEnv *env, Decoder *d, size_t size) {
    const uint8_t *p = d->packet_data;
    Frame frame = {.sequence = -1};
    pyrowave_decoder_clear(d->codec);
    while (size >= 4) {
        uint32_t n = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
        p += 4;
        size -= 4;
        if (n < 8 || n > size || (n & 3) || !valid_packet(d, &frame, p, n)) {
            io_error(env, "Invalid PyroWave frame packet");
            return 0;
        }
        int status = pyrowave_decoder_push_packet(d->codec, p, n);
        if (status != PYROWAVE_SUCCESS) {
            status_error(env, "PyroWave rejected a packet", status);
            return 0;
        }
        p += n;
        size -= n;
    }
    if (size || !frame.has_start || !pyrowave_decoder_decode_is_ready(d->codec, false)) {
        io_error(env, "Incomplete PyroWave frame");
        return 0;
    }
    return 1;
}

static int window_extent_changed(const Decoder *d) {
    if (!d->window) return 0;
    int32_t ww = ANativeWindow_getWidth(d->window);
    int32_t wh = ANativeWindow_getHeight(d->window);
    return (ww > 0 && wh > 0 &&
            ((uint32_t)ww != d->swap_extent.width || (uint32_t)wh != d->swap_extent.height));
}

static void draw_gpu(JNIEnv *env, Decoder *d) {
    GpuSlot *slot = &d->slots[d->slot_idx];
    d->slot_idx = (d->slot_idx + 1) % GPU_SLOTS;

    VkResult vr = vkWaitForFences(d->vk_device, 1, &slot->fence, VK_TRUE, VK_WAIT_TIMEOUT_NS);
    if (vr != VK_SUCCESS) {
        status_error(env, "vkWaitForFences failed", vr);
        return;
    }

    if (atomic_exchange(&d->surface_changed, 0)) {
        VkSurfaceCapabilitiesKHR caps;
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(d->vk_phys, d->vk_surface, &caps) == VK_SUCCESS) {
            uint32_t cur_w = caps.currentExtent.width;
            uint32_t cur_h = caps.currentExtent.height;
            if (cur_w == UINT32_MAX || cur_w == 0 || cur_h == 0) {
                int32_t ww = ANativeWindow_getWidth(d->window);
                int32_t wh = ANativeWindow_getHeight(d->window);
                if (ww > 0 && wh > 0) {
                    cur_w = (uint32_t)ww;
                    cur_h = (uint32_t)wh;
                }
            }
            if (cur_w > 0 && cur_h > 0 &&
                (cur_w != d->swap_extent.width || cur_h != d->swap_extent.height)) {
                d->need_swapchain_recreate = 1;
            }
        }
    }

    if (atomic_exchange(&d->color_recreate, 0)) {
        d->need_swapchain_recreate = 1;
    }

    if (d->need_swapchain_recreate) {
        if (!recreate_swapchain(d, NULL)) {
            io_error(env, "Could not recreate Vulkan swapchain");
            return;
        }
    } else if (atomic_exchange(&d->hdr_meta_dirty, 0)) {
        apply_hdr_metadata(d);
    }

    uint32_t img_idx = 0;
    vr = vkAcquireNextImageKHR(d->vk_device, d->swapchain, VK_WAIT_TIMEOUT_NS, slot->acquire_sem, VK_NULL_HANDLE, &img_idx);
    if (vr == VK_ERROR_OUT_OF_DATE_KHR) {
        if (!recreate_swapchain(d, NULL)) {
            io_error(env, "Could not recreate out-of-date Vulkan swapchain");
            return;
        }
        vr = vkAcquireNextImageKHR(d->vk_device, d->swapchain, VK_WAIT_TIMEOUT_NS, slot->acquire_sem, VK_NULL_HANDLE, &img_idx);
    }
    if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
        status_error(env, "vkAcquireNextImageKHR failed", vr);
        return;
    }
    if (vr == VK_SUBOPTIMAL_KHR && window_extent_changed(d)) {
        // Android WSI returns VK_SUBOPTIMAL_KHR every frame when preTransform=IDENTITY
        // does not match rotated display currentTransform; only recreate on actual resize.
        d->need_swapchain_recreate = 1;
    }

    vkResetFences(d->vk_device, 1, &slot->fence);
    vkResetCommandPool(d->vk_device, slot->cmd_pool, 0);

    VkCommandBufferBeginInfo cbbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vkBeginCommandBuffer(slot->cmd, &cbbi) != VK_SUCCESS) {
        io_error(env, "vkBeginCommandBuffer failed");
        return;
    }

    int pw_status = record_decode_gpu_frame(
            slot->cmd, d->device, d->codec, slot->planes, &slot->gpu_buffers, d->fragment_path);
    if (pw_status != PYROWAVE_SUCCESS) {
        vkEndCommandBuffer(slot->cmd);
        status_error(env, "PyroWave GPU decode failed", pw_status);
        return;
    }

    VkClearValue clear = { .color = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } } };
    VkRenderPassBeginInfo rpbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = d->render_pass,
        .framebuffer = d->swap_fbs[img_idx],
        .renderArea = { { 0, 0 }, d->swap_extent },
        .clearValueCount = 1,
        .pClearValues = &clear,
    };
    vkCmdBeginRenderPass(slot->cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

    // Exact 1:1 pixel-aligned viewport when video matches swapchain; otherwise aspect-preserving centered.
    VkViewport vp;
    if (d->swap_extent.width == (uint32_t)d->width && d->swap_extent.height == (uint32_t)d->height) {
        vp = (VkViewport){
            .x = 0.0f,
            .y = 0.0f,
            .width = (float)d->swap_extent.width,
            .height = (float)d->swap_extent.height,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
    } else {
        float sw = (float)d->swap_extent.width;
        float sh = (float)d->swap_extent.height;
        float scale = (sw / (float)d->width < sh / (float)d->height) ? (sw / (float)d->width) : (sh / (float)d->height);
        float vw = floorf((float)d->width * scale + 0.5f);
        float vh = floorf((float)d->height * scale + 0.5f);
        vp = (VkViewport){
            .x = floorf((sw - vw) * 0.5f),
            .y = floorf((sh - vh) * 0.5f),
            .width = vw,
            .height = vh,
            .minDepth = 0.0f,
            .maxDepth = 1.0f,
        };
    }
    VkRect2D scissor = { { 0, 0 }, d->swap_extent };
    vkCmdSetViewport(slot->cmd, 0, 1, &vp);
    vkCmdSetScissor(slot->cmd, 0, 1, &scissor);
    uint32_t pc_data[2] = {
        d->hdr ? (d->swap_is_hdr10 ? 1u : 2u) : 0u,
        (uint32_t)atomic_load(&d->gamma_mode),
    };
    vkCmdBindPipeline(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d->pipeline);
    vkCmdPushConstants(slot->cmd, d->pipe_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc_data), pc_data);
    vkCmdBindDescriptorSets(slot->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, d->pipe_layout, 0, 1, &slot->desc_set, 0, NULL);
    vkCmdDraw(slot->cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(slot->cmd);

    if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) {
        io_error(env, "vkEndCommandBuffer failed");
        return;
    }

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &slot->acquire_sem,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &slot->cmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &slot->render_done_sem,
    };
    vr = vkQueueSubmit(d->vk_queue, 1, &si, slot->fence);
    if (vr != VK_SUCCESS) {
        status_error(env, "vkQueueSubmit failed", vr);
        return;
    }

    VkPresentInfoKHR pi = {
        .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &slot->render_done_sem,
        .swapchainCount = 1,
        .pSwapchains = &d->swapchain,
        .pImageIndices = &img_idx,
    };
    vr = vkQueuePresentKHR(d->vk_queue, &pi);
    if (vr == VK_ERROR_OUT_OF_DATE_KHR || (vr == VK_SUBOPTIMAL_KHR && window_extent_changed(d))) {
        d->need_swapchain_recreate = 1;
    } else if (vr != VK_SUCCESS && vr != VK_SUBOPTIMAL_KHR) {
        status_error(env, "vkQueuePresentKHR failed", vr);
    }
}

static uint8_t channel(int fixed) {
    int value = (fixed + 8192) >> 14;
    return (uint8_t)(value < 0 ? 0 : value > 255 ? 255 : value);
}

static void render_cpu(const pyrowave_cpu_buffer *p, ANativeWindow_Buffer *out) {
    const int shift = p->format == PYROWAVE_CPU_BUFFER_FORMAT_YUV420P;
    for (int row = 0; row < p->height; row++) {
        const uint8_t *y = (uint8_t *)p->data[0] + row * p->row_stride_in_bytes[0];
        size_t chroma_offset = (row >> shift) * p->row_stride_in_bytes[1];
        const uint8_t *cb = (uint8_t *)p->data[1] + chroma_offset;
        const uint8_t *cr = (uint8_t *)p->data[2] + chroma_offset;
        uint8_t *rgba = (uint8_t *)out->bits + 4 * (size_t)row * out->stride;
        for (int col = 0; col < p->width; col++, rgba += 4) {
            int luma = y[col] << 14;
            int u = cb[col >> shift] - 128;
            int v = cr[col >> shift] - 128;
            rgba[0] = channel(luma + 25802 * v);
            rgba[1] = channel(luma - 3069 * u - 7670 * v);
            rgba[2] = channel(luma + 30402 * u);
            rgba[3] = 255;
        }
    }
}

JNIEXPORT void JNICALL Java_org_pyrowave_usbdisplay_Decoder_draw(
        JNIEnv *env, jclass type, jlong handle, jbyteArray packet_data, jint length) {
    (void)type;
    Decoder *d = (Decoder *)(intptr_t)handle;
    if (!d || !packet_data || length < 12 || length > FRAME_LIMIT ||
        length > (*env)->GetArrayLength(env, packet_data)) {
        io_error(env, "Invalid decoder or PWD1 frame length");
        return;
    }
    if ((size_t)length > d->packet_capacity) {
        size_t capacity = d->packet_capacity * 2;
        if (capacity < (size_t)length) capacity = (size_t)length;
        if (capacity > FRAME_LIMIT) capacity = FRAME_LIMIT;
        void *buf = realloc(d->packet_data, capacity);
        if (!buf) {
            io_error(env, "Out of memory receiving frame");
            return;
        }
        d->packet_data = buf;
        d->packet_capacity = capacity;
    }
    (*env)->GetByteArrayRegion(env, packet_data, 0, length, (jbyte *)d->packet_data);
    if ((*env)->ExceptionCheck(env) || !push_frame(env, d, (size_t)length)) return;

    if (d->use_gpu_path) {
        draw_gpu(env, d);
        return;
    }

    int status = pyrowave_decoder_decode_cpu_buffer_synchronous(d->codec, &d->planes);
    if (status != PYROWAVE_SUCCESS) {
        status_error(env, "PyroWave decode/readback failed", status);
        return;
    }
    ANativeWindow_Buffer buffer;
    status = ANativeWindow_lock(d->window, &buffer, NULL);
    if (status != 0) {
        status_error(env, "Could not lock Android Surface", status);
        return;
    }
    int valid = buffer.bits && buffer.format == WINDOW_FORMAT_RGBA_8888 &&
                buffer.width == d->planes.width && buffer.height == d->planes.height && buffer.stride >= buffer.width;
    if (valid) render_cpu(&d->planes, &buffer);
    status = ANativeWindow_unlockAndPost(d->window);
    if (!valid) io_error(env, "Surface returned unexpected buffer geometry or format");
    else if (status != 0) status_error(env, "Could not post decoded frame", status);
}

JNIEXPORT jboolean JNICALL Java_org_pyrowave_usbdisplay_Decoder_isGpuPath(
        JNIEnv *env, jclass type, jlong handle) {
    (void)env;
    (void)type;
    Decoder *d = (Decoder *)(intptr_t)handle;
    return (d && d->use_gpu_path) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_org_pyrowave_usbdisplay_Decoder_notifySurfaceChanged(
        JNIEnv *env, jclass type, jlong handle) {
    (void)env;
    (void)type;
    Decoder *d = (Decoder *)(intptr_t)handle;
    if (d) atomic_store(&d->surface_changed, 1);
}

JNIEXPORT void JNICALL Java_org_pyrowave_usbdisplay_Decoder_setColorConfig(
        JNIEnv *env, jclass type, jlong handle, jint gamut, jint gamma, jint hdr_max_nits) {
    (void)env;
    (void)type;
    int g = (gamut == 1) ? 1 : 0;
    int gm = (gamma == 1) ? 1 : 0;
    int nits = (hdr_max_nits > 0) ? hdr_max_nits : 800;
    atomic_store(&g_default_gamut, g);
    atomic_store(&g_default_gamma, gm);
    atomic_store(&g_default_hdr_max_nits, nits);
    Decoder *d = (Decoder *)(intptr_t)handle;
    if (d) {
        int prev_g = atomic_exchange(&d->color_gamut, g);
        atomic_store(&d->gamma_mode, gm);
        int prev_nits = atomic_exchange(&d->hdr_max_nits, nits);
        if (prev_g != g && !d->hdr) {
            atomic_store(&d->color_recreate, 1);
        }
        if (prev_nits != nits && d->hdr) {
            atomic_store(&d->hdr_meta_dirty, 1);
        }
    }
}

JNIEXPORT jstring JNICALL Java_org_pyrowave_usbdisplay_Decoder_queryDeviceInfo(
        JNIEnv *env, jclass type, jobject surface) {
    (void)type;
    char out[512];
    snprintf(out, sizeof(out), "Vulkan: 探测失败");

    uint32_t inst_ver = VK_API_VERSION_1_0;
    vkEnumerateInstanceVersion(&inst_ver);

    uint32_t iext_count = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &iext_count, NULL);
    VkExtensionProperties *iexts = calloc(iext_count ? iext_count : 1, sizeof(*iexts));
    if (iexts && iext_count > 0) {
        vkEnumerateInstanceExtensionProperties(NULL, &iext_count, iexts);
    }
    int has_cs = (iexts && has_ext(iexts, iext_count, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) ? 1 : 0;
    free(iexts);

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "usb-display-probe",
        .apiVersion = inst_ver > VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : inst_ver,
    };
    const char *exts[3];
    uint32_t n_ext = 0;
    exts[n_ext++] = VK_KHR_SURFACE_EXTENSION_NAME;
    exts[n_ext++] = VK_KHR_ANDROID_SURFACE_EXTENSION_NAME;
    if (has_cs) exts[n_ext++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME;
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
        .enabledExtensionCount = n_ext,
        .ppEnabledExtensionNames = exts,
    };
    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) {
        return (*env)->NewStringUTF(env, out);
    }

    uint32_t gpu_count = 0;
    vkEnumeratePhysicalDevices(inst, &gpu_count, NULL);
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props = {0};
    if (gpu_count > 0) {
        VkPhysicalDevice gpus[8];
        if (gpu_count > 8) gpu_count = 8;
        vkEnumeratePhysicalDevices(inst, &gpu_count, gpus);
        phys = gpus[0];
        vkGetPhysicalDeviceProperties(phys, &props);
    }

    int hdr10_10bit = 0, hdr10_fp16 = 0, has_mailbox = 0, has_r16 = 0;
    if (phys) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(phys, VK_FORMAT_R16_UNORM, &fp);
        if ((fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) &&
            (fp.optimalTilingFeatures & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))) {
            has_r16 = 1;
        }
    }

    ANativeWindow *win = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    VkSurfaceKHR vk_surf = VK_NULL_HANDLE;
    if (win && phys) {
        VkAndroidSurfaceCreateInfoKHR sci = {
            .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
            .window = win,
        };
        if (vkCreateAndroidSurfaceKHR(inst, &sci, NULL, &vk_surf) == VK_SUCCESS) {
            uint32_t fc = 0;
            vkGetPhysicalDeviceSurfaceFormatsKHR(phys, vk_surf, &fc, NULL);
            if (fc > 0) {
                VkSurfaceFormatKHR fmts[64];
                if (fc > 64) fc = 64;
                vkGetPhysicalDeviceSurfaceFormatsKHR(phys, vk_surf, &fc, fmts);
                for (uint32_t i = 0; i < fc; i++) {
                    if (fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) {
                        if (fmts[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) hdr10_10bit = 1;
                        if (fmts[i].format == VK_FORMAT_R16G16B16A16_SFLOAT) hdr10_fp16 = 1;
                    }
                }
            }
            uint32_t pc = 0;
            vkGetPhysicalDeviceSurfacePresentModesKHR(phys, vk_surf, &pc, NULL);
            if (pc > 0) {
                VkPresentModeKHR pms[16];
                if (pc > 16) pc = 16;
                vkGetPhysicalDeviceSurfacePresentModesKHR(phys, vk_surf, &pc, pms);
                for (uint32_t i = 0; i < pc; i++) {
                    if (pms[i] == VK_PRESENT_MODE_MAILBOX_KHR) has_mailbox = 1;
                }
            }
            vkDestroySurfaceKHR(inst, vk_surf, NULL);
        }
    }
    if (win) ANativeWindow_release(win);
    vkDestroyInstance(inst, NULL);

    uint32_t api = props.apiVersion ? props.apiVersion : inst_ver;
    const char *hdr_vk = hdr10_10bit ? "原生 10-bit PQ (A2B10G10R10)" :
                         hdr10_fp16  ? "原生 FP16 PQ (RGBA16F)" : "不支持 (自动 Tone-Map 回落 SDR)";
    snprintf(out, sizeof(out),
             "GPU: %s (Vulkan %u.%u)\nVulkan HDR10 输出: %s\n解码管线: Full Range 0-255/0-1023 · %s · %s",
             props.deviceName[0] ? props.deviceName : "Unknown",
             VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api),
             hdr_vk,
             has_r16 ? "16-bit 平面就绪" : "8-bit 平面",
             has_mailbox ? "MAILBOX 低延迟" : "FIFO");
    return (*env)->NewStringUTF(env, out);
}

static int64_t bench_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t va = *(const uint32_t *)a;
    uint32_t vb = *(const uint32_t *)b;
    return (va > vb) - (va < vb);
}

typedef struct {
    uint32_t off;
    uint32_t len;
} BenchPacket;

typedef struct {
    VkImage planes[3];
    VkDeviceMemory plane_mem[3];
    pyrowave_gpu_buffers gpu_buffers;
    VkCommandPool cmd_pool;
    VkCommandBuffer cmd;
    VkFence fence;
} BenchSlot;

static int bench_submit_pipelined(
        VkDevice vk_device, VkQueue vk_queue, BenchSlot *slot,
        pyrowave_device pw_dev, pyrowave_decoder codec,
        const uint8_t *body, const BenchPacket *pkts, size_t pkt_count,
        bool fragment_path, int check_ready) {
    if (vkWaitForFences(vk_device, 1, &slot->fence, VK_TRUE, VK_WAIT_TIMEOUT_NS) != VK_SUCCESS) return 0;
    if (vkResetFences(vk_device, 1, &slot->fence) != VK_SUCCESS) return 0;
    if (vkResetCommandPool(vk_device, slot->cmd_pool, 0) != VK_SUCCESS) return 0;

    pyrowave_decoder_clear(codec);
    for (size_t i = 0; i < pkt_count; i++) {
        if (pyrowave_decoder_push_packet(codec, body + pkts[i].off, pkts[i].len) != PYROWAVE_SUCCESS) {
            return 0;
        }
    }
    if (check_ready && !pyrowave_decoder_decode_is_ready(codec, false)) return 0;

    VkCommandBufferBeginInfo cbbi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vkBeginCommandBuffer(slot->cmd, &cbbi) != VK_SUCCESS) return 0;

    if (record_decode_gpu_frame(slot->cmd, pw_dev, codec, slot->planes, &slot->gpu_buffers, fragment_path) != PYROWAVE_SUCCESS) {
        vkEndCommandBuffer(slot->cmd);
        return 0;
    }

    if (vkEndCommandBuffer(slot->cmd) != VK_SUCCESS) return 0;

    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &slot->cmd,
    };
    if (vkQueueSubmit(vk_queue, 1, &si, slot->fence) != VK_SUCCESS) return 0;
    return 1;
}

JNIEXPORT jlongArray JNICALL Java_org_pyrowave_usbdisplay_Decoder_benchmarkFrame(
        JNIEnv *env, jclass type, jint width, jint height, jint chroma,
        jint color_mode, jbyteArray frame_body, jint duration_ms) {
    (void)type;
    jlong out_vals[5] = { 0, 0, 0, 0, 0 };
    jlongArray result = (*env)->NewLongArray(env, 5);
    if (!result) return NULL;

    int subsample = (chroma == 0);
    int hdr = (color_mode == 1);
    jsize body_len = frame_body ? (*env)->GetArrayLength(env, frame_body) : 0;
    if (!frame_body || width < 16 || width > 4096 || height < 16 || height > 4096 ||
        width * height > 3840 * 2160 || chroma < 0 || chroma > 1 ||
        (subsample && ((width | height) & 1)) || color_mode < 0 || color_mode > 1 ||
        body_len < 12 || body_len > FRAME_LIMIT) {
        LOGW("Benchmark rejected invalid params: %dx%d chroma=%d hdr=%d body=%d",
             width, height, chroma, color_mode, (int)body_len);
        (*env)->SetLongArrayRegion(env, result, 0, 5, out_vals);
        return result;
    }
    if (duration_ms < 100) duration_ms = 100;
    if (duration_ms > 30000) duration_ms = 30000;

    uint8_t *body = malloc((size_t)body_len);
    BenchPacket *pkts = NULL;
    size_t pkt_count = 0, pkt_cap = 0;
    uint32_t *frame_us = NULL;

    VkInstance vk_instance = VK_NULL_HANDLE;
    VkPhysicalDevice vk_phys = VK_NULL_HANDLE;
    VkDevice vk_device = VK_NULL_HANDLE;
    VkQueue vk_queue = VK_NULL_HANDLE;
    uint32_t queue_family = UINT32_MAX;
    pyrowave_device pw_dev = NULL;
    pyrowave_decoder codec = NULL;
    BenchSlot slots[BENCH_SLOTS];
    memset(slots, 0, sizeof(slots));

    if (!body) goto cleanup;
    (*env)->GetByteArrayRegion(env, frame_body, 0, body_len, (jbyte *)body);
    if ((*env)->ExceptionCheck(env)) goto cleanup;

    // Parse and validate PWD1 frame body once.
    {
        size_t rem = (size_t)body_len;
        size_t pos = 0;
        Frame frame = { .sequence = -1 };
        while (rem >= 4) {
            uint32_t n = ((uint32_t)body[pos] << 24) | ((uint32_t)body[pos + 1] << 16) |
                         ((uint32_t)body[pos + 2] << 8) | body[pos + 3];
            pos += 4;
            rem -= 4;
            if (n < 8 || n > rem || (n & 3) ||
                !valid_packet_dims(width, height, subsample, &frame, body + pos, n)) {
                LOGW("Benchmark invalid packet at off=%zu len=%u", pos, n);
                goto cleanup;
            }
            if (pkt_count == pkt_cap) {
                size_t new_cap = pkt_cap ? pkt_cap * 2 : 64;
                BenchPacket *np = realloc(pkts, new_cap * sizeof(*pkts));
                if (!np) goto cleanup;
                pkts = np;
                pkt_cap = new_cap;
            }
            pkts[pkt_count++] = (BenchPacket){ .off = (uint32_t)pos, .len = n };
            pos += n;
            rem -= n;
        }
        if (rem != 0 || !frame.has_start || pkt_count == 0) {
            LOGW("Benchmark incomplete frame (rem=%zu, has_start=%d, pkts=%zu)",
                 rem, frame.has_start, pkt_count);
            goto cleanup;
        }
    }

    // Create headless Vulkan instance & device (no surface / swapchain required).
    uint32_t inst_ver = VK_API_VERSION_1_1;
    vkEnumerateInstanceVersion(&inst_ver);
    if (inst_ver < VK_API_VERSION_1_1) goto cleanup;
    if (inst_ver > VK_API_VERSION_1_3) inst_ver = VK_API_VERSION_1_3;

    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "usb-display-bench",
        .apiVersion = inst_ver,
    };
    VkInstanceCreateInfo inst_ci = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app_info,
    };
    if (vkCreateInstance(&inst_ci, NULL, &vk_instance) != VK_SUCCESS) goto cleanup;

    uint32_t eff_api = VK_API_VERSION_1_1;
    if (!select_physical_device(vk_instance, VK_NULL_HANDLE, inst_ver,
                                &vk_phys, &queue_family, &eff_api)) {
        goto cleanup;
    }

    VkFeatureChain features;
    const char *dev_exts[MAX_DEV_EXTS];
    uint32_t n_ext = 0;
    if (!build_device_features_and_exts(vk_phys, eff_api, false,
                                        &features, dev_exts, &n_ext, NULL)) {
        goto cleanup;
    }

    float queue_prio = 1.0f;
    VkDeviceQueueCreateInfo queue_ci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = queue_family,
        .queueCount = 1,
        .pQueuePriorities = &queue_prio,
    };
    VkDeviceCreateInfo dev_ci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &features.feat2,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &queue_ci,
        .enabledExtensionCount = n_ext,
        .ppEnabledExtensionNames = dev_exts,
    };
    if (vkCreateDevice(vk_phys, &dev_ci, NULL, &vk_device) != VK_SUCCESS) goto cleanup;
    vkGetDeviceQueue(vk_device, queue_family, 0, &vk_queue);

    pyrowave_device_create_queue_info pw_queue = {
        .queue = vk_queue,
        .familyIndex = queue_family,
        .index = 0,
    };
    pyrowave_device_create_info pw_dev_ci = {
        .GetInstanceProcAddr = vkGetInstanceProcAddr,
        .instance = vk_instance,
        .physical_device = vk_phys,
        .device = vk_device,
        .instance_create_info = &inst_ci,
        .device_create_info = &dev_ci,
        .queue_info = &pw_queue,
        .queue_info_count = 1,
    };
    if (pyrowave_create_device(&pw_dev_ci, &pw_dev) != PYROWAVE_SUCCESS) goto cleanup;

    bool fragment_path = width >= 256 && height >= 256 &&
                         pyrowave_decoder_device_prefers_fragment_path(pw_dev);
    pyrowave_device_set_queue_type(pw_dev, fragment_path ? VK_QUEUE_GRAPHICS_BIT : VK_QUEUE_COMPUTE_BIT);

    pyrowave_decoder_create_info dec_ci = {
        .device = pw_dev,
        .width = width,
        .height = height,
        .chroma = subsample ? PYROWAVE_CHROMA_SUBSAMPLING_420 : PYROWAVE_CHROMA_SUBSAMPLING_444,
        .fragment_path = fragment_path,
    };
    if (pyrowave_decoder_create(&dec_ci, &codec) != PYROWAVE_SUCCESS) goto cleanup;
    pyrowave_decoder_set_output_view_cache(codec, true);

    VkImageUsageFlags plane_usage = VK_IMAGE_USAGE_SAMPLED_BIT |
        (fragment_path ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_STORAGE_BIT);
    VkImageLayout decode_layout = fragment_path ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    VkFormat plane_format = choose_plane_format(vk_phys, hdr, fragment_path);

    // Allocate 2 double-buffered slots matching draw_gpu for sustained pipelined GPU throughput.
    for (int s = 0; s < BENCH_SLOTS; s++) {
        BenchSlot *slot = &slots[s];
        for (int p = 0; p < 3; p++) {
            uint32_t pw = (uint32_t)(p == 0 ? width : (width >> subsample));
            uint32_t ph = (uint32_t)(p == 0 ? height : (height >> subsample));
            if (!create_plane_image(vk_device, vk_phys, pw, ph, plane_format,
                                    plane_usage, decode_layout,
                                    &slot->planes[p], &slot->plane_mem[p],
                                    &slot->gpu_buffers.planes[p])) {
                goto cleanup;
            }
        }

        VkCommandPoolCreateInfo cpci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
            .queueFamilyIndex = queue_family,
        };
        if (vkCreateCommandPool(vk_device, &cpci, NULL, &slot->cmd_pool) != VK_SUCCESS) goto cleanup;

        VkCommandBufferAllocateInfo cbai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = slot->cmd_pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        if (vkAllocateCommandBuffers(vk_device, &cbai, &slot->cmd) != VK_SUCCESS) goto cleanup;

        VkFenceCreateInfo fci = {
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
            .flags = VK_FENCE_CREATE_SIGNALED_BIT,
        };
        if (vkCreateFence(vk_device, &fci, NULL, &slot->fence) != VK_SUCCESS) goto cleanup;
    }

    // Run 3 warmup frames to compile pipelines and ramp GPU DVFS clocks, then drain cleanly.
    for (int w = 0; w < 3; w++) {
        if (!bench_submit_pipelined(vk_device, vk_queue, &slots[w % BENCH_SLOTS],
                                    pw_dev, codec, body, pkts, pkt_count,
                                    fragment_path, w == 0)) {
            goto cleanup;
        }
    }
    vkDeviceWaitIdle(vk_device);

    const uint32_t MAX_FRAMES = 2000;
    const uint32_t MIN_FRAMES = 5;
    frame_us = malloc(MAX_FRAMES * sizeof(*frame_us));
    if (!frame_us) goto cleanup;

    uint32_t frames = 0;
    int64_t loop_start_ns = bench_now_ns();
    int64_t deadline_ns = loop_start_ns + (int64_t)duration_ms * 1000000LL;

    while (frames < MAX_FRAMES && (frames < MIN_FRAMES || bench_now_ns() < deadline_ns)) {
        int64_t t0 = bench_now_ns();
        BenchSlot *slot = &slots[frames % BENCH_SLOTS];
        if (!bench_submit_pipelined(vk_device, vk_queue, slot,
                                    pw_dev, codec, body, pkts, pkt_count,
                                    fragment_path, 0)) {
            goto cleanup;
        }
        int64_t t1 = bench_now_ns();
        uint64_t us = (t1 > t0) ? (uint64_t)((t1 - t0) / 1000LL) : 1;
        frame_us[frames++] = (us > UINT32_MAX) ? UINT32_MAX : (uint32_t)us;
    }
    vkDeviceWaitIdle(vk_device);
    int64_t loop_end_ns = bench_now_ns();

    uint64_t total_ns = (loop_end_ns > loop_start_ns) ? (uint64_t)(loop_end_ns - loop_start_ns) : 1000ULL;
    uint64_t elapsed_ms = total_ns / 1000000ULL;
    if (elapsed_ms == 0) elapsed_ms = 1;

    uint64_t avg_us64 = (total_ns / 1000ULL) / frames;
    uint32_t avg_us = (avg_us64 > UINT32_MAX) ? UINT32_MAX : (uint32_t)avg_us64;
    qsort(frame_us, frames, sizeof(*frame_us), cmp_u32);
    size_t p95_idx = (frames * 95 + 99) / 100;
    if (p95_idx > 0) p95_idx--;
    if (p95_idx >= frames) p95_idx = frames - 1;
    uint32_t p95_us = frame_us[p95_idx];

    out_vals[0] = 1;
    out_vals[1] = (jlong)(frames > 65535 ? 65535 : frames);
    out_vals[2] = (jlong)(elapsed_ms > UINT32_MAX ? UINT32_MAX : elapsed_ms);
    out_vals[3] = (jlong)avg_us;
    out_vals[4] = (jlong)p95_us;
    LOGI("Vulkan benchmark (2-slot): %dx%d %s %s (%s, frag=%d) -> %u frames in %llu ms (avg=%u us, p95=%u us)",
         width, height, subsample ? "4:2:0" : "4:4:4", hdr ? "HDR10" : "SDR",
         plane_format == VK_FORMAT_R16_UNORM ? "R16" : "R8", (int)fragment_path,
         frames, (unsigned long long)elapsed_ms, avg_us, p95_us);

cleanup:
    if (vk_device) vkDeviceWaitIdle(vk_device);
    if (codec) pyrowave_decoder_destroy(codec);
    if (pw_dev) pyrowave_device_destroy(pw_dev);
    if (vk_device) {
        for (int s = 0; s < BENCH_SLOTS; s++) {
            if (slots[s].fence) vkDestroyFence(vk_device, slots[s].fence, NULL);
            if (slots[s].cmd_pool) vkDestroyCommandPool(vk_device, slots[s].cmd_pool, NULL);
            for (int p = 0; p < 3; p++) {
                if (slots[s].planes[p]) vkDestroyImage(vk_device, slots[s].planes[p], NULL);
                if (slots[s].plane_mem[p]) vkFreeMemory(vk_device, slots[s].plane_mem[p], NULL);
            }
        }
        vkDestroyDevice(vk_device, NULL);
    }
    if (vk_instance) vkDestroyInstance(vk_instance, NULL);
    free(frame_us);
    free(pkts);
    free(body);

    (*env)->SetLongArrayRegion(env, result, 0, 5, out_vals);
    return result;
}

JNIEXPORT void JNICALL Java_org_pyrowave_usbdisplay_Decoder_close(JNIEnv *env, jclass type, jlong handle) {
    (void)env;
    (void)type;
    destroy((Decoder *)(intptr_t)handle);
}
