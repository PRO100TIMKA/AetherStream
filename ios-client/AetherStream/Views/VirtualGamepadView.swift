import SwiftUI

struct VirtualGamepadView: View {
    @Binding var opacity: Double
    @Binding var scale: Double
    var editLayout: Bool
    var onStateChange: (AetherGamepadState) -> Void

    @State private var state = AetherGamepadState()
    @State private var leftPadOffset: CGSize = .zero
    @State private var rightPadOffset: CGSize = .zero

    var body: some View {
        GeometryReader { geo in
            ZStack {
                // Top shoulder / trigger clusters
                HStack {
                    VStack(spacing: 8) {
                        triggerButton("LT", active: state.leftTrigger > 0) { down in
                            state.leftTrigger = down ? 255 : 0
                            emit()
                        }
                        bumperButton("LB", bit: .leftShoulder)
                    }
                    Spacer()
                    VStack(spacing: 8) {
                        triggerButton("RT", active: state.rightTrigger > 0) { down in
                            state.rightTrigger = down ? 255 : 0
                            emit()
                        }
                        bumperButton("RB", bit: .rightShoulder)
                    }
                }
                .padding(.horizontal, 26)
                .padding(.top, 54)
                .frame(maxHeight: .infinity, alignment: .top)

                // Center menu buttons (Back / Guide / Start)
                HStack(spacing: 18) {
                    smallButton("BACK", bit: .back)
                    smallButton("XBOX", bit: .guide)
                    smallButton("START", bit: .start)
                }
                .padding(.bottom, 18)
                .frame(maxHeight: .infinity, alignment: .bottom)

                // Left cluster: D-Pad + Left Stick
                movableCluster(offset: $leftPadOffset, position: CGPoint(x: max(95, geo.size.width * 0.14), y: geo.size.height * 0.66)) {
                    VStack(spacing: 14) {
                        dpadCluster
                        ThumbstickPad(label: "L", size: 112 * scale) { nx, ny in
                            state.thumbLX = Int16(clamping: Int(nx * 32767))
                            state.thumbLY = Int16(clamping: Int(-ny * 32767))
                            emit()
                        }
                    }
                }

                // Right cluster: ABXY + Right Stick
                movableCluster(offset: $rightPadOffset, position: CGPoint(x: min(geo.size.width - 95, geo.size.width * 0.86), y: geo.size.height * 0.66)) {
                    VStack(spacing: 14) {
                        abxyCluster
                        ThumbstickPad(label: "R", size: 100 * scale) { nx, ny in
                            state.thumbRX = Int16(clamping: Int(nx * 32767))
                            state.thumbRY = Int16(clamping: Int(-ny * 32767))
                            emit()
                        }
                    }
                }
            }
            .opacity(opacity)
        }
        .allowsHitTesting(true)
    }

    @ViewBuilder
    private func movableCluster<Content: View>(
        offset: Binding<CGSize>,
        position: CGPoint,
        @ViewBuilder content: () -> Content
    ) -> some View {
        if editLayout {
            content()
                .offset(offset.wrappedValue)
                .gesture(
                    DragGesture().onChanged { value in
                        offset.wrappedValue = value.translation
                    }
                )
                .position(position)
        } else {
            content()
                .offset(offset.wrappedValue)
                .position(position)
        }
    }

    private var dpadCluster: some View {
        VStack(spacing: 2) {
            padButton("▲", bit: .dpadUp)
            HStack(spacing: 26) {
                padButton("◀", bit: .dpadLeft)
                padButton("▶", bit: .dpadRight)
            }
            padButton("▼", bit: .dpadDown)
        }
        .scaleEffect(scale)
    }

    private var abxyCluster: some View {
        VStack(spacing: 2) {
            faceButton("Y", bit: .y, color: .yellow)
            HStack(spacing: 28) {
                faceButton("X", bit: .x, color: .blue)
                faceButton("B", bit: .b, color: .red)
            }
            faceButton("A", bit: .a, color: .green)
        }
        .scaleEffect(scale)
    }

    private func setBit(_ bit: AetherGamepadButtons, down: Bool) {
        var mask = AetherGamepadButtons(rawValue: state.buttons)
        if down { mask.insert(bit) } else { mask.remove(bit) }
        state.buttons = mask.rawValue
        emit()
    }

    private func emit() {
        onStateChange(state)
    }

