// Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
import AppKit
import Foundation

/// One phone = one `mountoid-fs mount` process. The helper reports its
/// progress as JSON lines on stdout; its stderr goes to a log file.
final class MountSession {
    enum State {
        case starting, locked, mounting, mounted, ejecting, draining, ended
    }

    let id = UUID()
    let key: String
    let bus: Int
    let dev: Int
    let vendorID: Int
    let productID: Int
    let minimalOptions: Bool
    let backend: String

    /// USB location of the phone; changes if the phone is reset while
    /// connecting (macOS gives it a new address).
    private(set) var currentKey: String
    /// USB serial number (IOKit), "" if unknown.
    let usbSerial: String
    /// Same device whatever its USB address.
    var identity: String { "\(vendorID):\(productID):\(usbSerial)" }

    private(set) var name: String
    private(set) var serial = ""
    private(set) var state: State = .starting
    private(set) var mountpoint: String?
    private(set) var mountedAt: Date?
    private(set) var uploadName: String?
    private(set) var uploadDone: Int64 = 0
    private(set) var uploadTotal: Int64 = 0
    private(set) var queuedFiles = 0
    private(set) var failedUploads = 0
    private(set) var lastError: String?
    private(set) var deviceGone = false
    private(set) var exitStatus: Int32 = 0
    private(set) var userEjected = false
    /// The volume was unmounted (from Finder or the menu): the helper is
    /// only closing the phone now.
    private(set) var volumeUnmounted = false
    private(set) var unplugged = false
    private(set) var mountFailed = false
    private(set) var listingName: String?
    private(set) var listingDone: Int64 = 0
    private(set) var listingTotal: Int64 = 0

    var onChange: (() -> Void)?
    var onExit: ((MountSession) -> Void)?

    private var process: Process?
    private var stdoutPipe: Pipe?
    private var buffer = Data()
    private var log: FileHandle?

    init(key: String, bus: Int, dev: Int, vendorID: Int, productID: Int, usbSerial: String,
         name: String, minimalOptions: Bool) {
        self.key = key
        self.usbSerial = usbSerial
        self.currentKey = key
        self.bus = bus
        self.dev = dev
        self.vendorID = vendorID
        self.productID = productID
        self.name = name
        self.minimalOptions = minimalOptions
        self.backend = Settings.effectiveBackend
    }

    var isBusy: Bool {
        uploadName != nil || queuedFiles > 0 || state == .draining || listingName != nil
    }

    var statusText: String {
        switch state {
        case .starting: return L("Connexion…", "Connecting…")
        case .locked: return L("Déverrouillez le téléphone", "Unlock the phone")
        case .mounting: return L("Montage…", "Mounting…")
        case .ejecting: return L("Éjection…", "Ejecting…")
        case .draining:
            return L("Finalisation des envois (\(max(queuedFiles, 1)))… ne débranchez pas",
                     "Finishing uploads (\(max(queuedFiles, 1)))… do not unplug")
        case .ended: return L("Terminé", "Done")
        case .mounted:
            if let listingName, uploadName == nil {
                return L("Lecture de « \(listingName) » : \(listingDone) / \(listingTotal) fichiers",
                         "Reading “\(listingName)”: \(listingDone) / \(listingTotal) files")
            }
            if let uploadName {
                let pct = uploadTotal > 0 ? Int(Double(uploadDone) * 100 / Double(uploadTotal)) : 0
                var text = L("Envoi de « \(uploadName) » — \(pct) %",
                             "Sending “\(uploadName)” — \(pct)%")
                if queuedFiles > 0 {
                    text += L(" (+\(queuedFiles) en attente)", " (+\(queuedFiles) queued)")
                }
                return text
            }
            return L("Prêt", "Ready")
        }
    }

    // MARK: - Lifecycle

