import SwiftUI
import UIKit

/// The Desk: a quiet page, cards on it with a hairline edge, and one blue for what you press.
/// A Mac's screen is the only colourful thing here. Dark, or light (Settings › Appearance);
/// a running Mac's session is always dark. The accent follows the screen's light: see DeskGlow.
enum Desk {
    /// The app's page: in dark mode its own shade of grey (16), at all times — so the black
    /// bezel round a Mac's picture reads against the page's surface rather than dissolving
    /// into pitch black (the light appearance keeps its pale page: black there would hide the
    /// text). The card and raised tones are neutral greys at the lightnesses they always had —
    /// the sections and cards read grey, whatever the accent does; the text tones below keep
    /// their slight blue cast, because they are type, not surfaces.
    static let page = tone(light: (243, 243, 243), dark: (16, 16, 16))
    /// The app's page while the zoom flies: a lighter grey (24) than at rest (16), only for
    /// the zoom's run — a start's flight or a close's — so the outside reads more against
    /// the black bezel round the Mac's picture, and the page is its own shade again after.
    static let zoomPage = tone(light: (243, 243, 243), dark: (24, 24, 24))
    static let card = tone(light: (255, 255, 255), dark: (27, 27, 27))
    static let raised = tone(light: (231, 231, 231), dark: (42, 42, 42))
    static let text = tone(light: (17, 19, 24), dark: (242, 243, 247))
    static let dim = tone(light: (92, 97, 112), dark: (144, 149, 164))
    static let faint = tone(light: (138, 143, 157), dark: (106, 111, 126))
    static let good = tone(light: (20, 145, 90), dark: (57, 217, 138))
    static let warn = tone(light: (184, 119, 0), dark: (255, 188, 46))
    static let bad = tone(light: (210, 56, 43), dark: (255, 122, 112))
    static let hairline = Color(UIColor { $0.userInterfaceStyle == .dark ? UIColor(white: 1, alpha: 0.1) : UIColor(white: 0, alpha: 0.1) })
    /// The tab pill's shade over its thin material: a grey in the light appearance, so the
    /// pill stands off the white page. Dark needs none: the material is already lighter
    /// than the black page. The light grey is a middle ground — a shade between the page's
    /// own near-white and the darker one the pill wore first, which read as a hole in the page.
    static let pillShade = Color(UIColor { $0.userInterfaceStyle == .dark ? .clear : UIColor(white: 0.7, alpha: 0.22) })
    /// Settings › Appearance's Liquid Glass: off by default. On, the session's floating pill
    /// and the tab bar take the system's Liquid Glass behind them (`glassEffect`, iOS 26) in
    /// place of the thin material.
    static let liquidGlassKey = "henge.liquidGlass"
    /// The session overlay's paste button highlight: mid-grey at 15% in either appearance,
    /// so the circle reads against a pale page and against a dark screen alike. `Desk.raised`
    /// grey — 42,42,42 in dark mode, nearly the session's black — and vanished.
    static let pasteHighlight = Color(UIColor { $0.userInterfaceStyle == .dark ? UIColor(white: 0.55, alpha: 0.15) : UIColor(white: 0.45, alpha: 0.15) })

    /// The pill's row on iPad: a 20-point label, 6 points above and below it, and 4 inside
    /// the bar. The bar sits flush with the safe-area top, on the line iPadOS's own top
    /// controls take. A page keeps this space clear at the top, then scrolls behind the pill.
    static let tabPillClearance: CGFloat = 46

    /// Where every page's title starts: the tab pill's clearance on iPad, then the gap above
    /// the title — 40 points, 8 more than the 32 it sat at, so every tab title stands a
    /// little further from the top, on an iPad and a phone alike. The pushed pages take the
    /// same line on iPad (`contentTop(pushed:)`).
    static let pageTop: CGFloat = Device.isPad ? tabPillClearance + 40 : 40

    /// How far a page's content starts from the top. A tab page keeps the pill's clearance
    /// here; a pushed page already sits below its 44-point bar — 16 below it on a phone, and
    /// the remaining 42 on iPad (the bar takes most of the tab page's 86), so its title
    /// starts at the same height as a tab page's and pins just under the pill.
    static func contentTop(pushed: Bool) -> CGFloat {
        pushed ? (Device.isPad ? pageTop - 44 : 16) : pageTop
    }

    /// How far a sheet's page starts from its top. A sheet has no tab pill over it — its own
    /// bar sits at its top — so its title takes a plain gap below it: 8 points on a phone and
    /// 16 on an iPad, clear of the sheet's bar, without the pill's clearance a tab page keeps.
    static let sheetTop: CGFloat = Device.isPad ? 16 : 8
    /// The row the session's Details sheet pins its title on: the row the system's own
    /// floating Done button sits on — the drawn top that centres the small title on it —
    /// not the tab pages' line, a row below, which had the pinned title hanging under the
    /// Done instead of beside it.
    static let detailsPinTop: CGFloat = 18

    /// How far a page's title travels to its pinned place: 30 points, two more from the top than
    /// the 32 before, so the title starts at `pageTop` and settles at 10 points under the tabs on
    /// iPad (`tabPillClearance + 10`), or 10 below the safe area on iPhone (`40 - 30`).
    static let titleCollapse: CGFloat = 30
    /// The line every page's title pins on, from the top of its page: `pageTop` less the
    /// collapse travel — 10 points under the tabs on iPad, 10 below the safe area on
    /// iPhone. Pages whose bar is the system's (the session's Details) pin here too, so
    /// every pinned title in the app sits on one line however tall its bar is.
    static let titlePinnedTop: CGFloat = pageTop - titleCollapse
    /// How small the title is drawn once pinned: 49% of its large size — two points smaller than
    /// the 55% before, still bold enough to read as the page's name.
    static let titlePinnedScale: CGFloat = 0.49
    /// The largest scale the title takes while the page overscrolls down past its top: a
    /// quarter more than its rest size, with the JIT badge and version scaling up alongside it.
    static let titleOverscrollScale: CGFloat = 1.25
    /// How far the page is pulled down past its top for the title to reach that largest
    /// scale: 160 points, so the growth spans a long pull instead of topping out at the 15
    /// points it took before — the title grows through the drag and settles at
    /// `titleOverscrollScale` only at the end of the pull.
    static let titleOverscrollPull: CGFloat = 160
    /// The share of the title's collapse travel at which it pins: past half of it (15 points), the
    /// title eases from its large rest state to its pinned one — it never follows the scroll
    /// point by point.
    static let titlePinFraction: CGFloat = 0.5
    /// The scroll offset a tab page reports for its title, folded so the root only hears of
    /// a change when it matters: past the pin threshold folds to the threshold itself, and
    /// everything else — a page overscrolling down past its top included — to zero. The
    /// overscroll's own growth is driven where the title is drawn (the Home page's header,
    /// `DeskSubtitle` on the others), reading its scroll itself, so the root is never told
    /// of a scroll frame: every frame of a pull used to re-run the root's body and the
    /// page's own with it, and the page lagged at the pull's speed.
    static func reportedTitleOffset(_ offset: CGFloat) -> CGFloat {
        let threshold = titleCollapse * titlePinFraction
        return offset >= threshold ? threshold : 0
    }
    /// How far a pushed page's or the Details sheet's title travels to its pinned place: the
    /// same 30 points on iPad (10 points under the pill, as a tab page's title pins); 8 points
    /// on a phone, the gap it starts with under its bar, so it never slides under the bar.
    static let subtitleCollapse: CGFloat = Device.isPad ? titleCollapse : 8
    /// How far a pushed page's title scrolls before it pins: half its travel on iPad (15
    /// points, as a tab page's title); the whole 8-point gap on a phone, where half of it
    /// (4 points) is a breath of a scroll and pinned the title at the first nudge.
    static let subtitlePinThreshold: CGFloat = Device.isPad ? titleCollapse * titlePinFraction : subtitleCollapse
    /// The scroll-edge gradient's height at rest, and its height once the title is pinned: the
    /// taller gradient keeps the pinned title readable over scrolling content.
    static let edgeHeight: CGFloat = 96
    static let edgePinnedHeight: CGFloat = 160
    /// How far the tab pill and the page title move up as a preview takes the screen:
    /// 180 points, past the top edge of the view, so the zoom never covers them — they
    /// leave upward while it runs and slide back down as it shrinks home.
    static let zoomHide: CGFloat = 180

    /// The title's scale at a page's scroll offset, in points (negative while the page
    /// overscrolls down past its top): the pinned or resting scale at rest, and over 1 while
    /// it is pulled — spread across `titleOverscrollPull` points on an ease that starts
    /// gently, grows through the pull and reaches `titleOverscrollScale` only at its end.
    /// Shared by the root's title and the pushed pages' titles so both follow one curve.
    static func titleScale(pinned: Bool, offset: CGFloat) -> CGFloat {
        guard offset < 0 else { return pinned ? titlePinnedScale : 1 }
        let t = min(-offset / titleOverscrollPull, 1)
        let eased = t * t * (3 - 2 * t)
        return 1 + (titleOverscrollScale - 1) * eased
    }

    private static func tone(light: (Int, Int, Int), dark: (Int, Int, Int)) -> Color {
        func ui(_ c: (Int, Int, Int)) -> UIColor {
            UIColor(red: CGFloat(c.0) / 255, green: CGFloat(c.1) / 255, blue: CGFloat(c.2) / 255, alpha: 1)
        }
        let l = ui(light), d = ui(dark)
        return Color(UIColor { $0.userInterfaceStyle == .dark ? d : l })
    }
}

/// The light a powered-on screen throws: the average colour of the Mac's last frame, read
/// off the hero's picture and kept for the next opening, and the accent that follows its
/// hue. `Desk.accent` and friends answer this; the app's root observes it, so a newly
/// measured screen recolours every page at once.
final class DeskGlow: ObservableObject {
    static let shared = DeskGlow()

    @Published private(set) var color: Color

    private static let defaults = UserDefaults.standard
    private static let key = "desk.glow"

    private init() {
        if let parts = Self.defaults.string(forKey: Self.key)?.split(separator: " "),
           parts.count == 4, let r = Double(parts[0]), let g = Double(parts[1]),
           let b = Double(parts[2]), let a = Double(parts[3]) {
            color = Color(.sRGB, red: r, green: g, blue: b, opacity: a)
        } else {
            // Written out, not Desk.glow: that answers this singleton, and reading the
            // singleton inside its own initialization re-enters it and dies at launch.
            color = Color(red: 122 / 255, green: 158 / 255, blue: 1)
        }
    }

    /// Records a measured screen light: it becomes the glow and the accent, and comes back
    /// when the app opens again. A grey or dark screen is recorded as it is: the theme then
    /// goes monochrome (`Desk.accent`), and a screen too dark to throw light draws no glow.
    func set(_ color: Color) {
        // Recording the colour already on show changes nothing: the values match, so
        // there is no accent to animate. Without this, a re-record of the same glow (the
        // hero's task after a swap, say) still publishes, and every accent observer
        // re-runs its palette animation to a colour it is already wearing.
        let current = UIColor(self.color)
        let recorded = UIColor(color)
        guard !current.isEqual(recorded) else { return }
        self.color = color
        var r: CGFloat = 0, g: CGFloat = 0, b: CGFloat = 0, a: CGFloat = 0
        recorded.getRed(&r, green: &g, blue: &b, alpha: &a)
        Self.defaults.set("\(r) \(g) \(b) \(a)", forKey: Self.key)
    }

    /// Each Mac's own measured light, tagged to the Mac and keyed on its preview picture's
    /// stamp: a swap knows the incoming Mac's glow (and the accent derived from it) before
    /// the flight even starts, so the accent can change *during* the swap instead of being
    /// measured when it lands. A new frame a session saved changes the stamp, and the Mac
    /// is measured again on next ask.
    private var tagged: [UUID: (stamp: TimeInterval, color: Color)] = [:]

    func color(for mac: VirtualMac) -> Color {
        let stamp = MacPreview.stamp(for: mac)
        if let hit = tagged[mac.id], hit.stamp == stamp { return hit.color }
        guard let image = MacPreview.image(for: mac),
              let cg = image.cgImage, let measured = MacPreview.average(colorIn: cg) else { return self.color }
        tagged[mac.id] = (stamp, measured)
        return measured
    }

    /// A screen this dark throws no light: the hero draws no glow for it, for a dark halo
    /// over a pale card would read as a shadow.
    static func throwsNoLight(_ color: Color) -> Bool {
        var hue: CGFloat = 0, saturation: CGFloat = 0, brightness: CGFloat = 0, alpha: CGFloat = 0
        UIColor(color).getHue(&hue, saturation: &saturation, brightness: &brightness, alpha: &alpha)
        return brightness < 0.12
    }

    /// The measured light's hue, saturation and brightness. A grey screen (saturation under
    /// 0.12) names no hue: `Desk.accent` goes monochrome for it.
    static func parts(in color: Color) -> (hue: CGFloat, saturation: CGFloat, brightness: CGFloat) {
        var hue: CGFloat = 0, saturation: CGFloat = 0, brightness: CGFloat = 0, alpha: CGFloat = 0
        UIColor(color).getHue(&hue, saturation: &saturation, brightness: &brightness, alpha: &alpha)
        return (hue, saturation, brightness)
    }

