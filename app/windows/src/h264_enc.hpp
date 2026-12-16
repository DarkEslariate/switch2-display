#pragma once

#include <stdint.h>
#include <vector>

struct IMFTransform;
struct IMFMediaEventGenerator;
struct IMFSample;

class H264Encoder {
public:
    H264Encoder() = default;
    ~H264Encoder();

    bool init(uint16_t width, uint16_t height, uint32_t fps = 120, uint32_t bitrate_bps = 14000000);
    void shutdown();

    void forceKeyframe();

    bool encode(const uint8_t* nv12, size_t nv12_size, uint64_t frame_idx,
                std::vector<uint8_t>& out_au,
                std::vector<uint8_t>& out_sps_pps);

    bool isHardware() const { return is_hardware_; }

private:
    bool tryActivateMft(struct IMFActivate* activate, bool hardware_hint,
                        uint16_t width, uint16_t height,
                        uint32_t fps, uint32_t bitrate_bps);
    bool drainOutput(std::vector<uint8_t>& out_au);
    bool pumpAsync(std::vector<uint8_t>& out_au, int max_wait_ms, bool stop_when_input_free);
    void collectSeqHeader(std::vector<uint8_t>& out_au, std::vector<uint8_t>& out_sps_pps);

    bool mf_started_ = false;
    bool initialized_ = false;
    bool is_hardware_ = false;
    bool is_async_ = false;
    bool keyframe_req_ = true;
    bool need_input_ = true;
    uint16_t width_ = 0;
    uint16_t height_ = 0;
    uint32_t fps_ = 120;

    IMFTransform* mft_ = nullptr;
    IMFMediaEventGenerator* evgen_ = nullptr;
    IMFSample* pending_in_ = nullptr;
    std::vector<uint8_t> seq_hdr_;
    bool sent_seq_hdr_ = false;
};
