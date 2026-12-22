import Foundation

enum AetherConst {
    static let magic: UInt8 = 0xAE
    static let relayMagic: UInt8 = 0xAF
    static let version: UInt8 = 1

    static let flagEncrypted: UInt8 = 0x01
    static let flagRelayed: UInt8 = 0x02

    static let dirHostToClient: UInt8 = 0x01
    static let dirClientToHost: UInt8 = 0x02

    static let headerSize = 16
    static let tagSize = 16
    static let relayHeaderSize = 16
    static let relayTokenSize = 12
    static let maxUdpPayload = 1200
    static let videoFragHeaderSize = 20
    static let videoFragMtu = maxUdpPayload - headerSize - tagSize - videoFragHeaderSize
    static let audioHeaderSize = 12

    static let relayBind: UInt8 = 0x01
    static let relayData: UInt8 = 0x02
    static let relayEchoReq: UInt8 = 0x03
    static let relayEchoResp: UInt8 = 0x04

    static let roleHost: UInt8 = 0x01
    static let roleClient: UInt8 = 0x02
}

enum AetherPacketType: UInt8 {
    case punch = 0x01
    case punchAck = 0x02

    case hello = 0x10
    case helloAck = 0x11
    case keyConfirm = 0x12
    case keyConfirmAck = 0x13

    case videoFrag = 0x20
    case audioFrame = 0x21
    case videoFec = 0x22

    case inputEvent = 0x30

    case ping = 0x40
    case pong = 0x41
    case nack = 0x42
    case keyframeReq = 0x43
    case bitrateCtrl = 0x44
    case cursorInfo = 0x45
    case disconnect = 0x4F
}

enum AetherCodec: UInt8, CaseIterable, Identifiable, Codable {
    case h264 = 1
    case hevc = 2

    var id: UInt8 { rawValue }
    var displayName: String {
        switch self {
        case .h264: return "H.264"
        case .hevc: return "HEVC"
        }
    }
}

enum AetherInputType: UInt8 {
    case mouseAbs = 1
    case mouseRel = 2
    case mouseBtn = 3
    case mouseWheel = 4
    case key = 5
    case hotkey = 6
    case gamepad = 7
    case textUtf8 = 8
}

enum AetherHotkeyId: UInt8, CaseIterable, Identifiable {
    case win = 1
    case altTab = 2
    case esc = 3
    case ctrlAltDel = 4
    case winD = 5
    case altF4 = 6

    var id: UInt8 { rawValue }
    var label: String {
        switch self {
        case .win: return "Win"
        case .altTab: return "Alt+Tab"
        case .esc: return "Esc"
        case .ctrlAltDel: return "CAD"
        case .winD: return "Win+D"
        case .altF4: return "Alt+F4"
        }
    }
}

enum AetherMouseButton: UInt8 {
    case left = 1
    case right = 2
    case middle = 3
}

struct AetherGamepadButtons: OptionSet {
    let rawValue: UInt16
    static let dpadUp = AetherGamepadButtons(rawValue: 0x0001)
    static let dpadDown = AetherGamepadButtons(rawValue: 0x0002)
    static let dpadLeft = AetherGamepadButtons(rawValue: 0x0004)
    static let dpadRight = AetherGamepadButtons(rawValue: 0x0008)
    static let start = AetherGamepadButtons(rawValue: 0x0010)
    static let back = AetherGamepadButtons(rawValue: 0x0020)
    static let leftThumb = AetherGamepadButtons(rawValue: 0x0040)
    static let rightThumb = AetherGamepadButtons(rawValue: 0x0080)
    static let leftShoulder = AetherGamepadButtons(rawValue: 0x0100)
    static let rightShoulder = AetherGamepadButtons(rawValue: 0x0200)
    static let guide = AetherGamepadButtons(rawValue: 0x0400)
    static let a = AetherGamepadButtons(rawValue: 0x1000)
    static let b = AetherGamepadButtons(rawValue: 0x2000)
    static let x = AetherGamepadButtons(rawValue: 0x4000)
    static let y = AetherGamepadButtons(rawValue: 0x8000)
}

struct AetherGamepadState: Equatable {
    var buttons: UInt16 = 0
    var leftTrigger: UInt8 = 0
    var rightTrigger: UInt8 = 0
    var thumbLX: Int16 = 0
    var thumbLY: Int16 = 0
    var thumbRX: Int16 = 0
    var thumbRY: Int16 = 0

    func encoded() -> Data {
        var d = Data(capacity: 12)
        d.appendLE(buttons)
        d.append(leftTrigger)
        d.append(rightTrigger)
        d.appendLE(thumbLX)
        d.appendLE(thumbLY)
        d.appendLE(thumbRX)
        d.appendLE(thumbRY)
        return d
    }
}

struct AetherHeader {
    var magic: UInt8 = AetherConst.magic
    var versionFlags: UInt8
    var packetType: UInt8
    var direction: UInt8
    var seq: UInt64
    var sessionId: UInt32

