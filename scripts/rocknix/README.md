# Rocknix production helpers

Scripts deployed under `/storage/iDroid/bin/` for the Rocknix/SM8550 port.
Development helpers and boot-display scripts live in `dev/`.

| Script | Purpose |
| --- | --- |
| `idroid` | Control CLI for rockdash: `start [--orientation landscape|portrait]`, `stop`, `show`, `hide`, `toggle`, `status [--json]`, `install [--helper] <file.ipa>`. Launches `gpu-host`/`ikernel` in transient systemd units (`rockdash-idroid-gpu.service`, `rockdash-idroid-ios.service`), keeps logs in `boot.log`/`viewer.log`, follows the host timezone, serves the shared host folder, and stops guest processes by matching `/proc/<pid>/exe`. |
| `idroid-touch-watch` | Subscribes to sway window events and writes `run/touch-control`: `1` while the iDroid window (`idroid` or `reims-vgpu`) is focused, `0` otherwise. Started as `rockdash-idroid-touch.service` by `idroid start` and stopped by `idroid stop`. |
| `idroid-folder` | Serves the host directory `${IDROID_FOLDER_ROOT:-/storage/iDroid/shared}` to iOS's Files app over `$IOS/folder.sock` (guest `/dev/idroid-folder`). Started as `rockdash-idroid-folder.service` by `idroid start`; read-only. |
| `idroid-ipa` | Queues a `.ipa`/`.tipa` (or `--helper` for the bundled `Install.app`) into the guest installer inbox. Invoked by `idroid install`. |
| `install-guest` | Installs a `idroid-rocknix-guest-arm64e.tar.gz` package and the Rocknix control scripts into `/storage/iDroid`, and queues `Install.app` unless `--no-helper` is given. |

`gpu-host`'s `LinuxTouchLink` accepts `--touch-control PATH` (or `IDROID_TOUCH_CONTROL`):
when set, it calls `EVIOCGRAB` only while that file holds `1`, releasing the touchscreen so
sway/rockdash receive touches whenever another window is focused. Without a control path it
keeps the original always-grab behavior (used by the development boot scripts).

Deploy to the device with `cp scripts/rocknix/idroid scripts/rocknix/idroid-touch-watch
/storage/iDroid/bin/` and make them executable. A complete deployment, including the guest
helpers below, is `scripts/rocknix/install-guest <package.tar.gz>`. The shared folder defaults
to `/storage/iDroid/shared` (create files there to see them in iOS's Files app under the
iDroid/Android provider); override it with `IDROID_FOLDER_ROOT` before `idroid start`. Files
placed there are read-only in Files, matching the Android port's folder provider.

## Orientation and direct scanout

`idroid start --orientation landscape|portrait` (or the rockdash startup orientation when no
argument is given) chooses how the handheld is held. iOS always boots the panel's native
portrait phone geometry (`--panel 1440x2560`) and keeps its orientation sensor portrait
(`--sensor-orientation 1`), so iOS lays out like a phone and apps do not follow a rotation
sensor. `gpu-host` always gets `vk_wsi_wayland_prerotate=270` (Mesa Turnip's
`VK_QCOM_rotated_copy_commands` WSI pre-rotation for sway's 90-degree output), so the
fullscreen window's swapchain buffers are in the panel's `1440x2560` scanout orientation and
sway **direct-scans them out** in both modes: in `/sys/kernel/debug/dri/0/state` the active
primary-plane framebuffer is `gpu-host`'s Vulkan swapchain BO (size `1440x2560`, vmas in
`gpu-host`/`sway`/`mdp_kms`), not a sway composite. Rocknix's
`WLR_OUTPUT_ROTATE_PLANE_MAX_HEIGHT=1088` cannot plane-rotate a 1440-line frame; WSI
pre-rotation is the intended path at 1440p.

- **landscape** (handheld held horizontally): `gpu-host` runs `--rotation 0` with
  `REIMS_VGPU_WINDOW_FIT=1`, which fits the `1440x2560` phone frame upright and centred in
  the `2560x1440` output (810x1440 with black bars left and right), and
  `gpu-host --screen 2560x1440` maps touches through the same fitted rectangle.
