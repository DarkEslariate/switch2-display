#include "transport_win.hpp"
#include "protocol.h"
#include "logger.hpp"

#include <ws2tcpip.h>
#include <mswsock.h>
#include <iphlpapi.h>
#include <setupapi.h>
#include <usbiodef.h>
#include <objbase.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <set>

// Project-unique WinUSB device interface GUID (must match DeviceGUID in
// drivers/usb/s2dwinusb.inf). Never use {dee824ef-...} here: that is
// Microsoft's WinRT Windows.Devices.Usb interface GUID, and registering it
// makes Windows apply WinRT USB device policy at WinUSB start, which fails
// with STATUS_DEVICE_CONFIGURATION_ERROR for this device.
static const GUID kGuidWinUsb = {
    0x645E1B5F, 0x7C78, 0x4B8D, { 0xBC, 0x01, 0xBC, 0xBB, 0xE4, 0xB6, 0x29, 0x43 }
};

static std::string toUpper(std::string s) {
    for (char& c : s) c = (char)std::toupper((unsigned char)c);
    return s;
}

static bool multiSzContains(const char* buf, DWORD len, const char* needle_upper) {
    size_t pos = 0;
    while (pos < len && buf[pos] != '\0') {
        std::string item = toUpper(&buf[pos]);
        if (item.find(needle_upper) != std::string::npos)
            return true;
        pos += std::strlen(&buf[pos]) + 1;
    }
    return false;
}

static std::string queryInterfacePathForDevInst(const GUID& intf_guid, DWORD target_devinst) {
    HDEVINFO if_devs = SetupDiGetClassDevsA(&intf_guid, nullptr, nullptr,
                                            DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (if_devs == INVALID_HANDLE_VALUE)
        return {};

    std::string out_path;
    SP_DEVICE_INTERFACE_DATA if_data = {};
    if_data.cbSize = sizeof(if_data);

    for (DWORD j = 0; SetupDiEnumDeviceInterfaces(if_devs, nullptr, &intf_guid, j, &if_data); j++) {
        DWORD req_sz = 0;
        SP_DEVINFO_DATA dev_data = {};
        dev_data.cbSize = sizeof(dev_data);
        SetupDiGetDeviceInterfaceDetailA(if_devs, &if_data, nullptr, 0, &req_sz, &dev_data);
        if (req_sz == 0) continue;

        std::vector<uint8_t> detail_buf(req_sz);
        auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_A*)detail_buf.data();
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
        if (SetupDiGetDeviceInterfaceDetailA(if_devs, &if_data, detail, req_sz, nullptr, &dev_data)) {
            if (target_devinst == 0 || dev_data.DevInst == target_devinst) {
                out_path = detail->DevicePath;
                break;
            }
        }
    }

    SetupDiDestroyDeviceInfoList(if_devs);
    return out_path;
}

