import Foundation

/// Engine settings, without a rebuild. Defaults below, then the Performance settings, then the
/// KEY=VALUE lines typed in Settings > Performance > Engine settings (before the switches
/// replaced that field; still read, so nobody's lines stopped working), then the switches and
/// the size dropdowns (`knobSections`), then Documents/henge-env.txt (the same format; {Documents}
/// in a value is that folder), which overrides them all.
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

    /// One engine knob as a switch: the variable's name, what to set when it is on and when it is
    /// off, and the engine's own default (shown before anything is chosen). The names are the
    /// engine's table (core/machine.c, hv_knob_names), so a switch here is exactly what
    /// `knob NAME VALUE` in HV_INPUT_FILE would say. Every switch is written on every apply, so
    /// what the screen shows is what the engine was given -- no switch depending on an engine
    /// default that a build may have changed.
    struct Knob: Identifiable {
        let name: String
        let title: String
        let detail: String
        let on: String
        let off: String
        let defaultOn: Bool
        var id: String { name }
        var key: String { "henge.knob." + name }
    }

    struct KnobSection: Identifiable {
        let title: String
        let knobs: [Knob]
        var choices: [Choice] = []
        var id: String { title }
    }

    /// One engine knob as a size or other choice rather than a switch: the variable's name, the
    /// values it can take and the engine's own default (shown before anything is chosen). The
    /// names are the engine's variables, and every choice is written on every apply, so what the
    /// screen shows is what the engine was given.
    struct Choice: Identifiable {
        struct Option: Identifiable, Hashable {
            let label: String
            let value: String
            var id: String { value }
        }
        let name: String
        let title: String
        let detail: String
        let defaultValue: String
        let options: [Option]
        var id: String { name }
        var key: String { "henge.choice." + name }
    }

    /// The knobs the Performance screen does not own (refresh rate, superblocks, grouped
    /// accesses, idle spin, disk flush are there; HV_K1-K3 are experiment hooks for the tests;
    /// HV_JIT_SEGMENTS takes a count, not an on/off).
    static let knobSections: [KnobSection] = [
        KnobSection(title: "Translation", knobs: [
            Knob(name: "HV_TLBT", title: "Table-major TLB",
                 detail: "Each TLB table's entries sit together, so a lookup's cache line holds neighbouring pages instead of one page's four tables. Changing it stops the world and empties every TLB.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_MOVIMM", title: "Build constants in registers",
                 detail: "Not loaded from the literal pool: bigger code, and no gain.",
                 on: "1", off: "0", defaultOn: false),
            Knob(name: "HV_HOIST_CHECK", title: "Hoist the page-end check",
                 detail: "The page-end check is made once at the block's start instead of after every access.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_NO_RAS", title: "Returns through the branch cache only",
                 detail: "Every return looks itself up instead of hinting with the return-address stack.",
                 on: "1", off: "0", defaultOn: false),
        ]),
        KnobSection(title: "Memory and TLB", knobs: [
            Knob(name: "HV_WC", title: "Remember page-table walks",
                 detail: "On, a TLB miss asks a per-CPU cache of the walks it already did; off, every miss walks the guest's tables again. It answers only once the Mac has drawn its first frame.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_WALK_LOG", title: "Log walks for remote TLB flushes",
                 detail: "On, a remote flush skips the walks another CPU had already redone.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_SYNC_WAIT", title: "Wait for TLBI acknowledgements",
                 detail: "Off, the flushing CPU carries on while the others catch up.",
                 on: "1", off: "0", defaultOn: false),
            Knob(name: "HV_RANGE_DROP", title: "Drop remote entries as a range",
                 detail: "One pass for a range of up to 256 pages instead of a call a page.",
                 on: "256", off: "0", defaultOn: true),
            Knob(name: "HV_TLB_FLUSH_ALL", title: "Clear the whole TLB on a flush",
                 detail: "Clears every TLB entry on a flush rather than only the entries known to have been filled. Simpler, and slower.",
                 on: "1", off: "0", defaultOn: false),
            Knob(name: "HV_IJC_PAGES", title: "Keep branch-cache entries other pages use",
                 detail: "A code change drops only the written page's targets, not every CPU's cache.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_SWITCH_FLUSH", title: "Skip the flush after a process switch",
                 detail: "On here, off in the engine: the TLBI VMALLE1 xnu sends right after a process switch is left out, which keeps a process's TLB entries (and its cached walks) across the switch. Worth ~3% on a process-spawn loop; the engine keeps it off because a checked skip on the phone once found a kept user entry out of date.",
                 on: "1", off: "0", defaultOn: true),
        ]),
        KnobSection(title: "Code cache", knobs: [
            // hv-revive-ab's own knob: the branch's engine has it, so the branch's screen has to,
            // or the switch that replaced the text field would be the one setting it cannot make.
            Knob(name: "HV_REVIVE", title: "Put back a block whose instructions did not change",
                 detail: "A block dropped by a write is reused when its guest bytes still match, instead of being translated again.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_EVICT_OWN", title: "Skip chains that die with their segment",
                 detail: "An eviction leaves the chains whose site is in the segment it is dropping; the drain frees them.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_SMC_FINE", title: "Keep code on a page whose data changed",
                 detail: "A page is dropped only when the write landed on instructions, or after 2048 such writes.",
                 on: "2048", off: "0", defaultOn: true),
            Knob(name: "HV_JIT_CAP", title: "Cap the code cache at 512 MB",
                 detail: "Off, it uses as much of the JIT region as there is.",
                 on: "512", off: "0", defaultOn: false),
        ]),
        KnobSection(title: "Translation cache", knobs: [], choices: [
            Choice(name: "HV_TRANS_CACHE_SPILL_MB", title: "Spill size",
                   detail: "Plans the persistent translation cache drops are kept in a spill file beside it, so they can be placed again later instead of decoded a second time. The file is mapped from disk, not held in memory.",
                   defaultValue: "2048",
                   options: [
                       Choice.Option(label: "Off", value: "0"),
                       Choice.Option(label: "256 MB", value: "256"),
                       Choice.Option(label: "512 MB", value: "512"),
                       Choice.Option(label: "1 GB", value: "1024"),
                       Choice.Option(label: "2 GB", value: "2048"),
                   ]),
        ]),
        KnobSection(title: "Surfaces", knobs: [
            Knob(name: "HV_PVG_SURFACE_POOL", title: "Reuse a window's surface",
                 detail: "Stage Manager makes a surface for every window snapshot it draws, and each one maps the window's scattered pages again on the worker that also draws the screen. On, a surface the Mac lets go is kept and handed back to the next snapshot of the same window at the same size; a take waits for the GPU to finish with the buffer first. Off, every snapshot maps its pages again.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_PVG_PRESENT_ASYNC", title: "Build a new surface off the frame path",
                 detail: "The first frame of a snapshot does not stop to map the window's pages; it is built on another queue and the swap applies a frame later. Planar surfaces (video) still build on the frame path. Off by default: on, a surface the Mac unmapped while it was being built was inserted under its mapping id anyway, and the next surface with that id drew over the dead surface's pages, which kept macOS 14 bootlooping and sent macOS 27 to Recovery. An unmap now cancels the build.",
                 on: "1", off: "0", defaultOn: false),
        ], choices: [
            Choice(name: "HV_PVG_PAGE_CHECK_MS", title: "Check a surface's pages",
                   detail: "How often the Mac's page table behind a mapped surface or buffer is compared with the pages this host mapped. Every use is what it did before; less often costs fewer walks per frame, and lets a mapping the Mac has since moved be used until the next check. Every 50 ms by default.",
                   defaultValue: "50",
                   options: [
                       Choice.Option(label: "Every use", value: "0"),
                       Choice.Option(label: "Every 4 ms", value: "4"),
                       Choice.Option(label: "Every 16 ms", value: "16"),
                       Choice.Option(label: "Every 50 ms", value: "50"),
                   ]),
        ]),
        KnobSection(title: "Power", knobs: [
            Knob(name: "HV_EFFICIENCY", title: "Slow the CPUs down when the Mac is idle",
                 detail: "Off by default. On, the CPU threads take the background class after a few seconds without input while the guest is lightly loaded, which runs cooler but starts the next work slower. Related tuning stays in the file: HV_EFFICIENCY_HOLD_MS and _UP/_DOWN.",
                 on: "background", off: "off", defaultOn: false),
        ]),
        KnobSection(title: "Host and measuring", knobs: [
            Knob(name: "HV_DNS_PROXY", title: "Answer DNS through the host",
                 detail: "The guest's resolver asks the host's, which knows what the NAT answered.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_PREDSTAT", title: "Send every memory access through the helper",
                 detail: "Instrumentation only: it makes the guest far slower.",
                 on: "1", off: "0", defaultOn: false),
        ]),
    ]

    static var knobs: [Knob] { knobSections.flatMap(\.knobs) }
    static var choices: [Choice] { knobSections.flatMap(\.choices) }

    /// What a switch shows: the choice made, or the engine's default before one is made.
    static func knobState(_ knob: Knob) -> Bool {
        UserDefaults.standard.object(forKey: knob.key) as? Bool ?? knob.defaultOn
    }

    /// Records a switch and applies it at once, as the Performance toggles do: `apply` unsets and
    /// sets the environment for the running app, and the next Mac start reads it again.
    static func setKnob(_ knob: Knob, on: Bool) {
        UserDefaults.standard.set(on, forKey: knob.key)
        apply()
    }

    /// Back to "nothing chosen": every switch and size shows the engine's default again.
    static func resetKnobs() {
        for knob in knobs { UserDefaults.standard.removeObject(forKey: knob.key) }
        for choice in choices { UserDefaults.standard.removeObject(forKey: choice.key) }
        apply()
    }

    /// What a size shows: the choice made, or the engine's default before one is made.
    static func choiceState(_ choice: Choice) -> String {
        UserDefaults.standard.string(forKey: choice.key) ?? choice.defaultValue
    }

    /// Records a size and applies it at once, as the switches do.
    static func setChoice(_ choice: Choice, value: String) {
        UserDefaults.standard.set(value, forKey: choice.key)
        apply()
    }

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
        // Translated code kept between boots (docs/trans-cache.md): each start replays what the last
        // one translated instead of decoding it again, and the engine writes it out while the Mac
        // runs, so a killed app keeps it too. It was opt-in offline and never on inside the app, so
        // this is what turns it on. henge-env.txt still wins last: an empty HV_TRANS_CACHE= turns it off.
        env["HV_TRANS_CACHE"] = docs.appendingPathComponent("tmp.cache").path
        let extra = lines(d.string(forKey: extraKey) ?? "", docs: docs)
        for (k, v) in extra { env[k] = v }
        for k in extraApplied where extra[k] == nil { unsetenv(k) } /* before the loop below sets what stays */
        extraApplied = Set(extra.keys)
        // The switches and the sizes last but for the file: they are what the screen shows, so a
        // line left in the old text field (or typed before this screen had switches) must not
        // quietly win over them.
        for choice in choices { env[choice.name] = choiceState(choice) }
        for knob in knobs { env[knob.name] = knobState(knob) ? knob.on : knob.off }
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
