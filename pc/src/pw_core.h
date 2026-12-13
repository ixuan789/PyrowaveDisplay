#pragma once
#include <stdint.h>

#ifdef PW_CORE_EXPORTS
#define PW_CORE_API __declspec(dllexport)
#else
#define PW_CORE_API __declspec(dllimport)
#endif
#define PW_CALL __cdecl

#define PW_CORE_ABI_VERSION 4u

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PwSession* PwSessionHandle;

typedef enum PwErrorCode {
    PW_OK                  =  0,
    PW_ERR_INVALID_ARG     = -1,
    PW_ERR_ABI_MISMATCH    = -2,
    PW_ERR_ALREADY_RUNNING = -3,
    PW_ERR_NOT_RUNNING     = -4,
    PW_ERR_NOT_CONNECTED   = -5,
    PW_ERR_CANCELLED       = -6,
    PW_ERR_INTERNAL        = -7
} PwErrorCode;

typedef enum PwSessionState {
    PW_STATE_IDLE         = 0,
    PW_STATE_STARTING     = 1,
    PW_STATE_CONNECTING   = 2,
    PW_STATE_STREAMING    = 3,
    PW_STATE_RECONNECTING = 4,
    PW_STATE_STOPPING     = 5,
    PW_STATE_STOPPED      = 6,
    PW_STATE_ERROR        = 7
} PwSessionState;

typedef enum PwLogLevel {
    PW_LOG_DEBUG = 0,
    PW_LOG_INFO  = 1,
    PW_LOG_WARN  = 2,
    PW_LOG_ERROR = 3
} PwLogLevel;

typedef enum PwVddBackend {
    PW_VDD_AUTO     = 0,
    PW_VDD_SUNSHINE = 1,
    PW_VDD_SUDOVDA  = 2
} PwVddBackend;

typedef enum PwSessionMode {
    PW_SESSION_VIDEO             = 0, /* Extended virtual display or mirror primary */
    PW_SESSION_AUDIO_ONLY        = 1, /* Headless 48kHz lossless audio (background/lock-screen) */
    PW_SESSION_AUDIO_PERIPHERALS = 2  /* Headless audio + background/lock-screen peripheral grab */
} PwSessionMode;

/* ---- 1. Host capability probing ---- */

typedef struct PwDisplayInfo {
    uint32_t struct_size;
    int32_t  index;
    int32_t  width;
    int32_t  height;
    int32_t  left;
    int32_t  top;
    uint8_t  is_primary;
    uint8_t  hdr_active;
    uint8_t  _pad[2];
    char     output_name_utf8[64];
    char     adapter_name_utf8[128];
} PwDisplayInfo;

typedef struct PwAudioDeviceInfo {
    uint32_t struct_size;
    uint8_t  is_default;
    uint8_t  _pad[3];
    char     id_utf8[128];
    char     name_utf8[256];
} PwAudioDeviceInfo;

typedef struct PwGpuAdapterInfo {
    uint32_t struct_size;
    int32_t  index;
    uint32_t luid_low;
    int32_t  luid_high;
    uint32_t vendor_id;
    uint32_t device_id;
    uint64_t dedicated_vram_bytes;
    uint32_t output_count;
    uint8_t  has_primary_display;
    uint8_t  _pad[3];
    char     name_utf8[128];
} PwGpuAdapterInfo;

typedef struct PwVddStatus {
    uint32_t struct_size;
    uint8_t  sunshine_present;
    uint8_t  sunshine_openable;
    uint8_t  sudovda_present;
    uint8_t  sudovda_openable;
    uint32_t sunshine_error;
    uint32_t sudovda_error;
} PwVddStatus;

typedef void (PW_CALL *PwDisplayCallback)(const PwDisplayInfo* info, void* user_data);
typedef void (PW_CALL *PwAudioDeviceCallback)(const PwAudioDeviceInfo* info, void* user_data);
typedef void (PW_CALL *PwGpuAdapterCallback)(const PwGpuAdapterInfo* info, void* user_data);

