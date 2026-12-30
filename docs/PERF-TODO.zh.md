# HakiOS 性能优化待办笔记（2026-12-30）

当前基线：`bootable-gl1378`（`933c069` / `75bda93`）
- 已完成：通用前台独占大核 CPU 7 + 动画期双大核动态协同 + `fb_rt` 锁大核 CPU 6 + Mali `JS0+JS1` 双槽位并行（`mali_early=1`）+ `hakiosFenceThread` RT 防反转 + 两级阶梯温控（82–95°C 保底 1820/1586/1300、96°C 软保护、100°C 硬保护）+ `backboardd` `ca-warm` Pipeline 开机预热（Run 1 `pipeNew` 173.2 -> 11.9 ms）+ `HakiosMali` `createBO` 物理页分配/刷 cache 移出 `gMaliLock`（`texNew max` 37.3 -> 6.9 ms，Run 2 掉帧腰斩至 0.47/win）+ **Mesa 25.0.7 Panfrost 全局磁盘缓存（`/private/var/db/hakios-metal-cache/mesa-cache/mesa_shader_cache_db` 实机已生成 index + 50 子目录）**。

## 待办事项（按优先级顺序）

### 1. ~~Mesa Panfrost 全局磁盘缓存~~（已完成，见 `bootable-gl1378`）
- `tools/mk-mesa.sh` 硬编码了 `-Dshader-cache=disabled`，导致 `hakiosmetal_air.m` 设置的 `MESA_SHADER_CACHE_DIR` 从未生效。
- 目标：开启 `-Dshader-cache=enabled` 并完成 Panfrost 在 Darwin 上的 `disk_cache` 适配（目录放到持久化且全用户可写的 `/private/var/db/hakios-metal-cache/mesa-cache`），覆盖所有第三方 App（B 站、酷安、浏览器、地图、小组件、壁纸扩展等）的首次冷编译。

### 2. 系统界面开机预热（紧接在磁盘缓存之后做）
- **核心产品约束（用户明确要求）**：普通用户一看到锁屏界面就会立刻解锁并开始使用，因此**不能等到进入锁屏界面之后再慢悠悠后台预热**，必须把前后顺序理顺——**在锁屏界面真正展示给用户之前（或开机动画/白苹果尾声阶段）就提前预热完成**（允许开机过程稍微慢 1–2 秒）。
- 目标组件：
  - `SpringBoard` 控制中心模块（`SBControlCenterController` / `CCUIModularControlCenterOverlayViewController`）与录屏扩展；
  - 桌面下滑搜索（`Spotlight` / `searchd` / `kbd` 输入法键盘）冷启动；
  - 负一屏（`SBTodayViewController`）视图预加载。

### 3. GPU 驱动与渲染链路全面排雷（后续专项）
- **已实锤待修雷 #1（默认动态壁纸缺块）**：`CollectionsPoster` 渲染动态壁纸其余色块时被 Metal 驱动拒绝：
  `hakiosmetal[CollectionsPoster]: the dispatch failed: VTMTSComputeFunction reads texture 1 as a texture2d<uint> and MTLPixelFormatBGRA8Unorm is a floating-point or normalised format`
  需要在 `hakiosmetal_air.m` / `air_metal.c` 中支持 `texture2d<uint>` 对 `BGRA8Unorm` 纹理的 bitcast/兼容视图绑定，修完后锁屏/桌面动态壁纸所有色块即可完整渲染。
- 类似 `gl1376` 挖出的 `HakiosMali::createBO` 持全局大锁 `gMaliLock` 阻塞 `backboardd` 20 ms 的问题，后续专门全面审计 `drivers/gpu/mali/`（`hakios.mali.cpp` / `hakios.mali.c`）与 `userland/src/hakiosmetal_air.m` / `tools/mesa/air/air_metal.c` 中的全局锁、同步等待、内存映射、缓存失效与 BO 回收路径。
