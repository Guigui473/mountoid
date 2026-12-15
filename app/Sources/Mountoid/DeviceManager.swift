// Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
import Foundation

/// Decides when to mount: every USB change triggers `mountoid-fs list`,
/// and every MTP device that is not mounted yet gets a MountSession.
///
/// Rules learnt the hard way on macOS:
/// - only one connection attempt per phone model at a time: a phone can
///   drop off the bus while connecting and come back with a new address,
///   and must not be grabbed by a second helper;
/// - USB addresses are reused: a disconnection reported for the address a
///   session uses may be the end of an earlier connection of the phone;
/// - retries are keyed by vendor:product id, not by USB address, and are
///   spaced out (3 s, 10 s), then stop until the user asks again.
final class DeviceManager {
    private(set) var sessions: [UUID: MountSession] = [:]
    var onChange: (() -> Void)?

    private let usb = USBMonitor()
    /// Phone models ("vid:pid") the user ejected: not remounted until really
    /// unplugged. Not keyed by USB address: a phone that drops off the bus
    /// comes back at another address.
    private var ejectedModels = Set<String>()
    /// Failed attempts per phone model ("vid:pid").
    private var failures: [String: (count: Int, last: Date)] = [:]
    private let retryDelays: [TimeInterval] = [0, 3, 10]
    private var listing = false
    private var listAgain = false
    private var adbCooldown: [String: Date] = [:]
    private var macFUSERepaired = false
    private var hinted = Set<UInt64>()

    func start() {
        usb.onAttach = { [weak self] device in self?.attached(device) }
        usb.onDetach = { [weak self] device in self?.detached(device) }
        usb.start()
        reconcile()
    }

    var sortedSessions: [MountSession] {
        sessions.values.sorted { $0.name.localizedStandardCompare($1.name) == .orderedAscending }
    }

    /// Something the user may want to try again from the menu.
    var canRetry: Bool {
        !ejectedModels.isEmpty || failures.values.contains { $0.count >= retryDelays.count }
    }

    func retry() {
        ejectedModels.removeAll()
        failures.removeAll()
        reconcile()
    }

    func ejectAll(then done: @escaping () -> Void) {
        let active = Array(sessions.values)
        if active.isEmpty {
            done()
            return
        }
        active.forEach { $0.eject() }
        pollUntilEmpty(deadline: Date().addingTimeInterval(120), then: done)
    }

    private func pollUntilEmpty(deadline: Date, then done: @escaping () -> Void) {
        if sessions.isEmpty || Date() > deadline {
            done()
            return
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) { [weak self] in
            guard let self else { return done() }
            self.pollUntilEmpty(deadline: deadline, then: done)
        }
    }

    private func session(atKey key: String) -> MountSession? {
        sessions.values.first { $0.currentKey == key && $0.state != .ended }
    }

    // MARK: - USB events

    private func attached(_ device: USBMonitor.Device) {
        if androidVendorIDs.contains(device.vendorID) {
            Paths.appLog("USB: \(device.name) connected at \(device.key) (#\(device.entryID))")
            if Settings.releaseFromImageCapture {
                ImageCapture.keepAwayBriefly()
            }
        }
        // Phones expose their MTP interface a moment after enumeration.
        schedule(after: 0.8)
        schedule(after: 3.0)
        if androidVendorIDs.contains(device.vendorID) {
            DispatchQueue.main.asyncAfter(deadline: .now() + 4.5) { [weak self] in
                self?.checkChargingOnly(device)
            }
        }
    }

    private func detached(_ device: USBMonitor.Device) {
        hinted.remove(device.entryID)
        let what = "USB: \(device.name) at \(device.key) (#\(device.entryID)) disconnected"
        if let s = session(atKey: device.key) {
            if s.userEjected || s.volumeUnmounted || s.state == .ejecting || s.state == .draining {
                // Being ejected: the helper is closing the phone; it sees
                // by itself if the phone goes away during the last uploads.
                Paths.appLog("\(what) while ejecting: left to the helper")
            } else if s.state == .starting || s.state == .locked {
                // While connecting or waiting for the unlock, a disappearing
                // device is usually a USB reset: the helper follows the
                // phone by itself, and gives up if it is really gone.
                Paths.appLog("\(what) while connecting: left to the helper")
            } else if let back = usb.devices.values.first(where: {
                $0.key == device.key && $0.vendorID == device.vendorID && $0.productID == device.productID
            }) {
                // macOS can report the end of an earlier connection late,
                // once the phone is back at the same address. If the helper
                // really lost the phone, its next request fails and it
                // stops by itself.
                Paths.appLog("\(what), but the phone is there again (#\(back.entryID)): ignored")
            } else {
                s.deviceUnplugged(reason: what)
            }
        } else if androidVendorIDs.contains(device.vendorID) {
            Paths.appLog(what)
        }
        forgetIfUnplugged(device.identity, after: 6)
        onChange?()
    }

