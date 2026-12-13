# Native touch

Native touch sends up to five direct finger contacts to a macOS 27.2 or later
guest. The touch companion first publishes a CoreHID virtual touchscreen, the
way the machine's own touchscreen arrives: `DisplayIntegrated` and the
display's UUID ride the device from creation, and macOS sets it up itself --
there is no USB device to attach, no display-association negotiation and no
desktop-adoption wait to fail. That path needs Accessibility for the touch
helper (macOS asks once). When the virtual device cannot run -- Accessibility
refused, or the activation turned down -- the companion falls back to Henge's
emulated USB touchscreen, whose display association is negotiated over
properties as it is published. The fallback needs no virtual-HID entitlement,
Apple Developer account or guest provisioning profile.

Trackpad mode remains the default and the fallback when the guest helper is
unavailable.

## Setup

1. Install a Henge build containing native-touch support.
2. Focus Terminal in the guest. In Henge's Details panel, choose **Touch input →
   Type the Helper Update Command** (or **Sharing → Type the Set Up Command** on a
   Mac that was never set up), then press Return. One command installs the sharing
   agent, the touch companion and the LaunchAgent, so there is nothing else to run.
3. Allow **Local Network** for **Henge Sharing Agent** when macOS asks. This is
   the ordinary permission for the shared folder, clipboard and touch connection.
4. Enable **Native touch (experimental)** in Details, then close the panel.

The setting is saved. The virtual touchscreen needs Accessibility for
**Henge Touch Agent**: posting input is the thing macOS gates, and it raises
that prompt only when TCC can attribute the asking process -- a helper it has
no record of gets no prompt at all and an empty pane in System Settings. The
companion attempts the virtual device anyway, because that attempt is what
raises the prompt where macOS will; when the permission is still not granted
it says so once in helper.log and goes on with the USB touchscreen, which needs
no permission of its own. Details reports connection failures and falls back to
trackpad mode. A timeout is retried every two seconds; a failed setup is
retried three times, and then the state stays put.

## Starting by itself

The set up command is needed once per Mac. It points the LaunchAgent `com.henge.agent` at
the helper itself — `Henge Sharing Agent.app/Contents/MacOS/henge-agent` when that bundle
verifies, `~/Library/Application Support/Henge/henge-agent` otherwise — with `RunAtLoad`,
and `KeepAlive` set to restart it when it exits non-zero. launchd runs it at every login,
and macOS lists it in System Settings › General › Login Items under its own name.

It used to run a shell (`start-helper.sh`) that waited for the desktop and started the
helper in a loop, and that put an item called **sh** in that list instead: macOS names a
background item after the program it runs, and "Not running in background" was then the
truth whenever the helper in front of the person had been started by the set up command
rather than by launchd. The wait is the helper's now (`waitForSession`: AppKit, the
pasteboard and the shared folder's mount are not usable before there is a window server
session, and it takes up to twenty seconds of one), so the item can be the helper. The old
script is removed by the set up command, which also says whether launchd is the helper's
parent — that is what "starts with the Mac" means — and only starts one itself, as a child
of the Terminal, when launchd started none: a background item macOS has not been allowed
to run then still leaves touch and the clipboard working in that session. The helper takes
a lock in its own directory and a second copy exits, so those two cannot both run.

A helper update replaces the bundle's contents without changing its path, so the login item
keeps pointing at a file that exists. The command also removes Henge Helper, the menu bar
app an earlier build installed, and its login item: the sharing agent is the only helper
that pumps the clipboard now, and that app's job would keep a second one alive.

## When it does not connect

