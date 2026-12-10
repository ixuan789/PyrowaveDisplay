#pragma once

#include "log.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace usbdisplay {

struct AudioDeviceInfo {
    std::wstring id;
    std::wstring name;
    bool is_default = false;
};

// Lists active Windows audio playback endpoints (usable with WASAPI Loopback).
std::vector<AudioDeviceInfo> enumerate_audio_render_devices();

// Background WASAPI Loopback -> TCP PWA1 low-latency lossless PCM streamer.
class AudioStreamer {
public:
    AudioStreamer() = default;
    ~AudioStreamer();

    AudioStreamer(const AudioStreamer &) = delete;
    AudioStreamer &operator=(const AudioStreamer &) = delete;

    // Starts background capture & streaming to host:port.
    // device_filter: optional UTF-8 substring matching FriendlyName (empty = Windows default output).
    // buffer_ms: target jitter buffer in milliseconds (15..200, default 100).
    void start(const std::string &host, uint16_t port, const std::string &device_filter, LogFn log_fn = {}, uint16_t buffer_ms = 100);
    void set_buffer_ms(uint16_t buffer_ms);
    void stop();

    bool is_streaming() const { return streaming_.load(); }
    std::string active_device_name() const;

private:
    void run_loop();

    void sleep_interruptible(int ms);

    std::string host_;
    uint16_t port_ = 47101;
    std::string device_filter_;
    LogFn log_fn_;

    std::atomic<bool> stop_{false};
    std::atomic<bool> streaming_{false};
    std::atomic<uint16_t> buffer_ms_{100};
    std::mutex mu_;
    std::condition_variable cv_;
    uintptr_t active_sock_ = ~uintptr_t(0);
    std::string active_dev_utf8_;
    std::thread worker_;
};

} // namespace usbdisplay
