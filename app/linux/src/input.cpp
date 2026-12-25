#include "input.hpp"
#include "logger.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr int kMousePadMaxMove = 512;

constexpr float kGyroToDs4 = (180.0f / 3.14159265f) * 16.4f / 1024.0f;
constexpr float kAccelToDs4 = 2.0f;

int16_t clampI16(float v) {
    if (v > 32767.0f) v = 32767.0f;
    if (v < -32768.0f) v = -32768.0f;
    return (int16_t)(v < 0.0f ? v - 0.5f : v + 0.5f);
}

uint8_t ds4Stick(int16_t v) {
    int x = ((int)v + 32768) >> 8;
    if (x < 0) x = 0;
    if (x > 255) x = 255;
    return (uint8_t)x;
}

int16_t invertLy(int16_t v) {
    return v == -32768 ? 32767 : (int16_t)(-v);
}

class UinputDev {
public:
    UinputDev() = default;
    ~UinputDev() { destroy(); }

    UinputDev(const UinputDev&) = delete;
    UinputDev& operator=(const UinputDev&) = delete;

    bool open(const char* path = "/dev/uinput") {
        destroy();
        fd_ = ::open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd_ < 0) {
            s2d::log("[input] cannot open %s: %s", path, std::strerror(errno));
            return false;
        }
        return true;
    }

    bool setup(uint16_t vendor, uint16_t product, uint16_t version,
               const char* name, uint32_t ff_effects_max) {
        if (ioctl(fd_, UI_SET_EVBIT, EV_SYN) < 0)
            return false;
        if (ff_effects_max > 0) {
            if (ioctl(fd_, UI_SET_EVBIT, EV_FF) < 0)
                return false;
            if (ioctl(fd_, UI_SET_FFBIT, FF_RUMBLE) < 0)
                return false;
        }
        struct uinput_setup us = {};
        us.id.bustype = BUS_USB;
        us.id.vendor = vendor;
        us.id.product = product;
        us.id.version = version;
        std::snprintf(us.name, sizeof(us.name), "%s", name);
        us.ff_effects_max = ff_effects_max;
        if (ioctl(fd_, UI_DEV_SETUP, &us) < 0) {
            s2d::log("[input] UI_DEV_SETUP failed: %s", std::strerror(errno));
            return false;
        }
        return true;
    }

    bool enableEventType(int type) {
        return ioctl(fd_, UI_SET_EVBIT, type) == 0;
    }

    bool enableKey(int code) {
        if (!enableEventType(EV_KEY))
            return false;
        return ioctl(fd_, UI_SET_KEYBIT, code) == 0;
    }

    bool enableRel(int code) {
        if (!enableEventType(EV_REL))
            return false;
        return ioctl(fd_, UI_SET_RELBIT, code) == 0;
    }

    bool enableAbs(int code, int minv, int maxv, int fuzz = 0, int flat = 0,
                   int resolution = 0) {
        if (!enableEventType(EV_ABS))
            return false;
        if (ioctl(fd_, UI_SET_ABSBIT, code) < 0)
            return false;
        struct uinput_abs_setup abs = {};
        abs.code = (uint16_t)code;
        abs.absinfo.minimum = minv;
        abs.absinfo.maximum = maxv;
        abs.absinfo.fuzz = fuzz;
        abs.absinfo.flat = flat;
        abs.absinfo.resolution = resolution;
        return ioctl(fd_, UI_ABS_SETUP, &abs) == 0;
    }

    bool enableProp(int prop) {
        // Older kernels may not support UI_SET_PROPBIT; treat as non-fatal.
        ioctl(fd_, UI_SET_PROPBIT, prop);
        return true;
    }

    bool create() {
        if (ioctl(fd_, UI_DEV_CREATE) < 0) {
            s2d::log("[input] UI_DEV_CREATE failed: %s", std::strerror(errno));
            return false;
        }
        created_ = true;
        return true;
    }

    bool writeRaw(const void* data, size_t len) const {
        if (fd_ < 0 || !created_)
            return false;
        const uint8_t* p = static_cast<const uint8_t*>(data);
        size_t off = 0;
        while (off < len) {
            ssize_t n = ::write(fd_, p + off, len - off);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                return false;
            }
            if (n == 0)
                return false;
            off += (size_t)n;
        }
        return true;
    }

    int fd() const { return fd_; }
    bool created() const { return created_; }

    void destroy() {
        if (fd_ >= 0) {
            if (created_)
                ioctl(fd_, UI_DEV_DESTROY);
            ::close(fd_);
        }
        fd_ = -1;
        created_ = false;
    }

