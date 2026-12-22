import CoreMedia
import CoreVideo
import Foundation
import VideoToolbox

final class VideoDecoder {
    var onPixelBuffer: ((CVPixelBuffer) -> Void)?
    var onDecodeTimeMs: ((Double) -> Void)?
    var onDecodeError: (() -> Void)?

    private let decodeQueue = DispatchQueue(label: "com.aetherstream.videodecoder", qos: .userInteractive)
    private let queueLock = NSLock()
    private var queuedFrame: VideoFrameEvent?
    private var queuedKeyframe: VideoFrameEvent?
    private var drainScheduled = false

    private var session: VTDecompressionSession?
    private var formatDesc: CMVideoFormatDescription?
    private var currentCodec: AetherCodec = .h264

    // Cached parameter sets (raw NAL payloads without Annex-B start codes)
    private var sps: Data?
    private var pps: Data?
    private var vps: Data?

    deinit {
        invalidateSession()
    }

    func decode(frame: VideoFrameEvent) {
        // Zero-backlog queue (depth <= 1): always drop stale queued P-frames when a fresher frame arrives!
        var shouldSchedule = false
        queueLock.lock()
        if frame.isKeyframe {
            queuedKeyframe = frame
            queuedFrame = nil
        } else {
            queuedFrame = frame
        }
        if !drainScheduled {
            drainScheduled = true
            shouldSchedule = true
        }
        queueLock.unlock()

        if shouldSchedule {
            decodeQueue.async { [weak self] in
                self?.drainPending()
            }
        }
    }

    private func drainPending() {
        while true {
            queueLock.lock()
            let next: VideoFrameEvent?
            if let kf = queuedKeyframe {
                next = kf
                queuedKeyframe = nil
            } else if let pf = queuedFrame {
                next = pf
                queuedFrame = nil
            } else {
                drainScheduled = false
                next = nil
            }
            queueLock.unlock()

            guard let frame = next else { break }
            _decode(frame: frame)
        }
    }

    func reset() {
        queueLock.lock()
        queuedKeyframe = nil
        queuedFrame = nil
        queueLock.unlock()
        decodeQueue.async { [weak self] in
            self?.invalidateSession()
            self?.sps = nil
            self?.pps = nil
            self?.vps = nil
        }
    }

    private func _decode(frame: VideoFrameEvent) {
        if frame.codec != currentCodec {
            invalidateSession()
            sps = nil; pps = nil; vps = nil
            currentCodec = frame.codec
        }

        let nals = splitAnnexB(frame.data)
        guard !nals.isEmpty else { return }

        var paramChanged = false
        var avccData = Data()
        avccData.reserveCapacity(frame.data.count + 32)

        for nal in nals {
            guard !nal.isEmpty else { continue }
            let header = nal[nal.startIndex]

            if frame.codec == .h264 {
                let nalType = header & 0x1F
                if nalType == 7 { // SPS
                    if sps != nal { sps = nal; paramChanged = true }
                    continue
                } else if nalType == 8 { // PPS
                    if pps != nal { pps = nal; paramChanged = true }
                    continue
                } else if nalType == 9 { // AUD
                    continue
                }
            } else {
                let nalType = (header >> 1) & 0x3F
                if nalType == 32 { // VPS
                    if vps != nal { vps = nal; paramChanged = true }
                    continue
                } else if nalType == 33 { // SPS
                    if sps != nal { sps = nal; paramChanged = true }
                    continue
                } else if nalType == 34 { // PPS
                    if pps != nal { pps = nal; paramChanged = true }
                    continue
                } else if nalType == 35 { // AUD
                    continue
                }
            }

            var lenBE = UInt32(nal.count).bigEndian
            withUnsafeBytes(of: &lenBE) { avccData.append(contentsOf: $0) }
            avccData.append(nal)
        }

        if paramChanged || session == nil {
            guard rebuildSession(codec: frame.codec) else {
                return
            }
        }

        guard !avccData.isEmpty, let session = session, let formatDesc = formatDesc else { return }

        var blockBuffer: CMBlockBuffer?
        let totalLen = avccData.count
        let statusAlloc = CMBlockBufferCreateWithMemoryBlock(
            allocator: kCFAllocatorDefault,
            memoryBlock: nil,
            blockLength: totalLen,
            blockAllocator: kCFAllocatorDefault,
            customBlockSource: nil,
            offsetToData: 0,
            dataLength: totalLen,
            flags: 0,
            blockBufferOut: &blockBuffer
        )
        guard statusAlloc == kCMBlockBufferNoErr, let bb = blockBuffer else { return }

        let statusCopy = avccData.withUnsafeBytes { raw -> OSStatus in
            guard let ptr = raw.baseAddress else { return -1 }
            return CMBlockBufferReplaceDataBytes(
                with: ptr,
                blockBuffer: bb,
                offsetIntoDestination: 0,
                dataLength: totalLen
            )
        }
        guard statusCopy == kCMBlockBufferNoErr else { return }

        var sampleBuffer: CMSampleBuffer?
        var sampleSize = totalLen
        var timing = CMSampleTimingInfo(
            duration: .invalid,
            presentationTimeStamp: CMTime(value: Int64(frame.captureTsMs), timescale: 1000),
            decodeTimeStamp: .invalid
        )
        let statusSample = CMSampleBufferCreateReady(
            allocator: kCFAllocatorDefault,
            dataBuffer: bb,
            formatDescription: formatDesc,
            sampleCount: 1,
            sampleTimingEntryCount: 1,
            sampleTimingArray: &timing,
            sampleSizeEntryCount: 1,
            sampleSizeArray: &sampleSize,
            sampleBufferOut: &sampleBuffer
        )
        guard statusSample == noErr, let sb = sampleBuffer else { return }

        if let attachments = CMSampleBufferGetSampleAttachmentsArray(sb, createIfNecessary: true) as? [NSMutableDictionary],
           let dict = attachments.first {
            dict[kCMSampleAttachmentKey_DisplayImmediately] = true
            dict[kCMSampleAttachmentKey_NotSync] = !frame.isKeyframe
        }

        let decodeStartNs = DispatchTime.now().uptimeNanoseconds
        var flagsOut = VTDecodeInfoFlags()
        let decodeFlags: VTDecodeFrameFlags = [._EnableAsynchronousDecompression]
        let rc = VTDecompressionSessionDecodeFrame(
            session,
            sampleBuffer: sb,
            flags: decodeFlags,
            infoFlagsOut: &flagsOut
        ) { [weak self] status, _, imageBuffer, _, _ in
            guard status == noErr, let pixelBuffer = imageBuffer else {
                if status != noErr {
                    self?.onDecodeError?()
                }
                return
            }
            let elapsedMs = Double(DispatchTime.now().uptimeNanoseconds - decodeStartNs) / 1_000_000.0
            self?.onDecodeTimeMs?(elapsedMs)
            self?.onPixelBuffer?(pixelBuffer)
        }

        if rc == kVTInvalidSessionErr {
            invalidateSession()
            onDecodeError?()
        } else if rc != noErr {
            onDecodeError?()
        }
    }

