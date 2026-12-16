import SwiftUI

enum GamepadControlSlot: String, CaseIterable {
    case dpad, ab, l, r, turbo, rewind, spam, spamA, spamB, qs, ql, menu
}

class GamepadLayoutSettings: ObservableObject {
    @AppStorage("btn_show_l") var showL: Bool = true
    @AppStorage("btn_show_r") var showR: Bool = true
    @AppStorage("btn_show_start") var showStart: Bool = true
    @AppStorage("btn_show_select") var showSelect: Bool = true
    @AppStorage("btn_show_turbo") var showTurbo: Bool = true
    @AppStorage("btn_show_rewind") var showRewind: Bool = true
    @AppStorage("btn_show_spam") var showSpam: Bool = true
    @AppStorage("btn_show_spam_a") var showSpamA: Bool = false
    @AppStorage("btn_show_spam_b") var showSpamB: Bool = false
    @AppStorage("btn_show_qs") var showQuickSave: Bool = false
    @AppStorage("btn_show_ql") var showQuickLoad: Bool = false

    @Published private var offsets: [String: Double] = [:]

    init() {
        var loaded: [String: Double] = [:]
        let defaults = UserDefaults.standard
        for prefix in ["p", "l"] {
            for slot in GamepadControlSlot.allCases {
                for axis in ["x", "y"] {
                    let key = Self.storageKey(prefix: prefix, slot: slot, axis: axis)
                    let legacyKey = "pos_\(slot.rawValue)_\(axis)"
                    if defaults.object(forKey: key) != nil {
                        loaded[key] = defaults.double(forKey: key)
                    } else if defaults.object(forKey: legacyKey) != nil {
                        loaded[key] = defaults.double(forKey: legacyKey)
                    } else {
                        loaded[key] = 0
                    }
                }
            }
        }
        self.offsets = loaded
    }

    private static func orientationPrefix(_ isLandscape: Bool) -> String {
        isLandscape ? "l" : "p"
    }

    private static func storageKey(prefix: String, slot: GamepadControlSlot, axis: String) -> String {
        "\(prefix)_pos_\(slot.rawValue)_\(axis)"
    }

    func offset(_ slot: GamepadControlSlot, axis: String, isLandscape: Bool) -> Double {
        let key = Self.storageKey(prefix: Self.orientationPrefix(isLandscape), slot: slot, axis: axis)
        return offsets[key] ?? 0
    }

    func setOffset(_ slot: GamepadControlSlot, axis: String, isLandscape: Bool, value: Double) {
        let key = Self.storageKey(prefix: Self.orientationPrefix(isLandscape), slot: slot, axis: axis)
        offsets[key] = value
        UserDefaults.standard.set(value, forKey: key)
    }

    func bindingX(_ slot: GamepadControlSlot, isLandscape: Bool) -> Binding<Double> {
        Binding(
            get: { self.offset(slot, axis: "x", isLandscape: isLandscape) },
            set: { self.setOffset(slot, axis: "x", isLandscape: isLandscape, value: $0) }
        )
    }

    func bindingY(_ slot: GamepadControlSlot, isLandscape: Bool) -> Binding<Double> {
        Binding(
            get: { self.offset(slot, axis: "y", isLandscape: isLandscape) },
            set: { self.setOffset(slot, axis: "y", isLandscape: isLandscape, value: $0) }
        )
    }

    struct Snapshot {
        let isLandscape: Bool
        let showL, showR, showStart, showSelect, showTurbo, showRewind, showSpam, showSpamA, showSpamB, showQuickSave, showQuickLoad: Bool
        let offsets: [String: Double]
    }

    func captureSnapshot(isLandscape: Bool) -> Snapshot {
        Snapshot(
            isLandscape: isLandscape,
            showL: showL, showR: showR, showStart: showStart, showSelect: showSelect,
            showTurbo: showTurbo, showRewind: showRewind, showSpam: showSpam,
            showSpamA: showSpamA, showSpamB: showSpamB,
            showQuickSave: showQuickSave, showQuickLoad: showQuickLoad,
            offsets: offsets
        )
    }

