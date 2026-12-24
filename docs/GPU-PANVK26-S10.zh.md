# S10 路线 A：Mesa 26.3.1 PanVK + AdrenoMetal@bfb49d4e + metal2vulkan runtime v2 移植全程记录

- 目标设备：Samsung Galaxy S10（`beyond1lte` / Exynos 9820 / **Mali-G76 MP12，Bifrost v7，Job Manager**）/ iOS 16.5（`20F66`）
- 起始基线：`bootable-gl1077`（主仓 `2eba04e`，基底 `boot-beyond1lte-batt-c8-gpu-gl1077-base.tar`）
- 开始时间：2026-12-24
- 目标：验证“克隆/对齐上游高完成度 Metal-over-Vulkan 栈”能否在 S10（Mali-G76）上同时实现**高 UI 流畅度、0 Respring 稳定性与更好的第三方 App/游戏兼容性**；若实机性能不达预期，再切至路线 B（`UniXNU/NativeMetal` 前端 + 自研 Mali Bifrost 异步后端）。

---

## 0. 选型与上游版本锁定

| 组件 | 仓库 / 版本 | 用途 |
|---|---|---|
| **MaliMetal**（参考与 Mesa 补丁来源） | `Dracen-W/MaliMetal` @ `2c5840d`（本地 `refs/MaliMetal`） | 提供 Mesa 26.3.1 DRM-free PanVK Bifrost v7 18 个补丁、iOS 16 踩坑修复（`shadow_splice` 禁用、`IOSurface` pin、XPC 沙盒等） |
| **Mesa PanVK** | `mesa-26.3.1`（`fec8830e9c94`） | 相比本地旧 `mk-panvk.sh` 的 `25.0.7` 跨越一个大代：含 Bifrost JM `prepare_draw` / atom 缩减优化、原生 `VK_EXT_rasterization_order_attachment_access`（`0022`）与零拷贝 `VK_EXT_external_memory_host`（`0023`） |
| **Metal 前端** | `UniXNU/AdrenoMetal` @ `bfb49d4e`（本地 `refs/AdrenoMetal`） | 较 `MaliMetal` 当前钉住的 `cc0a4e8e` 领先 76 个提交：含 PR `#72`（runtime v2 + 零拷贝 in-place host-import 纹理 + 双平面 YCbCr）、PR `#74/#77`（64B 对齐）、PR `#78`（同 CB **Pass Fusion** 合并 render pass + Phase 2 wired memory reclaim）、PR `#84`（交互式合成器大核调度） |
| **metal2vulkan** | `UniXNU/metal2vulkan` @ `87a869f7fc4b`（基于 `steelbrain/metal2vulkan@0c9db497`） | `AdrenoMetal@bfb49d4e` 锁定的 runtime v2 版本 |

---

## 1. 阶段 1：内核接口核对与 `native_mali_kmod` 适配层

### 1.1 内核 `HakiosMali` 核对结论（无需改内核！）
对照 `refs/MaliMetal/docs/NATIVE_MALI_ABI.md`、`patches/mesa/0002..0024` 与本地 `drivers/gpu/mali/hakios.mali.c` / `hakios.mali.cpp`：
- **硬件参数**：`hakios_mali_parameter()`（`hakios.mali.c:1703`）已通过 `kPanfrostGetParam (0x44)` 完整导出 `gpu_id`（param 0/1）、`SHADER_PRESENT`/`TILER_PRESENT`（2/3）、`L2/CORE/TILER/MEM/MMU_FEATURES`（8..12）、`THREAD_FEATURES`（13，可解 `registers_per_core` 与 `max_tasks_per_core`）、`THREAD_MAX_THREADS/WORKGROUP/BARRIER`（14..16）、`TEXTURE_FEATURES_0..3`（18..21）、`THREAD_TLS_ALLOC`（39）、`AFBC_FEATURES`（40）。
- **BO 与内存**：`kPanfrostCreateBO (0x42)`、`kPanfrostGetBOOffset (0x45)`、`kDrmGemClose (0x09)`、`IOConnectMapMemory64/UnmapMemory64`。注意：<= 16 MiB BO 不置 `PANFROST_BO_NOEXEC`（保证 shader/blend shader 不跨 16 MB 线），> 16 MiB BO 置 `PANFROST_BO_NOEXEC`。
- **零拷贝 host memory 导入**：`kHakiosMaliUserMemory (0x7b)` 要求 16 KiB（`PAGE_SIZE`）对齐；在 `native_mali_kmod_hakios.c` 中对任意 4 KiB 对齐的 `host_ptr` 自动向下对齐到 16 KiB 边界、向上补齐 size 到 16 KiB，记录 `subpage_offset`，`map()` 时返回 `gpu_va + subpage_offset`、`bo_sync()` 时自动加回 `subpage_offset`。
- **EL1 D-cache 维护**：`kHakiosMaliSync (0x7a)` 直接在 EL1 物理映射调用 `FlushPoC_DcacheRegion`（clean + invalidate）。
- **JS0/JS1 提交与 fence**：新增极简补丁 `tools/panvk26/patches/0025-hakios-submit-fragment-flag.patch`，把 `panvk_queue_submit_batch_native` 的 `is_fragment` 透传到 `native_mali_kmod_submit_ex()`，对应设置 `drm_panfrost_submit.requirements = is_fragment ? PANFROST_JD_REQ_FS : 0`，并通过 `kHakiosMaliWait (0x7d)` 实现 fence 等待。

### 1.2 阶段 1 新增文件
- `tools/panvk26/native_mali_kmod.h`
- `tools/panvk26/native_mali_kmod_hakios.c`
- `tools/panvk26/patches/0025-hakios-submit-fragment-flag.patch`

---

## 2. 阶段 2：Mesa 26.3.1 PanVK 交叉编译（已完成）

- 构建脚本：`tools/mk-panvk26.sh`（独立构建目录 `/root/hakios-build/scion-kernel/xnu-deps/build/panvk26`）。
- 补丁集：`tools/panvk26/patches/0001..0025`（`Dracen-W/MaliMetal` 全部 18 个 Mesa 26.3.1 原生补丁 + HakiOS `0025-hakios-submit-fragment-flag.patch`），全部零冲突应用。
- 踩坑与解决：
  1. Mesa 26.3.1 PanVK 交叉编译需先用 host 编出 `mesa_clc`、`vtn_bindgen2`、`panfrost_compile`（WSL 安装 `llvm-21-dev`、`libclang-21-dev`、`libclc-21-dev`、`libclc-21`、`libllvmspirvlib-21-dev`、`spirv-tools`、`spirv-tools-dev`、`spirv-tools-headers`、`libdrm-dev`），再交叉编译时设 `-Dllvm=disabled -Dmesa-clc=system -Dprecomp-compiler=system`。
  2. `meson setup` 阶段绝不能把 `-Wl,-undefined,dynamic_lookup` 放进 `c_link_args`，否则所有 `has_function` 探测被误判为 YES（导致 `__builtin_aarch64_get_fpcr` 报错）；改为仅在 `ninja` 阶段通过 `CCC_OVERRIDE_OPTIONS='# +-Wl,-undefined,dynamic_lookup'` 传入。
  3. cctools `ld64 609` 产出传统 dyld info（无 chained fixups），未解析非 weak 符号为 0。
