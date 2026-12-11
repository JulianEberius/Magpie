// The host app. Started normally it is the menu bar app (MenuApp.swift). With
// an argument it does one thing from the command line, for scripts and tests:
//
//   Magpie.app/Contents/MacOS/Magpie activate | deactivate | bridge HOST[:PORT]

import AppKit
import SystemExtensions

let driverID = "at.wherethingsare.magpie.driver"

final class Activator: NSObject, OSSystemExtensionRequestDelegate {
    func request(_ request: OSSystemExtensionRequest,
                 actionForReplacingExtension existing: OSSystemExtensionProperties,
                 withExtension ext: OSSystemExtensionProperties) -> OSSystemExtensionRequest.ReplacementAction {
        print("Replacing \(existing.bundleShortVersion) (\(existing.bundleVersion)) with \(ext.bundleShortVersion) (\(ext.bundleVersion))")
        return .replace
    }

    func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        print("Needs approval: System Settings → General → Login Items & Extensions → Driver Extensions")
    }

    func request(_ request: OSSystemExtensionRequest,
                 didFinishWithResult result: OSSystemExtensionRequest.Result) {
        print("Finished: \(result == .completed ? "completed" : "will complete after reboot")")
        exit(0)
    }

    func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        let ns = error as NSError
        print("Failed: \(ns.domain) \(ns.code): \(ns.localizedDescription)")
        exit(1)
    }
}

setvbuf(stdout, nil, _IONBF, 0)  // print immediately, also when piped

let arguments = Array(CommandLine.arguments.dropFirst())
let activator = Activator()
var bridge: Bridge?

var menuDelegate: MenuAppDelegate?
let app = NSApplication.shared
app.setActivationPolicy(.accessory)

if arguments.isEmpty {
    let delegate = MenuAppDelegate()
    menuDelegate = delegate
    app.delegate = delegate
    // The menu owns the bridge; end it cleanly on kill as well.
    signal(SIGTERM, SIG_IGN)
    let source = DispatchSource.makeSignalSource(signal: SIGTERM, queue: .main)
    source.setEventHandler { NSApplication.shared.terminate(nil) }
    source.resume()
    _ = Unmanaged.passRetained(source)
} else if arguments.first == "bridge" {
    guard arguments.count == 2 else {
        print("usage: Magpie bridge HOST[:PORT]")
        exit(2)
    }
    let parts = arguments[1].split(separator: ":", maxSplits: 1)
    let port = parts.count == 2 ? UInt16(parts[1]) ?? 9180 : 9180
    do {
        let running = try Bridge(host: String(parts[0]), port: port) { reason in
            print("Bridge ended: \(reason)")
            exit(1)
        }
        bridge = running
        print("Bridging the driver to \(running.daemonName): \(running.driveDescription)")
    } catch {
        print("Failed: \(error)")
        exit(1)
    }
    // End cleanly on Ctrl-C or kill, so the driver sees the bridge leave.
    signal(SIGINT, SIG_IGN)
    signal(SIGTERM, SIG_IGN)
    for number in [SIGINT, SIGTERM] {
        let source = DispatchSource.makeSignalSource(signal: number, queue: .main)
        source.setEventHandler {
            bridge?.stop()
            print("Bridge stopped")
            exit(0)
        }
        source.resume()
        withExtendedLifetime(source) { _ = Unmanaged.passRetained(source) }
    }
} else if arguments == ["activate"] || arguments == ["deactivate"] {
    let deactivate = arguments.contains("deactivate")
    let request = deactivate
        ? OSSystemExtensionRequest.deactivationRequest(forExtensionWithIdentifier: driverID, queue: .main)
        : OSSystemExtensionRequest.activationRequest(forExtensionWithIdentifier: driverID, queue: .main)
    request.delegate = activator
    print("\(deactivate ? "Deactivating" : "Activating") \(driverID)…")
    OSSystemExtensionManager.shared.submitRequest(request)
} else {
    print("usage: Magpie [activate | deactivate | bridge HOST[:PORT]]")
    exit(2)
}

app.run()
