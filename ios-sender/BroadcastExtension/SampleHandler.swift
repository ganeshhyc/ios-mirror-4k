import AudioToolbox
import CoreMedia
import Foundation
import ImageIO
import ReplayKit

final class SampleHandler: RPBroadcastSampleHandler {
    private var settings = MirrorSettings.load()
    private let transport = USBTransport()
    private let stateLock = NSLock()
    private var encoder: VideoEncoder?
    private var sentHello = false
    private var currentWidth: UInt32 = 0
    private var currentHeight: UInt32 = 0
    private var currentAudioRate: UInt32 = 0
    private var currentAudioChannels: UInt16 = 0

    override func broadcastStarted(withSetupInfo setupInfo: [String: NSObject]?) {
        settings = MirrorSettings.load()
        resetHelloState()

        encoder = VideoEncoder(
            codec: settings.codec,
            fps: settings.fps,
            bitrateMbps: settings.bitrateMbps
        ) { [weak self] annexB, isKeyframe, timestampNs, rotationCode in
            guard let self else { return }
            var flags: UInt32 = isKeyframe ? MirrorProtocol.VideoFlags.keyframe : 0
            flags |= MirrorProtocol.VideoFlags.rotation(rotationCode)
            let pkt = MirrorProtocol.makeTimedPacket(
                type: .video,
                flags: flags,
                timestampNs: timestampNs,
                body: annexB
            )
            _ = self.transport.sendRaw(pkt, isVideoFrame: true)
        }

        transport.onClientConnected = { [weak self] in
            self?.resetHelloState()
            self?.encoder?.requestKeyframe()
        }
        transport.onKeyframeRequested = { [weak self] in
            self?.encoder?.requestKeyframe()
        }

        if settings.useWifi && !settings.targetHost.isEmpty {
            transport.connectDirect(host: settings.targetHost, port: settings.port)
        } else {
            // Default wired USB mode: Windows usbmuxd connects to device localhost:9000.
            transport.startListening(port: settings.port)
        }
    }

    override func broadcastFinished() {
        _ = transport.sendRaw(MirrorProtocol.makeEmptyPacket(type: .goodbye))
        encoder?.stop()
        encoder = nil
        transport.stop()
    }

    override func processSampleBuffer(_ sampleBuffer: CMSampleBuffer, with type: RPSampleBufferType) {
        switch type {
        case .video:
            guard let pixelBuffer = CMSampleBufferGetImageBuffer(sampleBuffer) else { return }
            let w = UInt32(CVPixelBufferGetWidth(pixelBuffer))
            let h = UInt32(CVPixelBufferGetHeight(pixelBuffer))
            sendHelloIfNeeded(width: w, height: h)
            let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
            let rotCode = Self.rotationCode(from: sampleBuffer)
            encoder?.encode(
                pixelBuffer: pixelBuffer,
                presentationTime: pts,
                captureTimestampNs: MirrorProtocol.nowNanoseconds(),
                rotationCode: rotCode
            )

        case .audioApp:
            forwardPcmAudio(sampleBuffer: sampleBuffer, flags: MirrorProtocol.AudioFlags.appAudio)

        case .audioMic:
            break

        @unknown default:
            break
        }
    }

    private static func rotationCode(from sampleBuffer: CMSampleBuffer) -> UInt32 {
        guard let attachment = CMGetAttachment(
            sampleBuffer,
            key: RPVideoSampleOrientationKey as CFString,
            attachmentModeOut: nil
        ) as? NSNumber,
              let orientation = CGImagePropertyOrientation(rawValue: attachment.uint32Value) else {
            return 0
        }
        switch orientation {
        case .up, .upMirrored: return 0
        case .left, .leftMirrored: return 1     // 90° CW
        case .down, .downMirrored: return 2     // 180°
        case .right, .rightMirrored: return 3   // 270° CW
        @unknown default: return 0
        }
    }

    private func resetHelloState() {
        stateLock.lock()
        sentHello = false
        stateLock.unlock()
    }

