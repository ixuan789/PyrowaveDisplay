#include "control.hpp"
#include "input_inject.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <cstring>
#include <vector>

namespace usbdisplay {

namespace {

int64_t steady_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void write_be16(uint8_t *dst, uint16_t v) {
    dst[0] = static_cast<uint8_t>((v >> 8) & 0xff);
    dst[1] = static_cast<uint8_t>(v & 0xff);
}

void write_be32(uint8_t *dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>((v >> 24) & 0xff);
    dst[1] = static_cast<uint8_t>((v >> 16) & 0xff);
    dst[2] = static_cast<uint8_t>((v >> 8) & 0xff);
    dst[3] = static_cast<uint8_t>(v & 0xff);
}

uint16_t read_be16(const uint8_t *src) {
    return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) | src[1]);
}

uint32_t read_be32(const uint8_t *src) {
    return (static_cast<uint32_t>(src[0]) << 24) |
           (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) |
           static_cast<uint32_t>(src[3]);
}

std::string wsa_err(const char *op) {
    int code = WSAGetLastError();
    return std::string(op) + " (WSA " + std::to_string(code) + ")";
}

bool connect_nonblocking_ctrl(SOCKET s,
                              const sockaddr_in &addr,
                              int timeout_ms,
                              const std::atomic<bool> *cancel_flag,
                              std::string &error_out) {
    u_long nonblock = 1;
    if (ioctlsocket(s, FIONBIO, &nonblock) != 0) {
        error_out = wsa_err("PWC1 ioctlsocket failed");
        return false;
    }

    int rc = ::connect(s, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
    if (rc != 0) {
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
            error_out = "PWC1 TCP connect failed (WSA " + std::to_string(err) + ")";
            return false;
        }

        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 2000);
        bool connected = false;
        while (!connected) {
            if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
                error_out = "PWC1 TCP connect cancelled";
                return false;
            }
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                error_out = "PWC1 TCP connect timed out";
                return false;
            }
            int rem_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            int slice_ms = rem_ms > 100 ? 100 : (rem_ms < 1 ? 1 : rem_ms);

            fd_set wfds, efds;
            FD_ZERO(&wfds);
            FD_ZERO(&efds);
            FD_SET(s, &wfds);
            FD_SET(s, &efds);
            timeval tv{};
            tv.tv_sec = slice_ms / 1000;
            tv.tv_usec = (slice_ms % 1000) * 1000;
            int sel = select(0, nullptr, &wfds, &efds, &tv);
            if (sel < 0) {
                error_out = wsa_err("PWC1 select failed");
                return false;
            }
            if (sel == 0) continue;

            int so_err = 0;
            int optlen = sizeof(so_err);
            getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&so_err), &optlen);
            if (so_err != 0 || FD_ISSET(s, &efds)) {
                error_out = "PWC1 TCP connect failed (WSA " + std::to_string(so_err) + ")";
                return false;
            }
            if (FD_ISSET(s, &wfds)) {
                connected = true;
            }
        }
    }

    nonblock = 0;
    ioctlsocket(s, FIONBIO, &nonblock);
    return true;
}

} // namespace

ControlClient::~ControlClient() {
    close();
}

void ControlClient::close() {
    stop_reader_.store(true);
    connected_.store(false);
    // Wake any blocked select/recv first WITHOUT closing the socket handle yet
    // (avoiding Close-before-Join Winsock handle recycling race).
    {
        std::lock_guard<std::mutex> lk(send_mu_);
        if (sock_ != ~uintptr_t(0)) {
            shutdown(static_cast<SOCKET>(sock_), SD_BOTH);
        }
    }
    if (reader_thread_.joinable()) {
        reader_thread_.join();
    }
    {
        std::lock_guard<std::mutex> lk(send_mu_);
        if (sock_ != ~uintptr_t(0)) {
            closesocket(static_cast<SOCKET>(sock_));
            sock_ = ~uintptr_t(0);
        }
    }
}

bool ControlClient::connect(const std::string &host,
                            uint16_t port,
                            int timeout_ms,
                            std::string &error_out,
                            const std::atomic<bool> *cancel_flag) {
    close();

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        error_out = wsa_err("PWC1 socket failed");
        return false;
    }

    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&nodelay), sizeof(nodelay));
    DWORD tv = static_cast<DWORD>(timeout_ms);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) {
        closesocket(s);
        error_out = "Invalid host IPv4 address: " + host;
        return false;
    }

    if (!connect_nonblocking_ctrl(s, addr, timeout_ms, cancel_flag, error_out)) {
        closesocket(s);
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(send_mu_);
        sock_ = static_cast<uintptr_t>(s);
        const uint8_t magic[4] = {'P', 'W', 'C', '1'};
        if (!send_all_locked(magic, sizeof(magic), error_out)) {
            closesocket(s);
            sock_ = ~uintptr_t(0);
            return false;
        }
    }

    connected_.store(true);
    was_connected_.store(true);
    reconnect_requested_.store(false);
    stop_reader_.store(false);
    return true;
}

