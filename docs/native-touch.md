# Native touch

Native touch sends up to five direct finger contacts to a macOS 27.2 or later
guest. The touch companion publishes Henge's emulated USB touchscreen (port 4)
and associates it with the main display as it is published: the display's UUID
is written onto the USB HID device before its event driver matches, so the
event service is created already carrying the display's identity. The USB
path needs no Accessibility permission and no virtual-HID entitlement, Apple
Developer account or guest provisioning profile.

Trackpad mode remains the default and the fallback when the guest helper is
unavailable.

## Setup

1. Install a Henge build containing native-touch support.
2. Focus Terminal in the guest. In Henge's Details panel, choose **Touch input →
   Type the Helper Update Command** (or **Sharing → Type the Set Up Command** on a
   Mac that was never set up), then press Return. One command installs the sharing
   agent, the touch companion and its login item, so there is nothing else to run.
3. Allow **Local Network** for **Henge Sharing Agent** when macOS asks. This is
   the ordinary permission for the shared folder, clipboard and touch connection.
4. Enable **Native touch (experimental)** in Details, then close the panel.

The setting is saved. No Accessibility permission is asked for: the companion
publishes a real USB device, and kernel-enumerated hardware input is not gated
the way a userspace process posting events is. Details reports connection
failures and falls back to trackpad mode. A timeout is retried every two
seconds; a failed setup is retried three times, and then the state stays put.

## Starting by itself

The set up command is needed once per Mac. Guest Tools is an app — `Henge Sharing Agent.app`,
installed in `~/Applications` — and it is its own login item: its binary asks
ServiceManagement for it (`SMAppService.mainApp`), so System Settings › General › Login Items
lists it under **Open at Login** as Henge Sharing Agent, and macOS opens it at every later
login. `LSUIElement` in its `Info.plist` makes it an invisible app: no Dock icon, no menu bar.
An ad-hoc signature is enough for `SMAppService`; the set up command checks the bundle's
signature and registers it with LaunchServices before the app registers itself.

The LaunchAgent `com.henge.agent` is taken out rather than written: the set up command boots
the job out and deletes its plist. General › Login Items listed that one as a background item,
not as an app that opens at login. Registering does not open a main app,
only the next login does, so the set up command starts the helper itself in the session it runs
in. macOS starts the helper again at the next login, from the login item.

The touch companion is launched before the helper's session wait: the helper's
AppKit, pasteboard and shared folder's mount need a window server session (up to
twenty seconds of one at login), but the companion only needs IOKit and the
display's UUID, and it does its own brief session wait before AppKit. The touch
mapping therefore does not trail the helper's AppKit by that long at every login.

It used to run a shell (`start-helper.sh`) that waited for the desktop and started the
helper in a loop, and that put an item called **sh** in that list instead: macOS names a
background item after the program it runs, and "Not running in background" was then the
truth whenever the helper in front of the person had been started by the set up command
rather than by launchd. The wait is the helper's now (`waitForSession`: AppKit, the
pasteboard and the shared folder's mount are not usable before there is a window server
session, and it takes up to twenty seconds of one), so the item can be the helper. The old
script is removed by the set up command. The helper takes a lock in
`~/Library/Application Support/Henge`, and a second copy -- the set up command's, when
the login item's own starts at the same time -- exits cleanly and leaves the work to the
one holding it.

The helper's files do not move with the app: the lock, `helper.log` and the touch companion
live in `~/Library/Application Support/Henge` whichever path the bundle is run from. A
helper update replaces the bundle's contents at the same path, so the login item keeps
pointing at a file that exists; the set up command reads the status back after registering,
and `enabled` or `requires-approval` is what it reports.

`helper.log` has a `login item:` line at startup: the service's state, and whether the open
application event says `opened at login` (from the login item) or `started by hand` (the set
up command, or the app opened by the person).

The touch helper has no login item of its own: the sharing helper starts it and feeds it, so
one item starts both.

