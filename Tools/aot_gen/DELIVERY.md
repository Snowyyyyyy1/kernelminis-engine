# AOT delivery table

Corpus made on 2026-12-10 on Alpine 3.21.0 (`root-full`, a clone of the production root image plus
the packages below), macOS, JIT on, `SWIPTERM_JIT_HEAT=255`, features pinned to A13.

| module | package recorded |
|---|---|
| musl, busybox, zlib | musl 1.2.5-r8, busybox 1.37.0-r8, zlib 1.3.1-r2 (the seed's own versions) |
| python | python3 3.12.16-r0, plus py3-numpy 2.1.3, pandas 2.2.3, matplotlib 3.9.3, pillow 11.0.0, lxml 5.3.0, cryptography 44.0.0 |
| node | nodejs 22.23.5-r0, npm 10.9.1, MCP servers of OpenMinis `images.json` |
| crypto, ssl, sqlite | libcrypto3/libssl3/openssl 3.3.7-r2, sqlite-libs 3.48.0-r4 |
| images | libwebp 1.4.0-r0, libjpeg-turbo 3.0.4-r0 |
| tools | git 2.47.3, curl 8.14.1, openssh-client 9.9_p2-r1, ripgrep 14.1.1, github-cli 2.63.0, bzip2 1.0.8 |
| kernel | Linux 6.12.120-swipterm |

Recorded and emitted 7,268 pages / 191,630 blocks (98.86 MiB of code, `AOT_CODE_VERSION` 2, position
independent), with 156,608 family entries.

## Coverage (macOS, `cases.json`, 50 cases of OpenMinis' AOJIT suite)

| group | JIT-compiled blocks, AOT off | AOT on | hot blocks covered |
|---|---|---|---|
| holdout (not in any recording) | 44,637 | 2,633 | 94% |
| trained | 102,494 | 2,319 | 98% |

(JIT, heat 255.) The same runs at heat 32 give 78% and 70%: the table leaves out blocks that ran
fewer than 255 times, on purpose.

## Speed without a JIT (what a phone without a debugger gets)

| group | AOT off | AOT on |
|---|---|---|
| holdout | 13 s | 5 s |
| trained | 229 s | 74 s |

## Other package versions (family match)

`root-full` after `apk upgrade` (musl 1.2.5-r8 → r12, busybox 1.37.0-r8 → r15, zlib 1.3.1-r2 → 1.4-r0),
no JIT, same table:

| group | AOT off | exact match only (`SWIPTERM_AOT_FAMILY=0`) | exact + family |
|---|---|---|---|
| holdout | 13 s | 6 s | 5 s |
| trained | not measured | 160 s | 100 s |

In the trained run the family match bound 40,521 blocks on 3,241 pages that had no exact match. Case
exit codes are identical across all runs; `shell.selfmod`, `ssh.cmd_x8` and `ssh.scp_10m` fail in every
run, AOT off included (the cases mode starts no sshd).

## Not covered

* Other versions of the packages above: blocks whose own words changed, or whose in-page branch
  targets would leave the page at the new position, are not bound.
* Packages outside this list.
* Real iPhone: not measured. The feature pin is meant to make kernel and library pages identical to the Mac's.
