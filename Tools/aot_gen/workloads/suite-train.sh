#!/bin/sh
# Guest side of record_suite.sh: runs the per-module recording workloads of the OpenMinis AOJIT
# suite (deps/ish/benchmark/aojit/guest) inside one boot, so every block lands in one record file.
# The suite is mounted read-write at /run/minis-host/work/aojit; it is copied to /tmp/aojit because
# its scripts expect that path.
#   TRAIN="musl busybox ..."   subset (default: all)
# Prints "== <name> <seconds>s" per workload so a slow or failing one is visible.
A=/tmp/aojit
rm -rf $A && cp -R /run/minis-host/work/aojit $A || exit 1
cp /run/minis-host/work/aojit/images.json $A/ 2>/dev/null
export MPLCONFIGDIR=$A/.mpl
cd /tmp

now() { date +%s; }
run() {                     # run <name> <command...>
    name=$1; shift
    case " ${TRAIN:-all} " in *" all "*|*" $name "*) ;; *) return 0 ;; esac
    t0=$(now)
    "$@" > /tmp/train-$name.log 2>&1
    rc=$?
    echo "== $name $(( $(now) - t0 ))s rc=$rc $(tail -c 120 /tmp/train-$name.log | tr '\n' ' ')"
}

echo "== setup"
sh $A/setup.sh > /tmp/train-setup.log 2>&1; echo "setup rc=$? $(tail -c 100 /tmp/train-setup.log | tr '\n' ' ')"

# ssh/scp talk to an sshd in the same guest (the Linux kernel allows what iSH could not)
(sh $A/ssh/keys.sh | sh $A/ssh/server.sh 2222 > /tmp/sshd.log 2>&1 &)
n=0; while ! nc -z 127.0.0.1 2222 2>/dev/null && [ $n -lt 100 ]; do sleep 0.1; n=$((n + 1)); done

if [ "${MODE:-train}" != train ]; then
    t0=$(now)
    sh /run/minis-host/work/cases.sh
    echo "== cases-total $(( $(now) - t0 ))s"
    echo "== all-done"
    exit 0
fi

run musl     sh $A/shell/musl_train.sh
run busybox  sh $A/busybox/busybox_train.sh
run zlib     sh $A/zlib/zlib_train.sh
run python   sh $A/py/python_train.sh
run tls      sh $A/net/tls_train.sh
run sqlite   sh $A/net/sqlite_train.sh
run pil      sh $A/pil/pil_train.sh
run numpy    sh $A/doc/numpy_train.sh
run pyext    sh $A/pyext/pyext_train.sh
run rg       sh $A/rg/rg_train.sh
run gh       sh $A/gh/gh_train.sh
run ssh      sh $A/ssh/ssh_train.sh
run node     sh $A/node/node_train.sh
echo "== all-done"
