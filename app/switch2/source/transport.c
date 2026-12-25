#include "transport.h"
#include "usb_sw2.h"
#include "protocol.h"
#include "lz4_tiny.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define USB_PAGE_SIZE 0x1000u
#define PKT_QUEUE_CAP 6

#define AUDIO_RING_CAP   (96u * 1024u)
#define AUDIO_BUF_COUNT  8
#define AUDIO_BUF_SIZE   0x1000u
#define AUDIO_CHUNK_BYTES S2D_AUDIO_CHUNK_BYTES

typedef struct {
    S2dPacketHeader hdr;
    uint8_t* data;
    uint32_t cap;
} QueuedPacket;

typedef struct {
    bool has_frame;
    bool is_hw;
    uint16_t format;
    uint16_t width;
    uint16_t height;
    uint32_t seq;
    bool limited_range;
    const uint8_t* plane0;
    uint32_t pitch0;
    const uint8_t* plane1;
    uint32_t pitch1;
    uint8_t* cpu_buf;
    VideoFrame hw_frame;
} FrameSlot;

typedef struct {
    Thread rx_thread;
    Thread dec_thread;
    bool rx_started;
    bool dec_started;
    volatile bool stop_flag;
    volatile bool disconnect_flag;

    Mutex status_lock;
    TransportStatus status;

    Mutex q_lock;
    CondVar q_not_empty;
    CondVar q_not_full;
    QueuedPacket q_items[PKT_QUEUE_CAP];
    int q_head;
    int q_tail;
    int q_count;

    bool has_pending_frame;
    QueuedPacket pending_frame;

    uint8_t* tile_canvas;
    uint8_t* decomp_buf;
    VideoDecoder h264_dec;
    bool h264_open;
    uint16_t h264_w;
    uint16_t h264_h;

    Mutex frame_lock;
    CondVar frame_not_empty;
    FrameSlot ready_slot;
    FrameSlot render_slot;
    uint8_t* cpu_pool[2];

    uint8_t* usb_page;
    u32 usb_urb_id;
    bool usb_urb_pending;
    uint8_t* usb_stream;
    size_t usb_stream_cap;
    size_t usb_stream_have;

    Mutex audio_lock;
    uint8_t* audio_ring;
    size_t audio_ring_head;
    size_t audio_ring_tail;
    size_t audio_ring_count;
    bool audio_initialized;
    bool audio_started;
    Thread audio_thread;

    int tcp_listen_fd;
    int tcp_client_fd;
    int udp_disc_fd;

    Mutex tx_lock;

    Mutex rumble_lock;
    bool rumble_pending;
    S2dRumblePayload rumble;
} TransportState;

static TransportState g_tr;

static void setNonBlock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void createTcpListenerSocket(void) {
    if (g_tr.tcp_listen_fd >= 0)
        return;

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd >= 0) {
        int yes = 1;
        setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        setNonBlock(lfd);

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(S2D_TCP_PORT);
        sa.sin_addr.s_addr = htonl(INADDR_ANY);

        if (bind(lfd, (struct sockaddr*)&sa, sizeof(sa)) == 0 && listen(lfd, 2) == 0) {
            g_tr.tcp_listen_fd = lfd;
            g_tr.status.net_available = true;
        } else {
            close(lfd);
        }
    }
}

