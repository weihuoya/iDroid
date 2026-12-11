# iDroid on Rocknix: 移植与 GPU 加速开发指南

> 状态：可行性基线 / 设计文档，尚未实现。
> 适用设备：AYANEO Pocket S 2K（SM8550，Snapdragon 8 Gen 2）。
> 基线日期：2026-12-10。设备实测数据来自该日运行的 ROCKNIX nightly。
> 本文用中文编写，便于移植团队阅读；代码、注释和提交信息仍遵循项目的英文惯例。
> 本文用于指导后续开发；具体实现以代码和实测为准。

## 0. 快速结论

- **可行，且应走“原生 Linux 前端 + GPU 直出”路线。**
- iOS guest 代码继续在 SM8550 的 ARM64 核心上原生执行，不需要 CPU 模拟。
- `kernel/`（ikernel）、`guest/audio`、`guest/installer`、`tests/guest`、`tools/fwprep` 可以复用；不能复用 Android App。
- 不能直接安装 APK，也不建议走 Waydroid/Android 容器；那不是“原生 Linux 移植”。
- GPU 加速是**交付要求**，不是可选项。**不提供 CPU 显示回退**：GPU 不可用时项目不交付，不能用 CPU 渲染/panel viewer 代替。
- 当前最大的两个真实瓶颈：
  1. `gpu/host/display_out.hpp` 和 `kernel/display_link.h` 是 Android `AHardwareBuffer` 专用显示链路。
  2. 内核 `CONFIG_CMA_SIZE_MBYTES=32` 偏小，GPU/DSI 中断全在 CPU0，GPU governor 为 `simple_ondemand`。

## 1. 目标与非目标

### 1.1 目标

1. 在 Rocknix（glibc/aarch64，非 Android）上启动 iOS 用户态，到 SpringBoard/Home Screen。
2. 显示、输入、音频由原生 Linux 前端提供。
3. iOS 的 Metal 经 `reims-vgpu` + `metal2vulkan` 落到 Adreno 740/Turnip，**GPU 渲染并直接扫描出**。
4. 固件下载与准备在设备上完成，不依赖 Android、adb 或 Google 服务。
5. 构建走 GitHub CI 和远程 Mac，不在设备上编译。

### 1.2 非目标

- 不把 Android App（`app/`）移植到 Rocknix。
- 不在 Rocknix 上运行 APK/ART/Waydroid。
- 不把 CPU 软件渲染作为最终交付；也不保留 CPU viewer 作为产品回退。
- 不在仓库或发行物中包含任何 Apple 固件。
- 不追求首版就支持所有 iOS 功能（App Store 加密应用、DRM 视频等仍受限）。

## 2. 设备与系统基线（已验证）

| 项目 | 实测值 |
| --- | --- |
| 设备 | AYANEO Pocket S 2K |
| SoC | Qualcomm SM8550 / Snapdragon 8 Gen 2 |
| CPU | 1×Cortex-X3（CPU7，2.96 GHz）、2×A715 + 2×A710（CPU3–6，2.8 GHz）、3×A510（CPU0–2，2.0 GHz） |
| 指令集特性 | `atomics`（LSE）、`paca`/`pacg`（PAuth）、`lrcpc`、`jscvt`、`i8mm`、`bti` |
| 系统 | ROCKNIX 20261208 nightly，glibc 2.44，systemd |
| 内核 | 7.3.8，4 KB 页，`PREEMPT`，`CONFIG_ARM64_PTR_AUTH=y` |
| 内存 | 约 15 GiB，swap 15 GiB |
| 存储 | `/storage` 229 GB，剩余约 219 GB |
| 显示 | DSI 1440×2560（竖屏），DRM `msm_dpu`，`/dev/dri/card0`、`renderD128` |
| GPU | Adreno 740，Turnip（Mesa 26.2.4），Vulkan 1.4.354 |
| 输入 | Goodix 触摸屏、手柄、DualSense（evdev/js） |
| 音频 | PipeWire / ALSA，`/dev/snd` 正常 |
| 桌面 | sway + gamescope + EmulationStation (`essway.service`) |
| 权限 | root；`ulimit -u 62404`；`threads-max 124808` |
| THP | `madvise`；shmem 当前 `never` |

### 2.1 运行时探测结果

以下均已在设备上实际验证：

- `prctl(PR_PAC_SET_ENABLED_KEYS, 0xf, 0, 0, 0)` 返回 0：PAuth 密钥关闭接口可用。
- `process_vm_readv(getpid(), ...)` 成功。
- `memfd_create` 成功。
- `pidfd_open` / `pidfd_getfd` 成功。
- `CONFIG_SECCOMP_FILTER=y`，当前进程没有 seccomp 过滤器。
- `CONFIG_CROSS_MEMORY_ATTACH=y`，因此没有 `CONFIG_CHECKPOINT_RESTORE` 也不影响 `process_vm_readv`。
- `CONFIG_MEMFD_CREATE=y`、`CONFIG_FUTEX=y`。
- `CONFIG_USER_NS=y`、`CONFIG_PID_NS=y`、`CONFIG_NET_NS=y`，具备隔离条件。

### 2.2 内核中与 GPU/显示相关的现状

| 项目 | 当前值 |
| --- | --- |
| `CONFIG_DRM_MSM` | `y` |
| `CONFIG_DRM_MSM_KMS` / `DPU` / `DSI` / `DP` | `y` |
| `CONFIG_DRM_MSM_GPU_STATE` | `y` |
| `CONFIG_QCOM_LLCC` | `y` |
| `CONFIG_DMABUF_HEAPS` / `SYSTEM` / `CMA` | `y` |
| `CONFIG_UDMABUF` | `y` |
| `CONFIG_DMA_CMA` | `y` |
| `CONFIG_CMA_SIZE_MBYTES` | **32** |
| `msm.dpu_scanout_ubwc` | `Y` |
| `msm.enable_eviction` | `Y` |
| `msm.enable_preemption` | `-1`（auto） |
| `msm.num_hw_submissions` | `8` |
| `msm.fbdev` | `Y` |
| GPU devfreq | `simple_ondemand`，当前 124.8 MHz，最高 1 GHz |
| GPU IRQ | `gpu-irq` 在 CPU0 |
| DSI/DPU IRQ | `dsi_isr`、`msm_mdss` 在 CPU0 |

