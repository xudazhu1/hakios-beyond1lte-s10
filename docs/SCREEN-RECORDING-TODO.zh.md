# 屏幕录制待办：MFC 硬件编码（软件 HEVC 验证之后）

记录时间：2026-12-31（gl1446 之前）
状态：待做。用户决定：**先用软件 HEVC 编码把屏幕录制保存链路跑通（gl1446），跑通后再做 MFC 硬件编码。**

## 背景（已完成 / 当前状态）

- **第一层（CA 缩放 / M2M scaler）已打通**：gl1445 实机确认，`AppleM2ScalerCSCDriver` 的 `transform` 成功（`BGRA 1125x2436 -> 420f 886x1918`，约 5 ms/帧），`gl1441 submit -> 0`，`cntC render=1079 ok=1079 fail=0`，录屏红点计时正常，无 panic、无 `-5833`。
  - 关键修复：gl1440 把 `transform` out 路径的 `OSSafeReleaseNULL(src/dst)` 改为 `MiniIOSurfaceDrop()`（修 UAF panic）；gl1443/gl1444 用 `loader_log_line()` 诊断（本 XNU 运行期 `printf` 不上串口）并放宽 `m2m_refuse` 打印；gl1445 移除了对同步请求 `+0x08` 非零（completion callback 字段）的误拒绝（iOS 16.5 同步路径 `acc->mode=0` 也会把非零值写进去）。
  - 已打 `bootable-gl1445` tag（主仓 `e65c943` / XNU `bc8f710`）。
- **第二层（编码器缺失）**：gl1445 日志 `RPMovieWriter appendInitialSampleBuffer`：
  `AVFoundationErrorDomain Code=-11834 "Cannot Encode"`，`AVErrorMediaSubTypeKey=(1635148593 = 'avc1')`，
  `NSLocalizedFailureReason=The encoder required for this media cannot be found.`；最后 `first sample buffer was not processed or appended` → `RPRecordingErrorDomain -5822`（用户看到的“无法处理第一个样本缓冲”）。
  - 系统可用编码器调查：
    - `/System/Library/VideoCodecs/H264SW.videocodec`：只有 H.264 解码器（`H264VideoDecoder_*`），无 encoder；
    - `/System/Library/VideoEncoders/H264H9.videoencoder`：Apple AVE H.264 硬件编码插件，本机没有 AVE 硬件，不可用；
    - `/System/Library/VideoCodecs/VCPHEVC.videocodec`：唯一可用编码器（软件 HEVC，`HEVCVideoEncoder_CreateInstance`），`mediaserverd` 的 `inject_media.c` 已注册为 `hvc1` 供 HEIC 照片编码。
  - ReplayKit（iOS 16.5）请求 `avc1`；`VTRegisterVideoEncoderWithInfo` 注册只对当前进程可见（replayd 看不到 mediaserverd 里的注册）；日志未出现 `mediaplaybackd`/`videocodecd`/`-12908`，AVAssetWriter 在 replayd 本地工作。
- **gl1446（先做的软件方案）**：`userland/src/inject_replay.c` 在 replayd 中注册 VCPHEVC 的 `hvc1` 编码器，并 hook `AVAssetWriterInput` 的初始化方法把 `avc1` settings 改成 `hvc1`（`AVVideoProfileLevelKey` 由 H.264 profile 改成 `HEVC_Main_AutoLevel`），验证能保存 MP4。仅用于验证保存链路；VCPHEVC 纯 CPU 软编 886x1918 性能预计不足。

## 待办：MFC 硬件编码（替换软件 HEVC / 直接满足 avc1）

目标：用 Exynos 9810 的 MFC v10 硬件实现 H.264（优先，直接满足 ReplayKit 的 `avc1`；HEVC 可选）VideoToolbox 编码器插件，替代 VCPHEVC 软件编码，使 886x1918 录屏实时编码并保存到相册。

### 1. 内核 MFC 编码通道（`drivers/media/mfc/hakios.exynos_mfc.c`）

目前驱动只有解码（`HAKIOS_MFC_OPEN` + `HAKIOS_MFC_DECODE`），没有任何 `MFC_ENC` 寄存器/编码参数表/码流输出代码。需要新增：

- MFC 编码通道初始化：输入格式（420f/NV12M 两平面 Y/CbCr 886x1918）、码率控制（CBR/VBR，~19 Mbps）、GOP/关键帧间隔（ReplayKit 请求 60）、帧率（60）、H.264 High profile/level（或 HEVC Main），参考帧/DPB 数量；
- 每帧编码命令（H2R 命令协议、输入帧地址/时间戳、`ENC` 命令参数），输出码流缓冲（多缓冲队列、码流长度/帧类型/时间戳/头信息），`LAST_FRAME` 排空与参考帧释放；
- 内存/SYSMMU 布局复用现有解码的 128 MB MFC 保留区和固件加载/时钟/电源/中断（`mfc=5`、`/dev/hakios-mfc`），必要时扩展 ioctl（新 ioctl 编号/结构：编码打开、提交帧、取码流、排空）；
- 参考：三星开源内核 `drivers/media/platform/exynos/mfc/`（`s5p_mfc_enc.c`、`s5p_mfc_opr_v10.c`、`s5p_mfc_cmd.c`、`s5p_mfc_regs_v10.h` 等，v10 对应 Exynos 9810）；本机现有 `mfc_fw.bin`（`VENDOR` 分区）和 `D:\adb\s10` 原厂 AP/固件可对照；解码驱动里已有寄存器基址、时钟/电源/SYSMMU 代码可复用；
- 工具验证：先用独立内核自测/boot-arg（或用户态测试程序）把一帧 420f 用 MFC 编成 H.264 码流，送 ffmpeg 解码比对（参考现有 `mfc=4` 解码自测与 `tools/m2m` 模式）。

