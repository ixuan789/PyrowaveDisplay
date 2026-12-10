#include "pwd1.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <vulkan/vulkan.h>
#include "pyrowave.h"

#include <chrono>
#include <cstring>

namespace usbdisplay {

namespace {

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

std::string wsa_err(const char *op) {
    int code = WSAGetLastError();
    return std::string(op) + " (WSA " + std::to_string(code) + ")";
}

bool connect_nonblocking(SOCKET s,
                         const sockaddr_in &addr,
                         int timeout_ms,
                         const std::atomic<bool> *cancel_flag,
                         std::string &error_out) {
    u_long nonblock = 1;
    if (ioctlsocket(s, FIONBIO, &nonblock) != 0) {
        error_out = wsa_err("ioctlsocket(FIONBIO=1) failed");
        return false;
    }

    int rc = ::connect(s, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
    if (rc != 0) {
        int err = WSAGetLastError();
        if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) {
            error_out = "TCP connect failed (WSA " + std::to_string(err) + ")";
            return false;
        }

        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 3000);
        bool connected = false;
        while (!connected) {
            if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
                error_out = "TCP connect cancelled";
                return false;
            }
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                error_out = "TCP connect timed out";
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
                error_out = wsa_err("TCP connect select failed");
                return false;
            }
            if (sel == 0) continue;

            int so_err = 0;
            int optlen = sizeof(so_err);
            getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&so_err), &optlen);
            if (so_err != 0 || FD_ISSET(s, &efds)) {
                error_out = "TCP connect failed (WSA " + std::to_string(so_err) + ")";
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

WsaSession::WsaSession() {
    WSADATA wsa{};
    ok_ = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
}

WsaSession::~WsaSession() {
    if (ok_) WSACleanup();
}

Pwd1Client::~Pwd1Client() {
    close();
}

void Pwd1Client::close() {
    if (sock_ != ~uintptr_t(0)) {
        closesocket(static_cast<SOCKET>(sock_));
        sock_ = ~uintptr_t(0);
    }
}

bool Pwd1Client::connect(const std::string &host,
                         uint16_t port,
                         int width,
                         int height,
                         bool chroma444,
                         bool hdr,
                         int timeout_ms,
                         std::string &error_out,
                         const std::atomic<bool> *cancel_flag) {
    close();

    if (width < 16 || width > 4096 || height < 16 || height > 4096 ||
        static_cast<int64_t>(width) * height > 3840LL * 2160LL) {
        error_out = "Unsupported PWD1 dimensions: " + std::to_string(width) + "x" + std::to_string(height);
        return false;
    }
    if (!chroma444 && ((width & 1) || (height & 1))) {
        error_out = "4:2:0 requires even dimensions";
        return false;
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        error_out = wsa_err("socket failed");
        return false;
    }

    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&nodelay), sizeof(nodelay));
    int sndbuf = 2 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&sndbuf), sizeof(sndbuf));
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

    if (!connect_nonblocking(s, addr, timeout_ms, cancel_flag, error_out)) {
        closesocket(s);
        return false;
    }

    sock_ = static_cast<uintptr_t>(s);

    uint8_t header[12]{};
    header[0] = 'P';
    header[1] = 'W';
    header[2] = 'D';
    header[3] = '1';
    write_be16(header + 4, static_cast<uint16_t>(width));
    write_be16(header + 6, static_cast<uint16_t>(height));
    header[8] = chroma444 ? 1 : 0;
    header[9] = hdr ? 1 : 0;
    header[10] = 0;
    header[11] = 0;

    if (!send_all(header, sizeof(header), error_out)) {
        close();
        return false;
    }
    return true;
}