static void createUdpDiscoverySocket(void) {
    if (g_tr.udp_disc_fd >= 0)
        return;

    int ufd = socket(AF_INET, SOCK_DGRAM, 0);
    if (ufd >= 0) {
        int yes = 1;
        setsockopt(ufd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
        setNonBlock(ufd);

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(S2D_UDP_PORT);
        sa.sin_addr.s_addr = htonl(INADDR_ANY);

        if (bind(ufd, (struct sockaddr*)&sa, sizeof(sa)) == 0) {
            g_tr.udp_disc_fd = ufd;
        } else {
            close(ufd);
        }
    }
}

static void refreshNetworkIp(void) {
    Result nrc = nifmInitialize(NifmServiceType_User);
    if (R_SUCCEEDED(nrc)) {
        u32 ip = 0;
        char ipbuf[32];
        if (R_SUCCEEDED(nifmGetCurrentIpAddress(&ip)) && ip != 0) {
            struct in_addr addr;
            addr.s_addr = ip;
            snprintf(ipbuf, sizeof(ipbuf), "%s", inet_ntoa(addr));
        } else {
            snprintf(ipbuf, sizeof(ipbuf), "0.0.0.0 (no link)");
        }
        mutexLock(&g_tr.status_lock);
        if (strcmp(g_tr.status.ip_str, ipbuf) != 0)
            snprintf(g_tr.status.ip_str, sizeof(g_tr.status.ip_str), "%s", ipbuf);
        mutexUnlock(&g_tr.status_lock);
        nifmExit();
    }
}

static void setupSockets(void) {
    Result rc = socketInitializeDefault();
    g_tr.status.net_init_rc = rc;
    if (R_FAILED(rc)) {
        snprintf(g_tr.status.ip_str, sizeof(g_tr.status.ip_str), "socket err 0x%x", rc);
        return;
    }

    refreshNetworkIp();
    createTcpListenerSocket();
    createUdpDiscoverySocket();
}

// Called periodically from the RX thread so that Wi-Fi/hotspot connections
// that come up after the app started still get sockets and a fresh IP display.
static void ensureSocketsAndIp(bool force_ip) {
    static u64 last_ip_tick = 0;
    static u64 last_sock_tick = 0;
    u64 now = armGetSystemTick();

    if (g_tr.tcp_listen_fd < 0 || g_tr.udp_disc_fd < 0) {
        if (!last_sock_tick || armTicksToNs(now - last_sock_tick) >= 2000000000ULL) {
            last_sock_tick = now;
            if (R_FAILED(g_tr.status.net_init_rc)) {
                Result rc = socketInitializeDefault();
                mutexLock(&g_tr.status_lock);
                g_tr.status.net_init_rc = rc;
                if (R_SUCCEEDED(rc) && g_tr.status.ip_str[0] == 's')
                    snprintf(g_tr.status.ip_str, sizeof(g_tr.status.ip_str), "0.0.0.0");
                mutexUnlock(&g_tr.status_lock);
            }
            if (R_SUCCEEDED(g_tr.status.net_init_rc)) {
                createTcpListenerSocket();
                createUdpDiscoverySocket();
            }
        }
    }

    if (force_ip || !last_ip_tick || armTicksToNs(now - last_ip_tick) >= 3000000000ULL) {
        last_ip_tick = now;
        if (R_SUCCEEDED(g_tr.status.net_init_rc))
            refreshNetworkIp();
    }
}

static void serviceDiscoveryUdp(void) {
    if (g_tr.udp_disc_fd < 0)
        return;

    char buf[64];
    struct sockaddr_in peer;
    socklen_t peer_len = sizeof(peer);
    ssize_t n = recvfrom(g_tr.udp_disc_fd, buf, sizeof(buf) - 1, 0,
                         (struct sockaddr*)&peer, &peer_len);
    if (n > 0) {
        buf[n] = '\0';
        if (strncmp(buf, S2D_DISCOVER_REQ, strlen(S2D_DISCOVER_REQ)) == 0) {
            char rsp[64];
            snprintf(rsp, sizeof(rsp), "%s:%u", S2D_DISCOVER_RSP, (unsigned)S2D_TCP_PORT);
            sendto(g_tr.udp_disc_fd, rsp, strlen(rsp), 0,
                   (struct sockaddr*)&peer, peer_len);
        }
    }
}

static void sendAck(TransportKind kind, int tcp_fd, uint32_t status, uint32_t rc) {
    S2dPacketHeader hdr = {
        .magic = S2D_MAGIC,
        .version = S2D_VERSION,
        .type = S2D_PKT_ACK,
        .format = S2D_FMT_NONE,
        .width = 0,
        .height = 0,
        .flags = 0,
        .seq = 0,
        .payload_size = sizeof(S2dAckPayload),
    };
    S2dAckPayload body = { .status = status, .result_code = rc };
    uint8_t pkt[sizeof(hdr) + sizeof(body)];
    memcpy(pkt, &hdr, sizeof(hdr));
    memcpy(pkt + sizeof(hdr), &body, sizeof(body));

    mutexLock(&g_tr.tx_lock);
    if (kind == TRANSPORT_TCP && tcp_fd >= 0 && g_tr.tcp_client_fd == tcp_fd) {
        send(tcp_fd, pkt, sizeof(pkt), 0);
    } else if (kind == TRANSPORT_USB) {
        if (usbSw2IsConfigured())
            usbSw2Write(pkt, sizeof(pkt));
    }
    mutexUnlock(&g_tr.tx_lock);
}

bool transportSendInput(const S2dInputPayload* input) {
    if (!input)
        return false;

    S2dPacketHeader hdr = {
        .magic = S2D_MAGIC,
        .version = S2D_VERSION,
        .type = S2D_PKT_INPUT,
        .format = S2D_FMT_NONE,
        .width = 0,
        .height = 0,
        .flags = 0,
        .seq = 0,
        .payload_size = sizeof(S2dInputPayload),
    };
    uint8_t pkt[sizeof(hdr) + sizeof(S2dInputPayload)];
    memcpy(pkt, &hdr, sizeof(hdr));
    memcpy(pkt + sizeof(hdr), input, sizeof(*input));

    bool ok = false;
    mutexLock(&g_tr.tx_lock);
    TransportKind kind = TRANSPORT_NONE;
    mutexLock(&g_tr.status_lock);
    if (g_tr.status.connected)
        kind = g_tr.status.active_kind;
    mutexUnlock(&g_tr.status_lock);

    if (kind == TRANSPORT_TCP) {
        int fd = g_tr.tcp_client_fd;
        if (fd >= 0) {
            ssize_t n = send(fd, pkt, sizeof(pkt), 0);
            ok = (n == (ssize_t)sizeof(pkt));
        }
    } else if (kind == TRANSPORT_USB) {
        if (usbSw2IsConfigured())
            ok = (usbSw2Write(pkt, sizeof(pkt)) == sizeof(pkt));
    }
    mutexUnlock(&g_tr.tx_lock);
    return ok;
}

bool transportGetRumble(S2dRumblePayload* out) {
    if (!out)
        return false;
    bool has = false;
    mutexLock(&g_tr.rumble_lock);
    if (g_tr.rumble_pending) {
        *out = g_tr.rumble;
        g_tr.rumble_pending = false;
        has = true;
    }
    mutexUnlock(&g_tr.rumble_lock);
    return has;
}

static void storeRumble(const uint8_t* payload, uint32_t size) {
    if (!payload || size != sizeof(S2dRumblePayload))
        return;
    S2dRumblePayload rp;
    memcpy(&rp, payload, sizeof(rp));
    mutexLock(&g_tr.rumble_lock);
    g_tr.rumble = rp;
    g_tr.rumble_pending = true;
    mutexUnlock(&g_tr.rumble_lock);
}

static void clearPacketQueue(void) {
    mutexLock(&g_tr.q_lock);
    g_tr.q_head = 0;
    g_tr.q_tail = 0;
    g_tr.q_count = 0;
    g_tr.has_pending_frame = false;
    condvarWakeAll(&g_tr.q_not_full);
    mutexUnlock(&g_tr.q_lock);
}

static void audioResetRing(void) {
    if (!g_tr.audio_ring)
        return;
    mutexLock(&g_tr.audio_lock);
    g_tr.audio_ring_head = 0;
    g_tr.audio_ring_tail = 0;
    g_tr.audio_ring_count = 0;
    mutexUnlock(&g_tr.audio_lock);
}

static void audioPush(const uint8_t* data, uint32_t size) {
    if (!data || size == 0 || size > S2D_MAX_PAYLOAD || !g_tr.audio_ring)
        return;

    mutexLock(&g_tr.audio_lock);
    if (g_tr.audio_ring_count + size > AUDIO_RING_CAP) {
        size_t drop = g_tr.audio_ring_count + size - AUDIO_RING_CAP;
        if (drop > g_tr.audio_ring_count)
            drop = g_tr.audio_ring_count;
        g_tr.audio_ring_head = (g_tr.audio_ring_head + drop) % AUDIO_RING_CAP;
        g_tr.audio_ring_count -= drop;
    }
    for (uint32_t i = 0; i < size; i++) {
        g_tr.audio_ring[g_tr.audio_ring_tail] = data[i];
        g_tr.audio_ring_tail = (g_tr.audio_ring_tail + 1) % AUDIO_RING_CAP;
    }
    g_tr.audio_ring_count += size;
    mutexUnlock(&g_tr.audio_lock);

    mutexLock(&g_tr.status_lock);
    g_tr.status.audio_packets++;
    g_tr.status.audio_streaming = true;
    mutexUnlock(&g_tr.status_lock);
}

static bool enqueuePacket(const S2dPacketHeader* hdr, const uint8_t* payload) {
    if (hdr->type == S2D_PKT_AUDIO) {
        audioPush(payload, hdr->payload_size);
        return true;
    }

    if (hdr->type == S2D_PKT_HELLO)
        return true;

    if (hdr->type == S2D_PKT_FRAME) {
        mutexLock(&g_tr.q_lock);
        g_tr.pending_frame.hdr = *hdr;
        if (hdr->payload_size > 0 && payload && g_tr.pending_frame.data)
            memcpy(g_tr.pending_frame.data, payload, hdr->payload_size);
        g_tr.has_pending_frame = true;
        condvarWakeOne(&g_tr.q_not_empty);
        mutexUnlock(&g_tr.q_lock);
        return true;
    }

    mutexLock(&g_tr.q_lock);
    while (g_tr.q_count == PKT_QUEUE_CAP && !g_tr.stop_flag && !g_tr.disconnect_flag) {
        condvarWaitTimeout(&g_tr.q_not_full, &g_tr.q_lock, 20000000ULL);
    }
    if (g_tr.stop_flag || g_tr.disconnect_flag) {
        mutexUnlock(&g_tr.q_lock);
        return false;
    }

    QueuedPacket* slot = &g_tr.q_items[g_tr.q_tail];
    slot->hdr = *hdr;
    if (hdr->payload_size > 0 && payload)
        memcpy(slot->data, payload, hdr->payload_size);

    g_tr.q_tail = (g_tr.q_tail + 1) % PKT_QUEUE_CAP;
    g_tr.q_count++;
    condvarWakeOne(&g_tr.q_not_empty);
    mutexUnlock(&g_tr.q_lock);
    return true;
}

static void closeH264Locked(void) {
    mutexLock(&g_tr.frame_lock);
    if (g_tr.ready_slot.has_frame && g_tr.ready_slot.is_hw && g_tr.h264_open) {
        videoDecoderReleaseFrame(&g_tr.h264_dec, &g_tr.ready_slot.hw_frame);
        g_tr.ready_slot.has_frame = false;
        g_tr.ready_slot.is_hw = false;
    }
    if (g_tr.render_slot.has_frame && g_tr.render_slot.is_hw && g_tr.h264_open) {
        videoDecoderReleaseFrame(&g_tr.h264_dec, &g_tr.render_slot.hw_frame);
        g_tr.render_slot.has_frame = false;
        g_tr.render_slot.is_hw = false;
    }
    mutexUnlock(&g_tr.frame_lock);

    if (g_tr.h264_open) {
        videoDecoderClose(&g_tr.h264_dec);
        g_tr.h264_open = false;
        g_tr.h264_w = 0;
        g_tr.h264_h = 0;
    }
}

static void publishCpuFrame(uint16_t raw_fmt, uint16_t w, uint16_t h, uint32_t seq, const uint8_t* src, uint32_t raw_size) {
    mutexLock(&g_tr.frame_lock);
    uint8_t* dst = (g_tr.render_slot.has_frame && !g_tr.render_slot.is_hw &&
                    g_tr.render_slot.cpu_buf == g_tr.cpu_pool[0])
                   ? g_tr.cpu_pool[1] : g_tr.cpu_pool[0];

    if (g_tr.ready_slot.has_frame && g_tr.ready_slot.is_hw && g_tr.h264_open) {
        videoDecoderReleaseFrame(&g_tr.h264_dec, &g_tr.ready_slot.hw_frame);
    }

    memcpy(dst, src, raw_size);
    g_tr.ready_slot.has_frame = true;
    g_tr.ready_slot.is_hw = false;
    g_tr.ready_slot.format = raw_fmt;
    g_tr.ready_slot.width = w;
    g_tr.ready_slot.height = h;
    g_tr.ready_slot.seq = seq;
    g_tr.ready_slot.limited_range = false;
    g_tr.ready_slot.cpu_buf = dst;
    g_tr.ready_slot.plane0 = dst;
    g_tr.ready_slot.pitch0 = (raw_fmt == S2D_FMT_RGB565_RAW) ? ((uint32_t)w * 2u) : (uint32_t)w;
    g_tr.ready_slot.plane1 = (raw_fmt == S2D_FMT_NV12_RAW) ? (dst + (size_t)w * (size_t)h) : NULL;
    g_tr.ready_slot.pitch1 = (raw_fmt == S2D_FMT_NV12_RAW) ? (uint32_t)w : 0;
    condvarWakeAll(&g_tr.frame_not_empty);
    mutexUnlock(&g_tr.frame_lock);

    mutexLock(&g_tr.status_lock);
    g_tr.status.frames_received++;
    g_tr.status.last_seq = seq;
    g_tr.status.frame_width = w;
    g_tr.status.frame_height = h;
    g_tr.status.frame_format = raw_fmt;
    mutexUnlock(&g_tr.status_lock);
}

static void publishHwFrame(VideoFrame* vf, uint32_t seq) {
    mutexLock(&g_tr.frame_lock);
    if (g_tr.ready_slot.has_frame && g_tr.ready_slot.is_hw && g_tr.h264_open) {
        videoDecoderReleaseFrame(&g_tr.h264_dec, &g_tr.ready_slot.hw_frame);
    }
    g_tr.ready_slot.has_frame = true;
    g_tr.ready_slot.is_hw = true;
    g_tr.ready_slot.format = S2D_FMT_H264;
    g_tr.ready_slot.width = (uint16_t)vf->width;
    g_tr.ready_slot.height = (uint16_t)vf->height;
    g_tr.ready_slot.seq = seq;
    g_tr.ready_slot.limited_range = true;
    g_tr.ready_slot.hw_frame = *vf;
    g_tr.ready_slot.plane0 = vf->planes[0];
    g_tr.ready_slot.pitch0 = vf->pitches[0];
    g_tr.ready_slot.plane1 = vf->planes[1];
    g_tr.ready_slot.pitch1 = vf->pitches[1];
    condvarWakeAll(&g_tr.frame_not_empty);
    mutexUnlock(&g_tr.frame_lock);

    mutexLock(&g_tr.status_lock);
    g_tr.status.frames_received++;
    g_tr.status.last_seq = seq;
    g_tr.status.frame_width = (uint16_t)vf->width;
    g_tr.status.frame_height = (uint16_t)vf->height;
    g_tr.status.frame_format = S2D_FMT_H264;
    mutexUnlock(&g_tr.status_lock);
}

static bool applyTileNv12(const uint8_t* comp, uint32_t comp_size, uint16_t w, uint16_t h) {
    size_t max_dec = sizeof(S2dTileHeader) + (size_t)((w + 63u) / 64u) * ((h + 63u) / 64u) * (2u + 64u * 96u);
    if (max_dec > S2D_MAX_PAYLOAD) max_dec = S2D_MAX_PAYLOAD;

    int dec = lz4t_decompress(comp, comp_size, g_tr.decomp_buf, max_dec);
    if (dec < (int)sizeof(S2dTileHeader))
        return false;

    S2dTileHeader th;
    memcpy(&th, g_tr.decomp_buf, sizeof(th));
    if (th.tile_size != S2D_TILE_SIZE || th.cols == 0 || th.rows == 0)
        return false;

    const size_t tile_bytes = 2u + (size_t)S2D_TILE_SIZE * (size_t)S2D_TILE_SIZE * 3u / 2u;
    if ((size_t)dec < sizeof(S2dTileHeader) + (size_t)th.tile_count * tile_bytes)
        return false;

    uint8_t* y_dst = g_tr.tile_canvas;
    uint8_t* uv_dst = g_tr.tile_canvas + (size_t)w * (size_t)h;
    const uint8_t* p = g_tr.decomp_buf + sizeof(S2dTileHeader);

    for (uint16_t i = 0; i < th.tile_count; i++) {
        uint16_t idx = 0;
        memcpy(&idx, p, 2);
        p += 2;
        const uint8_t* ty_src = p;
        const uint8_t* tuv_src = p + (size_t)S2D_TILE_SIZE * (size_t)S2D_TILE_SIZE;
        p += tile_bytes - 2u;

        uint32_t tx = (idx % th.cols) * S2D_TILE_SIZE;
        uint32_t ty = (idx / th.cols) * S2D_TILE_SIZE;
        if (tx >= w || ty >= h) continue;

        uint32_t cw = (w - tx < S2D_TILE_SIZE) ? (w - tx) : S2D_TILE_SIZE;
        uint32_t ch = (h - ty < S2D_TILE_SIZE) ? (h - ty) : S2D_TILE_SIZE;

        for (uint32_t r = 0; r < ch; r++) {
            memcpy(y_dst + (size_t)(ty + r) * w + tx, ty_src + (size_t)r * S2D_TILE_SIZE, cw);
        }
        uint32_t ch2 = ch >> 1;
        uint32_t ty2 = ty >> 1;
        for (uint32_t r = 0; r < ch2; r++) {
            memcpy(uv_dst + (size_t)(ty2 + r) * w + tx, tuv_src + (size_t)r * S2D_TILE_SIZE, cw);
        }
    }
    return true;
}

static void decThreadMain(void* arg) {
    (void)arg;

    uint8_t* local_buf = (uint8_t*)malloc(S2D_MAX_PAYLOAD);
    if (!local_buf)
        return;

    while (!g_tr.stop_flag) {
        S2dPacketHeader hdr;
        bool got = false;

        mutexLock(&g_tr.q_lock);
        while (g_tr.q_count == 0 && !g_tr.has_pending_frame && !g_tr.stop_flag) {
            condvarWaitTimeout(&g_tr.q_not_empty, &g_tr.q_lock, 20000000ULL);
        }
        if (!g_tr.stop_flag) {
            if (g_tr.q_count > 0) {
                QueuedPacket* slot = &g_tr.q_items[g_tr.q_head];
                hdr = slot->hdr;
                if (hdr.payload_size > 0)
                    memcpy(local_buf, slot->data, hdr.payload_size);
                g_tr.q_head = (g_tr.q_head + 1) % PKT_QUEUE_CAP;
                g_tr.q_count--;
                condvarWakeOne(&g_tr.q_not_full);
                got = true;
            } else if (g_tr.has_pending_frame) {
                hdr = g_tr.pending_frame.hdr;
                if (hdr.payload_size > 0 && g_tr.pending_frame.data)
                    memcpy(local_buf, g_tr.pending_frame.data, hdr.payload_size);
                g_tr.has_pending_frame = false;
                got = true;
            }
        }
        mutexUnlock(&g_tr.q_lock);

        if (!got)
            continue;

        if (hdr.type == S2D_PKT_DISCONNECT) {
            closeH264Locked();
            continue;
        }

        if (hdr.type == S2D_PKT_H264_CONFIG) {
            closeH264Locked();
            if (hdr.width > 0 && hdr.height > 0 && hdr.width <= S2D_MAX_WIDTH &&
                hdr.height <= S2D_MAX_HEIGHT && hdr.payload_size > 0) {
                VideoDecoderConfig cfg = {
                    .codec = ViddecCodec_H264,
                    .width = hdr.width,
                    .height = hdr.height,
                    .image_count = 4,
                    .frame_rate = 120,
                    .tiling = ViddecTilingMode_PitchLinear,
                    .color_policy = 0,
                    .max_sample_size = (u64)hdr.width * hdr.height,
                    .codec_config = local_buf,
                    .codec_config_size = hdr.payload_size,
                };
                Result drc = videoDecoderCreate(&g_tr.h264_dec, &cfg);
                if (R_FAILED(drc)) {
                    cfg.frame_rate = 60;
                    drc = videoDecoderCreate(&g_tr.h264_dec, &cfg);
                }
                TransportKind tk;
                int cfd;
                mutexLock(&g_tr.status_lock);
                tk = g_tr.status.active_kind;
                cfd = g_tr.tcp_client_fd;
                g_tr.status.h264_probe_rc = drc;
                g_tr.status.h264_hw_supported = R_SUCCEEDED(drc);
                mutexUnlock(&g_tr.status_lock);

                if (R_SUCCEEDED(drc)) {
                    g_tr.h264_open = true;
                    g_tr.h264_w = hdr.width;
                    g_tr.h264_h = hdr.height;
                    sendAck(tk, cfd, S2D_ACK_OK, 0);
                } else {
                    sendAck(tk, cfd, S2D_ACK_NO_H264, drc);
                }
            }
            continue;
        }

        if (hdr.type != S2D_PKT_FRAME)
            continue;

        if (hdr.width == 0 || hdr.height == 0 ||
            hdr.width > S2D_MAX_WIDTH || hdr.height > S2D_MAX_HEIGHT)
            continue;

        if (hdr.format == S2D_FMT_H264) {
            if (!g_tr.h264_open || hdr.width != g_tr.h264_w || hdr.height != g_tr.h264_h)
                continue;

            Result src = videoDecoderSubmit(&g_tr.h264_dec, local_buf, hdr.payload_size,
                                            (s64)hdr.seq * 8333333LL, false, 50000000ULL);
            if (R_SUCCEEDED(src)) {
                VideoFrame latest = {0};
                bool have_vf = false;
                VideoFrame tmp = {0};
                while (R_SUCCEEDED(videoDecoderGetFrame(&g_tr.h264_dec, &tmp, have_vf ? 0 : 12000000ULL))) {
                    if (have_vf)
                        videoDecoderReleaseFrame(&g_tr.h264_dec, &latest);
                    latest = tmp;
                    have_vf = true;
                }
                if (have_vf) {
                    bool superseded = false;
                    mutexLock(&g_tr.q_lock);
                    superseded = g_tr.has_pending_frame;
                    mutexUnlock(&g_tr.q_lock);
                    if (superseded) {
                        videoDecoderReleaseFrame(&g_tr.h264_dec, &latest);
                    } else {
                        publishHwFrame(&latest, hdr.seq);
                    }
                }
            }
            continue;
        }

        uint32_t raw_size = s2d_raw_frame_size(hdr.format, hdr.width, hdr.height);
        if (raw_size == 0 || raw_size > S2D_MAX_PAYLOAD)
            continue;

        if (hdr.format == S2D_FMT_TILE_NV12_LZ4) {
            if (applyTileNv12(local_buf, hdr.payload_size, hdr.width, hdr.height)) {
                publishCpuFrame(S2D_FMT_NV12_RAW, hdr.width, hdr.height, hdr.seq,
                                g_tr.tile_canvas, raw_size);
            }
        } else if (hdr.format == S2D_FMT_NV12_RAW || hdr.format == S2D_FMT_RGB565_RAW) {
            if (hdr.payload_size == raw_size)
                publishCpuFrame(hdr.format, hdr.width, hdr.height, hdr.seq, local_buf, raw_size);
        } else if (hdr.format == S2D_FMT_NV12_LZ4 || hdr.format == S2D_FMT_RGB565_LZ4) {
            int dec = lz4t_decompress(local_buf, hdr.payload_size, g_tr.decomp_buf, raw_size);
            if (dec == (int)raw_size) {
                uint16_t raw_fmt = (hdr.format == S2D_FMT_NV12_LZ4) ? S2D_FMT_NV12_RAW : S2D_FMT_RGB565_RAW;
                publishCpuFrame(raw_fmt, hdr.width, hdr.height, hdr.seq, g_tr.decomp_buf, raw_size);
            }
        }
    }

    closeH264Locked();
    free(local_buf);
}

static bool tcpReadExact(int fd, uint8_t* dst, size_t len) {
    size_t got = 0;
    while (got < len) {
        if (g_tr.stop_flag || g_tr.disconnect_flag)
            return false;

        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 50);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (pr == 0)
            continue;

        ssize_t n = recv(fd, dst + got, len - got, 0);
        if (n > 0) {
            got += (size_t)n;
        } else if (n == 0) {
            return false;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                continue;
            return false;
        }
    }
    return true;
}