    /// Measures the Mac's preview picture and records it. Called before anything is drawn
    /// (at launch), so the first frame is already in the screen's hue instead of switching
    /// into it after the hero loads.
    static func measure(_ mac: VirtualMac?) {
        guard let mac,
              let image = MacPreview.image(for: mac),
              let cg = image.cgImage,
              let measured = MacPreview.average(colorIn: cg) else { return }
        shared.set(measured)
    }
}

extension Desk {
    /// The light a powered-on screen throws, as `DeskGlow` last measured it: the hero's
    /// glow and the accent both answer this.
    static var glow: Color { DeskGlow.shared.color }

    /// The accent: the glow's hue at the depth the blue had (the one colour on the page a
    /// Mac's screen sits beside). A grey or dark screen names no hue: the theme goes
    /// monochrome instead, in a neutral as deep as the accent was, so white on it still
    /// reads. The app's root observes `DeskGlow.shared`, so a newly measured screen
    /// recolours every page at once.
    static var accent: Color {
        let parts = DeskGlow.parts(in: DeskGlow.shared.color)
        if parts.saturation < 0.12 {
            return Color(hue: 0, saturation: 0, brightness: min(max(parts.brightness, 0.4), 0.72))
        }
        return Color(hue: parts.hue, saturation: 0.82, brightness: 1.0)
    }
    /// The accent for tints and text: light on the dark page, deep on the light one, in the
    /// glow's hue — a plain grey when the glow names no hue. The light value used to keep
    /// almost the dark one's brightness, so accent text, the chosen tab's label and the
    /// buttons' labels sat pale on the pale page and could not be read.
    static var accentLight: Color {
        let parts = DeskGlow.parts(in: DeskGlow.shared.color)
        if parts.saturation < 0.12 {
            return Color(UIColor { style in
                style.userInterfaceStyle == .dark
                    ? UIColor(hue: 0, saturation: 0, brightness: 0.92, alpha: 1)
                    : UIColor(hue: 0, saturation: 0, brightness: 0.45, alpha: 1)
            })
        }
        return Color(UIColor { style in
            style.userInterfaceStyle == .dark
                ? UIColor(hue: parts.hue, saturation: 0.64, brightness: 1.0, alpha: 1)
                : UIColor(hue: parts.hue, saturation: 0.9, brightness: 0.52, alpha: 1)
        })
    }
    /// The accent washed, as the cards' tints take it.
    static var accentSoft: Color { accent.opacity(0.18) }

    /// An accent derived from a glow, as `accent`/`accentLight` derive theirs from the
    /// recorded one — the same monochrome stand-down for a grey screen.
    static func accent(from glow: Color, light: Bool = false) -> Color {
        let parts = DeskGlow.parts(in: glow)
        if parts.saturation < 0.12 {
            if light {
                return Color(UIColor { style in
                    style.userInterfaceStyle == .dark
                        ? UIColor(hue: 0, saturation: 0, brightness: 0.92, alpha: 1)
                        : UIColor(hue: 0, saturation: 0, brightness: 0.45, alpha: 1)
                })
            }
            return Color(hue: 0, saturation: 0, brightness: min(max(parts.brightness, 0.4), 0.72))
        }
        if light {
            return Color(UIColor { style in
                style.userInterfaceStyle == .dark
                    ? UIColor(hue: parts.hue, saturation: 0.64, brightness: 1.0, alpha: 1)
                    : UIColor(hue: parts.hue, saturation: 0.9, brightness: 0.52, alpha: 1)
            })
        }
        return Color(hue: parts.hue, saturation: 0.82, brightness: 1.0)
    }

    /// Which accent a swap blends between, in the two forms the Desk draws it.
    enum AccentKind { case accent, accentLight }

    /// The blend itself: the accent mixes as light — every channel lerps from one Mac's glow
    /// to the other's — so it changes *during* a swap instead of snapping at its end, and
    /// passes through the neutral between the two. The hue walked the short way round the
    /// wheel once: blue to yellow came out green halfway, a colour on neither screen, worst
    /// in dark mode where the accents are brightest.
    ///
    /// `accentLight` blends in the appearance the page is actually in, not in a solved
    /// colour: its ends are dynamic colours (dark 1.0 / light 0.52 brightness), and
    /// resolving them in the *current* trait — which is how the lerp below reads them —
    /// makes the light end ease brightness *up* toward 0.52 for the whole flight and
    /// only darken in the landing frame, when `Desk.accentLight` stops answering the
    /// blend and starts answering the glow directly. So: each end is derived here
    /// under that fixed trait (dark values in dark, light values in light), both are
    /// resolved in the section of the trait *in force inside the current environment*,
    /// and the result is a plain colour in that trait's values — dark throughout in
    /// dark mode, properly darkening throughout in light mode. At rest (progress 1
    /// through the landing) it lands on exactly `accentLight`'s own value.
    static func blend(_ from: Color, _ to: Color, t: Double, kind: AccentKind) -> Color {
        switch kind {
        case .accent:
            return Color(uiColor: mixed(rgba(accent(from: from, light: false)),
                                       rgba(accent(from: to, light: false)), t: t))
        case .accentLight:
            return Color(UIColor { style in
                // Resolve both ends in this trait, then blend: the one place the
                // light/dark split is applied, once, instead of twice (at the ends
                // and again when the blend's own colour is read).
                return mixed(rgba(accentLightHSB(from, style: style), style: style),
                             rgba(accentLightHSB(to, style: style), style: style), t: t)
            })
        }
    }

    /// An `accentLight` value as plain HSB numbers before any trait is chosen: the
    /// light value's own saturation and brightness in each appearance, returned as a
    /// dynamic colour whose two forms are those numbers — so a blend can resolve
    /// both ends in one trait and lerp like numbers, instead of easing between
    /// two already-solved colours. The light form's saturation is the rest accent's own
    /// (0.9): 0.64 here was the dark value's, so in light mode the blend ended paler
    /// than the rest and the accent changed again as it landed.
    private static func accentLightHSB(_ glow: Color, style: UITraitCollection) -> Color {
        let parts = DeskGlow.parts(in: glow)
        let dark = style.userInterfaceStyle == .dark
        if parts.saturation < 0.12 {
            return Color(hue: 0, saturation: 0, brightness: dark ? 0.92 : 0.45)
        }
        return Color(hue: parts.hue, saturation: dark ? 0.64 : 0.9, brightness: dark ? 1.0 : 0.52)
    }

    /// One colour's channels, resolved in the trait given when there is one.
    private static func rgba(_ color: Color,
                             style: UITraitCollection? = nil) -> (red: CGFloat, green: CGFloat, blue: CGFloat, alpha: CGFloat) {
        let ui = style.map { UIColor(color).resolvedColor(with: $0) } ?? UIColor(color)
        var r: CGFloat = 0, g: CGFloat = 0, b: CGFloat = 0, a: CGFloat = 0
        ui.getRed(&r, green: &g, blue: &b, alpha: &a)
        return (r, g, b, a)
    }

    /// Two colours mixed as light: every channel lerps, so the blend crosses through the
    /// neutral between them. The hue walked the short way round the wheel instead, and blue
    /// to yellow came out green halfway — a colour on neither screen, worst in dark mode,
    /// where the accents are brightest.
    private static func mixed(_ a: (red: CGFloat, green: CGFloat, blue: CGFloat, alpha: CGFloat),
                             _ b: (red: CGFloat, green: CGFloat, blue: CGFloat, alpha: CGFloat),
                             t: Double) -> UIColor {
        let u = CGFloat(t)
        return UIColor(red: a.red + (b.red - a.red) * u,
                       green: a.green + (b.green - a.green) * u,
                       blue: a.blue + (b.blue - a.blue) * u,
                       alpha: a.alpha + (b.alpha - a.alpha) * u)
    }

    /// One Mac's glow blending toward another's, raw colour to raw colour (no accent
    /// derivation): the light behind the hero slot while its picture flies. Mixed as light,
    /// like `blend`; at either end it is exactly that Mac's glow.
    static func blendGlow(_ from: Color, _ to: Color, t: Double) -> Color {
        Color(uiColor: mixed(rgba(from), rgba(to), t: t))
    }
}

/// The accent pair a page currently draws, overridable mid-swap: the swapped-in Mac's
/// accent blends in over the flight (`HomeView.deskAccentNow`), so the change is during
/// the swap rather than measured at its end. At rest both answer the recorded glow, as
/// `Desk.accent`/`Desk.accentLight` do.
private struct DeskAccentKey: EnvironmentKey {
    static var defaultValue: (accent: Color, accentLight: Color) = (Desk.accent, Desk.accentLight)
}

extension EnvironmentValues {
    var deskAccent: (accent: Color, accentLight: Color) {
        get { self[DeskAccentKey.self] }
        set { self[DeskAccentKey.self] = newValue }
    }
}

/// The accent pair the root currently blends, published up from the Home page while a
/// swap flies: the tab pill and everything else outside the page that reads the recorded
/// glow directly would otherwise wait for the flight to land — the recorded glow flips
/// only at the landing (`switchTo`) — and then switch instantly. Publishing the blend
/// itself lets them fade-switch with the Start button, on the same progress, instead of
/// waiting. At rest (no swap) there is nothing published, and every reader answers the
/// recorded glow as it always did.
struct DeskAccentBlend: Equatable {
    var accent: Color
    var accentLight: Color

    /// The equality the blend needs: two blends are the same when both colours match,
    /// so an unchanged blend (a re-render mid-flight) is not re-published.
    static func == (lhs: DeskAccentBlend, rhs: DeskAccentBlend) -> Bool {
        UIColor(lhs.accent).isEqual(UIColor(rhs.accent)) && UIColor(lhs.accentLight).isEqual(UIColor(rhs.accentLight))
    }
}

struct DeskAccentBlendKey: PreferenceKey {
    static var defaultValue: DeskAccentBlend? = nil
    static func reduce(value: inout DeskAccentBlend?, nextValue: () -> DeskAccentBlend?) {
        value = nextValue() ?? value
    }
}

extension View {
    /// Publishes this view's blended accent up to the root, for the chrome that lives
    /// outside the page (the tab pill's label and highlight): at rest it publishes
    /// nothing, and those readers keep answering the recorded glow.
    func deskPublishAccent(_ blend: DeskAccentBlend?) -> some View {
        preference(key: DeskAccentBlendKey.self, value: blend)
    }
}

/// Settings › Appearance.
enum DeskAppearance: String, CaseIterable, Identifiable {
    case system, light, dark
    static let key = "appearance"
    var id: String { rawValue }
    var title: String {
        switch self {
        case .system: return "System"
        case .light: return "Light"
        case .dark: return "Dark"
        }
    }
    var style: UIUserInterfaceStyle {
        switch self {
        case .system: return .unspecified
        case .light: return .light
        case .dark: return .dark
        }
    }
}

/// Sets its own window's style directly, so System follows iOS's setting as it changes and a
/// running Mac's session (in the same window) can stay dark over a light page.
struct WindowStyle: UIViewRepresentable {
    let style: UIUserInterfaceStyle

    final class Probe: UIView {
        var style = UIUserInterfaceStyle.unspecified { didSet { apply() } }
        override func didMoveToWindow() { super.didMoveToWindow(); apply() }
        private func apply() {
            if let window, window.overrideUserInterfaceStyle != style { window.overrideUserInterfaceStyle = style }
        }
    }

    func makeUIView(context: Context) -> Probe {
        let probe = Probe()
        probe.isUserInteractionEnabled = false
        probe.style = style
        return probe
    }

    func updateUIView(_ probe: Probe, context: Context) { probe.style = style }
}

extension View {
    /// The material under controls floating over content: the pre-26 thin material,
    /// deliberately, on every OS, unless Settings › Appearance turned Liquid Glass on —
    /// then the control takes the system's Liquid Glass (`glassEffect`, iOS 26) in the
    /// shape given, and an earlier system keeps the thin material. The session's floating
    /// overlays take it, and so does the tab pill.
    @ViewBuilder func deskGlass<S: Shape>(in shape: S, liquid: Bool = false) -> some View {
        if #available(iOS 26.0, *), liquid {
            glassEffect(.regular, in: shape)
        } else {
            background(.thinMaterial, in: shape)
        }
    }

    /// The app's page behind a tab's content: its own grey at rest, and the lighter one
    /// (24) while the zoom flies (`deskZooming`) — the page's own background, swapped only
    /// for the zoom's run.
    func deskPage() -> some View { modifier(DeskPage()) }
}

/// Whether the zoom is flying: the app's page lightens behind it while it does, so the
/// outside reads more against the black bezel round the Mac's picture — set by the root to
/// its `zoomOut`, and false at rest.
private struct DeskZoomingKey: EnvironmentKey {
    static let defaultValue = false
}