private:
    int fd_ = -1;
    bool created_ = false;
};

class Writer {
public:
    explicit Writer(UinputDev* dev) : dev_(dev) {}

    void reset() {
        n_ = 0;
        keys_.clear();
        abs_.clear();
    }

    void key(int code, bool down) {
        int v = down ? 1 : 0;
        auto it = keys_.find(code);
        if (it != keys_.end() && it->second == v)
            return;
        keys_[code] = v;
        push(EV_KEY, (uint16_t)code, v);
    }

    void abs(int code, int value) {
        auto it = abs_.find(code);
        if (it != abs_.end() && it->second == value)
            return;
        abs_[code] = value;
        push(EV_ABS, (uint16_t)code, value);
    }

    void rel(int code, int value) {
        if (value == 0)
            return;
        push(EV_REL, (uint16_t)code, value);
    }

    void flush() {
        if (n_ == 0)
            return;
        push(EV_SYN, SYN_REPORT, 0);
    }

private:
    void push(uint16_t type, uint16_t code, int value) {
        if (n_ >= kMax) {
            if (dev_)
                dev_->writeRaw(evs_, (size_t)n_ * sizeof(evs_[0]));
            n_ = 0;
        }
        struct input_event ev = {};
        ev.type = type;
        ev.code = code;
        ev.value = value;
        evs_[n_++] = ev;
        if (type == EV_SYN) {
            if (dev_)
                dev_->writeRaw(evs_, (size_t)n_ * sizeof(evs_[0]));
            n_ = 0;
        }
    }

    static constexpr int kMax = 128;
    UinputDev* dev_ = nullptr;
    struct input_event evs_[kMax] = {};
    int n_ = 0;
    std::unordered_map<int, int> keys_;
    std::unordered_map<int, int> abs_;
};

} // namespace

struct InputInjector::Impl {
    UinputDev gamepad;
    UinputDev touch;
    UinputDev mouse;
    UinputDev motion;
    UinputDev touchpad;
    Writer game_w{ &gamepad };
    Writer touch_w{ &touch };
    Writer mouse_w{ &mouse };
    Writer motion_w{ &motion };
    Writer touchpad_w{ &touchpad };

    DesktopRect target;
    DesktopRect desktop;
    bool initialized = false;
    bool gamepad_ready = false;
    bool touch_ready = false;
    bool mouse_ready = false;
    bool motion_ready = false;
    bool touchpad_ready = false;
    bool pad_is_x360 = false;

    bool mouse_left_down = false;
    bool mouse_right_down = false;
    bool mouse_middle_down = false;
    bool capture_down = false;

    bool has_active_touch = false;
    uint32_t active_touch_id = 0;

    struct FfEffect {
        uint16_t strong = 0;
        uint16_t weak = 0;
        bool active = false;
    };
    std::unordered_map<int, FfEffect> ff_effects;
    uint8_t last_large = 0;
    uint8_t last_small = 0;
};

InputInjector::InputInjector() {
    impl_ = new Impl();
}

InputInjector::~InputInjector() {
    shutdown();
    delete impl_;
    impl_ = nullptr;
}

void InputInjector::notifyRumble(uint8_t large_motor, uint8_t small_motor) {
    if (rumble_cb_)
        rumble_cb_(large_motor, small_motor);
}

