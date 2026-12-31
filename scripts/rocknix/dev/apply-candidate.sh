#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Resets working copies of reims-vgpu and metal2vulkan to the source pins and patch series of
# one commit of this repository, for building or bisecting a candidate GPU stack without
# touching work/src.
#
#   scripts/rocknix/dev/apply-candidate.sh [--dir DIR] COMMIT
#
# DIR defaults to $IDROID_GPU_CANDIDATE or work/rocknix-dev/candidate. It must already hold
# reims-vgpu/ and metal2vulkan/ git working copies; create them once with
#
#   IDROID_GPU_SRC=$PWD/work/rocknix-dev/candidate \
#       scripts/gpu-sources.sh reims-vgpu metal2vulkan
#
# The working copies are put on a local `candidate` branch at each commit's pinned base,
# then that commit's patches are applied with git am.
set -euo pipefail
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$SCRIPT_DIR/../../.." && pwd)
DIR=${IDROID_GPU_CANDIDATE:-$REPO/work/rocknix-dev/candidate}

usage() {
    awk 'NR > 2 && /^#/ { sub(/^# ?/, ""); if (length) print; next } NR > 2 { exit }' "$0"
}

while [ $# -gt 0 ]; do
    case "$1" in
        --dir) DIR=$2; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        -*) echo "apply-candidate.sh: unknown option $1" >&2; usage >&2; exit 2 ;;
        *) break ;;
    esac
done
case "$DIR" in
    /*) ;;
    *) DIR=$PWD/$DIR ;;
esac
if [ $# -ne 1 ]; then
    echo "apply-candidate.sh: need exactly one COMMIT" >&2
    usage >&2
    exit 2
fi
COMMIT=$(git -C "$REPO" rev-parse --verify "$1^{commit}") || {
    echo "apply-candidate.sh: no commit $1 in $REPO" >&2
    exit 1
}
for name in reims-vgpu metal2vulkan; do
    [ -d "$DIR/$name/.git" ] || {
        echo "apply-candidate.sh: missing $DIR/$name; create the working copies first:" >&2
        echo "  IDROID_GPU_SRC=$DIR $REPO/scripts/gpu-sources.sh reims-vgpu metal2vulkan" >&2
        exit 1
    }
done

mkdir -p "$DIR"
CAND=$(mktemp -d "$DIR/.candidate.XXXXXX")
trap 'rm -rf "$CAND"' EXIT
git -C "$REPO" archive "$COMMIT" \
    gpu/patches/reims-vgpu gpu/patches/metal2vulkan gpu/sources.lock | tar -x -C "$CAND"
getpin() { awk -v n="$1" '$1 == n { print $3 }' "$CAND/gpu/sources.lock"; }
RPIN=$(getpin reims-vgpu)
MPIN=$(getpin metal2vulkan)
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
export GIT_COMMITTER_NAME=iDroid GIT_COMMITTER_EMAIL=idroid@localhost
for D in reims-vgpu metal2vulkan; do
    W=$DIR/$D
    PIN=$RPIN
    [ "$D" = metal2vulkan ] && PIN=$MPIN
    git -C "$W" checkout -q -f -B candidate "$PIN"
    git -C "$W" clean -fdq
    if [ -f "$CAND/gpu/patches/$D/prepare.sh" ]; then
        (cd "$W" && bash "$CAND/gpu/patches/$D/prepare.sh" >/dev/null)
        git -C "$W" add -A
        git -C "$W" commit -q --allow-empty -m "prepare"
    fi
    mapfile -t PATCHES < <(
        awk '!/^[[:space:]]*$/ && !/^[[:space:]]*#/' "$CAND/gpu/patches/$D/series" |
            sed "s#^#$CAND/gpu/patches/$D/#"
    )
    if [ "${#PATCHES[@]}" -gt 0 ]; then
        git -C "$W" am -q -3 --keep-cr --whitespace=nowarn -- "${PATCHES[@]}"
    fi
    echo "$D: $(git -C "$W" rev-list --count HEAD) commits, $(git -C "$W" log -1 --format=%s)"
done