extension EnvironmentValues {
    var deskZooming: Bool {
        get { self[DeskZoomingKey.self] }
        set { self[DeskZoomingKey.self] = newValue }
    }
}

/// One half of the app's page: `zooming` is the lighter state, the page behind a zoom's
/// flight, and identity the page's own grey at rest.
private struct DeskPage: ViewModifier {
    @Environment(\.deskZooming) private var zooming
    func body(content: Content) -> some View {
        content.background(zooming ? Desk.zoomPage : Desk.page)
    }
}

/// The fill a card takes (`deskCardFill`): Desk.card everywhere, and a page whose backdrop
/// should read through its cards — the session's Details, over its blurred Mac — sets a
/// little transparency on its own content.
private struct DeskCardFillKey: EnvironmentKey {
    static let defaultValue = Desk.card
}

private struct DeskCardFill: ViewModifier {
    let radius: CGFloat
    @Environment(\.deskCardFill) private var fill
    func body(content: Content) -> some View {
        content.background(fill, in: RoundedRectangle(cornerRadius: radius, style: .continuous))
    }
}

extension EnvironmentValues {
    var deskCardFill: Color {
        get { self[DeskCardFillKey.self] }
        set { self[DeskCardFillKey.self] = newValue }
    }
}

/// The page slot's own width, for `deskColumn`'s cap: the settle's inflated frame lays a
/// page out wider than the screen (a phone's by a scale of 0.9), and without the slot's
/// width the column would fill that larger frame and wrap its descriptions to different
/// lines through the settle. The page's container sets it (`page` in HengeApp, the
/// session's Details); nil where no page settle runs.
private struct DeskPageWidthKey: EnvironmentKey {
    static let defaultValue: CGFloat? = nil
}

extension EnvironmentValues {
    var deskPageWidth: CGFloat? {
        get { self[DeskPageWidthKey.self] }
        set { self[DeskPageWidthKey.self] = newValue }
    }
}

/// `deskColumn` as a modifier, so it can read the slot's width: the column is capped at
/// the narrower of the 680-point reading width and the page's own slot, so a phone's
/// descriptions lay out once — at the phone's width — however wide the settle's inflated
/// frame is, while an iPad keeps the 680 cap it has always had.
private struct DeskColumn: ViewModifier {
    @Environment(\.deskPageWidth) private var pageWidth

    func body(content: Content) -> some View {
        let cap: CGFloat
        if let pageWidth, pageWidth > 0 { cap = min(680, pageWidth) } else { cap = 680 }
        return content
            .frame(maxWidth: cap)
            .frame(maxWidth: .infinity)
    }
}

extension View {
    /// Keeps a page's content a readable width on a big screen.
    func deskColumn() -> some View {
        modifier(DeskColumn())
    }

    /// A card on the page. The fill is the environment's (`deskCardFill`): Desk.card
    /// everywhere, and a little transparent where a page's backdrop reads through its
    /// cards (the session's Details, over its blurred Mac).
    func deskCard(radius: CGFloat = 22) -> some View {
        modifier(DeskCardFill(radius: radius))
    }

    /// A card on the page whose top corners stand a radius apart from its bottom ones: the
    /// hero's top follows the picture it holds and stays concentric with it, and its bottom
    /// keeps the list card's own radius. The top radius is read off the card's own width as
    /// it is laid out — the picture sits `topInset` inside the card, so the card's corner is
    /// the picture's own plus that inset. Decided in the body instead (`heroCardCorner`, off
    /// the window's bounds), a Stage Manager window resized left the card at its old radius
    /// while the picture inside re-laid out to the new width, and the two stopped matching.
    func deskCard(topInset: CGFloat, bottom: CGFloat = 22) -> some View {
        background {
            GeometryReader { proxy in
                let top = max(PreviewBezel.corner(for: proxy.size.width - topInset * 2) + topInset, bottom)
                let shape = UnevenRoundedRectangle(topLeadingRadius: top, bottomLeadingRadius: bottom,
                                                   bottomTrailingRadius: bottom, topTrailingRadius: top,
                                                   style: .continuous)
                shape.fill(Desk.card)
            }
        }
    }
}

/// The palette a `DeskButtonStyle` draws, compared as the colours it resolves to in the page's
/// appearance. `Desk.accentLight` hands out a fresh dynamic `Color` on every evaluation, so a
/// palette that has not moved a hair still read as a new value to `.animation(_:value:)`:
/// the curve ran on every re-render of the page, and at launch it caught the button's first
/// layout — the narrow pass before the window had its size — and carried the Turn On JIT
/// button out of the page's edge into its place, wrapped and growing. Resolved, the same
/// palette compares equal and only a real change (a swap's blend, a newly recorded screen
/// light) runs the curve.
private struct DeskButtonPalette: Equatable {
    var accent: Color
    var accentLight: Color
    var scheme: ColorScheme

    static func == (lhs: DeskButtonPalette, rhs: DeskButtonPalette) -> Bool {
        guard lhs.scheme == rhs.scheme else { return false }
        let trait = UITraitCollection(userInterfaceStyle: lhs.scheme == .dark ? .dark : .light)
        return same(lhs.accent, rhs.accent, in: trait) && same(lhs.accentLight, rhs.accentLight, in: trait)
    }

    /// Whether two colours are the same as resolved components: `isEqual` on two dynamic
    /// colours can answer no for the same light, and the point of this is the same light.
    private static func same(_ a: Color, _ b: Color, in trait: UITraitCollection) -> Bool {
        let ua = UIColor(a).resolvedColor(with: trait), ub = UIColor(b).resolvedColor(with: trait)
        var r1: CGFloat = 0, g1: CGFloat = 0, b1: CGFloat = 0, a1: CGFloat = 0
        var r2: CGFloat = 0, g2: CGFloat = 0, b2: CGFloat = 0, a2: CGFloat = 0
        ua.getRed(&r1, green: &g1, blue: &b1, alpha: &a1)
        ub.getRed(&r2, green: &g2, blue: &b2, alpha: &a2)
        return abs(r1 - r2) < 0.0005 && abs(g1 - g2) < 0.0005
            && abs(b1 - b2) < 0.0005 && abs(a1 - a2) < 0.0005
    }
}

/// The one action a screen is for.
struct DeskButtonStyle: ButtonStyle {
    var enabled = true
    /// Corner radius for a button that sits inside a card: the card's outer radius minus the
    /// card's padding keeps the corners concentric (the hero's 30 under 14 of padding is 16).
    /// nil keeps the capsule a free-standing button has always had.
    var corner: CGFloat? = nil
    /// A palette to draw in, when the caller is mid-swap: the incoming Mac's accent, blended
    /// in over the flight, so the button recolours with the words instead of only once the
    /// flight has landed. Nil: the recorded glow's accent, as always.
    var accent: Color? = nil
    var accentLight: Color? = nil
    /// Called when the press begins or ends: the finger on the button, and off it again.
    /// The Start button tells the root, so the preview's bounce gives while it is held and
    /// the zoom starts from the bottom of it the moment the finger lifts. Nil: the button alone.
    var press: ((Bool) -> Void)? = nil
    /// The screen's light: what the accent follows. Observed here, so a button redraws the
    /// moment the glow is recorded, instead of waiting for its page to re-render for
    /// another reason (a hover, a scroll).
    @ObservedObject private var glow = DeskGlow.shared
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    /// The page's appearance, for comparing the palette as the colours it resolves to.
    @Environment(\.colorScheme) private var colorScheme
    private var shape: AnyShape {
        corner.map { AnyShape(RoundedRectangle(cornerRadius: $0, style: .continuous)) } ?? AnyShape(Capsule())
    }
    func makeBody(configuration: Configuration) -> some View {
        let palette = DeskButtonPalette(accent: accent ?? Desk.accent,
                                        accentLight: accentLight ?? Desk.accentLight,
                                        scheme: colorScheme)
        return configuration.label
            .font(.system(size: 19, weight: .bold))
            // The tab pill's palette: the material of the floating bar, a tint of the accent
            // behind it, and the light accent for the label instead of white.
            .foregroundStyle(enabled ? palette.accentLight : Desk.dim)
            .frame(maxWidth: .infinity)
            .frame(height: 58)
            .background {
                if enabled {
                    shape.fill(palette.accent.opacity(0.24))
                        .background(.thinMaterial, in: shape)
                } else {
                    shape.fill(Desk.raised)
                }
            }
            .opacity(configuration.isPressed ? 0.85 : 1)
            .scaleEffect(configuration.isPressed ? 0.97 : 1)
            .animation(reduceMotion ? nil : DeskMotion.press, value: configuration.isPressed)
            .animation(reduceMotion ? nil : DeskMotion.press, value: glow.color)
            // A Mac swap hands the button its new accent as one colour: like the tab
            // pill, the button runs the change on the flight's own curve instead of
            // snapping to it. Keyed on the palette, never on the two `Color`s themselves:
            // a fresh dynamic colour from the same light must not fire the curve — and
            // with it whatever layout the button changes in that update.
            .animation(DeskMotion.gated(DeskMotion.switchFly, reduceMotion: reduceMotion), value: palette)
            .onChange(of: configuration.isPressed) { _, down in press?(down) }
    }
}

/// The Desk's motion: springs that answer a hand, and nothing else moving on its own.
/// Reduce Motion drops every one of these; what is left is the change itself.
enum DeskMotion {
    /// A change the interface made on its own, arriving once: cards, notices, the hero.
    static var appear: Animation { .spring(duration: 0.45, bounce: 0.18) }
    /// A page arriving on a tab switch: a spring with no bounce. The shared `appear`
    /// overshoots it — the page is the whole window, scaled from 98% anchored at the
    /// top, and the few points its bounce carried past the page's own bounds were cut
    /// by the window's lower edge for a moment. Still a spring, and the one the
    /// title's blur takes (`DeskTitleBlur(active:)`), so the two resolve together.
    static var arrive: Animation { .spring(duration: 0.42, bounce: 0) }
    /// The pages' arrival on a close: the tab switch's settle on the zoom's own 0.32 s, so
    /// the page settles as the preview shrinks home into the hero, completing with the
    /// landing instead of trailing after it.
    static var closeArrive: Animation { .spring(duration: 0.32, bounce: 0) }
    /// Something answered a press or a toggle: quick, with a little give.
    static var press: Animation { .spring(.snappy, blendDuration: 0.08) }
    /// A panel the user asked for or dismissed: the screen's own furniture moving over.
    static var panel: Animation { .spring(duration: 0.4, bounce: 0.16) }
    /// A notice popping out to ask — the shut-down question out of its pressed button: a
    /// spring with a real bounce, so the card pops past its own size and lands back at it.
    static var bounce: Animation { .spring(duration: 0.5, bounce: 0.4) }
    /// The Home page's Mac swapping for another: deeper, so the blur has room to read.
    static var swap: Animation { .spring(duration: 0.55, bounce: 0.12) }
    /// A card taking the finger: it gives under it and holds for as long as it is held.
    static var pressDown: Animation { .spring(duration: 0.3, bounce: 0.08) }
    /// Letting it go: the same give, shorter.
    static var pressUp: Animation { .spring(duration: 0.2, bounce: 0.14) }
    /// A figure or a bar moving to its next value: a short ease-out, no bounce. It is
    /// going to a known place, and many of them arrive one after another.
    static var glide: Animation { .easeOut(duration: 0.3) }
    /// A page's title pinning to its smaller place, or coming back to its rest: a quick
    /// spring with no bounce, 0.22 s instead of the 0.3 s ease it took before — it leaves
    /// at once and lands soft, so the pin reads as one motion of the title, its header and
    /// its edges rather than a late settle.
    static var pin: Animation { .spring(duration: 0.22, bounce: 0) }
    /// A screen arriving or leaving over the blur: an ease-out, no bounce, so the
    /// page behind is never left moving in the wrong direction.
    static var enter: Animation { .easeOut(duration: 0.35) }
    /// The same, shorter, for a screen leaving.
    static var leave: Animation { .easeOut(duration: 0.3) }
    /// The start's and close's zoom, and the scroll edge behind it: one sharp ease-in-out,
    /// no bounce, over 0.32 s — slow for its first 0.13 s, quick through the middle, and
    /// slow to its end (the curve steep in the middle, flat at either end).
    static var zoom: Animation { .timingCurve(0.7, 0, 0.3, 1, duration: 0.32) }
    /// The preview giving inward at the start or close, and the session veil fading: an
    /// ease-out over 0.2 s — it moves from the first frame and glides to rest at the
    /// bottom, where the straight 0.3 s run stopped dead at its 7% and read as a stiff
    /// flinch. The bounce itself is lighter now: 3% inward (`zoomBounce`'s 0.97).
    static var give: Animation { .easeOut(duration: 0.2) }
    /// The preview coming back to full size after that give: the bounce's rise on the same
    /// ease-out over 0.2 s — off the bottom at once and landing soft, where the sharp
    /// spring curve held still, then jumped and stopped hard.
    static var recover: Animation { .easeOut(duration: 0.2) }
    /// A page leaving on a tab switch, and the session veil's short fade: an ease-out
    /// so the leaving page is never slow to start.
    static var dismiss: Animation { .easeOut(duration: 0.2) }
    /// The typing loupe leaving as the keyboard minimizes: an ease-out over 0.15 s — quicker
    /// than the keyboard's own hide — so the loupe is gone as the keyboard goes down, never
    /// sitting at the screen's bottom for the last of the panel spring.
    static var loupeOut: Animation { .easeOut(duration: 0.15) }
    /// One Mac handing the hero to another: the incoming Mac's picture flies from its row
    /// up into the hero slot while the outgoing one sinks back into the row it now owns.
    /// An ease, not a spring: the two pictures cross, and neither may overshoot the slot
    /// it is landing in.
    static var switchFly: Animation { .timingCurve(0.32, 0.72, 0.24, 1, duration: 0.55) }
    /// The portrait tools coming out from behind the guest display (and hiding back
    /// behind it): a slide first, a scale-up second. One animation for the pair of
    /// them — the slide and the scale are both functions of the same progress in
    /// `SessionToolsRise`, so they cannot be given different curves directly — but
    /// the curve itself is biased late: its middle sits well below a linear
    /// midpoint, so at halfway the row is still down near its starting size and
    /// has largely finished its travel, and only then grows to full size as it
    /// lands. The movement keeps the same general speed throughout; what changes
    /// is when the scale happens — late, instead of in step with the slide. A
    /// custom curve via `timingCurve` (fast start, long tail) rather than a plain
    /// ease-in-out, which at its midpoint is still at 50%.
    static var toolsRise: Animation { .timingCurve(0.16, 0.84, 0.30, 1, duration: 0.4) }
    /// What each of these becomes when the user asked for less motion.
    static func gated(_ animation: Animation, reduceMotion: Bool) -> Animation? { reduceMotion ? nil : animation }
}