- 产物：
  - `libvulkan_panfrost.dylib`：14,710,120 字节，SHA-256 `a4f562fc1ab3912dc5068f46c208426b9fe72f854a922e4d0f3cb7e54762ac83`（3 个 `vk_icd*` 导出，0 个缺失非 weak 符号）
  - `vk_smoke`：66,760 字节，SHA-256 `94280f4b9e8942b486aa68e7eb5a2d41a0e7c1b0288b69e48298d38bf2a144c9`

---

## 3. 阶段 3：`AdrenoMetal@bfb49d4e` + `metal2vulkan` runtime v2 交叉编译（已完成）

- Rust 桥接库：`tools/mk-m2v-v2.sh` + `tools/m2v-v2/bridge/`（融合 `AdrenoMetal@bfb49d4e/bridge` + Scion `icd.rs`/`coherence.rs`/`incoherent.rs` + `UniXNU/metal2vulkan@87a869f7fc4b` + `scanout_convert.ll`/`ycbcr_convert.ll` 内嵌 AIR）。
  - 踩坑与解决：
    1. `xnu-deps/rust` 的旧 cargo 1.98.1 在 Ubuntu 26.04 glibc 2.43 下 segfault，改为直调 host `/root/.rustup/toolchains/*/bin/cargo`（1.100.1）配合 `RUSTC=<xnu-deps/rust 1.98.1 rustc>` 离线编译。
    2. `AdrenoMetal@bfb49d4e` 中 18 处 Turnip/Phase1 专属观测钩子（`phase1_*`、`set_turnip_*`、`worker_start`、`release_kept_memory`、`set_surface_seed*`）在公开版 `metal2vulkan@87a869f7` 中不存在，全部裁剪为干净的 no-op / `false`，核心 runtime v2、零拷贝 host-import、双平面 YCbCr、Pass Fusion 完整保留。
- ObjC++ 前端：`tools/mk-metalvk26.sh` + `userland/src/metalvk26/`（基于 `AdrenoMetal@bfb49d4e/NativeBridgeMetalFrontend.mm`）。
  - 改动：`HakiosMetalVKOpen.mm` 对 PanVK 自动设置 `MALIMETAL_NATIVE=1`；`NativeBridgeMetalFrontend.mm` 放行 iOS 16.5 `_MTLDevice` 类大小检查、新增 `native_bridge_metal_adopt()`、`installAnswers` 改为 `class_replaceMethod`；`tools/m2v/ios16-compat.h` 补齐 `MTLMathMode*`、`MTLMathFloatingPointFunctions*`、`MTLTextureUsageShaderAtomic`。
- 产物：
  - `libmetal2vulkan.dylib`：12,275,976 字节，SHA-256 `55036b31fe1fc9d1bb01ccd5da9202699ce144ee04e6cca625a02968596baa2e`
  - `HakiosMetalVK.dylib`：746,608 字节，SHA-256 `6c1e4b0231ff6f7f408ad3f50976a88680cc6a3053c8636fb06651c9f16625e1`
  - `HakiosMetal`：87,808 字节，SHA-256 `e58e20b48f78ac42f5a590202b0ecb118333deb2841f147eb572f04f8e0d2889`

---

## 4. 阶段 4：打包 `gl1078` 与实机验证

- 打包脚本：`scripts/pack-gl1078.sh`（基于 `bootable-gl1077` 的 `gl1077-base` 与 `gl1077` 内核，无内核改动）。
- ramdisk 变化（614 → 618 条目，其余 610 条目逐字节一致）：
  - 删除 `/lib/libhakiosair.dylib`
  - 替换 `/lib/HakiosMetal.bundle/HakiosMetal`、`/bin/vk_smoke`、`/lib/HakiosMetal.clients`（`*`）、`/extensions/HakiosMetal.clients`（`*`）
  - 新增 `/lib/HakiosMetal.bundle/HakiosMetalVK.dylib`、`/lib/libmetal2vulkan.dylib`、`/lib/libvulkan_panfrost.dylib`、`/lib/HakiosMetal.icd`、`/extensions/HakiosMetal.icd`
- cmdline（528 字节 / 527 字符，`cp=6` 仅 1 次，无 `gl=1`）：`gl=0 ... metal=4 camtl=1 metal_profile=1`
- 体积与校验：
  - `boot.img` payload：40,177,776 字节（**38.32 MiB** ≤ 64 MiB）
  - `gl1078-base`：`dist/boot-beyond1lte-batt-c8-gpu-gl1078-base.tar`，SHA-256 `41f27d1cd2b3ceae012cd70b0671964d35eb2511198f6bc76108918665573596`
  - 最终镜像：`dist/boot-beyond1lte-batt-c8-gpu-gl1078.tar`（40,192,000 字节），SHA-256 `0a0b9e95459c8efc4655afe6565f7e0e66144f9edccfdd31c73d5e95f2b8b015`
  - 内核（沿用 `gl1077`）：16,972,488 字节，SHA-256 `1dd1a3c30fdb38945c141062fc29cc5b3f5ebfb8f201bf978674807287a0b6d4`
  - 校验：`VERIFY gl1078 ALL PASS`
- **`gl1078` 实机结果（`logs/usb-console-bl0001078.txt`）**：
  - 进展显著：内核与 launchd 正常（38 checks, 0 failed）；`HakiosMetal` → `HakiosMetalVK.dylib` → `libmetal2vulkan.dylib` → `libvulkan_panfrost.dylib` → `native_mali_kmod_hakios` → `HakiosMali` 全链路加载 0 崩溃，并成功枚举出 S10 Mali-G76。
  - 卡白苹果根因（L2538–2541）：`runtime floor: BelowFloor { missing: [Version(4202859)] }`（`1.2.363`）。`metal2vulkan-runtime v2`（`floor.rs:891`）要求 Vulkan 1.3，而 `HakiosMetalVKOpen.mm` 沿用旧版 `MESA_VK_VERSION_OVERRIDE=1.2` 主动把 PanVK 26.3.1 降级为 1.2，导致 `backboardd` 拿不到设备。未打 tag，直接修复并入 `gl1079`。

