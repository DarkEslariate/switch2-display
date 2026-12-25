#include "input_win.hpp"

// The vendored ViGEmClient marks the DS4 notification helpers as deprecated
// but ships no unified replacement, so silence the warnings for these calls.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#include "ViGEm/Client.h"
#pragma GCC diagnostic pop

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {
// Joy-Con 2 mouse mode tuning: clamp the applied relative motion so a sensor
// glitch can never teleport the cursor across the desktop.
constexpr int kMousePadMaxMove = 512;

// Switch payload units -> DualShock 4 raw report units.
// Gyro: payload is rad/s * 1024; the DS4 report wants BMI055 raw values,
// 16.4 LSB per deg/s (SDL/Steam assume raw/16 = deg/s). accel: payload is
// g * 4096; the DS4 wants g * 8192.
constexpr float kGyroToDs4 = (180.0f / 3.14159265f) * 16.4f / 1024.0f;
constexpr float kAccelToDs4 = 2.0f;

int16_t clampI16(float v) {
    if (v > 32767.0f) v = 32767.0f;
    if (v < -32768.0f) v = -32768.0f;
    return (int16_t)(v < 0.0f ? v - 0.5f : v + 0.5f);
}

uint8_t ds4Stick(int16_t v) {
    // -32768..32767 -> 0..255 with center at 128.
    int x = ((int)v + 32768) >> 8;
    if (x < 0) x = 0;
    if (x > 255) x = 255;
    return (uint8_t)x;
}

// ViGEm notification trampolines with the exact function signatures the
// client expects, so no function-pointer casts are needed.
VOID CALLBACK x360NotificationTrampoline(PVIGEM_CLIENT, PVIGEM_TARGET,
                                         UCHAR large_motor, UCHAR small_motor,
                                         UCHAR, LPVOID user_data) {
    auto* self = static_cast<InputInjector*>(user_data);
    if (self)
        self->notifyRumble(large_motor, small_motor);
}

VOID CALLBACK ds4NotificationTrampoline(PVIGEM_CLIENT, PVIGEM_TARGET,
                                        UCHAR large_motor, UCHAR small_motor,
                                        DS4_LIGHTBAR_COLOR, LPVOID user_data) {
    auto* self = static_cast<InputInjector*>(user_data);
    if (self)
        self->notifyRumble(large_motor, small_motor);
}
} // namespace

void InputInjector::notifyRumble(uint8_t large_motor, uint8_t small_motor) {
    if (rumble_cb_)
        rumble_cb_(large_motor, small_motor);
}

InputInjector::~InputInjector() {
    shutdown();
}

bool InputInjector::init(const RECT& target_rect, bool enable_gamepad, PadKind pad_kind) {
    shutdown();
    target_rect_ = target_rect;
    pad_is_x360_ = (pad_kind == PadKind::Xbox360);
    LARGE_INTEGER freq = {};
    QueryPerformanceFrequency(&freq);
    qpc_freq_ = freq.QuadPart;
    qpc_last_ = 0;
    ds4_timestamp_ = 0;
    ds4_ts_valid_ = false;
    initialized_ = true;
    mouse_left_down_ = false;
    mouse_right_down_ = false;
    mouse_middle_down_ = false;
    has_active_touch_ = false;
    active_touch_id_ = 0;
    if (enable_gamepad)
        initGamepad();
    return true;
}

