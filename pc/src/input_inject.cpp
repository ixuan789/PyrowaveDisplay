#include "input_inject.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <vector>

namespace usbdisplay {

namespace {

uint16_t read_be16(const uint8_t *p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

int16_t read_be_i16(const uint8_t *p) {
    return static_cast<int16_t>(read_be16(p));
}

uint32_t read_be32(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

float read_be_f32(const uint8_t *p) {
    uint32_t bits = read_be32(p);
    float val = 0.0f;
    std::memcpy(&val, &bits, sizeof(val));
    return val;
}

// Dynamic Win32 synthetic pointer APIs (Windows 10 1809+)
using PfnCreateSyntheticPointerDevice = HANDLE(WINAPI *)(POINTER_INPUT_TYPE, ULONG, POINTER_FEEDBACK_MODE);
using PfnInjectSyntheticPointerInput = BOOL(WINAPI *)(HANDLE, const POINTER_TYPE_INFO *, UINT32);
using PfnDestroySyntheticPointerDevice = VOID(WINAPI *)(HANDLE);

struct SyntheticPointerApi {
    PfnCreateSyntheticPointerDevice create_dev = nullptr;
    PfnInjectSyntheticPointerInput inject = nullptr;
    PfnDestroySyntheticPointerDevice destroy_dev = nullptr;

    static const SyntheticPointerApi &instance() {
        static SyntheticPointerApi api;
        static std::once_flag once;
        std::call_once(once, []() {
            HMODULE u32 = GetModuleHandleW(L"user32.dll");
            if (!u32) u32 = LoadLibraryW(L"user32.dll");
            if (!u32) return;
            api.create_dev = reinterpret_cast<PfnCreateSyntheticPointerDevice>(
                GetProcAddress(u32, "CreateSyntheticPointerDevice"));
            api.inject = reinterpret_cast<PfnInjectSyntheticPointerInput>(
                GetProcAddress(u32, "InjectSyntheticPointerInput"));
            api.destroy_dev = reinterpret_cast<PfnDestroySyntheticPointerDevice>(
                GetProcAddress(u32, "DestroySyntheticPointerDevice"));
        });
        return api;
    }

    bool available() const {
        return create_dev != nullptr && inject != nullptr && destroy_dev != nullptr;
    }
};

// Ensure touch/pen/mouse coordinate injection runs in Per-Monitor-V2 DPI awareness
// so ptPixelLocation and GetSystemMetrics(SM_*VIRTUALSCREEN) always match DXGI physical coordinates.
void ensure_input_thread_per_monitor_dpi() {
    thread_local bool configured = false;
    if (configured) return;
    configured = true;
    using PfnSetThreadDpiAwarenessContext = DPI_AWARENESS_CONTEXT(WINAPI *)(DPI_AWARENESS_CONTEXT);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32) return;
    auto fn = reinterpret_cast<PfnSetThreadDpiAwarenessContext>(
        GetProcAddress(u32, "SetThreadDpiAwarenessContext"));
    if (fn) {
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }
}

// InitializeTouchInjection is process-wide; initialize once via std::call_once so
// repeated sessions inside a single WinUI 3 process never fail with ERROR_ALREADY_INITIALIZED.
bool ensure_process_touch_injection(DWORD &err_out) {
    static std::once_flag once;
    static bool ready = false;
    static DWORD init_err = 0;
    std::call_once(once, []() {
        if (InitializeTouchInjection(10, TOUCH_FEEDBACK_DEFAULT) != FALSE) {
            ready = true;
        } else {
            init_err = GetLastError();
            if (init_err == ERROR_ALREADY_INITIALIZED) {
                ready = true;
            }
        }
    });
    err_out = init_err;
    return ready;
}

// Maps Android KeyEvent KEYCODE_* to Win32 VK_* + extended key flag.
WORD map_android_keycode_to_vk(uint32_t kc, bool &extended_out) {
    extended_out = false;
    if (kc >= 7 && kc <= 16) return static_cast<WORD>('0' + (kc - 7));       // KEYCODE_0..9
    if (kc >= 29 && kc <= 54) return static_cast<WORD>('A' + (kc - 29));     // KEYCODE_A..Z
    if (kc >= 131 && kc <= 142) return static_cast<WORD>(VK_F1 + (kc - 131)); // KEYCODE_F1..F12
    if (kc >= 144 && kc <= 153) return static_cast<WORD>(VK_NUMPAD0 + (kc - 144));

    switch (kc) {
        case 4:   return VK_BROWSER_BACK;
        case 19:  extended_out = true; return VK_UP;
        case 20:  extended_out = true; return VK_DOWN;
        case 21:  extended_out = true; return VK_LEFT;
        case 22:  extended_out = true; return VK_RIGHT;
        case 23:  return VK_RETURN;
        case 24:  return VK_VOLUME_UP;
        case 25:  return VK_VOLUME_DOWN;
        case 55:  return VK_OEM_COMMA;
        case 56:  return VK_OEM_PERIOD;
        case 57:  return VK_LMENU;
        case 58:  extended_out = true; return VK_RMENU;
        case 59:  return VK_LSHIFT;
        case 60:  return VK_RSHIFT;
        case 61:  return VK_TAB;
        case 62:  return VK_SPACE;
        case 66:  return VK_RETURN;
        case 67:  return VK_BACK;
        case 68:  return VK_OEM_3;      // `
        case 69:  return VK_OEM_MINUS;  // -
        case 70:  return VK_OEM_PLUS;   // =
        case 71:  return VK_OEM_4;      // [
        case 72:  return VK_OEM_6;      // ]
        case 73:  return VK_OEM_5;      // backslash
        case 74:  return VK_OEM_1;      // ;
        case 75:  return VK_OEM_7;      // '
        case 76:  return VK_OEM_2;      // /
        case 92:  extended_out = true; return VK_PRIOR;
        case 93:  extended_out = true; return VK_NEXT;
        case 111: return VK_ESCAPE;
        case 112: extended_out = true; return VK_DELETE;
        case 113: return VK_LCONTROL;
        case 114: extended_out = true; return VK_RCONTROL;
        case 115: return VK_CAPITAL;
        case 116: return VK_SCROLL;
        case 117: extended_out = true; return VK_LWIN;
        case 118: extended_out = true; return VK_RWIN;
        case 120: extended_out = true; return VK_SNAPSHOT;
        case 121: return VK_PAUSE;
        case 122: extended_out = true; return VK_HOME;
        case 123: extended_out = true; return VK_END;
        case 124: extended_out = true; return VK_INSERT;
        case 143: return VK_NUMLOCK;
        case 154: extended_out = true; return VK_DIVIDE;
        case 155: return VK_MULTIPLY;
        case 156: return VK_SUBTRACT;
        case 157: return VK_ADD;
        case 158: return VK_DECIMAL;
        case 160: extended_out = true; return VK_RETURN;
        case 164: return VK_VOLUME_MUTE;
        case 85:  return VK_MEDIA_PLAY_PAUSE;
        case 86:  return VK_MEDIA_STOP;
        case 87:  return VK_MEDIA_NEXT_TRACK;
        case 88:  return VK_MEDIA_PREV_TRACK;
        default:  return 0;
    }
}

// Maps Linux evdev KEY_* codes (linux/input-event-codes.h) to Win32 VK_* + extended key flag.
WORD map_linux_keycode_to_vk(uint16_t code, bool &extended_out) {
    extended_out = false;
    switch (code) {
        case 1:   return VK_ESCAPE;
        case 2:   return '1';
        case 3:   return '2';
        case 4:   return '3';
        case 5:   return '4';
        case 6:   return '5';
        case 7:   return '6';
        case 8:   return '7';
        case 9:   return '8';
        case 10:  return '9';
        case 11:  return '0';
        case 12:  return VK_OEM_MINUS;
        case 13:  return VK_OEM_PLUS;
        case 14:  return VK_BACK;
        case 15:  return VK_TAB;
        case 16:  return 'Q';
        case 17:  return 'W';
        case 18:  return 'E';
        case 19:  return 'R';
        case 20:  return 'T';
        case 21:  return 'Y';
        case 22:  return 'U';
        case 23:  return 'I';
        case 24:  return 'O';
        case 25:  return 'P';
        case 26:  return VK_OEM_4;      // [
        case 27:  return VK_OEM_6;      // ]
        case 28:  return VK_RETURN;
        case 29:  return VK_LCONTROL;
        case 30:  return 'A';
        case 31:  return 'S';
        case 32:  return 'D';
        case 33:  return 'F';
        case 34:  return 'G';
        case 35:  return 'H';
        case 36:  return 'J';
        case 37:  return 'K';
        case 38:  return 'L';
        case 39:  return VK_OEM_1;      // ;
        case 40:  return VK_OEM_7;      // '
        case 41:  return VK_OEM_3;      // `
        case 42:  return VK_LSHIFT;
        case 43:  return VK_OEM_5;      // backslash
        case 44:  return 'Z';
        case 45:  return 'X';
        case 46:  return 'C';
        case 47:  return 'V';
        case 48:  return 'B';
        case 49:  return 'N';
        case 50:  return 'M';
        case 51:  return VK_OEM_COMMA;
        case 52:  return VK_OEM_PERIOD;
        case 53:  return VK_OEM_2;      // /
        case 54:  return VK_RSHIFT;
        case 55:  return VK_MULTIPLY;
        case 56:  return VK_LMENU;
        case 57:  return VK_SPACE;
        case 58:  return VK_CAPITAL;
        case 59:  return VK_F1;
        case 60:  return VK_F2;
        case 61:  return VK_F3;
        case 62:  return VK_F4;
        case 63:  return VK_F5;
        case 64:  return VK_F6;
        case 65:  return VK_F7;
        case 66:  return VK_F8;
        case 67:  return VK_F9;
        case 68:  return VK_F10;
        case 69:  extended_out = true; return VK_NUMLOCK;
        case 70:  return VK_SCROLL;
        case 71:  return VK_NUMPAD7;
        case 72:  return VK_NUMPAD8;
        case 73:  return VK_NUMPAD9;
        case 74:  return VK_SUBTRACT;
        case 75:  return VK_NUMPAD4;
        case 76:  return VK_NUMPAD5;
        case 77:  return VK_NUMPAD6;
        case 78:  return VK_ADD;
        case 79:  return VK_NUMPAD1;
        case 80:  return VK_NUMPAD2;
        case 81:  return VK_NUMPAD3;
        case 82:  return VK_NUMPAD0;
        case 83:  return VK_DECIMAL;
        case 86:  return VK_OEM_102;
        case 87:  return VK_F11;
        case 88:  return VK_F12;
        case 96:  extended_out = true; return VK_RETURN;
        case 97:  extended_out = true; return VK_RCONTROL;
        case 98:  extended_out = true; return VK_DIVIDE;
        case 99:  extended_out = true; return VK_SNAPSHOT;
        case 100: extended_out = true; return VK_RMENU;
        case 102: extended_out = true; return VK_HOME;
        case 103: extended_out = true; return VK_UP;
        case 104: extended_out = true; return VK_PRIOR;
        case 105: extended_out = true; return VK_LEFT;
        case 106: extended_out = true; return VK_RIGHT;
        case 107: extended_out = true; return VK_END;
        case 108: extended_out = true; return VK_DOWN;
        case 109: extended_out = true; return VK_NEXT;
        case 110: extended_out = true; return VK_INSERT;
        case 111: extended_out = true; return VK_DELETE;
        case 113: return VK_VOLUME_MUTE;
        case 114: return VK_VOLUME_DOWN;
        case 115: return VK_VOLUME_UP;
        case 119: return VK_PAUSE;
        case 125: extended_out = true; return VK_LWIN;
        case 126: extended_out = true; return VK_RWIN;
        case 127: extended_out = true; return VK_APPS;
        case 163: return VK_MEDIA_NEXT_TRACK;
        case 164: return VK_MEDIA_PLAY_PAUSE;
        case 165: return VK_MEDIA_PREV_TRACK;
        case 166: return VK_MEDIA_STOP;
        default:  return 0;
    }
}

} // namespace

InputInjector::InputInjector() = default;

InputInjector::~InputInjector() {
    reset_all();
    std::lock_guard<std::mutex> lk(mu_);
    const auto &api = SyntheticPointerApi::instance();
    if (pen_device_ && api.destroy_dev) {
        api.destroy_dev(static_cast<HANDLE>(pen_device_));
        pen_device_ = nullptr;
    }
}

void InputInjector::set_log_callback(LogFn log_fn) {
    std::lock_guard<std::mutex> lk(mu_);
    log_fn_ = std::move(log_fn);
}

void InputInjector::reset_all() {
    set_trackpad_present(false);
    reset_trackpad();
    std::lock_guard<std::mutex> lk(mu_);
    if (!active_touches_.empty() && touch_ready_) {
        std::vector<POINTER_TOUCH_INFO> batch;
        batch.reserve(std::min<size_t>(active_touches_.size(), 10));
        for (auto &kv : active_touches_) {
            if (batch.size() >= 10) break;
            kv.second.pointerInfo.pointerFlags = POINTER_FLAG_UP | POINTER_FLAG_CANCELED;
            batch.push_back(kv.second);
        }
        if (!batch.empty()) {
            InjectTouchInput(static_cast<UINT32>(batch.size()), batch.data());
        }
    }
    active_touches_.clear();
}

void InputInjector::set_target_rect(RECT rect) {
    std::lock_guard<std::mutex> lk(mu_);
    if (rect.right > rect.left && rect.bottom > rect.top) {
        target_rect_ = rect;
    }
}

void InputInjector::map_norm_to_pixel(float nx, float ny, LONG &px, LONG &py) const {
    float cx = std::clamp(nx, 0.0f, 1.0f);
    float cy = std::clamp(ny, 0.0f, 1.0f);
    LONG w = std::max<LONG>(1, target_rect_.right - target_rect_.left);
    LONG h = std::max<LONG>(1, target_rect_.bottom - target_rect_.top);
    px = target_rect_.left + static_cast<LONG>(std::lround(cx * static_cast<double>(w - 1)));
    py = target_rect_.top + static_cast<LONG>(std::lround(cy * static_cast<double>(h - 1)));
}

void InputInjector::send_mouse_abs_move(float nx, float ny, DWORD extra_flags) {
    LONG px = 0, py = 0;
    map_norm_to_pixel(nx, ny, px, py);

    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
    int vh = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));

