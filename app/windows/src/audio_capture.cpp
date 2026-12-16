#include "audio_capture.hpp"
#include "protocol.h"

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propidl.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

static const GUID kCLSID_MMDeviceEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E }
};
static const GUID kIID_IMMDeviceEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 }
};
static const GUID kIID_IAudioClient = {
    0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 }
};
static const GUID kIID_IAudioCaptureClient = {
    0xC8ADBD64, 0xE71E, 0x48A0, { 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17 }
};
static const GUID kSubtypeIeeeFloat = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 }
};
static const PROPERTYKEY kPKEY_Device_FriendlyName = {
    { 0xA45C254E, 0xDF1C, 0x4EFD, { 0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0 } }, 14
};

static std::string wideToUtf8(const wchar_t* ws) {
    if (!ws || !ws[0]) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s((size_t)(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, &s[0], n, nullptr, nullptr);
    return s;
}

static std::string toLower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

static std::string getDeviceFriendlyName(IMMDevice* dev) {
    IPropertyStore* store = nullptr;
    std::string name;
    if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &store)) && store) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(store->GetValue(kPKEY_Device_FriendlyName, &pv))) {
            if (pv.vt == VT_LPWSTR && pv.pwszVal)
                name = wideToUtf8(pv.pwszVal);
            PropVariantClear(&pv);
        }
        store->Release();
    }
    return name;
}

static IMMDevice* pickRenderDevice(IMMDeviceEnumerator* en, const std::string& wanted, std::string& out_name) {
    if (wanted.empty()) {
        IMMDevice* dev = nullptr;
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) && dev) {
            out_name = getDeviceFriendlyName(dev);
            return dev;
        }
        return nullptr;
    }

    std::string needle = toLower(wanted);
    IMMDeviceCollection* coll = nullptr;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll)) || !coll)
        return nullptr;
    UINT count = 0;
    coll->GetCount(&count);
    IMMDevice* found = nullptr;
    for (UINT i = 0; i < count && !found; i++) {
        IMMDevice* dev = nullptr;
        if (FAILED(coll->Item(i, &dev)) || !dev)
            continue;
        std::string name = getDeviceFriendlyName(dev);
        if (toLower(name).find(needle) != std::string::npos) {
            out_name = name;
            found = dev;
        } else {
            dev->Release();
        }
    }
    coll->Release();
    return found;
}

std::vector<std::string> AudioCapture::listRenderDevices() {
    std::vector<std::string> names;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                   kIID_IMMDeviceEnumerator, (void**)&en)) && en) {
        IMMDeviceCollection* coll = nullptr;
        if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &coll)) && coll) {
            UINT count = 0;
            coll->GetCount(&count);
            for (UINT i = 0; i < count; i++) {
                IMMDevice* dev = nullptr;
                if (FAILED(coll->Item(i, &dev)) || !dev)
                    continue;
                std::string name = getDeviceFriendlyName(dev);
                if (!name.empty())
                    names.push_back(name);
                dev->Release();
            }
            coll->Release();
        }
        en->Release();
    }
    CoUninitialize();
    return names;
}

AudioCapture::~AudioCapture() {
    stop();
}

bool AudioCapture::start(const std::string& device_name, PcmCallback cb) {
    stop();
    device_name_ = device_name;
    cb_ = std::move(cb);
    last_error_.clear();
    src_pos_ = 0.0;
    prev_l_ = prev_r_ = 0.0f;
    have_prev_ = false;
    chunk_.clear();

    {
        std::lock_guard<std::mutex> lk(init_mtx_);
        init_done_ = false;
        init_ok_ = false;
    }
    stop_.store(false);
    running_.store(true);
    thread_ = std::thread([this]() { threadMain(); });

    std::unique_lock<std::mutex> lk(init_mtx_);
    init_cv_.wait_for(lk, std::chrono::seconds(3), [&]() { return init_done_; });
    if (!init_ok_) {
        stop_.store(true);
        lk.unlock();
        if (thread_.joinable())
            thread_.join();
        running_.store(false);
        return false;
    }
    return true;
}

void AudioCapture::stop() {
    stop_.store(true);
    if (thread_.joinable())
        thread_.join();
    running_.store(false);
    cb_ = nullptr;
}