static std::vector<std::string> findWinUsbPathsForVidPid(uint16_t vid, uint16_t pid, bool verbose) {
    char target[32];
    std::snprintf(target, sizeof(target), "VID_%04X&PID_%04X", (unsigned)vid, (unsigned)pid);
    std::string target_upper = toUpper(target);

    std::vector<std::string> candidates;
    auto add_if_match = [&](const GUID& guid) {
        HDEVINFO if_devs = SetupDiGetClassDevsA(&guid, nullptr, nullptr,
                                                DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (if_devs == INVALID_HANDLE_VALUE)
            return;
        SP_DEVICE_INTERFACE_DATA if_data = {};
        if_data.cbSize = sizeof(if_data);
        for (DWORD j = 0; SetupDiEnumDeviceInterfaces(if_devs, nullptr, &guid, j, &if_data); j++) {
            DWORD req_sz = 0;
            SP_DEVINFO_DATA dev_data = {};
            dev_data.cbSize = sizeof(dev_data);
            SetupDiGetDeviceInterfaceDetailA(if_devs, &if_data, nullptr, 0, &req_sz, &dev_data);
            if (req_sz == 0) continue;

            std::vector<uint8_t> detail_buf(req_sz);
            auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_A*)detail_buf.data();
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
            if (SetupDiGetDeviceInterfaceDetailA(if_devs, &if_data, detail, req_sz, nullptr, &dev_data)) {
                std::string path = detail->DevicePath;
                std::string path_upper = toUpper(path);
                if (path_upper.find(target_upper) != std::string::npos) {
                    if (std::find(candidates.begin(), candidates.end(), path) == candidates.end())
                        candidates.push_back(path);
                }
            }
        }
        SetupDiDestroyDeviceInfoList(if_devs);
    };

    add_if_match(kGuidWinUsb);
    add_if_match(GUID_DEVINTERFACE_USB_DEVICE);

    HDEVINFO devs = SetupDiGetClassDevsA(nullptr, "USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (devs != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA devinfo = {};
        devinfo.cbSize = sizeof(devinfo);
        for (DWORD i = 0; SetupDiEnumDeviceInfo(devs, i, &devinfo); i++) {
            char hwid[1024] = {};
            DWORD hwid_len = 0;
            if (!SetupDiGetDeviceRegistryPropertyA(devs, &devinfo, SPDRP_HARDWAREID, nullptr,
                                                   (PBYTE)hwid, sizeof(hwid) - 2, &hwid_len)) {
                continue;
            }
            if (!multiSzContains(hwid, hwid_len, target))
                continue;

            if (verbose) {
                char desc[256] = {};
                SetupDiGetDeviceRegistryPropertyA(devs, &devinfo, SPDRP_DEVICEDESC, nullptr,
                                                  (PBYTE)desc, sizeof(desc) - 1, nullptr);
                char svc[128] = {};
                SetupDiGetDeviceRegistryPropertyA(devs, &devinfo, SPDRP_SERVICE, nullptr,
                                                  (PBYTE)svc, sizeof(svc) - 1, nullptr);
                std::printf("  USB device: %s | HWID=%s | driver=%s\n",
                            desc[0] ? desc : "Switch USB", hwid, svc[0] ? svc : "(none)");
            }

            std::string p1 = queryInterfacePathForDevInst(kGuidWinUsb, devinfo.DevInst);
            if (!p1.empty() && std::find(candidates.begin(), candidates.end(), p1) == candidates.end())
                candidates.push_back(p1);
            std::string p2 = queryInterfacePathForDevInst(GUID_DEVINTERFACE_USB_DEVICE, devinfo.DevInst);
            if (!p2.empty() && std::find(candidates.begin(), candidates.end(), p2) == candidates.end())
                candidates.push_back(p2);
        }
        SetupDiDestroyDeviceInfoList(devs);
    }

    return candidates;
}

void HostTransport::printUsbDevices(uint16_t vid, uint16_t pid) {
    std::printf("Scanning USB devices for %04X:%04X...\n", (unsigned)vid, (unsigned)pid);
    auto paths = findWinUsbPathsForVidPid(vid, pid, true);
    if (paths.empty()) {
        std::printf("  No WinUSB interface ready for %04X:%04X (install WinUSB via Zadig when connected).\n",
                    (unsigned)vid, (unsigned)pid);
    } else {
        for (const auto& p : paths)
            std::printf("  Candidate interface: %s\n", p.c_str());
    }
}

std::vector<std::string> HostTransport::listUsbInterfaces(uint16_t vid, uint16_t pid) {
    return findWinUsbPathsForVidPid(vid, pid, false);
}

HostTransport::~HostTransport() {
    disconnect(false);
    if (wsa_init_) {
        WSACleanup();
        wsa_init_ = false;
    }
}

