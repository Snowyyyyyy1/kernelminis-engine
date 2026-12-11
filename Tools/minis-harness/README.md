# minis-harness

`minis-harness` boots a root image with this engine on macOS (arm64) and runs
commands in it. The AOT recorder (`Tools/aot_gen/record_suite.sh`) uses it.

## Build

```sh
cd Tools/minis-harness
./build.sh
```

The engine package must already contain `Frameworks/LibSwipterm.xcframework`
and `Frameworks/LibSwiptermKernel.xcframework` (see the top-level README).
The default dependency is the engine checkout two directories up. To use another
checkout, set `SWIPTERM_KIT_PATH` to its absolute path. `build.sh` passes
`--manifest-cache none` so that a changed `SWIPTERM_KIT_PATH` is not ignored.

## Commands

Every command except `make-root` takes a root-image directory that contains `swipterm.json`
(metadata version 2) and `root.ext4`.

```sh
.build/debug/minis-harness boot-test <root>
.build/debug/minis-harness mount-test <root> <disposable-host-dir>
.build/debug/minis-harness exec-file <root> 'uname -a; id'
.build/debug/minis-harness --boot-timeout 30 --command-timeout 20 exec-file <root> '<command>'
.build/debug/minis-harness make-root <new-root> alpine-minirootfs-3.21.0-aarch64.tar.gz
```

- `boot-test` boots, waits for `swiptermd`, runs `/bin/sh`, and checks stdout and stderr.
- `mount-test` mounts the host directory read-write at `/run/minis-host/test` and checks visibility both ways.
- `exec-file` runs the command through `/bin/sh -c` in the guest and exits with its status.
- `make-root` writes a new root image directory from tar layers (tested with .tar.gz), the first at the bottom.

## Environment

- `MINIS_HARNESS_JIT=0` disables the JIT, as on an iPhone without a debugger.
- `MINIS_HARNESS_HOSTDIR=<dir>` mounts a host directory read-write at `/run/minis-host/work` before `exec-file`.
- `SWIPTERM_AOT=0` disables the precompiled code; `SWIPTERM_AOT_FAMILY=0` keeps only exact page matches. `SWIPTERM_AOT_RECORD=<file>` records JIT pages for the AOT generator.

## Safety

`mount-test` and `MINIS_HARNESS_HOSTDIR` give guest code write access to the host
directory. Use a disposable directory. `exec-file` runs the command inside the
guest, not in the host shell.
