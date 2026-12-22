import Foundation
import GameController

final class PhysicalControllerManager {
    var onStateChange: ((AetherGamepadState) -> Void)?
    var onConnectedChange: ((Bool, String) -> Void)?

    private var activeGamepad: GCExtendedGamepad?
    private var lastState = AetherGamepadState()

    func start() {
        NotificationCenter.default.addObserver(
            self, selector: #selector(handleConnected(_:)),
            name: .GCControllerDidConnect, object: nil
        )
        NotificationCenter.default.addObserver(
            self, selector: #selector(handleDisconnected(_:)),
            name: .GCControllerDidDisconnect, object: nil
        )
        GCController.startWirelessControllerDiscovery {}
        attachCurrentController()
    }

    func stop() {
        activeGamepad?.valueChangedHandler = nil
        activeGamepad = nil
        NotificationCenter.default.removeObserver(self)
        GCController.stopWirelessControllerDiscovery()
    }

    @objc private func handleConnected(_ note: Notification) {
        attachCurrentController()
    }

    @objc private func handleDisconnected(_ note: Notification) {
        activeGamepad?.valueChangedHandler = nil
        activeGamepad = nil
        lastState = AetherGamepadState()
        onStateChange?(lastState)
        attachCurrentController()
    }

    private func attachCurrentController() {
        activeGamepad?.valueChangedHandler = nil
        if let pad = GCController.controllers().first(where: { $0.extendedGamepad != nil }),
           let gp = pad.extendedGamepad {
            activeGamepad = gp
            // Event-driven hardware callback (eliminates 120Hz polling timer delay & idle overhead!)
            gp.valueChangedHandler = { [weak self] gamepad, _ in
                self?.emitState(from: gamepad)
            }
            onConnectedChange?(true, pad.vendorName ?? "Controller")
        } else {
            activeGamepad = nil
            onConnectedChange?(false, "None")
        }
    }

    private func emitState(from gp: GCExtendedGamepad) {

        var buttons: AetherGamepadButtons = []
        if gp.dpad.up.isPressed { buttons.insert(.dpadUp) }
        if gp.dpad.down.isPressed { buttons.insert(.dpadDown) }
        if gp.dpad.left.isPressed { buttons.insert(.dpadLeft) }
        if gp.dpad.right.isPressed { buttons.insert(.dpadRight) }
        if gp.buttonA.isPressed { buttons.insert(.a) }
        if gp.buttonB.isPressed { buttons.insert(.b) }
        if gp.buttonX.isPressed { buttons.insert(.x) }
        if gp.buttonY.isPressed { buttons.insert(.y) }
        if gp.leftShoulder.isPressed { buttons.insert(.leftShoulder) }
        if gp.rightShoulder.isPressed { buttons.insert(.rightShoulder) }
        if gp.buttonMenu.isPressed { buttons.insert(.start) }
        if gp.buttonOptions?.isPressed == true { buttons.insert(.back) }
        if gp.buttonHome?.isPressed == true { buttons.insert(.guide) }
        if gp.leftThumbstickButton?.isPressed == true { buttons.insert(.leftThumb) }
        if gp.rightThumbstickButton?.isPressed == true { buttons.insert(.rightThumb) }

        let st = AetherGamepadState(
            buttons: buttons.rawValue,
            leftTrigger: UInt8(clamping: Int(gp.leftTrigger.value * 255.0)),
            rightTrigger: UInt8(clamping: Int(gp.rightTrigger.value * 255.0)),
            thumbLX: scaleStick(gp.leftThumbstick.xAxis.value),
            thumbLY: scaleStick(gp.leftThumbstick.yAxis.value),
            thumbRX: scaleStick(gp.rightThumbstick.xAxis.value),
            thumbRY: scaleStick(gp.rightThumbstick.yAxis.value)
        )

        if st != lastState {
            lastState = st
            onStateChange?(st)
        }
    }

    private func scaleStick(_ value: Float) -> Int16 {
        let clamped = max(-1.0, min(1.0, value))
        return Int16(clamping: Int(clamped * 32767.0))
    }
}