---

## 5. `gl1079`：修正 `MESA_VK_VERSION_OVERRIDE=1.3`

- 改动：`userland/src/metalvk26/HakiosMetalVKOpen.mm` 将 `MESA_VK_VERSION_OVERRIDE` 由 `"1.2"` 改为 `"1.3"`；新增打包脚本 `scripts/pack-gl1079.sh`。
- 打包与校验：基于 `gl1078-base` 仅替换 `/lib/HakiosMetal.bundle/HakiosMetalVK.dylib`（746,608 字节，SHA-256 `7ee6271618dae0713ea4d5511499f990f389effcfb3d6c9e062b4b6346af6364`），其余 617 条目逐字节一致；cmdline 528 字节（`gl=0 ... metal=4 camtl=1 metal_profile=1`，`cp=6` 1 次）；内核沿用 `gl1077`（`1dd1a3c3...`）。
- 产物：
  - `gl1079-base`：`dist/boot-beyond1lte-batt-c8-gpu-gl1079-base.tar`，SHA-256 `83e5740a1e13211d62ccbf5e6fb5e15e77d47b748e5c78601d6e2724c3c76ab9`
  - 最终镜像：`dist/boot-beyond1lte-batt-c8-gpu-gl1079.tar`（40,192,000 字节），SHA-256 `9507c7f865f9adb5b56c4739b22493c8cec2904a1ac50703bb5ccf5262bad8b6`
  - 校验：`VERIFY gl1079 ALL PASS`，未打 tag。
- **`gl1079` 实机结果（`logs/usb-console-bl0001079.txt`）**：
  - `MESA_VK_VERSION_OVERRIDE=1.3` 已生效并进入特性检查，暴露 `UniXNU/metal2vulkan@87a869f7`（runtime v2）的硬门槛（L2299）：`missing: [Extension("VK_EXT_robustness2"), Extension("VK_EXT_calibrated_timestamps"), Feature { structure: "VkPhysicalDeviceVulkan12Features", member: "descriptorBindingPartiallyBound" }, Feature { structure: "VkPhysicalDeviceVulkan12Features", member: "descriptorBindingUpdateUnusedWhilePending" }, ...]`。
  - Mesa `26.3.1` PanVK 在 Bifrost v7（Mali-G76/G52）上不提供上述 Vulkan 1.3 bindless descriptor indexing 与扩展特性，这正是 `Dracen-W/MaliMetal` 锁定 `steelbrain/metal2vulkan@46e7cc96`（Vulkan 1.2）的原因。

---

## 6. `gl1080`：对齐 `Dracen-W/MaliMetal` 实机验证组合（`metal2vulkan@46e7cc96` + `MaliMetal` 前端）

- 底层保持不变：已验证成功加载并枚举 S10 Mali-G76 的 **Mesa `26.3.1` PanVK (`libvulkan_panfrost.dylib`)** 与 `gl1077` 内核（`1dd1a3c3...`）。
- 桥接库（`tools/mk-m2v-mm.sh` + `tools/m2v-mm/`）：
  - `steelbrain/metal2vulkan@46e7cc96a284` + `0063-main-optimizations-on-development-46e7cc96.patch` + `0001-ios-disable-host-shadow-splice.patch`（强制 GPU shadow writeback，防止 App 切换器 `SIGSEGV`）+ `copied.rs` iOS `read_pages()` fallback。
  - `AdrenoMetal@cc0a4e8e` bridge + Scion `icd.rs`/`coherence.rs`/`incoherent.rs`。
  - 产物：`libmetal2vulkan.dylib`（24,983,328 字节，SHA-256 `4bb5a9e06019a64e64d569d6986089e6a6f02be9e6c4e5d0ac10384f44d9d7bb`）。
- 前端（`userland/src/metalvk26/` + `tools/mk-metalvk26.sh`）：
  - 替换为 `Dracen-W/MaliMetal` 已验证 iOS 16 0-Respring 的 `NativeBridgeMetalFrontend.mm`（含 `IOSurface` pin、`purgeHold` 修复、`-DCONFIG_XNU_DW_MALIMETAL_MTLDEVICE_SIZE=0`），接入 `native_bridge_metal_adopt()`；`HakiosMetalVKOpen.mm` 保持 `MALIMETAL_NATIVE=1` 并把 `MESA_VK_VERSION_OVERRIDE` 设回 `"1.2"`。
  - 产物：`HakiosMetalVK.dylib`（706,104 字节，SHA-256 `7a5196f906e8359922624cb7c1c9a4d95f94de87b2754d3eba0abd2bb14d3bc5`）、`HakiosMetal`（87,808 字节，SHA-256 `e58e20b48f78ac42f5a590202b0ecb118333deb2841f147eb572f04f8e0d2889`）。
- 打包与校验（`scripts/pack-gl1080.sh`）：
  - payload：44,556,400 字节（**42.49 MiB** ≤ 64 MiB）；618 条目，其余 616 条目逐字节一致；cmdline 528 字节（`gl=0 ... metal=4 camtl=1 metal_profile=1`，`cp=6` 1 次）。
  - `gl1080-base`：`dist/boot-beyond1lte-batt-c8-gpu-gl1080-base.tar`，SHA-256 `e77d6f304e6dda4667bc324a165cb00c507819c833391157d5e728babb12092b`
  - 最终镜像：`dist/boot-beyond1lte-batt-c8-gpu-gl1080.tar`（44,564,480 字节），SHA-256 `3abf0cf04cb41aab83711e9c9181945650484c69f49c2751f96649009082c640`
  - 校验：`VERIFY gl1080 ALL PASS`
- **`gl1080` 实机结果（`logs/usb-console-bl0001080.txt`）**：
  - **已成功开机进入桌面，已打双仓可开机基线标签 `bootable-gl1080`**（主仓 `04048ac` / XNU `23c48f9`）。
  - 全系统 **0 次 SIGSEGV / SIGABRT / Respring / GPU fault**；`backboardd`、`chronod`、`CollectionsPoster`、`MapKit.SnapshotService` 均正常使用 `Mali-G76 MC12, on /redwood/lib/libvulkan_panfrost.dylib`。
  - **现象**：动画期间屏幕闪烁严重。
  - **根因**：
    1. `native_mali_kmod_hakios.c` 走 `kHakiosMaliUserMemory (0x7b)` 未通过 `kHakiosMaliSurfaceSeq (0x7c)` 标记 `surface->maliSeq`，内核 `HakiosMaliDrawn()` 见 `maliSeq == 0` 直接返回 `true`，导致显示驱动在 GPU 尚未画完时就把半截帧拷贝上屏；
    2. `NativeBridgeMetalFrontend.mm` 的 `flushSurfaces()` 调的是 iOS 上为空操作的 `sys_dcache_flush()`（仅 `dsb ish; ret`），且 `HakiosMaliDrawn()` 早返回跳过了 `flushSurface()`，非一致性 Mali 写入后缺少真实的 EL1 D-cache clean/invalidate。