static void runTcpSession(int fd, uint8_t* rx_buf) {
    int nodelay = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    int rcvbuf = 2 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    memset(g_tr.tile_canvas, 0, S2D_MAX_PAYLOAD);
    audioResetRing();

    mutexLock(&g_tr.status_lock);
    g_tr.status.active_kind = TRANSPORT_TCP;
    g_tr.status.connected = true;
    g_tr.status.frames_received = 0;
    g_tr.status.audio_packets = 0;
    mutexUnlock(&g_tr.status_lock);

    while (!g_tr.stop_flag && !g_tr.disconnect_flag) {
        S2dPacketHeader hdr;
        if (!tcpReadExact(fd, (uint8_t*)&hdr, sizeof(hdr)))
            break;

        if (hdr.magic != S2D_MAGIC || hdr.version != S2D_VERSION || hdr.payload_size > S2D_MAX_PAYLOAD)
            break;

        if (hdr.payload_size > 0) {
            if (!tcpReadExact(fd, rx_buf, hdr.payload_size))
                break;
        }

        if (hdr.type == S2D_PKT_DISCONNECT)
            break;

        if (hdr.type == S2D_PKT_RUMBLE) {
            storeRumble(rx_buf, hdr.payload_size);
            continue;
        }

        if (!enqueuePacket(&hdr, rx_buf))
            break;
    }

    clearPacketQueue();
    S2dPacketHeader bye = {
        .magic = S2D_MAGIC, .version = S2D_VERSION, .type = S2D_PKT_DISCONNECT,
        .format = S2D_FMT_NONE, .width = 0, .height = 0, .flags = 0, .seq = 0, .payload_size = 0,
    };
    enqueuePacket(&bye, NULL);

    mutexLock(&g_tr.tx_lock);
    if (g_tr.disconnect_flag)
        send(fd, &bye, sizeof(bye), 0);
    close(fd);
    if (g_tr.tcp_client_fd == fd)
        g_tr.tcp_client_fd = -1;
    mutexUnlock(&g_tr.tx_lock);
    audioResetRing();

    mutexLock(&g_tr.status_lock);
    g_tr.status.active_kind = TRANSPORT_NONE;
    g_tr.status.connected = false;
    g_tr.status.audio_streaming = false;
    mutexUnlock(&g_tr.status_lock);
    g_tr.disconnect_flag = false;
}

