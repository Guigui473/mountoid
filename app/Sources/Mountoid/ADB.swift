// Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
import Foundation

/// Optional: when the phone has "USB debugging" enabled and this Mac is
/// authorised, `adb` can switch it to "File transfer" by itself — the
/// closest thing to a phone that mounts like a USB stick with zero taps.
enum ADB {
    static var path: String? {
        let home = Paths.home.path
        let candidates = [
            "/opt/homebrew/bin/adb",
            "/usr/local/bin/adb",
            "\(home)/Library/Android/sdk/platform-tools/adb",
        ]
        return candidates.first { FileManager.default.isExecutableFile(atPath: $0) }
    }

    /// Switches every authorised phone not listed in `skip` to MTP.
    /// Calls back with the serials that were asked to switch.
    static func switchToFileTransfer(skip: Set<String>, completion: @escaping ([String]) -> Void) {
        guard let adb = path else {
            completion([])
            return
        }
        runCommand(adb, ["devices"]) { _, output in
            let serials = output.split(separator: "\n").compactMap { line -> String? in
                let parts = line.split(separator: "\t")
                guard parts.count == 2, parts[1] == "device" else { return nil }
                return String(parts[0])
            }.filter { !skip.contains($0) }

            for serial in serials {
                // Android 9+: setFunctions; older releases: setFunction.
                runCommand(adb, ["-s", serial, "shell", "svc", "usb", "setFunctions", "mtp"]) { status, out in
                    let text = out.lowercased()
                    if status != 0 || text.contains("unknown") || text.contains("error") {
                        runCommand(adb, ["-s", serial, "shell", "svc", "usb", "setFunction", "mtp", "true"])
                    }
                }
            }
            completion(serials)
        }
    }
}
