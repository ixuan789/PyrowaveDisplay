#pragma once

#include <atomic>
#include <cstdint>
#include <string>

namespace usbdisplay {

struct AdbResult {
    bool ok = false;
    int exit_code = -1;
    std::string output;
};

// Resolves bundled adb.exe next to the module (adb/adb.exe, platform-tools/adb.exe, or adb.exe,
// walking up parent directories for dev builds), falling back to L"adb.exe" (PATH).
std::wstring resolve_default_adb_exe();

// Runs adb with the given argument string (already quoted as needed).
// Enforces timeout_ms (terminating hung adb.exe), isolates inherited handles via
// PROC_THREAD_ATTRIBUTE_HANDLE_LIST, and aborts early if cancel_flag becomes true.
AdbResult run_adb(const std::wstring &adb_exe,
                  const std::wstring &args,
                  int timeout_ms = 10000,
                  const std::atomic<bool> *cancel_flag = nullptr);

// Forwards a single TCP port (tcp:<port> -> tcp:<port>) on the target ADB device.
bool forward_adb_port(const std::wstring &adb_exe,
                      const std::string &serial,
                      uint16_t port,
                      std::string &error_out,
                      const std::atomic<bool> *cancel_flag = nullptr);

// Checks USB device authorization, forwards tcp:<port> (and optional audio_port / control_port),
// and optionally starts org.pyrowave.usbdisplay/.MainActivity.
bool setup_adb_session(const std::wstring &adb_exe,
                       const std::string &serial,
                       uint16_t port,
                       uint16_t audio_port,
                       uint16_t control_port,
                       bool launch_app,
                       std::string &error_out,
                       const std::atomic<bool> *cancel_flag = nullptr);

// Queries the connected Android device's physical screen size (via `wm size`).
// Returns true if width & height were parsed.
bool query_device_screen_size(const std::wstring &adb_exe,
                              const std::string &serial,
                              int &width_out,
                              int &height_out,
                              const std::atomic<bool> *cancel_flag = nullptr);

} // namespace usbdisplay
