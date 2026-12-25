#include "transport.hpp"
#include "protocol.h"
#include "logger.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <set>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <thread>

static_assert(sizeof(S2dPacketHeader) == 24, "packed protocol header must be 24 bytes");
static_assert(sizeof(S2dAckPayload) == 8, "packed ack payload must be 8 bytes");

namespace {

struct LocalSubnet {
    uint32_t ip = 0;       // host byte order
    uint32_t mask = 0;     // host byte order
    int prefix = 0;
};

int maskToPrefix(uint32_t mask) {
    int n = 0;
    while (mask & 0x80000000u) {
        n++;
        mask <<= 1;
    }
    return n;
}

std::vector<LocalSubnet> collectLocalIPv4Subnets() {
    std::vector<LocalSubnet> out;
    struct ifaddrs* ifa = nullptr;
    if (getifaddrs(&ifa) != 0)
        return out;

    std::set<uint32_t> seen_ips;
    for (struct ifaddrs* a = ifa; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET)
            continue;
        if (!(a->ifa_flags & IFF_UP))
            continue;
        if (a->ifa_flags & IFF_LOOPBACK)
            continue;
        auto* sin = reinterpret_cast<const sockaddr_in*>(a->ifa_addr);
        uint32_t ip = ntohl(sin->sin_addr.s_addr);
        if ((ip >> 24) == 127 || ip == 0)
            continue;
        if (!seen_ips.insert(ip).second)
            continue;

        int prefix = 24;
        if (a->ifa_netmask) {
            auto* nm = reinterpret_cast<const sockaddr_in*>(a->ifa_netmask);
            uint32_t mask = ntohl(nm->sin_addr.s_addr);
            int p = maskToPrefix(mask);
            if (p > 0 && p <= 32) {
                prefix = p;
            } else {
                mask = 0xFFFFFF00u;
            }
        }
        uint32_t mask = (prefix == 32) ? 0xFFFFFFFFu : (0xFFFFFFFFu << (32 - prefix));
        LocalSubnet sn;
        sn.ip = ip;
        sn.mask = mask;
        sn.prefix = prefix;
        out.push_back(sn);
    }
    freeifaddrs(ifa);

    // Try the mobile-hotspot / ICS subnet first if present.
    std::stable_sort(out.begin(), out.end(), [](const LocalSubnet& a, const LocalSubnet& b) {
        bool a_hotspot = (a.ip & 0xFFFFFF00u) == 0xC0A88900u; // 192.168.137.x
        bool b_hotspot = (b.ip & 0xFFFFFF00u) == 0xC0A88900u;
        return a_hotspot && !b_hotspot;
    });
    return out;
}

