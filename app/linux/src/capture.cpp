#include "capture.hpp"
#include "logger.hpp"
#include "protocol.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include <emmintrin.h>

#include <dbus/dbus.h>
#include <glob.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <xf86drm.h>
#include <xf86drmMode.h>

#include <pipewire/pipewire.h>
#include <pipewire/thread-loop.h>
#include <pipewire/stream.h>
#include <spa/param/video/raw.h>
#include <spa/param/video/raw-utils.h>
#include <spa/pod/builder.h>
#include <spa/pod/vararg.h>
#include <spa/utils/hook.h>

static inline uint8_t clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

namespace {

class RowPool {
public:
    using JobFn = void(*)(void* ctx, int begin_pair, int end_pair);

    static RowPool& get() {
        static RowPool pool;
        return pool;
    }

    void run(int total_pairs, JobFn fn, void* ctx) {
        int nt = (int)workers_.size() + 1;
        if (total_pairs < 64 || nt <= 1) {
            fn(ctx, 0, total_pairs);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            fn_ = fn;
            ctx_ = ctx;
            total_pairs_ = total_pairs;
            nt_ = nt;
            remaining_.store((int)workers_.size(), std::memory_order_release);
            gen_++;
            cv_.notify_all();
        }
        int chunk = (total_pairs + nt - 1) / nt;
        int end0 = std::min(chunk, total_pairs);
        fn(ctx, 0, end0);
        std::unique_lock<std::mutex> lk(mu_);
        done_cv_.wait(lk, [&] { return remaining_.load(std::memory_order_acquire) == 0; });
        fn_ = nullptr;
        ctx_ = nullptr;
    }

private:
    RowPool() {
        unsigned hc = std::thread::hardware_concurrency();
        int n = (int)std::min<unsigned>(hc ? hc : 4u, 8u) - 1;
        for (int i = 0; i < n; i++)
            workers_.emplace_back([this, i] { worker(i); });
    }

    ~RowPool() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
            gen_++;
        }
        cv_.notify_all();
        for (auto& t : workers_) {
            if (t.joinable())
                t.join();
        }
    }

    void worker(int idx) {
        uint64_t seen = 0;
        for (;;) {
            JobFn fn = nullptr;
            void* ctx = nullptr;
            int total = 0;
            int nt = 1;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [&] { return gen_ != seen || stop_; });
                if (stop_)
                    return;
                seen = gen_;
                fn = fn_;
                ctx = ctx_;
                total = total_pairs_;
                nt = nt_;
            }
            int chunk = (total + nt - 1) / nt;
            int begin = (idx + 1) * chunk;
            int end = std::min(begin + chunk, total);
            if (fn && begin < end)
                fn(ctx, begin, end);
            if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lk(mu_);
                done_cv_.notify_one();
            }
        }
    }

    std::vector<std::thread> workers_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    JobFn fn_ = nullptr;
    void* ctx_ = nullptr;
    int total_pairs_ = 0;
    int nt_ = 1;
    uint64_t gen_ = 0;
    bool stop_ = false;
    std::atomic<int> remaining_{0};
};

#ifdef __SSE2__
static inline void bgraRowToY_sse2(const uint8_t* row, uint8_t* y_out, int count,
                                   int cr, int cg, int cb, int round, int add) {
    const __m128i maskFF = _mm_set1_epi32(0xFF);
    const __m128i cRG = _mm_set1_epi32((cg << 16) | cr);
    const __m128i cB = _mm_set1_epi32(cb);
    const __m128i vround = _mm_set1_epi32(round);
    const __m128i vadd = _mm_set1_epi32(add);
    const __m128i zero = _mm_setzero_si128();

    int x = 0;
    for (; x + 8 <= count; x += 8) {
        __m128i p0 = _mm_loadu_si128((const __m128i*)(row + (size_t)x * 4));
        __m128i p1 = _mm_loadu_si128((const __m128i*)(row + (size_t)x * 4 + 16));

        __m128i b0 = _mm_and_si128(p0, maskFF);
        __m128i g0 = _mm_and_si128(_mm_srli_epi32(p0, 8), maskFF);
        __m128i r0 = _mm_and_si128(_mm_srli_epi32(p0, 16), maskFF);
        __m128i b1 = _mm_and_si128(p1, maskFF);
        __m128i g1 = _mm_and_si128(_mm_srli_epi32(p1, 8), maskFF);
        __m128i r1 = _mm_and_si128(_mm_srli_epi32(p1, 16), maskFF);

        __m128i b16 = _mm_packs_epi32(b0, b1);
        __m128i g16 = _mm_packs_epi32(g0, g1);
        __m128i r16 = _mm_packs_epi32(r0, r1);

        __m128i rg_lo = _mm_unpacklo_epi16(r16, g16);
        __m128i rg_hi = _mm_unpackhi_epi16(r16, g16);
        __m128i bz_lo = _mm_unpacklo_epi16(b16, zero);
        __m128i bz_hi = _mm_unpackhi_epi16(b16, zero);

        __m128i ylo = _mm_add_epi32(_mm_madd_epi16(rg_lo, cRG), _mm_madd_epi16(bz_lo, cB));
        __m128i yhi = _mm_add_epi32(_mm_madd_epi16(rg_hi, cRG), _mm_madd_epi16(bz_hi, cB));
        ylo = _mm_add_epi32(_mm_srli_epi32(_mm_add_epi32(ylo, vround), 10), vadd);
        yhi = _mm_add_epi32(_mm_srli_epi32(_mm_add_epi32(yhi, vround), 10), vadd);

        __m128i y16 = _mm_packs_epi32(ylo, yhi);
        __m128i y8 = _mm_packus_epi16(y16, y16);
        _mm_storel_epi64((__m128i*)(y_out + x), y8);
    }
    for (; x < count; x++) {
        const uint8_t* p = row + (size_t)x * 4;
        int v = ((cr * p[2] + cg * p[1] + cb * p[0] + round) >> 10) + add;
        y_out[x] = clamp_u8(v);
    }
}

