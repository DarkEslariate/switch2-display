#include "capture.hpp"
#include "transport_win.hpp"
#include "h264_enc.hpp"
#include "audio_capture.hpp"
#include "setup_win.hpp"
#include "display_win.hpp"
#include "input_win.hpp"
#include "logger.hpp"
#include "resource.h"
#include "protocol.h"
#include "lz4_tiny.h"

#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mmsystem.h>
#include <intrin.h>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static std::atomic<bool> g_stop{ false };
static std::atomic<bool> g_cleanup_done{ false };
static std::atomic<int> g_mode_height{ 0 };  
static std::atomic<int> g_mode_fps{ 0 };     
static std::atomic<int> g_target_fps{ 120 };  
static std::atomic<bool> g_audio_enabled{ true };
static std::atomic<uint16_t> g_stream_w{ 0 };
static std::atomic<uint16_t> g_stream_h{ 0 };

static AudioCapture* g_tray_audio = nullptr;
static std::string g_tray_audio_device;
static std::function<void(const int16_t*, size_t)> g_tray_audio_cb;

static BOOL WINAPI onConsoleCtrl(DWORD type) {
    g_stop.store(true);
    if (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT || type == CTRL_SHUTDOWN_EVENT) {
        // Give the main thread a few seconds to finish cleanup (disconnect the
        // virtual display and restore the physical display modes).
        for (int i = 0; i < 90 && !g_cleanup_done.load(); i++)
            Sleep(50);
    }
    return TRUE;
}