    private func sendHelloIfNeeded(width: UInt32, height: UInt32) {
        stateLock.lock()
        let need = !sentHello || width != currentWidth || height != currentHeight
        if need {
            currentWidth = width
            currentHeight = height
        }
        let sampleRate = currentAudioRate > 0 ? currentAudioRate : 44_100
        let channels = currentAudioChannels > 0 ? currentAudioChannels : 2
        stateLock.unlock()

        guard need else { return }
        let hello = MirrorProtocol.makeHelloPacket(
            codec: settings.codec,
            audioFormat: .pcm16LE,
            fps: UInt16(settings.fps),
            width: width,
            height: height,
            audioSampleRate: sampleRate,
            audioChannels: channels
        )
        if transport.sendRaw(hello) {
            stateLock.lock()
            sentHello = true
            stateLock.unlock()
        }
    }

    private func forwardPcmAudio(sampleBuffer: CMSampleBuffer, flags: UInt32) {
        guard let formatDesc = CMSampleBufferGetFormatDescription(sampleBuffer),
              let asbdPtr = CMAudioFormatDescriptionGetStreamBasicDescription(formatDesc) else {
            return
        }
        let asbd = asbdPtr.pointee
        let rate = UInt32(max(asbd.mSampleRate, 0))
        let channels = UInt16(max(asbd.mChannelsPerFrame, 1))

        // Re-send HELLO if actual ReplayKit audio sample rate/channels differ from initial estimate.
        stateLock.lock()
        let audioChanged = (rate > 0 && rate != currentAudioRate) || (channels != currentAudioChannels)
        if audioChanged {
            currentAudioRate = rate
            currentAudioChannels = channels
            sentHello = false
        }
        stateLock.unlock()

        guard let blockBuf = CMSampleBufferGetDataBuffer(sampleBuffer) else { return }
        var total = 0
        var ptr: UnsafeMutablePointer<Int8>?
        guard CMBlockBufferGetDataPointer(blockBuf, atOffset: 0, lengthAtOffsetOut: nil,
                                          totalLengthOut: &total, dataPointerOut: &ptr) == kCMBlockBufferNoErr,
              let ptr, total > 0 else {
            return
        }

        let isFloat = (asbd.mFormatFlags & kAudioFormatFlagIsFloat) != 0
        let isBigEndian = (asbd.mFormatFlags & kAudioFormatFlagIsBigEndian) != 0
        let isNonInterleaved = (asbd.mFormatFlags & kAudioFormatFlagIsNonInterleaved) != 0
        let bits = asbd.mBitsPerChannel

        var pcm16LE = Data()
        if !isFloat && bits == 16 && !isNonInterleaved {
            if !isBigEndian {
                pcm16LE = Data(bytes: ptr, count: total)
            } else {
                // Common ReplayKit format on iOS: big-endian 16-bit signed linear PCM -> little-endian.
                let sampleCount = total / 2
                pcm16LE = Data(count: sampleCount * 2)
                let src = UnsafeRawPointer(ptr).assumingMemoryBound(to: UInt16.self)
                pcm16LE.withUnsafeMutableBytes { dstRaw in
                    let dst = dstRaw.bindMemory(to: UInt16.self)
                    for i in 0..<sampleCount {
                        dst[i] = src[i].byteSwapped
                    }
                }
            }
        } else if isFloat && bits == 32 && !isNonInterleaved {
            let sampleCount = total / 4
            pcm16LE = Data(count: sampleCount * 2)
            let src = UnsafeRawPointer(ptr).assumingMemoryBound(to: UInt32.self)
            pcm16LE.withUnsafeMutableBytes { dstRaw in
                let dst = dstRaw.bindMemory(to: Int16.self)
                for i in 0..<sampleCount {
                    let bitsVal = isBigEndian ? src[i].byteSwapped : src[i]
                    let f = max(-1.0, min(1.0, Float(bitPattern: bitsVal)))
                    dst[i] = Int16(f * 32767.0).littleEndian
                }
            }
        } else {
            return
        }

        guard !pcm16LE.isEmpty else { return }
        let pkt = MirrorProtocol.makeTimedPacket(
            type: .audio,
            flags: flags,
            timestampNs: MirrorProtocol.nowNanoseconds(),
            body: pcm16LE
        )
        _ = transport.sendRaw(pkt, isVideoFrame: false)
    }
}
