# USB / 第三方 App 安装与色域兼容（S10 笔记）

> 截至 2026-12-18。已验证基线：`bootable-gl855`（主仓 `82b3cac` / XNU `57adc2c`）。
> 状态：**USB 相关开发暂告一段落**；MTP 感叹号问题以后再说。

## 1. 已完成能力

- **USB 设备模式**：DWC3（Exynos 9820）USBMux 双端点 ep4/ep5，内核字符设备 `/dev/hakios-usbmux`，用户态 `/redwood/bin/usbmuxd`。
- **Lockdown / AFC / 服务**：usbmuxd 提供 127.0.0.1:62078 上的 USBMux、Lockdown TLS、AFC/AFC2、installation_proxy、heartbeat、assertion_agent、diagnostics_relay、atc、house_arrest、misagent、springboard 等服务。
- **爱思助手侧载安装**：`svc_installation_proxy` 通过 `IXAppInstallCoordinator installApplication:...` 安装 IPA（`options` 关闭 `performAPFSClone`）；`installd` 由 `libhi.dylib` 做代码签名校验绕过（swizzle `+[MICodeSigningVerifier _validateSignatureAndCopyInfoForURL:withOptions:error:]`）；`SpringBoard` 由 `libhakios.sb.dylib` 放行免签/砸壳 App 的信任状态（`FBSApplicationInfo` 等）。
- **显示色域兼容**：loader 把设备树 `artwork-display-gamut` 写为 `sRGB`（`xnuloader/devicetree.c`，不传 `gamut=p3` 时），避免 WebKit 使用 10-bit 表面导致 Safari 网页黑屏；同时用 `libhc.dylib`（`userland/src/inject_cui.c`）对第三方 App 的 CoreUI 资源查询做 sRGB→P3 回退，解决仅带 P3 资源的脱壳 App（如计算器 `com.calc.iphone`）启动 `SIGTRAP` 闪退。
  - `libhc` 注入规则：`/redwood/etc/inject.conf` 中 `/redwood/lib/libhc.dylib @app`（通配所有位于 `/private/var/containers/Bundle/Application/` 下的第三方 App；系统 App / Safari 不注入）。
  - 正式版 cmdline 长度 486 字节（旧基底含 `autounlock=1`；gl870 起打包时已去掉该参数，开机停在锁屏等待上滑），无任何调试参数。

## 2. 关键坑与结论（以后改 USB/安装/注入先看这里）

1. **usbmuxd 必须带 entitlements 签名**
   - 需要 `userland/src/usbmuxd.entitlements` 中的 `com.apple.private.InstallCoordination.allowed`、`com.apple.private.mobileinstall.allowedSPI`、`platform-application` 等。
   - 一旦重新编译 `obj/usbmuxd` 却**没签**，爱思安装会报：
     `IXErrorDomain Code=2 "Failed to create IXPlaceholder ..." NSUnderlyingError=NSCocoaErrorDomain Code=4097 "connection to service named com.apple.installcoordinationd"`。
   - `userland/build.sh` 已在 usbmuxd 构建后自动签名（优先 `ldid`，否则 `python3 ../tools/machosign.py obj/usbmuxd src/usbmuxd.entitlements com.hakios.usbmuxd`）。若手工重编 usbmuxd，务必同样签名，并用 `strings obj/usbmuxd | grep allowedSPI`（应为 2 处，XML+DER）确认。
2. **`kern.exec_inject` 的 `@app` 路径判定**
   - 旧实现用 `imgp->ip_ndp->ni_cnd.cn_pnbuf` 判断第三方 App 前缀，设备上从未命中（导致 gl851/gl853 的 `libhc` 没被加载）。
   - 现实现 `drivers/core/hakios.exec.c` 的 `exec_is_third_party_app()`：用可执行 vnode 的规范路径 `vn_getpath(imgp->ip_vp, ...)` 判断 `/private/var/containers/Bundle/Application/`（或 `/var/...`），失败回退 `imgp->ip_strings` 开头的 `executable_path=` 原始路径，最后回退旧 `cn_pnbuf`。
   - 按程序名注入一直有效（例如 `libhi.dylib installd`），但**不要**用它替代 `@app` 通配（否则新装的第三方 App 不会自动生效）。`inject.conf` 末行现为 `/redwood/lib/libhc.dylib @app`。
