# Rocknix development helpers

Small device-side helpers for developing and verifying the Rocknix/Linux port. They live in
the repository so they survive a reboot and can be used by the next test or bisect.

Defaults point at the deployment under `/storage/iDroid`; override the paths with
`IDROID_ROCKNIX_DIR` or the script options (`--ios`, `--host`, `--lib`, `--ikernel`).

| Script | Purpose |
| --- | --- |
| `gpu-test.sh` | Runs one guest test program (e.g. `metaltri`, `metalfetch`) with a temporary `gpu-host` and `ikernel` in its own socket and scratch directory. Logs go under `build/rocknix-dev/`. |
| `boot-display.sh` | Refreshes the IOKit registry with `fwprep registry -root`, then boots the full iOS system with the SDL3 Wayland `gpu-host` window at the output's native DRM resolution (1440x2560 on Pocket S; override with `--resolution WxH[@PPI]`). The host feeds ikernel's battery link and forwards the Goodix touchscreen through the panel link (`--no-battery`/`--no-touch` disable either; `--touch-device` and `--touch-transform` override their defaults). Captures `panel.py shot`, optionally swipes to page two, and takes a `grim` screenshot where sway is running. Stops the guest system on exit unless `--keep-running`. |
| `stop-guests.sh` | Stops every `ikernel` and `gpu-host` process by matching `/proc/PID/exe` (guest children have their own `comm`). |
| `apply-candidate.sh` | Resets candidate working copies of `reims-vgpu` and `metal2vulkan` to the pins and patch series of one commit, without touching `work/src`. |
| `comm` | Minimal `comm(1)` replacement for BusyBox, needed by `scripts/gpu-sources.sh save` on ROCKNIX. |

Examples:

```sh
# GPU smoke test (requires the guest binary in root/usr/local/bin, e.g. from scripts/build-guest.sh)
scripts/rocknix/dev/gpu-test.sh metaltri

# Full boot and display screenshots under build/rocknix-dev/<tag>/
scripts/rocknix/dev/boot-display.sh --tag verify --swipe

# Stop a system started with --keep-running, or any leftover test processes
scripts/rocknix/dev/stop-guests.sh

# Save metal2vulkan patch edits on ROCKNIX (BusyBox has no comm)
PATH="$PWD/scripts/rocknix/dev:$PATH" scripts/gpu-sources.sh save metal2vulkan

# Prepare candidate sources for a bisect build under work/rocknix-dev/candidate
IDROID_GPU_SRC="$PWD/work/rocknix-dev/candidate" \
    scripts/gpu-sources.sh reims-vgpu metal2vulkan
scripts/rocknix/dev/apply-candidate.sh HEAD
```

`build/` and `work/` are git-ignored. Keep the scripts here in the project rather than in
`/tmp`, which is tmpfs and lost on reboot.
