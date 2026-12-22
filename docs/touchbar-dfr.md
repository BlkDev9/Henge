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
  **idVendor == 0x05ac** in its match callback;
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
| framebuffer request | host → device | header + frame rects (`u16 begin_x, begin_y, width, height, u32 buf_size`) + raw pixels + footer (timestamp and reserved) |
| `UDCL` (0x5544434c) | device → host | update complete, echoes the timestamp |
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

A composite USB device on the guest's XHCI (same layer as the emulated
touchscreen in `devices/xhci.c`):

1. **Display interface** — class 0x10, two bulk endpoints, plus enough of the
   iBridge shape for macOS to treat the device as one (VID 0x05ac, a PID from
   the iBridge family, composite with the HID interface). It answers `GINF`
   with the strip's geometry (2170×60 at 2x, i.e. the 1085×30 points
   `DFRGetScreenSize` reports), receives framebuffer updates, and hands each
   frame to the host to POST to the device — the same route the helper's
   touchbar frames take today (`/.henge/touchbar/frame`).
2. **HID interface** — reports strip touches into the guest so taps on the
   device's strip reach the Mac's apps and control strip. The existing
   virtual touchscreen's report path is the model; the report descriptor is
   the iBridge's Apple-vendor-page digitizer.
3. The helper keeps its current role as the frame forwarder and touch source,
   but stops trying to stream the DFR: on macOS 26/27 the frames come from the
   emulated panel, and the DFR path stays as the fallback for older macOS.

Because the guest renders the bar itself — `TouchBarServer`, `ControlStrip`,
the per-app `NSTouchBar` items, the Customize flow — this shows the real bar,
not an approximation, and it works on macOS 26/27 because it is the hardware
path Apple still drives (the 2018–2019 Touch Bar MacBook Pros are supported
through macOS 27).

## Tooling (committed under tools/)

* `tools/dsc/extract.c` — pulls one image's `__TEXT` out of the dyld shared
  cache (the cryptex cache is readable; `/usr/libexec` and framework binaries
  are not, on a sandboxed machine). Build it with
  `dyld_cache_format.h` and `DyldSharedCache.h` (both from
  apple-oss-distributions/dyld, fetched next to it), then:
  `dscextract <cacheDir> dyld_shared_cache_arm64e DFRDisplay.framework/Versions/A/DFRDisplay out`
* `tools/tbprobe.m` — dumps every ObjC class/protocol/method of any framework
  or binary it can load (works headless; `dlopen` resolves from the cache).
* `tools/tbhook.m` — a `DYLD_INSERT_LIBRARIES` interposer that logs
  `CFNumberCreate` and the dictionary contents DFRDisplay builds.

## Open questions for the implementation

* The exact `bInterfaceSubClass`/`bInterfaceProtocol` values in DFRDisplay's
  match dictionary (class 0x10 is confirmed; the callback also re-checks only
  idVendor in the disassembly read so far). The hook can read them once the
  setup block runs with a display present — or the values may simply not
  matter if macOS only filters on class + VID like appletbdrm does.
* Whether `TouchBarServer` gates on the composite's HID interface existing
  before it drives the display interface (the real device always has both).
* The T2 `GINF` response's exact reserved fields — the Linux driver reads
  width/height/bpp/bytes_per_row/pixel_format and ignores the rest, which is
  the guidance to follow.
* Whether macOS 27 still auto-runs the configuration switch (the iBridge
  exposes two configurations; config 2 carries the display interface). Henge
  can simply present config 2 as the only configuration, or both.

## References

* imbushuo/DFRDisplayKm (Windows driver for the same panel): USB identity
  (`USB\VID_05AC&PID_8302&MI_01`, bulk in/out) and the `DFRHostIo` header.
* sunplex07/appletbdrm (Linux DRM driver, T1+T2): the packet structs above and
  the match table.
* macintog/t2-platform-research: the class-0x10 display interface and the
  two-configuration shape.
* ENIAC-Tech/FlexDesigner #161, #165: the DFR no-op on macOS 26/27 on real
  hardware.