static inline void bgraRowsToUv_sse2(const uint8_t* row0, const uint8_t* row1, uint8_t* uv_out,
                                     int count, int ucr, int ucg, int ucb,
                                     int vcr, int vcg, int vcb) {
    auto packC = [](int lo, int hi) -> int {
        return (int)((uint32_t)(uint16_t)(int16_t)lo |
                     ((uint32_t)(uint16_t)(int16_t)hi << 16));
    };
    const __m128i cRG_U = _mm_set1_epi32(packC(ucr, ucg));
    const __m128i cB_U = _mm_set1_epi32(packC(ucb, 0));
    const __m128i cRG_V = _mm_set1_epi32(packC(vcr, vcg));
    const __m128i cB_V = _mm_set1_epi32(packC(vcb, 0));
    const __m128i maskFF = _mm_set1_epi32(0xFF);
    const __m128i vround = _mm_set1_epi32(512);
    const __m128i vadd = _mm_set1_epi32(128);
    const __m128i zero = _mm_setzero_si128();

    int x = 0;
    for (; x + 8 <= count; x += 8) {
        __m128i a0 = _mm_loadu_si128((const __m128i*)(row0 + (size_t)x * 4));
        __m128i a1 = _mm_loadu_si128((const __m128i*)(row0 + (size_t)x * 4 + 16));
        __m128i b0 = _mm_loadu_si128((const __m128i*)(row1 + (size_t)x * 4));
        __m128i b1 = _mm_loadu_si128((const __m128i*)(row1 + (size_t)x * 4 + 16));

        __m128i v0 = _mm_avg_epu8(a0, b0);
        __m128i v1 = _mm_avg_epu8(a1, b1);
        __m128i s0 = _mm_shuffle_epi32(v0, _MM_SHUFFLE(2, 3, 0, 1));
        __m128i s1 = _mm_shuffle_epi32(v1, _MM_SHUFFLE(2, 3, 0, 1));
        __m128i h0 = _mm_avg_epu8(v0, s0);
        __m128i h1 = _mm_avg_epu8(v1, s1);
        __m128i c0 = _mm_shuffle_epi32(h0, _MM_SHUFFLE(2, 2, 2, 0));
        __m128i c1 = _mm_shuffle_epi32(h1, _MM_SHUFFLE(2, 2, 2, 0));
        __m128i avg = _mm_unpacklo_epi64(c0, c1);

        __m128i bch = _mm_and_si128(avg, maskFF);
        __m128i gch = _mm_and_si128(_mm_srli_epi32(avg, 8), maskFF);
        __m128i rch = _mm_and_si128(_mm_srli_epi32(avg, 16), maskFF);

        __m128i b16 = _mm_packs_epi32(bch, bch);
        __m128i g16 = _mm_packs_epi32(gch, gch);
        __m128i r16 = _mm_packs_epi32(rch, rch);
        __m128i rg = _mm_unpacklo_epi16(r16, g16);
        __m128i bz = _mm_unpacklo_epi16(b16, zero);

        __m128i u32 = _mm_add_epi32(_mm_madd_epi16(rg, cRG_U), _mm_madd_epi16(bz, cB_U));
        __m128i v32 = _mm_add_epi32(_mm_madd_epi16(rg, cRG_V), _mm_madd_epi16(bz, cB_V));
        u32 = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(u32, vround), 10), vadd);
        v32 = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(v32, vround), 10), vadd);

        __m128i u16 = _mm_packs_epi32(u32, zero);
        __m128i v16 = _mm_packs_epi32(v32, zero);
        __m128i u8 = _mm_packus_epi16(u16, u16);
        __m128i v8 = _mm_packus_epi16(v16, v16);
        __m128i uv = _mm_unpacklo_epi8(u8, v8);
        _mm_storel_epi64((__m128i*)(uv_out + x), uv);
    }
    for (; x + 1 < count; x += 2) {
        const uint8_t* p00 = row0 + (size_t)x * 4;
        const uint8_t* p01 = row0 + (size_t)(x + 1) * 4;
        const uint8_t* p10 = row1 + (size_t)x * 4;
        const uint8_t* p11 = row1 + (size_t)(x + 1) * 4;
        int r_avg = (p00[2] + p01[2] + p10[2] + p11[2] + 2) >> 2;
        int g_avg = (p00[1] + p01[1] + p10[1] + p11[1] + 2) >> 2;
        int b_avg = (p00[0] + p01[0] + p10[0] + p11[0] + 2) >> 2;
        int u = ((ucr * r_avg + ucg * g_avg + ucb * b_avg + 512) >> 10) + 128;
        int v = ((vcr * r_avg + vcg * g_avg + vcb * b_avg + 512) >> 10) + 128;
        uv_out[x] = clamp_u8(u);
        uv_out[x + 1] = clamp_u8(v);
    }
}
#endif

struct Nv12TaskCtx {
    const uint8_t* bgra;
    uint8_t* y_plane;
    uint8_t* uv_plane;
    int src_w, src_h, dst_w, dst_h, src_pitch;
    bool same_size;
    bool limited;
};

static void nv12JobRange(void* vctx, int pair_begin, int pair_end) {
    Nv12TaskCtx* c = (Nv12TaskCtx*)vctx;
    const int cr = c->limited ? 187 : 218;
    const int cg = c->limited ? 629 : 732;
    const int cb = c->limited ? 63 : 74;
    const int add = c->limited ? 16 : 0;
    const int round = 512;
    const int ucr = c->limited ? -103 : -117;
    const int ucg = c->limited ? -347 : -395;
    const int ucb = c->limited ? 450 : 512;
    const int vcr = c->limited ? 450 : 512;
    const int vcg = c->limited ? -409 : -465;
    const int vcb = c->limited ? -41 : -47;
    const int src_w = c->src_w, src_h = c->src_h;
    const int dst_w = c->dst_w, dst_h = c->dst_h;
    const int src_pitch = c->src_pitch;
    const bool fast = c->same_size && (dst_w & 7) == 0;

    for (int pair = pair_begin; pair < pair_end; pair++) {
        int y = pair * 2;
        if (y >= dst_h)
            break;
        int yb = (y + 1 < dst_h) ? (y + 1) : y;
        int sy0 = c->same_size ? y : (int)((int64_t)y * src_h / dst_h);
        int sy1 = c->same_size ? yb : (int)((int64_t)yb * src_h / dst_h);
        if (sy0 >= src_h) sy0 = src_h - 1;
        if (sy1 >= src_h) sy1 = src_h - 1;

        const uint8_t* row0 = c->bgra + (size_t)sy0 * src_pitch;
        const uint8_t* row1 = c->bgra + (size_t)sy1 * src_pitch;
        uint8_t* y0_out = c->y_plane + (size_t)y * dst_w;
        uint8_t* y1_out = c->y_plane + (size_t)yb * dst_w;
        uint8_t* uv_out = c->uv_plane + (size_t)(y >> 1) * dst_w;

#ifdef __SSE2__
        if (fast) {
            bgraRowToY_sse2(row0, y0_out, dst_w, cr, cg, cb, round, add);
            bgraRowToY_sse2(row1, y1_out, dst_w, cr, cg, cb, round, add);
            bgraRowsToUv_sse2(row0, row1, uv_out, dst_w, ucr, ucg, ucb, vcr, vcg, vcb);
            continue;
        }
#endif

        for (int x = 0; x < dst_w; x += 2) {
            int sx0 = c->same_size ? x : (int)((int64_t)x * src_w / dst_w);
            int sx1 = c->same_size ? (x + 1) : (int)((int64_t)(x + 1) * src_w / dst_w);
            if (sx0 >= src_w) sx0 = src_w - 1;
            if (sx1 >= src_w) sx1 = src_w - 1;

            const uint8_t* p00 = row0 + (size_t)sx0 * 4;
            const uint8_t* p01 = row0 + (size_t)sx1 * 4;
            const uint8_t* p10 = row1 + (size_t)sx0 * 4;
            const uint8_t* p11 = row1 + (size_t)sx1 * 4;

            int b00 = p00[0], g00 = p00[1], r00 = p00[2];
            int b01 = p01[0], g01 = p01[1], r01 = p01[2];
            int b10 = p10[0], g10 = p10[1], r10 = p10[2];
            int b11 = p11[0], g11 = p11[1], r11 = p11[2];

            y0_out[x] = clamp_u8(((cr * r00 + cg * g00 + cb * b00 + round) >> 10) + add);
            if (x + 1 < dst_w)
                y0_out[x + 1] = clamp_u8(((cr * r01 + cg * g01 + cb * b01 + round) >> 10) + add);
            y1_out[x] = clamp_u8(((cr * r10 + cg * g10 + cb * b10 + round) >> 10) + add);
            if (x + 1 < dst_w)
                y1_out[x + 1] = clamp_u8(((cr * r11 + cg * g11 + cb * b11 + round) >> 10) + add);

            int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
            int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
            int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;
            int u = ((ucr * r_avg + ucg * g_avg + ucb * b_avg + round) >> 10) + 128;
            int v = ((vcr * r_avg + vcg * g_avg + vcb * b_avg + round) >> 10) + 128;
            uv_out[x] = clamp_u8(u);
            if (x + 1 < dst_w)
                uv_out[x + 1] = clamp_u8(v);
        }
    }
}

