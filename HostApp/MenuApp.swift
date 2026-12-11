// The menu bar app's state and actions: the driver extension, the Magpie
// daemons on the local network, and the bridge to the chosen one. The
// interface is in MenuViews.swift.

import AppKit
import IOKit
import Network
import ServiceManagement
import SystemExtensions

enum Link: Equatable {
    case idle
    case connecting(String)
    case connected(source: String, drive: String)
    case failed(source: String, reason: String)

    var isConnected: Bool {
        if case .connected = self { return true }
        return false
    }
}

@MainActor
final class AppModel: NSObject, ObservableObject, OSSystemExtensionRequestDelegate {
    private var browser: NWBrowser?
    private var sources: [String: NWEndpoint] = [:] {     // service name → endpoint
        didSet { publishDrives() }
    }

    /// The drives to list: those on the network, and the chosen one even
    /// while it is away.
    @Published private(set) var drives: [String] = []
    @Published private(set) var browserProblem: String?

    /// The source the user picked; kept across launches and reconnected to.
    @Published private(set) var wanted: String? = UserDefaults.standard.string(forKey: "source") {
        didSet {
            UserDefaults.standard.set(wanted, forKey: "source")
            publishDrives()
        }
    }
    @Published private(set) var link = Link.idle
    @Published private(set) var driverLoaded = false
    @Published private(set) var driverNote: String?       // progress or result of the last activation request
    @Published private(set) var hasDisc = false
    @Published private(set) var startsAtLogin = SMAppService.mainApp.status == .enabled

    private var bridge: Bridge?
    private var attempt = 0                               // invalidates older connection attempts
    private var timer: Timer?
    private var ticks = 0

    func start() {
        refresh()
        publishDrives()
        startBrowsing()
        // Every second: driver and disc state for the interface. Every third:
        // connect or reconnect to the chosen drive.
        timer = Timer.scheduledTimer(withTimeInterval: 1, repeats: true) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self else { return }
                self.refresh()
                self.ticks += 1
                if self.ticks % 3 == 0 { self.connectIfWanted() }
            }
        }
    }

    /// Reads the driver and disc state from the I/O Registry.
    func refresh() {
        let loaded = Self.driverIsLoaded()
        if loaded != driverLoaded {
            driverLoaded = loaded
            driverNote = nil   // the request this note was about has taken effect
        }
        let disc = Self.discName() != nil
        if disc != hasDisc { hasDisc = disc }
    }

    private func publishDrives() {
        var names = Set(sources.keys)
        if let wanted { names.insert(wanted) }
        let sorted = names.sorted()
        if sorted != drives { drives = sorted }
    }

    func isOnNetwork(_ name: String) -> Bool { sources[name] != nil }

    func shutDown() {
        attempt += 1
        bridge?.stop()
        bridge = nil
        Self.ejectDisc()
    }

    /// The BSD name of the disc in the Magpie drive ("disk10"), or nil
    /// without a disc.
    private nonisolated static func discName() -> String? {
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("MagpieController"))
        guard service != 0 else { return nil }
        defer { IOObjectRelease(service) }
        guard let name = IORegistryEntrySearchCFProperty(service, kIOServicePlane, "BSD Name" as CFString, kCFAllocatorDefault,
                                                         IOOptionBits(kIORegistryIterateRecursively)) as? String else { return nil }
        return name.replacingOccurrences(of: #"s\d+$"#, with: "", options: .regularExpression)
    }

    /// Ejects the disc as Finder would. With a bridge the eject reaches the
    /// real drive and opens its tray. Without one it reaches only the dext's
    /// local empty drive: macOS does not poll a drive that has a disc, so
    /// after the bridge is gone it would show the old disc until something
    /// reads from it.
    private nonisolated static func ejectDisc() {
        guard let whole = discName() else { return }
        let diskutil = Process()
        diskutil.executableURL = URL(fileURLWithPath: "/usr/sbin/diskutil")
        diskutil.arguments = ["eject", "/dev/" + whole]
        diskutil.standardOutput = FileHandle.nullDevice
        diskutil.standardError = FileHandle.nullDevice
        guard (try? diskutil.run()) != nil else { return }
        diskutil.waitUntilExit()
    }

    // MARK: Driver

    private nonisolated static func driverIsLoaded() -> Bool {
        let service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("MagpieController"))
        guard service != 0 else { return false }
        IOObjectRelease(service)
        return true
    }

    func activateDriver() {
        let request = OSSystemExtensionRequest.activationRequest(forExtensionWithIdentifier: driverID, queue: .main)
        request.delegate = self
        driverNote = "Activating…"
        OSSystemExtensionManager.shared.submitRequest(request)
    }

    func deactivateDriver() {
        disconnect(forget: false)
        let request = OSSystemExtensionRequest.deactivationRequest(forExtensionWithIdentifier: driverID, queue: .main)
        request.delegate = self
        driverNote = "Deactivating…"
        OSSystemExtensionManager.shared.submitRequest(request)
    }

    func setStartsAtLogin(_ on: Bool) {
        do {
            if on { try SMAppService.mainApp.register() } else { try SMAppService.mainApp.unregister() }
        } catch {
            NSLog("Magpie: changing the login item failed: \(error)")
        }
        startsAtLogin = SMAppService.mainApp.status == .enabled
    }

    nonisolated func request(_ request: OSSystemExtensionRequest,
                             actionForReplacingExtension existing: OSSystemExtensionProperties,
                             withExtension ext: OSSystemExtensionProperties) -> OSSystemExtensionRequest.ReplacementAction {
        .replace
    }

    nonisolated func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        MainActor.assumeIsolated {
            driverNote = "Allow the driver in System Settings → General → Login Items & Extensions → Driver Extensions."
        }
    }

    nonisolated func request(_ request: OSSystemExtensionRequest,
                             didFinishWithResult result: OSSystemExtensionRequest.Result) {
        let completed = result == .completed
        MainActor.assumeIsolated {
            driverNote = completed ? nil : "Takes effect after a restart."
            refresh()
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

    /// Makes `name` the drive to use and connects to it.
    func connect(to name: String) {
        if name == wanted, link != .idle { return }
        disconnect(forget: false)
        wanted = name
        connectIfWanted()
    }

    /// Ends the connection and stops reconnecting.
    func disconnect() {
        disconnect(forget: true)
    }

    /// Ejects the disc; with a drive connected its tray opens.
    func eject() {
        DispatchQueue.global().async { Self.ejectDisc() }
    }

    private func disconnect(forget: Bool) {
        attempt += 1
        let had = bridge != nil
        bridge?.stop()
        bridge = nil
        link = .idle
        if forget { wanted = nil }
        if had { DispatchQueue.global().async { Self.ejectDisc() } }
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
                            DispatchQueue.global().async { Self.ejectDisc() }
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

}
