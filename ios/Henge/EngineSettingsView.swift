import SwiftUI

/// Settings > Performance > Engine settings: every engine knob as a switch, where
/// Documents/henge-env.txt cannot be written without a Mac. Each switch is one variable from the
/// engine's own table (core/machine.c), with the value it takes when on and the one it takes when
/// off, so nothing here is a number to remember or a name to spell. `EngineTuning.apply` writes
/// them before every Mac start; the file still wins when it exists, so a setting here never fights
/// one copied over from a build machine.
struct EngineSettingsView: View {
    /// Bumped by the reset button: the switches keep their own copies of the stored choice, so a
    /// new id is how they read it again.
    @State private var reload = 0

    var body: some View {
        ScrollView {
            VStack(spacing: 0) {
                DeskSubtitle("Engine settings")
                ForEach(EngineTuning.knobSections) { section in
                    DeskHeading(section.title)
                    VStack(spacing: 0) {
                        ForEach(Array(section.knobs.enumerated()), id: \.element.name) { index, knob in
                            if index > 0 { SettingsDivider() }
                            KnobSwitch(knob: knob).id("\(reload)-\(knob.name)")
                        }
                        if !section.knobs.isEmpty && !section.choices.isEmpty { SettingsDivider() }
                        ForEach(Array(section.choices.enumerated()), id: \.element.name) { index, choice in
                            if index > 0 { SettingsDivider() }
                            KnobChoice(choice: choice).id("\(reload)-\(choice.name)")
                        }
                    }
                    .deskCard()
                }
                DeskHeading("Reset")
                VStack(spacing: 0) {
                    Button("Back to the engine's defaults", role: .destructive) {
                        EngineTuning.resetKnobs()
                        reload += 1
                    }
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundStyle(Desk.bad)
                    .settingsRow()
                    SettingsDivider()
                    SettingsNote("A Mac reads these when it starts, so start it again to apply them. Documents/henge-env.txt, when it exists, overrides them. The refresh rate, superblocks, grouped accesses, idle spin and disk flush are on Performance; HV_JIT_SEGMENTS takes a count rather than on or off, and the HV_K1-K3 switches are experiment hooks: those stay in the file.")
                }
                .deskCard()
                DeskHeading("Notes")
                VStack(spacing: 0) {
                    ForEach(EngineNote.all) { note in
                        NavigationLink(value: SettingsView.Page.engineNote(note.id)) {
                            SettingsLinkRow(title: note.title)
                        }
                        .buttonStyle(.plain)
                    }
                    SettingsDivider()
                    SettingsNote("What the device's own stats say limits the Mac's frame rate, and what to try next, kept with the switches they argue about.")
                }
                .deskCard()
            }
            .padding(.horizontal, 16)
            .padding(.top, Desk.contentTop(pushed: true))
            .padding(.bottom, 24)
            .deskColumn()
        }
        .background(Desk.page)
        .deskClearBar()
    }
}

/// One knob: its own state so the switch moves the moment it is tapped, written through to
/// UserDefaults and the environment. The row is the settings pages' own style: title, the
/// variable's name in small type, and what it does under it.
private struct KnobSwitch: View {
    let knob: EngineTuning.Knob
    @State private var on: Bool

    init(knob: EngineTuning.Knob) {
        self.knob = knob
        _on = State(initialValue: EngineTuning.knobState(knob))
    }

    var body: some View {
        Toggle(isOn: $on) {
            VStack(alignment: .leading, spacing: 4) {
                Text(knob.title).font(.system(size: 16)).foregroundStyle(Desk.text)
                Text(knob.name)
                    .font(.system(size: 11, design: .monospaced).weight(.medium))
                    .foregroundStyle(Desk.faint)
                Text(knob.detail)
                    .font(.system(size: 13))
                    .foregroundStyle(Desk.dim)
            }
        }
        .onChange(of: on) { value in
            EngineTuning.setKnob(knob, on: value)
        }
        .settingsRow()
    }
}

