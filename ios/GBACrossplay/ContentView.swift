import SwiftUI
import UniformTypeIdentifiers

class BridgeObserver: NSObject, ObservableObject, EmulatorBridgeDelegate {
    @Published var isConnected: Bool = false
    @Published var isHosting: Bool = false
    @Published var peerName: String = "Offline"
    @Published var isTurbo: Bool = false
    @Published var turboMultiplier: UInt8 = 3
    @Published var isRewinding: Bool = false
    @Published var rewindFill: Double = 0.0
    private var rewindTimer: Timer?

    override init() {
        super.init()
        EmulatorBridge.shared.delegate = self
        rewindTimer = Timer.scheduledTimer(withTimeInterval: 0.1, repeats: true) { [weak self] _ in
            guard let self = self else { return }
            let rew = EmulatorBridge.shared.isRewinding
            if self.isRewinding != rew { self.isRewinding = rew }
            if rew { self.rewindFill = Double(EmulatorBridge.shared.rewindFillProgress) }
        }
    }

    deinit {
        rewindTimer?.invalidate()
    }

    func emulatorDidUpdateTurboState(_ isTurbo: Bool, multiplier: UInt8) {
        self.isTurbo = isTurbo
        self.turboMultiplier = multiplier
    }

    func emulatorDidConnectPeer(_ peerIP: String) {
        self.isConnected = true
        self.isHosting = false
        self.peerName = peerIP
    }

    func emulatorDidDisconnect() {
        self.isConnected = false
        self.isHosting = false
        self.peerName = "Offline"
    }
}

struct ContentView: View {
    @StateObject private var discovery = BonjourDiscovery()
    @StateObject private var controllerManager = GameControllerManager()
    @StateObject private var bridgeObserver = BridgeObserver()
    @StateObject private var gamepadLayout = GamepadLayoutSettings()

    @AppStorage("cfg_fill_screen") private var fillScreen: Bool = false
    @AppStorage("cfg_rewind_min") private var rewindMinutes: Int = 10
    @AppStorage("cfg_rewind_step") private var rewindStepFrames: Int = 10
    @AppStorage("cfg_rewind_speed") private var rewindSpeed: Int = 2
    @AppStorage("cfg_resume_on_start") private var resumeOnStart: Bool = true
    @AppStorage("cfg_persistent_rewind") private var persistentRewind: Bool = false

    @State private var hasLoadedROM: Bool = false
    @State private var isShowingLobby: Bool = false
    @State private var isShowingLibrary: Bool = false
    @State private var isShowingSettings: Bool = false
    @State private var isEditingLayout: Bool = false
    @State private var isShowingButtonPicker: Bool = false
    @State private var layoutSnapshot: GamepadLayoutSettings.Snapshot? = nil
    @State private var isImportingROM: Bool = false
    @State private var manualIP: String = ""
    @State private var loadedROMName: String = "No ROM Loaded"
    @State private var romFiles: [URL] = []
    @State private var statusBanner: String? = nil