    LONG abs_x = static_cast<LONG>(std::lround(((px - vx) * 65535.0) / std::max(1, vw - 1)));
    LONG abs_y = static_cast<LONG>(std::lround(((py - vy) * 65535.0) / std::max(1, vh - 1)));

    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = std::clamp<LONG>(abs_x, 0, 65535);
    in.mi.dy = std::clamp<LONG>(abs_y, 0, 65535);
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | extra_flags;
    SendInput(1, &in, sizeof(in));
}

bool InputInjector::ensure_touch_initialized() {
    if (!touch_attempted_) {
        touch_attempted_ = true;
        DWORD err = 0;
        touch_ready_ = ensure_process_touch_injection(err);
        if (!touch_ready_) {
            char msg[160];
            std::snprintf(msg, sizeof(msg), "[input] InitializeTouchInjection failed (err=%lu), touch will fall back to mouse",
                          static_cast<unsigned long>(err));
            emit_log(log_fn_, kLogWarn, msg);
        }
    }
    return touch_ready_;
}

bool InputInjector::ensure_pen_initialized() {
    if (!pen_attempted_) {
        pen_attempted_ = true;
        const auto &api = SyntheticPointerApi::instance();
        if (api.available()) {
            HANDLE h = api.create_dev(PT_PEN, 1, POINTER_FEEDBACK_DEFAULT);
            if (h) {
                pen_device_ = h;
                pen_ready_ = true;
            } else {
                char msg[160];
                std::snprintf(msg, sizeof(msg), "[input] CreateSyntheticPointerDevice(PT_PEN) failed (err=%lu), stylus will fall back to mouse",
                              static_cast<unsigned long>(GetLastError()));
                emit_log(log_fn_, kLogWarn, msg);
            }
        }
    }
    return pen_ready_;
}

