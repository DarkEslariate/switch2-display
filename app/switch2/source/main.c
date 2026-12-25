#include "gfx.h"
#include "transport.h"
#include "protocol.h"

#include <kaihen.h>
#include <switch.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static bool isDisconnectCombo(u64 held) {
    const u64 pm = HidNpadButton_Plus | HidNpadButton_Minus;
    const u64 sh = HidNpadButton_L | HidNpadButton_R | HidNpadButton_ZL | HidNpadButton_ZR;
    return ((held & pm) == pm) || ((held & sh) == sh);
}

static int16_t applyStickDeadzone(s32 v) {
    if (v > 32767) v = 32767;
    if (v < -32767) v = -32767;
    const s32 dz = 1024;
    if (v > -dz && v < dz)
        return 0;
    s32 out;
    if (v > 0)
        out = (v - dz) * 32767 / (32767 - dz);
    else
        out = (v + dz) * 32767 / (32767 - dz);
    if (out > 32767) out = 32767;
    if (out < -32767) out = -32767;
    return (int16_t)out;
}

static int16_t clampToI16(float v) {
    if (v > 32767.0f) v = 32767.0f;
    if (v < -32767.0f) v = -32767.0f;
    return (int16_t)(v < 0.0f ? v - 0.5f : v + 0.5f);
}

