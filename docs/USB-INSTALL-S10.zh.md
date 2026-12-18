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

## 4. 待办 / 已知问题

- **MTP 感叹号**：爱思助手设备页的 MTP 感叹号问题暂缓（`MI_00` PTP 3 端点与极简响应器仍只是 stub），以后再说。
- 如果后续改动 `usbmuxd`：重编后必须确认签名已嵌入，否则安装会重现 `Code=4097`。
- 若以后第三方 App 仍因 P3-only 资源闪退：确认该 App 可执行文件路径在 `/private/var/containers/Bundle/Application/` 下、`inject.conf` 的 `@app` 行存在，并可临时做带 `[glNNN-diag]` 前缀的 libhc 诊断版抓串口日志。