// ---------------------------------------------------------------------------
// PipeWire / xdg-desktop-portal ScreenCast capture
// ---------------------------------------------------------------------------

constexpr const char* kPortalService = "org.freedesktop.portal.Desktop";
constexpr const char* kPortalPath = "/org/freedesktop/portal/desktop";
constexpr const char* kScreenCastIface = "org.freedesktop.portal.ScreenCast";
constexpr const char* kRequestIface = "org.freedesktop.portal.Request";
constexpr const char* kSessionIface = "org.freedesktop.portal.Session";

void appendDictString(DBusMessageIter* dict, const char* key, const char* value) {
    DBusMessageIter entry, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "s", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_STRING, &value);
    dbus_message_iter_close_container(&entry, &var);
    dbus_message_iter_close_container(dict, &entry);
}

void appendDictUint32(DBusMessageIter* dict, const char* key, uint32_t value) {
    DBusMessageIter entry, var;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "u", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_UINT32, &value);
    dbus_message_iter_close_container(&entry, &var);
    dbus_message_iter_close_container(dict, &entry);
}

void appendDictBool(DBusMessageIter* dict, const char* key, bool value) {
    DBusMessageIter entry, var;
    dbus_bool_t b = value ? TRUE : FALSE;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, nullptr, &entry);
    dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key);
    dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, "b", &var);
    dbus_message_iter_append_basic(&var, DBUS_TYPE_BOOLEAN, &b);
    dbus_message_iter_close_container(&entry, &var);
    dbus_message_iter_close_container(dict, &entry);
}

// Extract a string (or object path) value from the results dict of an
// org.freedesktop.portal.Request::Response signal: (u response, a{sv} results).
bool getResponseResultString(DBusMessage* msg, const char* key, std::string& out) {
    DBusMessageIter it;
    if (!dbus_message_iter_init(msg, &it))
        return false;
    if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32)
        return false;
    if (!dbus_message_iter_next(&it) ||
        dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY)
        return false;

    DBusMessageIter results;
    dbus_message_iter_recurse(&it, &results);
    while (dbus_message_iter_get_arg_type(&results) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter entry;
        dbus_message_iter_recurse(&results, &entry);
        if (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
            const char* k = nullptr;
            dbus_message_iter_get_basic(&entry, &k);
            if (k && std::strcmp(k, key) == 0 && dbus_message_iter_next(&entry) &&
                dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
                DBusMessageIter var;
                dbus_message_iter_recurse(&entry, &var);
                int t = dbus_message_iter_get_arg_type(&var);
                if (t == DBUS_TYPE_STRING || t == DBUS_TYPE_OBJECT_PATH) {
                    const char* v = nullptr;
                    dbus_message_iter_get_basic(&var, &v);
                    if (v) {
                        out = v;
                        return true;
                    }
                }
            }
        }
        dbus_message_iter_next(&results);
    }
    return false;
}

} // namespace

class PortalCapture {
public:
    PortalCapture() = default;
    ~PortalCapture() { shutdown(); }

    bool init(const MonitorInfo& mon);
    void shutdown();
    CaptureStatus grabBgra(std::vector<uint8_t>& out, int& w, int& h, uint32_t timeout_ms);

private:
    static void streamStateChanged(void* data, pw_stream_state old, pw_stream_state state,
                                  const char* error);
    static void streamParamChanged(void* data, uint32_t id, const spa_pod* param);
    static void streamProcess(void* data);

    DBusMessage* waitResponse(const std::string& request_path, uint32_t& response_code,
                              int timeout_ms);
    bool callSimple(const char* method, const char* arg_path, DBusMessage** reply_out,
                    std::string& error);
    bool parseStreams(DBusMessage* msg, uint32_t& node_id);

    DBusConnection* dbus_ = nullptr;
    std::string session_path_;
    uint32_t token_counter_ = 0;
    uint32_t node_id_ = 0;

    pw_thread_loop* loop_ = nullptr;
    pw_context* context_ = nullptr;
    pw_core* core_ = nullptr;
    pw_stream* stream_ = nullptr;
    spa_hook stream_listener_ = {};

    std::mutex mtx_;
    std::condition_variable cv_;
    bool have_format_ = false;
    bool error_state_ = false;
    std::string stream_error_;
    int width_ = 0;
    int height_ = 0;
    uint32_t format_ = 0;
    bool have_frame_ = false;
    uint64_t frame_seq_ = 0;
    uint64_t last_frame_seq_ = 0;
    int frame_w_ = 0;
    int frame_h_ = 0;
    std::vector<uint8_t> frame_;
    bool shut_ = false;
};

void PortalCapture::streamStateChanged(void* data, pw_stream_state old, pw_stream_state state,
                                      const char* error) {
    (void)old;
    auto* self = static_cast<PortalCapture*>(data);
    if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) {
        std::lock_guard<std::mutex> lk(self->mtx_);
        if (!self->shut_ && state == PW_STREAM_STATE_ERROR) {
            self->error_state_ = true;
            self->stream_error_ = error ? error : "stream error";
            self->cv_.notify_all();
        }
    } else if (state == PW_STREAM_STATE_PAUSED || state == PW_STREAM_STATE_STREAMING) {
        std::lock_guard<std::mutex> lk(self->mtx_);
        self->cv_.notify_all();
    }
}

void PortalCapture::streamParamChanged(void* data, uint32_t id, const spa_pod* param) {
    auto* self = static_cast<PortalCapture*>(data);
    if (id != SPA_PARAM_Format || !param)
        return;
    struct spa_video_info_raw info = {};
    if (spa_format_video_raw_parse(param, &info) < 0)
        return;
    if (info.size.width == 0 || info.size.height == 0)
        return;
    std::lock_guard<std::mutex> lk(self->mtx_);
    self->width_ = (int)info.size.width;
    self->height_ = (int)info.size.height;
    self->format_ = (uint32_t)info.format;
    self->have_format_ = true;
    self->cv_.notify_all();
}

