import AVFoundation
import Foundation

final class AudioPlayer {
    private let audioQueue = DispatchQueue(label: "com.aetherstream.audio", qos: .userInteractive)
    private let engine = AVAudioEngine()
    private let playerNode = AVAudioPlayerNode()
    private var decoder: OpaquePointer?
    private var pcmFormat: AVAudioFormat?
    private var started = false
    private var queuedBuffers = 0
    private let maxQueuedBuffers = 6 // ~60ms low-latency cap

    func start() {
        audioQueue.async { [weak self] in
            self?._start()
        }
    }

    func stop() {
        audioQueue.async { [weak self] in
            self?._stop()
        }
    }

    func enqueue(frame: AudioFrameEvent) {
        audioQueue.async { [weak self] in
            self?._decodeAndPlay(frame)
        }
    }

    private func _start() {
        guard !started else { return }
        let session = AVAudioSession.sharedInstance()
        try? session.setCategory(.playback, mode: .gameChat, options: [.mixWithOthers])
        try? session.setPreferredSampleRate(48000)
        try? session.setPreferredIOBufferDuration(0.01)
        try? session.setActive(true)

        var err: Int32 = 0
        decoder = opus_decoder_create(48000, 2, &err)
        guard decoder != nil, err == OPUS_OK else { return }

        guard let fmt = AVAudioFormat(
            commonFormat: .pcmFormatFloat32,
            sampleRate: 48000,
            channels: 2,
            interleaved: false
        ) else { return }
        pcmFormat = fmt

        engine.attach(playerNode)
        engine.connect(playerNode, to: engine.mainMixerNode, format: fmt)
        try? engine.start()
        playerNode.play()
        started = true
        queuedBuffers = 0
    }

    private func _stop() {
        guard started else { return }
        playerNode.stop()
        engine.stop()
        engine.detach(playerNode)
        if let dec = decoder {
            opus_decoder_destroy(dec)
        }
        decoder = nil
        pcmFormat = nil
        started = false
        queuedBuffers = 0
    }

    private func _decodeAndPlay(_ frame: AudioFrameEvent) {
        guard started, let dec = decoder, let fmt = pcmFormat else { return }
        if queuedBuffers >= maxQueuedBuffers {
            return // Drop oldest surge to keep audio latency minimal
        }

        let maxSamples = 960 // up to 20ms @ 48kHz
        var interleaved = [Float](repeating: 0, count: maxSamples * 2)
        let decodedFrames = frame.opusData.withUnsafeBytes { raw -> Int32 in
            guard let ptr = raw.bindMemory(to: UInt8.self).baseAddress else { return -1 }
            return opus_decode_float(dec, ptr, Int32(frame.opusData.count), &interleaved, Int32(maxSamples), 0)
        }
        guard decodedFrames > 0,
              let buf = AVAudioPCMBuffer(pcmFormat: fmt, frameCapacity: AVAudioFrameCount(decodedFrames)),
              let chData = buf.floatChannelData else {
            return
        }

        buf.frameLength = AVAudioFrameCount(decodedFrames)
        let count = Int(decodedFrames)
        let left = chData[0]
        let right = chData[1]
        for i in 0..<count {
            left[i] = interleaved[i * 2]
            right[i] = interleaved[i * 2 + 1]
        }

        queuedBuffers += 1
        playerNode.scheduleBuffer(buf, completionCallbackType: .dataPlayedBack) { [weak self] _ in
            self?.audioQueue.async {
                guard let self = self else { return }
                self.queuedBuffers = max(0, self.queuedBuffers - 1)
            }
        }
    }
}
