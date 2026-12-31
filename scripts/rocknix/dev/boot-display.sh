#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Boots the full Rocknix iOS system with a gpu-host SDL3 Wayland window, then captures the
# panel link screenshot (and optionally the second Home Screen page and a DRM screenshot
# through grim). Logs and screenshots go under build/rocknix-dev/TAG.
#
#   scripts/rocknix/dev/boot-display.sh [options]
#
# Defaults point at the deployment under /storage/iDroid; override with --ios,
# --host, --lib or --ikernel, or IDROID_ROCKNIX_DIR. The guest system is stopped on exit
# unless --keep-running is given.
#
# Options:
#   --ios DIR        iOS directory (default /storage/iDroid)
#   --host PATH      gpu-host binary (default $IOS/gpu-linux/bin/gpu-host)
#   --lib PATH       libreims_vgpu.so (default $IOS/gpu-linux/lib/libreims_vgpu.so)
#   --ikernel PATH   ikernel binary (default $IOS/bin/ikernel)
#   --fwprep PATH    fwprep binary (default $IOS/bin/fwprep) to refresh the IOKit registry
#   --tag NAME       output tag (default UTC timestamp)
#   --out DIR        output directory (default build/rocknix-dev)
#   --wait SEC       boot wait before screenshots (default 33)
#   --panel-port N   panel link port (default 27042)
#   --resolution W   guest panel WxH[@PPI] (default: the output's first DRM mode)
#   --touch-device P evdev touchscreen (default: the Goodix touchscreen)
#   --touch-transform DEG  rotation for touches (default 270 on Pocket S)
#   --rotation DEG   rotate the displayed picture counter-clockwise by 0, 90, 180, 270
#                    (default 0); touches and the guest's orientation follow it
#   --no-touch       do not grab and forward the touchscreen
#   --no-battery     do not feed the battery link
#   --no-wifi        do not feed the Wi-Fi link
#   --wifi-device NAME  wireless interface (default: the first wlan interface)
#   --swipe          also swipe to page two and capture it
#   --keep-running   leave the guest system running on exit
#   -h, --help       print this help
set -u
SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$SCRIPT_DIR/../../.." && pwd)
IOS=${IDROID_ROCKNIX_DIR:-/storage/iDroid}
HOST=
LIB=
IK=
FWPREP=
TAG=$(date -u +%Y%m%d-%H%M%S)
OUT=$REPO/build/rocknix-dev
WAIT=33
PANEL_PORT=27042
SWIPE=0
KEEP=0
RESOLUTION=
TOUCH_DEVICE=
TOUCH_TRANSFORM=${IDROID_TOUCH_TRANSFORM:-270}
ROTATION=${REIMS_VGPU_WINDOW_ROTATION:-0}
IK_EXTRA_ARGS=()
if [ -n "${IDROID_IK_EXTRA:-}" ]; then
    read -r -a IK_EXTRA_ARGS <<< "$IDROID_IK_EXTRA"
fi
TOUCH=1
BATTERY=1
WIFI=1
WIFI_DEVICE=
XDG_RUNTIME_DIR=${IDROID_XDG_RUNTIME_DIR:-/var/run/0-runtime-dir}
WAYLAND_DISPLAY=${IDROID_WAYLAND_DISPLAY:-wayland-1}
SWAYSOCK=${IDROID_SWAY_SOCK:-$XDG_RUNTIME_DIR/sway-ipc.$(id -u).sock}
DRM_OUTPUT=${IDROID_DRM_OUTPUT:-DSI-1}

usage() {
    awk 'NR > 2 && /^#/ { sub(/^# ?/, ""); if (length) print; next } NR > 2 { exit }' "$0"
}

while [ $# -gt 0 ]; do
    case "$1" in
        --ios) IOS=$2; shift 2 ;;
        --host) HOST=$2; shift 2 ;;
        --lib) LIB=$2; shift 2 ;;
        --ikernel) IK=$2; shift 2 ;;
        --fwprep) FWPREP=$2; shift 2 ;;
        --tag) TAG=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        --wait) WAIT=$2; shift 2 ;;
        --panel-port) PANEL_PORT=$2; shift 2 ;;
        --resolution) RESOLUTION=$2; shift 2 ;;
        --touch-device) TOUCH_DEVICE=$2; shift 2 ;;
        --touch-transform) TOUCH_TRANSFORM=$2; shift 2 ;;
        --rotation) ROTATION=$2; shift 2 ;;
        --no-touch) TOUCH=0; shift ;;
        --no-battery) BATTERY=0; shift ;;
        --no-wifi) WIFI=0; shift ;;
        --wifi-device) WIFI_DEVICE=$2; shift 2 ;;
        --swipe) SWIPE=1; shift ;;
        --keep-running) KEEP=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "boot-display.sh: unknown argument $1" >&2; usage >&2; exit 2 ;;
    esac
done
HOST=${HOST:-$IOS/gpu-linux/bin/gpu-host}
LIB=${LIB:-$IOS/gpu-linux/lib/libreims_vgpu.so}
IK=${IK:-$IOS/bin/ikernel}
FWPREP=${FWPREP:-$IOS/bin/fwprep}
ROOT=$IOS/root
for f in "$HOST" "$LIB" "$IK" "$ROOT/sbin/launchd"; do
    [ -e "$f" ] || { echo "boot-display.sh: missing $f" >&2; exit 1; }
done
if [ -z "$RESOLUTION" ]; then
    for modes in /sys/class/drm/card*-"$DRM_OUTPUT"/modes; do
        [ -r "$modes" ] || continue
        IFS= read -r RESOLUTION < "$modes" || true
        [ -n "$RESOLUTION" ] && break
    done