bool InputInjector::initGamepad() {
    if (gamepad_ready_)
        return true;

    PVIGEM_CLIENT client = vigem_alloc();
    if (!client) {
        std::printf("\n[input] Failed to allocate ViGEm client; controller passthrough disabled.\n");
        return false;
    }

    VIGEM_ERROR err = vigem_connect(client);
    if (!VIGEM_SUCCESS(err)) {
        vigem_free(client);
        std::printf("\n[input] ViGEmBus unavailable (0x%08x); controller passthrough disabled. "
                    "Touch control still works. Install ViGEmBus via setup to enable gamepad emulation.\n",
                    (unsigned)err);
        return false;
    }

    PVIGEM_TARGET target = pad_is_x360_ ? vigem_target_x360_alloc() : vigem_target_ds4_alloc();
    if (!target) {
        vigem_disconnect(client);
        vigem_free(client);
        std::printf("\n[input] Failed to allocate virtual controller.\n");
        return false;
    }

    err = vigem_target_add(client, target);
    if (!VIGEM_SUCCESS(err)) {
        vigem_target_free(target);
        vigem_disconnect(client);
        vigem_free(client);
        std::printf("\n[input] Failed to attach virtual controller (0x%08x).\n",
                    (unsigned)err);
        return false;
    }

    vigem_client_ = client;
    vigem_target_ = target;
    gamepad_ready_ = true;

    // Subscribe to rumble notifications so games that shake the virtual
    // controller also shake the real Switch controllers.
    if (pad_is_x360_) {
        vigem_target_x360_register_notification(
            client, target, &x360NotificationTrampoline, this);
        XUSB_REPORT neutral = {};
        vigem_target_x360_update(client, target, neutral);
    } else {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
        vigem_target_ds4_register_notification(
            client, target, &ds4NotificationTrampoline, this);
#pragma GCC diagnostic pop
        DS4_REPORT_EX neutral = {};
        neutral.Report.bThumbLX = 0x80;
        neutral.Report.bThumbLY = 0x80;
        neutral.Report.bThumbRX = 0x80;
        neutral.Report.bThumbRY = 0x80;
        neutral.Report.wButtons = DS4_BUTTON_DPAD_NONE;
        vigem_target_ds4_update_ex(client, target, neutral);
    }
    return true;
}

void InputInjector::shutdown() {
    if (mouse_left_down_) {
        sendMouseButton(0, false);
        mouse_left_down_ = false;
    }
    if (mouse_right_down_) {
        sendMouseButton(1, false);
        mouse_right_down_ = false;
    }
    if (mouse_middle_down_) {
        sendMouseButton(2, false);
        mouse_middle_down_ = false;
    }

    if (gamepad_ready_ && vigem_client_ && vigem_target_) {
        auto client = (PVIGEM_CLIENT)vigem_client_;
        auto target = (PVIGEM_TARGET)vigem_target_;
        if (pad_is_x360_) {
            vigem_target_x360_unregister_notification(target);
            XUSB_REPORT neutral = {};
            vigem_target_x360_update(client, target, neutral);
        } else {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
            vigem_target_ds4_unregister_notification(target);
#pragma GCC diagnostic pop
            DS4_REPORT_EX neutral = {};
            neutral.Report.bThumbLX = 0x80;
            neutral.Report.bThumbLY = 0x80;
            neutral.Report.bThumbRX = 0x80;
            neutral.Report.bThumbRY = 0x80;
            neutral.Report.wButtons = DS4_BUTTON_DPAD_NONE;
            vigem_target_ds4_update_ex(client, target, neutral);
        }
        vigem_target_remove(client, target);
        vigem_target_free(target);
        vigem_disconnect(client);
        vigem_free(client);
    }

    vigem_client_ = nullptr;
    vigem_target_ = nullptr;
    gamepad_ready_ = false;
    initialized_ = false;
    has_active_touch_ = false;
    active_touch_id_ = 0;
    qpc_last_ = 0;
    ds4_timestamp_ = 0;
    ds4_ts_valid_ = false;
}

void InputInjector::sendMouseMoveAbs(int px, int py) {
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw < 2) vw = 2;
    if (vh < 2) vh = 2;

    int64_t nx = (int64_t)(px - vx) * 65535 / (vw - 1);
    int64_t ny = (int64_t)(py - vy) * 65535 / (vh - 1);
    if (nx < 0) nx = 0;
    if (nx > 65535) nx = 65535;
    if (ny < 0) ny = 0;
    if (ny > 65535) ny = 65535;

    INPUT inp = {};
    inp.type = INPUT_MOUSE;
    inp.mi.dx = (LONG)nx;
    inp.mi.dy = (LONG)ny;
    inp.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    SendInput(1, &inp, sizeof(inp));
}

void InputInjector::sendMouseButton(int button, bool down) {
    INPUT inp = {};
    inp.type = INPUT_MOUSE;
    switch (button) {
        case 1:  inp.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
        case 2:  inp.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
        default: inp.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
    }
    SendInput(1, &inp, sizeof(inp));
}