void sendDiscoveryDatagrams(int u, uint16_t port, const std::vector<uint32_t>& targets) {
    sockaddr_in dst = {};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    const size_t len = std::strlen(S2D_DISCOVER_REQ);
    for (uint32_t addr : targets) {
        dst.sin_addr.s_addr = htonl(addr);
        sendto(u, S2D_DISCOVER_REQ, len, 0, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
    }
}

bool waitForDiscoveryReply(int u, int timeout_ms, std::string& out_ip) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[128];
    while (true) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return false;
        int remain = (int)std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        pollfd pfd = {};
        pfd.fd = u;
        pfd.events = POLLIN;
        int pr = poll(&pfd, 1, remain > 0 ? remain : 1);
        if (pr <= 0)
            continue;
        for (;;) {
            sockaddr_in from = {};
            socklen_t from_len = sizeof(from);
            ssize_t n = recvfrom(u, buf, sizeof(buf) - 1, 0,
                                 reinterpret_cast<sockaddr*>(&from), &from_len);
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

int setNonBlocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

std::string probeTcpPorts(const std::vector<uint32_t>& hosts, uint16_t port) {
    struct Probe {
        int s;
        uint32_t ip;
    };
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
            int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s < 0)
                continue;
            setNonBlocking(s);
            sa.sin_addr.s_addr = htonl(hosts[i]);
            int rc = ::connect(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
            if (rc == 0) {
                close(s);
                char ipbuf[64] = {};
                inet_ntop(AF_INET, &sa.sin_addr, ipbuf, sizeof(ipbuf));
                for (auto& p : probes)
                    close(p.s);
                return std::string(ipbuf);
            }
            if (errno == EINPROGRESS)
                probes.push_back({ s, hosts[i] });
            else
                close(s);
        }
        if (probes.empty())
            continue;

        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kPollMs);
        while (!probes.empty()) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                break;
            std::vector<pollfd> pfds(probes.size());
            for (size_t i = 0; i < probes.size(); i++) {
                pfds[i].fd = probes[i].s;
                pfds[i].events = POLLOUT;
                pfds[i].revents = 0;
            }
            int remain = (int)std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            int pr = poll(pfds.data(), pfds.size(), remain > 0 ? remain : 1);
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
                socklen_t err_len = sizeof(err);
                getsockopt(probes[i].s, SOL_SOCKET, SO_ERROR, &err, &err_len);
                if (err == 0) {
                    sockaddr_in a = {};
                    a.sin_family = AF_INET;
                    a.sin_addr.s_addr = htonl(probes[i].ip);
                    char ipbuf[64] = {};
                    if (inet_ntop(AF_INET, &a.sin_addr, ipbuf, sizeof(ipbuf)))
                        found = ipbuf;
                }
                close(probes[i].s);
            }
            probes.swap(remaining);
            if (!found.empty()) {
                for (auto& p : probes)
                    close(p.s);
                return found;
            }
        }
        for (auto& p : probes)
            close(p.s);
        // Yield between batches so probing never starves the desktop/input stack.
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
    return {};
}

bool writeAllFd(int fd, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        sent += (size_t)n;
    }
    return true;
}

} // namespace

HostTransport::~HostTransport() {
    disconnect(false);
    if (usb_ctx_) {
        libusb_exit(usb_ctx_);
        usb_ctx_ = nullptr;
    }
}

