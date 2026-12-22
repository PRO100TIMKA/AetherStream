import Darwin
import Foundation

struct VideoFrameEvent {
    let frameId: UInt32
    let codec: AetherCodec
    let isKeyframe: Bool
    let data: Data
    let captureTsMs: UInt32
    let encodeMs: Double
}

struct AudioFrameEvent {
    let sampleRate: Int
    let channels: Int
    let frameMs: Int
    let opusData: Data
}

private final class PendingVideoFrame {
    let frameId: UInt32
    let codec: AetherCodec
    let isKeyframe: Bool
    let captureTsMs: UInt32
    let encodeMs: Double
    let totalCount: Int
    let fecGroupSize: Int
    var receivedCount = 0
    var chunks: [Data?]
    var parityShards: [Int: Data] = [:]
    var recoveredAny = false
    let createdAt: CFAbsoluteTime

    init(frag: AetherVideoFrag) {
        self.frameId = frag.frameId
        self.codec = frag.codec
        self.isKeyframe = frag.isKeyframe
        self.captureTsMs = frag.captureTsMs
        self.encodeMs = frag.encodeMs
        self.totalCount = Int(frag.fragCount)
        self.fecGroupSize = Int(frag.fecGroupSize)
        self.chunks = Array(repeating: nil, count: self.totalCount)
        self.createdAt = CFAbsoluteTimeGetCurrent()
    }

    func insertData(_ frag: AetherVideoFrag) -> (data: Data, fecRecovered: Bool)? {
        let idx = Int(frag.fragIndex)
        guard idx >= 0 && idx < totalCount else { return nil }
        if chunks[idx] == nil {
            chunks[idx] = frag.payload
            receivedCount += 1
        }
        tryRecoverGroup(groupIdx: fecGroupSize > 0 ? (idx / fecGroupSize) : -1)
        return assembleIfComplete()
    }

    func insertFecParity(_ frag: AetherVideoFrag) -> (data: Data, fecRecovered: Bool)? {
        let g = Int(frag.fecGroupIdx)
        guard fecGroupSize >= 2 else { return nil }
        parityShards[g] = frag.payload
        tryRecoverGroup(groupIdx: g)
        return assembleIfComplete()
    }

    private func tryRecoverGroup(groupIdx: Int) {
        guard fecGroupSize >= 2, groupIdx >= 0, let parity = parityShards[groupIdx], parity.count >= 2 else { return }
        let start = groupIdx * fecGroupSize
        let end = min(start + fecGroupSize, totalCount)
        guard end - start >= 2 else { return }

        var missingIdx: Int?
        var missingCount = 0
        for i in start..<end where chunks[i] == nil {
            missingIdx = i
            missingCount += 1
        }
        guard missingCount == 1, let target = missingIdx else { return }

        let maxLen = parity.count - 2
        var lenXor = Int(parity.readUInt16LE(at: 0))
        var work = [UInt8](parity[(parity.startIndex + 2)..<parity.endIndex])

        for i in start..<end where i != target {
            guard let s = chunks[i] else { return }
            lenXor ^= s.count
            s.withUnsafeBytes { raw in
                let ptr = raw.bindMemory(to: UInt8.self)
                let lim = min(maxLen, ptr.count)
                for j in 0..<lim {
                    work[j] ^= ptr[j]
                }
            }
        }
        guard lenXor >= 0 && lenXor <= maxLen else { return }
        chunks[target] = Data(work[0..<lenXor])
        receivedCount += 1
        recoveredAny = true
        parityShards.removeValue(forKey: groupIdx)
    }

    private func assembleIfComplete() -> (data: Data, fecRecovered: Bool)? {
        guard receivedCount == totalCount else { return nil }
        var totalBytes = 0
        for c in chunks {
            guard let c = c else { return nil }
            totalBytes += c.count
        }
        var combined = Data(capacity: totalBytes)
        for c in chunks {
            if let c = c { combined.append(c) }
        }
        return (combined, recoveredAny)
    }
}

