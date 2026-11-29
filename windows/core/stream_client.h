#pragma once

#include "../../shared/protocol.h"
#include "video_decoder.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace tch {

enum class ConnectionMode {
    None,
    Usb,
    Wifi,
};

struct StreamStats {
    bool connected = false;
    ConnectionMode mode = ConnectionMode::None;
    std::string endpoint_label;
    std::string device_name;
    int width = 0;
    int height = 0;
    int stream_fps = 0;
    double measured_fps = 0.0;
    double mbps = 0.0;
    double rtt_ms = 0.0;
    int battery_pct = 100;
    int thermal_state = 0;
    uint8_t lens_mask = 0x09;
    bool hw_decode = false;
};

class StreamClient {
public:
    explicit StreamClient(VideoDecoder& decoder);
    ~StreamClient();

    bool connectUsb(uint32_t deviceId, const std::string& label);
    bool connectWifi(const std::string& ip, uint16_t port);
    void disconnect();

    void sendSetConfig(const CmdSetConfigPayload& cfg);
    void sendControl(const CmdControlPayload& ctrl);

    StreamStats getStats() const;

private:
    bool startWithSocket(SOCKET sock, ConnectionMode mode, const std::string& label);
    void rxLoop();
    bool sendPacket(PacketType type, const void* payload, uint32_t payloadSize);

    VideoDecoder& decoder_;
    std::atomic<bool> running_{false};
    std::thread rxThread_;
    SOCKET sock_ = INVALID_SOCKET;
    std::mutex sendMu_;
    uint32_t seq_ = 0;

    mutable std::mutex statsMu_;
    StreamStats stats_;
};

} // namespace tch
