// Thin CLI wrapper around pyrowave_core.dll (pw_core.h) for command-line debugging & testing.
#include "pw_core.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

namespace {

std::atomic<bool> g_cli_stop{false};

BOOL WINAPI cli_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        g_cli_stop.store(true);
        return TRUE;
    }
    return FALSE;
}

void PW_CALL on_display_cb(const PwDisplayInfo *d, void *) {
    std::printf("  [%d] %s  %dx%d  位置(%d,%d)%s%s  GPU: %s\n",
                d->index,
                d->output_name_utf8,
                d->width,
                d->height,
                d->left,
                d->top,
                d->is_primary ? " [主屏]" : "",
                d->hdr_active ? " [HDR]" : "",
                d->adapter_name_utf8);
}

void PW_CALL on_gpu_cb(const PwGpuAdapterInfo *g, void *) {
    std::printf("  [%d] %s  VRAM: %.1f GB  LUID: %08X:%08X  outputs=%u%s\n",
                g->index,
                g->name_utf8,
                static_cast<double>(g->dedicated_vram_bytes) / (1024.0 * 1024.0 * 1024.0),
                g->luid_high,
                g->luid_low,
                g->output_count,
                g->has_primary_display ? " [主屏]" : "");
}

void PW_CALL on_audio_cb(const PwAudioDeviceInfo *a, void *ud) {
    int *idx = static_cast<int *>(ud);
    std::printf("  [%d] %s%s\n", (*idx)++, a->name_utf8, a->is_default ? " [默认]" : "");
}

void PW_CALL on_log_cb(int32_t level, const char *msg, void *) {
    FILE *fp = (level >= PW_LOG_WARN) ? stderr : stdout;
    std::fprintf(fp, "%s\n", msg ? msg : "");
    std::fflush(fp);
}

void PW_CALL on_telemetry_cb(const PwTelemetry *t, void *ud) {
    bool json_mode = *static_cast<bool *>(ud);
    if (json_mode) {
        std::printf(
            "{\"type\":\"telemetry\",\"enc_ms\":%.2f,\"link_ms\":%.2f,\"dec_ms\":%.2f,"
            "\"total_ms\":%.2f,\"fps\":%.1f,\"mbps\":%.1f,\"enc_load\":%.1f,\"dec_load\":%.1f}\n",
            t->enc_ms, t->link_ms, t->dec_ms, t->total_ms, t->fps, t->mbps, t->enc_load, t->dec_load);
    } else {
        std::printf("\r[%ux%u %s %s] %5.1f fps | enc %4.1fms | link %4.1fms | dec %4.1fms | %5.1f Mbps  ",
                    t->out_width, t->out_height,
                    t->is_hdr ? "HDR10" : "SDR",
                    t->is_gpu_interop ? "GPU" : "CPU",
                    t->fps, t->enc_ms, t->link_ms, t->dec_ms, t->mbps);
    }
    std::fflush(stdout);
}

void PW_CALL on_state_cb(int32_t state, int32_t /*err*/, const char *msg, void *ud) {
    auto *done_flag = static_cast<std::atomic<bool> *>(ud);
    if (state == PW_STATE_STOPPED || state == PW_STATE_ERROR) {
        if (msg && msg[0] != '\0') {
            std::fprintf(stderr, "[state=%d] %s\n", state, msg);
        }
        done_flag->store(true);
    }
}

void PW_CALL on_bench_tier_cb(const PwBenchTierResult *r, void *) {
    std::printf(
        "{\"type\":\"bench_tier\",\"id\":\"%s\",\"w\":%d,\"h\":%d,\"fps\":%d,\"chroma\":\"%s\","
        "\"avg_ms\":%.2f,\"budget_ms\":%.2f,\"passed\":%s,\"eq_mpix\":%.1f}\n",
        r->id_utf8, r->width, r->height, r->fps, r->chroma444 ? "4:4:4" : "4:2:0",
        r->avg_ms, r->budget_ms, r->passed ? "true" : "false", r->eq_mpix);
    std::fflush(stdout);
}