    func restoreSnapshot(_ s: Snapshot) {
        showL = s.showL; showR = s.showR; showStart = s.showStart; showSelect = s.showSelect
        showTurbo = s.showTurbo; showRewind = s.showRewind; showSpam = s.showSpam
        showSpamA = s.showSpamA; showSpamB = s.showSpamB
        showQuickSave = s.showQuickSave; showQuickLoad = s.showQuickLoad
        let prefix = Self.orientationPrefix(s.isLandscape)
        let defaults = UserDefaults.standard
        for (k, v) in s.offsets where k.hasPrefix("\(prefix)_") {
            offsets[k] = v
            defaults.set(v, forKey: k)
        }
    }

    func resetPositions(isLandscape: Bool) {
        let prefix = Self.orientationPrefix(isLandscape)
        let defaults = UserDefaults.standard
        for slot in GamepadControlSlot.allCases {
            for axis in ["x", "y"] {
                let key = Self.storageKey(prefix: prefix, slot: slot, axis: axis)
                offsets[key] = 0
                defaults.set(0.0, forKey: key)
            }
        }
    }

    func resetToDefaults(isLandscape: Bool) {
        resetPositions(isLandscape: isLandscape)
        showL = true
        showR = true
        showStart = true
        showSelect = true
        showTurbo = true
        showRewind = true
        showSpam = true
        showSpamA = false
        showSpamB = false
        showQuickSave = false
        showQuickLoad = false
    }
}

private struct DraggableControl<Content: View>: View {
    @Binding var x: Double
    @Binding var y: Double
    let isEditingLayout: Bool
    @ViewBuilder let content: () -> Content
    @State private var dragStart: CGSize? = nil

    var body: some View {
        content()
            .overlay(
                RoundedRectangle(cornerRadius: 12)
                    .stroke(Color.yellow, style: StrokeStyle(lineWidth: isEditingLayout ? 2 : 0, dash: [5]))
            )
            .offset(x: x, y: y)
            .highPriorityGesture(
                isEditingLayout ? DragGesture(minimumDistance: 0)
                    .onChanged { val in
                        if dragStart == nil {
                            dragStart = CGSize(width: x, height: y)
                        }
                        if let start = dragStart {
                            x = start.width + val.translation.width
                            y = start.height + val.translation.height
                        }
                    }
                    .onEnded { _ in
                        dragStart = nil
                    } : nil
            )
    }
}

final class LiveTouchInputState {
    var keysBitmask: UInt32 = 0
    var isPickingSpam: Bool = false
    var spamMask: UInt32 = 0
    var onSpamMaskChanged: ((UInt32) -> Void)?

    func setKey(_ bit: Int, down: Bool) {
        if isPickingSpam {
            if down {
                spamMask ^= (1 << bit)
                EmulatorBridge.shared.setSpamKeys(spamMask)
                isPickingSpam = false
                onSpamMaskChanged?(spamMask)
            }
            return
        }
        let bitVal: UInt32 = 1 << bit
        let next = down ? (keysBitmask | bitVal) : (keysBitmask & ~bitVal)
        if next != keysBitmask {
            keysBitmask = next
            EmulatorBridge.shared.setKeys(next)
        }
    }

    func setDpadBits(_ bits: UInt32, pickingBit: Int? = nil) {
        if isPickingSpam {
            if let bit = pickingBit {
                spamMask ^= (1 << bit)
                EmulatorBridge.shared.setSpamKeys(spamMask)
                isPickingSpam = false
                onSpamMaskChanged?(spamMask)
            }
            return
        }
        let dpadMask: UInt32 = (1 << 4) | (1 << 5) | (1 << 6) | (1 << 7)
        let next = (keysBitmask & ~dpadMask) | (bits & dpadMask)
        if next != keysBitmask {
            keysBitmask = next
            EmulatorBridge.shared.setKeys(next)
        }
    }
}

