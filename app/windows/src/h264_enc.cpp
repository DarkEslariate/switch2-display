#include "h264_enc.hpp"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <intrin.h>
#include <cstdio>
#include <cstring>

static inline LONGLONG h264QpcNow() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static const GUID IID_ICodecAPI_local = { 0x901db4c7, 0x31ce, 0x41a2, { 0x85,0xdc, 0x8f,0xa0,0xbf,0x41,0xb8,0xda } };

static void extractSpsPps(const uint8_t* data, size_t size, std::vector<uint8_t>& out_cfg) {
    std::vector<uint8_t> sps, pps;
    size_t i = 0;
    while (i + 4 < size) {
        size_t sc_len = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) sc_len = 3;
        else if (i + 4 < size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) sc_len = 4;
        if (sc_len == 0) {
            i++;
            continue;
        }
        size_t nal_start = i + sc_len;
        size_t next = nal_start;
        while (next + 3 < size) {
            if (data[next] == 0 && data[next + 1] == 0 &&
                (data[next + 2] == 1 || (next + 3 < size && data[next + 2] == 0 && data[next + 3] == 1))) {
                break;
            }
            next++;
        }
        if (next + 3 >= size) next = size;
        if (nal_start < next) {
            uint8_t nal_type = data[nal_start] & 0x1Fu;
            static const uint8_t sc4[4] = { 0, 0, 0, 1 };
            if (nal_type == 7 && sps.empty()) {
                sps.insert(sps.end(), sc4, sc4 + 4);
                sps.insert(sps.end(), data + nal_start, data + next);
            } else if (nal_type == 8 && pps.empty()) {
                pps.insert(pps.end(), sc4, sc4 + 4);
                pps.insert(pps.end(), data + nal_start, data + next);
            }
        }
        i = next;
    }
    if (!sps.empty() && !pps.empty()) {
        out_cfg = sps;
        out_cfg.insert(out_cfg.end(), pps.begin(), pps.end());
    }
}

H264Encoder::~H264Encoder() {
    shutdown();
}

void H264Encoder::shutdown() {
    if (pending_in_) {
        pending_in_->Release();
        pending_in_ = nullptr;
    }
    if (evgen_) {
        evgen_->Release();
        evgen_ = nullptr;
    }
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_->Release();
        mft_ = nullptr;
    }
    if (mf_started_) {
        MFShutdown();
        mf_started_ = false;
    }
    seq_hdr_.clear();
    sent_seq_hdr_ = false;
    initialized_ = false;
    is_hardware_ = false;
    is_async_ = false;
    need_input_ = true;
}

void H264Encoder::forceKeyframe() {
    keyframe_req_ = true;
}

