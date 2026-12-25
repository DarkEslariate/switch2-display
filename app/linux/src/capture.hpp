#pragma once

#include <stdint.h>
#include <string>
#include <vector>

struct MonitorInfo {
    int index = 0;
    std::string name;
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    int refresh_hz = 0;
    bool is_primary = false;
    bool is_virtual = false;
    std::string card_path;
    uint32_t connector_id = 0;
    uint32_t crtc_id = 0;
};

enum class CaptureStatus {
    Ok,
    Timeout,
    ReinitRequired,
    FatalError,
};

class PortalCapture;
class KmsCapture;

class ScreenCapture {
public:
    ScreenCapture() = default;
    ~ScreenCapture();

    ScreenCapture(const ScreenCapture&) = delete;
    ScreenCapture& operator=(const ScreenCapture&) = delete;

    static std::vector<MonitorInfo> enumerateMonitors();
    static int findDefaultSecondaryMonitor(const std::vector<MonitorInfo>& mons);

    bool init(const MonitorInfo& mon, bool force_drm = false);
    void shutdown();

    CaptureStatus grabBgra(std::vector<uint8_t>& out_bgra, int& out_w, int& out_h,
                           uint32_t timeout_ms = 8);

    bool isUsingPortal() const { return portal_ != nullptr; }
    bool isUsingDrm() const { return kms_ != nullptr; }
    const char* backendName() const;

private:
    MonitorInfo mon_;
    bool initialized_ = false;
    PortalCapture* portal_ = nullptr;
    KmsCapture* kms_ = nullptr;
};

// Convert tightly packed BGRA (pitch = src_w * 4) to NV12 / RGB565.
void bgraToNv12(const uint8_t* bgra, int src_w, int src_h, int src_pitch,
                uint8_t* nv12, int dst_w, int dst_h, bool limited_range);
void bgraToRgb565(const uint8_t* bgra, int src_w, int src_h, int src_pitch,
                  uint8_t* rgb565, int dst_w, int dst_h);
