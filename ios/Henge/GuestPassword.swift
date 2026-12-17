import Foundation
import Security

/// The Mac's password, for the biometric unlock: stored in this device's Keychain
/// (kSecClassGenericPassword), one item per Mac, and never in UserDefaults — the
/// setting toggle only remembers that the feature is on.
enum GuestPassword {
    private static let service = "dev.henge.guest-password"

    private static func query(for id: UUID) -> [String: Any] {
        [kSecClass as String: kSecClassGenericPassword,
         kSecAttrService as String: service,
         kSecAttrAccount as String: id.uuidString]
    }

    /// Stores the password, replacing whatever was there; an empty string removes it.
    static func save(_ password: String, for id: UUID) {
        SecItemDelete(query(for: id) as CFDictionary)
        guard !password.isEmpty else { return }
        var item = query(for: id)
        item[kSecValueData as String] = Data(password.utf8)
        item[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlock
        SecItemAdd(item as CFDictionary, nil)
    }

    static func load(for id: UUID) -> String? {
        var item = query(for: id)
        item[kSecReturnData as String] = true
        item[kSecMatchLimit as String] = kSecMatchLimitOne
        var data: AnyObject?
        guard SecItemCopyMatching(item as CFDictionary, &data) == errSecSuccess,
              let bytes = data as? Data else { return nil }
        return String(decoding: bytes, as: UTF8.self)
    }
}
