// Mountoid — Android phones as regular volumes on macOS.
// Copyright (C) 2026 Mountoid contributors
// SPDX-License-Identifier: GPL-3.0-or-later
import AppKit

let app = NSApplication.shared
let delegate = AppDelegate()
app.delegate = delegate
app.setActivationPolicy(.accessory)   // no Dock icon, no menu bar icon: lives in the Finder
app.run()
