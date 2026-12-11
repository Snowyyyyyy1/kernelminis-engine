#!/bin/sh
# [PROTOCOL]: Update this header on change, then check Tools/aot_gen/README.md
# Record the OpenMinis AOJIT per-module training workloads as AOT corpus.
#
#   record_suite.sh <root> <record-file|-> [workload...]
#
# <root>          a root image directory (swipterm.json + root.ext4) with the packages of
#                 deps/ish/benchmark/aojit/images.json installed. Work on a clone: the run writes to it.
# <record-file>   appended to (SWIPTERM_AOT_RECORD). '-' records nothing (measuring run).
# workload...     subset of: musl busybox zlib python tls sqlite pil numpy pyext rg gh ssh node
#
# The suite is read from the OpenMinis tree and not copied into this repository:
#   OPENMINIS_AOJIT_GUEST=<OpenMinis>/deps/ish/benchmark/aojit/guest   (required)
#   HARNESS=<path to minis-harness>                                   (default: Tools/minis-harness build)
# JIT is on (macOS runs it without a debugger). SWIPTERM_AOT=0 keeps already linked blocks out of
# the way, so the record is complete rather than only what the current table misses.
#   AOT_SUITE_MODE=train (default) | cases | holdout | trained
#       cases: the 50 A/B cases of cases.json instead of the recording workloads; holdout: only
#       those no recording workload covers; trained: the rest. They measure coverage.
#   SWIPTERM_AOT=0|1  is passed through when set; it defaults to 0 in train mode.
#   SWIPTERM_JIT_HEAT  executions before a block is compiled (train mode default 255, the maximum):
#       only code that runs often enters the corpus, which halves it with no loss of speed.
set -eu
[ $# -ge 2 ] || { sed -n '3,16p' "$0"; exit 1; }
root=$1 record=$2; shift 2
: "${OPENMINIS_AOJIT_GUEST:?set OPENMINIS_AOJIT_GUEST to deps/ish/benchmark/aojit/guest of the OpenMinis tree}"
here=$(cd "$(dirname "$0")" && pwd)
harness=${HARNESS:-$here/../minis-harness/.build/debug/minis-harness}

stage=$(mktemp -d "${TMPDIR:-/tmp}/aot-suite.XXXXXX")
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/aojit"
cp -R "$OPENMINIS_AOJIT_GUEST/." "$stage/aojit/"
cp "$OPENMINIS_AOJIT_GUEST/../images.json" "$stage/aojit/"
cp "$here/workloads/suite-train.sh" "$stage/suite-train.sh"
mode=${AOT_SUITE_MODE:-train}
if [ "$mode" != train ]; then
    python3 "$here/workloads/cases-gen.py" "$OPENMINIS_AOJIT_GUEST/cases.json" "$stage/cases.sh" "$([ "$mode" = cases ] && echo all || echo "$mode")"
fi
[ "$mode" = train ] && : "${SWIPTERM_AOT:=0}" "${SWIPTERM_JIT_HEAT:=255}"
[ -n "${SWIPTERM_JIT_HEAT:-}" ] && export SWIPTERM_JIT_HEAT
[ "$record" = - ] && unset SWIPTERM_AOT_RECORD || export SWIPTERM_AOT_RECORD="$record"
[ -n "${SWIPTERM_AOT:-}" ] && export SWIPTERM_AOT
MINIS_HARNESS_JIT=${MINIS_HARNESS_JIT:-1} MINIS_HARNESS_HOSTDIR="$stage" MODE=$mode \
"$harness" --command-timeout 7200 exec-file "$root" "MODE=$mode TRAIN='$*' sh /run/minis-host/work/suite-train.sh"