PW_CORE_API uint32_t PW_CALL pw_core_abi_version(void);
PW_CORE_API int32_t  PW_CALL pw_probe_displays(PwDisplayCallback cb, void* user_data);
PW_CORE_API int32_t  PW_CALL pw_probe_audio_devices(PwAudioDeviceCallback cb, void* user_data);
PW_CORE_API int32_t  PW_CALL pw_probe_gpu_adapters(PwGpuAdapterCallback cb, void* user_data);
PW_CORE_API int32_t  PW_CALL pw_probe_vdd_status(PwVddStatus* out_status);

/* ---- 2. Session configuration, strongly-typed callbacks & lifecycle ---- */

typedef struct PwTelemetry {
    uint32_t struct_size;
    uint32_t out_width;
    uint32_t out_height;
    uint8_t  is_hdr;
    uint8_t  is_gpu_interop;
    uint8_t  exclusive_mode; /* 0=off, 1=Layer1, 2=Layer2 evdev */
    uint8_t  _pad;
    double   enc_ms;
    double   link_ms;
    double   dec_ms;
    double   total_ms;
    double   fps;
    double   mbps;
    double   enc_load;
    double   dec_load;
} PwTelemetry;

typedef void (PW_CALL *PwTelemetryCallback)(const PwTelemetry* telemetry, void* user_data);
typedef void (PW_CALL *PwStateCallback)(int32_t state, int32_t error_code, const char* message_utf8, void* user_data);
typedef void (PW_CALL *PwLogCallback)(int32_t level, const char* message_utf8, void* user_data);

typedef struct PwSessionCallbacks {
    uint32_t            struct_size;
    uint32_t            _pad;
    PwTelemetryCallback on_telemetry;
    PwStateCallback     on_state_changed;
    PwLogCallback       on_log;
    void*               user_data;
} PwSessionCallbacks;

typedef struct PwSessionConfig {
    uint32_t    struct_size;
    uint32_t    _pad0;
    const char* serial_utf8;        /* nullable (single USB device -d) */
    const char* adb_exe_utf8;       /* nullable (default "adb.exe") */
    const char* pw_input_grab_utf8; /* nullable (default: search next to DLL/exe) */
    const char* device_name_utf8;   /* Virtual display EDID name */
    const char* device_guid_utf8;   /* Stable UUID string, nullable */
    const char* audio_device_utf8;  /* Substring filter, empty = default output */
    const char* host_utf8;          /* nullable (default "127.0.0.1") */

    uint16_t    port;               /* 0 = default 47100 (audio+1, control+2) */
    uint16_t    hdr_max_nits;       /* 0 = default 1000 */
    int32_t     display_index;
    int32_t     width;
    int32_t     height;
    int32_t     fps;
    int32_t     frame_kb;           /* >0 overrides bitrate_mbps */
    uint32_t    phys_width_mm;
    uint32_t    phys_height_mm;
    int32_t     vdd_backend;        /* PwVddBackend */
    int32_t     hdr_mode;           /* 0=auto, 1=force HDR10, -1=force SDR */
    int32_t     max_in_flight;      /* 1 or 2 */
    double      bitrate_mbps;

    uint8_t     chroma444;          /* 0/1 */
    uint8_t     use_virtual;        /* 0/1 */
    uint8_t     portrait;           /* 0/1 */
    uint8_t     native_res;         /* 0/1 */
    uint8_t     use_adb;            /* 0/1 */
    uint8_t     launch_app;         /* 0/1 */
    uint8_t     force_cpu_upload;   /* 0/1 */
    uint8_t     draw_cursor;        /* 0/1 */
    uint8_t     force_linear;       /* 0/1 */
    uint8_t     test_pattern;       /* 0/1 */
    uint8_t     enable_audio;       /* 0/1 */
    uint8_t     orientation;        /* 0=auto,1=land,2=port,3=rev-land,4=rev-port */
    uint8_t     input_mask;         /* bit0..4: Touch/Stylus/Kbd/Mouse/Gamepad */
    uint8_t     color_gamut;        /* 0=standard, 1=wide */
    uint8_t     gamma_mode;         /* 0=standard, 1=2.2 */
    uint8_t     has_gpu_luid;       /* 0=auto (primary display GPU), 1=use gpu_luid_* */
    uint32_t    gpu_luid_low;
    int32_t     gpu_luid_high;
    uint16_t    audio_buffer_ms;    /* 0 = default 100 ms, clamped 15..200 ms */
    uint8_t     session_mode;       /* PwSessionMode: 0=video, 1=audio-only, 2=audio+peripherals */
    uint8_t     _pad_audio;
    uint32_t    _pad_end;
} PwSessionConfig;

