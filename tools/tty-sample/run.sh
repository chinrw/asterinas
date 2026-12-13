#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
ulimit -c 0
# Rotate the order to avoid measuring warmup differences between variants.
echo "TTY_BEGIN $(uname -sr)"
i=0
while test "$i" -lt 100; do
    i=$((i+1))
    case $((i%4)) in
        0) order='old quiet new fixed';;
        1) order='quiet new fixed old';;
        2) order='new fixed old quiet';;
        3) order='fixed old quiet new';;
    esac
    for kind in ${KINDS:-vt pty}; do
        for v in $order; do
            echo "TTY_CASE $kind $v $i"
            rc=0
            "./$kind/sample_$v" </dev/null || rc=$?
            echo "TTY_RC $kind $v $i $rc"
        done
    done
done
echo 'TTY_DONE'