### 2.3 Vulkan 能力（Turnip）

已确认存在：

- `VK_EXT_attachment_feedback_loop_layout`
- `VK_EXT_rasterization_order_attachment_access`
- `VK_KHR_dynamic_rendering`
- `VK_KHR_dynamic_rendering_local_read`
- `VK_KHR_synchronization2`
- `VK_KHR_timeline_semaphore`
- `VK_KHR_external_memory_fd`
- `VK_EXT_external_memory_dma_buf`
- `VK_EXT_image_drm_format_modifier`
- `VK_KHR_external_fence_fd`
- `VK_KHR_external_semaphore_fd`
- `VK_KHR_present_wait`、`VK_KHR_present_id`
- `VK_KHR_incremental_present`
- `VK_KHR_swapchain_maintenance1`
- `VK_EXT_memory_budget`
- `VK_KHR_buffer_device_address`
- `VK_EXT_descriptor_indexing`
- `VK_EXT_multi_draw`
- `VK_KHR_draw_indirect_count`
- `VK_EXT_graphics_pipeline_library`
- `VK_EXT_host_image_copy`
- `VK_KHR_display`、`VK_KHR_wayland_surface`
- `VK_EXT_robustness2`

这些扩展意味着：**Turnip 上可以走“原生 framebuffer fetch / 零拷贝 DMA-BUF / 直接扫描出”的优化路径**，不必照搬 Adreno 840 + Qualcomm 驱动的工作区。

## 3. 复用与替换

| 组件 | 处理 |
| --- | --- |
| `kernel/`（ikernel） | 复用；新增 Linux aarch64 构建，检查 glibc 下的 `ucontext_t`/信号 ABI |
| `kernel/bsd_net.cpp` | 复用 socket 层；`resolve4` 仍依赖 Android `/dev/socket/dnsproxyd`，Linux 需要替换 resolver 后端 |
| `guest/audio/` | 复用；仍是 iOS arm64e，在远程 Mac 上构建 |
| `guest/installer/` | 复用；同上 |
| `tests/guest/` | 复用；同上 |
| `tools/fwprep/` | 复用；新增 `linux/arm64` 构建 |
| `tools/panel.py` | 复用；第一阶段的屏幕/触摸/音频冒烟测试工具 |
| `gpu/host/` | 复用核心；替换 Android 显示后端 |
| `gpu/patches/` | 复用；新增/调整 Linux 窗口与 DMA-BUF 路径 |
| `app/` | 不复用；只作为行为参考（下载、启动参数、面板协议、音频） |
| `scripts/*.sh` | 新增 Rocknix 版本；adb/`run-as` 相关逻辑替换为 SSH/本地路径 |
| `AGENTS.md` | 保持上游原样；本文是独立文档，不修改上游 `AGENTS.md` |

> 上游新增的 `kernel/bsd_net.cpp` 把 Darwin/Network.framework 的 DNS 查询发给 Android 的
> `/dev/socket/dnsproxyd`。Linux 构建可以编译，但运行时必须换成本机 resolver（如
> `getaddrinfo`/`resolv.conf`）或 guest 侧 DNS bridge；这是 M3 之前必须解决的运行时缺口。

## 4. 目标架构

### 4.1 进程与数据流

```text
iOS 进程（每个都是 Linux 进程）
  Metal.framework
    -> reims-graphics.bundle（iOS arm64e，Metal 驱动）
      -> IOKit user client
        -> ikernel（--gpu SOCKET）
          -> gpu-host（Linux arm64 进程）
            -> libreims_vgpu.so（reims-vgpu host）
              -> metal2vulkan
                -> Vulkan（Turnip）
                  -> Adreno 740
                    -> DMA-BUF / KMS plane / Wayland
```

### 4.2 显示路径的演进

1. **阶段 A（最快验证）**
   - 使用 reims-vgpu 上游 Linux 窗口路径（X11/Wayland）。
   - 目标：`metaltri` 能显示三角形；证明 Turnip + reims-vgpu 可用。
   - 可能经 XWayland/compositor，多一次拷贝；只用于验证。

2. **阶段 B（推荐交付）**
   - `gpu-host` 或前端持有 DRM master。
   - GPU 渲染到 DMA-BUF，KMS plane 直接扫描出。
   - 前端/`gpu-host` 通过 `SCM_RIGHTS` 传 fd；不经过 CPU 拷贝。
   - 用 `VK_EXT_image_drm_format_modifier` + UBWC 降低带宽。

3. **阶段 C（折中）**
   - gamescope 作为 DRM 合成器，前端是 Wayland 客户端。
   - 全屏 + DMA-BUF；gamescope 可做直接扫描出。
   - 比直接 KMS 多一些组件，但比普通 Wayland 合成器更可控。

### 4.3 需要新增的 Linux 显示协议

`kernel/display_link.h` 当前是 Android 专用：

- 使用 `AHardwareBuffer_sendHandleToUnixSocket`；
- 处理 `AImageReader`/`ANativeWindow`；
- 通过 `run-as` relay 连接 App。

Linux 版本建议新增 `kernel/display_link_linux.h`（或把现有头文件拆成通用包格式 + 平台后端）：

```text
Host -> display owner:
  buffer: magic, id, width, height, fourcc, modifier, stride, offset
          下一包通过 SCM_RIGHTS 携带 dma-buf fd
  frame:  magic, id, sequence, fence-present?
          可选 SCM_RIGHTS 携带 sync fence fd
Display owner -> host:
  released: magic, sequence
  showing:  magic, 0/1
```

要点：

- 一个 socket 消息一个包，使用 `SOCK_SEQPACKET` 或 `SOCK_DGRAM`。
- fd 用 `SCM_RIGHTS`；不要序列化指针。
- 显示 owner 负责 import 到 KMS/Wayland；host 不直接写 framebuffer。
- 只有 GPU 显示路径使用这个协议；panel link（TCP 27042）只用于调试采集，不作为产品显示路径。

## 5. GPU 加速（必须）