static inline LONGLONG qpcNowTicks() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static void sleepUntilQpc(LONGLONG deadline, LONGLONG freq) {
    for (;;) {
        LONGLONG now = qpcNowTicks();
        LONGLONG remain = deadline - now;
        if (remain <= 0)
            return;
        double remain_ms = (double)remain * 1000.0 / (double)freq;
        if (remain_ms > 2.0) {
            DWORD ms = (DWORD)(remain_ms - 1.5);
            Sleep(ms > 0 ? ms : 0);
        } else {
            while (qpcNowTicks() < deadline)
                _mm_pause();
            return;
        }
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
        const uint64_t* row64 = (const uint64_t*)(y_ptr + (size_t)(ty + r) * w + tx);
        int chunks = cw / 8;
        for (int c = 0; c < chunks; c++) {
            h ^= row64[c];
            h *= 1099511628211ull;
        }
    }
    int ch2 = ch >> 1;
    int ty2 = ty >> 1;
    for (int r = 0; r < ch2; r++) {
        const uint64_t* row64 = (const uint64_t*)(uv_ptr + (size_t)(ty2 + r) * w + tx);
        int chunks = cw / 8;
        for (int c = 0; c < chunks; c++) {
            h ^= row64[c];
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
    return lz4t_compress(staging.data(), raw_bytes, comp_out.data(), comp_out.size(), lz4_hash.data());
}

static void printUsage(const char* exe) {
    std::printf(
        "Switch 2 Display v" S2D_APP_VERSION " - Windows Host Companion\n"
        "Usage: %s [options]\n\n"
        "Options:\n"
        "  --list                       List monitors, USB devices and audio devices, then exit\n"
        "  --monitor <index>            Monitor index to capture (default: first non-primary)\n"
        "  --mode <auto|usb|tcp>        Transport mode (default: auto)\n"
        "  --host <ip>                  Switch 2 IP address for TCP fallback (auto-discovers if omitted)\n"
        "  --port <port>                TCP/UDP port (default: %u)\n"
        "  --format <h264|tile|nv12|rgb565>\n"
        "                               Video format (default: h264 with auto fallback to tile)\n"
        "  --bitrate <mbps>             H.264 target bitrate in Mbps (default: 14)\n"
        "  --raw                        Disable LZ4 compression for nv12/rgb565\n"
        "  --width <w> --height <h>     Target stream dimensions (even, <= %u x %u)\n"
        "  --720p                       Shortcut for --width 1280 --height 720\n"
        "  --fps <n>                    Target capture/send FPS (default: 120)\n"
        "  --gdi                        Force GDI BitBlt capture instead of DXGI\n"
        "  --audio-device <name>        Loopback capture render device (substring match, default device if omitted)\n"
        "  --no-audio                   Disable audio loopback streaming\n"
        "  --no-input                   Disable Switch 2 touch/controller/mouse passthrough\n"
        "  --pad <ds4|x360>             Virtual gamepad type (default: ds4, with gyro; x360 for XInput-only games)\n"
        "  --setup                      Install/repair the Virtual Display Driver and WinUSB binding\n"
        "  --no-setup-prompt            Skip the first-run setup prompt when no extended display exists\n"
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


enum {
    WM_TRAY_ICON = WM_APP + 1,
    IDM_RES_1080_120 = 1001,
    IDM_RES_1080_60,
    IDM_RES_720_120,
    IDM_AUDIO_TOGGLE,
    IDM_RUN_SETUP,
    IDM_EXIT,
};

static void runSetupFromTray() {
    std::thread([] {
        DWORD rc = 1;
        bool launched = launchSetupExternalElevatedAndWait(rc);
        if (!launched) {
            MessageBoxA(nullptr,
                "The one-click setup was cancelled or could not start.\n\n"
                "You can run setup.bat from the Switch2Display folder at any time.\n"
                "Wi-Fi (TCP) streaming works without installing any driver.",
                "Switch 2 Display - Setup", MB_OK | MB_ICONWARNING);
        } else if ((int)rc == 0) {
            MessageBoxA(nullptr,
                "One-click setup finished.\n\n"
                "Virtual Display Driver, Windows Extend mode, and the ViGEmBus virtual gamepad driver are ready. "
                "If a Switch 2 was connected, its USB interface was also prepared for WinUSB.\n\n"
                "If an extended display was just added, restart Switch2Display so it can capture it.",
                "Switch 2 Display - Setup", MB_OK | MB_ICONINFORMATION);
        } else if ((int)rc == 2) {
            MessageBoxA(nullptr,
                "Virtual Display Driver is ready, but the Switch 2 USB device is connected and could not "
                "be bound to WinUSB automatically.\n\n"
                "Run setup.bat again after reconnecting the Switch 2 and launching switch2-display.nro, "
                "or use Wi-Fi (TCP) streaming, which needs no USB driver.",
                "Switch 2 Display - Setup", MB_OK | MB_ICONWARNING);
        } else {
            MessageBoxA(nullptr,
                "Setup did not finish successfully.\n\n"
                "Run setup.bat as administrator to see the detailed messages. "
                "Wi-Fi (TCP) streaming still works without installing any driver.",
                "Switch 2 Display - Setup", MB_OK | MB_ICONWARNING);
        }
    }).detach();
}

static void toggleTrayAudio() {
    bool want = !g_audio_enabled.load();
    if (want) {
        if (g_tray_audio) {
            if (g_tray_audio->start(g_tray_audio_device, g_tray_audio_cb)) {
                g_audio_enabled.store(true);
                std::printf("\n[audio] Loopback audio enabled\n");
            } else {
                std::printf("\n[audio] Failed to start loopback capture: %s\n",
                            g_tray_audio->lastError().c_str());
                g_audio_enabled.store(false);
            }
        } else {
            g_audio_enabled.store(true);
        }
    } else {
        if (g_tray_audio)
            g_tray_audio->stop();
        g_audio_enabled.store(false);
        std::printf("\n[audio] Loopback audio disabled\n");
    }
}

static LRESULT CALLBACK trayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_TRAY_ICON) {
        if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
            HMENU menu = CreatePopupMenu();
            HMENU resmenu = CreatePopupMenu();
            int mh = g_mode_height.load();
            int mf = g_mode_fps.load();
            int eff_h = (mh != 0) ? mh : (int)g_stream_h.load();
            int eff_fps = (mf != 0) ? mf : g_target_fps.load();
            AppendMenuA(resmenu, MF_STRING | ((eff_h == 1080 && eff_fps == 120) ? MF_CHECKED : 0),
                        IDM_RES_1080_120, "1080p 120Hz");
            AppendMenuA(resmenu, MF_STRING | ((eff_h == 1080 && eff_fps == 60) ? MF_CHECKED : 0),
                        IDM_RES_1080_60, "1080p 60Hz");
            AppendMenuA(resmenu, MF_STRING | ((eff_h == 720 && eff_fps == 120) ? MF_CHECKED : 0),
                        IDM_RES_720_120, "720p 120Hz");
            AppendMenuA(menu, MF_POPUP, (UINT_PTR)resmenu, "Resolution");
            AppendMenuA(menu, MF_STRING | (g_audio_enabled.load() ? MF_CHECKED : 0),
                        IDM_AUDIO_TOGGLE, "Audio loopback");
            AppendMenuA(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuA(menu, MF_STRING, IDM_RUN_SETUP, "One-Click Driver Setup...");
            AppendMenuA(menu, MF_STRING, IDM_EXIT, "Exit");
            POINT pt;
            GetCursorPos(&pt);
            SetForegroundWindow(hwnd);
            TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
            PostMessageA(hwnd, WM_NULL, 0, 0);
            DestroyMenu(menu);
        }
        return 0;
    }
    if (msg == WM_COMMAND) {
        switch (LOWORD(wParam)) {
            case IDM_RES_1080_120: g_mode_height.store(1080); g_mode_fps.store(120); break;
            case IDM_RES_1080_60:  g_mode_height.store(1080); g_mode_fps.store(60);  break;
            case IDM_RES_720_120:  g_mode_height.store(720);  g_mode_fps.store(120); break;
            case IDM_AUDIO_TOGGLE: toggleTrayAudio(); break;
            case IDM_RUN_SETUP: runSetupFromTray(); break;
            case IDM_EXIT: g_stop.store(true); break;
            default: break;
        }
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

static void trayThreadMain() {
    HINSTANCE hInstance = GetModuleHandle(nullptr);
    HICON hAppIcon = LoadIcon(hInstance, MAKEINTRESOURCE(IDI_APP_ICON));

    WNDCLASSEXA wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = trayWndProc;
    wc.hInstance = hInstance;
    wc.hIcon = hAppIcon;
    wc.hIconSm = hAppIcon;
    wc.lpszClassName = "Switch2DisplayTrayWindow";
    RegisterClassExA(&wc);

    HWND hwnd = CreateWindowA(wc.lpszClassName, "Switch 2 Display", 0, 0, 0, 0, 0,
                              nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd)
        return;

    NOTIFYICONDATAA nid = {};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY_ICON;
    nid.hIcon = hAppIcon;
    std::strncpy(nid.szTip, "Switch 2 Display", sizeof(nid.szTip) - 1);
    Shell_NotifyIconA(NIM_ADD, &nid);

    MSG msg;
    while (!g_stop.load()) {
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        Sleep(40);
    }

    Shell_NotifyIconA(NIM_DELETE, &nid);
    DestroyWindow(hwnd);
    UnregisterClassA(wc.lpszClassName, wc.hInstance);
}

static bool hasSecondaryMonitor(const std::vector<MonitorInfo>& monitors) {
    for (const auto& m : monitors) {
        if (!m.is_primary)
            return true;
    }
    return false;
}

static bool promptFirstTimeSetup() {
    const int rc = MessageBoxA(nullptr,
        "Switch 2 Display streams a second desktop to your Switch 2 as an extended monitor.\n\n"
        "No extended display was found. Run the one-click setup now?\n\n"
        "Setup installs the Virtual Display Driver, enables Windows Extend mode, installs the ViGEmBus "
        "virtual gamepad driver for touch/controller/mouse passthrough, and sets up the Switch 2 USB driver "
        "if a Switch 2 is connected. Administrator permission will be requested.",
        "Switch 2 Display - First-Time Setup",
        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON1);
    return rc == IDYES;
}

static void enableDpiAwareness() {
    using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(HANDLE);
    HMODULE user32 = GetModuleHandleA("user32.dll");
    if (user32) {
        auto fn = reinterpret_cast<SetProcessDpiAwarenessContextFn>(
            reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
        if (fn) {
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
            if (fn((HANDLE)(INT_PTR)-4))
                return;
        }
    }
    SetProcessDPIAware();
}

int main(int argc, char** argv) {
    enableDpiAwareness();
    SetConsoleCtrlHandler(onConsoleCtrl, TRUE);
    timeBeginPeriod(1);

    bool list_only = false;
    bool setup_mode = false;
    bool setup_pause = false;
    bool no_setup_prompt = false;
    int monitor_idx = -1;
    TransportMode mode = TransportMode::Auto;
    std::string tcp_host;
    uint16_t port = S2D_TCP_PORT;
    StreamCodec codec = StreamCodec::H264;
    bool codec_explicit = false;
    uint32_t bitrate_mbps = 14;
    bool use_lz4 = true;
    uint16_t req_w = 0, req_h = 0;
    int max_fps = 120;
    bool force_gdi = false;
    std::string audio_device;
    bool audio_enabled = true;
    bool input_enabled = true;
    PadKind pad_kind = PadKind::DualShock4;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--help" || a == "-h") {
            printUsage(argv[0]);
            timeEndPeriod(1);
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
        } else if (a == "--gdi") {
            force_gdi = true;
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
        } else if (a == "--setup") {
            setup_mode = true;
        } else if (a == "--elevated") {
        } else if (a == "--pause") {
            setup_pause = true;
        } else if (a == "--no-setup-prompt") {
            no_setup_prompt = true;
        } else {
            std::fprintf(stderr, "Unknown option: %s\n", a.c_str());
            timeEndPeriod(1);
            return 1;
        }
    }
    if (setup_mode) {
        int rc = runSetupMode();
        if (setup_pause) {
            std::printf("\nPress Enter to close...");
            std::fflush(stdout);
            int ch = std::getchar();
            (void)ch;
        }
        timeEndPeriod(1);
        return rc < 0 ? 1 : rc;
    }
    g_audio_enabled.store(audio_enabled);
    g_target_fps.store(max_fps);

    std::vector<SavedDisplayMode> saved_modes;
    bool display_cleanup_armed = false;
    auto cleanupDisplay = [&]() {
        if (!display_cleanup_armed)
            return;
        display_cleanup_armed = false;
        // Restore physical modes before detaching: changing the primary mode can
        // make the VDD driver re-expose its monitors, so the virtual display is
        // detached last and verified afterwards.
        for (int pass = 0; pass < 3; pass++) {
            restorePhysicalDisplayModes(saved_modes, "after disconnect");
            detachVddDisplays();
            if (hasActiveVddDisplay()) {
                Sleep(150);
                continue;
            }
            // Make sure a second mode restore does not bring the VDD back.
            restorePhysicalDisplayModes(saved_modes, "after virtual display disconnect");
            if (!hasActiveVddDisplay())
                break;
            Sleep(150);
        }
        if (hasActiveVddDisplay())
            detachVddDisplays();
    };
    struct DisplayCleanupScope {
        std::function<void()> fn;
        ~DisplayCleanupScope() {
            if (fn)
                fn();
        }
    } display_cleanup_scope{ [&]() { cleanupDisplay(); } };

    // Attach exactly one virtual display and restore physical modes. If the
    // mode restore makes the VDD driver re-expose a duplicate monitor, the
    // second pass removes it again and keeps the physical refresh rate intact.
    auto stabilizeVirtualDisplay = [&](const char* why) {
        for (int pass = 0; pass < 3; pass++) {
            bool attached = ensureVddDisplayAttached();
            ensureExtendedTopology();
            Sleep(300);
            restorePhysicalDisplayModes(saved_modes, why);
            if (activeVddDisplayDevices().size() > 1) {
                Sleep(150);
                continue;
            }
            Sleep(150);
            if (activeVddDisplayDevices().size() <= 1 || !attached)
                break;
        }
        restorePhysicalDisplayModes(saved_modes, why);
    };

    if (!list_only) {
        // Remember physical monitor modes before touching topology or the VDD.
        saved_modes = capturePhysicalDisplayModes();
        display_cleanup_armed = true;
        stabilizeVirtualDisplay("after startup topology");
    }

    auto monitors = ScreenCapture::enumerateMonitors();
    auto printMonitors = [&monitors]() {
        std::printf("Detected %zu display(s):\n", monitors.size());
        for (const auto& m : monitors) {
            std::printf("  [%d] %s  %dx%d at (%ld,%ld)%s\n",
                        m.index, m.name.c_str(), m.width, m.height,
                        m.rect.left, m.rect.top,
                        m.is_primary ? " [PRIMARY]" : " [EXTENDED]");
        }
    };

    if (list_only) {
        printMonitors();
        HostTransport::printUsbDevices(S2D_USB_VID, S2D_USB_PID);
        std::printf("Audio render devices (WASAPI loopback candidates):\n");
        auto devs = AudioCapture::listRenderDevices();
        if (devs.empty())
            std::printf("  (none found)\n");
        for (const auto& d : devs)
            std::printf("  %s\n", d.c_str());
        timeEndPeriod(1);
        return 0;
    }

    const bool monitor_explicit = monitor_idx >= 0;
    if (!monitor_explicit && !no_setup_prompt && !hasSecondaryMonitor(monitors)) {
        if (promptFirstTimeSetup()) {
            DWORD setup_rc = 1;
            bool launched = launchSetupExternalElevatedAndWait(setup_rc);
            if (launched && ((int)setup_rc == 0 || (int)setup_rc == 2)) {
                stabilizeVirtualDisplay("after setup");
                for (int i = 0; i < 40; i++) {
                    monitors = ScreenCapture::enumerateMonitors();
                    if (hasSecondaryMonitor(monitors))
                        break;
                    Sleep(250);
                }
            } else if (launched) {
                restorePhysicalDisplayModes(saved_modes, "after setup");
            }
            if (!launched) {
                MessageBoxA(nullptr,
                    "The one-click setup was cancelled or could not start.\n\n"
                    "Starting anyway with the available display. You can run setup.bat later.",
                    "Switch 2 Display - Setup", MB_OK | MB_ICONINFORMATION);
            } else if (!hasSecondaryMonitor(monitors)) {
                if ((int)setup_rc == 0 || (int)setup_rc == 2) {
                    MessageBoxA(nullptr,
                        "Setup finished, but no extended display is visible yet.\n\n"
                        "You can keep going now and run One-Click Driver Setup again from the tray icon "
                        "after connecting your Switch 2. Streaming will use the primary display for now.",
                        "Switch 2 Display - Setup", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxA(nullptr,
                        "Setup did not finish successfully.\n\n"
                        "Run setup.bat as administrator for detailed messages. "
                        "Starting anyway with the available display; Wi-Fi streaming needs no driver.",
                        "Switch 2 Display - Setup", MB_OK | MB_ICONWARNING);
                }
            }
        }
    }

    printMonitors();
    if (monitors.empty()) {
        std::fprintf(stderr, "No attached displays found.\n");
        timeEndPeriod(1);
        return 1;
    }

    if (monitor_idx < 0) {
        // Prefer our own MttVDD virtual display if several secondary/virtual
        // monitors are attached; otherwise fall back to the first secondary.
        int vdd_idx = -1;
        for (size_t i = 0; i < monitors.size(); i++) {
            if (!monitors[i].is_primary && isVddDisplayDevice(monitors[i].name)) {
                vdd_idx = (int)i;
                break;
            }
        }
        monitor_idx = (vdd_idx >= 0) ? vdd_idx
                                     : ScreenCapture::findDefaultSecondaryMonitor(monitors);
    }
    if (monitor_idx < 0 || monitor_idx >= (int)monitors.size()) {
        std::fprintf(stderr, "Invalid monitor index %d.\n", monitor_idx);
        timeEndPeriod(1);
        return 1;
    }

    const MonitorInfo& target_mon = monitors[monitor_idx];
    uint16_t stream_w = 0, stream_h = 0;
    computeTargetDims(target_mon.width, target_mon.height, req_w, req_h, stream_w, stream_h);
    g_stream_w.store(stream_w);
    g_stream_h.store(stream_h);

    H264Encoder h264;
    bool h264_ready = false;
    if (codec == StreamCodec::H264) {
        if (!h264.init(stream_w, stream_h, (uint32_t)max_fps, bitrate_mbps * 1000000u)) {
            if (codec_explicit) {
                std::printf("[h264] Media Foundation H.264 encoder unavailable; falling back to Tile-NV12+LZ4\n");
            }
            codec = StreamCodec::TileNv12;
        } else {
            h264_ready = true;
            std::printf("[h264] Encoder backend: %s\n", h264.isHardware() ? "hardware MFT" : "software MFT");
        }
    }

    const char* codec_label =
        (codec == StreamCodec::H264) ? "H.264 (Media Foundation)" :
        (codec == StreamCodec::TileNv12) ? "Tile-NV12+LZ4" :
        (codec == StreamCodec::Rgb565) ? (use_lz4 ? "RGB565+LZ4" : "RGB565 RAW") :
        (use_lz4 ? "NV12+LZ4" : "NV12 RAW");

    std::printf("Selected monitor [%d] %s (%dx%d) -> %ux%u (%s, max %d fps)\n",
                target_mon.index, target_mon.name.c_str(),
                target_mon.width, target_mon.height,
                (unsigned)stream_w, (unsigned)stream_h,
                codec_label, max_fps);

    ScreenCapture cap;
    if (!cap.init(target_mon, force_gdi)) {
        std::fprintf(stderr, "Failed to initialize screen capture on monitor %d.\n", monitor_idx);
        timeEndPeriod(1);
        return 1;
    }
    std::printf("Capture backend: %s\n", cap.isUsingGdi() ? "GDI BitBlt" : "DXGI Desktop Duplication");

    std::thread tray_thread(trayThreadMain);

    HostTransport transport;
    const std::string mode_str = (mode == TransportMode::UsbOnly) ? "usb" :
                                 (mode == TransportMode::TcpOnly) ? "tcp" : "auto";
    s2d::log("[host] Switch 2 Display v%s connecting (mode=%s, log: %s)",
             S2D_APP_VERSION, mode_str.c_str(), s2d::logFilePath());
    std::printf("Connecting to Switch 2 (mode=%s)...\n", mode_str.c_str());
    std::fflush(stdout);

    // Keep the connection wait responsive on the rest of the desktop.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    int attempt = 0;
    while (!g_stop.load()) {
        ++attempt;
        std::printf("Attempt %d\n", attempt);
        std::fflush(stdout);
        if (transport.connect(mode, tcp_host, port, S2D_USB_VID, S2D_USB_PID))
            break;
        if (attempt % 10 == 0)
            s2d::log("[host] still not connected after %d attempt(s)", attempt);
        // Wait 3 seconds between attempts (interruptible by Ctrl+C / Exit).
        for (int i = 0; i < 30 && !g_stop.load(); i++)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);

    if (g_stop.load()) {
        cap.shutdown();
        transport.disconnect(false);
        if (tray_thread.joinable())
            tray_thread.join();
        cleanupDisplay();
        g_cleanup_done.store(true);
        timeEndPeriod(1);
        return 0;
    }

    std::printf("Connected via %s! Streaming (Ctrl+C or Switch hotkey to stop)...\n",
                transport.peerDescription().c_str());
    s2d::log("[host] connected via %s after %d attempt(s)",
             transport.peerDescription().c_str(), attempt);

    InputInjector input;
    if (input_enabled) {
        input.init(target_mon.rect, true, pad_kind);
        const char* pad_desc = (pad_kind == PadKind::Xbox360) ? "Xbox 360" : "DualShock 4 (gyro)";
        std::printf("[input] Touch -> mouse on monitor [%d]; controller -> virtual %s (%s); Joy-Con 2 mouse sensor supported\n",
                    target_mon.index, pad_desc,
                    input.gamepadActive() ? "ready" : "ViGEmBus unavailable");
        s2d::log("[input] touch/mouse monitor [%d], virtual %s %s",
                 target_mon.index, pad_desc,
                 input.gamepadActive() ? "ready (ViGEmBus)" : "UNAVAILABLE (ViGEmBus missing; install via setup)");
        if (input.gamepadActive()) {
            // Forward rumble from the virtual controller to the Switch.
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

    // Only change the refresh rate of our virtual display, and only once the
    // Switch is actually connected, so the desktop is not reconfigured/flashing
    // while waiting for the connection. Never touch a physical monitor.
    if (isVddDisplayDevice(target_mon.name)) {
        requestDisplayRefreshRateForDevice(target_mon.name,
                                           target_mon.width, target_mon.height,
                                           120, 60);
        restorePhysicalDisplayModes(saved_modes, "after virtual display mode change");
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
    g_tray_audio = &audio;
    g_tray_audio_device = audio_device;
    g_tray_audio_cb = audio_cb;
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
        timeBeginPeriod(1);
        std::vector<uint8_t> bgra;
        bool have_frame = false;
        LARGE_INTEGER qpf;
        QueryPerformanceFrequency(&qpf);
        const LONGLONG freq = qpf.QuadPart;
        int cur_fps = 0;
        LONGLONG frame_ticks = freq / (LONGLONG)std::max(1, max_fps);
        LONGLONG last_real_ticks = qpcNowTicks();
        LONGLONG next_tick = last_real_ticks;
        LONGLONG next_gdi_deadline = last_real_ticks;

        auto deliver_real = [&](int fw, int fh) {
            LONGLONG now = qpcNowTicks();
            last_real_ticks = now;
            std::lock_guard<std::mutex> lk(raw_mb.mtx);
            raw_mb.buf.swap(bgra);
            raw_mb.w = fw;
            raw_mb.h = fh;
            raw_mb.repeat = false;
            raw_mb.has_new = true;
            have_frame = true;
            raw_mb.cv.notify_one();
        };
        auto deliver_repeat = [&]() {
            std::lock_guard<std::mutex> lk(raw_mb.mtx);
            if (!raw_mb.has_new) {
                raw_mb.repeat = true;
                raw_mb.has_new = true;
                raw_mb.cv.notify_one();
            }
        };

        while (!g_stop.load()) {
            int tfps = std::max(1, g_target_fps.load());
            if (tfps != cur_fps) {
                cur_fps = tfps;
                frame_ticks = freq / (LONGLONG)cur_fps;
                LONGLONG n = qpcNowTicks();
                next_tick = n;
                next_gdi_deadline = n;
            }

            if (cap.isUsingGdi()) {
                int fw = 0, fh = 0;
                CaptureStatus cs = cap.grabBgra(bgra, fw, fh, 0);
                if (cs == CaptureStatus::ReinitRequired) {
                    cap.init(target_mon, force_gdi);
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    last_real_ticks = qpcNowTicks();
                    next_gdi_deadline = last_real_ticks;
                    continue;
                }
                if (cs == CaptureStatus::FatalError) {
                    g_stop.store(true);
                    break;
                }
                if (cs == CaptureStatus::Ok && fw > 0 && fh > 0) {
                    deliver_real(fw, fh);
                } else if (cs == CaptureStatus::Timeout && have_frame &&
                           active_codec.load() == StreamCodec::H264) {
                    LONGLONG now = qpcNowTicks();
                    if (now - last_real_ticks >= frame_ticks - freq / 1000)
                        deliver_repeat();
                }
                next_gdi_deadline += frame_ticks;
                LONGLONG t = qpcNowTicks();
                if (t - next_gdi_deadline > frame_ticks * 2)
                    next_gdi_deadline = t;
                sleepUntilQpc(next_gdi_deadline, freq);
                continue;
            }

            int fw = 0, fh = 0;
            CaptureStatus cs = cap.grabBgra(bgra, fw, fh, 0);
            if (cs == CaptureStatus::ReinitRequired) {
                cap.init(target_mon, force_gdi);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                last_real_ticks = qpcNowTicks();
                next_tick = last_real_ticks;
                next_gdi_deadline = last_real_ticks;
                continue;
            }
            if (cs == CaptureStatus::FatalError) {
                g_stop.store(true);
                break;
            }
            if (cs == CaptureStatus::Ok && fw > 0 && fh > 0) {
                deliver_real(fw, fh);
                next_tick = qpcNowTicks() + frame_ticks;
                continue;
            }

            if (!have_frame || active_codec.load() != StreamCodec::H264) {
                Sleep(1);
                continue;
            }

            LONGLONG now = qpcNowTicks();
            if (now > next_tick + frame_ticks * 2)
                next_tick = now;

            bool reinit = false;
            bool got_real = false;
            while (!g_stop.load()) {
                now = qpcNowTicks();
                if (now >= next_tick)
                    break;

                cs = cap.grabBgra(bgra, fw, fh, 0);
                if (cs == CaptureStatus::ReinitRequired) {
                    reinit = true;
                    break;
                }
                if (cs == CaptureStatus::FatalError) {
                    g_stop.store(true);
                    break;
                }
                if (cs == CaptureStatus::Ok && fw > 0 && fh > 0) {
                    deliver_real(fw, fh);
                    next_tick = qpcNowTicks() + frame_ticks;
                    got_real = true;
                    break;
                }

                now = qpcNowTicks();
                LONGLONG remain = next_tick - now;
                if (remain <= 0)
                    break;
                double remain_ms = (double)remain * 1000.0 / (double)freq;
                if (remain_ms > 1.5) {
                    Sleep(1);
                } else {
                    for (int i = 0; i < 32; i++)
                        _mm_pause();
                }
            }
            if (g_stop.load())
                break;
            if (reinit) {
                cap.init(target_mon, force_gdi);
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                last_real_ticks = qpcNowTicks();
                next_tick = last_real_ticks;
                next_gdi_deadline = last_real_ticks;
                continue;
            }
            if (got_real)
                continue;

            deliver_repeat();
            next_tick += frame_ticks;
            now = qpcNowTicks();
            if (now > next_tick + frame_ticks * 2)
                next_tick = now + frame_ticks;
        }
        timeEndPeriod(1);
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
        int cur_mode_h = 0;
        int cur_mode_fps = max_fps;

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
            {
                std::unique_lock<std::mutex> lk(raw_mb.mtx);
                raw_mb.cv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
                    return raw_mb.has_new || raw_mb.closed || g_stop.load();
                });
                if (g_stop.load() || raw_mb.closed)
                    break;
                if (!raw_mb.has_new)
                    continue;
                bool rep = raw_mb.repeat;
                raw_mb.repeat = false;
                if (!rep) {
                    frame.swap(raw_mb.buf);
                    fw = raw_mb.w;
                    fh = raw_mb.h;
                }
                raw_mb.has_new = false;
            }
            if (fw <= 0 || fh <= 0 || frame.size() < (size_t)fw * (size_t)fh * 4u)
                continue;

            int want_mode = g_mode_height.load();
            int want_mode_fps = g_mode_fps.load();
            if (want_mode_fps <= 0)
                want_mode_fps = max_fps;
            if (want_mode != cur_mode_h || want_mode_fps != cur_mode_fps) {
                uint16_t rw = 0, rh = 0;
                if (want_mode == 1080) { rw = 1920; rh = 1080; }
                else if (want_mode == 720) { rw = 1280; rh = 720; }
                uint16_t nw = 0, nh = 0;
                computeTargetDims(target_mon.width, target_mon.height, rw, rh, nw, nh);
                bool ok = true;
                if (h264_ready) {
                    if (!h264.init(nw, nh, (uint32_t)want_mode_fps, bitrate_mbps * 1000000u)) {
                        ok = false;
                        std::printf("\n[mode] Failed to re-initialize encoder at %ux%u @ %d fps\n",
                                    (unsigned)nw, (unsigned)nh, want_mode_fps);
                        if (!h264.init(g_stream_w.load(), g_stream_h.load(),
                                       (uint32_t)cur_mode_fps, bitrate_mbps * 1000000u)) {
                            h264_ready = false;
                            active_codec.store(StreamCodec::TileNv12);
                            std::printf("[h264] Encoder re-init failed; switching to Tile-NV12+LZ4\n");
                        }
                        g_mode_height.store(cur_mode_h);
                        g_mode_fps.store(cur_mode_fps);
                    }
                }
                if (ok) {
                    g_stream_w.store(nw);
                    g_stream_h.store(nh);
                    g_target_fps.store(want_mode_fps);
                    h264_cfg_sent = false;
                    force_tile_full = true;
                    cur_mode_h = want_mode;
                    cur_mode_fps = want_mode_fps;
                    tile_hashes.clear();
                    std::printf("\n[mode] Stream set to %ux%u @ %d Hz\n",
                                (unsigned)nw, (unsigned)nh, want_mode_fps);
                }
            }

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
                    size_t comp = lz4t_compress(src, src_sz, lz4_buf.data(), src_sz - 1, lz4_hash.data());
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
                    size_t comp = lz4t_compress(src, src_sz, lz4_buf.data(), src_sz - 1, lz4_hash.data());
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
    auto stats_t0 = std::chrono::steady_clock::now();
    auto last_send_tp = stats_t0;

    std::vector<S2dInputPayload> input_states;
    // Input pipeline statistics for the log file (diagnosing passthrough).
    uint64_t in_pkts = 0, in_touch = 0, in_mouse = 0, in_btns = 0;
    auto in_stats_t0 = std::chrono::steady_clock::now();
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
                if (input_state.mouse_flags & S2D_MOUSEF_ACTIVE) {
                    in_mouse++;
                }
                if (input_state.buttons != 0 || input_state.lx || input_state.ly ||
                    input_state.rx || input_state.ry || input_state.lt || input_state.rt)
                    in_btns++;
                input.update(input_state);
            }
            if (has_ack && ack.status != S2D_ACK_OK && active_codec.load() == StreamCodec::H264) {
                std::printf("\n[h264] Switch 2 VideoDecoder unavailable (0x%x); switching to Tile-NV12+LZ4\n",
                            (unsigned)ack.result_code);
                active_codec.store(StreamCodec::TileNv12);
            }
        }

        {
            auto in_now = std::chrono::steady_clock::now();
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
                last_send_tp = std::chrono::steady_clock::now();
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
                    last_send_tp = std::chrono::steady_clock::now();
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
            auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_send_tp).count() >= 1000) {
                if (!transport.sendPacket(S2D_PKT_HELLO, S2D_FMT_NONE, 0, 0, 0, nullptr, 0)) {
                    conn_lost = true;
                    break;
                }
                last_send_tp = now;
            }
        }

        auto now = std::chrono::steady_clock::now();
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
    g_tray_audio = nullptr;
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
    if (tray_thread.joinable())
        tray_thread.join();

    // Remove (detach) the virtual display and put physical monitors back to the
    // refresh rate/resolution they had before the session started.
    cleanupDisplay();
    g_cleanup_done.store(true);

    if (conn_lost)
        std::printf("\nConnection lost.\n");
    std::printf("\nStopped.\n");
    timeEndPeriod(1);
    return 0;
}
