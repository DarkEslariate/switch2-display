#include "capture.hpp"
#include "protocol.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include <emmintrin.h>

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

        if (fast) {
            bgraRowToY_sse2(row0, y0_out, dst_w, cr, cg, cb, round, add);
            bgraRowToY_sse2(row1, y1_out, dst_w, cr, cg, cb, round, add);
            bgraRowsToUv_sse2(row0, row1, uv_out, dst_w, ucr, ucg, ucb, vcr, vcg, vcb);
            continue;
        }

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

ScreenCapture::~ScreenCapture() {
    shutdown();
}

std::vector<MonitorInfo> ScreenCapture::enumerateMonitors() {
    std::vector<MonitorInfo> result;

    IDXGIFactory1* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) {
        for (UINT ai = 0; ; ai++) {
            IDXGIAdapter1* adapter = nullptr;
            if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND)
                break;

            for (UINT oi = 0; ; oi++) {
                IDXGIOutput* output = nullptr;
                if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND)
                    break;

                DXGI_OUTPUT_DESC desc;
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop) {
                    MonitorInfo m;
                    m.index = (int)result.size();
                    char namebuf[64] = {};
                    WideCharToMultiByte(CP_UTF8, 0, desc.DeviceName, -1,
                                        namebuf, sizeof(namebuf), nullptr, nullptr);
                    m.name = namebuf;
                    m.rect = desc.DesktopCoordinates;
                    m.width = m.rect.right - m.rect.left;
                    m.height = m.rect.bottom - m.rect.top;
                    m.is_primary = (m.rect.left == 0 && m.rect.top == 0);
                    m.adapter_index = ai;
                    m.output_index = oi;
                    result.push_back(m);
                }
                output->Release();
            }
            adapter->Release();
        }
        factory->Release();
    }

    if (result.empty()) {
        struct EnumCtx { std::vector<MonitorInfo>* list; } ctx{ &result };
        EnumDisplayMonitors(nullptr, nullptr,
            [](HMONITOR hmon, HDC, LPRECT, LPARAM lparam) -> BOOL {
                auto* c = (EnumCtx*)lparam;
                MONITORINFOEXA mi = {};
                mi.cbSize = sizeof(mi);
                if (GetMonitorInfoA(hmon, &mi)) {
                    MonitorInfo m;
                    m.index = (int)c->list->size();
                    m.name = mi.szDevice;
                    m.rect = mi.rcMonitor;
                    m.width = m.rect.right - m.rect.left;
                    m.height = m.rect.bottom - m.rect.top;
                    m.is_primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
                    c->list->push_back(m);
                }
                return TRUE;
            },
            (LPARAM)&ctx);
    }

    return result;
}

int ScreenCapture::findDefaultSecondaryMonitor(const std::vector<MonitorInfo>& mons) {
    for (size_t i = 0; i < mons.size(); i++) {
        if (!mons[i].is_primary)
            return (int)i;
    }
    return mons.empty() ? -1 : 0;
}

bool ScreenCapture::init(const MonitorInfo& mon, bool force_gdi) {
    shutdown();
    mon_ = mon;
    if (!force_gdi && initDxgi(mon)) {
        use_gdi_ = false;
        initialized_ = true;
        return true;
    }
    if (!force_gdi) {
        std::printf("[capture] DXGI Desktop Duplication unavailable; falling back to GDI BitBlt\n");
    }
    if (initGdi(mon)) {
        use_gdi_ = true;
        initialized_ = true;
        return true;
    }
    return false;
}