bool Pwd1Client::send_all(const uint8_t *data, size_t len, std::string &error_out) {
    if (sock_ == ~uintptr_t(0)) {
        error_out = "Socket not connected";
        return false;
    }
    SOCKET s = static_cast<SOCKET>(sock_);
    size_t sent = 0;
    while (sent < len) {
        // Send in 64 KiB slices so THREAD_PRIORITY_HIGHEST audio (PWA1) and control (PWC1) packets
        // can interleave cleanly through the shared ADB transport without waiting behind multi-MiB video bursts.
        int chunk = static_cast<int>(len - sent > 65536 ? 65536 : len - sent);
        int n = send(s, reinterpret_cast<const char *>(data + sent), chunk, 0);
        if (n <= 0) {
            error_out = wsa_err("TCP send failed");
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool Pwd1Client::recv_ack(std::string &error_out) {
    if (sock_ == ~uintptr_t(0)) {
        error_out = "Socket not connected";
        return false;
    }
    SOCKET s = static_cast<SOCKET>(sock_);
    uint8_t ack = 0;
    int n = recv(s, reinterpret_cast<char *>(&ack), 1, 0);
    if (n == 0) {
        error_out = "Receiver closed connection before ACK";
        return false;
    }
    if (n < 0) {
        error_out = wsa_err("TCP recv ACK failed");
        return false;
    }
    if (ack != PWD1_ACK_PRESENTED) {
        error_out = "Unexpected ACK byte: " + std::to_string(ack);
        return false;
    }
    return true;
}

bool Pwd1Client::send_frame_only(const pyrowave_packet *packets,
                                 size_t num_packets,
                                 const uint8_t *bitstream,
                                 size_t bitstream_size,
                                 size_t *wire_bytes_out,
                                 std::string &error_out) {
    if (num_packets == 0) {
        error_out = "Encoder produced zero packets";
        return false;
    }

    size_t frame_bytes = 0;
    for (size_t i = 0; i < num_packets; i++) {
        const auto &pkt = packets[i];
        if (pkt.size < 8 || (pkt.size & 3) != 0 || pkt.offset + pkt.size > bitstream_size) {
            error_out = "Invalid PyroWave packet slice";
            return false;
        }
        frame_bytes += 4 + pkt.size;
    }
    if (frame_bytes < 12 || frame_bytes > PWD1_FRAME_LIMIT) {
        error_out = "Encoded frame exceeds PWD1 16 MiB limit (" + std::to_string(frame_bytes) + " bytes)";
        return false;
    }

    const size_t total_bytes = 4 + frame_bytes;
    send_buf_.resize(total_bytes);
    uint8_t *dst = send_buf_.data();
    write_be32(dst, static_cast<uint32_t>(frame_bytes));
    dst += 4;

    for (size_t i = 0; i < num_packets; i++) {
        const auto &pkt = packets[i];
        write_be32(dst, static_cast<uint32_t>(pkt.size));
        dst += 4;
        std::memcpy(dst, bitstream + pkt.offset, pkt.size);
        dst += pkt.size;
    }

    if (wire_bytes_out) *wire_bytes_out = total_bytes;

    if (!send_all(send_buf_.data(), total_bytes, error_out)) {
        close();
        return false;
    }
    return true;
}

bool Pwd1Client::wait_ack(std::string &error_out) {
    if (!recv_ack(error_out)) {
        close();
        return false;
    }
    return true;
}

bool Pwd1Client::poll_ack_ready(int timeout_ms) {
    if (sock_ == ~uintptr_t(0)) return false;
    SOCKET s = static_cast<SOCKET>(sock_);
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    int r = select(0, &rfds, nullptr, nullptr, &tv);
    return r > 0;
}

bool Pwd1Client::send_frame(const pyrowave_packet *packets,
                            size_t num_packets,
                            const uint8_t *bitstream,
                            size_t bitstream_size,
                            size_t *wire_bytes_out,
                            std::string &error_out) {
    if (!send_frame_only(packets, num_packets, bitstream, bitstream_size, wire_bytes_out, error_out)) {
        return false;
    }
    return wait_ack(error_out);
}

} // namespace usbdisplay
