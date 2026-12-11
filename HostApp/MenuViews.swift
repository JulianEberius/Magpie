// The menu bar app's interface: a popover under the status item and a small
// settings window. State and actions are in AppModel (MenuApp.swift).

import AppKit
import Combine
import SwiftUI

// MARK: - Popover

/// What the status item shows. Without the driver, activating it is the only
/// thing on offer.
struct PopoverView: View {
    @ObservedObject var model: AppModel
    let openSettings: () -> Void

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            if model.driverLoaded {
                DriveList(model: model)
            } else {
                DriverSetup(model: model)
            }
            Divider()
            HStack {
                if model.driverLoaded {
                    Button("Settings…", action: openSettings)
                }
                Spacer()
                Button("Quit") { NSApplication.shared.terminate(nil) }
            }
            .buttonStyle(.borderless)
            .padding(.horizontal, 14)
            .padding(.vertical, 9)
        }
        .frame(width: 320)
    }
}

private struct DriverSetup: View {
    @ObservedObject var model: AppModel

    var body: some View {
        VStack(spacing: 10) {
            Image("MenuIcon")
                .renderingMode(.template)
                .resizable()
                .frame(width: 44, height: 44)
                .foregroundStyle(.secondary)
            Text("Magpie needs its driver")
                .font(.headline)
            Text("The driver is the virtual CD drive that a drive on your network shows up as on this Mac.")
                .font(.callout)
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.center)
                .fixedSize(horizontal: false, vertical: true)
            Button("Activate Driver") { model.activateDriver() }
                .buttonStyle(.borderedProminent)
                .controlSize(.large)
                .padding(.top, 2)
            if let note = model.driverNote {
                Text(note)
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .multilineTextAlignment(.center)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        .padding(18)
        .frame(maxWidth: .infinity)
    }
}

private struct DriveList: View {
    @ObservedObject var model: AppModel

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            Text("CD drives on the network")
                .font(.subheadline.weight(.semibold))
                .foregroundStyle(.secondary)
                .padding(.horizontal, 14)
                .padding(.top, 12)
                .padding(.bottom, 4)
            if model.drives.isEmpty {
                VStack(alignment: .leading, spacing: 4) {
                    Text(model.browserProblem.map { "The search failed: \($0)" } ?? "None found yet")
                    Text("Start magpied on the computer that has the CD drive.")
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                }
                .padding(.horizontal, 14)
                .padding(.vertical, 10)
            }
            ForEach(model.drives, id: \.self) { name in
                DriveRow(model: model, name: name)
            }
            Spacer().frame(height: 8)
        }
    }
}

/// One drive: a switch that connects and disconnects it, and while it is
/// connected a line for the disc with the eject button.
private struct DriveRow: View {
    @ObservedObject var model: AppModel
    let name: String

    private var chosen: Bool { model.wanted == name }

    private var status: String {
        guard chosen else { return "Not connected" }
        switch model.link {
        case .connected(_, let drive): return drive
        case .connecting: return "Connecting…"
        case .failed(_, let reason): return "Reconnecting. \(reason)"
        case .idle: return model.isOnNetwork(name) ? "Connecting…" : "Not on the network, waiting for it"
        }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            Toggle(isOn: Binding(get: { chosen },
                                 set: { on in if on { model.connect(to: name) } else { model.disconnect() } })) {
                VStack(alignment: .leading, spacing: 1) {
                    Text(name)
                    Text(status)
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                        .lineLimit(2)
                }
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            .toggleStyle(.switch)
            .controlSize(.small)

            if chosen, model.link.isConnected {
                HStack(spacing: 6) {
                    Image(systemName: model.hasDisc ? "opticaldisc.fill" : "opticaldisc")
                        .foregroundStyle(.secondary)
                    Text(model.hasDisc ? "Disc in the drive" : "No disc")
                        .font(.callout)
                    Spacer()
                    Button {
                        model.eject()
                    } label: {
                        Label("Eject", systemImage: "eject.fill")
                    }
                    .controlSize(.small)
                    .disabled(!model.hasDisc)
                    .help("Eject the disc and open the drive's tray")
                }
                .padding(.vertical, 5)
                .padding(.horizontal, 8)
                .background(.quaternary.opacity(0.5), in: RoundedRectangle(cornerRadius: 6))
            }
        }
        .padding(.horizontal, 14)
        .padding(.vertical, 6)
    }
}

