import CryptoKit
import Foundation

final class ReplayWindow {
    private var initialized = false
    private var maxSeq: UInt64 = 0
    private var maskLo: UInt64 = 0
    private var maskHi: UInt64 = 0

    func reset() {
        initialized = false
        maxSeq = 0
        maskLo = 0
        maskHi = 0
    }

    func wouldAccept(_ seq: UInt64) -> Bool {
        guard seq != 0 else { return false }
        if !initialized { return true }
        if seq > maxSeq { return true }
        let diff = maxSeq - seq
        guard diff < 128 else { return false }
        if diff < 64 {
            return (maskLo & (1 << diff)) == 0
        }
        return (maskHi & (1 << (diff - 64))) == 0
    }

    func accept(_ seq: UInt64) {
        if !initialized {
            initialized = true
            maxSeq = seq
            maskLo = 1
            maskHi = 0
            return
        }
        if seq > maxSeq {
            let shift = seq - maxSeq
            if shift >= 128 {
                maskLo = 1
                maskHi = 0
            } else if shift >= 64 {
                maskHi = maskLo << (shift - 64)
                maskLo = 1
            } else {
                maskHi = (maskHi << shift) | (maskLo >> (64 - shift))
                maskLo = (maskLo << shift) | 1
            }
            maxSeq = seq
        } else {
            let diff = maxSeq - seq
            if diff < 64 {
                maskLo |= (1 << diff)
            } else if diff < 128 {
                maskHi |= (1 << (diff - 64))
            }
        }
    }
}

final class ClientCryptoSession {
    private var hostCode = ""
    private var pinKey = SymmetricKey(size: .bits256)
    private var clientPriv: Curve25519.KeyAgreement.PrivateKey?
    private var clientNonce = Data()
    private var transcriptHash = Data()
    private var h2cKey: SymmetricKey?
    private var c2hKey: SymmetricKey?
    private var confirmKey: SymmetricKey?
    private let txLock = NSLock()
    private let rxLock = NSLock()
    private let stateLock = NSLock()

    private(set) var sessionId: UInt32 = 0
    private var sendSeq: UInt64 = 1
    private let replay = ReplayWindow()
    private var _established = false

    var isEstablished: Bool {
        stateLock.lock()
        defer { stateLock.unlock() }
        return _established
    }

    func configure(hostCode: String, pin: String) {
        self.hostCode = hostCode.uppercased()
        let salt = Data("aether-pin-v1:\(self.hostCode)".utf8)
        let ikm = SymmetricKey(data: Data(pin.utf8))
        pinKey = HKDF<SHA256>.deriveKey(
            inputKeyMaterial: ikm,
            salt: salt,
            info: Data("pin-auth".utf8),
            outputByteCount: 32
        )
        resetHandshake()
    }

    func resetHandshake() {
        stateLock.lock()
        txLock.lock()
        rxLock.lock()
        clientPriv = nil
        clientNonce = Data()
        transcriptHash = Data()
        h2cKey = nil
        c2hKey = nil
        confirmKey = nil
        sessionId = 0
        sendSeq = 1
        replay.reset()
        _established = false
        rxLock.unlock()
        txLock.unlock()
        stateLock.unlock()
    }

    func punchTag(for header: Data) -> Data {
        let mac = HMAC<SHA256>.authenticationCode(for: header, using: pinKey)
        return Data(mac.prefix(16))
    }

    func verifyPunchTag(header: Data, tag: Data) -> Bool {
        let expected = punchTag(for: header)
        return constantTimeEqual(expected, tag)
    }

    func buildHelloPayload(codec: AetherCodec, fps: UInt8, maxWidth: UInt16, maxHeight: UInt16, bitrateKbps: UInt32) -> Data {
        resetHandshake()
        let priv = Curve25519.KeyAgreement.PrivateKey()
        clientPriv = priv
        var nonceBytes = [UInt8](repeating: 0, count: 32)
        _ = SecRandomCopyBytes(kSecRandomDefault, nonceBytes.count, &nonceBytes)
        clientNonce = Data(nonceBytes)

        var out = Data(capacity: 74)
        out.append(priv.publicKey.rawRepresentation)
        out.append(clientNonce)
        out.append(codec.rawValue)
        out.append(fps)
        out.appendLE(maxWidth)
        out.appendLE(maxHeight)
        out.appendLE(bitrateKbps)
        return out
    }

