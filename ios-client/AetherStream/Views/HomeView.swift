import SwiftUI

struct HomeView: View {
    @ObservedObject var store: AppStore
    @State private var quickName = ""
    @State private var quickCode = ""
    @State private var quickPin = ""
    @State private var quickDirect = ""
    @State private var activeHost: SavedHost?
    @State private var showSettings = false

    var body: some View {
        NavigationStack {
            List {
                Section("Quick Connect (WAN Code or LAN IP)") {
                    TextField("PC Name (optional)", text: $quickName)
                    TextField("Host Code (e.g. AB12CD34)", text: $quickCode)
                        .textInputAutocapitalization(.characters)
                        .autocorrectionDisabled()
                    TextField("6-Digit PIN", text: $quickPin)
                        .keyboardType(.numberPad)
                    TextField("Direct IP:Port (optional, skips relay)", text: $quickDirect)
                        .textInputAutocapitalization(.never)
                        .autocorrectionDisabled()
                        .keyboardType(.numbersAndPunctuation)

                    Button {
                        connectQuick()
                    } label: {
                        HStack {
                            Spacer()
                            Label("Connect to PC", systemImage: "play.fill")
                                .fontWeight(.semibold)
                            Spacer()
                        }
                    }
                    .disabled(quickPin.trimmingCharacters(in: .whitespaces).count < 4
                        || (quickCode.trimmingCharacters(in: .whitespaces).isEmpty
                            && quickDirect.trimmingCharacters(in: .whitespaces).isEmpty))
                }

                Section("Saved Hosts") {
                    if store.hosts.isEmpty {
                        Text("No saved hosts yet. Enter a Host Code & PIN above to connect over the internet.")
                            .font(.footnote)
                            .foregroundColor(.secondary)
                    } else {
                        ForEach(store.hosts) { host in
                            Button {
                                var updated = host
                                updated.lastConnected = Date()
                                store.upsertHost(updated)
                                activeHost = updated
                            } label: {
                                HStack {
                                    Image(systemName: "desktopcomputer")
                                        .font(.title2)
                                        .foregroundColor(.accentColor)
                                        .frame(width: 34)
                                    VStack(alignment: .leading, spacing: 3) {
                                        Text(host.name)
                                            .font(.headline)
                                            .foregroundColor(.primary)
                                        Text(host.directAddress.isEmpty ? "Code: \(host.hostCode)" : host.directAddress)
                                            .font(.caption.monospaced())
                                            .foregroundColor(.secondary)
                                    }
                                    Spacer()
                                    Image(systemName: "chevron.right")
                                        .font(.caption)
                                        .foregroundColor(.secondary)
                                }
                            }
                        }
                        .onDelete(perform: store.removeHosts)
                    }
                }

                Section("Signaling Server") {
                    Text(store.settings.relayWsUrl)
                        .font(.footnote.monospaced())
                        .foregroundColor(.secondary)
                }
            }
            .navigationTitle("AetherStream")
            .toolbar {
                ToolbarItem(placement: .navigationBarTrailing) {
                    Button {
                        showSettings = true
                    } label: {
                        Image(systemName: "gearshape")
                    }
                }
            }
            .sheet(isPresented: $showSettings) {
                SettingsView(settings: $store.settings)
            }
            .fullScreenCover(item: $activeHost) { host in
                StreamView(host: host, settings: $store.settings) {
                    activeHost = nil
                }
            }
        }
    }

    private func connectQuick() {
        let code = quickCode.trimmingCharacters(in: .whitespacesAndNewlines).uppercased()
        let pin = quickPin.trimmingCharacters(in: .whitespacesAndNewlines)
        let direct = quickDirect.trimmingCharacters(in: .whitespacesAndNewlines)
        let label = quickName.trimmingCharacters(in: .whitespacesAndNewlines)
        let name = label.isEmpty ? (code.isEmpty ? direct : "PC \(code)") : label

        let host = SavedHost(
            name: name,
            hostCode: code.isEmpty ? "DIRECT" : code,
            pin: pin,
            directAddress: direct,
            lastConnected: Date()
        )
        store.upsertHost(host)
        activeHost = host
    }
}