- **portrait** (handheld held vertically): the same `1440x2560` phone frame is rotated 90
  degrees counter-clockwise by `gpu-host --rotation 90` to fill the `2560x1440` window;
  combined with the panel's 90-degree output transform it fills the whole physical screen
  and is upright when the handheld is held vertically. LinuxTouchLink maps touches directly
  to the portrait panel coordinates; `--sensor-orientation 1` keeps iOS in its portrait
  phone layout rather than reporting a landscape sensor.

`idroid status` reports the active mode from `IDROID_ORIENTATION` in the host environment.
Switching orientation re-creates the guest display mode (MobileGestalt cache refresh on the
first boot after a switch).

### Orientation verification

On the device, after `idroid start --orientation landscape` (or `portrait`) and the Home
Screen is showing with the window focused:

1. `idroid status` reports `window: true`, `panel_listening: true` and the expected
   `active_orientation`. `viewer.log` shows `touch link: ... transform 270, rotation 0` in
   landscape and `rotation 90` in portrait, and `touch link: orientation 1` in both.
2. `python3 tools/panel.py shot` is `1440x2560` in both modes with SpringBoard laid out
   natively as a portrait phone UI. `grim` of the physical output is `2560x1440`: landscape
   is fitted to `810x1440+875+0` (`magick ... -fuzz 3% -trim` reports the box within a
   pixel) with black pillarbox bars; portrait fills `2560x1440+0+0` and shows the phone UI
   rotated 90 degrees counter-clockwise (upright when the handheld is held vertically).
3. Direct scanout: sample the active plane framebuffer ID from
   `/sys/kernel/debug/dri/0/state` (`plane[...]: plane-0`, `fb=N`), then find the
   `user fb: ... ( ..., ID:N)` block in `/sys/kernel/debug/dri/0/fb`; it contains a
   `gpu:gpu-host` vma (the gpu-host swapchain BO) rather than only `gpu:sway`. While the
   guest presents frames the active framebuffer cycles through gpu-host swapchain FBs;
   `sway` stays near 0.3% CPU. A static scene can keep the last committed buffer (sway's
   own, if the last commit was a composition) until the next guest frame.
4. Touch: tap through the real Goodix input path by writing a multitouch sequence to
   `/dev/input/event2` (ABS_MT_SLOT 0, ABS_MT_TRACKING_ID 1, `ABS_MT_POSITION_X/Y` in the
   Goodix 0..1439 / 0..2559 ranges, SYN_REPORT, release), or tap on the device. For the dock
   icons, landscape uses the fitted rectangle and portrait direct panel coordinates:
   Phone panel `(0.140, 0.888)` is raw `(162, 988)` in landscape and `(201, 2272)` in
   portrait; Safari panel `(0.374, 0.888)` is raw `(161, 1178)` in landscape and
   `(538, 2272)` in portrait. `MobilePhone` and `MobileSafari` start and show their
   portrait phone UIs in both modes (the browser does not rotate to landscape).

## Guest helpers, IPA installation and timezone

Build and publish the iOS guest helpers on the Xcode runner (no local toolchain):

```sh
gh workflow run rocknix-guest.yml --ref main
```

The workflow runs `scripts/build-installer.sh` and `scripts/build-daemon.sh` and uploads
`idroid-rocknix-guest-arm64e.tar.gz` to the rolling `rocknix-gpu` prerelease. It carries:

- `usr/libexec/idroid-daemon` — unified guest daemon (embedded IPA installer, DNS bridge,
  location/cellular bridges, Home Screen readiness and orientation-lock bridges); replaces
  the legacy `idroid-installd`/`idroid-dns` jobs (`fwprep job` updates the launchd cache).
- `usr/libexec/idroid-status-bar.dylib` — SpringBoard status bar / Home Screen layout /
  icon editing/keeping adapter for panels no iPhone has (injected by `kernel/proc.cpp`).
- `usr/libexec/idroid-map-snapshot.dylib` — in-process MapKit Maps widget snapshots.
- `guest/share/Payload/Install.app` — the iDroid assistant app with the IPA share sheet,
  Files provider extension (`Folder.appex`, needs `folder-provider/Folder` beside the guest
  root and the host `idroid-folder` service) and clipboard helper.
