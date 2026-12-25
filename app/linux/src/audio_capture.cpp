#include "audio_capture.hpp"
#include "logger.hpp"
#include "protocol.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include <pulse/pulseaudio.h>

namespace {

std::string toLower(std::string s) {
    for (char& c : s)
        c = (char)std::tolower((unsigned char)c);
    return s;
}

struct SinkEntry {
    std::string name;
    std::string description;
    std::string monitor_source;
};

struct SinkQuery {
    pa_mainloop* ml = nullptr;
    pa_context* ctx = nullptr;
    bool ready = false;
    bool failed = false;
    bool server_done = false;
    bool sinks_done = false;
    std::string default_sink;
    std::vector<SinkEntry> sinks;
    std::string error;
};

void queryContextStateCb(pa_context* c, void* userdata) {
    SinkQuery* q = static_cast<SinkQuery*>(userdata);
    pa_context_state_t st = pa_context_get_state(c);
    if (st == PA_CONTEXT_READY) {
        q->ready = true;
    } else if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
        q->failed = true;
        const char* err = pa_strerror(pa_context_errno(c));
        if (err)
            q->error = err;
    }
}

void serverInfoCb(pa_context* c, const pa_server_info* i, void* userdata) {
    (void)c;
    SinkQuery* q = static_cast<SinkQuery*>(userdata);
    if (i && i->default_sink_name)
        q->default_sink = i->default_sink_name;
    q->server_done = true;
}

void sinkListCb(pa_context* c, const pa_sink_info* i, int eol, void* userdata) {
    (void)c;
    SinkQuery* q = static_cast<SinkQuery*>(userdata);
    if (eol < 0) {
        q->error = "failed to enumerate audio output devices";
        q->sinks_done = true;
        return;
    }
    if (!i) {
        if (eol)
            q->sinks_done = true;
        return;
    }
    SinkEntry e;
    if (i->name)
        e.name = i->name;
    if (i->description)
        e.description = i->description;
    if (i->monitor_source_name)
        e.monitor_source = i->monitor_source_name;
    if (e.monitor_source.empty() && !e.name.empty())
        e.monitor_source = e.name + ".monitor";
    q->sinks.push_back(std::move(e));
}