final class StreamTransport {
    var onVideoFrame: ((VideoFrameEvent) -> Void)?
    var onAudioFrame: ((AudioFrameEvent) -> Void)?
    var onStateChange: ((ConnectionState) -> Void)?
    var onStatsUpdate: ((StreamStats) -> Void)?

    private let ioQueue = DispatchQueue(label: "com.aetherstream.transport", qos: .userInteractive)
    // Dedicated fast-path queue for touch/keyboard/gamepad so input never waits behind video reassembly!
    private let inputQueue = DispatchQueue(label: "com.aetherstream.input.fast", qos: .userInteractive)
    private let peerTargetLock = NSLock()
    private let signaling = SignalingClient()
    private let crypto = ClientCryptoSession()

    private var sockFd: Int32 = -1
    private var fastFd: Int32 = -1
    private var fastDirectPeer: sockaddr_in?
    private var fastRelayAddr: sockaddr_in?
    private var fastRelayToken = Data()
    private var fastUseRelay = false
    private var boundPort: UInt16 = 0
    private var readSource: DispatchSourceRead?
    private var maintTimer: DispatchSourceTimer?

    private var hostCode = ""
    private var pin = ""
    private var relayWsUrl = ""
    private var directOverride: Endpoint?
    private var settings = StreamSettings()

    private var roomId = ""
    private var relayToken = Data()
    private var relayAddr: sockaddr_in?
    private var peerCandidates: Set<Endpoint> = []
    private var directPeerAddr: sockaddr_in?
    private var useRelay = false

    private var handshakeStarted = false
    private var handshakeConfirmed = false
    private var lastHelloPayload: Data?
    private var punchActive = false
    private var punchStartMs: UInt64 = 0
    private var lastPunchTxMs: UInt64 = 0
    private var lastHelloTxMs: UInt64 = 0
    private var lastRelayBindMs: UInt64 = 0
    private var lastPeerRxMs: UInt64 = 0
    private var lastPingTxMs: UInt64 = 0
    private var lastKeyframeReqMs: UInt64 = 0

    private var pendingFrames: [UInt32: PendingVideoFrame] = [:]
    private var completedFrameCount = 0
    private var droppedFrameCount = 0
    private var fecRecoveredCount = 0
    private var lastEncodeMs: Double = 0.0
    private var lastDecodeMs: Double = 0.0
    private var lastFpsSampleMs: UInt64 = 0
    private var stats = StreamStats()
    private var stopped = true

    func reportDecodeTimeMs(_ ms: Double) {
        ioQueue.async { [weak self] in
            guard let self = self else { return }
            self.lastDecodeMs = (self.lastDecodeMs == 0) ? ms : (self.lastDecodeMs * 0.75 + ms * 0.25)
            self.stats.decodeMs = self.lastDecodeMs
        }
    }

    func start(hostCode: String, pin: String, directAddress: String, settings: StreamSettings) {
        ioQueue.async { [weak self] in
            self?._start(hostCode: hostCode, pin: pin, directAddress: directAddress, settings: settings)
        }
    }

    func stop() {
        ioQueue.async { [weak self] in
            self?._stop(notify: true)
        }
    }

    func sendInput(_ payload: Data) {
        // Immediate fast-path encryption & UDP sendto() bypassing video receive/reassembly queue!
        inputQueue.async { [weak self] in
            guard let self = self, self.crypto.isEstablished else { return }
            self.peerTargetLock.lock()
            let fd = self.fastFd
            let useRel = self.fastUseRelay
            let dp = self.fastDirectPeer
            let ra = self.fastRelayAddr
            let tok = self.fastRelayToken
            self.peerTargetLock.unlock()
            guard fd >= 0, let wire = self.crypto.sealPacket(type: .inputEvent, relayed: useRel, payload: payload) else {
                return
            }
            if useRel {
                guard let ra = ra, tok.count == AetherConst.relayTokenSize else { return }
                var wrapped = Data(capacity: AetherConst.relayHeaderSize + wire.count)
                wrapped.append(AetherConst.relayMagic)
                wrapped.append(AetherConst.version)
                wrapped.append(AetherConst.relayData)
                wrapped.append(AetherConst.roleClient)
                wrapped.append(tok)
                wrapped.append(wire)
                Self.sendRaw(wrapped, to: ra, fd: fd)
            } else if let dp = dp {
                Self.sendRaw(wire, to: dp, fd: fd)
            }
        }
    }

