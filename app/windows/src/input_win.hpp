#pragma once

#include "protocol.h"
#include <winsock2.h>
#include <windows.h>
#include <cstdint>
#include <functional>

// Which virtual gamepad the controller passthrough emulates. The
// DualShock 4 carries the Switch's six-axis motion data, so games get
// real gyro support (e.g. through Steam Input). The Xbox 360 pad has no
// gyro, but is the safest choice for non-Steam XInput-only games.
enum class PadKind {
    DualShock4,
    Xbox360,
};

class InputInjector {
public:
    // Callback receives (large_motor, small_motor) 0-255 rumble values from
    // the virtual controller. Called on a ViGEm worker thread.
    using RumbleCallback = std::function<void(uint8_t, uint8_t)>;

    InputInjector() = default;
    ~InputInjector();

    InputInjector(const InputInjector&) = delete;
    InputInjector& operator=(const InputInjector&) = delete;

    bool init(const RECT& target_rect, bool enable_gamepad,
              PadKind pad_kind = PadKind::DualShock4);
    void update(const S2dInputPayload& input);
    void shutdown();
    bool gamepadActive() const { return gamepad_ready_; }
    void setRumbleCallback(RumbleCallback cb) { rumble_cb_ = std::move(cb); }
    // Called by ViGEm worker threads with rumble feedback from the virtual
    // controller.
    void notifyRumble(uint8_t large_motor, uint8_t small_motor);

private:
    bool initGamepad();
    void updateMouse(const S2dInputPayload& input);
    void updateGamepad(const S2dInputPayload& input, bool mouse_mode);
    void updateMousePad(const S2dInputPayload& input, bool mouse_mode);
    void sendMouseMoveAbs(int px, int py);
    void sendMouseMoveRel(int dx, int dy);
    // button: 0 = left, 1 = right, 2 = middle.
    void sendMouseButton(int button, bool down);

    RECT target_rect_ = {};
    bool initialized_ = false;
    bool mouse_left_down_ = false;
    bool mouse_right_down_ = false;
    bool mouse_middle_down_ = false;
    bool has_active_touch_ = false;
    uint32_t active_touch_id_ = 0;

    void* vigem_client_ = nullptr;
    void* vigem_target_ = nullptr;
    bool gamepad_ready_ = false;
    bool pad_is_x360_ = false;
    RumbleCallback rumble_cb_;

    // DualShock 4 motion clock: ViGEmBus forwards wTimestamp verbatim, and
    // Steam/SDL integrate gyro over report-timestamp deltas (1 unit = 16/3 us),
    // so it must advance in real time.
    int64_t qpc_freq_ = 0;
    int64_t qpc_last_ = 0;
    uint16_t ds4_timestamp_ = 0;
    bool ds4_ts_valid_ = false;
};
