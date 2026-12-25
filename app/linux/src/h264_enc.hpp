#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct AVBufferRef;

class H264Encoder {
public:
    H264Encoder() = default;
    ~H264Encoder();

    H264Encoder(const H264Encoder&) = delete;
    H264Encoder& operator=(const H264Encoder&) = delete;

    bool init(uint16_t width, uint16_t height, uint32_t fps = 120,
              uint32_t bitrate_bps = 14000000);
    void shutdown();

    void forceKeyframe();

    bool encode(const uint8_t* nv12, size_t nv12_size, uint64_t frame_idx,
                std::vector<uint8_t>& out_au,
                std::vector<uint8_t>& out_sps_pps);

    bool isHardware() const { return is_hardware_; }
    const char* backendName() const { return backend_.c_str(); }

private:
    bool tryInit(const char* name, uint16_t width, uint16_t height,
                 uint32_t fps, uint32_t bitrate_bps);
    bool drainPackets(std::vector<uint8_t>& out_au);
    void collectSeqHeader(std::vector<uint8_t>& out_au,
                          std::vector<uint8_t>& out_sps_pps);

    AVCodecContext* ctx_ = nullptr;
    AVFrame* sw_frame_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVBufferRef* hw_device_ctx_ = nullptr;
    AVBufferRef* hw_frames_ctx_ = nullptr;

    bool initialized_ = false;
    bool is_hardware_ = false;
    bool keyframe_req_ = true;
    bool sent_sps_pps_ = false;
    uint16_t width_ = 0;
    uint16_t height_ = 0;
    uint32_t fps_ = 120;
    std::string backend_;
    std::vector<uint8_t> extradata_sps_pps_;
};