bool InputInjector::init(const DesktopRect& target_rect, const DesktopRect& desktop,
                         bool enable_gamepad, PadKind pad_kind) {
    shutdown();
    impl_->target = target_rect;
    impl_->desktop = desktop;
    impl_->pad_is_x360 = (pad_kind == PadKind::Xbox360);
    pad_is_x360_ = impl_->pad_is_x360;

    initialized_ = true;
    impl_->initialized = true;
    impl_->mouse_left_down = false;
    impl_->mouse_right_down = false;
    impl_->mouse_middle_down = false;
    impl_->capture_down = false;
    impl_->has_active_touch = false;
    impl_->active_touch_id = 0;
    impl_->game_w.reset();
    impl_->touch_w.reset();
    impl_->mouse_w.reset();
    impl_->motion_w.reset();
    impl_->touchpad_w.reset();

    // Absolute touch pointer: ABS_X/Y 0..65535 + BTN_LEFT capability so udev
    // classifies it as an absolute pointer rather than a joystick.
    {
        UinputDev& d = impl_->touch;
        if (d.open()) {
            bool ok = d.setup(0x1209, 0x2D01, 1, "Switch2Display Touch Pointer", 0);
            ok = ok && d.enableKey(BTN_LEFT);
            ok = ok && d.enableAbs(ABS_X, 0, 65535);
            ok = ok && d.enableAbs(ABS_Y, 0, 65535);
            ok = ok && d.enableProp(INPUT_PROP_POINTER);
            ok = ok && d.create();
            if (ok) {
                touch_ready_ = true;
                impl_->touch_ready = true;
            } else {
                d.destroy();
            }
        }
    }

    // Relative pointer for Joy-Con 2 optical mouse motion + all merged mouse
    // buttons and wheel.
    {
        UinputDev& d = impl_->mouse;
        if (d.open()) {
            bool ok = d.setup(0x1209, 0x2D02, 1, "Switch2Display Joy-Con 2 Mouse", 0);
            ok = ok && d.enableRel(REL_X);
            ok = ok && d.enableRel(REL_Y);
            ok = ok && d.enableRel(REL_WHEEL);
            ok = ok && d.enableKey(BTN_LEFT);
            ok = ok && d.enableKey(BTN_RIGHT);
            ok = ok && d.enableKey(BTN_MIDDLE);
            ok = ok && d.enableProp(INPUT_PROP_POINTER);
            ok = ok && d.create();
            if (ok) {
                mouse_ready_ = true;
                impl_->mouse_ready = true;
            } else {
                d.destroy();
            }
        }
    }

    if (!touch_ready_ || !mouse_ready_) {
        s2d::log("[input] Pointer device unavailable (/dev/uinput inaccessible?); "
                 "touch and mouse injection disabled");
    }

    if (enable_gamepad)
        initGamepad();

    return true;
}