static s32 clampS32(s32 v, s32 lo, s32 hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

// Six-axis sensor handles: [0] handheld, [1] No1 Pro/full-key,
// [2] No1 Joy-Con pair (left), [3] No1 Joy-Con pair (right).
static HidSixAxisSensorHandle g_six_handles[4];
static bool g_six_started[4];

// Joy-Con 2 mouse mode ("Nmouse"): a detached Joy-Con 2 lying flat on a desk
// streams pointer samples through the HID Nmouse service, separate from
// hidGetMouseStates (which only carries USB mice). Both Joy-Cons stay
// active simultaneously, each acting as its own single-handed mouse.
#define S2D_MOUSE_HOLD_NS   1500000000ULL  // stay engaged this long after activity
#define S2D_MOUSE_MAX_DELTA 2048
#define S2D_MOUSE_MAX_WHEEL 64
#define S2D_NMOUSE_MAX      8

typedef struct {
    u64 handle;
    u64 last_sampling;
    bool valid;
} NmouseTracker;

static int g_nmouse_state = 0;  // 0 not started, 1 running, -1 init failed
static bool g_nmouse_btn_cfg = false;
static NmouseTracker g_nmouse[S2D_NMOUSE_MAX];
static int g_nmouse_count;
static u64 g_nmouse_last_active_tick = 0;
static bool g_nmouse_diag_tracked = false;
static s32 g_nmouse_diag_dx = 0, g_nmouse_diag_dy = 0;
static u32 g_nmouse_diag_buttons = 0;

static void s2dNmouseInit(void) {
    if (g_nmouse_state != 0)
        return;
    Result rc = hidInitializeNmouse(NULL, 0, 1920, 1080, HidNmousePointerType_Default);
    if (R_FAILED(rc)) {
        printf("[nmouse] hidInitializeNmouse failed rc=0x%x\n", (unsigned)rc);
        g_nmouse_state = -1;
        return;
    }
    g_nmouse_state = 1;

    // Nintendo's default maps both L/ZL (left Joy-Con) and R/ZR (right
    // Joy-Con) to mouse-left only. Remap: L -> left click, ZL -> right
    // click on the left Joy-Con; R -> left click, ZR -> right click on the
    // right Joy-Con. Other buttons produce no mouse button.
    HidNmouseButtonConfigJoyLeftJcms cfg_left = {0};
    cfg_left.selectors[0] = 1;   // L  -> left
    cfg_left.selectors[1] = 2;   // ZL -> right
    HidNmouseButtonConfigJoyRightJcms cfg_right = {0};
    cfg_right.selectors[0] = 1;  // R  -> left
    cfg_right.selectors[1] = 2;  // ZR -> right
    g_nmouse_btn_cfg =
        R_SUCCEEDED(hidSetNmouseButtonConfigJoyLeftJcms(&cfg_left)) &&
        R_SUCCEEDED(hidSetNmouseButtonConfigJoyRightJcms(&cfg_right));
    printf("[nmouse] Joy-Con 2 mouse ready (button cfg %s)\n",
           g_nmouse_btn_cfg ? "ok" : "default");
}

// Vibration handle sets: [0] handheld, [1] No1 Pro/full-key, [2] No1 Joy-Con pair.
static HidVibrationDeviceHandle g_vib_handles[3][2];
static bool g_vib_ready[3];

static void initMotionAndVibration(void) {
    memset(g_six_handles, 0, sizeof(g_six_handles));
    memset(g_six_started, 0, sizeof(g_six_started));
    memset(g_vib_handles, 0, sizeof(g_vib_handles));
    memset(g_vib_ready, 0, sizeof(g_vib_ready));

    struct { s32 count; HidNpadIdType id; HidNpadStyleTag style; } six_cfg[4] = {
        { 1, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld },
        { 1, HidNpadIdType_No1,      HidNpadStyleTag_NpadFullKey },
        { 2, HidNpadIdType_No1,      HidNpadStyleTag_NpadJoyDual },
    };
    int six_idx = 0;
    for (int i = 0; i < 3; i++) {
        HidSixAxisSensorHandle tmp[2];
        Result rc = hidGetSixAxisSensorHandles(tmp, six_cfg[i].count,
                                               six_cfg[i].id, six_cfg[i].style);
        if (R_SUCCEEDED(rc)) {
            for (s32 h = 0; h < six_cfg[i].count; h++) {
                g_six_handles[six_idx + h] = tmp[h];
                if (R_SUCCEEDED(hidStartSixAxisSensor(tmp[h])))
                    g_six_started[six_idx + h] = true;
            }
        }
        six_idx += six_cfg[i].count;
    }

    struct { HidNpadIdType id; HidNpadStyleTag style; } vib_cfg[3] = {
        { HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld },
        { HidNpadIdType_No1,      HidNpadStyleTag_NpadFullKey },
        { HidNpadIdType_No1,      HidNpadStyleTag_NpadJoyDual },
    };
    for (int i = 0; i < 3; i++) {
        Result rc = hidInitializeVibrationDevices(g_vib_handles[i], 2,
                                                  vib_cfg[i].id, vib_cfg[i].style);
        g_vib_ready[i] = R_SUCCEEDED(rc);
    }
}

static void exitMotionAndVibration(void) {
    for (int i = 0; i < 4; i++) {
        if (g_six_started[i])
            hidStopSixAxisSensor(g_six_handles[i]);
    }
    // Stop any running rumble on every handle set we own.
    HidVibrationValue stop = {0};
    stop.freq_low = 160.0f;
    stop.freq_high = 320.0f;
    for (int i = 0; i < 3; i++) {
        if (!g_vib_ready[i])
            continue;
        HidVibrationValue vals[2] = { stop, stop };
        hidSendVibrationValues(g_vib_handles[i], vals, 2);
    }
}

static int vibrationSetForStyle(u64 style) {
    if (style & HidNpadStyleTag_NpadHandheld)
        return 0;
    if (style & HidNpadStyleTag_NpadFullKey)
        return 1;
    if (style & HidNpadStyleTag_NpadJoyDual)
        return 2;
    return -1;
}

static void applyRumblePayload(const S2dRumblePayload* rp, u64 style) {
    int set = vibrationSetForStyle(style);
    if (set < 0 || !g_vib_ready[set])
        return;

    HidVibrationValue v = {0};
    v.amp_low = rp->low_amp / 255.0f;
    v.amp_high = rp->high_amp / 255.0f;
    v.freq_low = rp->low_freq ? (float)rp->low_freq : 160.0f;
    v.freq_high = rp->high_freq ? (float)rp->high_freq : 320.0f;

    HidVibrationValue vals[2] = { v, v };
    hidSendVibrationValues(g_vib_handles[set], vals, 2);
}

static void stopAllVibration(void) {
    HidVibrationValue stop = {0};
    stop.freq_low = 160.0f;
    stop.freq_high = 320.0f;
    for (int i = 0; i < 3; i++) {
        if (!g_vib_ready[i])
            continue;
        HidVibrationValue vals[2] = { stop, stop };
        hidSendVibrationValues(g_vib_handles[i], vals, 2);
    }
}

static void captureMotion(const PadState* pad, S2dInputPayload* out) {
    u64 style = padGetStyleSet(pad);
    HidSixAxisSensorState st;
    memset(&st, 0, sizeof(st));
    bool have = false;

    if (style & HidNpadStyleTag_NpadHandheld) {
        have = g_six_started[0] && hidGetSixAxisSensorStates(g_six_handles[0], &st, 1) > 0;
    } else if (style & HidNpadStyleTag_NpadFullKey) {
        have = g_six_started[1] && hidGetSixAxisSensorStates(g_six_handles[1], &st, 1) > 0;
    } else if (style & HidNpadStyleTag_NpadJoyDual) {
        u64 attrib = padGetAttributes(pad);
        if ((attrib & HidNpadAttribute_IsLeftConnected) && g_six_started[2])
            have = hidGetSixAxisSensorStates(g_six_handles[2], &st, 1) > 0;
        else if ((attrib & HidNpadAttribute_IsRightConnected) && g_six_started[3])
            have = hidGetSixAxisSensorStates(g_six_handles[3], &st, 1) > 0;
    }

    if (!have)
        return;

    out->gyro_x = clampToI16(st.angular_velocity.x * S2D_GYRO_SCALE);
    out->gyro_y = clampToI16(st.angular_velocity.y * S2D_GYRO_SCALE);
    out->gyro_z = clampToI16(st.angular_velocity.z * S2D_GYRO_SCALE);
    out->accel_x = clampToI16(st.acceleration.x * S2D_ACCEL_SCALE);
    out->accel_y = clampToI16(st.acceleration.y * S2D_ACCEL_SCALE);
    out->accel_z = clampToI16(st.acceleration.z * S2D_ACCEL_SCALE);
}

static void captureMouseMode(u64 pad_buttons, S2dInputPayload* out) {
    s2dNmouseInit();
    if (g_nmouse_state != 1)
        return;

    HidNmouseHandle handles[S2D_NMOUSE_MAX];
    s32 n = 0;
    if (R_FAILED(hidGetAllNmouseHandles(handles, S2D_NMOUSE_MAX, &n)) || n < 0)
        n = 0;
    if (n > S2D_NMOUSE_MAX)
        n = S2D_NMOUSE_MAX;

    // Carry each known handle's sampling cursor over; new handles start
    // with a baseline (their first reading sets it, no motion jump).
    NmouseTracker next[S2D_NMOUSE_MAX];
    memset(next, 0, sizeof next);
    for (s32 i = 0; i < n; i++) {
        int k;
        for (k = 0; k < g_nmouse_count; k++)
            if (g_nmouse[k].handle == handles[i].handle)
                break;
        if (k < g_nmouse_count) {
            next[i] = g_nmouse[k];
        } else {
            next[i].handle = handles[i].handle;
        }
    }
    memcpy(g_nmouse, next, sizeof g_nmouse);
    g_nmouse_count = (int)n;

    bool tracked = false;
    s32 dx = 0, dy = 0, wheel = 0;
    u32 raw_buttons = 0;
    for (int i = 0; i < g_nmouse_count; i++) {
        HidNmouseHandle h = { g_nmouse[i].handle };
        HidNmouseStateWithDelta st[16];
        size_t total = 0;
        if (R_FAILED(hidGetNmouseStatesWithDelta(h, st, 16, &total)) || total == 0)
            continue;
        if (total > 16)
            total = 16;
        // flags bit 1 is clear in samples where the sensor did not track.
        if (st[0].flags & 2u)
            tracked = true;
        if (g_nmouse[i].valid) {
            for (size_t k = 0; k < total; k++) {  // newest first
                if (st[k].sampling_number <= g_nmouse[i].last_sampling)
                    break;
                dx += st[k].delta_x;
                dy += st[k].delta_y;
                wheel += st[k].wheel_delta_y;
            }
        }
        raw_buttons |= st[0].buttons;
        g_nmouse[i].last_sampling = st[0].sampling_number;
        g_nmouse[i].valid = true;
    }

    // If the service-side button remap could not be applied, ignore the
    // service buttons entirely: the default maps both L/ZL and R/ZR to
    // left click, which would make ZL/ZR press the wrong button.
    if (!g_nmouse_btn_cfg)
        raw_buttons = 0;

    uint8_t buttons = 0;
    if (raw_buttons & HidMouseButton_Left)   buttons |= S2D_MBTN_LEFT;
    if (raw_buttons & HidMouseButton_Right)  buttons |= S2D_MBTN_RIGHT;
    if (raw_buttons & HidMouseButton_Middle) buttons |= S2D_MBTN_MIDDLE;

    bool activity = tracked || buttons != 0 || dx != 0 || dy != 0 || wheel != 0;
    u64 now = armGetSystemTick();
    if (activity)
        g_nmouse_last_active_tick = now;
    bool engaged = tracked ||
        (g_nmouse_last_active_tick != 0 &&
         armTicksToNs(now - g_nmouse_last_active_tick) <= S2D_MOUSE_HOLD_NS);

    // Same mapping straight from the npad buttons, so the clicks keep
    // working even if the service-side config did not apply.
    if (engaged) {
        if (pad_buttons & (HidNpadButton_L | HidNpadButton_R))
            buttons |= S2D_MBTN_LEFT;
        if (pad_buttons & (HidNpadButton_ZL | HidNpadButton_ZR))
            buttons |= S2D_MBTN_RIGHT;
    }

    g_nmouse_diag_tracked = tracked;
    g_nmouse_diag_dx = clampS32(dx, -S2D_MOUSE_MAX_DELTA, S2D_MOUSE_MAX_DELTA);
    g_nmouse_diag_dy = clampS32(dy, -S2D_MOUSE_MAX_DELTA, S2D_MOUSE_MAX_DELTA);
    g_nmouse_diag_buttons = buttons;

    if (!engaged)
        return;

    out->mouse_dx = g_nmouse_diag_dx;
    out->mouse_dy = g_nmouse_diag_dy;
    out->mouse_wheel = clampS32(wheel, -S2D_MOUSE_MAX_WHEEL, S2D_MOUSE_MAX_WHEEL);
    out->mouse_buttons = buttons;
    out->mouse_flags = S2D_MOUSEF_ACTIVE;
}

static void captureInputPayload(const PadState* pad, S2dInputPayload* out) {
    memset(out, 0, sizeof(*out));

    u64 b = padGetButtons(pad);
    uint32_t buttons = 0;
    if (b & HidNpadButton_A)       buttons |= S2D_BTN_A;
    if (b & HidNpadButton_B)       buttons |= S2D_BTN_B;
    if (b & HidNpadButton_X)       buttons |= S2D_BTN_X;
    if (b & HidNpadButton_Y)       buttons |= S2D_BTN_Y;
    if (b & HidNpadButton_StickL)  buttons |= S2D_BTN_L3;
    if (b & HidNpadButton_StickR)  buttons |= S2D_BTN_R3;
    if (b & HidNpadButton_L)       buttons |= S2D_BTN_L;
    if (b & HidNpadButton_R)       buttons |= S2D_BTN_R;
    if (b & HidNpadButton_ZL)      buttons |= S2D_BTN_ZL;
    if (b & HidNpadButton_ZR)      buttons |= S2D_BTN_ZR;
    if (b & HidNpadButton_Plus)    buttons |= S2D_BTN_PLUS;
    if (b & HidNpadButton_Minus)   buttons |= S2D_BTN_MINUS;
    if (b & HidNpadButton_Up)      buttons |= S2D_BTN_UP;
    if (b & HidNpadButton_Down)    buttons |= S2D_BTN_DOWN;
    if (b & HidNpadButton_Left)    buttons |= S2D_BTN_LEFT;
    if (b & HidNpadButton_Right)   buttons |= S2D_BTN_RIGHT;
    out->buttons = buttons;

    HidAnalogStickState ls = padGetStickPos(pad, 0);
    HidAnalogStickState rs = padGetStickPos(pad, 1);
    out->lx = applyStickDeadzone(ls.x);
    out->ly = applyStickDeadzone(ls.y);
    out->rx = applyStickDeadzone(rs.x);
    out->ry = applyStickDeadzone(rs.y);

    out->lt = (b & HidNpadButton_ZL) ? 255 : 0;
    out->rt = (b & HidNpadButton_ZR) ? 255 : 0;

    out->touch_native_w = S2D_TOUCH_NATIVE_W;
    out->touch_native_h = S2D_TOUCH_NATIVE_H;

    captureMotion(pad, out);
    captureMouseMode(b, out);

    HidTouchScreenState ts;
    memset(&ts, 0, sizeof(ts));
    if (hidGetTouchScreenStates(&ts, 1) > 0 && ts.count > 0) {
        u32 count = (u32)ts.count;
        if (count > S2D_INPUT_MAX_TOUCHES)
            count = S2D_INPUT_MAX_TOUCHES;
        out->touch_count = (uint8_t)count;
        for (u32 i = 0; i < count; i++) {
            u32 x = ts.touches[i].x;
            u32 y = ts.touches[i].y;
            out->touches[i].x = (uint16_t)(x > 65535u ? 65535u : x);
            out->touches[i].y = (uint16_t)(y > 65535u ? 65535u : y);
            out->touches[i].id = (uint16_t)(ts.touches[i].finger_id & 0xFFFFu);
        }
    }
}

static const char* formatName(uint16_t fmt) {
    switch (fmt) {
        case S2D_FMT_H264:       return "H264-HW";
        case S2D_FMT_NV12_RAW:   return "NV12";
        case S2D_FMT_RGB565_RAW: return "RGB565";
        default:                 return "?";
    }
}

int main(int argc, char* argv[]) {
    (void)argc;
    (void)argv;

    // Poll every controller id (No1..No8 + Handheld): detached Joy-Cons do
    // not land on HidNpadIdType_No1, so single-player polling misses them.
    padConfigureInput(8, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeAny(&pad);
    hidInitializeTouchScreen();
    hidInitializeMouse();
    initMotionAndVibration();

    if (!gfxInit())
        return 1;

    if (!transportStart()) {
        gfxExit();
        return 1;
    }

    char kaihen_line[96];
    {
        Service ro, hen;
        HenStatus hs;
        if (R_SUCCEEDED(kaihenGetRoSession(&ro)) &&
            R_SUCCEEDED(kaihenOpenHomebrewSession(&ro, &hen))) {
            if (R_SUCCEEDED(henGetStatus(&hen, &hs))) {
                snprintf(kaihen_line, sizeof(kaihen_line),
                         "kaiHEN: active (proto v%u, pid %llu)",
                         (unsigned)hs.protocol_version,
                         (unsigned long long)hs.process_id);
            } else {
                snprintf(kaihen_line, sizeof(kaihen_line), "kaiHEN: session open");
            }
            serviceClose(&hen);
        } else {
            snprintf(kaihen_line, sizeof(kaihen_line), "kaiHEN: direct NRO mode");
        }
    }

    bool show_hud = true;
    bool wait_release = false;
    bool prev_connected = false;
    bool playback_active = false;
    uint32_t render_frames = 0;
    uint32_t render_fps = 0;
    uint32_t recv_fps = 0;
    uint32_t last_recv_count = 0;
    u64 fps_tick = armGetSystemTick();
    u64 last_idle_draw = 0;
    u64 next_present_tick = 0;
    u64 last_input_tick = 0;
    u64 last_rumble_tick = 0;
    bool vib_active = false;
    const u64 tick_freq = armGetSystemTickFreq();
    const u64 frame_period = tick_freq / 120ULL;
    const u64 spin_margin_ticks = tick_freq * 3ULL / 2000ULL;  

    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 held = padGetButtons(&pad);
        u64 down = padGetButtonsDown(&pad);

        if (wait_release) {
            if (held == 0)
                wait_release = false;
            down = 0;
        }

        TransportStatus st;
        transportGetStatus(&st);

        if (st.connected && !playback_active) {
            appletSetMediaPlaybackState(true);
            playback_active = true;
        } else if (!st.connected && playback_active) {
            appletSetMediaPlaybackState(false);
            playback_active = false;
        }

        if (!prev_connected && st.connected) {
            render_frames = 0;
            render_fps = 0;
            recv_fps = 0;
            last_recv_count = st.frames_received;
            fps_tick = armGetSystemTick();
            next_present_tick = 0;
            last_input_tick = 0;
            last_rumble_tick = 0;
            vib_active = false;
        } else if (prev_connected && !st.connected) {
            stopAllVibration();
            vib_active = false;
            last_idle_draw = 0;
            next_present_tick = 0;
            last_input_tick = 0;
            render_frames = 0;
            render_fps = 0;
            recv_fps = 0;
            last_recv_count = 0;
        }
        prev_connected = st.connected;

        if (st.connected) {
            {
                S2dRumblePayload rp;
                if (transportGetRumble(&rp)) {
                    applyRumblePayload(&rp, padGetStyleSet(&pad));
                    last_rumble_tick = armGetSystemTick();
                    vib_active = (rp.low_amp != 0) || (rp.high_amp != 0);
                } else if (vib_active &&
                           armTicksToNs(armGetSystemTick() - last_rumble_tick) > 800000000ULL) {
                    // Host stopped sending feedback (or the link dropped):
                    // do not leave the controllers rumbling forever.
                    stopAllVibration();
                    vib_active = false;
                }
            }

            u64 now = armGetSystemTick();
            u64 elapsed_ns = armTicksToNs(now - fps_tick);
            if (elapsed_ns >= 1000000000ULL) {
                double sec = (double)elapsed_ns / 1000000000.0;
                uint32_t recv_delta = st.frames_received - last_recv_count;
                last_recv_count = st.frames_received;
                recv_fps = (uint32_t)((double)recv_delta / sec + 0.5);
                render_fps = (uint32_t)((double)render_frames / sec + 0.5);
                render_frames = 0;
                fps_tick = now;
            }
            if (isDisconnectCombo(held)) {
                transportDisconnectSession();
                wait_release = true;
                continue;
            }
            if (down & HidNpadButton_Minus) {
                show_hud = !show_hud;
            }

            {
                u64 in_now = armGetSystemTick();
                if (last_input_tick == 0 ||
                    armTicksToNs(in_now - last_input_tick) >= 8000000ULL) {
                    S2dInputPayload inp;
                    captureInputPayload(&pad, &inp);
                    transportSendInput(&inp);
                    last_input_tick = in_now;
                }
            }

            if (next_present_tick != 0) {
                u64 now = armGetSystemTick();
                if (now > next_present_tick + frame_period * 2ULL)
                    next_present_tick = now;
                for (;;) {
                    now = armGetSystemTick();
                    if (now >= next_present_tick)
                        break;
                    u64 remain = next_present_tick - now;
                    if (remain > spin_margin_ticks)
                        svcSleepThread(armTicksToNs(remain - spin_margin_ticks));
                }
            }

            TransportFrame frame;
            if (transportAcquireLatestFrame(&frame)) {
                render_frames++;

                char hud[160];
                snprintf(hud, sizeof(hud), "%s %ux%u %s recv %u disp %u",
                         (st.active_kind == TRANSPORT_USB) ? "USB" : "TCP",
                         (unsigned)frame.width, (unsigned)frame.height,
                         formatName(frame.format),
                         (unsigned)recv_fps, (unsigned)render_fps);

                gfxDrawVideoFrameDeferred(frame.format, frame.width, frame.height,
                                          frame.plane0, frame.pitch0,
                                          frame.plane1, frame.pitch1,
                                          frame.limited_range,
                                          show_hud, hud);
                transportReleaseFrame();
                gfxPresent();
                u64 now = armGetSystemTick();
                if (next_present_tick == 0)
                    next_present_tick = now;
                next_present_tick += frame_period;
                if (now > next_present_tick + frame_period * 2ULL)
                    next_present_tick = now + frame_period;
            }
        } else {
            if (!wait_release && (down & HidNpadButton_Plus)) {
                break;
            }

            u64 now = armGetSystemTick();
            if (last_idle_draw == 0 || armTicksToNs(now - last_idle_draw) >= 150000000ULL) {
                last_idle_draw = now;

                char line_usb[112];
                if (st.usb_available) {
                    snprintf(line_usb, sizeof(line_usb),
                             "USB: usb:ds ready (%s, %s, %04X:%04X)",
                             st.usb_configured ? "PC configured" : "waiting for USB host",
                             st.usb_fail_step[0] ? st.usb_fail_step : "usb:ds",
                             (unsigned)S2D_USB_VID, (unsigned)S2D_USB_PID);
                } else {
                    snprintf(line_usb, sizeof(line_usb),
                             "USB: failed at [%s] rc=0x%x (mod %u desc %u)",
                             st.usb_fail_step,
                             (unsigned)st.usb_init_rc,
                             (unsigned)R_MODULE(st.usb_init_rc),
                             (unsigned)R_DESCRIPTION(st.usb_init_rc));
                }

                char line_tcp[112];
                if (st.net_available) {
                    snprintf(line_tcp, sizeof(line_tcp),
                             "TCP: listening on %s:%u (UDP discovery active)",
                             st.ip_str, (unsigned)S2D_TCP_PORT);
                } else {
                    snprintf(line_tcp, sizeof(line_tcp),
                             "TCP: unavailable (0x%x)",
                             (unsigned)st.net_init_rc);
                }

                char line_dec[112];
                if (st.h264_hw_supported) {
                    snprintf(line_dec, sizeof(line_dec),
                             "HW VideoDecoder: H.264 NVDEC ready (up to 1080p120)");
                } else {
                    snprintf(line_dec, sizeof(line_dec),
                             "HW VideoDecoder: unavailable (0x%x) - using Tile-NV12+LZ4",
                             (unsigned)st.h264_probe_rc);
                }

                char line_aud[112];
                if (st.audio_available) {
                    snprintf(line_aud, sizeof(line_aud),
                             "Audio: audout ready (48 kHz stereo PCM%s)",
                             st.audio_streaming ? ", playing" : "");
                } else {
                    snprintf(line_aud, sizeof(line_aud),
                             "Audio: unavailable (0x%x)",
                             (unsigned)st.audio_init_rc);
                }

                // Live controller diagnostics: npad style/attributes and the
                // Joy-Con 2 mouse (Nmouse). style: 0x2 handheld, 0x4 dual,
                // 0x8 left, 0x10 right; zero means no controller is reported.
                char line_pad[112];
                {
                    S2dInputPayload scratch;
                    memset(&scratch, 0, sizeof(scratch));
                    captureMouseMode(padGetButtons(&pad), &scratch);
                    u32 style = padGetStyleSet(&pad);
                    u32 attr = padGetAttributes(&pad);
                    snprintf(line_pad, sizeof(line_pad),
                             "Pad: style=0x%x attr=0x%x | nmouse:%s n=%d%s d=(%d,%d) b=0x%x",
                             (unsigned)style, (unsigned)attr,
                             g_nmouse_state == 1 ? "on" : g_nmouse_state == -1 ? "FAILED" : "off",
                             g_nmouse_count,
                             g_nmouse_diag_tracked ? " tracked" : "",
                             (int)g_nmouse_diag_dx, (int)g_nmouse_diag_dy,
                             (unsigned)g_nmouse_diag_buttons);
                }

                const char* lines[] = {
                    "Switch 2 Display v" S2D_APP_VERSION,
                    kaihen_line,
                    "",
                    line_usb,
                    line_tcp,
                    line_pad,
                    line_dec,
                    line_aud,
                    "",
                    "Waiting for Windows/Linux host companion to connect...",
                    "",
                    "Hotkey (streaming): Plus + Minus or L + R + ZL + ZR to disconnect",
                    "Hotkey (streaming): Minus to toggle corner stats HUD",
                    "Exit (idle):        Plus to return cleanly to ounce-hbmenu",
                };
                gfxDrawStatusScreen(lines, (int)(sizeof(lines) / sizeof(lines[0])));
            }

            svcSleepThread(16000000ULL);
        }
    }

    if (playback_active)
        appletSetMediaPlaybackState(false);

    stopAllVibration();
    exitMotionAndVibration();
    transportStop();
    if (g_nmouse_state == 1)
        hidFinalizeNmouse();
    gfxExit();
    return 0;
}