void AudioCapture::threadMain() {
    running_.store(true);
    initAndCapture();
    running_.store(false);
    {
        std::lock_guard<std::mutex> lk(init_mtx_);
        if (!init_done_) {
            init_ok_ = false;
            init_done_ = true;
        }
    }
    init_cv_.notify_all();
}

void AudioCapture::emitFrame(int16_t l, int16_t r) {
    chunk_.push_back(l);
    chunk_.push_back(r);
    if (chunk_.size() >= (size_t)S2D_AUDIO_CHUNK_BYTES / 2u) {
        if (cb_)
            cb_(chunk_.data(), chunk_.size() / 2u);
        chunk_.clear();
    }
}

void AudioCapture::convertAndEmit(const uint8_t* data, uint32_t frames, bool silent, const WAVEFORMATEX* wfx) {
    if (frames == 0)
        return;

    const UINT32 channels = wfx->nChannels ? wfx->nChannels : 1;
    const UINT32 rate = wfx->nSamplesPerSec ? wfx->nSamplesPerSec : 48000;
    const UINT32 block_align = wfx->nBlockAlign;
    WORD tag = wfx->wFormatTag;
    WORD bits = wfx->wBitsPerSample;
    bool is_float = (tag == WAVE_FORMAT_IEEE_FLOAT);
    if (tag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
        const WAVEFORMATEXTENSIBLE* wfe = (const WAVEFORMATEXTENSIBLE*)wfx;
        is_float = (memcmp(&wfe->SubFormat, &kSubtypeIeeeFloat, sizeof(GUID)) == 0);
        if (wfe->Samples.wValidBitsPerSample)
            bits = wfe->Samples.wValidBitsPerSample;
    }
    const UINT32 bytes_per_sample = (bits + 7u) / 8u;
    if (block_align == 0 || bytes_per_sample == 0 || bytes_per_sample > 4)
        return;

    auto readSample = [&](const uint8_t* p) -> float {
        if (silent || !p)
            return 0.0f;
        if (is_float && bytes_per_sample == 4) {
            float f;
            memcpy(&f, p, 4);
            return f;
        }
        if (bytes_per_sample == 2) {
            int16_t v;
            memcpy(&v, p, 2);
            return (float)v / 32768.0f;
        }
        if (bytes_per_sample == 3) {
            int32_t v = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
            if (v & 0x800000) v |= ~0xFFFFFF;
            return (float)v / 8388608.0f;
        }
        if (bytes_per_sample == 4) {
            int32_t v;
            memcpy(&v, p, 4);
            return (float)((double)v / 2147483648.0);
        }
        return 0.0f;
    };

    resample_tmp_.resize((size_t)frames * 2u);
    for (UINT32 i = 0; i < frames; i++) {
        const uint8_t* f = data ? (data + (size_t)i * block_align) : nullptr;
        float l = readSample(f);
        float r = (channels >= 2) ? readSample(f ? f + bytes_per_sample : nullptr) : l;
        resample_tmp_[(size_t)i * 2u] = l;
        resample_tmp_[(size_t)i * 2u + 1u] = r;
    }

    auto clamp16 = [](float v) -> int16_t {
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        int v32 = (int)lrintf(v * 32767.0f);
        if (v32 > 32767) v32 = 32767;
        if (v32 < -32768) v32 = -32768;
        return (int16_t)v32;
    };

    if (rate == S2D_AUDIO_SAMPLE_RATE) {
        for (UINT32 i = 0; i < frames; i++)
            emitFrame(clamp16(resample_tmp_[(size_t)i * 2u]), clamp16(resample_tmp_[(size_t)i * 2u + 1u]));
        return;
    }

    const double ratio = (double)S2D_AUDIO_SAMPLE_RATE / (double)rate;
    const double step = 1.0 / ratio;
    double pos = src_pos_;
    for (;;) {
        long idx = (long)floor(pos);
        if (idx >= (long)frames)
            break;
        double frac = pos - (double)idx;

        auto sampleAt = [&](long k, float& out_l, float& out_r) {
            if (k < 0) {
                if (have_prev_) {
                    out_l = prev_l_; out_r = prev_r_;
                } else {
                    out_l = resample_tmp_[0]; out_r = resample_tmp_[1];
                }
            } else if (k >= (long)frames) {
                out_l = resample_tmp_[(size_t)(frames - 1u) * 2u];
                out_r = resample_tmp_[(size_t)(frames - 1u) * 2u + 1u];
            } else {
                out_l = resample_tmp_[(size_t)k * 2u];
                out_r = resample_tmp_[(size_t)k * 2u + 1u];
            }
        };

        float al, ar, bl, br;
        sampleAt(idx, al, ar);
        sampleAt(idx + 1, bl, br);
        float l = (float)(al + (bl - al) * frac);
        float r = (float)(ar + (br - ar) * frac);
        emitFrame(clamp16(l), clamp16(r));
        pos += step;
    }

    prev_l_ = resample_tmp_[(size_t)(frames - 1u) * 2u];
    prev_r_ = resample_tmp_[(size_t)(frames - 1u) * 2u + 1u];
    have_prev_ = true;
    src_pos_ = pos - (double)frames;
    if (src_pos_ < -2.0)
        src_pos_ = 0.0;
}