void PortalCapture::streamProcess(void* data) {
    auto* self = static_cast<PortalCapture*>(data);
    if (!self->stream_)
        return;

    for (;;) {
        struct pw_buffer* b = pw_stream_dequeue_buffer(self->stream_);
        if (!b)
            break;
        struct spa_buffer* buf = b->buffer;
        if (buf && buf->n_datas > 0) {
            struct spa_data* d = &buf->datas[0];
            struct spa_chunk* chunk = d->chunk;
            if (d->data && chunk && chunk->size > 0) {
                int w = 0, h = 0;
                uint32_t fmt = 0;
                {
                    std::lock_guard<std::mutex> lk(self->mtx_);
                    w = self->width_;
                    h = self->height_;
                    fmt = self->format_;
                }
                if (w > 0 && h > 0) {
                    uint32_t offset = chunk->offset;
                    if (d->maxsize > 0)
                        offset %= d->maxsize;
                    int stride = chunk->stride;
                    if (stride <= 0)
                        stride = w * 4;
                    const uint8_t* src = static_cast<const uint8_t*>(d->data) + offset;
                    size_t need = (size_t)w * (size_t)h * 4u;
                    size_t valid = chunk->size;
                    size_t src_span = (size_t)(h - 1) * (size_t)stride + (size_t)w * 4u;
                    if (d->maxsize > 0 && src_span > (size_t)d->maxsize - offset)
                        src_span = (d->maxsize > offset) ? (size_t)d->maxsize - offset : 0;
                    if (src_span > valid)
                        valid = src_span;

                    std::vector<uint8_t> converted;
                    const uint8_t* copy_src = src;
                    bool swapped = false;
                    if ((fmt == SPA_VIDEO_FORMAT_RGBA || fmt == SPA_VIDEO_FORMAT_RGBx)) {
                        converted.resize(need);
                        for (int y = 0; y < h; y++) {
                            const uint8_t* srow = src + (size_t)y * (size_t)stride;
                            uint8_t* drow = converted.data() + (size_t)y * (size_t)w * 4u;
                            for (int x = 0; x < w; x++) {
                                drow[x * 4 + 0] = srow[x * 4 + 2];
                                drow[x * 4 + 1] = srow[x * 4 + 1];
                                drow[x * 4 + 2] = srow[x * 4 + 0];
                                drow[x * 4 + 3] = 0xFF;
                            }
                        }
                        copy_src = converted.data();
                        swapped = true;
                    }

                    if (fmt == SPA_VIDEO_FORMAT_BGRA || fmt == SPA_VIDEO_FORMAT_BGRx ||
                        swapped) {
                        std::lock_guard<std::mutex> lk(self->mtx_);
                        if (self->shut_)
                            goto next_buffer;
                        self->frame_.resize(need);
                        if (swapped) {
                            std::memcpy(self->frame_.data(), copy_src, need);
                        } else if ((int)(w * 4) == stride && valid >= need) {
                            std::memcpy(self->frame_.data(), copy_src, need);
                        } else {
                            for (int y = 0; y < h; y++) {
                                std::memcpy(self->frame_.data() + (size_t)y * (size_t)w * 4u,
                                            copy_src + (size_t)y * (size_t)stride,
                                            (size_t)w * 4u);
                            }
                        }
                        self->frame_w_ = w;
                        self->frame_h_ = h;
                        self->frame_seq_++;
                        self->have_frame_ = true;
                        self->cv_.notify_all();
                    }
                }
            }
        }
next_buffer:
        pw_stream_queue_buffer(self->stream_, b);
    }
}

bool PortalCapture::callSimple(const char* method, const char* arg_path, DBusMessage** reply_out,
                               std::string& error) {
    DBusMessage* msg = dbus_message_new_method_call(kPortalService, kPortalPath,
                                                    kScreenCastIface, method);
    if (!msg) {
        error = "out of memory";
        return false;
    }
    DBusMessageIter it;
    dbus_message_iter_init_append(msg, &it);
    if (arg_path) {
        const char* p = arg_path;
        dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &p);
    }
    DBusMessageIter arr;
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &arr);
    dbus_message_iter_close_container(&it, &arr);

    DBusError derr;
    dbus_error_init(&derr);
    *reply_out = dbus_connection_send_with_reply_and_block(dbus_, msg, 120000, &derr);
    dbus_message_unref(msg);
    if (!*reply_out) {
        error = derr.message ? derr.message : "portal call failed";
        dbus_error_free(&derr);
        return false;
    }
    return true;
}

DBusMessage* PortalCapture::waitResponse(const std::string& request_path,
                                         uint32_t& response_code, int timeout_ms) {
    using namespace std::chrono;
    auto deadline = steady_clock::now() + milliseconds(timeout_ms);
    response_code = 2;
    const char* path_c = request_path.c_str();

    while (steady_clock::now() < deadline) {
        dbus_connection_read_write(dbus_, 50);
        DBusMessage* msg = nullptr;
        while ((msg = dbus_connection_pop_message(dbus_)) != nullptr) {
            if (dbus_message_is_signal(msg, kRequestIface, "Response")) {
                const char* sig_path = dbus_message_get_path(msg);
                if (sig_path && std::strcmp(sig_path, path_c) == 0) {
                    DBusMessageIter it;
                    if (dbus_message_iter_init(msg, &it) &&
                        dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_UINT32) {
                        dbus_message_iter_get_basic(&it, &response_code);
                    }
                    return msg;
                }
            }
            dbus_message_unref(msg);
        }
    }
    return nullptr;
}

bool PortalCapture::parseStreams(DBusMessage* msg, uint32_t& node_id) {
    DBusMessageIter it;
    if (!dbus_message_iter_init(msg, &it))
        return false;
    if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32)
        return false;
    uint32_t code = 0;
    dbus_message_iter_get_basic(&it, &code);
    if (code != 0)
        return false;
    if (!dbus_message_iter_next(&it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_ARRAY)
        return false;

    DBusMessageIter results;
    dbus_message_iter_recurse(&it, &results);
    while (dbus_message_iter_get_arg_type(&results) == DBUS_TYPE_DICT_ENTRY) {
        DBusMessageIter entry;
        dbus_message_iter_recurse(&results, &entry);
        if (dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_STRING) {
            const char* key = nullptr;
            dbus_message_iter_get_basic(&entry, &key);
            if (key && std::strcmp(key, "streams") == 0 && dbus_message_iter_next(&entry) &&
                dbus_message_iter_get_arg_type(&entry) == DBUS_TYPE_VARIANT) {
                DBusMessageIter var;
                dbus_message_iter_recurse(&entry, &var);
                if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_ARRAY) {
                    DBusMessageIter arr;
                    dbus_message_iter_recurse(&var, &arr);
                    while (dbus_message_iter_get_arg_type(&arr) == DBUS_TYPE_STRUCT) {
                        DBusMessageIter st;
                        dbus_message_iter_recurse(&arr, &st);
                        if (dbus_message_iter_get_arg_type(&st) == DBUS_TYPE_UINT32) {
                            uint32_t id = 0;
                            dbus_message_iter_get_basic(&st, &id);
                            node_id = id;
                            return true;
                        }
                        dbus_message_iter_next(&arr);
                    }
                }
            }
        }
        dbus_message_iter_next(&results);
    }
    return false;
}

