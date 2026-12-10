#include "audio.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace usbdisplay {

namespace {

std::string wide_to_utf8(const std::wstring &w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring utf8_to_wide(const std::string &s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::wstring to_lower_w(const std::wstring &s) {
    std::wstring out = s;
    for (auto &ch : out) ch = static_cast<wchar_t>(std::towlower(ch));
    return out;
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

bool send_all_sock(SOCKET s, const uint8_t *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, reinterpret_cast<const char *>(data + sent), static_cast<int>(len - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

std::wstring get_device_friendly_name(IMMDevice *dev) {
    ComPtr<IPropertyStore> props;
    if (FAILED(dev->OpenPropertyStore(STGM_READ, &props))) return L"(Unknown Audio Device)";
    PROPVARIANT var;
    PropVariantInit(&var);
    std::wstring name = L"(Unknown Audio Device)";
    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var))) {
        if (var.vt == VT_LPWSTR && var.pwszVal) {
            name = var.pwszVal;
        }
    }
    PropVariantClear(&var);
    return name;
}

std::wstring get_device_id(IMMDevice *dev) {
    LPWSTR id = nullptr;
    if (FAILED(dev->GetId(&id)) || !id) return {};
    std::wstring out(id);
    CoTaskMemFree(id);
    return out;
}

bool is_ieee_float(const WAVEFORMATEX *wf) {
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(wf);
        return IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != FALSE;
    }
    return false;
}

int16_t float_to_s16(float f) {
    if (f >= 1.0f) return 32767;
    if (f <= -1.0f) return -32768;
    return static_cast<int16_t>(std::lrintf(f * 32767.0f));
}

} // namespace

std::vector<AudioDeviceInfo> enumerate_audio_render_devices() {
    std::vector<AudioDeviceInfo> result;
    HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool need_uninit = SUCCEEDED(hr_co);

    ComPtr<IMMDeviceEnumerator> enumerator;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   IID_PPV_ARGS(&enumerator)))) {
        std::wstring def_id;
        ComPtr<IMMDevice> def_dev;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &def_dev))) {
            def_id = get_device_id(def_dev.Get());
        }

        ComPtr<IMMDeviceCollection> col;
        if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
            UINT count = 0;
            col->GetCount(&count);
            for (UINT i = 0; i < count; i++) {
                ComPtr<IMMDevice> dev;
                if (SUCCEEDED(col->Item(i, &dev))) {
                    AudioDeviceInfo info;
                    info.id = get_device_id(dev.Get());
                    info.name = get_device_friendly_name(dev.Get());
                    info.is_default = (!def_id.empty() && info.id == def_id);
                    result.push_back(std::move(info));
                }
            }
        }
    }

    if (need_uninit) CoUninitialize();
    return result;
}

AudioStreamer::~AudioStreamer() {
    stop();
}

void AudioStreamer::start(const std::string &host, uint16_t port, const std::string &device_filter, LogFn log_fn, uint16_t buffer_ms) {
    stop();
    host_ = host;
    port_ = port;
    device_filter_ = device_filter;
    log_fn_ = std::move(log_fn);
    set_buffer_ms(buffer_ms);
    stop_.store(false);
    streaming_.store(false);
    worker_ = std::thread(&AudioStreamer::run_loop, this);
}

void AudioStreamer::set_buffer_ms(uint16_t buffer_ms) {
    uint16_t clamped = static_cast<uint16_t>(std::clamp<int>(buffer_ms > 0 ? buffer_ms : 100, 15, 200));
    buffer_ms_.store(clamped, std::memory_order_release);
}

void AudioStreamer::stop() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_.store(true);
        if (active_sock_ != ~uintptr_t(0)) {
            shutdown(static_cast<SOCKET>(active_sock_), SD_BOTH);
        }
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    streaming_.store(false);
}

void AudioStreamer::sleep_interruptible(int ms) {
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait_for(lk, std::chrono::milliseconds(ms), [this]() { return stop_.load(); });
}

std::string AudioStreamer::active_device_name() const {
    std::lock_guard<std::mutex> lk(const_cast<std::mutex &>(mu_));
    return active_dev_utf8_;
}