---

## 7. `gl1081`：前端接通 `HakiosMali` EL1 缓存刷新与显示围栏（内核 0 改动）

- 改动：
  - `userland/src/metalvk26/NativeBridgeMetalFrontend.mm`：新增 `HakiosMaliSurfaceBridge`（进程内复用 `HakiosMali` IOUserClient + 64 槽 LRU `kHakiosMaliSurface (0x7e)` 缓存，淘汰自动 `kDrmGemClose`）：
    - `flushSurfaces()` 改调 `kHakiosMaliSync (0x7a)` 执行真实 EL1 `FlushPoC_DcacheRegion`（替换空的 `sys_dcache_flush`）；
    - `NBCommandBuffer` 增加按 `surfaceID` 引用计数的显示围栏：`commit` 时（入队前）调用 `kHakiosMaliSurfaceSeq(sid, ~0ull)` 置 `MALI_SEQ_PENDING` 阻塞显示抢跑；`finish` 时先 `flushSurfaces()` 做 GPU→CPU D-cache invalidate，再将计数归零的 `sid` 置回 `0` 唤醒 `HakiosMaliDrawn()`；`dealloc` 兜底释放避免永久卡死。
  - 新增打包脚本 `scripts/pack-gl1081.sh`。
- 产物与校验：
  - `HakiosMetalVK.dylib`：706,608 字节，SHA-256 `654545c850d0c4e43c205ce846b621aef99b657fed5b68ff0bd97f030c56aa87`
  - `gl1081-base`：`dist/boot-beyond1lte-batt-c8-gpu-gl1081-base.tar`，SHA-256 `a9a8748db1553e2c237c14997226d6a7053d19183a7775941d42072e24860412`
  - 最终镜像：`dist/boot-beyond1lte-batt-c8-gpu-gl1081.tar`（44,574,720 字节，payload 42.50 MiB ≤ 64 MiB），SHA-256 `21b651a759433614a4be355860a1807d7ceffdde786991a5a3e1e7f61130603f`
  - 内核沿用 `gl1077`（SHA-256 `1dd1a3c30fdb38945c141062fc29cc5b3f5ebfb8f201bf978674807287a0b6d4`）；cmdline 528 字节（`cp=6` 1 次）；618 条目校验全过（`ALL GL1081 CHECKS PASSED`）。
- **`gl1081` 实机结果（`logs/usb-console-bl0001081.txt`）**：
  - **已成功开机进入桌面且动画闪屏彻底消失**，已打双仓基线标签 **`bootable-gl1081`**（主仓 `cf1dd3c` / XNU `a69f504`）。
  - 实测帧率偏低：桌面滑动 22–38 fps，打开设置/抖音后 9–18 fps；`backboardd` 渲染线程吃满 88%–91% CPU，8 核满载。
  - 瓶颈：未开 `fb_zc=1`（每帧 11 MB CPU 拷贝 + ≥22 MB EL1 D-cache flush）且编码线程未绑大核。

---

## 8. `gl1082`（已回退）与 `gl1083`：路线 A 提速验证（`fb_zc=1` + 仅编码线程绑大核）

- **`gl1082` 实机失败与回退（`logs/usb-console-bl0001082.txt`）**：
  - `fb_zc=1` 正常生效（L169），但将 `backboardd` 渲染线程用 `kern.hakios.bind_cpu` 绑定到 `cpu 7` 后，与 `fb_rt=1` 将同一线程设为 XNU real-time 冲突，触发 `sched_prim.c:4647 Assertion failed: thread->bound_processor == PROCESSOR_NULL` panic（L2971–2974）。
  - 按回退规则双仓 `git reset --hard bootable-gl1081`，未打 tag。
- **`gl1083` 修复与改动**：
  - `userland/src/metalvk26/NativeBridgeMetalFrontend.mm`：**仅**在非 real-time 的 `backboardd` 异步编码线程（`native-metal-encode`）入口绑定 M4 大核 `cpu 6`，不再绑定渲染线程（留给 `fb_rt=1` real-time 调度）。
  - cmdline 将 `metal_profile=1` 替换为 `fb_zc=1`（520 字节 ≤ 528 字节，`cp=6` 仅 1 次），启用 Exynos DPU 零拷贝 write-combined scanout 池。
  - 新增打包脚本 `scripts/pack-gl1083.sh`。
- 产物与校验：
  - `HakiosMetalVK.dylib`：706,608 字节，SHA-256 `70229ae72d93f2fd6132244f7f08a1bbc1d0604288d2f6efac2547a86fc7a3e9`
  - `gl1083-base`：`dist/boot-beyond1lte-batt-c8-gpu-gl1083-base.tar`，SHA-256 `68f65027551a70211a4f13f3b91eb5dc4035f0c8fa073e6f7cb19321a19ecbf1`
  - 最终镜像：`dist/boot-beyond1lte-batt-c8-gpu-gl1083.tar`（44,574,720 字节，payload 42.50 MiB ≤ 64 MiB），SHA-256 `a6d742d1050748c2afb1507b4f290ccebaa5a965ccd92a6a56612f4ccf273efe`
  - 内核沿用 `gl1077`（SHA-256 `1dd1a3c30fdb38945c141062fc29cc5b3f5ebfb8f201bf978674807287a0b6d4`）；618 条目校验全过（`ALL GL1083 CHECKS PASSED`）。
- **`gl1083` 实机结果（`logs/usb-console-bl0001083.txt`）**：
  - **已开机并打上双仓路线 A 基线标签 `bootable-gl1083`**（主仓 `61836f6` / XNU `0015ae9`）。
  - `fb_zc=1` 生效（L3436：`surface 3 at 0xdec00000`），桌面峰值达 55 fps，`backboardd` CPU 降至 39%–70%；但日常滑动仍 21–36 fps、抖音冷启 8–10 秒、稳态播放 10 fps。路线 A 两层转换开销已触及上限，决定转入路线 B。

---