bool PortalCapture::init(const MonitorInfo& mon) {
    (void)mon;
    DBusError derr;
    dbus_error_init(&derr);
    dbus_ = dbus_bus_get_private(DBUS_BUS_SESSION, &derr);
    if (!dbus_) {
        s2d::log("[capture] portal: cannot connect to session bus: %s",
                 derr.message ? derr.message : "unknown error");
        dbus_error_free(&derr);
        return false;
    }
    dbus_connection_set_exit_on_disconnect(dbus_, FALSE);

    std::string match = "type='signal',interface='org.freedesktop.portal.Request',member='Response'";
    dbus_bus_add_match(dbus_, match.c_str(), &derr);
    if (dbus_error_is_set(&derr)) {
        s2d::log("[capture] portal: add_match failed: %s", derr.message);
        dbus_error_free(&derr);
        return false;
    }
    dbus_connection_flush(dbus_);

    pid_t pid = getpid();
    auto makeToken = [&](const char* prefix) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "s2d_%s_%d_%u", prefix, (int)pid, ++token_counter_);
        return std::string(buf);
    };

    // 1. CreateSession
    std::string create_token = makeToken("create");
    std::string session_token = makeToken("session");
    DBusMessage* msg = dbus_message_new_method_call(kPortalService, kPortalPath,
                                                    kScreenCastIface, "CreateSession");
    if (!msg)
        return false;
    DBusMessageIter it, arr;
    dbus_message_iter_init_append(msg, &it);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &arr);
    appendDictString(&arr, "handle_token", create_token.c_str());
    appendDictString(&arr, "session_handle_token", session_token.c_str());
    dbus_message_iter_close_container(&it, &arr);
    DBusMessage* reply = dbus_connection_send_with_reply_and_block(dbus_, msg, 30000, &derr);
    dbus_message_unref(msg);
    if (!reply) {
        s2d::log("[capture] portal: CreateSession failed: %s",
                 derr.message ? derr.message : "unknown error");
        dbus_error_free(&derr);
        return false;
    }
    const char* req_path = nullptr;
    if (!dbus_message_get_args(reply, &derr,
                               DBUS_TYPE_OBJECT_PATH, &req_path,
                               DBUS_TYPE_INVALID)) {
        s2d::log("[capture] portal: CreateSession reply malformed: %s",
                 derr.message ? derr.message : "unknown error");
        dbus_error_free(&derr);
        dbus_message_unref(reply);
        return false;
    }
    std::string create_req = req_path ? req_path : "";
    dbus_message_unref(reply);

    uint32_t response = 2;
    DBusMessage* rsp = waitResponse(create_req, response, 30000);
    if (!rsp) {
        s2d::log("[capture] portal: CreateSession response timed out");
        return false;
    }
    if (response != 0) {
        s2d::log("[capture] portal: CreateSession response %u", (unsigned)response);
        dbus_message_unref(rsp);
        return false;
    }
    if (!getResponseResultString(rsp, "session_handle", session_path_)) {
        s2d::log("[capture] portal: CreateSession response missing session_handle");
        dbus_message_unref(rsp);
        return false;
    }
    dbus_message_unref(rsp);
    s2d::log("[capture] portal: session created");

    // 2. SelectSources: monitor (type 1), single source, embedded cursor (mode 2).
    std::string select_token = makeToken("select");
    msg = dbus_message_new_method_call(kPortalService, kPortalPath,
                                       kScreenCastIface, "SelectSources");
    if (!msg)
        return false;
    dbus_message_iter_init_append(msg, &it);
    const char* sp = session_path_.c_str();
    dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &sp);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &arr);
    appendDictString(&arr, "handle_token", select_token.c_str());
    appendDictUint32(&arr, "types", 1u);
    appendDictBool(&arr, "multiple", false);
    appendDictUint32(&arr, "cursor_mode", 2u);
    dbus_message_iter_close_container(&it, &arr);
    reply = dbus_connection_send_with_reply_and_block(dbus_, msg, 120000, &derr);
    dbus_message_unref(msg);
    if (!reply) {
        s2d::log("[capture] portal: SelectSources failed: %s",
                 derr.message ? derr.message : "unknown error");
        dbus_error_free(&derr);
        return false;
    }
    const char* sel_req_c = nullptr;
    if (dbus_message_get_args(reply, &derr, DBUS_TYPE_OBJECT_PATH, &sel_req_c,
                              DBUS_TYPE_INVALID)) {
        s2d::log("[capture] portal: waiting for source selection...");
        response = 2;
        rsp = waitResponse(sel_req_c ? sel_req_c : "", response, 120000);
        if (rsp)
            dbus_message_unref(rsp);
        if (response != 0) {
            s2d::log("[capture] portal: source selection cancelled/failed (%u)",
                     (unsigned)response);
            dbus_message_unref(reply);
            return false;
        }
    } else {
        dbus_error_free(&derr);
    }
    dbus_message_unref(reply);

    // 3. Start
    std::string start_token = makeToken("start");
    msg = dbus_message_new_method_call(kPortalService, kPortalPath,
                                       kScreenCastIface, "Start");
    if (!msg)
        return false;
    dbus_message_iter_init_append(msg, &it);
    sp = session_path_.c_str();
    dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &sp);
    const char* parent = "";
    dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &parent);
    dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &arr);
    appendDictString(&arr, "handle_token", start_token.c_str());
    dbus_message_iter_close_container(&it, &arr);
    reply = dbus_connection_send_with_reply_and_block(dbus_, msg, 120000, &derr);
    dbus_message_unref(msg);
    if (!reply) {
        s2d::log("[capture] portal: Start failed: %s",
                 derr.message ? derr.message : "unknown error");
        dbus_error_free(&derr);
        return false;
    }
    const char* start_req_c = nullptr;
    if (!dbus_message_get_args(reply, &derr, DBUS_TYPE_OBJECT_PATH, &start_req_c,
                               DBUS_TYPE_INVALID)) {
        s2d::log("[capture] portal: Start reply malformed");
        dbus_error_free(&derr);
        dbus_message_unref(reply);
        return false;
    }
    std::string start_req = start_req_c ? start_req_c : "";
    dbus_message_unref(reply);

    s2d::log("[capture] portal: waiting for screen cast start...");
    response = 2;
    rsp = waitResponse(start_req, response, 120000);
    if (!rsp || response != 0) {
        s2d::log("[capture] portal: screen cast start cancelled/failed (%u)",
                 (unsigned)response);
        if (rsp)
            dbus_message_unref(rsp);
        return false;
    }
    bool parsed = parseStreams(rsp, node_id_);
    dbus_message_unref(rsp);
    if (!parsed) {
        s2d::log("[capture] portal: no video stream returned");
        return false;
    }
    s2d::log("[capture] portal: stream granted (node %u)", (unsigned)node_id_);

    // 4. OpenPipeWireRemote
    DBusMessage* fd_reply = nullptr;
    std::string errstr;
    if (!callSimple("OpenPipeWireRemote", session_path_.c_str(), &fd_reply, errstr)) {
        s2d::log("[capture] portal: OpenPipeWireRemote failed: %s", errstr.c_str());
        return false;
    }
    int pw_fd = -1;
    DBusMessageIter fit;
    if (dbus_message_iter_init(fd_reply, &fit) &&
        dbus_message_iter_get_arg_type(&fit) == DBUS_TYPE_UNIX_FD) {
        int raw_fd = -1;
        dbus_message_iter_get_basic(&fit, &raw_fd);
        pw_fd = dup(raw_fd);
    }
    dbus_message_unref(fd_reply);
    if (pw_fd < 0) {
        s2d::log("[capture] portal: remote PipeWire fd missing");
        return false;
    }

    pw_init(nullptr, nullptr);
    loop_ = pw_thread_loop_new("s2d-capture", nullptr);
    if (!loop_) {
        close(pw_fd);
        return false;
    }
    context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
    if (!context_) {
        close(pw_fd);
        return false;
    }

    pw_thread_loop_lock(loop_);
    core_ = pw_context_connect_fd(context_, pw_fd, nullptr, 0);
    if (!core_) {
        pw_thread_loop_unlock(loop_);
        s2d::log("[capture] portal: pw_context_connect_fd failed: %s", strerror(errno));
        return false;
    }

    pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Video",
        PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Screen",
        PW_KEY_NODE_NAME, "switch2-display-capture",
        nullptr);
    stream_ = pw_stream_new(core_, "switch2-display-capture", props);
    if (!stream_) {
        pw_thread_loop_unlock(loop_);
        return false;
    }

    static const pw_stream_events stream_events = [] {
        pw_stream_events ev = {};
        ev.version = PW_VERSION_STREAM_EVENTS;
        ev.version = PW_VERSION_STREAM_EVENTS;
        ev.state_changed = &PortalCapture::streamStateChanged;
        ev.param_changed = &PortalCapture::streamParamChanged;
        ev.process = &PortalCapture::streamProcess;
        return ev;
    }();
    pw_stream_add_listener(stream_, &stream_listener_, &stream_events, this);

    uint8_t pod_buf[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    spa_pod_frame frame;
    struct spa_rectangle def_rect = SPA_RECTANGLE(1920, 1080);
    struct spa_rectangle min_rect = SPA_RECTANGLE(2, 2);
    struct spa_rectangle max_rect = SPA_RECTANGLE(10000, 10000);

    // Deliberately do not constrain framerate: KWin/portal producers advertise
    // variable framerate (framerate 0/1) and a maxFramerate range, so a fixed
    // client range can fail negotiation ("no more input formats").
    spa_pod_builder_push_object(&b, &frame, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_pod_builder_add(&b,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format,
        SPA_POD_CHOICE_ENUM_Id(4, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_BGRx,
                               SPA_VIDEO_FORMAT_RGBA, SPA_VIDEO_FORMAT_RGBx),
        SPA_FORMAT_VIDEO_size,
        SPA_POD_CHOICE_RANGE_Rectangle(&def_rect, &min_rect, &max_rect),
        0);
    spa_pod* params[1];
    params[0] = (spa_pod*)spa_pod_builder_pop(&b, &frame);

    int rc = pw_stream_connect(stream_, PW_DIRECTION_INPUT, node_id_,
                               (pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT |
                                                 PW_STREAM_FLAG_MAP_BUFFERS),
                               (const spa_pod**)params, 1);
    pw_thread_loop_unlock(loop_);
    if (rc < 0) {
        s2d::log("[capture] portal: pw_stream_connect failed: %s", strerror(-rc));
        return false;
    }
    if (pw_thread_loop_start(loop_) < 0) {
        s2d::log("[capture] portal: pw_thread_loop_start failed");
        return false;
    }

    {
        std::unique_lock<std::mutex> lk(mtx_);
        cv_.wait_for(lk, std::chrono::seconds(5), [&] {
            return have_format_ || error_state_ || shut_;
        });
        if (error_state_) {
            std::string e = stream_error_;
            lk.unlock();
            s2d::log("[capture] portal: PipeWire stream error: %s", e.c_str());
            return false;
        }
        if (!have_format_) {
            lk.unlock();
            s2d::log("[capture] portal: timed out waiting for PipeWire format");
            return false;
        }
        s2d::log("[capture] portal: PipeWire stream %dx%d, format %u",
                 width_, height_, (unsigned)format_);
    }
    return true;
}

void PortalCapture::shutdown() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        shut_ = true;
        cv_.notify_all();
    }
    if (loop_) {
        pw_thread_loop_stop(loop_);
        pw_thread_loop_lock(loop_);
        if (stream_) {
            spa_hook_remove(&stream_listener_);
            pw_stream_destroy(stream_);
            stream_ = nullptr;
        }
        if (core_) {
            pw_core_disconnect(core_);
            core_ = nullptr;
        }
        pw_thread_loop_unlock(loop_);
        if (context_) {
            pw_context_destroy(context_);
            context_ = nullptr;
        }
        pw_thread_loop_destroy(loop_);
        loop_ = nullptr;
        pw_deinit();
    }
    if (dbus_) {
        if (!session_path_.empty()) {
            DBusMessage* m = dbus_message_new_method_call(
                kPortalService, session_path_.c_str(), kSessionIface, "Close");
            if (m) {
                dbus_connection_send(dbus_, m, nullptr);
                dbus_connection_flush(dbus_);
                dbus_message_unref(m);
            }
        }
        dbus_connection_close(dbus_);
        dbus_connection_unref(dbus_);
        dbus_ = nullptr;
    }
    session_path_.clear();
    std::lock_guard<std::mutex> lk(mtx_);
    have_format_ = false;
    have_frame_ = false;
    frame_.clear();
    frame_seq_ = last_frame_seq_ = 0;
    error_state_ = false;
    stream_error_.clear();
    shut_ = false;
}