bool HostTransport::connectUsb(uint16_t vid, uint16_t pid) {
    auto paths = findWinUsbPathsForVidPid(vid, pid, false);

    // Throttled diagnostics so a failing cable/setup is visible in the console
    // without spamming the retry loop (first attempt, then every 10th).
    static int s_usb_attempt = 0;
    ++s_usb_attempt;
    const bool diag = (s_usb_attempt == 1) || (s_usb_attempt % 10 == 0);

    if (paths.empty()) {
        if (diag) {
            s2d::log("USB: no WinUSB interface for %04X:%04X (attempt %d); "
                     "is switch2-display.nro running with the USB cable connected?",
                     (unsigned)vid, (unsigned)pid, s_usb_attempt);
        }
        return false;
    }
    if (diag) {
        s2d::log("USB: %zu candidate interface(s) for %04X:%04X",
                 paths.size(), (unsigned)vid, (unsigned)pid);
    }

    for (const auto& path : paths) {
        HANDLE h = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (diag) {
                s2d::log("USB: CreateFile failed err=%lu for %s",
                         GetLastError(), path.c_str());
            }
            continue;
        }

        WINUSB_INTERFACE_HANDLE wu = nullptr;
        if (!WinUsb_Initialize(h, &wu)) {
            if (diag) {
                s2d::log("USB: WinUsb_Initialize failed err=%lu for %s",
                         GetLastError(), path.c_str());
            }
            CloseHandle(h);
            continue;
        }

        USB_INTERFACE_DESCRIPTOR idesc = {};
        if (!WinUsb_QueryInterfaceSettings(wu, 0, &idesc)) {
            if (diag) {
                s2d::log("USB: QueryInterfaceSettings failed err=%lu for %s",
                         GetLastError(), path.c_str());
            }
            WinUsb_Free(wu);
            CloseHandle(h);
            continue;
        }

        UCHAR out_ep = 0, in_ep = 0;
        for (UCHAR p = 0; p < idesc.bNumEndpoints; p++) {
            WINUSB_PIPE_INFORMATION pinfo = {};
            if (!WinUsb_QueryPipe(wu, 0, p, &pinfo)) continue;
            if (pinfo.PipeType == UsbdPipeTypeBulk) {
                if (USB_ENDPOINT_DIRECTION_OUT(pinfo.PipeId))
                    out_ep = pinfo.PipeId;
                else if (USB_ENDPOINT_DIRECTION_IN(pinfo.PipeId))
                    in_ep = pinfo.PipeId;
            }
        }

        if (out_ep == 0) {
            if (diag) {
                s2d::log("USB: interface 0 of %04X:%04X has no bulk OUT endpoint",
                         (unsigned)vid, (unsigned)pid);
            }
            WinUsb_Free(wu);
            CloseHandle(h);
            continue;
        }

        ULONG timeout_ms = 2000;
        WinUsb_SetPipePolicy(wu, out_ep, PIPE_TRANSFER_TIMEOUT, sizeof(timeout_ms), &timeout_ms);
        UCHAR auto_stall = 1;
        WinUsb_SetPipePolicy(wu, out_ep, AUTO_CLEAR_STALL, sizeof(auto_stall), &auto_stall);
        UCHAR short_pkt = 1;
        WinUsb_SetPipePolicy(wu, out_ep, SHORT_PACKET_TERMINATE, sizeof(short_pkt), &short_pkt);
        if (in_ep != 0) {
            WinUsb_SetPipePolicy(wu, in_ep, AUTO_CLEAR_STALL, sizeof(auto_stall), &auto_stall);
        }
        // Clear any halt/stall state a previously crashed session may have
        // left on the device endpoints so this connection starts clean.
        WinUsb_ResetPipe(wu, out_ep);
        if (in_ep != 0)
            WinUsb_ResetPipe(wu, in_ep);

        usb_dev_ = h;
        winusb_ = wu;
        pipe_out_ = out_ep;
        pipe_in_ = in_ep;
        active_ = ActiveTransport::Usb;
        char desc[64];
        std::snprintf(desc, sizeof(desc), "USB WinUSB (%04X:%04X)", (unsigned)vid, (unsigned)pid);
        peer_desc_ = desc;
        if (diag) {
            s2d::log("USB: connected via WinUSB, OUT pipe 0x%02X, IN pipe 0x%02X",
                     (unsigned)out_ep, (unsigned)in_ep);
        }
        return true;
    }

    if (diag) {
        s2d::log("USB: no usable WinUSB interface among %zu candidate(s) for %04X:%04X",
                 paths.size(), (unsigned)vid, (unsigned)pid);
    }
    return false;
}

