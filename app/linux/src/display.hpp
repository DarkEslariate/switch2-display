#pragma once

#include <cstdint>
#include <string>

// Manage the VKMS virtual display used as the extended desktop target.
// The custom configfs device (when available) is created on ensure and
// destroyed on cleanup so repeated runs do not leave stale DRM devices.
bool ensureVirtualDisplay();
void cleanupVirtualDisplay();

// Returns the DRM card path of the active VKMS device, or empty if none.
std::string activeVirtualDisplayCard();
bool virtualDisplayManagedByApp();

// Best-effort configuration of an output's mode through the desktop session
// (KDE kscreen-doctor on Wayland, xrandr on X11). Returns true if the mode was
// applied.
bool setDisplayMode(const std::string& output_name, uint16_t width, uint16_t height);