private final class TouchPadButtonUIView: UIView {
    let label = UILabel()
    var bit: Int = 0
    var baseColor: UIColor = .clear
    var pressedColor: UIColor = .clear
    var isCircle: Bool = false
    weak var inputState: LiveTouchInputState?
    private var activeTouches = Set<UITouch>()

    override init(frame: CGRect) {
        super.init(frame: frame)
        isMultipleTouchEnabled = true
        isExclusiveTouch = false
        label.textAlignment = .center
        label.translatesAutoresizingMaskIntoConstraints = false
        addSubview(label)
        NSLayoutConstraint.activate([
            label.centerXAnchor.constraint(equalTo: centerXAnchor),
            label.centerYAnchor.constraint(equalTo: centerYAnchor),
        ])
    }

    required init?(coder: NSCoder) { fatalError() }

    override func layoutSubviews() {
        super.layoutSubviews()
        if isCircle {
            layer.cornerRadius = bounds.width * 0.5
        }
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        let wasEmpty = activeTouches.isEmpty
        activeTouches.formUnion(touches)
        if wasEmpty && !activeTouches.isEmpty {
            backgroundColor = pressedColor
            if isCircle { transform = CGAffineTransform(scaleX: 0.92, y: 0.92) }
            inputState?.setKey(bit, down: true)
        }
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        activeTouches.subtract(touches)
        if activeTouches.isEmpty {
            backgroundColor = baseColor
            if isCircle { transform = .identity }
            inputState?.setKey(bit, down: false)
        }
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        touchesEnded(touches, with: event)
    }
}

private struct UIKitTouchButton: UIViewRepresentable {
    let title: String
    let font: UIFont
    let textColor: UIColor
    let baseColor: UIColor
    let pressedColor: UIColor
    let cornerRadius: CGFloat
    let isCircle: Bool
    let borderColor: UIColor
    let borderWidth: CGFloat
    let bit: Int
    let isEditingLayout: Bool
    let inputState: LiveTouchInputState

    func makeUIView(context: Context) -> TouchPadButtonUIView {
        let v = TouchPadButtonUIView()
        v.label.text = title
        v.label.font = font
        v.label.textColor = textColor
        v.bit = bit
        v.baseColor = baseColor
        v.pressedColor = pressedColor
        v.isCircle = isCircle
        v.inputState = inputState
        v.backgroundColor = baseColor
        v.layer.cornerRadius = cornerRadius
        v.layer.borderColor = borderColor.cgColor
        v.layer.borderWidth = borderWidth
        v.isUserInteractionEnabled = !isEditingLayout
        return v
    }

    func updateUIView(_ uiView: TouchPadButtonUIView, context: Context) {
        uiView.isUserInteractionEnabled = !isEditingLayout
        uiView.layer.borderColor = borderColor.cgColor
        uiView.layer.borderWidth = borderWidth
    }
}

private final class DPadTouchUIView: UIView {
    weak var inputState: LiveTouchInputState?
    private var trackedTouch: UITouch?
    private var arrowViews: [Int: UIImageView] = [:]
    private let bgCircle = UIView()
    var spamMask: UInt32 = 0 { didSet { updateSpamBorders() } }