void ScreenCapture::shutdown() {
    if (staging_) { staging_->Release(); staging_ = nullptr; }
    if (dupl_)    { dupl_->Release();    dupl_ = nullptr; }
    if (ctx_)     { ctx_->Release();     ctx_ = nullptr; }
    if (device_)  { device_->Release();  device_ = nullptr; }
    staging_w_ = 0;
    staging_h_ = 0;
    has_desktop_frame_ = false;
    work_valid_ = false;
    saved_rect_valid_ = false;
    pointer_visible_ = false;
    pointer_shape_.clear();
    last_bgra_.clear();
    work_bgra_.clear();

    if (mem_dc_) {
        if (old_obj_) { SelectObject(mem_dc_, old_obj_); old_obj_ = nullptr; }
        DeleteDC(mem_dc_);
        mem_dc_ = nullptr;
    }
    if (dib_) { DeleteObject(dib_); dib_ = nullptr; }
    if (screen_dc_) { ReleaseDC(nullptr, screen_dc_); screen_dc_ = nullptr; }
    dib_bits_ = nullptr;
    prev_gdi_.clear();
    initialized_ = false;
}

bool ScreenCapture::initDxgi(const MonitorInfo& mon) {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory)))
        return false;

    IDXGIAdapter1* adapter = nullptr;
    if (FAILED(factory->EnumAdapters1(mon.adapter_index, &adapter))) {
        factory->Release();
        return false;
    }

    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   nullptr, 0, D3D11_SDK_VERSION,
                                   &device_, &fl, &ctx_);
    if (FAILED(hr)) {
        adapter->Release();
        factory->Release();
        return false;
    }

    IDXGIOutput* output = nullptr;
    hr = adapter->EnumOutputs(mon.output_index, &output);
    adapter->Release();
    factory->Release();
    if (FAILED(hr)) {
        shutdown();
        return false;
    }

    IDXGIOutput1* output1 = nullptr;
    hr = output->QueryInterface(__uuidof(IDXGIOutput1), (void**)&output1);
    output->Release();
    if (FAILED(hr)) {
        shutdown();
        return false;
    }

    hr = output1->DuplicateOutput(device_, &dupl_);
    output1->Release();
    if (FAILED(hr)) {
        shutdown();
        return false;
    }
    return true;
}

bool ScreenCapture::initGdi(const MonitorInfo& mon) {
    if (mon.width <= 0 || mon.height <= 0)
        return false;

    screen_dc_ = GetDC(nullptr);
    if (!screen_dc_)
        return false;

    mem_dc_ = CreateCompatibleDC(screen_dc_);
    if (!mem_dc_) {
        shutdown();
        return false;
    }

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = mon.width;
    bmi.bmiHeader.biHeight = -mon.height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    dib_ = CreateDIBSection(screen_dc_, &bmi, DIB_RGB_COLORS, (void**)&dib_bits_, nullptr, 0);
    if (!dib_ || !dib_bits_) {
        shutdown();
        return false;
    }

    old_obj_ = SelectObject(mem_dc_, dib_);
    prev_gdi_.clear();
    return true;
}

void ScreenCapture::restoreDxgiPointerRect() {
    if (!saved_rect_valid_)
        return;
    int w = (int)staging_w_;
    int h = (int)staging_h_;
    if (w <= 0 || h <= 0 || work_bgra_.size() != last_bgra_.size()) {
        saved_rect_valid_ = false;
        return;
    }
    int x0 = std::max(0, saved_rect_x_);
    int y0 = std::max(0, saved_rect_y_);
    int x1 = std::min(w, saved_rect_x_ + saved_rect_w_);
    int y1 = std::min(h, saved_rect_y_ + saved_rect_h_);
    if (x1 > x0 && y1 > y0) {
        size_t bytes = (size_t)(x1 - x0) * 4u;
        for (int y = y0; y < y1; y++) {
            size_t off = ((size_t)y * (size_t)w + (size_t)x0) * 4u;
            std::memcpy(work_bgra_.data() + off, last_bgra_.data() + off, bytes);
        }
    }
    saved_rect_valid_ = false;
}

