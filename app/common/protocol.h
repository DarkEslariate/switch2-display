#pragma once

#include <stdint.h>

#define S2D_APP_VERSION "1.2.0"

#define S2D_MAGIC       0x44325753u
#define S2D_VERSION     5u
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
    S2D_PKT_INPUT       = 7,
    S2D_PKT_RUMBLE      = 8,  // Host -> Switch: controller rumble feedback.
} S2dPacketType;

// Canonical incoming input bits carried over S2D_PKT_INPUT.
// The host maps these onto an Xbox 360 controller using physical positions.
#define S2D_BTN_A       (1u << 0)
#define S2D_BTN_B       (1u << 1)
#define S2D_BTN_X       (1u << 2)
#define S2D_BTN_Y       (1u << 3)
#define S2D_BTN_L       (1u << 4)
#define S2D_BTN_R       (1u << 5)
#define S2D_BTN_ZL      (1u << 6)
#define S2D_BTN_ZR      (1u << 7)
#define S2D_BTN_PLUS    (1u << 8)
#define S2D_BTN_MINUS   (1u << 9)
#define S2D_BTN_UP      (1u << 10)
#define S2D_BTN_DOWN    (1u << 11)
#define S2D_BTN_LEFT    (1u << 12)
#define S2D_BTN_RIGHT   (1u << 13)
#define S2D_BTN_L3      (1u << 14)
#define S2D_BTN_R3      (1u << 15)
#define S2D_BTN_HOME    (1u << 16)
#define S2D_BTN_CAPTURE (1u << 17)

#define S2D_INPUT_MAX_TOUCHES 4u
#define S2D_TOUCH_NATIVE_W    1280u
#define S2D_TOUCH_NATIVE_H    720u

// Motion scaling used by S2D_PKT_INPUT gyro/accel fields.
// gyro:  angular velocity in rad/s, stored as value * 1024 (int16 range ~ +/-32 rad/s).
// accel: acceleration in g, stored as value * 4096 (int16 range ~ +/-8 g).
#define S2D_GYRO_SCALE 1024.0f
#define S2D_ACCEL_SCALE 4096.0f

// Joy-Con 2 mouse mode (optical mouse sensor on a detached Joy-Con 2 lying
// flat on a desk). S2D_PKT_INPUT carries relative motion while engaged.
#define S2D_MOUSEF_ACTIVE (1u << 0)  // mouse mode engaged in this packet

// Bits for S2dInputPayload.mouse_buttons.
#define S2D_MBTN_LEFT   (1u << 0)
#define S2D_MBTN_RIGHT  (1u << 1)
#define S2D_MBTN_MIDDLE (1u << 2)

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

typedef struct
#if defined(__GNUC__) || defined(__clang__)
__attribute__((packed))
#endif
{
    uint16_t x;
    uint16_t y;
    uint16_t id;
} S2dTouchPoint;

typedef struct
#if defined(__GNUC__) || defined(__clang__)
__attribute__((packed))
#endif
{
    uint32_t buttons;        // S2D_BTN_* bitfield
    int16_t  lx;
    int16_t  ly;
    int16_t  rx;
    int16_t  ry;
    uint8_t  lt;             // analog trigger 0..255
    uint8_t  rt;             // analog trigger 0..255
    uint8_t  touch_count;
    uint8_t  mouse_flags;    // S2D_MOUSEF_* bits
    uint8_t  mouse_buttons;  // S2D_MBTN_* bits (Joy-Con 2 mouse mode)
    uint16_t touch_native_w;
    uint16_t touch_native_h;
    // Six-axis motion from the active controller (see S2D_GYRO_SCALE / S2D_ACCEL_SCALE).
    int16_t  gyro_x;
    int16_t  gyro_y;
    int16_t  gyro_z;
    int16_t  accel_x;
    int16_t  accel_y;
    int16_t  accel_z;
    // Joy-Con 2 mouse sensor: relative motion since the previous packet.
    int32_t  mouse_dx;
    int32_t  mouse_dy;
    int32_t  mouse_wheel;    // wheel steps, positive = up
    S2dTouchPoint touches[S2D_INPUT_MAX_TOUCHES];
} S2dInputPayload;

// Host -> Switch rumble feedback. Amplitudes are 0-255; frequencies are Hz.
typedef struct
#if defined(__GNUC__) || defined(__clang__)
__attribute__((packed))
#endif
{
    uint8_t low_amp;
    uint8_t high_amp;
    uint16_t low_freq;
    uint16_t high_freq;
} S2dRumblePayload;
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