PW_CORE_API PwSessionHandle PW_CALL pw_session_create(const PwSessionConfig* cfg, const PwSessionCallbacks* cbs);
PW_CORE_API int32_t         PW_CALL pw_session_start(PwSessionHandle session);
PW_CORE_API int32_t         PW_CALL pw_session_stop(PwSessionHandle session);
PW_CORE_API void            PW_CALL pw_session_destroy(PwSessionHandle session);
PW_CORE_API int32_t         PW_CALL pw_session_get_state(PwSessionHandle session);

/* ---- 3. Live hot-updates without reconnecting (thread-safe) ---- */

PW_CORE_API int32_t PW_CALL pw_session_set_orientation(PwSessionHandle session, uint8_t orientation);
PW_CORE_API int32_t PW_CALL pw_session_set_input_mask(PwSessionHandle session, uint8_t input_mask);
PW_CORE_API int32_t PW_CALL pw_session_set_color_config(PwSessionHandle session, uint8_t color_gamut, uint8_t gamma_mode, uint16_t hdr_max_nits);
PW_CORE_API int32_t PW_CALL pw_session_set_audio_buffer_ms(PwSessionHandle session, uint16_t buffer_ms);

/* ---- 4. Host encode & device decode benchmarks ---- */

typedef struct PwBenchEncodeConfig {
    uint32_t struct_size;
    int32_t  display_index;
    int32_t  hdr_mode;
    uint8_t  force_cpu_upload;
    uint8_t  force_linear;
    uint8_t  has_gpu_luid;
    uint8_t  _pad0;
    uint32_t gpu_luid_low;
    int32_t  gpu_luid_high;
} PwBenchEncodeConfig;

typedef struct PwBenchTierResult {
    uint32_t struct_size;
    int32_t  width;
    int32_t  height;
    int32_t  fps;
    uint8_t  chroma444;
    uint8_t  passed;
    uint8_t  _pad[2];
    double   avg_ms;
    double   budget_ms;
    double   eq_mpix;
    char     id_utf8[32];
} PwBenchTierResult;

typedef void (PW_CALL *PwBenchTierCallback)(const PwBenchTierResult* tier, void* user_data);

PW_CORE_API int32_t PW_CALL pw_bench_encode(
    const PwBenchEncodeConfig* cfg,
    PwBenchTierCallback on_tier,
    const volatile int32_t* cancel_flag,
    void* user_data,
    double* out_max_eq_mpix);

typedef struct PwBenchDecodeConfig {
    uint32_t    struct_size;
    uint32_t    _pad0;
    const char* serial_utf8;
    const char* adb_exe_utf8;
    const char* host_utf8;
    uint16_t    control_port; /* 0 = default 47102 */
    uint16_t    duration_ms;  /* 0 = default 3000 */
    int32_t     display_index;
    int32_t     width;
    int32_t     height;
    int32_t     fps;
    int32_t     hdr_mode;
    uint8_t     chroma444;
    uint8_t     use_adb;
    uint8_t     force_cpu_upload;
    uint8_t     force_linear;
    uint8_t     has_gpu_luid;
    uint8_t     _pad1[3];
    uint32_t    gpu_luid_low;
    int32_t     gpu_luid_high;
} PwBenchDecodeConfig;

typedef struct PwBenchDecodeResult {
    uint32_t struct_size;
    uint32_t frames_decoded;
    uint32_t elapsed_ms;
    uint8_t  ok;
    uint8_t  passed;
    uint8_t  _pad[2];
    double   avg_ms;
    double   p95_ms;
    double   budget_ms;
    double   eq_mpix;
    char     error_utf8[256];
} PwBenchDecodeResult;

PW_CORE_API int32_t PW_CALL pw_bench_decode(
    const PwBenchDecodeConfig* cfg,
    const volatile int32_t* cancel_flag,
    PwBenchDecodeResult* out_result);

#ifdef __cplusplus
}
#endif