bool ControlClient::send_all_locked(const uint8_t *data, size_t len, std::string &error_out) {
    if (sock_ == ~uintptr_t(0)) {
        error_out = "PWC1 socket not connected";
        return false;
    }
    SOCKET s = static_cast<SOCKET>(sock_);
    size_t sent = 0;
    while (sent < len) {
        int chunk = static_cast<int>(len - sent > 0x400000 ? 0x400000 : len - sent);
        int n = send(s, reinterpret_cast<const char *>(data + sent), chunk, 0);
        if (n <= 0) {
            error_out = wsa_err("PWC1 TCP send failed");
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool ControlClient::send_frame(uint8_t msg_type, const uint8_t *payload, size_t len, std::string &error_out) {
    if (len > PWC1_MAX_PAYLOAD) {
        error_out = "PWC1 payload exceeds 16 MiB";
        return false;
    }
    std::lock_guard<std::mutex> lk(send_mu_);
    uint8_t hdr[5]{};
    hdr[0] = msg_type;
    write_be32(hdr + 1, static_cast<uint32_t>(len));
    if (!send_all_locked(hdr, sizeof(hdr), error_out)) {
        connected_.store(false);
        return false;
    }
    if (len > 0 && payload) {
        if (!send_all_locked(payload, len, error_out)) {
            connected_.store(false);
            return false;
        }
    }
    return true;
}

bool ControlClient::send_orientation(uint8_t orientation, std::string &error_out) {
    return send_frame(PWC1_MSG_SET_ORIENTATION, &orientation, 1, error_out);
}

bool ControlClient::send_input_mask(uint8_t mask, std::string &error_out) {
    return send_frame(PWC1_MSG_SET_INPUT_MASK, &mask, 1, error_out);
}

bool ControlClient::send_exclusive_mode(uint8_t mode, std::string &error_out) {
    return send_frame(PWC1_MSG_SET_EXCLUSIVE_MODE, &mode, 1, error_out);
}

bool ControlClient::send_color_config(uint8_t gamut, uint8_t gamma, uint16_t hdr_max_nits, std::string &error_out) {
    uint8_t payload[4]{};
    payload[0] = gamut;
    payload[1] = gamma;
    write_be16(payload + 2, hdr_max_nits);
    return send_frame(PWC1_MSG_SET_COLOR_CONFIG, payload, sizeof(payload), error_out);
}

bool ControlClient::send_audio_buffer_ms(uint16_t buffer_ms, std::string &error_out) {
    uint8_t payload[2]{};
    write_be16(payload, buffer_ms);
    return send_frame(PWC1_MSG_SET_AUDIO_BUFFER, payload, sizeof(payload), error_out);
}

bool ControlClient::send_session_mode(uint8_t session_mode, std::string &error_out) {
    return send_frame(PWC1_MSG_SET_SESSION_MODE, &session_mode, 1, error_out);
}

// Returns: 1 = ok, 0 = timeout (no data yet), -1 = closed/error/cancelled
int ControlClient::recv_exact_poll(uint8_t *dst, size_t len, int timeout_ms, const volatile int32_t *cancel_flag) {
    size_t got = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (got < len && !stop_reader_.load()) {
        if (cancel_flag && *cancel_flag != 0) return -1;
        SOCKET s = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lk(send_mu_);
            if (sock_ == ~uintptr_t(0)) return -1;
            s = static_cast<SOCKET>(sock_);
        }

        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return (got == 0) ? 0 : -1;
        }
        int rem_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        int slice_ms = rem_ms > 100 ? 100 : (rem_ms < 1 ? 1 : rem_ms);

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s, &rfds);
        timeval tv{};
        tv.tv_sec = slice_ms / 1000;
        tv.tv_usec = (slice_ms % 1000) * 1000;
        int r = select(0, &rfds, nullptr, nullptr, &tv);
        if (r < 0) return -1;
        if (r == 0) continue;

        int n = recv(s, reinterpret_cast<char *>(dst + got), static_cast<int>(len - got), 0);
        if (n <= 0) return -1;
        got += static_cast<size_t>(n);
    }
    return (got == len) ? 1 : -1;
}

void ControlClient::start_reader(InputInjector *injector) {
    if (reader_thread_.joinable()) {
        stop_reader_.store(true);
        reader_thread_.join();
    }
    stop_reader_.store(false);
    reader_thread_ = std::thread(&ControlClient::reader_loop, this, injector);
}