## 9. 路线 B（`gl1084`）：移植 `open-mapple/mapple_gpu_mali` 原生 Metal（零 Vulkan / 零 `metal2vulkan` / 零 `libLLVM`）

> 署名声明（GPL-3.0-or-later 第 7(b) 条）：本路线移植自修改版 `open-mapple/mapple_gpu_mali`（上游源自 **viva-gpu by Nicola Leone Ciardi - https://github.com/Nik300/viva-gpu**）。

- **架构**：`Metal 前端 (driver/metal/*.m) → AIR-to-NIR (vmg_air.c) → Mesa 26.2.6 Gallium Panfrost (Bifrost v7 Mali-G76) → libdrm-xnu → vgpu_hakios.c → HakiosMali (XNU)`。
- **核心新增文件**：
  - `tools/mapple-mali/mk-mesa262.sh`：拉取 `mesa-26.2.6` 并应用 `mapple_gpu_mali` 全部 14 个 XNU/Panfrost 补丁，编译 host 工具（`mesa_clc`/`vtn_bindgen2`/`panfrost_compile`）并交叉编译 iOS 16.5 arm64 无 LLVM 的 Gallium Panfrost 静态库（976/976 一次通过）。
  - `tools/mapple-mali/vgpu_hakios.c`：实现 `struct vgpu_backend`，零内核改动直接对接现有 `HakiosMali` IOUserClient（`kPanfrost*`、`kHakiosMaliSurface (0x7e)`、`kHakiosMaliUserMemory (0x7b)`、`kHakiosMaliSync (0x7a)` + 用户态 syncobj 映射 `kHakiosMaliWait (0x7d)`）。
  - `tools/mapple-mali/HakiosMetalMapple.m`：将 `VMDevice` 暴露为 `HakiosMetalDevice` 并关闭 IOSurface/framebuffer 压缩。
  - `tools/mapple-mali/mk-mapple-metal.sh` + `scripts/pack-gl1084.sh`：产出单文件自包含原生 `HakiosMetal` bundle（14 MB，仅依赖 iOS 系统框架，彻底移除 `PanVK`/`metal2vulkan` 运行时加载）。
- **产物与校验**：
  - `HakiosMetal`：14 MB，SHA-256 `0235d25032775b87feaa26dc1f5153934de087cbb9f4d6d21c517b440941d69c`
  - `gl1084-base`：`dist/boot-beyond1lte-batt-c8-gpu-gl1084-base.tar`，SHA-256 `449e5ca6ce0ce12e30b21e7a0eff937956885af8729ccb887eb52225c837eedf`（新 root.apfs 瘦身至 14.77 MB）
  - 最终镜像：`dist/boot-beyond1lte-batt-c8-gpu-gl1084.tar`（44,574,720 字节，payload 42.50 MiB ≤ 64 MiB），SHA-256 `97899e8439912bcf9b1543380a2b1efebb49a4401525c926d212ee6c693e77d3`
  - 内核沿用 `gl1077`（SHA-256 `1dd1a3c30fdb38945c141062fc29cc5b3f5ebfb8f201bf978674807287a0b6d4`）；cmdline 520 字节（`gl=0 metal=4 camtl=1 fb_zc=1`，`cp=6` 1 次）；618 条目校验全过（`ALL GL1084 CHECKS PASSED`）。
- **`gl1084` / `gl1085` 实机排查（`logs/usb-console-bl0001084.txt`、`logs/usb-console-bl0001085.txt`）**：
  - `backboardd` 仅耗时 **99 ms** 即完成 `Mali-G76 MC12 (Panfrost)` 设备初始化（较路线 A 的 1954 ms 提速近 20 倍），但在首帧绘制白苹果图标时 `SIGSEGV`（`addr=0xd6d8`）。
  - `gl1085` 临时崩溃回溯反解定位至 `_panfrost_batch_read_rsrc + 0xa0`（`batch->ctx == NULL`）← `_panfrost_get_index_buffer_bounded` ← `_panfrost_draw_vbo`：Bifrost v7 在 `panfrost_multi_draw_direct()` 拿到 `batch` 后再调 `u_vbuf_get_minmax_index()` 映射索引缓冲，触发 `panfrost_flush_writer()` 将当前 `batch` 提前清理（`batch->ctx = NULL`），随后继续使用已悬空的 `batch` 导致空指针解引用。

---

## 10. `gl1086`：修复 Mesa `26.2.6` Panfrost Bifrost v7 索引边界提前 flush 悬空 `batch` 崩溃

- 改动：
  - 新增补丁 `tools/mapple-mali/0015-panfrost-bifrost-minmax-before-batch.patch`（接入 `mk-mesa262.sh`）：在 `panfrost_multi_draw_direct()` 调用 `prepare_draw()` 拿到 `batch` **之前**预先计算并缓存 `u_vbuf_get_minmax_index()`（单 draw 直接置 `tmp_info.index_bounds_valid = true`），避免持有 `batch` 期间触发 `panfrost_flush_writer()`。
  - 新增打包脚本 `scripts/pack-gl1086.sh`（暂保留 `gl1085` 临时崩溃回溯打印，待实机确认进桌面稳定固化前统一删除）。
- 产物与校验：
  - `HakiosMetal`：14 MB，SHA-256 `4f12fe2ae6becd834b3fd3c9f687469c159ceeec98afa55a35ebe9feb9f9d3f6`
  - `gl1086-base`：`dist/boot-beyond1lte-batt-c8-gpu-gl1086-base.tar`，SHA-256 `e6c027e0963488a79d8906d210e270d092bbd57acc5e51ebe131214586719087`
  - 最终镜像：`dist/boot-beyond1lte-batt-c8-gpu-gl1086.tar`（44,574,720 字节），SHA-256 `5ad2e34223121e3076068d2120e0f68fbce7a95bffa095b54dfddb8f311f8d6a`
  - 内核沿用 `gl1077`（SHA-256 `1dd1a3c30fdb38945c141062fc29cc5b3f5ebfb8f201bf978674807287a0b6d4`）；618 条目校验全过（`ALL GL1086 CHECKS PASSED`）。