3. **色域**：
   - 传 `gamut=p3` 时 Safari 网页黑屏（WebKit 用 10-bit surface `w30r`/`b3a8`，当前 kernel surface / 窗口渲染器只支持 8-bit BGRA）。
   - 保持 sRGB 时，仅带 P3 资源的 App（计算器）在 CoreUI 查询返回 nil，随后在 App 自身代码 `SIGTRAP`（日志有 `Could not load the "cycle_dark"/"yuan1"/"cycle_gray"/"baise"/"cycle_color" image...`）。
   - `libhc` hook 的 `CUICatalog` 方法 `_resolvedRenditionKeyFromThemeRef:...displayGamut:...` 在 iOS 16.5 (20F66) 共享缓存 IMP 为 `0x19ee465f0`（`orig - slide == 0x19ee465f0`）。
4. **诊断与清理**：临时诊断镜像的打印一律带 `[glNNN-diag]` 版本前缀；固化版本必须删除所有调试打印（内核 `execlog`/`mux diag`、userspace `fprintf`/os_log 等）。`gl856` 已清掉 usbmuxd 过程打印与 DWC3 的 `usb: mux diag` 周期日志。

## 3. 版本线（2026-12-17 ～ 12-18）

- `gl823`～`gl840`：安装链路逐步修通（IPA 路径映射、AppSync 式签名绕过 `libhi.dylib`、`usbmuxd` 回调签名、SpringBoard 信任 Hook、`GetValue` 字段等）。
- `gl847`～`gl849`：引入 `libhc.dylib` 与 `kern.exec_inject` `@app`；期间 `usbmuxd` 重编未签名引入 4097 回归。
- `gl850`：修复 `usbmuxd` 签名（在 `userland/build.sh` 自动签入 entitlements），爱思安装恢复。
- `gl851`：尝试 sRGB + `libhc @app`（但 `@app` 路径判定未命中，计算器仍闪退；Safari 正常）。
- `gl855`（**当前已验证基线，`bootable-gl855`**）：通用修复 `@app` 路径判定（`vn_getpath` + `executable_path` 回退），移除 `Caculator` 按名白名单；正式版镜像 `boot-beyond1lte-batt-c8-gpu-gl855.tar`（SHA-256 `d754edf0433eec1b8fa9643e942ebe93a93df1f4c99515ec59005543d9c581f0`），确认能开机、计算器可打开、Safari 网页正常。
- `gl856`：清理调试代码（`usbmuxd.m` 全部过程 `fprintf`、`usbmux_proto.c` 打印、`hakios.dwc3.c` 的 `usb: mux diag` 周期统计），镜像 `boot-beyond1lte-batt-c8-gpu-gl856.tar`（SHA-256 `f20df8235b4adfdf5d3d374b3657e46f2417490c3beb96e338a229bd6d94189a`），待刷机确认后打 `bootable-gl856`。
  - 相对 gl855：kernel 去掉 `mux diag`；ramdisk 仅 `/bin/usbmuxd` 换成重编并重新签名的版本（110,992 字节，SHA-256 `c93b0985…`）；cmdline / `inject.conf` / `libhc` 不变。
- `gl1005`：修复 `userland/build.sh` 漏拷 `libhi.dylib` 导致的 `inject.conf` 丢行回归，恢复 `/redwood/lib/libhi.dylib installd`；镜像 `boot-beyond1lte-batt-c8-gpu-gl1005.tar`（SHA-256 `8d450ff81391c699c8d6a47df877fb6c701c2ac17ca3c3d713b5aaaa71534ab6`）。详见第 4 节。
- `gl1006`：设备端绕过脱壳 IPA 的 `UISupportedDevices` 限制（`libhi.dylib` hook `MIBundle -thinningMatchesCurrentDeviceWithError:` / `-supportedDevices`），修复 `DeviceNotSupportedByThinning`；镜像 `boot-beyond1lte-batt-c8-gpu-gl1006.tar`（SHA-256 `7a548b177ba9e80015e15ab4cb61052b1a985f014c7d0e6709d6adc3bee11a21`），待实机验证后清理临时诊断日志并打 tag；详见第 4 节。

