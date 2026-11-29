#include "usbmux_client.h"

#include <ws2tcpip.h>
#include <cstring>
#include <sstream>

namespace tch {

namespace {

constexpr uint16_t USBMUXD_PORT = 27015;
constexpr uint32_t USBMUXD_PROTO_PLIST = 1;
constexpr uint32_t USBMUXD_MSG_PLIST = 8;

#pragma pack(push, 1)
struct UsbmuxHeader {
    uint32_t length;
    uint32_t version;
    uint32_t message;
    uint32_t tag;
};
#pragma pack(pop)

SOCKET connectLoopbackMux() {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

    DWORD timeoutMs = 1500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(USBMUXD_PORT);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

bool sendAll(SOCKET s, const char* data, int len) {
    int sent = 0;
    while (sent < len) {
        int n = send(s, data + sent, len - sent, 0);
        if (n <= 0) return false;
        sent += n;
    }
    return true;
}

bool recvAll(SOCKET s, char* data, int len) {
    int recvd = 0;
    while (recvd < len) {
        int n = recv(s, data + recvd, len - recvd, 0);
        if (n <= 0) return false;
        recvd += n;
    }
    return true;
}

bool sendPlist(SOCKET s, uint32_t tag, const std::string& xml) {
    UsbmuxHeader hdr{};
    hdr.length = static_cast<uint32_t>(sizeof(UsbmuxHeader) + xml.size());
    hdr.version = USBMUXD_PROTO_PLIST;
    hdr.message = USBMUXD_MSG_PLIST;
    hdr.tag = tag;

    if (!sendAll(s, reinterpret_cast<const char*>(&hdr), sizeof(hdr))) return false;
    return sendAll(s, xml.data(), static_cast<int>(xml.size()));
}

bool recvPlist(SOCKET s, std::string& outXml) {
    UsbmuxHeader hdr{};
    if (!recvAll(s, reinterpret_cast<char*>(&hdr), sizeof(hdr))) return false;
    if (hdr.length < sizeof(UsbmuxHeader) || hdr.length > 1024 * 1024) return false;

    size_t bodyLen = hdr.length - sizeof(UsbmuxHeader);
    outXml.resize(bodyLen);
    if (bodyLen > 0 && !recvAll(s, outXml.data(), static_cast<int>(bodyLen))) return false;
    return true;
}

std::string extractTagValue(const std::string& xml, const std::string& key, const std::string& valTag, size_t startPos = 0, size_t endPos = std::string::npos) {
    std::string keyNeedle = "<key>" + key + "</key>";
    size_t kPos = xml.find(keyNeedle, startPos);
    if (kPos == std::string::npos || kPos >= endPos) return {};

    std::string openTag = "<" + valTag + ">";
    std::string closeTag = "</" + valTag + ">";
    size_t vStart = xml.find(openTag, kPos + keyNeedle.size());
    if (vStart == std::string::npos || vStart >= endPos) return {};
    vStart += openTag.size();
    size_t vEnd = xml.find(closeTag, vStart);
    if (vEnd == std::string::npos || vEnd > endPos) return {};
    return xml.substr(vStart, vEnd - vStart);
}

} // namespace

bool UsbmuxClient::isServiceAvailable() {
    SOCKET s = connectLoopbackMux();
    if (s == INVALID_SOCKET) return false;
    closesocket(s);
    return true;
}

std::vector<UsbIosDevice> UsbmuxClient::listUsbDevices() {
    std::vector<UsbIosDevice> devices;
    SOCKET s = connectLoopbackMux();
    if (s == INVALID_SOCKET) return devices;

    const std::string req =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict>"
        "<key>MessageType</key><string>ListDevices</string>"
        "<key>ClientVersionString</key><string>tch_ios_cam</string>"
        "<key>ProgName</key><string>tch_ios_cam</string>"
        "</dict></plist>";

    std::string resp;
    if (sendPlist(s, 1, req) && recvPlist(s, resp)) {
        size_t pos = 0;
        while (true) {
            size_t devKey = resp.find("<key>DeviceID</key>", pos);
            if (devKey == std::string::npos) break;

            // Bound this entry until next DeviceID or end
            size_t nextDev = resp.find("<key>DeviceID</key>", devKey + 19);
            size_t blockEnd = (nextDev == std::string::npos) ? resp.size() : nextDev;

            std::string idStr = extractTagValue(resp, "DeviceID", "integer", devKey, blockEnd);
            std::string connType = extractTagValue(resp, "ConnectionType", "string", devKey, blockEnd);
            std::string serial = extractTagValue(resp, "SerialNumber", "string", devKey, blockEnd);

            if (!idStr.empty() && (connType.empty() || connType == "USB")) {
                UsbIosDevice d;
                d.device_id = static_cast<uint32_t>(std::stoul(idStr));
                d.connection_type = connType.empty() ? "USB" : connType;
                d.serial = serial;
                devices.push_back(std::move(d));
            }
            pos = blockEnd;
        }
    }

    closesocket(s);
    return devices;
}

SOCKET UsbmuxClient::connectToDevicePort(uint32_t deviceId, uint16_t portHostOrder) {
    SOCKET s = connectLoopbackMux();
    if (s == INVALID_SOCKET) return INVALID_SOCKET;

    uint16_t portNetOrder = htons(portHostOrder);
    std::ostringstream oss;
    oss << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        << "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        << "<plist version=\"1.0\"><dict>"
        << "<key>MessageType</key><string>Connect</string>"
        << "<key>ClientVersionString</key><string>tch_ios_cam</string>"
        << "<key>ProgName</key><string>tch_ios_cam</string>"
        << "<key>DeviceID</key><integer>" << deviceId << "</integer>"
        << "<key>PortNumber</key><integer>" << portNetOrder << "</integer>"
        << "</dict></plist>";

    std::string resp;
    if (!sendPlist(s, 2, oss.str()) || !recvPlist(s, resp)) {
        closesocket(s);
        return INVALID_SOCKET;
    }

    std::string msgType = extractTagValue(resp, "MessageType", "string");
    std::string errNum = extractTagValue(resp, "Number", "integer");
    if (msgType == "Result" && errNum == "0") {
        // Clear short connect timeouts so streaming uses non-blocking/stream timeouts
        DWORD noTimeout = 0;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&noTimeout), sizeof(noTimeout));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&noTimeout), sizeof(noTimeout));
        return s;
    }

    closesocket(s);
    return INVALID_SOCKET;
}

} // namespace tch