    private func faceButton(_ title: String, bit: AetherGamepadButtons, color: Color) -> some View {
        let active = (state.buttons & bit.rawValue) != 0
        return Text(title)
            .font(.system(size: 16, weight: .bold))
            .foregroundColor(.white)
            .frame(width: 44, height: 44)
            .background(active ? color.opacity(0.95) : color.opacity(0.45), in: Circle())
            .overlay(Circle().stroke(.white.opacity(0.45), lineWidth: 1.5))
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { _ in if !active { setBit(bit, down: true) } }
                    .onEnded { _ in setBit(bit, down: false) }
            )
    }

    private func padButton(_ title: String, bit: AetherGamepadButtons) -> some View {
        let active = (state.buttons & bit.rawValue) != 0
        return Text(title)
            .font(.system(size: 15, weight: .bold))
            .foregroundColor(.white)
            .frame(width: 38, height: 38)
            .background(active ? .white.opacity(0.55) : .black.opacity(0.48), in: RoundedRectangle(cornerRadius: 8))
            .overlay(RoundedRectangle(cornerRadius: 8).stroke(.white.opacity(0.35), lineWidth: 1))
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { _ in if !active { setBit(bit, down: true) } }
                    .onEnded { _ in setBit(bit, down: false) }
            )
    }

    private func bumperButton(_ title: String, bit: AetherGamepadButtons) -> some View {
        let active = (state.buttons & bit.rawValue) != 0
        return Text(title)
            .font(.system(size: 13, weight: .bold))
            .foregroundColor(.white)
            .frame(width: 72 * scale, height: 32 * scale)
            .background(active ? .cyan.opacity(0.75) : .black.opacity(0.45), in: Capsule())
            .overlay(Capsule().stroke(.white.opacity(0.35), lineWidth: 1))
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { _ in if !active { setBit(bit, down: true) } }
                    .onEnded { _ in setBit(bit, down: false) }
            )
    }

    private func triggerButton(_ title: String, active: Bool, onChange: @escaping (Bool) -> Void) -> some View {
        Text(title)
            .font(.system(size: 13, weight: .bold))
            .foregroundColor(.white)
            .frame(width: 72 * scale, height: 38 * scale)
            .background(active ? .orange.opacity(0.85) : .black.opacity(0.5), in: RoundedRectangle(cornerRadius: 10))
            .overlay(RoundedRectangle(cornerRadius: 10).stroke(.white.opacity(0.35), lineWidth: 1))
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { _ in if !active { onChange(true) } }
                    .onEnded { _ in onChange(false) }
            )
    }

    private func smallButton(_ title: String, bit: AetherGamepadButtons) -> some View {
        let active = (state.buttons & bit.rawValue) != 0
        return Text(title)
            .font(.system(size: 10, weight: .bold))
            .foregroundColor(.white)
            .padding(.horizontal, 12)
            .padding(.vertical, 6)
            .background(active ? .white.opacity(0.5) : .black.opacity(0.45), in: Capsule())
            .overlay(Capsule().stroke(.white.opacity(0.3), lineWidth: 1))
            .gesture(
                DragGesture(minimumDistance: 0)
                    .onChanged { _ in if !active { setBit(bit, down: true) } }
                    .onEnded { _ in setBit(bit, down: false) }
            )
    }
}

private struct ThumbstickPad: View {
    let label: String
    let size: CGFloat
    let onMove: (Double, Double) -> Void

    @State private var knob: CGSize = .zero

    var body: some View {
        let radius = size * 0.42
        ZStack {
            Circle()
                .fill(.black.opacity(0.38))
                .frame(width: size, height: size)
                .overlay(Circle().stroke(.white.opacity(0.32), lineWidth: 1.5))
            Circle()
                .fill(.white.opacity(0.42))
                .frame(width: size * 0.42, height: size * 0.42)
                .overlay(Text(label).font(.system(size: 11, weight: .bold)).foregroundColor(.black.opacity(0.75)))
                .offset(knob)
        }
        .gesture(
            DragGesture(minimumDistance: 0)
                .onChanged { value in
                    let dx = value.translation.width
                    let dy = value.translation.height
                    let dist = sqrt(dx * dx + dy * dy)
                    let clamped = min(dist, radius)
                    let angle = atan2(dy, dx)
                    let ox = cos(angle) * clamped
                    let oy = sin(angle) * clamped
                    knob = CGSize(width: ox, height: oy)
                    onMove(Double(ox / max(1, radius)), Double(oy / max(1, radius)))
                }
                .onEnded { _ in
                    knob = .zero
                    onMove(0, 0)
                }
        )
    }
}