Details › Touch input names the last state, and Henge's log carries every change as a
`native touch:` line with the helper's epoch. If it says the touch helper did not
respond, the sharing agent is running but its companion is not: run the helper command
again from Sharing, which enables the LaunchAgent as well as bootstrapping it — macOS keeps
a disabled override for a label across logins, and then the helper never starts with
the system even though loading its plist by hand works (allow Henge under System
Settings, General, Login Items if it was refused there). If it says the Mac could not
connect its touchscreen, the USB half failed inside the guest. The companion's own lines
are in the Mac's `~/Library/Application Support/Henge/helper.log` as `setup failed: …`,
and the engine's side is in Henge's log as `hengevm: native touch:` (connect, mapping,
reports) beside the `hengevm: xhci:` lines that show the guest enumerating the device.
A failure carries the companion's sentence about the phase that gave up: the engine logs
it as `hengevm: native touch: the Mac says: …`, and the session's own `native touch:`
line ends with the same words.
The setup is one negotiation over three phases -- the previous touchscreen
detaching, the new one attaching, and the display associating it -- each with its
own twenty-second window, and the phase's name is in the timeout error the companion
logs (`setup failed: timed out waiting for …`). The third is the guest's own HID
stack accepting the device; what the desktop does with an accepted digitizer
afterwards is not observable from inside the guest, and the setup does not wait for
it. `NSScreen.touchCapabilities` was tried as that wait and is not a per-screen
answer: Apple's TN3212 says it "returns true for all displays when a touch-capable
Sidecar display is connected" and advises apps to handle events whatever the input
source, so a guest with an adopted digitizer and no Sidecar screen reads "no touch"
-- which is what the setting reported as its last phase timing out. The value is
recorded once in helper.log beside the event service the driver made, and whether
touch works is then the only answer that matters. The host waits five seconds for a
companion to take the command at all, and then up to ninety seconds for its first
status report, because the companion reports once, at the end; a shorter window
moved the epoch under a still-configuring helper and made the app replug the
touchscreen for ever. A ready session stays alive on the helper's and the sender's
0.7-second heartbeats.
The helper update command itself now ends
by saying whether the companion is running, and the sharing agent logs when it cannot
find it.

Those lines also go to `~/Library/Application Support/Henge/helper.log` (cut at 256 KB),
which the set up command prints when the companion is missing: the unified log had the
reason and nothing showed it. The companion writes them itself, from its first instruction
and before AppKit starts, so a companion run by hand in Terminal always leaves the
"launching" line and its macOS version, and one macOS kills a moment later still leaves it.
Every companion exit is recorded there with its exit status or the signal that ended it — a
companion macOS killed is a signal, a crash of its own is a status — and a companion that
would not launch at all is recorded with the reason macOS gave for refusing it, which is the
case "it never starts" usually is. Native touch needs macOS 27.2; on an older Mac the
companion says so in one line instead of failing without a word.

## Behaviour

Contacts are normalized to the displayed guest image, including zoom. The
helper preserves changes in contact membership and coalesces ordinary movement.
It keeps finger identities stable through motion and lift, including the brief
lift-report interval that macOS needs before a contact slot is reused.

Opening a Henge panel or backgrounding the app releases the contacts and ends the
session; it starts again when the surface is back. A change of the image's shape
(a rotation, a different screen) is a new mapping and resets the session too; a
layout change that leaves the image's shape alone does not. Sender and helper
heartbeats protect stationary touches. If either
stops for 0.7 seconds, the host releases input and restores trackpad mode. The
USB device also has an independent watchdog, so a stalled helper cannot leave a
contact held just because the UI stopped polling status.

USB shutdown delivers lifts and an empty frame before removal. A guest driver
that stops servicing its interrupt ring cannot hold device teardown indefinitely.

On the touch-screen pointer (the absolute-pointer face, when native touch is not
ready) two fingers scroll instead of dragging the pointer: their travel becomes
wheel notches for the guest's virtual mouse. One finger still points, taps and
drags, and a two-finger tap is still a right click. A right click lands where
the first finger planted: on both the touch-screen pointer and a ready
touchscreen, a later finger reports the first finger's position while the
gesture is still a tap, so the pointer never jumps to the second finger's
landing spot. Travel past a tap's worth un-ghosts the fingers for a scroll,
pinch or Spaces swipe.

External-display sessions use the phone's trackpad controls. A four-finger tap
reveals hidden Henge controls.

## Display association

The virtual touchscreen needs none of this: its properties carry the display's
identity from creation. The section below is the USB fallback's negotiation.

Recognizing a standard touchscreen descriptor is insufficient: macOS also needs
to associate the device with a display. The helper obtains the main display's
UUID using `CGDisplayCreateUUIDFromDisplayID` and registers an IOKit publication
observer before asking Henge to attach the USB device.

macOS takes that UUID from the HID service's provider when the service is created;
writing it onto a service that already exists does not take, and WindowServer's
`handle_digitizer_added` then treats the digitizer as unassociated. So the write
happens on the USB HID device as it is published — before its event driver matches —
and the controller holds the Report Rate feature reply until the write is confirmed,
so the driver cannot finish initializing ahead of it. Both checks read every matching
service rather than the first: a device that re-enumerates briefly leaves two.

The observer writes a `displayUUID` string on Henge's USB HID device as it is
published. Its child event service inherits that property. This happens before
the desktop caches the service identity: the USB controller holds the standard
Digitizer Report Rate feature reply until the helper verifies the current device's
UUID and acknowledges the mapping. The helper then waits for that associated event
service to exist and advertises readiness: an event service of its own, carrying the
display's identity, is the last thing the guest can see for itself. It records what
the desktop made of the device in helper.log -- the service's name and its
`Transport`, `BuiltIn` and `DisplayIntegrated` -- and the screen's own
`touchCapabilities` answer beside them, which TN3212 says is a whole-system answer
and not this display's.