    func requestKeyframe() {
        ioQueue.async { [weak self] in
            guard let self = self, self.crypto.isEstablished else { return }
            let now = self.nowMs()
            guard now - self.lastKeyframeReqMs > 180 else { return }
            self.lastKeyframeReqMs = now
            if let wire = self.crypto.sealPacket(type: .keyframeReq, relayed: self.useRelay, payload: Data()) {
                self.sendWireToPeer(wire, forceRelay: self.useRelay)
            }
        }
    }

    func updateStreamControl(bitrateMbps: Int, fps: Int, codec: AetherCodec) {
        ioQueue.async { [weak self] in
            guard let self = self, self.crypto.isEstablished else { return }
            var body = Data(capacity: 8)
            body.appendLE(UInt32(bitrateMbps * 1000))
            body.append(UInt8(min(120, max(30, fps))))
            body.append(codec.rawValue)
            body.appendLE(UInt16(0))
            if let wire = self.crypto.sealPacket(type: .bitrateCtrl, relayed: self.useRelay, payload: body) {
                self.sendWireToPeer(wire, forceRelay: self.useRelay)
            }
        }
    }

    private func _start(hostCode: String, pin: String, directAddress: String, settings: StreamSettings) {
        _stop(notify: false)
        stopped = false
        self.hostCode = hostCode.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        self.pin = pin.trimmingCharacters(in: .whitespacesAndNewlines)
        self.relayWsUrl = settings.relayWsUrl.trimmingCharacters(in: .whitespacesAndNewlines)
        self.settings = settings
        self.stats = StreamStats()
        self.stats.codec = settings.preferredCodec
        self.stats.bitrateKbps = settings.targetBitrateMbps * 1000

        crypto.configure(hostCode: self.hostCode, pin: self.pin)

        guard openUdpSocket() else {
            onStateChange?(.error("Failed to open UDP socket"))
            return
        }

        // Parse optional direct ip:port
        directOverride = nil
        if !directAddress.isEmpty {
            let parts = directAddress.split(separator: ":")
            let ip = String(parts[0])
            let port = (parts.count > 1 ? UInt16(parts[1]) : nil) ?? 47998
            directOverride = Endpoint(ip: ip, port: port)
        }

        startMaintenanceTimer()

        if let direct = directOverride, let sin = STUNClient.resolveIPv4(host: direct.ip, port: direct.port) {
            directPeerAddr = sin
            useRelay = false
            punchActive = true
            punchStartMs = nowMs()
            onStateChange?(.connecting("Connecting directly to \(direct.ip):\(direct.port)..."))
            sendHello(to: sin, viaRelay: false)
            return
        }

        onStateChange?(.connecting("Connecting to signaling server..."))
        signaling.onState = { [weak self] connected, msg in
            self?.ioQueue.async {
                guard let self = self, !self.stopped else { return }
                if connected {
                    self.signaling.send([
                        "type": "join_host",
                        "hostCode": self.hostCode,
                        "clientName": "iPhone"
                    ])
                } else if !self.handshakeConfirmed {
                    self.onStateChange?(.error("Signaling error: \(msg)"))
                }
            }
        }
        signaling.onJson = { [weak self] obj in
            self?.ioQueue.async {
                self?.handleSignaling(obj)
            }
        }
        signaling.connect(urlString: relayWsUrl)
    }