> 实测状态（2026-12-11）：Turnip + gpu-host 已在 ROCKNIX 上跑通，backboardd 已建队列并提交
> Metal 命令；SpringBoard 仍卡在 bundle 的 sampler 方法异常，Home Screen 尚未通过 GPU 起来。
> 详细的命令、根因、poke 地址和下一步见 [`rocknix-gpu-status.md`](rocknix-gpu-status.md)。

### 5.1 构建目标

新增以下构建目标：

| 目标 | 工具链 | 产物 |
| --- | --- | --- |
| `ikernel` | Linux aarch64（glibc） | `ikernel` |
| `fwprep` | Go + cgo，`linux/arm64` | `fwprep` |
| `libreims_vgpu.so` | Rust `aarch64-unknown-linux-gnu` | `libreims_vgpu.so` |
| `gpu-host` | Linux aarch64 + Vulkan/DRM/GBM/Wayland | `gpu-host` |
| `idroid-ui`（前端） | C++/Rust + DRM/Wayland/ALSA | `idroid-ui` |
| Metal bundle | macOS + iOS SDK | `reims-graphics.bundle` |
| guest audio/installer/tests | macOS + iOS SDK | 对应 arm64e 产物 |

`scripts/gpu-sources.sh` 当前只构建 Android 目标，需要扩展为矩阵：

- `aarch64-linux-android`（保留 Android APK 路径）；
- `aarch64-unknown-linux-gnu`（Rocknix）；
- 可选 `x86_64-unknown-linux-gnu`（CI 单元测试/桌面调试）。

### 5.2 关键改动点

1. **`gpu/host/display_out.hpp`**
   - 当前依赖 `android/hardware_buffer.h`、`android/native_window.h`、`media/NdkImageReader.h`。
   - Linux 构建不能包含该文件；新增 `display_out_linux.hpp`。
   - Android 路径保留，用 `#ifdef __ANDROID__` 隔离。

2. **`gpu/host/gpu-host.cpp`**
   - 移除/隔离：
     - `rvg_android_set_native_window`
     - `/system/bin/sh` relay
     - `AImageReader`/`AHardwareBuffer`
     - `run-as` 相关逻辑
   - 新增 Linux 参数：
     - `--kms DRM_NODE`：直接 KMS 扫描出；
     - `--wayland`：Wayland 客户端；
     - `--display none`：headless 测试。
   - 保留 `--gpu-record`、`--trace`、`-v`。

3. **reims-vgpu 补丁**
   - 上游已有 Linux 分支和 `dma_buf`/`export_dma_buf` 路径；先验证 C API 是否暴露。
   - Android 补丁的 `rvg_android_set_native_window` 在 Linux 上无效；不要调用。
   - 如果上游 Linux 窗口只支持 X11，需要增加 Wayland/KMS 后端，或通过 XWayland 过渡。
   - 保留 `metal2vulkan` 的 Adreno 840 工作区，但增加 Turnip 路径的条件选择。

4. **`kernel/gpu.cpp` / `present_surface`**
   - Linux 下把 surface 的显示交给 host 的 display context，不再走 `AHardwareBuffer`。
   - `gpu::present_surface` 的 false 路径在 GPU 交付中应视为启动失败，不回退到 panel link 显示。

5. **`kernel/signals.h` / `entry.S`**
   - glibc aarch64 的 `ucontext_t` 偏移预计仍是 176；CI 编译时用 `static_assert` 验证。
   - 如果偏移不同，调整 `TH_FAST_MC` 和相关常量；不要把 bionic 假设带进 Linux 构建。
   - 确认 `_GNU_SOURCE` 下 `gettid`、`process_vm_readv`、`memfd_create`、`pidfd_*` 的声明可用。

### 5.3 Turnip 专属路径

在 `metal2vulkan` 中按能力选择：

- 优先使用 `VK_EXT_attachment_feedback_loop_layout` 或 `VK_KHR_dynamic_rendering_local_read` 实现 `[[color(n)]]`。
- 使用 `VK_EXT_rasterization_order_attachment_access` 保证顺序。
- 避免 Adreno 840/Qualcomm 驱动的两趟 subpass workaround；Turnip 上该 workaround 可能反而增加带宽/同步。
- 用 `metalfetch` 做像素级验证，用 `metalblur` 看 compute/blur 带宽。

### 5.4 UBWC 与零拷贝

- 当前 `msm.dpu_scanout_ubwc=Y`，DPU 支持 UBWC 扫描出。
- Turnip 支持 `VK_EXT_image_drm_format_modifier`。
- 使用 `DRM_FORMAT_MOD_QCOM_COMPRESSED` 创建/导入扫描出 buffer。
- 渲染目标尽量直接是 scanout buffer，避免中间 resolve/copy。
- 显示 owner 通过 `drmModeAddFB2WithModifiers` 建 framebuffer；KMS plane 直接扫描出。
- 如果 UBWC 组合有问题，退回 linear + system heap，再逐步加回 modifier。

### 5.5 帧 pacing

- KMS：`drmModeAtomicCommit` + `DRM_MODE_PAGE_FLIP_EVENT`，用 `drmHandleEvent` 等 flip。
- Vulkan：`VK_KHR_present_wait` + `VK_KHR_present_id`，或 `VK_EXT_swapchain_maintenance1`。
- 默认 FIFO/mailbox；需要低延迟时再试 immediate/async flip（会撕裂）。
- 三缓冲；不要每帧 `drmModeSetCrtc`。
- `--refresh` 按实际面板刷新率设置；不要默认写死 60。

### 5.6 Shader 与 pipeline 缓存

- `MESA_SHADER_CACHE_DIR=/storage/idroid/cache/mesa`
- `MESA_SHADER_CACHE_MAX_SIZE=4G`
- 首次启动后做一次 warm-up，避免进 Home Screen 时卡顿。
- 保留 `reims-vgpu`/`metal2vulkan` 的 pipeline cache；必要时持久化。
- 生产环境关闭 Vulkan validation/loader 调试层。

### 5.7 GPU host 与 ikernel 的协作