/// One size knob: a picker over the values the engine accepts, written through to UserDefaults and
/// the environment like a switch.
private struct KnobChoice: View {
    let choice: EngineTuning.Choice
    @State private var value: String

    init(choice: EngineTuning.Choice) {
        self.choice = choice
        _value = State(initialValue: EngineTuning.choiceState(choice))
    }

    var body: some View {
        HStack(alignment: .center) {
            VStack(alignment: .leading, spacing: 4) {
                Text(choice.title).font(.system(size: 16)).foregroundStyle(Desk.text)
                Text(choice.name)
                    .font(.system(size: 11, design: .monospaced).weight(.medium))
                    .foregroundStyle(Desk.faint)
                Text(choice.detail)
                    .font(.system(size: 13))
                    .foregroundStyle(Desk.dim)
            }
            Spacer(minLength: 12)
            // Hidden label: the row title already names it, and a menu picker's own label said it a second time.
            Picker("", selection: $value) {
                ForEach(choice.options) { option in
                    Text(option.label).tag(option.value)
                }
            }
            .pickerStyle(.menu)
            .labelsHidden()
        }
        .onChange(of: value) { newValue in
            EngineTuning.setChoice(choice, value: newValue)
        }
        .settingsRow()
    }
}

/// An engineering note kept beside the engine's switches: what the device runs measured, and
/// what it argues for. The text is markdown (a small subset the renderer below reads), so it
/// stays the same text the engine work keeps.
struct EngineNote: Identifiable, Hashable {
    let id: String
    let title: String
    let text: String

