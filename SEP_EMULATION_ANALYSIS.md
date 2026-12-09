# Secure Enclave emulation: what the guest needs, and how to build it

Status: plan + skeleton (`devices/sep.c`, off by default behind `HV_SEP=1`).
Nothing here runs unless `HV_SEP` is set; the guest behaves exactly as before.

## Why

Apple-account sign-in inside the guest fails with a fixed chain:

```
sepk: AppleSEPKeyStore returns 0xE00002E2 (kIOReturnNotPermitted, entitlement gate)
  -> SecKeyCreateRandomKey_ios fails with -25308 ("Failed to create reference key")
  -> APSBAAClientIdentityProvider cannot obtain a BAA certificate
  -> no APS public token -> GSA Code=-3000076
  -> the UI says "Could not communicate with the server"
```

Everything below that first line is collateral. The root is one thing: the guest's
macOS runs `AppleSEPKeyStore`, which talks to a Secure Enclave over the ASC mailbox,
and there is no Secure Enclave on the other end. A plausible machine identity
(serial, model, MAC) got that far no more; the entitlement gate answers on every
key request regardless of identity. (Diagnosed in nine field rounds; see the
kernel-cache analysis: the kext's software executor is reachable, `acm_fastsim=1`
activates it, but its key operations still demand a real SEP.)

## What a real Mac has and this VM does not

On hardware, the SEP is a separate coprocessor (the "EC/SEP die") behind an ASC
mailbox wrapper (`iop,ascwrap-v4`) that appears in the device tree as an IOP node
under `/arm-io`. macOS probes it, boots it (SEPROM -> BootTz0 -> sepOS image), and
then uses its services: `sks` (keys), `scrd` (credential/repair daemon), `xart`/`xars`
(attestation), `pnon` (private nonce), plus a control service.

**This VM (QEMU `vmapple`/`vmapple2` model, as Henge implements it) has no SEP node
at all — by design.** OpenAVB skips the SEP exchanges for board 0x20, and real
vmapple2 boot tickets carry `snon` as twenty `0xaa` bytes. Upstream QEMU's
`hw/vmapple/vmapple.c` has no SEP device either. So the guest boots fine, and
`AppleSEPKeyStore` simply finds no mailbox to talk to.

**Field result (2026-12-08).** Neither of two full `HV_SEP=1` boots touched the injected wrapper, while
the sibling `aes` node was hammered: the address and the `+0x10000000` translation are right, and the
guest simply has nothing that binds `iop-sep,ascwrap-v4`. It should not: `ascwrap` is the *hardware*
wrapper (a real Mac's node has an `iommu-parent` DART, `power-gates` and clock gates, none of which
this board has). The board family that builds this tree — `arm-io,vmapple1` — has a different SEP
mailbox: **`iop-sep,vpiop`**, at the same `0x30250000`, one 16-byte queue in each direction and a
single edge line at INTID `0x34`, driven on the guest side by XNU's `AppleVPIOP`. That is what the
node and `devices/sep.c` carry now.

