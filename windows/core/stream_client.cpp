#include "stream_client.h"
#include "usbmux_client.h"

#include <ws2tcpip.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <vector>

namespace tch {

namespace {

uint64_t steadyUs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool recvExact(SOCKET s, uint8_t* dst, size_t len, const std::atomic<bool>& running) {
    size_t got = 0;
    while (got < len && running.load(std::memory_order_relaxed)) {
        int n = recv(s, reinterpret_cast<char*>(dst + got), static_cast<int>(len - got), 0);
        if (n > 0) {
            got += static_cast<size_t>(n);
            continue;
        }
        if (n == 0) return false;
        int err = WSAGetLastError();
        if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK) {
            continue;
        }
        return false;
    }
    return got == len;
}

} // namespace

StreamClient::StreamClient(VideoDecoder& decoder)
    : decoder_(decoder) {}

StreamClient::~StreamClient() {
    disconnect();
}

bool StreamClient::connectUsb(uint32_t deviceId, const std::string& label) {
    disconnect();
    SOCKET s = UsbmuxClient::connectToDevicePort(deviceId, DEFAULT_PORT);
    if (s == INVALID_SOCKET) return false;
    return startWithSocket(s, ConnectionMode::Usb, label.empty() ? "USB iPhone" : label);
}

bool StreamClient::connectWifi(const std::string& ip, uint16_t port) {
    disconnect();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;

    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    DWORD connTimeout = 2500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&connTimeout), sizeof(connTimeout));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&connTimeout), sizeof(connTimeout));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
        closesocket(s);
        return false;
    }

    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return false;
    }

    return startWithSocket(s, ConnectionMode::Wifi, ip + ":" + std::to_string(port));
}

bool StreamClient::startWithSocket(SOCKET sock, ConnectionMode mode, const std::string& label) {
    int nodelay = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    int rcvBuf = 2 * 1024 * 1024;
    setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));

    DWORD rcvTimeoutMs = 500;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcvTimeoutMs), sizeof(rcvTimeoutMs));

    sock_ = sock;
    running_.store(true, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(statsMu_);
        stats_ = StreamStats{};
        stats_.connected = true;
        stats_.mode = mode;
        stats_.endpoint_label = label;
    }

    rxThread_ = std::thread(&StreamClient::rxLoop, this);
    return true;
}

void StreamClient::disconnect() {
    running_.store(false, std::memory_order_release);
    if (sock_ != INVALID_SOCKET) {
        shutdown(sock_, SD_BOTH);
        closesocket(sock_);
        sock_ = INVALID_SOCKET;
    }
    if (rxThread_.joinable()) {
        rxThread_.join();
    }
    decoder_.reset();

    std::lock_guard<std::mutex> lock(statsMu_);
    stats_.connected = false;
    stats_.mode = ConnectionMode::None;
    stats_.measured_fps = 0.0;
    stats_.mbps = 0.0;
}

bool StreamClient::sendPacket(PacketType type, const void* payload, uint32_t payloadSize) {
    std::lock_guard<std::mutex> lock(sendMu_);
    if (sock_ == INVALID_SOCKET || !running_.load(std::memory_order_relaxed)) return false;

    PacketHeader hdr{};
    initHeader(hdr, type, payloadSize, ++seq_);

    std::vector<uint8_t> pkt(sizeof(PacketHeader) + payloadSize);
    std::memcpy(pkt.data(), &hdr, sizeof(PacketHeader));
    if (payload && payloadSize > 0) {
        std::memcpy(pkt.data() + sizeof(PacketHeader), payload, payloadSize);
    }

    int sent = 0;
    int total = static_cast<int>(pkt.size());
    while (sent < total) {
        int n = send(sock_, reinterpret_cast<const char*>(pkt.data() + sent), total - sent, 0);
        if (n <= 0) return false;
        sent += n;
    }
    return true;
}

void StreamClient::sendSetConfig(const CmdSetConfigPayload& cfg) {
    sendPacket(PacketType::CmdSetConfig, &cfg, sizeof(cfg));
}

void StreamClient::sendControl(const CmdControlPayload& ctrl) {
    sendPacket(PacketType::CmdControl, &ctrl, sizeof(ctrl));
}

StreamStats StreamClient::getStats() const {
    std::lock_guard<std::mutex> lock(statsMu_);
    return stats_;
}