    var body: some View {
        GeometryReader { geo in
            let isLandscape = geo.size.width > geo.size.height
            ZStack {
                Color.black.ignoresSafeArea()

                if hasLoadedROM {
                    if fillScreen {
                        MetalView()
                            .ignoresSafeArea()
                    } else if isLandscape {
                        MetalView()
                            .aspectRatio(1.5, contentMode: .fit)
                            .frame(maxWidth: .infinity, maxHeight: .infinity)
                            .ignoresSafeArea()
                    }
                }

                VStack(spacing: 8) {
                    topBar(isLandscape: isLandscape)

                    if !hasLoadedROM {
                        homeMenuView
                    } else {
                        if !fillScreen && !isLandscape {
                            Spacer(minLength: 16)
                            MetalView()
                                .aspectRatio(1.5, contentMode: .fit)
                                .frame(maxWidth: .infinity)
                                .background(Color.black)
                        }

                        Spacer()

                        VirtualGamepad(
                            layout: gamepadLayout,
                            isEditingLayout: $isEditingLayout,
                            isLandscape: isLandscape,
                            isClientLocked: bridgeObserver.isConnected && !EmulatorBridge.shared.isHost,
                            onToast: { msg in showToast(msg) }
                        )
                        .padding(.bottom, isLandscape ? 8 : 12)
                    }
                }

                if isEditingLayout {
                    remapOverlayBar(isLandscape: isLandscape)
                }

                if let banner = statusBanner {
                    VStack {
                        Text(banner)
                            .font(.caption.bold())
                            .foregroundColor(.black)
                            .padding(.horizontal, 14)
                            .padding(.vertical, 6)
                            .background(Color.green.opacity(0.92))
                            .cornerRadius(10)
                            .padding(.top, 52)
                        Spacer()
                    }
                }
            }
        }
        .statusBar(hidden: true)
        .sheet(isPresented: $isShowingLobby) {
            lobbySheet
        }
        .sheet(isPresented: $isShowingLibrary) {
            librarySheet
        }
        .sheet(isPresented: $isShowingSettings) {
            settingsSheet
        }
        .onReceive(NotificationCenter.default.publisher(for: .openGbaROMURL)) { note in
            if let url = note.object as? URL {
                importAndLoadROM(from: url)
            }
        }
        .onAppear {
            discovery.startScanning()
            EmulatorBridge.shared.configureRewindMinutes(Int32(rewindMinutes), intervalFrames: Int32(rewindStepFrames))
            EmulatorBridge.shared.setRewindSpeed(Int32(rewindSpeed))
            EmulatorBridge.shared.setPersistenceResumeOnStart(resumeOnStart, persistentRewind: persistentRewind)
            EmulatorBridge.shared.setAutoSaveIntervalSec(5)
            ensureDocumentsFolderVisible()
            refreshROMFiles()
        }
    }

    private var homeMenuView: some View {
        VStack(spacing: 16) {
            Spacer()
            Text("LinkBoy")
                .font(.largeTitle.bold())
                .foregroundColor(.white)

            if romFiles.isEmpty {
                Text("No .gba games found in On My iPad → LinkBoy → ROMs")
                    .font(.subheadline)
                    .foregroundColor(.white.opacity(0.7))
                    .multilineTextAlignment(.center)
                    .padding(.horizontal, 32)
            } else {
                ScrollView {
                    VStack(spacing: 10) {
                        ForEach(romFiles, id: \.self) { url in
                            Button {
                                loadROM(url: url)
                            } label: {
                                HStack {
                                    Image(systemName: "gamecontroller.fill")
                                        .foregroundColor(.cyan)
                                    Text(url.deletingPathExtension().lastPathComponent)
                                        .font(.headline)
                                        .foregroundColor(.white)
                                    Spacer()
                                    Image(systemName: "play.fill")
                                        .foregroundColor(.green)
                                }
                                .padding(.horizontal, 16)
                                .padding(.vertical, 12)
                                .background(Color.white.opacity(0.1))
                                .cornerRadius(12)
                            }
                        }
                    }
                    .padding(.horizontal, 24)
                }
                .frame(maxWidth: 480, maxHeight: 280)
            }

            HStack(spacing: 12) {
                Button {
                    refreshROMFiles()
                    isShowingLibrary = true
                } label: {
                    Label("Import .gba", systemImage: "plus.circle.fill")
                        .font(.subheadline.bold())
                        .padding(.horizontal, 14)
                        .padding(.vertical, 10)
                        .background(Color.blue)
                        .foregroundColor(.white)
                        .cornerRadius(10)
                }

                Button {
                    isShowingLobby = true
                } label: {
                    Label("Link Remote", systemImage: "antenna.radiowaves.left.and.right")
                        .font(.subheadline.bold())
                        .padding(.horizontal, 14)
                        .padding(.vertical, 10)
                        .background(Color.white.opacity(0.15))
                        .foregroundColor(.white)
                        .cornerRadius(10)
                }
            }
            Spacer()
        }
    }

