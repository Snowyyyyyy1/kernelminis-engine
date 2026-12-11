#!/bin/sh
# [PROTOCOL]: Update this header on change, then check Tools/aot_gen/README.md
# Build the root image record_suite.sh records on: an Alpine minirootfs plus the packages of
# OpenMinis' AOJIT images.json and the tools the training workloads call.
#
#   make_record_root.sh <root> <alpine-minirootfs.tar.gz> <images.json>
#
# <root> must not exist. The guest needs network (apk, pip and npm download).
#   HARNESS=<path to minis-harness>   (default: Tools/minis-harness build)
set -eu
[ $# -eq 3 ] || { sed -n '3,9p' "$0"; exit 1; }
root=$1 rootfs=$2 images=$3
here=$(cd "$(dirname "$0")" && pwd)
harness=${HARNESS:-$here/../minis-harness/.build/debug/minis-harness}

field() { python3 -c 'import json,sys; print(" ".join(json.load(open(sys.argv[1]))["packages"][sys.argv[2]]))' "$images" "$1"; }
apk=$(field apk) pip=$(field pip) npm=$(field npm)
# Beyond images.json: npm and pip install the rest; sshd serves the ssh workload inside the guest;
# git and curl run in the shell and network cases.
extra="npm py3-pip git curl openssh-server openssh-sftp-server"

"$harness" make-root "$root" "$rootfs"
SWIPTERM_AOT=0 "$harness" --command-timeout 3600 exec-file "$root" "set -e
apk add -q $apk $extra
pip install -q --break-system-packages $pip
npm i -g --no-audit --no-fund $npm
apk info -v | sort > /root/record-root-packages.txt
wc -l < /root/record-root-packages.txt"
