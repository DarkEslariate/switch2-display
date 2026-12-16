#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdint.h>
#include <string>
#include <vector>

struct MonitorInfo {
    int index = 0;
    std::string name;
    RECT rect = {};
    int width = 0;
    int height = 0;
    bool is_primary = false;
    UINT adapter_index = 0;
    UINT output_index = 0;
};

enum class CaptureStatus {
    Ok,
    Timeout,
    ReinitRequired,
    FatalError,
};

class ScreenCapture {
public:
    ScreenCapture() = default;
    ~ScreenCapture();

    static std::vector<MonitorInfo> enumerateMonitors();
    static int findDefaultSecondaryMonitor(const std::vector<MonitorInfo>& mons);

    bool init(const MonitorInfo& mon, bool force_gdi = false);
    void shutdown();

    CaptureStatus grabBgra(std::vector<uint8_t>& out_bgra, int& out_w, int& out_h,
                           UINT timeout_ms = 8);

    CaptureStatus grabFrame(uint16_t format, bool limited_range_nv12,
                            uint16_t target_w, uint16_t target_h,
                            std::vector<uint8_t>& out_buf);

    bool isUsingGdi() const { return use_gdi_; }

private:
    bool initDxgi(const MonitorInfo& mon);
    bool initGdi(const MonitorInfo& mon);
    CaptureStatus grabBgraDxgi(std::vector<uint8_t>& out_bgra, int& out_w, int& out_h,
                               UINT timeout_ms);
    CaptureStatus grabBgraGdi(std::vector<uint8_t>& out_bgra, int& out_w, int& out_h);
    void compositeDxgiPointer(uint8_t* bgra, int w, int h, int pitch);
    void restoreDxgiPointerRect();

    MonitorInfo mon_;
    bool use_gdi_ = false;
    bool initialized_ = false;

    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    IDXGIOutputDuplication* dupl_ = nullptr;
    ID3D11Texture2D* staging_ = nullptr;
    UINT staging_w_ = 0;
    UINT staging_h_ = 0;

    std::vector<uint8_t> last_bgra_;
    std::vector<uint8_t> work_bgra_;
    bool has_desktop_frame_ = false;
    bool work_valid_ = false;
    bool pointer_visible_ = false;
    POINT pointer_pos_ = {};
    DXGI_OUTDUPL_POINTER_SHAPE_INFO pointer_info_ = {};
    std::vector<uint8_t> pointer_shape_;
    bool saved_rect_valid_ = false;
    int saved_rect_x_ = 0;
    int saved_rect_y_ = 0;
    int saved_rect_w_ = 0;
    int saved_rect_h_ = 0;

    HDC screen_dc_ = nullptr;
    HDC mem_dc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HGDIOBJ old_obj_ = nullptr;
    uint8_t* dib_bits_ = nullptr;
    std::vector<uint8_t> prev_gdi_;
};

void bgraToNv12(const uint8_t* bgra, int src_w, int src_h, int src_pitch,
                uint8_t* nv12, int dst_w, int dst_h, bool limited_range);
void bgraToRgb565(const uint8_t* bgra, int src_w, int src_h, int src_pitch,
                  uint8_t* rgb565, int dst_w, int dst_h);
