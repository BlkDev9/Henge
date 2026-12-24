# Guest shutdown and restart

PSCI `SYSTEM_OFF` and `SYSTEM_RESET` stop the whole machine. `CPU_OFF` only
parks one CPU until a later `CPU_ON`. A parked CPU waits on `wake_cv`, so setting
`halted`, an exit request, and an ARM event alone cannot release it. In
particular, CPU 0 may be parked when a secondary requests shutdown.

`hv_machine_halt` publishes a terminal reason and wakes every CPU, including
those parked in `CPU_OFF`. The halt reason is atomic. The per-CPU wake lock
serializes it with `CPU_ON` so a concurrent reset cannot clear shutdown.
`CPU_ON` also abandons its wait when the machine stops. A later host cleanup
request preserves the guest's original terminal reason.

For the asynchronous app runner, CPU 0 joins the secondary CPU threads and
stops the periodic kicker, finishes submitted block requests and stops audio
before flushing disks and calling the exit callback. Guest shutdown, restart,
host stop, panic and execution failures remain distinguishable; a generic
dispatcher `HALT` is not sufficient to identify a normal shutdown.

The native bridge stays in a transitional state until network workers, GPU
work and device callbacks have drained, the disks have closed, and the old
board, guest RAM and translation metadata have been released. UI readers are
excluded during teardown, and boot display snapshots own their pixel copies.
The bridge then publishes the stopped state and permits another boot. The
app's borrowed JIT mapping survives teardown, so the next boot reuses it
without repeating the debugger handoff. Failed normal boots also release
their partial machine and allow retry.

The session view removes guest input controls, releases captured input, restores
normal device sleep and shows a terminal message. The session itself watches the VM
state: `BootDisplay` fades the screen in when the GPU's first frames land (the
installer's and the external display's screens watch on their own), and when the
guest stops the last rendered frame is dropped on both the device and an external
display, leaving black under the terminal card. The stopped card offers **Start
Mac** and **Close**. A guest restart request automatically starts the next boot;
closing the session and opening a Mac again also works in the same app process.
Each successful boot increments a generation counter so the display discards
the previous boot's frame and watches for the new GPU output.

## A shutdown the host asks for

The session's Shut Down presses the Mac's virtual power button instead of ending the machine:
macOS logs out, closes its apps and flushes its disks, then calls PSCI `SYSTEM_OFF`. It presses
PL061 pins 3 and 6, the lines QEMU's vmapple and Virtualization.framework's own device tree name;
only a line the guest enabled an interrupt for can raise one. A press is held until the guest reads
the data register, as Firecracker's power button is: a fixed short pulse was over before an emulated
Mac had run its handler, so macOS never saw a press. A 3-second fallback releases the line, which
also lets a second press raise a new edge. The
result is still `HV_HALT_SHUTDOWN`. The shutting-down card itself carries Force Shut Down and
Cancel Shut Down buttons, so a guest that never finishes can be cut off at once, without waiting
for a timeout dialog behind it, and a guest an app is holding up can be handed back instead: an
app that will not quit ("Safari is stopping shutdown") turns the shutdown into LoginWindow's
Retry/Cancel dialog, and Cancel sends Escape — that dialog's Cancel key — and drops the card, so
the Mac stays on. Only that answer uses the old immediate stop.

A short power-button press does not itself shut macOS down: at the desktop it raises
LoginWindow's "Are you sure you want to shut down your computer now?" dialog, Shut Down as the
default button, and waits for Return or a click — the dialog in the 2026-12-13 report, sitting
over Safari while Henge's own card covered the screen, so the shutdown never happened. Henge
has already asked the user once, so `hv_vm_power_button` answers the guest's dialog itself with
Return (HID 0x28), repeated at 2, 5 and 8 seconds: the dialog is slow to come up on an emulated
Mac, a Return sent before it is up would land on the app behind it, and once the dialog is
confirmed the guest is tearing down and a stray Return has nothing to act on.

`0xe7ffdefe` and `0xe7ffdeff` are XNU's `TRAP_DEBUGGER`, which `Debugger()` executes. The guest is
panicking or asking for a debugger, not running an instruction the decoder does not know. Henge
raises it to XNU's vector as Apple silicon does, prints the panic text it finds in the first GiB of
RAM once per machine, and stops the machine with `HV_HALT_PANIC` after 64 repeats at one pc, so a
panic that cannot finish does not leave the Mac running for ever. Once the host has asked for
power-off (the virtual power button), a trap can only be a panic on the way out, so the give-up
comes after four repeats instead: each repeat is a whole panic re-entry through a dying guest, and
dozens of them read on screen as a shutdown that never ends. The recognition covers both ways the
guest can reach the word: the interpreter's exception path reads it where the instruction is, and
the translated path's undef op carries it in its own word, which dispatch hands to the trap handler.

This applies to normal boots of installed guests. The installer has separate
long-lived USB restore workers and retains its existing reopen-the-app
restriction; this change does not release a board still owned by those workers.

## Regression checks

On an Apple Silicon Mac:

```sh
make build/test_shutdown build/test_exc build/test_devices
ulimit -s 65520
build/test_shutdown
build/test_exc
build/test_devices
```

`test_shutdown` executes guest HVC instructions with other CPUs already parked,
including CPU 0. It covers shutdown and reset from CPU 0 and a secondary, no
further guest instructions after a power request, preservation of the terminal
reason during host cleanup, and cancellation of pending CPU_ON calls. Waits
are bounded, with cleanup to release threads even when the regression fails.

`make test-vm-lifecycle` additionally needs the app's libslirp development
dependencies. It links the production native bridge and engine, supplies a
test JIT mapping, and uses a tiny synthetic ROM. It covers guest shutdown,
restart, host stop, failed-boot recovery and concurrent UI reads. It needs no
Apple ROM or guest disk.

`make build/test_pvg_lifecycle` builds a Metal lifecycle test for Apple Silicon.
Run `build/test_pvg_lifecycle` to check that teardown drains pending GPU work
before freeing the board. This test does not cover guest image rendering.

## Validation

Tested: On iPhone Duo running with iOS 27.3 Beta 1, the guest now shuts down and
restarts normally from inside macOS.