void StreamClient::rxLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    std::vector<uint8_t> payload;
    uint64_t lastPingUs = 0;
    uint64_t statWindowStartUs = steadyUs();
    uint64_t windowBytes = 0;
    uint32_t windowFrames = 0;

    while (running_.load(std::memory_order_relaxed)) {
        uint64_t nowUs = steadyUs();
        if (nowUs - lastPingUs >= 1000000) {
            PingPongPayload ping{nowUs};
            sendPacket(PacketType::Ping, &ping, sizeof(ping));
            lastPingUs = nowUs;
        }

        PacketHeader hdr{};
        if (!recvExact(sock_, reinterpret_cast<uint8_t*>(&hdr), sizeof(PacketHeader), running_)) {
            break;
        }
        if (!isValidHeader(hdr)) {
            break;
        }

        payload.resize(hdr.payload_size);
        if (hdr.payload_size > 0 && !recvExact(sock_, payload.data(), hdr.payload_size, running_)) {
            break;
        }

        windowBytes += sizeof(PacketHeader) + hdr.payload_size;
        auto type = static_cast<PacketType>(hdr.type);

        switch (type) {
        case PacketType::VideoConfig: {
            if (payload.size() >= sizeof(VideoConfigPayload)) {
                VideoConfigPayload cfg{};
                std::memcpy(&cfg, payload.data(), sizeof(cfg));
                auto codec = static_cast<VideoCodec>(cfg.codec);
                decoder_.configure(codec, cfg.width, cfg.height, cfg.fps);

                std::lock_guard<std::mutex> lock(statsMu_);
                stats_.width = cfg.width;
                stats_.height = cfg.height;
                stats_.stream_fps = cfg.fps;
                stats_.hw_decode = decoder_.isHardwareAccelerated();
            }
            break;
        }
        case PacketType::VideoFrame: {
            if (payload.size() > sizeof(VideoFramePrefix)) {
                VideoFramePrefix prefix{};
                std::memcpy(&prefix, payload.data(), sizeof(prefix));
                bool isKey = (hdr.flags & 1) != 0;
                decoder_.decodeFrame(
                    payload.data() + sizeof(VideoFramePrefix),
                    payload.size() - sizeof(VideoFramePrefix),
                    prefix.pts_us,
                    isKey
                );
                windowFrames++;
            }
            break;
        }
        case PacketType::DeviceInfo: {
            if (payload.size() >= sizeof(DeviceInfoPayload)) {
                DeviceInfoPayload info{};
                std::memcpy(&info, payload.data(), sizeof(info));
                size_t len = (std::min)(static_cast<size_t>(info.name_len), sizeof(info.name));
                std::lock_guard<std::mutex> lock(statsMu_);
                stats_.lens_mask = info.lens_mask;
                stats_.battery_pct = info.battery_pct;
                stats_.thermal_state = info.thermal_state;
                stats_.device_name = std::string(info.name, len);
            }
            break;
        }
        case PacketType::Pong: {
            if (payload.size() >= sizeof(PingPongPayload)) {
                PingPongPayload pong{};
                std::memcpy(&pong, payload.data(), sizeof(pong));
                uint64_t rttUs = steadyUs() - pong.timestamp_us;
                std::lock_guard<std::mutex> lock(statsMu_);
                stats_.rtt_ms = static_cast<double>(rttUs) / 1000.0;
            }
            break;
        }
        default:
            break;
        }

        uint64_t elapsedUs = steadyUs() - statWindowStartUs;
        if (elapsedUs >= 1000000) {
            double sec = static_cast<double>(elapsedUs) / 1000000.0;
            double fps = static_cast<double>(windowFrames) / sec;
            double mbps = (static_cast<double>(windowBytes) * 8.0) / (sec * 1000000.0);
            {
                std::lock_guard<std::mutex> lock(statsMu_);
                stats_.measured_fps = fps;
                stats_.mbps = mbps;
                stats_.hw_decode = decoder_.isHardwareAccelerated();
            }
            statWindowStartUs = steadyUs();
            windowBytes = 0;
            windowFrames = 0;
        }
    }

    std::lock_guard<std::mutex> lock(statsMu_);
    stats_.connected = false;
}

} // namespace tch
