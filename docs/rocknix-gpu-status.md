# Rocknix GPU 验证记录（2026-12-11）

> 本文记录 iDroid 在 ROCKNIX/SM8550 上跑通 GPU 路径的实测状态、根因和下一步。
> 设备：AYANEO Pocket S 2K（SM8550，Adreno 740，ROCKNIX nightly 20261208，内核 7.3.7）。
> 固件：iOS 27.2.1（24B156，iPhone14,7），root 在 `/storage/games-internal/ios/root`。
> 代码：本仓库 `gpu/` + GitHub CI 的 `rocknix-gpu` release；guest bundle 在 Mac 上构建。
> 这是开发记录，不是验收报告：Home Screen 已经通过 GPU 路径出现（panel link），
> 启动不再需要 poke；原生显示窗口和 scanout 还没有接上。

## 1. 结论

- **Turnip + reims-vgpu + gpu-host 在 ROCKNIX 上已经跑通。**
  backboardd 作为第一个 GPU client 完成了 Features、OpenContext、3 次 QueueCreate、
  35 次 Submit（类型 515:1、523:1、529:24、530:2、531:7），说明 Metal 命令已经真实
  进入 Vulkan/Turnip，不再是“只连上 host”。
- **SpringBoard 的 sampler 崩溃来自用错 bundle。** 2026-12-10 测试的
  `reims-graphics.bundle` 是从未打补丁的 reims-vgpu 构建的，缺少
  `gpu/patches/reims-vgpu/` 的 iOS 27.2.1 适配；按补丁树重建后，同一个 boot
  命令下 SpringBoard 不再 abort，Home Screen 已通过 panel link 出现（1170x2532）。
- **原生显示窗口已经出现。** 库的 SDL3 Wayland 窗口全屏显示 GPU 画出的 Home Screen
  （Vulkan WSI/DMA-BUF，无 CPU 读回）；当前在 2560x1440 横屏输出上拉伸了竖屏画面，
  方向还没处理。
- **initLimits 的 poke 已经去掉。** bundle 的 `RgfxMetalDevice -initLimits` 用实测的
  264 字节 `_limits` 表填基类的 limits（§3），启动不再需要 `--poke`，Home Screen 仍能
  起来。剩余问题见 §6。

## 2. 复现命令

### 2.1 gpu-host

```sh
cd /storage/games-internal/ios/gpu-linux
env -u LD_LIBRARY_PATH \
  XDG_RUNTIME_DIR=/var/run/0-runtime-dir WAYLAND_DISPLAY=wayland-1 \
  SDL_VIDEO_DRIVER=wayland SDL_VIDEO_WAYLAND_APP_ID=idroid \
  REIMS_VGPU_WINDOW_BORDERLESS=1 \
  setsid ./bin/gpu-host -v --display none @idroid-gpu \
  > ../gpu-host.log 2>&1 < /dev/null &
```

`--display none` 在 Linux 上只表示“有显示”，relay 参数被忽略；窗口由仓库打补丁后的
reims-vgpu 自己创建。`DisplayOut::showing()` 必须在 start 后为 true，否则 host 的
`present()` 会拒绝每个 present，库的 display sink 收不到帧。`XDG_RUNTIME_DIR` 是
ROCKNIX sway 的目录，不同镜像可能不同；`REIMS_VGPU_WINDOW_BORDERLESS=1` 让窗口全屏。

### 2.2 ikernel

```sh
cd /storage/games-internal/ios
env -u LD_LIBRARY_PATH setsid ./bin/ikernel \
  --root "$PWD/root" --panel-port 27042 --refresh 60 \
  --gpu @idroid-gpu --gpu-not cameracaptured \
  --guest-env CA_DISABLE_PRECOMPILED_PIPELINES=1 \
  --guest-env CA_DISABLE_COMPRESSED_CG_IMAGES=1 \
  --guest-env RB_DISABLE_GPU=1 \
  --guest-env CA_DISABLE_COMPUTE_BLUR=1 \
  --guest-env CA_DISABLE_BACKDROP_COMPUTE=1 \
  --log load,missing /sbin/launchd \
  > boot-gpu.log 2>&1 < /dev/null &
```

这组 `--guest-env` 与 Android 的 `scripts/boot-gpu.sh` 一致，是 Core Animation 在
Adreno 上跑 Metal 的必要条件。

诊断时把 `--log load,missing` 换成 `--log load,missing,trap`，并用
`--only SpringBoard,backboardd` 限定详细日志；再给这两个进程
`--guest-env OS_ACTIVITY_DT_MODE=1`，把 os_log 路由到 stderr。注意 `--only` 也会让
`--guest-env` 只传给匹配的进程。

