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
        /// The section heading's symbol, as every block heading in the app carries one.
        let symbol: String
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
        KnobSection(title: "Translation", symbol: "curlybraces", knobs: [
            Knob(name: "HV_TLBT", title: "Table-major TLB",
                 detail: "Each TLB table's entries sit together, so a lookup's cache line holds neighbouring pages instead of one page's four tables.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_MOVIMM", title: "Build constants in registers",
                 detail: "Builds constants in registers instead of loading them from the literal pool.",
                 on: "1", off: "0", defaultOn: false),
            Knob(name: "HV_HOIST_CHECK", title: "Hoist the loop's exit check",
                 detail: "A loop's conditional branch back tests the exit request in the hot part, so chaining takes the guest's branch straight to the target block: one taken branch an iteration instead of two.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_NO_RAS", title: "Returns through the branch cache only",
                 detail: "Returns look themselves up in the branch cache instead of using the return-address stack as a hint.",
                 on: "1", off: "0", defaultOn: false),
            Knob(name: "HV_UNIT", title: "Translate a page's block starts together",
                 detail: "A user page's other plausible block starts are translated in one pass, with the page's own branches linked directly between its blocks instead of through the dispatcher.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_AOT", title: "Place a page's cached starts ahead",
                 detail: "When a page is first translated, its other plausible block starts are placed from the translation cache before the Mac asks for them, instead of only being recorded: after the page's first touch, a return or an indirect branch into the same code finds its block already in the cache. Covers what the page-unit pass does not (an unanchored mapping, a trace or a verbose run, a region without a unit array). Needs the translation cache.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_ASYNC", title: "Place a page's starts off the CPU thread",
                 detail: "Runs that page pass (the unit pass, or the cached starts the switch above places) on a worker thread at utility class instead of on the Mac's own CPU thread, so an app launch does not stall the vCPU while a page's other starts are placed. The blocks and words are the same; a pass the worker has not reached yet still translates each block on demand.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_JIT_IMAGE", title: "Keep the placed code across boots",
                 detail: "Saves what the code cache placed at the end of a session -- each block's words at the offsets they were written to -- and puts it back when the Mac's kernel has been found, so a block that was placed last session is in the cache this one without being placed again. Exits that cannot be re-chained this boot stay on their stubs, and a block whose page no longer holds the bytes it was made from is left to its plan. Needs the translation cache.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_OUTLINE", title: "Keep the hot sequences in shared thunks",
                 detail: "A return's lookup, a call's return-table store, an indirect branch's lookup and the dispatcher exit now branch to shared routines at the start of each 1 MB chunk of translated code instead of carrying their own copy of the words: blocks are smaller (more translated code fits in the same code cache and pinned tier) and the extra branch is the price. Off keeps the older, larger inline form.",
                 on: "15", off: "0", defaultOn: true),
        ]),
        KnobSection(title: "Memory and TLB", symbol: "memorychip", knobs: [
            Knob(name: "HV_WC", title: "Remember page-table walks",
                 detail: "A TLB miss asks a per-CPU cache of the page-table walks it already did, instead of walking the guest's tables again.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_WALK_LOG", title: "Let a remote flush skip other pages' walks",
                 detail: "A remote TLB flush whose walk was under way only for another page is let through instead of waiting for that CPU.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_SYNC_WAIT", title: "Sleep while waiting for TLBI acknowledgements",
                 detail: "A CPU waiting for another's TLBI acknowledgement sleeps after a short spin, so the host core it gives up is the waited-on CPU's to take.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_RANGE_DROP", title: "Drop remote entries as a range",
                 detail: "Drops remote TLB entries as one range of up to 256 pages instead of one call per page.",
                 on: "256", off: "0", defaultOn: true),
            Knob(name: "HV_IJC_PAGES", title: "Keep branch-cache entries other pages use",
                 detail: "A code change drops only the written page's branch-cache targets, not every CPU's cache.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_SWITCH_FLUSH", title: "Skip the flush after a process switch",
                 detail: "xnu sends a local TLBI VMALLE1 after nearly every process switch; this leaves it out, so the process's TLB entries, cached walks and branch-cache targets survive the switch. The skip is checked: one flush in 128 is verified against the page tables first, and the flush is done when any entry it kept is out of date. Flushes up to 500 us after the switch are also left out when they are at a kernel PC already seen right after a switch.",
                 on: "3", off: "0", defaultOn: true),
            Knob(name: "HV_TLBI_DEFER", title: "Wait for remote TLBIs at the barrier",
                 detail: "A broadcast TLBI is acknowledged by the other CPUs at the DSB after it, as the architecture specifies, instead of at the TLBI instruction: a run of TLBIs waits once and the round trip overlaps the instructions in between. A DSB with nothing pending is a single inline test.",
                 on: "1", off: "0", defaultOn: true),
        ]),
        KnobSection(title: "Code cache", symbol: "chevron.left.forwardslash.chevron.right", knobs: [
            // hv-revive-ab's own knob: the branch's engine has it, so the branch's screen has to,
            // or the switch that replaced the text field would be the one setting it cannot make.
            Knob(name: "HV_REVIVE", title: "Put back a block whose instructions did not change",
                 detail: "A block dropped by a write is reused while its guest bytes still match, instead of being translated again.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_EVICT_OWN", title: "Skip chains that die with their segment",
                 detail: "Leaves the chains whose site is in the segment being dropped.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_EVICT_INC", title: "Read the eviction's own incoming list",
                 detail: "Each code-cache segment keeps the list of exits other segments chained into it, filled as the chains are made, so taking the segment back reads that list instead of walking every exit slot's tag byte, and answers with the few real incoming exits.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_SMC_FINE", title: "Keep code on a page whose data changed",
                 detail: "Drops a page only when the write landed on instructions, or after 2048 such writes.",
                 on: "2048", off: "0", defaultOn: true),
        ], choices: [
            Choice(name: "HV_PIN_MB", title: "Pinned code tier",
                   detail: "The kernel's high-address text and the dyld shared cache's read-only mapping are placed in a never-evicted part of the code cache, so the ring only holds code that can turn over.",
                   defaultValue: "256",
                   options: [
                       Choice.Option(label: "Off", value: "0"),
                       Choice.Option(label: "128 MB", value: "128"),
                       Choice.Option(label: "256 MB", value: "256"),
                       Choice.Option(label: "512 MB", value: "512"),
                   ]),
        ]),
        KnobSection(title: "Translation cache", symbol: "externaldrive", knobs: [], choices: [
            Choice(name: "HV_TRANS_CACHE_SPILL_MB", title: "Spill size",
                   detail: "Keeps the persistent translation cache's dropped plans in a spill file beside it, mapped from disk, to be placed again later instead of decoded a second time. Its cold budget for plans the recording gate diverts is half the ring, raised to a quarter of the translation arena when that is larger (64 MB at 256 MB, 384 MB at 512 MB with the 1.5 GB arena, capped at 512 MB). The mapped directory also costs memory: about 16 bytes per 640 bytes of ring, so 512 MB is about 32 MB and 2 GB about 128 MB.",
                   defaultValue: "512",
                   options: [
                       Choice.Option(label: "Off", value: "0"),
                       Choice.Option(label: "256 MB", value: "256"),
                       Choice.Option(label: "512 MB", value: "512"),
                       Choice.Option(label: "1 GB", value: "1024"),
                       Choice.Option(label: "2 GB", value: "2048"),
                   ]),
            Choice(name: "HV_TRANS_PROMOTE", title: "Put a spill hit back",
                   detail: "A plan the spill hands back goes into the memory cache as well, so the next lookup for those bytes is one probe instead of a walk of the spill file.",
                   defaultValue: "1",
                   options: [
                       Choice.Option(label: "Off", value: "0"),
                       Choice.Option(label: "On", value: "1"),
                   ]),
        ]),
        KnobSection(title: "Surfaces", symbol: "square.on.square", knobs: [
            Knob(name: "HV_PVG_SURFACE_POOL", title: "Reuse a window's surface",
                 detail: "Keeps a surface the Mac lets go and hands it back to the next snapshot of the same window at the same size, instead of mapping its pages again; a take waits for the GPU to finish with the buffer first.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_PVG_PRESENT_ASYNC", title: "Build a new surface off the frame path",
                 detail: "A snapshot's first frame is built on another queue, so it does not stop to map the window's pages; the swap applies a frame later. Planar surfaces (video) still build on the frame path.",
                 on: "1", off: "0", defaultOn: true),
        ], choices: [
            Choice(name: "HV_PVG_PAGE_CHECK_MS", title: "Check a surface's pages",
                   detail: "How often the Mac's page table behind a mapped surface or buffer is compared with the pages this host mapped: less often costs fewer walks per frame, and lets a mapping the Mac has since moved keep being used until the next check.",
                   defaultValue: "50",
                   options: [
                       Choice.Option(label: "Every use", value: "0"),
                       Choice.Option(label: "Every 4 ms", value: "4"),
                       Choice.Option(label: "Every 16 ms", value: "16"),
                       Choice.Option(label: "Every 50 ms", value: "50"),
                   ]),
        ]),
        KnobSection(title: "Power", symbol: "leaf", knobs: [
            Knob(name: "HV_EFFICIENCY", title: "Slow the CPUs down when the Mac is idle",
                 detail: "Runs the CPU threads at the background class after a few seconds without input while the guest is lightly loaded: cooler, and slower to start the next work. HV_EFFICIENCY_HOLD_MS and _UP/_DOWN tune it.",
                 on: "background", off: "off", defaultOn: false),
        ]),
        KnobSection(title: "Host", symbol: "network", knobs: [
            Knob(name: "HV_DNS_PROXY", title: "Answer DNS through the host",
                 detail: "The guest's resolver asks the host's, which knows what the NAT answered.",
                 on: "1", off: "0", defaultOn: true),
        ], choices: [
            Choice(name: "HV_QOS", title: "The Mac's CPU threads' class",
                   detail: "The scheduling class the Mac's CPU threads run at. User interactive keeps the Mac's CPUs on the performance cores up to their number; any further CPUs run at user initiated, so iOS parks them on efficiency cores instead of time-sharing a performance core with another CPU (a 4th CPU on a 3-performance-core iPad). User initiated runs every Mac CPU at that class; system default uses the default class.",
                   defaultValue: "ui",
                   options: [
                       Choice.Option(label: "User interactive", value: "ui"),
                       Choice.Option(label: "User initiated", value: "init"),
                       Choice.Option(label: "System default", value: "default"),
                   ]),
        ]),
        KnobSection(title: "Video", symbol: "video", knobs: [
            Knob(name: "HV_VTDEC", title: "Present the video decoder device",
                 detail: "Presents the PCI device the guest's VideoToolboxParavirtualization driver binds to, and answers its protocol, so its decoder sessions decode with the host's hardware decoder.",
                 on: "1", off: "0", defaultOn: true),
            Knob(name: "HV_VTDEC_TILES", title: "Decode tiles (still wallpapers' HEIC grids)",
                 detail: "With Present the video decoder device: a still image's tile session decodes with the host's hardware decoder. The decoded tiles stay on the host for now.",
                 on: "1", off: "0", defaultOn: true),
        ]),
        KnobSection(title: "Diagnostics", symbol: "waveform.path.ecg", knobs: [
            // Moved here from Memory and TLB, Code cache, Host and Video: the switches that log, trace,
            // measure or check something rather than tune the engine's normal work. The stats blocks they
            // feed are the first thing to turn on for a slow boot.
            Knob(name: "HV_STATS_HASH", title: "Walk the whole block hash when stats print",
                 detail: "Adds block-hash chain lengths and stale-block counts to each stats block. Slow; for diagnosing the code-cache hash.",
                 on: "1", off: "0", defaultOn: false),
            Knob(name: "HV_SCROLL_TRACE", title: "Record scrolling frame traces",
                 detail: "Logs displayed frame gaps and kernel scan time while the Mac scrolls in hardware.",
                 on: "1", off: "0", defaultOn: false),
            Knob(name: "HV_WC_CHECK", title: "Check page-table walks against the tables",
                 detail: "Every walk the cache answers is also walked for real, and a hit whose cached answer the tables no longer give is logged with its addresses. Slow; for finding a stale walk.",
                 on: "1", off: "0", defaultOn: false),
            Knob(name: "HV_TLB_FLUSH_ALL", title: "Clear the whole TLB on a flush",
                 detail: "Clears every TLB entry on a flush instead of only the entries known to have been filled.",
                 on: "1", off: "0", defaultOn: false),
            Knob(name: "HV_JIT_CAP", title: "Cap the code cache at 512 MB",
                 detail: "Caps the code cache at 512 MB instead of using as much of the JIT region as there is.",
                 on: "512", off: "0", defaultOn: false),
            Knob(name: "HV_PREDSTAT", title: "Send every memory access through the helper",
                 detail: "Sends every memory access through the helper, for instrumentation; it makes the guest far slower.",
                 on: "1", off: "0", defaultOn: false),
            Knob(name: "HV_VTDEC_LOG", title: "Log the video decoder device",
                 detail: "With Present the video decoder device: logs the driver's reads and writes of the decoder device's registers, its messages and their answers, capped at the first 1000 lines.",
                 on: "1", off: "0", defaultOn: false),
            Knob(name: "HV_VTDEC_TRACE", title: "Trace the video decoder device",
                 detail: "With Present the video decoder device: logs all of it uncapped, with every parameter's bytes and each queue's state at every kick. Makes a long log.",
                 on: "1", off: "0", defaultOn: false),
        ], choices: [
            Choice(name: "HV_STATS", title: "Engine stats in the log",
                   detail: "How often the engine writes its stats blocks to the log: block and translation rates, code-cache evictions, the translation cache gate, TLB and walk-cache rates, lock waits and memory use. Off in a normal session.",
                   defaultValue: "0",
                   options: [
                       Choice.Option(label: "Off", value: "0"),
                       Choice.Option(label: "1 s", value: "1"),
                       Choice.Option(label: "5 s", value: "5"),
                       Choice.Option(label: "10 s", value: "10"),
                   ]),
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
        "HV_HZ": "60",         // the refresh rate macOS is told its display has
        "HV_WFI_SPIN": "0",    // microseconds an idle CPU watches for work before sleeping
        "HV_FLUSH": "2",       // disk flush: F_BARRIERFSYNC, ordered but without a full fsync
        "HV_GROUPS": "1",      // one TLB check for several accesses on one register
        "HV_STATS": "0",       // seconds between engine stats lines in the log; 0 = off (a diagnostic: turn it on for a run that has to be read)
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
        // Translated code kept between boots (docs/trans-cache.md) is set per Mac, by
        // setTransCache(for:) before each Mac starts (SessionView.run and the installer):
        // one shared file would make two guests' plans evict each other. apply() leaves
        // HV_TRANS_CACHE alone when the typed lines or henge-env.txt claim it, so they keep
        // the last word here too -- and clears it when they do not, because this process's
        // environment outlives a boot: without the unset, the last Mac started owns every
        // Mac started after it (setTransCache would see the variable set and stop).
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
        // The cache path and its guest tag (setTransCache) were set for the last Mac this process
        // booted. A line above naming them still wins; when none does, they go, so the next Mac
        // started is not the last one's guest.
        if env["HV_TRANS_CACHE"] == nil { unsetenv("HV_TRANS_CACHE") }
        if env["HV_GUEST_CACHE_ID"] == nil { unsetenv("HV_GUEST_CACHE_ID") }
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

    /// The translation cache is each Mac's own: `Documents/caches/<machine id>.cache`, with what
    /// making room drops beside it at the same name plus `.spill` (the engine derives that from the
    /// path). Two guests then keep their warm caches however often the other runs in between;
    /// before, the one shared `tmp.cache` made the last guest's plans evict the earlier one's.
    /// Called before each Mac starts (SessionView.run and the installer), after apply(), and only
    /// sets the path when neither the typed lines nor henge-env.txt have claimed it. The guest tag
    /// goes with the Mac whatever the path: the engine's whole-file fingerprint takes it, so a
    /// cache file another guest wrote -- at this Mac's path by a bug, or a shared one by choice --
    /// is refused whole instead of answered plan by plan.
    static func setTransCache(for id: UUID) {
        let docs = FileManager.default.urls(for: .documentDirectory, in: .userDomainMask)[0]
        setenv("HV_GUEST_CACHE_ID", id.uuidString, 1)
        if getenv("HV_TRANS_CACHE") != nil { return } // the typed lines or the file already chose
        let dir = docs.appendingPathComponent("caches", isDirectory: true)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let path = dir.appendingPathComponent(id.uuidString + ".cache")
        // One-time adoption of the one shared cache the releases before per-machine ones wrote:
        // the first Mac started takes it over. It is the Mac whose boot runs first, whose plans
        // are all a later boot of another Mac would refuse with it (the fingerprint names the
        // guest) -- wrong for warming the second Mac, right for correctness.
        let legacy = docs.appendingPathComponent("tmp.cache")
        if !FileManager.default.fileExists(atPath: path.path), FileManager.default.fileExists(atPath: legacy.path) {
            try? FileManager.default.moveItem(at: legacy, to: path)
            let legacySpill = docs.appendingPathComponent("tmp.cache.spill")
            if FileManager.default.fileExists(atPath: legacySpill.path) {
                try? FileManager.default.moveItem(at: legacySpill,
                                                  to: dir.appendingPathComponent(id.uuidString + ".cache.spill"))
            }
            HengeLog.log("tuning", "the shared translation cache became this Mac's: \(path.lastPathComponent)")
        }
        setenv("HV_TRANS_CACHE", path.path, 1)
        HengeLog.log("tuning", "HV_TRANS_CACHE=\(path.path)")
    }
}