void ScreenCapture::compositeDxgiPointer(uint8_t* bgra, int w, int h, int pitch) {
    saved_rect_valid_ = false;
    if (!pointer_visible_ || pointer_shape_.empty() || pointer_info_.Width == 0 || pointer_info_.Height == 0)
        return;

    int shape_w = (int)pointer_info_.Width;
    int shape_h = (int)pointer_info_.Height;
    if (pointer_info_.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME)
        shape_h /= 2;

    int dst_x0 = (int)pointer_pos_.x;
    int dst_y0 = (int)pointer_pos_.y;
    int sp = (int)pointer_info_.Pitch;

    {
        int x0 = std::max(0, dst_x0);
        int y0 = std::max(0, dst_y0);
        int x1 = std::min(w, dst_x0 + shape_w);
        int y1 = std::min(h, dst_y0 + shape_h);
        if (x1 > x0 && y1 > y0) {
            saved_rect_x_ = x0;
            saved_rect_y_ = y0;
            saved_rect_w_ = x1 - x0;
            saved_rect_h_ = y1 - y0;
            saved_rect_valid_ = true;
        }
    }

    for (int py = 0; py < shape_h; py++) {
        int dy = dst_y0 + py;
        if (dy < 0 || dy >= h) continue;
        uint8_t* drow = bgra + (size_t)dy * pitch;

        for (int px = 0; px < shape_w; px++) {
            int dx = dst_x0 + px;
            if (dx < 0 || dx >= w) continue;
            uint8_t* d = drow + dx * 4;

            if (pointer_info_.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
                size_t and_off = (size_t)py * sp + (px >> 3);
                size_t xor_off = (size_t)(py + shape_h) * sp + (px >> 3);
                if (xor_off >= pointer_shape_.size()) continue;
                uint8_t mask_bit = (uint8_t)(0x80u >> (px & 7));
                bool and_v = (pointer_shape_[and_off] & mask_bit) != 0;
                bool xor_v = (pointer_shape_[xor_off] & mask_bit) != 0;
                if (!and_v && !xor_v) {
                    d[0] = 0; d[1] = 0; d[2] = 0;
                } else if (!and_v && xor_v) {
                    d[0] = 255; d[1] = 255; d[2] = 255;
                } else if (and_v && xor_v) {
                    d[0] ^= 0xFF; d[1] ^= 0xFF; d[2] ^= 0xFF;
                }
            } else if (pointer_info_.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
                size_t off = (size_t)py * sp + (size_t)px * 4;
                if (off + 3 >= pointer_shape_.size()) continue;
                const uint8_t* s = &pointer_shape_[off];
                uint8_t a = s[3];
                if (a == 255) {
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
                } else if (a > 0) {
                    uint8_t inv = (uint8_t)(255 - a);
                    d[0] = clamp_u8(s[0] + ((d[0] * inv + 127) >> 8));
                    d[1] = clamp_u8(s[1] + ((d[1] * inv + 127) >> 8));
                    d[2] = clamp_u8(s[2] + ((d[2] * inv + 127) >> 8));
                }
            } else if (pointer_info_.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
                size_t off = (size_t)py * sp + (size_t)px * 4;
                if (off + 3 >= pointer_shape_.size()) continue;
                const uint8_t* s = &pointer_shape_[off];
                uint8_t mask = s[3];
                if (mask == 0xFF) {
                    d[0] ^= s[0]; d[1] ^= s[1]; d[2] ^= s[2];
                } else if (mask == 0x00) {
                    d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
                }
            }
        }
    }
}

CaptureStatus ScreenCapture::grabBgra(std::vector<uint8_t>& out_bgra, int& out_w, int& out_h,
                                      UINT timeout_ms) {
    out_w = 0;
    out_h = 0;
    if (!initialized_)
        return CaptureStatus::FatalError;
    if (use_gdi_)
        return grabBgraGdi(out_bgra, out_w, out_h);
    return grabBgraDxgi(out_bgra, out_w, out_h, timeout_ms);
}