namespace {

struct LocalSubnet {
    uint32_t ip = 0;       // host byte order
    uint32_t mask = 0;     // host byte order
    int prefix = 0;
};

std::vector<LocalSubnet> collectLocalIPv4Subnets() {
    std::vector<LocalSubnet> out;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                        GAA_FLAG_SKIP_DNS_SERVER;
    ULONG buf_size = 16384;
    std::vector<uint8_t> buf(buf_size);
    ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                    (IP_ADAPTER_ADDRESSES*)buf.data(), &buf_size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(buf_size);
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                  (IP_ADAPTER_ADDRESSES*)buf.data(), &buf_size);
    }
    if (rc != NO_ERROR)
        return out;

    std::set<uint32_t> seen_ips;
    for (auto* a = (IP_ADAPTER_ADDRESSES*)buf.data(); a; a = a->Next) {
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
            continue;
        if (a->OperStatus != IfOperStatusUp)
            continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr)
                continue;
            if (u->Address.lpSockaddr->sa_family != AF_INET)
                continue;
            auto* sin = (const sockaddr_in*)u->Address.lpSockaddr;
            uint32_t ip = ntohl(sin->sin_addr.s_addr);
            if ((ip >> 24) == 127 || ip == 0)
                continue;
            if (!seen_ips.insert(ip).second)
                continue;
            int prefix = (int)u->OnLinkPrefixLength;
            if (prefix <= 0 || prefix > 32)
                prefix = 24;
            uint32_t mask = (prefix == 32) ? 0xFFFFFFFFu : (0xFFFFFFFFu << (32 - prefix));
            LocalSubnet sn;
            sn.ip = ip;
            sn.mask = mask;
            sn.prefix = prefix;
            out.push_back(sn);
        }
    }

    // Try the Windows Mobile Hotspot / ICS subnet first if present.
    std::stable_sort(out.begin(), out.end(), [](const LocalSubnet& a, const LocalSubnet& b) {
        bool a_hotspot = (a.ip & 0xFFFFFF00u) == 0xC0A88900u; // 192.168.137.x
        bool b_hotspot = (b.ip & 0xFFFFFF00u) == 0xC0A88900u;
        return a_hotspot && !b_hotspot;
    });
    return out;
}

