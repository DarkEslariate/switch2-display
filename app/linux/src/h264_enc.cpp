#include "h264_enc.hpp"
#include "logger.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <dirent.h>
#include <unistd.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>
}

namespace {

void extractSpsPps(const uint8_t* data, size_t size, std::vector<uint8_t>& out_cfg) {
    std::vector<uint8_t> sps, pps;
    size_t i = 0;
    while (i + 4 < size) {
        size_t sc_len = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            sc_len = 3;
        } else if (data[i] == 0 && data[i + 1] == 0 &&
                   data[i + 2] == 0 && data[i + 3] == 1) {
            sc_len = 4;
        }
        if (sc_len == 0) {
            i++;
            continue;
        }
        size_t nal_start = i + sc_len;
        size_t next = nal_start;
        while (next + 3 < size) {
            if (data[next] == 0 && data[next + 1] == 0 &&
                (data[next + 2] == 1 ||
                 (next + 3 < size && data[next + 2] == 0 && data[next + 3] == 1))) {
                break;
            }
            next++;
        }
        if (next + 3 >= size)
            next = size;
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

std::string findRenderNode() {
    // Prefer a non-NVIDIA render node for VAAPI (iHD/radeonsi); fall back to
    // renderD128. When only NVIDIA is present nvidia-vaapi-driver may still
    // service it, otherwise nvenc is attempted next.
    std::string first;
    std::string non_nvidia;
    DIR* d = opendir("/dev/dri");
    if (!d)
        return {};
    while (struct dirent* e = readdir(d)) {
        if (std::strncmp(e->d_name, "renderD", 7) != 0)
            continue;
        std::string path = std::string("/dev/dri/") + e->d_name;
        if (access(path.c_str(), R_OK | W_OK) != 0)
            continue;
        if (first.empty())
            first = path;
        // Check the associated sysfs vendor id.
        std::string base = e->d_name;
        std::string vend_path = "/sys/class/drm/" + base + "/device/vendor";
        FILE* f = std::fopen(vend_path.c_str(), "r");
        bool nvidia = false;
        if (f) {
            char buf[32] = {};
            if (std::fgets(buf, sizeof(buf), f)) {
                if (std::strstr(buf, "0x10de"))
                    nvidia = true;
            }
            std::fclose(f);
        }
        if (!nvidia) {
            non_nvidia = path;
            break;
        }
    }
    closedir(d);
    return !non_nvidia.empty() ? non_nvidia : first;
}

bool hasNvidiaDriver() {
    return access("/proc/driver/nvidia/version", R_OK) == 0;
}

std::string avErr(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(err, buf, sizeof(buf));
    return std::string(buf);
}

} // namespace

H264Encoder::~H264Encoder() {
    shutdown();
}

void H264Encoder::shutdown() {
    if (ctx_) {
        avcodec_free_context(&ctx_);
        ctx_ = nullptr;
    }
    if (sw_frame_) {
        av_frame_free(&sw_frame_);
        sw_frame_ = nullptr;
    }
    if (pkt_) {
        av_packet_free(&pkt_);
        pkt_ = nullptr;
    }
    if (hw_frames_ctx_) {
        av_buffer_unref(&hw_frames_ctx_);
        hw_frames_ctx_ = nullptr;
    }
    if (hw_device_ctx_) {
        av_buffer_unref(&hw_device_ctx_);
        hw_device_ctx_ = nullptr;
    }
    initialized_ = false;
    is_hardware_ = false;
    keyframe_req_ = true;
    sent_sps_pps_ = false;
    backend_.clear();
    extradata_sps_pps_.clear();
}

void H264Encoder::forceKeyframe() {
    keyframe_req_ = true;
}

bool H264Encoder::tryInit(const char* name, uint16_t width, uint16_t height,
                          uint32_t fps, uint32_t bitrate_bps) {
    const AVCodec* codec = avcodec_find_encoder_by_name(name);
    if (!codec)
        return false;

    const bool vaapi = (std::strcmp(name, "h264_vaapi") == 0);
    const bool nvenc = (std::strcmp(name, "h264_nvenc") == 0);
    const bool x264 = (std::strcmp(name, "libx264") == 0);

    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx)
        return false;