void InputInjector::updateMouse(const S2dInputPayload& input) {
    uint32_t count = input.touch_count;
    if (count > S2D_INPUT_MAX_TOUCHES)
        count = S2D_INPUT_MAX_TOUCHES;

    if (count == 0) {
        has_active_touch_ = false;
        active_touch_id_ = 0;
        return;
    }

    const S2dTouchPoint* chosen = nullptr;
    if (has_active_touch_) {
        for (uint32_t i = 0; i < count; i++) {
            if (input.touches[i].id == active_touch_id_) {
                chosen = &input.touches[i];
                break;
            }
        }
    }
    if (!chosen) {
        chosen = &input.touches[0];
        active_touch_id_ = chosen->id;
        has_active_touch_ = true;
    }

    int tw = input.touch_native_w ? (int)input.touch_native_w : (int)S2D_TOUCH_NATIVE_W;
    int th = input.touch_native_h ? (int)input.touch_native_h : (int)S2D_TOUCH_NATIVE_H;
    if (tw < 2) tw = 2;
    if (th < 2) th = 2;

    int64_t tx = chosen->x;
    int64_t ty = chosen->y;
    if (tx < 0) tx = 0;
    if (tx > tw - 1) tx = tw - 1;
    if (ty < 0) ty = 0;
    if (ty > th - 1) ty = th - 1;

    int rw = target_rect_.right - target_rect_.left;
    int rh = target_rect_.bottom - target_rect_.top;
    if (rw < 2) rw = 2;
    if (rh < 2) rh = 2;

    int px = target_rect_.left + (int)(tx * (rw - 1) / (tw - 1));
    int py = target_rect_.top + (int)(ty * (rh - 1) / (th - 1));

    sendMouseMoveAbs(px, py);
}