void sendDiscoveryDatagrams(SOCKET u, uint16_t port, const std::vector<uint32_t>& targets) {
    sockaddr_in dst = {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    const int len = (int)std::strlen(S2D_DISCOVER_REQ);
    for (uint32_t addr : targets) {
        dst.sin_addr.s_addr = htonl(addr);
        sendto(u, S2D_DISCOVER_REQ, len, 0, (sockaddr*)&dst, sizeof(dst));
    }
}

bool waitForDiscoveryReply(SOCKET u, DWORD timeout_ms, std::string& out_ip) {
    ULONGLONG end = GetTickCount64() + timeout_ms;
    char buf[128];
    while (true) {
        ULONGLONG now = GetTickCount64();
        if (now >= end)
            return false;
        WSAPOLLFD pfd = {};
        pfd.fd = u;
        pfd.events = POLLRDNORM;
        int remain = (int)(end - now);
        int pr = WSAPoll(&pfd, 1, remain > 0 ? remain : 1);
        if (pr <= 0)
            continue;
        for (;;) {
            sockaddr_in from = {};
            int from_len = sizeof(from);
            int n = recvfrom(u, buf, sizeof(buf) - 1, 0, (sockaddr*)&from, &from_len);
            if (n <= 0)
                break;
            buf[n] = '\0';
            if (std::strncmp(buf, S2D_DISCOVER_RSP, std::strlen(S2D_DISCOVER_RSP)) == 0) {
                char ipbuf[64] = {};
                if (inet_ntop(AF_INET, &from.sin_addr, ipbuf, sizeof(ipbuf))) {
                    out_ip = ipbuf;
                    return true;
                }
            }
        }
    }
}

std::vector<uint32_t> collectUnicastSweepTargets(const std::vector<LocalSubnet>& subnets) {
    std::vector<uint32_t> targets;
    std::set<uint32_t> seen;
    std::set<uint32_t> own_ips;
    for (const auto& sn : subnets)
        own_ips.insert(sn.ip);

    for (const auto& sn : subnets) {
        if (sn.prefix < 23) // avoid blasting huge networks
            continue;
        uint32_t network = sn.ip & sn.mask;
        uint32_t broadcast = network | ~sn.mask;
        if (broadcast <= network + 1)
            continue;
        for (uint32_t h = network + 1; h < broadcast; h++) {
            if (own_ips.count(h))
                continue;
            if (seen.insert(h).second) {
                targets.push_back(h);
                if (targets.size() >= 2048)
                    return targets;
            }
        }
    }
    return targets;
}

std::string probeTcpPorts(const std::vector<uint32_t>& hosts, uint16_t port) {
    struct Probe {
        SOCKET s;
        uint32_t ip;
    };
    u_long nb = 1;
    const size_t kBatch = 64;
    const size_t kMaxHosts = 2048;
    const int kPollMs = 400;

    for (size_t start = 0; start < hosts.size() && start < kMaxHosts; start += kBatch) {
        std::vector<Probe> probes;
        probes.reserve(kBatch);
        sockaddr_in sa = {};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        for (size_t i = start; i < hosts.size() && i < start + kBatch && i < kMaxHosts; i++) {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == INVALID_SOCKET)
                continue;
            ioctlsocket(s, FIONBIO, &nb);
            sa.sin_addr.s_addr = htonl(hosts[i]);
            int rc = ::connect(s, (sockaddr*)&sa, sizeof(sa));
            if (rc == 0) {
                closesocket(s);
                char ipbuf[64] = {};
                inet_ntop(AF_INET, &sa.sin_addr, ipbuf, sizeof(ipbuf));
                for (auto& p : probes)
                    closesocket(p.s);
                return std::string(ipbuf);
            }
            if (WSAGetLastError() == WSAEWOULDBLOCK)
                probes.push_back({ s, hosts[i] });
            else
                closesocket(s);
        }
        if (probes.empty())
            continue;

        ULONGLONG deadline = GetTickCount64() + (ULONGLONG)kPollMs;
        while (!probes.empty()) {
            ULONGLONG now = GetTickCount64();
            if (now >= deadline)
                break;
            std::vector<WSAPOLLFD> pfds(probes.size());
            for (size_t i = 0; i < probes.size(); i++) {
                pfds[i].fd = probes[i].s;
                pfds[i].events = POLLWRNORM;
                pfds[i].revents = 0;
            }
            int pr = WSAPoll(pfds.data(), (ULONG)pfds.size(), (int)(deadline - now));
            if (pr <= 0)
                break;

            std::string found;
            std::vector<Probe> remaining;
            remaining.reserve(probes.size());
            for (size_t i = 0; i < probes.size(); i++) {
                if (pfds[i].revents == 0) {
                    remaining.push_back(probes[i]);
                    continue;
                }
                int err = 0;
                int err_len = sizeof(err);
                getsockopt(probes[i].s, SOL_SOCKET, SO_ERROR, (char*)&err, &err_len);
                if (err == 0) {
                    sockaddr_in a = {};
                    a.sin_family = AF_INET;
                    a.sin_addr.s_addr = htonl(probes[i].ip);
                    char ipbuf[64] = {};
                    if (inet_ntop(AF_INET, &a.sin_addr, ipbuf, sizeof(ipbuf)))
                        found = ipbuf;
                }
                closesocket(probes[i].s);
            }
            probes.swap(remaining);
            if (!found.empty()) {
                for (auto& p : probes)
                    closesocket(p.s);
                return found;
            }
        }
        for (auto& p : probes)
            closesocket(p.s);
        // Yield between batches so probing never starves the desktop/input stack.
        Sleep(8);
    }
    return {};
}

} // namespace

