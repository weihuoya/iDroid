#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Stops the Rocknix guest system: every ikernel process and every gpu-host that comes from
# a test run. Guest processes carry their own comm (backboardd, SpringBoard, ...), so match
# /proc/PID/exe rather than process names; matching comm would leave every forked guest
# process behind.
#
#   scripts/rocknix/dev/stop-guests.sh

for _ in 1 2 3 4 5; do
    found=0
    for p in /proc/[0-9]*; do
        exe=$(readlink "$p/exe" 2>/dev/null) || continue
        case "$exe" in
            */ikernel|*/ikernel\ \(deleted\)|*/gpu-host|*/gpu-host\ \(deleted\))
                kill -9 "${p#/proc/}" 2>/dev/null || true
                found=1
                ;;
        esac
    done
    [ "$found" -eq 0 ] && exit 0
    sleep 0.5
done
exit 0