/// One half of the Home page's Mac swap: what a block looks like while it is not the
/// shown Mac (faded away, a touch smaller) and what it looks like as the shown one.
struct MacSwapFade: ViewModifier {
    let active: Bool
    func body(content: Content) -> some View {
        content
            .opacity(active ? 0 : 1)
            .scaleEffect(active ? 0.96 : 1)
    }
}

extension AnyTransition {
    /// The shown Mac swapping for another: the old one fades away, the new one fades into
    /// place, a touch smaller — no blur, which smeared the picture in its last frames.
    static var macSwap: AnyTransition {
        .modifier(active: MacSwapFade(active: true), identity: MacSwapFade(active: false))
    }

    /// The portrait tools rising out from behind the guest display (and hiding back
    /// behind it): one progress drives both the slide and the scale, so they cannot
    /// drift apart, but each is shaped differently from that progress — the slide
    /// eases in-out (its speed is the same throughout, decelerating only as it
    /// lands), while the scale is held back (progress squared, so at the midpoint
    /// it has travelled only a quarter of its growth) and then grows late, in the
    /// second half, up to full size. A slide first, a scale-up second, from a
    /// single animation.
    static var toolsRise: AnyTransition {
        .modifier(active: SessionToolsRise(active: true), identity: SessionToolsRise(active: false))
    }

    /// A title arriving or leaving as a swap moves the rows around: the same modifier
    /// the progress form drives (`deskTitleBlur`), as a transition. The forms:
    /// `active` is the hidden state — `DeskTitleBlur(active:)` means *clear* when true
    /// (it is the page-title form) — so the transition's identity, the state a settled
    /// row renders in forever, must be `active: true`. The forms the other way round
    /// settled every row they touched into permanent invisibility.
    ///
    /// Not used by the home page's minimized rows: a transition covers the whole subtree,
    /// so on a row it blurred the row's picture along with its words. A row's words take
    /// the blur from the progress form itself, which now carries its own animation.
    static var deskTitle: AnyTransition {
        .modifier(active: DeskTitleBlur(active: false), identity: DeskTitleBlur(active: true))
    }

    /// A card settling into its place as the one before it gives way: a fade with a small
    /// scale, on the page's own settle (`DeskMotion.appear`). The card leaving goes with
    /// a fade alone, so the page beneath it is never seen to slide out.
    ///
    /// Nothing is slid: an offset from below drew the card past the bottom of the place
    /// it was given, where the page clips it — the bottom of the screen missing for a
    /// moment — and an offset from above did the same to its top. Drawn smaller about
    /// its centre, the card stays inside its place on every side.
    static var deskRise: AnyTransition {
        .asymmetric(
            insertion: .modifier(active: DeskRise(active: true), identity: DeskRise(active: false)),
            removal: .opacity)
    }

    /// A notice arriving out of focus, the way a search opens: larger and blurred before
    /// it is seen, shrinking to its own size as it sharpens. It leaves the same way back —
    /// larger again and blurred as it fades, the reverse of its arrival.
    static var deskFocus: AnyTransition {
        .modifier(active: DeskFocus(active: true), identity: DeskFocus(active: false))
    }
}

/// One half of a notice coming into focus as it arrives: `active` is the hidden state —
/// larger than its place (1.25) and blurred, transparent — and identity the shown one, at
/// its own size and sharp.
struct DeskFocus: ViewModifier {
    let active: Bool
    func body(content: Content) -> some View {
        content
            .opacity(active ? 0 : 1)
            .scaleEffect(active ? 1.25 : 1)
            .blur(radius: active ? 16 : 0)
    }
}

/// One half of a card settling into its place: `active` is the hidden state — a little
/// smaller and transparent — and identity the shown one.
struct DeskRise: ViewModifier {
    let active: Bool
    func body(content: Content) -> some View {
        content
            .opacity(active ? 0 : 1)
            .scaleEffect(active ? 0.96 : 1)
    }
}

/// One half of the portrait tools' rise from behind the guest display: `active` is
/// the hidden state — slid up wholly *behind* the screen (the row sits 64 points
/// below the display's bottom edge in its rest, so 84 points of offset put all of
/// it, plus margin, inside the screen the cut-out hides) — and identity the
/// shown one. The travel is downward, out from under the screen's bottom edge: the
/// cut-out does the hiding, not a fade. The scale rides the progress's square, so
/// it stays small through the first half of the travel and grows late
/// (`toolsRise`'s curve biases the progress itself the same way), anchored at the
/// top so the emerging edge stays on the screen's bottom line. The transition
/// rides the row's own bounds: the row carries it, and the window-sized plate it
/// travels over holds the cut-out still (`uprightControls`).
struct SessionToolsRise: ViewModifier {
    let active: Bool
    func body(content: Content) -> some View {
        let t = active ? 0.0 : 1.0
        let slide = -84.0 * (1 - t)
        let grow = t * t
        return content
            .offset(y: slide)
            .scaleEffect(0.9 + 0.1 * grow, anchor: .top)
    }
}

/// A session control floating over the Mac's screen: it gives under the finger, and a single
/// tap holds that give long enough to be seen instead of passing too fast to draw.
struct DeskToolButtonStyle: ButtonStyle {
    func makeBody(configuration: Configuration) -> some View {
        DeskToolButtonBody(configuration: configuration)
    }
}

/// One tool button's give: down as soon as the finger lands, and held down to `minimumGive`
/// even when the tap lifts sooner, then let go on `DeskMotion.press` as a press is.
private struct DeskToolButtonBody: View {
    let configuration: ButtonStyleConfiguration
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @State private var give = false
    @State private var downAt = Date.distantPast
    @State private var releaseToken = 0

    /// The shortest give a tap gets: a finger does not stay down long enough for the spring's
    /// dip to read, so the down state is kept at least this long before it lets go.
    private static let minimumGive: TimeInterval = 0.15

    var body: some View {
        configuration.label
            .scaleEffect(give ? 0.86 : 1)
            .opacity(give ? 0.75 : 1)
            .animation(reduceMotion ? nil : DeskMotion.press, value: give)
            .onChange(of: configuration.isPressed, initial: true) { _, pressed in
                if pressed {
                    releaseToken += 1
                    downAt = Date()
                    give = true
                } else if give {
                    let remaining = Self.minimumGive - Date().timeIntervalSince(downAt)
                    releaseToken += 1
                    if remaining > 0 {
                        let token = releaseToken
                        DispatchQueue.main.asyncAfter(deadline: .now() + remaining) {
                            guard token == releaseToken else { return }
                            give = false
                        }
                    } else {
                        give = false
                    }
                }
            }
    }
}

/// The wheel that keeps turning while the app itself is held still: UIKit's spinner runs on
/// the render server, where SwiftUI's is driven by the app — and the debugger attaching for
/// JIT stops the app's own threads, which would freeze a SwiftUI spinner with everything else.
struct ActivityWheel: UIViewRepresentable {
    func makeUIView(context: Context) -> UIActivityIndicatorView {
        let wheel = UIActivityIndicatorView(style: .large)
        // The overlay is always dark now (StatusOverlay sets the dark appearance), and a
        // plain indicator over the wash stays white in either app appearance.
        wheel.color = .white
        wheel.hidesWhenStopped = false
        wheel.startAnimating()
        return wheel
    }

    func updateUIView(_ wheel: UIActivityIndicatorView, context: Context) {}
}

/// The full-screen status the JIT walkthrough and a starting Mac share: a dark wash over the
/// page blurred beneath it, then the wheel — or, where the thing waited on failed, a danger
/// sign in its place, or, where it is done, a checkmark in the wheel's — over a large light
/// line and a smaller one under it, close by. Sized like the setup screens' own lines: 34
/// point header, 17 point subtext.
struct StatusOverlay: View {
    var danger = false
    var title: String
    /// The title's own type: the boot's veil takes a smaller, heavier one than the setup
    /// screens' 34 point heading.
    var titleFont: Font = .system(size: 34, weight: .medium)
    var subtext: String? = nil
    /// JIT is on: a checkmark in the wheel's place, and the description is gone
    /// (`subtext` nil), so the line stands alone until the screen leaves.
    var done = false
    /// A token the caller bumps as it brings the overlay in: the held lines are let go
    /// at once, so the lines it arrives with are drawn directly — never swapped in from
    /// the ones it sat hidden with (a placeholder's, or the last run's).
    var reset = 0
    /// How far the stack sits above the middle. Every caller at rest leaves this at 0,
    /// centred; it exists for a caller that must clear something in the centre.
    var lift: CGFloat = 0
    /// Buttons under the status lines, in the overlay's own stack: a caller that has
    /// something to do about what happened (share the log, close) passes them here, so
    /// they centre with the lines they belong to instead of being positioned apart.
    var buttons: () -> AnyView = { AnyView(EmptyView()) }
    /// How far the content has come in: 1 at rest. The wash is uniform and never scales,
    /// so it stays full-screen while what rides on it — the wheel or the sign, the lines,
    /// the buttons — comes up from below full size (see `JITStatusOverlay`).
    var contentScale: CGFloat = 1
    /// The guest display's rectangle in the overlay's own space, when the content belongs
    /// to the guest device rather than to the window (a session's boot and error veils):
    /// the content centres in it and scales by its width against the window's, so turning
    /// the device, or moving or shrinking the display for the keyboard, carries the
    /// content with it at the size the display is drawn. Nil: the window's middle, at
    /// `contentScale`.
    var contentFrame: CGRect? = nil
    /// The lines on show: while the status changes, the old lines blur out completely
    /// first, and the new ones appear only once they are gone — never both at once, one
    /// fading in while the other fades out — and the description and the symbol swap
    /// with the title, as one: a phase that changes them never shows the old
    /// description or wheel under the new title, and one that keeps the description
    /// leaves it with the old title and brings it back with the new. Nil at first, the
    /// current lines.
    @State private var visible: StatusLines?
    /// The lines' own opacity: 1 standing, 0 fully gone. The swap waits for this to
    /// reach 0 before it changes the words, so the old lines are completely gone
    /// before the new appear.
    @State private var linesOpacity: Double = 1
    @State private var linesSwap: Task<Void, Never>?

