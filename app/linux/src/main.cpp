#include "capture.hpp"
#include "transport.hpp"
#include "h264_enc.hpp"
#include "audio_capture.hpp"
#include "display.hpp"
#include "input.hpp"
#include "logger.hpp"
#include "protocol.h"
#include "lz4_tiny.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static std::atomic<bool> g_stop{ false };
static std::atomic<int> g_target_fps{ 120 };
static std::atomic<bool> g_audio_enabled{ true };
static std::atomic<uint16_t> g_stream_w{ 0 };
static std::atomic<uint16_t> g_stream_h{ 0 };

static void onSignal(int) {
    g_stop.store(true, std::memory_order_relaxed);
}

using Clock = std::chrono::steady_clock;

static Clock::duration periodForFps(int fps) {
    if (fps < 1)
        fps = 1;
    return std::chrono::nanoseconds(1000000000LL / (long long)fps);
}

static void sleepInterruptible(Clock::duration dur) {
    auto deadline = Clock::now() + dur;
    while (!g_stop.load()) {
        auto now = Clock::now();
        if (now >= deadline)
            return;
        auto remain = deadline - now;
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(remain);
        if (ms.count() > 2)
            std::this_thread::sleep_for(std::chrono::milliseconds(
                std::min<long long>(ms.count() - 1, 5)));
        else
            std::this_thread::yield();
    }
}

enum class StreamCodec {
    H264,
    TileNv12,
    Nv12,
    Rgb565,
};

static uint64_t hashTileNv12(const uint8_t* y_ptr, int w, const uint8_t* uv_ptr,
                             int tx, int ty, int cw, int ch) {
    uint64_t h = 14695981039346656037ull;
    for (int r = 0; r < ch; r++) {
        const uint8_t* row = y_ptr + (size_t)(ty + r) * w + tx;
        int chunks = cw / 8;
        for (int c = 0; c < chunks; c++) {
            uint64_t v = 0;
            std::memcpy(&v, row + (size_t)c * 8u, sizeof(v));
            h ^= v;
            h *= 1099511628211ull;
        }
    }
    int ch2 = ch >> 1;
    int ty2 = ty >> 1;
    for (int r = 0; r < ch2; r++) {
        const uint8_t* row = uv_ptr + (size_t)(ty2 + r) * w + tx;
        int chunks = cw / 8;
        for (int c = 0; c < chunks; c++) {
            uint64_t v = 0;
            std::memcpy(&v, row + (size_t)c * 8u, sizeof(v));
            h ^= v;
            h *= 1099511628211ull;
        }
    }
    return h;
}

static size_t buildTilePacket(const uint8_t* nv12, uint16_t w, uint16_t h,
                              std::vector<uint64_t>& prev_hashes, bool force_all,
                              std::vector<uint8_t>& staging,
                              std::vector<uint8_t>& comp_out,
                              std::vector<uint32_t>& lz4_hash) {
    uint16_t cols = (w + S2D_TILE_SIZE - 1) / S2D_TILE_SIZE;
    uint16_t rows = (h + S2D_TILE_SIZE - 1) / S2D_TILE_SIZE;
    size_t total_tiles = (size_t)cols * (size_t)rows;
    if (prev_hashes.size() != total_tiles) {
        prev_hashes.assign(total_tiles, 0);
        force_all = true;
    }

    const uint8_t* y_src = nv12;
    const uint8_t* uv_src = nv12 + (size_t)w * (size_t)h;

    const size_t tile_stride = 2u + (size_t)S2D_TILE_SIZE * (size_t)S2D_TILE_SIZE * 3u / 2u;
    staging.resize(sizeof(S2dTileHeader) + total_tiles * tile_stride);
    uint8_t* out = staging.data() + sizeof(S2dTileHeader);
    uint16_t dirty_count = 0;

    for (uint16_t ty_idx = 0; ty_idx < rows; ty_idx++) {
        for (uint16_t tx_idx = 0; tx_idx < cols; tx_idx++) {
            uint16_t tidx = (uint16_t)(ty_idx * cols + tx_idx);
            int tx = tx_idx * S2D_TILE_SIZE;
            int ty = ty_idx * S2D_TILE_SIZE;
            int cw = std::min<int>(S2D_TILE_SIZE, w - tx);
            int ch = std::min<int>(S2D_TILE_SIZE, h - ty);

            uint64_t hv = hashTileNv12(y_src, w, uv_src, tx, ty, cw, ch);
            if (!force_all && hv == prev_hashes[tidx])
                continue;
            prev_hashes[tidx] = hv;

            std::memcpy(out, &tidx, 2);
            out += 2;
            for (int r = 0; r < ch; r++) {
                std::memcpy(out + (size_t)r * S2D_TILE_SIZE,
                            y_src + (size_t)(ty + r) * w + tx, cw);
            }
            out += (size_t)S2D_TILE_SIZE * (size_t)S2D_TILE_SIZE;
            int ch2 = ch >> 1;
            int ty2 = ty >> 1;
            for (int r = 0; r < ch2; r++) {
                std::memcpy(out + (size_t)r * S2D_TILE_SIZE,
                            uv_src + (size_t)(ty2 + r) * w + tx, cw);
            }
            out += (size_t)S2D_TILE_SIZE * (size_t)S2D_TILE_SIZE / 2u;
            dirty_count++;
        }
    }

    if (dirty_count == 0)
        return 0;

    S2dTileHeader th = { (uint16_t)S2D_TILE_SIZE, dirty_count, cols, rows };
    std::memcpy(staging.data(), &th, sizeof(th));

    size_t raw_bytes = sizeof(S2dTileHeader) + (size_t)dirty_count * tile_stride;
    comp_out.resize(raw_bytes + raw_bytes / 16u + 64u);
    return lz4t_compress(staging.data(), raw_bytes, comp_out.data(), comp_out.size(),
                         lz4_hash.data());
}