void InputInjector::handle_event(const uint8_t *payload, size_t len) {
    if (!payload || len < 2) return;
    ensure_input_thread_per_monitor_dpi();
    std::lock_guard<std::mutex> lk(mu_);

    const uint8_t sub_type = payload[0];
    switch (sub_type) {
        case 0x01: handle_touch(payload, len); break;
        case 0x02: handle_stylus(payload, len); break;
        case 0x03: handle_keyboard(payload, len); break;
        case 0x04: handle_mouse(payload, len); break;
        case 0x05: handle_gamepad(payload, len); break;
        default: break;
    }
}

void InputInjector::handle_touch(const uint8_t *payload, size_t len) {
    // [u8 0x01][u8 count] + count * [u32 pointer_id][u8 action][f32 norm_x][f32 norm_y][f32 pressure]
    if (len < 2) return;
    const uint8_t count = payload[1];
    if (count == 0) return;
    const size_t stride = 17;
    if (len < 2 + static_cast<size_t>(count) * stride) return;

    if (!ensure_touch_initialized()) {
        // Fallback: single-pointer mouse emulation for first contact
        const uint8_t *c = payload + 2;
        uint8_t action = c[4];
        float nx = read_be_f32(c + 5);
        float ny = read_be_f32(c + 9);
        if (action == 0) send_mouse_abs_move(nx, ny, MOUSEEVENTF_LEFTDOWN);
        else if (action == 1) send_mouse_abs_move(nx, ny, 0);
        else send_mouse_abs_move(nx, ny, MOUSEEVENTF_LEFTUP);
        return;
    }

    // Track which active contacts are still present in this Android MotionEvent.
    // Any previously active pointer missing from the packet has already lifted -> lift cleanly.
    std::vector<uint32_t> incoming_pids;
    incoming_pids.reserve(count);
    for (uint8_t i = 0; i < count; i++) {
        const uint8_t *c = payload + 2 + static_cast<size_t>(i) * stride;
        incoming_pids.push_back(read_be32(c));
    }

    std::vector<uint32_t> to_remove;
    for (auto &kv : active_touches_) {
        bool still_present = std::find(incoming_pids.begin(), incoming_pids.end(), kv.first) != incoming_pids.end();
        if (still_present) {
            kv.second.pointerInfo.pointerFlags =
                POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        } else {
            kv.second.pointerInfo.pointerFlags = POINTER_FLAG_UP;
            to_remove.push_back(kv.first);
        }
    }

    for (uint8_t i = 0; i < count; i++) {
        const uint8_t *c = payload + 2 + static_cast<size_t>(i) * stride;
        uint32_t pid = read_be32(c);
        uint8_t action = c[4];
        float nx = read_be_f32(c + 5);
        float ny = read_be_f32(c + 9);
        float pressure = read_be_f32(c + 13);

        LONG px = 0, py = 0;
        map_norm_to_pixel(nx, ny, px, py);

        bool existed = (active_touches_.find(pid) != active_touches_.end());
        POINTER_TOUCH_INFO &ti = active_touches_[pid];
        if (!existed) {
            std::memset(&ti, 0, sizeof(ti));
            ti.pointerInfo.pointerType = PT_TOUCH;
            ti.pointerInfo.pointerId = pid;
        }

        ti.pointerInfo.ptPixelLocation.x = px;
        ti.pointerInfo.ptPixelLocation.y = py;
        ti.touchFlags = TOUCH_FLAG_NONE;
        ti.touchMask = TOUCH_MASK_CONTACTAREA | TOUCH_MASK_PRESSURE;
        ti.rcContact.left = px - 2;
        ti.rcContact.right = px + 2;
        ti.rcContact.top = py - 2;
        ti.rcContact.bottom = py + 2;
        ti.pressure = static_cast<UINT32>(std::clamp(std::lround(pressure * 1024.0), 1L, 1024L));

        if (action == 0) {
            // Down
            ti.pointerInfo.pointerFlags =
                (existed ? POINTER_FLAG_UPDATE : POINTER_FLAG_DOWN) |
                POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        } else if (action == 1) {
            // Move
            ti.pointerInfo.pointerFlags =
                (existed ? POINTER_FLAG_UPDATE : POINTER_FLAG_DOWN) |
                POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
        } else if (action == 2) {
            // Up
            ti.pointerInfo.pointerFlags = POINTER_FLAG_UP;
            to_remove.push_back(pid);
        } else {
            // Cancel (3)
            ti.pointerInfo.pointerFlags = POINTER_FLAG_UP | POINTER_FLAG_CANCELED;
            to_remove.push_back(pid);
        }
    }

    if (!active_touches_.empty()) {
        std::vector<POINTER_TOUCH_INFO> batch;
        batch.reserve(std::min<size_t>(active_touches_.size(), 10));
        for (const auto &kv : active_touches_) {
            if (batch.size() >= 10) break;
            batch.push_back(kv.second);
        }
        InjectTouchInput(static_cast<UINT32>(batch.size()), batch.data());
    }

    for (uint32_t pid : to_remove) {
        active_touches_.erase(pid);
    }
}