bool AudioCapture::initAndCapture() {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool com_ok = SUCCEEDED(hr);
    if (!com_ok && hr != RPC_E_CHANGED_MODE) {
        last_error_ = "CoInitializeEx failed";
        return false;
    }

    IMMDeviceEnumerator* en = nullptr;
    hr = CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                          kIID_IMMDeviceEnumerator, (void**)&en);
    if (FAILED(hr) || !en) {
        last_error_ = "MMDeviceEnumerator unavailable";
        if (com_ok) CoUninitialize();
        return false;
    }

    std::string dev_name;
    IMMDevice* dev = pickRenderDevice(en, device_name_, dev_name);
    en->Release();
    if (!dev) {
        last_error_ = device_name_.empty() ? "No default playback device"
                                           : ("Audio device not found: " + device_name_);
        if (com_ok) CoUninitialize();
        return false;
    }

    IAudioClient* client = nullptr;
    hr = dev->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&client);
    dev->Release();
    if (FAILED(hr) || !client) {
        last_error_ = "IAudioClient activation failed";
        if (com_ok) CoUninitialize();
        return false;
    }

    WAVEFORMATEX* wfx = nullptr;
    hr = client->GetMixFormat(&wfx);
    if (FAILED(hr) || !wfx) {
        client->Release();
        last_error_ = "GetMixFormat failed";
        if (com_ok) CoUninitialize();
        return false;
    }
    src_rate_ = wfx->nSamplesPerSec ? wfx->nSamplesPerSec : 48000;

    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                            2000000, 0, wfx, nullptr);
    if (FAILED(hr)) {
        CoTaskMemFree(wfx);
        client->Release();
        last_error_ = "AudioClient Initialize (loopback) failed";
        if (com_ok) CoUninitialize();
        return false;
    }

    IAudioCaptureClient* capture = nullptr;
    hr = client->GetService(kIID_IAudioCaptureClient, (void**)&capture);
    if (FAILED(hr) || !capture) {
        CoTaskMemFree(wfx);
        client->Release();
        last_error_ = "AudioCaptureClient service failed";
        if (com_ok) CoUninitialize();
        return false;
    }

    hr = client->Start();
    if (FAILED(hr)) {
        capture->Release();
        CoTaskMemFree(wfx);
        client->Release();
        last_error_ = "AudioClient Start failed";
        if (com_ok) CoUninitialize();
        return false;
    }

    std::printf("[audio] Loopback capture: %s (%u Hz, %u ch -> 48000 Hz 16-bit stereo)\n",
                dev_name.empty() ? "default playback device" : dev_name.c_str(),
                (unsigned)src_rate_, (unsigned)wfx->nChannels);
    std::fflush(stdout);

    {
        std::lock_guard<std::mutex> lk(init_mtx_);
        init_ok_ = true;
        init_done_ = true;
    }
    init_cv_.notify_all();

    while (!stop_.load()) {
        Sleep(5);
        UINT32 packet_frames = 0;
        while (!stop_.load() && SUCCEEDED(capture->GetNextPacketSize(&packet_frames)) && packet_frames > 0) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (FAILED(hr))
                break;
            bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
            convertAndEmit(data, frames, silent, wfx);
            capture->ReleaseBuffer(frames);
        }
    }

    client->Stop();
    capture->Release();
    CoTaskMemFree(wfx);
    client->Release();
    if (com_ok)
        CoUninitialize();
    return true;
}