static void printUsage(const char* exe) {
    std::printf(
        "Switch 2 Display v" S2D_APP_VERSION " - Linux Host Companion\n"
        "Usage: %s [options]\n\n"
        "Options:\n"
        "  --list                       List monitors, USB devices and audio devices, then exit\n"
        "  --monitor <index>            Monitor index to capture (default: VKMS virtual display / first secondary)\n"
        "  --mode <auto|usb|tcp>        Transport mode (default: auto)\n"
        "  --host <ip>                  Switch 2 IP address for TCP fallback (auto-discovers if omitted)\n"
        "  --port <port>                TCP/UDP port (default: %u)\n"
        "  --format <h264|tile|nv12|rgb565>\n"
        "                               Video format (default: h264 with auto fallback to tile)\n"
        "  --bitrate <mbps>             H.264 target bitrate in Mbps (default: 20)\n"
        "  --raw                        Disable LZ4 compression for nv12/rgb565\n"
        "  --width <w> --height <h>     Target stream dimensions (even, <= %u x %u)\n"
        "  --720p                       Shortcut for --width 1280 --height 720\n"
        "  --fps <n>                    Target capture/send FPS (default: 120)\n"
        "  --drm, --gdi                 Force KMS/DRM capture instead of PipeWire/portal\n"
        "  --audio-device <name>        Loopback output device (substring match on description/name, default sink if omitted)\n"
        "  --no-audio                   Disable audio loopback streaming\n"
        "  --no-input                   Disable Switch 2 touch/controller/mouse passthrough\n"
        "  --pad <ds4|x360>             Virtual gamepad type (default: ds4, with gyro; x360 for XInput-only games)\n"
        "  --mouse-sensitivity <scale>  Joy-Con 2 mouse sensitivity multiplier (default: 0.5)\n"
        "  --help                       Show this help\n",
        exe, (unsigned)S2D_TCP_PORT, (unsigned)S2D_MAX_WIDTH, (unsigned)S2D_MAX_HEIGHT);
}

static void computeTargetDims(int mon_w, int mon_h, uint16_t req_w, uint16_t req_h,
                              uint16_t& out_w, uint16_t& out_h) {
    if (req_w > 0 && req_h > 0) {
        out_w = req_w;
        out_h = req_h;
    } else if (mon_w <= (int)S2D_MAX_WIDTH && mon_h <= (int)S2D_MAX_HEIGHT) {
        out_w = (uint16_t)mon_w;
        out_h = (uint16_t)mon_h;
    } else {
        double sx = (double)S2D_MAX_WIDTH / (double)mon_w;
        double sy = (double)S2D_MAX_HEIGHT / (double)mon_h;
        double s = (sx < sy) ? sx : sy;
        out_w = (uint16_t)(mon_w * s);
        out_h = (uint16_t)(mon_h * s);
    }
    out_w &= ~1u;
    out_h &= ~1u;
    if (out_w < 2) out_w = 2;
    if (out_h < 2) out_h = 2;
    if (out_w > S2D_MAX_WIDTH) out_w = S2D_MAX_WIDTH;
    if (out_h > S2D_MAX_HEIGHT) out_h = S2D_MAX_HEIGHT;
}

struct RawMailbox {
    std::mutex mtx;
    std::condition_variable cv;
    bool has_new = false;
    bool closed = false;
    bool repeat = false;
    int w = 0;
    int h = 0;
    std::vector<uint8_t> buf;
};

struct SendMailbox {
    std::mutex mtx;
    std::condition_variable cv;
    bool has_new = false;
    bool closed = false;
    uint16_t fmt = S2D_FMT_NONE;
    uint16_t w = 0;
    uint16_t h = 0;
    uint32_t seq = 0;
    std::vector<uint8_t> data;
};