std::string HostTransport::discoverSwitchIp(uint16_t port, bool thorough) {
    SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (u == INVALID_SOCKET)
        return {};

    BOOL bcast = TRUE;
    setsockopt(u, SOL_SOCKET, SO_BROADCAST, (const char*)&bcast, sizeof(bcast));
    BOOL new_behavior = FALSE;
    DWORD bytes_returned = 0;
    WSAIoctl(u, SIO_UDP_CONNRESET, &new_behavior, sizeof(new_behavior),
             nullptr, 0, &bytes_returned, nullptr, nullptr);
    u_long nb = 1;
    ioctlsocket(u, FIONBIO, &nb);

    auto subnets = collectLocalIPv4Subnets();

    // Phase 1: limited broadcast + per-subnet directed broadcasts. This is
    // very light and covers normal LANs plus the Windows Mobile Hotspot.
    std::vector<uint32_t> bcast_targets;
    bcast_targets.push_back(0xFFFFFFFFu);
    for (const auto& sn : subnets) {
        uint32_t b = (sn.ip & sn.mask) | ~sn.mask;
        if (b != 0xFFFFFFFFu)
            bcast_targets.push_back(b);
    }

    std::string found_ip;
    for (int attempt = 0; attempt < 2; attempt++) {
        sendDiscoveryDatagrams(u, port, bcast_targets);
        if (waitForDiscoveryReply(u, 250, found_ip)) {
            closesocket(u);
            return found_ip;
        }
    }
    closesocket(u);

    if (!thorough)
        return {};

    // Phase 2 (occasionally, to keep the system responsive): probe the Switch
    // listening port on local hosts. Helps when a network filters broadcasts.
    auto probe_targets = collectUnicastSweepTargets(subnets);
    if (!probe_targets.empty()) {
        std::string tcp_ip = probeTcpPorts(probe_targets, port);
        if (!tcp_ip.empty())
            return tcp_ip;
    }
    return {};
}

bool HostTransport::connectTcp(const std::string& host_in, uint16_t port) {
    if (!wsa_init_) {
        WSADATA wsa = {};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
            return false;
        wsa_init_ = true;
    }

    std::string target_ip = host_in;
    if (target_ip.empty()) {
        ++tcp_discovery_attempts_;
        // Every third attempt also scans local subnets over TCP; the other
        // attempts use only the cheap UDP broadcast to avoid desktop stutter.
        const bool thorough = (tcp_discovery_attempts_ % 3 == 2);
        target_ip = discoverSwitchIp(port, thorough);
        if (target_ip.empty())
            return false;
    }

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET)
        return false;

    BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nodelay, sizeof(nodelay));
    int sndbuf = 2 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char*)&sndbuf, sizeof(sndbuf));

    sockaddr_in sa = {};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (inet_pton(AF_INET, target_ip.c_str(), &sa.sin_addr) != 1) {
        closesocket(s);
        return false;
    }

    if (::connect(s, (sockaddr*)&sa, sizeof(sa)) != 0) {
        closesocket(s);
        return false;
    }

    sock_ = s;
    tcp_rx_buf_.clear();
    active_ = ActiveTransport::Tcp;
    peer_desc_ = "TCP " + target_ip + ":" + std::to_string(port);
    return true;
}

bool HostTransport::connect(TransportMode mode, const std::string& tcp_host, uint16_t port,
                            uint16_t usb_vid, uint16_t usb_pid) {
    disconnect(false);

    if (mode == TransportMode::Auto || mode == TransportMode::UsbOnly) {
        if (connectUsb(usb_vid, usb_pid)) {
            bool ok = sendPacket(S2D_PKT_HELLO, S2D_FMT_NONE, 0, 0, 0, nullptr, 0);
            if (!ok) {
                // The device opened but would not accept data: the Switch
                // side is usually mid re-arm after a previous session; retry
                // after the short backoff in the caller's loop.
                s2d::log("USB: HELLO write failed err=%lu (Switch not accepting data yet)",
                         GetLastError());
            }
            return ok;
        }
        if (mode == TransportMode::UsbOnly)
            return false;
    }

    if (mode == TransportMode::Auto || mode == TransportMode::TcpOnly) {
        if (connectTcp(tcp_host, port)) {
            bool ok = sendPacket(S2D_PKT_HELLO, S2D_FMT_NONE, 0, 0, 0, nullptr, 0);
            return ok;
        }
    }

    return false;
}

