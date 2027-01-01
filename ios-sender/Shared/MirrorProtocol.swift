import Foundation

enum MirrorProtocol {
    static let magic: UInt16 = 0x4D34 // LE bytes: '4', 'M'
    static let version: UInt8 = 1
    static let defaultPort: UInt16 = 9000
    static let appGroupID = "group.com.iosmirror.shared"

    enum PacketType: UInt8 {
        case hello = 0x01
        case video = 0x02
        case audio = 0x03
        case ping = 0x04
        case pong = 0x05
        case requestKeyframe = 0x06
        case goodbye = 0x07
    }

    enum VideoFlags {
        static let keyframe: UInt32 = 0x01
        static let configOnly: UInt32 = 0x02
        static let rotationShift: UInt32 = 2
        // 0 = 0°, 1 = 90° CW, 2 = 180°, 3 = 270° CW
        static func rotation(_ code: UInt32) -> UInt32 {
            (code & 0x03) << rotationShift
        }
    }

    enum AudioFlags {
        static let appAudio: UInt32 = 0x01
        static let micAudio: UInt32 = 0x02
    }

    enum VideoCodec: UInt8 {
        case h264 = 1
        case hevc = 2
    }

    enum AudioFormat: UInt8 {
        case none = 0
        case pcm16LE = 1
    }

    static func nowNanoseconds() -> UInt64 {
        DispatchTime.now().uptimeNanoseconds
    }

    static func makeHeader(type: PacketType, flags: UInt32, payloadSize: UInt64) -> Data {
        var data = Data(capacity: 16)
        appendLE(magic, to: &data)
        data.append(version)
        data.append(type.rawValue)
        appendLE(flags, to: &data)
        appendLE(payloadSize, to: &data)
        return data
    }

    static func makeHelloPacket(
        codec: VideoCodec,
        audioFormat: AudioFormat,
        fps: UInt16,
        width: UInt32,
        height: UInt32,
        audioSampleRate: UInt32,
        audioChannels: UInt16
    ) -> Data {
        var payload = Data(capacity: 20)
        payload.append(codec.rawValue)
        payload.append(audioFormat.rawValue)
        appendLE(fps, to: &payload)
        appendLE(width, to: &payload)
        appendLE(height, to: &payload)
        appendLE(audioSampleRate, to: &payload)
        appendLE(audioChannels, to: &payload)
        appendLE(UInt16(0), to: &payload) // reserved

        var packet = makeHeader(type: .hello, flags: 0, payloadSize: UInt64(payload.count))
        packet.append(payload)
        return packet
    }

    static func makeTimedPacket(
        type: PacketType,
        flags: UInt32,
        timestampNs: UInt64,
        body: Data
    ) -> Data {
        let totalPayload = UInt64(MemoryLayout<UInt64>.size + body.count)
        var packet = Data(capacity: 16 + Int(totalPayload))
        packet.append(makeHeader(type: type, flags: flags, payloadSize: totalPayload))
        appendLE(timestampNs, to: &packet)
        packet.append(body)
        return packet
    }

    static func makeEmptyPacket(type: PacketType, flags: UInt32 = 0) -> Data {
        makeHeader(type: type, flags: flags, payloadSize: 0)
    }

    static func appendLE<T: FixedWidthInteger>(_ value: T, to data: inout Data) {
        var le = value.littleEndian
        withUnsafeBytes(of: &le) { data.append(contentsOf: $0) }
    }

    static func readLE<T: FixedWidthInteger>(_ data: Data, offset: Int) -> T? {
        let size = MemoryLayout<T>.size
        guard offset >= 0, offset + size <= data.count else { return nil }
        var val: T = 0
        withUnsafeMutableBytes(of: &val) { dst in
            data.copyBytes(to: dst.bindMemory(to: UInt8.self), from: offset..<(offset + size))
        }
        return T(littleEndian: val)
    }
}

struct MirrorSettings {
    var codec: MirrorProtocol.VideoCodec = .h264
    var maxHeight: Int = 2160     // 0 = native screen resolution
    var fps: Int = 60
    var bitrateMbps: Int = 40
    var useWifi: Bool = false
    var targetHost: String = ""
    var port: UInt16 = MirrorProtocol.defaultPort

    static func load() -> MirrorSettings {
        let d = UserDefaults(suiteName: MirrorProtocol.appGroupID)
        var s = MirrorSettings()
        if let rawCodec = d?.integer(forKey: "codec"), let c = MirrorProtocol.VideoCodec(rawValue: UInt8(rawCodec)) {
            s.codec = c
        }
        if let h = d?.object(forKey: "maxHeight") as? Int { s.maxHeight = h }
        if let fps = d?.object(forKey: "fps") as? Int, fps > 0 { s.fps = fps }
        if let br = d?.object(forKey: "bitrateMbps") as? Int, br > 0 { s.bitrateMbps = br }
        if let wifi = d?.object(forKey: "useWifi") as? Bool { s.useWifi = wifi }
        if let host = d?.string(forKey: "targetHost") { s.targetHost = host }
        if let p = d?.object(forKey: "port") as? Int, p > 0 && p <= 65535 { s.port = UInt16(p) }
        return s
    }

    func save() {
        let d = UserDefaults(suiteName: MirrorProtocol.appGroupID)
        d?.set(Int(codec.rawValue), forKey: "codec")
        d?.set(maxHeight, forKey: "maxHeight")
        d?.set(fps, forKey: "fps")
        d?.set(bitrateMbps, forKey: "bitrateMbps")
        d?.set(useWifi, forKey: "useWifi")
        d?.set(targetHost, forKey: "targetHost")
        d?.set(Int(port), forKey: "port")
    }
}