static void usbReadReset(void) {
    g_tr.usb_urb_pending = false;
    g_tr.usb_urb_id = 0;
}

// Nuclear option for a wedged usb:ds session: tear the whole gadget down
// and re-register it. usbDsExit/Initialize soft-detaches the USB device,
// so Windows re-enumerates and every endpoint starts fresh - equivalent to
// re-plugging the cable without the user having to do it.
static void recoverUsbGadget(void) {
    printf("[usb] re-arming USB gadget after repeated read failures\n");
    usbSw2Exit();
    svcSleepThread(200000000ULL);
    const char* fail_step = "ok";
    Result rc = usbSw2Initialize(S2D_USB_VID, S2D_USB_PID, &fail_step);
    mutexLock(&g_tr.status_lock);
    g_tr.status.usb_init_rc = rc;
    g_tr.status.usb_available = R_SUCCEEDED(rc);
    snprintf(g_tr.status.usb_fail_step, sizeof(g_tr.status.usb_fail_step),
             "%s", fail_step ? fail_step : "");
    mutexUnlock(&g_tr.status_lock);
    usbReadReset();
}

static int usbReadChunk(u64 timeout_ns) {
    Event* evt = usbSw2GetReadCompletionEvent();
    if (!evt || !usbSw2IsConfigured())
        return -1;

    if (!g_tr.usb_urb_pending) {
        Result rc = usbSw2ReadAsync(g_tr.usb_page, USB_PAGE_SIZE, &g_tr.usb_urb_id);
        if (R_FAILED(rc)) {
            printf("[usb] PostBufferAsync failed rc=0x%x\n", (unsigned)rc);
            return -1;
        }
        g_tr.usb_urb_pending = true;
    }

    Result wrc = eventWait(evt, timeout_ns);
    if (wrc == KERNELRESULT(TimedOut))
        return 0;
    if (R_FAILED(wrc)) {
        printf("[usb] read eventWait failed rc=0x%x\n", (unsigned)wrc);
        usbSw2CancelRead();
        usbReadReset();
        return -1;
    }

    u32 urb_id = g_tr.usb_urb_id;
    u32 xfer = 0;
    Result rc = usbSw2GetReadResult(urb_id, &xfer);
    usbReadReset();
    if (R_FAILED(rc)) {
        printf("[usb] read report failed rc=0x%x (urb %u)\n", (unsigned)rc, (unsigned)urb_id);
        usbSw2CancelRead();
        usbReadReset();
        return usbSw2IsConfigured() ? 0 : -1;
    }

    if (xfer > USB_PAGE_SIZE)
        xfer = USB_PAGE_SIZE;
    if (xfer == 0)
        return 0;

    size_t space = g_tr.usb_stream_cap - g_tr.usb_stream_have;
    if (xfer > space) {
        size_t drop = (size_t)xfer - space;
        if (drop > g_tr.usb_stream_have)
            drop = g_tr.usb_stream_have;
        if (drop > 0 && g_tr.usb_stream_have > drop)
            memmove(g_tr.usb_stream, g_tr.usb_stream + drop, g_tr.usb_stream_have - drop);
        g_tr.usb_stream_have -= drop;
        space = g_tr.usb_stream_cap - g_tr.usb_stream_have;
        if (xfer > space)
            xfer = (u32)space;
    }

    memcpy(g_tr.usb_stream + g_tr.usb_stream_have, g_tr.usb_page, xfer);
    g_tr.usb_stream_have += xfer;
    return (int)xfer;
}

