#include "evdev_grab.hpp"
#include "adb.hpp"
#include "control.hpp"
#include "input_inject.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

namespace usbdisplay {

namespace {

std::wstring utf8_to_wide_local(const std::string &s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::wstring target_prefix_local(const std::string &serial) {
    if (serial.empty()) return L"-d";
    return L"-s \"" + utf8_to_wide_local(serial) + L"\"";
}

bool locate_pw_input_grab(const std::wstring &override_path, std::wstring &path_out) {
    namespace fs = std::filesystem;
    std::error_code ec;

    if (!override_path.empty() && fs::is_regular_file(override_path, ec)) {
        path_out = override_path;
        return true;
    }

    auto search_up_from_module = [&](HMODULE mod) -> bool {
        wchar_t mod_buf[MAX_PATH]{};
        DWORD n = GetModuleFileNameW(mod, mod_buf, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            fs::path dir = fs::path(mod_buf).parent_path();
            for (int up = 0; up < 5 && !dir.empty(); up++) {
                fs::path cand = dir / L"pw-input-grab";
                if (fs::is_regular_file(cand, ec)) {
                    path_out = cand.wstring();
                    return true;
                }
                fs::path parent = dir.parent_path();
                if (parent == dir) break;
                dir = parent;
            }
        }
        return false;
    };

    // Check DLL's own directory first, then host executable's directory, then CWD.
    HMODULE self_mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&locate_pw_input_grab),
                           &self_mod) &&
        self_mod != nullptr) {
        if (search_up_from_module(self_mod)) return true;
    }
    if (search_up_from_module(nullptr)) return true;

    fs::path cwd_cand = fs::current_path(ec) / L"pw-input-grab";
    if (fs::is_regular_file(cwd_cand, ec)) {
        path_out = cwd_cand.wstring();
        return true;
    }
    return false;
}

std::string trim_cr(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) {
        s.pop_back();
    }
    return s;
}

bool parse_device_counts(const std::string &line, int &kbd, int &mouse, int &trackpad) {
    kbd = 0;
    mouse = 0;
    trackpad = 0;
    auto parse_kv = [&](const char *key, int &out) -> bool {
        size_t pos = line.find(key);
        if (pos == std::string::npos) return false;
        out = std::atoi(line.c_str() + pos + std::strlen(key));
        return true;
    };
    bool ok_k = parse_kv("kbd=", kbd);
    bool ok_m = parse_kv("mouse=", mouse);
    bool ok_t = parse_kv("trackpad=", trackpad);
    return ok_k || ok_m || ok_t;
}

} // namespace

EvdevGrabber::~EvdevGrabber() {
    stop();
}

void EvdevGrabber::stop() {
    stop_.store(true);
    active_.store(false);

    // Close stdin write end first so `adb exec-out` sends immediate EOF to `pw-input-grab`.
    if (stdin_write_) {
        CloseHandle(stdin_write_);
        stdin_write_ = nullptr;
    }

    if (proc_handle_) {
        if (WaitForSingleObject(proc_handle_, 250) != WAIT_OBJECT_0) {
            TerminateProcess(proc_handle_, 0);
            WaitForSingleObject(proc_handle_, 500);
        }
        CloseHandle(proc_handle_);
        proc_handle_ = nullptr;
    }
    // Wake blocked ReadFile on reader_thread_ BEFORE joining, and close pipe_read_ ONLY AFTER join
    // (eliminates Close-before-Join handle recycling race).
    if (pipe_read_) {
        CancelIoEx(pipe_read_, nullptr);
    }
    if (reader_thread_.joinable()) {
        CancelSynchronousIo(reader_thread_.native_handle());
        reader_thread_.join();
    }
    if (pipe_read_) {
        CloseHandle(pipe_read_);
        pipe_read_ = nullptr;
    }

    if (injector_) {
        injector_->set_trackpad_present(false);
        injector_->reset_trackpad();
        injector_ = nullptr;
    }

    // Belt-and-suspenders: ensure no orphaned pw-input-grab process can remain holding EVIOCGRAB.
    // Short 1500ms timeout so unplugging USB cable never stalls session stop.
    if (launched_remote_) {
        launched_remote_ = false;
        const std::wstring target = target_prefix_local(serial_);
        run_adb(adb_exe_,
                target + L" shell \"pkill -f /data/local/tmp/pw-input-grab 2>/dev/null || killall pw-input-grab 2>/dev/null || true\"",
                1500,
                nullptr);
    }
}