void AudioStreamer::run_loop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool need_uninit = SUCCEEDED(hr_co);

    const std::wstring filter_lower = to_lower_w(utf8_to_wide(device_filter_));
    std::string last_err;
    auto log_err_once = [&](const std::string &msg) {
        if (msg != last_err) {
            last_err = msg;
            emit_log(log_fn_, kLogWarn, "[音频] " + msg);
        }
    };

    while (!stop_.load()) {
        ComPtr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    IID_PPV_ARGS(&enumerator)))) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        ComPtr<IMMDevice> device;
        if (filter_lower.empty()) {
            enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        } else {
            ComPtr<IMMDeviceCollection> col;
            if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
                UINT count = 0;
                col->GetCount(&count);
                for (UINT i = 0; i < count; i++) {
                    ComPtr<IMMDevice> cand;
                    if (SUCCEEDED(col->Item(i, &cand))) {
                        std::wstring name = to_lower_w(get_device_friendly_name(cand.Get()));
                        if (name.find(filter_lower) != std::wstring::npos) {
                            device = cand;
                            break;
                        }
                    }
                }
            }
        }

        if (!device) {
            log_err_once(filter_lower.empty() ? "未找到默认音频播放设备" : ("未匹配到音频设备: " + device_filter_));
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        std::string cur_dev_utf8 = wide_to_utf8(get_device_friendly_name(device.Get()));
        {
            std::lock_guard<std::mutex> lk(mu_);
            active_dev_utf8_ = cur_dev_utf8;
        }
        const std::wstring opened_dev_id = get_device_id(device.Get());

        ComPtr<IAudioClient> client;
        if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void **>(client.GetAddressOf())))) {
            log_err_once("激活 IAudioClient 失败: " + cur_dev_utf8);
            sleep_interruptible(500);
            continue;
        }

        // Prefer 48kHz 16-bit stereo PCM via Windows audio engine autoconvert.
        WAVEFORMATEX want{};
        want.wFormatTag = WAVE_FORMAT_PCM;
        want.nChannels = 2;
        want.nSamplesPerSec = 48000;
        want.wBitsPerSample = 16;
        want.nBlockAlign = want.nChannels * (want.wBitsPerSample / 8);
        want.nAvgBytesPerSec = want.nSamplesPerSec * want.nBlockAlign;

        const uint16_t cur_buf_ms = buffer_ms_.load(std::memory_order_acquire);
        const REFERENCE_TIME buf_dur = static_cast<REFERENCE_TIME>(std::clamp<int>(cur_buf_ms, 15, 100)) * 10000LL; // 100ns units
        bool direct_pcm16 = false;
        uint32_t out_rate = 48000;
        uint16_t src_channels = 2;
        uint16_t src_bits = 16;
        bool src_float = false;

        HRESULT hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
            buf_dur,
            0,
            &want,
            nullptr);

        if (SUCCEEDED(hr)) {
            direct_pcm16 = true;
            out_rate = want.nSamplesPerSec;
            src_channels = 2;
            src_bits = 16;
        } else {
            // Re-activate a fresh IAudioClient before retrying with native mix format.
            client.Reset();
            if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void **>(client.GetAddressOf())))) {
                log_err_once("重新激活 IAudioClient 失败: " + cur_dev_utf8);
                sleep_interruptible(500);
                continue;
            }
            WAVEFORMATEX *mix = nullptr;
            if (FAILED(client->GetMixFormat(&mix)) || !mix) {
                log_err_once("GetMixFormat 失败: " + cur_dev_utf8);
                sleep_interruptible(500);
                continue;
            }
            out_rate = mix->nSamplesPerSec;
            src_channels = mix->nChannels;
            src_bits = mix->wBitsPerSample;
            src_float = is_ieee_float(mix);
            hr = client->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK,
                buf_dur,
                0,
                mix,
                nullptr);
            CoTaskMemFree(mix);
            if (FAILED(hr)) {
                char buf[128];
                std::snprintf(buf, sizeof(buf), "WASAPI Loopback Initialize 失败 (0x%08X): %s",
                              static_cast<unsigned>(hr), cur_dev_utf8.c_str());
                log_err_once(buf);
                sleep_interruptible(500);
                continue;
            }
        }

        ComPtr<IAudioCaptureClient> capture;
        if (FAILED(client->GetService(IID_PPV_ARGS(&capture)))) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        // Connect TCP socket to Android AudioReceiver (PWA1).
        SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock == INVALID_SOCKET) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }
        int nodelay = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&nodelay), sizeof(nodelay));
        int sndbuf = 131072;
        setsockopt(sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char *>(&sndbuf), sizeof(sndbuf));
        DWORD tv = 3000;
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port_);
        inet_pton(AF_INET, host_.c_str(), &addr.sin_addr);

        // Non-blocking connect with interruptible 100ms slices so stop() returns promptly.
        bool conn_ok = false;
        {
            u_long nb = 1;
            ioctlsocket(sock, FIONBIO, &nb);
            int rc = ::connect(sock, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
            if (rc == 0) {
                conn_ok = true;
            } else {
                int werr = WSAGetLastError();
                if (werr == WSAEWOULDBLOCK || werr == WSAEINPROGRESS) {
                    auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
                    while (!stop_.load() && std::chrono::steady_clock::now() < dl) {
                        fd_set wfds, efds;
                        FD_ZERO(&wfds); FD_ZERO(&efds);
                        FD_SET(sock, &wfds); FD_SET(sock, &efds);
                        timeval stv{0, 100000};
                        int sr = select(0, nullptr, &wfds, &efds, &stv);
                        if (sr < 0) break;
                        if (sr == 0) continue;
                        int so_err = 0;
                        int optlen = sizeof(so_err);
                        getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&so_err), &optlen);
                        if (so_err == 0 && !FD_ISSET(sock, &efds) && FD_ISSET(sock, &wfds)) {
                            conn_ok = true;
                        }
                        break;
                    }
                }
            }
            nb = 0;
            ioctlsocket(sock, FIONBIO, &nb);
        }
        if (!conn_ok) {
            if (!stop_.load()) {
                log_err_once("等待平板音频端口 " + std::to_string(port_) + " 就绪...");
            }
            closesocket(sock);
            sleep_interruptible(500);
            continue;
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            active_sock_ = static_cast<uintptr_t>(sock);
        }

        uint8_t hdr[12]{};
        hdr[0] = 'P'; hdr[1] = 'W'; hdr[2] = 'A'; hdr[3] = '1';
        write_be32(hdr + 4, out_rate);
        hdr[8] = 2;  // stereo
        hdr[9] = 16; // 16-bit signed LE PCM
        write_be16(hdr + 10, 0);
        if (!send_all_sock(sock, hdr, sizeof(hdr))) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                active_sock_ = ~uintptr_t(0);
            }
            closesocket(sock);
            sleep_interruptible(500);
            continue;
        }

        if (FAILED(client->Start())) {
            log_err_once("WASAPI Start 失败: " + cur_dev_utf8);
            {
                std::lock_guard<std::mutex> lk(mu_);
                active_sock_ = ~uintptr_t(0);
            }
            closesocket(sock);
            sleep_interruptible(500);
            continue;
        }

        last_err.clear();
        {
            char msg[256];
            std::snprintf(msg, sizeof(msg), "[音频] 已连接平板: %s (%uHz 16-bit 立体声 %s)",
                          cur_dev_utf8.c_str(), out_rate, direct_pcm16 ? "直通" : "软件混音");
            emit_log(log_fn_, kLogInfo, msg);
        }
        streaming_.store(true);
        std::vector<uint8_t> pkt_buf;
        std::vector<uint8_t> drain_pcm;
        auto last_def_check = std::chrono::steady_clock::now();
        auto last_send_time = std::chrono::steady_clock::now();
        bool broken = false;

        while (!stop_.load() && !broken) {
            auto now = std::chrono::steady_clock::now();
            // If following default device, periodically check if Windows default output changed (even while playing).
            if (filter_lower.empty() && now - last_def_check >= std::chrono::seconds(2)) {
                last_def_check = now;
                ComPtr<IMMDevice> cur_def;
                if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &cur_def))) {
                    if (get_device_id(cur_def.Get()) != opened_dev_id) {
                        broken = true;
                        break;
                    }
                }
            }

            UINT32 packet_frames = 0;
            hr = capture->GetNextPacketSize(&packet_frames);
            if (FAILED(hr)) {
                broken = true;
                break;
            }
            if (packet_frames == 0) {
                if (now - last_send_time >= std::chrono::seconds(1)) {
                    uint8_t keepalive[4] = {0, 0, 0, 0};
                    if (!send_all_sock(sock, keepalive, sizeof(keepalive))) {
                        broken = true;
                        break;
                    }
                    last_send_time = now;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                continue;
            }

            drain_pcm.clear();
            while (packet_frames > 0 && !stop_.load() && !broken) {
                BYTE *data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
                if (FAILED(hr)) {
                    broken = true;
                    break;
                }

                if (frames > 0) {
                    const size_t payload_bytes = static_cast<size_t>(frames) * 4; // 2ch * 16-bit
                    const size_t old_sz = drain_pcm.size();
                    drain_pcm.resize(old_sz + payload_bytes);
                    uint8_t *dst = drain_pcm.data() + old_sz;

                    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                        std::memset(dst, 0, payload_bytes);
                    } else if (direct_pcm16) {
                        std::memcpy(dst, data, payload_bytes);
                    } else if (src_float && src_bits == 32) {
                        const float *src = reinterpret_cast<const float *>(data);
                        int16_t *out = reinterpret_cast<int16_t *>(dst);
                        for (UINT32 f = 0; f < frames; f++) {
                            float l = src[f * src_channels];
                            float r = (src_channels >= 2) ? src[f * src_channels + 1] : l;
                            out[f * 2 + 0] = float_to_s16(l);
                            out[f * 2 + 1] = float_to_s16(r);
                        }
                    } else if (!src_float && src_bits == 16) {
                        const int16_t *src = reinterpret_cast<const int16_t *>(data);
                        int16_t *out = reinterpret_cast<int16_t *>(dst);
                        for (UINT32 f = 0; f < frames; f++) {
                            int16_t l = src[f * src_channels];
                            int16_t r = (src_channels >= 2) ? src[f * src_channels + 1] : l;
                            out[f * 2 + 0] = l;
                            out[f * 2 + 1] = r;
                        }
                    } else {
                        std::memset(dst, 0, payload_bytes);
                    }
                }

                capture->ReleaseBuffer(frames);
                if (FAILED(capture->GetNextPacketSize(&packet_frames))) {
                    broken = true;
                    break;
                }
            }

            if (!broken && !drain_pcm.empty()) {
                // Scale WASAPI backlog threshold dynamically with user-configured audio buffer.
                const uint32_t cfg_ms = static_cast<uint32_t>(buffer_ms_.load(std::memory_order_acquire));
                const uint32_t max_ms = std::max<uint32_t>(30u, cfg_ms * 2u);
                const uint32_t keep_ms = std::max<uint32_t>(15u, cfg_ms);
                const size_t max_backlog_bytes = static_cast<size_t>(out_rate) * max_ms / 1000u * 4u;
                const size_t keep_fresh_bytes = static_cast<size_t>(out_rate) * keep_ms / 1000u * 4u;

                const uint8_t *send_ptr = drain_pcm.data();
                size_t send_bytes = drain_pcm.size();
                if (send_bytes > max_backlog_bytes && keep_fresh_bytes < send_bytes) {
                    const size_t skip = (send_bytes - keep_fresh_bytes) & ~size_t(3u);
                    send_ptr += skip;
                    send_bytes -= skip;
                }

                pkt_buf.resize(4 + send_bytes);
                write_be32(pkt_buf.data(), static_cast<uint32_t>(send_bytes));
                std::memcpy(pkt_buf.data() + 4, send_ptr, send_bytes);
                if (!send_all_sock(sock, pkt_buf.data(), pkt_buf.size())) {
                    broken = true;
                } else {
                    last_send_time = std::chrono::steady_clock::now();
                }
            }
        }

        streaming_.store(false);
        client->Stop();
        {
            std::lock_guard<std::mutex> lk(mu_);
            active_sock_ = ~uintptr_t(0);
        }
        closesocket(sock);
        if (!stop_.load()) {
            sleep_interruptible(300);
        }
    }

    if (need_uninit) CoUninitialize();
}

} // namespace usbdisplay
