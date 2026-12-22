import Foundation

enum TouchMode: String, CaseIterable, Identifiable, Codable {
    case touchpad
    case directTouch

    var id: String { rawValue }
    var displayName: String {
        switch self {
        case .touchpad: return "Touchpad"
        case .directTouch: return "Direct Touch"
        }
    }
}

struct SavedHost: Identifiable, Codable, Equatable {
    var id: UUID = UUID()
    var name: String
    var hostCode: String
    var pin: String
    var directAddress: String = "" // optional ip:port for direct LAN/WAN
    var lastConnected: Date?
}

struct StreamSettings: Codable, Equatable {
    var relayWsUrl: String = "ws://192.168.1.100:8080"
    var preferredCodec: AetherCodec = .h264
    var targetFps: Int = 60
    var targetBitrateMbps: Int = 15
    var touchMode: TouchMode = .touchpad
    var showVirtualGamepad: Bool = false
    var gamepadOpacity: Double = 0.65
    var gamepadScale: Double = 1.0
    var showStatsOverlay: Bool = true
    var touchSensitivity: Double = 1.35
}

struct StreamStats: Equatable {
    var rttMs: Int = 0
    var encodeMs: Double = 0.0
    var decodeMs: Double = 0.0
    var fps: Int = 0
    var lossPercent: Double = 0.0
    var fecRecovered: Int = 0
    var bitrateKbps: Int = 0
    var width: Int = 0
    var height: Int = 0
    var codec: AetherCodec = .h264
    var pathLabel: String = "Connecting"
    var gamepadSupported: Bool = false
}

enum ConnectionState: Equatable {
    case disconnected
    case connecting(String)
    case streaming(String)
    case error(String)
}

@MainActor
final class AppStore: ObservableObject {
    @Published var hosts: [SavedHost] = [] {
        didSet { persistHosts() }
    }
    @Published var settings: StreamSettings = StreamSettings() {
        didSet { persistSettings() }
    }

    private let hostsKey = "aetherstream.hosts.v1"
    private let settingsKey = "aetherstream.settings.v1"

    init() {
        if let data = UserDefaults.standard.data(forKey: hostsKey),
           let decoded = try? JSONDecoder().decode([SavedHost].self, from: data) {
            hosts = decoded
        }
        if let data = UserDefaults.standard.data(forKey: settingsKey),
           let decoded = try? JSONDecoder().decode(StreamSettings.self, from: data) {
            settings = decoded
        }
    }

    func upsertHost(_ host: SavedHost) {
        if let idx = hosts.firstIndex(where: {
            (!host.hostCode.isEmpty && $0.hostCode.uppercased() == host.hostCode.uppercased())
                || (!host.directAddress.isEmpty && $0.directAddress == host.directAddress)
        }) {
            hosts[idx] = host
        } else {
            hosts.insert(host, at: 0)
        }
    }

    func removeHosts(at offsets: IndexSet) {
        hosts.remove(atOffsets: offsets)
    }

    private func persistHosts() {
        if let data = try? JSONEncoder().encode(hosts) {
            UserDefaults.standard.set(data, forKey: hostsKey)
        }
    }

    private func persistSettings() {
        if let data = try? JSONEncoder().encode(settings) {
            UserDefaults.standard.set(data, forKey: settingsKey)
        }
    }
}
