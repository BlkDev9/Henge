# Touch Bar through a DFR display device

Why the helper's DFR streams give no frames on macOS 26/27, and the path that
works instead: Henge presents a real DFR display to the guest over USB, the
guest's own Touch Bar machinery renders the true strip into it, and Henge
forwards those frames to the device. Everything below was confirmed on the
build machine (macOS 27.2.1) by extracting the private frameworks out of the
dyld shared cache and by the public reverse-engineering of the same hardware.

## Why both DFR generations are dead on macOS 26/27

* The helper's stream APIs (`DFRTouchBarSimulatorCreate` →
  `DFRTouchBarCreateDisplayStream`, and SkyLight's `SLSDFRDisplayStreamCreate`)
  succeed and start, and `DFRSetStatus(2)` turns the Touch Bar subsystem on
  (`TouchBarServer` and `ControlStrip` launch, Settings shows the Touch Bar
  pane) — but the window server never composites a strip into the capturable
  DFR framebuffer, so not one frame ever arrives. Not even an empty one.
* This is not a VM artifact. On a real M3 Max the same hold is reproduced
  (FlexDesigner issues #161 and #165): their own native backend renders
  nothing, and `DFRTouchBarSimulatorCreate(0,0,0)` still returns a handle.
  Apple's own consumers are broken the same way: the Xcode Touch Bar Simulator
  pops a deprecation notice on macOS 26 ("uses a component that will not work
  in later releases") and Sidecar's Touch Bar on an iPad stays blank on macOS 27
  betas. The DFR *simulation* path was deprecated; the *hardware* path was not.

## The hardware path

`DFRDisplay.framework` is Apple's client for driving DFR display hardware over
USB — it is what `TouchBarServer` uses to push the composited strip to a real
Touch Bar panel, and the Touch Bar panel is USB all the way back (the internal
panel of 2016–2019 MacBook Pros is driven over an internal USB bus; stripped
panels are driven over USB by hobbyists). Its exported symbols (the SDK's
text-based stub lists them):

```
DFRDisplayCreate, DFRDisplayIsReady, DFRDisplayIsInterfacePresent,
DFRDisplayDraw, DFRDisplayDrawAsync, DFRDisplayDrawFromIOSurfaceAsync,
DFRDisplayDrawRectsWithIOSurface, DFRDisplayMaxXferSize,
DFRDisplayRegisterForNotification, DFRDisplaySetArea, DFRDisplayGetRunLoop
```

From its extracted `__TEXT` (`tools/dsc/extract.c`, see below):

* it matches an **IOUSBInterface** in userspace, keys `bInterfaceClass`,
  `bInterfaceSubClass`, `bInterfaceProtocol`, and re-checks
  **idVendor == 0x05ac** in its match callback; the values are
  **0x10 / 0 / 0** (read out of macOS 27.2's cache with `tools/dsc/dscseg.c`,
  see the open questions below);
* it opens the interface (`USBInterfaceOpen`), talks bulk in/out, and speaks a
  packet protocol with `kDFRDisplayCommandGetInfo` (`GINF`), readiness
  (`REDY`), clear (`CLDR`/`CLRD`) and framebuffer updates (`UDCL`);
* hotplug is handled (`_DFRDisplayDeviceAdded`, "DFR service matched").

The interface identity is public knowledge from the same hardware on Linux:
the iBridge composite device (VID 0x05ac, PID 0x8302 T2 / 0x8600 T1) exposes
its display interface with **bInterfaceClass 0x10** and two bulk endpoints
(Linux `appletbdrm` matches `USB_DEVICE_INTERFACE_CLASS(0x05ac, 0x8302, 0x10)`;
the T2 research note calls it "the class-0x10 bulk interface"). That is the
same class value DFRDisplay stores in its match dictionary.

## Packet protocol (from the public drivers of the same panel)

Request header (16 bytes): `u16 unk_00=2, u16 unk_02=0x1512, u32 unk_04,
u32 unk_08, u32 size` (size = payload after this header). Response header
(20 bytes): 16 bytes (the "0xA res flag" DFRDisplay logs lives here), then
`u32 msg`.

| msg | direction | payload |
| --- | --- | --- |
| `GINF` (0x47494e46) | host → device (ask) | — |
| `GINF` response | device → host | width, height, bits_per_pixel, bytes_per_row, orientation, bitmap_info, pixel_format, width/height in inches (IEEE floats) |
| `REDY` (0x52454459) | host → device | host is ready |
| `CLRD` (0x434c5244) | host → device | clear the strip |
| framebuffer request | host → device | header + frame rects (`u16 begin_x, begin_y, width, height, u32 buf_size`) + raw pixels + 80-byte footer (markers at +12, +28, +52, +76; the 8-byte update id at +32; optional alignment padding after it) |
| `UDCL` (0x5544434c) | device → host | update complete, echoing the footer's update id at offset 32 |
| response header | device → host | the first 16 bytes carry the response header `0x01140000` (little-endian `00 00 14 01`) before the message key |
| `SBTN` (0x4e544253) | host → device | brightness (T2), IEEE float |
| `WDSP` (0x57445350) | host → device | white test display |
| `STAT` (0x53544154) | device → host | stats |

Pixel format on this panel: `ABGR` (`0x52474241`), 3 bytes per pixel on the T1
composition; the T2 `GINF` response tells the host what the device wants, so
Henge chooses its own (24-bit RGB or 32-bit BGRA) and reports it.

Touches go the other way over the composite's HID interface (the iBridge's
`03/01/01` HID interface with Apple vendor usage page 0xff12, usages 0x20/0x21
for the strip); key presses and strip touches arrive as HID input, which
`TouchBarServer` turns into `DFRSystemEvent`s.

## What Henge builds

A composite USB device on the guest's XHCI (port 5, `devices/xhci.c`):

1. **Display interface** — class 0x10, one bulk out and one bulk in. It answers
   `GINF` with the strip's geometry (2170×60, 24 bits a pixel), receives the
   framebuffer requests, blits their frames into the strip and hands the whole
   strip to the host on every request (`hv_share_touchbar_panel_frame`), and
   answers each request with the `UDCL` ack carrying the request's timestamp.
   Only the bulk-out's own doorbell brings new requests, so an IN doorbell
   cannot replay the last one.
2. **HID interface** — a two-finger digitizer whose X runs along the strip and
   Y across it; the device's touches (`hv_share_touchbar_touch`, through a sink
   the host registers) land there as report ID 1. Its report follows the
   descriptor exactly: tip/in-range bits at byte 1, contact id at byte 2, X at
   bytes 3-4 and Y at bytes 5-6, the second finger's six bytes, and the contact
   count at byte 13; X's logical range is 0..2169 and Y's 0..59. The app's
   `TouchBarStrip` reads its touches through a `GeometryReader` over the
   picture's own frame, so the esc cap, gap and padding never shift them.