bool H264Encoder::tryActivateMft(IMFActivate* activate, bool hardware_hint,
                                 uint16_t width, uint16_t height,
                                 uint32_t fps, uint32_t bitrate_bps) {
    activate->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);

    IMFTransform* mft = nullptr;
    if (FAILED(activate->ActivateObject(IID_PPV_ARGS(&mft))) || !mft)
        return false;

    bool is_async = false;
    IMFAttributes* attrs = nullptr;
    if (SUCCEEDED(mft->GetAttributes(&attrs)) && attrs) {
        UINT32 async_flag = 0;
        if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &async_flag)) && async_flag)
            is_async = true;
        attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
        attrs->Release();
    }

    IMFMediaEventGenerator* evgen = nullptr;
    if (is_async) {
        if (FAILED(mft->QueryInterface(IID_PPV_ARGS(&evgen))) || !evgen) {
            mft->Release();
            return false;
        }
    }

    ICodecAPI* capi = nullptr;
    if (SUCCEEDED(mft->QueryInterface(IID_ICodecAPI_local, reinterpret_cast<void**>(&capi))) && capi) {
        VARIANT v;
        v.vt = VT_BOOL; v.boolVal = VARIANT_TRUE;
        capi->SetValue(&CODECAPI_AVLowLatencyMode, &v);
        capi->SetValue(&CODECAPI_AVEncCommonLowLatency, &v);

        v.vt = VT_UI4; v.ulVal = eAVEncCommonRateControlMode_CBR;
        capi->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);

        v.vt = VT_UI4; v.ulVal = bitrate_bps;
        capi->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);
        capi->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);

        v.vt = VT_UI4; v.ulVal = bitrate_bps / 4u;
        capi->SetValue(&CODECAPI_AVEncCommonBufferSize, &v);

        v.vt = VT_UI4; v.ulVal = 0;
        capi->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);

        v.vt = VT_UI4; v.ulVal = fps;
        capi->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);

        v.vt = VT_UI4; v.ulVal = 1;
        capi->SetValue(&CODECAPI_AVEncNumWorkerThreads, &v);
        capi->Release();
    }

    IMFMediaType* out_mt = nullptr;
    MFCreateMediaType(&out_mt);
    out_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    out_mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    out_mt->SetUINT32(MF_MT_AVG_BITRATE, bitrate_bps);
    MFSetAttributeSize(out_mt, MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(out_mt, MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(out_mt, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    out_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    out_mt->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Base);

    HRESULT hr = mft->SetOutputType(0, out_mt, 0);
    if (FAILED(hr)) {
        out_mt->DeleteItem(MF_MT_MPEG2_PROFILE);
        hr = mft->SetOutputType(0, out_mt, 0);
    }
    out_mt->Release();
    if (FAILED(hr)) {
        if (evgen) evgen->Release();
        mft->Release();
        return false;
    }

    IMFMediaType* in_mt = nullptr;
    MFCreateMediaType(&in_mt);
    in_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    in_mt->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(in_mt, MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(in_mt, MF_MT_FRAME_RATE, fps, 1);
    MFSetAttributeRatio(in_mt, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    in_mt->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);

    hr = mft->SetInputType(0, in_mt, 0);
    in_mt->Release();
    if (FAILED(hr)) {
        if (evgen) evgen->Release();
        mft->Release();
        return false;
    }

    IMFMediaType* cur_out = nullptr;
    if (SUCCEEDED(mft->GetOutputCurrentType(0, &cur_out)) && cur_out) {
        UINT32 seq_sz = 0;
        if (SUCCEEDED(cur_out->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &seq_sz)) && seq_sz > 0) {
            seq_hdr_.resize(seq_sz);
            if (FAILED(cur_out->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, seq_hdr_.data(), seq_sz, &seq_sz)))
                seq_hdr_.clear();
        }
        cur_out->Release();
    }

    mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);

    mft_ = mft;
    evgen_ = evgen;
    is_async_ = is_async;
    is_hardware_ = hardware_hint;
    need_input_ = true;
    pending_in_ = nullptr;
    return true;
}

bool H264Encoder::init(uint16_t width, uint16_t height, uint32_t fps, uint32_t bitrate_bps) {
    shutdown();
    width_ = width;
    height_ = height;
    fps_ = fps;

    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE)))
        return false;
    mf_started_ = true;

    MFT_REGISTER_TYPE_INFO in_info  = { MFMediaType_Video, MFVideoFormat_NV12 };
    MFT_REGISTER_TYPE_INFO out_info = { MFMediaType_Video, MFVideoFormat_H264 };

    IMFActivate** activates = nullptr;
    UINT32 count = 0;

    UINT32 hw_flags = MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER;
    if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, hw_flags, &in_info, &out_info, &activates, &count))) {
        for (UINT32 i = 0; i < count; i++) {
            if (!mft_ && tryActivateMft(activates[i], true, width, height, fps, bitrate_bps))
                initialized_ = true;
            activates[i]->Release();
        }
        CoTaskMemFree(activates);
        activates = nullptr;
        count = 0;
    }

    if (!initialized_) {
        UINT32 sw_flags = MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER;
        if (SUCCEEDED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, sw_flags, &in_info, &out_info, &activates, &count))) {
            for (UINT32 i = 0; i < count; i++) {
                if (!mft_ && tryActivateMft(activates[i], false, width, height, fps, bitrate_bps))
                    initialized_ = true;
                activates[i]->Release();
            }
            CoTaskMemFree(activates);
        }
    }

    if (!initialized_) {
        shutdown();
        return false;
    }
    return true;
}

void H264Encoder::collectSeqHeader(std::vector<uint8_t>& out_au, std::vector<uint8_t>& out_sps_pps) {
    if (sent_seq_hdr_ || out_au.empty())
        return;
    if (!seq_hdr_.empty()) {
        out_sps_pps = seq_hdr_;
        sent_seq_hdr_ = true;
    } else {
        extractSpsPps(out_au.data(), out_au.size(), out_sps_pps);
        if (!out_sps_pps.empty())
            sent_seq_hdr_ = true;
    }
}