## 4. 待办 / 已知问题

- **gl1005（修复爱思安装“未安装越狱补丁”：`inject.conf` 丢失 `libhi.dylib installd` 注入行）**：用户反馈爱思安装脱壳 IPA 重新失败，提示手机未安装越狱补丁。排查发现 `gl994-base` 起直到 `gl1004` 的 `/etc/inject.conf` 均为 553 字节且缺少 `/redwood/lib/libhi.dylib installd` 一行，但 `/lib/libhi.dylib`（67,872 字节 sha256 `27e035a8…`，与 gl855/gl856/gl870-base 相同）仍在 root 中。根因：`userland/build.sh` 只编译 `obj/libhi.dylib`，却漏了把它拷到 `root/lib/`；生成 `root/etc/inject.conf` 时循环对 `/redwood/lib/*` 检查 `root/lib/<name>` 存在才写入，于是 `libhi` 行被过滤；`gl994` 重新生成 userland 并 repack `/etc/inject.conf` 时带入了该缺失行，之后所有版本继承。后果：`installd` 没有加载 `libhi.dylib` 的签名校验绕过（AppSync 补丁），安装未签名/脱壳 IPA 失败，爱思报未安装越狱补丁。修复：`userland/build.sh` 补 `[ -f obj/libhi.dylib ] && cp obj/libhi.dylib root/lib/`；重新生成 `inject.conf` 587 字节 sha256 `67a3ee4808f0901033214b9d5d042dbae8915010719e09b2a7389b45a18f5f93`（12 行，包含 `/redwood/lib/libhi.dylib installd`、`libhc @app`、`callservicesd`、蓝牙两行等全部条目）；用 `repack-ramdisk-file.sh` 从 `gl1004.tar` 仅替换 `/etc/inject.conf`（612 条目，其余 611 条逐字节一致）生成新基底 `dist/boot-beyond1lte-batt-c8-gpu-gl1005-base.tar` 34,191,360 字节 sha256 `48f1f383e03b65904d015db00959f864c1848c21110f59de84b47eea240417f8`（ramdisk 14,954,496 字节 sha256 `3cca570fd881950f408a635802da632b1c5d2e64673575cedcbfe3fdbc847db6`，补零 32,768；`dist/base-image.txt` 已指向它）；最终镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl1005.tar` 34,191,360 字节 sha256 `8d450ff81391c699c8d6a47df877fb6c701c2ac17ca3c3d713b5aaaa71534ab6`；kernel 16,972,488 字节 sha256 `3c76f6404a597ef9e44eeda2134f32a5384472d080a8e1790893b1206813ab46`；cmdline 520 字节/519 字符（`backlight=2`、`cp=6` 各 1 次）；`logs/build-gl1005.log` 33 条已知 warning、0 error，`logs/build-gl1005-userland.log` 无 error；新增 `archive/verify_gl1005.py` 验证通过（inject.conf 12 行/587 字节且无缺行、`/lib/libhi.dylib` sha256 `27e035a8…`、612 条目、launchd/redwood/tmp/flash）。待刷机验证爱思安装脱壳 IPA 成功。另：`gl1004` 已实机确认可开机但音频听筒问题未解决，音频模块暂停，已补打 `bootable-gl1004` tag（主 `7856f6e6f6dcf0df9db7caeda5d2f0e8d9ced24d` / XNU `47a9d1497a5c9d006220a881e0ae6971f217937d`）。**gl1005 实机确认**：用户刷入后爱思安装脱壳浏览器、脱壳计算器成功，越狱补丁检查恢复；爱思安装脱壳 B站时报 `DeviceNotSupportedByThinning`（独立的新问题，由 gl1006 处理）。已补打 `bootable-gl1005` tag（主 `e89a66d1b9a7ec0095f197de1417b82a102ae977` / XNU `98908d9284741e1115ec0aeca91a673092f247a2`）。
- **gl1006（设备端绕过脱壳 IPA 的 `UISupportedDevices` 限制：`DeviceNotSupportedByThinning`）**：用户安装脱壳 B站报 `DeviceNotSupportedByThinning`；按 Apple 安装器日志与 GitHub `PlayDay-iOS/LowerInstall`/`SoulRune/CrossFamilyInstall` 的做法，该错误由 `-[MIBundle thinningMatchesCurrentDeviceWithError:]` 在设备型号（HakiOS 伪装 `iPhone10,3`）不在 IPA `Info.plist` 的 `UISupportedDevices` 列表中时返回（`MIInstallerErrorDomain Code=86`，`Device iPhone10,3 not in SupportedDevices list`）；浏览器/计算器能装说明它们的列表包含 `iPhone10,3`。改动：`userland/src/inject_installd.m`（`libhi.dylib`）在原有签名校验绕过之外新增 ObjC 运行时 hook：① `MIBundle -thinningMatchesCurrentDeviceWithError:` 清 `*error` 并返回 YES；② `MIBundle -supportedDevices` 在原数组上追加当前设备（`uname().machine`，即 `iPhone10,3`）；③ 若 `MIDaemonConfiguration` 存在 `-skipThinningCheck` 也返回 YES（iOS 16.5 预期不存在，未找到则跳过）。`MIBundle` 通过 `objc_getClass("MIBundle")` 获取（找不到时尝试 `dlopen` `InstalledContentLibrary.framework` 再回退 `MIExecutableBundle`）。保留临时有界诊断 `[gl1006-diag] libhi:`（最多 48 行，写 `/dev/console`，记录加载、hook 到的类/方法及 thinning 绕过命中），实机验证后清理。产物：`libhi.dylib` 68,768 字节 sha256 `f4c7862c474a66b035405acb8ad3121d112651cbf5d38c4973a78a99dc3e8565`（含 `thinningMatchesCurrentDeviceWithError`、`supportedDevices`、`[gl1006-diag] libhi:` 与既有签名绕过代码）；从 `gl1005.tar` 用 `repack-ramdisk-file.sh` 仅替换 `/lib/libhi.dylib`（612 条目，其余 611 个逐字节一致）生成新基底 `dist/boot-beyond1lte-batt-c8-gpu-gl1006-base.tar` 34,191,360 字节 sha256 `1a5e355dcff5fdb528717907bb81ca13a39555e6dcba97c0e71cef6262fbd193`（ramdisk 14,954,496 字节 sha256 `f94f12ad981297ed3ddc29341e857f74c3926ab7365427679fd2755b4e450f58`，补零 28,672；`dist/base-image.txt` 已指向它）；最终镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl1006.tar` 34,191,360 字节 sha256 `7a548b177ba9e80015e15ab4cb61052b1a985f014c7d0e6709d6adc3bee11a21`；kernel 16,972,488 字节 sha256 `c0690634d09912cfabb8f8e18b5fdda37e77b731861897ab61cd22f190135092`；`logs/build-gl1006.log` 33 条已知 warning、0 error；新增 `archive/verify_gl1006.py` 验证通过（inject.conf 587 字节含 libhi 行、`libhi` 68,768 字节含 hook 符号/字符串与签名校验代码、612 条目/launchd/redwood/tmp/flash）。待刷机验证：用爱思安装脱壳 B站成功（不再报 `DeviceNotSupportedByThinning`），浏览器/计算器仍可安装；成功后清理 `[gl1006-diag]` 诊断日志并固化打 tag。
- **MTP 感叹号**：爱思助手设备页的 MTP 感叹号问题暂缓（`MI_00` PTP 3 端点与极简响应器仍只是 stub），以后再说。
- 如果后续改动 `usbmuxd`：重编后必须确认签名已嵌入，否则安装会重现 `Code=4097`。
- 若以后第三方 App 仍因 P3-only 资源闪退：确认该 App 可执行文件路径在 `/private/var/containers/Bundle/Application/` 下、`inject.conf` 的 `@app` 行存在，并可临时做带 `[glNNN-diag]` 前缀的 libhc 诊断版抓串口日志。
