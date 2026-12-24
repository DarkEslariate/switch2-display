#include "display_win.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>

namespace {

std::string toUpperStr(std::string s) {
    for (char& c : s)
        c = (char)std::toupper((unsigned char)c);
    return s;
}

bool containsNoCase(const std::string& haystack, const char* needle) {
    return toUpperStr(haystack).find(needle) != std::string::npos;
}

struct AdapterInfo {
    DISPLAY_DEVICEA adapter = {};
    DISPLAY_DEVICEA monitor = {};
    bool hasMonitor = false;
};

std::vector<AdapterInfo> enumerateAdapters() {
    std::vector<AdapterInfo> out;
    DISPLAY_DEVICEA ad = {};
    ad.cb = sizeof(ad);
    for (DWORD i = 0; EnumDisplayDevicesA(nullptr, i, &ad, 0); i++) {
        AdapterInfo info;
        info.adapter = ad;
        DISPLAY_DEVICEA md = {};
        md.cb = sizeof(md);
        if (EnumDisplayDevicesA(ad.DeviceName, 0, &md, 0)) {
            info.monitor = md;
            info.hasMonitor = true;
        }
        out.push_back(info);
        std::memset(&ad, 0, sizeof(ad));
        ad.cb = sizeof(ad);
    }
    return out;
}

bool isVddAdapter(const AdapterInfo& info) {
    const std::string adapterId = info.adapter.DeviceID;
    const std::string adapterStr = info.adapter.DeviceString;
    if (containsNoCase(adapterId, "MTTVDD"))
        return true;
    if (containsNoCase(adapterStr, "VIRTUAL DISPLAY DRIVER") &&
        containsNoCase(adapterStr, "MTT"))
        return true;
    if (info.hasMonitor) {
        const std::string monId = info.monitor.DeviceID;
        const std::string monStr = info.monitor.DeviceString;
        if (containsNoCase(monId, "\\MTT1337") || containsNoCase(monId, "MTT1337"))
            return true;
        if (containsNoCase(monStr, "VDD BY MTT"))
            return true;
    }
    return false;
}

bool queryCurrentMode(const std::string& device, DEVMODEA& out) {
    out = {};
    out.dmSize = sizeof(out);
    return EnumDisplaySettingsA(device.c_str(), ENUM_CURRENT_SETTINGS, &out) != FALSE;
}

bool findMode(const std::string& device, int width, int height, int bpp, int hz, DEVMODEA& out) {
    DEVMODEA dm = {};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsA(device.c_str(), i, &dm); i++) {
        if ((int)dm.dmPelsWidth == width && (int)dm.dmPelsHeight == height &&
            (int)dm.dmBitsPerPel == bpp && (int)dm.dmDisplayFrequency == hz) {
            out = dm;
            return true;
        }
    }
    return false;
}

} // namespace

bool isVddDisplayDevice(const std::string& deviceName) {
    for (const auto& info : enumerateAdapters()) {
        if (deviceName == info.adapter.DeviceName)
            return isVddAdapter(info);
    }
    return false;
}

bool hasAnyVddAdapter() {
    for (const auto& info : enumerateAdapters()) {
        if (isVddAdapter(info))
            return true;
    }
    return false;
}

