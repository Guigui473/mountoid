// Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
import AppKit
import ServiceManagement

final class AppDelegate: NSObject, NSApplicationDelegate, NSMenuDelegate {
    /// No icon in the menu bar (a USB stick has none): this menu appears
    /// when Mountoid is opened again (double-click in Applications).
    private let menu = NSMenu()
    private let manager = DeviceManager()
    /// Set by scripts/build-app.sh (PROJECT_URL) into Info.plist.
    private var projectURL: URL {
        let configured = Bundle.main.infoDictionary?["DDProjectURL"] as? String ?? ""
        return URL(string: configured.hasPrefix("http") ? configured
                                                        : "https://github.com/search?q=mountoid&type=repositories")!
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        Notifier.shared.setup()

        menu.delegate = self
        menu.autoenablesItems = false

        if !Settings.firstLaunchDone {
            Settings.firstLaunchDone = true
            if SMAppService.mainApp.status != .enabled {
                try? SMAppService.mainApp.register()
            }
            Notifier.post("Mountoid",
                          L("Branchez un téléphone Android : il s'ouvrira dans le Finder comme une clé USB. Réglages : double-clic sur Mountoid dans Applications.",
                            "Plug in an Android phone: it opens in Finder like a USB stick. Settings: double-click Mountoid in Applications."))
        }
        if !Paths.macFUSEInstalled {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { self.showMacFUSEAlert() }
        }
        // Helpers left by a previous instance (crash, update) still hold the
        // phone and its volume: ask them to unmount, then start.
        runCommand("/usr/bin/pkill", ["-TERM", "-x", "mountoid-fs"]) { [weak self] status, _ in
            let delay: TimeInterval = status == 0 ? 3 : 0
            DispatchQueue.main.asyncAfter(deadline: .now() + delay) { self?.manager.start() }
        }
    }

    func applicationShouldTerminate(_ sender: NSApplication) -> NSApplication.TerminateReply {
        if manager.sessions.isEmpty {
            return .terminateNow
        }
        manager.ejectAll {
            NSApp.reply(toApplicationShouldTerminate: true)
        }
        return .terminateLater
    }

    // MARK: - Menu (Mountoid opened again)

    func applicationShouldHandleReopen(_ sender: NSApplication, hasVisibleWindows flag: Bool) -> Bool {
        showMenu()
        return false
    }

