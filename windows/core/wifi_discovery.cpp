#include "wifi_discovery.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace tch {

namespace {

constexpr char MDNS_GROUP[] = "224.0.0.251";
constexpr uint16_t MDNS_PORT = 5353;

uint64_t nowMs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

bool readDnsName(const uint8_t* pkt, size_t len, size_t& offset, std::string& outName, int depth = 0) {
    if (depth > 8 || offset >= len) return false;
    outName.clear();
    size_t cur = offset;
    bool jumped = false;
    size_t jumpEnd = 0;

    while (cur < len) {
        uint8_t labelLen = pkt[cur];
        if (labelLen == 0) {
            cur++;
            if (!jumped) offset = cur;
            return true;
        }
        if ((labelLen & 0xC0) == 0xC0) {
            if (cur + 1 >= len) return false;
            uint16_t ptr = ((labelLen & 0x3F) << 8) | pkt[cur + 1];
            if (!jumped) {
                jumpEnd = cur + 2;
                offset = jumpEnd;
                jumped = true;
            }
            cur = ptr;
            depth++;
            if (depth > 16 || cur >= len) return false;
            continue;
        }
        cur++;
        if (cur + labelLen > len) return false;
        if (!outName.empty()) outName.push_back('.');
        outName.append(reinterpret_cast<const char*>(pkt + cur), labelLen);
        cur += labelLen;
    }
    return false;
}

std::vector<uint8_t> buildPtrQuery(const char* serviceName) {
    std::vector<uint8_t> pkt(12, 0);
    // QDCOUNT = 1
    pkt[5] = 1;
    // Encode "_tchioscam._tcp.local"
    const char* p = serviceName;
    while (*p) {
        const char* dot = strchr(p, '.');
        size_t l = dot ? static_cast<size_t>(dot - p) : strlen(p);
        pkt.push_back(static_cast<uint8_t>(l));
        pkt.insert(pkt.end(), p, p + l);
        if (!dot) break;
        p = dot + 1;
    }
    pkt.push_back(0);
    // QTYPE = PTR (12), QCLASS = IN (1)
    pkt.push_back(0x00); pkt.push_back(0x0C);
    pkt.push_back(0x00); pkt.push_back(0x01);
    return pkt;
}

} // namespace

WifiDiscovery::~WifiDiscovery() {
    stop();
}

void WifiDiscovery::start() {
    if (running_.exchange(true)) return;
    worker_ = std::thread(&WifiDiscovery::runLoop, this);
}

void WifiDiscovery::stop() {
    if (!running_.exchange(false)) return;
    if (worker_.joinable()) worker_.join();
}

void WifiDiscovery::sendQueryNow() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return;

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(MDNS_PORT);
    inet_pton(AF_INET, MDNS_GROUP, &dst.sin_addr);

    auto q = buildPtrQuery("_tchioscam._tcp.local");
    sendto(s, reinterpret_cast<const char*>(q.data()), static_cast<int>(q.size()), 0,
           reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
    closesocket(s);
}

std::vector<WifiIosDevice> WifiDiscovery::getDevices() {
    std::lock_guard<std::mutex> lock(mu_);
    uint64_t t = nowMs();
    // Prune stale devices > 15s old
    devices_.erase(
        std::remove_if(devices_.begin(), devices_.end(), [t](const WifiIosDevice& d) {
            return (t - d.last_seen_ms) > 15000;
        }),
        devices_.end());
    return devices_;
}