CaptureStatus PortalCapture::grabBgra(std::vector<uint8_t>& out, int& w, int& h,
                                      uint32_t timeout_ms) {
    std::unique_lock<std::mutex> lk(mtx_);
    if (frame_seq_ == last_frame_seq_ && timeout_ms > 0) {
        cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
            return frame_seq_ != last_frame_seq_ || shut_ || error_state_;
        });
    }
    if (have_frame_ && frame_seq_ != last_frame_seq_) {
        out = frame_;
        w = frame_w_;
        h = frame_h_;
        last_frame_seq_ = frame_seq_;
        return CaptureStatus::Ok;
    }
    if (error_state_)
        return CaptureStatus::ReinitRequired;
    return CaptureStatus::Timeout;
}

// ---------------------------------------------------------------------------
// KMS / DRM direct framebuffer capture fallback
// ---------------------------------------------------------------------------

class KmsCapture {
public:
    KmsCapture() = default;
    ~KmsCapture() { shutdown(); }

    bool init(const MonitorInfo& mon);
    void shutdown();
    CaptureStatus grabBgra(std::vector<uint8_t>& out, int& w, int& h);

private:
    bool remap(uint32_t fb_id);
    void unmap();

    int fd_ = -1;
    uint32_t crtc_id_ = 0;
    uint32_t fb_id_ = 0;
    int fb_w_ = 0;
    int fb_h_ = 0;
    int fb_pitch_ = 0;
    int prime_fd_ = -1;
    void* map_ = nullptr;
    size_t map_size_ = 0;
};