`displayUUID` routing is undocumented and can change with macOS updates. This
is why the setting remains experimental. Henge does not change SIP, boot policy
or the private external-touch feature flag.

A `DisplayIntegrated` flag was tried here and left off: the desktop refused to
touch the screen with it present and with it absent, on a built-in display
either way, while the registry showed it as Yes on the event service -- an
integrated flag on a USB transport is not an adoption the desktop accepts. The
validated configuration carries only `displayUUID`, on a display that reports
itself external. Whether a built-in display can be made touchable from a USB
digitizer at all is open; until it is answered, a Mac whose identity has its
own screen can still take touch by setting `HV_DISPLAY_EXTERNAL=1` (or a
model without a screen), which puts the display back on the external answer.

## Guest helpers and transport

The installer delivers two normally signed, unentitled bundles:

- **Henge Sharing Agent.app** owns the existing private connection to Henge at
  `10.0.2.4`, clipboard synchronization and the shared folder mount. Its bundle
  declares the Local Network purpose so macOS can present a recognizable prompt.
- **Henge Touch Agent.app** observes USB publication and encodes contact reports.
  It owns one keep-alive HTTP/1.1 connection to Henge at `10.0.2.4:80`, exactly as
  the sharing agent does, and has no listening socket. The sharing helper only
  launches it and restarts it when it exits; it no longer forwards anything for it.
  The companion's bundle declares the Local Network purpose, so macOS asks once.

Both bundles travel in `henge-touch-agent.tar.gz`, preserving their Mac signatures
through IPA signing and installation. The installer verifies signatures before
replacing helpers and keeps a previously installed sharing bundle as a fallback
if an update fails.

The host validates command epochs, contact IDs and coordinates. USB reports carry
an epoch plus a fixed 32-byte HID packet; stale reports cannot reactivate input
after a mode or geometry change. The connection is a single keep-alive HTTP/1.1
socket the companion dials itself, so a lost link is one reconnect and not a pipe
that has gone stale.

## Development and verification

Build with Xcode 27.3 or newer:

```sh
make test-native-touch test-guest-connection test-usb-touchscreen
tools/check_native_touch.sh
```

The focused checks cover epoch validation, contact membership, idle polling,
HTTP transport, pipe concurrency/cancellation/EOF, USB control and interrupt
transfers, hot-plug, overflow, watchdog release and Swift compilation.

Live validation used a macOS **27.2, build 26B123** guest with SIP and authenticated
root enabled, empty boot arguments and the external-touch flag disabled. The
ordinary helpers carried no restricted entitlement or provisioning profile.
Through the same host input API used by iOS, USB input activated an AppKit button
and delivered five direct contacts, motion, partial lifts, replacement fingers
and a final all-up sequence. The receiver recorded direct contacts rather than
mouse synthesis. The same suite passed after a full shutdown and cold start,
without reinstalling or restarting either helper. Sender expiry and killing the
touch companion both delivered a terminal zero-active-contact event.

## Legacy CoreHID compatibility

The CoreHID virtual device is the primary path now: the companion publishes
`Henge touchscreen` through `HIDVirtualDevice` (macOS 15's CoreHID framework,
transport `virtual`) with the display's UUID and `DisplayIntegrated` beside the
report descriptor at creation, so the event service inherits both and the
desktop adopts the device the way it adopts a panel the machine carries. The
companion's activation logs `CoreHID setup failed: …` before the USB fallback
begins, so the reason the virtual device was refused (Accessibility, or the
activation gate) is in helper.log either way.

The packager retains explicit provisioning support for a build that signs the
companion with a real entitlement:

```sh
export HENGE_TOUCH_BUNDLE_ID=your.registered.touch-helper.id
export HENGE_TOUCH_PROFILE=/absolute/path/to/DeveloperID.provisionprofile
export HENGE_TOUCH_IDENTITY='Developer ID Application: Your Name (TEAMID)'
make build/henge-touch-agent.tar.gz
```

A distributable CoreHID profile must authorize all devices. A development profile
requires `HENGE_TOUCH_DEVELOPMENT=1` and must include the guest's Provisioning UDID.
The packager validates platform, expiry, App ID, team, grant and certificate.
No signing variables are required for the USB fallback; its default signatures claim
no restricted entitlement.