    private func topBar(isLandscape: Bool) -> some View {
        HStack(spacing: 10) {
            Menu {
                Button {
                    refreshROMFiles()
                    isShowingLibrary = true
                } label: {
                    Label("Games (\(romFiles.count))", systemImage: "folder.fill")
                }

                Button {
                    isShowingLobby = true
                } label: {
                    Label(
                        bridgeObserver.isConnected ? "Link: \(bridgeObserver.peerName)" :
                            (bridgeObserver.isHosting ? "Link: Hosting..." : "Link Remote"),
                        systemImage: "antenna.radiowaves.left.and.right"
                    )
                }

                Divider()

                if EmulatorBridge.shared.isHostOrSinglePlayer {
                    Button {
                        EmulatorBridge.shared.saveStateSlotAsync(1) { ok in
                            showToast(ok ? "Save slot 1" : "Save Failed")
                        }
                    } label: {
                        Label("Save slot 1", systemImage: "square.and.arrow.down")
                    }

                    Button {
                        EmulatorBridge.shared.loadStateSlotAsync(1) { ok in
                            showToast(ok ? "Load slot 1" : "Slot 1 Empty")
                        }
                    } label: {
                        Label("Load slot 1", systemImage: "arrow.uturn.down.circle")
                    }

                    if EmulatorBridge.shared.isConnected && EmulatorBridge.shared.isHostOrSinglePlayer {
                        Divider()

                        Button {
                            EmulatorBridge.shared.saveMultiplayerStateSlotAsync(1) { ok in
                                showToast(ok ? "MP Save slot 1 synced" : "MP Save Failed")
                            }
                        } label: {
                            Label("MP Save slot 1 (Synced)", systemImage: "square.and.arrow.down.on.square")
                        }

                        Button {
                            EmulatorBridge.shared.loadMultiplayerStateSlotAsync(1) { ok in
                                showToast(ok ? "MP Load slot 1 synced" : "MP Slot 1 Empty")
                            }
                        } label: {
                            Label("MP Load slot 1 (Synced)", systemImage: "arrow.uturn.down.square")
                        }
                    }

                    Menu {
                        Button("0.25x (Slow)") { setSpeed(25, active: true) }
                        Button("0.5x (Slow)")  { setSpeed(50, active: true) }
                        Button("0.75x (Slow)") { setSpeed(75, active: true) }
                        Button("1x (Normal)")  { setSpeed(2, active: false) }
                        Button("2x Fast")      { setSpeed(2, active: true) }
                        Button("3x Fast")      { setSpeed(3, active: true) }
                        Button("4x Fast")      { setSpeed(4, active: true) }
                        Button("8x Fast")      { setSpeed(8, active: true) }
                        Button("MAX (Unbounded)") { setSpeed(255, active: true) }
                    } label: {
                        Label("Speed", systemImage: "bolt.fill")
                    }
                } else {
                    Text("Client Mode: Host controls Save/Load/FF")
                }

                Divider()

                Button {
                    enterRemapMode(isLandscape: isLandscape)
                } label: {
                    Label("Remap Controls", systemImage: "arrow.up.left.and.arrow.down.right")
                }

                Button {
                    isShowingSettings = true
                } label: {
                    Label("Settings", systemImage: "gearshape.fill")
                }
            } label: {
                HStack(spacing: 6) {
                    Image(systemName: "line.3.horizontal")
                    Text("Menu")
                }
                .font(.caption.bold())
                .foregroundColor(.white)
                .padding(.horizontal, 12)
                .padding(.vertical, 7)
                .background(Color.black.opacity(0.55))
                .overlay(RoundedRectangle(cornerRadius: 12).stroke(Color.white.opacity(0.25), lineWidth: 1))
                .cornerRadius(12)
            }

            if bridgeObserver.isConnected || bridgeObserver.isHosting {
                HStack(spacing: 5) {
                    Circle()
                        .fill(bridgeObserver.isConnected ? Color.green : Color.orange)
                        .frame(width: 7, height: 7)
                    Text(bridgeObserver.isConnected ? bridgeObserver.peerName : "Hosting")
                        .font(.caption2.bold())
                        .foregroundColor(.white)
                }
                .padding(.horizontal, 8)
                .padding(.vertical, 5)
                .background(Color.black.opacity(0.5))
                .cornerRadius(10)
            }

            Spacer()

            if bridgeObserver.isRewinding {
                HStack(spacing: 6) {
                    Text("<< REW")
                        .font(.caption2.bold())
                        .foregroundColor(.black)
                        .padding(.horizontal, 6)
                        .padding(.vertical, 3)
                        .background(Color.purple)
                        .cornerRadius(6)
                    ProgressView(value: bridgeObserver.rewindFill)
                        .tint(.purple)
                        .frame(width: 60)
                }
            } else if bridgeObserver.isTurbo {
                Text(speedLabel(bridgeObserver.turboMultiplier))
                    .font(.caption2.bold())
                    .foregroundColor(.black)
                    .padding(.horizontal, 8)
                    .padding(.vertical, 4)
                    .background(bridgeObserver.turboMultiplier == 255 ? Color.pink : (bridgeObserver.turboMultiplier >= 25 && bridgeObserver.turboMultiplier <= 75 ? Color.cyan : Color.orange))
                    .cornerRadius(8)
            }

            if controllerManager.isControllerConnected {
                Image(systemName: "gamecontroller.fill")
                    .foregroundColor(.green)
                    .font(.subheadline)
            }
        }
        .padding(.horizontal, 16)
        .padding(.top, 8)
    }