- **实机验证（`logs/usb-console-bl0001086.txt` 第 9563–21401 行，已打双仓 `bootable-gl1086` 标签：`4d2b9f5` / `27be4b5`）**：
  - 首次成功进入桌面，全程 **0 次崩溃、0 次 GPU/MMU fault**，滑动帧率 22–44 fps（峰值 52 fps）。
  - 问题：桌面渲染大面积元素缺失（“缺斤少两”）。源码定位为两个根因：
    1. `vmg_screen.c:629` 将页对齐 `newBufferWithBytesNoCopy:` 导入为 `userptr` BO 并假设内核维护缓存一致性，而 `HakiosMali::submit()` / `waitBO()` 明确跳过 `b->user`（`hakios.mali.cpp:743,876,1061`），导致 `vgpu_hakios.c` 提交前未调 `kHakiosMaliSync` 刷 CPU D-cache，非一致性 Mali-G76 从 DRAM 读到旧/零数据；
    2. `VGPU_SEL_SURFACE_DAMAGE` 返回 `-ENOTSUP`，导致跨进程写入 IOSurface 时未调 `kHakiosMaliWritten` 更新 seed，`vmg_exec.c:657` 误判内容未变而跳过拷贝。

---

## 11. `gl1087`：修复 `vgpu_hakios.c` 的 `userptr` D-cache 双向同步与 `SURFACE_DAMAGE` → `HK_MALI_WRITTEN`

- 改动：
  - 修改 `tools/mapple-mali/vgpu_hakios.c`：
    - `hk_bo_info` 记录 `is_userptr`、`size`、`surface_id`、`last_seq`；
    - `VGPU_SEL_SUBMIT` 在调用 `HK_PANFROST_SUBMIT` 前对 `bo_handles` 中所有 `is_userptr` BO 调用 `HK_MALI_SYNC`（clean + invalidate 到 DRAM），并在 `VGPU_SEL_WAIT_BO` / `VGPU_SEL_SYNCOBJ_WAIT` 完成后对对应 `is_userptr` BO 再次 `HK_MALI_SYNC` invalidate CPU cache；
    - 实现 `VGPU_SEL_SURFACE_DAMAGE`：按 `surface_id` 查表调用 `HK_MALI_WRITTEN (0x79)` 触发 `MiniIOSurfaceWritten()` 更新 seed。
  - 新增打包脚本 `scripts/pack-gl1087.sh`。
- 产物与校验：
  - `HakiosMetal`：14 MB，SHA-256 `a3375689ca73eb5f86506b9145acc983938608e630580248127bab9e491d9d12`
  - `gl1087-base`：`dist/boot-beyond1lte-batt-c8-gpu-gl1087-base.tar`，SHA-256 `c076a898cb5d9b74946225074572a7e1ee7204b06fcc9e729bf84b39a9fd5e7e`
  - 最终镜像：`dist/boot-beyond1lte-batt-c8-gpu-gl1087.tar`（44,574,720 字节，payload 42.50 MiB ≤ 64 MiB），SHA-256 `a397ddd5ab839f43cf975164df4a89047946b87c138d0c91ef2c5e18fee11d23`
  - 内核沿用 `gl1077`（SHA-256 `1dd1a3c30fdb38945c141062fc29cc5b3f5ebfb8f201bf978674807287a0b6d4`）；cmdline 520 字节（`cp=6` 1 次）；618 条目校验全过（`ALL GL1087 CHECKS PASSED`）。
- **实机验证（`logs/usb-console-bl0001087.txt`，已打双仓 `bootable-gl1087` 标签：`00592f7` / `2d07142`）**：
  - 0 崩溃、0 GPU/MMU fault，但画面“缺斤少两”基本无改善。
  - 进一步比对 Valhall v9 (`PAN_ARCH >= 9`) 与 Bifrost v7 (`PAN_ARCH == 7`) 差异后定位到真正主因：
    - `vmg_buffer_create()` 将所有 `MTLBuffer`（含 CoreAnimation/RenderBox 动态索引环缓冲）映射为 `PIPE_RESOURCE_FLAG_MAP_PERSISTENT | PIPE_RESOURCE_FLAG_MAP_COHERENT`，CPU 直接写指针，从不触发 `pan_minmax_cache_invalidate()`；
    - Valhall v9 不走 `panfrost_get_index_buffer_bounded()` 与 `pan_minmax_cache`，而 Bifrost v7 每次索引绘制都会命中 `rsrc->index_cache` 的过期 `(min_index, max_index)`，导致后续复用同一缓冲偏移的绘制按旧范围截断顶点着色器调度。

---

## 12. `gl1088`：Bifrost v7 禁用持久映射 `MTLBuffer` 的 `pan_minmax_cache` 过期缓存

- 改动：
  - 新增 Mesa 补丁 `tools/mapple-mali/0016-panfrost-persistent-index-no-minmax-cache.patch`（`mk-mesa262.sh` 改为自动按序应用所有本地补丁）：
    - 在 `pan_cmdstream.c` 的 `panfrost_multi_draw_direct()` 中，对 `PIPE_RESOURCE_FLAG_MAP_PERSISTENT` 索引缓冲彻底跳过 `rsrc->index_cache`，直接从 `rsrc->bo->ptr.cpu` 实时扫描 `[start, start + count)` 的 `uint8_t`/`uint16_t`/`uint32_t`（跳过 `primitive_restart` 的 `restart_index`）计算精确 `(min_index, max_index)` 并置 `index_bounds_valid = true`（未映射时回退 `u_vbuf_get_minmax_index()`）；
    - 在 `pan_helpers.c` 的 `panfrost_get_index_buffer_bounded()` 中同样对 `PIPE_RESOURCE_FLAG_MAP_PERSISTENT` 禁用 `pan_minmax_cache` 作为双保险。
  - 新增打包脚本 `scripts/pack-gl1088.sh`。
- 产物与校验：
  - `HakiosMetal`：14 MB，SHA-256 `fe44a608a0ba83edfc1db17f2a3cae64a53d34b4c0f9183fbfda6659b265bd7c`
  - `gl1088-base`：`dist/boot-beyond1lte-batt-c8-gpu-gl1088-base.tar`，SHA-256 `4691d3f086bfb306584b0d4dc9510d41213ba27dcff3222d55a4f9d1c33bcc9f`
  - 最终镜像：`dist/boot-beyond1lte-batt-c8-gpu-gl1088.tar`（44,574,720 字节，payload 42.50 MiB ≤ 64 MiB），SHA-256 `49a331b67dbf5d7c7bd6db2cef05ed5f577faec683f3a6d278dc1668040b85af`
  - 内核沿用 `gl1077`（SHA-256 `1dd1a3c30fdb38945c141062fc29cc5b3f5ebfb8f201bf978674807287a0b6d4`）；cmdline 520 字节（`cp=6` 1 次）；618 条目校验全过（`ALL GL1088 CHECKS PASSED`）。