- `gpu-host` 保持独立进程，便于隔离和绑核。
- `ikernel` 到 `gpu-host` 的 doorbell/控制环尽量用 shared memory + eventfd；避免每次 socket 往返。
- `--surface-ram` 给足；关键 ring/buffer 可 `mlock`。
- `gpu-host` 绑 CPU6–7；GPU/DSI IRQ 也放到 CPU6/7。
- `ikernel` 的 guest 进程仍按原模型 fork；不要让 GPU host 阻塞 guest syscall 路径。

## 6. Linux 专属优化

### 6.1 内核配置建议

#### 必须保留

- `CONFIG_SECCOMP_FILTER`
- `CONFIG_CROSS_MEMORY_ATTACH`
- `CONFIG_MEMFD_CREATE`
- `CONFIG_FUTEX`
- `CONFIG_EPOLL` / `EVENTFD` / `TIMERFD` / `SIGNALFD`
- `CONFIG_PROC_FS` / `SYSFS` / `TMPFS` / `SHMEM`
- `CONFIG_ARM64_PTR_AUTH`
- `CONFIG_ARM64_USE_LSE_ATOMICS` / `ARM64_LSE_ATOMICS`
- `CONFIG_USER_NS` / `PID_NS` / `NET_NS`（如果做隔离）

#### GPU/显示

| 配置 | 当前 | 建议 |
| --- | --- | --- |
| `CONFIG_DRM_MSM` / `KMS` / `DPU` / `DSI` / `DP` | y | 保留 |
| `CONFIG_DRM_MSM_GPU_STATE` | y | 保留 |
| `CONFIG_QCOM_LLCC` | y | 保留 |
| `CONFIG_DMABUF_HEAPS` / `SYSTEM` / `CMA` | y | 保留 |
| `CONFIG_UDMABUF` | y | 保留（测试用） |
| `CONFIG_DMA_CMA` | y | 保留 |
| `CONFIG_CMA_SIZE_MBYTES` | **32** | **256–512** |
| `CONFIG_DRM_LEASE` | 当前未看到 | 如果做直接 KMS，开启 |
| `CONFIG_DRM_MSM_KMS_FBDEV` | y | 关闭 |
| `CONFIG_DRM_MSM_MDP4` / `MDP5` | y | 不需要可关闭 |
| `CONFIG_DRM_MSM_HDMI` | y | 不需要外接显示可关闭 |
| 不需要的 DSI PHY | y | 可关闭 |

#### 调度/延迟

| 配置 | 当前 | 建议 |
| --- | --- | --- |
| `CONFIG_HZ` | 250 | 1000（测试） |
| `CONFIG_PREEMPT` | y | 保留；可试 `PREEMPT_DYNAMIC`/`PREEMPT_RT` |
| `CONFIG_UCLAMP_TASK` | 未开 | 开启后测试 |
| `CONFIG_SCHED_CLASS_EXT` | 未开 | 可选；不建议首版 |
| `CONFIG_CPU_FREQ_GOV_SCHEDUTIL` | 通常有 | 保留 |
| `CONFIG_DEVFREQ_GOV_PERFORMANCE` | y | 保留；运行时切 performance |
| `CONFIG_CPUSETS` | 需要 | 保留 |
| `CONFIG_CPU_ISOLATION` | 需要 | 如果试 `isolcpus` |
| `CONFIG_NO_HZ_FULL` | 需要 | 如果试 `nohz_full` |
| `CONFIG_RCU_NOCB_CPU` | 需要 | 如果试 `rcu_nocbs` |

#### 内存

| 配置 | 当前 | 建议 |
| --- | --- | --- |
| `CONFIG_TRANSPARENT_HUGEPAGE` | y | 保留 |
| `CONFIG_TRANSPARENT_HUGEPAGE_MADVISE` | y | 保留 |
| `CONFIG_TRANSPARENT_HUGEPAGE_SHMEM_HUGE_NEVER` | y | 改 `ADVISE`（测试） |
| `CONFIG_READ_ONLY_THP_FOR_FS` | 未看到 | 开启后测试共享缓存 |
| `CONFIG_COMPACTION` | 需要 | 保留 |
| `CONFIG_ARM64_MTE` | y | 可测试关闭（iOS guest 不用） |
| `CONFIG_ARM64_SVE` | y | 可测试关闭（减少上下文切换） |
| `CONFIG_ARM64_BTI` | y | 保留 |

#### 调试/开销（性能内核建议关闭）

- `CONFIG_SLUB_DEBUG`
- `CONFIG_FTRACE` / `FTRACE_SYSCALLS`
- `CONFIG_KPROBES` / `UPROBES`
- `CONFIG_DEBUG_INFO` / `DEBUG_INFO_BTF`
- `CONFIG_DEBUG_KERNEL`
- `CONFIG_LOCKDEP` / `PROVE_LOCKING`
- `CONFIG_DEBUG_ATOMIC_SLEEP`
- `CONFIG_DEBUG_SPINLOCK` / `DEBUG_MUTEXES`
- `CONFIG_DEBUG_PREEMPT`
- `CONFIG_PAGE_POISONING`（当前已关）
- `CONFIG_KASAN` / `KFENCE`（当前已关）
- `CONFIG_INIT_ON_ALLOC_DEFAULT_ON`（当前已关）
- `CONFIG_HARDENED_USERCOPY`（当前已关）

保留安全项：`CONFIG_RANDOMIZE_BASE`、`CONFIG_STACKPROTECTOR`、`CONFIG_SECCOMP`。

> 建议做两个内核：`rocknix-stock`（日常/恢复）和 `rocknix-idroid-perf`（性能内核）。
> 不要直接把日常内核改成关闭安全项的版本。

### 6.2 启动参数建议

```text
cma=256M
msm.enable_preemption=1
msm.num_hw_submissions=16
msm.dpu_scanout_ubwc=1
msm.enable_eviction=1
msm.fbdev=0
irqaffinity=6-7
isolcpus=7 nohz_full=7 rcu_nocbs=7
transparent_hugepage=madvise
nowatchdog nosoftlockup
```

可选/高风险：

```text
mitigations=off
```

说明：