    private func remapOverlayBar(isLandscape: Bool) -> some View {
        VStack {
            HStack(spacing: 10) {
                Text("Remap (\(isLandscape ? "Land" : "Port"))")
                    .font(.caption.bold())
                    .foregroundColor(.black)

                Button {
                    isShowingButtonPicker = true
                } label: {
                    Label("Add / Remove", systemImage: "plus.slash.minus")
                        .font(.caption.bold())
                        .padding(.horizontal, 10)
                        .padding(.vertical, 5)
                        .background(Color.black.opacity(0.85))
                        .foregroundColor(.white)
                        .cornerRadius(8)
                }
                .popover(isPresented: $isShowingButtonPicker) {
                    buttonPickerPopover
                }

                Button("Reset") {
                    gamepadLayout.resetToDefaults(isLandscape: isLandscape)
                }
                .font(.caption.bold())
                .padding(.horizontal, 10)
                .padding(.vertical, 5)
                .background(Color.red.opacity(0.9))
                .foregroundColor(.white)
                .cornerRadius(8)

                Button("Cancel") {
                    if let snap = layoutSnapshot {
                        gamepadLayout.restoreSnapshot(snap)
                    }
                    layoutSnapshot = nil
                    isEditingLayout = false
                }
                .font(.caption.bold())
                .padding(.horizontal, 10)
                .padding(.vertical, 5)
                .background(Color.black.opacity(0.25))
                .foregroundColor(.black)
                .cornerRadius(8)

                Button("Done") {
                    layoutSnapshot = nil
                    isEditingLayout = false
                }
                .font(.caption.bold())
                .padding(.horizontal, 10)
                .padding(.vertical, 5)
                .background(Color.black)
                .foregroundColor(.yellow)
                .cornerRadius(8)
            }
            .padding(10)
            .background(Color.yellow)
            .cornerRadius(12)
            .shadow(radius: 6)
            .padding(.top, 52)
            Spacer()
        }
    }