    static let all: [EngineNote] = [
        EngineNote(id: "translation-throughput", title: "Translation throughput", text: #"""
# "Translation throughput": what the device runs actually say

This follows up "the data points at translation throughput". Looking closer at the
stats from the three device sessions (iPad Pro 11-inch M4, 3 vCPUs, macOS 27.3),
that phrase needs correcting: **translation itself is not the wall.** The numbers
decompose cleanly, and they point at three other things, in this order.

## What the stats mean (from the code)

- `translated N/s (…; X% of time)` — `X` is `translate_ticks` / interval
  (core/dispatch.c:1445): the share of wall time the CPU threads spent
  translating. It is the engine's *cost of translation*, not its throughput.
- `cpu thread ran X% of the interval` — thread CPU time over wall time;
  the code's own comment: "below 100% means the host took it away"
  (core/dispatch.c:1461).
- `slow mem causes: page end / tlb miss / mmio` — every guest access that
  leaves the fast path, by why (core/machine.h:121).
- `tlb misses: el0/el1 empty/conflict` + `fetch walks` — each miss re-walks four
  page-table levels; these sessions ran with the walk cache off (HV_WC=0).

## Finding 1 — translation is 5–26% of thread time; it is never the wall

Across every stats line in the three sessions:

| period | translated/s | % of time |
|---|---|---|
| cold boot (iBoot→desktop) | 95–116 K/s | 9–12% |
| desktop interactive | 4–96 K/s | 6–26% |
| warm start, busy | 5–57 K/s | 4–42% |

Translation at ~14–16x (insns/word ratio 4.2–4.5, inline 37%) is not where the
frame budget goes. Turning "translation throughput" into the target would
optimize the wrong 10%.

## Finding 2 — per-access slow paths are the dominant engine cost

The same sessions, interactive periods:

- `slow mem` 55–330 K/s, and one spike at **969 K/s with page-end 873 K/s**
  (SoftwareUpdate phase of the long session).
- `tlb misses` el1 empty up to 126 K/s, el1 conflict up to 128 K/s; `fetch walks`
  20–70 K/s.
- `exc` 11–114 K/s (mostly sysreg/msr/sys exits).

Each of those costs a host round trip, and each TLB miss additionally walks four
levels when the cache does not answer. The walk cache exists and is bug-fixed; it
was off by default only for the macOS 27 iBoot panic
(core/machine.c:384-393: the stale answer after a same-value TTBR0 rewrite, now
dropped on that path too, with the clear-on-panic check in the app), and is on by
default now that the gate opens only at the guest's first frame. This is the
cheapest large lever the engine already has.

## Finding 3 — the host schedule takes the threads away

`cpu thread ran 33–92%` while `wfi 0/s (0% idle)` — the guest never asked to
sleep during the interactive periods, so a 45–55% figure means iOS was
descheduling the engine's threads half the interval. No engine change buys that
back; QoS is already `ui`. It caps frame rate independently of everything above
and explains why fps sat at 8–24 even while the engine had headroom.

## Finding 4 — the inline branch cache refuses ~0.25–1 M branches/s at boot

`light lookups failed/s: odd` hit 232 K/s (cold boot), 896–952 K/s (warm start),
778 K/s in the `unknown` miss kind. These are `hv_ijc_resolve` refusals
(core/mmu.c:1430), each of which pays the dispatcher's chain fill instead of
branching in place. Chain is always on, so the refusals come from the other
FAIL(0) conditions: a stop PC (tests only), an EL mismatch between the cached
flags and the target, or an unaligned target. The EL-mismatch case is the
plausible bulk on macOS and is worth a look — 1 M/s of full chain fills during
boot is real time.

## Recommended order

1. **A/B the walk cache: two boots, one with HV_WC=0.** Keep every other knob
   unchanged between the two boots — the trans-cache fingerprint covers every
   knob, so a knob change invalidates the warm cache and the comparison is
   worthless. Read: `translated % of time`, `cpu thread ran%`, `tlb misses`,
   `fetch walks`, and swaps/10 s on the same interactive scene. Watch for the
   iBoot panic (the app clears the cache on one).
2. **Page-end inline checks** (structural): at translation time, when an access
   can cross a page end and the next page is mapped the same way and stable, emit
   the check inline instead of exiting. The 873 K/s spike says the big win hides
   here, but it touches translate.c's access emitter and must respect the
   exit-request/STW barrier, so measure (1) first.
3. **The ijc refusals**: add the missing detail (which of the three FAIL(0)
   conditions fires) to the stats line — one counter — and decide from there.
   Cheapest possible change, tells us whether it is a bug (EL mismatch) or
   expected (stop PC).
"""#),
        EngineNote(id: "walk-cache", title: "Walk cache", text: #"""
# "Walk cache": why 27 answers 15–28% of walks, and what changed

The device's own `HV_STATS=10` line (iPad Pro 11-inch M4, 3 vCPUs, macOS 27.3,
`HV_WC=1`):

## What the runs said

- `walk cache: hits 76–160K/s, misses 260–700K/s`: 15–28% answered, almost all of
  it data misses (`tlb misses el1 empty` up to 126K/s, `el1 conflict` up to 128K/s).
- The hits climb to 60–74% only while the guest sits in kernel code. The kernel's
  table base (TTBR1) never changes; every process's (TTBR0) did, 4–26K switches a
  second in a busy window, with 5–7K ASID drops.

## What the code did about it

- A space's walks are kept across a process switch, keyed on the whole TTBR0 value
  (table base and ASID, as the TLB stash is), and dropped where its TLB entries
  are: a TLBI by ASID, by page, by range, or the whole half. `HV_NO_STASH=1` drops
  them at every switch, and the engine's `HV_SWITCH_FLUSH=0` empties them with
  xnu's VMALLE1 right after one (the app's switch keeps that flush out).
- `replaced` is new on that line: an insert whose set was full (no empty way, no spent
  half). Close to `misses`, capacity is the wall (4096 entries, 4 ways a set) and growing
  the set count or the ways is the next lever; far below it, misses land in sets with a
  free or spent way, so the drops above are what is left.

## What to read next

1. **One boot with `HV_WC=1 HV_STATS=10`, every other knob unchanged** (the
   trans-cache fingerprint covers every knob, so a knob change invalidates the warm
   cache): `walk cache` hits and `replaced` on the same interactive scene as before.
2. If `replaced` is most of `misses`, the cache is too small for the pages a
   process walks; if it is a small part, the drops are still the wall, and the next
   one is a page TLBI's set (the cache drops a whole set of four for a page, where
   the TLB drops one entry).