void HostTransport::printUsbDevices(uint16_t vid, uint16_t pid) {
    std::printf("Scanning USB devices for %04X:%04X...\n", (unsigned)vid, (unsigned)pid);
    libusb_context* ctx = nullptr;
    if (libusb_init(&ctx) != 0) {
        std::printf("  libusb initialization failed.\n");
        return;
    }
    libusb_device** list = nullptr;
    ssize_t count = libusb_get_device_list(ctx, &list);
    bool found = false;
    for (ssize_t i = 0; i < count; i++) {
        libusb_device* dev = list[i];
        libusb_device_descriptor desc = {};
        if (libusb_get_device_descriptor(dev, &desc) != 0)
            continue;
        if (desc.idVendor != vid || desc.idProduct != pid)
            continue;
        found = true;
        std::printf("  Bus %03u Device %03u: %04X:%04X (class %u)\n",
                    (unsigned)libusb_get_bus_number(dev),
                    (unsigned)libusb_get_device_address(dev),
                    (unsigned)desc.idVendor, (unsigned)desc.idProduct,
                    (unsigned)desc.bDeviceClass);
        libusb_config_descriptor* cfg = nullptr;
        if (libusb_get_active_config_descriptor(dev, &cfg) == 0 && cfg) {
            for (uint8_t ii = 0; ii < cfg->bNumInterfaces; ii++) {
                const libusb_interface& intf = cfg->interface[ii];
                for (int ai = 0; ai < intf.num_altsetting; ai++) {
                    const libusb_interface_descriptor& id = intf.altsetting[ai];
                    std::printf("    Interface %u alt %d class %02X subclass %02X protocol %02X endpoints %u\n",
                                (unsigned)id.bInterfaceNumber, ai,
                                (unsigned)id.bInterfaceClass,
                                (unsigned)id.bInterfaceSubClass,
                                (unsigned)id.bInterfaceProtocol,
                                (unsigned)id.bNumEndpoints);
                    for (uint8_t e = 0; e < id.bNumEndpoints; e++) {
                        const libusb_endpoint_descriptor& ep = id.endpoint[e];
                        const char* dir = (ep.bEndpointAddress & LIBUSB_ENDPOINT_IN) ? "IN" : "OUT";
                        const char* type = "other";
                        if ((ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK)
                            type = "BULK";
                        else if ((ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_INTERRUPT)
                            type = "INT";
                        std::printf("      Endpoint 0x%02X %s %s max %u\n",
                                    (unsigned)ep.bEndpointAddress, dir, type,
                                    (unsigned)ep.wMaxPacketSize);
                    }
                }
            }
            libusb_free_config_descriptor(cfg);
        }
    }
    libusb_free_device_list(list, 1);
    if (!found) {
        std::printf("  No USB device %04X:%04X found (connect the Switch 2 bottom USB-C port "
                    "and run switch2-display.nro).\n", (unsigned)vid, (unsigned)pid);
    }
    libusb_exit(ctx);
}

std::vector<std::string> HostTransport::listUsbInterfaces(uint16_t vid, uint16_t pid) {
    std::vector<std::string> out;
    libusb_context* ctx = nullptr;
    if (libusb_init(&ctx) != 0)
        return out;
    libusb_device** list = nullptr;
    ssize_t count = libusb_get_device_list(ctx, &list);
    for (ssize_t i = 0; i < count; i++) {
        libusb_device* dev = list[i];
        libusb_device_descriptor desc = {};
        if (libusb_get_device_descriptor(dev, &desc) != 0)
            continue;
        if (desc.idVendor != vid || desc.idProduct != pid)
            continue;
        char line[128];
        std::snprintf(line, sizeof(line), "usb:%03u:%03u %04X:%04X",
                      (unsigned)libusb_get_bus_number(dev),
                      (unsigned)libusb_get_device_address(dev),
                      (unsigned)vid, (unsigned)pid);
        out.push_back(line);
    }
    libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    return out;
}

bool HostTransport::connectUsb(uint16_t vid, uint16_t pid) {
    if (!usb_ctx_ && libusb_init(&usb_ctx_) != 0) {
        s2d::log("USB: libusb_init failed");
        return false;
    }

    static int s_usb_attempt = 0;
    ++s_usb_attempt;
    const bool diag = (s_usb_attempt == 1) || (s_usb_attempt % 10 == 0);

    libusb_device** list = nullptr;
    ssize_t count = libusb_get_device_list(usb_ctx_, &list);
    libusb_device* found = nullptr;
    for (ssize_t i = 0; i < count; i++) {
        libusb_device_descriptor desc = {};
        if (libusb_get_device_descriptor(list[i], &desc) != 0)
            continue;
        if (desc.idVendor == vid && desc.idProduct == pid) {
            found = list[i];
            libusb_ref_device(found);
            break;
        }
    }
    libusb_free_device_list(list, 1);

    if (!found) {
        if (diag) {
            s2d::log("USB: no device %04X:%04X (attempt %d); "
                     "is switch2-display.nro running with the USB cable connected?",
                     (unsigned)vid, (unsigned)pid, s_usb_attempt);
        }
        return false;
    }
    if (diag)
        s2d::log("USB: found device %04X:%04X", (unsigned)vid, (unsigned)pid);

    libusb_device_handle* handle = nullptr;
    int rc = libusb_open(found, &handle);
    libusb_unref_device(found);
    if (rc != 0) {
        if (diag) {
            s2d::log("USB: libusb_open failed: %s (check udev permissions for %04X:%04X)",
                     libusb_error_name(rc), (unsigned)vid, (unsigned)pid);
        }
        return false;
    }

    libusb_set_auto_detach_kernel_driver(handle, 1);
    rc = libusb_claim_interface(handle, 0);
    if (rc != 0) {
        if (diag)
            s2d::log("USB: claim interface 0 failed: %s", libusb_error_name(rc));
        libusb_close(handle);
        return false;
    }

    uint8_t out_ep = 0, in_ep = 0;
    libusb_config_descriptor* cfg = nullptr;
    rc = libusb_get_active_config_descriptor(
        libusb_get_device(handle), &cfg);
    if (rc != 0 || !cfg) {
        if (diag)
            s2d::log("USB: get active config descriptor failed: %s", libusb_error_name(rc));
        libusb_release_interface(handle, 0);
        libusb_close(handle);
        return false;
    }
    for (uint8_t ii = 0; ii < cfg->bNumInterfaces; ii++) {
        const libusb_interface& intf = cfg->interface[ii];
        if (intf.num_altsetting <= 0)
            continue;
        const libusb_interface_descriptor& id = intf.altsetting[0];
        if (id.bInterfaceNumber != 0)
            continue;
        for (uint8_t e = 0; e < id.bNumEndpoints; e++) {
            const libusb_endpoint_descriptor& ep = id.endpoint[e];
            if ((ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) != LIBUSB_TRANSFER_TYPE_BULK)
                continue;
            if (ep.bEndpointAddress & LIBUSB_ENDPOINT_IN) {
                if (!in_ep)
                    in_ep = ep.bEndpointAddress;
            } else {
                if (!out_ep)
                    out_ep = ep.bEndpointAddress;
            }
        }
    }
    libusb_free_config_descriptor(cfg);

    if (out_ep == 0) {
        if (diag)
            s2d::log("USB: interface 0 of %04X:%04X has no bulk OUT endpoint",
                     (unsigned)vid, (unsigned)pid);
        libusb_release_interface(handle, 0);
        libusb_close(handle);
        return false;
    }

    // Clear any halt/stall state a previously crashed session may have left.
    libusb_clear_halt(handle, out_ep);
    if (in_ep != 0)
        libusb_clear_halt(handle, in_ep);

    usb_handle_ = handle;
    ep_out_ = out_ep;
    ep_in_ = in_ep;
    usb_claimed_ = true;
    active_ = ActiveTransport::Usb;
    char desc[64];
    std::snprintf(desc, sizeof(desc), "USB libusb (%04X:%04X)", (unsigned)vid, (unsigned)pid);
    peer_desc_ = desc;
    if (diag) {
        s2d::log("USB: connected via libusb, OUT ep 0x%02X, IN ep 0x%02X",
                 (unsigned)out_ep, (unsigned)in_ep);
    }
    return true;
}

std::string HostTransport::discoverSwitchIp(uint16_t port, bool thorough) {
    int u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (u < 0)
        return {};

    int bcast = 1;
    setsockopt(u, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));
    setNonBlocking(u);

    sockaddr_in bind_addr = {};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = 0;
    bind(u, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr));

    auto subnets = collectLocalIPv4Subnets();

    // Phase 1: limited broadcast + per-subnet directed broadcasts. This is
    // very light and covers normal LANs plus mobile hotspots.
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
            close(u);
            return found_ip;
        }
    }
    close(u);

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
    std::string target_ip = host_in;
    if (target_ip.empty()) {
        ++tcp_discovery_attempts_;
        // Every third attempt also scans local subnets over TCP; the other
        // attempts use only the cheap UDP broadcast to avoid stutter.
        const bool thorough = (tcp_discovery_attempts_ % 3 == 2);
        target_ip = discoverSwitchIp(port, thorough);
        if (target_ip.empty())
            return false;
    }

    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0)
        return false;

    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    int sndbuf = 2 * 1024 * 1024;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    sockaddr_in sa = {};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (inet_pton(AF_INET, target_ip.c_str(), &sa.sin_addr) != 1) {
        close(s);
        return false;
    }

    if (::connect(s, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) != 0) {
        close(s);
        return false;
    }
    setNonBlocking(s);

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
                s2d::log("USB: HELLO write failed (Switch not accepting data yet)");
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
    if (usb_handle_) {
        if (usb_claimed_)
            libusb_release_interface(usb_handle_, 0);
        libusb_close(usb_handle_);
        usb_handle_ = nullptr;
    }
    usb_claimed_ = false;
    ep_out_ = 0;
    ep_in_ = 0;
    if (sock_ >= 0) {
        close(sock_);
        sock_ = -1;
    }
    tcp_rx_buf_.clear();
    active_ = ActiveTransport::None;
    peer_desc_.clear();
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
        if (!usb_handle_)
            return false;
        const uint8_t* data = reinterpret_cast<const uint8_t*>(&hdr);
        size_t len = sizeof(hdr);
        std::vector<uint8_t> combined;
        if (payload_size > 0 && payload) {
            combined.resize(sizeof(hdr) + payload_size);
            std::memcpy(combined.data(), &hdr, sizeof(hdr));
            std::memcpy(combined.data() + sizeof(hdr), payload, payload_size);
            data = combined.data();
            len = combined.size();
        }
        size_t sent = 0;
        while (sent < len) {
            size_t remain = len - sent;
            int chunk = (int)std::min<size_t>(remain, 64u * 1024u);
            int xfer = 0;
            int rc = libusb_bulk_transfer(usb_handle_, ep_out_,
                                          const_cast<uint8_t*>(data + sent),
                                          chunk, &xfer, 2000);
            if (rc != 0 || xfer <= 0)
                return false;
            sent += (size_t)xfer;
        }
        return true;
    }

    if (active_ == ActiveTransport::Tcp) {
        if (!writeAllFd(sock_, reinterpret_cast<const uint8_t*>(&hdr), sizeof(hdr)))
            return false;
        if (payload_size > 0 && payload) {
            if (!writeAllFd(sock_, reinterpret_cast<const uint8_t*>(payload), payload_size))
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
            uint8_t tmp[2048];
            ssize_t n = recv(sock_, tmp, sizeof(tmp), 0);
            if (n > 0) {
                tcp_rx_buf_.insert(tcp_rx_buf_.end(), tmp, tmp + n);
                if (tcp_rx_buf_.size() > 256u * 1024u) {
                    tcp_rx_buf_.clear();
                    out_disconnect = true;
                    return true;
                }
                continue;
            }
            if (n == 0) {
                tcp_rx_buf_.clear();
                out_disconnect = true;
                return true;
            }
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            tcp_rx_buf_.clear();
            out_disconnect = true;
            return true;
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
    }

    if (active_ == ActiveTransport::Usb && ep_in_ != 0 && usb_handle_) {
        auto parse_ctrl = [&](const uint8_t* buf, size_t xfer) -> bool {
            bool handled = false;
            size_t off = 0;
            while (off + sizeof(S2dPacketHeader) <= xfer) {
                S2dPacketHeader hdr = {};
                std::memcpy(&hdr, buf + off, sizeof(hdr));
                if (hdr.magic != S2D_MAGIC || hdr.version != S2D_VERSION)
                    break;
                size_t total = sizeof(hdr) + (size_t)hdr.payload_size;
                if (total > xfer - off)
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

        bool handled = false;
        for (int iter = 0; iter < 8; iter++) {
            uint8_t ctrl_buf[128] = {};
            int xfer = 0;
            // libusb treats a 0 ms timeout as "wait forever"; use a short
            // timeout so polling never blocks the streaming loop.
            int rc = libusb_bulk_transfer(usb_handle_, ep_in_, ctrl_buf,
                                          sizeof(ctrl_buf), &xfer, 1);
            if (rc == LIBUSB_ERROR_TIMEOUT)
                break;
            if (rc != 0) {
                if (rc == LIBUSB_ERROR_NO_DEVICE || rc == LIBUSB_ERROR_IO) {
                    out_disconnect = true;
                    return true;
                }
                break;
            }
            if (xfer > 0 && parse_ctrl(ctrl_buf, (size_t)xfer))
                handled = true;
            if (out_disconnect)
                return true;
        }
        return handled;
    }
    return false;
}
