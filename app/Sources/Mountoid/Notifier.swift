// Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
import AppKit
import UserNotifications

/// User notifications. A notification may carry a file path that is
/// revealed in Finder when the notification is clicked.
final class Notifier: NSObject, UNUserNotificationCenterDelegate {
    static let shared = Notifier()

    private var available: Bool { Bundle.main.bundleIdentifier != nil }

    func setup() {
        guard available else { return }
        let center = UNUserNotificationCenter.current()
        center.delegate = self
        center.requestAuthorization(options: [.alert, .sound]) { _, _ in }
    }

    static func post(_ title: String, _ body: String, id: String? = nil, reveal: String? = nil) {
        shared.send(title, body, id: id, reveal: reveal)
    }

    func send(_ title: String, _ body: String, id: String? = nil, reveal: String? = nil) {
        guard available else {
            NSLog("Mountoid: %@ — %@", title, body)
            return
        }
        let content = UNMutableNotificationContent()
        content.title = title
        content.body = body
        if let reveal {
            content.userInfo = ["reveal": reveal]
        }
        let request = UNNotificationRequest(identifier: id ?? UUID().uuidString,
                                            content: content, trigger: nil)
        UNUserNotificationCenter.current().add(request) { _ in }
    }

    func userNotificationCenter(_ center: UNUserNotificationCenter,
                                willPresent notification: UNNotification,
                                withCompletionHandler completionHandler:
                                @escaping (UNNotificationPresentationOptions) -> Void) {
        completionHandler([.banner, .list])
    }

    func userNotificationCenter(_ center: UNUserNotificationCenter,
                                didReceive response: UNNotificationResponse,
                                withCompletionHandler completionHandler: @escaping () -> Void) {
        if let path = response.notification.request.content.userInfo["reveal"] as? String {
            DispatchQueue.main.async {
                let url = URL(fileURLWithPath: path)
                if FileManager.default.fileExists(atPath: path) {
                    NSWorkspace.shared.activateFileViewerSelecting([url])
                }
            }
        }
        completionHandler()
    }
}
