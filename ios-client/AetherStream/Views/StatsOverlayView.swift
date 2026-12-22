import SwiftUI

struct StatsOverlayView: View {
    let stats: StreamStats
    let controllerName: String?

    var body: some View {
        ScrollView(.horizontal, showsIndicators: false) {
            HStack(spacing: 10) {
                statBadge(label: "ENC", value: String(format: "%.1fms", stats.encodeMs), tint: encodeColor)
                statBadge(label: "PING", value: "\(stats.rttMs)ms", tint: pingColor)
                statBadge(label: "DEC", value: String(format: "%.1fms", stats.decodeMs), tint: decodeColor)
                statBadge(label: "FPS", value: "\(stats.fps)", tint: .cyan)
                statBadge(label: "LOSS", value: String(format: "%.1f%%", stats.lossPercent), tint: stats.lossPercent > 2 ? .orange : .green)
                if stats.fecRecovered > 0 {
                    statBadge(label: "FEC", value: "\(stats.fecRecovered)", tint: .mint)
                }
                statBadge(label: "RATE", value: String(format: "%.1fM", Double(stats.bitrateKbps) / 1000.0), tint: .white)
                statBadge(label: "PATH", value: stats.pathLabel, tint: stats.pathLabel == "P2P" ? .green : .yellow)
                if stats.width > 0 {
                    statBadge(label: "RES", value: "\(stats.width)×\(stats.height) \(stats.codec.displayName)", tint: .white.opacity(0.85))
                }
                if let name = controllerName {
                    statBadge(label: "PAD", value: name, tint: .mint)
                }
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 6)
        }
        .background(.black.opacity(0.62), in: Capsule())
        .overlay(Capsule().stroke(.white.opacity(0.14), lineWidth: 1))
    }

    private var encodeColor: Color {
        if stats.encodeMs < 6.0 { return .green }
        if stats.encodeMs < 12.0 { return .yellow }
        return .orange
    }

    private var decodeColor: Color {
        if stats.decodeMs < 5.0 { return .green }
        if stats.decodeMs < 10.0 { return .yellow }
        return .orange
    }

    private var pingColor: Color {
        if stats.rttMs < 35 { return .green }
        if stats.rttMs < 80 { return .yellow }
        return .red
    }

    private func statBadge(label: String, value: String, tint: Color) -> some View {
        HStack(spacing: 3) {
            Text(label)
                .font(.system(size: 9, weight: .bold, design: .monospaced))
                .foregroundColor(.white.opacity(0.55))
            Text(value)
                .font(.system(size: 11, weight: .semibold, design: .monospaced))
                .foregroundColor(tint)
        }
    }
}
