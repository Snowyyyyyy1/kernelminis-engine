# aot_gen: ahead-of-time translated blocks

The JIT turns guest ARM64 into host ARM64 at run time. On iOS that needs a debugger attached,
because only a debugged process may map executable memory. Code linked into the signed app needs
no such grant. `aot_gen` runs the same emitter offline and links its output into `LibSwipterm`.

## Pipeline

1. **Record** (macOS, JIT on). Run real workloads. Each block the JIT compiles is logged with its
   page. Set `SWIPTERM_AOT_RECORD=<file>` and `LinuxRuntime.prepareJIT()`; the file is append-only,
   so several runs can share one file.
2. **Generate.** `Tools/aot_gen/apply.sh <record>...` writes `build/generated/aot_blocks.inc` and
   `aot_table.inc` and invalidates the assembled object.
3. **Build.** `go run ./internal/cmd/build_libswipterm`. `cpu_fast_arm64.S` includes both files when
   they exist; without them the table is empty and nothing changes.

`record_suite.sh` records the per-module training workloads of the OpenMinis AOJIT suite
(`deps/ish/benchmark/aojit/guest`: musl, busybox, zlib, python, TLS, sqlite, Pillow, numpy/pandas/
matplotlib, python extensions, rg, gh, ssh/scp, node and MCP servers). The suite is read from the
OpenMinis tree (`OPENMINIS_AOJIT_GUEST`), not copied here. It needs a root image clone with the
packages of that tree's `images.json` installed; `make_record_root.sh <root> <minirootfs.tar.gz>
<images.json>` builds one (`minis-harness make-root`, then apk, pip and npm in the guest).
`workloads/` also holds three small scripts of the first corpus; they use the same record file.

Record with `SWIPTERM_JIT_HEAT=255` (the default of `record_suite.sh` in train mode): only blocks
that ran 255 times enter the corpus. That halves it with no loss of speed and keeps it under the
100 MiB code limit.

## Measuring coverage

`AOT_SUITE_MODE=holdout|trained|cases record_suite.sh <root> -` runs the 50 A/B cases of OpenMinis'
`cases.json` (`holdout` = the ones no recording workload covers) and prints `jitcompiled=`, the blocks
the run-time JIT still compiled. Run it with `SWIPTERM_AOT=0` and `=1`, JIT on and
`SWIPTERM_JIT_HEAT=255`: coverage of hot blocks = 1 - on/off. With `MINIS_HARNESS_JIT=0` the same runs
give the wall time a phone without a debugger sees. Results: DELIVERY.md.

## Portability

* `cpu_host_features()` is pinned to the A13 feature set (`CPU_FEATURE_BASELINE`). Blocks are made on
  a Mac and run on a phone, so they must not use an instruction an A13 lacks. The guest also reads
  these bits, so Linux and libc make the same choices on every host and the same pages come out.
  `SWIPTERM_CPU_BASELINE=0` switches the pin off (a table made under it is then rejected).
* The table carries an ABI fingerprint (`aot_abi()`): layout constants, block size, host feature
  set and `AOT_CODE_VERSION`. Bump `AOT_CODE_VERSION` when the emitter's output changes without a
  layout change. A mismatch ignores the table (`LinuxRuntime.aotTableState == .rejected`).

## Matching

Exact match first. A page is keyed by `(page content hash, el, world, traps)`. The hash is FNV-1a
over the 1024 instruction words of the 4 KiB page. A hit binds every block recorded on that page.

Family match second, for a page with no exact hit (for example the same library after a package
upgrade, where code moved inside the page or a neighbour changed). Each block is also listed by
content: the hash of its first 4 words (the head), the hash of all its words (the body), its traps,
el/world and how far it may move. The runtime scans the page: a 2^20-bit filter on the head rejects
almost every index, a binary search finds the candidates, and the body hash confirms the block
before it is bound at the new index. `SWIPTERM_AOT_FAMILY=0` turns the family match off.

## What is baked into a block

Nothing that depends on where the page sits. Every AOT entry comes from the dispatcher, so `X_IR`
holds the entry's IR slot: IR addresses are `X_IR + (index - start) * 32`, and guest PCs are
derived from `X_IR - X_PAGE` and `X_VA`. ADRP stays relative to `X_VA` (same 4 KiB page). A block
may move inside its page as long as its in-page branch targets stay inside the page; the generator
records that range. Every branch out of the block is a relocation to an interpreter handler
(`Lcpu_fast_base+offset`) or a C helper (`vmm_timer_ticks`, `vmm_vcpu_wfe_notify_write`,
`cpu_fp_enter_guest_slow`). Counter reads (`cntvct`) take the portable `vmm_timer_ticks` path because
the native-timer shortcut depends on the host.

## CI

`.github/workflows/release.yml` records the corpus on a macOS arm64 runner for each binary release:
`make_record_root.sh` builds the recording root from the pinned Alpine minirootfs and the packages of
the pinned `images.json` (`record.env`), `record_suite.sh` records, `apply.sh` generates, and the
library is rebuilt. The holdout cases then run without a JIT as a check. `Tools/aot_gen` and
`Tools/minis-harness` are inputs of the binary tag, so changing them makes a new binary release.

## Limits

* The blocks and the interpreter share one section; branches reach +-128 MiB, so the generator stops
  at 100 MiB of code.
* AOT blocks are not chained to each other; each exit returns to the dispatcher.
* `swipterm_aot_set_enabled(false)` or `SWIPTERM_AOT=0` affects pages decoded afterwards.