void HostTransport::disconnect(bool send_bye) {
    if (send_bye && active_ != ActiveTransport::None) {
        sendPacket(S2D_PKT_DISCONNECT, S2D_FMT_NONE, 0, 0, 0, nullptr, 0);
    }
    if (ctrl_pending_ && usb_dev_ != INVALID_HANDLE_VALUE) {
        CancelIoEx(usb_dev_, &ctrl_ov_);
        ctrl_pending_ = false;
    }
    if (ctrl_ov_.hEvent) {
        CloseHandle(ctrl_ov_.hEvent);
        ctrl_ov_.hEvent = nullptr;
    }
    std::memset(&ctrl_ov_, 0, sizeof(ctrl_ov_));
    if (winusb_) {
        WinUsb_Free(winusb_);
        winusb_ = nullptr;
    }
    if (usb_dev_ != INVALID_HANDLE_VALUE) {
        CloseHandle(usb_dev_);
        usb_dev_ = INVALID_HANDLE_VALUE;
    }
    if (sock_ != INVALID_SOCKET) {
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
    tcp_rx_buf_.clear();
    active_ = ActiveTransport::None;
    peer_desc_.clear();
}

static bool writeAllSocket(SOCKET s, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        int n = send(s, (const char*)(data + sent), (int)(len - sent), 0);
        if (n <= 0)
            return false;
        sent += (size_t)n;
    }
    return true;
}

static bool writeAllUsb(WINUSB_INTERFACE_HANDLE wu, UCHAR pipe, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        size_t remain = len - sent;
        ULONG chunk = (ULONG)std::min<size_t>(remain, 64u * 1024u);
        ULONG xfer = 0;
        if (!WinUsb_WritePipe(wu, pipe, (PUCHAR)(data + sent), chunk, &xfer, nullptr) || xfer == 0)
            return false;
        sent += xfer;
    }
    return true;
}

bool HostTransport::sendPacket(uint16_t type, uint16_t format, uint16_t width, uint16_t height,
                               uint32_t seq, const void* payload, uint32_t payload_size) {
    std::lock_guard<std::mutex> lock(send_mutex_);
    S2dPacketHeader hdr = {};
    hdr.magic = S2D_MAGIC;
    hdr.version = S2D_VERSION;
    hdr.type = type;
    hdr.format = format;
    hdr.width = width;
    hdr.height = height;
    hdr.flags = 0;
    hdr.seq = seq;
    hdr.payload_size = payload_size;

    if (active_ == ActiveTransport::Usb) {
        if (payload_size == 0 || !payload) {
            return writeAllUsb(winusb_, pipe_out_, (const uint8_t*)&hdr, sizeof(hdr));
        }
        std::vector<uint8_t> combined(sizeof(hdr) + payload_size);
        std::memcpy(combined.data(), &hdr, sizeof(hdr));
        std::memcpy(combined.data() + sizeof(hdr), payload, payload_size);
        return writeAllUsb(winusb_, pipe_out_, combined.data(), combined.size());
    }

    if (active_ == ActiveTransport::Tcp) {
        if (!writeAllSocket(sock_, (const uint8_t*)&hdr, sizeof(hdr)))
            return false;
        if (payload_size > 0 && payload) {
            if (!writeAllSocket(sock_, (const uint8_t*)payload, payload_size))
                return false;
        }
        return true;
    }

    return false;
}

