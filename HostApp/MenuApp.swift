// The menu bar app: switches the driver extension on and off, lists the Magpie
// daemons on the local network, and runs the bridge to the chosen one.

import AppKit
import IOKit
import Network
import SystemExtensions

@MainActor
final class MenuApp: NSObject, NSMenuDelegate, OSSystemExtensionRequestDelegate {
    private enum Link {
        case idle
        case connecting(String)
        case connected(source: String, drive: String)
        case failed(source: String, reason: String)
    }

    private let statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
    private let menu = NSMenu()
    private var browser: NWBrowser?
    private var sources: [String: NWEndpoint] = [:]      // service name → endpoint
    private var browserProblem: String?

    /// The source the user picked; kept across launches and reconnected to.
    private var wanted: String? = UserDefaults.standard.string(forKey: "source") {
        didSet { UserDefaults.standard.set(wanted, forKey: "source") }
    }
    private var link = Link.idle { didSet { updateIcon() } }
    private var bridge: Bridge?
    private var attempt = 0                               // invalidates older connection attempts
    private var retry: Timer?
    private var driverNote: String?                       // result of the last activation request

    func start() {
        menu.delegate = self
        statusItem.menu = menu
        updateIcon()
        startBrowsing()
        retry = Timer.scheduledTimer(withTimeInterval: 3, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated { self?.connectIfWanted() }
        }
    }

    func shutDown() {
        attempt += 1
        bridge?.stop()
        bridge = nil
        Self.ejectStaleDisc()
    }

    /// macOS does not poll a drive that has a disc, so after the bridge is
    /// gone it would show the old disc until something reads from it. Eject
    /// it instead. Call this only without a bridge: the eject then goes to the
    /// dext's local empty drive, not to the real one.
    private nonisolated static func ejectStaleDisc() {
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("MagpieController"))
        guard service != 0 else { return }
        defer { IOObjectRelease(service) }
        guard let name = IORegistryEntrySearchCFProperty(service, kIOServicePlane, "BSD Name" as CFString, kCFAllocatorDefault,
                                                         IOOptionBits(kIORegistryIterateRecursively)) as? String else { return }
        let whole = name.replacingOccurrences(of: #"s\d+$"#, with: "", options: .regularExpression)
        let diskutil = Process()
        diskutil.executableURL = URL(fileURLWithPath: "/usr/sbin/diskutil")
        diskutil.arguments = ["eject", "/dev/" + whole]
        diskutil.standardOutput = FileHandle.nullDevice
        diskutil.standardError = FileHandle.nullDevice
        guard (try? diskutil.run()) != nil else { return }
        diskutil.waitUntilExit()
    }

    // MARK: Driver

