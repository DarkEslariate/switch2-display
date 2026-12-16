#include "transport_win.hpp"
#include "protocol.h"

#include <ws2tcpip.h>
#include <setupapi.h>
#include <usbiodef.h>
#include <objbase.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

static const GUID kGuidWinUsb = {
    0xDEE824EF, 0x729B, 0x4A0E, { 0x9C, 0x14, 0xB7, 0x11, 0x7D, 0x33, 0xA8, 0x17 }
};

static std::string g_last_status_msg;
static void printStatusOnce(const std::string& msg) {
    if (msg == g_last_status_msg)
        return;
    g_last_status_msg = msg;
    std::printf("%s\n", msg.c_str());
    std::fflush(stdout);
}
static void resetStatusOnce() {
    g_last_status_msg.clear();
}

static std::string toUpper(std::string s) {
    for (char& c : s) c = (char)std::toupper((unsigned char)c);
    return s;
}

static bool parseGuidStr(const char* s, GUID* out) {
    if (!s || !s[0]) return false;
    wchar_t wbuf[64] = {};
    MultiByteToWideChar(CP_ACP, 0, s, -1, wbuf, 64);
    return SUCCEEDED(CLSIDFromString(wbuf, out));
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

    std::vector<std::string> candidates;
    HDEVINFO devs = SetupDiGetClassDevsA(nullptr, "USB", nullptr, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (devs == INVALID_HANDLE_VALUE)
        return candidates;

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

        char svc[128] = {};
        SetupDiGetDeviceRegistryPropertyA(devs, &devinfo, SPDRP_SERVICE, nullptr,
                                          (PBYTE)svc, sizeof(svc) - 1, nullptr);
        if (verbose) {
            char desc[256] = {};
            SetupDiGetDeviceRegistryPropertyA(devs, &devinfo, SPDRP_DEVICEDESC, nullptr,
                                              (PBYTE)desc, sizeof(desc) - 1, nullptr);
            std::printf("  USB device: %s | HWID=%s | driver=%s\n",
                        desc[0] ? desc : "Switch USB", hwid, svc[0] ? svc : "(none)");
        }

        HKEY hkey = SetupDiOpenDevRegKey(devs, &devinfo, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (hkey != INVALID_HANDLE_VALUE) {
            char guid_buf[512] = {};
            DWORD guid_len = sizeof(guid_buf) - 2;
            DWORD reg_type = 0;
            if (RegQueryValueExA(hkey, "DeviceInterfaceGUIDs", nullptr, &reg_type,
                                 (LPBYTE)guid_buf, &guid_len) == ERROR_SUCCESS) {
                size_t pos = 0;
                while (pos < guid_len && guid_buf[pos] != '\0') {
                    GUID g = {};
                    if (parseGuidStr(&guid_buf[pos], &g)) {
                        std::string p = queryInterfacePathForDevInst(g, devinfo.DevInst);
                        if (!p.empty()) candidates.push_back(p);
                    }
                    pos += std::strlen(&guid_buf[pos]) + 1;
                }
            }
            guid_len = sizeof(guid_buf) - 2;
            if (RegQueryValueExA(hkey, "DeviceInterfaceGUID", nullptr, &reg_type,
                                 (LPBYTE)guid_buf, &guid_len) == ERROR_SUCCESS) {
                GUID g = {};
                if (parseGuidStr(guid_buf, &g)) {
                    std::string p = queryInterfacePathForDevInst(g, devinfo.DevInst);
                    if (!p.empty()) candidates.push_back(p);
                }
            }
            RegCloseKey(hkey);
        }

        {
            std::string p = queryInterfacePathForDevInst(kGuidWinUsb, devinfo.DevInst);
            if (!p.empty()) candidates.push_back(p);
        }

        {
            std::string p = queryInterfacePathForDevInst(GUID_DEVINTERFACE_USB_DEVICE, devinfo.DevInst);
            if (!p.empty()) candidates.push_back(p);
        }
    }

    SetupDiDestroyDeviceInfoList(devs);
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
    for (const auto& path : paths) {
        HANDLE h = CreateFileA(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            continue;

        WINUSB_INTERFACE_HANDLE wu = nullptr;
        if (!WinUsb_Initialize(h, &wu)) {
            CloseHandle(h);
            continue;
        }

        USB_INTERFACE_DESCRIPTOR idesc = {};
        if (!WinUsb_QueryInterfaceSettings(wu, 0, &idesc)) {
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

        usb_dev_ = h;
        winusb_ = wu;
        pipe_out_ = out_ep;
        pipe_in_ = in_ep;
        active_ = ActiveTransport::Usb;
        char desc[64];
        std::snprintf(desc, sizeof(desc), "USB WinUSB (%04X:%04X)", (unsigned)vid, (unsigned)pid);
        peer_desc_ = desc;
        return true;
    }
    return false;
}

std::string HostTransport::discoverSwitchIp(uint16_t port) {
    SOCKET u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (u == INVALID_SOCKET)
        return {};

    BOOL bcast = TRUE;
    setsockopt(u, SOL_SOCKET, SO_BROADCAST, (const char*)&bcast, sizeof(bcast));
    DWORD rcv_timeout = 350;
    setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rcv_timeout, sizeof(rcv_timeout));

    sockaddr_in dst = {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    dst.sin_addr.s_addr = INADDR_BROADCAST;

    for (int attempt = 0; attempt < 3; attempt++) {
        sendto(u, S2D_DISCOVER_REQ, (int)std::strlen(S2D_DISCOVER_REQ), 0,
               (sockaddr*)&dst, sizeof(dst));

        char buf[64] = {};
        sockaddr_in from = {};
        int from_len = sizeof(from);
        int n = recvfrom(u, buf, sizeof(buf) - 1, 0, (sockaddr*)&from, &from_len);
        if (n > 0) {
            buf[n] = '\0';
            if (std::strncmp(buf, S2D_DISCOVER_RSP, std::strlen(S2D_DISCOVER_RSP)) == 0) {
                char ipbuf[64] = {};
                inet_ntop(AF_INET, &from.sin_addr, ipbuf, sizeof(ipbuf));
                closesocket(u);
                return std::string(ipbuf);
            }
        }
    }

    closesocket(u);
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
        printStatusOnce("[tcp] Discovering Switch 2 on local network (UDP " +
                        std::to_string((unsigned)port) + ")...");
        target_ip = discoverSwitchIp(port);
        if (target_ip.empty())
            return false;
        printStatusOnce("[tcp] Found Switch 2 at " + target_ip);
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
            if (ok)
                resetStatusOnce();
            return ok;
        }
        if (mode == TransportMode::UsbOnly)
            return false;
    }

    if (mode == TransportMode::Auto || mode == TransportMode::TcpOnly) {
        if (connectTcp(tcp_host, port)) {
            bool ok = sendPacket(S2D_PKT_HELLO, S2D_FMT_NONE, 0, 0, 0, nullptr, 0);
            if (ok)
                resetStatusOnce();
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

bool HostTransport::pollControl(bool& out_disconnect, bool& out_has_ack, S2dAckPayload& out_ack) {
    out_disconnect = false;
    out_has_ack = false;

    if (active_ == ActiveTransport::Tcp) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock_, &rfds);
        timeval tv = { 0, 0 };
        int r = select(0, &rfds, nullptr, nullptr, &tv);
        if (r > 0) {
            S2dPacketHeader hdr = {};
            int n = recv(sock_, (char*)&hdr, sizeof(hdr), MSG_WAITALL);
            if (n <= 0) {
                out_disconnect = true;
                return true;
            }
            if (n == (int)sizeof(hdr) && hdr.magic == S2D_MAGIC) {
                if (hdr.type == S2D_PKT_DISCONNECT) {
                    out_disconnect = true;
                    return true;
                }
                if (hdr.type == S2D_PKT_ACK && hdr.payload_size == sizeof(S2dAckPayload)) {
                    if (recv(sock_, (char*)&out_ack, sizeof(out_ack), MSG_WAITALL) == (int)sizeof(out_ack))
                        out_has_ack = true;
                    return true;
                }
            }
        }
    } else if (active_ == ActiveTransport::Usb && pipe_in_ != 0 && winusb_) {
        auto parse_ctrl = [&](const uint8_t* buf, ULONG xfer) -> bool {
            if (xfer < sizeof(S2dPacketHeader))
                return false;
            S2dPacketHeader hdr = {};
            std::memcpy(&hdr, buf, sizeof(hdr));
            if (hdr.magic != S2D_MAGIC)
                return false;
            if (hdr.type == S2D_PKT_DISCONNECT) {
                out_disconnect = true;
                return true;
            }
            if (hdr.type == S2D_PKT_ACK && hdr.payload_size == sizeof(S2dAckPayload) &&
                xfer >= sizeof(hdr) + sizeof(S2dAckPayload)) {
                std::memcpy(&out_ack, buf + sizeof(hdr), sizeof(out_ack));
                out_has_ack = true;
                return true;
            }
            return false;
        };

        if (!ctrl_ov_.hEvent) {
            ctrl_ov_.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!ctrl_ov_.hEvent)
                return false;
        }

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
            if (ok)
                return parse_ctrl(ctrl_buf_, xfer);
            if (GetLastError() == ERROR_IO_PENDING)
                ctrl_pending_ = true;
            return false;
        }

        if (WaitForSingleObject(ctrl_ov_.hEvent, 0) != WAIT_OBJECT_0)
            return false;

        ULONG xfer = 0;
        BOOL ok = WinUsb_GetOverlappedResult(winusb_, &ctrl_ov_, &xfer, FALSE);
        ctrl_pending_ = false;
        if (!ok)
            return false;
        return parse_ctrl(ctrl_buf_, xfer);
    }
    return false;
}
