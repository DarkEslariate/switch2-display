#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

class AudioCapture {
public:
    using PcmCallback = std::function<void(const int16_t* samples, size_t frame_count)>;

    AudioCapture();
    ~AudioCapture();

    AudioCapture(const AudioCapture&) = delete;
    AudioCapture& operator=(const AudioCapture&) = delete;

    // Captures the monitor source of the default output sink (or the first
    // sink whose description/name contains device_name) at 48 kHz 16-bit
    // stereo via PulseAudio / pipewire-pulse.
    bool start(const std::string& device_name, PcmCallback cb);
    void stop();
    bool isRunning() const { return running_.load(); }
    const std::string& lastError() const { return last_error_; }

    static std::vector<std::string> listRenderDevices();

private:
    struct Impl;
    Impl* impl_ = nullptr;
    std::string last_error_;
    std::atomic<bool> running_{ false };
};