bool iterateWait(SinkQuery& q, const bool& done, int timeout_ms, const char* what) {
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(timeout_ms);
    while (!done && !q.failed) {
        if (std::chrono::steady_clock::now() >= deadline) {
            q.error = std::string("timed out waiting for ") + what;
            return false;
        }
        int ret = 0;
        if (pa_mainloop_iterate(q.ml, 0, &ret) < 0) {
            q.error = "PulseAudio mainloop error";
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return !q.failed && done;
}

bool querySinks(std::vector<SinkEntry>& sinks, std::string& default_sink,
                std::string& error) {
    SinkQuery q;
    q.ml = pa_mainloop_new();
    if (!q.ml) {
        error = "pa_mainloop_new failed";
        return false;
    }
    q.ctx = pa_context_new(pa_mainloop_get_api(q.ml), "switch2-display");
    if (!q.ctx) {
        pa_mainloop_free(q.ml);
        error = "pa_context_new failed";
        return false;
    }
    pa_context_set_state_callback(q.ctx, queryContextStateCb, &q);

    bool ok = false;
    pa_operation* op = nullptr;
    if (pa_context_connect(q.ctx, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
        error = std::string("cannot connect to PulseAudio/PipeWire: ") +
                pa_strerror(pa_context_errno(q.ctx));
    } else {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!q.ready && !q.failed) {
            if (std::chrono::steady_clock::now() >= deadline) {
                q.error = "timed out connecting to PulseAudio/PipeWire";
                break;
            }
            int ret = 0;
            if (pa_mainloop_iterate(q.ml, 0, &ret) < 0) {
                q.error = "PulseAudio mainloop error";
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (q.ready) {
            op = pa_context_get_server_info(q.ctx, serverInfoCb, &q);
            if (!op) {
                q.error = "server info request failed";
            } else {
                bool got = iterateWait(q, q.server_done, 2000, "server info");
                pa_operation_unref(op);
                op = nullptr;
                if (got) {
                    op = pa_context_get_sink_info_list(q.ctx, sinkListCb, &q);
                    if (!op) {
                        q.error = "sink list request failed";
                    } else {
                        bool got_sinks = iterateWait(q, q.sinks_done, 3000, "sink list");
                        pa_operation_unref(op);
                        op = nullptr;
                        if (got_sinks) {
                            sinks = std::move(q.sinks);
                            default_sink = q.default_sink;
                            ok = true;
                        }
                    }
                }
            }
        }
        if (!ok && error.empty()) {
            error = q.error.empty() ? "PulseAudio/PipeWire query failed" : q.error;
        }
    }

    if (op)
        pa_operation_unref(op);
    pa_context_set_state_callback(q.ctx, nullptr, nullptr);
    pa_context_disconnect(q.ctx);
    pa_context_unref(q.ctx);
    pa_mainloop_free(q.ml);
    return ok;
}

bool resolveSink(const std::string& wanted, SinkEntry& chosen, std::string& error) {
    std::vector<SinkEntry> sinks;
    std::string default_sink;
    if (!querySinks(sinks, default_sink, error))
        return false;
    if (sinks.empty()) {
        error = "No audio output devices found";
        return false;
    }
    if (wanted.empty()) {
        for (const auto& s : sinks) {
            if (!default_sink.empty() && s.name == default_sink) {
                chosen = s;
                return true;
            }
        }
        chosen = sinks.front();
        return true;
    }
    std::string needle = toLower(wanted);
    for (const auto& s : sinks) {
        if (toLower(s.description).find(needle) != std::string::npos ||
            toLower(s.name).find(needle) != std::string::npos) {
            chosen = s;
            return true;
        }
    }
    error = "Audio device not found: " + wanted;
    return false;
}

} // namespace

struct AudioCapture::Impl {
    pa_threaded_mainloop* ml = nullptr;
    pa_context* ctx = nullptr;
    pa_stream* stream = nullptr;
    bool ctx_ready = false;
    bool ctx_failed = false;
    bool stream_ready = false;
    bool stream_failed = false;
    bool loop_started = false;
    std::string error;
    PcmCallback cb;
    std::vector<uint8_t> pending;

    static void contextStateCb(pa_context* c, void* userdata) {
        Impl* im = static_cast<Impl*>(userdata);
        pa_context_state_t st = pa_context_get_state(c);
        if (st == PA_CONTEXT_READY) {
            im->ctx_ready = true;
        } else if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
            im->ctx_failed = true;
            const char* err = pa_strerror(pa_context_errno(c));
            if (err)
                im->error = err;
        }
        if (im->ml)
            pa_threaded_mainloop_signal(im->ml, 0);
    }

    static void streamStateCb(pa_stream* s, void* userdata) {
        Impl* im = static_cast<Impl*>(userdata);
        pa_stream_state_t st = pa_stream_get_state(s);
        if (st == PA_STREAM_READY) {
            im->stream_ready = true;
        } else if (st == PA_STREAM_FAILED || st == PA_STREAM_TERMINATED) {
            im->stream_failed = true;
            const char* err = pa_strerror(pa_context_errno(pa_stream_get_context(s)));
            if (err) {
                im->error = err;
                s2d::log("[audio] capture stream error: %s", err);
            }
        }
        if (im->ml)
            pa_threaded_mainloop_signal(im->ml, 0);
    }

    static void streamReadCb(pa_stream* s, size_t nbytes, void* userdata) {
        (void)nbytes;
        Impl* im = static_cast<Impl*>(userdata);
        for (;;) {
            size_t avail = pa_stream_readable_size(s);
            if (avail == 0)
                break;
            const void* data = nullptr;
            size_t bytes = 0;
            if (pa_stream_peek(s, &data, &bytes) < 0)
                break;
            if (bytes == 0 || !data) {
                // Hole in the stream: emit silence for the missing bytes.
                if (bytes > 0)
                    im->pending.insert(im->pending.end(), bytes, 0);
                pa_stream_drop(s);
            } else {
                const uint8_t* p = static_cast<const uint8_t*>(data);
                im->pending.insert(im->pending.end(), p, p + bytes);
                pa_stream_drop(s);
            }
            constexpr size_t kChunk = S2D_AUDIO_CHUNK_BYTES;
            while (im->pending.size() >= kChunk) {
                if (im->cb) {
                    im->cb(reinterpret_cast<const int16_t*>(im->pending.data()),
                           kChunk / 4u);
                }
                im->pending.erase(im->pending.begin(), im->pending.begin() + kChunk);
            }
        }
    }

    void teardownLocked() {
        if (stream) {
            pa_stream_set_read_callback(stream, nullptr, nullptr);
            pa_stream_set_state_callback(stream, nullptr, nullptr);
            pa_stream_disconnect(stream);
            pa_stream_unref(stream);
            stream = nullptr;
        }
        if (ctx) {
            pa_context_set_state_callback(ctx, nullptr, nullptr);
            pa_context_disconnect(ctx);
            pa_context_unref(ctx);
            ctx = nullptr;
        }
        ctx_ready = ctx_failed = false;
        stream_ready = stream_failed = false;
        pending.clear();
        cb = nullptr;
    }
};

AudioCapture::AudioCapture() {
    impl_ = new Impl();
}

AudioCapture::~AudioCapture() {
    stop();
    delete impl_;
    impl_ = nullptr;
}

std::vector<std::string> AudioCapture::listRenderDevices() {
    std::vector<std::string> names;
    std::vector<SinkEntry> sinks;
    std::string def;
    std::string err;
    if (!querySinks(sinks, def, err)) {
        s2d::log("[audio] list devices: %s", err.c_str());
        return names;
    }
    for (const auto& s : sinks) {
        std::string label = !s.description.empty() ? s.description : s.name;
        if (!s.description.empty() && !s.name.empty())
            label += " [" + s.name + "]";
        names.push_back(label);
    }
    return names;
}

bool AudioCapture::start(const std::string& device_name, PcmCallback cb) {
    stop();
    last_error_.clear();

    SinkEntry chosen;
    if (!resolveSink(device_name, chosen, last_error_))
        return false;
    if (chosen.monitor_source.empty()) {
        last_error_ = "Selected audio device has no monitor source";
        return false;
    }

    Impl* im = impl_;
    im->cb = std::move(cb);
    im->pending.clear();
    im->ctx_ready = im->ctx_failed = false;
    im->stream_ready = im->stream_failed = false;
    im->error.clear();

    im->ml = pa_threaded_mainloop_new();
    if (!im->ml) {
        last_error_ = "pa_threaded_mainloop_new failed";
        return false;
    }
    im->ctx = pa_context_new(pa_threaded_mainloop_get_api(im->ml), "switch2-display");
    if (!im->ctx) {
        pa_threaded_mainloop_free(im->ml);
        im->ml = nullptr;
        last_error_ = "pa_context_new failed";
        return false;
    }
    pa_context_set_state_callback(im->ctx, &Impl::contextStateCb, im);
    if (pa_threaded_mainloop_start(im->ml) < 0) {
        pa_context_unref(im->ctx);
        im->ctx = nullptr;
        pa_threaded_mainloop_free(im->ml);
        im->ml = nullptr;
        last_error_ = "pa_threaded_mainloop_start failed";
        return false;
    }
    im->loop_started = true;

    bool ok = false;
    pa_threaded_mainloop_lock(im->ml);
    if (pa_context_connect(im->ctx, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
        const char* err = pa_strerror(pa_context_errno(im->ctx));
        last_error_ = std::string("cannot connect to PulseAudio/PipeWire: ") +
                      (err ? err : "unknown error");
    } else {
        while (!im->ctx_ready && !im->ctx_failed)
            pa_threaded_mainloop_wait(im->ml);
        if (im->ctx_failed) {
            last_error_ = "PulseAudio/PipeWire connection failed: " +
                          (im->error.empty() ? std::string("unknown error") : im->error);
        } else {
            pa_sample_spec ss;
            ss.format = PA_SAMPLE_S16LE;
            ss.rate = S2D_AUDIO_SAMPLE_RATE;
            ss.channels = S2D_AUDIO_CHANNELS;
            im->stream = pa_stream_new(im->ctx, "loopback", &ss, nullptr);
            if (!im->stream) {
                last_error_ = "pa_stream_new failed";
            } else {
                pa_stream_set_state_callback(im->stream, &Impl::streamStateCb, im);
                pa_stream_set_read_callback(im->stream, &Impl::streamReadCb, im);
                pa_buffer_attr attr;
                attr.maxlength = (uint32_t)-1;
                attr.tlength = (uint32_t)-1;
                attr.prebuf = (uint32_t)-1;
                attr.minreq = (uint32_t)-1;
                attr.fragsize = S2D_AUDIO_CHUNK_BYTES;
                pa_stream_flags_t flags = (pa_stream_flags_t)(PA_STREAM_ADJUST_LATENCY |
                                                              PA_STREAM_DONT_MOVE);
                if (pa_stream_connect_record(im->stream, chosen.monitor_source.c_str(),
                                             &attr, flags) < 0) {
                    const char* err = pa_strerror(pa_context_errno(im->ctx));
                    last_error_ = std::string("cannot record monitor source: ") +
                                  (err ? err : "unknown error");
                } else {
                    while (!im->stream_ready && !im->stream_failed)
                        pa_threaded_mainloop_wait(im->ml);
                    if (im->stream_failed) {
                        last_error_ = "monitor source stream failed: " +
                                      (im->error.empty() ? std::string("unknown error") : im->error);
                    } else {
                        ok = true;
                    }
                }
            }
        }
    }

    if (!ok) {
        im->teardownLocked();
        pa_threaded_mainloop_unlock(im->ml);
        pa_threaded_mainloop_stop(im->ml);
        pa_threaded_mainloop_free(im->ml);
        im->ml = nullptr;
        im->loop_started = false;
        running_.store(false);
        return false;
    }

    pa_threaded_mainloop_unlock(im->ml);
    running_.store(true);
    std::printf("[audio] Loopback capture: %s (%s -> 48000 Hz 16-bit stereo)\n",
                chosen.description.empty() ? chosen.name.c_str() : chosen.description.c_str(),
                chosen.monitor_source.c_str());
    std::fflush(stdout);
    return true;
}

void AudioCapture::stop() {
    running_.store(false);
    if (!impl_)
        return;
    Impl* im = impl_;
    if (im->ml) {
        pa_threaded_mainloop_lock(im->ml);
        im->teardownLocked();
        pa_threaded_mainloop_unlock(im->ml);
        if (im->loop_started) {
            pa_threaded_mainloop_stop(im->ml);
            im->loop_started = false;
        }
        pa_threaded_mainloop_free(im->ml);
        im->ml = nullptr;
    }
}