void InputInjector::updateGamepad(const S2dInputPayload& input, bool mouse_mode) {
    if (!gamepad_ready_)
        return;

    uint32_t b = input.buttons;
    if (mouse_mode) {
        // L/R/ZL/ZR are mouse click buttons while Joy-Con 2 mouse mode is
        // engaged; keep them off the virtual gamepad.
        b &= ~(S2D_BTN_L | S2D_BTN_R | S2D_BTN_ZL | S2D_BTN_ZR);
    }

    if (pad_is_x360_) {
        XUSB_REPORT report = {};
        // Positional face-button mapping: Switch B (bottom) -> Xbox A, etc.
        if (b & S2D_BTN_A)       report.wButtons |= XUSB_GAMEPAD_B;
        if (b & S2D_BTN_B)       report.wButtons |= XUSB_GAMEPAD_A;
        if (b & S2D_BTN_X)       report.wButtons |= XUSB_GAMEPAD_Y;
        if (b & S2D_BTN_Y)       report.wButtons |= XUSB_GAMEPAD_X;
        if (b & S2D_BTN_L)       report.wButtons |= XUSB_GAMEPAD_LEFT_SHOULDER;
        if (b & S2D_BTN_R)       report.wButtons |= XUSB_GAMEPAD_RIGHT_SHOULDER;
        if (b & S2D_BTN_PLUS)    report.wButtons |= XUSB_GAMEPAD_START;
        if (b & S2D_BTN_MINUS)   report.wButtons |= XUSB_GAMEPAD_BACK;
        if (b & S2D_BTN_UP)      report.wButtons |= XUSB_GAMEPAD_DPAD_UP;
        if (b & S2D_BTN_DOWN)    report.wButtons |= XUSB_GAMEPAD_DPAD_DOWN;
        if (b & S2D_BTN_LEFT)    report.wButtons |= XUSB_GAMEPAD_DPAD_LEFT;
        if (b & S2D_BTN_RIGHT)   report.wButtons |= XUSB_GAMEPAD_DPAD_RIGHT;
        if (b & S2D_BTN_L3)      report.wButtons |= XUSB_GAMEPAD_LEFT_THUMB;
        if (b & S2D_BTN_R3)      report.wButtons |= XUSB_GAMEPAD_RIGHT_THUMB;
        if (b & S2D_BTN_HOME)    report.wButtons |= XUSB_GAMEPAD_GUIDE;

        report.bLeftTrigger = mouse_mode ? 0 : input.lt;
        report.bRightTrigger = mouse_mode ? 0 : input.rt;
        report.sThumbLX = input.lx;
        report.sThumbLY = input.ly;
        report.sThumbRX = input.rx;
        report.sThumbRY = input.ry;

        vigem_target_x360_update((PVIGEM_CLIENT)vigem_client_,
                                 (PVIGEM_TARGET)vigem_target_,
                                 report);
        return;
    }

    // DualShock 4: carries the six-axis motion data so games get real gyro
    // support (e.g. via Steam Input). The gyro is NOT bound to the mouse.
    DS4_REPORT_EX report = {};
    // The DS4 HID stick axes are 0x00 = up/left, 0xFF = down/right, while
    // the Switch payload uses XInput-style signed Y (positive = up), so
    // both Y axes must be flipped.
    report.Report.bThumbLX = ds4Stick(input.lx);
    report.Report.bThumbLY = ds4Stick(-input.ly);
    report.Report.bThumbRX = ds4Stick(input.rx);
    report.Report.bThumbRY = ds4Stick(-input.ry);

    // Positional face-button mapping: Switch B (bottom) -> Cross, A (east)
    // -> Circle, Y (west) -> Square, X (north) -> Triangle.
    if (b & S2D_BTN_B)       report.Report.wButtons |= DS4_BUTTON_CROSS;
    if (b & S2D_BTN_A)       report.Report.wButtons |= DS4_BUTTON_CIRCLE;
    if (b & S2D_BTN_Y)       report.Report.wButtons |= DS4_BUTTON_SQUARE;
    if (b & S2D_BTN_X)       report.Report.wButtons |= DS4_BUTTON_TRIANGLE;
    if (b & S2D_BTN_L)       report.Report.wButtons |= DS4_BUTTON_SHOULDER_LEFT;
    if (b & S2D_BTN_R)       report.Report.wButtons |= DS4_BUTTON_SHOULDER_RIGHT;
    if (b & S2D_BTN_ZL)      report.Report.wButtons |= DS4_BUTTON_TRIGGER_LEFT;
    if (b & S2D_BTN_ZR)      report.Report.wButtons |= DS4_BUTTON_TRIGGER_RIGHT;
    if (b & S2D_BTN_PLUS)    report.Report.wButtons |= DS4_BUTTON_OPTIONS;
    if (b & S2D_BTN_MINUS)   report.Report.wButtons |= DS4_BUTTON_SHARE;
    if (b & S2D_BTN_L3)      report.Report.wButtons |= DS4_BUTTON_THUMB_LEFT;
    if (b & S2D_BTN_R3)      report.Report.wButtons |= DS4_BUTTON_THUMB_RIGHT;

    if (b & S2D_BTN_HOME)    report.Report.bSpecial |= DS4_SPECIAL_BUTTON_PS;
    if (b & S2D_BTN_CAPTURE) report.Report.bSpecial |= DS4_SPECIAL_BUTTON_TOUCHPAD;

    // D-pad with diagonals, packed in the low nibble of wButtons.
    {
        int dx = 0, dy = 0;
        if (b & S2D_BTN_LEFT)  dx -= 1;
        if (b & S2D_BTN_RIGHT) dx += 1;
        if (b & S2D_BTN_UP)    dy -= 1;
        if (b & S2D_BTN_DOWN) dy += 1;
        USHORT dpad = DS4_BUTTON_DPAD_NONE;
        if (dx < 0 && dy < 0)      dpad = DS4_BUTTON_DPAD_NORTHWEST;
        else if (dx > 0 && dy < 0) dpad = DS4_BUTTON_DPAD_NORTHEAST;
        else if (dx < 0 && dy > 0) dpad = DS4_BUTTON_DPAD_SOUTHWEST;
        else if (dx > 0 && dy > 0) dpad = DS4_BUTTON_DPAD_SOUTHEAST;
        else if (dx < 0)           dpad = DS4_BUTTON_DPAD_WEST;
        else if (dx > 0)           dpad = DS4_BUTTON_DPAD_EAST;
        else if (dy < 0)           dpad = DS4_BUTTON_DPAD_NORTH;
        else if (dy > 0)           dpad = DS4_BUTTON_DPAD_SOUTH;
        report.Report.wButtons |= dpad;
    }

    report.Report.bTriggerL = mouse_mode ? 0 : input.lt;
    report.Report.bTriggerR = mouse_mode ? 0 : input.rt;

    // Six-axis motion. The Switch reports angular rates about Nintendo's
    // axes (x = right/pitch, y = up/yaw, z = forward/roll); the DualShock 4
    // report uses the PlayStation frame (x = right, y = forward, z = up).
    // Remap exactly like SDL's Switch driver does when it feeds the
    // PlayStation sensor convention:
    //   ds4 x = -switch y    ds4 y = +switch z    ds4 z = -switch x
    report.Report.wGyroX = clampI16((float)input.gyro_y * -kGyroToDs4);
    report.Report.wGyroY = clampI16((float)input.gyro_z * kGyroToDs4);
    report.Report.wGyroZ = clampI16((float)input.gyro_x * -kGyroToDs4);
    report.Report.wAccelX = clampI16((float)input.accel_y * -kAccelToDs4);
    report.Report.wAccelY = clampI16((float)input.accel_z * kAccelToDs4);
    report.Report.wAccelZ = clampI16((float)input.accel_x * -kAccelToDs4);

    // Advance the DS4 report timestamp in real time (1 unit = 16/3 us).
    // ViGEmBus forwards this field verbatim and Steam/SDL integrate the
    // gyro over timestamp deltas; a frozen value breaks motion input.
    {
        LARGE_INTEGER now = {};
        QueryPerformanceCounter(&now);
        if (ds4_ts_valid_ && qpc_freq_ > 0) {
            double dt_us = (double)(now.QuadPart - qpc_last_) * 1000000.0 / (double)qpc_freq_;
            if (dt_us < 0.0)
                dt_us = 0.0;
            if (dt_us > 100000.0)
                dt_us = 100000.0; // clamp gaps to 100 ms
            ds4_timestamp_ += (uint16_t)(uint32_t)(dt_us * (3.0 / 16.0) + 0.5);
        } else {
            ds4_ts_valid_ = true;
        }
        qpc_last_ = now.QuadPart;
        report.Report.wTimestamp = ds4_timestamp_;
    }

    vigem_target_ds4_update_ex((PVIGEM_CLIENT)vigem_client_,
                               (PVIGEM_TARGET)vigem_target_,
                               report);
}