bool InputInjector::initGamepad() {
    if (gamepad_ready_)
        return true;

    Impl* im = impl_;
    UinputDev& d = im->gamepad;
    if (!d.open())
        return false;

    const bool x360 = im->pad_is_x360;
    const uint16_t vendor = x360 ? 0x045E : 0x054C;
    const uint16_t product = x360 ? 0x028E : 0x09CC;
    const char* name = x360 ? "Microsoft X-Box 360 pad" : "Sony Interactive Entertainment DualShock 4";

    bool ok = d.setup(vendor, product, 0x0100, name, 16);
    if (!ok) {
        d.destroy();
        s2d::log("[input] Failed to configure virtual %s", x360 ? "Xbox 360" : "DualShock 4");
        return false;
    }

    // Buttons: union of both mappings is harmless and keeps the virtual pad
    // layout standard for either emulated controller.
    const int keys[] = {
        BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST,
        BTN_TL, BTN_TR, BTN_TL2, BTN_TR2,
        BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR,
    };
    for (int k : keys) {
        if (!d.enableKey(k)) {
            ok = false;
            break;
        }
    }

    // Sticks: DS4 uses the HID 0..255 axes; X360 uses signed 16-bit evdev axes.
    if (x360) {
        ok = ok && d.enableAbs(ABS_X, -32768, 32767, 16, 128);
        ok = ok && d.enableAbs(ABS_Y, -32768, 32767, 16, 128);
        ok = ok && d.enableAbs(ABS_RX, -32768, 32767, 16, 128);
        ok = ok && d.enableAbs(ABS_RY, -32768, 32767, 16, 128);
    } else {
        ok = ok && d.enableAbs(ABS_X, 0, 255);
        ok = ok && d.enableAbs(ABS_Y, 0, 255);
        ok = ok && d.enableAbs(ABS_RX, 0, 255);
        ok = ok && d.enableAbs(ABS_RY, 0, 255);
    }
    ok = ok && d.enableAbs(ABS_Z, 0, 255);
    ok = ok && d.enableAbs(ABS_RZ, 0, 255);
    ok = ok && d.enableAbs(ABS_HAT0X, -1, 1);
    ok = ok && d.enableAbs(ABS_HAT0Y, -1, 1);

    if (!ok || !d.create()) {
        d.destroy();
        s2d::log("[input] Failed to create virtual %s uinput device", x360 ? "Xbox 360" : "DualShock 4");
        return false;
    }

    gamepad_ready_ = true;
    im->gamepad_ready = true;
    im->game_w.reset();

    if (!x360) {
        // Dedicated six-axis motion sensor node with INPUT_PROP_ACCELEROMETER,
        // mirroring hid-sony's separate DS4 motion sensor device.
        UinputDev& md = im->motion;
        if (md.open()) {
            bool mok = md.setup(vendor, product, 0x0100,
                                "Sony Interactive Entertainment DualShock 4 Motion Sensors", 0);
            mok = mok && md.enableAbs(ABS_X, -32768, 32767);
            mok = mok && md.enableAbs(ABS_Y, -32768, 32767);
            mok = mok && md.enableAbs(ABS_Z, -32768, 32767);
            mok = mok && md.enableAbs(ABS_RX, -32768, 32767);
            mok = mok && md.enableAbs(ABS_RY, -32768, 32767);
            mok = mok && md.enableAbs(ABS_RZ, -32768, 32767);
            mok = mok && md.enableProp(INPUT_PROP_ACCELEROMETER);
            mok = mok && md.create();
            if (mok) {
                im->motion_ready = true;
                im->motion_w.reset();
            } else {
                md.destroy();
            }
        }

        // Separate touchpad click node: BTN_LEFT under the touchpad.
        UinputDev& td = im->touchpad;
        if (td.open()) {
            bool tok = td.setup(vendor, product, 0x0100,
                                "Sony Interactive Entertainment DualShock 4 Touchpad", 0);
            tok = tok && td.enableKey(BTN_LEFT);
            tok = tok && td.enableProp(INPUT_PROP_BUTTONPAD);
            tok = tok && td.create();
            if (tok) {
                im->touchpad_ready = true;
                im->touchpad_w.reset();
            } else {
                td.destroy();
            }
        }
    }

    return true;
}

void InputInjector::recomputeRumble() {
    Impl* im = impl_;
    uint8_t large = 0, small = 0;
    for (const auto& kv : im->ff_effects) {
        const Impl::FfEffect& eff = kv.second;
        if (!eff.active)
            continue;
        uint8_t l = (uint8_t)(eff.strong >> 8);
        uint8_t s = (uint8_t)(eff.weak >> 8);
        if (l > large) large = l;
        if (s > small) small = s;
    }
    if (large != im->last_large || small != im->last_small) {
        im->last_large = large;
        im->last_small = small;
        notifyRumble(large, small);
    }
}

