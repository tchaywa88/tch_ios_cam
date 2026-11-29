import Foundation
import VideoToolbox
import CoreMedia
import CoreVideo

final class VideoEncoder {
    typealias FrameCallback = (_ annexB: Data, _ ptsUs: UInt64, _ isKeyframe: Bool) -> Void

    private var session: VTCompressionSession?
    private let queue = DispatchQueue(label: "com.tch.ioscam.encoder", qos: .userInteractive)
    private var codec: TchProtocol.VideoCodec = .h264
    private var width: Int32 = 1920
    private var height: Int32 = 1080
    private var fps: Int32 = 60
    private var bitrateBps: Int = 20_000_000
    private var forceNextKeyframe = true

    var onEncodedFrame: FrameCallback?

    func configure(codec: TchProtocol.VideoCodec, width: Int32, height: Int32, fps: Int32, bitrateKbps: UInt32) {
        queue.sync {
            let needsRebuild = (self.session == nil ||
                                self.codec != codec ||
                                self.width != width ||
                                self.height != height)
            self.codec = codec
            self.width = width
            self.height = height
            self.fps = max(15, fps)
            self.bitrateBps = max(1_000_000, Int(bitrateKbps) * 1000)

            if needsRebuild {
                tearDownLocked()
                createSessionLocked()
            } else if let s = self.session {
                applyDynamicPropertiesLocked(s)
            }
            self.forceNextKeyframe = true
        }
    }

    func requestKeyframe() {
        queue.async {
            self.forceNextKeyframe = true
        }
    }

    func encode(pixelBuffer: CVPixelBuffer, pts: CMTime) {
        queue.async { [weak self] in
            guard let self, let s = self.session else { return }

            var frameProps: CFDictionary?
            if self.forceNextKeyframe {
                self.forceNextKeyframe = false
                frameProps = [kVTEncodeFrameOptionKey_ForceKeyFrame: kCFBooleanTrue!] as CFDictionary
            }

            let duration = CMTime(value: 1, timescale: self.fps)
            var flagsOut = VTEncodeInfoFlags()
            VTCompressionSessionEncodeFrame(
                s,
                imageBuffer: pixelBuffer,
                presentationTimeStamp: pts,
                duration: duration,
                frameProperties: frameProps,
                sourceFrameRefcon: nil,
                infoFlagsOut: &flagsOut
            )
        }
    }

    func stop() {
        queue.sync {
            tearDownLocked()
        }
    }

    deinit {
        tearDownLocked()
    }

    private func tearDownLocked() {
        if let s = session {
            VTCompressionSessionCompleteFrames(s, untilPresentationTimeStamp: .invalid)
            VTCompressionSessionInvalidate(s)
            session = nil
        }
    }

    private func createSessionLocked() {
        let cmCodec: CMVideoCodecType = (codec == .hevc) ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264
        var encoderSpec: [CFString: Any] = [:]
        if #available(iOS 17.4, *) {
            encoderSpec[kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder] = true
        }
        let sourceImageAttrs: [CFString: Any] = [
            kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
            kCVPixelBufferWidthKey: width,
            kCVPixelBufferHeightKey: height
        ]

