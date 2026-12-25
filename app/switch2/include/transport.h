#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <switch.h>
#include "protocol.h"

typedef enum {
    TRANSPORT_NONE = 0,
    TRANSPORT_USB  = 1,
    TRANSPORT_TCP  = 2,
} TransportKind;

typedef struct {
    bool usb_available;
    bool usb_configured;
    Result usb_init_rc;
    char usb_fail_step[32];

    bool net_available;
    Result net_init_rc;
    char ip_str[32];

    bool h264_hw_supported;
    Result h264_probe_rc;

    bool audio_available;
    Result audio_init_rc;
    uint32_t audio_packets;
    bool audio_streaming;

    TransportKind active_kind;
    bool connected;
    uint32_t frames_received;
    uint32_t last_seq;
    uint16_t frame_width;
    uint16_t frame_height;
    uint16_t frame_format;
} TransportStatus;

typedef struct {
    uint16_t format;  
    uint16_t width;
    uint16_t height;
    uint32_t seq;
    const uint8_t* plane0;
    uint32_t pitch0;
    const uint8_t* plane1;
    uint32_t pitch1;
    bool limited_range;
} TransportFrame;

bool transportStart(void);
void transportStop(void);

void transportDisconnectSession(void);

void transportGetStatus(TransportStatus* out);

bool transportAcquireLatestFrame(TransportFrame* out);
void transportReleaseFrame(void);

bool transportSendInput(const S2dInputPayload* input);

// Returns true and fills *out when a rumble feedback packet arrived since the
// last call. Coalesces: only the most recent rumble state is kept.
bool transportGetRumble(S2dRumblePayload* out);