    /// The overlay's two lines and its symbol as one value: a change to any of them —
    /// the title, the description or `done` — is one change, so they swap together and
    /// one blur runs over all of them.
    private struct StatusLines: Equatable {
        var title: String
        var subtext: String?
        var done: Bool
    }
    @Environment(\.colorScheme) private var colorScheme
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        GeometryReader { geo in
            // Where the stack sits and how big: on the guest display when the caller named
            // one, the window's middle otherwise.
            let scale = contentScale * (contentFrame.map { $0.width / max(geo.size.width, 1) } ?? 1)
            let dx = contentFrame.map { $0.midX - geo.size.width / 2 } ?? 0
            let dy = (contentFrame.map { $0.midY - geo.size.height / 2 } ?? 0) - lift
            // Sized to the window *now*, not to whatever the proposed size was when
            // this view was laid out: a rotation mid-load hands the overlay a new
            // window, and a wash sized by the old proposal is stranded covering half
            // the new one — the JIT starting screen breaking on rotate. Sizing to
            // `geo.size` (and centring the stack in it) re-measures with the rotation,
            // wherever the overlay sits in the tree.
            ZStack {
                // A light page under the wash leaves grey behind black text: light mode takes a
                // deeper wash, and the overlay always draws with the dark appearance's colours.
                Color.black.opacity(colorScheme == .dark ? 0.45 : 0.8)
                    .frame(width: geo.size.width, height: geo.size.height)
                VStack(spacing: 24) {
                    let lines = visible ?? StatusLines(title: title, subtext: subtext, done: done)
                    Group {
                        if danger {
                            Image(systemName: "exclamationmark.triangle.fill")
                                .font(.system(size: 42, weight: .semibold))
                                .foregroundStyle(Color(red: 1, green: 0.8, blue: 0.25))
                        } else if lines.done {
                            Image(systemName: "checkmark.circle.fill")
                                .font(.system(size: 42, weight: .semibold))
                                .foregroundStyle(Desk.good)
                        } else {
                            ActivityWheel()
                        }
                    }
                    // The symbol rides the lines' own swap: the wheel blurs out with the
                    // old lines and the checkmark blurs in with the new, on the same
                    // progress — never popped in at once ahead of the words.
                    .blur(radius: reduceMotion ? 0 : 12 * (1 - linesOpacity))
                    .opacity(linesOpacity)
                    VStack(spacing: 9) {
                        // A status that changes as the work moves on ("Waiting for the
                        // helper to attach…" once the helper has started) blurs its old
                        // lines out completely first, then blurs the new ones in once
                        // they are gone — never both on screen at once, one fading in
                        // while the other fades out. The description is the title's own
                        // pair, on the same blur and progress: a phase that changes both
                        // never shows the old description under the new title, and one
                        // that keeps it leaves it with the old title and brings it back
                        // with the new. The old lines are held (`visible`) for the swap,
                        // so the same words are never drawn twice.
                        Text(lines.title)
                            .font(titleFont)
                            .foregroundStyle(Desk.text)
                            .multilineTextAlignment(.center)
                            .blur(radius: reduceMotion ? 0 : 12 * (1 - linesOpacity))
                            .opacity(linesOpacity)
                        if let subtext = lines.subtext {
                            Text(subtext)
                                .font(.system(size: 17))
                                // A white overlay at 70%, not the page's grey: over the wash the
                                // line should read as a dimmed copy of the title.
                                .foregroundStyle(.white.opacity(0.7))
                                .multilineTextAlignment(.center)
                                .blur(radius: reduceMotion ? 0 : 12 * (1 - linesOpacity))
                                .opacity(linesOpacity)
                        }
                    }
                    .onChange(of: StatusLines(title: title, subtext: subtext, done: done)) { old, new in
                        linesSwap?.cancel()
                        visible = visible ?? old
                        linesOpacity = 1
                        guard !reduceMotion else {
                            visible = new
                            linesOpacity = 1
                            return
                        }
                        withAnimation(DeskMotion.leave) { linesOpacity = 0 }
                        linesSwap = Task { @MainActor in
                            // The old lines' blur-out is 0.3 s; they are fully gone
                            // (opacity 0) before the new pair takes their place and
                            // fades in over the next 0.35 s.
                            try? await Task.sleep(nanoseconds: 300_000_000)
                            guard !Task.isCancelled else { return }
                            visible = new
                            linesOpacity = 0
                            withAnimation(DeskMotion.enter) { linesOpacity = 1 }
                        }
                    }
                    // The overlay is arriving: whatever pair the swap above just held
                    // is let go, so the lines it comes in with are the ones on screen
                    // at once. Run after the swap above in the same update, it undoes
                    // its hold.
                    .onChange(of: reset) { _, _ in
                        linesSwap?.cancel()
                        visible = nil
                        linesOpacity = 1
                    }
                    .onDisappear { linesSwap?.cancel() }
                    buttons()
                }
                .padding(.horizontal, 40)
                .frame(width: geo.size.width, height: geo.size.height)
                // About the frame's centre first — the stack is centred in it — then
                // moved onto its mark: scaling before the move keeps size and place
                // apart, so a display the keyboard has moved up is not also pulled about
                // the window's middle.
                .scaleEffect(scale)
                .offset(x: dx, y: dy)
            }
            .frame(width: geo.size.width, height: geo.size.height)
        }
        .environment(\.colorScheme, .dark)
        // The wash covers the status bar and home-indicator strips too: kept in the safe
        // area, it left those strips at the page's own black while the rest was dimmed.
        .ignoresSafeArea()
    }
}

/// The JIT screen while JIT is being turned on: `StatusOverlay` over the blurred page,
/// with its content — the wheel, or a checkmark once JIT is on, and the two lines —
/// scaling up as it arrives and back down and away as it leaves. The wash itself never
/// scales: it only fades, so it stays full-screen all the while. Mounted for good and
/// driven by `busy`, so the arrival and the leave both have a screen to play on, and a
/// status that changes while it stands swaps by the overlay's own blur — the title and
/// the description together.
///
/// The reveal is one progress the body reads — 0 hidden, 1 standing — not two flags a
/// task stepped through. A task's wait was cancelled the moment the view was rebuilt for
/// its own change (the screen appearing), and the arrival stopped half way with nothing
/// on screen. The opacity and the scale are the animatable ones, so they run from their
/// old values to their new ones with no task to outlive.
struct JITStatusOverlay: View {
    let busy: Bool
    let title: String
    let subtext: String?
    /// JIT is on: the wheel swaps for a checkmark (`StatusOverlay.done`).
    let done: Bool
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    /// How far the screen is in: 0 hidden, 1 standing.
    @State private var shown: Double = 0
    /// Bumped each time the screen comes in: `StatusOverlay` lets its held lines go at
    /// once, so the lines it arrives with are drawn directly, never swapped in from the
    /// ones it sat hidden with — that swap read as a ghost step ahead of the first, and
    /// then as the last run's description under the new step's title.
    @State private var arrival = 0

    var body: some View {
        StatusOverlay(title: title, subtext: subtext, done: done, reset: arrival,
                      contentScale: reduceMotion ? 1 : 0.9 + 0.1 * shown)
            .opacity(shown)
            .allowsHitTesting(busy)
            .accessibilityHidden(!busy)
            // The screen's own coming and going, on its progress: arriving it eases
            // out, leaving it eases in. Reduce Motion takes the run out and the screen
            // is simply there, or simply gone.
            .animation(reduceMotion ? nil : busy ? DeskMotion.enter : DeskMotion.leave,
                       value: shown)
            .onChange(of: busy, initial: true) { _, on in
                if on { arrival += 1 }
                shown = on ? 1 : 0
            }
    }
}

/// Labelled the way the page's other headings are. A block's heading carries the block's
/// own symbol at its left, so a page of cards reads as a list of named things rather than
/// bare captions.
struct DeskHeading: View {
    let title: String
    let symbol: String?
    init(_ title: String, symbol: String? = nil) {
        self.title = title
        self.symbol = symbol
    }
    var body: some View {
        HStack(spacing: 6) {
            if let symbol {
                Image(systemName: symbol)
                    .font(.system(size: 13, weight: .semibold))
                    .foregroundStyle(Desk.dim)
            }
            Text(title)
                .font(.system(size: 14, weight: .semibold))
                .foregroundStyle(Desk.dim)
        }
        .padding(.horizontal, 18)
        .padding(.top, 18)
        .padding(.bottom, 12)
        .frame(maxWidth: .infinity, alignment: .leading)
    }
}

/// A page's title, drawn as content rather than carried by the navigation bar: the bar
/// stays empty (inline, no text), which is what keeps scrolling from drawing its slab.
/// It is laid out exactly as the home page's title is, so every page's title starts at
/// the same height: a leading 8 on the page's own 16, and no padding above it.
///
/// The title itself is drawn by the root (`pageTitle` in `RootView`): it reports its text and
/// scroll offset through `DeskTitlePlaceholder`, so the root can shrink and pin it under the
/// tabs while the content above scrolls away. The placeholder keeps the layout space here.
struct DeskTitle: View {
    let title: String
    let key: String
    init(_ title: String, key: String = "") {
        self.title = title
        self.key = key
    }
    var body: some View {
        Text(title)
            .font(.system(.largeTitle, design: .rounded, weight: .bold))
            .foregroundStyle(Desk.text)
            .padding(.leading, 8)
            .frame(maxWidth: .infinity, alignment: .leading)
            .modifier(DeskTitlePlaceholder(key: key, title: title))
    }
}

/// What a tab page's title reports to the root: its words and how far the page has scrolled,
/// measured from the title's own place here (`pageTop`) relative to the page's scroll view.
struct DeskPageTitleState: Equatable {
    var title: String = ""
    var offset: CGFloat = 0
}

struct DeskPageTitleKey: PreferenceKey {
    static var defaultValue: [String: DeskPageTitleState] = [:]
    static func reduce(value: inout [String: DeskPageTitleState],
                       nextValue: () -> [String: DeskPageTitleState]) {
        value.merge(nextValue()) { _, new in new }
    }
}

/// How far the page title has collapsed: 0 at its rest place, 1 pinned at the top. The Home
/// page reads it so the version and JIT badge beside the title blur out as the title pins.
private struct DeskTitleCollapsedKey: EnvironmentKey {
    static let defaultValue: CGFloat = 0
}

extension EnvironmentValues {
    var deskTitleCollapsed: CGFloat {
        get { self[DeskTitleCollapsedKey.self] }
        set { self[DeskTitleCollapsedKey.self] = newValue }
    }

    /// The title's own scale: over 1 while the page overscrolls down (the title grows with
    /// its header, up to 1.25× at most), 1 at rest, below 1 as it shrinks to its pinned 49%.
    /// The Home page reads it so the whole header around the title — the title, version and
    /// JIT badge — scales as one and blurs out as it pins.
    var deskTitleScale: CGFloat {
        get { self[DeskTitleScaleKey.self] }
        set { self[DeskTitleScaleKey.self] = newValue }
    }
}

private struct DeskTitleScaleKey: EnvironmentKey {
    static let defaultValue: CGFloat = 1
}

private struct DeskPageRestingKey: EnvironmentKey {
    static let defaultValue: Bool = true
}

extension EnvironmentValues {
    /// Whether the page a view sits on is at its rest scale and visible. The page scales
    /// for a session's sake — the settle's hold, the flights' 0.96 — and a scroll reading
    /// taken mid-scale is a phantom: it pins the title and grows the header while the
    /// page is flying. The header reads only at rest.
    var deskPageResting: Bool {
        get { self[DeskPageRestingKey.self] }
        set { self[DeskPageRestingKey.self] = newValue }
    }
}

/// Measures the page's header around its title for the root: the title alone on Install and
/// Settings, the title with the version and JIT badge on Home. While the page overscrolls, the
/// page scales that whole header as one piece around its bottom-left, and the root scales the
/// title it draws from the same bottom anchor — this height is what lifts it there — so the
/// title, version and badge grow upward together instead of each scaling on its own and the
/// title running down over the version beside it.
struct DeskTitleBlockKey: PreferenceKey {
    static var defaultValue: [String: CGFloat] = [:]
    static func reduce(value: inout [String: CGFloat], nextValue: () -> [String: CGFloat]) {
        value.merge(nextValue()) { _, new in new }
    }
}

/// Measures the page title's drawn size (large, unscaled) for the root: its centre is where the
/// title settles once pinned, so centring never guesses at its width.
struct DeskTitleSizeKey: PreferenceKey {
    static var defaultValue: CGSize = .zero
    static func reduce(value: inout CGSize, nextValue: () -> CGSize) {
        let next = nextValue()
        if next.width > 0 { value = next }
    }
}

/// Hides the content title and reports it to the root: the same title is drawn there, pinned
/// under the tabs and shrunk as the page scrolls. The view keeps its layout space, so the cards
/// under it stay where they were and the page scrolls exactly as before.
struct DeskTitlePlaceholder: ViewModifier {
    let key: String
    let title: String

    @ViewBuilder func body(content: Content) -> some View {
        if key.isEmpty {
            content
        } else {
            content
                .opacity(0)
                .accessibilityHidden(true)
                .background {
                    GeometryReader { geo in
                        let y = geo.frame(in: .named("page scroll")).minY
                        Color.clear.preference(key: DeskPageTitleKey.self,
                                               value: [key: DeskPageTitleState(title: title,
                                                                               offset: Desk.reportedTitleOffset(Desk.pageTop - y))])
                    }
                }
        }
    }
}

extension View {
    /// Reports a title already laid out in the page's own header (the Home page's Henge title)
    /// to the root, and hides the copy here. Its space stays, so the header's other controls
    /// keep their places beside it.
    func deskPageTitle(key: String, title: String) -> some View {
        modifier(DeskTitlePlaceholder(key: key, title: title))
    }
}

/// What a scrolling title reports to itself: where it sits in its page's scroll space
/// (`y`), the width of its column, and the title's own drawn size. Partial values merge, so
/// the placeholder's report and the drawn title's size arrive together.
private struct DeskSubtitleInfo: Equatable {
    var y: CGFloat?
    /// The same view's place in the window: beside `y`, it gives the scroll space's own
    /// origin — the chrome above the scroll view — which the pinned line is carried by.
    var globalY: CGFloat?
    var width: CGFloat = 0
    var size: CGSize = .zero
}