static void runUsbSession(void) {
    memset(g_tr.tile_canvas, 0, S2D_MAX_PAYLOAD);
    audioResetRing();

    mutexLock(&g_tr.status_lock);
    g_tr.status.active_kind = TRANSPORT_USB;
    g_tr.status.connected = true;
    g_tr.status.frames_received = 0;
    g_tr.status.audio_packets = 0;
    mutexUnlock(&g_tr.status_lock);

    u64 last_rx_ticks = armGetSystemTick();
    bool keep_going = true;
    u32 resync_events = 0;
    u32 rx_chunks = 0;
    size_t rx_bytes = 0;

    while (!g_tr.stop_flag && !g_tr.disconnect_flag && keep_going) {
        while (g_tr.usb_stream_have >= sizeof(S2dPacketHeader)) {
            uint8_t* stream = g_tr.usb_stream;
            size_t have = g_tr.usb_stream_have;
            S2dPacketHeader hdr;
            memcpy(&hdr, stream, sizeof(hdr));

            if (hdr.magic != S2D_MAGIC || hdr.version != S2D_VERSION ||
                hdr.payload_size > S2D_MAX_PAYLOAD) {
                if (resync_events < 8) {
                    printf("[usb] resync #%u: bad header magic=0x%08x ver=%u type=%u size=%u (have=%zu)\n",
                           (unsigned)(resync_events + 1), (unsigned)hdr.magic,
                           (unsigned)hdr.version, (unsigned)hdr.type,
                           (unsigned)hdr.payload_size, have);
                }
                resync_events++;

                size_t skip = 1;
                while (skip + 4 <= have) {
                    uint32_t m = 0;
                    memcpy(&m, stream + skip, 4);
                    if (m == S2D_MAGIC) break;
                    skip++;
                }
                if (skip + 4 > have)
                    skip = have;  
                if (skip < have)
                    memmove(stream, stream + skip, have - skip);
                g_tr.usb_stream_have = have - skip;
                continue;
            }

            size_t total = sizeof(S2dPacketHeader) + (size_t)hdr.payload_size;
            if (have < total)
                break;

            if (hdr.type == S2D_PKT_DISCONNECT) {
                keep_going = false;
            } else if (hdr.type == S2D_PKT_RUMBLE) {
                storeRumble(stream + sizeof(S2dPacketHeader), hdr.payload_size);
            } else {
                keep_going = enqueuePacket(&hdr, stream + sizeof(S2dPacketHeader));
            }
            if (have > total)
                memmove(stream, stream + total, have - total);
            g_tr.usb_stream_have = have - total;
            if (!keep_going)
                break;
        }

        if (!keep_going)
            break;

        int n = usbReadChunk(50000000ULL);
        if (n < 0)
            break;
        if (n > 0) {
            last_rx_ticks = armGetSystemTick();
            rx_chunks++;
            rx_bytes += (size_t)n;
        } else {
            if (armTicksToNs(armGetSystemTick() - last_rx_ticks) > 3000000000ULL) {
                printf("[usb] RX inactivity timeout (%u chunks, %zu bytes, have=%zu)\n",
                       (unsigned)rx_chunks, rx_bytes, g_tr.usb_stream_have);
                break;
            }
        }
    }

    if (resync_events > 0)
        printf("[usb] session finished with %u resync event(s), %u chunks, %zu bytes\n",
               (unsigned)resync_events, (unsigned)rx_chunks, rx_bytes);

    clearPacketQueue();
    S2dPacketHeader bye = {
        .magic = S2D_MAGIC, .version = S2D_VERSION, .type = S2D_PKT_DISCONNECT,
        .format = S2D_FMT_NONE, .width = 0, .height = 0, .flags = 0, .seq = 0, .payload_size = 0,
    };
    enqueuePacket(&bye, NULL);

    if (g_tr.disconnect_flag && usbSw2IsConfigured()) {
        mutexLock(&g_tr.tx_lock);
        usbSw2Write(&bye, sizeof(bye));
        mutexUnlock(&g_tr.tx_lock);
    }

    usbSw2CancelRead();
    usbReadReset();
    g_tr.usb_stream_have = 0;
    audioResetRing();

    mutexLock(&g_tr.status_lock);
    g_tr.status.active_kind = TRANSPORT_NONE;
    g_tr.status.connected = false;
    g_tr.status.audio_streaming = false;
    mutexUnlock(&g_tr.status_lock);
    g_tr.disconnect_flag = false;
}

