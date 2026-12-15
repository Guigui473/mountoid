// Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
import AppKit
import Foundation

// MARK: - Localisation (French or English, following the system language)

let isFrench = (Locale.preferredLanguages.first ?? "en").hasPrefix("fr")

func L(_ fr: String, _ en: String) -> String { isFrench ? fr : en }

// MARK: - Paths

enum Paths {
    static let home = FileManager.default.homeDirectoryForCurrentUser
    static let appSupport = home.appendingPathComponent("Library/Application Support/Mountoid")
    static let unsent = appSupport.appendingPathComponent("Unsent")
    static let logs = home.appendingPathComponent("Library/Logs/Mountoid")

    /// The mountoid-fs helper shipped in Contents/MacOS (or next to the
    /// executable during development).
    static var helper: URL? {
        if let url = Bundle.main.url(forAuxiliaryExecutable: "mountoid-fs") {
            return url
        }
        let sibling = URL(fileURLWithPath: CommandLine.arguments[0])
            .deletingLastPathComponent()
            .appendingPathComponent("mountoid-fs")
        return FileManager.default.isExecutableFile(atPath: sibling.path) ? sibling : nil
    }

    static var macFUSEInstalled: Bool {
        FileManager.default.fileExists(atPath: "/Library/Filesystems/macfuse.fs")
    }

    private static let clock: DateFormatter = {
        let f = DateFormatter()
        f.dateFormat = "HH:mm:ss.SSS"
        f.locale = Locale(identifier: "en_US_POSIX")
        return f
    }()

    /// A line from the app itself in helper.log, with the same time format
    /// as the helper's lines, so its decisions can be followed there.
    static func appLog(_ text: String) {
        guard let h = logFile(named: "helper.log") else { return }
        h.write(Data("\(clock.string(from: Date())) [app] \(text)\n".utf8))
        try? h.close()
    }

    /// Opened in append mode: several helpers may log at the same time.
    static func logFile(named name: String) -> FileHandle? {
        try? FileManager.default.createDirectory(at: logs, withIntermediateDirectories: true)
        let path = logs.appendingPathComponent(name).path
        let fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0o644)
        guard fd >= 0 else { return nil }
        return FileHandle(fileDescriptor: fd, closeOnDealloc: true)
    }
}

// MARK: - Desktop icon

/// A plugged-in phone should sit on the desktop like a USB key. macOS
/// classes macFUSE volumes as "connected servers", which Finder hides from
/// the desktop by default: ask Finder once, through its own scripting
/// interface (applies at once, no Finder restart), to show them. macOS asks
/// the user the first time ("Mountoid wants to control Finder").
enum FinderDesktop {
    static func showPhonesOnce() {
        guard !Settings.finderDesktopConfigured else { return }
        Settings.finderDesktopConfigured = true
        let script = """
            tell application "Finder"
                set desktop shows connected servers of Finder preferences to true
                set desktop shows external hard disks of Finder preferences to true
            end tell
            """
        runCommand("/bin/sh", ["-c", "/usr/bin/osascript -e '\(script)' 2>&1"]) { status, output in
            Paths.appLog(status == 0
                ? "Finder: phones shown on the desktop"
                : "Finder: could not show phones on the desktop (\(output.trimmingCharacters(in: .whitespacesAndNewlines)))")
        }
    }
}

// MARK: - Image Capture

/// macOS' Image Capture daemon (ptpcamerad) grabs every phone as soon as it
/// appears and starts reading its photo list: a phone with thousands of
/// photos then stays busy, and deaf to everyone, for a long time. Stop it
/// right when the phone is plugged in, before it gets that far (the helper
/// keeps it away afterwards while it connects).
enum ImageCapture {
    static func keepAwayBriefly() {
        for i in 0..<20 {
            DispatchQueue.main.asyncAfter(deadline: .now() + Double(i) * 0.15) {
                runCommand("/usr/bin/pkill", ["-KILL", "-x", "ptpcamerad"])
            }
        }
    }
}

// MARK: - macFUSE

enum MacFUSE {
    static let app = "/Library/Filesystems/macfuse.fs/Contents/Resources/macfuse.app"
    static let lsregister = "/System/Library/Frameworks/CoreServices.framework/Frameworks/"
        + "LaunchServices.framework/Support/lsregister"

    /// macFUSE before 5.6: after repeated FSKit mounts macOS may no longer
    /// find its file system extension ("mount(8) returned 69") until
    /// macfuse.app is registered with LaunchServices again (macFUSE wiki,
    /// Troubleshooting). Only when pluginkit does not list it: re-registering
    /// an extension that is still registered makes FSKit refuse every mount
    /// until the Mac restarts. Runs as the user, never with sudo.
    static func registerExtensions(then done: @escaping () -> Void) {
        guard FileManager.default.fileExists(atPath: app) else { return done() }
        runCommand("/usr/bin/pluginkit", ["-m", "-p", "com.apple.fskit.fsmodule"]) { _, output in
            if output.contains("io.macfuse.app.fsmodule.macfuse") {
                Paths.appLog("macFUSE extension registered: not registering it again")
                return done()
            }
            Paths.appLog("macFUSE extension missing: lsregister -f macfuse.app")
            runCommand(lsregister, ["-f", app]) { _, _ in done() }
        }
    }
}

