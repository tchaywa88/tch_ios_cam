#pragma once

#include <cstdint>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>

namespace tch {

struct UsbIosDevice {
    uint32_t device_id = 0;
    std::string serial;
    std::string connection_type;
};

class UsbmuxClient {
public:
    static bool isServiceAvailable();
    static std::vector<UsbIosDevice> listUsbDevices();
    // Connects directly to the iPhone's listening TCP port over USB cable.
    // Returns INVALID_SOCKET on failure. Caller owns the returned SOCKET.
    static SOCKET connectToDevicePort(uint32_t deviceId, uint16_t portHostOrder);
};

} // namespace tch
