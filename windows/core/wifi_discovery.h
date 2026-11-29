#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace tch {

struct WifiIosDevice {
    std::string name;
    std::string ip;
    uint16_t port = 51234;
    uint64_t last_seen_ms = 0;
};

class WifiDiscovery {
public:
    WifiDiscovery() = default;
    ~WifiDiscovery();

    void start();
    void stop();
    void sendQueryNow();
    std::vector<WifiIosDevice> getDevices();

private:
    void runLoop();
    void parseMdnsPacket(const uint8_t* data, size_t len, const std::string& senderIp);

    std::atomic<bool> running_{false};
    std::thread worker_;
    std::mutex mu_;
    std::vector<WifiIosDevice> devices_;
};

} // namespace tch