    AVBufferRef* dev_ctx = nullptr;
    AVBufferRef* frames_ref = nullptr;

    auto fail = [&](const std::string& why) {
        s2d::log("[h264] %s init failed: %s", name, why.c_str());
        if (frames_ref)
            av_buffer_unref(&frames_ref);
        if (dev_ctx)
            av_buffer_unref(&dev_ctx);
        avcodec_free_context(&ctx);
        return false;
    };

    ctx->width = width;
    ctx->height = height;
    ctx->time_base = AVRational{ 1, (int)fps };
    ctx->framerate = AVRational{ (int)fps, 1 };
    ctx->bit_rate = (int64_t)bitrate_bps;
    ctx->rc_max_rate = (int64_t)bitrate_bps;
    ctx->rc_buffer_size = (int)(bitrate_bps / 4u);
    ctx->gop_size = (int)fps;
    ctx->max_b_frames = 0;
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->color_range = AVCOL_RANGE_MPEG;

    if (vaapi) {
        std::string node = findRenderNode();
        int rc = av_hwdevice_ctx_create(&dev_ctx, AV_HWDEVICE_TYPE_VAAPI,
                                        node.empty() ? nullptr : node.c_str(),
                                        nullptr, 0);
        if (rc < 0)
            return fail("no VAAPI device: " + avErr(rc));
        frames_ref = av_hwframe_ctx_alloc(dev_ctx);
        if (!frames_ref)
            return fail("av_hwframe_ctx_alloc failed");
        AVHWFramesContext* fctx = (AVHWFramesContext*)frames_ref->data;
        fctx->format = AV_PIX_FMT_VAAPI;
        fctx->sw_format = AV_PIX_FMT_NV12;
        fctx->width = width;
        fctx->height = height;
        fctx->initial_pool_size = 16;
        rc = av_hwframe_ctx_init(frames_ref);
        if (rc < 0)
            return fail("av_hwframe_ctx_init: " + avErr(rc));
        ctx->pix_fmt = AV_PIX_FMT_VAAPI;
        ctx->hw_device_ctx = av_buffer_ref(dev_ctx);
        ctx->hw_frames_ctx = av_buffer_ref(frames_ref);
        av_opt_set(ctx->priv_data, "async_depth", "1", 0);
        av_opt_set(ctx->priv_data, "rc_mode", "CBR", 0);
        av_opt_set(ctx->priv_data, "profile", "constrained_baseline", 0);
    } else if (nvenc) {
        ctx->pix_fmt = AV_PIX_FMT_NV12;
        // Use the balanced low-latency preset: p1/ull is much too blocky at
        // 1080p120, while p5 still encodes well above 120 fps on modern GPUs.
        av_opt_set(ctx->priv_data, "preset", "p5", 0);
        av_opt_set(ctx->priv_data, "tune", "ll", 0);
        av_opt_set(ctx->priv_data, "rc", "cbr", 0);
        av_opt_set(ctx->priv_data, "zerolatency", "1", 0);
        av_opt_set(ctx->priv_data, "delay", "0", 0);
        av_opt_set(ctx->priv_data, "forced-idr", "1", 0);
        av_opt_set(ctx->priv_data, "b_adapt", "0", 0);
        av_opt_set(ctx->priv_data, "rc-lookahead", "0", 0);
        av_opt_set(ctx->priv_data, "spatial-aq", "1", 0);
        av_opt_set(ctx->priv_data, "aq-strength", "8", 0);
        av_opt_set(ctx->priv_data, "profile", "baseline", 0);
    } else if (x264) {
        ctx->pix_fmt = AV_PIX_FMT_NV12;
        ctx->thread_count = 1;
        av_opt_set(ctx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
        av_opt_set(ctx->priv_data, "profile", "baseline", 0);
        av_opt_set(ctx->priv_data, "x264-params",
                   "repeat-headers=1:scenecut=0:force-cfr=1", 0);
    } else {
        ctx->pix_fmt = AV_PIX_FMT_NV12;
    }

    int rc = avcodec_open2(ctx, codec, nullptr);
    if (rc < 0)
        return fail("avcodec_open2: " + avErr(rc));

    AVFrame* sw_frame = av_frame_alloc();
    if (!sw_frame) {
        avcodec_free_context(&ctx);
        if (frames_ref) av_buffer_unref(&frames_ref);
        if (dev_ctx) av_buffer_unref(&dev_ctx);
        return false;
    }
    sw_frame->format = AV_PIX_FMT_NV12;
    sw_frame->width = width;
    sw_frame->height = height;
    rc = av_frame_get_buffer(sw_frame, 32);
    if (rc < 0) {
        std::string why = "sw frame alloc: " + avErr(rc);
        av_frame_free(&sw_frame);
        avcodec_free_context(&ctx);
        if (frames_ref) av_buffer_unref(&frames_ref);
        if (dev_ctx) av_buffer_unref(&dev_ctx);
        s2d::log("[h264] %s init failed: %s", name, why.c_str());
        return false;
    }

    AVPacket* pkt = av_packet_alloc();
    if (!pkt) {
        av_frame_free(&sw_frame);
        avcodec_free_context(&ctx);
        if (frames_ref) av_buffer_unref(&frames_ref);
        if (dev_ctx) av_buffer_unref(&dev_ctx);
        return false;
    }

    // Commit.
    ctx_ = ctx;
    sw_frame_ = sw_frame;
    pkt_ = pkt;
    hw_device_ctx_ = dev_ctx;
    hw_frames_ctx_ = frames_ref;
    width_ = width;
    height_ = height;
    fps_ = fps;
    is_hardware_ = vaapi || nvenc;
    backend_ = name;
    keyframe_req_ = true;
    sent_sps_pps_ = false;
    extradata_sps_pps_.clear();
    if (ctx_->extradata && ctx_->extradata_size > 0) {
        extractSpsPps(ctx_->extradata, (size_t)ctx_->extradata_size,
                      extradata_sps_pps_);
    }
    s2d::log("[h264] FFmpeg backend %s (%ux%u @ %u, %.2f Mbps, %s)",
             name, (unsigned)width, (unsigned)height, (unsigned)fps,
             (double)bitrate_bps / 1000000.0,
             is_hardware_ ? "hardware" : "software");
    return true;
}

bool H264Encoder::init(uint16_t width, uint16_t height, uint32_t fps,
                       uint32_t bitrate_bps) {
    shutdown();
    width &= ~1u;
    height &= ~1u;
    if (width < 2 || height < 2 || fps == 0)
        return false;
    if (bitrate_bps < 1000000u)
        bitrate_bps = 1000000u;

    std::vector<const char*> candidates;
    if (hasNvidiaDriver()) {
        candidates = { "h264_nvenc", "h264_vaapi", "libx264" };
    } else {
        candidates = { "h264_vaapi", "h264_nvenc", "libx264" };
    }

    for (const char* name : candidates) {
        if (tryInit(name, width, height, fps, bitrate_bps)) {
            initialized_ = true;
            return true;
        }
    }
    shutdown();
    return false;
}

void H264Encoder::collectSeqHeader(std::vector<uint8_t>& out_au,
                                   std::vector<uint8_t>& out_sps_pps) {
    if (sent_sps_pps_ || out_au.empty())
        return;
    if (!extradata_sps_pps_.empty()) {
        out_sps_pps = extradata_sps_pps_;
        sent_sps_pps_ = true;
    } else {
        extractSpsPps(out_au.data(), out_au.size(), out_sps_pps);
        if (!out_sps_pps.empty())
            sent_sps_pps_ = true;
    }
}

bool H264Encoder::drainPackets(std::vector<uint8_t>& out_au) {
    if (!ctx_ || !pkt_)
        return false;
    for (;;) {
        av_packet_unref(pkt_);
        int rc = avcodec_receive_packet(ctx_, pkt_);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF)
            return true;
        if (rc < 0) {
            s2d::log("[h264] avcodec_receive_packet failed: %s", avErr(rc).c_str());
            return false;
        }
        if (pkt_->size > 0) {
            const uint8_t* p = pkt_->data;
            out_au.insert(out_au.end(), p, p + pkt_->size);
        }
    }
}

