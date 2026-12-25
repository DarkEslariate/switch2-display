#pragma once

#include "protocol.h"
#include <winsock2.h>
#include <windows.h>
#include <winusb.h>
#include <stdint.h>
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

    HANDLE usb_dev_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE winusb_ = nullptr;
    UCHAR pipe_out_ = 0;
    UCHAR pipe_in_ = 0;

    OVERLAPPED ctrl_ov_ = {};
    bool ctrl_pending_ = false;
    uint8_t ctrl_buf_[128] = {};

    bool wsa_init_ = false;
    SOCKET sock_ = INVALID_SOCKET;
    std::vector<uint8_t> tcp_rx_buf_;

    // Guards sendPacket so callbacks on other threads (e.g. the ViGEm rumble
    // notification thread) cannot interleave with frame sends.
    std::mutex send_mutex_;
};