CaptureStatus ScreenCapture::grabBgraDxgi(std::vector<uint8_t>& out_bgra, int& out_w, int& out_h,
                                          UINT timeout_ms) {
    DXGI_OUTDUPL_FRAME_INFO fi = {};
    IDXGIResource* res = nullptr;
    HRESULT hr = dupl_->AcquireNextFrame(timeout_ms, &fi, &res);

    if (hr == DXGI_ERROR_WAIT_TIMEOUT)
        return CaptureStatus::Timeout;
    if (hr == DXGI_ERROR_ACCESS_LOST)
        return CaptureStatus::ReinitRequired;
    if (FAILED(hr))
        return CaptureStatus::FatalError;

    if (fi.PointerShapeBufferSize > 0) {
        pointer_shape_.resize(fi.PointerShapeBufferSize);
        UINT req = 0;
        if (FAILED(dupl_->GetFramePointerShape(fi.PointerShapeBufferSize,
                                               pointer_shape_.data(), &req, &pointer_info_))) {
            pointer_shape_.clear();
        }
    }
    if (fi.LastMouseUpdateTime.QuadPart != 0) {
        pointer_visible_ = (fi.PointerPosition.Visible != FALSE);
        pointer_pos_ = fi.PointerPosition.Position;
    }

    bool has_desktop_update = (fi.LastPresentTime.QuadPart != 0 || fi.AccumulatedFrames > 0);
    bool has_mouse_update = (fi.LastMouseUpdateTime.QuadPart != 0);

    if (has_desktop_update) {
        ID3D11Texture2D* tex = nullptr;
        hr = res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex);
        res->Release();
        if (FAILED(hr)) {
            dupl_->ReleaseFrame();
            return CaptureStatus::FatalError;
        }

        D3D11_TEXTURE2D_DESC desc = {};
        tex->GetDesc(&desc);

        if (!staging_ || staging_w_ != desc.Width || staging_h_ != desc.Height) {
            if (staging_) { staging_->Release(); staging_ = nullptr; }
            D3D11_TEXTURE2D_DESC sdesc = desc;
            sdesc.Usage = D3D11_USAGE_STAGING;
            sdesc.BindFlags = 0;
            sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            sdesc.MiscFlags = 0;
            sdesc.MipLevels = 1;
            sdesc.ArraySize = 1;
            if (FAILED(device_->CreateTexture2D(&sdesc, nullptr, &staging_))) {
                tex->Release();
                dupl_->ReleaseFrame();
                return CaptureStatus::FatalError;
            }
            staging_w_ = desc.Width;
            staging_h_ = desc.Height;
        }

        ctx_->CopyResource(staging_, tex);
        tex->Release();
        dupl_->ReleaseFrame();

        D3D11_MAPPED_SUBRESOURCE map = {};
        hr = ctx_->Map(staging_, 0, D3D11_MAP_READ, 0, &map);
        if (FAILED(hr))
            return CaptureStatus::FatalError;

        size_t tightly_packed = (size_t)staging_w_ * (size_t)staging_h_ * 4u;
        last_bgra_.resize(tightly_packed);
        size_t row_bytes = (size_t)staging_w_ * 4u;
        for (UINT row = 0; row < staging_h_; row++) {
            std::memcpy(last_bgra_.data() + (size_t)row * row_bytes,
                        (const uint8_t*)map.pData + (size_t)row * map.RowPitch,
                        row_bytes);
        }
        ctx_->Unmap(staging_, 0);
        has_desktop_frame_ = true;
        work_valid_ = false;
        saved_rect_valid_ = false;
    } else {
        if (res) res->Release();
        dupl_->ReleaseFrame();
        if (!has_mouse_update || !has_desktop_frame_)
            return CaptureStatus::Timeout;
    }

    int src_w = (int)staging_w_;
    int src_h = (int)staging_h_;
    int src_pitch = src_w * 4;
    size_t frame_bytes = (size_t)src_w * (size_t)src_h * 4u;

    auto refreshCursorNow = [&]() {
        if (!pointer_visible_ || pointer_shape_.empty())
            return;
        CURSORINFO ci = {};
        ci.cbSize = sizeof(ci);
        if (GetCursorInfo(&ci)) {
            if (!(ci.flags & CURSOR_SHOWING)) {
                pointer_visible_ = false;
            } else {
                pointer_pos_.x = ci.ptScreenPos.x - mon_.rect.left;
                pointer_pos_.y = ci.ptScreenPos.y - mon_.rect.top;
            }
        }
    };

    if (has_desktop_update) {
        if (pointer_visible_ && !pointer_shape_.empty()) {
            work_bgra_ = last_bgra_;
            saved_rect_valid_ = false;
            refreshCursorNow();
            compositeDxgiPointer(work_bgra_.data(), src_w, src_h, src_pitch);
            work_valid_ = true;
        } else {
            work_valid_ = false;
        }
    } else if (has_mouse_update) {
        if (pointer_visible_ && !pointer_shape_.empty()) {
            if (!work_valid_ || work_bgra_.size() != frame_bytes) {
                work_bgra_ = last_bgra_;
                saved_rect_valid_ = false;
                work_valid_ = true;
            } else {
                restoreDxgiPointerRect();
            }
            refreshCursorNow();
            compositeDxgiPointer(work_bgra_.data(), src_w, src_h, src_pitch);
        } else {
            work_valid_ = false;
            saved_rect_valid_ = false;
        }
    }

    const std::vector<uint8_t>& src = (work_valid_ && pointer_visible_) ? work_bgra_ : last_bgra_;
    out_bgra.resize(frame_bytes);
    std::memcpy(out_bgra.data(), src.data(), frame_bytes);
    out_w = src_w;
    out_h = src_h;
    return CaptureStatus::Ok;
}