### 2.3 历史：绕过 initLimits 用的 poke（已不需要）

Metal 的 `-[_MTLDevice initLimits]` 在 iOS 27.2.1 上会检查 5 个 limit 必须大于 0，
而模拟的 IOGPU device info 是全 0。临时把 5 个断言 helper 的入口改成 `ret`，并把
冷路径末尾跳回函数 epilogue，避免它掉进下一个函数（2026-12-11 起由 bundle 的
`-initLimits` 覆盖取代，见 §3）：

```text
--poke 0x1a584ca70=0xd65f03c0   # _limits.maxColorAttachments > 0
--poke 0x1a584ca48=0xd65f03c0   # _limits.maxIndirectBuffers > 0
--poke 0x1a584ca20=0xd65f03c0   # _limits.maxIndirectTextures > 0
--poke 0x1a584c9f8=0xd65f03c0   # _limits.maxIndirectSamplers > 0
--poke 0x1a584c9d0=0xd65f03c0   # _limits.maxIndirectSamplersPerDevice > 0
--poke 0x1a56b26e8=0x17ffffec   # 冷路径末尾 b 0x1a56b2698（epilogue）
--probe-after 0
```

这些地址属于 iOS 27.2.1 的 `Metal.framework`（dyld shared cache，固定映射），
不是本仓库代码；换固件版本后地址会变。现在启动命令不再带 `--poke`。

## 3. 根因一：IOGPU device info 全 0 触发 initLimits 断言

`kernel/gpu.cpp` 对 IOGPU 设备 client 的 selector 2（536 字节 device info）返回全 0，
注释里写明“它的 u32 at 0x14 是 0x18 处表的项数，这个设备没有表”。这在 macOS 26
的 Metal 上可以接受，但 iOS 27.2.1 的 `_MTLDevice initLimits` 会断言：

```text
_limits.maxColorAttachments > 0
_limits.maxIndirectBuffers > 0
_limits.maxIndirectTextures > 0
_limits.maxIndirectSamplers > 0
_limits.maxIndirectSamplersPerDevice > 0
```

崩溃栈（abort 前）先是 `-[_MTLDevice initLimits]` 的断言 helper，随后进程 abort。
把上面 5 个 helper 改成 `ret` 后，backboardd 不再 abort，并开始正常建队列/提交；
但冷路径会顺序执行完 5 个 helper 后掉进下一个函数（x0=0 → SIGSEGV），所以还要
把 0x1a56b26e8 改成跳回 epilogue。

**已实现（2026-12-11）**：在 guest bundle 的 `RgfxMetalDevice` 里覆盖
`-initLimits`，不再调用基类（基类读全 0 的 device info 后会断言），直接把
`_MTLDevice` 的 `_limits` 填成一份完整表。布局是在 guest 里用 Objective-C runtime
introspection 测的：iOS 27.2.1 的 `_limits` 在 `_MTLDevice` offset 8，264 字节，
64 个 u32 字段后跟 `maxBufferLength` 的 u64；字段名和顺序由 ivar 的 type encoding
给出。值来自 Mac 上 M4 的 `_MTLDevice._limits` dump（两者字段布局完全一致），
`maxBufferLength` 取 4 GiB。填满整张表是必要的：只填 5 个断言字段时 SpringBoard
能起来但画面是黑的，说明 `initLimits` 还会写其它纹理/缓冲区 limit。

另一条路（仍可选）：在 `kernel/gpu.cpp` 里为 selector 2 填一份合理的 IOGPU
device info，让基类的 `initLimits` 自己算出这些值；需要 536 字节 device info 的
字段布局，可以从 Metal `initLimits` 的读取代码反推，或写一个小工具在真机上 dump。

## 4. 根因二（已更正）：测试用的 bundle 不是补丁树构建的

2026-12-10 的 root bundle 是 Mac 上从**未打补丁的 reims-vgpu**（固定提交 `abc5591`，
没有应用 `gpu/patches/reims-vgpu/` 的补丁）构建的。旧二进制的 `strings` 里没有补丁新增的
`RgfxRotatedSurface` 等符号（A15 feature profile 也来自补丁）；补丁树构建的 bundle
才有。因此 iOS 27.2.1 的 SpringBoard 走到与补丁树不同的状态，在
`-[RgfxComputeCommandEncoder setSamplerStates:lodMinClamps:lodMaxClamps:withRange:]`
里抛 C++ 异常并 abort。

