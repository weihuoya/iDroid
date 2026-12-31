#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Runs one guest test program against a temporary gpu-host and ikernel on the Rocknix device,
# in its own GPU socket and scratch directory. Any system already running on the device is
# stopped first, since the test takes over the GPU host and memory arena.
#
#   scripts/rocknix/dev/gpu-test.sh [options] PROGRAM [ARGS...]
#
# PROGRAM is an executable in the guest root (e.g. metaltri, metalfetch): a name is looked up
# under /usr/local/bin, a path starting with / is used as the guest path.
#
# Defaults point at the deployment under /storage/iDroid; override with --ios,
# --host, --lib or --ikernel, or IDROID_ROCKNIX_DIR.
#
# Options:
#   --ios DIR       iOS directory (default /storage/iDroid)
#   --host PATH     gpu-host binary (default $IOS/gpu-linux/bin/gpu-host)
#   --lib PATH      libreims_vgpu.so (default $IOS/gpu-linux/lib/libreims_vgpu.so)
#   --ikernel PATH  ikernel binary (default $IOS/bin/ikernel)
#   --work DIR      work directory (default build/rocknix-dev/gpu-test.XXXXXX under the repo)
#   --timeout SEC   guest timeout (default 15)
#   --keep          keep the work directory and its logs
#   -h, --help      print this help
set -u
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$SCRIPT_DIR/../../.." && pwd)
IOS=${IDROID_ROCKNIX_DIR:-/storage/iDroid}
HOST=
LIB=
IK=
WORK=
KEEP=0
TIMEOUT=15

usage() {
    awk 'NR > 2 && /^#/ { sub(/^# ?/, ""); if (length) print; next } NR > 2 { exit }' "$0"
}

while [ $# -gt 0 ]; do
    case "$1" in
        --ios) IOS=$2; shift 2 ;;
        --host) HOST=$2; shift 2 ;;
        --lib) LIB=$2; shift 2 ;;
        --ikernel) IK=$2; shift 2 ;;
        --work) WORK=$2; shift 2 ;;
        --timeout) TIMEOUT=$2; shift 2 ;;
        --keep) KEEP=1; shift ;;
        -h|--help) usage; exit 0 ;;
        --) shift; break ;;
        -*) echo "gpu-test.sh: unknown option $1" >&2; usage >&2; exit 2 ;;
        *) break ;;
    esac
done
if [ $# -lt 1 ]; then
    echo "gpu-test.sh: missing PROGRAM" >&2
    usage >&2
    exit 2
fi
TEST=$1
shift
HOST=${HOST:-$IOS/gpu-linux/bin/gpu-host}
LIB=${LIB:-$IOS/gpu-linux/lib/libreims_vgpu.so}
IK=${IK:-$IOS/bin/ikernel}
ROOT=$IOS/root
for f in "$HOST" "$LIB" "$IK"; do
    [ -e "$f" ] || { echo "gpu-test.sh: missing $f" >&2; exit 1; }
done
case "$TEST" in
    /*) PROG=$TEST ;;
    *) PROG=/usr/local/bin/$TEST ;;
esac
[ -e "$ROOT$PROG" ] || {
    echo "gpu-test.sh: missing guest program $ROOT$PROG" >&2
    exit 1
}
if [ -z "$WORK" ]; then
    mkdir -p "$REPO/build/rocknix-dev"
    WORK=$(mktemp -d "$REPO/build/rocknix-dev/gpu-test.XXXXXX")
fi
mkdir -p "$WORK/bin" "$WORK/lib" "$WORK/scratch"
cp "$HOST" "$WORK/bin/gpu-host"
cp "$LIB" "$WORK/lib/libreims_vgpu.so"

"$SCRIPT_DIR/stop-guests.sh"
HPID=
cleanup() {
    if [ -n "$HPID" ]; then
        kill -9 "$HPID" 2>/dev/null || true
        wait "$HPID" 2>/dev/null || true
    fi
    "$SCRIPT_DIR/stop-guests.sh"
    if [ "$KEEP" -eq 0 ]; then
        rm -rf "$WORK"
    else
        echo "gpu-test.sh: kept logs in $WORK"
    fi
}
trap cleanup EXIT

(
    cd "$WORK" || exit 1
    exec env HOME="$WORK" TMPDIR="$WORK" ./bin/gpu-host -v @idroid-gpu-test
) > "$WORK/host.log" 2>&1 < /dev/null &
HPID=$!
sleep 0.7

cd "$IOS" || exit 1
timeout -k 2 "$TIMEOUT" "$IK" --root "$ROOT" --scratch "$WORK/scratch" \
    --panel-port 0 --gpu @idroid-gpu-test "$PROG" "$@" > "$WORK/test.log" 2>&1
RC=$?
echo "exit=$RC"
tail -40 "$WORK/test.log"
exit "$RC"