- `cma=256M`：当前 32 MB 对 1440×2560 多缓冲偏小。
- `msm.enable_preemption=1`：Adreno 740 是 A7xx，开启抢占；`-1` 是 auto。
- `msm.num_hw_submissions=16`：从 8 提高，需实测是否稳定/更快。
- `msm.fbdev=0`：不需要 framebuffer console。
- `irqaffinity=6-7`：把非绑定中断移到大核；GPU/DSI 还要单独看 `/proc/irq/*/smp_affinity_list`。
- `isolcpus`/`nohz_full`/`rcu_nocbs`：给 GPU host/backboardd 专用核；会牺牲通用调度。
- `mitigations=off`：有安全代价，仅性能内核。

### 6.3 IRQ 与 CPU 绑核

当前：

- CPU0–2：A510 小核；
- CPU3–6：A710/A715；
- CPU7：X3；
- GPU IRQ 195、DSI IRQ 163/192、msm_mdss 162 都在 CPU0。

建议：

1. 把 GPU/DSI/DPU IRQ 移到 CPU7 或 CPU6：
   ```sh
   echo 7 > /proc/irq/195/smp_affinity_list   # gpu-irq
   echo 7 > /proc/irq/163/smp_affinity_list   # dsi_isr
   echo 7 > /proc/irq/192/smp_affinity_list
   echo 7 > /proc/irq/162/smp_affinity_list   # msm_mdss
   ```
2. `gpu-host` 绑 CPU6–7：
   ```sh
   taskset -c 7 ./gpu-host ...
   ```
3. `backboardd` 和渲染主线程用 cgroup cpuset 绑 CPU7；后台 daemon 留小核。
4. 音频线程用 `SCHED_FIFO` + PipeWire 低延迟；不要给整个 guest RT。
5. 用 cgroup v2 给 iDroid 单独 slice：
   - `TasksMax=infinity`
   - `MemoryMax` 按需
   - `CPUAffinity`/`cpuset`
   - `OOMScoreAdjust`

### 6.4 内存与 I/O

- `vm.swappiness=10`；15 GiB 内存足够，避免换出 guest/GPU 页面。
- 共享缓存启动前 `MADV_WILLNEED`/`posix_fadvise(POSIX_FADV_WILLNEED)`。
- guest 堆/栈 `MADV_HUGEPAGE`。
- 共享缓存尝试 `READ_ONLY_THP_FOR_FS` + `MADV_HUGEPAGE`。
- GPU ring、显示 buffer、音频 ring `mlock`；不要全量锁定。
- `/storage` 使用 `noatime`；UFS devfreq 启动阶段可设 performance。
- I/O 调度器试 `mq-deadline` 或 `none`；不要用 `bfq` 跑 iOS 启动。
- 避免 zram/swap 掩盖内存压力；如果必须 swap，降低 swappiness。

### 6.5 构建优化

- C++：`-O3 -DNDEBUG -flto -fno-plt -fvisibility=hidden`
- 指令集：`-march=armv8.6-a+lse+rcpc+fp16+dotprod+i8mm`（X3/A715/A710/A510 都安全）
- Rust：`-C opt-level=3 -C target-feature=+lse,+rcpc,+fp16,+dotprod,+i8mm`，LTO，`panic=abort`
- `ikernel` 可做 PGO/BOLT：跑一次完整启动采集 profile，再重编译。
- 页面大小 4 KB 与 Android 测试设备一致；不要假设 16 KB。

### 6.6 运行时环境

```sh
export MESA_SHADER_CACHE_DIR=/storage/idroid/cache/mesa
export MESA_SHADER_CACHE_MAX_SIZE=4G
export MESA_VK_WSI_PRESENT_MODE=mailbox
export PIPEWIRE_LATENCY=128/48000
```

GPU governor：

```sh
echo performance > /sys/class/devfreq/3d00000.gpu/governor
```

如果 `performance` 导致过热/降频，改用 `userspace` 固定到 680/860 MHz 做对比。

## 7. 原生前端

### 7.1 职责

1. 首次启动向导：设备检查、固件下载、固件准备、启动。
2. 显示：
   - GPU 路径：接收/持有 DMA-BUF，KMS/Wayland 显示；
   - 不提供 CPU/panel link 显示回退；GPU 窗口不可用即启动失败。
3. 输入：
   - Goodix 触摸屏 → panel touch；
   - 手柄/按键 → HID/手势；
   - 边缘滑动 → Home/Control Center；
   - 退出/音量/电源快捷键。
4. 音频：
   - 连接 TCP 27043，16-bit stereo 48 kHz；
   - 写入 PipeWire/ALSA；
   - 低延迟、无 underrun。
5. 生命周期：
   - 启动/停止 ikernel；日志；退出清理；
   - suspend/resume；
   - 错误提示（首启失败、固件缺失、GPU host 失败）。
6. 集成：
   - `/storage/roms/ports/idroid.sh` 启动脚本；
   - EmulationStation 端口项；
   - 可选 systemd unit。

### 7.2 目录与路径

建议：

```text
/storage/idroid/
  root/            # iOS 根文件系统（约 28 GB）
  disks/           # disk0s1 稀疏镜像
  run/             # 共享内存 arena / scratch
  logs/            # ikernel.log, gpu-host.log, frontend.log
  cache/           # Mesa shader cache, pipeline cache
  firmware/        # 下载的 IPSW 成员
  config/          # ikernel.args, gpu-host.args
```

不要使用 Android 的 `files/`、`run-as`、`/data/local/tmp` 路径。

### 7.3 协议

- Panel link：TCP `127.0.0.1:27042`，`kernel/hostlink.h`。
- Audio link：TCP `127.0.0.1:27043`。
- GPU display link：Unix socket + `SCM_RIGHTS` DMA-BUF，新增 Linux 协议。
- GPU host：抽象 Unix socket（`--gpu @name`）。
- 所有 socket 只监听 loopback / 抽象命名空间；不要暴露到 LAN。

### 7.4 输入细节

- 触摸屏：读取 `/dev/input/event*` 的 `ABS_MT_*`；用 `EVIOCGRAB` 独占；做坐标缩放/旋转。
- 手柄：`js*`/event；映射：
  - A/B/X/Y → iOS 触摸/手势或按键；
  - 方向键/摇杆 → 滑动/点击；
  - Start/Select → Home/Control Center；
  - 音量键 → HID volume；
  - 电源键 → 面板开关。
