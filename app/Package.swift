// swift-tools-version:5.9
// Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
import PackageDescription

let package = Package(
    name: "Mountoid",
    platforms: [.macOS(.v13)],
    targets: [
        .executableTarget(
            name: "Mountoid",
            path: "Sources/Mountoid",
            linkerSettings: [
                .linkedFramework("AppKit"),
                .linkedFramework("IOKit"),
                .linkedFramework("ServiceManagement"),
                .linkedFramework("UserNotifications"),
            ]
        ),
    ]
)
