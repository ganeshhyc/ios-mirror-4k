#pragma once

#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <vector>

namespace mirror {

constexpr uint16_t kProtocolMagic = 0x4D34;  // LE bytes: '4', 'M'
constexpr uint8_t kProtocolVersion = 1;
constexpr uint16_t kDefaultPort = 9000;
constexpr uint16_t kUsbmuxPort = 27015;
constexpr uint64_t kMaxPayloadSize = 64ull * 1024ull * 1024ull;  // 64 MB safety cap

enum class PacketType : uint8_t {
    Hello = 0x01,
    Video = 0x02,
    Audio = 0x03,
    Ping = 0x04,
    Pong = 0x05,
    RequestKeyframe = 0x06,
    Goodbye = 0x07,
};

enum VideoFlags : uint32_t {
    kVideoFlagKeyframe = 0x01,
    kVideoFlagConfigOnly = 0x02,
    kVideoFlagRotationShift = 2,
    kVideoFlagRotationMask = 0x03u << kVideoFlagRotationShift,  // 0=0°, 1=90° CW, 2=180°, 3=270° CW
};

enum AudioFlags : uint32_t {
    kAudioFlagApp = 0x01,
    kAudioFlagMic = 0x02,
};

enum class VideoCodec : uint8_t {
    Unknown = 0,
    H264 = 1,
    Hevc = 2,
};

enum class AudioFormat : uint8_t {
    None = 0,
    Pcm16LE = 1,
};

#pragma pack(push, 1)
struct PacketHeader {
    uint16_t magic = kProtocolMagic;
    uint8_t version = kProtocolVersion;
    uint8_t type = 0;
    uint32_t flags = 0;
    uint64_t payload_size = 0;
};

struct HelloPayload {
    uint8_t codec = 0;
    uint8_t audio_format = 0;
    uint16_t fps = 60;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t audio_sample_rate = 0;
    uint16_t audio_channels = 0;
    uint16_t reserved = 0;
};
#pragma pack(pop)

static_assert(sizeof(PacketHeader) == 16, "PacketHeader must be 16 bytes");
static_assert(sizeof(HelloPayload) == 20, "HelloPayload must be 20 bytes");

inline uint64_t NowNs() {
    using clock = std::chrono::steady_clock;
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            clock::now().time_since_epoch())
            .count());
}

inline uint64_t NowSystemNs() {
    using clock = std::chrono::system_clock;
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            clock::now().time_since_epoch())
            .count());
}

inline void SetLowLatencySocket(SOCKET s, int buffer_bytes = 8 * 1024 * 1024) {
    int nodelay = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY,
               reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    setsockopt(s, SOL_SOCKET, SO_RCVBUF,
               reinterpret_cast<const char*>(&buffer_bytes), sizeof(buffer_bytes));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF,
               reinterpret_cast<const char*>(&buffer_bytes), sizeof(buffer_bytes));
}

inline bool SendAll(SOCKET s, const void* data, size_t size) {
    const auto* ptr = static_cast<const char*>(data);
    size_t sent = 0;
    while (sent < size) {
        const size_t remaining = size - sent;
        const int chunk = static_cast<int>(remaining > (1u << 20) ? (1u << 20) : remaining);
        int n = send(s, ptr + sent, chunk, 0);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

inline bool RecvAll(SOCKET s, void* data, size_t size) {
    auto* ptr = static_cast<char*>(data);
    size_t got = 0;
    while (got < size) {
        const size_t remaining = size - got;
        const int chunk = static_cast<int>(remaining > (1u << 20) ? (1u << 20) : remaining);
        int n = recv(s, ptr + got, chunk, 0);
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

inline bool SendPacket(SOCKET s, PacketType type, uint32_t flags,
                       const void* payload, uint64_t payload_size) {
    PacketHeader hdr{};
    hdr.magic = kProtocolMagic;
    hdr.version = kProtocolVersion;
    hdr.type = static_cast<uint8_t>(type);
    hdr.flags = flags;
    hdr.payload_size = payload_size;
    if (!SendAll(s, &hdr, sizeof(hdr))) {
        return false;
    }
    if (payload_size > 0 && payload != nullptr) {
        if (!SendAll(s, payload, static_cast<size_t>(payload_size))) {
            return false;
        }
    }
    return true;
}

inline bool SendTimedPacket(SOCKET s, PacketType type, uint32_t flags,
                            uint64_t timestamp_ns, const void* data, size_t size) {
    PacketHeader hdr{};
    hdr.magic = kProtocolMagic;
    hdr.version = kProtocolVersion;
    hdr.type = static_cast<uint8_t>(type);
    hdr.flags = flags;
    hdr.payload_size = sizeof(uint64_t) + static_cast<uint64_t>(size);
    if (!SendAll(s, &hdr, sizeof(hdr))) {
        return false;
    }
    if (!SendAll(s, &timestamp_ns, sizeof(timestamp_ns))) {
        return false;
    }
    if (size > 0 && data != nullptr) {
        if (!SendAll(s, data, size)) {
            return false;
        }
    }
    return true;
}

inline bool RecvPacket(SOCKET s, PacketHeader& hdr, std::vector<uint8_t>& payload) {
    if (!RecvAll(s, &hdr, sizeof(hdr))) {
        return false;
    }
    if (hdr.magic != kProtocolMagic || hdr.version != kProtocolVersion) {
        return false;
    }
    if (hdr.payload_size > kMaxPayloadSize) {
        return false;
    }
    payload.resize(static_cast<size_t>(hdr.payload_size));
    if (hdr.payload_size > 0) {
        if (!RecvAll(s, payload.data(), payload.size())) {
            return false;
        }
    }
    return true;
}

inline const char* CodecName(VideoCodec c) {
    switch (c) {
        case VideoCodec::H264: return "H.264";
        case VideoCodec::Hevc: return "HEVC";
        default: return "Unknown";
    }
}

struct WinsockGuard {
    bool ok = false;
    WinsockGuard() {
        WSADATA wsa{};
        ok = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    }
    ~WinsockGuard() {
        if (ok) {
            WSACleanup();
        }
    }
};

}  // namespace mirror
