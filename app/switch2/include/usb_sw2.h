#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <switch.h>

Result usbSw2Initialize(u16 idVendor, u16 idProduct, const char** out_fail_step);
void usbSw2Exit(void);

bool usbSw2IsConfigured(void);
Event* usbSw2GetReadCompletionEvent(void);

Result usbSw2ReadAsync(void* buffer, size_t size, u32* out_urb_id);
Result usbSw2GetReadResult(u32 urb_id, u32* out_transferred);
void usbSw2CancelRead(void);

size_t usbSw2Write(const void* buffer, size_t size);
