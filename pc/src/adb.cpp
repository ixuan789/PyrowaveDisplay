#include "adb.hpp"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <sstream>
#include <thread>
#include <vector>

namespace usbdisplay {

namespace {

std::wstring utf8_to_wide(const std::string &s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::string trim(const std::string &s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n'))
        start++;
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n'))
        end--;
    return s.substr(start, end - start);
}

std::wstring target_prefix(const std::string &serial) {
    if (serial.empty()) return L"-d";
    return L"-s \"" + utf8_to_wide(serial) + L"\"";
}

bool parse_wxh(const std::string &line, int &w, int &h) {
    auto colon = line.find(':');
    if (colon == std::string::npos) return false;
    std::string rhs = trim(line.substr(colon + 1));
    int pw = 0, ph = 0;
    if (std::sscanf(rhs.c_str(), "%dx%d", &pw, &ph) == 2 && pw > 0 && ph > 0) {
        w = pw;
        h = ph;
        return true;
    }
    return false;
}

bool is_cancelled(const std::atomic<bool> *cancel_flag) {
    return cancel_flag && cancel_flag->load(std::memory_order_acquire);
}

bool file_exists_w(const std::wstring &path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

} // namespace

std::wstring resolve_default_adb_exe() {
    HMODULE mod = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&resolve_default_adb_exe),
        &mod);

    wchar_t mod_path[MAX_PATH * 4]{};
    DWORD len = GetModuleFileNameW(mod, mod_path, static_cast<DWORD>(std::size(mod_path)));
    if (len == 0 || len >= std::size(mod_path)) {
        return L"adb.exe";
    }

    std::wstring dir(mod_path, len);
    for (int depth = 0; depth < 8; ++depth) {
        size_t slash = dir.find_last_of(L"\\/");
        if (slash == std::wstring::npos) break;
        dir.resize(slash);
        if (dir.empty() || (dir.size() == 2 && dir[1] == L':')) break;

        const std::wstring candidates[] = {
            dir + L"\\adb\\adb.exe",
            dir + L"\\platform-tools\\adb.exe",
            dir + L"\\adb.exe",
        };
        for (const auto &cand : candidates) {
            if (file_exists_w(cand)) return cand;
        }
    }
    return L"adb.exe";
}

AdbResult run_adb(const std::wstring &adb_exe,
                  const std::wstring &args,
                  int timeout_ms,
                  const std::atomic<bool> *cancel_flag) {
    AdbResult res;
    if (is_cancelled(cancel_flag)) {
        res.output = "Cancelled";
        return res;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    if (!CreatePipe(&read_pipe, &write_pipe, &sa, 0)) {
        res.output = "CreatePipe failed";
        return res;
    }
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    // Open NUL for child stdin so GUI host never passes an invalid/console stdin handle.
    HANDLE nul_in = CreateFileW(
        L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    // Isolate inherited handles to strictly {write_pipe, nul_in} via PROC_THREAD_ATTRIBUTE_HANDLE_LIST.
    HANDLE inherit_list[2]{};
    DWORD inherit_count = 0;
    inherit_list[inherit_count++] = write_pipe;
    if (nul_in != INVALID_HANDLE_VALUE) {
        inherit_list[inherit_count++] = nul_in;
    }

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
                                      inherit_count * sizeof(HANDLE),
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
    si.StartupInfo.hStdInput = (nul_in != INVALID_HANDLE_VALUE) ? nul_in : nullptr;
    si.StartupInfo.wShowWindow = SW_HIDE;
    if (has_attr_list) {
        si.lpAttributeList = attr_list;
    }

    std::wstring cmd = L"\"" + adb_exe + L"\" " + args;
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
    if (nul_in != INVALID_HANDLE_VALUE) {
        CloseHandle(nul_in);
    }

    if (!created) {
        CloseHandle(read_pipe);
        res.output = "Failed to launch adb (ensure platform-tools is in PATH or pass adb path)";
        return res;
    }

    const int eff_timeout = std::max(250, timeout_ms);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eff_timeout);
    bool timed_out = false;
    bool cancelled = false;
    char buf[1024];

    for (;;) {
        DWORD avail = 0;
        if (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            DWORD to_read = avail < sizeof(buf) ? avail : static_cast<DWORD>(sizeof(buf));
            DWORD got = 0;
            if (ReadFile(read_pipe, buf, to_read, &got, nullptr) && got > 0) {
                res.output.append(buf, got);
            }
            continue;
        }

        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
            // Drain any remaining buffered output after process exit.
            while (PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                DWORD to_read = avail < sizeof(buf) ? avail : static_cast<DWORD>(sizeof(buf));
                DWORD got = 0;
                if (!ReadFile(read_pipe, buf, to_read, &got, nullptr) || got == 0) break;
                res.output.append(buf, got);
            }
            break;
        }

        if (is_cancelled(cancel_flag)) {
            cancelled = true;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            timed_out = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }

    if (timed_out || cancelled) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 500);
        CloseHandle(read_pipe);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        res.ok = false;
        res.exit_code = -1;
        res.output = cancelled ? "Cancelled" : "ADB command timed out";
        return res;
    }

    CloseHandle(read_pipe);

    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    res.exit_code = static_cast<int>(exit_code);
    res.ok = (exit_code == 0);
    return res;
}

