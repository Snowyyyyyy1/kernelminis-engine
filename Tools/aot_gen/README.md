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
packages of that tree's `images.json` installed (see DELIVERY.md for the exact set).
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

A block is keyed by `(page content hash, el, world, traps, quarter, index)`. The hash is FNV-1a
over the 1024 instruction words of the 4 KiB page. A page that changes content, for example after
a package upgrade, loses its blocks and runs on the interpreter; unchanged pages keep theirs.
`quarter` is bits 12-13 of the physical address. With a 16 KiB guest granule the emitter links a
page to its siblings inside the same 16 KiB frame, so the code depends on that position.

## What is baked into a block

Nothing but instruction words and branches. Guest addresses come from `X_VA` at run time. Every
branch out of the block is a relocation: to an interpreter handler (`Lcpu_fast_base+offset`), to a
C helper (`vmm_timer_ticks`, `vmm_vcpu_wfe_notify_write`, `cpu_fp_enter_guest_slow`), or to a
sibling block of the same page. Counter reads (`cntvct`) take the portable `vmm_timer_ticks` path
because the native-timer shortcut depends on the host.

## Limits

* The blocks and the interpreter share one section; branches reach +-128 MiB, so the generator stops
  at 100 MiB of code.
* AOT blocks are not chained to blocks on other pages and not re-linked at run time.
* `swipterm_aot_set_enabled(false)` or `SWIPTERM_AOT=0` affects pages decoded afterwards.