    func processHelloAck(_ ack: AetherHelloAck) -> Data? {
        guard let priv = clientPriv,
              let peerPub = try? Curve25519.KeyAgreement.PublicKey(rawRepresentation: ack.pubKey),
              let shared = try? priv.sharedSecretFromKeyAgreement(with: peerPub) else {
            return nil
        }

        // Transcript hash = SHA256(hostCode || cPub || cNonce || hPub || hNonce)
        var transcript = Data()
        transcript.append(Data(hostCode.utf8))
        transcript.append(priv.publicKey.rawRepresentation)
        transcript.append(clientNonce)
        transcript.append(ack.pubKey)
        transcript.append(ack.nonce)
        transcriptHash = Data(SHA256.hash(data: transcript))

        // salt = pinKey || transcriptHash
        var salt = Data()
        pinKey.withUnsafeBytes { salt.append(contentsOf: $0) }
        salt.append(transcriptHash)

        let prk = shared.withUnsafeBytes { sharedPtr -> SymmetricKey in
            let extracted = HKDF<SHA256>.extract(inputKeyMaterial: SymmetricKey(data: Data(sharedPtr)), salt: salt)
            return SymmetricKey(data: Data(extracted))
        }

        h2cKey = HKDF<SHA256>.expand(pseudoRandomKey: prk, info: Data("h2c-key".utf8), outputByteCount: 32)
        c2hKey = HKDF<SHA256>.expand(pseudoRandomKey: prk, info: Data("c2h-key".utf8), outputByteCount: 32)
        confirmKey = HKDF<SHA256>.expand(pseudoRandomKey: prk, info: Data("confirm".utf8), outputByteCount: 32)

        let sidKey = HKDF<SHA256>.expand(pseudoRandomKey: prk, info: Data("session-id".utf8), outputByteCount: 4)
        sessionId = sidKey.withUnsafeBytes { ptr in
            Data(ptr).readUInt32LE(at: 0)
        }

        guard let cKey = confirmKey else { return nil }
        var msg = Data("client".utf8)
        msg.append(transcriptHash)
        let mac = HMAC<SHA256>.authenticationCode(for: msg, using: cKey)
        return Data(mac)
    }

    func verifyHostConfirm(_ hostConfirm: Data) -> Bool {
        guard hostConfirm.count == 32, let cKey = confirmKey else { return false }
        var msg = Data("host".utf8)
        msg.append(transcriptHash)
        let expected = Data(HMAC<SHA256>.authenticationCode(for: msg, using: cKey))
        guard constantTimeEqual(expected, hostConfirm) else {
            resetHandshake()
            return false
        }
        stateLock.lock()
        txLock.lock()
        rxLock.lock()
        _established = true
        sendSeq = 1
        replay.reset()
        rxLock.unlock()
        txLock.unlock()
        stateLock.unlock()
        return true
    }

    func sealPacket(type: AetherPacketType, relayed: Bool, payload: Data) -> Data? {
        txLock.lock()
        guard let key = c2hKey else {
            txLock.unlock()
            return nil
        }
        let seq = sendSeq
        sendSeq += 1
        let sid = sessionId
        txLock.unlock()

        let flags = AetherConst.flagEncrypted | (relayed ? AetherConst.flagRelayed : 0)
        let hdr = AetherHeader(
            versionFlags: (AetherConst.version << 4) | flags,
            packetType: type.rawValue,
            direction: AetherConst.dirClientToHost,
            seq: seq,
            sessionId: sid
        )
        let hdrData = hdr.encoded()
        guard let nonce = makeNonce(direction: hdr.direction, seq: seq),
              let sealed = try? ChaChaPoly.seal(payload, using: key, nonce: nonce, authenticating: hdrData) else {
            return nil
        }

        var wire = Data(capacity: hdrData.count + sealed.ciphertext.count + sealed.tag.count)
        wire.append(hdrData)
        wire.append(sealed.ciphertext)
        wire.append(sealed.tag)
        return wire
    }

    func openPacket(_ wire: Data) -> (AetherHeader, Data)? {
        rxLock.lock()
        defer { rxLock.unlock() }
        guard let key = h2cKey else { return nil }
        guard wire.count >= AetherConst.headerSize + AetherConst.tagSize,
              let hdr = AetherHeader.decode(from: wire) else {
            return nil
        }
        guard hdr.magic == AetherConst.magic,
              (hdr.versionFlags >> 4) == AetherConst.version,
              (hdr.versionFlags & AetherConst.flagEncrypted) != 0,
              hdr.direction == AetherConst.dirHostToClient,
              hdr.sessionId == sessionId,
              replay.wouldAccept(hdr.seq) else {
            return nil
        }

        let start = wire.startIndex
        let hdrData = Data(wire[start..<(start + AetherConst.headerSize)])
        let ctStart = start + AetherConst.headerSize
        let tagStart = wire.endIndex - AetherConst.tagSize
        let ct = wire[ctStart..<tagStart]
        let tag = wire[tagStart..<wire.endIndex]

        guard let nonce = makeNonce(direction: hdr.direction, seq: hdr.seq),
              let box = try? ChaChaPoly.SealedBox(nonce: nonce, ciphertext: ct, tag: tag),
              let pt = try? ChaChaPoly.open(box, using: key, authenticating: hdrData) else {
            return nil
        }

        replay.accept(hdr.seq)
        return (hdr, pt)
    }

    private func makeNonce(direction: UInt8, seq: UInt64) -> ChaChaPoly.Nonce? {
        var bytes = Data(capacity: 12)
        bytes.append(direction)
        bytes.append(0)
        bytes.append(0)
        bytes.append(0)
        bytes.appendLE(seq)
        return try? ChaChaPoly.Nonce(data: bytes)
    }

    private func constantTimeEqual(_ a: Data, _ b: Data) -> Bool {
        guard a.count == b.count else { return false }
        var diff: UInt8 = 0
        for (x, y) in zip(a, b) {
            diff |= x ^ y
        }
        return diff == 0
    }
}