**Field result (2026-12-09).** A third full `HV_SEP=1` boot (`8ba7180`) ran for two minutes, reached
setup, and again never touched the mailbox — with a correct `reg`, a working `ranges` translation and a
valid `interrupts` property. The iBoot banner says why: `Local boot, Board 0x20 (vma2ap)/Rev 0x0`.
`Board 0x20` is `VirtualMac2,1`, whose boot firmware is `AVPBooter.vmapple2`, and a vma2 guest has no
Secure Enclave: Apple ships `AVPSEPBooter` only for `vresearch1`, and the vma2 kernel's keystore is
`AppleVPKeyStore`, without a SEP (vmapple-cli research notes, `kernelcache.release.vma2`). The tree
agrees — its `/arm-io` has no IOP node of any kind, no `aop`, `ans`, `smc` or `sep`, because the
virtual board's kernel is built without those drivers. So neither wrapper shape could ever bind: the
node was not the variable, the platform is. The injection now reads `/chosen`'s `sepfw-load-at-boot`
(the board's own statement that it loaded SE firmware; `1` on a real Mac) and adds the node only when
that is non-zero, logging the value once per boot. An enclave on this VM needs the `vresearch1`
platform, not another property.

**Field result (2026-12-09, two guests, five boots).** The gate now answers from the firmware itself, and
the two guests answer differently: the macOS 27 tree (`mBoot-20457.61.4`, `Macmini9,1`, 573,440 bytes)
says `/chosen sepfw-load-at-boot=0` and keeps its tree untouched; the Sonoma 14 tree
(`iBoot-10151.140.19`, `Mac13,1`, 556,812 bytes) says `1, effective-security-mode-sep=0` and gets the
node (556,812 → 557,508). Neither guest touched the mailbox, in any of the five boots. So on this
board the node changes nothing either way, and the two screens seen in this round (macOS 27 asking to
reinstall, Sonoma's login window with no users) are not the enclave's: they are install-state
screens, and the one identity defect the log does show is a tree that Henge never found, which left
the guest half-identified at install time (see `CHANGELOG.md`).

Two consequences, and they decide the whole plan:

1. **The device tree needs a new node**, injected by us. `dt_fixup.c` today can only
   rewrite existing property values in place. But the tree is padded with zeroes to
   its last 16 KiB page, and steelbrain's QEMU patch for macOS 14+ guests
   (`/filesystems` with `DoNotUseSEP`) showed the way: append a node into the
   padding and cover it with the tree's length in the boot arguments. The same
   trick can append `/arm-io/sep` (or wherever the kext probes — to be confirmed
   from the kext's probe path, see "Open questions").
2. **The mailbox itself is small and fully documented** (below). Emulating it is
   tractable; the *policy* behind it (what the SEP answers to key requests) is the
   real work, and Stela is the only complete open reference.

## References

- **Stela** (GPL-2.0, same license as Henge): a complete software SEP — ASC wrapper,
  SEPROM prefix, sepOS boot policy, `sks`/`scrd`/`xart` services, credential
  handling. Its `stela-soc` crate (`asc.rs`, `sep/`) is the porting source.
- **m1n1** (GPL-3.0): SEP support only for aspeed-equipped real hardware; useful
  for protocol constants (e.g. RANDOM opcode 16 -> 116), not as a model.
- **Upstream QEMU**: no SEP device; no reference.
- **Apple's own VZ**: passes a *real* SEP through to the guest — unavailable to an
  iOS JIT app, which is the whole reason this work exists.

## Protocol (recovered constants)

### ASC wrapper registers (`iop,ascwrap-v4`; the hardware wrapper, kept for reference — this
board's mailbox is vpiop, Step 2; from Linux `rtkit-helper.c` and
`apple-mailbox.c`, cross-checked against the 26A434 `AppleASCWrapV4` kext)

| Offset  | Name          | Notes |
|---------|---------------|-------|
| `0x44`  | CPU_CONTROL   | bit 4 RUN, bit 5 HELD (cleared with RUN on stop) |
| `0x80`  | IDLE_STATUS   | `(v & 3) != 0` = idle (kext `_isIdle`) |
| `0x8110`| A2I_CONTROL   | bit 0 enable (held), bit 16 FULL, bit 17 EMPTY |
| `0x8114`| I2A_CONTROL   | bit 0 outbox enable, bits 23:20 waiting count, bit 17 EMPTY |
| `0x8800`| A2I_SEND0     | payload word (64-bit store) |
| `0x8808`| A2I_SEND1     | endpoint word; the store *commits* the message |
| `0x8830`| I2A_RECV0     | peek outbox head (payload, 64-bit load) |
| `0x8838`| I2A_RECV1     | pop outbox head; second word carries endpoint in low byte and a pre-pop count snapshot in bits 55:52 |

Wrapper span: `0x8840` bytes. A message is two 64-bit words: payload + endpoint
(endpoint in the low byte of the second word). Four level interrupts per ADT
`interrupts` list, in order: inbox-not-empty, inbox-empty, outbox-not-empty,
outbox-empty; `AppleA7IOP` takes index 1 as *inbox empty* and index 2 as *outbox
not empty*.

### SEP frame (payload of an endpoint-0 message; `AppleSEPManager::_sendMessageGated`)

```
byte 0     service      (0x00 control, 0xfd discovery, 0xfe boot, 0xff ROM, others = apps)
byte 1     tag          (0 = notify; != 0 = request, reply echoes the tag)
byte 2     opcode
byte 3     parameter
bytes 4-7  data
```

Services: CONTROL=0, DISCOVERY=0xfd, BOOT=0xfe, ROM=0xff; app services
`scrd`=10, `xarm`=0x10, `xars`=0x11, `sks`=0x12, `pnon`=0x13; MAX_SERVICE=0x1f.
SEP page = 16 KiB (DT property `aarch64`); capacities advertised per service:
`sks`/`xart` `[2,2,2,2]`, `pnon` `[7,7,5,5]` (SEP pages).

### ROM opcodes (`AppleSEPBooter::bootSEP`, `_bootAction`, `generateROMNonce`)

`PING`=1 (reply `PONG`=101), `STATUS`=2 (reply 102, data = state: 1 ROM, 2 TZ0),
`GENERATE_NONCE`=3 (reply 103, data = 160 bits), `NONCE_WORD`=4 (reply 104, five
little-endian words), `BOOT_TZ0`=5 (reply `TZ0_READY`=105), `BOOT_IMAGE`=6
(address in data, page-shifted by 12), `SEPART`=7, `RESUME`=8, `RANDOM`=16
(reply 116, 32 entropy bits), `CAPTURE_IBIC`=30 (tolerated reply: opcode 0, data 30),
`IBIC_WORD`=31, `TMM`=36, `PATCH`=37.

### Control opcodes (`AppleSEPControl`)

`NOP`=0, `OOL_IN_ADDR`=2, `OOL_OUT_ADDR`=3, `OOL_IN_LEN`=4, `OOL_OUT_LEN`=5,
`TTY_IN`=10, `SLEEP`=12, `WAKE`=13, `WAKE_FROM_NAP`=14, `NAP_AWAKE`=15 (notify),
`NAP_OK`=18, `NAP`=19, `SECURITY_MODE`=20, `OS_ACTIVE`=21 (notify), `SELF_TEST`=24,
`ERASE_INSTALL`=37, `L4_PANIC`=38, `SEPOS_PANIC`=39, `AP_SLEEP_READY`=42,
`ENTROPY`=54. Status lives in the parameter: 0 = success, 3 = device error.

### sks (`AppleSEPKeyStore`) — the goal

IPC header (v1 = 72 bytes, v2 = 80, SHA-256-truncated digest), opcodes include
`GET_CAPABILITIES`=0x4d, `SET_ENVIRONMENT`=0x2a, `NULL_D_KEY`=0x0a,
`GET_DEVICE_STATE`=0x19, `CLIENT_TERMINATE`=0x1b, Verify=0x21; replies set bit
0x80; `FAILURE`=0xff maps to `0xE00002BC` on the AP. `scrd` (ID 10) uses
`SCRDRequestPayload_v1`/`SCRDResponsePayloadHead`; unsupported = `0xE00002C7`.
The authoritative command set is what AppleCredentialManager's software executor
(the one `acm_fastsim=1` activates) sends — that executor is the reference for
every opcode we must answer.

## The plan

### Step 0 — settle the device-tree question (0.3.7 dumps it in the field)

The guest DT is built at runtime by the Apple firmware stack (AVPBooter + iBoot),
not baked into the ROM image. Until a DT dump from the running guest exists, the
probe path of `AppleSEPKeyStore` (which node name, which `reg`, which interrupts)
is inferred, not seen. The d19 diagnostic batch dumps `IODeviceTree` around
`/arm-io` and the kext's probe logs; that decides exactly what to inject.

**Update (2026-12-07): the IRQ encoding is no longer a single-source guess.** Three
independent projects agree that the vmapple DT carries *small raw interrupt numbers*
(UART=1, RTC=2, …), which the GIC layer maps to SPI INTIDs as `32 + number`:

- mainline QEMU's vmapple irqmap (UART=1, RTC=2, GPIO=5, IOSFC=0x10, GFX=0x11,
  AES=0x12, PCIE=0x20) wires its GIC at `32+SPI`;
- jprx/darwin-vm's `dt_fixup.py` gives the tunnel UARTs small raw numbers 1–4 with
  an `interrupt-parent` copied from uart0;
- Droid-VM's `run-macos-vm.py` builds a vmapple-style FDT from scratch and converts
  every DT interrupt to a GIC SPI with `interrupts + 32` (`gic-spi`).

Henge's injection (`interrupts = <0x13..0x16>` as raw u32, `VMAPPLE_IRQ_SEP = 0x13`)
sits in the same scheme. What remains unseen is the firmware's own tree: whether
`/arm-io` children carry `interrupt-parent`, what the AIC node looks like there, and
which numbers the firmware really assigns. 0.3.7 closes this with a one-shot dump:
when boot_args names the final tree, `dt_fixup.c` logs every `/arm-io` child's
`interrupts`/`interrupt-parent`/`device_type`/`compatible` once — field ground truth
for the injection, no field round needed to *see* it. AVPBooter itself was extracted
and checked (UniversalMac_14.6.1 → LZFSE+LZVN → `AVPBooter.vmapple2.bin`, 214 904 B,
SHA-256 `fd4973e4…` = the ROM's own hash): it carries no DT template — iBoot
synthesizes the tree, so the dump is the only PC-side dead end left.

### Step 1 — node injection in `dt_fixup.c`

Append a full node (`iop-sep,vpiop` + `iop-nub,sep` + the `aarch64` page-size
property, `reg` pointing at our MMIO window, four interrupts) into the tree's
zero padding, and extend the tree-length boot argument — the steelbrain approach,
already proven to work for `/filesystems` on macOS 14+ guests. This needs
`dt_fixup` to grow from "rewrite values in place" to "append a node + fix up the
length", which is a contained change: the walker already finds the tree, the
padding is contiguous zeroes, and the length lives in the boot args the fixup
already understands.

### Step 2 — `devices/sep.c`: the mailbox (vpiop, not ascwrap)

MMIO at `0x30250000` (`0x20250000` in the tree), 0x1000 bytes, one line at INTID `0x34`, edge.
The registers are vresearch101's vpiop: `+0x010` CTRL, `+0x014` STATUS (bit 31 ready, bits 3:0
W1C), `+0x018` IRQ_EN (bit 4 inbox, bit 5 outbox), `+0x01c`/`+0x020` the two queue summaries, and
the two 16-byte message windows at `+0x100` and `+0x200`; a message is sent by writing its last
word and popped by reading the last word of the inbox copy, which also carries the queue level in
bits 23:20. The hardware wrapper's `asc.rs` register model (RUN/HELD, `+0x8110`, `+0x8800`) is gone:
it belonged to a node the guest never matched.

**Field correction (2026-12-08, from the 0.3.x log's `/arm-io` dump).** The firmware
names every `/arm-io` child `0x10000000` below the address the machine serves it at:
`gfx` is `0x20200000` in the tree and `0x30200000` in `vmapple.h`, `gic` `0x0` and
`0x10000000`, `pcie` `0x30000000` and `0x40000000`. The injected node was written
with the machine's address, so the guest went to `0x30250000` — which, in the
machine's map, is nothing at all (and the PCIe ECAM window covers it) — and the
wrapper never saw a single access. It is now written at `0x20250000`. The same
dump shows the cells are INTIDs, not SPI numbers (`aes` is `0x32`, the AES line at
`32 + 0x12`), and that the guest's own `avp-rtc` node claims `0x33`, so the SEP
moved off `0x13` to `0x14..0x17`.
The skeleton implements the full wrapper semantics from `asc.rs` (RUN/HELD,
outbox enable, send/peek/pop, occupancy count, the four level lines) and the whole
ROM phase (`PING`/`STATUS`/nonce/`RANDOM`/`CAPTURE_IBIC`/`BOOT_TZ0`), with replies
computed inline on send — the fastest permitted completion, which is also what the
real hardware's latency budget tolerates. Off unless `HV_SEP=1`; `HV_SEP_LOG=1`
logs every register access.

### Step 3 — the message protocol, then control + discovery services

What the first message carries is not documented: the frame is assumed to ride the first word (as it
does on the hardware wrapper) and the endpoint the next, and `sep: first message from the AP: <word0>
<word1>` prints it raw on the next boot even without `HV_SEP_LOG=1`. That line decides whether the
SEP protocol below it can stay as it is or has to be reframed; `sep_receive` answers the service, tag,
opcode and data the frame already defines, so nothing has to be invented before the words are seen.


`CONTROL` (the sleep/wake/erase/self-test set above) and `DISCOVERY` (fourcc name,
then the four capacity bytes, advertised once, name before capacities). This is
what turns "a ROM that answers PING" into "a SEP the OS believes is booted":
`OS_ACTIVE` notify, `SECURITY_MODE`, then discovery, then app services.

### Step 4 — `sks`/`scrd`: the actual sign-in fix

Port Stela's `keystore.rs`/`credentials.rs` semantics: `GET_CAPABILITIES`,
`SET_ENVIRONMENT`, key generate/import/wrap/verify, and the `scrd` payload
head. Policy question this answers honestly: Stela's model *refuses* what a real
SEP would do with Apple-held keys (it has no iBIC, no sealed storage). For
sign-in what matters is that `SecKeyCreateRandomKey` and friends succeed with a
locally-generated, persisted key — Stela's store does exactly that (a file-backed
key store), which is also what Henge can do inside the app's container.

### Step 5 — field validation

With `HV_SEP=1` and the DT node injected: boot the guest, watch `AppleSEPKeyStore`
probe, boot the SEP, then attempt sign-in. The 0xE00002E2 chain either breaks at
the entitlement gate (then the gate's inputs — board-id, EcID — must be fed from
somewhere real) or it doesn't, and the logs say which.

## Open questions

- Where exactly does `AppleSEPKeyStore` probe (node path, compatible strings)?
  -> d19 DT dump + kext strings.
- Does the AP-side boot chain (`AppleSEPBooter` in the kernel) *require* a
  successful sepOS boot before it will even hand key requests to the kext, or
  does the kext degrade gracefully? -> Stela's ROM prefix answers no to
  sepOS-active claims; whether macOS tolerates that for `sks` is the empirical
  question step 5 answers.
- EcID/board-id: real SEP answers include an ECID. What does the guest's
  credential path do with a missing one? (Stela: refuses attestation, serves
  local keys.)
- `hv_vmm_present` zeroing (already in) may matter here: some gates check
  virtualization presence directly. Untested interaction.

## Licensing

Stela is GPL-2.0; Henge is GPL-2.0. Porting Stela's SEP semantics (constants,
protocol structure, policy shapes) into `devices/sep.c` is compatible; the
resulting code stays under Henge's license terms.