bool H264Encoder::encode(const uint8_t* nv12, size_t nv12_size, uint64_t frame_idx,
                         std::vector<uint8_t>& out_au,
                         std::vector<uint8_t>& out_sps_pps) {
    out_au.clear();
    out_sps_pps.clear();
    if (!initialized_ || !ctx_ || !sw_frame_)
        return false;
    size_t expected = (size_t)width_ * (size_t)height_ * 3u / 2u;
    if (nv12_size < expected)
        return false;

    int rc = av_frame_make_writable(sw_frame_);
    if (rc < 0) {
        s2d::log("[h264] av_frame_make_writable failed: %s", avErr(rc).c_str());
        return false;
    }
    // Copy NV12 into the (possibly padded) AVFrame.
    for (int y = 0; y < (int)height_; y++) {
        std::memcpy(sw_frame_->data[0] + (size_t)y * (size_t)sw_frame_->linesize[0],
                    nv12 + (size_t)y * (size_t)width_, (size_t)width_);
    }
    const uint8_t* uv_src = nv12 + (size_t)width_ * (size_t)height_;
    for (int y = 0; y < (int)(height_ / 2); y++) {
        std::memcpy(sw_frame_->data[1] + (size_t)y * (size_t)sw_frame_->linesize[1],
                    uv_src + (size_t)y * (size_t)width_, (size_t)width_);
    }
    sw_frame_->pts = (int64_t)frame_idx;

    AVFrame* send_frame = sw_frame_;
    AVFrame* hw_frame = nullptr;

    if (ctx_->pix_fmt == AV_PIX_FMT_VAAPI) {
        if (!ctx_->hw_frames_ctx || !hw_frames_ctx_)
            return false;
        hw_frame = av_frame_alloc();
        if (!hw_frame)
            return false;
        hw_frame->format = AV_PIX_FMT_VAAPI;
        hw_frame->width = width_;
        hw_frame->height = height_;
        if (av_hwframe_get_buffer(ctx_->hw_frames_ctx, hw_frame, 0) < 0) {
            av_frame_free(&hw_frame);
            return false;
        }
        rc = av_hwframe_transfer_data(hw_frame, sw_frame_, 0);
        if (rc < 0) {
            s2d::log("[h264] VAAPI upload failed: %s", avErr(rc).c_str());
            av_frame_free(&hw_frame);
            return false;
        }
        hw_frame->pts = (int64_t)frame_idx;
        send_frame = hw_frame;
    }

    if (keyframe_req_) {
        send_frame->pict_type = AV_PICTURE_TYPE_I;
        keyframe_req_ = false;
    } else {
        send_frame->pict_type = AV_PICTURE_TYPE_NONE;
    }

    rc = avcodec_send_frame(ctx_, send_frame);
    if (rc == AVERROR(EAGAIN)) {
        std::vector<uint8_t> discard;
        if (!drainPackets(discard)) {
            if (hw_frame) av_frame_free(&hw_frame);
            return false;
        }
        rc = avcodec_send_frame(ctx_, send_frame);
    }
    if (hw_frame)
        av_frame_free(&hw_frame);
    if (rc < 0) {
        s2d::log("[h264] avcodec_send_frame failed: %s", avErr(rc).c_str());
        return false;
    }

    if (!drainPackets(out_au))
        return false;
    collectSeqHeader(out_au, out_sps_pps);
    return true;
}
