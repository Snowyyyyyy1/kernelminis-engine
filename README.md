# kernelminis-engine

The Linux engine of [KernelMinis](https://github.com/Snowyyyyyy1/KernelMinis).
It is a modified copy of SwiptermKit by nekohasekai, distributed under the
GNU General Public License v3 or later (see `LICENSE` and `COPYING`).

**KernelMinis and this repository are not affiliated with, endorsed by, or
supported by the authors of Swipterm or SwiptermKit.** Do not report problems
with this engine to them. The Swift module and C symbols keep their upstream
names (`SwiptermKit`, `swipterm_*`) only so that the code stays compatible with
upstream; they do not name this project.

## Changes from upstream

Upstream base: SwiptermKit commit `3e36254` (2026-12-08). Changes, all made in
December 2026:

- **Precompiled guest code (AOT).** Guest pages recorded on macOS are compiled
  ahead of time into the library, so common code (kernel, musl, BusyBox, Python,
  Node and others) runs natively on iOS without a debugger-granted JIT. See
  `Tools/aot_gen/README.md`. Blocks are position independent and also bind by
  content on pages with no exact match, so updated packages keep most of their
  precompiled code. Files: `VMM/cpu/cpu_aot.inc` (new),
  `VMM/cpu/cpu_fast_arm64.S`, `VMM/cpu/cpu_exec.c`, `VMM/cpu/cpu_jit.inc`,
  `Tools/aot_gen/` (new), `Tools/minis-harness/` (new).
- **CPU feature baseline.** The guest-visible and JIT-used CPU features are
  pinned to an A13 (ARMv8.4) baseline so that code generated on a newer Mac runs
  on older iPhones. `SWIPTERM_CPU_BASELINE=0` turns this off. Files:
  `VMM/cpu/cpu_sysreg.c`, `VMM/cpu/cpu_internal.h`.
- **Pipe standard I/O for spawned processes** and AOT statistics in the Swift
  API. Files: `Sources/SwiptermKit/LinuxProcess.swift`,
  `Sources/SwiptermKit/LinuxRuntime.swift`, `VMM/host/vmm_api.c`,
  `VMM/include/CSwiptermKit/swipterm.h`, `Guest/swiptermd/proc_pty.c`,
  `Package.swift`, `Tests/` (new).
- **Release workflow.** `.github/workflows/release.yml` publishes the guest and
  kernel artifacts to this repository (the kernel is mirrored from upstream when
  its inputs are unchanged) and records the AOT corpus on a macOS runner before
  it builds the frameworks. Files: `.github/workflows/release.yml`,
  `internal/artifact/artifact.go`, `Tools/aot_gen/record.env`,
  `Tools/aot_gen/make_record_root.sh`.

## Build

```sh
make                                   # go run ./internal/cmd/build_libswipterm
go run ./internal/cmd/build_kernel     # needs Docker; builds the kernel framework
```

`make` downloads the guest and kernel artifacts of the matching tags from this
repository's releases with `gh`. Without generated AOT tables the library builds
and runs with the interpreter and the JIT only. To add precompiled code, follow
`Tools/aot_gen/README.md`. Generated tables are not committed: they are hundreds
of megabytes of code translated from third-party binaries.

### Released frameworks

The release workflow publishes `LibSwipterm.xcframework.zip` with an AOT table
recorded in CI. That table is machine code translated from the guest programs
the recording runs: the Linux kernel of the `kernel.*` release, and the Alpine
Linux 3.21 packages that `Tools/aot_gen/make_record_root.sh` installs (musl,
BusyBox, zlib, Python, Node.js, OpenSSL, SQLite and others), each under its own
license. Their corresponding source is the Alpine 3.21 source of those package
versions (https://gitlab.alpinelinux.org/alpine/aports, branch `3.21-stable`)
and, for the kernel, `internal/cmd/build_kernel`. The package list of each
recording is printed in the workflow log.

---

The upstream README follows unchanged.

<h1 align="center">SwiptermKit</h1>

<p align="center">A Linux engine for iOS.</p>

## Requirements

- iOS 15.0+

## Architecture

- VMM: A high-performance user-space system emulator that boots unmodified Linux kernels without JIT or hypervisor entitlements, and runs guest code through a native ARM64 JIT when the host has prepared executable memory.
- Root Image Builder: Builds bootable ext4 root images from distribution rootfs archives, OCI images pulled from registries or loaded from `docker save` and OCI layout archives, and kernel packages on the host.
- Guest Runtime (`swiptermd`): A lightweight initramfs and guest agent handling terminal sessions, file transfer, host integration, and system init handoff.
- Network Stack: High-performance user-space NAT networking and automatic port mirroring built on [sing-tun](https://github.com/SagerNet/sing-tun).

## License

```text
Copyright (C) 2026 by nekohasekai <i@sekai.icu>

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program. If not, see <http://www.gnu.org/licenses/>.

In addition, no derivative work may use the name or imply association
with this application without prior consent.
```