- 触摸坐标：iPhone 面板 1170×2532，设备 1440×2560；建立统一变换矩阵。
- 设备横屏/竖屏：明确 UI 方向；KMS rotation 或 GPU rotate；gamescope 可 `--force-orientation`。

## 8. 固件下载与准备

### 8.1 顺序

```text
1. Linux ikernel 可运行
2. fwprep（linux/arm64）可运行
3. 下载三个固件成员（DeviceTree/System/OS cryptex）
4. fwprep install -firmware DIR -root ROOT -ikernel IKERNEL
   -> 解 AEA/APFS、准备共享缓存、写 IOKit registry、建 Data volume
5. fwprep data -root ROOT -ikernel IKERNEL
6. ikernel --root ROOT /sbin/launchd
```

注意：`fwprep data/install` 会调用 `ikernel` 执行固件里的 `newfs_apfs`，所以 **不能先有 Data volume 再有 ikernel**；顺序不能反。

### 8.2 下载器移植

`app/src/.../FirmwareDownload.java` 的逻辑需要移植为原生 CLI（Go/Python）：

- Apple CDN URL、HTTP Range、断点续传；
- 三个成员的 size/CRC；
- AEA 解密 key 来自 URL；
- 进度输出（可供前端显示）；
- 失败重试/校验；
- 不把固件写入仓库或发行物。

### 8.3 存储

- root 约 28 GB；
- 下载约 11 GB；
- Data volume 是 128 GB 稀疏镜像；
- `/storage` 剩余约 219 GB，足够；
- 安装完成后可删除下载缓存；
- 确认文件系统支持稀疏文件（ext4 默认支持）。

## 9. 构建、CI 与部署

### 9.1 CI 分工

| 环境 | 负责 |
| --- | --- |
| GitHub macOS runner / 远程 Mac | `build-audio.sh`、`build-installer.sh`、`build-guest.sh`、Metal bundle；Xcode 27.2 + iOS SDK 27 |
| GitHub arm64 Linux runner / Mac 上的 arm64 Linux 容器 | `ikernel`、`fwprep`、`gpu-host`、`libreims_vgpu.so`、`idroid-ui`；单元测试/编译检查 |
| Rocknix 设备 | 运行、固件准备、性能验证；不在设备上编译 |

如果没有 arm64 Linux runner：

- 用 `ubuntu-latest` + `aarch64-linux-gnu` 交叉编译器 + sysroot；
- 或远程 Mac 上跑 arm64 Linux 容器/VM；
- 不建议在 Rocknix 设备上本地编译。

当前已实现（独立 workflow，不修改上游 workflow）：

- `.github/workflows/rocknix.yml`，仅 `workflow_dispatch` 手动触发，运行在
  `ubuntu-24.04-arm`；
- 构建 native glibc `ikernel`（CMake）和 `fwprep`（cgo）；
- 编译并运行 glibc 版 `tests/host/locktest`；
- 冒烟：`ikernel` 无参数、空 root；
- artifact：`ikernel`、`fwprep`、`locktest`、`tools/panel.py`。

手动触发（不会因 push/pull_request 自动运行）：

```sh
# 只产出 artifact
gh workflow run rocknix.yml -R weihuoya/iDroid --ref main

# 同时发布到 Release 页（prerelease，不设为 latest）
gh workflow run rocknix.yml -R weihuoya/iDroid --ref main \
  -f release=true -f tag=rocknix-linux-arm64
gh run list -R weihuoya/iDroid --workflow rocknix.yml --limit 1
```

Release 页：<https://github.com/weihuoya/iDroid/releases/tag/rocknix-linux-arm64>

发布物是 `idroid-rocknix-linux-arm64.tar.gz` 和对应的 `.sha256`，包含 `bin/ikernel`、
`bin/fwprep`、`bin/locktest`、`tools/panel.py`、`docs/rocknix-port.md` 和 `LICENSE`。
Release 标记为 prerelease 且 `--latest=false`，避免影响 Android App 的更新检查；发行物不含固件。

上游 `Test` workflow 已经用 NDK 构建 Android 静态 `ikernel`，并在 `ubuntu-24.04-arm` 上运行
（`IDROID_TARGET=local`）。本 workflow 补的是 Rocknix 需要的 **glibc 原生构建**，两者并行、
互不替代。为了让 Linux 动态链接而只改了一处上游构建文件：`CMakeLists.txt` 的 `-static`
现在只在 `ANDROID` 下生效，Android CI 行为不变。

### 9.2 构建命令（待实现）

建议新增：

```sh
scripts/rocknix/build-ikernel.sh
scripts/rocknix/build-fwprep.sh
scripts/rocknix/build-gpu.sh
scripts/rocknix/build-ui.sh
scripts/rocknix/package.sh
scripts/rocknix/deploy.sh        # scp/ssh
scripts/rocknix/boot.sh
scripts/rocknix/test.sh
```

内核：

```sh
# 使用 Rocknix 内核源码 + 配置片段，在 CI/容器中构建
make ARCH=arm64 olddefconfig
make ARCH=arm64 -j$(nproc) Image dtbs modules
```

### 9.3 发行物

```text
idroid-rocknix-aarch64-<version>.tar.gz
  bin/ikernel
  bin/fwprep
  bin/gpu-host
  bin/idroid-ui
  lib/libreims_vgpu.so
  assets/reims-graphics.bundle/       # iOS 侧 Metal bundle
  guest/iDroidAudio.driver/
  guest/idroid-installd
  scripts/
  licenses/
  NOTICES
```

不包含：

- 任何 Apple 固件；
- 下载缓存；
- `work/`、`build/`；
- 用户数据。

部署：

```sh
scp idroid-rocknix-aarch64-*.tar.gz root@device:/storage/
ssh root@device 'cd /storage && tar xzf ...'
```

不需要 adb。

### 9.4 内核构建

- 做独立配置片段，例如 `docs/rocknix/idroid-perf.config`。
- 保留 stock 内核启动项；性能内核装到单独条目。
- CI 构建 `Image`/`dtbs`/`modules`，产物进 tar。
- 启动后 `zcat /proc/config.gz` 校验关键项。
- 记录 `uname -r`、`/proc/cmdline`、`msm` 参数。