- `guest/iDroidAudio.driver` — the current speaker/haptics driver (`idroid start` copies it
  into the guest root each boot).

Deploy and install on the device (stop iDroid first):

```sh
curl -x http://127.0.0.1:18085 -LO \
  https://github.com/weihuoya/iDroid/releases/download/rocknix-gpu/idroid-rocknix-guest-arm64e.tar.gz
/storage/iDroid/bin/idroid stop
scripts/rocknix/install-guest /path/to/idroid-rocknix-guest-arm64e.tar.gz
/storage/iDroid/bin/idroid start
```

`install-guest` installs the three `/usr/libexec` files (and removes the retired legacy
daemons), replaces `guest/share/Payload`, copies `Folder.appex/Folder` to
`/storage/iDroid/folder-provider/Folder` (kernel `folder_provider()` compares the guest
executable against it byte-for-byte), updates the control scripts in `/storage/iDroid/bin`,
runs `fwprep job` to register the unified daemon in the launchd cache and refresh the shared
cache patches, and queues `Install.app` to `root/private/var/mobile/Media/iDroidInbox` so
`idroid-daemon` registers it on boot.

Install an unencrypted IPA at any time (iOS running or stopped; stopped systems scan the
inbox on boot):

```sh
/storage/iDroid/bin/idroid install /path/to/app.ipa
```

The command unpacks `Payload/` into the inbox with symlinks checked inside `Payload/`,
renames the entry atomically and wakes the installer. Progress/failure for direct drops is
reported by the installer's iOS alert; only `Install.app` (via `idroid install --helper`)
needs `--helper`.

`idroid start` sets `root/private/var/db/timezone/localtime` from the host's
`/etc/timezone` (fallback: the `/etc/localtime` zoneinfo name) before booting, so the iOS
clock and status bar follow the device's local timezone instead of the UTC `fwprep data`
leaves behind. It runs `fwprep job` before `fwprep registry`/`wifi` (as the Android app
does before every boot) and removes the daemon's `home-ready` marker from the previous boot.

### Verification

On the device after `idroid start` and waiting for the Home Screen:

1. `idroid status` reports `running: true`, `gpu_host: true`, `panel_listening: true`; the
   panel/`grim` clock matches `date` local time, not UTC.
2. `ps -eo comm | grep idroid-daemon` shows the daemon, and
   `root/private/var/mobile/Media/iDroidInbox/.wake` exists.
3. `root/usr/libexec/idroid-status-bar.dylib` is mapped in SpringBoard
   (`grep idroid-status-bar /proc/<SpringBoard host pid>/maps`); Home Screen, paging, edit
   mode, App Library and widgets render as before or better.
4. After `idroid install --helper`, the iDroid icon appears on the Home Screen, a container
   exists under `root/private/var/containers/Bundle/Application/*/Install.app`, and
   `launchctl`/Files can open it.
5. With a file in `/storage/iDroid/shared`, `python3`/`idroid-folder` is listening on
   `/storage/iDroid/folder.sock`; in iOS Files enable the iDroid/Android provider (Files →
   Browse → Edit) and the host folder's files list and download.
6. `idroid install sample.ipa` unpacks `Payload/` into the inbox and the app's icon appears
   on the Home Screen; an encrypted or malformed package leaves no inbox entry.

## Audio and microphone

Playback is always configured. `idroid start` installs a bundled
`guest/iDroidAudio.driver` into the guest root, passes `run/audio.sock` to both `gpu-host` and
`ikernel`, and applies the guest's `volume.sock` level to the PipeWire playback stream. The
PipeWire default sink and source are used, so routing and device changes remain under
PipeWire/WirePlumber's control.

Microphone capture is opt-in. Set `IDROID_MIC=1` before `idroid start`; the script then creates
`mic-pcm.fifo` and `mic-demand.fifo` beside the guest root with mode `0600`, and passes them to
`gpu-host`. Capture runs only while iOS requests input and `run/touch-control` marks the iDroid
window focused. `idroid stop` removes both FIFOs. Leave `IDROID_MIC` unset or set it to `0` to
publish no microphone device.

