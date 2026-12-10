#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct pyrowave_packet;

namespace usbdisplay {

constexpr uint16_t PWD1_DEFAULT_PORT = 47100;
constexpr size_t PWD1_FRAME_LIMIT = 16 * 1024 * 1024;
constexpr size_t PWD1_PACKET_BOUNDARY = 4096;
constexpr uint8_t PWD1_ACK_PRESENTED = 1;

class WsaSession {
public:
    WsaSession();
    ~WsaSession();
    bool ok() const { return ok_; }

private:
    bool ok_ = false;
};

class Pwd1Client {
public:
    Pwd1Client() = default;
    ~Pwd1Client();

    Pwd1Client(const Pwd1Client &) = delete;
    Pwd1Client &operator=(const Pwd1Client &) = delete;

    // Connects to host:port and sends the 12-byte PWD1 sequence header.
    bool connect(const std::string &host,
                 uint16_t port,
                 int width,
                 int height,
                 bool chroma444,
                 bool hdr,
                 int timeout_ms,
                 std::string &error_out,
                 const std::atomic<bool> *cancel_flag = nullptr);

    // Sends one complete encoded PyroWave frame and waits for the 1-byte surface ACK (0x01).
    bool send_frame(const pyrowave_packet *packets,
                    size_t num_packets,
                    const uint8_t *bitstream,
                    size_t bitstream_size,
                    size_t *wire_bytes_out,
                    std::string &error_out);

    // Pipelined send/ACK primitives (backward-compatible with PWD1).
    bool send_frame_only(const pyrowave_packet *packets,
                         size_t num_packets,
                         const uint8_t *bitstream,
                         size_t bitstream_size,
                         size_t *wire_bytes_out,
                         std::string &error_out);
    bool wait_ack(std::string &error_out);
    bool poll_ack_ready(int timeout_ms);

    void close();
    bool is_connected() const { return sock_ != ~uintptr_t(0); }

private:
    bool send_all(const uint8_t *data, size_t len, std::string &error_out);
    bool recv_ack(std::string &error_out);

    uintptr_t sock_ = ~uintptr_t(0);
    std::vector<uint8_t> send_buf_;
};

} // namespace usbdisplay
