#pragma once

#include <windows.h>
#include <string>
#include <vector>

struct SavedDisplayMode {
    std::string device;
    DEVMODEA dm = {};
};

// Captures the current mode (resolution, colour depth, refresh rate) of every
// active non-virtual display. Call this before changing display topology, driver
// state, or the virtual display mode, then call restorePhysicalDisplayModes()
// afterwards so the primary/physical monitors keep their original refresh rate.
std::vector<SavedDisplayMode> capturePhysicalDisplayModes();
void restorePhysicalDisplayModes(const std::vector<SavedDisplayMode>& saved, const char* why = nullptr);

// Virtual Display Driver (MttVDD / monitor id MTT1337) helpers.
bool isVddDisplayDevice(const std::string& deviceName);
bool hasAnyVddAdapter();
bool hasActiveVddDisplay();
std::vector<std::string> activeVddDisplayDevices();

// Detaches all active MttVDD virtual displays from the Windows desktop (the
// monitors disappear from Windows display settings until re-attached). Does not
// require Administrator permission and does not uninstall the driver.
bool detachVddDisplays();

// Re-attaches the MttVDD virtual display(s) if the driver is installed but the
// display is currently detached. Returns true if at least one virtual display is
// active afterwards.
bool ensureVddDisplayAttached();

// Sets a specific display to width x height @ desiredHz (if available), falling
// back to fallbackHz when the requested rate is not exposed. Returns the rate
// actually active afterwards, or 0 on failure.
int requestDisplayRefreshRateForDevice(const std::string& deviceName,
                                       int width, int height,
                                       int desiredHz, int fallbackHz);

// Queries the current refresh rate/resolution for a display device.
bool getCurrentDisplayMode(const std::string& deviceName,
                           int& outWidth, int& outHeight, int& outHz, int& outBpp);

// Enables the Windows Extend topology (when there is only one active display).
void ensureExtendedTopology();
