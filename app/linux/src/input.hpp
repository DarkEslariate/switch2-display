#pragma once

#include "protocol.h"

#include <cstdint>
#include <functional>

enum class PadKind {
    DualShock4,
    Xbox360,
};

struct DesktopRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

class InputInjector {
public:
    // Callback receives (large_motor, small_motor) 0-255 rumble values from
    // the virtual controller.
    using RumbleCallback = std::function<void(uint8_t, uint8_t)>;

    InputInjector();
    ~InputInjector();

    InputInjector(const InputInjector&) = delete;
    InputInjector& operator=(const InputInjector&) = delete;

    bool init(const DesktopRect& target_rect, const DesktopRect& desktop,
              bool enable_gamepad, PadKind pad_kind = PadKind::DualShock4);
    void update(const S2dInputPayload& input);
    void poll();
    void shutdown();

    bool gamepadActive() const { return gamepad_ready_; }
    bool pointerActive() const { return touch_ready_ || mouse_ready_; }
    void setRumbleCallback(RumbleCallback cb) { rumble_cb_ = std::move(cb); }
    // Multiplier applied to Joy-Con 2 optical-mouse deltas (default 0.5;
    // libinput/KDE accelerates relative motion more than Windows SendInput).
    void setMouseSensitivity(float scale) { mouse_sensitivity_ = scale; }

private:
    bool initGamepad();
    void notifyRumble(uint8_t large_motor, uint8_t small_motor);
    void handleFfEvents();
    void recomputeRumble();

    struct Impl;
    Impl* impl_ = nullptr;

    bool initialized_ = false;
    bool gamepad_ready_ = false;
    bool touch_ready_ = false;
    bool mouse_ready_ = false;
    bool pad_is_x360_ = false;
    float mouse_sensitivity_ = 0.5f;
    RumbleCallback rumble_cb_;
};
