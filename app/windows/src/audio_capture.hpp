#pragma once

#include <windows.h>
#include <mmreg.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class AudioCapture {
public:
    using PcmCallback = std::function<void(const int16_t* samples, size_t frame_count)>;

    AudioCapture() = default;
    ~AudioCapture();

    bool start(const std::string& device_name, PcmCallback cb);
    void stop();
    bool isRunning() const { return running_.load(); }
    const std::string& lastError() const { return last_error_; }

    static std::vector<std::string> listRenderDevices();

private:
    void threadMain();
    bool initAndCapture();
    void convertAndEmit(const uint8_t* data, uint32_t frames, bool silent, const WAVEFORMATEX* wfx);
    void emitFrame(int16_t l, int16_t r);

    std::string device_name_;
    std::string last_error_;
    PcmCallback cb_;
    std::thread thread_;
    std::atomic<bool> stop_{ false };
    std::atomic<bool> running_{ false };

    std::mutex init_mtx_;
    std::condition_variable init_cv_;
    bool init_done_ = false;
    bool init_ok_ = false;

    std::vector<int16_t> chunk_;
    std::vector<float> resample_tmp_;
    double src_pos_ = 0.0;
    float prev_l_ = 0.0f;
    float prev_r_ = 0.0f;
    bool have_prev_ = false;
    uint32_t src_rate_ = 48000;
};
