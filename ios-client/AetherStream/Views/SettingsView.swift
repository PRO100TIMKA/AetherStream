import SwiftUI

struct SettingsView: View {
    @Binding var settings: StreamSettings
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        NavigationStack {
            Form {
                Section("Signaling & Relay (WAN)") {
                    TextField("ws://host:8080 or wss://relay.example.com", text: $settings.relayWsUrl)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                        .keyboardType(.URL)
                }

                Section("Video Stream") {
                    Picker("Codec", selection: $settings.preferredCodec) {
                        ForEach(AetherCodec.allCases) { c in
                            Text(c.displayName).tag(c)
                        }
                    }
                    Picker("Target FPS", selection: $settings.targetFps) {
                        Text("30 FPS").tag(30)
                        Text("60 FPS").tag(60)
                        Text("120 FPS").tag(120)
                    }
                    VStack(alignment: .leading) {
                        Text("Target Bitrate: \(settings.targetBitrateMbps) Mbps")
                        Slider(
                            value: Binding(
                                get: { Double(settings.targetBitrateMbps) },
                                set: { settings.targetBitrateMbps = Int($0) }
                            ),
                            in: 2...60,
                            step: 1
                        )
                    }
                }

                Section("Controls & Virtual Gamepad") {
                    Picker("Touch Input Mode", selection: $settings.touchMode) {
                        ForEach(TouchMode.allCases) { m in
                            Text(m.displayName).tag(m)
                        }
                    }
                    VStack(alignment: .leading) {
                        Text(String(format: "Touchpad Sensitivity: %.2fx", settings.touchSensitivity))
                        Slider(value: $settings.touchSensitivity, in: 0.5...3.0, step: 0.05)
                    }
                    Toggle("Show Virtual Gamepad", isOn: $settings.showVirtualGamepad)
                    VStack(alignment: .leading) {
                        Text("Gamepad Opacity: \(Int(settings.gamepadOpacity * 100))%")
                        Slider(value: $settings.gamepadOpacity, in: 0.2...1.0)
                    }
                    VStack(alignment: .leading) {
                        Text(String(format: "Gamepad Scale: %.2fx", settings.gamepadScale))
                        Slider(value: $settings.gamepadScale, in: 0.75...1.3)
                    }
                }

                Section("Overlay") {
                    Toggle("Show Stats Overlay", isOn: $settings.showStatsOverlay)
                }
            }
            .navigationTitle("Settings")
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") { dismiss() }
                }
            }
        }
    }
}
