#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace usbdisplay {

class InputInjector;

constexpr uint16_t PWC1_DEFAULT_PORT = 47102;
constexpr size_t PWC1_MAX_PAYLOAD = 16 * 1024 * 1024;

constexpr uint8_t PWC1_MSG_SET_ORIENTATION = 0x01;
constexpr uint8_t PWC1_MSG_SET_INPUT_MASK = 0x02;
constexpr uint8_t PWC1_MSG_DECODE_BENCH_REQ = 0x03;
constexpr uint8_t PWC1_MSG_SET_EXCLUSIVE_MODE = 0x04;
constexpr uint8_t PWC1_MSG_SET_COLOR_CONFIG = 0x05;
constexpr uint8_t PWC1_MSG_SET_AUDIO_BUFFER = 0x06;
constexpr uint8_t PWC1_MSG_SET_SESSION_MODE = 0x09;

constexpr uint8_t PWC1_MSG_TELEMETRY = 0x81;
constexpr uint8_t PWC1_MSG_INPUT_EVENT = 0x82;
constexpr uint8_t PWC1_MSG_DECODE_BENCH_RESULT = 0x83;
constexpr uint8_t PWC1_MSG_RECONNECT_REQUEST = 0x84;

struct ControlTelemetry {
    uint32_t dec_avg_us = 0;
    uint32_t dec_last_us = 0;
    uint16_t dec_fps_x10 = 0;
    uint16_t dec_load_pct_x10 = 0;
    bool fresh = false; // true if updated recently (within 3s)
};

struct DecodeBenchResult {
    bool ok = false;
    uint16_t frames_decoded = 0;
    uint32_t elapsed_ms = 0;
    uint32_t avg_decode_us = 0;
    uint32_t p95_decode_us = 0;
};

class ControlClient {
public:
    ControlClient() = default;
    ~ControlClient();

    ControlClient(const ControlClient &) = delete;
    ControlClient &operator=(const ControlClient &) = delete;

    // Connects to host:port and sends the 4-byte PWC1 magic header.
    bool connect(const std::string &host,
                 uint16_t port,
                 int timeout_ms,
                 std::string &error_out,
                 const std::atomic<bool> *cancel_flag = nullptr);

    // Starts the background reader thread that processes 0x81 TELEMETRY and 0x82 INPUT_EVENT.
    void start_reader(InputInjector *injector);

    // Sends 0x01 SET_ORIENTATION (0=auto, 1=landscape, 2=portrait, 3=rev-landscape, 4=rev-portrait).
    bool send_orientation(uint8_t orientation, std::string &error_out);

    // Sends 0x02 SET_INPUT_MASK (bit0=touch, bit1=stylus, bit2=keyboard, bit3=mouse, bit4=gamepad).
    bool send_input_mask(uint8_t mask, std::string &error_out);

    // Sends 0x04 SET_EXCLUSIVE_MODE (0=off, 1=Layer1 app pointer capture, 2=Layer2 kernel evdev grab).
    bool send_exclusive_mode(uint8_t mode, std::string &error_out);

    // Sends 0x05 SET_COLOR_CONFIG (gamut: 0=standard, 1=wide; gamma: 0=standard, 1=2.2; hdr_max_nits).
    bool send_color_config(uint8_t gamut, uint8_t gamma, uint16_t hdr_max_nits, std::string &error_out);

    // Sends 0x06 SET_AUDIO_BUFFER (target audio jitter buffer in ms, clamped 15..200).
    bool send_audio_buffer_ms(uint16_t buffer_ms, std::string &error_out);

    // Sends 0x09 SET_SESSION_MODE (0=video, 1=audio-only, 2=audio+peripherals).
    bool send_session_mode(uint8_t session_mode, std::string &error_out);

    // Synchronous decode benchmark request/response (do not call while reader thread is running).
    bool run_decode_bench(uint16_t width,
                          uint16_t height,
                          uint16_t target_fps,
                          bool chroma444,
                          bool hdr,
                          uint16_t duration_ms,
                          const uint8_t *frame_body,
                          size_t frame_bytes,
                          DecodeBenchResult &out,
                          std::string &error_out,
                          const volatile int32_t *cancel_flag = nullptr);

    ControlTelemetry get_telemetry() const;
    bool is_connected() const { return connected_.load(); }
    bool was_connected() const { return was_connected_.load(); }
    bool take_reconnect_request() { return reconnect_requested_.exchange(false); }
    void close();

private:
    bool send_frame(uint8_t msg_type, const uint8_t *payload, size_t len, std::string &error_out);
    bool send_all_locked(const uint8_t *data, size_t len, std::string &error_out);
    int recv_exact_poll(uint8_t *dst, size_t len, int timeout_ms, const volatile int32_t *cancel_flag = nullptr);
    void reader_loop(InputInjector *injector);

    uintptr_t sock_ = ~uintptr_t(0);
    std::atomic<bool> connected_{false};
    std::atomic<bool> was_connected_{false};
    std::atomic<bool> reconnect_requested_{false};
    std::atomic<bool> stop_reader_{false};
    std::mutex send_mu_;
    std::thread reader_thread_;

    // Latest telemetry from Android 0x81 TELEMETRY
    std::atomic<uint32_t> dec_avg_us_{0};
    std::atomic<uint32_t> dec_last_us_{0};
    std::atomic<uint16_t> dec_fps_x10_{0};
    std::atomic<uint16_t> dec_load_pct_x10_{0};
    std::atomic<int64_t> last_telemetry_ms_{0};
};

} // namespace usbdisplay