    override init(frame: CGRect) {
        super.init(frame: frame)
        isMultipleTouchEnabled = true
        isExclusiveTouch = false

        bgCircle.backgroundColor = UIColor.white.withAlphaComponent(0.08)
        bgCircle.layer.cornerRadius = 75
        bgCircle.isUserInteractionEnabled = false
        bgCircle.frame = CGRect(x: 0, y: 0, width: 150, height: 150)
        addSubview(bgCircle)

        let specs: [(Int, String, CGPoint)] = [
            (6, "arrowtriangle.up.fill",    CGPoint(x: 75, y: 31)),
            (7, "arrowtriangle.down.fill",  CGPoint(x: 75, y: 119)),
            (5, "arrowtriangle.left.fill",  CGPoint(x: 31, y: 75)),
            (4, "arrowtriangle.right.fill", CGPoint(x: 119, y: 75)),
        ]
        for (bit, name, center) in specs {
            let iv = UIImageView(image: UIImage(systemName: name))
            iv.contentMode = .center
            iv.preferredSymbolConfiguration = UIImage.SymbolConfiguration(pointSize: 20, weight: .regular)
            iv.tintColor = UIColor.white.withAlphaComponent(0.5)
            iv.frame = CGRect(x: 0, y: 0, width: 48, height: 48)
            iv.center = center
            iv.layer.cornerRadius = 24
            iv.clipsToBounds = true
            iv.isUserInteractionEnabled = false
            addSubview(iv)
            arrowViews[bit] = iv
        }
    }

    required init?(coder: NSCoder) { fatalError() }

    private func updateSpamBorders() {
        for (bit, iv) in arrowViews {
            let isSpam = (spamMask & (1 << bit)) != 0
            iv.layer.borderWidth = isSpam ? 2 : 0
            iv.layer.borderColor = isSpam ? UIColor.cyan.cgColor : UIColor.clear.cgColor
        }
    }

    private func updateForLocation(_ pt: CGPoint) {
        let dx = pt.x - 75.0
        let dy = pt.y - 75.0
        let dist = hypot(dx, dy)
        var activeBit: Int? = nil
        var bits: UInt32 = 0
        if dist > 14.0 {
            let bit: Int = abs(dx) > abs(dy) ? (dx > 0 ? 4 : 5) : (dy > 0 ? 7 : 6)
            activeBit = bit
            bits = (1 << bit)
        }
        for (bit, iv) in arrowViews {
            let on = (bit == activeBit)
            iv.tintColor = on ? .white : UIColor.white.withAlphaComponent(0.5)
            iv.backgroundColor = on ? UIColor.white.withAlphaComponent(0.25) : .clear
        }
        inputState?.setDpadBits(bits, pickingBit: activeBit)
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        if trackedTouch == nil, let t = touches.first {
            trackedTouch = t
            updateForLocation(t.location(in: self))
        }
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        if let t = trackedTouch, touches.contains(t) {
            updateForLocation(t.location(in: self))
        }
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        if let t = trackedTouch, touches.contains(t) {
            trackedTouch = nil
            for (_, iv) in arrowViews {
                iv.tintColor = UIColor.white.withAlphaComponent(0.5)
                iv.backgroundColor = .clear
            }
            inputState?.setDpadBits(0)
        }
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        touchesEnded(touches, with: event)
    }
}

private struct UIKitDPadView: UIViewRepresentable {
    let isEditingLayout: Bool
    let spamMask: UInt32
    let inputState: LiveTouchInputState

    func makeUIView(context: Context) -> DPadTouchUIView {
        let v = DPadTouchUIView(frame: CGRect(x: 0, y: 0, width: 150, height: 150))
        v.inputState = inputState
        v.spamMask = spamMask
        v.isUserInteractionEnabled = !isEditingLayout
        return v
    }

    func updateUIView(_ uiView: DPadTouchUIView, context: Context) {
        uiView.isUserInteractionEnabled = !isEditingLayout
        uiView.spamMask = spamMask
    }
}

struct VirtualGamepad: View {
    @ObservedObject var layout: GamepadLayoutSettings
    @Binding var isEditingLayout: Bool
    let isLandscape: Bool
    var isClientLocked: Bool = false
    var onToast: ((String) -> Void)? = nil

    @State private var isTurboActive: Bool = false
    @State private var isRewindActive: Bool = false
    @State private var isPickingSpam: Bool = false
    @State private var spamMask: UInt32 = 0
    @State private var inputState = LiveTouchInputState()
    private let haptic = UIImpactFeedbackGenerator(style: .light)

