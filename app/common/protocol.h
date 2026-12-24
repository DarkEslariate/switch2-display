#pragma once

#include <stdint.h>

#define S2D_APP_VERSION "1.1.1"

#define S2D_MAGIC       0x44325753u  
#define S2D_VERSION     2u
#define S2D_TCP_PORT    19815u
#define S2D_UDP_PORT    19815u

#define S2D_USB_VID     0x057Eu
#define S2D_USB_PID     0x3000u

#define S2D_MAX_WIDTH   1920u
#define S2D_MAX_HEIGHT  1080u
#define S2D_MAX_PAYLOAD (S2D_MAX_WIDTH * S2D_MAX_HEIGHT * 2u)

#define S2D_TILE_SIZE   64u

#define S2D_DISCOVER_REQ "SW2D_DISCOVER_V1"
#define S2D_DISCOVER_RSP "SW2D_READY_V1"

typedef enum {
    S2D_PKT_HELLO       = 1,
    S2D_PKT_FRAME       = 2,
    S2D_PKT_DISCONNECT  = 3,
    S2D_PKT_ACK         = 4,
    S2D_PKT_H264_CONFIG = 5,  
    S2D_PKT_AUDIO       = 6,  
} S2dPacketType;

typedef enum {
    S2D_FMT_NONE          = 0,
    S2D_FMT_NV12_RAW      = 1,  
    S2D_FMT_NV12_LZ4      = 2,  
    S2D_FMT_RGB565_RAW    = 3,  
    S2D_FMT_RGB565_LZ4    = 4,  
    S2D_FMT_H264          = 5,  
    S2D_FMT_TILE_NV12_LZ4 = 6,  
    S2D_FMT_PCM_S16_STEREO = 7,  
} S2dFrameFormat;

#define S2D_AUDIO_SAMPLE_RATE 48000u
#define S2D_AUDIO_CHANNELS    2u
#define S2D_AUDIO_BYTES_PER_MS (S2D_AUDIO_SAMPLE_RATE / 1000u * S2D_AUDIO_CHANNELS * 2u)  
#define S2D_AUDIO_CHUNK_MS    10u
#define S2D_AUDIO_CHUNK_BYTES (S2D_AUDIO_BYTES_PER_MS * S2D_AUDIO_CHUNK_MS)  

typedef enum {
    S2D_ACK_OK         = 0,
    S2D_ACK_NO_H264    = 1,
    S2D_ACK_H264_ERROR = 2,
} S2dAckStatus;

#if defined(_MSC_VER)
#pragma pack(push, 1)
#endif
typedef struct
#if defined(__GNUC__) || defined(__clang__)
__attribute__((packed))
#endif
{
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint16_t format;
    uint16_t width;
    uint16_t height;
    uint16_t flags;
    uint32_t seq;
    uint32_t payload_size;
} S2dPacketHeader;

typedef struct
#if defined(__GNUC__) || defined(__clang__)
__attribute__((packed))
#endif
{
    uint32_t status;
    uint32_t result_code;
} S2dAckPayload;

typedef struct
#if defined(__GNUC__) || defined(__clang__)
__attribute__((packed))
#endif
{
    uint16_t tile_size;
    uint16_t tile_count;
    uint16_t cols;
    uint16_t rows;
} S2dTileHeader;
#if defined(_MSC_VER)
#pragma pack(pop)
#endif

static inline uint32_t s2d_raw_frame_size(uint16_t format, uint16_t w, uint16_t h) {
    uint32_t pixels = (uint32_t)w * (uint32_t)h;
    switch (format) {
        case S2D_FMT_NV12_RAW:
        case S2D_FMT_NV12_LZ4:
        case S2D_FMT_TILE_NV12_LZ4:
            return pixels + (pixels >> 1);
        case S2D_FMT_RGB565_RAW:
        case S2D_FMT_RGB565_LZ4:
            return pixels * 2u;
        default:
            return 0;
    }
}