struct PendingCfg {
    std::mutex mtx;
    bool has = false;
    std::vector<uint8_t> data;
};

struct AudioQueue {
    std::mutex mtx;
    std::deque<std::vector<uint8_t>> items;
};

static void printMonitors(const std::vector<MonitorInfo>& monitors) {
    std::printf("Detected %zu display(s):\n", monitors.size());
    for (const auto& m : monitors) {
        std::printf("  [%d] %s  %dx%d at (%d,%d)%s%s\n",
                    m.index, m.name.c_str(), m.width, m.height,
                    m.x, m.y,
                    m.is_primary ? " [PRIMARY]" : " [EXTENDED]",
                    m.is_virtual ? " [VIRTUAL]" : "");
    }
}

int main(int argc, char** argv) {
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::signal(SIGHUP, onSignal);
    std::signal(SIGPIPE, SIG_IGN);

    bool list_only = false;
    int monitor_idx = -1;
    TransportMode mode = TransportMode::Auto;
    std::string tcp_host;
    uint16_t port = S2D_TCP_PORT;
    StreamCodec codec = StreamCodec::H264;
    bool codec_explicit = false;
    uint32_t bitrate_mbps = 20;
    float mouse_sensitivity = 0.5f;
    bool use_lz4 = true;
    uint16_t req_w = 0, req_h = 0;
    int max_fps = 120;
    bool force_drm = false;
    std::string audio_device;
    bool audio_enabled = true;
    bool input_enabled = true;
    PadKind pad_kind = PadKind::DualShock4;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            printUsage(argv[0]);
            return 0;
        } else if (a == "--list") {
            list_only = true;
        } else if (a == "--monitor" && i + 1 < argc) {
            monitor_idx = std::atoi(argv[++i]);
        } else if (a == "--mode" && i + 1 < argc) {
            std::string m = argv[++i];
            if (m == "usb") mode = TransportMode::UsbOnly;
            else if (m == "tcp") mode = TransportMode::TcpOnly;
            else mode = TransportMode::Auto;
        } else if (a == "--host" && i + 1 < argc) {
            tcp_host = argv[++i];
        } else if (a == "--port" && i + 1 < argc) {
            port = (uint16_t)std::atoi(argv[++i]);
        } else if (a == "--format" && i + 1 < argc) {
            std::string f = argv[++i];
            codec_explicit = true;
            if (f == "h264") codec = StreamCodec::H264;
            else if (f == "tile") codec = StreamCodec::TileNv12;
            else if (f == "rgb565") codec = StreamCodec::Rgb565;
            else codec = StreamCodec::Nv12;
        } else if (a == "--bitrate" && i + 1 < argc) {
            bitrate_mbps = (uint32_t)std::max(1, std::atoi(argv[++i]));
        } else if (a == "--raw") {
            use_lz4 = false;
        } else if (a == "--width" && i + 1 < argc) {
            req_w = (uint16_t)std::atoi(argv[++i]);
        } else if (a == "--height" && i + 1 < argc) {
            req_h = (uint16_t)std::atoi(argv[++i]);
        } else if (a == "--720p") {
            req_w = 1280;
            req_h = 720;
        } else if (a == "--fps" && i + 1 < argc) {
            max_fps = std::max(1, std::atoi(argv[++i]));
        } else if (a == "--drm" || a == "--gdi") {
            force_drm = true;
        } else if (a == "--audio-device" && i + 1 < argc) {
            audio_device = argv[++i];
        } else if (a == "--no-audio") {
            audio_enabled = false;
        } else if (a == "--no-input") {
            input_enabled = false;
        } else if (a == "--pad" && i + 1 < argc) {
            std::string p = argv[++i];
            if (p == "x360") pad_kind = PadKind::Xbox360;
            else if (p == "ds4") pad_kind = PadKind::DualShock4;
            else std::printf("[input] Unknown --pad value '%s' (use ds4 or x360), using ds4.\n", p.c_str());
        } else if (a == "--mouse-sensitivity" && i + 1 < argc) {
            float v = (float)std::atof(argv[++i]);
            if (v >= 0.05f && v <= 4.0f)
                mouse_sensitivity = v;
            else
                std::printf("[input] --mouse-sensitivity must be between 0.05 and 4.0; using %.2f.\n",
                            (double)mouse_sensitivity);
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", a.c_str());
            return 1;
        }
    }
    g_audio_enabled.store(audio_enabled);
    g_target_fps.store(max_fps);

    bool display_cleanup_armed = false;
    struct DisplayCleanupScope {
        bool* armed;
        ~DisplayCleanupScope() {
            if (armed && *armed) {
                *armed = false;
                cleanupVirtualDisplay();
            }
        }
    } display_cleanup_scope{ &display_cleanup_armed };

    if (!list_only) {
        ensureVirtualDisplay();
        display_cleanup_armed = true;
        // Let the DRM device/connector settle before enumerating.
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }

    auto monitors = ScreenCapture::enumerateMonitors();

    if (list_only) {
        printMonitors(monitors);
        HostTransport::printUsbDevices(S2D_USB_VID, S2D_USB_PID);
        std::printf("Audio output devices (PulseAudio/PipeWire loopback candidates):\n");
        auto devs = AudioCapture::listRenderDevices();
        if (devs.empty())
            std::printf("  (none found)\n");
        for (const auto& d : devs)
            std::printf("  %s\n", d.c_str());
        return 0;
    }

    printMonitors(monitors);
    if (monitors.empty()) {
        std::fprintf(stderr, "No attached displays found.\n");
        return 1;
    }

    if (monitor_idx < 0) {
        int virt_idx = -1;
        for (size_t i = 0; i < monitors.size(); i++) {
            if (!monitors[i].is_primary && monitors[i].is_virtual) {
                virt_idx = (int)i;
                break;
            }
        }
        monitor_idx = (virt_idx >= 0) ? virt_idx
                                     : ScreenCapture::findDefaultSecondaryMonitor(monitors);
    }
    if (monitor_idx < 0 || monitor_idx >= (int)monitors.size()) {
        std::fprintf(stderr, "Invalid monitor index %d.\n", monitor_idx);
        return 1;
    }

    // The VKMS default output boots at 1024x768; switch it to the target
    // resolution (1080p by default, or the requested --width/--height/--720p)
    // through the desktop session when possible.
    {
        const MonitorInfo& vm = monitors[monitor_idx];
        if (vm.is_virtual) {
            const bool explicit_dims = req_w > 0 && req_h > 0;
            uint16_t want_w = explicit_dims ? req_w : (uint16_t)S2D_MAX_WIDTH;
            uint16_t want_h = explicit_dims ? req_h : (uint16_t)S2D_MAX_HEIGHT;
            want_w = (uint16_t)std::min<int>(want_w & ~1u, (int)S2D_MAX_WIDTH);
            want_h = (uint16_t)std::min<int>(want_h & ~1u, (int)S2D_MAX_HEIGHT);
            const std::string vm_name = vm.name;
            if ((vm.width != want_w || vm.height != want_h) &&
                setDisplayMode(vm_name, want_w, want_h)) {
                s2d::log("[display] Configured virtual output %s to %ux%u",
                         vm_name.c_str(), (unsigned)want_w, (unsigned)want_h);
                std::this_thread::sleep_for(std::chrono::milliseconds(600));
                auto updated = ScreenCapture::enumerateMonitors();
                bool found = false;
                int new_idx = -1;
                for (size_t i = 0; i < updated.size(); i++) {
                    if (updated[i].name == vm_name && updated[i].is_virtual) {
                        found = true;
                        new_idx = (int)i;
                        break;
                    }
                }
                if (found) {
                    monitors = std::move(updated);
                    monitor_idx = new_idx;
                    printMonitors(monitors);
                }
            }
        }
    }

    const MonitorInfo& target_mon = monitors[monitor_idx];
    uint16_t stream_w = 0, stream_h = 0;
    computeTargetDims(target_mon.width, target_mon.height, req_w, req_h, stream_w, stream_h);
    g_stream_w.store(stream_w);
    g_stream_h.store(stream_h);

    // Bounding box of all monitors for absolute pointer coordinate mapping.
    int min_x = target_mon.x, min_y = target_mon.y;
    int max_x = target_mon.x + target_mon.width;
    int max_y = target_mon.y + target_mon.height;
    for (const auto& m : monitors) {
        min_x = std::min(min_x, m.x);
        min_y = std::min(min_y, m.y);
        max_x = std::max(max_x, m.x + m.width);
        max_y = std::max(max_y, m.y + m.height);
    }
    DesktopRect target_rect{ target_mon.x, target_mon.y,
                             target_mon.width, target_mon.height };
    DesktopRect desktop_rect{ min_x, min_y, max_x - min_x, max_y - min_y };

    H264Encoder h264;
    bool h264_ready = false;
    if (codec == StreamCodec::H264) {
        if (!h264.init(stream_w, stream_h, (uint32_t)max_fps, bitrate_mbps * 1000000u)) {
            std::printf("[h264] FFmpeg H.264 encoder unavailable; falling back to Tile-NV12+LZ4\n");
            (void)codec_explicit;
            codec = StreamCodec::TileNv12;
        } else {
            h264_ready = true;
            std::printf("[h264] Encoder backend: %s (%s)\n", h264.backendName(),
                        h264.isHardware() ? "hardware" : "software");
        }
    }

    std::string codec_label;
    if (codec == StreamCodec::H264)
        codec_label = std::string("H.264 (FFmpeg ") + h264.backendName() + ")";
    else if (codec == StreamCodec::TileNv12)
        codec_label = "Tile-NV12+LZ4";
    else if (codec == StreamCodec::Rgb565)
        codec_label = use_lz4 ? "RGB565+LZ4" : "RGB565 RAW";
    else
        codec_label = use_lz4 ? "NV12+LZ4" : "NV12 RAW";

    std::printf("Selected monitor [%d] %s (%dx%d) -> %ux%u (%s, max %d fps)\n",
                target_mon.index, target_mon.name.c_str(),
                target_mon.width, target_mon.height,
                (unsigned)stream_w, (unsigned)stream_h,
                codec_label.c_str(), max_fps);

    ScreenCapture cap;
    if (!cap.init(target_mon, force_drm)) {
        std::fprintf(stderr, "Failed to initialize screen capture on monitor %d.\n", monitor_idx);
        return 1;
    }
    std::printf("Capture backend: %s\n", cap.backendName());

    HostTransport transport;
    const std::string mode_str = (mode == TransportMode::UsbOnly) ? "usb" :
                                 (mode == TransportMode::TcpOnly) ? "tcp" : "auto";
    s2d::log("[host] Switch 2 Display v%s connecting (mode=%s, log: %s)",
             S2D_APP_VERSION, mode_str.c_str(), s2d::logFilePath());
    std::printf("Connecting to Switch 2 (mode=%s)...\n", mode_str.c_str());
    std::fflush(stdout);

    int attempt = 0;
    while (!g_stop.load()) {
        ++attempt;
        std::printf("Attempt %d\n", attempt);
        std::fflush(stdout);
        if (transport.connect(mode, tcp_host, port, S2D_USB_VID, S2D_USB_PID))
            break;
        if (attempt % 10 == 0)
            s2d::log("[host] still not connected after %d attempt(s)", attempt);
        sleepInterruptible(std::chrono::milliseconds(3000));
    }

    if (g_stop.load()) {
        cap.shutdown();
        transport.disconnect(false);
        return 0;
    }

    std::printf("Connected via %s! Streaming (Ctrl+C or Switch hotkey to stop)...\n",
                transport.peerDescription().c_str());
    s2d::log("[host] connected via %s after %d attempt(s)",
             transport.peerDescription().c_str(), attempt);

    InputInjector input;
    if (input_enabled) {
        input.setMouseSensitivity(mouse_sensitivity);
        input.init(target_rect, desktop_rect, true, pad_kind);
        const char* pad_desc = (pad_kind == PadKind::Xbox360) ? "Xbox 360"
                                                              : "DualShock 4 (gyro)";
        std::printf("[input] Touch -> absolute pointer on monitor [%d]; controller -> virtual %s (%s); Joy-Con 2 mouse sensor supported\n",
                    target_mon.index, pad_desc,
                    input.gamepadActive() ? "ready" : "uinput unavailable");
        s2d::log("[input] touch/mouse monitor [%d], virtual %s %s",
                 target_mon.index, pad_desc,
                 input.gamepadActive() ? "ready (uinput)" : "UNAVAILABLE (check /dev/uinput permissions)");
        if (input.gamepadActive()) {
            input.setRumbleCallback([&transport](uint8_t large, uint8_t small) {
                S2dRumblePayload rp = {};
                rp.low_amp = large;
                rp.low_freq = 90;
                rp.high_amp = small;
                rp.high_freq = 320;
                transport.sendPacket(S2D_PKT_RUMBLE, S2D_FMT_NONE, 0, 0, 0,
                                     &rp, sizeof(rp));
            });
            std::printf("[input] Rumble feedback -> Switch controllers enabled; Joy-Con 2 mouse mode enabled\n");
        }
        std::fflush(stdout);
    }

    AudioQueue audio_q;
    std::atomic<uint32_t> audio_seq{ 0 };
    auto audio_cb = [&audio_q](const int16_t* samples, size_t frames) {
        std::vector<uint8_t> chunk(frames * 4u);
        std::memcpy(chunk.data(), samples, frames * 4u);
        std::lock_guard<std::mutex> lk(audio_q.mtx);
        if (audio_q.items.size() >= 40)
            audio_q.items.pop_front();
        audio_q.items.push_back(std::move(chunk));
    };
    AudioCapture audio;
    if (g_audio_enabled.load() && audio_enabled) {
        if (!audio.start(audio_device, audio_cb)) {
            std::printf("[audio] Loopback capture unavailable: %s\n", audio.lastError().c_str());
        }
    }

    std::atomic<StreamCodec> active_codec{ codec };
    RawMailbox raw_mb;
    SendMailbox send_mb;
    PendingCfg cfg_mb;

    std::thread cap_thread([&]() {
        std::vector<uint8_t> bgra;
        bool have_frame = false;
        int cur_fps = 0;
        Clock::duration frame_ticks = periodForFps(max_fps);
        Clock::time_point next_tick = Clock::now();

        while (!g_stop.load()) {
            int tfps = std::max(1, g_target_fps.load());
            if (tfps != cur_fps) {
                cur_fps = tfps;
                frame_ticks = periodForFps(cur_fps);
                next_tick = Clock::now();
            }

            auto now = Clock::now();
            if (now < next_tick) {
                auto rem = next_tick - now;
                while (!g_stop.load() && Clock::now() < next_tick) {
                    auto left = next_tick - Clock::now();
                    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(left);
                    if (ms.count() > 2)
                        std::this_thread::sleep_for(std::chrono::milliseconds(
                            std::min<long long>(ms.count() - 1, 2)));
                    else
                        std::this_thread::yield();
                }
                if (g_stop.load())
                    break;
            }

            int fw = 0, fh = 0;
            CaptureStatus cs = cap.grabBgra(bgra, fw, fh, 0);
            if (cs == CaptureStatus::ReinitRequired) {
                cap.init(target_mon, force_drm);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                next_tick = Clock::now();
                continue;
            }
            if (cs == CaptureStatus::FatalError) {
                g_stop.store(true);
                break;
            }
            if (cs == CaptureStatus::Ok && fw > 0 && fh > 0) {
                std::lock_guard<std::mutex> lk(raw_mb.mtx);
                raw_mb.buf.swap(bgra);
                raw_mb.w = fw;
                raw_mb.h = fh;
                raw_mb.repeat = false;
                raw_mb.has_new = true;
                have_frame = true;
                raw_mb.cv.notify_one();
            } else if (have_frame && active_codec.load() == StreamCodec::H264) {
                std::lock_guard<std::mutex> lk(raw_mb.mtx);
                if (!raw_mb.has_new) {
                    raw_mb.repeat = true;
                    raw_mb.has_new = true;
                    raw_mb.cv.notify_one();
                }
            }

            next_tick += frame_ticks;
            auto after = Clock::now();
            if (next_tick < after)
                next_tick = after + frame_ticks;
        }
        std::lock_guard<std::mutex> lk(raw_mb.mtx);
        raw_mb.closed = true;
        raw_mb.cv.notify_all();
    });

    std::thread enc_thread([&]() {
        std::vector<uint8_t> frame;
        int fw = 0, fh = 0;
        std::vector<uint8_t> nv12, rgb565;
        std::vector<uint8_t> h264_au, h264_cfg;
        std::vector<uint8_t> tile_stage, tile_comp;
        std::vector<uint64_t> tile_hashes;
        std::vector<uint8_t> lz4_buf(S2D_MAX_PAYLOAD);
        std::vector<uint32_t> lz4_hash(LZ4T_HASH_SIZE);

        bool h264_cfg_sent = false;
        bool force_tile_full = true;
        uint32_t seq = 0;
        uint64_t frame_idx = 0;
        StreamCodec prev_codec = codec;

        auto publish = [&](uint16_t fmt, const uint8_t* data, size_t len) {
            std::lock_guard<std::mutex> lk(send_mb.mtx);
            send_mb.fmt = fmt;
            send_mb.w = g_stream_w.load();
            send_mb.h = g_stream_h.load();
            send_mb.seq = seq;
            send_mb.data.assign(data, data + len);
            send_mb.has_new = true;
            send_mb.cv.notify_one();
        };

        while (!g_stop.load()) {
            bool rep = false;
            {
                std::unique_lock<std::mutex> lk(raw_mb.mtx);
                raw_mb.cv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
                    return raw_mb.has_new || raw_mb.closed || g_stop.load();
                });
                if (g_stop.load() || raw_mb.closed)
                    break;
                if (!raw_mb.has_new)
                    continue;
                rep = raw_mb.repeat;
                raw_mb.repeat = false;
                if (!rep) {
                    frame.swap(raw_mb.buf);
                    fw = raw_mb.w;
                    fh = raw_mb.h;
                }
                raw_mb.has_new = false;
            }
            // Portal/PipeWire only delivers frames on damage, so static
            // screens produce repeats. Do not force a keyframe for repeats:
            // re-encoding an identical frame as IDR at 120 Hz starves each
            // keyframe of bitrate and makes static content look blocky.
            if (fw <= 0 || fh <= 0 || frame.size() < (size_t)fw * (size_t)fh * 4u)
                continue;

            uint16_t sw = g_stream_w.load();
            uint16_t sh = g_stream_h.load();
            if (sw < 2 || sh < 2)
                continue;

            StreamCodec cur = active_codec.load();
            if (cur != prev_codec) {
                if (cur == StreamCodec::TileNv12)
                    force_tile_full = true;
                prev_codec = cur;
            }

            if (cur == StreamCodec::H264) {
                if (!h264_ready)
                    continue;
                nv12.resize((size_t)sw * sh * 3u / 2u);
                bgraToNv12(frame.data(), fw, fh, fw * 4, nv12.data(), sw, sh, true);
                if (!h264.encode(nv12.data(), nv12.size(), frame_idx++, h264_au, h264_cfg))
                    continue;
                if (!h264_cfg_sent && !h264_cfg.empty()) {
                    std::lock_guard<std::mutex> lk(cfg_mb.mtx);
                    cfg_mb.data = h264_cfg;
                    cfg_mb.has = true;
                    h264_cfg_sent = true;
                }
                if (!h264_au.empty()) {
                    ++seq;
                    publish(S2D_FMT_H264, h264_au.data(), h264_au.size());
                }
            } else if (cur == StreamCodec::TileNv12) {
                nv12.resize((size_t)sw * sh * 3u / 2u);
                bgraToNv12(frame.data(), fw, fh, fw * 4, nv12.data(), sw, sh, false);
                size_t comp_sz = buildTilePacket(nv12.data(), sw, sh,
                                                 tile_hashes, force_tile_full,
                                                 tile_stage, tile_comp, lz4_hash);
                force_tile_full = false;
                if (comp_sz > 0) {
                    ++seq;
                    publish(S2D_FMT_TILE_NV12_LZ4, tile_comp.data(), comp_sz);
                }
            } else if (cur == StreamCodec::Rgb565) {
                rgb565.resize((size_t)sw * sh * 2u);
                bgraToRgb565(frame.data(), fw, fh, fw * 4, rgb565.data(), sw, sh);
                const uint8_t* src = rgb565.data();
                size_t src_sz = rgb565.size();
                uint16_t pkt_fmt = S2D_FMT_RGB565_RAW;
                if (use_lz4) {
                    size_t comp = lz4t_compress(src, src_sz, lz4_buf.data(), src_sz - 1,
                                                lz4_hash.data());
                    if (comp > 0) {
                        src = lz4_buf.data();
                        src_sz = comp;
                        pkt_fmt = S2D_FMT_RGB565_LZ4;
                    }
                }
                ++seq;
                publish(pkt_fmt, src, src_sz);
            } else {
                nv12.resize((size_t)sw * sh * 3u / 2u);
                bgraToNv12(frame.data(), fw, fh, fw * 4, nv12.data(), sw, sh, false);
                const uint8_t* src = nv12.data();
                size_t src_sz = nv12.size();
                uint16_t pkt_fmt = S2D_FMT_NV12_RAW;
                if (use_lz4) {
                    size_t comp = lz4t_compress(src, src_sz, lz4_buf.data(), src_sz - 1,
                                                lz4_hash.data());
                    if (comp > 0) {
                        src = lz4_buf.data();
                        src_sz = comp;
                        pkt_fmt = S2D_FMT_NV12_LZ4;
                    }
                }
                ++seq;
                publish(pkt_fmt, src, src_sz);
            }
        }
        std::lock_guard<std::mutex> lk(send_mb.mtx);
        send_mb.closed = true;
        send_mb.cv.notify_all();
    });

    std::vector<uint8_t> send_buf;
    std::vector<uint8_t> cfg_buf;
    bool conn_lost = false;
    uint32_t stats_frames = 0;
    uint64_t stats_bytes = 0;
    auto stats_t0 = Clock::now();
    auto last_send_tp = stats_t0;

    std::vector<S2dInputPayload> input_states;
    uint64_t in_pkts = 0, in_touch = 0, in_mouse = 0, in_btns = 0;
    auto in_stats_t0 = Clock::now();
    while (!g_stop.load() && !conn_lost) {
        bool remote_disc = false;
        bool has_ack = false;
        S2dAckPayload ack = {};
        if (transport.pollControl(remote_disc, has_ack, ack, input_states)) {
            if (remote_disc) {
                std::printf("\nSwitch 2 requested disconnect.\n");
                break;
            }
            for (const auto& input_state : input_states) {
                in_pkts++;
                if (input_state.touch_count > 0)
                    in_touch++;
                if (input_state.mouse_flags & S2D_MOUSEF_ACTIVE)
                    in_mouse++;
                if (input_state.buttons != 0 || input_state.lx || input_state.ly ||
                    input_state.rx || input_state.ry || input_state.lt || input_state.rt)
                    in_btns++;
                input.update(input_state);
            }
            if (has_ack && ack.status != S2D_ACK_OK &&
                active_codec.load() == StreamCodec::H264) {
                std::printf("\n[h264] Switch 2 VideoDecoder unavailable (0x%x); switching to Tile-NV12+LZ4\n",
                            (unsigned)ack.result_code);
                active_codec.store(StreamCodec::TileNv12);
            }
        }
        if (input_enabled)
            input.poll();

        {
            auto in_now = Clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(in_now - in_stats_t0).count() >= 5000) {
                s2d::log("[input] 5s stats: packets=%llu touch=%llu joycon-mouse=%llu buttons/sticks=%llu",
                         (unsigned long long)in_pkts, (unsigned long long)in_touch,
                         (unsigned long long)in_mouse, (unsigned long long)in_btns);
                in_pkts = in_touch = in_mouse = in_btns = 0;
                in_stats_t0 = in_now;
            }
        }

        StreamCodec cur = active_codec.load();
        bool sent_any = false;

        if (cur == StreamCodec::H264) {
            bool has_cfg = false;
            {
                std::lock_guard<std::mutex> lk(cfg_mb.mtx);
                if (cfg_mb.has) {
                    cfg_buf = cfg_mb.data;
                    cfg_mb.has = false;
                    has_cfg = true;
                }
            }
            if (has_cfg && !cfg_buf.empty()) {
                if (!transport.sendPacket(S2D_PKT_H264_CONFIG, S2D_FMT_H264,
                                          g_stream_w.load(), g_stream_h.load(), 0,
                                          cfg_buf.data(), (uint32_t)cfg_buf.size())) {
                    conn_lost = true;
                    break;
                }
                stats_bytes += sizeof(S2dPacketHeader) + cfg_buf.size();
                last_send_tp = Clock::now();
                sent_any = true;
            }
        } else {
            std::lock_guard<std::mutex> lk(cfg_mb.mtx);
            cfg_mb.has = false;
        }

        {
            std::unique_lock<std::mutex> lk(send_mb.mtx);
            send_mb.cv.wait_for(lk, std::chrono::milliseconds(2), [&]() {
                return send_mb.has_new || send_mb.closed || g_stop.load();
            });
            if (g_stop.load() || send_mb.closed)
                break;
            if (send_mb.has_new) {
                send_buf.swap(send_mb.data);
                uint16_t fmt = send_mb.fmt;
                uint16_t w = send_mb.w;
                uint16_t h = send_mb.h;
                uint32_t seq = send_mb.seq;
                send_mb.has_new = false;
                lk.unlock();
                if (!(fmt == S2D_FMT_H264 && cur != StreamCodec::H264)) {
                    if (!transport.sendPacket(S2D_PKT_FRAME, fmt, w, h, seq,
                                              send_buf.data(), (uint32_t)send_buf.size())) {
                        conn_lost = true;
                        break;
                    }
                    stats_bytes += sizeof(S2dPacketHeader) + send_buf.size();
                    stats_frames++;
                    last_send_tp = Clock::now();
                    sent_any = true;
                }
            }
        }

        for (;;) {
            std::vector<uint8_t> chunk;
            {
                std::lock_guard<std::mutex> lk(audio_q.mtx);
                if (audio_q.items.empty())
                    break;
                chunk.swap(audio_q.items.front());
                audio_q.items.pop_front();
            }
            uint32_t aseq = ++audio_seq;
            if (!transport.sendPacket(S2D_PKT_AUDIO, S2D_FMT_PCM_S16_STEREO, 0, 0, aseq,
                                      chunk.data(), (uint32_t)chunk.size())) {
                conn_lost = true;
                break;
            }
            sent_any = true;
        }
        if (conn_lost)
            break;

        if (!sent_any) {
            auto now = Clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_send_tp).count() >= 1000) {
                if (!transport.sendPacket(S2D_PKT_HELLO, S2D_FMT_NONE, 0, 0, 0, nullptr, 0)) {
                    conn_lost = true;
                    break;
                }
                last_send_tp = now;
            }
        }

        auto now = Clock::now();
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - stats_t0).count();
        if (elapsed_ms >= 1000) {
            double mbps = (double)stats_bytes * 8.0 / ((double)elapsed_ms * 1000.0);
            std::printf("\r[stream] %u fps | %.2f Mbps   ", (unsigned)stats_frames, mbps);
            std::fflush(stdout);
            stats_frames = 0;
            stats_bytes = 0;
            stats_t0 = now;
        }
    }

    g_stop.store(true);
    input.shutdown();
    audio.stop();
    {
        std::lock_guard<std::mutex> lk(raw_mb.mtx);
        raw_mb.closed = true;
        raw_mb.cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lk(send_mb.mtx);
        send_mb.closed = true;
        send_mb.cv.notify_all();
    }
    if (cap_thread.joinable())
        cap_thread.join();
    if (enc_thread.joinable())
        enc_thread.join();

    cap.shutdown();
    transport.disconnect(true);

    if (conn_lost)
        std::printf("\nConnection lost.\n");
    std::printf("\nStopped.\n");
    return 0;
}