void InputInjector::handle_stylus(const uint8_t *payload, size_t len) {
    // [u8 0x02][u8 action][u8 buttons][f32 norm_x][f32 norm_y][f32 pressure][f32 tilt_x][f32 tilt_y]
    if (len < 23) return;
    const uint8_t action = payload[1];
    const uint8_t buttons = payload[2];
    const float nx = read_be_f32(payload + 3);
    const float ny = read_be_f32(payload + 7);
    const float pressure = read_be_f32(payload + 11);
    const float tilt_x = read_be_f32(payload + 15);
    const float tilt_y = read_be_f32(payload + 19);

    if (!ensure_pen_initialized()) {
        // Fallback to absolute mouse injection
        if (action == 0) send_mouse_abs_move(nx, ny, MOUSEEVENTF_LEFTDOWN);
        else if (action == 1 || action == 3 || action == 4) send_mouse_abs_move(nx, ny, 0);
        else if (action == 2) send_mouse_abs_move(nx, ny, MOUSEEVENTF_LEFTUP);
        return;
    }

    LONG px = 0, py = 0;
    map_norm_to_pixel(nx, ny, px, py);

    POINTER_TYPE_INFO pti{};
    pti.type = PT_PEN;
    pti.penInfo.pointerInfo.pointerType = PT_PEN;
    pti.penInfo.pointerInfo.pointerId = 1;
    pti.penInfo.pointerInfo.ptPixelLocation.x = px;
    pti.penInfo.pointerInfo.ptPixelLocation.y = py;

    PEN_FLAGS pflags = PEN_FLAG_NONE;
    if (buttons & 0x01) pflags |= PEN_FLAG_BARREL;
    if (buttons & 0x02) pflags |= PEN_FLAG_ERASER;
    pti.penInfo.penFlags = pflags;
    pti.penInfo.penMask = PEN_MASK_PRESSURE | PEN_MASK_TILT_X | PEN_MASK_TILT_Y;
    pti.penInfo.pressure = static_cast<UINT32>(std::clamp(std::lround(pressure * 1024.0), 0L, 1024L));
    // InputDispatcher sends tilt_x / tilt_y already in degrees [-90, +90].
    pti.penInfo.tiltX = static_cast<INT32>(std::clamp(std::lround(tilt_x), -90L, 90L));
    pti.penInfo.tiltY = static_cast<INT32>(std::clamp(std::lround(tilt_y), -90L, 90L));

    switch (action) {
        case 0: // down
            pti.penInfo.pointerInfo.pointerFlags =
                POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
            break;
        case 1: // move
            pti.penInfo.pointerInfo.pointerFlags =
                POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT;
            break;
        case 2: // up
            pti.penInfo.pointerInfo.pointerFlags = POINTER_FLAG_UP | POINTER_FLAG_INRANGE;
            break;
        case 3: // hover_enter
        case 4: // hover_move
            pti.penInfo.pointerInfo.pointerFlags = POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE;
            break;
        case 5: // hover_exit
            pti.penInfo.pointerInfo.pointerFlags = POINTER_FLAG_UPDATE;
            break;
        default:
            return;
    }

    SyntheticPointerApi::instance().inject(static_cast<HANDLE>(pen_device_), &pti, 1);
}

void InputInjector::handle_keyboard(const uint8_t *payload, size_t len) {
    // [u8 0x03][u8 action(0=down,1=up)][u32 android_keycode][u32 meta_state][u32 unicode_char]
    if (len < 14) return;
    const uint8_t action = payload[1];
    const uint32_t android_kc = read_be32(payload + 2);
    // const uint32_t meta_state = read_be32(payload + 6);
    const uint32_t unicode_char = read_be32(payload + 10);
    const bool is_up = (action != 0);

    bool extended = false;
    WORD vk = map_android_keycode_to_vk(android_kc, extended);

    INPUT in{};
    in.type = INPUT_KEYBOARD;
    if (vk != 0) {
        in.ki.wVk = vk;
        in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
        in.ki.dwFlags = (extended ? KEYEVENTF_EXTENDEDKEY : 0u) | (is_up ? KEYEVENTF_KEYUP : 0u);
        SendInput(1, &in, sizeof(in));
    } else if (unicode_char != 0 && unicode_char <= 0xFFFFu) {
        in.ki.wVk = 0;
        in.ki.wScan = static_cast<WORD>(unicode_char);
        in.ki.dwFlags = KEYEVENTF_UNICODE | (is_up ? KEYEVENTF_KEYUP : 0u);
        SendInput(1, &in, sizeof(in));
    }
}