bool HostTransport::pollControl(bool& out_disconnect, bool& out_has_ack, S2dAckPayload& out_ack,
                                std::vector<S2dInputPayload>& out_inputs) {
    out_disconnect = false;
    out_has_ack = false;
    out_inputs.clear();

    auto handle_packet = [&](const S2dPacketHeader& hdr, const uint8_t* payload) -> bool {
        if (hdr.type == S2D_PKT_DISCONNECT) {
            out_disconnect = true;
            return true;
        }
        if (hdr.type == S2D_PKT_ACK && hdr.payload_size == sizeof(S2dAckPayload)) {
            std::memcpy(&out_ack, payload, sizeof(out_ack));
            out_has_ack = true;
            return true;
        }
        if (hdr.type == S2D_PKT_INPUT && hdr.payload_size == sizeof(S2dInputPayload)) {
            S2dInputPayload input = {};
            std::memcpy(&input, payload, sizeof(input));
            out_inputs.push_back(input);
            return true;
        }
        return false;
    };

    if (active_ == ActiveTransport::Tcp) {
        for (;;) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(sock_, &rfds);
            timeval tv = { 0, 0 };
            int r = select(0, &rfds, nullptr, nullptr, &tv);
            if (r <= 0)
                break;
            uint8_t tmp[2048];
            int n = recv(sock_, (char*)tmp, sizeof(tmp), 0);
            if (n <= 0) {
                tcp_rx_buf_.clear();
                out_disconnect = true;
                return true;
            }
            tcp_rx_buf_.insert(tcp_rx_buf_.end(), tmp, tmp + n);
            if (tcp_rx_buf_.size() > 256u * 1024u) {
                tcp_rx_buf_.clear();
                out_disconnect = true;
                return true;
            }
        }

        size_t off = 0;
        while (tcp_rx_buf_.size() - off >= sizeof(S2dPacketHeader)) {
            S2dPacketHeader hdr = {};
            std::memcpy(&hdr, tcp_rx_buf_.data() + off, sizeof(hdr));
            if (hdr.magic != S2D_MAGIC || hdr.version != S2D_VERSION ||
                hdr.payload_size > 64u * 1024u) {
                tcp_rx_buf_.clear();
                out_disconnect = true;
                return true;
            }
            size_t total = sizeof(hdr) + (size_t)hdr.payload_size;
            if (tcp_rx_buf_.size() - off < total)
                break;
            const uint8_t* payload = tcp_rx_buf_.data() + off + sizeof(hdr);
            handle_packet(hdr, payload);
            off += total;
            if (out_disconnect) {
                tcp_rx_buf_.clear();
                return true;
            }
        }
        if (off > 0)
            tcp_rx_buf_.erase(tcp_rx_buf_.begin(), tcp_rx_buf_.begin() + (std::ptrdiff_t)off);
        return out_disconnect || out_has_ack || !out_inputs.empty();
    } else if (active_ == ActiveTransport::Usb && pipe_in_ != 0 && winusb_) {
        auto parse_ctrl = [&](const uint8_t* buf, ULONG xfer) -> bool {
            bool handled = false;
            size_t off = 0;
            while (off + sizeof(S2dPacketHeader) <= (size_t)xfer) {
                S2dPacketHeader hdr = {};
                std::memcpy(&hdr, buf + off, sizeof(hdr));
                if (hdr.magic != S2D_MAGIC || hdr.version != S2D_VERSION)
                    break;
                size_t total = sizeof(hdr) + (size_t)hdr.payload_size;
                if (total > (size_t)xfer - off)
                    break;
                const uint8_t* payload = buf + off + sizeof(hdr);
                if (handle_packet(hdr, payload))
                    handled = true;
                off += total;
                if (out_disconnect)
                    return true;
            }
            return handled;
        };

        if (!ctrl_ov_.hEvent) {
            ctrl_ov_.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!ctrl_ov_.hEvent)
                return false;
        }

        // Keep an IN read posted at all times so the Switch's bulk writes
        // complete immediately instead of waiting for the next poll.
        bool handled = false;
        for (int iter = 0; iter < 8; iter++) {
            if (!ctrl_pending_) {
                ResetEvent(ctrl_ov_.hEvent);
                ctrl_ov_.Internal = 0;
                ctrl_ov_.InternalHigh = 0;
                ctrl_ov_.Offset = 0;
                ctrl_ov_.OffsetHigh = 0;
                std::memset(ctrl_buf_, 0, sizeof(ctrl_buf_));
                ULONG xfer = 0;
                BOOL ok = WinUsb_ReadPipe(winusb_, pipe_in_, ctrl_buf_,
                                          (ULONG)sizeof(ctrl_buf_), &xfer, &ctrl_ov_);
                if (ok) {
                    if (parse_ctrl(ctrl_buf_, xfer))
                        handled = true;
                    if (out_disconnect)
                        return true;
                    continue;
                }
                if (GetLastError() == ERROR_IO_PENDING)
                    ctrl_pending_ = true;
                break;
            }

            if (WaitForSingleObject(ctrl_ov_.hEvent, 0) != WAIT_OBJECT_0)
                break;

            ULONG xfer = 0;
            BOOL ok = WinUsb_GetOverlappedResult(winusb_, &ctrl_ov_, &xfer, FALSE);
            ctrl_pending_ = false;
            if (ok) {
                if (parse_ctrl(ctrl_buf_, xfer))
                    handled = true;
                if (out_disconnect)
                    return true;
            }
        }
        return handled;
    }
    return false;
}