    var body: some View {
        VStack(spacing: 8) {
            // Top Utility & Shoulder Row
            HStack(spacing: 6) {
                if layout.showL {
                    draggableControl(.l) {
                        shoulderButton("L", bit: 9)
                    }
                }

                Spacer(minLength: 4)

                if layout.showRewind {
                    draggableControl(.rewind) {
                        rewindPill
                    }
                }

                if layout.showSpam {
                    draggableControl(.spam) {
                        spamPill
                    }
                }

                if layout.showTurbo {
                    draggableControl(.turbo) {
                        turboPill
                    }
                }

                if layout.showQuickSave {
                    draggableControl(.qs) {
                        quickSavePill
                    }
                }

                if layout.showQuickLoad {
                    draggableControl(.ql) {
                        quickLoadPill
                    }
                }

                Spacer(minLength: 4)

                if layout.showR {
                    draggableControl(.r) {
                        shoulderButton("R", bit: 8)
                    }
                }
            }
            .padding(.horizontal, isLandscape ? 24 : 14)

            if layout.showSpamA || layout.showSpamB {
                HStack(spacing: 10) {
                    if layout.showSpamA {
                        draggableControl(.spamA) {
                            spamBitPill(bit: 0, symbolName: "a.circle.fill", tint: .blue)
                        }
                    }
                    if layout.showSpamB {
                        draggableControl(.spamB) {
                            spamBitPill(bit: 1, symbolName: "b.circle.fill", tint: .red)
                        }
                    }
                }
            }

            Spacer()

            // Main Controls: D-Pad, Start/Select, and A/B
            HStack(alignment: .bottom) {
                draggableControl(.dpad) {
                    dpadView
                }

                Spacer()

                if layout.showSelect || layout.showStart {
                    draggableControl(.menu) {
                        HStack(spacing: 16) {
                            if layout.showSelect { menuPill(name: "SELECT", bit: 2) }
                            if layout.showStart  { menuPill(name: "START", bit: 3) }
                        }
                        .padding(.bottom, 20)
                    }
                }

                Spacer()

                draggableControl(.ab) {
                    abView
                }
            }
            .padding(.horizontal, 24)
            .padding(.bottom, 16)
        }
        .onAppear {
            isTurboActive = EmulatorBridge.shared.isTurboActive
            inputState.onSpamMaskChanged = { newMask in
                spamMask = newMask
                isPickingSpam = false
            }
        }
        .onChange(of: isClientLocked) { locked in
            if locked {
                isTurboActive = false
                isRewindActive = false
            }
        }
    }

    @ViewBuilder
    private func draggableControl<Content: View>(_ slot: GamepadControlSlot, @ViewBuilder content: @escaping () -> Content) -> some View {
        DraggableControl(
            x: layout.bindingX(slot, isLandscape: isLandscape),
            y: layout.bindingY(slot, isLandscape: isLandscape),
            isEditingLayout: isEditingLayout,
            content: content
        )
    }

    private func shoulderButton(_ title: String, bit: Int) -> some View {
        let isSpamming = (spamMask & (1 << bit)) != 0
        return UIKitTouchButton(
            title: title,
            font: .systemFont(ofSize: 17, weight: .semibold),
            textColor: .white,
            baseColor: UIColor.white.withAlphaComponent(0.15),
            pressedColor: UIColor.white.withAlphaComponent(0.38),
            cornerRadius: 12,
            isCircle: false,
            borderColor: isSpamming ? .cyan : .clear,
            borderWidth: isSpamming ? 2 : 0,
            bit: bit,
            isEditingLayout: isEditingLayout,
            inputState: inputState
        )
        .frame(width: 72, height: 42)
    }