void InputInjector::handle_mouse(const uint8_t *payload, size_t len) {
    // [u8 0x04][u8 action][u8 button][f32 x_or_dx][f32 y_or_dy][f32 scroll_v][f32 scroll_h]
    if (len < 19) return;
    const uint8_t action = payload[1];
    const uint8_t button = payload[2];
    const float x_or_dx = read_be_f32(payload + 3);
    const float y_or_dy = read_be_f32(payload + 7);
    const float scroll_v = read_be_f32(payload + 11);
    const float scroll_h = read_be_f32(payload + 15);

    if (action == 0) {
        // Relative move
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dx = static_cast<LONG>(std::lround(x_or_dx));
        in.mi.dy = static_cast<LONG>(std::lround(y_or_dy));
        in.mi.dwFlags = MOUSEEVENTF_MOVE;
        if (in.mi.dx != 0 || in.mi.dy != 0) {
            SendInput(1, &in, sizeof(in));
        }
    } else if (action == 1) {
        // Absolute move on virtual display rect
        send_mouse_abs_move(x_or_dx, y_or_dy, 0);
    } else if (action == 2 || action == 3) {
        // Button down (2) / up (3)
        const bool down = (action == 2);
        INPUT in{};
        in.type = INPUT_MOUSE;
        switch (button) {
            case 1: in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
            case 2: in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
            case 3: in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
            case 4:
                in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                in.mi.mouseData = XBUTTON1;
                break;
            case 5:
                in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                in.mi.mouseData = XBUTTON2;
                break;
            default: return;
        }
        SendInput(1, &in, sizeof(in));
    } else if (action == 4) {
        // Scroll
        if (std::fabs(scroll_v) > 1e-4f) {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_WHEEL;
            in.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(std::lround(scroll_v * WHEEL_DELTA)));
            SendInput(1, &in, sizeof(in));
        }
        if (std::fabs(scroll_h) > 1e-4f) {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
            in.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(std::lround(scroll_h * WHEEL_DELTA)));
            SendInput(1, &in, sizeof(in));
        }
    }
}

void InputInjector::handle_gamepad(const uint8_t *payload, size_t len) {
    // [u8 0x05][u32 buttons_mask][i16 lx][i16 ly][i16 rx][i16 ry][u8 lt][u8 rt]
    if (len < 15) return;
    const uint32_t buttons = read_be32(payload + 1);
    const int16_t lx = read_be_i16(payload + 5);
    const int16_t ly = read_be_i16(payload + 7);
    const int16_t rx = read_be_i16(payload + 9);
    const int16_t ry = read_be_i16(payload + 11);
    const uint8_t lt = payload[13];
    const uint8_t rt = payload[14];
    (void)buttons; (void)lx; (void)ly; (void)rx; (void)ry; (void)lt; (void)rt;

    if (!gamepad_logged_) {
        gamepad_logged_ = true;
        emit_log(log_fn_, kLogInfo, "[input] Gamepad event received (ViGEmBus not installed; accepted cleanly)");
    }
}

void InputInjector::inject_linux_key(uint16_t linux_code, bool down) {
    bool extended = false;
    WORD vk = map_linux_keycode_to_vk(linux_code, extended);
    if (vk == 0) return;

    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = (extended ? KEYEVENTF_EXTENDEDKEY : 0u) | (down ? 0u : KEYEVENTF_KEYUP);
    SendInput(1, &in, sizeof(in));
}

void InputInjector::inject_mouse_rel(int dx, int dy, int wheel_v, int wheel_h) {
    if (dx != 0 || dy != 0) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dx = static_cast<LONG>(dx);
        in.mi.dy = static_cast<LONG>(dy);
        in.mi.dwFlags = MOUSEEVENTF_MOVE;
        SendInput(1, &in, sizeof(in));
    }
    if (wheel_v != 0) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
        in.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(wheel_v * WHEEL_DELTA));
        SendInput(1, &in, sizeof(in));
    }
    if (wheel_h != 0) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
        in.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(wheel_h * WHEEL_DELTA));
        SendInput(1, &in, sizeof(in));
    }
}

void InputInjector::inject_mouse_button(int btn_1_5, bool down) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    switch (btn_1_5) {
        case 1: in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
        case 2: in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
        case 3: in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
        case 4:
            in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
            in.mi.mouseData = XBUTTON1;
            break;
        case 5:
            in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
            in.mi.mouseData = XBUTTON2;
            break;
        default: return;
    }
    SendInput(1, &in, sizeof(in));
}

namespace {

#pragma pack(push, 1)
struct PtpContactReport {
    uint8_t flags;
    uint8_t contact_id;
    uint16_t x;
    uint16_t y;
};

struct PtpTouchReport {
    uint8_t report_id;
    PtpContactReport contacts[5];
    uint16_t scan_time;
    uint8_t contact_count;
    uint8_t button_state;
};
#pragma pack(pop)
static_assert(sizeof(PtpTouchReport) == 35, "PtpTouchReport must be 35 bytes");

int64_t tp_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int64_t tp_now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool is_extended_vk(WORD vk) {
    return vk == VK_LWIN || vk == VK_RWIN || vk == VK_LEFT || vk == VK_RIGHT ||
           vk == VK_UP || vk == VK_DOWN || vk == VK_PRIOR || vk == VK_NEXT ||
           vk == VK_HOME || vk == VK_END || vk == VK_INSERT || vk == VK_DELETE ||
           vk == VK_RCONTROL || vk == VK_RMENU;
}

void send_vk_key(WORD vk, bool down) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = (is_extended_vk(vk) ? KEYEVENTF_EXTENDEDKEY : 0u) | (down ? 0u : KEYEVENTF_KEYUP);
    SendInput(1, &in, sizeof(in));
}

void send_vk_combo(std::initializer_list<WORD> keys) {
    for (WORD vk : keys) send_vk_key(vk, true);
    std::vector<WORD> rev(keys.begin(), keys.end());
    for (auto it = rev.rbegin(); it != rev.rend(); ++it) send_vk_key(*it, false);
}

void send_mouse_btn_raw(int btn_1_2, bool down) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    if (btn_1_2 == 1) in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    else if (btn_1_2 == 2) in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
    else return;
    SendInput(1, &in, sizeof(in));
}

void send_mouse_click_raw(int btn_1_2) {
    send_mouse_btn_raw(btn_1_2, true);
    send_mouse_btn_raw(btn_1_2, false);
}

} // namespace