    func encoded() -> Data {
        var d = Data(capacity: AetherConst.headerSize)
        d.append(magic)
        d.append(versionFlags)
        d.append(packetType)
        d.append(direction)
        d.appendLE(seq)
        d.appendLE(sessionId)
        return d
    }

    static func decode(from data: Data) -> AetherHeader? {
        guard data.count >= AetherConst.headerSize else { return nil }
        let base = data.startIndex
        return AetherHeader(
            magic: data[base],
            versionFlags: data[base + 1],
            packetType: data[base + 2],
            direction: data[base + 3],
            seq: data.readUInt64LE(at: 4),
            sessionId: data.readUInt32LE(at: 12)
        )
    }
}

struct AetherHelloAck {
    let pubKey: Data
    let nonce: Data
    let activeCodec: AetherCodec
    let activeFps: UInt8
    let width: UInt16
    let height: UInt16
    let activeBitrateKbps: UInt32
    let gamepadSupported: Bool

    static func decode(from data: Data) -> AetherHelloAck? {
        guard data.count >= 78 else { return nil }
        let s = data.startIndex
        let pub = Data(data[s..<(s + 32)])
        let nonce = Data(data[(s + 32)..<(s + 64)])
        let codec = AetherCodec(rawValue: data[s + 64]) ?? .h264
        let fps = data[s + 65]
        let w = data.readUInt16LE(at: 66)
        let h = data.readUInt16LE(at: 68)
        let br = data.readUInt32LE(at: 70)
        let gp = data[s + 74] != 0
        return AetherHelloAck(
            pubKey: pub,
            nonce: nonce,
            activeCodec: codec,
            activeFps: fps,
            width: w,
            height: h,
            activeBitrateKbps: br,
            gamepadSupported: gp
        )
    }
}

struct AetherVideoFrag {
    let frameId: UInt32
    let fragIndex: UInt16
    let fragCount: UInt16
    let captureTsMs: UInt32
    let encodeUsX10: UInt16
    let flags: UInt8
    let codec: AetherCodec
    let fecGroupSize: UInt8
    let fecGroupIdx: UInt8
    let payload: Data

    var isKeyframe: Bool { (flags & 0x01) != 0 }
    var isIntraRefresh: Bool { (flags & 0x08) != 0 }
    var encodeMs: Double { Double(encodeUsX10) / 100.0 }

    static func decode(from data: Data) -> AetherVideoFrag? {
        guard data.count >= AetherConst.videoFragHeaderSize else { return nil }
        let frameId = data.readUInt32LE(at: 0)
        let fragIndex = data.readUInt16LE(at: 4)
        let fragCount = data.readUInt16LE(at: 6)
        let ts = data.readUInt32LE(at: 8)
        let encodeUsX10 = data.readUInt16LE(at: 12)
        let flags = data[data.startIndex + 14]
        let codec = AetherCodec(rawValue: data[data.startIndex + 15]) ?? .h264
        let plen = Int(data.readUInt16LE(at: 16))
        let fecGroupSize = data[data.startIndex + 18]
        let fecGroupIdx = data[data.startIndex + 19]
        guard data.count >= AetherConst.videoFragHeaderSize + plen else { return nil }
        let start = data.startIndex + AetherConst.videoFragHeaderSize
        let payload = Data(data[start..<(start + plen)])
        return AetherVideoFrag(
            frameId: frameId,
            fragIndex: fragIndex,
            fragCount: fragCount,
            captureTsMs: ts,
            encodeUsX10: encodeUsX10,
            flags: flags,
            codec: codec,
            fecGroupSize: fecGroupSize,
            fecGroupIdx: fecGroupIdx,
            payload: payload
        )
    }
}

extension Data {
    mutating func appendLE<T: FixedWidthInteger>(_ value: T) {
        var v = value.littleEndian
        Swift.withUnsafeBytes(of: &v) { append(contentsOf: $0) }
    }

    func readUInt16LE(at offset: Int) -> UInt16 {
        let s = startIndex + offset
        return UInt16(self[s]) | (UInt16(self[s + 1]) << 8)
    }

    func readUInt32LE(at offset: Int) -> UInt32 {
        let s = startIndex + offset
        return UInt32(self[s])
            | (UInt32(self[s + 1]) << 8)
            | (UInt32(self[s + 2]) << 16)
            | (UInt32(self[s + 3]) << 24)
    }

    func readUInt64LE(at offset: Int) -> UInt64 {
        let lo = UInt64(readUInt32LE(at: offset))
        let hi = UInt64(readUInt32LE(at: offset + 4))
        return lo | (hi << 32)
    }

    init?(hexString: String) {
        let clean = hexString.trimmingCharacters(in: .whitespacesAndNewlines)
        guard clean.count % 2 == 0 else { return nil }
        var bytes = [UInt8]()
        bytes.reserveCapacity(clean.count / 2)
        var idx = clean.startIndex
        while idx < clean.endIndex {
            let next = clean.index(idx, offsetBy: 2)
            guard let byte = UInt8(clean[idx..<next], radix: 16) else { return nil }
            bytes.append(byte)
            idx = next
        }
        self.init(bytes)
    }
}
