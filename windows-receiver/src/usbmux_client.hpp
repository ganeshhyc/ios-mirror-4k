#pragma once

#include <winsock2.h>

#include <cstdint>
#include <string>
#include <vector>

namespace mirror {

struct UsbDeviceInfo {
    uint32_t device_id = 0;
    std::string serial;
    std::string connection_type;
};

class UsbmuxClient {
public:
    // Lists connected iOS devices from local Apple Mobile Device Service (127.0.0.1:27015).
    static bool ListDevices(std::vector<UsbDeviceInfo>& out_devices, std::string& out_error);

    // Opens a TCP tunnel over USB to `device_port` on `device_id`.
    // Returns INVALID_SOCKET on failure and populates `out_error`.
    static SOCKET ConnectDevicePort(uint32_t device_id, uint16_t device_port, std::string& out_error);
};

}  // namespace mirror