    private func toggleSpamBit(_ bit: Int) {
        let next = inputState.spamMask ^ (1 << bit)
        inputState.spamMask = next
        spamMask = next
        EmulatorBridge.shared.setSpamKeys(next)
    }

    private var spamPill: some View {
        Button(action: {
            if !isEditingLayout {
                haptic.impactOccurred()
                isPickingSpam.toggle()
                inputState.isPickingSpam = isPickingSpam
            }
        }) {
            Image(systemName: isPickingSpam ? "scope" : "repeat")
                .font(.system(size: 14, weight: .bold))
                .foregroundColor(isPickingSpam ? .black : .white)
                .frame(width: 38, height: 36)
                .background(isPickingSpam ? Color.yellow : (spamMask != 0 ? Color.cyan.opacity(0.55) : Color.cyan.opacity(0.25)))
                .cornerRadius(18)
                .overlay(
                    RoundedRectangle(cornerRadius: 18)
                        .stroke(isPickingSpam ? Color.yellow : Color.cyan, lineWidth: (isPickingSpam || spamMask != 0) ? 2 : 1)
                )
        }
    }

    private func spamBitPill(bit: Int, symbolName: String, tint: Color) -> some View {
        let active = (spamMask & (1 << bit)) != 0
        return Button(action: {
            if !isEditingLayout {
                haptic.impactOccurred()
                toggleSpamBit(bit)
            }
        }) {
            HStack(spacing: 2) {
                Image(systemName: "repeat")
                    .font(.system(size: 10, weight: .bold))
                Image(systemName: symbolName)
                    .font(.system(size: 14, weight: .bold))
            }
            .foregroundColor(active ? .black : .white)
            .frame(width: 46, height: 34)
            .background(active ? tint : tint.opacity(0.28))
            .cornerRadius(17)
            .overlay(
                RoundedRectangle(cornerRadius: 17)
                    .stroke(active ? Color.white : tint, lineWidth: active ? 2 : 1)
            )
        }
    }

    private var rewindPill: some View {
        Image(systemName: "backward.fill")
            .font(.system(size: 14, weight: .bold))
            .foregroundColor(isRewindActive ? .black : .white)
            .frame(width: 38, height: 36)
            .background(isRewindActive ? Color.purple : Color.purple.opacity(0.32))
            .cornerRadius(18)
            .overlay(
                RoundedRectangle(cornerRadius: 18)
                    .stroke(Color.purple, lineWidth: isRewindActive ? 2 : 1)
            )
            .opacity(isClientLocked ? 0.35 : 1.0)
            .simultaneousGesture(
                isEditingLayout ? nil : DragGesture(minimumDistance: 0)
                    .onChanged { _ in
                        if isClientLocked {
                            if !isRewindActive {
                                isRewindActive = true
                                onToast?("Host controls Rewind in Link Mode")
                            }
                            return
                        }
                        if !isRewindActive {
                            isRewindActive = true
                            haptic.impactOccurred()
                            EmulatorBridge.shared.setRewindActive(true)
                        }
                    }
                    .onEnded { _ in
                        if isRewindActive {
                            isRewindActive = false
                            if !isClientLocked {
                                EmulatorBridge.shared.setRewindActive(false)
                            }
                        }
                    }
            )
    }

    private var quickSavePill: some View {
        Button(action: {
            if !isEditingLayout {
                haptic.impactOccurred()
                if isClientLocked {
                    onToast?("Host only in Link Mode")
                    return
                }
                EmulatorBridge.shared.saveStateSlotAsync(1) { ok in
                    onToast?(ok ? "Save slot 1" : "Save Failed")
                }
            }
        }) {
            Image(systemName: "square.and.arrow.down")
                .font(.system(size: 14, weight: .bold))
                .foregroundColor(.white)
                .frame(width: 38, height: 36)
                .background(Color.green.opacity(0.32))
                .cornerRadius(18)
                .overlay(RoundedRectangle(cornerRadius: 18).stroke(Color.green, lineWidth: 1))
        }
        .opacity(isClientLocked ? 0.35 : 1.0)
    }