void InputInjector::handleFfEvents() {
    Impl* im = impl_;
    int fd = im->gamepad.fd();
    if (fd < 0 || !im->gamepad_ready)
        return;

    struct input_event ev;
    for (;;) {
        ssize_t n = ::read(fd, &ev, sizeof(ev));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n != (ssize_t)sizeof(ev))
            break;

        if (ev.type == EV_UINPUT) {
            if (ev.code == UI_FF_UPLOAD) {
                struct uinput_ff_upload up = {};
                up.request_id = (uint32_t)ev.value;
                if (ioctl(fd, UI_BEGIN_FF_UPLOAD, &up) == 0) {
                    up.retval = 0;
                    if (up.effect.type == FF_RUMBLE) {
                        Impl::FfEffect& eff = im->ff_effects[up.effect.id];
                        eff.strong = up.effect.u.rumble.strong_magnitude;
                        eff.weak = up.effect.u.rumble.weak_magnitude;
                    }
                    ioctl(fd, UI_END_FF_UPLOAD, &up);
                }
            } else if (ev.code == UI_FF_ERASE) {
                struct uinput_ff_erase er = {};
                er.request_id = (uint32_t)ev.value;
                if (ioctl(fd, UI_BEGIN_FF_ERASE, &er) == 0) {
                    er.retval = 0;
                    auto it = im->ff_effects.find((int)er.effect_id);
                    if (it != im->ff_effects.end()) {
                        bool was_active = it->second.active;
                        im->ff_effects.erase(it);
                        if (was_active)
                            recomputeRumble();
                    }
                    ioctl(fd, UI_END_FF_ERASE, &er);
                }
            }
        } else if (ev.type == EV_FF) {
            auto it = im->ff_effects.find(ev.code);
            if (it != im->ff_effects.end()) {
                it->second.active = (ev.value > 0);
                recomputeRumble();
            }
        }
    }
}

void InputInjector::poll() {
    if (!initialized_ || !impl_)
        return;
    handleFfEvents();
}

void InputInjector::shutdown() {
    if (impl_) {
        Impl* im = impl_;
        if (im->mouse_left_down) {
            im->mouse_w.key(BTN_LEFT, false);
            im->mouse_left_down = false;
        }
        if (im->mouse_right_down) {
            im->mouse_w.key(BTN_RIGHT, false);
            im->mouse_right_down = false;
        }
        if (im->mouse_middle_down) {
            im->mouse_w.key(BTN_MIDDLE, false);
            im->mouse_middle_down = false;
        }
        if (im->capture_down) {
            im->touchpad_w.key(BTN_LEFT, false);
            im->capture_down = false;
        }
        im->mouse_w.flush();
        im->touchpad_w.flush();
        im->game_w.flush();
        im->motion_w.flush();
        im->touch_w.flush();

        im->ff_effects.clear();
        im->last_large = im->last_small = 0;

        im->touchpad.destroy();
        im->motion.destroy();
        im->mouse.destroy();
        im->touch.destroy();
        im->gamepad.destroy();
        im->gamepad_ready = false;
        im->touch_ready = false;
        im->mouse_ready = false;
        im->motion_ready = false;
        im->touchpad_ready = false;
        im->initialized = false;
    }
    gamepad_ready_ = false;
    touch_ready_ = false;
    mouse_ready_ = false;
    pad_is_x360_ = false;
    initialized_ = false;
}

