import CoreMedia
import Foundation
import VideoToolbox

final class VideoEncoder {
    typealias EncodedCallback = (_ annexB: Data, _ isKeyframe: Bool, _ timestampNs: UInt64, _ rotationCode: UInt32) -> Void

    private var session: VTCompressionSession?
    private let codec: MirrorProtocol.VideoCodec
    private let fps: Int
    private let bitrateBps: Int
    private var width: Int32 = 0
    private var height: Int32 = 0
    private var forceNextKeyframe = true
    private var needsSessionRebuild = false
    private var lastEncodeTimeNs: UInt64 = 0
    private let stateLock = NSLock()
    private let onEncoded: EncodedCallback

    private static let startCode = Data([0x00, 0x00, 0x00, 0x01])

    init(codec: MirrorProtocol.VideoCodec, fps: Int, bitrateMbps: Int, onEncoded: @escaping EncodedCallback) {
        self.codec = codec
        self.fps = max(fps, 1)
        self.bitrateBps = max(bitrateMbps, 2) * 1_000_000
        self.onEncoded = onEncoded
    }

    deinit {
        stop()
    }

    func requestKeyframe() {
        stateLock.lock()
        forceNextKeyframe = true
        stateLock.unlock()
    }

    func encode(pixelBuffer: CVPixelBuffer, presentationTime: CMTime, captureTimestampNs: UInt64, rotationCode: UInt32 = 0) {
        let w = Int32(CVPixelBufferGetWidth(pixelBuffer))
        let h = Int32(CVPixelBufferGetHeight(pixelBuffer))
        guard w > 0, h > 0 else { return }

        stateLock.lock()
        let gapNs = (lastEncodeTimeNs > 0 && captureTimestampNs > lastEncodeTimeNs)
            ? (captureTimestampNs - lastEncodeTimeNs)
            : 0
        // Screen was likely locked/paused: rebuild encoder if invalidated and always force an IDR.
        let shouldRebuild = (session == nil || w != width || h != height || needsSessionRebuild || gapNs > 1_500_000_000)
        if gapNs > 800_000_000 {
            forceNextKeyframe = true
        }
        lastEncodeTimeNs = captureTimestampNs
        needsSessionRebuild = false
        stateLock.unlock()

        if shouldRebuild {
            configureSession(width: w, height: h)
        }
        guard let session else { return }

        stateLock.lock()
        let sendKey = forceNextKeyframe
        forceNextKeyframe = false
        stateLock.unlock()

        var frameProps: CFDictionary?
        if sendKey {
            frameProps = [kVTEncodeFrameOptionKey_ForceKeyFrame: true] as CFDictionary
        }

        var flags: VTEncodeInfoFlags = []
        // Pass monotonic capture ns + rotation through refcon box so receiver stays accurate.
        let tsBox = Unmanaged.passRetained(FrameMetaBox(ns: captureTimestampNs, rotationCode: rotationCode)).toOpaque()
        let status = VTCompressionSessionEncodeFrame(
            session,
            imageBuffer: pixelBuffer,
            presentationTimeStamp: presentationTime,
            duration: CMTime(value: 1, timescale: CMTimeScale(fps)),
            frameProperties: frameProps,
            sourceFrameRefcon: tsBox,
            infoFlagsOut: &flags
        )
        if status != noErr {
            Unmanaged<FrameMetaBox>.fromOpaque(tsBox).release()
            // Auto-recover on next frame if iOS invalidated the hardware encoder during lock/sleep.
            stateLock.lock()
            needsSessionRebuild = true
            forceNextKeyframe = true
            stateLock.unlock()
        }
    }

    func stop() {
        if let session {
            VTCompressionSessionCompleteFrames(session, untilPresentationTimeStamp: .invalid)
            VTCompressionSessionInvalidate(session)
        }
        session = nil
        width = 0
        height = 0
    }

    private func configureSession(width: Int32, height: Int32) {
        stop()
        self.width = width
        self.height = height

        let codecType: CMVideoCodecType = (codec == .hevc) ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264
        var encoderSpec: [CFString: Any] = [:]
        if #available(iOS 17.4, *) {
            encoderSpec[kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder] = true
        }

        var newSession: VTCompressionSession?
        let callback: VTCompressionOutputCallback = { outputRefCon, sourceRefCon, status, _, sampleBuffer in
            let tsNs: UInt64
            let rotCode: UInt32
            if let sourceRefCon {
                let box = Unmanaged<FrameMetaBox>.fromOpaque(sourceRefCon).takeRetainedValue()
                tsNs = box.ns
                rotCode = box.rotationCode
            } else {
                tsNs = MirrorProtocol.nowNanoseconds()
                rotCode = 0
            }
            guard status == noErr, let outputRefCon, let sampleBuffer else {
                if status != noErr, let outputRefCon {
                    let encoder = Unmanaged<VideoEncoder>.fromOpaque(outputRefCon).takeUnretainedValue()
                    encoder.stateLock.lock()
                    encoder.needsSessionRebuild = true
                    encoder.forceNextKeyframe = true
                    encoder.stateLock.unlock()
                }
                return
            }
            let encoder = Unmanaged<VideoEncoder>.fromOpaque(outputRefCon).takeUnretainedValue()
            encoder.handleOutput(sampleBuffer: sampleBuffer, timestampNs: tsNs, rotationCode: rotCode)
        }