Build and unit-test the host through GitHub CI, without a local toolchain:

```sh
gh workflow run rocknix-gpu.yml --ref main
gh workflow run rocknix-guest-audio.yml --ref main
gh workflow run rocknix-guest.yml --ref main
```

The Linux workflow compiles `gpu-host` and runs `pipewireaudiotest` (ring, gain, and 16/32-bit
wire conversion unit tests); the Xcode workflow publishes `idroid-guest-audio-ios-arm64e.tar.gz`
in the same `rocknix-gpu` prerelease. iOS's speaker mix is 32-bit IEEE float on the `IDAU` wire
(`kernel/hostlink.h`), which `gpu-host` converts to S16 for PipeWire; older 16-bit S16 headers are
also accepted. On the device, check `viewer.log` for `pipewire: playback ready` and
`audio link: 48000 Hz, stereo, 32-bit` (or `16-bit` with an older guest driver). Recording
should log `microphone: capture started` only on demand and `capture stopped` after 200 ms without
requests or immediately on focus loss. Also run the guest `micaccess` test: ordinary processes
must still receive `EACCES` for both microphone device nodes.

## Rocknix guest dylibs and GPU env (deployment notes)

- When staging a fresh Rocknix guest root, also install the Mac-built
  `idroid-map-snapshot.dylib` (built from `guest/maps/MapSnapshot.m` via
  `scripts/build-installer.sh` / iPhoneOS SDK clang, ad-hoc `codesign -s -`) into
  `root/usr/libexec/idroid-map-snapshot.dylib` (`0755`). Without it `kernel/proc.cpp` cannot
  inject `DYLD_INSERT_LIBRARIES` into `GeneralMapsWidget`, the widget uses the XPC snapshot
  service and renders a pure black Maps snapshot which is then cached on disk. After installing,
  clear stale black caches under
  `root/private/var/mobile/Library/Caches/com.apple.chrono/snapshot-cache/com.apple.Maps.GeneralMapsWidget`
  and restart `idroid` (kill `chronod`/`SpringBoard` once to force a reload).
- Local `idroid` launch script defaults `gpu-host` `IR3_SHADER_DEBUG` to `nodescprefetch`
  (override externally with `IR3_SHADER_DEBUG=...`). This eliminates Turnip 26.2.4 IR3
  descriptor-preamble prefetch faults at `0x2100026000` without measurable FPS loss.
- The icon cutting in edit mode/swipe (and the second-page half-fragment corruption) is a
  Turnip 26.2.4 rasterization-order attachment access bug: framebuffer-fetch draws on a7xx
  read stale colour attachments after unordered draws. The root fix is the two Mesa patches
  `0025-…` (sysmem flush, unordered/ordered tracking) and `0026-…` (GMEM flush) carried in the
  `weihuoya/rocknix` fork on `next` (`projects/ROCKNIX/packages/graphics/mesa/patches/`), built
  with that fork's `build-aarch64-mesa.yml` workflow (release `mesa-aarch64-SM8550`). The
  device's `/usr/lib` is an overlay whose upper dir lives in `/storage/.overlay/usr-lib-upper`;
  a test build can be placed at `/usr/lib/libvulkan_freedreno.so` there (atomic replace), and
  removing `/storage/.overlay/usr-lib-upper/libvulkan_freedreno.so` after `idroid stop`
  restores the squashfs library. `TU_DEBUG=flushall` works around the bug without a new Mesa
  (costs ~10-20% GPU time). See `ROCKNIX-GPU-ISSUES.md` §10 for the root cause, patches and
  the verification procedure.
- The `gpu-linux` three binaries deployed on device come from the CI build containing
  `Keep-used_color_attachments-hint-None-on-Turnip.patch` (keeps the #5504 trailing Memoryless
  color attachment pruning and its trimmed pipeline variants off). It is a workaround that
  keeps the icon pass in a shape that avoids the Turnip bug above, committed on `main` with its
  `gpu/patches/reims-vgpu/series` entry, kept as a workaround alongside the Mesa fix.