static void rxThreadMain(void* arg) {
    (void)arg;
    uint8_t* rx_buf = (uint8_t*)malloc(S2D_MAX_PAYLOAD);
    if (!rx_buf)
        return;
    u32 usb_fail_streak = 0;

    while (!g_tr.stop_flag) {
        g_tr.disconnect_flag = false;
        ensureSocketsAndIp(false);
        serviceDiscoveryUdp();

        if (g_tr.tcp_listen_fd >= 0) {
            struct sockaddr_in peer;
            socklen_t plen = sizeof(peer);
            int cfd = accept(g_tr.tcp_listen_fd, (struct sockaddr*)&peer, &plen);
            if (cfd >= 0) {
                mutexLock(&g_tr.tx_lock);
                g_tr.tcp_client_fd = cfd;
                mutexUnlock(&g_tr.tx_lock);
                runTcpSession(cfd, rx_buf);
                continue;
            }
        }

        if (g_tr.status.usb_available) {
            bool cfg = usbSw2IsConfigured();
            mutexLock(&g_tr.status_lock);
            g_tr.status.usb_configured = cfg;
            mutexUnlock(&g_tr.status_lock);

            if (cfg) {
                int n = usbReadChunk(20000000ULL);
                if (n > 0) {
                    usb_fail_streak = 0;
                    runUsbSession();
                    continue;
                } else if (n < 0) {
                    usbReadReset();
                    g_tr.usb_stream_have = 0;
                    if (usbSw2IsConfigured()) {
                        // Reads keep failing while the gadget claims to be
                        // configured: re-arm everything so the next host
                        // attempt hits a freshly enumerated device.
                        if (++usb_fail_streak >= 3) {
                            usb_fail_streak = 0;
                            recoverUsbGadget();
                        }
                    } else {
                        usb_fail_streak = 0;
                    }
                }
            } else {
                if (g_tr.usb_urb_pending) {
                    usbSw2CancelRead();
                    usbReadReset();
                    g_tr.usb_stream_have = 0;
                }
                svcSleepThread(20000000ULL);
            }
        } else {
            svcSleepThread(20000000ULL);
        }
    }

    free(rx_buf);
}

