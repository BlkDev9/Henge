import Foundation

/// Engine settings, without a rebuild. Defaults below, then the Performance settings, then the
/// KEY=VALUE lines typed in Settings > Performance > Engine settings, then Documents/henge-env.txt
/// (the same format; {Documents} in a value is that folder), which overrides them all.
/// Applied at launch and again before each Mac starts, so changes need no relaunch.
enum EngineTuning {
    static let refreshKey = "henge.perf.hz"
    static let superblocksKey = "henge.perf.superblocks"
    static let wfiSpinKey = "henge.perf.wfiSpin"
    static let fastFlushKey = "henge.perf.fastFlush"
    /// Settings > Performance > Engine settings: KEY=VALUE lines typed on the device, for the
    /// variables henge-env.txt would hold.  The file, when present, is read afterwards and wins.
    static let extraKey = "henge.engine.settings"
    /// What the extra settings set last time: a line deleted in Settings is unset for the next Mac,
    /// not left in the environment for the rest of the app's life.
    private static var extraApplied: Set<String> = []
    static let groupsKey = "henge.perf.groups"

    static let defaults: [String: String] = [
        // 60, not 120: every frame macOS draws is emulated and replayed, so 120 Hz
        // halves the CPU left for apps for animation few will notice.
        "HV_HZ": "60",         // the refresh rate macOS is told its display has
        "HV_WFI_SPIN": "0",    // microseconds an idle CPU watches for work before sleeping
        "HV_FLUSH": "2",       // disk flush: F_BARRIERFSYNC, ordered but without a full fsync
        // An iPad measured 11% more frames with grouped accesses (one TLB check for several on one register, issue #164).
        "HV_GROUPS": "1",
        "HV_STATS": "10",      // seconds between engine stats lines in the log; 0 = off
        "HV_STATS_HASH": "0",  // 1 also walks the full translated-block table on the guest CPU thread
        "HV_SCROLL_TRACE": "0", // 1 records displayed frame gaps and kernel scan time during hardware scrolling
    ]

    static func apply() {
        var env = defaults
        let d = UserDefaults.standard
        if [30, 120].contains(d.integer(forKey: refreshKey)) { env["HV_HZ"] = String(d.integer(forKey: refreshKey)) }
        // Superblocks default ON (ship posture): only an explicit stored off turns it off.
        if d.object(forKey: superblocksKey) == nil || d.bool(forKey: superblocksKey) { env["HV_SUPERBLOCKS"] = "1" } else { unsetenv("HV_SUPERBLOCKS") }
        if d.object(forKey: groupsKey) as? Bool == false { env["HV_GROUPS"] = "0" }
        if d.bool(forKey: wfiSpinKey) { env["HV_WFI_SPIN"] = "50" }
        if d.object(forKey: fastFlushKey) as? Bool == false { env["HV_FLUSH"] = "0" }
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        // GPU command trace: on while Documents/trace-on exists (it is checked every frame, so it can be toggled live).
        env["HV_PVG_TRACE_FILE"] = docs.appendingPathComponent("trace-on").path
        let extra = lines(d.string(forKey: extraKey) ?? "", docs: docs)
        for (k, v) in extra { env[k] = v }
        for k in extraApplied where extra[k] == nil { unsetenv(k) } /* before the loop below sets what stays */
        extraApplied = Set(extra.keys)
        let url = docs.appendingPathComponent("henge-env.txt")
        if let text = try? String(contentsOf: url, encoding: .utf8) {
            // The file is the last word: it is what a build machine copies in.  {Documents} stands
            // for this folder, whose absolute path changes when Henge is reinstalled.
            for (k, v) in lines(text, docs: docs) { env[k] = v }
        }
        for (k, v) in env.sorted(by: { $0.key < $1.key }) {
            setenv(k, v, 1)
            HengeLog.log("tuning", "\(k)=\(v)")
        }
    }

    /// "KEY=VALUE" lines, # comments, {Documents} for this app's Documents folder.
    private static func lines(_ text: String, docs: URL) -> [String: String] {
        var out: [String: String] = [:]
        for raw in text.split(whereSeparator: \.isNewline) {
            let line = raw.split(separator: "#", maxSplits: 1, omittingEmptySubsequences: false).first.map(String.init)?
                .trimmingCharacters(in: .whitespaces) ?? ""
            guard let eq = line.firstIndex(of: "="), eq != line.startIndex else { continue }
            out[String(line[..<eq]).trimmingCharacters(in: .whitespaces)] = String(line[line.index(after: eq)...])
                .trimmingCharacters(in: .whitespaces).replacingOccurrences(of: "{Documents}", with: docs.path)
        }
        return out
    }
}
