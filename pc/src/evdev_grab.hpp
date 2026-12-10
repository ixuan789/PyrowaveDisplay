#pragma once

#include "log.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace usbdisplay {

class InputInjector;
class ControlClient;

// Manages Layer 2 kernel evdev grabber (`pw-input-grab`) over `adb exec-out`.
class EvdevGrabber {
public:
    EvdevGrabber() = default;
    ~EvdevGrabber();

    EvdevGrabber(const EvdevGrabber &) = delete;
    EvdevGrabber &operator=(const EvdevGrabber &) = delete;

    // Locates pw-input-grab, pushes it to /data/local/tmp/pw-input-grab, spawns
    // `adb exec-out /data/local/tmp/pw-input-grab <input_mask>`, and waits ~2s for
    // `OK grabbed=<N>` or `FALLBACK reason=<...>`.
    // Returns true if Layer 2 kernel grab is active; false on fallback/error (reason_out set).
    bool start(const std::wstring &adb_exe,
               const std::string &serial,
               uint8_t input_mask,
               InputInjector *injector,
               ControlClient *control,
               std::string &reason_out,
               const std::wstring &bin_path_override = {},
               const std::atomic<bool> *cancel_flag = nullptr,
               LogFn log_fn = {});

    void stop();
    bool active() const { return active_.load(); }

private:
    void reader_loop(std::string initial_remainder, InputInjector *injector, ControlClient *control);
    void dispatch_line(const std::string &line, InputInjector *injector, ControlClient *control);

    std::atomic<bool> active_{false};
    std::atomic<bool> stop_{false};
    bool launched_remote_ = false;
    std::wstring adb_exe_;
    std::string serial_;
    InputInjector *injector_ = nullptr;
    LogFn log_fn_;
    HANDLE proc_handle_ = nullptr;
    HANDLE pipe_read_ = nullptr;
    HANDLE stdin_write_ = nullptr;
    std::thread reader_thread_;
};

} // namespace usbdisplay
