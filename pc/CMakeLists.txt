cmake_minimum_required(VERSION 3.22)
cmake_policy(SET CMP0091 NEW)
project(usb_display_pc LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    # Statically link MSVC C/C++ runtime (/MT) so pyrowave_core.dll has zero dependency on
    # MSVCP140.dll / VCRUNTIME140.dll (works on fresh Windows 10/11 without VC++ Redistributable).
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(NOT WIN32)
    message(FATAL_ERROR "usb-display-pc targets Windows (DXGI Desktop Duplication + Vulkan PyroWave)")
endif()

# ---- Vendored PyroWave 1.0.0 static library (matches Android APK codec) ----
set(PW_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pyrowave")
set(PW_DIR "${PW_ROOT}/src")
set(GRANITE_DIR "${PW_DIR}/Granite")

set(PYROWAVE_SOURCES
    "${PW_DIR}/pyrowave_c.cpp"
    "${PW_DIR}/pyrowave_common.cpp"
    "${PW_DIR}/pyrowave_decoder.cpp"
    "${PW_DIR}/pyrowave_encoder.cpp"
    "${GRANITE_DIR}/video/scaler.cpp"
    "${PW_ROOT}/volk_platform.c"
    "${GRANITE_DIR}/math/aabb.cpp"
    "${GRANITE_DIR}/math/frustum.cpp"
    "${GRANITE_DIR}/math/interpolation.cpp"
    "${GRANITE_DIR}/math/math.cpp"
    "${GRANITE_DIR}/math/muglm/muglm.cpp"
    "${GRANITE_DIR}/math/transforms.cpp"
    "${GRANITE_DIR}/util/aligned_alloc.cpp"
    "${GRANITE_DIR}/util/arena_allocator.cpp"
    "${GRANITE_DIR}/util/cli_parser.cpp"
    "${GRANITE_DIR}/util/dynamic_library.cpp"
    "${GRANITE_DIR}/util/environment.cpp"
    "${GRANITE_DIR}/util/logging.cpp"
    "${GRANITE_DIR}/util/message_queue.cpp"
    "${GRANITE_DIR}/util/slab_allocator.cpp"
    "${GRANITE_DIR}/util/string_helpers.cpp"
    "${GRANITE_DIR}/util/thread_id.cpp"
    "${GRANITE_DIR}/util/thread_name.cpp"
    "${GRANITE_DIR}/util/thread_priority.cpp"
    "${GRANITE_DIR}/util/timeline_trace_file.cpp"
    "${GRANITE_DIR}/util/timer.cpp"
    "${GRANITE_DIR}/vulkan/breadcrumbs.cpp"
    "${GRANITE_DIR}/vulkan/buffer.cpp"
    "${GRANITE_DIR}/vulkan/buffer_pool.cpp"
    "${GRANITE_DIR}/vulkan/command_buffer.cpp"
    "${GRANITE_DIR}/vulkan/command_pool.cpp"
    "${GRANITE_DIR}/vulkan/context.cpp"
    "${GRANITE_DIR}/vulkan/cookie.cpp"
    "${GRANITE_DIR}/vulkan/descriptor_set.cpp"
    "${GRANITE_DIR}/vulkan/device.cpp"
    "${GRANITE_DIR}/vulkan/event_manager.cpp"
    "${GRANITE_DIR}/vulkan/fence.cpp"
    "${GRANITE_DIR}/vulkan/fence_manager.cpp"
    "${GRANITE_DIR}/vulkan/image.cpp"
    "${GRANITE_DIR}/vulkan/indirect_layout.cpp"
    "${GRANITE_DIR}/vulkan/memory_allocator.cpp"
    "${GRANITE_DIR}/vulkan/pipeline_cache.cpp"
    "${GRANITE_DIR}/vulkan/pipeline_event.cpp"
    "${GRANITE_DIR}/vulkan/query_pool.cpp"
    "${GRANITE_DIR}/vulkan/render_pass.cpp"
    "${GRANITE_DIR}/vulkan/renderdoc_capture.cpp"
    "${GRANITE_DIR}/vulkan/rtas.cpp"
    "${GRANITE_DIR}/vulkan/sampler.cpp"
    "${GRANITE_DIR}/vulkan/semaphore.cpp"
    "${GRANITE_DIR}/vulkan/semaphore_manager.cpp"
    "${GRANITE_DIR}/vulkan/shader.cpp"
    "${GRANITE_DIR}/vulkan/texture/texture_format.cpp"
    "${GRANITE_DIR}/vulkan/wsi.cpp"
    "${GRANITE_DIR}/vulkan/wsi_dxgi.cpp"
    "${GRANITE_DIR}/vulkan/wsi_pacer.cpp"
)

add_library(pyrowave STATIC ${PYROWAVE_SOURCES})
target_include_directories(pyrowave
    PUBLIC
        "${PW_DIR}"
        "${GRANITE_DIR}/third_party/khronos/vulkan-headers/include"
    PRIVATE
        "${PW_DIR}/shaders"
        "${GRANITE_DIR}/video"
        "${GRANITE_DIR}/vulkan"
        "${GRANITE_DIR}/util"
        "${GRANITE_DIR}/math"
        "${GRANITE_DIR}/application/global"
        "${GRANITE_DIR}/third_party/volk"
        "${GRANITE_DIR}/third_party/renderdoc"
)
target_compile_definitions(pyrowave
    PRIVATE
        GRANITE_SHIPPING
        GRANITE_RENDERDOC_CAPTURE
        PYROWAVE_PRECISION=1
        HAVE_WSI_DXGI_INTEROP
        _CRT_SECURE_NO_WARNINGS
)
if(MSVC)
    target_compile_options(pyrowave PRIVATE /wd4267 /wd4244 /wd4309 /wd4005 /wd4996 /EHsc)
endif()
target_link_libraries(pyrowave PUBLIC dxgi)

# ---- Native Core DLL (P/Invoked directly by WinUI 3 NativeAOT) ----
add_library(pyrowave_core SHARED
    src/pw_core.cpp
    src/adb.cpp
    src/audio.cpp
    src/control.cpp
    src/evdev_grab.cpp
    src/input_inject.cpp
    src/pwd1.cpp
    src/capture.cpp
    src/encoder.cpp
    src/virtual_display.cpp
)
target_include_directories(pyrowave_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(pyrowave_core PRIVATE
    PW_CORE_EXPORTS
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS
)
if(MSVC)
    target_compile_options(pyrowave_core PRIVATE /W4 /EHsc /utf-8)
endif()
target_link_libraries(pyrowave_core PRIVATE
    pyrowave
    d3d11
    dxgi
    d3dcompiler
    ws2_32
    winmm
    setupapi
    ole32
)

# ---- Thin CLI wrapper over pyrowave_core.dll (for command-line testing/debugging) ----
add_executable(usb-display-pc
    src/main.cpp
)
target_compile_definitions(usb-display-pc PRIVATE
    UNICODE
    _UNICODE
    NOMINMAX
    WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS
)
if(MSVC)
    target_compile_options(usb-display-pc PRIVATE /W4 /EHsc /utf-8)
endif()
target_link_libraries(usb-display-pc PRIVATE
    pyrowave_core
)