### 2. 用户态 VideoToolbox 编码器插件（参考 `userland/src/mfc_decoder.c`）

- 注册：`VTRegisterVideoEncoderWithInfo('avc1', info, create)`（优先直接提供 `avc1`，若先做 HEVC 则 `hvc1`），在需要编码的进程内注册（replayd；若后续出现 mediaplaybackd/videocodecd 远程路径则同样注入）；
- 实现 VT 编码器接口（对应解码器 `VTVideoDecoder` 的编码侧）：`EncodeFrame`、`CompleteFrames`、`StartSession`/`Finalize`、`SetProperty`/`CopyProperty`/`CopySupportedPropertyDictionary`、码率/关键帧/ProfileLevel 等属性；异步回调（VTEncoder 接口常用回调/运行循环）；
- 码流输出：把 MFC 输出的 H.264 码流（SPS/PPS/IDR/P 帧）组装为 `CMSampleBuffer`/`CMVideoFormatDescriptionCreateFromH264ParameterSets`（AVCC 长度前缀，含 SPS/PPS），设置 PTS/Duration/关键帧标记，交给 AVAssetWriter；
- 属性元数据：`kVTVideoEncoderList_*` 信息、ProfileLevel（H.264 `H264_High_AutoLevel` 等）、硬件加速标记；注意参考项目 K90 记录过“插件未声明 ProfileLevel 导致 AVAssetWriter 抛不支持”的坑；
- 可参考 `refs/hackios-redmi-k90-annibale` 的硬件编码插件（`videotoolbox_avc.mm`/`org.hackios.avc.iris`）的 VT 插件接口写法，但 MFC 寄存器/命令需按 Exynos MFC v10 自己实现。

### 3. ReplayKit / AVAssetWriter 接入

- gl1446 的 `AVAssetWriterInput` avc1→hvc1 hook 在硬件编码器可用后：
  - 做 H.264 硬编码（`avc1`）：可直接移除 codec 改写 hook，保留进程内注册即可；
  - 或做 HEVC 硬编码（`hvc1`）：保留 hook 或改 ReplayKit 设置；
- 确认 AVAssetWriter 输出 MP4 可被 `Photos` 保存并在相册播放（参考项目经历：`-11847` 收尾中断、缺 `moov`、`finishWriting` 慢等）；检查是否需要调整 `bit rate`/`GOP`/`ExpectedFrameRate`（19.4 Mbps/60fps/60 关键帧）；
- 如有 `mediaplaybackd`/`videocodecd` 参与编码，需在对应进程注册或注入。

### 4. 验证标准与清理

- 实机验证：控制中心录屏 10–30 秒 → 停止 → 成功保存到相册；MP4 探测有 `moov`、可播放、视频帧率/时长正确；连续多轮不崩、无 watchdog/panic；
- 性能：886x1918@≥30fps（目标 60fps）、CPU 占用明显低于 VCPHEVC 软编、编码延迟稳定；
- 完成后清理所有临时诊断代码/日志（`diag_start_xudaz`/`diag_end_xudaz` 成对清理；`inject_replay.c` 的临时诊断 hook 视需要转正或移除），按规则提交并打 `bootable-glNNNN` tag。

## 关键参考文件

- `src/scion-kernel/drivers/media/mfc/hakios.exynos_mfc.c`（现有解码驱动；未实现编码）
- `src/scion-kernel/drivers/media/mfc/hakios.exynos_mfc_test.h`、`hakios.mfc_check.h`
- `src/scion-kernel/userland/src/mfc_decoder.c`（VT 解码器插件）、`mfc_vt.m`（VT 解码测试）
- `src/scion-kernel/userland/src/inject_media.c`（mediaserverd 中 VCPHEVC HEVC 注册、HEIC 编码）
- `src/scion-kernel/userland/src/inject_replay.c`（replayd 临时诊断/gl1446 软件编码器与 AVAssetWriterInput hook）
- `refs/hackios-redmi-k90-annibale/docs/progress/2026-12-17-issue29-screen-recording.md`（录屏两层问题、编码器注册矩阵、ProfileLevel 缺口、Iris 硬件编码插件经验）
- `src/scion-kernel/docs/ios27/M2M-SCALER.md`（第一层 M2M 缩放，不是编码）
- `D:\adb\s10`（原厂 AP/固件参考）

## 附：其他待办笔记（用户 2027-01-01 补充，后续排查）

- **“文件” App（Files）缺少“我的 iPhone”本地存储分类**：
  - 现象：在“文件”App 中看不到“我的 iPhone”本地储存空间；从浏览器下载文件后点击“存储到文件”，弹窗里没有任何位置/分类可选，导致无法保存文件到本地。
  - 排查方向：`fileproviderd` / `LocalStorageFileProvider`（`com.apple.FileProvider.LocalStorage`）及 `launchd` 服务启动、容器/沙盒路径与权限。
