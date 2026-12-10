#pragma once

#include "log.hpp"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace usbdisplay {

struct TrackpadContact {
    int32_t id = 0;
    int32_t x = 0;
    int32_t y = 0;
};

class InputInjector {
public:
    InputInjector();
    ~InputInjector();

    InputInjector(const InputInjector &) = delete;
    InputInjector &operator=(const InputInjector &) = delete;

    // Sets the target monitor's desktop rect in virtual screen pixel coordinates.
    void set_target_rect(RECT rect);
    void set_log_callback(LogFn log_fn);
    void reset_all();

    // Handles a PWC1 0x82 INPUT_EVENT payload (starting with sub_type byte).
    void handle_event(const uint8_t *payload, size_t len);

    // Direct injection helpers for Layer 2 kernel evdev grabber (pw-input-grab).
    void inject_linux_key(uint16_t linux_code, bool down);
    void inject_mouse_rel(int dx, int dy, int wheel_v, int wheel_h);
    void inject_mouse_button(int btn_1_5, bool down);
    void inject_trackpad_frame(int max_x,
                               int max_y,
                               int res_x,
                               int res_y,
                               bool btn_left,
                               const TrackpadContact *contacts,
                               size_t count);
    void set_trackpad_present(bool present);
    void reset_trackpad();

private:
    void handle_touch(const uint8_t *payload, size_t len);
    void handle_stylus(const uint8_t *payload, size_t len);
    void handle_keyboard(const uint8_t *payload, size_t len);
    void handle_mouse(const uint8_t *payload, size_t len);
    void handle_gamepad(const uint8_t *payload, size_t len);

    bool ensure_touch_initialized();
    bool ensure_pen_initialized();
    void map_norm_to_pixel(float nx, float ny, LONG &px, LONG &py) const;
    void send_mouse_abs_move(float nx, float ny, DWORD extra_flags = 0);

    mutable std::mutex mu_;
    LogFn log_fn_;
    RECT target_rect_{0, 0, 1920, 1080};

    bool touch_attempted_ = false;
    bool touch_ready_ = false;
    std::unordered_map<uint32_t, POINTER_TOUCH_INFO> active_touches_;

    bool pen_attempted_ = false;
    bool pen_ready_ = false;
    void *pen_device_ = nullptr; // HSYNTHETICPOINTERDEVICE

    bool gamepad_logged_ = false;

    // Native Windows Precision Touchpad (VirtualPTP UMDF 2.0 Named Pipe) state
    struct PtpActiveContact {
        int32_t evdev_id = 0;
        uint8_t ptp_id = 0;
        uint16_t x = 0;
        uint16_t y = 0;
    };
    bool try_connect_ptp_pipe_locked(int64_t now_ms);
    void send_ptp_lift_all_locked();
    void close_ptp_pipe_locked();

    bool trackpad_present_ = false;
    HANDLE ptp_pipe_ = INVALID_HANDLE_VALUE;
    int64_t ptp_last_attempt_ms_ = 0;
    uint8_t ptp_next_id_ = 0;
    bool prev_ptp_button_ = false;
    std::vector<PtpActiveContact> prev_ptp_contacts_;

    enum class TwoFingerMode { None, Scroll, Pinch };
    struct TrackpadState {
        int prev_count = 0;
        int peak_fingers = 0;
        bool prev_btn_left = false;
        int held_mouse_btn = 0; // 0=none, 1=left, 2=right
        bool physical_clicked = false;
        bool gesture_triggered = false;
        bool moved_past_tap = false;
        bool alt_tab_active = false;
        TwoFingerMode two_mode = TwoFingerMode::None;

        int64_t gesture_start_ms = 0;
        int64_t last_frame_ms = 0;

        double start_cx_mm = 0.0;
        double start_cy_mm = 0.0;
        double prev_cx_mm = 0.0;
        double prev_cy_mm = 0.0;
        double max_travel_mm = 0.0;

        double start_dist_mm = 0.0;
        double prev_dist_mm = 0.0;
        double pinch_accum_mm = 0.0;
        double alt_tab_accum_mm = 0.0;

        double rem_dx = 0.0;
        double rem_dy = 0.0;
        double rem_wheel_v = 0.0;
        double rem_wheel_h = 0.0;
    };
    TrackpadState tp_;
};

} // namespace usbdisplay