    private func _stop(notify: Bool) {
        if !stopped && crypto.isEstablished {
            if let wire = crypto.sealPacket(type: .disconnect, relayed: useRelay, payload: Data()) {
                sendWireToPeer(wire, forceRelay: useRelay)
            }
        }
        stopped = true
        signaling.disconnect()
        maintTimer?.cancel()
        maintTimer = nil
        readSource?.cancel()
        readSource = nil
        if sockFd >= 0 {
            close(sockFd)
            sockFd = -1
        }
        syncFastTarget()
        pendingFrames.removeAll()
        peerCandidates.removeAll()
        directPeerAddr = nil
        relayAddr = nil
        relayToken = Data()
        roomId = ""
        handshakeStarted = false
        handshakeConfirmed = false
        lastHelloPayload = nil
        punchActive = false
        useRelay = false
        crypto.resetHandshake()
        if notify {
            onStateChange?(.disconnected)
        }
    }

    private func openUdpSocket() -> Bool {
        let fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
        guard fd >= 0 else { return false }

        var flags = fcntl(fd, F_GETFL, 0)
        flags |= O_NONBLOCK
        _ = fcntl(fd, F_SETFL, flags)

        var rcvBuf: Int32 = 2 * 1024 * 1024
        var sndBuf: Int32 = 1 * 1024 * 1024
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, socklen_t(MemoryLayout<Int32>.size))
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndBuf, socklen_t(MemoryLayout<Int32>.size))

        var addr = sockaddr_in()
        addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        addr.sin_family = sa_family_t(AF_INET)
        addr.sin_port = 0
        addr.sin_addr.s_addr = INADDR_ANY

        let bound = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                bind(fd, sa, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard bound == 0 else {
            close(fd)
            return false
        }

        var len = socklen_t(MemoryLayout<sockaddr_in>.size)
        _ = withUnsafeMutablePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                getsockname(fd, sa, &len)
            }
        }
        boundPort = UInt16(bigEndian: addr.sin_port)
        sockFd = fd
        syncFastTarget()

        let src = DispatchSource.makeReadSource(fileDescriptor: fd, queue: ioQueue)
        src.setEventHandler { [weak self] in
            self?.drainSocket()
        }
        src.resume()
        readSource = src
        return true
    }

    private func handleSignaling(_ msg: [String: Any]) {
        guard let type = msg["type"] as? String else { return }

        if type == "error" {
            let text = (msg["message"] as? String) ?? "Unknown signaling error"
            onStateChange?(.error(text))
            return
        }

        if type == "peer_matched" {
            roomId = (msg["roomId"] as? String) ?? ""
            let tokenHex = (msg["relayToken"] as? String) ?? ""
            relayToken = Data(hexString: tokenHex) ?? Data()
            let relayPort = UInt16((msg["relayUdpPort"] as? Int) ?? 3479)
            if let host = URL(string: relayWsUrl)?.host {
                relayAddr = STUNClient.resolveIPv4(host: host, port: relayPort)
            }
            peerCandidates.removeAll()
            punchActive = true
            punchStartMs = nowMs()
            lastPunchTxMs = 0
            onStateChange?(.connecting("Negotiating NAT traversal..."))
            sendRelayBind()
            gatherAndSendCandidates()
            return
        }

        if type == "candidate" {
            if let ip = msg["ip"] as? String, let portNum = msg["port"] as? Int, portNum > 0 && portNum < 65536 {
                peerCandidates.insert(Endpoint(ip: ip, port: UInt16(portNum)))
            }
            return
        }

        if type == "peer_left" {
            if !stopped {
                onStateChange?(.error("Host disconnected"))
                _stop(notify: false)
            }
        }
    }

    private func gatherAndSendCandidates() {
        let currentRoom = roomId
        let localPort = boundPort
        for ip in STUNClient.localIPv4Addresses() {
            signaling.send([
                "type": "candidate",
                "roomId": currentRoom,
                "candidateType": "local",
                "ip": ip,
                "port": Int(localPort)
            ])
        }
        DispatchQueue.global(qos: .utility).async { [weak self] in
            let pub = STUNClient.discoverPublicIPv4(stunHost: "stun.l.google.com", stunPort: 19302, timeoutMs: 1100)
                ?? STUNClient.discoverPublicIPv4(stunHost: "stun.cloudflare.com", stunPort: 3478, timeoutMs: 1100)
            self?.ioQueue.async {
                guard let self = self, !self.stopped, self.roomId == currentRoom else { return }
                if let pub = pub {
                    self.signaling.send([
                        "type": "candidate",
                        "roomId": currentRoom,
                        "candidateType": "reflexive",
                        "ip": pub.ip,
                        "port": Int(localPort)
                    ])
                }
                self.signaling.send(["type": "ready_punch", "roomId": currentRoom])
            }
        }
    }

    private func drainSocket() {
        guard sockFd >= 0 else { return }
        var buf = [UInt8](repeating: 0, count: 4096)
        while true {
            var from = sockaddr_in()
            var fromLen = socklen_t(MemoryLayout<sockaddr_in>.size)
            let n = withUnsafeMutablePointer(to: &from) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                    recvfrom(sockFd, &buf, buf.count, 0, sa, &fromLen)
                }
            }
            if n <= 0 { break }
            let packet = Data(buf[0..<n])
            if packet.count >= AetherConst.relayHeaderSize,
               packet[0] == AetherConst.relayMagic,
               packet[2] == AetherConst.relayData {
                let inner = Data(packet[AetherConst.relayHeaderSize..<packet.count])
                handleAetherPacket(inner, from: from, fromRelay: true)
            } else {
                handleAetherPacket(packet, from: from, fromRelay: false)
            }
        }
    }

    private func handleAetherPacket(_ pkt: Data, from: sockaddr_in, fromRelay: Bool) {
        guard pkt.count >= AetherConst.headerSize, let hdr = AetherHeader.decode(from: pkt) else { return }
        guard hdr.magic == AetherConst.magic, (hdr.versionFlags >> 4) == AetherConst.version else { return }
        let encrypted = (hdr.versionFlags & AetherConst.flagEncrypted) != 0

        if !encrypted {
            let body = Data(pkt[AetherConst.headerSize..<pkt.count])
            guard let pktType = AetherPacketType(rawValue: hdr.packetType) else { return }

            switch pktType {
            case .punch, .punchAck:
                guard body.count >= 16 else { return }
                let hdrBytes = Data(pkt[0..<AetherConst.headerSize])
                let tag = Data(body[0..<16])
                guard crypto.verifyPunchTag(header: hdrBytes, tag: tag) else { return }
                lastPeerRxMs = nowMs()
                if !fromRelay {
                    directPeerAddr = from
                    useRelay = false
                    punchActive = false
                }
                if pktType == .punch {
                    sendPunch(to: from, isAck: true, viaRelay: fromRelay)
                }
                if !handshakeStarted {
                    sendHello(to: from, viaRelay: fromRelay)
                }

            case .helloAck:
                guard !handshakeConfirmed, let ack = AetherHelloAck.decode(from: body) else { return }
                lastPeerRxMs = nowMs()
                if !fromRelay {
                    directPeerAddr = from
                    useRelay = false
                }
                stats.codec = ack.activeCodec
                stats.width = Int(ack.width)
                stats.height = Int(ack.height)
                stats.bitrateKbps = Int(ack.activeBitrateKbps)
                stats.gamepadSupported = ack.gamepadSupported

                if let confirmMac = crypto.processHelloAck(ack) {
                    sendPlain(type: .keyConfirm, body: confirmMac, to: from, viaRelay: fromRelay)
                    onStateChange?(.connecting("Verifying PIN & E2EE keys..."))
                } else {
                    onStateChange?(.error("Key agreement failed"))
                }

            case .keyConfirmAck:
                guard !handshakeConfirmed, body.count >= 32 else { return }
                if crypto.verifyHostConfirm(Data(body[0..<32])) {
                    handshakeConfirmed = true
                    lastPeerRxMs = nowMs()
                    lastFpsSampleMs = nowMs()
                    syncFastTarget()
                    stats.pathLabel = useRelay ? "Relay" : "P2P"
                    onStateChange?(.streaming(useRelay ? "E2EE Relay" : "Direct P2P"))
                    onStatsUpdate?(stats)
                    requestKeyframe()
                } else {
                    onStateChange?(.error("Wrong pairing PIN or authentication failed"))
                    _stop(notify: false)
                }

            default:
                break
            }
            return
        }

        // Encrypted packet
        guard let (openHdr, plain) = crypto.openPacket(pkt) else { return }
        lastPeerRxMs = nowMs()
        if !fromRelay && useRelay {
            directPeerAddr = from
            useRelay = false
            syncFastTarget()
            stats.pathLabel = "P2P"
            onStateChange?(.streaming("Direct P2P"))
        }

        guard let pktType = AetherPacketType(rawValue: openHdr.packetType) else { return }
        switch pktType {
        case .videoFrag:
            handleVideoFrag(plain, isParity: false)
        case .videoFec:
            handleVideoFrag(plain, isParity: true)
        case .audioFrame:
            handleAudioFrame(plain)
        case .ping:
            guard plain.count >= 8 else { return }
            let sendTsUs = plain.readUInt64LE(at: 0)
            var pong = Data(capacity: 16)
            pong.appendLE(sendTsUs)
            let total = completedFrameCount + droppedFrameCount
            let lossPct = total > 0 ? (Double(droppedFrameCount) * 100.0 / Double(total)) : 0.0
            pong.appendLE(UInt16(min(65535, max(0, Int(lossPct * 100.0)))))
            pong.appendLE(UInt16(0))
            pong.appendLE(UInt16(stats.fps))
            pong.appendLE(UInt16(0))
            if let wire = crypto.sealPacket(type: .pong, relayed: useRelay, payload: pong) {
                sendWireToPeer(wire, forceRelay: useRelay)
            }
        case .pong:
            guard plain.count >= 8 else { return }
            let echo = plain.readUInt64LE(at: 0)
            let now = nowUs()
            if now > echo {
                stats.rttMs = Int((now - echo) / 1000)
                onStatsUpdate?(stats)
            }
        case .disconnect:
            onStateChange?(.error("Host closed the session"))
            _stop(notify: false)
        default:
            break
        }
    }

    private func handleVideoFrag(_ plain: Data, isParity: Bool) {
        guard let frag = AetherVideoFrag.decode(from: plain) else { return }
        if frag.fragCount == 0 || frag.fragCount > 2048 { return }

        if !isParity {
            lastEncodeMs = (lastEncodeMs == 0) ? frag.encodeMs : (lastEncodeMs * 0.75 + frag.encodeMs * 0.25)
            stats.encodeMs = lastEncodeMs
        }

        let pf: PendingVideoFrame
        if let existing = pendingFrames[frag.frameId] {
            pf = existing
        } else {
            // Aggressive 35ms stale-frame drop (was 120ms) — FEC handles single-shard losses immediately
            let now = CFAbsoluteTimeGetCurrent()
            for (fid, old) in pendingFrames where now - old.createdAt > 0.035 {
                pendingFrames.removeValue(forKey: fid)
                droppedFrameCount += 1
                requestKeyframe()
            }
            pf = PendingVideoFrame(frag: frag)
            pendingFrames[frag.frameId] = pf
        }

        let result = isParity ? pf.insertFecParity(frag) : pf.insertData(frag)
        if let assembled = result {
            pendingFrames.removeValue(forKey: frag.frameId)
            completedFrameCount += 1
            if assembled.fecRecovered {
                fecRecoveredCount += 1
                stats.fecRecovered = fecRecoveredCount
            }
            onVideoFrame?(VideoFrameEvent(
                frameId: pf.frameId,
                codec: pf.codec,
                isKeyframe: pf.isKeyframe,
                data: assembled.data,
                captureTsMs: pf.captureTsMs,
                encodeMs: pf.encodeMs
            ))
        }
    }

    private func handleAudioFrame(_ plain: Data) {
        guard plain.count > AetherConst.audioHeaderSize else { return }
        let sampleRate = Int(plain.readUInt16LE(at: 8)) * 100
        let channels = Int(plain[plain.startIndex + 10])
        let frameMs = Int(plain[plain.startIndex + 11])
        let opusData = Data(plain[(plain.startIndex + AetherConst.audioHeaderSize)..<plain.endIndex])
        onAudioFrame?(AudioFrameEvent(sampleRate: sampleRate, channels: channels, frameMs: frameMs, opusData: opusData))
    }

    private func startMaintenanceTimer() {
        let timer = DispatchSource.makeTimerSource(queue: ioQueue)
        timer.schedule(deadline: .now() + .milliseconds(40), repeating: .milliseconds(40))
        timer.setEventHandler { [weak self] in
            self?.tickMaintenance()
        }
        timer.resume()
        maintTimer = timer
    }

    private func tickMaintenance() {
        guard !stopped else { return }
        let now = nowMs()

        if !relayToken.isEmpty, relayAddr != nil, now - lastRelayBindMs > 5000 {
            sendRelayBind()
        }

        if punchActive && !handshakeConfirmed && now - lastPunchTxMs >= 120 {
            lastPunchTxMs = now
            for ep in peerCandidates {
                if let sin = STUNClient.resolveIPv4(host: ep.ip, port: ep.port) {
                    sendPunch(to: sin, isAck: false, viaRelay: false)
                }
            }
            if let direct = directOverride, let sin = STUNClient.resolveIPv4(host: direct.ip, port: direct.port) {
                sendPunch(to: sin, isAck: false, viaRelay: false)
            }
            if now - punchStartMs > 2500 && directPeerAddr == nil && relayAddr != nil && !relayToken.isEmpty {
                useRelay = true
                syncFastTarget()
                if let ra = relayAddr {
                    sendPunch(to: ra, isAck: false, viaRelay: true)
                    if !handshakeStarted || now - lastHelloTxMs > 2000 {
                        sendHello(to: ra, viaRelay: true)
                    }
                }
            }
        } else if handshakeStarted && !handshakeConfirmed && now - lastHelloTxMs > 2000 {
            if useRelay, let ra = relayAddr {
                sendHello(to: ra, viaRelay: true)
            } else if let dp = directPeerAddr {
                sendHello(to: dp, viaRelay: false)
            }
        }

        if handshakeConfirmed {
            if now - lastPingTxMs >= 500 {
                lastPingTxMs = now
                var ping = Data(capacity: 8)
                ping.appendLE(nowUs())
                if let wire = crypto.sealPacket(type: .ping, relayed: useRelay, payload: ping) {
                    sendWireToPeer(wire, forceRelay: useRelay)
                }
            }
            if now - lastFpsSampleMs >= 1000 {
                let elapsed = max(1, Double(now - lastFpsSampleMs) / 1000.0)
                stats.fps = Int(Double(completedFrameCount) / elapsed)
                let total = completedFrameCount + droppedFrameCount
                stats.lossPercent = total > 0 ? (Double(droppedFrameCount) * 100.0 / Double(total)) : 0.0
                stats.pathLabel = useRelay ? "Relay" : "P2P"
                completedFrameCount = 0
                droppedFrameCount = 0
                lastFpsSampleMs = now
                onStatsUpdate?(stats)
            }
            // Auto-reconnect on transient network drop
            if now - lastPeerRxMs > 4500 {
                onStateChange?(.connecting("Connection lost — reconnecting..."))
                let code = hostCode
                let p = pin
                let direct = directOverride.map { "\($0.ip):\($0.port)" } ?? ""
                let cfg = settings
                _start(hostCode: code, pin: p, directAddress: direct, settings: cfg)
            }
        }
    }

    private func sendRelayBind() {
        guard let ra = relayAddr, relayToken.count == AetherConst.relayTokenSize else { return }
        var hdr = Data(capacity: AetherConst.relayHeaderSize)
        hdr.append(AetherConst.relayMagic)
        hdr.append(AetherConst.version)
        hdr.append(AetherConst.relayBind)
        hdr.append(AetherConst.roleClient)
        hdr.append(relayToken)
        sendRaw(hdr, to: ra)
        lastRelayBindMs = nowMs()
    }

    private func sendPunch(to dst: sockaddr_in, isAck: Bool, viaRelay: Bool) {
        let hdr = AetherHeader(
            versionFlags: (AetherConst.version << 4) | (viaRelay ? AetherConst.flagRelayed : 0),
            packetType: (isAck ? AetherPacketType.punchAck : .punch).rawValue,
            direction: AetherConst.dirClientToHost,
            seq: 0,
            sessionId: 0
        )
        let hdrData = hdr.encoded()
        var pkt = hdrData
        pkt.append(crypto.punchTag(for: hdrData))
        if viaRelay {
            sendViaRelay(pkt)
        } else {
            sendRaw(pkt, to: dst)
        }
    }

    private func sendHello(to dst: sockaddr_in, viaRelay: Bool) {
        let body: Data
        if let cached = lastHelloPayload, handshakeStarted {
            body = cached
        } else {
            body = crypto.buildHelloPayload(
                codec: settings.preferredCodec,
                fps: UInt8(min(120, max(30, settings.targetFps))),
                maxWidth: 1920,
                maxHeight: 1080,
                bitrateKbps: UInt32(settings.targetBitrateMbps * 1000)
            )
            lastHelloPayload = body
            handshakeStarted = true
        }
        lastHelloTxMs = nowMs()
        sendPlain(type: .hello, body: body, to: dst, viaRelay: viaRelay)
    }

    private func sendPlain(type: AetherPacketType, body: Data, to dst: sockaddr_in, viaRelay: Bool) {
        let hdr = AetherHeader(
            versionFlags: (AetherConst.version << 4) | (viaRelay ? AetherConst.flagRelayed : 0),
            packetType: type.rawValue,
            direction: AetherConst.dirClientToHost,
            seq: 0,
            sessionId: 0
        )
        var pkt = hdr.encoded()
        pkt.append(body)
        if viaRelay {
            sendViaRelay(pkt)
        } else {
            sendRaw(pkt, to: dst)
        }
    }

    private func sendWireToPeer(_ wire: Data, forceRelay: Bool) {
        if forceRelay {
            sendViaRelay(wire)
        } else if let dp = directPeerAddr {
            sendRaw(wire, to: dp)
        }
    }

    private func sendViaRelay(_ payload: Data) {
        guard let ra = relayAddr, relayToken.count == AetherConst.relayTokenSize else { return }
        var wrapped = Data(capacity: AetherConst.relayHeaderSize + payload.count)
        wrapped.append(AetherConst.relayMagic)
        wrapped.append(AetherConst.version)
        wrapped.append(AetherConst.relayData)
        wrapped.append(AetherConst.roleClient)
        wrapped.append(relayToken)
        wrapped.append(payload)
        sendRaw(wrapped, to: ra)
    }

    private func syncFastTarget() {
        peerTargetLock.lock()
        fastFd = sockFd
        fastDirectPeer = directPeerAddr
        fastRelayAddr = relayAddr
        fastRelayToken = relayToken
        fastUseRelay = useRelay
        peerTargetLock.unlock()
    }

    private func sendRaw(_ data: Data, to dst: sockaddr_in) {
        Self.sendRaw(data, to: dst, fd: sockFd)
    }

    private static func sendRaw(_ data: Data, to dst: sockaddr_in, fd: Int32) {
        guard fd >= 0 else { return }
        var dstCopy = dst
        data.withUnsafeBytes { raw in
            guard let ptr = raw.baseAddress else { return }
            _ = withUnsafePointer(to: &dstCopy) { dPtr in
                dPtr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                    sendto(fd, ptr, data.count, 0, sa, socklen_t(MemoryLayout<sockaddr_in>.size))
                }
            }
        }
    }

    private func nowMs() -> UInt64 {
        UInt64(DispatchTime.now().uptimeNanoseconds / 1_000_000)
    }

    private func nowUs() -> UInt64 {
        UInt64(DispatchTime.now().uptimeNanoseconds / 1_000)
    }
}
