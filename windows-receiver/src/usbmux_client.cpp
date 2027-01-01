#include "usbmux_client.hpp"

#include "protocol.hpp"

#include <ws2tcpip.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace mirror {
namespace {

constexpr uint32_t kUsbmuxPlistVersion = 1;
constexpr uint32_t kUsbmuxPlistMessageType = 8;

#pragma pack(push, 1)
struct UsbmuxHeader {
    uint32_t length;
    uint32_t version;
    uint32_t message_type;
    uint32_t tag;
};
#pragma pack(pop)

SOCKET ConnectUsbmuxDaemon(std::string& out_error) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        out_error = "Failed to create socket for usbmuxd";
        return INVALID_SOCKET;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kUsbmuxPort);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    DWORD timeout_ms = 2500;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));

    if (connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        out_error = "usbmuxd not reachable on 127.0.0.1:27015 (install Apple Devices or iTunes)";
        return INVALID_SOCKET;
    }
    return s;
}

bool SendPlist(SOCKET s, uint32_t tag, const std::string& xml) {
    UsbmuxHeader hdr{};
    hdr.length = static_cast<uint32_t>(sizeof(hdr) + xml.size());
    hdr.version = kUsbmuxPlistVersion;
    hdr.message_type = kUsbmuxPlistMessageType;
    hdr.tag = tag;
    return SendAll(s, &hdr, sizeof(hdr)) && SendAll(s, xml.data(), xml.size());
}

bool RecvPlist(SOCKET s, std::string& out_xml) {
    UsbmuxHeader hdr{};
    if (!RecvAll(s, &hdr, sizeof(hdr))) {
        return false;
    }
    if (hdr.length < sizeof(hdr) || hdr.length > 4u * 1024u * 1024u) {
        return false;
    }
    const size_t body_len = hdr.length - sizeof(hdr);
    out_xml.resize(body_len);
    if (body_len > 0 && !RecvAll(s, out_xml.data(), body_len)) {
        return false;
    }
    return true;
}

// Extracts <key>name</key>\s*<tag>value</tag> inside `block`.
std::string ExtractPlistValue(const std::string& block, const std::string& key, const std::string& tag) {
    const std::string key_token = "<key>" + key + "</key>";
    size_t pos = block.find(key_token);
    if (pos == std::string::npos) {
        return {};
    }
    const std::string open_tag = "<" + tag + ">";
    const std::string close_tag = "</" + tag + ">";
    size_t start = block.find(open_tag, pos + key_token.size());
    if (start == std::string::npos) {
        return {};
    }
    start += open_tag.size();
    size_t end = block.find(close_tag, start);
    if (end == std::string::npos) {
        return {};
    }
    return block.substr(start, end - start);
}

std::string MakeListDevicesPlist() {
    return
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict>"
        "<key>MessageType</key><string>ListDevices</string>"
        "<key>ClientVersionString</key><string>ios-mirror-4k</string>"
        "<key>ProgName</key><string>ios_mirror_receiver</string>"
        "</dict></plist>\n";
}

std::string MakeConnectPlist(uint32_t device_id, uint16_t device_port) {
    // usbmuxd expects PortNumber in network byte order (big-endian) stored as integer.
    const uint16_t net_port = htons(device_port);
    return
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict>"
        "<key>MessageType</key><string>Connect</string>"
        "<key>ClientVersionString</key><string>ios-mirror-4k</string>"
        "<key>ProgName</key><string>ios_mirror_receiver</string>"
        "<key>DeviceID</key><integer>" + std::to_string(device_id) + "</integer>"
        "<key>PortNumber</key><integer>" + std::to_string(net_port) + "</integer>"
        "</dict></plist>\n";
}

}  // namespace

bool UsbmuxClient::ListDevices(std::vector<UsbDeviceInfo>& out_devices, std::string& out_error) {
    out_devices.clear();
    SOCKET s = ConnectUsbmuxDaemon(out_error);
    if (s == INVALID_SOCKET) {
        return false;
    }

    std::string reply;
    const bool ok = SendPlist(s, 1, MakeListDevicesPlist()) && RecvPlist(s, reply);
    closesocket(s);
    if (!ok) {
        out_error = "Failed communicating with usbmuxd";
        return false;
    }

    // Parse each Properties dict inside DeviceList array.
    size_t search = 0;
    while (true) {
        size_t id_pos = reply.find("<key>DeviceID</key>", search);
        if (id_pos == std::string::npos) {
            break;
        }
        size_t end_dict = reply.find("</dict>", id_pos);
        if (end_dict == std::string::npos) {
            break;
        }
        const std::string chunk = reply.substr(id_pos, end_dict - id_pos);
        UsbDeviceInfo info{};
        std::string id_str = ExtractPlistValue(chunk, "DeviceID", "integer");
        if (!id_str.empty()) {
            info.device_id = static_cast<uint32_t>(std::strtoul(id_str.c_str(), nullptr, 10));
        }
        info.serial = ExtractPlistValue(chunk, "SerialNumber", "string");
        info.connection_type = ExtractPlistValue(chunk, "ConnectionType", "string");
        if (info.device_id != 0 && (info.connection_type.empty() || info.connection_type == "USB")) {
            out_devices.push_back(info);
        }
        search = end_dict + 7;
    }
    return true;
}

SOCKET UsbmuxClient::ConnectDevicePort(uint32_t device_id, uint16_t device_port, std::string& out_error) {
    SOCKET s = ConnectUsbmuxDaemon(out_error);
    if (s == INVALID_SOCKET) {
        return INVALID_SOCKET;
    }

    std::string reply;
    if (!SendPlist(s, 2, MakeConnectPlist(device_id, device_port)) || !RecvPlist(s, reply)) {
        closesocket(s);
        out_error = "usbmuxd Connect handshake failed";
        return INVALID_SOCKET;
    }

    const std::string num_str = ExtractPlistValue(reply, "Number", "integer");
    const int result = num_str.empty() ? -1 : std::atoi(num_str.c_str());
    if (result != 0) {
        closesocket(s);
        out_error = "usbmuxd Connect refused (code " + std::to_string(result) +
                    "; is the iOS Broadcast Extension running on port " +
                    std::to_string(device_port) + "?)";
        return INVALID_SOCKET;
    }

    // Clear short handshake timeouts for long-running stream socket.
    DWORD zero = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&zero), sizeof(zero));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&zero), sizeof(zero));
    SetLowLatencySocket(s);
    return s;
}

}  // namespace mirror