        var newSession: VTCompressionSession?
        let status = VTCompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            width: width,
            height: height,
            codecType: cmCodec,
            encoderSpecification: encoderSpec.isEmpty ? nil : (encoderSpec as CFDictionary),
            imageBufferAttributes: sourceImageAttrs as CFDictionary,
            compressedDataAllocator: nil,
            outputCallback: VideoEncoder.outputCallback,
            refcon: Unmanaged.passUnretained(self).toOpaque(),
            compressionSessionOut: &newSession
        )

        guard status == noErr, let s = newSession else {
            print("[VideoEncoder] Failed to create VTCompressionSession: \(status)")
            return
        }

        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_RealTime, value: kCFBooleanTrue)
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_AllowFrameReordering, value: kCFBooleanFalse)

        if codec == .h264 {
            VTSessionSetProperty(s, key: kVTCompressionPropertyKey_ProfileLevel, value: kVTProfileLevel_H264_High_AutoLevel)
            VTSessionSetProperty(s, key: kVTCompressionPropertyKey_H264EntropyMode, value: kVTH264EntropyMode_CABAC)
        } else {
            VTSessionSetProperty(s, key: kVTCompressionPropertyKey_ProfileLevel, value: kVTProfileLevel_HEVC_Main_AutoLevel)
        }

        applyDynamicPropertiesLocked(s)
        VTCompressionSessionPrepareToEncodeFrames(s)
        self.session = s
    }

    private func applyDynamicPropertiesLocked(_ s: VTCompressionSession) {
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_ExpectedFrameRate, value: NSNumber(value: fps))
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_MaxKeyFrameInterval, value: NSNumber(value: fps * 2))
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, value: NSNumber(value: 2.0))
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_AverageBitRate, value: NSNumber(value: bitrateBps))

        let bytesPerSec = Double(bitrateBps) / 8.0 * 1.5
        let limits: [NSNumber] = [NSNumber(value: bytesPerSec), NSNumber(value: 1.0)]
        VTSessionSetProperty(s, key: kVTCompressionPropertyKey_DataRateLimits, value: limits as CFArray)
    }

    private static let outputCallback: VTCompressionOutputCallback = { refcon, _, status, _, sampleBuffer in
        guard status == noErr,
              let refcon,
              let sampleBuffer,
              CMSampleBufferDataIsReady(sampleBuffer) else {
            return
        }

        let encoder = Unmanaged<VideoEncoder>.fromOpaque(refcon).takeUnretainedValue()
        encoder.handleEncodedSample(sampleBuffer)
    }

    private func handleEncodedSample(_ sampleBuffer: CMSampleBuffer) {
        var isKeyframe = true
        if let attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, createIfNecessary: false) as? [[CFString: Any]],
           let first = attachments.first {
            let notSync = (first[kCMSampleAttachmentKey_NotSync] as? Bool) ?? false
            isKeyframe = !notSync
        }

        var output = Data()
        let startCode: [UInt8] = [0x00, 0x00, 0x00, 0x01]

        if isKeyframe, let formatDesc = CMSampleBufferGetFormatDescription(sampleBuffer) {
            if codec == .hevc {
                var paramCount = 0
                CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(formatDesc, parameterSetIndex: 0, parameterSetPointerOut: nil, parameterSetSizeOut: nil, parameterSetCountOut: &paramCount, nalUnitHeaderLengthOut: nil)
                for i in 0..<paramCount {
                    var ptr: UnsafePointer<UInt8>?
                    var size = 0
                    if CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(formatDesc, parameterSetIndex: i, parameterSetPointerOut: &ptr, parameterSetSizeOut: &size, parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil) == noErr,
                       let ptr, size > 0 {
                        output.append(contentsOf: startCode)
                        output.append(ptr, count: size)
                    }
                }
            } else {
                var paramCount = 0
                CMVideoFormatDescriptionGetH264ParameterSetAtIndex(formatDesc, parameterSetIndex: 0, parameterSetPointerOut: nil, parameterSetSizeOut: nil, parameterSetCountOut: &paramCount, nalUnitHeaderLengthOut: nil)
                for i in 0..<paramCount {
                    var ptr: UnsafePointer<UInt8>?
                    var size = 0
                    if CMVideoFormatDescriptionGetH264ParameterSetAtIndex(formatDesc, parameterSetIndex: i, parameterSetPointerOut: &ptr, parameterSetSizeOut: &size, parameterSetCountOut: nil, nalUnitHeaderLengthOut: nil) == noErr,
                       let ptr, size > 0 {
                        output.append(contentsOf: startCode)
                        output.append(ptr, count: size)
                    }
                }
            }
        }

        guard let blockBuffer = CMSampleBufferGetDataBuffer(sampleBuffer) else { return }
        var totalLength = 0
        var dataPointer: UnsafeMutablePointer<Int8>?
        guard CMBlockBufferGetDataPointer(blockBuffer, atOffset: 0, lengthAtOffsetOut: nil, totalLengthOut: &totalLength, dataPointerOut: &dataPointer) == noErr,
              let dataPointer else {
            return
        }

        var offset = 0
        while offset + 4 <= totalLength {
            var naluLenBE: UInt32 = 0
            memcpy(&naluLenBE, dataPointer + offset, 4)
            let naluLen = Int(UInt32(bigEndian: naluLenBE))
            offset += 4
            guard naluLen > 0, offset + naluLen <= totalLength else { break }

            output.append(contentsOf: startCode)
            let naluPtr = UnsafeRawPointer(dataPointer).advanced(by: offset).assumingMemoryBound(to: UInt8.self)
            output.append(naluPtr, count: naluLen)
            offset += naluLen
        }

        guard !output.isEmpty else { return }
        let pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer)
        let ptsUs = pts.isValid ? UInt64(max(0.0, CMTimeGetSeconds(pts)) * 1_000_000.0) : 0
        onEncodedFrame?(output, ptsUs, isKeyframe)
    }
}