    func start() {
        guard let helper = Paths.helper else {
            lastError = L("mountoid-fs introuvable dans l'application", "mountoid-fs missing from the app")
            finish(status: 127)
            return
        }
        var args = ["mount", "--device", "\(bus):\(dev)",
                    "--fuse-backend", backend,
                    "--unsent", Paths.unsent.path]
        if minimalOptions { args.append("--minimal-opts") }
        if !usbSerial.isEmpty { args += ["--serial", usbSerial] }
        if let icon = Bundle.main.path(forResource: "VolumeIcon", ofType: "icns") {
            args += ["--volicon", icon]
        }
        if !Settings.releaseFromImageCapture { args.append("--no-free-ptp") }

        let stamp = ISO8601DateFormatter().string(from: Date())
        log = Paths.logFile(named: "helper.log")
        log?.write(Data("\n=== \(stamp) mountoid-fs \(args.joined(separator: " "))\n".utf8))

        let process = Process()
        process.executableURL = helper
        process.arguments = args
        let pipe = Pipe()
        process.standardOutput = pipe
        process.standardError = log ?? FileHandle.nullDevice
        pipe.fileHandleForReading.readabilityHandler = { [weak self] handle in
            let data = handle.availableData
            if data.isEmpty {
                handle.readabilityHandler = nil
                return
            }
            DispatchQueue.main.async { self?.consume(data) }
        }
        process.terminationHandler = { [weak self] proc in
            let signaled = proc.terminationReason == .uncaughtSignal
            DispatchQueue.main.async { self?.terminated(proc.terminationStatus, signaled: signaled) }
        }
        do {
            try process.run()
        } catch {
            lastError = error.localizedDescription
            finish(status: 126)
            return
        }
        self.process = process
        self.stdoutPipe = pipe
    }

    /// Unmount from the menu: the helper then finishes pending uploads.
    func eject() {
        userEjected = true
        guard let mountpoint, mountedAt != nil, state == .mounted || state == .mounting else {
            // Nothing mounted yet (phone still locked…): just stop the helper.
            process?.terminate()
            return
        }
        state = .ejecting
        onChange?()
        runCommand("/usr/sbin/diskutil", ["unmount", mountpoint]) { [weak self] status, _ in
            guard status != 0 else { return }
            runCommand("/sbin/umount", [mountpoint]) { status, _ in
                guard let self, status != 0 else { return }
                if self.state == .ejecting {
                    self.state = .mounted
                    self.userEjected = false
                    self.onChange?()
                    Notifier.post(
                        L("Impossible d'éjecter \(self.name)", "Could not eject \(self.name)"),
                        L("Un fichier du téléphone est encore ouvert dans une application.",
                          "A file from the phone is still open in an application."))
                }
            }
        }
    }

    /// The USB device disappeared.
    func deviceUnplugged(reason: String) {
        unplugged = true
        guard let process, process.isRunning else { return }
        Paths.appLog("\(reason): stopping the helper (SIGTERM)")
        process.terminate()   // SIGTERM: libfuse unmounts, pending files are rescued
        let mp = mountpoint
        DispatchQueue.main.asyncAfter(deadline: .now() + 3) {
            // Never statfs() a dead FUSE volume on the main thread: just force.
            if let mp, process.isRunning {
                Paths.appLog("helper still running after 3 s: diskutil unmount force")
                runCommand("/usr/sbin/diskutil", ["unmount", "force", mp])
            }
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 20) {
            if process.isRunning {
                Paths.appLog("helper still running after 20 s: SIGKILL")
                kill(process.processIdentifier, SIGKILL)
            }
        }
    }

    /// Ask the helper to relist every folder (SIGUSR1).
    func refresh() {
        if let process, process.isRunning {
            kill(process.processIdentifier, SIGUSR1)
        }
    }

    func openInFinder() {
        guard let mountpoint else { return }
        NSWorkspace.shared.open(URL(fileURLWithPath: mountpoint))
    }

    // MARK: - Helper output

    private func consume(_ data: Data) {
        buffer.append(data)
        while let newline = buffer.firstIndex(of: 0x0A) {
            let line = buffer.subdata(in: buffer.startIndex..<newline)
            buffer.removeSubrange(buffer.startIndex...newline)
            guard
                let object = try? JSONSerialization.jsonObject(with: line),
                let event = object as? [String: Any],
                let kind = event["event"] as? String
            else { continue }
            handle(kind, event)
        }
    }