- **实机验证（`logs/usb-console-bl0001088.txt`，未打 tag）**：
  - 帧率大幅飙升至 **43–60 FPS**（`t=34s 60fps`、`t=31s 53fps`、`t=36s/55s/74s 52fps`），`backboardd` CPU 仅 23%–43%，用户体感明显非常流畅（证明路线 B 性能天花板与 CPU 快速索引扫描方向正确）；
  - 但出现屏幕拖影、乱闪：一是 `0016` 直接读 `rsrc->bo->ptr.cpu` 未检查 `ctx->writers`（未同步 GPU 刚写过的索引缓冲）；二是 `pan_jm.c` 未向 `HakiosMali::submit()` 传递 `kMaliSubmitWritten`/`kMaliSubmitSampled`；三是 Bifrost v7 仍启用了 AFBC。

---

## 13. `gl1089`：保留 60 FPS 流畅度 + `ctx->writers` 同步 + `PAN_MESA_DEBUG=noafbc` + `kMaliSubmitWritten/Sampled`

- 改动：
  - 新增 Mesa 补丁 `tools/mapple-mali/0017-panfrost-hakios-submit-flags-and-writer-sync.patch`：
    - `pan_cmdstream.c`：`panfrost_multi_draw_direct()` 仅在 `!_mesa_hash_table_search(ctx->writers, rsrc)` 时走 CPU 快速索引扫描，否则回退 `u_vbuf_get_minmax_index()` 安全同步；
    - `pan_jm.c`：提交 `bo_handles` 时对 `PAN_BO_ACCESS_WRITE` 置 `kMaliSubmitWritten (1u << 31)`、对只读 `PAN_BO_SHARED` 置 `kMaliSubmitSampled (1u << 30)`，并在 `xnu_seq` 循环中掩码还原 `handle & ~0xc0000000u`。
  - 修改 `tools/mapple-mali/HakiosMetalMapple.m`：默认设置 `setenv("PAN_MESA_DEBUG", "noafbc", 0)` 关闭 Bifrost v7 AFBC 路径。
  - 修改 `tools/mapple-mali/vgpu_hakios.c`：`VGPU_SEL_SUBMIT` 查 `is_userptr` 时剥离高位标志 `hs[i] & ~0xc0000000u` 并将标志透传给 `HakiosMali::submit()`。
  - 更新 `tools/mapple-mali/mk-mesa262.sh`（本地补丁标记文件）并新增 `scripts/pack-gl1089.sh`。
- 产物与校验：
  - `HakiosMetal`：14 MB，SHA-256 `2e1585f9204e60b1a50aad970e092e8e6686eeb228d60937f0ceb62bda7f52d3`
  - `gl1089-base`：`dist/boot-beyond1lte-batt-c8-gpu-gl1089-base.tar`，SHA-256 `a50936817bc766f60fcd656bafccf3b3eb4df9ff2c6c036a5b9012d34c800a5a`
  - 最终镜像：`dist/boot-beyond1lte-batt-c8-gpu-gl1089.tar`（44,574,720 字节，payload 42.50 MiB ≤ 64 MiB），SHA-256 `91683cf987cadaed111965b33f08e806bdc25a2fa79c035a1c759e4c729fe82f`
  - 内核沿用 `gl1077`（SHA-256 `1dd1a3c30fdb38945c141062fc29cc5b3f5ebfb8f201bf978674807287a0b6d4`）；cmdline 520 字节（`cp=6` 1 次）；618 条目校验全过（`ALL GL1089 CHECKS PASSED`）。
- **实机验证（`logs/usb-console-bl0001089.txt` + 4 张实拍图，已打双仓 `bootable-gl1089` 标签：`089fd37` / `5039c6d`）**：
  - 消除拖影与乱闪，0 崩溃、0 GPU fault，但帧率回落至 20–43 fps（因 `panfrost_upload_ssbo_sysval()` 对所有只读 SSBO 均调 `panfrost_batch_write_rsrc()` 标进 `ctx->writers`，导致 `ctx->writers` 几乎总命中而回退慢速路径 + `noafbc` 带宽开销）；
  - 证实 AFBC 不是“缺斤少两”元凶；
  - 4 张实拍图清晰揭示统一规律：壁纸、彩色图标、白字、日历小组件与圆角卡片**外圈 8–10 px 白色抗锯齿边缘**全部正常，但所有圆角卡片**内部纯色实心填充**、无圆角白底行、毛玻璃背景与大部分 App 浅色窗口背景全部变成纯黑（黑字配黑底看不见）。

---

## 14. `gl1090`：隔离 `VMG_NO_PUSH` / `NO_DRAW_BOUNDS` / `NO_CLEAR_DRAW` + 补丁 `0018` 只读 SSBO 跟踪 + 恢复 AFBC

- 改动：
  - 新增 Mesa 补丁 `tools/mapple-mali/0018-panfrost-ssbo-readonly-tracking.patch`：在 `panfrost_set_shader_buffers()` 中保存 `writable_bitmask` 到 `ctx->ssbo_writable[shader]`，`panfrost_upload_ssbo_sysval()` 仅对真正可写 SSBO 调 `panfrost_batch_write_rsrc()`，只读 SSBO 改调 `panfrost_batch_read_rsrc()`，消除误进 `ctx->writers` 导致的频繁 flush。
  - 修改 `tools/mapple-mali/HakiosMetalMapple.m`：去掉 `PAN_MESA_DEBUG=noafbc` 恢复 AFBC；默认设置 `VMG_NO_PUSH=1`、`VMG_NO_DRAW_BOUNDS=1`、`VMG_NO_CLEAR_DRAW=1` 隔离三项面向 Valhall 的优化。
  - 新增打包脚本 `scripts/pack-gl1090.sh`。
- 产物与校验：
  - `HakiosMetal`：14 MB，SHA-256 `5d8be89b73a35fede898bb494bd698242614f5b366a6b2813fb61e558a986c28`
  - `gl1090-base`：`dist/boot-beyond1lte-batt-c8-gpu-gl1090-base.tar`，SHA-256 `8938ca4ab3f43fa7a78a8602ce33893b4ae3d918fa83db91a245ac7be5c6d66f`
  - 最终镜像：`dist/boot-beyond1lte-batt-c8-gpu-gl1090.tar`（44,574,720 字节，payload 42.50 MiB ≤ 64 MiB），SHA-256 `bac29d28a7f506a2eb9b7d57e65622b4769ff48deaeb7e7fed899dddcba7ce36`
  - 内核沿用 `gl1077`（SHA-256 `1dd1a3c30fdb38945c141062fc29cc5b3f5ebfb8f201bf978674807287a0b6d4`）；cmdline 520 字节（`cp=6` 1 次）；618 条目校验全过（`ALL GL1090 CHECKS PASSED`）。