CaptureStatus ScreenCapture::grabBgraGdi(std::vector<uint8_t>& out_bgra, int& out_w, int& out_h) {
    if (!BitBlt(mem_dc_, 0, 0, mon_.width, mon_.height,
                screen_dc_, mon_.rect.left, mon_.rect.top, SRCCOPY | CAPTUREBLT)) {
        return CaptureStatus::FatalError;
    }

    CURSORINFO ci = {};
    ci.cbSize = sizeof(ci);
    if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING)) {
        int cx = ci.ptScreenPos.x - mon_.rect.left;
        int cy = ci.ptScreenPos.y - mon_.rect.top;
        if (cx >= -64 && cy >= -64 && cx < mon_.width + 64 && cy < mon_.height + 64) {
            ICONINFO ii = {};
            if (GetIconInfo(ci.hCursor, &ii)) {
                cx -= (int)ii.xHotspot;
                cy -= (int)ii.yHotspot;
                if (ii.hbmMask) DeleteObject(ii.hbmMask);
                if (ii.hbmColor) DeleteObject(ii.hbmColor);
            }
            DrawIconEx(mem_dc_, cx, cy, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
        }
    }

    size_t dib_size = (size_t)mon_.width * (size_t)mon_.height * 4u;
    if (prev_gdi_.size() == dib_size && std::memcmp(prev_gdi_.data(), dib_bits_, dib_size) == 0)
        return CaptureStatus::Timeout;
    prev_gdi_.resize(dib_size);
    std::memcpy(prev_gdi_.data(), dib_bits_, dib_size);

    out_bgra.resize(dib_size);
    std::memcpy(out_bgra.data(), dib_bits_, dib_size);
    out_w = mon_.width;
    out_h = mon_.height;
    return CaptureStatus::Ok;
}

CaptureStatus ScreenCapture::grabFrame(uint16_t format, bool limited_range_nv12,
                                       uint16_t target_w, uint16_t target_h,
                                       std::vector<uint8_t>& out_buf) {
    std::vector<uint8_t> bgra;
    int w = 0, h = 0;
    CaptureStatus cs = grabBgra(bgra, w, h);
    if (cs != CaptureStatus::Ok)
        return cs;

    uint32_t out_size = (format == S2D_FMT_RGB565_RAW || format == S2D_FMT_RGB565_LZ4)
        ? ((uint32_t)target_w * (uint32_t)target_h * 2u)
        : ((uint32_t)target_w * (uint32_t)target_h * 3u / 2u);
    out_buf.resize(out_size);
    if (format == S2D_FMT_RGB565_RAW || format == S2D_FMT_RGB565_LZ4)
        bgraToRgb565(bgra.data(), w, h, w * 4, out_buf.data(), target_w, target_h);
    else
        bgraToNv12(bgra.data(), w, h, w * 4, out_buf.data(), target_w, target_h, limited_range_nv12);
    return CaptureStatus::Ok;
}