bool EvdevGrabber::start(const std::wstring &adb_exe,
                         const std::string &serial,
                         uint8_t input_mask,
                         InputInjector *injector,
                         ControlClient *control,
                         std::string &reason_out,
                         const std::wstring &bin_path_override,
                         const std::atomic<bool> *cancel_flag,
                         LogFn log_fn) {
    stop();
    log_fn_ = std::move(log_fn);

    std::wstring bin_path;
    if (!locate_pw_input_grab(bin_path_override, bin_path)) {
        reason_out = "pw-input-grab binary not found";
        return false;
    }

    adb_exe_ = adb_exe;
    serial_ = serial;
    const std::wstring target = target_prefix_local(serial);

    // Clear any stale grabber before pushing so adb push never hits ETXTBSY.
    run_adb(adb_exe,
            target + L" shell \"pkill -f /data/local/tmp/pw-input-grab 2>/dev/null || killall pw-input-grab 2>/dev/null || true\"",
            3000,
            cancel_flag);
    if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
        reason_out = "cancelled";
        return false;
    }

    auto push_res = run_adb(adb_exe, target + L" push \"" + bin_path + L"\" /data/local/tmp/pw-input-grab", 8000, cancel_flag);
    if (!push_res.ok) {
        reason_out = "adb push pw-input-grab failed";
        return false;
    }

    auto chmod_res = run_adb(adb_exe, target + L" shell chmod 755 /data/local/tmp/pw-input-grab", 5000, cancel_flag);
    if (!chmod_res.ok) {
        reason_out = "adb chmod pw-input-grab failed";
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
        reason_out = "CreatePipe (stdout) failed";
        return false;
    }
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    HANDLE stdin_read = nullptr;
    HANDLE stdin_write = nullptr;
    if (!CreatePipe(&stdin_read, &stdin_write, &sa, 0)) {
        CloseHandle(read_pipe);
        CloseHandle(write_pipe);
        reason_out = "CreatePipe (stdin) failed";
        return false;
    }
    SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0);

    HANDLE inherit_list[2] = { write_pipe, stdin_read };
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<uint8_t> attr_buf(attr_size);
    auto *attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    bool has_attr_list = false;
    if (attr_size > 0 && InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
        if (UpdateProcThreadAttribute(attr_list,
                                      0,
                                      PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                      inherit_list,
                                      sizeof(inherit_list),
                                      nullptr,
                                      nullptr)) {
            has_attr_list = true;
        } else {
            DeleteProcThreadAttributeList(attr_list);
        }
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = has_attr_list ? sizeof(STARTUPINFOEXW) : sizeof(STARTUPINFOW);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.hStdOutput = write_pipe;
    si.StartupInfo.hStdError = write_pipe;
    si.StartupInfo.hStdInput = stdin_read;
    si.StartupInfo.wShowWindow = SW_HIDE;
    if (has_attr_list) {
        si.lpAttributeList = attr_list;
    }

    std::wstring cmd = L"\"" + adb_exe + L"\" " + target +
                       L" exec-out /data/local/tmp/pw-input-grab " +
                       std::to_wstring(static_cast<unsigned>(input_mask));
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');

    DWORD creation_flags = CREATE_NO_WINDOW | (has_attr_list ? EXTENDED_STARTUPINFO_PRESENT : 0);
    PROCESS_INFORMATION pi{};
    BOOL created = CreateProcessW(
        nullptr,
        cmd_buf.data(),
        nullptr,
        nullptr,
        TRUE,
        creation_flags,
        nullptr,
        nullptr,
        &si.StartupInfo,
        &pi);

    if (has_attr_list) {
        DeleteProcThreadAttributeList(attr_list);
    }

    CloseHandle(write_pipe);
    CloseHandle(stdin_read);

    if (!created) {
        CloseHandle(read_pipe);
        CloseHandle(stdin_write);
        reason_out = "CreateProcessW failed for adb exec-out";
        return false;
    }
    CloseHandle(pi.hThread);

    proc_handle_ = pi.hProcess;
    pipe_read_ = read_pipe;
    stdin_write_ = stdin_write;
    launched_remote_ = true;

    // Wait up to 2000ms for the first handshake line ("OK grabbed=N" or "FALLBACK reason=...").
    std::string buf;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    size_t nl_pos = std::string::npos;

    while (std::chrono::steady_clock::now() < deadline) {
        DWORD avail = 0;
        if (!PeekNamedPipe(pipe_read_, nullptr, 0, nullptr, &avail, nullptr)) {
            break;
        }
        if (avail > 0) {
            char chunk[512];
            DWORD to_read = avail < sizeof(chunk) ? avail : static_cast<DWORD>(sizeof(chunk));
            DWORD got = 0;
            if (!ReadFile(pipe_read_, chunk, to_read, &got, nullptr) || got == 0) {
                break;
            }
            buf.append(chunk, got);
            nl_pos = buf.find('\n');
            if (nl_pos != std::string::npos) break;
        } else {
            if (WaitForSingleObject(proc_handle_, 0) == WAIT_OBJECT_0) {
                // Drain any final bytes after process exit
                DWORD avail2 = 0;
                if (PeekNamedPipe(pipe_read_, nullptr, 0, nullptr, &avail2, nullptr) && avail2 > 0) {
                    char chunk[512];
                    DWORD got = 0;
                    if (ReadFile(pipe_read_, chunk, std::min<DWORD>(avail2, sizeof(chunk)), &got, nullptr) && got > 0) {
                        buf.append(chunk, got);
                        nl_pos = buf.find('\n');
                    }
                }
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    if (nl_pos == std::string::npos) {
        std::string partial = trim_cr(buf);
        reason_out = partial.empty() ? "pw-input-grab handshake timed out" : partial;
        stop();
        return false;
    }

    std::string first_line = trim_cr(buf.substr(0, nl_pos));
    std::string remainder = buf.substr(nl_pos + 1);

    if (first_line.rfind("OK", 0) != 0) {
        reason_out = first_line.empty() ? "pw-input-grab returned fallback" : first_line;
        stop();
        return false;
    }

    reason_out = first_line;
    injector_ = injector;

    int kbd_cnt = 0, mouse_cnt = 0, tp_cnt = 0;
    if (parse_device_counts(first_line, kbd_cnt, mouse_cnt, tp_cnt)) {
        char msg[160];
        std::snprintf(msg, sizeof(msg), "[input] Layer 2 内核级独占已启用 (键盘: %d, 鼠标: %d, 触控板: %d)",
                      kbd_cnt, mouse_cnt, tp_cnt);
        emit_log(log_fn_, kLogInfo, msg);
        if (injector_) {
            injector_->set_trackpad_present(tp_cnt > 0);
        }
    }

    stop_.store(false);
    active_.store(true);
    reader_thread_ = std::thread(&EvdevGrabber::reader_loop, this, std::move(remainder), injector, control);
    return true;
}

void EvdevGrabber::dispatch_line(const std::string &raw, InputInjector *injector, ControlClient *control) {
    std::string line = trim_cr(raw);
    if (line.empty()) return;

    char tag = line[0];
    if (tag == 'K' && injector) {
        int down = 0;
        unsigned int code = 0;
        if (std::sscanf(line.c_str(), "K %d %u", &down, &code) == 2) {
            injector->inject_linux_key(static_cast<uint16_t>(code), down != 0);
        }
    } else if (tag == 'M' && injector) {
        int dx = 0, dy = 0, wv = 0, wh = 0;
        if (std::sscanf(line.c_str(), "M %d %d %d %d", &dx, &dy, &wv, &wh) == 4) {
            injector->inject_mouse_rel(dx, dy, wv, wh);
        }
    } else if (tag == 'B' && injector) {
        int down = 0, btn = 0;
        if (std::sscanf(line.c_str(), "B %d %d", &down, &btn) == 2) {
            injector->inject_mouse_button(btn, down != 0);
        }
    } else if (tag == 'T' && injector) {
        // T <max_x> <max_y> <res_x> <res_y> <btn_left> <count> [<id> <x> <y> ...]
        const char *p = line.c_str() + 1;
        char *endp = nullptr;
        auto next_int = [&](int &out) -> bool {
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '\0') return false;
            long v = std::strtol(p, &endp, 10);
            if (endp == p) return false;
            out = static_cast<int>(v);
            p = endp;
            return true;
        };
        int max_x = 0, max_y = 0, res_x = 0, res_y = 0, btn_left = 0, count = 0;
        if (next_int(max_x) && next_int(max_y) && next_int(res_x) &&
            next_int(res_y) && next_int(btn_left) && next_int(count)) {
            if (count < 0) count = 0;
            if (count > 10) count = 10;
            TrackpadContact contacts[10]{};
            int parsed = 0;
            for (int i = 0; i < count; i++) {
                int id = 0, x = 0, y = 0;
                if (!next_int(id) || !next_int(x) || !next_int(y)) break;
                contacts[parsed].id = id;
                contacts[parsed].x = x;
                contacts[parsed].y = y;
                parsed++;
            }
            injector->inject_trackpad_frame(max_x, max_y, res_x, res_y, btn_left != 0,
                                            contacts, static_cast<size_t>(parsed));
        }
    } else if (tag == 'D') {
        int kbd_cnt = 0, mouse_cnt = 0, tp_cnt = 0;
        if (parse_device_counts(line, kbd_cnt, mouse_cnt, tp_cnt)) {
            char msg[160];
            std::snprintf(msg, sizeof(msg), "[input] Layer 2 设备拓扑更新 (键盘: %d, 鼠标: %d, 触控板: %d)",
                          kbd_cnt, mouse_cnt, tp_cnt);
            emit_log(log_fn_, kLogInfo, msg);
            if (injector) {
                injector->set_trackpad_present(tp_cnt > 0);
            }
        }
    } else if (tag == 'G') {
        int grabbed = 0;
        if (std::sscanf(line.c_str(), "G %d", &grabbed) == 1) {
            if (!grabbed && injector) {
                injector->reset_trackpad();
            }
            if (control) {
                std::string err;
                control->send_exclusive_mode(grabbed ? 2 : 0, err);
            }
        }
    }
}

void EvdevGrabber::reader_loop(std::string initial_remainder, InputInjector *injector, ControlClient *control) {
    std::string pending = std::move(initial_remainder);

    auto flush_lines = [&]() {
        size_t pos = 0;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, pos);
            pending.erase(0, pos + 1);
            dispatch_line(line, injector, control);
        }
    };

    flush_lines();

    char chunk[1024];
    while (!stop_.load()) {
        HANDLE h = pipe_read_;
        if (!h) break;
        DWORD got = 0;
        if (!ReadFile(h, chunk, sizeof(chunk), &got, nullptr) || got == 0) {
            break;
        }
        pending.append(chunk, got);
        flush_lines();
    }

    active_.store(false);
}

} // namespace usbdisplay