    private func rebuildSession(codec: AetherCodec) -> Bool {
        invalidateSession()

        var newDesc: CMVideoFormatDescription?
        let rc: OSStatus

        if codec == .h264 {
            guard let sps = sps, let pps = pps else { return false }
            rc = sps.withUnsafeBytes { spsRaw in
                pps.withUnsafeBytes { ppsRaw in
                    guard let sp = spsRaw.bindMemory(to: UInt8.self).baseAddress,
                          let pp = ppsRaw.bindMemory(to: UInt8.self).baseAddress else {
                        return OSStatus(-1)
                    }
                    let ptrs = [sp, pp]
                    let sizes = [sps.count, pps.count]
                    return CMVideoFormatDescriptionCreateFromH264ParameterSets(
                        allocator: kCFAllocatorDefault,
                        parameterSetCount: 2,
                        parameterSetPointers: ptrs,
                        parameterSetSizes: sizes,
                        nalUnitHeaderLength: 4,
                        formatDescriptionOut: &newDesc
                    )
                }
            }
        } else {
            guard let vps = vps, let sps = sps, let pps = pps else { return false }
            rc = vps.withUnsafeBytes { vpsRaw in
                sps.withUnsafeBytes { spsRaw in
                    pps.withUnsafeBytes { ppsRaw in
                        guard let vp = vpsRaw.bindMemory(to: UInt8.self).baseAddress,
                              let sp = spsRaw.bindMemory(to: UInt8.self).baseAddress,
                              let pp = ppsRaw.bindMemory(to: UInt8.self).baseAddress else {
                            return OSStatus(-1)
                        }
                        let ptrs = [vp, sp, pp]
                        let sizes = [vps.count, sps.count, pps.count]
                        return CMVideoFormatDescriptionCreateFromHEVCParameterSets(
                            allocator: kCFAllocatorDefault,
                            parameterSetCount: 3,
                            parameterSetPointers: ptrs,
                            parameterSetSizes: sizes,
                            nalUnitHeaderLength: 4,
                            extensions: nil,
                            formatDescriptionOut: &newDesc
                        )
                    }
                }
            }
        }

        guard rc == noErr, let desc = newDesc else { return false }
        self.formatDesc = desc

        var decoderSpec: [CFString: Any] = [:]
        if #available(iOS 17.0, *) {
            decoderSpec[kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder] = true
        }
        let attrs: [CFString: Any] = [
            kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
            kCVPixelBufferMetalCompatibilityKey: true
        ]

        var newSession: VTDecompressionSession?
        let createRc = VTDecompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            formatDescription: desc,
            decoderSpecification: decoderSpec as CFDictionary,
            imageBufferAttributes: attrs as CFDictionary,
            outputCallback: nil,
            decompressionSessionOut: &newSession
        )
        guard createRc == noErr, let s = newSession else { return false }

        // Note: Apple VideoToolbox SDK symbol is kVTDecompressionPropertyKey_RealTime
        VTSessionSetProperty(s, key: kVTDecompressionPropertyKey_RealTime, value: kCFBooleanTrue)
        self.session = s
        return true
    }

    private func invalidateSession() {
        if let s = session {
            VTDecompressionSessionWaitForAsynchronousFrames(s)
            VTDecompressionSessionInvalidate(s)
        }
        session = nil
        formatDesc = nil
    }

    private func splitAnnexB(_ data: Data) -> [Data] {
        // Direct zero-copy Data range scanning (eliminates full-frame [UInt8](data) allocation)
        var result: [Data] = []
        data.withUnsafeBytes { raw in
            let bytes = raw.bindMemory(to: UInt8.self)
            let n = bytes.count
            let base = data.startIndex
            var i = 0
            var nalStart: Int?

            while i < n {
                var scLen = 0
                if i + 3 < n && bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 0 && bytes[i + 3] == 1 {
                    scLen = 4
                } else if i + 2 < n && bytes[i] == 0 && bytes[i + 1] == 0 && bytes[i + 2] == 1 {
                    scLen = 3
                }

                if scLen > 0 {
                    if let start = nalStart, i > start {
                        result.append(data.subdata(in: (base + start)..<(base + i)))
                    }
                    i += scLen
                    nalStart = i
                } else {
                    i += 1
                }
            }

            if let start = nalStart, start < n {
                result.append(data.subdata(in: (base + start)..<(base + n)))
            }
        }
        return result
    }
}