void InputInjector::sendMouseMoveRel(int dx, int dy) {
    if (dx == 0 && dy == 0)
        return;
    INPUT inp = {};
    inp.type = INPUT_MOUSE;
    inp.mi.dx = dx;
    inp.mi.dy = dy;
    inp.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &inp, sizeof(inp));
}

void InputInjector::updateMousePad(const S2dInputPayload& input, bool mouse_mode) {
    // Joy-Con 2 mouse mode: the optical mouse sensor of a Joy-Con 2 lying flat
    // on a desk drives the cursor. The Switch already mapped the click
    // buttons (L or R = left click, ZL or ZR = right click).
    if (mouse_mode) {
        int dx = (int)input.mouse_dx;
        int dy = (int)input.mouse_dy;
        dx = std::clamp(dx, -kMousePadMaxMove, kMousePadMaxMove);
        dy = std::clamp(dy, -kMousePadMaxMove, kMousePadMaxMove);
        sendMouseMoveRel(dx, dy);

        if (input.mouse_wheel != 0) {
            INPUT inp = {};
            inp.type = INPUT_MOUSE;
            inp.mi.dwFlags = MOUSEEVENTF_WHEEL;
            inp.mi.mouseData = (DWORD)(DWORD_PTR)input.mouse_wheel;
            SendInput(1, &inp, sizeof(inp));
        }
    }

    // Merge the touch-screen drag and the Joy-Con 2 mouse buttons into one
    // physical cursor button state.
    const bool want_left = has_active_touch_ ||
        (mouse_mode && (input.mouse_buttons & S2D_MBTN_LEFT));
    const bool want_right = mouse_mode && (input.mouse_buttons & S2D_MBTN_RIGHT);
    const bool want_middle = mouse_mode && (input.mouse_buttons & S2D_MBTN_MIDDLE);

    if (want_left != mouse_left_down_) {
        sendMouseButton(0, want_left);
        mouse_left_down_ = want_left;
    }
    if (want_right != mouse_right_down_) {
        sendMouseButton(1, want_right);
        mouse_right_down_ = want_right;
    }
    if (want_middle != mouse_middle_down_) {
        sendMouseButton(2, want_middle);
        mouse_middle_down_ = want_middle;
    }
}

void InputInjector::update(const S2dInputPayload& input) {
    if (!initialized_)
        return;
    const bool mouse_mode = (input.mouse_flags & S2D_MOUSEF_ACTIVE) != 0;
    updateMouse(input);
    updateGamepad(input, mouse_mode);
    updateMousePad(input, mouse_mode);
}