bool InputInjector::try_connect_ptp_pipe_locked(int64_t now_ms) {
    if (!trackpad_present_) return false;
    if (ptp_pipe_ != INVALID_HANDLE_VALUE) return true;
    if (ptp_last_attempt_ms_ != 0 && (now_ms - ptp_last_attempt_ms_) < 3000) {
        return false;
    }
    ptp_last_attempt_ms_ = now_ms;

    HANDLE h = CreateFileW(
        L"\\\\.\\pipe\\T650VirtualPtpPipe",
        GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        ptp_pipe_ = h;
        prev_ptp_contacts_.clear();
        prev_ptp_button_ = false;
        emit_log(log_fn_, kLogInfo, "[input] 已连接 VirtualPTP 驱动，启用原生 Windows 精密触控板模式");
        return true;
    }
    return false;
}

void InputInjector::send_ptp_lift_all_locked() {
    if (ptp_pipe_ == INVALID_HANDLE_VALUE) return;
    if (prev_ptp_contacts_.empty() && !prev_ptp_button_) return;

    PtpTouchReport rep{};
    rep.report_id = 0x01;
    uint8_t idx = 0;
    for (const auto &c : prev_ptp_contacts_) {
        if (idx >= 5) break;
        rep.contacts[idx].flags = 0x00;
        rep.contacts[idx].contact_id = c.ptp_id;
        rep.contacts[idx].x = c.x;
        rep.contacts[idx].y = c.y;
        idx++;
    }
    rep.scan_time = static_cast<uint16_t>((tp_now_us() / 100) & 0xFFFF);
    rep.contact_count = idx;
    rep.button_state = 0;

    DWORD written = 0;
    WriteFile(ptp_pipe_, &rep, sizeof(rep), &written, nullptr);
    prev_ptp_contacts_.clear();
    prev_ptp_button_ = false;
}

void InputInjector::close_ptp_pipe_locked() {
    if (ptp_pipe_ != INVALID_HANDLE_VALUE) {
        send_ptp_lift_all_locked();
        CloseHandle(ptp_pipe_);
        ptp_pipe_ = INVALID_HANDLE_VALUE;
    }
    prev_ptp_contacts_.clear();
    prev_ptp_button_ = false;
}

void InputInjector::set_trackpad_present(bool present) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!present) {
        trackpad_present_ = false;
        close_ptp_pipe_locked();
        ptp_last_attempt_ms_ = 0;
    } else {
        trackpad_present_ = true;
        ptp_last_attempt_ms_ = 0;
        try_connect_ptp_pipe_locked(tp_now_ms());
    }
}

void InputInjector::reset_trackpad() {
    std::lock_guard<std::mutex> lk(mu_);
    send_ptp_lift_all_locked();
    if (tp_.alt_tab_active) {
        send_vk_key(VK_MENU, false);
        tp_.alt_tab_active = false;
    }
    if (tp_.held_mouse_btn != 0) {
        send_mouse_btn_raw(tp_.held_mouse_btn, false);
        tp_.held_mouse_btn = 0;
    }
    tp_ = TrackpadState{};
}