void WifiDiscovery::runLoop() {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return;

    int reuse = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    DWORD timeoutMs = 500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(MDNS_PORT);
    local.sin_addr.s_addr = INADDR_ANY;
    if (bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
        // Fallback: ephemeral port to still receive unicast responses to our queries
        local.sin_port = 0;
        bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local));
    }

    ip_mreq mreq{};
    inet_pton(AF_INET, MDNS_GROUP, &mreq.imr_multiaddr);
    mreq.imr_interface.s_addr = INADDR_ANY;
    setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mreq), sizeof(mreq));

    auto query = buildPtrQuery("_tchioscam._tcp.local");
    sockaddr_in mcast{};
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(MDNS_PORT);
    inet_pton(AF_INET, MDNS_GROUP, &mcast.sin_addr);

    uint64_t lastQuery = 0;
    std::vector<uint8_t> buf(4096);

    while (running_) {
        uint64_t t = nowMs();
        if (t - lastQuery > 2500) {
            sendto(s, reinterpret_cast<const char*>(query.data()), static_cast<int>(query.size()), 0,
                   reinterpret_cast<sockaddr*>(&mcast), sizeof(mcast));
            lastQuery = t;
        }

        sockaddr_in from{};
        int fromLen = sizeof(from);
        int n = recvfrom(s, reinterpret_cast<char*>(buf.data()), static_cast<int>(buf.size()), 0,
                         reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n > 12) {
            char ipBuf[INET_ADDRSTRLEN]{};
            inet_ntop(AF_INET, &from.sin_addr, ipBuf, sizeof(ipBuf));
            parseMdnsPacket(buf.data(), static_cast<size_t>(n), ipBuf);
        }
    }

    closesocket(s);
}

void WifiDiscovery::parseMdnsPacket(const uint8_t* data, size_t len, const std::string& senderIp) {
    if (len < 12) return;
    uint16_t flags = (data[2] << 8) | data[3];
    if ((flags & 0x8000) == 0) return; // only responses

    uint16_t qdCount = (data[4] << 8) | data[5];
    uint16_t anCount = (data[6] << 8) | data[7];
    uint16_t nsCount = (data[8] << 8) | data[9];
    uint16_t arCount = (data[10] << 8) | data[11];

    size_t offset = 12;
    std::string tmp;
    for (uint16_t i = 0; i < qdCount; ++i) {
        if (!readDnsName(data, len, offset, tmp) || offset + 4 > len) return;
        offset += 4;
    }

    bool matchedService = false;
    std::string instanceName;
    uint16_t srvPort = 51234;
    std::string resolvedIp;

    uint32_t totalRecords = static_cast<uint32_t>(anCount) + nsCount + arCount;
    for (uint32_t i = 0; i < totalRecords; ++i) {
        std::string rrName;
        if (!readDnsName(data, len, offset, rrName) || offset + 10 > len) break;
        uint16_t rrType = (data[offset] << 8) | data[offset + 1];
        uint16_t rdLen = (data[offset + 8] << 8) | data[offset + 9];
        offset += 10;
        if (offset + rdLen > len) break;

        size_t rdStart = offset;
        if (rrType == 12 && rrName.find("_tchioscam._tcp") != std::string::npos) { // PTR
            size_t r = rdStart;
            std::string target;
            if (readDnsName(data, len, r, target)) {
                matchedService = true;
                auto dot = target.find("._tchioscam._tcp");
                instanceName = (dot != std::string::npos) ? target.substr(0, dot) : target;
            }
        } else if (rrType == 33 && rrName.find("_tchioscam._tcp") != std::string::npos) { // SRV
            if (rdLen >= 6) {
                matchedService = true;
                srvPort = (data[rdStart + 4] << 8) | data[rdStart + 5];
                if (instanceName.empty()) {
                    auto dot = rrName.find("._tchioscam._tcp");
                    instanceName = (dot != std::string::npos) ? rrName.substr(0, dot) : rrName;
                }
            }
        } else if (rrType == 1 && rdLen == 4) { // A record
            char ipBuf[INET_ADDRSTRLEN]{};
            inet_ntop(AF_INET, data + rdStart, ipBuf, sizeof(ipBuf));
            resolvedIp = ipBuf;
        }
        offset = rdStart + rdLen;
    }

    if (!matchedService) return;
    if (resolvedIp.empty()) resolvedIp = senderIp;
    if (resolvedIp.empty()) return;
    if (instanceName.empty()) instanceName = "iPhone";

    std::lock_guard<std::mutex> lock(mu_);
    uint64_t t = nowMs();
    for (auto& d : devices_) {
        if (d.ip == resolvedIp) {
            d.name = instanceName;
            d.port = srvPort;
            d.last_seen_ms = t;
            return;
        }
    }
    devices_.push_back({instanceName, resolvedIp, srvPort, t});
}

} // namespace tch
