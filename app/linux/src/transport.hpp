#pragma once

#include "protocol.h"

#include <libusb-1.0/libusb.h>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

enum class TransportMode {
    Auto,
    UsbOnly,
    TcpOnly,
};

enum class ActiveTransport {
    None,
    Usb,
    Tcp,
};

class HostTransport {
public:
    HostTransport() = default;
    ~HostTransport();

    bool connect(TransportMode mode, const std::string& tcp_host, uint16_t port,
                 uint16_t usb_vid, uint16_t usb_pid);
    void disconnect(bool send_bye = true);

    bool sendPacket(uint16_t type, uint16_t format, uint16_t width, uint16_t height,
                    uint32_t seq, const void* payload, uint32_t payload_size);

    bool pollControl(bool& out_disconnect, bool& out_has_ack, S2dAckPayload& out_ack,
                     std::vector<S2dInputPayload>& out_inputs);

    ActiveTransport activeTransport() const { return active_; }
    std::string peerDescription() const { return peer_desc_; }

    static void printUsbDevices(uint16_t vid, uint16_t pid);
    static std::vector<std::string> listUsbInterfaces(uint16_t vid, uint16_t pid);

private:
    bool connectUsb(uint16_t vid, uint16_t pid);
    bool connectTcp(const std::string& host, uint16_t port);
    std::string discoverSwitchIp(uint16_t port, bool thorough);

    unsigned tcp_discovery_attempts_ = 0;

    ActiveTransport active_ = ActiveTransport::None;
    std::string peer_desc_;

    libusb_context* usb_ctx_ = nullptr;
    libusb_device_handle* usb_handle_ = nullptr;
    uint8_t ep_out_ = 0;
    uint8_t ep_in_ = 0;
    bool usb_claimed_ = false;

    int sock_ = -1;
    std::vector<uint8_t> tcp_rx_buf_;

    // Guards sendPacket so callbacks on other threads (e.g. rumble) cannot
    // interleave with frame sends.
    std::mutex send_mutex_;
};