    private func handle(_ kind: String, _ e: [String: Any]) {
        func int(_ k: String) -> Int64 { (e[k] as? NSNumber)?.int64Value ?? 0 }
        func str(_ k: String) -> String { e[k] as? String ?? "" }

        switch kind {
        case "device":
            if !str("name").isEmpty { name = str("name") }
            serial = str("serial")
            if int("bus") > 0 || int("dev") > 0 {
                currentKey = "\(int("bus"))-\(int("dev"))"
            }
        case "unmounted":
            volumeUnmounted = true
        case "locked":
            state = .locked
            Notifier.post(L("Déverrouillez \(name)", "Unlock \(name)"),
                          L("Ses fichiers apparaîtront dans le Finder dès que l'écran sera déverrouillé.",
                            "Its files will appear in Finder as soon as the screen is unlocked."),
                          id: "locked-\(key)")
        case "mounting":
            mountpoint = str("mountpoint")
            if state != .ejecting { state = .mounting }
        case "mounted":
            mountedAt = Date()
            if state != .ejecting { state = .mounted }
            whenMounted()
        case "upload_start":
            uploadName = str("name")
            uploadTotal = int("size")
            uploadDone = 0
            queuedFiles = Int(int("queued_files"))
        case "upload_progress":
            uploadDone = int("done")
            uploadTotal = max(uploadTotal, int("total"))
        case "upload_done":
            uploadName = nil
            queuedFiles = Int(int("queued_files"))
        case "upload_failed":
            failedUploads += 1
            uploadName = nil
            // Failed during a copy: the Finder shows its own error and the
            // original is untouched, nothing to add. Only a file that failed
            // after its copy was over (nobody left to tell) gets a message.
            let saved = str("saved_to")
            if int("reported") == 0 {
                Notifier.post(L("« \(str("name")) » n'a pas été envoyé au téléphone",
                                "“\(str("name"))” was not sent to the phone"),
                              saved.isEmpty ? str("error")
                                  : L("Une copie a été gardée sur le Mac (cliquez pour l'afficher).",
                                      "A copy was kept on this Mac (click to show it)."),
                              reveal: saved.isEmpty ? nil : saved)
            }
        case "draining":
            state = .draining
            queuedFiles = Int(int("queued_files"))
        case "listing":
            listingName = str("name")
            listingDone = int("done")
            listingTotal = int("total")
        case "listing_done":
            listingName = nil
        case "mount_failed":
            mountFailed = true
        case "device_gone":
            deviceGone = true
        case "error":
            lastError = str("message")
        case "exit":
            deviceGone = deviceGone || (e["device_gone"] as? Bool ?? false)
        default:
            break
        }
        onChange?()
    }

    /// Wait until the volume really is mounted, then show it in Finder.
    private func whenMounted() {
        guard let mountpoint else { return }
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            for _ in 0..<75 {
                if isMountPoint(mountpoint) { break }
                Thread.sleep(forTimeInterval: 0.2)
            }
            DispatchQueue.main.async {
                guard let self, self.state == .mounted else { return }
                FinderDesktop.showPhonesOnce()
                if Settings.openFinderOnMount {
                    self.openInFinder()
                }
            }
        }
    }

    private func terminated(_ status: Int32, signaled: Bool) {
        Paths.appLog(signaled ? "helper \(currentKey) killed by signal \(status)"
                              : "helper \(currentKey) exited with status \(status)")
        if let pipe = stdoutPipe {
            pipe.fileHandleForReading.readabilityHandler = nil
            let rest = pipe.fileHandleForReading.readDataToEndOfFile()
            if !rest.isEmpty { consume(rest) }
        }
        finish(status: status)
    }

    private func finish(status: Int32) {
        guard state != .ended else { return }
        exitStatus = status
        state = .ended
        uploadName = nil
        try? log?.close()
        log = nil
        onChange?()
        onExit?(self)
    }
}
