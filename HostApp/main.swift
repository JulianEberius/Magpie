// Minimal host app: activates or deactivates the Magpie driver extension.
// Usage: Magpie.app/Contents/MacOS/Magpie [activate|deactivate]   (default: activate)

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

let deactivate = CommandLine.arguments.dropFirst().contains("deactivate")
let activator = Activator()
let request = deactivate
    ? OSSystemExtensionRequest.deactivationRequest(forExtensionWithIdentifier: driverID, queue: .main)
    : OSSystemExtensionRequest.activationRequest(forExtensionWithIdentifier: driverID, queue: .main)
request.delegate = activator
print("\(deactivate ? "Deactivating" : "Activating") \(driverID)…")
OSSystemExtensionManager.shared.submitRequest(request)

let app = NSApplication.shared
app.setActivationPolicy(.accessory)
app.run()