void ControlClient::reader_loop(InputInjector *injector) {
    std::vector<uint8_t> payload;
    while (!stop_reader_.load() && connected_.load()) {
        uint8_t hdr[5]{};
        int r = recv_exact_poll(hdr, sizeof(hdr), 250);
        if (r == 0) continue; // timeout, re-check stop_reader_
        if (r < 0) {
            connected_.store(false);
            break;
        }

        const uint8_t msg_type = hdr[0];
        const uint32_t plen = read_be32(hdr + 1);
        if (plen > PWC1_MAX_PAYLOAD) {
            connected_.store(false);
            break;
        }

        payload.resize(plen);
        if (plen > 0) {
            int pr = recv_exact_poll(payload.data(), plen, 5000);
            if (pr <= 0) {
                connected_.store(false);
                break;
            }
        }

        if (msg_type == PWC1_MSG_TELEMETRY && plen >= 12) {
            dec_avg_us_.store(read_be32(payload.data() + 0));
            dec_last_us_.store(read_be32(payload.data() + 4));
            dec_fps_x10_.store(read_be16(payload.data() + 8));
            dec_load_pct_x10_.store(read_be16(payload.data() + 10));
            last_telemetry_ms_.store(steady_now_ms());
        } else if (msg_type == PWC1_MSG_INPUT_EVENT && injector && plen >= 2) {
            injector->handle_event(payload.data(), payload.size());
        } else if (msg_type == PWC1_MSG_RECONNECT_REQUEST) {
            reconnect_requested_.store(true);
        }
    }
}

bool ControlClient::run_decode_bench(uint16_t width,
                                     uint16_t height,
                                     uint16_t target_fps,
                                     bool chroma444,
                                     bool hdr,
                                     uint16_t duration_ms,
                                     const uint8_t *frame_body,
                                     size_t frame_bytes,
                                     DecodeBenchResult &out,
                                     std::string &error_out,
                                     const volatile int32_t *cancel_flag) {
    out = {};
    if (!connected_.load()) {
        error_out = "PWC1 not connected";
        return false;
    }
    if (!frame_body || frame_bytes == 0 || frame_bytes + 14 > PWC1_MAX_PAYLOAD) {
        error_out = "Invalid decode bench frame body size";
        return false;
    }

    std::vector<uint8_t> req(14 + frame_bytes);
    write_be16(req.data() + 0, width);
    write_be16(req.data() + 2, height);
    write_be16(req.data() + 4, target_fps);
    req[6] = chroma444 ? 1 : 0;
    req[7] = hdr ? 1 : 0;
    write_be16(req.data() + 8, duration_ms);
    write_be32(req.data() + 10, static_cast<uint32_t>(frame_bytes));
    std::memcpy(req.data() + 14, frame_body, frame_bytes);

    if (!send_frame(PWC1_MSG_DECODE_BENCH_REQ, req.data(), req.size(), error_out)) {
        return false;
    }

    const int wait_total_ms = static_cast<int>(duration_ms) + 15000;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_total_ms);
    std::vector<uint8_t> payload;

    while (std::chrono::steady_clock::now() < deadline) {
        if (cancel_flag && *cancel_flag != 0) {
            error_out = "Cancelled";
            return false;
        }
        int rem_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now())
                .count());
        if (rem_ms <= 0) break;

        uint8_t hdr_buf[5]{};
        int r = recv_exact_poll(hdr_buf, sizeof(hdr_buf), rem_ms, cancel_flag);
        if (r == 0) continue;
        if (r < 0) {
            error_out = (cancel_flag && *cancel_flag != 0)
                            ? "Cancelled"
                            : "PWC1 connection closed while waiting for DECODE_BENCH_RESULT";
            return false;
        }

        const uint8_t msg_type = hdr_buf[0];
        const uint32_t plen = read_be32(hdr_buf + 1);
        if (plen > PWC1_MAX_PAYLOAD) {
            error_out = "PWC1 received oversized payload";
            return false;
        }
        payload.resize(plen);
        if (plen > 0) {
            int pr = recv_exact_poll(payload.data(), plen, 5000, cancel_flag);
            if (pr <= 0) {
                error_out = (cancel_flag && *cancel_flag != 0) ? "Cancelled" : "PWC1 truncated payload";
                return false;
            }
        }

        if (msg_type == PWC1_MSG_DECODE_BENCH_RESULT) {
            if (plen < 15) {
                error_out = "DECODE_BENCH_RESULT too short (" + std::to_string(plen) + " bytes)";
                return false;
            }
            out.ok = (payload[0] != 0);
            out.frames_decoded = read_be16(payload.data() + 1);
            out.elapsed_ms = read_be32(payload.data() + 3);
            out.avg_decode_us = read_be32(payload.data() + 7);
            out.p95_decode_us = read_be32(payload.data() + 11);
            return true;
        }
    }

    error_out = "Timed out waiting for DECODE_BENCH_RESULT";
    return false;
}

ControlTelemetry ControlClient::get_telemetry() const {
    ControlTelemetry t{};
    int64_t last_ms = last_telemetry_ms_.load();
    if (last_ms > 0 && (steady_now_ms() - last_ms) <= 3000) {
        t.dec_avg_us = dec_avg_us_.load();
        t.dec_last_us = dec_last_us_.load();
        t.dec_fps_x10 = dec_fps_x10_.load();
        t.dec_load_pct_x10 = dec_load_pct_x10_.load();
        t.fresh = true;
    }
    return t;
}

} // namespace usbdisplay