    private var buttonPickerPopover: some View {
        NavigationView {
            List {
                Toggle("Rewind", isOn: $gamepadLayout.showRewind)
                Toggle("Spam Picker", isOn: $gamepadLayout.showSpam)
                Toggle("Spam A", isOn: $gamepadLayout.showSpamA)
                Toggle("Spam B", isOn: $gamepadLayout.showSpamB)
                Toggle("Turbo (FF)", isOn: $gamepadLayout.showTurbo)
                Toggle("Quick Save", isOn: $gamepadLayout.showQuickSave)
                Toggle("Quick Load", isOn: $gamepadLayout.showQuickLoad)
                Toggle("L Shoulder", isOn: $gamepadLayout.showL)
                Toggle("R Shoulder", isOn: $gamepadLayout.showR)
                Toggle("Start", isOn: $gamepadLayout.showStart)
                Toggle("Select", isOn: $gamepadLayout.showSelect)
            }
            .navigationTitle("Buttons")
            .navigationBarItems(trailing: Button("Done") { isShowingButtonPicker = false })
        }
        .frame(minWidth: 280, minHeight: 420)
    }

    private var librarySheet: some View {
        NavigationView {
            List {
                Section(header: Text("GBA Games (On My iPad → LinkBoy)")) {
                    if romFiles.isEmpty {
                        Text("No .gba ROMs found yet. Tap 'Import .gba ROM from Files' below, or drop .gba files into On My iPad → LinkBoy → ROMs.")
                            .foregroundColor(.secondary)
                            .font(.subheadline)
                    } else {
                        ForEach(romFiles, id: \.self) { url in
                            Button(action: {
                                loadROM(url: url)
                                isShowingLibrary = false
                            }) {
                                HStack {
                                    Image(systemName: "gamecontroller")
                                    Text(url.deletingPathExtension().lastPathComponent)
                                        .foregroundColor(.primary)
                                    Spacer()
                                    if url.deletingPathExtension().lastPathComponent == loadedROMName {
                                        Image(systemName: "checkmark.circle.fill")
                                            .foregroundColor(.green)
                                    }
                                }
                            }
                        }
                    }
                }

                Section {
                    Button(action: { isImportingROM = true }) {
                        Label("Import .gba ROM from Files", systemImage: "plus.circle.fill")
                    }
                }
            }
            .navigationTitle("Games")
            .navigationBarItems(trailing: Button("Done") { isShowingLibrary = false })
            .fileImporter(
                isPresented: $isImportingROM,
                allowedContentTypes: [UTType.data, UTType.item],
                allowsMultipleSelection: false
            ) { result in
                switch result {
                case let .success(urls):
                    if let srcURL = urls.first {
                        importAndLoadROM(from: srcURL)
                    }
                case let .failure(error):
                    showToast("Import error: \(error.localizedDescription)")
                }
            }
        }
    }

