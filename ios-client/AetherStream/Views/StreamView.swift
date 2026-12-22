import SwiftUI
import UIKit

@MainActor
final class StreamSessionController: ObservableObject {
    @Published var connectionState: ConnectionState = .disconnected
    @Published var stats = StreamStats()
    @Published var controllerName: String?

    let transport = StreamTransport()
    let decoder = VideoDecoder()
    let renderer = MetalVideoRenderer()
    let audioPlayer = AudioPlayer()
    let controllerManager = PhysicalControllerManager()
    lazy var inputSender = InputSender(transport: transport)

    func start(host: SavedHost, settings: StreamSettings) {
        UIApplication.shared.isIdleTimerDisabled = true
        decoder.onPixelBuffer = { [weak self] pb in
            self?.renderer.enqueue(pixelBuffer: pb)
        }
        decoder.onDecodeTimeMs = { [weak self] ms in
            self?.transport.reportDecodeTimeMs(ms)
        }
        decoder.onDecodeError = { [weak self] in
            self?.transport.requestKeyframe()
        }
        transport.onVideoFrame = { [weak self] frame in
            self?.decoder.decode(frame: frame)
        }
        transport.onAudioFrame = { [weak self] audio in
            self?.audioPlayer.enqueue(frame: audio)
        }
        transport.onStateChange = { [weak self] state in
            DispatchQueue.main.async {
                self?.connectionState = state
            }
        }
        transport.onStatsUpdate = { [weak self] st in
            DispatchQueue.main.async {
                self?.stats = st
            }
        }
        controllerManager.onConnectedChange = { [weak self] connected, name in
            DispatchQueue.main.async {
                self?.controllerName = connected ? name : nil
            }
        }
        controllerManager.onStateChange = { [weak self] gpState in
            self?.inputSender.sendGamepad(gpState)
        }

        audioPlayer.start()
        controllerManager.start()
        transport.start(
            hostCode: host.hostCode,
            pin: host.pin,
            directAddress: host.directAddress,
            settings: settings
        )
    }

    func stop() {
        UIApplication.shared.isIdleTimerDisabled = false
        controllerManager.stop()
        transport.stop()
        audioPlayer.stop()
        decoder.reset()
    }
}

struct StreamView: View {
    let host: SavedHost
    @Binding var settings: StreamSettings
    let onClose: () -> Void

    @StateObject private var session = StreamSessionController()
    @State private var showToolbar = true
    @State private var editGamepadLayout = false
    @State private var keyboardText = ""
    @FocusState private var keyboardFocused: Bool
    @State private var lastDrag: CGPoint?

    var body: some View {
        ZStack {
            Color.black.ignoresSafeArea()

            MetalVideoView(renderer: session.renderer)
                .ignoresSafeArea()
                .contentShape(Rectangle())
                .gesture(pointerDragGesture)
                .simultaneousGesture(TapGesture(count: 2).onEnded {
                    session.inputSender.clickMouse(.right)
                })
                .simultaneousGesture(TapGesture(count: 1).onEnded {
                    if !settings.showVirtualGamepad {
                        session.inputSender.clickMouse(.left)
                    }
                })

            // Hidden TextField for native iOS keyboard forwarding
            TextField("", text: $keyboardText)
                .focused($keyboardFocused)
                .opacity(0.01)
                .frame(width: 1, height: 1)
                .onChange(of: keyboardText) { newValue in
                    guard !newValue.isEmpty else { return }
                    session.inputSender.sendText(newValue)
                    keyboardText = ""
                }

            if settings.showVirtualGamepad {
                VirtualGamepadView(
                    opacity: $settings.gamepadOpacity,
                    scale: $settings.gamepadScale,
                    editLayout: editGamepadLayout
                ) { gp in
                    session.inputSender.sendGamepad(gp)
                }
                .ignoresSafeArea()
            }

            // Connection Banner
            if case .connecting(let msg) = session.connectionState {
                statusBanner(title: msg, showSpinner: true, isError: false)
            } else if case .error(let msg) = session.connectionState {
                statusBanner(title: msg, showSpinner: false, isError: true)
            }

            // Top HUD Overlay & Toolbar
            VStack(spacing: 8) {
                HStack {
                    if settings.showStatsOverlay {
                        StatsOverlayView(stats: session.stats, controllerName: session.controllerName)
                    }
                    Spacer()
                    Button {
                        withAnimation(.easeInOut(duration: 0.18)) { showToolbar.toggle() }
                    } label: {
                        Image(systemName: showToolbar ? "chevron.up.circle.fill" : "slider.horizontal.3")
                            .font(.title3)
                            .foregroundColor(.white)
                            .padding(8)
                            .background(.black.opacity(0.55), in: Circle())
                    }
                }
                .padding(.horizontal, 14)
                .padding(.top, 10)

                if showToolbar {
                    toolbarStrip
                        .padding(.horizontal, 12)
                }
                Spacer()
            }
        }
        .statusBarHidden(true)
        .onAppear {
            session.start(host: host, settings: settings)
        }
        .onDisappear {
            session.stop()
        }
    }