namespace {
bool forward_single_port(const std::wstring &adb_exe,
                         const std::string &serial,
                         const std::wstring &target,
                         uint16_t port,
                         std::string &error_out,
                         const std::atomic<bool> *cancel_flag) {
    std::wstring port_w = std::to_wstring(port);
    const std::string suffix = " tcp:" + std::to_string(port) + " tcp:" + std::to_string(port);

    // Check if this exact serial already owns the forward (avoids disrupting an active forward).
    if (!serial.empty()) {
        auto list_res = run_adb(adb_exe, L"forward --list", 5000, cancel_flag);
        if (is_cancelled(cancel_flag)) {
            error_out = "Cancelled";
            return false;
        }
        std::string expected = serial + suffix;
        std::istringstream iss(list_res.output);
        std::string line;
        while (std::getline(iss, line)) {
            if (trim(line) == expected) return true;
        }
    }

    // Rebind cleanly so switching between USB <-> Wireless ADB (or another device) never fails with
    // "cannot rebind existing socket".
    auto fwd = run_adb(adb_exe, target + L" forward tcp:" + port_w + L" tcp:" + port_w, 8000, cancel_flag);
    if (fwd.ok) return true;
    if (is_cancelled(cancel_flag)) {
        error_out = "Cancelled";
        return false;
    }

    // Fallback check against adb get-serialno in case of transient rebind error.
    auto ser_res = run_adb(adb_exe, target + L" get-serialno", 5000, cancel_flag);
    auto list_res = run_adb(adb_exe, L"forward --list", 5000, cancel_flag);
    std::string dev_serial = trim(ser_res.output);
    std::string expected_ser = dev_serial + suffix;
    std::string expected_raw = serial + suffix;

    std::istringstream iss(list_res.output);
    std::string line;
    while (std::getline(iss, line)) {
        std::string trimmed = trim(line);
        if ((!dev_serial.empty() && trimmed == expected_ser) ||
            (!serial.empty() && trimmed == expected_raw)) {
            return true;
        }
    }
    error_out = "ADB port forward failed on tcp:" + std::to_string(port) + " (" + trim(fwd.output) + ")";
    return false;
}
} // namespace

bool forward_adb_port(const std::wstring &adb_exe,
                      const std::string &serial,
                      uint16_t port,
                      std::string &error_out,
                      const std::atomic<bool> *cancel_flag) {
    const std::wstring target = target_prefix(serial);
    auto state = run_adb(adb_exe, target + L" get-state", 5000, cancel_flag);
    if (!state.ok || trim(state.output) != "device") {
        error_out = "ADB device not ready (" + trim(state.output) + "). Check USB/Wireless ADB debugging and authorization.";
        return false;
    }
    return forward_single_port(adb_exe, serial, target, port, error_out, cancel_flag);
}

bool setup_adb_session(const std::wstring &adb_exe,
                       const std::string &serial,
                       uint16_t port,
                       uint16_t audio_port,
                       uint16_t control_port,
                       bool launch_app,
                       std::string &error_out,
                       const std::atomic<bool> *cancel_flag) {
    const std::wstring target = target_prefix(serial);

    auto state = run_adb(adb_exe, target + L" get-state", 5000, cancel_flag);
    if (!state.ok || trim(state.output) != "device") {
        error_out = "ADB device not ready (" + trim(state.output) + "). Check USB/Wireless ADB debugging and authorization.";
        return false;
    }

    if (port != 0 && !forward_single_port(adb_exe, serial, target, port, error_out, cancel_flag)) {
        return false;
    }
    if (audio_port != 0 && audio_port != port) {
        std::string audio_err;
        if (!forward_single_port(adb_exe, serial, target, audio_port, audio_err, cancel_flag) && port == 0) {
            error_out = audio_err;
            return false;
        }
    }
    if (control_port != 0 && control_port != port && control_port != audio_port) {
        std::string ctrl_err;
        forward_single_port(adb_exe, serial, target, control_port, ctrl_err, cancel_flag);
    }

    if (launch_app && !is_cancelled(cancel_flag)) {
        auto start = run_adb(adb_exe, target + L" shell am start -W -n org.pyrowave.usbdisplay/.MainActivity", 8000, cancel_flag);
        if (!start.ok) {
            error_out = "Could not start org.pyrowave.usbdisplay/.MainActivity (" + trim(start.output) + ")";
            return false;
        }
    }

    return !is_cancelled(cancel_flag);
}

bool query_device_screen_size(const std::wstring &adb_exe,
                              const std::string &serial,
                              int &width_out,
                              int &height_out,
                              const std::atomic<bool> *cancel_flag) {
    auto res = run_adb(adb_exe, target_prefix(serial) + L" shell wm size", 5000, cancel_flag);
    if (!res.ok) return false;

    int phys_w = 0, phys_h = 0;
    int over_w = 0, over_h = 0;
    std::istringstream iss(res.output);
    std::string line;
    while (std::getline(iss, line)) {
        if (line.find("Physical size:") != std::string::npos) {
            parse_wxh(line, phys_w, phys_h);
        } else if (line.find("Override size:") != std::string::npos) {
            parse_wxh(line, over_w, over_h);
        }
    }
    if (phys_w > 0 && phys_h > 0) {
        width_out = phys_w;
        height_out = phys_h;
        return true;
    }
    if (over_w > 0 && over_h > 0) {
        width_out = over_w;
        height_out = over_h;
        return true;
    }
    return false;
}

} // namespace usbdisplay