3. **Presence** — the panel is on the bus while the device asks for the strip
   (`hv_share_set_touchbar`); the CPU thread's poll syncs it
   (`hv_xhci_touchbar_connect`). macOS's `TouchBarServer`, once the helper has
   woken it with `DFRSetStatus(2)`, matches the interface whether it arrives
   before or after the server starts, and drives it like the real iBridge.

The frames reach the app through the same store the helper's JPEGs do
(`tb_frame`, now carrying a format: 0 JPEG, 1 BGR888 rows), so the app's
polls, waiting strip and touch routing all work unchanged. The store keeps one
copy of the newest frame, skips identical frames and wakes the app at most once
per burst; the app wraps the rows as a `CGImage` and sets it straight on the
strip layer (no `UIImage` preparation or SwiftUI `Image` update per frame), so
the bar is drawn at whatever rate the guest sends.

The helper keeps its DFR stream as the fallback for older macOS; below macOS 26
its `DFRSetStatus(2)` (three seconds after the ask, on the first-generation
fallback) is what wakes `TouchBarServer`. On macOS 26 and later (helper
interface version 4) it leaves the DFR simulator alone and only keeps the
Touch Bar server running — see the 27.3 run below.

Tests: `make test-usb-touchbar` (enumeration, GINF, a framebuffer request
drawn into the strip and forwarded, the ack, split requests, clear, HID
touches, detach) and `make test-usb-touchscreen` (the shared plumbing).

## Why the panel is never claimed on macOS 27 (the 27.3 guest log, 2026-12-24)