private struct DeskSubtitleKey: PreferenceKey {
    static var defaultValue: [String: DeskSubtitleInfo] = [:]
    static func reduce(value: inout [String: DeskSubtitleInfo],
                       nextValue: () -> [String: DeskSubtitleInfo]) {
        for (key, next) in nextValue() {
            var kept = value[key] ?? DeskSubtitleInfo()
            if let y = next.y { kept.y = y }
            if let globalY = next.globalY { kept.globalY = globalY }
            if next.width > 0 { kept.width = next.width }
            if next.size.width > 0 { kept.size = next.size }
            value[key] = kept
        }
    }
}

/// A pushed page's title (Machine settings, Engine settings, Keyboard, the session's
/// Details): it pins and shrinks under its bar as the page scrolls, centred like the tab
/// pages' title, and grows upward when the page overscrolls past its top. The tab pages'
/// titles are drawn by the root over the pages; these pages live in their own navigation
/// stacks and over the session, where the root's title never reaches, so this draws its own.
/// The page's scroll view names its scroll space "page scroll" (`coordinateSpace`), which is
/// where this reads the scroll from.
struct DeskSubtitle: View {
    let title: String
    let key: String
    /// The tab key this title reports its pinned state under for the root: the tab
    /// pages pass their own key, so the root knows a mini title is pinned and can draw
    /// it above a start's preview while the page below keeps it under the preview.
    let reportKey: String?
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    /// How far the page has scrolled from the title's rest place: negative while the page
    /// overscrolls down past its top, 0 at rest, positive under the page's bar.
    @State private var scroll: CGFloat = 0
    /// Where the title rests in the page's scroll space, read on its first layout: the
    /// scroll is measured against it, so a bar's inset above the page never counts as a
    /// scroll of its own.
    @State private var rest: CGFloat?
    /// The page's scroll space's own origin in the window: what sits above the scroll
    /// view — the safe top alone on the tab pages, the safe top plus the bar on the pushed
    /// pages and the session's Details. Both frames move with the scroll by the same
    /// amount, so their difference is the origin at any scroll position.
    @State private var origin: CGFloat?
    /// The width of the title's column, and the title's own drawn size (large, unscaled):
    /// its centre is where it settles once pinned.
    @State private var width: CGFloat = 0
    @State private var titleSize: CGSize = .zero
    /// Whether the page has scrolled past the pin threshold: false at rest, true once past
    /// `Desk.subtitlePinThreshold`. Eased with the pin spring, never tracking the scroll.
    @State private var pinned = false

    private let font = Font.system(.largeTitle, design: .rounded, weight: .bold)

    /// How far the title travels to its pinned place: `Desk.subtitleCollapse` for the tab
    /// and pushed pages (30 points on iPad, 8 on a phone) — only until the rest place is
    /// measured. From then on every title travels down to the one line all of them pin
    /// on, `Desk.titlePinnedTop` above the safe top, carried past whatever chrome sits
    /// above the page's own scroll view: a bar on the pushed pages and the session's
    /// Details, however tall the system draws it, nothing on the tab pages, whose scroll
    /// view starts at the safe top itself. A title never travels above its scroll view's
    /// own top edge.
    let travel: CGFloat
    /// How far the page scrolls before the title pins.
    let threshold: CGFloat
    /// The line, from the page's scroll view's top, the title pins on: passed where the
    /// page pins on its own line instead of the one every page shares — the session's
    /// Details sheet pins up on its Done pill's row (`Desk.detailsPinTop`).
    let pinTo: CGFloat?

    init(_ title: String, key: String, travel: CGFloat = Desk.subtitleCollapse,
         threshold: CGFloat = Desk.subtitlePinThreshold, reportKey: String? = nil,
         pinTo: CGFloat? = nil) {
        self.title = title
        self.key = key
        self.travel = travel
        self.threshold = threshold
        self.reportKey = reportKey
        self.pinTo = pinTo
    }

    /// How far the title is pinned: 0 at rest, 1 once pinned.
    private var collapse: CGFloat { pinned ? 1 : 0 }
    /// The safe top of the window the page lives in: where the tab pages' pinned line is
    /// measured from, and where their scroll views start.
    private var safeTop: CGFloat {
        UIApplication.shared.connectedScenes
            .compactMap { ($0 as? UIWindowScene)?.keyWindow }
            .first?.safeAreaInsets.top ?? 0
    }
    /// How much chrome sits above the page's scroll view: its origin past the safe top —
    /// the bar's height on the pushed pages and the session's Details, nothing on the tab
    /// pages, whose scroll view starts at the safe top itself.
    private var chromeAbove: CGFloat {
        guard let origin else { return 0 }
        return max(origin - safeTop, 0)
    }
    /// Where the pinned title sits in the page's own scroll space. The tab pages' scroll
    /// views start at the safe top itself, so their line is `titlePinnedTop` in; a page
    /// whose scroll view starts under a bar pins tight under that bar, however tall it is
    /// drawn. Carrying the line past the bar by the safe top never fit the session's
    /// Details: its window has no status bar above the bar for the subtraction to take.
    /// A `pinTo` line — from the scroll view's own top — overrides both: the session's
    /// Details sheet pins up on its Done button's row, not on the tab pages' line.
    private var pinnedPlace: CGFloat {
        if let pinTo { return pinTo }
        guard let origin else { return Desk.titlePinnedTop }
        return origin > safeTop + 1 ? 0 : Desk.titlePinnedTop
    }
    /// How far the title travels to its pinned place: from its rest place up to the
    /// pinned place, read once the rest place is known.
    private var travelDistance: CGFloat {
        guard let rest else { return travel }
        return max(rest - pinnedPlace, 0)
    }
    /// The title's own scale: `Desk.titleScale`, the pinned or resting scale, with the
    /// overscroll's growth spread across the whole pull.
    private var scale: CGFloat {
        Desk.titleScale(pinned: pinned, offset: scroll)
    }
    /// Where the drawn title sits: centred as it pins, and held its travel above its
    /// rest place on screen while the page scrolls under it.
    private var offset: CGSize {
        let x = 8 + collapse * ((width - titleSize.width * scale) / 2 - 8)
        let y = pinned ? scroll - travelDistance : 0
        return CGSize(width: x, height: y)
    }

    var body: some View {
        ZStack(alignment: .topLeading) {
            // Keeps the title's place in the page and reports the scroll: pinning draws the
            // title on its own and leaves the page's layout where it was, so the cards under
            // it stay put and only the title moves.
            Text(title)
                .font(font)
                .lineLimit(1)
                .padding(.leading, 8)
                .frame(maxWidth: .infinity, alignment: .leading)
                .opacity(0)
                .accessibilityHidden(true)
                .background {
                    GeometryReader { geo in
                        let y = geo.frame(in: .named("page scroll")).minY
                        Color.clear.preference(key: DeskSubtitleKey.self,
                                               value: [key: DeskSubtitleInfo(y: y,
                                                                             globalY: geo.frame(in: .global).minY,
                                                                             width: geo.size.width)])
                    }
                }
            Text(title)
                .font(font)
                .foregroundStyle(Desk.text)
                .lineLimit(1)
                .fixedSize()
                // A tab page's pinned title is the root's copy above the scroll edge: the
                // handover swaps the two copies' opacity in one frame (its own
                // `transaction`), so one title travels through the pin and the let-go
                // both. A pushed page or the Details sheet keeps its own throughout — no
                // root copy is drawn over them.
                .opacity(reportKey == nil ? 1 : 1 - collapse)
                .transaction { $0.animation = nil }
                .accessibilityHidden(reportKey != nil && collapse > 0.5)
                .background {
                    GeometryReader { geo in
                        Color.clear.preference(key: DeskSubtitleKey.self,
                                               value: [key: DeskSubtitleInfo(size: geo.size)])
                    }
                }
                .scaleEffect(scale, anchor: scroll < 0 ? .bottomLeading : .topLeading)
                .offset(offset)
        }
        .frame(maxWidth: .infinity, alignment: .topLeading)
        // Above the cards under the title: once pinned, they scroll under it.
        .zIndex(1)
        .background {
            if let reportKey {
                Color.clear.preference(key: DeskPageTitleKey.self,
                                       value: [reportKey: DeskPageTitleState(title: title,
                                                                             offset: pinned ? Desk.titleCollapse * Desk.titlePinFraction : 0)])
            }
        }
        .onPreferenceChange(DeskSubtitleKey.self) { info in
            guard let mine = info[key] else { return }
            if mine.width > 0, mine.width != width {
                width = mine.width
                // The column changed width (rotation): the title starts over at rest.
                rest = nil
                scroll = 0
                if pinned {
                    withAnimation(reduceMotion ? nil : DeskMotion.pin) { pinned = false }
                }
            }
            if mine.size.width > 0, mine.size != titleSize { titleSize = mine.size }
            guard let y = mine.y else { return }
            if let globalY = mine.globalY { origin = globalY - y }
            if rest == nil { rest = y }
            guard let base = rest else { return }
            scroll = base - y
            // A page whose scroll view starts under its bar pins when the title has
            // travelled all the way to it — the page's own copy takes over at that exact
            // place, so the handover is one swap, not a jump. The tab pages ease the last
            // half of their travel on the pin spring, as they always did.
            let limit = pinnedPlace == 0 ? travelDistance : min(threshold, travelDistance)
            let pin = scroll >= limit
            if pin != pinned {
                withAnimation(reduceMotion ? nil : DeskMotion.pin) { pinned = pin }
            }
        }
    }
}

/// A page's own top edge and pinned title, layered the way the root layers the tab
/// pages': the page's colour runs from the top down over the scrolling content, and the
/// pinned title draws above it. The page reads the title's folded report itself — an
/// overlay is beside the scroll view, not above it, so a preference never reaches one —
/// and passes the pin in; the title inside the scroll hands over to this copy in one
/// frame at the pin (both at the title's place and size at that moment), and this copy
/// then makes the trip the copy inside the scroll can no longer make: shrinking to the
/// pinned size and centring, on the pin spring. The edge's height eases behind it.
/// Never takes a tap.
struct DeskPageEdge: View {
    let title: String
    /// Whether the page's title has pinned, read by the page from its own title's report.
    let pinned: Bool
    /// The colour the edge dissolves the content into: the page's own on the pushed
    /// pages, the session's Details' wash.
    var tint: Color = Desk.page
    /// Where the pinned title sits in this overlay's own space, from its top: the overlay
    /// hangs on the page's scroll view, and a page whose scroll view starts under a bar
    /// pins just under that bar — its top — while a barless page pins on its own line,
    /// lower than its scroll view's top (the session's Details pins on its Done pill's
    /// row, `Desk.detailsPinTop`). The pushed pages pass nothing: their line is their top.
    var pinnedTop: CGFloat = 0
    /// A full-page backdrop to fade in place of `tint`'s flat colour: the session's Details
    /// passes its blurred, washed Mac, so the edge is the same tinted blur the page draws
    /// behind its content instead of a black band over it. Nil keeps the tint gradient.
    var backdrop: AnyView? = nil
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    /// The edge's own reading of the pin, eased on the pin spring: the copy's handover is
    /// instant, its travel and the edge's growth behind it are not.
    @State private var eased = false
    /// The title's drawn size (large, unscaled): its centred place comes from it.
    @State private var titleSize: CGSize = .zero

    private var height: CGFloat {
        Desk.edgeHeight + (Desk.edgePinnedHeight - Desk.edgeHeight) * (eased ? 1 : 0)
    }

    var body: some View {
        ZStack(alignment: .top) {
            if let backdrop {
                backdrop
                    .mask {
                        LinearGradient(stops: [
                            .init(color: .white.opacity(0.96), location: 0),
                            .init(color: .clear, location: 1),
                        ], startPoint: .top, endPoint: .bottom)
                        .frame(height: height)
                        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .top)
                    }
                    .ignoresSafeArea()
            } else {
                LinearGradient(stops: [
                    .init(color: tint.opacity(0.96), location: 0),
                    .init(color: tint.opacity(0), location: 1),
                ], startPoint: .top, endPoint: .bottom)
                .frame(height: height)
                .frame(maxWidth: .infinity)
                .ignoresSafeArea(edges: .top)
            }
            GeometryReader { geo in
                let column = min(geo.size.width, 680)
                let leading = (geo.size.width - column) / 2 + 24
                let scale = eased ? Desk.titlePinnedScale : 1
                let middle = (geo.size.width - titleSize.width * scale) / 2
                Text(title)
                    .font(.system(.largeTitle, design: .rounded, weight: .bold))
                    .foregroundStyle(Desk.text)
                    .lineLimit(1)
                    .fixedSize()
                    // The handover's own switch, and nothing else: it flips in the same
                    // frame the copy inside the scroll lets go (its own `transaction`),
                    // both at the title's place and size at that moment.
                    .opacity(pinned ? 1 : 0)
                    .transaction { $0.animation = nil }
                    .background {
                        GeometryReader { proxy in
                            Color.clear.preference(key: DeskEdgeTitleSizeKey.self, value: proxy.size)
                        }
                    }
                    .scaleEffect(scale, anchor: .topLeading)
                    .offset(x: leading + (middle - leading) * (eased ? 1 : 0), y: pinnedTop)
                    .accessibilityHidden(true)
            }
            .onPreferenceChange(DeskEdgeTitleSizeKey.self) { size in
                if size.width > 0 { titleSize = size }
            }
        }
        .onChange(of: pinned) { _, on in
            withAnimation(reduceMotion ? nil : DeskMotion.pin) { eased = on }
        }
        .allowsHitTesting(false)
    }
}