fi
MODE=${RESOLUTION%%@*}
MODE_ARGS=()
PANEL_ARGS=()
if [ -n "$MODE" ]; then
    MODE_ARGS=(--mode "$MODE")
    PANEL_ARGS=(--panel "$RESOLUTION")
fi
DIR=$OUT/$TAG
rm -rf "$DIR"
mkdir -p "$DIR/host/bin" "$DIR/host/lib"
cp "$HOST" "$DIR/host/bin/gpu-host"
HOST_REAL=$(readlink -f "$HOST")
if [ -f "$(dirname "$HOST_REAL")/reims-vgpu-compile" ]; then
    cp "$(dirname "$HOST_REAL")/reims-vgpu-compile" "$DIR/host/bin/reims-vgpu-compile"
    chmod 755 "$DIR/host/bin/reims-vgpu-compile"
fi
LIB_ABS=$(cd "$(dirname "$LIB")" && pwd)/$(basename "$LIB")
ln -s "$LIB_ABS" "$DIR/host/lib/libreims_vgpu.so"

"$SCRIPT_DIR/stop-guests.sh"
if [ -f "$FWPREP" ]; then
    REGISTRY_ARGS=(registry -root "$ROOT")
    for tree in "$IOS"/DeviceTree*.im4p; do
        if [ -f "$tree" ]; then
            REGISTRY_ARGS+=("$tree")
            break
        fi
    done
    if ! "$FWPREP" "${REGISTRY_ARGS[@]}" > "$DIR/fwprep-registry.log" 2>&1; then
        echo "boot-display.sh: fwprep registry failed, see $DIR/fwprep-registry.log" >&2
    fi
    if ! "$FWPREP" wifi -root "$ROOT" > "$DIR/fwprep-wifi.log" 2>&1; then
        echo "boot-display.sh: fwprep wifi failed, see $DIR/fwprep-wifi.log" >&2
    fi
fi
BATTERY_SOCKET=$DIR/battery.sock
WIFI_SOCKET=$DIR/wifi.sock
cleanup() {
    if [ "$KEEP" -eq 0 ]; then
        "$SCRIPT_DIR/stop-guests.sh"
    fi
}
trap cleanup EXIT

IKARGS=()
HOSTARGS=()
if [ "$BATTERY" -eq 1 ]; then
    IKARGS+=(--battery-socket "$BATTERY_SOCKET")
    HOSTARGS+=(--battery-socket "$BATTERY_SOCKET")
fi
if [ "$WIFI" -eq 1 ]; then
    IKARGS+=(--wifi-socket "$WIFI_SOCKET")
    HOSTARGS+=(--wifi-socket "$WIFI_SOCKET")
    [ -n "$WIFI_DEVICE" ] && HOSTARGS+=(--wifi-device "$WIFI_DEVICE")
fi
HOSTARGS+=(--rotation "$ROTATION")
if [ "$TOUCH" -eq 1 ] && [ "$PANEL_PORT" -gt 0 ]; then
    HOSTARGS+=(--panel-port "$PANEL_PORT" --touch-transform "$TOUCH_TRANSFORM")
    [ -n "$TOUCH_DEVICE" ] && HOSTARGS+=(--touch-device "$TOUCH_DEVICE")
fi

(
    cd "$DIR/host" || exit 1
    exec env -u LD_LIBRARY_PATH \
        XDG_RUNTIME_DIR="$XDG_RUNTIME_DIR" WAYLAND_DISPLAY="$WAYLAND_DISPLAY" \
        SDL_VIDEO_DRIVER=wayland SDL_VIDEO_WAYLAND_APP_ID=idroid \
        REIMS_VGPU_WINDOW_BORDERLESS=1 \
        setsid ./bin/gpu-host -v "${MODE_ARGS[@]}" "${HOSTARGS[@]}" --display none @idroid-gpu
) > "$DIR/host.log" 2>&1 < /dev/null &
sleep 0.5
(
    cd "$IOS" || exit 1
    exec env -u LD_LIBRARY_PATH setsid "$IK" \
        --root "$ROOT" "${PANEL_ARGS[@]}" "${IKARGS[@]}" --panel-port "$PANEL_PORT" --refresh 60 \
        --gpu @idroid-gpu --gpu-not cameracaptured \
        --guest-env CA_DISABLE_PRECOMPILED_PIPELINES=1 \
        --guest-env CA_DISABLE_COMPRESSED_CG_IMAGES=1 \
        --guest-env RB_DISABLE_GPU=1 \
        --guest-env CA_DISABLE_COMPUTE_BLUR=1 \
        --guest-env CA_DISABLE_BACKDROP_COMPUTE=1 \
        "${IK_EXTRA_ARGS[@]}" --log load,missing /sbin/launchd
) > "$DIR/boot.log" 2>&1 < /dev/null &

sleep "$WAIT"
python3 "$REPO/tools/panel.py" shot "$DIR/panel.png" 2>&1 | tail -1 || true
if [ "$SWIPE" -eq 1 ]; then
    python3 "$REPO/tools/panel.py" swipe 0.8 0.5 0.2 0.5 0.4 shot "$DIR/panel-swipe.png" 2>&1 | tail -1 || true
fi
export XDG_RUNTIME_DIR WAYLAND_DISPLAY SWAYSOCK
if command -v swaymsg >/dev/null 2>&1 && command -v grim >/dev/null 2>&1; then
    swaymsg output "$DRM_OUTPUT" power on >/dev/null 2>&1 || true
    sleep 1
    grim "$DIR/grim.png" >/dev/null 2>&1 || true
fi
head -6 "$DIR/host.log" | grep -E 'wire|display' || true
echo "output: $DIR"
if [ "$KEEP" -eq 1 ]; then
    echo "guest system left running; stop it with $SCRIPT_DIR/stop-guests.sh"
fi