### 9.5 Rebase 维护

后续一般用 rebase 合并上游，因此把 Rocknix 改动尽量隔离：

- 新增文件集中在 `.github/workflows/rocknix.yml`、`docs/rocknix-port.md`、后续
  `scripts/rocknix/`；
- 不修改 `.github/workflows/apk.yml`、`test.yml`、`site.yml`、`issues.yml`、`pr-review.yml`；
- 唯一改到的上游构建文件是 `CMakeLists.txt`：`-static` 只在 `ANDROID` 下生效，Android CI
  行为不变；
- 上游源码另有两处 glibc 可移植性 include 修复：`kernel/path.cpp` 的 `<cstdio>`、
  `kernel/signals.h` 的 `<signal.h>`；rebase 时留意这两个文件；
- `kernel/` 的源文件列表由现有 CMake target 驱动；上游增删源文件后不需要改 workflow；
- rebase 后检查：
  1. 上游 `Test`/`APK` workflow 仍通过；
  2. 本 workflow 的 glibc 编译通过；
  3. `kernel/bsd_net.cpp` 的 DNS 后端是否有新变化；
  4. 不要把 `work/`、`build/`、固件或 CI 产物提交。

## 10. 测试与验收

### 10.1 测试层级

1. **编译/单元**
   - `go test ./...`（`tools/fwprep`）。
   - Linux 编译 `ikernel`、`gpu-host`、`idroid-ui`。
   - `spikes/p0probe.c` 在目标设备运行。

2. **运行时冒烟**
   - `ikernel --root ... /sbin/launchd`。
   - `tools/panel.py shot` / `watch`（GPU 未通时验证 boot）。
   - `tools/panel.py tap/swipe`。
   - `tools/panel.py listen out.wav`。

3. **GPU 正确性**
   - `metaltri`：三角形 + compute pass。
   - `metaldev`：device 创建。
   - `metalsurf`：IOSurface。
   - `metalblur`：compute/blur。
   - `metalfetch`：in-place attachment reads 像素级验证。
   - `tests/guest/surfacetiles`、`surfaceport`、`devid`。
   - `gpu/tests/regress.sh`、`stress.sh`、`kill.sh`。

4. **启动/稳定性**
   - 冷启动到 Home Screen；
   - 首次启动 migration；
   - 30 分钟空闲/滚动；
   - reboot；
   - suspend/resume；
   - 强行 kill/respawn。

5. **性能**
   - boot time；
   - Home Screen 滑动、Settings、App Library；
   - `gpu-host -v`、`--trace`；
   - `ikernel --log frames`；
   - GPU freq、CPU 利用率、内存、功耗、温度；
   - `MESA_SHADER_CACHE` 命中/编译时间。

### 10.2 GPU 验收标准（必须）

- [ ] `gpu-host` 运行，`ikernel --gpu` 启动到 Home Screen。
- [ ] 显示路径是 GPU 渲染 + Wayland/DMA-BUF/KMS（或 gamescope 直接扫描出），**不是 panel link CPU 拷贝，也不存在 CPU 回退**。
- [ ] `metaltri`、`metaldev`、`metalsurf`、`metalblur` 通过。
- [ ] `metalfetch` 像素验证通过。
- [ ] 连续运行 1 小时无 GPU hang、无 `msm` 报错、无 `gpu-host` 崩溃。
- [ ] suspend/resume 后 GPU 可恢复（或明确记录暂不支持）。
- [ ] `dmesg` 无持续 `msm`/IOMMU 错误。
- [ ] 性能目标：Home Screen/设置页稳定 60 fps；复杂页面不低于 30 fps；具体以设备实测为准。

### 10.3 回归项

- 首次启动向导；
- 固件校验/断点续传；
- 音频无声/爆音；
- 触摸坐标偏移；
- 旋转/缩放错误；
- 退出后残留 `ikernel`/`gpu-host` 进程；
- 热降频；
- 内存压力下的 OOM。

## 11. 安全与法律

### 11.1 安全

Android 上 App 沙箱是安全边界；Rocknix 上没有。不要把 iOS guest 直接以 root 裸跑作为长期方案。

建议：

- 专用 `idroid` 用户；
- mount/PID/net namespace；
- cgroup v2：`TasksMax=infinity`、内存上限、cpuset；
- 固件只读，Data volume 可写；
- 只暴露 loopback/抽象 socket；
- 不把宿主 `/proc`、`/sys`、`/dev` 全量暴露；
- `process_vm_readv` 跨进程限制在同用户/同 namespace；
- 前端与 GPU host 分离权限：GPU host 只需 render node，前端才需要 card0/KMS。

### 11.2 法律

- 仓库和发行物不包含 Apple 固件、Apple 二进制或解密内容。
- 固件由用户从 Apple 服务器下载；遵守 Apple 许可。
- 项目 GPL-3.0-or-later；`gpu/patches/`、`gpu/bundle/compat/`、`tools/fwprep/aea/` 保持各自许可证。
- 修改版使用自己的名称/图标，遵守 `TRADEMARKS.md`。
- 不加入绕过 DRM/激活/签名的代码。

## 12. 里程碑

### M0：Linux 运行时冒烟

- Linux aarch64 `ikernel` 构建。
- `.github/workflows/rocknix.yml` 产出 glibc `ikernel`/`fwprep` artifact。
- staged root + `ikernel --root` 启动。
- `tools/panel.py shot` 能看到画面。
- 验收：仅作为内核/loader 调试，不作为交付；无 GPU 不交付。

### M1：GPU 链路验证

- Linux `libreims_vgpu.so` + `gpu-host`。
- 上游 Linux 窗口 + Turnip 出图。
- `metaltri`/`metaldev` 通过。
- 验收：GPU 路径成立；记录帧率/错误。

### M2：零拷贝显示

- Linux display link（DMA-BUF/SCM_RIGHTS）。
- KMS 或 gamescope 直接扫描出。
- UBWC 扫描出。
- 验收：无 CPU 拷贝；`metalfetch` 通过；帧率达标。

### M3：原生前端 MVP

