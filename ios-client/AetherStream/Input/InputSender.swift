import Foundation

final class InputSender {
    private let transport: StreamTransport

    init(transport: StreamTransport) {
        self.transport = transport
    }

    func sendMouseAbs(normX: Double, normY: Double) {
        let x = UInt16(max(0, min(65535, Int(normX * 65535.0))))
        let y = UInt16(max(0, min(65535, Int(normY * 65535.0))))
        var d = Data(capacity: 5)
        d.append(AetherInputType.mouseAbs.rawValue)
        d.appendLE(x)
        d.appendLE(y)
        transport.sendInput(d)
    }

    func sendMouseRel(dx: Double, dy: Double) {
        let ix = Int16(max(-32767, min(32767, Int(dx))))
        let iy = Int16(max(-32767, min(32767, Int(dy))))
        guard ix != 0 || iy != 0 else { return }
        var d = Data(capacity: 5)
        d.append(AetherInputType.mouseRel.rawValue)
        d.appendLE(ix)
        d.appendLE(iy)
        transport.sendInput(d)
    }

    func sendMouseButton(_ btn: AetherMouseButton, down: Bool) {
        var d = Data(capacity: 3)
        d.append(AetherInputType.mouseBtn.rawValue)
        d.append(btn.rawValue)
        d.append(down ? 1 : 0)
        transport.sendInput(d)
    }

    func clickMouse(_ btn: AetherMouseButton) {
        var d = Data(capacity: 6)
        d.append(AetherInputType.mouseBtn.rawValue)
        d.append(btn.rawValue)
        d.append(1)
        d.append(AetherInputType.mouseBtn.rawValue)
        d.append(btn.rawValue)
        d.append(0)
        transport.sendInput(d)
    }

    func sendScroll(deltaY: Int16, deltaX: Int16 = 0) {
        var d = Data(capacity: 5)
        d.append(AetherInputType.mouseWheel.rawValue)
        d.appendLE(deltaY)
        d.appendLE(deltaX)
        transport.sendInput(d)
    }

    func sendKey(vk: UInt16, down: Bool) {
        var d = Data(capacity: 4)
        d.append(AetherInputType.key.rawValue)
        d.appendLE(vk)
        d.append(down ? 1 : 0)
        transport.sendInput(d)
    }

    func sendHotkey(_ hotkey: AetherHotkeyId) {
        var d = Data(capacity: 2)
        d.append(AetherInputType.hotkey.rawValue)
        d.append(hotkey.rawValue)
        transport.sendInput(d)
    }

    func sendGamepad(_ state: AetherGamepadState) {
        var d = Data(capacity: 13)
        d.append(AetherInputType.gamepad.rawValue)
        d.append(state.encoded())
        transport.sendInput(d)
    }

    func sendText(_ text: String) {
        let utf8 = Data(text.utf8)
        guard !utf8.isEmpty && utf8.count < 1000 else { return }
        var d = Data(capacity: 3 + utf8.count)
        d.append(AetherInputType.textUtf8.rawValue)
        d.appendLE(UInt16(utf8.count))
        d.append(utf8)
        transport.sendInput(d)
    }
}