The command also removes Henge Helper, the menu bar
app an earlier build installed, and its login item: the sharing agent is the only helper
that pumps the clipboard now, and that app's job would keep a second one alive.

## When it does not connect

Details › Touch input names the last state, and Henge's log carries every change as a
`native touch:` line with the helper's epoch. If it says the touch helper did not
respond, the sharing agent is running but its companion is not: run the helper command
again from Sharing, which registers the login item again (turn Henge Sharing Agent on
under System Settings, General, Login Items › Open at Login if it was turned off there)
and starts the helper in this session. If it says the Mac could not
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
touchscreen for ever. A ready session stays alive on the companion's reports alone, and three
seconds of silence ends it -- the engine's log then says that is why
(`the Mac's companion went silent`). The sender's old 0.7-second heartbeat
ended healthy sessions at busy moments: it sat behind the app's UI thread,
whose gaps are ordinary jitter for this transport, so a busy moment tore the
touchscreen out and the reconnect -- a full USB re-setup -- followed. A held
finger whose sender stops is the USB device's own watchdog's case anyway: after
three seconds without a report or the companion's keepalive it lifts the
contact, so a stalled helper or sender cannot leave a contact held.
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
layout change that leaves the image's shape alone does not. The companion's
reports keep a ready session alive, and three seconds of silence ends it (the
log says so). The USB device has an independent watchdog with the same window,
so a stalled companion or sender cannot leave a contact held just because the
UI stopped sending.

The setup no longer waits for macOS to drop the previous touchscreen's registry
entries before attaching the replacement: the controller's own state says when
the device is gone, and macOS keeps the entries for seconds after that, which
delayed every reconnect by however long macOS took. The attach waits take a
snapshot of the registry before the attach and only the new device's entries
satisfy them.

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
  It is installed in `~/Applications` and is its own login item (Open at Login).
- **Henge Touch Agent.app** observes USB publication and encodes contact reports.
  It owns one keep-alive HTTP/1.1 connection to Henge at `10.0.2.4:80`, exactly as
  the sharing agent does, and has no listening socket. The sharing helper only
  launches it and restarts it when it exits; it no longer forwards anything for it.
  The companion's bundle declares the Local Network purpose, so macOS asks once.

A third bundle, **Henge Input.app**, holds the same binary as Henge Sharing Agent,
run as an input method. macOS activates an input method for an app when a window
opens or the app comes to the front, which is not the same as a text field taking
the text, so the method asks the client for its caret once `activateServer:` has
returned and reports focus only for a real text field (type-to-select views such as
Finder's lists, which ask for the floating input window, do not count) and keeps
checking while the app stays active; `deactivateServer:` clears it. Nothing else on
the Mac may learn this without Accessibility permission; the method passes every key
on untouched and reports the change to Henge at `/.henge/focus`, and Henge opens its
on-screen keyboard to match. Its id is `dev.henge.inputmethod` (the picker skips any
bundle id without `inputmethod`), its connection is `dev.henge.inputmethod_Connection`,
and its single mode is `dev.henge.inputmethod.Latin`. The installer copies it to
`~/Library/Input Methods`, clears the caches and restarts the input menu agent, then
runs it with `--enable` to register it and add its parent and mode entries to the
enabled third-party list in `com.apple.inputsources` (TISEnableInputSource returns
noErr on macOS 15 and later without saving the list). The login LaunchAgent
(`dev.henge.inputmethod`) keeps the input method running so its IMK service is there
even when imklaunchagent will not start an ad-hoc signed bundle, and writes, enables
and selects Henge Input once after login, retrying while the input system settles. A
new bundle id joins the list only at the next login, so the first set up asks for one
log out and back in. It reports only while it is the Mac's input source; if the Mac
refuses it, the keyboard button still works.

All the bundles travel in `henge-touch-agent.tar.gz`, preserving their Mac signatures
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