bool H264Encoder::drainOutput(std::vector<uint8_t>& out_au) {
    for (int guard = 0; guard < 8; guard++) {
        MFT_OUTPUT_STREAM_INFO osi = {};
        if (FAILED(mft_->GetOutputStreamInfo(0, &osi)))
            return false;

        IMFMediaBuffer* out_buf = nullptr;
        IMFSample* out_sample = nullptr;
        bool we_alloc = ((osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) == 0);
        if (we_alloc) {
            DWORD sz = osi.cbSize ? osi.cbSize : (DWORD)((size_t)width_ * height_ * 3u / 2u);
            if (FAILED(MFCreateMemoryBuffer(sz, &out_buf)))
                return false;
            if (FAILED(MFCreateSample(&out_sample))) {
                out_buf->Release();
                return false;
            }
            out_sample->AddBuffer(out_buf);
            out_buf->Release();
        }

        MFT_OUTPUT_DATA_BUFFER odb = {};
        odb.dwStreamID = 0;
        odb.pSample = out_sample;
        DWORD status = 0;

        HRESULT hr = mft_->ProcessOutput(0, 1, &odb, &status);
        if (odb.pEvents) odb.pEvents->Release();

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (out_sample) out_sample->Release();
            return true;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (out_sample) out_sample->Release();
            IMFMediaType* new_mt = nullptr;
            if (SUCCEEDED(mft_->GetOutputAvailableType(0, 0, &new_mt)) && new_mt) {
                mft_->SetOutputType(0, new_mt, 0);
                new_mt->Release();
            }
            continue;
        }
        if (FAILED(hr)) {
            if (out_sample) out_sample->Release();
            return false;
        }

        IMFSample* got_sample = odb.pSample ? odb.pSample : out_sample;
        if (got_sample) {
            IMFMediaBuffer* contig = nullptr;
            if (SUCCEEDED(got_sample->ConvertToContiguousBuffer(&contig)) && contig) {
                BYTE* op = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(contig->Lock(&op, nullptr, &len)) && len > 0) {
                    out_au.insert(out_au.end(), op, op + len);
                    contig->Unlock();
                }
                contig->Release();
            }
            got_sample->Release();
        }
        if (out_sample && out_sample != odb.pSample)
            out_sample->Release();
        return true;
    }
    return true;
}

bool H264Encoder::pumpAsync(std::vector<uint8_t>& out_au, int max_wait_ms, bool stop_when_input_free) {
    if (!is_async_ || !evgen_)
        return true;
    LARGE_INTEGER qpf;
    QueryPerformanceFrequency(&qpf);
    LONGLONG deadline = h264QpcNow() + (LONGLONG)max_wait_ms * qpf.QuadPart / 1000;
    for (;;) {
        IMFMediaEvent* ev = nullptr;
        HRESULT hr = evgen_->GetEvent(MF_EVENT_FLAG_NO_WAIT, &ev);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) {
            if (stop_when_input_free && need_input_ && !pending_in_)
                return true;
            if (h264QpcNow() >= deadline)
                break;
            for (int i = 0; i < 64; i++)
                _mm_pause();
            continue;
        }
        if (FAILED(hr))
            return false;

        MediaEventType met = MEUnknown;
        ev->GetType(&met);
        HRESULT ev_status = S_OK;
        ev->GetStatus(&ev_status);
        ev->Release();
        if (FAILED(ev_status))
            return false;

        if (met == METransformNeedInput) {
            need_input_ = true;
            if (pending_in_) {
                pending_in_->Release();
                pending_in_ = nullptr;
            }
        } else if (met == METransformHaveOutput) {
            if (!drainOutput(out_au))
                return false;
            if (!stop_when_input_free)
                return true;
        }
        if (stop_when_input_free && need_input_ && !pending_in_)
            return true;
    }
    return true;
}