bool KmsCapture::init(const MonitorInfo& mon) {
    shutdown();
    fd_ = open(mon.card_path.c_str(), O_RDWR | O_CLOEXEC);
    if (fd_ < 0)
        fd_ = open(mon.card_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd_ < 0) {
        s2d::log("[capture] DRM: cannot open %s: %s", mon.card_path.c_str(), strerror(errno));
        return false;
    }
    crtc_id_ = mon.crtc_id;
    if (crtc_id_ == 0) {
        drmModeConnector* conn = drmModeGetConnector(fd_, mon.connector_id);
        if (conn) {
            if (conn->encoder_id) {
                drmModeEncoder* enc = drmModeGetEncoder(fd_, conn->encoder_id);
                if (enc) {
                    crtc_id_ = enc->crtc_id;
                    drmModeFreeEncoder(enc);
                }
            }
            drmModeFreeConnector(conn);
        }
    }
    if (crtc_id_ == 0) {
        s2d::log("[capture] DRM: connector %u on %s has no active CRTC",
                 mon.connector_id, mon.card_path.c_str());
        shutdown();
        return false;
    }
    drmModeCrtc* crtc = drmModeGetCrtc(fd_, crtc_id_);
    if (!crtc) {
        s2d::log("[capture] DRM: cannot query CRTC %u on %s",
                 crtc_id_, mon.card_path.c_str());
        shutdown();
        return false;
    }
    uint32_t fb = crtc->buffer_id;
    drmModeFreeCrtc(crtc);
    if (fb == 0) {
        s2d::log("[capture] DRM: CRTC %u has no framebuffer yet", crtc_id_);
        shutdown();
        return false;
    }
    if (!remap(fb)) {
        shutdown();
        return false;
    }
    s2d::log("[capture] DRM: mapping FB %u (%dx%d pitch %d) on %s",
             fb, fb_w_, fb_h_, fb_pitch_, mon.card_path.c_str());
    return true;
}

void KmsCapture::unmap() {
    if (map_ && map_size_ > 0)
        munmap(map_, map_size_);
    map_ = nullptr;
    map_size_ = 0;
    if (prime_fd_ >= 0) {
        close(prime_fd_);
        prime_fd_ = -1;
    }
    fb_id_ = 0;
}

void KmsCapture::shutdown() {
    unmap();
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
    crtc_id_ = 0;
}

bool KmsCapture::remap(uint32_t fb_id) {
    if (fb_id == fb_id_ && map_)
        return true;
    unmap();
    drmModeFB* fb = drmModeGetFB(fd_, fb_id);
    if (!fb) {
        s2d::log("[capture] DRM: drmModeGetFB(%u) failed: %s", fb_id, strerror(errno));
        return false;
    }
    if (fb->pitch == 0 || fb->height == 0 || fb->bpp != 32) {
        s2d::log("[capture] DRM: unsupported framebuffer %u (%ux%u pitch %u bpp %u)",
                 fb_id, fb->width, fb->height, fb->pitch, fb->bpp);
        drmModeFreeFB(fb);
        return false;
    }
    uint64_t off = 0;
    void* mapped = MAP_FAILED;
    size_t sz = (size_t)fb->pitch * (size_t)fb->height;
    if (drmModeMapDumbBuffer(fd_, fb->handle, &off) == 0) {
        mapped = mmap(nullptr, sz, PROT_READ, MAP_SHARED, fd_, (off_t)off);
    }
    if (mapped == MAP_FAILED) {
        int pfd = -1;
        if (drmPrimeHandleToFD(fd_, fb->handle, DRM_CLOEXEC, &pfd) == 0 && pfd >= 0) {
            prime_fd_ = pfd;
            mapped = mmap(nullptr, sz, PROT_READ, MAP_SHARED, prime_fd_, 0);
            if (mapped == MAP_FAILED) {
                close(prime_fd_);
                prime_fd_ = -1;
            }
        }
    }
    if (mapped == MAP_FAILED) {
        s2d::log("[capture] DRM: framebuffer %u is not CPU-mappable: %s",
                 fb_id, strerror(errno));
        drmModeFreeFB(fb);
        return false;
    }
    fb_id_ = fb_id;
    fb_w_ = (int)fb->width;
    fb_h_ = (int)fb->height;
    fb_pitch_ = (int)fb->pitch;
    map_ = mapped;
    map_size_ = sz;
    drmModeFreeFB(fb);
    return true;
}

CaptureStatus KmsCapture::grabBgra(std::vector<uint8_t>& out, int& w, int& h) {
    if (fd_ < 0 || crtc_id_ == 0)
        return CaptureStatus::FatalError;
    drmModeCrtc* crtc = drmModeGetCrtc(fd_, crtc_id_);
    if (!crtc)
        return CaptureStatus::ReinitRequired;
    uint32_t fb = crtc->buffer_id;
    drmModeFreeCrtc(crtc);
    if (fb == 0)
        return CaptureStatus::Timeout;
    if (fb != fb_id_) {
        if (!remap(fb))
            return CaptureStatus::Timeout;
    }
    if (!map_ || fb_w_ <= 0 || fb_h_ <= 0)
        return CaptureStatus::FatalError;

    out.resize((size_t)fb_w_ * (size_t)fb_h_ * 4u);
    const uint8_t* src = static_cast<const uint8_t*>(map_);
    for (int y = 0; y < fb_h_; y++) {
        std::memcpy(out.data() + (size_t)y * (size_t)fb_w_ * 4u,
                    src + (size_t)y * (size_t)fb_pitch_,
                    (size_t)fb_w_ * 4u);
    }
    w = fb_w_;
    h = fb_h_;
    return CaptureStatus::Ok;
}

void bgraToNv12(const uint8_t* bgra, int src_w, int src_h, int src_pitch,
                uint8_t* nv12, int dst_w, int dst_h, bool limited_range) {
    if (!bgra || !nv12 || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0)
        return;
    Nv12TaskCtx ctx;
    ctx.bgra = bgra;
    ctx.y_plane = nv12;
    ctx.uv_plane = nv12 + (size_t)dst_w * (size_t)dst_h;
    ctx.src_w = src_w;
    ctx.src_h = src_h;
    ctx.dst_w = dst_w;
    ctx.dst_h = dst_h;
    ctx.src_pitch = src_pitch;
    ctx.same_size = (src_w == dst_w && src_h == dst_h);
    ctx.limited = limited_range;

    int pairs = (dst_h + 1) / 2;
    RowPool::get().run(pairs, nv12JobRange, &ctx);
}

void bgraToRgb565(const uint8_t* bgra, int src_w, int src_h, int src_pitch,
                  uint8_t* rgb565, int dst_w, int dst_h) {
    if (!bgra || !rgb565 || src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0)
        return;
    uint16_t* dst = (uint16_t*)rgb565;
    const bool same_size = (src_w == dst_w && src_h == dst_h);

    for (int y = 0; y < dst_h; y++) {
        int sy = same_size ? y : (int)((int64_t)y * src_h / dst_h);
        const uint8_t* row = bgra + (size_t)sy * src_pitch;
        uint16_t* out_row = dst + (size_t)y * dst_w;

        for (int x = 0; x < dst_w; x++) {
            int sx = same_size ? x : (int)((int64_t)x * src_w / dst_w);
            const uint8_t* p = row + (size_t)sx * 4;
            uint16_t b = (uint16_t)(p[0] >> 3);
            uint16_t g = (uint16_t)(p[1] >> 2);
            uint16_t r = (uint16_t)(p[2] >> 3);
            out_row[x] = (uint16_t)((r << 11) | (g << 5) | b);
        }
    }
}