    /// If no device of that model is back after `delay`, it was really
    /// unplugged: forget its failures and its "ejected" state.
    private func forgetIfUnplugged(_ identity: String, after delay: TimeInterval) {
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            guard let self else { return }
            let back = self.usb.devices.values.contains { $0.identity == identity }
            if !back {
                self.failures[identity] = nil
                self.ejectedModels.remove(identity)
                self.onChange?()
            }
        }
    }

    private func schedule(after delay: TimeInterval) {
        DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
            self?.reconcile()
        }
    }

    // MARK: - Mounting

    private struct RawDevice {
        let bus: Int
        let dev: Int
        let vendorID: Int
        let productID: Int
        let vendor: String
        let product: String
        var usbSerial = ""
        var name = ""
        var key: String { "\(bus)-\(dev)" }
        var identity: String { "\(vendorID):\(productID):\(usbSerial)" }
    }

    func reconcile() {
        guard let helper = Paths.helper else { return }
        if listing {
            listAgain = true
            return
        }
        listing = true
        runCommand(helper.path, ["list"]) { [weak self] _, output in
            guard let self else { return }
            self.listing = false
            for var device in Self.parseList(output) {
                // Serial number and real name from IOKit: libmtp's tables
                // call every Xiaomi device "Mi-2s".
                if let usbDev = self.usb.devices.values.first(where: {
                    $0.key == device.key && $0.vendorID == device.vendorID && $0.productID == device.productID
                }) {
                    device.usbSerial = usbDev.serial
                    device.name = usbDev.name
                }
                guard self.shouldStart(device) else { continue }
                let name = !device.name.isEmpty ? device.name
                    : device.product.isEmpty ? (device.vendor.isEmpty ? "Android" : device.vendor)
                    : device.product
                self.startSession(device, name: name, minimal: false)
            }
            if self.listAgain {
                self.listAgain = false
                self.reconcile()
            }
        }
    }

    private func shouldStart(_ device: RawDevice) -> Bool {
        if session(atKey: device.key) != nil || ejectedModels.contains(device.identity) {
            return false
        }
        // One helper per device: while one is connecting, waiting for the
        // unlock or mounting, it follows the device to its new address.
        if sessions.values.contains(where: {
            $0.identity == device.identity && [MountSession.State.starting, .locked, .mounting].contains($0.state)
        }) {
            return false
        }
        if let f = failures[device.identity] {
            if f.count >= retryDelays.count { return false }
            if Date().timeIntervalSince(f.last) < retryDelays[f.count] { return false }
        }
        return true
    }

    private static func parseList(_ output: String) -> [RawDevice] {
        output.split(separator: "\n").compactMap { line in
            guard
                let data = line.data(using: .utf8),
                let event = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
                event["event"] as? String == "device",
                let bus = (event["bus"] as? NSNumber)?.intValue,
                let dev = (event["dev"] as? NSNumber)?.intValue
            else { return nil }
            return RawDevice(bus: bus, dev: dev,
                             vendorID: (event["vendor_id"] as? NSNumber)?.intValue ?? 0,
                             productID: (event["product_id"] as? NSNumber)?.intValue ?? 0,
                             vendor: event["vendor"] as? String ?? "",
                             product: event["product"] as? String ?? "")
        }
    }

    private func startSession(_ device: RawDevice, name: String, minimal: Bool) {
        let session = MountSession(key: device.key, bus: device.bus, dev: device.dev,
                                   vendorID: device.vendorID, productID: device.productID,
                                   usbSerial: device.usbSerial, name: name, minimalOptions: minimal)
        session.onChange = { [weak self, weak session] in
            guard let self else { return }
            if let session, session.state == .mounted {
                self.failures[session.identity] = nil
            }
            self.onChange?()
        }
        session.onExit = { [weak self] s in self?.sessionEnded(s) }
        sessions[session.id] = session
        session.start()
        onChange?()
    }

    private func sessionEnded(_ s: MountSession) {
        sessions[s.id] = nil

        // Like a USB stick: no message at eject or unplug (the Finder
        // already reported any copy that failed).
        if s.unplugged || s.deviceGone {
        } else if s.mountedAt != nil {
            // Unmounted (from our menu or from Finder): stay unmounted
            // until the phone is unplugged.
            failures[s.identity] = nil
            ejectedModels.insert(s.identity)
            forgetIfUnplugged(s.identity, after: 8)
        } else if s.userEjected {
            ejectedModels.insert(s.identity)
            forgetIfUnplugged(s.identity, after: 8)
        } else {
            // Never got mounted.
            var f = failures[s.identity] ?? (count: 0, last: Date())
            f.count += 1
            f.last = Date()
            failures[s.identity] = f
            if f.count >= retryDelays.count {
                reportFailure(s)
            } else {
                let delay = retryDelays[f.count]
                let attempt = f.count
                let retry: () -> Void = { [weak self] in
                    DispatchQueue.main.asyncAfter(deadline: .now() + delay) {
                        guard let self else { return }
                        // Second mount refusal: try the bare minimum of FSKit options.
                        if s.mountFailed, attempt >= 2, s.backend == "fskit", !s.minimalOptions {
                            var device = RawDevice(bus: s.bus, dev: s.dev, vendorID: s.vendorID,
                                                   productID: s.productID, vendor: "", product: s.name)
                            device.usbSerial = s.usbSerial
                            if self.shouldStart(device) {
                                self.startSession(device, name: s.name, minimal: true)
                                return
                            }
                        }
                        self.reconcile()
                    }
                }
                if s.mountFailed && !macFUSERepaired {
                    // First mount refusal: repair macFUSE's registration, then retry.
                    macFUSERepaired = true
                    MacFUSE.registerExtensions(then: retry)
                } else {
                    retry()
                }
            }
        }
        onChange?()
    }

    private func reportFailure(_ s: MountSession) {
        if !Paths.macFUSEInstalled {
            Notifier.post(L("macFUSE n'est pas installé", "macFUSE is not installed"),
                          L("Mountoid en a besoin pour afficher le téléphone dans le Finder (https://macfuse.github.io).",
                            "Mountoid needs it to show the phone in Finder (https://macfuse.github.io)."))
            return
        }
        var detail = s.lastError ?? L("Voir le journal : ouvrez Mountoid dans Applications → Journal.",
                                      "See the log: open Mountoid in Applications → Log.")
        if s.mountFailed {
            detail = L("macFUSE a refusé de monter le volume. Vérifiez que macFUSE est activé dans Réglages Système → Général → Ouverture et extensions → Extensions du système de fichiers, puis ouvrez Mountoid dans Applications → Réessayer. Si cela persiste, redémarrez le Mac.",
                       "macFUSE refused to mount the volume. Check that macFUSE is enabled in System Settings → General → Login Items & Extensions → File System Extensions, then open Mountoid in Applications → Try again. If it persists, restart the Mac.")
        } else if s.mountpoint == nil {
            detail += L(" Fermez Transfert d'images, Aperçu, Photos et toute autre app Android/MTP, débranchez puis rebranchez.",
                        " Quit Image Capture, Preview, Photos and any other Android/MTP app, then unplug and plug in again.")
        } else if s.backend == "fskit" {
            detail += L(" Vérifiez que l'extension macFUSE est activée : Réglages Système → Général → Ouverture et extensions → Extensions du système de fichiers.",
                        " Check that the macFUSE extension is enabled: System Settings → General → Login Items & Extensions → File System Extensions.")
        }
        Notifier.post(L("Impossible de monter \(s.name)", "Could not mount \(s.name)"), detail)
    }

    // MARK: - Phone plugged in "charging only"

    private func checkChargingOnly(_ device: USBMonitor.Device) {
        let identity = device.identity
        guard usb.devices[device.entryID] != nil, session(atKey: device.key) == nil,
              !sessions.values.contains(where: { $0.identity == identity }),
              !ejectedModels.contains(identity) else { return }

        let serials = Set(sessions.values.map(\.serial))
        if Settings.adbAutoSwitch, ADB.path != nil {
            let now = Date()
            if let last = adbCooldown[device.serial], now.timeIntervalSince(last) < 20 { return }
            adbCooldown[device.serial] = now
            ADB.switchToFileTransfer(skip: serials) { [weak self] switched in
                if switched.isEmpty { self?.hint(device) }
            }
        } else {
            hint(device)
        }
    }

    private func hint(_ device: USBMonitor.Device) {
        guard Settings.showHints, !hinted.contains(device.entryID),
              usb.devices[device.entryID] != nil, session(atKey: device.key) == nil else { return }
        hinted.insert(device.entryID)
        Notifier.post(
            L("Téléphone branché en mode « Recharge »", "Phone plugged in “Charging only” mode"),
            L("Sur le téléphone, touchez la notification USB et choisissez « Transfert de fichiers ». Pour ne plus le faire : Options pour les développeurs → Configuration USB par défaut → Transfert de fichiers.",
              "On the phone, tap the USB notification and choose “File transfer”. To make it permanent: Developer options → Default USB configuration → File transfer."),
            id: "hint-\(device.entryID)")
    }
}