    private var quickLoadPill: some View {
        Button(action: {
            if !isEditingLayout {
                haptic.impactOccurred()
                if isClientLocked {
                    onToast?("Host only in Link Mode")
                    return
                }
                EmulatorBridge.shared.loadStateSlotAsync(1) { ok in
                    onToast?(ok ? "Load slot 1" : "Slot 1 Empty")
                }
            }
        }) {
            Image(systemName: "arrow.uturn.down.circle")
                .font(.system(size: 14, weight: .bold))
                .foregroundColor(.white)
                .frame(width: 38, height: 36)
                .background(Color.teal.opacity(0.32))
                .cornerRadius(18)
                .overlay(RoundedRectangle(cornerRadius: 18).stroke(Color.teal, lineWidth: 1))
        }
        .opacity(isClientLocked ? 0.35 : 1.0)
    }

    private var turboPill: some View {
        Button(action: {
            if !isEditingLayout {
                haptic.impactOccurred()
                if isClientLocked {
                    onToast?("Host controls Turbo in Link Mode")
                    return
                }
                isTurboActive.toggle()
                EmulatorBridge.shared.setTurboActive(isTurboActive)
            }
        }) {
            Image(systemName: "bolt.fill")
                .font(.system(size: 14, weight: .bold))
                .foregroundColor(isTurboActive ? .black : .white)
                .frame(width: 38, height: 36)
                .background(isTurboActive ? Color.orange : Color.orange.opacity(0.3))
                .cornerRadius(18)
                .overlay(
                    RoundedRectangle(cornerRadius: 18)
                        .stroke(Color.orange, lineWidth: isTurboActive ? 2 : 1)
                )
        }
        .opacity(isClientLocked ? 0.35 : 1.0)
    }

    private var dpadView: some View {
        UIKitDPadView(isEditingLayout: isEditingLayout, spamMask: spamMask, inputState: inputState)
            .frame(width: 150, height: 150)
    }

    private var abView: some View {
        ZStack {
            actionButton(name: "B", bit: 1, color: .systemRed).offset(x: -36, y: 20)
            actionButton(name: "A", bit: 0, color: .systemBlue).offset(x: 36, y: -20)
        }
        .frame(width: 140, height: 140)
    }

    @ViewBuilder
    private func actionButton(name: String, bit: Int, color: UIColor) -> some View {
        let isSpamming = (spamMask & (1 << bit)) != 0
        UIKitTouchButton(
            title: name,
            font: .systemFont(ofSize: 22, weight: .bold),
            textColor: .white,
            baseColor: color.withAlphaComponent(0.45),
            pressedColor: color.withAlphaComponent(0.85),
            cornerRadius: 32,
            isCircle: true,
            borderColor: isSpamming ? .cyan : UIColor.white.withAlphaComponent(0.3),
            borderWidth: isSpamming ? 3 : 1.5,
            bit: bit,
            isEditingLayout: isEditingLayout,
            inputState: inputState
        )
        .frame(width: 64, height: 64)
    }

    @ViewBuilder
    private func menuPill(name: String, bit: Int) -> some View {
        let isSpamming = (spamMask & (1 << bit)) != 0
        UIKitTouchButton(
            title: name,
            font: .systemFont(ofSize: 10, weight: .bold),
            textColor: UIColor.white.withAlphaComponent(0.85),
            baseColor: UIColor.white.withAlphaComponent(0.15),
            pressedColor: UIColor.white.withAlphaComponent(0.40),
            cornerRadius: 13,
            isCircle: false,
            borderColor: isSpamming ? .cyan : .clear,
            borderWidth: isSpamming ? 2 : 0,
            bit: bit,
            isEditingLayout: isEditingLayout,
            inputState: inputState
        )
        .frame(width: 58, height: 26)
    }
}