void InputInjector::update(const S2dInputPayload& input) {
    if (!initialized_ || !impl_)
        return;
    Impl* im = impl_;
    const bool mouse_mode = (input.mouse_flags & S2D_MOUSEF_ACTIVE) != 0;

    // ---- Touch -> absolute pointer ------------------------------------
    if (im->touch_ready) {
        uint32_t count = input.touch_count;
        if (count > S2D_INPUT_MAX_TOUCHES)
            count = S2D_INPUT_MAX_TOUCHES;

        if (count == 0) {
            im->has_active_touch = false;
            im->active_touch_id = 0;
        } else {
            const S2dTouchPoint* chosen = nullptr;
            if (im->has_active_touch) {
                for (uint32_t i = 0; i < count; i++) {
                    if (input.touches[i].id == im->active_touch_id) {
                        chosen = &input.touches[i];
                        break;
                    }
                }
            }
            if (!chosen) {
                chosen = &input.touches[0];
                im->active_touch_id = chosen->id;
                im->has_active_touch = true;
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

            int rw = im->target.w;
            int rh = im->target.h;
            if (rw < 2) rw = 2;
            if (rh < 2) rh = 2;

            int px = im->target.x + (int)(tx * (rw - 1) / (tw - 1));
            int py = im->target.y + (int)(ty * (rh - 1) / (th - 1));

            int dw = im->desktop.w > 1 ? im->desktop.w : 2;
            int dh = im->desktop.h > 1 ? im->desktop.h : 2;
            int64_t nx = (int64_t)(px - im->desktop.x) * 65535 / (dw - 1);
            int64_t ny = (int64_t)(py - im->desktop.y) * 65535 / (dh - 1);
            if (nx < 0) nx = 0;
            if (nx > 65535) nx = 65535;
            if (ny < 0) ny = 0;
            if (ny > 65535) ny = 65535;
            im->touch_w.abs(ABS_X, (int)nx);
            im->touch_w.abs(ABS_Y, (int)ny);
        }
    }

    // ---- Gamepad -------------------------------------------------------
    if (im->gamepad_ready) {
        uint32_t b = input.buttons;
        if (mouse_mode)
            b &= ~(S2D_BTN_L | S2D_BTN_R | S2D_BTN_ZL | S2D_BTN_ZR);

        if (im->pad_is_x360) {
            im->game_w.key(BTN_B, (b & S2D_BTN_A) != 0);
            im->game_w.key(BTN_A, (b & S2D_BTN_B) != 0);
            im->game_w.key(BTN_Y, (b & S2D_BTN_X) != 0);
            im->game_w.key(BTN_X, (b & S2D_BTN_Y) != 0);
            im->game_w.key(BTN_TL, (b & S2D_BTN_L) != 0);
            im->game_w.key(BTN_TR, (b & S2D_BTN_R) != 0);
            im->game_w.key(BTN_START, (b & S2D_BTN_PLUS) != 0);
            im->game_w.key(BTN_SELECT, (b & S2D_BTN_MINUS) != 0);
            im->game_w.key(BTN_THUMBL, (b & S2D_BTN_L3) != 0);
            im->game_w.key(BTN_THUMBR, (b & S2D_BTN_R3) != 0);
            im->game_w.key(BTN_MODE, (b & S2D_BTN_HOME) != 0);

            int dx = 0, dy = 0;
            if (b & S2D_BTN_LEFT) dx -= 1;
            if (b & S2D_BTN_RIGHT) dx += 1;
            if (b & S2D_BTN_UP) dy -= 1;
            if (b & S2D_BTN_DOWN) dy += 1;
            im->game_w.abs(ABS_HAT0X, dx);
            im->game_w.abs(ABS_HAT0Y, dy);

            im->game_w.abs(ABS_Z, mouse_mode ? 0 : (int)input.lt);
            im->game_w.abs(ABS_RZ, mouse_mode ? 0 : (int)input.rt);
            im->game_w.abs(ABS_X, (int)input.lx);
            im->game_w.abs(ABS_Y, (int)invertLy(input.ly));
            im->game_w.abs(ABS_RX, (int)input.rx);
            im->game_w.abs(ABS_RY, (int)invertLy(input.ry));
        } else {
            // DualShock 4: positional face-button mapping and HID stick axes.
            im->game_w.key(BTN_SOUTH, (b & S2D_BTN_B) != 0);   // Cross
            im->game_w.key(BTN_EAST, (b & S2D_BTN_A) != 0);    // Circle
            im->game_w.key(BTN_WEST, (b & S2D_BTN_Y) != 0);    // Square
            im->game_w.key(BTN_NORTH, (b & S2D_BTN_X) != 0);   // Triangle
            im->game_w.key(BTN_TL, (b & S2D_BTN_L) != 0);
            im->game_w.key(BTN_TR, (b & S2D_BTN_R) != 0);
            im->game_w.key(BTN_TL2, (b & S2D_BTN_ZL) != 0);
            im->game_w.key(BTN_TR2, (b & S2D_BTN_ZR) != 0);
            im->game_w.key(BTN_START, (b & S2D_BTN_PLUS) != 0);
            im->game_w.key(BTN_SELECT, (b & S2D_BTN_MINUS) != 0);
            im->game_w.key(BTN_THUMBL, (b & S2D_BTN_L3) != 0);
            im->game_w.key(BTN_THUMBR, (b & S2D_BTN_R3) != 0);
            im->game_w.key(BTN_MODE, (b & S2D_BTN_HOME) != 0);

            int dx = 0, dy = 0;
            if (b & S2D_BTN_LEFT) dx -= 1;
            if (b & S2D_BTN_RIGHT) dx += 1;
            if (b & S2D_BTN_UP) dy -= 1;
            if (b & S2D_BTN_DOWN) dy += 1;
            im->game_w.abs(ABS_HAT0X, dx);
            im->game_w.abs(ABS_HAT0Y, dy);

            im->game_w.abs(ABS_Z, mouse_mode ? 0 : (int)input.lt);
            im->game_w.abs(ABS_RZ, mouse_mode ? 0 : (int)input.rt);
            im->game_w.abs(ABS_X, (int)ds4Stick(input.lx));
            im->game_w.abs(ABS_Y, (int)ds4Stick(invertLy(input.ly)));
            im->game_w.abs(ABS_RX, (int)ds4Stick(input.rx));
            im->game_w.abs(ABS_RY, (int)ds4Stick(invertLy(input.ry)));

            if (im->touchpad_ready) {
                bool cap = (b & S2D_BTN_CAPTURE) != 0;
                if (cap != im->capture_down) {
                    im->touchpad_w.key(BTN_LEFT, cap);
                    im->capture_down = cap;
                }
            }

            if (im->motion_ready) {
                int16_t gx = clampI16((float)input.gyro_y * -kGyroToDs4);
                int16_t gy = clampI16((float)input.gyro_z * kGyroToDs4);
                int16_t gz = clampI16((float)input.gyro_x * -kGyroToDs4);
                int16_t ax = clampI16((float)input.accel_y * -kAccelToDs4);
                int16_t ay = clampI16((float)input.accel_z * kAccelToDs4);
                int16_t az = clampI16((float)input.accel_x * -kAccelToDs4);
                im->motion_w.abs(ABS_X, ax);
                im->motion_w.abs(ABS_Y, ay);
                im->motion_w.abs(ABS_Z, az);
                im->motion_w.abs(ABS_RX, gx);
                im->motion_w.abs(ABS_RY, gy);
                im->motion_w.abs(ABS_RZ, gz);
            }
        }
    }

    // ---- Joy-Con 2 optical mouse sensor + merged mouse buttons --------
    if (im->mouse_ready) {
        if (mouse_mode) {
            int dx = std::clamp((int)input.mouse_dx, -kMousePadMaxMove, kMousePadMaxMove);
            int dy = std::clamp((int)input.mouse_dy, -kMousePadMaxMove, kMousePadMaxMove);
            if (mouse_sensitivity_ != 1.0f) {
                dx = (int)std::lround((double)dx * (double)mouse_sensitivity_);
                dy = (int)std::lround((double)dy * (double)mouse_sensitivity_);
            }
            if (dx != 0 || dy != 0) {
                im->mouse_w.rel(REL_X, dx);
                im->mouse_w.rel(REL_Y, dy);
            }
            if (input.mouse_wheel != 0) {
                int w = std::clamp((int)input.mouse_wheel, -64, 64);
                im->mouse_w.rel(REL_WHEEL, w);
            }
        }

        const bool want_left = im->has_active_touch ||
            (mouse_mode && (input.mouse_buttons & S2D_MBTN_LEFT));
        const bool want_right = mouse_mode && (input.mouse_buttons & S2D_MBTN_RIGHT);
        const bool want_middle = mouse_mode && (input.mouse_buttons & S2D_MBTN_MIDDLE);

        if (want_left != im->mouse_left_down) {
            im->mouse_w.key(BTN_LEFT, want_left);
            im->mouse_left_down = want_left;
        }
        if (want_right != im->mouse_right_down) {
            im->mouse_w.key(BTN_RIGHT, want_right);
            im->mouse_right_down = want_right;
        }
        if (want_middle != im->mouse_middle_down) {
            im->mouse_w.key(BTN_MIDDLE, want_middle);
            im->mouse_middle_down = want_middle;
        }
    }

    im->touch_w.flush();
    im->game_w.flush();
    im->motion_w.flush();
    im->touchpad_w.flush();
    im->mouse_w.flush();

    handleFfEvents();
}