The 27.3 guest (Mac17,13, build bbb0704) enumerated the panel — descriptors,
`SET_CONFIGURATION`, the HID report descriptor — and then never claimed it:
not one bulk transfer, no `GINF`, no `DFR service matched`. The helper's
wake is why: it called `DFRSetStatus(2)` when it fell back to the
first-generation stream, and `TouchBarServer` never appeared in any of the
run's ~1760 guest process samples (the wake is what started it on Sequoia).
Both DFR streams (second and first generation) were created and drew nothing.
On the 27.2 build Mac the same probe (`tools/tbwake.m`: `DFRSetStatus(2)`,
then `DFRGetStatus()` for ten seconds) reads 0 throughout, and no
`TouchBarServer`/`ControlStrip` ever runs.

So on macOS 27 nothing starts the Touch Bar subsystem without hardware, and
the panel can only be claimed once `TouchBarServer` runs and loads
DFRDisplay. What macOS 27 still ships, from the 27.2 build Mac and the 27.3
kernelcache (`kernelcache.release.mac17p`):

* the whole userspace stack — `TouchBarServer` (launchd, on-demand through
  `com.apple.touchbarserver{,.mig,.plugin,.render}`), `DFRDisplay` (its match
  dictionary fits the panel exactly), `DFRFoundation` (its MIG client still
  targets `com.apple.touchbarserver.mig`, subsystem 0x820);
* the iBridge *touch* side in the kernel: DriverKit personalities
  `AppleDFR V1` (VID 0x05ac, PID 0x8600) and `AppleDFR V2` (PID 0x8302) on
  `IOHIDInterface` — the emulated panel's HID digitizer would still be
  consumed;
* and the *display* side as pure hardware: the DFR panel is an
  `AppleARMIODevice` device-tree device — `dispdfr,t8103` (M1, the
  AppleMobileDispH13G-DFR kext) and `dispdfr,t8112` (M2, H14G-DFR) — plus
  `ACMBridgeKernelService::_detectDFRPresence`, which asks the bridge chip
  whether a DFR display is present and exports
  `kACMEnvironmentVariableDFRPresent`. No Touch Bar Mac ships with macOS 27
  hardware support any other way.

That is the difference from Sequoia: there the software wake still started
the subsystem; on 27 the wake is a no-op and the system wants the hardware
side first. Two ways to get the bar on 27, in the order to try them:

1. **Start the subsystem by hand on the guest** — one command decides
   whether anything more than presence is missing:
   `sudo launchctl kickstart -k system/com.apple.touchbarserver`, then watch
   for `GINF` in the log. If the panel gets claimed, the fix is small (the
   set up command or a root LaunchAgent starts the server) — and the bar is
   then the guest's own, with no helper stream behind it.
2. **Emulate the presence** — closed, on the evidence (2026-12-24, below).

## The 27.3 run with the poke (build 9d90127, 2026-12-24)

