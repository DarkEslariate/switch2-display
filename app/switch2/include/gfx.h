#pragma once

#include <stdbool.h>
#include <stdint.h>

bool gfxInit(void);
void gfxExit(void);

void gfxDrawVideoFrame(uint16_t format, uint16_t width, uint16_t height,
                       const uint8_t* plane0, uint32_t pitch0,
                       const uint8_t* plane1, uint32_t pitch1,
                       bool limited_range,
                       bool show_hud, const char* hud_text);

void gfxDrawVideoFrameDeferred(uint16_t format, uint16_t width, uint16_t height,
                               const uint8_t* plane0, uint32_t pitch0,
                               const uint8_t* plane1, uint32_t pitch1,
                               bool limited_range,
                               bool show_hud, const char* hud_text);
void gfxPresent(void);

void gfxDrawStatusScreen(const char* const* lines, int line_count);
