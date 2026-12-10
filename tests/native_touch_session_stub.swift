import Foundation

// NativeTouchSession logs through HengeLog, which needs UIKit and cannot be
// compiled into this macOS test binary. The session's behaviour does not
// depend on the log sink.
enum HengeLog {
    static func log(_ category: String, _ message: String) {}
}
