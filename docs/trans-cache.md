# Persistent translation cache

Henge can keep the code it translated for a guest and place it again on the next boot, so the
instructions a boot runs first are not decoded and emitted a second time. It is off unless a path
is given to it, and it is a cache: a block it cannot vouch for is translated as usual.

## Turning it on

```sh
HV_TRANS_CACHE=/path/to/trans.cache
```

`HV_TRANS_CACHE_LOAD` and `HV_TRANS_CACHE_DUMP` override the path for reading and writing. Inside
Henge, a line in `Documents/henge-env.txt` is passed to the engine, so the Mac's name can carry it:

```
HV_TRANS_CACHE=/var/mobile/Documents/trans.cache
```

The log says what happened at both ends:

```
hengevm: trans cache: 23118 plans (18.4 MB) from /var/mobile/Documents/trans.cache
hengevm: trans cache: wrote 23118 plans (18.4 MB) to /var/mobile/Documents/trans.cache
```

## What it stores

A plan is what `hv_translate_emit` produced for one block, before `hv_translate_place` patched
anything: the hot part's words, the cold part's (with the literal pool), the branches between the
two parts, and the chainable exits with where each goes. Placing a plan is the second half of
translation, run again; the first half -- decoding the guest, choosing what to emit -- does not
happen.

Nothing in the file is a host address. The only two values in a pool that are pointers (the RAM
region's host pointer and its per-page code map) are written as an offset and the region's index,
and placement turns them back into this run's pointers. A block whose pool holds an address the
format cannot move -- code in the JIT region itself -- is not cached at all.

## What makes an entry usable

The exact guest bytes. An entry keeps the FNV-1a of the instructions it was translated from, and
`lookup()` compares it against the page it is about to translate, at the same VA, PA and flags.
So a cache from another boot, another macOS build or another machine is skipped block by block,
and a page whose code changed never runs a stale translation. A block is only replayed where it
was translated for: the same virtual address in the same physical page.

The whole file is refused when the emitter's fingerprint differs -- the format's version, every
knob, `HV_MAX_BLOCK_INSNS`, `sizeof(HvBlock)` and whether the machine chains and takes slow memory.
The per-block hash cannot see that case: the same bytes translated by a different emitter.

## When it is used

On a miss in `lookup()`, before translating: a matching plan is placed instead. Nothing is placed
at start-up, which is the mistake phase 2 made -- replaying there ran before the firmware was in
guest RAM, so the bytes were not there to check, and every entry whose page generation matched
(which a fresh boot's all do) placed whatever memory held at the time.

A full flush keeps the plans: a plan is the translation of a page's bytes, and those do not change
because the JIT region was emptied. Replayed blocks are re-chained to the same targets as fresh
ones, and their exit slots are handed out again -- a slot number means nothing across a boot.

## Bounds

The cache holds 65536 entries and 24 MB of plans per boot; recording stops when either is full, so
what is kept is what a boot translated first. The arena's size is also the file's: about 24k plans
for an ordinary mix of blocks. The two are `hv_trans_cache_init`'s arguments in `core/machine.c`.

## What is not tested here

The format, the hash, the index, a file from another emitter and a damaged file are covered by
`tests/test_trans_cache.c`. Placement from a plan runs on the same path as placement of a fresh
translation and is not exercised without an arm64 host: the sandbox this was written in can
syntax-check `core/translate.c` and compile the cache, not run a guest. A boot with the cache on,
then a second boot, and the two log lines above with the second boot translating less, is the
measurement that says whether it is worth its file.