2026-12-11 用 `work/src/reims-vgpu`（`abc5591` + 补丁）重建 bundle 后，同样的
`gpu-host`/`ikernel` 命令下（当时还带 poke）SpringBoard 不再崩溃，backboardd 继续提交，
Home Screen 通过 `tools/panel.py shot` 出现（1170x2532，GPU client 包括
SpringBoard/backboardd/WidgetRenderer）。因此这一项不是 reims-vgpu 上游需要 fork 的
bug，而是构建产物用错。

同时给 bundle 的 27 个 `withRange` setter 加了范围检查：`range.length > 1M` 或
`location + length` 超出 uint32 时拒绝并记录 location/length/resident/available；
本次成功 run 没有触发，保留作为诊断和安全网。

## 5. 已验证的部分

- `gpu-host`：wire 3、region 1024 MiB、surface RAM 1024 MiB，Turnip（Mesa 26.2.4，
  系统 `/usr/lib/libvulkan_freedreno.so`）初始化成功。
- `ikernel --gpu @idroid-gpu`：guest 的 RGFX user client 能打开、Features/DeviceInfo/
  OpenContext 正常，QueueCreate/Submit 已进入 host。
- 0x107（WaitCompletions）语义已修正：host 不再在 200 ms 超时后返回
  `kIOReturnAborted`，而是等到 wake 计数变化或 context 关闭；否则 bundle 会把
  “aborted”当成线程被中断并释放 context。
- 从补丁树重建 bundle 后，SpringBoard 不再在 sampler 方法 abort；Home Screen 已通过
  `tools/panel.py shot` 截到（1170x2532，GPU client 包括 SpringBoard、backboardd、
  WidgetRenderer）。两个大 widget 和部分图标标签仍是黑的/缺失。
- 去掉 `--poke` 后（bundle 的 `-initLimits` 覆盖），SpringBoard 同样起来，Home Screen
  通过 panel link 截到（1170x2532）；不再需要运行时改 Metal.framework 的代码。
- 原生显示已经通过库的 SDL3 Wayland 窗口工作：`DisplayOut::showing()` 在 start 后为
  true，`present()` 不再拒绝帧；窗口以 `REIMS_VGPU_WINDOW_BORDERLESS=1` 全屏显示 GPU
  画出的 Home Screen。Vulkan WSI 把 swapchain image 作为 DMA-BUF 交给 sway，没有
  CPU 读回。`waits_for_copy()` 在 Linux 上为 false，present 不再等 Android 的 copy
  notice，也没有 50 ms 空等。
- 方向还没处理：库窗口填满 sway 的 2560x1440 横屏输出，1170x2532 的竖屏 guest 被横向
  拉伸；需要把输出旋转到竖屏、让窗口保持宽高比，或走 KMS 直出。
- 之前 Android/Adreno 740 的 GPU 路径（`docs/gpu/adreno-740-turnip.md`）在 macOS 26
  上到过 Home Screen；本次 Rocknix 的差异主要在 iOS 27.2.1 的 Metal 校验和 host 的
  Vulkan/Turnip 组合（系统 Mesa 而不是随包的 Turnip）。

## 6. 下一步顺序

1. （可选）把 bundle 的 `-initLimits` 覆盖换成 ikernel 填 IOGPU device info；当前的
   覆盖已经让启动不需要 poke。
2. 显示方向：当前库窗口填满 2560x1440 横屏输出，竖屏 guest 被拉伸；需要旋转输出/保持
   宽高比。之后再考虑 KMS/DMA-BUF 直出（stage B）和 rockdash 集成。
3. 处理 Home Screen 的显示残留：两个大 widget 占位是黑的，部分图标标签缺失；按
   `docs/gpu/` 的 texture/格式分析继续查。
4. 把显示/启停接入 rockdash（`docs/platform/IDROID.md` 已描述 `idroid.start/stop/
   show/hide/toggle` 和 `display.focus` 的接口，代码尚未实现）。
5. 再考虑 KMS/DMA-BUF 直出、CPU 绑核、CMA 等 Rocknix 专属优化。

## 7. 测试后的清理（重要）

每个 guest 进程都会映射一份 1 GiB 的 GPU region。用 `pkill ikernel` 只杀 launchd，
子进程的 comm 是 `backboardd`/`SpringBoard`/…，会变成孤儿并继续占内存。2026-12-11
一次清理发现 **391 个** 这样的进程，释放约 8.5 GB 内存和 2 GB swap。正确做法：

```sh
for p in /proc/[0-9]*; do
  exe=$(readlink "$p/exe" 2>/dev/null) || continue
  case "$exe" in
    /storage/games-internal/ios/bin/ikernel|*/gpu-host) kill -9 "${p#/proc/}" ;;
  esac
done
```

停止后再删除 `boot-gpu.log`、`gpu-host.log` 等测试日志；不要删 `root/`、`disks/`
和固件文件。