"""#),
    ]
}

/// One note, on its own pushed page: the page settings push to for the entry in Engine settings'
/// Notes card. Renders a small markdown subset — # and ## headings, bullets, pipe tables and
/// paragraphs, with emphasis and backticks stripped — enough for these notes, not a general
/// renderer. The styles are the settings pages': DeskSubtitle at the top, DeskHeading for a
/// section, body text, and monospaced for a table.
struct EngineNoteView: View {
    let note: EngineNote

    /// One rendered block, already stripped of markdown.
    private enum Block {
        case heading(String), sub(String), paragraph(String), bullet(String), table([String])
    }

    /// The lines of one block, with markdown's markers taken off: emphasis, backticks, the
    /// heading's hashes and a bullet's dash.
    private static func plain(_ line: String) -> String {
        var s = line
        for marker in ["**", "*", "`"] { s = s.replacingOccurrences(of: marker, with: "") }
        return s
    }

    private static func blocks(_ text: String) -> [Block] {
        var out: [Block] = [], table: [String] = []
        func flushTable() {
            if !table.isEmpty { out.append(.table(table)); table = [] }
        }
        for line in text.split(separator: "\n", omittingEmptySubsequences: false) {
            let l = String(line)
            if l.hasPrefix("|") { table.append(plain(l)); continue }
            flushTable()
            if l.isEmpty { continue }
            if l.hasPrefix("## ") { out.append(.sub(plain(String(l.dropFirst(3))))) }
            else if l.hasPrefix("# ") { out.append(.heading(plain(String(l.dropFirst(2))))) }
            else if l.hasPrefix("- ") { out.append(.bullet(plain(String(l.dropFirst(2))))) }
            else { out.append(.paragraph(plain(l))) }
        }
        flushTable()
        return out
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 0) {
                DeskSubtitle(note.title)
                ForEach(Array(EngineNoteView.blocks(note.text).enumerated()), id: \.offset) { _, block in
                    switch block {
                    case .heading(let s):
                        DeskHeading(s)
                    case .sub(let s):
                        Text(s)
                            .font(.system(size: 17, weight: .semibold))
                            .foregroundStyle(Desk.text)
                            .padding(.top, 16).padding(.bottom, 6)
                    case .paragraph(let s):
                        Text(s)
                            .font(.system(size: 14))
                            .foregroundStyle(Desk.text)
                            .padding(.bottom, 6)
                    case .bullet(let s):
                        HStack(alignment: .firstTextBaseline, spacing: 8) {
                            Text("•").font(.system(size: 14)).foregroundStyle(Desk.faint)
                            Text(s).font(.system(size: 14)).foregroundStyle(Desk.text)
                        }
                        .padding(.leading, 8).padding(.bottom, 4)
                    case .table(let rows):
                        VStack(alignment: .leading, spacing: 2) {
                            ForEach(Array(rows.enumerated()), id: \.offset) { _, row in
                                Text(row)
                                    .font(.system(size: 11, design: .monospaced))
                                    .foregroundStyle(Desk.dim)
                            }
                        }
                        .padding(.top, 4).padding(.bottom, 10)
                    }
                }
            }
            .padding(.horizontal, 16)
            .padding(.top, Desk.contentTop(pushed: true))
            .padding(.bottom, 24)
            .deskColumn()
        }
        .background(Desk.page)
        .deskClearBar()
    }
}