    private var lobbySheet: some View {
        NavigationView {
            List {
                Section(header: Text("Link Status (My Boy! Mode)")) {
                    if bridgeObserver.isConnected || bridgeObserver.isHosting {
                        HStack {
                            Text(bridgeObserver.isConnected ? "Connected to \(bridgeObserver.peerName)" : "Hosting on port 52841 (waiting for peer...)")
                                .font(.subheadline)
                            Spacer()
                            Button("Disconnect", role: .destructive) {
                                EmulatorBridge.shared.disconnect()
                                bridgeObserver.isHosting = false
                                bridgeObserver.isConnected = false
                            }
                        }
                    } else {
                        Button(action: {
                            if EmulatorBridge.shared.startHosting(onPort: 52841) {
                                bridgeObserver.isHosting = true
                                showToast("Hosting on Port 52841")
                                isShowingLobby = false
                            }
                        }) {
                            Label("Host Link Server (Wi-Fi)", systemImage: "antenna.radiowaves.left.and.right")
                        }
                    }
                }

                Section(header: Text("Nearby Hosts (Auto-Discovery)")) {
                    if discovery.hosts.isEmpty {
                        HStack {
                            ProgressView()
                                .padding(.trailing, 8)
                            Text("Searching Wi-Fi for GBA Hosts...")
                                .foregroundColor(.secondary)
                        }
                    } else {
                        ForEach(discovery.hosts) { host in
                            HStack {
                                VStack(alignment: .leading) {
                                    Text(host.name)
                                        .font(.headline)
                                    Text("\(host.gameTitle) • \(host.ip):\(host.port)")
                                        .font(.caption)
                                        .foregroundColor(.secondary)
                                }
                                Spacer()
                                Button("Join") {
                                    connect(to: host.ip, port: host.port)
                                }
                                .buttonStyle(.borderedProminent)
                            }
                        }
                    }
                }

                Section(header: Text("Manual Connect")) {
                    HStack {
                        TextField("Host IP (e.g. 192.168.1.15)", text: $manualIP)
                            .keyboardType(.numbersAndPunctuation)
                        Button("Connect") {
                            connect(to: manualIP, port: 52841)
                        }
                        .disabled(manualIP.isEmpty)
                    }
                }
            }
            .navigationTitle("Link Remote")
            .navigationBarItems(trailing: Button("Done") { isShowingLobby = false })
        }
    }

    private var settingsSheet: some View {
        NavigationView {
            Form {
                Section(header: Text("Display")) {
                    Toggle("Fill Screen (Stretch)", isOn: $fillScreen)
                }

                Section(header: Text("Rewind (Single Player)")) {
                    Picker("Rewind Buffer", selection: $rewindMinutes) {
                        Text("Off").tag(0)
                        Text("2 Minutes").tag(2)
                        Text("5 Minutes").tag(5)
                        Text("10 Minutes").tag(10)
                        Text("15 Minutes").tag(15)
                    }
                    .onChange(of: rewindMinutes) { val in
                        EmulatorBridge.shared.configureRewindMinutes(Int32(val), intervalFrames: Int32(rewindStepFrames))
                    }

                    Picker("Snapshot Precision", selection: $rewindStepFrames) {
                        Text("Every 5 frames (Ultra)").tag(5)
                        Text("Every 10 frames (Default)").tag(10)
                        Text("Every 15 frames").tag(15)
                        Text("Every 30 frames (Light)").tag(30)
                    }
                    .onChange(of: rewindStepFrames) { val in
                        EmulatorBridge.shared.configureRewindMinutes(Int32(rewindMinutes), intervalFrames: Int32(val))
                    }

                    Picker("Rewind Speed", selection: $rewindSpeed) {
                        Text("0.5x").tag(1)
                        Text("1x (Default)").tag(2)
                        Text("2x").tag(3)
                        Text("4x").tag(4)
                        Text("8x").tag(5)
                    }
                    .onChange(of: rewindSpeed) { val in
                        EmulatorBridge.shared.setRewindSpeed(Int32(val))
                    }
                }

                Section(header: Text("Persistence")) {
                    Toggle("Resume Where App Quit", isOn: $resumeOnStart)
                        .onChange(of: resumeOnStart) { val in
                            EmulatorBridge.shared.setPersistenceResumeOnStart(val, persistentRewind: persistentRewind)
                        }
                    Toggle("Persistent Rewind Buffer", isOn: $persistentRewind)
                        .onChange(of: persistentRewind) { val in
                            EmulatorBridge.shared.setPersistenceResumeOnStart(resumeOnStart, persistentRewind: val)
                        }
                }

                Section(header: Text("Controls (Saved Per Rotation)")) {
                    Toggle("Show Spam A Button", isOn: $gamepadLayout.showSpamA)
                    Toggle("Show Spam B Button", isOn: $gamepadLayout.showSpamB)
                    Button("Remap / Add / Remove Controls") {
                        isShowingSettings = false
                        let land = UIScreen.main.bounds.width > UIScreen.main.bounds.height
                        enterRemapMode(isLandscape: land)
                    }
                }
            }
            .navigationTitle("Settings")
            .navigationBarItems(trailing: Button("Done") { isShowingSettings = false })
        }
    }