- 显示/触摸/手柄/音频。
- 首次启动向导、固件下载/准备。
- EmulationStation ports 入口。
- 验收：冷启动到 Home Screen；触摸/声音可用；30 分钟稳定。

### M4：性能内核与调优

- CMA、IRQ 绑核、GPU governor、preemption、HZ/THP。
- Turnip 专属路径、shader cache、pipeline cache。
- 验收：性能目标；热稳定；无回归。

### M5：产品化

- 安全隔离、日志、设置、IPA 安装、更新。
- 打包、CI release、部署脚本。
- 验收：可重复安装/升级；无固件分发；文档完整。

## 13. 风险与待决问题

| 风险 | 影响 | 缓解 |
| --- | --- | --- |
| Turnip 与 reims-vgpu/metal2vulkan 行为差异 | GPU 路径可能出图错误/挂死 | 先跑 `metaltri`/`metalfetch`；GPU 不可用则不交付，不做 CPU viewer 回退 |
| 上游 Linux 窗口仅 X11/XWayland | 多一次合成拷贝 | 尽快上 Wayland/KMS DMA-BUF |
| KMS master 与 sway/gamescope 冲突 | 无法直接扫描出 | 用 gamescope 或停 sway/独立 VT；考虑 DRM lease |
| CMA 32 MB 不足 | 显示 buffer 分配失败 | 内核配置/`cma=` 提高到 256–512 MB |
| GPU/DSI IRQ 在 CPU0 | 延迟/卡顿 | 绑到 CPU6/7 |
| 2K 屏软件/合成开销 | 帧率低 | GPU 直出 + UBWC + 缩放一次 |
| glibc `ucontext_t` ABI | 编译失败/信号异常 | CI 编译 static_assert；必要时调整 `TH_FAST_MC` |
| root 运行 guest | 安全风险 | 专用用户 + namespace + cgroup |
| 内核性能改动导致不稳定 | 启动失败/热问题 | 独立性能内核 + 保留 stock 启动项 |
| 固件下载/准备复杂 | 首启失败 | 先 staged root 验证；再移植下载器 |
| Linux DNS resolver（`kernel/bsd_net.cpp`） | 域名解析失败 | 用 host `getaddrinfo`/`resolv.conf` 或 guest 侧 DNS bridge |
| 法务/分发 | 不能带固件 | 用户自行下载；发行物不含固件 |

待决问题：

1. reims-vgpu 的 Linux C API 是否直接暴露 `export_dma_buf` 与 window 配置？需要读上游头文件确认。
2. 上游 Linux 窗口是 X11 还是 Wayland？如果只有 X11，是否接受 XWayland 过渡？
3. 前端选择 C++/SDL2 还是 Rust/Wayland/KMS？建议先 C++/DRM 或 Rust/DRM，减少依赖。
4. KMS 直接扫描出 vs gamescope：哪个先做？建议 gamescope 先通，KMS 后优化。
5. 设备竖屏 vs 横屏：iOS 面板竖屏，Rocknix 前端如何呈现？建议先竖屏全屏，后续再加旋转。
6. 内核是否单独维护性能分支？建议是，保留 stock 恢复。
7. 安全隔离程度：首版是否接受专用用户 + cgroup，后续再加 namespace/只读根？

## 14. 变更文件地图

| 路径 | 改动 |
| --- | --- |
| `CMakeLists.txt` | `-static` 改为 `if(ANDROID)`；Linux 动态链接；Android 行为不变 |
| `.github/workflows/rocknix.yml` | 独立 Rocknix arm64 build；不修改上游 workflow |
| `docs/rocknix-port.md` | 本文 |
| `kernel/signals.h` / `kernel/entry.S` | `<signal.h>`；glibc `ucontext_t` 偏移验证；必要时调整 `TH_FAST_MC` |
| `kernel/path.cpp` | `<cstdio>`；glibc 下 `snprintf` 声明 |
| `kernel/bsd_net.cpp` | Linux resolver 后端；不能走 Android `dnsproxyd` |
| `kernel/display_link.h` | 保留 Android；新增 Linux display link 头 |
| `kernel/gpu.cpp` | Linux surface present 路径；host display context |
| `gpu/host/display_out.hpp` | Android 专用；Linux 构建排除 |
| 新 `gpu/host/display_out_linux.hpp` | DMA-BUF/KMS/Wayland 显示后端 |
| `gpu/host/gpu-host.cpp` | 移除 Android relay/AImageReader；新增 Linux 参数 |
| `gpu/patches/reims-vgpu/` | Linux 窗口/DMA-BUF；Android 保持 |
| `gpu/patches/metal2vulkan/` | Turnip 条件路径；保留 Adreno 840 工作区 |
| `scripts/gpu-sources.sh` | 增加 `aarch64-unknown-linux-gnu` 目标 |
| `scripts/build-gpu.sh` | Linux 构建；不再依赖 NDK |
| `scripts/device.sh` | 增加 Rocknix 目标；SSH/scp |
| `scripts/boot.sh` / `run.sh` / `test-*.sh` | 新增 Rocknix 版本或参数 |
| `tools/fwprep/` | Linux/arm64 构建；无代码改动优先 |
| `tools/panel.py` | 冒烟测试；可加 Wayland/KMS 小工具 |
| `app/` | 不移植；只读参考 |
| `guest/` | 不变；macOS 构建 |
| `tests/` | guest 不变；host 测试适配 Linux |
| `docs/rocknix-port.md` | 本文 |

## 15. 参考

- `README.md`：项目总体架构、启动流程、选项、布局。
- `gpu/README.md`：GPU 架构、构建/测试/测量、限制。
- `docs/gpu/in-place-attachment-reads.md`：Adreno attachment-read 根因与修复。
- `CONTRIBUTING.md`：许可证、DCO、无 Apple 代码规则。
- `KNOWN-ISSUES.md`：设备要求、GPU 支持矩阵。
- `AGENTS.md`：仓库开发约定。
- 上游：reims-vgpu、metal2vulkan（`scripts/gpu-sources.sh` 固定 commit）。
- Mesa/Turnip、Linux DRM/KMS、Vulkan external memory/DMA-BUF 文档。