static void audioThreadMain(void* arg) {
    (void)arg;
    AudioOutBuffer* bufs[AUDIO_BUF_COUNT] = {0};
    uint8_t* mem[AUDIO_BUF_COUNT] = {0};
    bool in_use[AUDIO_BUF_COUNT] = {0};
    uint8_t chunk[AUDIO_CHUNK_BYTES];

    for (int i = 0; i < AUDIO_BUF_COUNT; i++) {
        mem[i] = (uint8_t*)aligned_alloc(AUDIO_BUF_SIZE, AUDIO_BUF_SIZE);
        bufs[i] = (AudioOutBuffer*)calloc(1, sizeof(AudioOutBuffer));
        if (!mem[i] || !bufs[i]) {
            for (int j = 0; j <= i; j++) {
                free(mem[j]);
                free(bufs[j]);
            }
            return;
        }
        memset(mem[i], 0, AUDIO_BUF_SIZE);
        bufs[i]->next = NULL;
        bufs[i]->buffer = mem[i];
        bufs[i]->buffer_size = AUDIO_BUF_SIZE;
        bufs[i]->data_size = 0;
        bufs[i]->data_offset = 0;
    }

    while (!g_tr.stop_flag) {
        AudioOutBuffer* rel = NULL;
        u32 rel_count = 0;
        if (R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&rel, &rel_count)) && rel_count > 0) {
            while (rel) {
                AudioOutBuffer* next = rel->next;
                for (int i = 0; i < AUDIO_BUF_COUNT; i++) {
                    if (bufs[i] == rel) {
                        in_use[i] = false;
                        break;
                    }
                }
                rel->next = NULL;
                rel = next;
            }
        }

        int submitted = 0;
        for (int i = 0; i < AUDIO_BUF_COUNT; i++) {
            if (in_use[i])
                continue;

            bool have = false;
            mutexLock(&g_tr.audio_lock);
            if (g_tr.audio_ring_count >= AUDIO_CHUNK_BYTES) {
                size_t h = g_tr.audio_ring_head;
                size_t first = AUDIO_RING_CAP - h;
                if (first > AUDIO_CHUNK_BYTES)
                    first = AUDIO_CHUNK_BYTES;
                memcpy(chunk, g_tr.audio_ring + h, first);
                if (first < AUDIO_CHUNK_BYTES)
                    memcpy(chunk + first, g_tr.audio_ring, AUDIO_CHUNK_BYTES - first);
                g_tr.audio_ring_head = (h + AUDIO_CHUNK_BYTES) % AUDIO_RING_CAP;
                g_tr.audio_ring_count -= AUDIO_CHUNK_BYTES;
                have = true;
            }
            mutexUnlock(&g_tr.audio_lock);
            if (!have)
                break;

            memcpy(mem[i], chunk, AUDIO_CHUNK_BYTES);
            bufs[i]->next = NULL;
            bufs[i]->data_offset = 0;
            bufs[i]->data_size = AUDIO_CHUNK_BYTES;
            if (R_FAILED(audoutAppendAudioOutBuffer(bufs[i])))
                break;
            in_use[i] = true;
            submitted++;
        }

        if (submitted == 0)
            svcSleepThread(5000000ULL);
    }

    AudioOutBuffer* rel = NULL;
    u32 rel_count = 0;
    audoutGetReleasedAudioOutBuffer(&rel, &rel_count);
    for (int i = 0; i < AUDIO_BUF_COUNT; i++) {
        free(mem[i]);
        free(bufs[i]);
    }
}

static bool startAudioPlayback(void) {
    Result arc = audoutInitialize();
    mutexLock(&g_tr.status_lock);
    g_tr.status.audio_init_rc = arc;
    g_tr.status.audio_available = false;
    mutexUnlock(&g_tr.status_lock);
    if (R_FAILED(arc))
        return false;

    g_tr.audio_initialized = true;
    if (R_FAILED(audoutStartAudioOut())) {
        audoutExit();
        g_tr.audio_initialized = false;
        return false;
    }

    if (R_FAILED(threadCreate(&g_tr.audio_thread, audioThreadMain, NULL, NULL, 0x10000, 0x2A, -2))) {
        audoutExit();
        g_tr.audio_initialized = false;
        return false;
    }
    if (R_FAILED(threadStart(&g_tr.audio_thread))) {
        threadClose(&g_tr.audio_thread);
        audoutExit();
        g_tr.audio_initialized = false;
        return false;
    }
    g_tr.audio_started = true;

    mutexLock(&g_tr.status_lock);
    g_tr.status.audio_available = true;
    mutexUnlock(&g_tr.status_lock);
    return true;
}

bool transportStart(void) {
    memset(&g_tr, 0, sizeof(g_tr));
    g_tr.tcp_listen_fd = -1;
    g_tr.tcp_client_fd = -1;
    g_tr.udp_disc_fd   = -1;

    mutexInit(&g_tr.status_lock);
    mutexInit(&g_tr.q_lock);
    condvarInit(&g_tr.q_not_empty);
    condvarInit(&g_tr.q_not_full);
    mutexInit(&g_tr.frame_lock);
    condvarInit(&g_tr.frame_not_empty);
    mutexInit(&g_tr.audio_lock);
    mutexInit(&g_tr.tx_lock);
    mutexInit(&g_tr.rumble_lock);
    g_tr.rumble_pending = false;
    memset(&g_tr.rumble, 0, sizeof(g_tr.rumble));

    g_tr.cpu_pool[0] = (uint8_t*)malloc(S2D_MAX_PAYLOAD);
    g_tr.cpu_pool[1] = (uint8_t*)malloc(S2D_MAX_PAYLOAD);
    g_tr.tile_canvas = (uint8_t*)malloc(S2D_MAX_PAYLOAD);
    g_tr.decomp_buf  = (uint8_t*)malloc(S2D_MAX_PAYLOAD);
    g_tr.audio_ring  = (uint8_t*)malloc(AUDIO_RING_CAP);
    g_tr.pending_frame.data = (uint8_t*)malloc(S2D_MAX_PAYLOAD);
    g_tr.pending_frame.cap = S2D_MAX_PAYLOAD;
    g_tr.usb_stream_cap = sizeof(S2dPacketHeader) + S2D_MAX_PAYLOAD + USB_PAGE_SIZE;
    g_tr.usb_stream  = (uint8_t*)malloc(g_tr.usb_stream_cap);
    g_tr.usb_page    = (uint8_t*)aligned_alloc(USB_PAGE_SIZE, USB_PAGE_SIZE);
    bool usb_alloc_ok = (g_tr.usb_stream != NULL && g_tr.usb_page != NULL);
    if (g_tr.usb_page)
        memset(g_tr.usb_page, 0, USB_PAGE_SIZE);
    if (!g_tr.cpu_pool[0] || !g_tr.cpu_pool[1] || !g_tr.tile_canvas || !g_tr.decomp_buf ||
        !g_tr.audio_ring || !g_tr.pending_frame.data || !usb_alloc_ok) {
        transportStop();
        return false;
    }
    g_tr.usb_stream_have = 0;
    usbReadReset();

    for (int i = 0; i < PKT_QUEUE_CAP; i++) {
        g_tr.q_items[i].data = (uint8_t*)malloc(S2D_MAX_PAYLOAD);
        g_tr.q_items[i].cap = S2D_MAX_PAYLOAD;
        if (!g_tr.q_items[i].data) {
            transportStop();
            return false;
        }
    }

    Result grc = gsvInitialize();
    if (R_SUCCEEDED(grc)) {
        Result vrc = gsvCheckVideoDecoderAccess();
        g_tr.status.h264_probe_rc = vrc;
        g_tr.status.h264_hw_supported = R_SUCCEEDED(vrc);
        gsvExit();
    } else {
        g_tr.status.h264_probe_rc = grc;
        g_tr.status.h264_hw_supported = false;
    }

    const char* fail_step = "ok";
    Result urc = usbSw2Initialize(S2D_USB_VID, S2D_USB_PID, &fail_step);
    g_tr.status.usb_init_rc = urc;
    g_tr.status.usb_available = R_SUCCEEDED(urc);
    snprintf(g_tr.status.usb_fail_step, sizeof(g_tr.status.usb_fail_step), "%s", fail_step ? fail_step : "");

    setupSockets();
    startAudioPlayback();

    if (R_FAILED(threadCreate(&g_tr.dec_thread, decThreadMain, NULL, NULL, 0x20000, 0x2B, -2))) {
        transportStop();
        return false;
    }
    if (R_FAILED(threadStart(&g_tr.dec_thread))) {
        threadClose(&g_tr.dec_thread);
        transportStop();
        return false;
    }
    g_tr.dec_started = true;

    if (R_FAILED(threadCreate(&g_tr.rx_thread, rxThreadMain, NULL, NULL, 0x20000, 0x2C, -2))) {
        transportStop();
        return false;
    }
    if (R_FAILED(threadStart(&g_tr.rx_thread))) {
        threadClose(&g_tr.rx_thread);
        transportStop();
        return false;
    }
    g_tr.rx_started = true;
    return true;
}