namespace {

bool readDrmDriverName(int fd, std::string& name) {
    drmVersionPtr v = drmGetVersion(fd);
    if (!v)
        return false;
    name = v->name ? v->name : "";
    drmFreeVersion(v);
    return true;
}

struct ModeChoice {
    int w = 0;
    int h = 0;
    int refresh = 0;
};

ModeChoice pickMode(const drmModeConnector* conn, const drmModeCrtc* crtc) {
    if (crtc && crtc->mode.hdisplay > 0 && crtc->mode.vdisplay > 0) {
        ModeChoice m;
        m.w = crtc->mode.hdisplay;
        m.h = crtc->mode.vdisplay;
        m.refresh = crtc->mode.vrefresh;
        if (m.refresh <= 0) {
            int htotal = crtc->mode.htotal ? crtc->mode.htotal : m.w;
            int vtotal = crtc->mode.vtotal ? crtc->mode.vtotal : m.h;
            if (htotal > 0 && vtotal > 0)
                m.refresh = (int)((uint64_t)crtc->mode.clock * 1000ull / ((uint64_t)htotal * vtotal));
            if (m.refresh <= 0)
                m.refresh = 60;
        }
        return m;
    }
    ModeChoice best;
    int best_score = -1;
    for (int i = 0; i < conn->count_modes; i++) {
        const drmModeModeInfo& mi = conn->modes[i];
        if (mi.hdisplay == 0 || mi.vdisplay == 0)
            continue;
        int score = 0;
        if (mi.hdisplay == 1920 && mi.vdisplay == 1080)
            score = 1000000 + mi.vrefresh;
        else if (mi.hdisplay <= (int)S2D_MAX_WIDTH && mi.vdisplay <= (int)S2D_MAX_HEIGHT)
            score = 500000 + mi.hdisplay * mi.vdisplay + mi.vrefresh;
        else
            score = 100000 + mi.hdisplay * mi.vdisplay + mi.vrefresh;
        if (score > best_score) {
            best_score = score;
            best.w = mi.hdisplay;
            best.h = mi.vdisplay;
            best.refresh = mi.vrefresh > 0 ? mi.vrefresh : 60;
        }
    }
    if (best.w == 0) {
        best.w = 1280;
        best.h = 720;
        best.refresh = 60;
    }
    return best;
}

} // namespace

std::vector<MonitorInfo> ScreenCapture::enumerateMonitors() {
    std::vector<MonitorInfo> found;
    glob_t g;
    if (glob("/dev/dri/card*", 0, nullptr, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc; i++) {
            const char* path = g.gl_pathv[i];
            int fd = open(path, O_RDWR | O_CLOEXEC);
            if (fd < 0)
                fd = open(path, O_RDONLY | O_CLOEXEC);
            if (fd < 0)
                continue;
            std::string driver;
            readDrmDriverName(fd, driver);
            drmModeRes* res = drmModeGetResources(fd);
            if (!res) {
                close(fd);
                continue;
            }
            for (int ci = 0; ci < res->count_connectors; ci++) {
                uint32_t conn_id = res->connectors[ci];
                drmModeConnector* conn = drmModeGetConnector(fd, conn_id);
                if (!conn)
                    continue;
                if (conn->connection != DRM_MODE_CONNECTED || conn->count_modes <= 0) {
                    drmModeFreeConnector(conn);
                    continue;
                }
                drmModeCrtc* crtc = nullptr;
                uint32_t crtc_id = 0;
                if (conn->encoder_id) {
                    drmModeEncoder* enc = drmModeGetEncoder(fd, conn->encoder_id);
                    if (enc) {
                        crtc_id = enc->crtc_id;
                        drmModeFreeEncoder(enc);
                    }
                }
                if (crtc_id != 0)
                    crtc = drmModeGetCrtc(fd, crtc_id);
                ModeChoice mode = pickMode(conn, crtc);
                if (crtc)
                    drmModeFreeCrtc(crtc);

                MonitorInfo m;
                char nbuf[32];
                std::snprintf(nbuf, sizeof(nbuf), "%s-%d",
                              drmModeGetConnectorTypeName(conn->connector_type),
                              conn->connector_type_id);
                m.name = nbuf;
                m.width = mode.w;
                m.height = mode.h;
                m.refresh_hz = mode.refresh;
                m.is_virtual = (driver == "vkms");
                m.card_path = path;
                m.connector_id = conn_id;
                m.crtc_id = crtc_id;
                found.push_back(m);
                drmModeFreeConnector(conn);
            }
            drmModeFreeResources(res);
            close(fd);
        }
        globfree(&g);
    }

    std::stable_sort(found.begin(), found.end(), [](const MonitorInfo& a, const MonitorInfo& b) {
        if (a.is_virtual != b.is_virtual)
            return !a.is_virtual;
        if (a.card_path != b.card_path)
            return a.card_path < b.card_path;
        return a.connector_id < b.connector_id;
    });

    int x = 0;
    for (size_t i = 0; i < found.size(); i++) {
        found[i].index = (int)i;
        found[i].is_primary = (i == 0);
        found[i].x = x;
        found[i].y = 0;
        x += found[i].width;
    }
    return found;
}

int ScreenCapture::findDefaultSecondaryMonitor(const std::vector<MonitorInfo>& mons) {
    int first_secondary = -1;
    for (size_t i = 0; i < mons.size(); i++) {
        if (!mons[i].is_primary && mons[i].is_virtual)
            return (int)i;
        if (!mons[i].is_primary && first_secondary < 0)
            first_secondary = (int)i;
    }
    if (first_secondary >= 0)
        return first_secondary;
    return mons.empty() ? -1 : 0;
}

ScreenCapture::~ScreenCapture() {
    shutdown();
}

bool ScreenCapture::init(const MonitorInfo& mon, bool force_drm) {
    shutdown();
    mon_ = mon;
    if (!force_drm) {
        auto* portal = new PortalCapture();
        if (portal->init(mon)) {
            portal_ = portal;
            initialized_ = true;
            return true;
        }
        delete portal;
        s2d::log("[capture] PipeWire/portal capture unavailable; falling back to KMS/DRM");
    }
    auto* kms = new KmsCapture();
    if (kms->init(mon)) {
        kms_ = kms;
        initialized_ = true;
        return true;
    }
    delete kms;
    return false;
}

void ScreenCapture::shutdown() {
    if (portal_) {
        portal_->shutdown();
        delete portal_;
        portal_ = nullptr;
    }
    if (kms_) {
        kms_->shutdown();
        delete kms_;
        kms_ = nullptr;
    }
    initialized_ = false;
}

const char* ScreenCapture::backendName() const {
    if (portal_)
        return "PipeWire (xdg-desktop-portal ScreenCast)";
    if (kms_)
        return "KMS/DRM framebuffer";
    return "none";
}

CaptureStatus ScreenCapture::grabBgra(std::vector<uint8_t>& out_bgra, int& out_w, int& out_h,
                                      uint32_t timeout_ms) {
    out_w = 0;
    out_h = 0;
    if (!initialized_)
        return CaptureStatus::FatalError;
    if (portal_)
        return portal_->grabBgra(out_bgra, out_w, out_h, timeout_ms);
    if (kms_)
        return kms_->grabBgra(out_bgra, out_w, out_h);
    return CaptureStatus::FatalError;
}