- **实机验证（未打 tag，止损封存路线 B）**：
  - 表现与 `gl1088` 类似：流畅度再次大幅飙升，但仍大面积拖影/黑底。证实问题位于 `mapple_gpu_mali` 在 Valhall v9 (`PAN_ARCH=9`) 与 Bifrost v7 (`PAN_ARCH=7`) 的深层渲染路径差异，继续逐项修渲染 bug 投入产出比过低。
  - **决策**：止损封存路线 A（`bootable-gl1083`）与路线 B（`bootable-gl1089`），切回仓库本地成熟的 **AIR + 原生 Metal**（`bootable-gl1077`）作为基底，将路线 B 验证出的高帧率优化经验直接移植过来。

---

## 15. 路线 A / 路线 B 实战总结与可复用 60 FPS 优化笔记

本次调研虽然未直接采用路线 A/B 成品，但在实机（Galaxy S10 / Exynos 9820 / Mali-G76 MP12 / Bifrost v7 / iOS 16.5）上沉淀出 **5 条直接可复用到本地 AIR + 原生 Metal（Mesa Gallium Panfrost）的高价值经验**：

1. **Bifrost v7 (`PAN_ARCH <= 7`) 索引缓冲 `u_vbuf_get_minmax_index()` 隐式 flush 是最大帧率杀手（22 fps → 60 fps）**：
   - Valhall v9 (`PAN_ARCH >= 9`) 硬件支持 IDVS，完全不走 `panfrost_get_index_buffer_bounded()`；
   - Bifrost v7 每次索引绘制都会调 `u_vbuf_get_minmax_index()` → `pipe->buffer_map()` → `panfrost_flush_writer()`，把正在组装的 render pass 强行切碎成大量小 batch，直接把桌面帧率压死在 20–36 fps；
   - **解法**：对持久映射（CPU 写入、未被 GPU 写入）的索引缓冲，在 `prepare_draw()` 之前直接从 `bo->ptr.cpu` 扫描 `(min_index, max_index)`（跳过 `primitive_restart` 索引）并置 `index_bounds_valid = true`，零 `buffer_map` / 零 flush，帧率实测直接从 22–43 fps 飙升至 **43–60 FPS**，且 `backboardd` CPU 降至 23%–43%。
2. **Bifrost v7 `panfrost_upload_ssbo_sysval()` 误把所有只读 SSBO 标进 `ctx->writers`**：
   - Mesa 原生 `panfrost_set_shader_buffers()` 忽略了 `writable_bitmask`，`panfrost_upload_ssbo_sysval()` 对所有 SSBO 无脑调 `panfrost_batch_write_rsrc()`；
   - 当 CoreAnimation 的大 ring buffer 同时作为顶点 SSBO 和索引缓冲时，只读顶点缓冲被误标进 `ctx->writers`，导致后续读索引时疯狂触发 `panfrost_flush_writer()`；
   - **解法**（见 `0018-panfrost-ssbo-readonly-tracking.patch`）：保存 `ctx->ssbo_writable[shader]`，只读 SSBO 调 `panfrost_batch_read_rsrc()`，仅真正可写 SSBO 调 `panfrost_batch_write_rsrc()`。
3. **Bifrost v7 持久映射索引缓冲不可用 `pan_minmax_cache`**：
   - CPU 直接通过持久映射指针改写动态环缓冲内容时，不会走 `pipe->buffer_map`/`buffer_subdata`，`pan_minmax_cache_invalidate()` 永远不会触发，必须对 `PIPE_RESOURCE_FLAG_MAP_PERSISTENT` 禁用 `pan_minmax_cache`（否则命中旧范围导致顶点截断）。
4. **`HakiosMali` 零内核改动下的三项关键同步语义**：
   - `kMaliSubmitWritten (1u << 31)` 与 `kMaliSubmitSampled (1u << 30)` 必须准确标记在 `bo_handles` 高位，否则要么跨进程 IOSurface seed 不更新、要么只读采样误更新 `maliSeq` 拖慢显示；
   - `userptr`（`kHakiosMaliUserMemory`）在非一致性 Mali-G76 上被 `HakiosMali::submit()`/`waitBO()` 跳过，必须由用户态在提交前/等待后调 `kHakiosMaliSync` 维护 CPU D-cache；
   - `fb_rt=1` 将渲染线程设为 XNU real-time，与 `kern.hakios.bind_cpu` 互斥（`sched_prim.c:4647`），只能绑非 real-time 的后台编码线程。
5. **驱动轻量化与冷启收益**：
   - 去掉 Vulkan/SPIR-V/LLVM 运行时转译层，直接 `AIR → NIR → Gallium Panfrost` 可将 `backboardd` GPU 初始化从 ~1950 ms 压缩至 ~100 ms，驱动体积从 40 MB 压缩至 ~14 MB。








## 16. gl1091：切回本地 AIR + 原生 Metal 基底的首版优化

- 基底：ootable-gl1077（ir_metal.c + hakiosmetal_air.m + Mesa 25.0.7 libhakiosair.dylib），路线 A/B 封存。
- 改动 1：	ools/mesa/panfrost-ssbo-readonly.patch——panfrost_set_shader_buffers() 保存 writable_bitmask，panfrost_upload_ssbo_sysval() 只对真正可写 SSBO 调 panfrost_batch_write_rsrc()，只读改 panfrost_batch_read_rsrc()，避免只读缓冲进入 ctx->writers 触发 panfrost_flush_writer()。
- 改动 2：cmdline 把 metal_profile=1 换为 b_zc=1（零拷贝扫描输出池），520 B，cp=6 仅 1 次。
- 打包脚本：scripts/pack-gl1091.sh。
- libhakiosair.dylib 11,001,848 B，SHA-256 cf63b8a3d5032da5297e762eddd9fe91ee4ef5704c5a4fd9536b97ed7a718061。
- base：oot-beyond1lte-batt-c8-gpu-gl1091-base.tar，SHA-256 541020d07645e34eb4acb97f77d1b539b97ab71fd171fccd7a1e2f0761dd6f27（614 条目仅替换 libhakiosair）。
- 镜像：oot-beyond1lte-batt-c8-gpu-gl1091.tar，SHA-256 97ec005befb9e26d57d4b5538b7baa92f1dd94224d63a07f3daf35479bf83ace；内核沿用 gl1077，SHA-256 1dd1a3c30fdb38945c141062fc29cc5b3f5ebfb8f201bf978674807287a0b6d4。
- 状态：待实机验证（渲染完整性、流畅度、fb_zc 是否正常）；确认可开机前不打 tag。