        let status = VTCompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            width: width,
            height: height,
            codecType: codecType,
            encoderSpecification: encoderSpec as CFDictionary,
            imageBufferAttributes: nil,
            compressedDataAllocator: nil,
            outputCallback: callback,
            refcon: Unmanaged.passUnretained(self).toOpaque(),
            compressionSessionOut: &newSession
        )
        guard status == noErr, let s = newSession else { return }

        // Ultra-low-latency tuning (critical for gaming / DouWan-class mirroring).
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_RealTime, value: kCFBooleanTrue)
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_AllowFrameReordering, value: kCFBooleanFalse)
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, value: kCFBooleanTrue)
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_MaxFrameDelayCount, value: 1 as CFNumber)
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_ExpectedFrameRate, value: fps as CFNumber)
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_AverageBitRate, value: bitrateBps as CFNumber)
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, value: 1.0 as CFNumber)
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_MaxKeyFrameInterval, value: fps as CFNumber)

        // Cap instant burst bitrate to ~1.5x average so USB/Wi-Fi never spikes.
        let bytesPerSec = Int((Double(bitrateBps) / 8.0) * 1.5)
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_DataRateLimits, value: [bytesPerSec, 1] as CFArray)

        let profile: CFString = (codec == .hevc)
            ? kVTProfileLevel_HEVC_Main_AutoLevel
            : kVTProfileLevel_H264_High_AutoLevel
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_ProfileLevel, value: profile)

        VTCompressionSessionPrepareToEncodeFrames(s)
        session = s
        forceNextKeyframe = true
    }

    private func handleOutput(sampleBuffer: CMSampleBuffer, timestampNs: UInt64, rotationCode: UInt32) {
        guard CMSampleBufferDataIsReady(sampleBuffer),
              let formatDesc = CMSampleBufferGetFormatDescription(sampleBuffer),
              let blockBuf = CMSampleBufferGetDataBuffer(sampleBuffer) else {
            return
        }

        let isKeyframe = Self.sampleIsKeyframe(sampleBuffer)
        var annexB = Data()

        // Always prepend VPS/SPS/PPS before every IDR keyframe for instant Windows decoding.
        if isKeyframe {
            appendParameterSets(from: formatDesc, to: &annexB)
        }

        // Convert length-prefixed AVCC/HVCC NAL units into Annex-B start codes.
        var totalLength = 0
        var dataPointer: UnsafeMutablePointer<Int8>?
        guard CMBlockBufferGetDataPointer(blockBuf, atOffset: 0, lengthAtOffsetOut: nil,
                                          totalLengthOut: &totalLength, dataPointerOut: &dataPointer) == kCMBlockBufferNoErr,
              let base = dataPointer else {
            return
        }

        let nalHeaderLen = 4
        var offset = 0
        while offset + nalHeaderLen <= totalLength {
            var naluLenBE: UInt32 = 0
            memcpy(&naluLenBE, base + offset, nalHeaderLen)
            let naluLen = Int(UInt32(bigEndian: naluLenBE))
            offset += nalHeaderLen
            guard naluLen > 0, offset + naluLen <= totalLength else { break }
            annexB.append(Self.startCode)
            let naluPtr = UnsafeRawPointer(base + offset).assumingMemoryBound(to: UInt8.self)
            annexB.append(naluPtr, count: naluLen)
            offset += naluLen
        }

        if !annexB.isEmpty {
            onEncoded(annexB, isKeyframe, timestampNs, rotationCode)
        }
    }

    private func appendParameterSets(from desc: CMFormatDescription, to data: inout Data) {
        var count = 0
        if codec == .hevc {
            guard CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                desc, parameterSetIndex: 0, parameterSetPointerOut: nil,
                parameterSetSizeOut: nil, parameterSetCountOut: &count,
                nalUnitHeaderLengthOut: nil
            ) == noErr else { return }
            for i in 0..<count {
                var ptr: UnsafePointer<UInt8>?
                var size = 0
                if CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(
                    desc, parameterSetIndex: i, parameterSetPointerOut: &ptr,
                    parameterSetSizeOut: &size, parameterSetCountOut: nil,
                    nalUnitHeaderLengthOut: nil
                ) == noErr, let ptr, size > 0 {
                    data.append(Self.startCode)
                    data.append(ptr, count: size)
                }
            }
        } else {
            guard CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                desc, parameterSetIndex: 0, parameterSetPointerOut: nil,
                parameterSetSizeOut: nil, parameterSetCountOut: &count,
                nalUnitHeaderLengthOut: nil
            ) == noErr else { return }
            for i in 0..<count {
                var ptr: UnsafePointer<UInt8>?
                var size = 0
                if CMVideoFormatDescriptionGetH264ParameterSetAtIndex(
                    desc, parameterSetIndex: i, parameterSetPointerOut: &ptr,
                    parameterSetSizeOut: &size, parameterSetCountOut: nil,
                    nalUnitHeaderLengthOut: nil
                ) == noErr, let ptr, size > 0 {
                    data.append(Self.startCode)
                    data.append(ptr, count: size)
                }
            }
        }
    }

    private static func sampleIsKeyframe(_ sampleBuffer: CMSampleBuffer) -> Bool {
        guard let attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: false) as? [[CFString: Any]],
              let first = attachments.first else {
            return true
        }
        let notSync = first[kCMSampleAttachmentKey_NotSync] as? Bool ?? false
        return !notSync
    }
}

private final class FrameMetaBox {
    let ns: UInt64
    let rotationCode: UInt32
    init(ns: UInt64, rotationCode: UInt32) {
        self.ns = ns
        self.rotationCode = rotationCode
    }
}