/// The pinned copy's title's drawn size, for its centred place in `DeskPageEdge`.
private struct DeskEdgeTitleSizeKey: PreferenceKey {
    static var defaultValue: CGSize = .zero
    static func reduce(value: inout CGSize, nextValue: () -> CGSize) {
        if nextValue().width > 0 { value = nextValue() }
    }
}

/// Calls back the moment a pushed page starts to leave: the navigation stack calls
/// the hosted view controller's `viewWillDisappear` before the pop animation runs,
/// while the page's path binding only changes once the pop has settled. A tab page
/// clears its `pushed` flag there, so its title and scroll edge come back with the
/// page under the closing one instead of appearing only when the transition ends.
struct PageLeaving: UIViewControllerRepresentable {
    let action: () -> Void

    func makeUIViewController(context: Context) -> Controller { Controller(action: action) }
    func updateUIViewController(_ controller: Controller, context: Context) { controller.action = action }

    final class Controller: UIViewController {
        var action: () -> Void

        init(action: @escaping () -> Void) {
            self.action = action
            super.init(nibName: nil, bundle: nil)
        }

        required init?(coder: NSCoder) { fatalError("made in code") }

        override func viewWillDisappear(_ animated: Bool) {
            super.viewWillDisappear(animated)
            // Only a pop removes the page from its parent; a page pushed over it keeps
            // `pushed` set.
            if isMovingFromParent { action() }
        }
    }
}

extension View {
    /// A tab page: it draws its own title, so the bar goes away entirely.
    func deskBarless() -> some View {
        navigationBarTitleDisplayMode(.inline)
            .navigationTitle("")
            .toolbar(.hidden, for: .navigationBar)
    }

    /// A page pushed over a tab page: the bar comes back only as far as it has to, so the
    /// back chevron and the swipe-back gesture keep working, but it carries no title and
    /// draws no background when content scrolls under it.
    func deskClearBar() -> some View {
        navigationBarTitleDisplayMode(.inline)
            .navigationTitle("")
            .toolbar(.visible, for: .navigationBar)
            .toolbarBackground(.hidden, for: .navigationBar)
    }
}

/// A page's title arriving with its tab: it blurs into place instead of only fading with
/// the page under it, and blurs away as the tab leaves. Driven by progress (0 hidden and
/// blurred, 1 clear) so a swap's words can take the same entrance partway through a
/// flight, not only at its start.
///
/// The `active:` form runs on the page's own spring (`DeskMotion.arrive`), the one the
/// page itself is scaled and faded with in `RootView.page(_:_:)` — never on a second,
/// snappier spring of its own. Two springs on one entrance is what made a switching view
/// jiggle between positions before standing still: the title resolving at one speed
/// while the page settled at another, each overshooting on its own bounce. One entrance,
/// one spring. (Titles in *content* — the tab pages' own `DeskTitle` — keep using this
/// same form through `deskTitleBlur(active:)`.)
struct DeskTitleBlur: ViewModifier {
    let progress: Double
    private let form: Form
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    private enum Form { case active, progress }

    init(active: Bool) {
        progress = active ? 1 : 0
        form = .active
    }
    init(progress: Double) {
        self.progress = progress
        form = .progress
    }

    func body(content: Content) -> some View {
        content
            .blur(radius: reduceMotion ? 0 : 12 * (1 - progress))
            .opacity(progress)
            // The page-entrance form (`active:`) rides the page's own appear spring, so
            // title and page settle together; the progress form (a swap's words) rides
            // the flight's own curve, keyed to the progress the flight drives.
            //
            // The progress form used to pass `nil` here, on the reading that a nil
            // animation means "leave it to whoever set the progress". It does not:
            // `.animation(nil, value:)` *disables* the animation for exactly that change.
            // That is why the minimized row's title never blurred in — the flight's
            // animation was stripped one modifier after every transaction restore around
            // the row had put it back. Endpoints included: a run that starts at 0 and
            // lands at 1 has to start blurred and land clear.
            .animation(reduceMotion ? nil : entrance, value: progress)
    }

    /// The animation for this entrance: the page's spring for a tab-title arrival, the
    /// flight's own curve for a swap's progress.
    private var entrance: Animation? {
        switch form {
        case .active: return DeskMotion.arrive
        case .progress: return DeskMotion.switchFly
        }
    }
}

extension View {
    func deskTitleBlur(active: Bool) -> some View { modifier(DeskTitleBlur(active: active)) }

    /// The same entrance at a flight's progress: blurred away at 0, clear at 1.
    func deskTitleBlur(progress: Double) -> some View { modifier(DeskTitleBlur(progress: progress)) }
}

/// A row of a card. Its fill glides to a new fraction rather than jumping to it; Reduce
/// Motion takes the glide out and the bar simply shows the new value.
struct DeskBar: View {
    let fraction: Double
    var height: CGFloat = 8
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    var body: some View {
        GeometryReader { geo in
            ZStack(alignment: .leading) {
                Capsule().fill(Desk.raised)
                Capsule().fill(Desk.accent).frame(width: max(height, geo.size.width * min(max(fraction, 0), 1)))
            }
        }
        .frame(height: height)
        // Keyed on the fraction, never on the width it is drawn at: a rotation re-measures
        // the bar with the fraction unchanged, and the bar must follow the new geometry at
        // once instead of sliding to it.
        .animation(reduceMotion ? nil : DeskMotion.glide, value: fraction)
    }
}

/// The picture of a Mac as it was last seen, kept beside its disk.
enum MacPreview {
    /// How wide a saved picture is. The hero on Home draws it about 650 points wide, so 640 px
    /// stretched on a Retina screen; 1280 carries the same frame at 2× without asking the GPU for
    /// a full-panel read every minute.
    static let previewWidth = 1280

    static func file(for mac: VirtualMac) -> URL { mac.directory.appendingPathComponent("preview.jpg") }

    /// Each Mac's decoded picture, kept: the hero, the row thumbnails, both flights and the
    /// glow read the same UIImage instead of re-reading the 1280-px JPEG off disk on the main
    /// thread for every render. Keyed on the picture's stamp, so a frame a session saved takes
    /// the old one's place. Main-thread only: every reader draws with it.
    private static var images: [UUID: (stamp: TimeInterval, image: UIImage?)] = [:]
    /// Each Mac's picture stamp as last seen: one `attributesOfItem` per Mac per picture
    /// generation instead of one per render. `noteSaved` keeps it current on the writes below.
    private static var stamps: [UUID: TimeInterval] = [:]

    /// The Mac's saved picture, decoded once and shared. A stale stamp decodes again, so a
    /// frame a session saved is drawn the next time it is asked for.
    static func image(for mac: VirtualMac) -> UIImage? {
        let stamp = stamp(for: mac)
        if let hit = images[mac.id], hit.stamp == stamp { return hit.image }
        let image = UIImage(contentsOfFile: file(for: mac).path)
        images[mac.id] = (stamp, image)
        return image
    }

    /// When the preview picture was last written: a session saving a new frame stamps the
    /// file, which is what per-Mac glow tags are keyed on. The stamp is kept after it is
    /// first read, and `noteSaved` refreshes it on a write, so a render asks the disk nothing.
    static func stamp(for mac: VirtualMac) -> TimeInterval {
        if let known = stamps[mac.id] { return known }
        let stamp = fileStamp(for: mac)
        stamps[mac.id] = stamp
        return stamp
    }

    private static func fileStamp(for mac: VirtualMac) -> TimeInterval {
        let attributes = try? FileManager.default.attributesOfItem(atPath: file(for: mac).path)
        return (attributes?[.modificationDate] as? Date)?.timeIntervalSince1970 ?? 0
    }

    /// A picture was rewritten (a session saved a new frame): its stamp read once more, and
    /// the decoded picture dropped, so the next ask hands out the new frame.
    static func noteSaved(_ mac: VirtualMac) {
        stamps[mac.id] = fileStamp(for: mac)
        images.removeValue(forKey: mac.id)
    }

    static func capture(width: Int, height: Int) -> CGImage? {
        guard width > 0, height > 0 else { return nil }
        var pixels = [UInt8](repeating: 0, count: width * height * 4)
        guard henge_vm_snapshot(&pixels, Int32(width), Int32(height)) == 0 else { return nil }
        return image(from: pixels, width: width, height: height)
    }

    /// A close-up of one part of the Mac's screen: `region` is each coordinate 0...1 of
    /// the screen (x, y, width, height), drawn into a width x height picture. The typing
    /// loupe reads only the piece it shows, at the size it draws it, so what is typed is
    /// sharp instead of being cropped out of a thumbnail of the whole screen — and asks
    /// for the screen alone, the guest's pointer left out of the piece.
    static func capture(region: CGRect, width: Int, height: Int, withCursor: Bool = true) -> CGImage? {
        guard width > 0, height > 0 else { return nil }
        var pixels = [UInt8](repeating: 0, count: width * height * 4)
        guard henge_vm_snapshot_region(&pixels, Int32(width), Int32(height),
                                       Double(region.minX), Double(region.minY),
                                       Double(region.width), Double(region.height),
                                       withCursor ? 1 : 0) == 0 else { return nil }
        return image(from: pixels, width: width, height: height)
    }

    private static func image(from pixels: [UInt8], width: Int, height: Int) -> CGImage? {
        guard let provider = CGDataProvider(data: Data(pixels) as CFData) else { return nil }
        let info = CGBitmapInfo(rawValue: CGImageAlphaInfo.noneSkipFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue)
        return CGImage(width: width, height: height, bitsPerComponent: 8, bitsPerPixel: 32, bytesPerRow: width * 4,
                       space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: info, provider: provider, decode: nil,
                       shouldInterpolate: true, intent: .defaultIntent)
    }

    /// Off the main thread.
    static func save(for mac: VirtualMac, aspect: CGFloat? = nil) {
        let shape = aspect ?? mac.aspect
        let url = file(for: mac), width = previewWidth, height = max(1, Int(CGFloat(previewWidth) / shape))
        Task.detached(priority: .utility) {
            write(to: url, width: width, height: height)
            // The new frame's stamp is read once here, so the caches hand it out without
            // a render ever asking the disk.
            Task { @MainActor in MacPreview.noteSaved(mac) }
        }
    }

    /// Before the machine stops, while there is still a screen to read.
    static func saveNow(for mac: VirtualMac, aspect: CGFloat? = nil) {
        let shape = aspect ?? mac.aspect
        write(to: file(for: mac), width: previewWidth, height: max(1, Int(CGFloat(previewWidth) / shape)))
        noteSaved(mac)
    }

    private static func write(to url: URL, width: Int, height: Int) {
        guard let image = capture(width: width, height: height),
              let data = UIImage(cgImage: image).jpegData(compressionQuality: 0.85) else { return }
        try? data.write(to: url, options: .atomic)
        // A frame saved here is the screen as it is now: whoever saves it records its
        // light, so the app's accent follows the Mac while it runs.
        guard let measured = average(colorIn: image) else { return }
        Task { @MainActor in DeskGlow.shared.set(measured) }
    }

    /// The average colour of the saved picture, for the light behind the hero: a yellow wallpaper
    /// casts yellow light, a dark desktop almost none. Read off the downscaled frame on the
    /// thumbnail's own grid, so every pixel counts once.
    static func average(colorIn image: CGImage) -> Color? {
        let step = 16 // a 1280-wide frame averages 80×45 samples: plenty for a blur behind glass
        let smallW = max(1, image.width / step), smallH = max(1, image.height / step)
        var rgb = [UInt8](repeating: 0, count: smallW * smallH * 4)
        guard let context = CGContext(data: &rgb, width: smallW, height: smallH, bitsPerComponent: 8,
                                      bytesPerRow: smallW * 4, space: CGColorSpaceCreateDeviceRGB(),
                                      bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return nil }
        context.interpolationQuality = .medium
        context.draw(image, in: CGRect(x: 0, y: 0, width: smallW, height: smallH))
        var r = 0, g = 0, b = 0, n = 0
        for i in stride(from: 0, to: rgb.count, by: 4) {
            r += Int(rgb[i]); g += Int(rgb[i + 1]); b += Int(rgb[i + 2]); n += 1
        }
        guard n > 0 else { return nil }
        return Color(red: Double(r) / Double(n * 255), green: Double(g) / Double(n * 255), blue: Double(b) / Double(n * 255))
    }