void InputInjector::inject_trackpad_frame(int max_x,
                                          int max_y,
                                          int res_x,
                                          int res_y,
                                          bool btn_left,
                                          const TrackpadContact *contacts,
                                          size_t count) {
    std::lock_guard<std::mutex> lk(mu_);
    const int64_t now_ms = tp_now_ms();
    const int n = static_cast<int>(count);

    // Native Windows Precision Touchpad (VirtualPTP UMDF 2.0) path — strictly gated on trackpad_present_.
    if (trackpad_present_ && try_connect_ptp_pipe_locked(now_ms)) {
        const double rx = (res_x > 0) ? static_cast<double>(res_x) : std::max(1.0, max_x / 100.0);
        const double ry = (res_y > 0) ? static_cast<double>(res_y) : std::max(1.0, max_y / 100.0);

        std::vector<PtpActiveContact> cur;
        const int cap = (contacts && n > 0) ? std::min(n, 5) : 0;
        cur.reserve(static_cast<size_t>(cap));

        for (int i = 0; i < cap; i++) {
            const double x_mm = static_cast<double>(contacts[i].x) / rx;
            const double y_mm = static_cast<double>(contacts[i].y) / ry;
            const uint16_t px = static_cast<uint16_t>(std::clamp(std::lround(x_mm * 23.60), 0L, 2832L));
            const uint16_t py = static_cast<uint16_t>(std::clamp(std::lround(y_mm * 23.64), 0L, 2364L));

            // Reuse stable small contact_id (0..127) if evdev_id was already active
            uint8_t pid = 0;
            bool found = false;
            for (const auto &prev : prev_ptp_contacts_) {
                if (prev.evdev_id == contacts[i].id) {
                    pid = prev.ptp_id;
                    found = true;
                    break;
                }
            }
            if (!found) {
                pid = static_cast<uint8_t>(ptp_next_id_++ & 0x7Fu);
            }
            cur.push_back(PtpActiveContact{contacts[i].id, pid, px, py});
        }

        PtpTouchReport rep{};
        rep.report_id = 0x01;
        uint8_t idx = 0;

        // 1. Active contacts: flags = 0x07 (Tip=1 | InRange=1 | Confidence=1)
        for (const auto &c : cur) {
            if (idx >= 5) break;
            rep.contacts[idx].flags = 0x07;
            rep.contacts[idx].contact_id = c.ptp_id;
            rep.contacts[idx].x = c.x;
            rep.contacts[idx].y = c.y;
            idx++;
        }

        // 2. Newly lifted contacts: 1 final report with flags = 0x00 at last (x, y)
        for (const auto &prev : prev_ptp_contacts_) {
            if (idx >= 5) break;
            bool still_down = false;
            for (const auto &c : cur) {
                if (c.evdev_id == prev.evdev_id) {
                    still_down = true;
                    break;
                }
            }
            if (!still_down) {
                rep.contacts[idx].flags = 0x00;
                rep.contacts[idx].contact_id = prev.ptp_id;
                rep.contacts[idx].x = prev.x;
                rep.contacts[idx].y = prev.y;
                idx++;
            }
        }

        rep.scan_time = static_cast<uint16_t>((tp_now_us() / 100) & 0xFFFF);
        rep.contact_count = idx;
        rep.button_state = btn_left ? 1 : 0;

        DWORD written = 0;
        if (WriteFile(ptp_pipe_, &rep, sizeof(rep), &written, nullptr) && written == sizeof(rep)) {
            prev_ptp_contacts_ = std::move(cur);
            prev_ptp_button_ = btn_left;
            return;
        } else {
            // Pipe broken: close and fall back seamlessly to user-mode gesture engine
            CloseHandle(ptp_pipe_);
            ptp_pipe_ = INVALID_HANDLE_VALUE;
            prev_ptp_contacts_.clear();
            prev_ptp_button_ = false;
            ptp_last_attempt_ms_ = now_ms;
        }
    }

    // Physical click button handling (btn_left 0->1 / 1->0)
    if (btn_left && !tp_.prev_btn_left) {
        tp_.physical_clicked = true;
        int btn = 1; // Left click by default
        if (n >= 2) {
            btn = 2; // 2-finger physical click -> Right click
        } else if (n == 1 && contacts && max_x > 0 && max_y > 0 &&
                   contacts[0].x >= static_cast<int32_t>(max_x * 0.70) &&
                   contacts[0].y >= static_cast<int32_t>(max_y * 0.70)) {
            btn = 2; // Bottom-right 30%x30% corner -> Right click
        }
        if (tp_.held_mouse_btn != 0) {
            send_mouse_btn_raw(tp_.held_mouse_btn, false);
        }
        send_mouse_btn_raw(btn, true);
        tp_.held_mouse_btn = btn;
    } else if (!btn_left && tp_.prev_btn_left) {
        if (tp_.held_mouse_btn != 0) {
            send_mouse_btn_raw(tp_.held_mouse_btn, false);
            tp_.held_mouse_btn = 0;
        }
    }
    tp_.prev_btn_left = btn_left;

    // All fingers lifted
    if (n == 0 || !contacts) {
        if (tp_.alt_tab_active) {
            send_vk_key(VK_MENU, false);
            tp_.alt_tab_active = false;
        }
        if (tp_.prev_count > 0 && !tp_.physical_clicked && !tp_.gesture_triggered && !tp_.moved_past_tap) {
            const int64_t elapsed = now_ms - tp_.gesture_start_ms;
            if (tp_.peak_fingers == 1 && elapsed < 180 && tp_.max_travel_mm < 2.5) {
                send_mouse_click_raw(1);
            } else if (tp_.peak_fingers == 2 && elapsed < 200 && tp_.max_travel_mm < 3.0) {
                send_mouse_click_raw(2);
            } else if (tp_.peak_fingers == 3 && elapsed < 200 && tp_.max_travel_mm < 3.0) {
                send_vk_combo({VK_LWIN, 'S'});
            } else if (tp_.peak_fingers == 4 && elapsed < 200 && tp_.max_travel_mm < 3.0) {
                send_vk_combo({VK_LWIN, 'A'});
            }
        }
        bool keep_btn = tp_.prev_btn_left;
        int keep_held = tp_.held_mouse_btn;
        tp_ = TrackpadState{};
        tp_.prev_btn_left = keep_btn;
        tp_.held_mouse_btn = keep_held;
        return;
    }

    // Normalize to millimeters
    const double rx = (res_x > 0) ? static_cast<double>(res_x) : std::max(1.0, max_x / 100.0);
    const double ry = (res_y > 0) ? static_cast<double>(res_y) : std::max(1.0, max_y / 100.0);

    double sum_x = 0.0, sum_y = 0.0;
    for (int i = 0; i < n; i++) {
        sum_x += static_cast<double>(contacts[i].x) / rx;
        sum_y += static_cast<double>(contacts[i].y) / ry;
    }
    const double cx_mm = sum_x / n;
    const double cy_mm = sum_y / n;

    double dist_mm = 0.0;
    if (n == 2) {
        const double dx01 = (static_cast<double>(contacts[1].x) - contacts[0].x) / rx;
        const double dy01 = (static_cast<double>(contacts[1].y) - contacts[0].y) / ry;
        dist_mm = std::hypot(dx01, dy01);
    }

    // Finger count transitions
    if (tp_.prev_count == 0) {
        tp_.gesture_start_ms = now_ms;
        tp_.last_frame_ms = now_ms;
        tp_.peak_fingers = n;
        tp_.start_cx_mm = tp_.prev_cx_mm = cx_mm;
        tp_.start_cy_mm = tp_.prev_cy_mm = cy_mm;
        tp_.max_travel_mm = 0.0;
        tp_.gesture_triggered = false;
        tp_.moved_past_tap = false;
        tp_.two_mode = TwoFingerMode::None;
        tp_.start_dist_mm = tp_.prev_dist_mm = dist_mm;
        tp_.pinch_accum_mm = 0.0;
        tp_.alt_tab_accum_mm = 0.0;
        tp_.rem_dx = tp_.rem_dy = tp_.rem_wheel_v = tp_.rem_wheel_h = 0.0;
        tp_.prev_count = n;
        return;
    }

    if (n != tp_.prev_count) {
        if (n > tp_.peak_fingers) tp_.peak_fingers = n;
        if (tp_.alt_tab_active && n < 3) {
            send_vk_key(VK_MENU, false);
            tp_.alt_tab_active = false;
        }
        // Re-anchor centroid so adding/removing a finger never jumps the cursor
        tp_.prev_cx_mm = cx_mm;
        tp_.prev_cy_mm = cy_mm;
        if (n == 2) {
            tp_.start_dist_mm = tp_.prev_dist_mm = dist_mm;
            tp_.start_cx_mm = cx_mm;
            tp_.start_cy_mm = cy_mm;
            tp_.two_mode = TwoFingerMode::None;
            tp_.pinch_accum_mm = 0.0;
        } else if (n >= 3) {
            tp_.start_cx_mm = cx_mm;
            tp_.start_cy_mm = cy_mm;
            tp_.alt_tab_accum_mm = 0.0;
        }
        tp_.prev_count = n;
        tp_.last_frame_ms = now_ms;
        return;
    }

    const double dx_mm = cx_mm - tp_.prev_cx_mm;
    const double dy_mm = cy_mm - tp_.prev_cy_mm;
    const double dt_s = std::clamp((now_ms - tp_.last_frame_ms) / 1000.0, 0.002, 0.050);
    const double travel_from_start = std::hypot(cx_mm - tp_.start_cx_mm, cy_mm - tp_.start_cy_mm);
    if (travel_from_start > tp_.max_travel_mm) tp_.max_travel_mm = travel_from_start;

    if (n == 1 && (tp_.peak_fingers == 1 || tp_.held_mouse_btn != 0)) {
        // 1-finger smooth relative cursor with light acceleration + sub-pixel remainder
        const double speed_mm_s = std::hypot(dx_mm, dy_mm) / dt_s;
        const double accel = 1.0 + std::clamp((speed_mm_s - 40.0) / 220.0, 0.0, 1.4);
        const double gain = 14.0 * accel;

        tp_.rem_dx += dx_mm * gain;
        tp_.rem_dy += dy_mm * gain;

        const int ix = static_cast<int>(std::trunc(tp_.rem_dx));
        const int iy = static_cast<int>(std::trunc(tp_.rem_dy));
        tp_.rem_dx -= ix;
        tp_.rem_dy -= iy;

        if (ix != 0 || iy != 0) {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dx = static_cast<LONG>(ix);
            in.mi.dy = static_cast<LONG>(iy);
            in.mi.dwFlags = MOUSEEVENTF_MOVE;
            SendInput(1, &in, sizeof(in));
        }
        if (tp_.max_travel_mm >= 2.5) tp_.moved_past_tap = true;
    } else if (n == 2 && tp_.peak_fingers == 2) {
        const double ddist_mm = dist_mm - tp_.prev_dist_mm;
        const double total_dist_delta = std::fabs(dist_mm - tp_.start_dist_mm);
        const double total_centroid = std::hypot(cx_mm - tp_.start_cx_mm, cy_mm - tp_.start_cy_mm);

        if (tp_.two_mode == TwoFingerMode::None) {
            if (total_dist_delta > 4.0 && total_dist_delta > total_centroid * 1.2) {
                tp_.two_mode = TwoFingerMode::Pinch;
                tp_.moved_past_tap = true;
                tp_.pinch_accum_mm = 0.0;
            } else if (total_centroid > 2.0) {
                tp_.two_mode = TwoFingerMode::Scroll;
                tp_.moved_past_tap = true;
            }
        }

        if (tp_.two_mode == TwoFingerMode::Pinch) {
            tp_.pinch_accum_mm += ddist_mm;
            if (std::fabs(tp_.pinch_accum_mm) >= 3.0) {
                const int steps = static_cast<int>(std::trunc(tp_.pinch_accum_mm / 3.0));
                tp_.pinch_accum_mm -= steps * 3.0;
                if (steps != 0) {
                    send_vk_key(VK_CONTROL, true);
                    INPUT in{};
                    in.type = INPUT_MOUSE;
                    in.mi.dwFlags = MOUSEEVENTF_WHEEL;
                    in.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(steps * WHEEL_DELTA));
                    SendInput(1, &in, sizeof(in));
                    send_vk_key(VK_CONTROL, false);
                }
            }
        } else if (tp_.two_mode == TwoFingerMode::Scroll) {
            // Smooth high-res natural scrolling (~18 wheel units/mm)
            tp_.rem_wheel_v += dy_mm * 18.0;
            tp_.rem_wheel_h += (-dx_mm) * 18.0;

            const int iv = static_cast<int>(std::trunc(tp_.rem_wheel_v));
            const int ih = static_cast<int>(std::trunc(tp_.rem_wheel_h));
            tp_.rem_wheel_v -= iv;
            tp_.rem_wheel_h -= ih;

            if (iv != 0) {
                INPUT in{};
                in.type = INPUT_MOUSE;
                in.mi.dwFlags = MOUSEEVENTF_WHEEL;
                in.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(iv));
                SendInput(1, &in, sizeof(in));
            }
            if (ih != 0) {
                INPUT in{};
                in.type = INPUT_MOUSE;
                in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
                in.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(ih));
                SendInput(1, &in, sizeof(in));
            }
        }
    } else if (n == 3 && tp_.peak_fingers == 3) {
        const double total_dx = cx_mm - tp_.start_cx_mm;
        const double total_dy = cy_mm - tp_.start_cy_mm;

        if (!tp_.alt_tab_active && !tp_.gesture_triggered) {
            if (std::fabs(total_dy) > 12.0 && std::fabs(total_dy) >= std::fabs(total_dx) * 1.2) {
                tp_.gesture_triggered = true;
                tp_.moved_past_tap = true;
                if (total_dy < 0.0) {
                    send_vk_combo({VK_LWIN, VK_TAB}); // Swipe up -> Task View
                } else {
                    send_vk_combo({VK_LWIN, 'D'});    // Swipe down -> Show Desktop
                }
            } else if (std::fabs(total_dx) > 12.0 && std::fabs(total_dx) > std::fabs(total_dy) * 1.2) {
                tp_.alt_tab_active = true;
                tp_.gesture_triggered = true;
                tp_.moved_past_tap = true;
                send_vk_key(VK_MENU, true);
                if (total_dx > 0.0) {
                    send_vk_combo({VK_TAB});
                } else {
                    send_vk_combo({VK_SHIFT, VK_TAB});
                }
                tp_.alt_tab_accum_mm = 0.0;
            }
        } else if (tp_.alt_tab_active) {
            tp_.alt_tab_accum_mm += dx_mm;
            if (tp_.alt_tab_accum_mm >= 15.0) {
                tp_.alt_tab_accum_mm -= 15.0;
                send_vk_combo({VK_TAB});
            } else if (tp_.alt_tab_accum_mm <= -15.0) {
                tp_.alt_tab_accum_mm += 15.0;
                send_vk_combo({VK_SHIFT, VK_TAB});
            }
        }
    } else if (n == 4 && tp_.peak_fingers == 4) {
        const double total_dx = cx_mm - tp_.start_cx_mm;
        const double total_dy = cy_mm - tp_.start_cy_mm;
        if (!tp_.gesture_triggered && std::fabs(total_dx) > 12.0 && std::fabs(total_dx) > std::fabs(total_dy) * 1.2) {
            tp_.gesture_triggered = true;
            tp_.moved_past_tap = true;
            if (total_dx < 0.0) {
                send_vk_combo({VK_CONTROL, VK_LWIN, VK_RIGHT}); // Swipe left -> Next Virtual Desktop
            } else {
                send_vk_combo({VK_CONTROL, VK_LWIN, VK_LEFT});  // Swipe right -> Prev Virtual Desktop
            }
        }
    }

    tp_.prev_cx_mm = cx_mm;
    tp_.prev_cy_mm = cy_mm;
    tp_.prev_dist_mm = dist_mm;
    tp_.prev_count = n;
    tp_.last_frame_ms = now_ms;
}

} // namespace usbdisplay
