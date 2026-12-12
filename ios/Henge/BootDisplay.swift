import SwiftUI
import QuartzCore
import CoreGraphics

/// The Mac's screen, refreshed by the GPU once macOS is up, over black until then. The boot
/// framebuffer and the logo over it are gone: the session's boot veil — the preview scaling
/// up, "Mac is starting", or the danger sign — is SessionView's to draw. Here the screen only
/// fades in when the GPU's first frames land, and drops its last frame when the guest is
/// gone. The session drives those two itself (`watch: false`); the installer's and the
/// external display's screens have no session, so they watch on their own.
struct BootDisplay: View {
    let display: DisplayRouter
    let role: DisplayTargetSelection.Role
    /// The id this view's layer connects to the router under.
    var surface = UUID()
    /// Watching for the frames and the lifecycle here, rather than being driven.
    var watch = true
    /// The GPU has frames: the screen fades in over the black.
    var screenIn = false
    /// The guest is gone: the layer drops its last frame, so the screen is black under the
    /// stopped Mac's card on both the device and the external screens.
    var stopped = false

    @State private var selfIn = false
    @State private var selfStopped = false
    @AppStorage("henge.matchScreenColors") private var matchScreenColors = true
    @AppStorage("henge.display.brightness") private var screenBrightness = 1.0
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    private var shown: Bool { watch ? selfIn : screenIn }
    private var gone: Bool { watch ? selfStopped : stopped }

    var body: some View {
        ZStack {
            Color.black
            if !gone {
                GPUScreen(display: display, role: role, surface: surface,
                          matchScreenColors: matchScreenColors, brightness: screenBrightness)
                    .opacity(shown ? 1 : 0)
                    .allowsHitTesting(false)
            }
        }
        .task { if watch { await watchOwnFrames() } }
    }

    /// The loop the session used to leave to this view: the first frames arrive, a few land,
    /// and the screen fades in; the guest stopping drops the frame. Kept watching the whole
    /// lifecycle, so a restart finds the screen black again.
    private func watchOwnFrames() async {
        var generation = henge_vm_generation()
        var gpuLive = false
        while !Task.isCancelled {
            let next = henge_vm_generation(), state = henge_vm_state()
            if next != generation {
                generation = next
                gpuLive = false
                selfIn = false
            }
            if state == 2 || state == 3 {
                selfStopped = true
                gpuLive = false
            } else {
                selfStopped = false
                if !gpuLive && henge_vm_gpu_frames() > 0 {
                    gpuLive = true
                    if reduceMotion {
                        selfIn = true
                    } else {
                        Task {
                            try? await Task.sleep(nanoseconds: 150_000_000)
                            guard !Task.isCancelled else { return }
                            withAnimation(.easeInOut(duration: 0.7)) { selfIn = true }
                        }
                    }
                }
            }
            try? await Task.sleep(nanoseconds: gpuLive ? 250_000_000 : 100_000_000)
        }
    }
}

/// A layer the engine draws the Mac's frames into, with the GPU, without the main thread.
private struct GPUScreen: UIViewRepresentable {
    let display: DisplayRouter
    let role: DisplayTargetSelection.Role
    let surface: UUID
    let matchScreenColors: Bool
    let brightness: Double
    private static let srgb = CGColorSpace(name: CGColorSpace.sRGB)

    final class Screen: UIView {
        override class var layerClass: AnyClass { CAMetalLayer.self }

        private let id: UUID
        private let display: DisplayRouter
        private let role: DisplayTargetSelection.Role
        private var attached = false
        private var lastSize: CGSize = .zero

        init(display: DisplayRouter, role: DisplayTargetSelection.Role, surface: UUID) {
            self.id = surface
            self.display = display
            self.role = role
            super.init(frame: .zero)
            backgroundColor = .clear
            isOpaque = false
            layer.contentsGravity = .resizeAspect
            layer.isOpaque = false
        }

        required init?(coder: NSCoder) { fatalError("made in code") }

        override func didMoveToWindow() {
            super.didMoveToWindow()
            if window == nil { detach() } else { attachIfReady() }
        }

        override func layoutSubviews() {
            super.layoutSubviews()
            attachIfReady()
        }

        private func attachIfReady() {
            guard let window, bounds.width > 0, bounds.height > 0,
                  let metal = layer as? CAMetalLayer else { return }
            let scale = window.screen.nativeScale
            let scaleChanged = contentScaleFactor != scale
            if scaleChanged { contentScaleFactor = scale }
            if !attached {
                attached = true
                lastSize = bounds.size
                display.connect(id, layer: metal, role: role)
            } else if lastSize != bounds.size || scaleChanged {
                lastSize = bounds.size
                display.refresh(id)
            }
        }

        func detach() {
            guard attached else { return }
            attached = false
            display.disconnect(id)
        }
    }

    private func setColorSpace(_ view: Screen) {
        let metalLayer = view.layer as! CAMetalLayer
        // The guest's display profile is sRGB, and the presenter writes sRGB
        // values. A nil colorspace skips matching on wide-gamut iPad screens.
        metalLayer.colorspace = matchScreenColors ? Self.srgb : nil
        view.alpha = CGFloat(min(max(brightness, 0.4), 1))
    }

    func makeUIView(context: Context) -> Screen {
        if ProcessInfo.processInfo.environment["HV_COLOR_PROBE"] != nil {
            // What the screen itself is, for the colour probe (the engine logs the layer and the frames).
            let s = UIScreen.main
            let gamut = s.traitCollection.displayGamut == .P3 ? "P3" : s.traitCollection.displayGamut == .SRGB ? "sRGB" : "unspecified"
            HengeLog.log("colorprobe", "colorprobe: v=1 src=swift event=screen gamut=\(gamut) scale=\(s.scale) nativeScale=\(s.nativeScale) "
                       + "bounds=\(Int(s.bounds.width))x\(Int(s.bounds.height)) maxEDR=\(s.potentialEDRHeadroom) currentEDR=\(s.currentEDRHeadroom) "
                       + "brightness=\(String(format: "%.2f", s.brightness)) refreshHz=\(s.maximumFramesPerSecond)")
        }
        let view = Screen(display: display, role: role, surface: surface)
        setColorSpace(view)
        return view
    }
    func updateUIView(_ view: Screen, context: Context) { setColorSpace(view) }
    static func dismantleUIView(_ view: Screen, coordinator: ()) { view.detach() }
}