    /// Whether a captured frame is near black through and through: the GPU's surface
    /// mid-change snapshots as one, and the typing loupe keeps its last picture rather
    /// than showing a black popup. Sampled on a coarse grid; a pixel brighter than near
    /// black counts as lit, the same threshold the boot's lit share reads.
    static func isBlack(_ image: CGImage) -> Bool {
        let step = 8
        let w = max(1, image.width / step), h = max(1, image.height / step)
        var rgb = [UInt8](repeating: 0, count: w * h * 4)
        guard let context = CGContext(data: &rgb, width: w, height: h, bitsPerComponent: 8,
                                      bytesPerRow: w * 4, space: CGColorSpaceCreateDeviceRGB(),
                                      bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return false }
        context.interpolationQuality = .medium
        context.draw(image, in: CGRect(x: 0, y: 0, width: w, height: h))
        for i in stride(from: 0, to: rgb.count, by: 4) {
            if max(rgb[i], max(rgb[i + 1], rgb[i + 2])) > 24 { return false }
        }
        return true
    }

    /// How much of the Mac's screen is lit: the share of a small picture of it whose
    /// pixels are brighter than near black. The boot screen — the Apple logo and the
    /// progress bar over black — lights only its own few pixels; the login window fills
    /// the screen with its blurred wallpaper, so the share rises as it appears. The
    /// biometric unlock waits for that before it asks.
    static func litShare(width: Int, height: Int) -> Double? {
        guard width > 0, height > 0, let image = capture(width: width, height: height) else { return nil }
        let w = max(1, image.width), h = max(1, image.height)
        var rgb = [UInt8](repeating: 0, count: w * h * 4)
        guard let context = CGContext(data: &rgb, width: w, height: h, bitsPerComponent: 8,
                                      bytesPerRow: w * 4, space: CGColorSpaceCreateDeviceRGB(),
                                      bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return nil }
        context.interpolationQuality = .medium
        context.draw(image, in: CGRect(x: 0, y: 0, width: w, height: h))
        var lit = 0
        for i in stride(from: 0, to: rgb.count, by: 4) {
            if max(rgb[i], max(rgb[i + 1], rgb[i + 2])) > 24 { lit += 1 }
        }
        return Double(lit) / Double(w * h)
    }
}

/// The black frame round a Mac's picture, worn as the user's own device wears it: a tablet's
/// black border is a heavier share of its face than a phone's, so the picture reads as the
/// screen of the device it sits on rather than a rectangle floating on the page. Measured
/// against the picture's own width, so it holds its proportion wherever the picture is drawn —
/// the hero, a row's thumbnail, the copy that flies between them.
enum PreviewBezel {
    /// The share of the picture's width the black band takes, on this device. A little wider
    /// than it was: the mini device reads as the device it frames, not a hairline round it.
    static var share: CGFloat { Device.isPad ? 0.038 : 0.026 }

    /// The band's width for a picture `width` points wide: the share's measure, a pixel
    /// under it, so the frame reads as the screen's border rather than a slab. The pixel is
    /// absolute, so the band gives up a hair of its proportion on small pictures — floored
    /// at a point, so a row's thumbnail keeps a visible line.
    static func width(for width: CGFloat) -> CGFloat {
        max(width * share - 1 / max(UIScreen.main.scale, 1), 1)
    }

    /// The shape the outer frame takes for a screen of `aspect`: the bezel sits inside the
    /// frame, so the frame is the screen less its band plus the band above and below — the
    /// screen's own shape, not a wider one. The hero, a row's thumbnail and the copy flying
    /// between them all keep it, so the preview inside stays the screen's own aspect. It is
    /// the share's own proportion, and the band is a pixel under it (`width(for:)`), so a
    /// slot sized by this and a frame sized by `height(for:)` sit under a point apart —
    /// under the drawing, nowhere.
    static func outerAspect(for aspect: CGFloat) -> CGFloat {
        let s = share
        return aspect / (1 - 2 * s + 2 * s * aspect)
    }

    /// The frame's height for a picture `width` points wide showing a screen of `aspect`: the
    /// screen's height across the width the band leaves inside, plus the band above and below.
    static func height(for width: CGFloat, aspect: CGFloat) -> CGFloat {
        let band = self.width(for: width)
        return (width - 2 * band) / aspect + 2 * band
    }

    /// The corner a picture `width` points wide wears at its outer edge: the device's own
    /// bezel is inside the frame, so the outer corner is the screen's own corner at the
    /// inner width plus the band round it — concentric with the screen inside, and with the
    /// hero card's corner beyond. The screen is measured against the device's width on its
    /// side — the Mac's picture is the screen landscape, so its width maps to the device's
    /// long side, not the short one it sat on before, which rounded every corner too much.
    /// Both the corner and the size it scales against are decided once at the launch
    /// (`Device.displaySize`): a Stage Manager window resized took the bounds, and the
    /// corner with them.
    ///
    /// Small pictures get a floor: the device's proportion is 1.3 % of the long side, so a
    /// 44-point row thumbnail came out with a corner under two points outside and half a
    /// point inside, which read as a square. Fourteen percent of the width, six points at
    /// most, keeps a thumbnail clearly rounded; by the hero's size the proportion is past
    /// it and the floor never speaks.
    static func corner(for width: CGFloat) -> CGFloat {
        let scale = Device.screenCornerRadius / max(max(Device.displaySize.width, Device.displaySize.height), 1)
        let band = self.width(for: width)
        return max((width - 2 * band) * scale + band, min(width * 0.14, 6))
    }

    /// The glow's spread for a picture `width` points wide: the hero's own glow (a 52-point
    /// blur, padded 24 out) scaled with the picture, from the hero's width down — one at the
    /// hero, a whisper on a row's thumbnail, so the light travels with the picture instead
    /// of standing at a fixed spread around it.
    static func glowScale(for width: CGFloat) -> CGFloat {
        width / max(min(UIScreen.main.bounds.width, 680) - 32 - 28, 1)
    }
}

/// The shape of a Mac's picture: a rounded rectangle whose corner is the device screen's at its
/// own width (`PreviewBezel.corner(for:)`), so the hero, a row's thumbnail and the copy flying
/// between them all wear the device's corners at their size, and the black band drawn inside
/// follows the shape evenly, inside and out.
struct PreviewShape: InsettableShape {
    var inset: CGFloat = 0

    func path(in rect: CGRect) -> Path {
        let corner = max(PreviewBezel.corner(for: rect.width) - inset, 0)
        return RoundedRectangle(cornerRadius: corner, style: .continuous)
            .path(in: rect.insetBy(dx: inset, dy: inset))
    }

    func inset(by amount: CGFloat) -> PreviewShape { PreviewShape(inset: inset + amount) }
}

extension View {
    /// Draws the device's black bezel inside this picture's outer edge: the frame the screen
    /// sits in, its outside the picture's rim and its inside on the screen's rim, sharing
    /// `PreviewShape` so the band runs evenly on both edges. The picture inside is drawn at
    /// the inner size and clipped to the inner corner by its own view (`MacPreviewFrame`).
    func previewBezel() -> some View {
        overlay {
            GeometryReader { proxy in
                PreviewShape()
                    .strokeBorder(Color.black, lineWidth: PreviewBezel.width(for: proxy.size.width))
            }
        }
    }

    /// The bezel at a corner given outright, for a picture already growing to the screen's own
    /// corner of its own accord (see `BootZoom`).
    func previewBezel(cornerRadius: CGFloat) -> some View {
        overlay {
            GeometryReader { proxy in
                RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
                    .strokeBorder(Color.black, lineWidth: PreviewBezel.width(for: proxy.size.width))
            }
        }
    }
}

enum ByteText {
    static func string(_ bytes: Int64) -> String {
        let formatter = ByteCountFormatter()
        formatter.countStyle = .file
        formatter.allowedUnits = [.useGB, .useMB]
        formatter.includesUnit = true
        return formatter.string(fromByteCount: bytes)
    }

    static func string(_ bytes: UInt64) -> String {
        string(Int64(clamping: bytes))
    }

    /// A byte count for display, floored at zero. Views used to spell this ByteText.string(UInt64(max(x, 0))) inline,
    /// and those overloads are what Swift 6's type checker would not solve inside a view expression (it named
    /// MacSettingsView.swift:140); behind a typed helper the view only formats a String.
    static func floored(_ bytes: Int64) -> String { string(bytes < 0 ? 0 : bytes) }
}

/// The names the JIT setup screens (from Husk) use, in Henge's colours. The accent follows
/// the screen's glow, so these answer it rather than keep it.
enum Theme {
    static var accent: Color { Desk.accent }
    static var accentSoft: Color { Desk.accent.opacity(0.18) }
    static var backdrop: Color { Desk.page }
    static var text: Color { Desk.text }
    static var textDim: Color { Desk.dim }
}

extension View {
    /// high: a card raised above the others (a result, an outcome).
    func hengeCard(high: Bool = false) -> some View {
        background(high ? Desk.raised : Desk.card, in: RoundedRectangle(cornerRadius: 22, style: .continuous))
    }
}

/// The one action a screen is for (the JIT setup screens use it).
struct PrimaryButtonStyle: ButtonStyle {
    var enabled = true
    /// The screen's light, observed: the accent follows it, and this button redraws with it.
    @ObservedObject private var glow = DeskGlow.shared
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .font(.system(size: 16, weight: .semibold))
            .foregroundStyle(enabled ? Color.white : Desk.dim)
            .frame(maxWidth: .infinity)
            .padding(.vertical, 15)
            .background(enabled ? Desk.accent : Desk.raised, in: RoundedRectangle(cornerRadius: 15, style: .continuous))
            .opacity(configuration.isPressed ? 0.85 : 1)
            .scaleEffect(configuration.isPressed ? 0.97 : 1)
            .animation(reduceMotion ? nil : DeskMotion.press, value: configuration.isPressed)
            .animation(reduceMotion ? nil : DeskMotion.press, value: glow.color)
    }
}

/// A card that is also a button: it moves a little under the finger.
struct CardButtonStyle: ButtonStyle {
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .scaleEffect(configuration.isPressed ? 0.96 : 1)
            .opacity(configuration.isPressed ? 0.9 : 1)
            .animation(reduceMotion ? nil : DeskMotion.press, value: configuration.isPressed)
    }
}

// MARK: Settings rows
// Shared by Settings and the pages pushed from it (Keyboard, Engine settings), so every
// settings page lays its rows out the same way instead of in a Form's own style.

/// A row that names a value, as a Form's LabeledContent does. The value carries the
/// number swap the rest of the UI's figures take — the Details page's rows tick every
/// second (running time, translated code, network), and the figures roll instead of
/// cutting to the next reading.
struct SettingsValueRow: View {
    let title: String
    let value: String
    /// Whether a new reading rolls off the old one (`numericText`). False while the page
    /// carrying it is still arriving: the Details page's and Settings' readings refresh as
    /// the page opens, and rolled under the page's own arrival spring the numbers danced
    /// before the page settled.
    var rolls = true
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    var body: some View {
        HStack(spacing: 12) {
            Text(title).font(.system(size: 16)).foregroundStyle(Desk.text)
            Spacer(minLength: 8)
            Text(value)
                .font(.system(size: 16))
                .foregroundStyle(Desk.dim)
                .multilineTextAlignment(.trailing)
                .contentTransition(reduceMotion || !rolls ? .identity : .numericText())
                .animation(reduceMotion || !rolls ? nil : DeskMotion.glide, value: value)
        }
        .settingsRow()
    }
}

/// A row that goes somewhere: the same chevron as the Home page's list.
struct SettingsLinkRow: View {
    let title: String

    var body: some View {
        HStack(spacing: 12) {
            Text(title).font(.system(size: 16)).foregroundStyle(Desk.text)
            Spacer(minLength: 8)
            Image(systemName: "chevron.right")
                .font(.system(size: 13, weight: .semibold))
                .foregroundStyle(Desk.faint)
        }
        .settingsRow()
        .contentShape(Rectangle())
    }
}

/// The name above a slider or a segmented picker.
struct SettingsRowTitle: View {
    let text: String
    init(_ text: String) { self.text = text }

    var body: some View {
        Text(text)
            .font(.system(size: 16))
            .foregroundStyle(Desk.text)
    }
}

/// The small print under a row: the same tone and size as the other pages' notes. It sits
/// a little off the line above it too — a note that follows a divider used to touch it.
struct SettingsNote: View {
    let text: String
    init(_ text: String) { self.text = text }

    var body: some View {
        Text(text)
            .font(.system(size: 13))
            .foregroundStyle(Desk.dim)
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(.top, 8)
            .padding(.horizontal, 17)
            .padding(.bottom, 17)
    }
}

struct SettingsDivider: View {
    var body: some View {
        Rectangle().fill(Desk.hairline).frame(height: 0.5)
    }
}

extension View {
    /// One row of a settings card: the 17 points the machine settings' cards pad their
    /// content with, on every side, so the settings rows are padded like those containers.
    func settingsRow() -> some View {
        padding(17)
            .frame(maxWidth: .infinity, alignment: .leading)
    }
}