std::vector<std::string> activeVddDisplayDevices() {
    std::vector<std::string> out;
    for (const auto& info : enumerateAdapters()) {
        if (!isVddAdapter(info))
            continue;
        if ((info.adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0)
            continue;
        out.push_back(info.adapter.DeviceName);
    }
    return out;
}

bool hasActiveVddDisplay() {
    return !activeVddDisplayDevices().empty();
}

std::vector<SavedDisplayMode> capturePhysicalDisplayModes() {
    std::vector<SavedDisplayMode> out;
    for (const auto& info : enumerateAdapters()) {
        if ((info.adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0)
            continue;
        if (isVddAdapter(info))
            continue;
        SavedDisplayMode sm;
        sm.device = info.adapter.DeviceName;
        if (queryCurrentMode(sm.device, sm.dm))
            out.push_back(sm);
    }
    return out;
}

void restorePhysicalDisplayModes(const std::vector<SavedDisplayMode>& saved, const char* why) {
    for (const auto& sm : saved) {
        if (isVddDisplayDevice(sm.device))
            continue;
        DEVMODEA cur = {};
        if (!queryCurrentMode(sm.device, cur))
            continue; // display no longer present
        if (cur.dmPelsWidth == sm.dm.dmPelsWidth &&
            cur.dmPelsHeight == sm.dm.dmPelsHeight &&
            cur.dmBitsPerPel == sm.dm.dmBitsPerPel &&
            cur.dmDisplayFrequency == sm.dm.dmDisplayFrequency) {
            continue;
        }

        DEVMODEA mode = {};
        bool found = findMode(sm.device,
                              (int)sm.dm.dmPelsWidth,
                              (int)sm.dm.dmPelsHeight,
                              (int)(sm.dm.dmBitsPerPel ? sm.dm.dmBitsPerPel : 32),
                              (int)sm.dm.dmDisplayFrequency,
                              mode);
        if (!found) {
            // Fall back to same resolution at saved refresh if exact bpp differs.
            DEVMODEA dm = {};
            dm.dmSize = sizeof(dm);
            for (DWORD i = 0; EnumDisplaySettingsA(sm.device.c_str(), i, &dm); i++) {
                if ((int)dm.dmPelsWidth == (int)sm.dm.dmPelsWidth &&
                    (int)dm.dmPelsHeight == (int)sm.dm.dmPelsHeight &&
                    (int)dm.dmDisplayFrequency == (int)sm.dm.dmDisplayFrequency) {
                    mode = dm;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            std::printf("[display] Could not find saved %ux%u@%u Hz mode for %s%s%s\n",
                        (unsigned)sm.dm.dmPelsWidth, (unsigned)sm.dm.dmPelsHeight,
                        (unsigned)sm.dm.dmDisplayFrequency, sm.device.c_str(),
                        why ? " " : "", why ? why : "");
            std::fflush(stdout);
            continue;
        }

        mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
        LONG rc = ChangeDisplaySettingsExA(sm.device.c_str(), &mode, nullptr,
                                           CDS_UPDATEREGISTRY, nullptr);
        if (rc == DISP_CHANGE_SUCCESSFUL) {
            std::printf("[display] Restored %s to %ux%u @ %u Hz%s%s\n",
                        sm.device.c_str(),
                        (unsigned)sm.dm.dmPelsWidth, (unsigned)sm.dm.dmPelsHeight,
                        (unsigned)sm.dm.dmDisplayFrequency,
                        why ? " " : "", why ? why : "");
        } else {
            std::printf("[display] Failed to restore %s to %u Hz (ChangeDisplaySettingsEx rc=%ld)\n",
                        sm.device.c_str(), (unsigned)sm.dm.dmDisplayFrequency, (long)rc);
        }
        std::fflush(stdout);
    }
}

namespace {

std::string wideToUtf8(const wchar_t* w) {
    if (!w || !*w)
        return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0)
        return {};
    std::string s((size_t)n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

// Removes VDD paths from the active CCD topology using SetDisplayConfig. This
// works for the MttVDD indirect display even when ChangeDisplaySettingsEx
// refuses to detach it. If keep_device is non-empty, that single VDD display is
// kept attached and only the other VDD paths are removed.
bool detachVddPathsViaCcd(const std::string& keep_device,
                          const std::vector<std::string>& vdd_devices) {
    if (vdd_devices.empty())
        return false;
    std::set<std::string> vdd_set(vdd_devices.begin(), vdd_devices.end());

    UINT32 path_count = 0, mode_count = 0;
    LONG rc = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count);
    if (rc != ERROR_SUCCESS) {
        std::printf("[display] GetDisplayConfigBufferSizes failed (rc=%ld)\n", (long)rc);
        std::fflush(stdout);
        return false;
    }

    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    rc = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(),
                            &mode_count, modes.data(), nullptr);
    if (rc != ERROR_SUCCESS) {
        std::printf("[display] QueryDisplayConfig failed (rc=%ld)\n", (long)rc);
        std::fflush(stdout);
        return false;
    }
    paths.resize(path_count);
    modes.resize(mode_count);

    std::vector<DISPLAYCONFIG_PATH_INFO> kept;
    size_t removed = 0;
    for (auto& p : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME sn = {};
        sn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sn.header.size = sizeof(sn);
        sn.header.adapterId = p.sourceInfo.adapterId;
        sn.header.id = p.sourceInfo.id;
        std::string gdi;
        if (DisplayConfigGetDeviceInfo(&sn.header) == ERROR_SUCCESS)
            gdi = wideToUtf8(sn.viewGdiDeviceName);

        DISPLAYCONFIG_TARGET_DEVICE_NAME tn = {};
        tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tn.header.size = sizeof(tn);
        tn.header.adapterId = p.targetInfo.adapterId;
        tn.header.id = p.targetInfo.id;
        std::string tpath, tname;
        if (DisplayConfigGetDeviceInfo(&tn.header) == ERROR_SUCCESS) {
            tpath = wideToUtf8(tn.monitorDevicePath);
            tname = wideToUtf8(tn.monitorFriendlyDeviceName);
        }

        const bool is_vdd = vdd_set.count(gdi) > 0 ||
                            toUpperStr(tpath).find("MTT1337") != std::string::npos ||
                            toUpperStr(tname).find("VDD BY MTT") != std::string::npos;
        if (is_vdd && (keep_device.empty() || gdi != keep_device)) {
            removed++;
            continue;
        }
        kept.push_back(p);
    }

    if (removed == 0)
        return false;
    if (kept.empty()) {
        std::printf("[display] Refusing to detach all displays\n");
        std::fflush(stdout);
        return false;
    }

    std::vector<DISPLAYCONFIG_MODE_INFO> new_modes;
    std::map<UINT32, UINT32> mode_map;
    auto remap_mode = [&](UINT32 old_idx) -> UINT32 {
        if (old_idx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID)
            return old_idx;
        auto it = mode_map.find(old_idx);
        if (it != mode_map.end())
            return it->second;
        UINT32 new_idx = (UINT32)new_modes.size();
        new_modes.push_back(modes[old_idx]);
        mode_map[old_idx] = new_idx;
        return new_idx;
    };
    for (auto& p : kept) {
        p.sourceInfo.modeInfoIdx = remap_mode(p.sourceInfo.modeInfoIdx);
        p.targetInfo.modeInfoIdx = remap_mode(p.targetInfo.modeInfoIdx);
    }

    rc = SetDisplayConfig((UINT32)kept.size(), kept.data(),
                          (UINT32)new_modes.size(), new_modes.data(),
                          SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_APPLY | SDC_ALLOW_CHANGES);
    if (rc != ERROR_SUCCESS) {
        rc = SetDisplayConfig((UINT32)kept.size(), kept.data(),
                              (UINT32)new_modes.size(), new_modes.data(),
                              SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_APPLY);
    }
    if (rc != ERROR_SUCCESS) {
        std::printf("[display] SetDisplayConfig detach failed (rc=%ld)\n", (long)rc);
        std::fflush(stdout);
        return false;
    }
    std::printf("[display] Detached %zu virtual display path(s) from the desktop\n", removed);
    std::fflush(stdout);
    Sleep(300);
    return true;
}

} // namespace

bool detachVddDisplays() {
    auto active = activeVddDisplayDevices();
    if (active.empty())
        return false;

    if (detachVddPathsViaCcd("", active)) {
        // Verify the displays actually disappeared from the desktop.
        if (!hasActiveVddDisplay())
            return true;
        std::printf("[display] Virtual display still active after CCD detach; trying legacy detach\n");
        std::fflush(stdout);
    }

    bool any_ok = false;
    for (const auto& dev : activeVddDisplayDevices()) {
        DEVMODEA dm = {};
        dm.dmSize = sizeof(dm);
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_POSITION |
                      DM_DISPLAYFREQUENCY | DM_DISPLAYFLAGS;
        LONG rc = ChangeDisplaySettingsExA(dev.c_str(), &dm, nullptr,
                                           CDS_UPDATEREGISTRY, nullptr);
        if (rc == DISP_CHANGE_SUCCESSFUL) {
            std::printf("[display] Detached virtual display %s\n", dev.c_str());
            any_ok = true;
        } else {
            std::printf("[display] Could not detach virtual display %s (rc=%ld)\n",
                        dev.c_str(), (long)rc);
        }
    }
    std::fflush(stdout);
    return any_ok && !hasActiveVddDisplay();
}

namespace {

bool pickVddMode(const std::string& device, DEVMODEA& out) {
    DEVMODEA pref = {};
    DEVMODEA best32 = {};
    bool have_pref = false, have32 = false, have_any = false;
    DEVMODEA first = {};
    DEVMODEA dm = {};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsA(device.c_str(), i, &dm); i++) {
        if (!have_any) {
            first = dm;
            have_any = true;
        }
        if (dm.dmBitsPerPel != 32)
            continue;
        if (!have32) {
            best32 = dm;
            have32 = true;
        }
        if ((dm.dmPelsWidth == 1920 && dm.dmPelsHeight == 1080 &&
             dm.dmDisplayFrequency == 60) ||
            (dm.dmPelsWidth == 1920 && dm.dmPelsHeight == 1080)) {
            if (!have_pref || dm.dmDisplayFrequency == 60) {
                pref = dm;
                have_pref = true;
                if (dm.dmDisplayFrequency == 60)
                    break;
            }
        }
    }
    if (have_pref) { out = pref; return true; }
    if (have32) { out = best32; return true; }
    if (have_any) { out = first; return true; }
    return false;
}

LONG applyModeForDevice(const std::string& device, const DEVMODEA& mode) {
    DEVMODEA dm = mode;
    dm.dmSize = sizeof(dm);
    dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT |
                  DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
    LONG rc = ChangeDisplaySettingsExA(device.c_str(), &dm, nullptr,
                                       CDS_UPDATEREGISTRY, nullptr);
    if (rc != DISP_CHANGE_SUCCESSFUL) {
        // On some systems a detached display must first be enabled with
        // DM_POSITION only and then switched to the desired mode.
        DEVMODEA pos = {};
        pos.dmSize = sizeof(pos);
        pos.dmFields = DM_POSITION;
        pos.dmPosition = dm.dmPosition;
        ChangeDisplaySettingsExA(device.c_str(), &pos, nullptr,
                                 CDS_UPDATEREGISTRY, nullptr);
        rc = ChangeDisplaySettingsExA(device.c_str(), &dm, nullptr,
                                      CDS_UPDATEREGISTRY, nullptr);
    }
    return rc;
}

} // namespace

bool ensureVddDisplayAttached() {
    auto active = activeVddDisplayDevices();
    if (!active.empty()) {
        // Keep exactly one virtual display (the first one) so stale duplicate
        // VDD adapters do not clutter Windows display settings.
        if (active.size() > 1) {
            const std::string keep = active[0];
            if (detachVddPathsViaCcd(keep, active)) {
                std::printf("[display] Kept virtual display %s; detached extra VDD display(s)\n",
                            keep.c_str());
                std::fflush(stdout);
            }
        }
        return true;
    }
    if (!hasAnyVddAdapter())
        return false;

    std::printf("[display] Re-attaching Virtual Display Driver display...\n");
    std::fflush(stdout);

    // Compute the right edge of the current desktop so the re-attached virtual
    // display does not overlap the primary or existing physical displays.
    LONG right_edge = 0;
    for (const auto& info : enumerateAdapters()) {
        if ((info.adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0)
            continue;
        if (isVddAdapter(info))
            continue;
        DEVMODEA cur = {};
        if (!queryCurrentMode(info.adapter.DeviceName, cur))
            continue;
        LONG edge = cur.dmPosition.x + (LONG)cur.dmPelsWidth;
        if (edge > right_edge)
            right_edge = edge;
    }
    if (right_edge <= 0)
        right_edge = 1920;

    for (const auto& info : enumerateAdapters()) {
        if (!isVddAdapter(info))
            continue;
        if ((info.adapter.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0)
            continue;
        DEVMODEA mode = {};
        if (!pickVddMode(info.adapter.DeviceName, mode))
            continue;
        mode.dmPosition.x = right_edge;
        mode.dmPosition.y = 0;
        LONG rc = applyModeForDevice(info.adapter.DeviceName, mode);
        if (rc == DISP_CHANGE_SUCCESSFUL) {
            std::printf("[display] Attached virtual display %s (%ux%u @ %u Hz)\n",
                        info.adapter.DeviceName,
                        (unsigned)mode.dmPelsWidth, (unsigned)mode.dmPelsHeight,
                        (unsigned)mode.dmDisplayFrequency);
        } else {
            std::printf("[display] Attach attempt for %s returned %ld\n",
                        info.adapter.DeviceName, (long)rc);
        }
        std::fflush(stdout);
        for (int i = 0; i < 20; i++) {
            if (hasActiveVddDisplay())
                break;
            Sleep(100);
        }
        if (hasActiveVddDisplay())
            break;
        right_edge += (LONG)mode.dmPelsWidth;
    }

    for (int i = 0; i < 20 && !hasActiveVddDisplay(); i++)
        Sleep(100);

    if (!hasActiveVddDisplay()) {
        LONG rc = SetDisplayConfig(0, nullptr, 0, nullptr,
                                   SDC_TOPOLOGY_EXTEND | SDC_APPLY | SDC_ALLOW_CHANGES);
        if (rc != ERROR_SUCCESS) {
            rc = SetDisplayConfig(0, nullptr, 0, nullptr,
                                  SDC_TOPOLOGY_EXTEND | SDC_APPLY);
        }
        for (int i = 0; i < 20 && !hasActiveVddDisplay(); i++)
            Sleep(100);
        if (!hasActiveVddDisplay() && rc != ERROR_SUCCESS) {
            std::printf("[display] Could not re-attach virtual display (SetDisplayConfig rc=%ld)\n",
                        (long)rc);
            std::fflush(stdout);
        }
    }
    auto after = activeVddDisplayDevices();
    if (!after.empty()) {
        if (after.size() > 1) {
            const std::string keep = after[0];
            if (detachVddPathsViaCcd(keep, after)) {
                std::printf("[display] Kept virtual display %s; detached extra VDD display(s)\n",
                            keep.c_str());
                std::fflush(stdout);
            }
        }
        std::printf("[display] Virtual display attached\n");
        std::fflush(stdout);
        return true;
    }
    return false;
}

bool getCurrentDisplayMode(const std::string& deviceName,
                           int& outWidth, int& outHeight, int& outHz, int& outBpp) {
    DEVMODEA cur = {};
    if (!queryCurrentMode(deviceName, cur))
        return false;
    outWidth = (int)cur.dmPelsWidth;
    outHeight = (int)cur.dmPelsHeight;
    outHz = (int)cur.dmDisplayFrequency;
    outBpp = (int)cur.dmBitsPerPel;
    return true;
}

int requestDisplayRefreshRateForDevice(const std::string& deviceName,
                                       int width, int height,
                                       int desiredHz, int fallbackHz) {
    DEVMODEA cur = {};
    if (!queryCurrentMode(deviceName, cur)) {
        std::printf("[display] Could not query refresh rate for %s\n", deviceName.c_str());
        return 0;
    }
    int cur_hz = (int)cur.dmDisplayFrequency;
    if (cur_hz == desiredHz) {
        std::printf("[display] %s already running at %d Hz\n", deviceName.c_str(), cur_hz);
        return cur_hz;
    }

    auto apply_hz = [&](int hz) -> bool {
        DEVMODEA dm = {};
        dm.dmSize = sizeof(dm);
        for (DWORD i = 0; EnumDisplaySettingsA(deviceName.c_str(), i, &dm); i++) {
            if ((int)dm.dmPelsWidth != width || (int)dm.dmPelsHeight != height ||
                (int)dm.dmBitsPerPel != 32 || (int)dm.dmDisplayFrequency != hz)
                continue;
            dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
            if (ChangeDisplaySettingsExA(deviceName.c_str(), &dm, nullptr, CDS_TEST, nullptr) !=
                DISP_CHANGE_SUCCESSFUL)
                return false;
            if (ChangeDisplaySettingsExA(deviceName.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY, nullptr) !=
                DISP_CHANGE_SUCCESSFUL)
                return false;
            return true;
        }
        return false;
    };

    if (apply_hz(desiredHz)) {
        std::printf("[display] Set %s to %d Hz\n", deviceName.c_str(), desiredHz);
        return desiredHz;
    }
    std::printf("[display] %d Hz mode not exposed on %s; falling back to %d Hz\n",
                desiredHz, deviceName.c_str(), fallbackHz);
    if (fallbackHz > 0 && cur_hz != fallbackHz && apply_hz(fallbackHz)) {
        std::printf("[display] Set %s to %d Hz fallback\n", deviceName.c_str(), fallbackHz);
        return fallbackHz;
    }
    return cur_hz;
}

void ensureExtendedTopology() {
    if (GetSystemMetrics(SM_CMONITORS) >= 2)
        return;
    LONG rc = SetDisplayConfig(0, nullptr, 0, nullptr,
                               SDC_TOPOLOGY_EXTEND | SDC_APPLY | SDC_ALLOW_CHANGES);
    if (rc == ERROR_SUCCESS)
        std::printf("[display] Enabled Windows Extend display topology\n");
}