    private func showMenu() {
        NSApp.activate(ignoringOtherApps: true)
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            self.menu.popUp(positioning: nil, at: NSEvent.mouseLocation, in: nil)
        }
    }

    func menuNeedsUpdate(_ menu: NSMenu) {
        menu.removeAllItems()

        let sessions = manager.sortedSessions
        if sessions.isEmpty {
            let empty = NSMenuItem(title: L("Aucun téléphone connecté", "No phone connected"),
                                   action: nil, keyEquivalent: "")
            empty.isEnabled = false
            menu.addItem(empty)
            let tip = NSMenuItem(title: L("Branchez-le et choisissez « Transfert de fichiers »",
                                          "Plug it in and choose “File transfer”"),
                                 action: nil, keyEquivalent: "")
            tip.isEnabled = false
            menu.addItem(tip)
        }
        for session in sessions {
            let header = NSMenuItem(title: session.name, action: nil, keyEquivalent: "")
            header.image = NSImage(systemSymbolName: "smartphone", accessibilityDescription: nil)
            header.isEnabled = false
            menu.addItem(header)
            let status = NSMenuItem(title: "   " + session.statusText, action: nil, keyEquivalent: "")
            status.isEnabled = false
            menu.addItem(status)
            if session.state == .mounted {
                menu.addItem(ActionItem(L("   Ouvrir dans le Finder", "   Open in Finder")) {
                    session.openInFinder()
                })
                menu.addItem(ActionItem(L("   Actualiser", "   Refresh")) {
                    session.refresh()
                })
            }
            if session.state != .ended && session.state != .draining && session.state != .ejecting {
                menu.addItem(ActionItem(L("   Éjecter", "   Eject")) {
                    session.eject()
                })
            }
            menu.addItem(.separator())
        }
        if manager.canRetry {
            menu.addItem(ActionItem(L("Réessayer de monter le téléphone", "Try mounting the phone again")) { [weak self] in
                self?.manager.retry()
            })
            menu.addItem(.separator())
        }

        let settings = NSMenu()
        settings.autoenablesItems = false
        settings.addItem(toggle(L("Ouvrir le Finder au branchement", "Open Finder when plugged in"),
                                Settings.openFinderOnMount) { Settings.openFinderOnMount.toggle() })
        let adbTitle = ADB.path == nil
            ? L("Basculer en Transfert de fichiers via adb (adb absent)",
                "Switch to File transfer with adb (adb not found)")
            : L("Basculer automatiquement en Transfert de fichiers (adb)",
                "Switch to File transfer automatically (adb)")
        settings.addItem(toggle(adbTitle, Settings.adbAutoSwitch) { Settings.adbAutoSwitch.toggle() })
        settings.addItem(toggle(L("Libérer le téléphone de Transfert d'images", "Release the phone from Image Capture"),
                                Settings.releaseFromImageCapture) { Settings.releaseFromImageCapture.toggle() })
        settings.addItem(toggle(L("Afficher les conseils", "Show tips"), Settings.showHints) {
            Settings.showHints.toggle()
        })
        settings.addItem(toggle(L("Ouvrir Mountoid à l'ouverture de session", "Open Mountoid at login"),
                                SMAppService.mainApp.status == .enabled) { [weak self] in
            self?.toggleLoginItem()
        })
        settings.addItem(.separator())
        let backendHeader = NSMenuItem(title: L("Moteur macFUSE :", "macFUSE backend:"), action: nil, keyEquivalent: "")
        backendHeader.isEnabled = false
        settings.addItem(backendHeader)
        for backend in FuseBackend.allCases {
            settings.addItem(toggle("   " + backend.title, Settings.backend == backend) {
                Settings.backend = backend
            })
        }
        let settingsItem = NSMenuItem(title: L("Réglages", "Settings"), action: nil, keyEquivalent: "")
        settingsItem.submenu = settings
        menu.addItem(settingsItem)

        menu.addItem(ActionItem(L("Fichiers non envoyés…", "Unsent files…")) {
            try? FileManager.default.createDirectory(at: Paths.unsent, withIntermediateDirectories: true)
            NSWorkspace.shared.open(Paths.unsent)
        })
        menu.addItem(ActionItem(L("Journal…", "Log…")) {
            try? FileManager.default.createDirectory(at: Paths.logs, withIntermediateDirectories: true)
            NSWorkspace.shared.open(Paths.logs)
        })
        menu.addItem(ActionItem(L("Aide…", "Help…")) { [weak self] in
            guard let self else { return }
            NSWorkspace.shared.open(self.projectURL)
        })
        if !Paths.macFUSEInstalled {
            menu.addItem(ActionItem(L("Installer macFUSE…", "Install macFUSE…")) { [weak self] in
                self?.showMacFUSEAlert()
            })
        }
        menu.addItem(.separator())
        let version = Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String ?? "dev"
        let about = NSMenuItem(title: "Mountoid \(version) — GPL-3.0", action: nil, keyEquivalent: "")
        about.isEnabled = false
        menu.addItem(about)
        menu.addItem(ActionItem(L("Quitter Mountoid", "Quit Mountoid"), key: "q") {
            NSApp.terminate(nil)
        })
    }

    private func toggle(_ title: String, _ on: Bool, _ action: @escaping () -> Void) -> NSMenuItem {
        let item = ActionItem(title, handler: action)
        item.state = on ? .on : .off
        return item
    }

    private func toggleLoginItem() {
        do {
            if SMAppService.mainApp.status == .enabled {
                try SMAppService.mainApp.unregister()
            } else {
                try SMAppService.mainApp.register()
            }
        } catch {
            let alert = NSAlert()
            alert.messageText = L("Impossible de modifier l'ouverture automatique",
                                  "Could not change the login item")
            alert.informativeText = error.localizedDescription + "\n\n" +
                L("Placez Mountoid dans le dossier Applications puis réessayez, ou ajoutez-le dans Réglages Système → Général → Ouverture.",
                  "Move Mountoid to the Applications folder and try again, or add it in System Settings → General → Login Items.")
            NSApp.activate(ignoringOtherApps: true)
            alert.runModal()
        }
    }

    private func showMacFUSEAlert() {
        let alert = NSAlert()
        alert.messageText = L("macFUSE est nécessaire", "macFUSE is required")
        alert.informativeText = L(
            """
            Mountoid utilise macFUSE (gratuit) pour afficher le téléphone dans le Finder comme un disque.

            1. Installez macFUSE (ou « brew install --cask macfuse »).
            2. Réglages Système → Général → Ouverture et extensions → Extensions du système de fichiers : activez macFUSE.
            3. Rebranchez le téléphone.
            """,
            """
            Mountoid uses macFUSE (free) to show the phone in Finder as a disk.

            1. Install macFUSE (or “brew install --cask macfuse”).
            2. System Settings → General → Login Items & Extensions → File System Extensions: enable macFUSE.
            3. Plug the phone in again.
            """)
        alert.addButton(withTitle: L("Télécharger macFUSE", "Download macFUSE"))
        alert.addButton(withTitle: L("Plus tard", "Later"))
        NSApp.activate(ignoringOtherApps: true)
        if alert.runModal() == .alertFirstButtonReturn {
            NSWorkspace.shared.open(URL(string: "https://macfuse.github.io")!)
        }
    }
}
