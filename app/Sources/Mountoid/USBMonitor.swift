// Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
import Foundation
import IOKit

/// Watches USB devices being plugged in and out (IOKit notifications).
///
/// The `key` of a device is "<bus>-<address>", computed the way libusb does
/// on macOS (bus = locationID >> 24, address = "USB Address"), so it matches
/// the BUS:DEV reported by `mountoid-fs list`.
final class USBMonitor {
    struct Device: Hashable {
        let entryID: UInt64
        let key: String
        let vendorID: Int
        let productID: Int
        let name: String
        let serial: String
        /// One physical device: Xiaomi uses the same vendor/product id for
        /// all its phones and tablets, the serial number tells them apart.
        var identity: String { "\(vendorID):\(productID):\(serial)" }
    }

    var onAttach: ((Device) -> Void)?
    var onDetach: ((Device) -> Void)?
    private(set) var devices: [UInt64: Device] = [:]

    private var port: IONotificationPortRef?
    private var addedIterator: io_iterator_t = 0
    private var removedIterator: io_iterator_t = 0

    func start() {
        guard port == nil, let port = IONotificationPortCreate(kIOMainPortDefault) else { return }
        self.port = port
        let source = IONotificationPortGetRunLoopSource(port).takeUnretainedValue()
        CFRunLoopAddSource(CFRunLoopGetMain(), source, .defaultMode)
        let context = Unmanaged.passUnretained(self).toOpaque()

        IOServiceAddMatchingNotification(
            port, kIOFirstMatchNotification, IOServiceMatching("IOUSBHostDevice"),
            { context, iterator in
                guard let context else { return }
                Unmanaged<USBMonitor>.fromOpaque(context).takeUnretainedValue().added(iterator)
            },
            context, &addedIterator)
        added(addedIterator)        // existing devices + arm the notification

        IOServiceAddMatchingNotification(
            port, kIOTerminatedNotification, IOServiceMatching("IOUSBHostDevice"),
            { context, iterator in
                guard let context else { return }
                Unmanaged<USBMonitor>.fromOpaque(context).takeUnretainedValue().removed(iterator)
            },
            context, &removedIterator)
        removed(removedIterator)
    }

    func isPresent(key: String) -> Bool {
        devices.values.contains { $0.key == key }
    }

    // MARK: - Private

    private func added(_ iterator: io_iterator_t) {
        while case let service = IOIteratorNext(iterator), service != 0 {
            defer { IOObjectRelease(service) }
            guard let device = describe(service) else { continue }
            devices[device.entryID] = device
            onAttach?(device)
        }
    }

    private func removed(_ iterator: io_iterator_t) {
        while case let service = IOIteratorNext(iterator), service != 0 {
            defer { IOObjectRelease(service) }
            var entryID: UInt64 = 0
            IORegistryEntryGetRegistryEntryID(service, &entryID)
            if let device = devices.removeValue(forKey: entryID) {
                onDetach?(device)
            }
        }
    }

    private func property<T>(_ service: io_service_t, _ key: String) -> T? {
        IORegistryEntryCreateCFProperty(service, key as CFString, kCFAllocatorDefault, 0)?
            .takeRetainedValue() as? T
    }

    private func describe(_ service: io_service_t) -> Device? {
        var entryID: UInt64 = 0
        IORegistryEntryGetRegistryEntryID(service, &entryID)
        let vendor = (property(service, "idVendor") as NSNumber?)?.intValue ?? 0
        let product = (property(service, "idProduct") as NSNumber?)?.intValue ?? 0
        let deviceClass = (property(service, "bDeviceClass") as NSNumber?)?.intValue ?? 0
        // Hubs and Apple's own devices are never phones.
        if deviceClass == 9 || vendor == 0x05AC {
            return nil
        }
        let location = (property(service, "locationID") as NSNumber?)?.uint32Value ?? 0
        let address = (property(service, "USB Address") as NSNumber?)?.intValue ?? 0
        let name = (property(service, "USB Product Name") as String?)
            ?? (property(service, "kUSBProductString") as String?) ?? "USB"
        let serial = (property(service, "USB Serial Number") as String?)
            ?? (property(service, "kUSBSerialNumberString") as String?) ?? ""
        return Device(entryID: entryID, key: "\(location >> 24)-\(address)",
                      vendorID: vendor, productID: product, name: name, serial: serial)
    }
}

/// USB vendor IDs of Android phone makers, used only to show a hint when a
/// phone is plugged in "charging only" mode.
let androidVendorIDs: Set<Int> = [
    0x18D1, // Google
    0x04E8, // Samsung
    0x2717, // Xiaomi
    0x12D1, // Huawei
    0x339B, // Honor
    0x2A70, // OnePlus
    0x22D9, // OPPO / realme
    0x2D95, // vivo
    0x22B8, // Motorola
    0x17EF, // Lenovo
    0x0FCE, // Sony
    0x1004, // LG
    0x0BB4, // HTC
    0x0B05, // ASUS
    0x19D2, // ZTE
    0x2AE5, // Fairphone
    0x2E04, // HMD / Nokia
    0x2A45, // Meizu
    0x1BBB, // TCL / Alcatel
    0x04DD, // Sharp
    0x0482, // Kyocera
    0x1949, // Amazon
    0x0E8D, // MediaTek reference devices
    0x05C6, // Qualcomm reference devices
    0x1782, // Unisoc / Spreadtrum
]