    private var driverLoaded: Bool {
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("MagpieController"))
        guard service != 0 else { return false }
        IOObjectRelease(service)
        return true
    }

    @objc private func toggleDriver() {
        let loaded = driverLoaded
        if loaded { disconnect(forget: false) }
        let request = loaded
            ? OSSystemExtensionRequest.deactivationRequest(forExtensionWithIdentifier: driverID, queue: .main)
            : OSSystemExtensionRequest.activationRequest(forExtensionWithIdentifier: driverID, queue: .main)
        request.delegate = self
        driverNote = loaded ? "Deactivating…" : "Activating…"
        OSSystemExtensionManager.shared.submitRequest(request)
    }

    nonisolated func request(_ request: OSSystemExtensionRequest,
                             actionForReplacingExtension existing: OSSystemExtensionProperties,
                             withExtension ext: OSSystemExtensionProperties) -> OSSystemExtensionRequest.ReplacementAction {
        .replace
    }

    nonisolated func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        MainActor.assumeIsolated {
            driverNote = "Allow it in System Settings → General → Login Items & Extensions → Driver Extensions"
        }
    }

    nonisolated func request(_ request: OSSystemExtensionRequest,
                             didFinishWithResult result: OSSystemExtensionRequest.Result) {
        let completed = result == .completed
        MainActor.assumeIsolated {
            driverNote = completed ? nil : "Takes effect after a restart"
        }
    }

    nonisolated func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        let text = error.localizedDescription
        MainActor.assumeIsolated { driverNote = "Failed: \(text)" }
    }

    // MARK: Sources

    private func startBrowsing() {
        let browser = NWBrowser(for: .bonjour(type: "_magpie._tcp", domain: nil), using: .tcp)
        browser.browseResultsChangedHandler = { [weak self] results, _ in
            var found: [String: NWEndpoint] = [:]
            for result in results {
                if case let .service(name, _, _, _) = result.endpoint { found[name] = result.endpoint }
            }
            MainActor.assumeIsolated {
                self?.sources = found
                self?.connectIfWanted()
            }
        }
        browser.stateUpdateHandler = { [weak self] state in
            var problem: String?
            switch state {
            case .failed(let error), .waiting(let error): problem = "\(error)"
            default: break
            }
            MainActor.assumeIsolated { self?.browserProblem = problem }
        }
        browser.start(queue: .main)
        self.browser = browser
    }

    @objc private func pick(_ item: NSMenuItem) {
        guard let name = item.representedObject as? String else { return }
        if name == wanted, case .connected = link { return }
        disconnect(forget: false)
        wanted = name
        connectIfWanted()
    }

    @objc private func disconnectClicked() {
        disconnect(forget: true)
    }

    private func disconnect(forget: Bool) {
        attempt += 1
        let had = bridge != nil
        bridge?.stop()
        bridge = nil
        link = .idle
        if forget { wanted = nil }
        if had { DispatchQueue.global().async { Self.ejectStaleDisc() } }
    }

    /// Connects to the wanted source when it is on the network, the driver is
    /// loaded and nothing is connected or connecting. Runs on changes and
    /// every few seconds, which is also the reconnect.
    private func connectIfWanted() {
        guard let name = wanted, let endpoint = sources[name], driverLoaded else { return }
        switch link {
        case .connecting, .connected: return
        case .idle, .failed: break
        }
        attempt += 1
        let mine = attempt
        link = .connecting(name)

        // Bonjour gives a service endpoint; the bridge wants a host and port.
        // A throwaway connection resolves it. The daemon announces IPv4 only.
        let parameters = NWParameters.tcp
        (parameters.defaultProtocolStack.internetProtocol as? NWProtocolIP.Options)?.version = .v4
        let probe = NWConnection(to: endpoint, using: parameters)
        probe.stateUpdateHandler = { [weak self] state in
            var target: (String, UInt16)?
            var problem: String?
            switch state {
            case .ready:
                if case let .hostPort(host, port) = probe.currentPath?.remoteEndpoint {
                    target = ("\(host)".components(separatedBy: "%")[0], port.rawValue)
                } else {
                    problem = "could not resolve the source"
                }
            case .failed(let error), .waiting(let error):
                problem = "\(error)"
            default:
                return
            }
            probe.stateUpdateHandler = nil
            probe.cancel()
            MainActor.assumeIsolated {
                guard let self, self.attempt == mine else { return }
                if let target {
                    self.openBridge(source: name, host: target.0, port: target.1, attempt: mine)
                } else {
                    self.link = .failed(source: name, reason: problem ?? "unknown")
                }
            }
        }
        probe.start(queue: .main)
    }

    private func openBridge(source: String, host: String, port: UInt16, attempt mine: Int) {
        // Connecting blocks, so not on the main thread.
        DispatchQueue.global().async { [weak self] in
            let result = Result {
                try Bridge(host: host, port: port) { reason in
                    DispatchQueue.main.async {
                        MainActor.assumeIsolated {
                            guard let self, self.attempt == mine else { return }
                            self.bridge = nil
                            self.link = .failed(source: source, reason: reason)
                            DispatchQueue.global().async { Self.ejectStaleDisc() }
                        }
                    }
                }
            }
            DispatchQueue.main.async {
                MainActor.assumeIsolated {
                    switch result {
                    case .success(let bridge):
                        guard let self, self.attempt == mine else { bridge.stop(); return }
                        self.bridge = bridge
                        self.link = .connected(source: source, drive: bridge.driveDescription)
                    case .failure(let error):
                        guard let self, self.attempt == mine else { return }
                        self.link = .failed(source: source, reason: "\(error)")
                    }
                }
            }
        }
    }

    // MARK: Menu

    private func updateIcon() {
        var connected = false
        if case .connected = link { connected = true }
        let image = NSImage(systemSymbolName: connected ? "opticaldisc.fill" : "opticaldisc",
                            accessibilityDescription: "Magpie")
        image?.isTemplate = true
        statusItem.button?.image = image
    }

    private func addInfo(_ text: String) {
        let item = NSMenuItem(title: text, action: nil, keyEquivalent: "")
        item.isEnabled = false
        menu.addItem(item)
    }

    func menuNeedsUpdate(_ menu: NSMenu) {
        menu.removeAllItems()
        let loaded = driverLoaded

        addInfo(loaded ? "Driver: active" : "Driver: not active")
        if let driverNote { addInfo(driverNote) }
        let toggle = NSMenuItem(title: loaded ? "Deactivate Driver" : "Activate Driver",
                                action: #selector(toggleDriver), keyEquivalent: "")
        toggle.target = self
        menu.addItem(toggle)
        menu.addItem(.separator())

        addInfo("CD drives on the network")
        var names = Set(sources.keys)
        if let wanted { names.insert(wanted) }
        if names.isEmpty { addInfo(browserProblem.map { "Search failed: \($0)" } ?? "None found") }
        for name in names.sorted() {
            let item = NSMenuItem(title: name, action: #selector(pick(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = name
            item.state = name == wanted ? .on : .off
            menu.addItem(item)
            guard name == wanted else { continue }
            let status: String
            switch link {
            case .connected(_, let drive): status = "Connected: \(drive)"
            case .connecting: status = "Connecting…"
            case .failed(_, let reason): status = "Not connected: \(reason)"
            case .idle: status = !loaded ? "Waiting for the driver" : sources[name] == nil ? "Not on the network" : "Not connected"
            }
            let line = NSMenuItem(title: status, action: nil, keyEquivalent: "")
            line.isEnabled = false
            line.indentationLevel = 1
            menu.addItem(line)
        }
        if wanted != nil {
            let item = NSMenuItem(title: "Disconnect", action: #selector(disconnectClicked), keyEquivalent: "")
            item.target = self
            menu.addItem(item)
        }
        menu.addItem(.separator())
        menu.addItem(NSMenuItem(title: "Quit Magpie", action: #selector(NSApplication.terminate(_:)), keyEquivalent: "q"))
    }
}

@MainActor
final class MenuAppDelegate: NSObject, NSApplicationDelegate {
    private let menuApp = MenuApp()

    func applicationDidFinishLaunching(_ notification: Notification) {
        menuApp.start()
    }

    func applicationWillTerminate(_ notification: Notification) {
        menuApp.shutDown()   // so the driver sees the bridge leave
    }
}