    private var toolbarStrip: some View {
        ScrollView(.horizontal, showsIndicators: false) {
            HStack(spacing: 8) {
                Button {
                    onClose()
                } label: {
                    Label("Disconnect", systemImage: "xmark.circle.fill")
                        .font(.caption.bold())
                        .padding(.horizontal, 10)
                        .padding(.vertical, 6)
                        .background(.red.opacity(0.8), in: Capsule())
                        .foregroundColor(.white)
                }

                chipButton(settings.touchMode == .touchpad ? "Touchpad" : "Direct", icon: "hand.point.up.left") {
                    settings.touchMode = (settings.touchMode == .touchpad) ? .directTouch : .touchpad
                }

                chipButton(settings.showVirtualGamepad ? "Pad ON" : "Pad OFF", icon: "gamecontroller") {
                    settings.showVirtualGamepad.toggle()
                }

                if settings.showVirtualGamepad {
                    chipButton(editGamepadLayout ? "Save Layout" : "Move Pad", icon: "arrow.up.and.down.and.arrow.left.and.right") {
                        editGamepadLayout.toggle()
                    }
                }

                chipButton("Keyboard", icon: "keyboard") {
                    keyboardFocused.toggle()
                }

                chipButton("Stats", icon: "chart.bar") {
                    settings.showStatsOverlay.toggle()
                }

                ForEach(AetherHotkeyId.allCases) { hk in
                    Button(hk.label) {
                        session.inputSender.sendHotkey(hk)
                    }
                    .font(.caption.bold())
                    .padding(.horizontal, 10)
                    .padding(.vertical, 6)
                    .background(.white.opacity(0.16), in: Capsule())
                    .foregroundColor(.white)
                }

                Button("RMB") {
                    session.inputSender.clickMouse(.right)
                }
                .font(.caption.bold())
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(.white.opacity(0.16), in: Capsule())
                .foregroundColor(.white)

                Button("Scr▲") {
                    session.inputSender.sendScroll(deltaY: 120)
                }
                .font(.caption.bold())
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(.white.opacity(0.16), in: Capsule())
                .foregroundColor(.white)

                Button("Scr▼") {
                    session.inputSender.sendScroll(deltaY: -120)
                }
                .font(.caption.bold())
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(.white.opacity(0.16), in: Capsule())
                .foregroundColor(.white)

                Button("Enter") {
                    session.inputSender.sendKey(vk: 0x0D, down: true)
                    session.inputSender.sendKey(vk: 0x0D, down: false)
                }
                .font(.caption.bold())
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(.white.opacity(0.16), in: Capsule())
                .foregroundColor(.white)

                Button("BS") {
                    session.inputSender.sendKey(vk: 0x08, down: true)
                    session.inputSender.sendKey(vk: 0x08, down: false)
                }
                .font(.caption.bold())
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(.white.opacity(0.16), in: Capsule())
                .foregroundColor(.white)
            }
            .padding(.vertical, 6)
            .padding(.horizontal, 10)
            .background(.black.opacity(0.58), in: Capsule())
        }
    }

    private func chipButton(_ title: String, icon: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Label(title, systemImage: icon)
                .font(.caption.bold())
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(.cyan.opacity(0.28), in: Capsule())
                .foregroundColor(.white)
        }
    }

    private func statusBanner(title: String, showSpinner: Bool, isError: Bool) -> some View {
        VStack(spacing: 12) {
            if showSpinner {
                ProgressView()
                    .tint(.white)
                    .scaleEffect(1.2)
            } else if isError {
                Image(systemName: "wifi.exclamationmark")
                    .font(.largeTitle)
                    .foregroundColor(.orange)
            }
            Text(title)
                .font(.subheadline.weight(.semibold))
                .foregroundColor(.white)
                .multilineTextAlignment(.center)
            if isError {
                Button("Back to Hosts") { onClose() }
                    .buttonStyle(.borderedProminent)
            }
        }
        .padding(22)
        .background(.black.opacity(0.78), in: RoundedRectangle(cornerRadius: 16))
        .padding(32)
    }

    private var pointerDragGesture: some Gesture {
        DragGesture(minimumDistance: 0)
            .onChanged { value in
                if settings.touchMode == .directTouch {
                    let rect = session.renderer.lastVideoRect
                    guard rect.width > 1, rect.height > 1 else { return }
                    let nx = (value.location.x - rect.minX) / rect.width
                    let ny = (value.location.y - rect.minY) / rect.height
                    session.inputSender.sendMouseAbs(normX: nx, normY: ny)
                } else {
                    if let prev = lastDrag {
                        let dx = (value.location.x - prev.x) * settings.touchSensitivity
                        let dy = (value.location.y - prev.y) * settings.touchSensitivity
                        session.inputSender.sendMouseRel(dx: dx, dy: dy)
                    }
                    lastDrag = value.location
                }
            }
            .onEnded { _ in
                lastDrag = nil
            }
    }
}