// MARK: - Settings

struct SettingsView: View {
    @ObservedObject var model: AppModel
    @State private var confirmingDeactivation = false

    var body: some View {
        Form {
            Section("Driver") {
                LabeledContent("Status") {
                    Text(model.driverLoaded ? "Active" : "Not active")
                }
                if let note = model.driverNote {
                    Text(note)
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                }
                if model.driverLoaded {
                    Button("Deactivate Driver…") { confirmingDeactivation = true }
                } else {
                    Button("Activate Driver") { model.activateDriver() }
                }
            }
            Section("General") {
                Toggle("Open Magpie at login",
                       isOn: Binding(get: { model.startsAtLogin }, set: { model.setStartsAtLogin($0) }))
            }
        }
        .formStyle(.grouped)
        .frame(width: 380)
        .fixedSize(horizontal: false, vertical: true)
        .confirmationDialog("Deactivate the Magpie driver?", isPresented: $confirmingDeactivation) {
            Button("Deactivate", role: .destructive) { model.deactivateDriver() }
        } message: {
            Text("The virtual CD drive disappears from this Mac, and a connected drive is disconnected. You can activate it again at any time.")
        }
    }
}

// MARK: - Status item and windows

@MainActor
final class MenuAppDelegate: NSObject, NSApplicationDelegate, NSWindowDelegate {
    private let model = AppModel()
    private let statusItem = NSStatusBar.system.statusItem(withLength: NSStatusItem.squareLength)
    private let popover = NSPopover()
    private var settingsWindow: NSWindow?
    private var watching: AnyCancellable?

    func applicationDidFinishLaunching(_ notification: Notification) {
        model.start()

        popover.behavior = .transient
        let hosting = NSHostingController(
            rootView: PopoverView(model: model) { [weak self] in self?.openSettings() })
        // The popover follows the view's size, also while it is open.
        hosting.sizingOptions = [.preferredContentSize]
        popover.contentViewController = hosting
        statusItem.button?.target = self
        statusItem.button?.action = #selector(togglePopover)

        // A magpie's head next to a disc; the disc is solid while connected.
        // Drawn by Scripts/menu-icon.py.
        watching = model.$link
            .map(\.isConnected)
            .removeDuplicates()
            .sink { [weak self] connected in
                let image = NSImage(named: connected ? "MenuIconConnected" : "MenuIcon")
                image?.isTemplate = true
                image?.accessibilityDescription = "Magpie"
                self?.statusItem.button?.image = image
            }
    }

    func applicationWillTerminate(_ notification: Notification) {
        model.shutDown()   // so the driver sees the bridge leave
    }

    @objc private func togglePopover() {
        if popover.isShown {
            popover.performClose(nil)
        } else if let button = statusItem.button {
            model.refresh()
            // Give the popover its final size before it opens. Otherwise it
            // is placed for another size and resized afterwards, which
            // leaves a gap between it and the menu bar.
            if let view = popover.contentViewController?.view {
                view.layoutSubtreeIfNeeded()
                popover.contentSize = view.fittingSize
            }
            popover.show(relativeTo: button.bounds, of: button, preferredEdge: .minY)
            popover.contentViewController?.view.window?.makeKey()
        }
    }

    private func openSettings() {
        popover.performClose(nil)
        if settingsWindow == nil {
            let window = NSWindow(contentViewController: NSHostingController(rootView: SettingsView(model: model)))
            window.title = "Magpie Settings"
            window.styleMask = [.titled, .closable]
            window.isReleasedWhenClosed = false
            window.delegate = self
            window.center()
            settingsWindow = window
        }
        NSApplication.shared.activate(ignoringOtherApps: true)
        settingsWindow?.makeKeyAndOrderFront(nil)
    }
}