The helper woke the service at ~137 s ("the Touch Bar server's service is
reachable; asking launchd to start it") and the panel was enumerated at boot
(descriptors, `SET_CONFIGURATION`, HID report descriptor) — but not one
`GINF` followed, and the helper's next Touch Bar line only arrived at ~308 s,
just after the device had asked macOS to shut down at ~305 s. Everything
between the poke log and "streaming (second generation)" is the deprecated
DFR simulator path: its first call appears to wait on `TouchBarServer` (the
server may be wedged serving a simulator request whose rendering path is gone
on 26/27) and only returned as the Mac shut down. Both simulator streams
still drew nothing.

So the helper (interface version 4) leaves the DFR simulator alone on macOS
26 and later: it pokes the Touch Bar server while the strip is asked for,
checks the process list so a running server gets no more messages, and logs
"the Touch Bar server is running (pid N)" (or "stopped"). The emulated USB
panel is the display there; the guest's own `TouchBarServer` claims it and
`GINF`/frames follow. On macOS 15 and earlier the DFR stream fallback is
unchanged.

## Why the dispdfr path is closed in this guest

The dispdfr device is how a real M1/M2 Touch Bar MacBook Pro works — the
panel hangs off the SoC's own display pipe, not off a T2. Its full tree was
pulled from the real ADTs (Apple's macOS 26.0 restore for MacBookPro17,1,
`tools/kcfetch.py DeviceTree.j293ap` + `tools/dtdec`): `/arm-io/dispdfr`
(compatible `dispdfr,t8103`, MMIO at 0x28200000), `/arm-io/mipi-dsim` (the
Synopsys DSI host, 0x28600000) with the Touch Bar panel under it
(`/arm-io/mipi-dsim/lcddfr`, compatible `lcd,summit`), `/arm-io/dart-dispdfr`
(the DFR head's IOMMU), and `/backlight-dfr`. The kernelcache that carries
the drivers is the Touch Bar Macs' own — `kernelcache.release.mac13g` (t8103)
has `AppleSynopsysMIPIDSIController`, `AppleSummitLCD` (matching `lcd,summit`
on `AppleARMMIPIDSIDevice`), `AppleCLCD2`, and `AppleMobileDispH13G-DFR`
(whose only personality is the backlight `AppleMobileADBE0` on
`dispdfr,t8103`; the display side rides the CLCD2/M2Scaler pipeline).

None of that can run in the guest:

* the guest boots Apple's VM kernelcache (`kernelcache.release.vma2`), and it
  contains **none** of them — zero hits for AppleCLCD2,
  AppleSynopsysMIPIDSI, AppleSummitLCD, AppleMobileDispH13G-DFR, `dispdfr`
  (it does carry `AppleM2ScalerCSCDriver` and the ACM DFR-presence probe,
  `_detectDFRPresence`, whose strings sit beside `/arm-io/disp0` — but the
  VM tree has no `disp0` at all, and Touch Bar and non-Touch Bar M1 Macs
  have identical `/arm-io/disp0` properties, so presence does not come from
  there either);
* the on-disk kext bundles are stubs — `Info.plist` and signatures only, no
  binary; the binaries exist only inside the per-model kernelcaches, and a
  kernel cannot load a kext out of another kernel's cache;
* the guest's system volume is Apple's sealed one, so nothing can be
  injected; and the VM's ADT (`DeviceTree.vma2macosap`) has no SoC display
  nodes at all — the VM display is Apple's own paravirtualized graphics
  device (`pvg`), which is why the guest's screen works without any of this.

So the guest can never drive a DFR display head: the emulation would have to
be a whole different guest shape (a real SoC emulation booting a t8103
kernelcache), not an addition to the vmapple guest. The USB panel stays the
vehicle; on 27 the only missing piece is that nothing starts
`TouchBarServer` — the kickstart test above decides how small the fix is.

## Open questions for the first run on a device

* ~~The exact `bInterfaceSubClass`/`bInterfaceProtocol` values in DFRDisplay's
  match dictionary~~ — read out of macOS 27.2's DFRDisplay with
  `tools/dsc/dscseg.c` (dscextract only reaches `__TEXT`; the match
  dictionary's CFString constants live in `__AUTH_CONST` and the builder at
  `__TEXT`+0x17c0 passes stack slots to `CFNumberCreate`,
  `kCFNumberIntType`): the dictionary is `IOUSBInterface` with
  **bInterfaceClass 0x10, bInterfaceSubClass 0, bInterfaceProtocol 0** —
  exactly what the panel presents, so the identity needs no change. The
  same build's match callback still re-checks `idVendor == 0x05ac`.
  Note the macOS 27.2 constants are dead code in DFRDisplay's own segments
  until its notification registers — on Sequoia the panel was enumerated but
  never claimed, which fits TouchBarServer simply not loading DFRDisplay
  there (the DFR simulation still works, so the hardware path never starts);
  the macOS 27 guest's log is the test.
* Whether the frame rectangles arrive in the strip's own landscape space (the
  Linux driver rotates the DRM plane into it; Apple's sender may differ) — the
  first device log says so, and the app shows a rotated strip if not.
* Whether TouchBarServer gates on the composite's HID interface existing
  before it drives the display interface (the real device always has both).
* The T2 `GINF` response's reserved fields — the Linux driver reads
  width/height/bpp/bytes_per_row/pixel_format and ignores the rest, which is
  the guidance to follow.
* Whether macOS 27 still auto-runs the configuration switch (the iBridge
  exposes two configurations; config 2 carries the display interface). Henge
  presents one configuration carrying both interfaces, so nothing to switch.

## References

* imbushuo/DFRDisplayKm (Windows driver for the same panel): USB identity
  (`USB\VID_05AC&PID_8302&MI_01`, bulk in/out) and the `DFRHostIo` header.
* sunplex07/appletbdrm (Linux DRM driver, T1+T2): the packet structs above and
  the match table.
* macintog/t2-platform-research: the class-0x10 display interface and the
  two-configuration shape.
* ENIAC-Tech/FlexDesigner #161, #165: the DFR no-op on macOS 26/27 on real
  hardware.