bool H264Encoder::encode(const uint8_t* nv12, size_t nv12_size, uint64_t frame_idx,
                         std::vector<uint8_t>& out_au,
                         std::vector<uint8_t>& out_sps_pps) {
    out_au.clear();
    out_sps_pps.clear();
    if (!initialized_ || !mft_)
        return false;

    if (keyframe_req_) {
        ICodecAPI* capi = nullptr;
        if (SUCCEEDED(mft_->QueryInterface(IID_ICodecAPI_local, reinterpret_cast<void**>(&capi))) && capi) {
            VARIANT v;
            v.vt = VT_UI4; v.ulVal = 1;
            capi->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
            capi->Release();
        }
        keyframe_req_ = false;
    }

    IMFMediaBuffer* in_buf = nullptr;
    if (FAILED(MFCreateMemoryBuffer((DWORD)nv12_size, &in_buf)))
        return false;

    BYTE* ptr = nullptr;
    if (SUCCEEDED(in_buf->Lock(&ptr, nullptr, nullptr))) {
        std::memcpy(ptr, nv12, nv12_size);
        in_buf->Unlock();
        in_buf->SetCurrentLength((DWORD)nv12_size);
    }

    IMFSample* in_sample = nullptr;
    MFCreateSample(&in_sample);
    in_sample->AddBuffer(in_buf);
    LONGLONG dur = 10000000LL / (LONGLONG)fps_;
    in_sample->SetSampleTime((LONGLONG)frame_idx * dur);
    in_sample->SetSampleDuration(dur);
    in_buf->Release();

    if (is_async_) {
        if (!need_input_ || pending_in_) {
            std::vector<uint8_t> discard;
            if (!pumpAsync(discard, 10, true)) {
                in_sample->Release();
                return false;
            }
        }
        if (pending_in_) {
            in_sample->Release();
            collectSeqHeader(out_au, out_sps_pps);
            return true;
        }

        HRESULT hr = mft_->ProcessInput(0, in_sample, 0);
        if (hr == MF_E_NOTACCEPTING) {
            std::vector<uint8_t> discard;
            if (!pumpAsync(discard, 10, true)) {
                in_sample->Release();
                return false;
            }
            if (!pending_in_) {
                hr = mft_->ProcessInput(0, in_sample, 0);
            } else {
                hr = MF_E_NOTACCEPTING;
            }
        }
        if (FAILED(hr)) {
            in_sample->Release();
            collectSeqHeader(out_au, out_sps_pps);
            return true;
        }
        pending_in_ = in_sample;
        need_input_ = false;
        if (!pumpAsync(out_au, 10, false))
            return false;
        collectSeqHeader(out_au, out_sps_pps);
        return true;
    }

    HRESULT hr = mft_->ProcessInput(0, in_sample, 0);
    in_sample->Release();
    if (FAILED(hr))
        return false;

    MFT_OUTPUT_STREAM_INFO osi = {};
    if (FAILED(mft_->GetOutputStreamInfo(0, &osi)))
        return false;

    for (;;) {
        IMFMediaBuffer* out_buf = nullptr;
        IMFSample* out_sample = nullptr;
        bool we_alloc = ((osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) == 0);
        if (we_alloc) {
            DWORD sz = osi.cbSize ? osi.cbSize : (DWORD)((size_t)width_ * height_ * 3u / 2u);
            if (FAILED(MFCreateMemoryBuffer(sz, &out_buf)))
                return false;
            MFCreateSample(&out_sample);
            out_sample->AddBuffer(out_buf);
            out_buf->Release();
        }

        MFT_OUTPUT_DATA_BUFFER odb = {};
        odb.dwStreamID = 0;
        odb.pSample = out_sample;
        DWORD status = 0;

        hr = mft_->ProcessOutput(0, 1, &odb, &status);
        if (odb.pEvents) odb.pEvents->Release();

        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            if (out_sample) out_sample->Release();
            break;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            if (out_sample) out_sample->Release();
            IMFMediaType* new_mt = nullptr;
            if (SUCCEEDED(mft_->GetOutputAvailableType(0, 0, &new_mt)) && new_mt) {
                mft_->SetOutputType(0, new_mt, 0);
                new_mt->Release();
            }
            continue;
        }
        if (FAILED(hr)) {
            if (out_sample) out_sample->Release();
            return false;
        }

        IMFSample* got_sample = odb.pSample ? odb.pSample : out_sample;
        if (got_sample) {
            IMFMediaBuffer* contig = nullptr;
            if (SUCCEEDED(got_sample->ConvertToContiguousBuffer(&contig)) && contig) {
                BYTE* op = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(contig->Lock(&op, nullptr, &len)) && len > 0) {
                    out_au.insert(out_au.end(), op, op + len);
                    contig->Unlock();
                }
                contig->Release();
            }
            got_sample->Release();
        }
        if (out_sample && out_sample != odb.pSample)
            out_sample->Release();
        break;
    }

    collectSeqHeader(out_au, out_sps_pps);
    return true;
}