void transportStop(void) {
    g_tr.stop_flag = true;
    g_tr.disconnect_flag = true;

    mutexLock(&g_tr.q_lock);
    condvarWakeAll(&g_tr.q_not_empty);
    condvarWakeAll(&g_tr.q_not_full);
    mutexUnlock(&g_tr.q_lock);

    if (g_tr.rx_started) {
        threadWaitForExit(&g_tr.rx_thread);
        threadClose(&g_tr.rx_thread);
        g_tr.rx_started = false;
    }
    if (g_tr.dec_started) {
        threadWaitForExit(&g_tr.dec_thread);
        threadClose(&g_tr.dec_thread);
        g_tr.dec_started = false;
    }
    if (g_tr.audio_started) {
        threadWaitForExit(&g_tr.audio_thread);
        threadClose(&g_tr.audio_thread);
        g_tr.audio_started = false;
    }
    if (g_tr.audio_initialized) {
        audoutExit();
        g_tr.audio_initialized = false;
    }

    mutexLock(&g_tr.tx_lock);
    if (g_tr.tcp_client_fd >= 0) { close(g_tr.tcp_client_fd); g_tr.tcp_client_fd = -1; }
    mutexUnlock(&g_tr.tx_lock);
    if (g_tr.tcp_listen_fd >= 0) { close(g_tr.tcp_listen_fd); g_tr.tcp_listen_fd = -1; }
    if (g_tr.udp_disc_fd >= 0)   { close(g_tr.udp_disc_fd);   g_tr.udp_disc_fd   = -1; }

    if (g_tr.status.usb_available) {
        usbSw2Exit();
        g_tr.status.usb_available = false;
    }
    if (R_SUCCEEDED(g_tr.status.net_init_rc)) {
        socketExit();
        g_tr.status.net_init_rc = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    }

    for (int i = 0; i < PKT_QUEUE_CAP; i++) {
        free(g_tr.q_items[i].data);
        g_tr.q_items[i].data = NULL;
    }
    free(g_tr.cpu_pool[0]);  g_tr.cpu_pool[0] = NULL;
    free(g_tr.cpu_pool[1]);  g_tr.cpu_pool[1] = NULL;
    free(g_tr.tile_canvas);  g_tr.tile_canvas = NULL;
    free(g_tr.decomp_buf);   g_tr.decomp_buf  = NULL;
    free(g_tr.audio_ring);   g_tr.audio_ring  = NULL;
    free(g_tr.pending_frame.data); g_tr.pending_frame.data = NULL;
    free(g_tr.usb_stream);   g_tr.usb_stream  = NULL;
    free(g_tr.usb_page);     g_tr.usb_page    = NULL;
    usbReadReset();
    g_tr.usb_stream_cap = 0;
    g_tr.usb_stream_have = 0;
}

void transportDisconnectSession(void) {
    g_tr.disconnect_flag = true;
}

void transportGetStatus(TransportStatus* out) {
    mutexLock(&g_tr.status_lock);
    *out = g_tr.status;
    mutexUnlock(&g_tr.status_lock);
}

bool transportAcquireLatestFrame(TransportFrame* out) {
    mutexLock(&g_tr.frame_lock);
    if (!g_tr.ready_slot.has_frame) {
        condvarWaitTimeout(&g_tr.frame_not_empty, &g_tr.frame_lock, 10000000ULL);
    }
    if (!g_tr.ready_slot.has_frame) {
        mutexUnlock(&g_tr.frame_lock);
        return false;
    }

    if (g_tr.render_slot.has_frame && g_tr.render_slot.is_hw && g_tr.h264_open) {
        videoDecoderReleaseFrame(&g_tr.h264_dec, &g_tr.render_slot.hw_frame);
    }

    g_tr.render_slot = g_tr.ready_slot;
    g_tr.ready_slot.has_frame = false;
    g_tr.ready_slot.is_hw = false;

    out->format        = g_tr.render_slot.format;
    out->width         = g_tr.render_slot.width;
    out->height        = g_tr.render_slot.height;
    out->seq           = g_tr.render_slot.seq;
    out->plane0        = g_tr.render_slot.plane0;
    out->pitch0        = g_tr.render_slot.pitch0;
    out->plane1        = g_tr.render_slot.plane1;
    out->pitch1        = g_tr.render_slot.pitch1;
    out->limited_range = g_tr.render_slot.limited_range;
    return true;
}

void transportReleaseFrame(void) {
    if (g_tr.render_slot.has_frame && g_tr.render_slot.is_hw && g_tr.h264_open) {
        videoDecoderReleaseFrame(&g_tr.h264_dec, &g_tr.render_slot.hw_frame);
    }
    g_tr.render_slot.has_frame = false;
    g_tr.render_slot.is_hw = false;
    mutexUnlock(&g_tr.frame_lock);
}