    private func enterRemapMode(isLandscape: Bool) {
        layoutSnapshot = gamepadLayout.captureSnapshot(isLandscape: isLandscape)
        isEditingLayout = true
    }

    private func connect(to ip: String, port: UInt16) {
        if EmulatorBridge.shared.connect(toHost: ip, port: port) {
            isShowingLobby = false
            showToast("Linked with \(ip)")
        } else {
            showToast("Connection failed")
        }
    }

    private func documentsDir() -> URL {
        FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
    }

    private func romsDir() -> URL {
        documentsDir().appendingPathComponent("ROMs", isDirectory: true)
    }

    private func ensureDocumentsFolderVisible() {
        let dir = romsDir()
        if !FileManager.default.fileExists(atPath: dir.path) {
            try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        }
    }

    private func refreshROMFiles() {
        var found: [URL] = []
        for base in [documentsDir(), romsDir()] {
            let items = (try? FileManager.default.contentsOfDirectory(at: base, includingPropertiesForKeys: nil)) ?? []
            found.append(contentsOf: items.filter { $0.pathExtension.lowercased() == "gba" })
        }
        var seen = Set<String>()
        romFiles = found
            .filter { seen.insert($0.lastPathComponent).inserted }
            .sorted { $0.lastPathComponent.localizedCaseInsensitiveCompare($1.lastPathComponent) == .orderedAscending }
    }

    private func importAndLoadROM(from srcURL: URL) {
        let accessed = srcURL.startAccessingSecurityScopedResource()
        defer { if accessed { srcURL.stopAccessingSecurityScopedResource() } }

        ensureDocumentsFolderVisible()
        let dstURL = romsDir().appendingPathComponent(srcURL.lastPathComponent)
        do {
            if srcURL.standardizedFileURL != dstURL.standardizedFileURL {
                if FileManager.default.fileExists(atPath: dstURL.path) {
                    try FileManager.default.removeItem(at: dstURL)
                }
                try FileManager.default.copyItem(at: srcURL, to: dstURL)
            }
            refreshROMFiles()
            loadROM(url: dstURL)
            isShowingLibrary = false
        } catch {
            showToast("Import failed")
        }
    }

    private func loadROM(url: URL) {
        EmulatorBridge.shared.configureRewindMinutes(Int32(rewindMinutes), intervalFrames: Int32(rewindStepFrames))
        EmulatorBridge.shared.setRewindSpeed(Int32(rewindSpeed))
        EmulatorBridge.shared.setPersistenceResumeOnStart(resumeOnStart, persistentRewind: persistentRewind)
        if EmulatorBridge.shared.loadROM(atPath: url.path) {
            loadedROMName = EmulatorBridge.shared.gameTitle
            hasLoadedROM = true
            EmulatorBridge.shared.startEmulation()
        } else {
            showToast("Failed to load ROM")
        }
    }

    private func setSpeed(_ mult: UInt8, active: Bool) {
        EmulatorBridge.shared.setTurboMultiplier(mult)
        EmulatorBridge.shared.setTurboActive(active)
    }

    private func speedLabel(_ mult: UInt8) -> String {
        switch mult {
        case 255: return "MAX"
        case 25:  return "0.25x"
        case 50:  return "0.5x"
        case 75:  return "0.75x"
        default:  return "\(mult)x"
        }
    }

    private func showToast(_ msg: String) {
        statusBanner = msg
        DispatchQueue.main.asyncAfter(deadline: .now() + 2.2) {
            if statusBanner == msg { statusBanner = nil }
        }
    }
}