// MARK: - Settings

enum FuseBackend: String, CaseIterable {
    case automatic, fskit, kernel

    var title: String {
        switch self {
        case .automatic: return L("Automatique", "Automatic")
        case .fskit: return L("FSKit (sans extension noyau)", "FSKit (no kernel extension)")
        case .kernel: return L("Extension noyau macFUSE", "macFUSE kernel extension")
        }
    }
}

enum Settings {
    private static let defaults = UserDefaults.standard

    private static func bool(_ key: String, _ fallback: Bool) -> Bool {
        defaults.object(forKey: key) as? Bool ?? fallback
    }

    static var openFinderOnMount: Bool {
        get { bool("openFinderOnMount", true) }
        set { defaults.set(newValue, forKey: "openFinderOnMount") }
    }

    static var adbAutoSwitch: Bool {
        get { bool("adbAutoSwitch", true) }
        set { defaults.set(newValue, forKey: "adbAutoSwitch") }
    }

    static var releaseFromImageCapture: Bool {
        get { bool("releaseFromImageCapture", true) }
        set { defaults.set(newValue, forKey: "releaseFromImageCapture") }
    }

    static var showHints: Bool {
        get { bool("showHints", true) }
        set { defaults.set(newValue, forKey: "showHints") }
    }

    /// Finder was asked once to show phones on the desktop.
    static var finderDesktopConfigured: Bool {
        get { bool("finderDesktopConfigured", false) }
        set { defaults.set(newValue, forKey: "finderDesktopConfigured") }
    }

    static var firstLaunchDone: Bool {
        get { bool("firstLaunchDone", false) }
        set { defaults.set(newValue, forKey: "firstLaunchDone") }
    }

    static var backend: FuseBackend {
        get { FuseBackend(rawValue: defaults.string(forKey: "backend") ?? "") ?? .automatic }
        set { defaults.set(newValue.rawValue, forKey: "backend") }
    }

    /// FSKit volumes need no kernel extension (macOS 15.4+).
    static var effectiveBackend: String {
        switch backend {
        case .fskit: return "fskit"
        case .kernel: return "kernel"
        case .automatic:
            let fskit = ProcessInfo.processInfo.isOperatingSystemAtLeast(
                OperatingSystemVersion(majorVersion: 15, minorVersion: 4, patchVersion: 0))
            return fskit ? "fskit" : "kernel"
        }
    }
}

// MARK: - Running commands

/// Runs a command in the background; the completion runs on the main
/// queue with the exit status and standard output.
func runCommand(_ path: String, _ args: [String],
                completion: ((Int32, String) -> Void)? = nil) {
    DispatchQueue.global(qos: .userInitiated).async {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: path)
        process.arguments = args
        let out = Pipe()
        process.standardOutput = out
        process.standardError = FileHandle.nullDevice
        var status: Int32 = -1
        var text = ""
        do {
            try process.run()
            let data = out.fileHandleForReading.readDataToEndOfFile()
            process.waitUntilExit()
            status = process.terminationStatus
            text = String(decoding: data, as: UTF8.self)
        } catch {
            text = error.localizedDescription
        }
        if let completion {
            DispatchQueue.main.async { completion(status, text) }
        }
    }
}

/// True when `path` is the root of a mounted file system.
func isMountPoint(_ path: String) -> Bool {
    var info = statfs()
    guard statfs(path, &info) == 0 else { return false }
    let mountedOn = withUnsafePointer(to: info.f_mntonname) {
        $0.withMemoryRebound(to: CChar.self, capacity: Int(MAXPATHLEN)) { String(cString: $0) }
    }
    let resolved = (path as NSString).resolvingSymlinksInPath
    return mountedOn == path || mountedOn == resolved
}

func formatBytes(_ value: Int64) -> String {
    ByteCountFormatter.string(fromByteCount: value, countStyle: .file)
}

// MARK: - Menu item with a closure

final class ActionItem: NSMenuItem {
    private let handler: () -> Void

    init(_ title: String, key: String = "", handler: @escaping () -> Void) {
        self.handler = handler
        super.init(title: title, action: #selector(ActionItem.fire), keyEquivalent: key)
        self.target = self
    }

    @available(*, unavailable)
    required init(coder: NSCoder) {
        fatalError("init(coder:) is not supported")
    }

    @objc private func fire() {
        handler()
    }
}