void print_usage() {
    std::printf(
        "PyroWave USB Display CLI (thin wrapper over pyrowave_core.dll ABI v%u)\n"
        "用法: usb-display-pc.exe [选项]\n"
        "  --list              列出显示器、虚拟屏驱动与音频设备\n"
        "  --virtual           新建临时虚拟扩展副屏（--vdd auto|sunshine|sudovda）\n"
        "  --display <N>       镜像指定显示器序号\n"
        "  --gpu <序号|名称>   指定渲染/编码显卡（默认自动跟随主屏）\n"
        "  --width <W> --height <H> --fps <N> --bitrate <Mbps> --chroma <444|420>\n"
        "  --hdr | --sdr       HDR10 或强制 SDR\n"
        "  --serial <ID> --adb <路径> --no-adb --no-launch --no-audio --audio-device <名>\n"
        "  --orientation <auto|landscape|portrait|reverse-landscape|reverse-portrait>\n"
        "  --input-mask <0..31> --color-gamut <standard|wide> --gamma <standard|2.2>\n"
        "  --in-flight <1|2> --test-pattern --duration <秒> --telemetry-json\n"
        "  --bench-encode | --bench-decode --duration-ms <ms>\n",
        pw_core_abi_version());
}

} // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetConsoleCtrlHandler(cli_ctrl_handler, TRUE);

    bool list_only = false;
    bool bench_encode = false;
    bool bench_decode = false;
    bool telemetry_json = false;
    double duration_sec = 0.0;
    uint16_t bench_duration_ms = 3000;

    std::string serial, adb_exe, device_name, device_guid, audio_device, gpu_filter, host = "127.0.0.1";

    PwSessionConfig cfg{};
    cfg.struct_size = sizeof(PwSessionConfig);
    cfg.fps = 60;
    cfg.chroma444 = 0;
    cfg.hdr_mode = -1;
    cfg.color_gamut = 1;
    cfg.use_adb = 1;
    cfg.launch_app = 1;
    cfg.draw_cursor = 1;
    cfg.enable_audio = 1;
    cfg.max_in_flight = 1;
    cfg.input_mask = 0x1F;
    cfg.hdr_max_nits = 1000;

    auto need_val = [&](int &i, const char *flag) -> const char * {
        if (i + 1 >= argc) {
            std::fprintf(stderr, "错误: 选项 %s 需要参数\n", flag);
            return nullptr;
        }
        return argv[++i];
    };

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") { print_usage(); return 0; }
        else if (a == "--list") list_only = true;
        else if (a == "--bench-encode") bench_encode = true;
        else if (a == "--bench-decode") bench_decode = true;
        else if (a == "--telemetry-json") telemetry_json = true;
        else if (a == "--virtual") cfg.use_virtual = 1;
        else if (a == "--mirror") cfg.use_virtual = 0;
        else if (a == "--portrait") cfg.portrait = 1;
        else if (a == "--native") cfg.native_res = 1;
        else if (a == "--hdr") cfg.hdr_mode = 1;
        else if (a == "--sdr") cfg.hdr_mode = -1;
        else if (a == "--no-adb") cfg.use_adb = 0;
        else if (a == "--no-launch") cfg.launch_app = 0;
        else if (a == "--cpu-upload") cfg.force_cpu_upload = 1;
        else if (a == "--no-cursor") cfg.draw_cursor = 0;
        else if (a == "--no-audio") cfg.enable_audio = 0;
        else if (a == "--linear") cfg.force_linear = 1;
        else if (a == "--test-pattern") cfg.test_pattern = 1;
        else if (a == "--display") { const char *v = need_val(i, a.c_str()); if (!v) return 2; cfg.display_index = std::atoi(v); }
        else if (a == "--gpu") { const char *v = need_val(i, a.c_str()); if (!v) return 2; gpu_filter = v; }
        else if (a == "--width") { const char *v = need_val(i, a.c_str()); if (!v) return 2; cfg.width = std::atoi(v); }
        else if (a == "--height") { const char *v = need_val(i, a.c_str()); if (!v) return 2; cfg.height = std::atoi(v); }
        else if (a == "--fps") { const char *v = need_val(i, a.c_str()); if (!v) return 2; cfg.fps = std::atoi(v); }
        else if (a == "--bitrate") { const char *v = need_val(i, a.c_str()); if (!v) return 2; cfg.bitrate_mbps = std::atof(v); }
        else if (a == "--frame-kb") { const char *v = need_val(i, a.c_str()); if (!v) return 2; cfg.frame_kb = std::atoi(v); }
        else if (a == "--port") { const char *v = need_val(i, a.c_str()); if (!v) return 2; cfg.port = static_cast<uint16_t>(std::atoi(v)); }
        else if (a == "--serial") { const char *v = need_val(i, a.c_str()); if (!v) return 2; serial = v; }
        else if (a == "--adb") { const char *v = need_val(i, a.c_str()); if (!v) return 2; adb_exe = v; }
        else if (a == "--audio-device") { const char *v = need_val(i, a.c_str()); if (!v) return 2; audio_device = v; }
        else if (a == "--device-name") { const char *v = need_val(i, a.c_str()); if (!v) return 2; device_name = v; }
        else if (a == "--device-guid") { const char *v = need_val(i, a.c_str()); if (!v) return 2; device_guid = v; }
        else if (a == "--in-flight" || a == "--queue-depth") { const char *v = need_val(i, a.c_str()); if (!v) return 2; cfg.max_in_flight = std::clamp(std::atoi(v), 1, 2); }
        else if (a == "--duration") { const char *v = need_val(i, a.c_str()); if (!v) return 2; duration_sec = std::max(0.0, std::atof(v)); }
        else if (a == "--duration-ms") { const char *v = need_val(i, a.c_str()); if (!v) return 2; bench_duration_ms = static_cast<uint16_t>(std::clamp(std::atoi(v), 250, 60000)); }
        else if (a == "--hdr-max-nits") { const char *v = need_val(i, a.c_str()); if (!v) return 2; cfg.hdr_max_nits = static_cast<uint16_t>(std::clamp(std::atoi(v), 100, 10000)); }
        else if (a == "--input-mask") { const char *v = need_val(i, a.c_str()); if (!v) return 2; cfg.input_mask = static_cast<uint8_t>(std::clamp(std::atoi(v), 0, 31)); }
        else if (a == "--phys-mm") {
            const char *v = need_val(i, a.c_str()); if (!v) return 2;
            unsigned int pw = 0, ph = 0;
            if (std::sscanf(v, "%ux%u", &pw, &ph) == 2 || std::sscanf(v, "%uX%u", &pw, &ph) == 2) {
                cfg.phys_width_mm = pw; cfg.phys_height_mm = ph;
            }
        } else if (a == "--chroma") {
            const char *v = need_val(i, a.c_str()); if (!v) return 2;
            cfg.chroma444 = (std::strcmp(v, "420") == 0) ? 0u : 1u;
        } else if (a == "--vdd" || a == "--vdd-backend") {
            const char *v = need_val(i, a.c_str()); if (!v) return 2;
            if (a == "--vdd") cfg.use_virtual = 1;
            if (std::strcmp(v, "sunshine") == 0) cfg.vdd_backend = PW_VDD_SUNSHINE;
            else if (std::strcmp(v, "sudovda") == 0) cfg.vdd_backend = PW_VDD_SUDOVDA;
            else cfg.vdd_backend = PW_VDD_AUTO;
        } else if (a == "--orientation") {
            const char *v = need_val(i, a.c_str()); if (!v) return 2;
            if (std::strcmp(v, "landscape") == 0 || std::strcmp(v, "1") == 0) cfg.orientation = 1;
            else if (std::strcmp(v, "portrait") == 0 || std::strcmp(v, "2") == 0) cfg.orientation = 2;
            else if (std::strcmp(v, "reverse-landscape") == 0 || std::strcmp(v, "3") == 0) cfg.orientation = 3;
            else if (std::strcmp(v, "reverse-portrait") == 0 || std::strcmp(v, "4") == 0) cfg.orientation = 4;
            else cfg.orientation = 0;
        } else if (a == "--color-gamut") {
            const char *v = need_val(i, a.c_str()); if (!v) return 2;
            cfg.color_gamut = (std::strcmp(v, "wide") == 0 || std::strcmp(v, "1") == 0) ? 1u : 0u;
        } else if (a == "--gamma") {
            const char *v = need_val(i, a.c_str()); if (!v) return 2;
            cfg.gamma_mode = (std::strcmp(v, "2.2") == 0 || std::strcmp(v, "1") == 0) ? 1u : 0u;
        } else {
            std::fprintf(stderr, "未知选项: %s\n", a.c_str());
            return 2;
        }
    }

    if (list_only) {
        std::printf("显卡适配器:\n");
        pw_probe_gpu_adapters(on_gpu_cb, nullptr);
        std::printf("活动显示器:\n");
        pw_probe_displays(on_display_cb, nullptr);
        PwVddStatus vdd{};
        vdd.struct_size = sizeof(vdd);
        pw_probe_vdd_status(&vdd);
        std::printf("虚拟显示器驱动:\n  - Sunshine VDD: %s\n  - SudoVDA:      %s\n",
                    !vdd.sunshine_present ? "未安装" : (vdd.sunshine_openable ? "已就绪" : "已安装(需管理员)"),
                    !vdd.sudovda_present ? "未安装" : (vdd.sudovda_openable ? "已就绪" : "已安装(需管理员)"));
        std::printf("音频播放设备:\n");
        int idx = 0;
        pw_probe_audio_devices(on_audio_cb, &idx);
        return 0;
    }

    if (!gpu_filter.empty()) {
        struct GpuMatch {
            std::string filter;
            bool found = false;
            uint32_t low = 0;
            int32_t high = 0;
            std::string name;
        } gm{gpu_filter};
        pw_probe_gpu_adapters(
            [](const PwGpuAdapterInfo *g, void *ud) {
                auto *m = static_cast<GpuMatch *>(ud);
                if (m->found) return;
                char *endp = nullptr;
                long idx = std::strtol(m->filter.c_str(), &endp, 10);
                if (endp && *endp == '\0' && idx == g->index) {
                    m->found = true; m->low = g->luid_low; m->high = g->luid_high; m->name = g->name_utf8;
                    return;
                }
                auto ascii_lower = [](std::string s) {
                    for (char &c : s) {
                        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                    }
                    return s;
                };
                if (ascii_lower(g->name_utf8).find(ascii_lower(m->filter)) != std::string::npos) {
                    m->found = true; m->low = g->luid_low; m->high = g->luid_high; m->name = g->name_utf8;
                }
            },
            &gm);
        if (!gm.found) {
            std::fprintf(stderr, "未找到匹配的显卡: %s（使用 --list 查看可用显卡）\n", gpu_filter.c_str());
            return 2;
        }
        cfg.has_gpu_luid = 1;
        cfg.gpu_luid_low = gm.low;
        cfg.gpu_luid_high = gm.high;
    }

    if (bench_encode) {
        PwBenchEncodeConfig bcfg{};
        bcfg.struct_size = sizeof(bcfg);
        bcfg.display_index = cfg.display_index;
        bcfg.hdr_mode = cfg.hdr_mode;
        bcfg.force_cpu_upload = cfg.force_cpu_upload;
        bcfg.force_linear = cfg.force_linear;
        bcfg.has_gpu_luid = cfg.has_gpu_luid;
        bcfg.gpu_luid_low = cfg.gpu_luid_low;
        bcfg.gpu_luid_high = cfg.gpu_luid_high;
        volatile int32_t cancel = 0;
        double max_eq = 0.0;
        pw_bench_encode(&bcfg, on_bench_tier_cb, &cancel, nullptr, &max_eq);
        std::printf("{\"type\":\"bench_done\",\"max_eq_mpix\":%.1f}\n", max_eq);
        return 0;
    }

    if (bench_decode) {
        PwBenchDecodeConfig dcfg{};
        dcfg.struct_size = sizeof(dcfg);
        dcfg.serial_utf8 = serial.empty() ? nullptr : serial.c_str();
        dcfg.adb_exe_utf8 = adb_exe.empty() ? nullptr : adb_exe.c_str();
        dcfg.host_utf8 = host.c_str();
        dcfg.duration_ms = bench_duration_ms;
        dcfg.display_index = cfg.display_index;
        dcfg.width = cfg.width;
        dcfg.height = cfg.height;
        dcfg.fps = cfg.fps;
        dcfg.hdr_mode = cfg.hdr_mode;
        dcfg.chroma444 = cfg.chroma444;
        dcfg.use_adb = cfg.use_adb;
        dcfg.force_cpu_upload = cfg.force_cpu_upload;
        dcfg.force_linear = cfg.force_linear;
        dcfg.has_gpu_luid = cfg.has_gpu_luid;
        dcfg.gpu_luid_low = cfg.gpu_luid_low;
        dcfg.gpu_luid_high = cfg.gpu_luid_high;

        PwBenchDecodeResult res{};
        res.struct_size = sizeof(res);
        volatile int32_t cancel = 0;
        int32_t rc = pw_bench_decode(&dcfg, &cancel, &res);
        std::printf(
            "{\"type\":\"decode_bench\",\"ok\":%s,\"frames\":%u,\"elapsed_ms\":%u,"
            "\"avg_ms\":%.2f,\"p95_ms\":%.2f,\"budget_ms\":%.2f,\"passed\":%s,\"eq_mpix\":%.1f}\n",
            res.ok ? "true" : "false",
            res.frames_decoded, res.elapsed_ms,
            res.avg_ms, res.p95_ms, res.budget_ms,
            res.passed ? "true" : "false", res.eq_mpix);
        return rc == PW_OK ? 0 : 1;
    }

    cfg.serial_utf8 = serial.empty() ? nullptr : serial.c_str();
    cfg.adb_exe_utf8 = adb_exe.empty() ? nullptr : adb_exe.c_str();
    cfg.device_name_utf8 = device_name.empty() ? nullptr : device_name.c_str();
    cfg.device_guid_utf8 = device_guid.empty() ? nullptr : device_guid.c_str();
    cfg.audio_device_utf8 = audio_device.empty() ? nullptr : audio_device.c_str();
    cfg.host_utf8 = host.c_str();

    std::atomic<bool> session_done{false};
    struct CliCtx {
        bool *json_mode;
        std::atomic<bool> *done;
    };
    (void)CliCtx{};

    PwSessionCallbacks cbs{};
    cbs.struct_size = sizeof(cbs);
    cbs.on_telemetry = [](const PwTelemetry *t, void *ud) {
        on_telemetry_cb(t, static_cast<CliCtx *>(ud)->json_mode);
    };
    cbs.on_state_changed = [](int32_t st, int32_t err, const char *msg, void *ud) {
        on_state_cb(st, err, msg, static_cast<CliCtx *>(ud)->done);
    };
    cbs.on_log = on_log_cb;
    CliCtx ctx{&telemetry_json, &session_done};
    cbs.user_data = &ctx;

    PwSessionHandle session = pw_session_create(&cfg, &cbs);
    if (!session) {
        std::fprintf(stderr, "错误: pw_session_create 失败\n");
        return 1;
    }
    if (pw_session_start(session) != PW_OK) {
        std::fprintf(stderr, "错误: pw_session_start 失败\n");
        pw_session_destroy(session);
        return 1;
    }

    const auto start_wall = std::chrono::steady_clock::now();
    while (!g_cli_stop.load() && !session_done.load()) {
        if (duration_sec > 0.0) {
            double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start_wall).count();
            if (elapsed >= duration_sec) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    pw_session_stop(session);
    pw_session_destroy(session);
    return 0;
}
