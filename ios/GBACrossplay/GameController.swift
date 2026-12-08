import Foundation
import GameController

class GameControllerManager: ObservableObject {
    @Published var isControllerConnected: Bool = false
    @Published var controllerName: String = "None"
    private var currentMask: UInt32 = 0

    init() {
        setupNotifications()
        checkForConnectedControllers()
    }

    private func setupNotifications() {
        NotificationCenter.default.addObserver(self,
                                               selector: #selector(controllerDidConnect),
                                               name: .GCControllerDidConnect,
                                               object: nil)
        NotificationCenter.default.addObserver(self,
                                               selector: #selector(controllerDidDisconnect),
                                               name: .GCControllerDidDisconnect,
                                               object: nil)
    }

    @objc private func controllerDidConnect(notification: Notification) {
        guard let controller = notification.object as? GCController else { return }
        configure(controller: controller)
    }

    @objc private func controllerDidDisconnect(notification: Notification) {
        checkForConnectedControllers()
    }

    private func checkForConnectedControllers() {
        if let controller = GCController.controllers().first {
            configure(controller: controller)
        } else {
            isControllerConnected = false
            controllerName = "None"
            currentMask = 0
            EmulatorBridge.shared.setControllerKeys(0)
        }
    }

    private func configure(controller: GCController) {
        isControllerConnected = true
        controllerName = controller.vendorName ?? "Gamepad"

        guard let gamepad = controller.extendedGamepad else { return }

        gamepad.buttonA.valueChangedHandler = { [weak self] _, _, pressed in self?.setKey(0, down: pressed) }
        gamepad.buttonB.valueChangedHandler = { [weak self] _, _, pressed in self?.setKey(1, down: pressed) }
        gamepad.leftShoulder.valueChangedHandler = { [weak self] _, _, pressed in self?.setKey(9, down: pressed) }
        gamepad.rightShoulder.valueChangedHandler = { [weak self] _, _, pressed in self?.setKey(8, down: pressed) }
        gamepad.buttonMenu.valueChangedHandler = { [weak self] _, _, pressed in self?.setKey(3, down: pressed) }
        gamepad.buttonOptions?.valueChangedHandler = { [weak self] _, _, pressed in self?.setKey(2, down: pressed) }

        gamepad.dpad.up.valueChangedHandler = { [weak self] _, _, pressed in self?.setKey(6, down: pressed) }
        gamepad.dpad.down.valueChangedHandler = { [weak self] _, _, pressed in self?.setKey(7, down: pressed) }
        gamepad.dpad.left.valueChangedHandler = { [weak self] _, _, pressed in self?.setKey(5, down: pressed) }
        gamepad.dpad.right.valueChangedHandler = { [weak self] _, _, pressed in self?.setKey(4, down: pressed) }

        gamepad.rightTrigger.valueChangedHandler = { _, _, pressed in
            EmulatorBridge.shared.setTurboActive(pressed)
        }
    }

    private func setKey(_ bit: Int, down: Bool) {
        if down {
            currentMask |= (1 << bit)
        } else {
            currentMask &= ~(1 << bit)
        }
        EmulatorBridge.shared.setControllerKeys(currentMask)
    }
}
