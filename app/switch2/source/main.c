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

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);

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
        } else if (prev_connected && !st.connected) {
            last_idle_draw = 0;
            next_present_tick = 0;
            render_frames = 0;
            render_fps = 0;
            recv_fps = 0;
            last_recv_count = 0;
        }
        prev_connected = st.connected;

        if (st.connected) {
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
                             "USB: usb:ds Switch2 ready (%s, %04X:%04X)",
                             st.usb_configured ? "PC configured" : "waiting for USB host",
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

                const char* lines[] = {
                    "Switch 2 Display v" S2D_APP_VERSION,
                    kaihen_line,
                    "",
                    line_usb,
                    line_tcp,
                    line_dec,
                    line_aud,
                    "",
                    "Waiting for Windows host companion to connect...",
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

    transportStop();
    gfxExit();
    return 0;
}
