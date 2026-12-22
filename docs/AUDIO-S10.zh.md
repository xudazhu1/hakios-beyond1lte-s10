# Galaxy S10（beyond1lte）上的麦克风

> 状态：主麦克风可用（gl667 起，`cs47l93=6 cs35l40_abox=2 abox_mic=1`）。本文记录实现、与 S9 的差异、以及这次从零重做时踩过的坑。

## 1. 一句话

S10 的主麦克风是 codec（CS47L93）的数字麦 **IN3L**；ABOX 用 **UAIF0 → NSRC0 → SIFM0 → WDMA1** 把它采进内存，`/dev/hakios-mic` 再交给 Darwin 的音频服务器。codec 的驱动（`drivers/audio/codec/hakios.cs47l93.c`）沿用 S9 验证过的六步，只把 SPI/USI 与 PMIC 换成 9820 的地址；ABOX 这一侧在 `drivers/audio/codec/hakios.cs35l40_abox.c`（`abox_mic=1`）。

## 2. 路径

```
DMIC（手机主麦）
  └─ IN3L（codec 的数字输入，参考 MICBIAS1）
       └─ AIF1TX1/TX2（直连，0 dB）
            └─ AIF1：I2S 从机，2 × 16 bit，48 kHz（ABOX 是主机，1.536 MHz BCLK）
                 └─ ABOX UAIF0（gpb0-1..4，I2S，主机）
                      └─ ROUTE_CTRL1：NSRC0 = 8（UAIF0）
                           └─ SPUM：NSRC0 无 ASRC，输出到 WDMA；SIFM0 flush；NSRC0 的 sample bank 512 字节
                                └─ WDMA1（0x3100）：64 KB 环，STATUS 在 +0x30
                                     └─ /dev/hakios-mic（hakios.audio.c 的输入环，40 ms 滞后）
                                          └─ Darwin 的音频服务器
```

## 3. 9820 与 9810 的差异（这是重做时最花时间的部分）

| 项 | S9（9810） | S10（9820） |
|---|---|---|
| codec 的 SPI | spi@10470000（USI01） | 同地址（spi_2） |
| USI 模式字 | 0x1041100c | **0x1042100c** |
| CMU_PERIC0 的门控 | 0x2010 / 0x205C / 0x20BC / 0x20C0 | **0x2080 / 0x207C / 0x2030** |
| USI 的 QCH / DIV / MUX | 0x3028 / 0x1808 / 0x0120 | **0x302C / 0x1808 / 0x01A0** |
| codec 的 1.8 V 轨 | S2MPS18 LDO33（0x6A） | **S2MPS19 LDO17M（0x56）** |
| codec 的 1.2 V 轨 | S2MPS18 LDO34（0x6B） | **S2MPS19 LDO18M（0x57）**，仍用 ACPM channel 2 |
| UAIF0 的 BCLK 分频 | DIV 0x1824 / MUX 0x1004 / QCH 0x3028 | **DIV 0x182c / MUX 0x100c / QCH 0x3024** |
| UAIF0 的 BCLK 门控/复位 | 无（只需 QCH） | **CMU_AUD 0x2020 / 0x20a4（manual + on）** |
| WDMA 基址 / STATUS | 0x2000 + 0x100n / +0x20 | **0x3000 + 0x100n / +0x30**；位置 [27:12] << 4，计数 [11:0] |
| NSRC0 的 sample bank | 0x328 | 同 0x328（ABOX 2.0.1） |

ABOX 的 IP 版本在启动日志里是 `VERSION 02000100`（2.0.1）。

## 4. codec 的六步（与 S9 相同，事实来自本机的 `/vendor/etc/mixer_paths.xml`）

1. 查看：SPI 的时钟/引脚、复位脚、两路供电（只读）。
2. 上电：SPI 的 USI 模式/时钟/引脚，复位 20 ms，1.2 V 轨打开（写入后读回），读 ID（0x6371）。
3. 插孔：JD1/JD2 与 clamp（这一步与麦克风无关）。
4. 时钟：MCLK1（SoC 的 CLKOUT0，26 MHz）→ FLL1 → SYSCLK 98.304 MHz；`SAMPLE_RATE_1 = 48 kHz`。
5. 麦克风：
   - **MICVDD 3.0 V：codec 的 `LDO2_CONTROL_1 (0x0213)`，VSEL [10:5] = 0x24**（关键，漏了它 DMIC 就没有供电）；
   - charge pump `CPMIC_ENA`；
   - MICBIAS1 1.8 V（LVL = 3，EXT_CAP）、MICBIAS1A 打开；
   - IN3L：HPF + `IN3_DMIC_SUP = 1`（参考 MICBIAS1）；`DMIC3L_CONTROL` 的 OSR = 5（3.072 MHz）；数字音量；`INPUT_ENABLES` 的 IN3L_ENA。
   - IN3 是数字专用：**不要写 `IN3L_CONTROL` 的 MODE 位**（这颗芯片上写不进去，写它会让 `set()` 判失败而中断整个步骤）。
6. AIF1：
   - GPIO5-8：`mask 0x63FF / value 0x6000`（功能 0，总线保持）；
   - AIF1 从机、I2S、2 × 16 bit、48 kHz；
   - `AIF1_RATE_CTRL = 0`（SYNCCLK rate 1），**不需要 ASRC/ISRC，也不需要 rate 2**；
   - AIF1TX1/TX2 的源直接是 IN3L（0x14），0 dB。

## 5. ABOX 采集（`abox_mic=1`）

打开 `/dev/hakios-mic` 时启动，关闭时停止，全部在扬声器的 sink 循环里完成：

- UAIF0：BCLK 1.536 MHz（98.304 / 64），**打开 `CMU_AUD 0x2020`（BCLK 门控）和 `0x20a4`（RSTNSYNC）**，否则没有 BCLK、录到全零；
- 引脚 gpb0-1..4，功能 2，下拉；
- `UAIF0_CTRL1`：I2S、16 bit、2 slots；`UAIF0_CTRL0`：主机 + `DATA_MODE`，启动时再置 `MIC_ENABLE`；
- `ROUTE_CTRL1 [3:0] = 8`；`SPUM_CTRL0` 的 bit4/bit7 清零；`SPUM_CTRL3 = 1`（flush SIFM0）；
- `SPUM_SBANK_NSRC0 (0x328)`：为 0 时写 512 字节（否则 WDMA1 只报 PROGRESS、不写一个字节）；
- WDMA1：`VOL_FACTOR 0x800000`、`BUF_STR/END`、`BUF_OFFSET 0x1000`、`STR_POINT`、`CTRL0` 的 FORMAT 0x9 + BUF_UPDATE + BURST 8，然后 ENABLE；
- 环在 `0xC1020000`（下 bank，RDMA0 的环之后），64 KB，写合并映射；ABOX 的 SysMMU 已关（RDMA0 的播放路径关闭的），WDMA1 直接写物理地址。

## 6. 启动参数

```
cs47l93=6 cs35l40_abox=2 abox_mic=1
```

（当前 587 包的 cmdline 里已有这三个；`cs35l40_abox=2` 是 iOS 的声音经 RDMA0 播放，麦克风由 sink 的循环顺带服务。）

## 7. 验证

插着 USB 串口，打开一次录音 App，日志里应看到：

```
cs47l93: 5: INPUT_ENABLES_STATUS 0020 (IN3L's bit 5 on)
cs47l93: 6: AIF1 ready: BCLK_CTRL 000b, FORMAT 0002, FRAME_CTRL_1 1010
cs35l40_abox: mic: iOS listens (1): UAIF0 -> NSRC0 -> SIFM0 -> WDMA1, into /dev/hakios-mic
cs35l40_abox: mic: WDMA1 runs (STATUS 80000000 ...)
cs35l40_abox: mic: its first second: RMS <非零>, peak <非零>, <n> samples exactly 0
```

RMS/peak 非零、`samples exactly 0` 远小于总样本数，就说明数据真的进来了。

## 8. 已知限制

- 只做了主麦克风（IN3L）。其它麦克风（IN4L、耳机的 IN1BL）、插孔的麦克风/阻抗检测未做。
- 耳机（OUT2）的路径在 S9 的驱动里（`cs47l93_hp=1`），S10 上尚未验证。
- ABOX 的 `DIV_CLK_AUD_DMIC` 只有 2 位（最大 /4），不是主麦的时钟来源；主麦的 DMICCLK 由 codec 的 IN3LN 自动输出。这一条在重做时绕了很久，记录在此避免再试。

## 9. 相关文件

- `drivers/audio/codec/hakios.cs47l93.c`：codec 的六步（S9 的实现 + 9820 的 bus/PMIC 适配）。
- `drivers/audio/codec/hakios.cs35l40_abox.c`：ABOX 播放与采集，`/dev/hakios-mic` 的喂数据。
- `drivers/audio/hakios.audio.c`：`/dev/hakios-mic` 的环与 `/dev/hakios-audio`。
- `drivers/soc/exynos/hakios.exynos_acpm.c`：PMIC（ACPM）访问。
- `docs/AUDIO.zh.md`：S9 的扬声器/耳机/麦克风完整记录（本次重构的事实来源）。

## 10. gl990：补全三颗麦克风（2026-12-22，待实机验证）

从 S10 原厂 AP 固件的 `vendor.img` 解包核对 `vendor/etc/mixer_paths.xml` 与 `vendor/etc/mixer_gains.xml`，S10 经 CS47L93 的物理麦克风共三颗：

| 麦克风 | 芯片接口 / 供电 | 原厂路由 |
|---|---|---|
| 主麦 | `DMIC1 / IN3L / MICBIAS1A` | `dev-main-mic`（已通） |
| 副麦 | `DMIC2 / IN4L / MICBIAS1B` | `dev-2nd-mic`、`dev-dual-mic` |
| 耳机麦 | `IN1BL → IN1L / MICBIAS2A` | `dev-headset-mic` |

原厂路径：`dev-dual-mic` 为左 `IN3L` / 右 `IN4L`，`dev-dual-invert-mic` 反向，`dev-headset-mic` 走 IN1L；录音增益 `IN3L/IN4L Digital Volume = 0x74`，耳机麦 `IN1L Volume` 模拟 PGA + `IN1L Digital Volume`；通话路径 `incall_nb-handset-mic` 用双麦、`incall_nb-speaker-mic` 用反向双麦、`incall_nb-dex-speaker-mic` 用副麦、`incall_nb-headset-mic` 用耳机麦。

gl990 内核改动：
- `drivers/audio/codec/hakios.cs47l93.c`：开机 `step_mic` 打开 `MICBIAS1B` 并配置 `IN4L/DMIC2`（OSR 3.072 MHz、增益、`IN4L_ENA`）；按需打开 `MICBIAS2 2.8 V`、`MICBIAS2A`、`IN1L`（模拟、Mux B/IN1BL、HPF、PGA、数字音量）；`apply_mic_source` 切换 AIF1TX1/TX2 与 `INPUT_ENABLES`，支持 `main/second/headset/dual/dual-invert`；新增引导参数 `cs47l93_mic2_vol`、`cs47l93_hs_pga`。DTS 供电值：MICVDD 3.0 V、MICBIAS1 1.8 V、MICBIAS2 2.8 V，`dmic-ref` 第三/四项为 1（MICBIAS1）。
- `drivers/audio/hakios.audio.c` 与 `bsd/sys/hakios.audio.h`：`/dev/hakios-mic` 采集环扩成 2 声道容量；新增 `HAKIOS_MIC_GET_SOURCE` / `HAKIOS_MIC_SET_SOURCE` ioctl（`struct hakios_mic_source`，源 `0..4`，双麦输出 2 声道交织 L/R）；新增 `hakios_audio_input_put_stereo()`、`hakios_audio_input_channels()`、`hakios_audio_input_source()`；默认仍是主麦单声道；单声道源可热切换，双麦切换清空旧缓冲。
- `drivers/audio/codec/hakios.cs35l40_abox.c`：WDMA1 仍采 2 slot；`mic_follow()` 根据 `hakios_audio_input_channels()` 输出单声道（取左 slot）或双声道交织；首秒日志打印源名称与左/右声道 RMS/peak/零样本数。
- `userland/src/audio_plugin.c`：`Codec` 数据源扩展为 Bottom(main)/Top(second)/Headset；打开 `/dev/hakios-mic` 后用 ioctl 设置内核源；默认仍为 `imic`。
- `userland/src/mic_test.c`（临时诊断工具，安装 `/bin/mic_test`）：直接读 `/dev/hakios-mic`，用法 `mic_test [SECONDS] [main|second|headset|dual|dual-invert]`，输出各声道 dBFS/peak/零样本占比；`audio_plugin` strict 打开列表已放行 `/redwood/bin/mic_test`、`/bin/mic_test`。
- 产物（gl990 诊断版）：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl990.tar` 34,140,160 字节 sha256 `290cb0a8713c74153d0df81357d0a8575c44eaa34908124511d18092b687011a`；基底 `dist/boot-beyond1lte-batt-c8-gpu-gl990-base.tar` 34,119,680 字节 sha256 `66326d6ad11216c74eee0e88d5d49c9ca5c663277188146c35cd701900a43995`（ramdisk 14,954,496 字节 sha256 `0cc51488acc5155c7f2b2ccf76442b5d6b94b18c770ae9d7f06092210e1a5826`，612 条目，替换 `/lib/HakiosAudio.driver/HakiosAudio`、新增 `/bin/mic_test`）；kernel 16,921,776 字节 sha256 `6a6c94b25342b82c0dae8736d40219a67335add12dd83dec3c4422305884f358`（33 条已知 warning、0 error）；`/lib/HakiosAudio.driver/HakiosAudio` 69,144 字节 sha256 `263449569b917cbc2c3c24e0162480e7dc44267401a32f372e467d6e033240a4`；`/bin/mic_test` 66,672 字节 sha256 `f395eec090b05efd984657815f50131eb4a5468b50b556bdc58af844d9b19972`；`libhakios.dylib`/`libhakios.sb.dylib` 与 gl989 相同。
- 待实机验证：`mic_test 3 main/ second/headset/dual` 分别对不同位置发声，确认各源非零且双麦左右声道不同；确认后清理临时日志/诊断并打 `bootable-glNNN` tag。耳机播放（OUT2/UAIF0）和听筒/扬声器路由仍属后续输出路由任务。
- **gl991（无 shell 的麦克风测试页）**：iOS 系统没有 shell，gl990 的命令行 `mic_test` 无法在手机上执行；`gl991` 改成 SpringBoard 内临时全屏测试页（`userland/src/mic_ui.m` 链接进 `libhakios.sb.dylib`，`inject_sb.c` 在启动后约 5 秒弹出）。页面有 `主麦/副麦/耳机麦/双麦` 四个按钮，点击即通过 `/dev/hakios-mic` 的 `HAKIOS_MIC_SET_SOURCE` 切换源，并实时显示 RMS(dBFS)/峰值/零样本占比（双麦显示左/右声道和 L-R 差值），直接显示“检测到声音/等待声音”；`关闭测试页` 按钮恢复原窗口。内核 `drivers/audio/hakios.audio.c` 的 strict 打开列表临时加入 `/System/Library/CoreServices/SpringBoard.app/SpringBoard`（测试页从 SpringBoard 打开麦克风设备需要），其余 kernel 逻辑与 gl990 相同。产物：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl991.tar` 34,140,160 字节 sha256 `9a427ab8cded0f3b7e2a3e85410a39b64c46689db55742ea26efedbb73a99517`；基底 `dist/boot-beyond1lte-batt-c8-gpu-gl991-base.tar` sha256 `3e3efdc46d1d638368ec6df331ceac4f25242ce8c301a5f4159697e26f783a55`（ramdisk 14,954,496 字节 sha256 `fd197250ca355cf29d260372fc053457990132d55697f3b4a8639358a0405c77`，612 条目，仅替换 `/lib/libhakios.sb.dylib`）；kernel 16,921,784 字节 sha256 `055e5547b7eaf1b74058cdc26b39f08dbe6e99d3f319ac925fd166c099205dcb`（33 条已知 warning、0 error）；`/lib/libhakios.sb.dylib` 180,648 字节 sha256 `d4c7e20b2795f063ae1486794f72966ade22ad2c03d7b62ef854f3d4bd0410d1`；userland 0 warning/0 error；XNU 空同步提交 `8e2a0add9a404e6fea0914c95ae10170472c40d9`。待实机验证四颗/四源测试页显示非零电平后清理临时 UI 与诊断日志并打 tag。
- **gl992（副麦静音与双麦同声道修复）**：gl991 实测只有主麦有声、副麦静音、双麦左右数值完全相同。根因与修复：① `drivers/audio/codec/hakios.cs47l93.c` 的 `ADC_DIGITAL_VOLUME_4L`（0x0329）和 `ADC_DIGITAL_VOLUME_1L`（0x0311）在取消静音/设置数字音量后没有写 `IN_VU`（bit9，只写位，读回 0），信号路径仍保持上电默认静音；按 3L 的做法先 `update(..., 0x0200 | vol)` 写 `IN_VU=1` 装载，再清 `IN_VU`。② `drivers/audio/codec/hakios.cs35l40_abox.c` 仅在 `mic_start()` 缓存 `mic_channels`；测试页快速关/开 fd 时 sink 循环看不到 `in_open` 变 0，`mic_live` 保持 true，ABOX 仍按单通道采集，而 `/dev/hakios-mic` 的 `in_channels` 已变 2，`hakios_audio_input_put()` 把单声道复制到左右声道，导致双麦 L/R 完全相同。新增 `mic_active_source`，`follow_mic()` 检测到 source 或通道数变化时先 `mic_stop()` 再 `mic_start()` 重启 WDMA1 采集，双麦走 `hakios_audio_input_put_stereo()` 真左右声道。产物：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl992.tar` 34,140,160 字节 sha256 `a385f77b35542415e479933803eb9e91990171c2a7ca4372a37ac4547ee90c8f`；基底沿用 `dist/boot-beyond1lte-batt-c8-gpu-gl991-base.tar` sha256 `3e3efdc46d1d638368ec6df331ceac4f25242ce8c301a5f4159697e26f783a55`（ramdisk 14,954,496 字节 sha256 `fd197250ca355cf29d260372fc053457990132d55697f3b4a8639358a0405c77`，612 条目，与基底逐字节一致）；kernel 16,921,824 字节 sha256 `1ddfbc9c2c3e943c134feedf833dd418587176cde2421bcd4b80faa43048a516`（33 条已知 warning、0 error）；cmdline 520 字节/519 字符（`backlight=2`、`cp=6` 各 1 次）；XNU 源码无改动，空同步提交。待刷机后在测试页复测主/副/双麦（耳机麦按用户要求暂不测试），确认后清理临时测试页/诊断日志并打 tag。
- **gl992 实机确认与 tag**：用户确认 gl992 刷机后可正常开机，测试页主麦、副麦和双麦均正常（副麦有声音，双麦左右声道不再相同）；耳机麦按用户要求暂不测试。已在两仓补打 `bootable-gl992` tag：主仓库 `6e9f6f7192fd83d9f187a8b1c2c1dbf2da14c896` / XNU `cb8f6f8460fcd2a931c439eccf3b6d31a0f5382d`。
- **gl993（麦克风底层固化清理）**：按固化规则删除全部临时测试代码与诊断日志，保留功能代码。① 删除 `userland/src/mic_ui.m`（SpringBoard 临时测试页）、`userland/src/mic_test.c`（临时命令行工具）、`inject_sb.c` 的 `hakios_mic_test_show()` 钩子、`userland/build.sh` 的 mic_test 编译/安装与 mic_ui 编译/链接（`libhakios.sb.dylib` 恢复原链接参数）；`drivers/audio/hakios.audio.c` 的 strict 打开列表恢复为 mediacenter 原三项（去掉 `/redwood/bin/mic_test`、`/bin/mic_test`、SpringBoard）。② `drivers/audio/codec/hakios.cs35l40_abox.c` 删除临时统计代码（`mic_count`、`mic_frames`、`mic_began_us`、`mic_said_us`、`mic_squares`、`mic_peaks`、`mic_zeroes`、`mic_isqrt`、`mic_source_name`）及启动/停止/首秒统计日志，`mic_follow()` 只做单声道/双声道 PCM 填充与 `hakios_audio_input_put()`/`put_stereo()`，保留源/通道变化时停止并重启 WDMA1 的功能。③ `drivers/audio/codec/hakios.cs47l93.c` 删除 `mic_source_active`、`mic_source_name` 与源切换日志，`apply_mic_source()` 改用静默 `update()` 写 AIF1TX1MIX/AIF1TX2MIX/INPUT_ENABLES，保留 IN4L/IN1L 的 IN_VU 修复及主机/耳机麦配置；`step_mic` 的 INPUT_ENABLES_STATUS 日志恢复原样；`userland/src/audio_plugin.c` 删除 `mic_source_name` 与源设置日志，恢复 `codec_open` 原日志并保留 Bottom/Top/Headset 数据源与 ioctl 同步。产物：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl993.tar` 34,140,160 字节 sha256 `f01eeb665c3ce215765d0a4cd620d0a1973b7b74556d436f81e6170448a81cdf`；基底 `dist/boot-beyond1lte-batt-c8-gpu-gl993-base.tar` 34,119,680 字节 sha256 `faf02e845d98791ef7eb483d550a866d56bcd987ecc18bbcb8ef8be846715391`（从 `gl991-base.tar` 612 条目删除 `/bin/mic_test` 并替换三个库，609 个条目逐字节一致，共 611 条目；ramdisk 14,954,496 字节 sha256 `7e61d78202ce900da8eaf2bfd33eddbb2df75992214785d48cb96a3f7fa612e1`，含 `/sbin/launchd`、`/redwood -> /`、`/tmp -> private/var/tmp`、`/flash`，无 `/bin/mic_test`）；kernel 16,921,304 字节 sha256 `2993cdfaccccc0bdf1dcd8c6436c5c94daaddb2ae1677fda4b2ea6584f24272e`（33 条已知 warning、0 error）；`/lib/libhakios.dylib` 94,584 字节 sha256 `f01d2d74bdaf49492009dc29a7cf8f1d9c5c72f5ad6027b35af260d9f74cee31`（与 gl989 相同）；`/lib/libhakios.sb.dylib` 157,080 字节 sha256 `7e5313ea1bc40b0723692b1dbab7c95363ae83c577c31a9549d9fe1abcf2a137`（恢复 gl989 版，无 mic_ui）；`/lib/HakiosAudio.driver/HakiosAudio` 69,144 字节 sha256 `a14f638256b0e11b37ff9939c7d4c594dfa966cb40bdc254048d7ce0f5443b41`（保留 Bottom/Top/Headset 数据源）；cmdline 520 字节/519 字符（`backlight=2`、`cp=6` 各 1 次，无 `brightness_bridge`）；userland 0 warning/0 error；内核与库 strings 检查无临时 mic UI/诊断日志。待刷机确认 gl993 可开机且主/副/双麦功能保留后再打 `bootable-gl993` tag。
- **gl994（通话听筒/免提三态输出路由）**：按 iPhone 原生行为（普通通话仅顶部听筒，免提仅底部主扬声器，非通话媒体/铃声双扬声器）实现 S10 输出路由。① `xnu-src/xnu-8796.121.2/bsd/sys/hakios.audio.h` 新增 `HAKIOS_OUTPUT_MEDIA`(0)/`HAKIOS_OUTPUT_RECEIVER`(1)/`HAKIOS_OUTPUT_SPEAKER`(2) 与 `hakios_cs35l40_output(uint32_t)` 声明；② `drivers/audio/codec/hakios.cs35l40.c` 保存两颗 CS35L40 就绪状态，`hakios_cs35l40_output()` 在互斥锁内通过 `AMP_OUT_MUTE (0x2024)` 控制 0x40（底部主扬声器，右槽）与 0x41（听筒，左槽）并读回：媒体两片都开、听筒仅 0x41、免提仅 0x40；`setup_one()` 改为 bool 返回；③ `drivers/audio/hakios.audio.c` 新增 `kern.hakios.voice_call` 与 `kern.hakios.voice_speaker` sysctl（`CTLFLAG_RW | CTLFLAG_ANYBODY`）：`voice_call=0` 媒体双扬声器，`voice_call=1` 时 `voice_speaker=0` 仅听筒、`=1` 仅底部主扬声器；驱动未就绪写入失败时回滚并返回 ENXIO；`drivers/core/hakios.stubs.c` 为未编译 CS35L40 的配置加 stub；④ `userland/src/voicd.c` 在通话会话开始写 `voice_speaker=0`、`voice_call=1`（每次通话默认听筒），结束后写 `voice_call=0`（恢复双扬声器）；⑤ `userland/src/inject_call.m` 重写为 callservicesd 的 `TUAudioSystemController` 路由注入库（Receiver + Speaker 路由，`pickRoute:error:` 写 `voice_speaker`，每秒轮询变化刷新 UI；替换 gl959 的 VoIP 权限钩子），`userland/build.sh` 默认 INJECT 增加 `/redwood/lib/libhakios.call.dylib callservicesd`（`/etc/inject.conf` 553 字节）。产物：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl994.tar` 34,140,160 字节 sha256 `7f20ba9f96bf9cb76cc77a1c8567183aadcc3f5db9046971be30bf545ab626dd`；基底 `dist/boot-beyond1lte-batt-c8-gpu-gl994-base.tar` 34,119,680 字节 sha256 `f6d2bd163e14a5355a02ae6102ea149490ce9ab0b70759a2335c5f9bd158dbae`（从 gl993-base 611 条目替换 `/bin/voicd`、`/etc/inject.conf` 并新增 `/lib/libhakios.call.dylib`，其余 609 条目逐字节一致，共 612 条目；ramdisk 14,954,496 字节 sha256 `ca754e74e8001ccbe53cf4fcddea1d11392163dd4b26f2d5402464fde40c7378`）；kernel 16,922,520 字节 sha256 `4c3e94f349a307d88b9c9055521f94aca8cc3253c05b736ca5d496bcad782be8`（33 条已知 warning、0 error）；`/bin/voicd` 249,496 字节 sha256 `c4d4405804cd315b1bde4acf873348e6cdf522f11478f7bcec4209176c00a410`；`/lib/libhakios.call.dylib` 69,248 字节 sha256 `e2b8b7bcf76dcca8470b8bd89726bde2174379705ea63f0259328d082f83d120`；`/etc/inject.conf` 553 字节 sha256 `e8e345d6c9c69c5f87121ef48091a66fa6c522dda12737fd32d4198c9c008e15`；`/lib/libhakios.dylib`、`/lib/libhakios.sb.dylib`、`/lib/HakiosAudio.driver/HakiosAudio` 与 gl993 相同；cmdline 520 字节/519 字符（`backlight=2`、`cp=6` 各 1 次）；userland 0 warning/0 error。保留临时 `[gl994-diag] callservicesd:` 日志（安装及选路）与 `voicd` 路由失败日志用于首次实机排查，确认后清理并固化打 tag。待刷机验证：开机后非通话铃声/音乐仍双扬声器；拨通 10000 默认听筒（顶部）响、底部静音；原生通话界面音频按钮出现 Receiver/Speaker，点 Speaker 仅底部响、听筒静音，点回 iPhone/Receiver 仅听筒响；挂断恢复双扬声器。gl993 仍未实机确认、未打 tag。
- **gl995（修正 CS35L40 静音位，修复 gl994 通话路由不生效）**：gl994 实机反馈通话仍始终双扬声器、点免提也是双扬声器。根因：Cirrus CS35L41 的 `AMP_OUT_MUTE (0x2024)` 静音位是 bit4（`CS35L41_AMP_MUTE_MASK = 0x10`），gl994 错用 bit0（`1u`）作掩码与读回校验；写 bit0 不能静音，读回校验也失败，`hakios_cs35l40_output()` 返回 false，导致 `kern.hakios.voice_call`/`voice_speaker` 写入回滚，硬件始终保持媒体双扬声器；原 `setup_one()` 的解除静音也误写 bit0。修复：`drivers/audio/codec/hakios.cs35l40.c` 新增 `CS35L40_AMP_MUTE 0x00000010u`；`setup_one()` 改为清 bit4 解除静音；`amp_output()` 写/清 bit4 并以 I2C 更新成功为判断（不再用读回值误判）；`hakios_cs35l40_output()` 的三态（MEDIA 双开/RECEIVER 仅听筒 0x41/SPEAKER 仅底部 0x40）逻辑不变。产物：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl995.tar` 34,140,160 字节 sha256 `74295572b493ba1e3d2ec694b30573b90554f5e43a97c9fffb723189d38fc992`；基底沿用 `dist/boot-beyond1lte-batt-c8-gpu-gl994-base.tar` sha256 `f6d2bd163e14a5355a02ae6102ea149490ce9ab0b70759a2335c5f9bd158dbae`（ramdisk 14,954,496 字节 sha256 `ca754e74e8001ccbe53cf4fcddea1d11392163dd4b26f2d5402464fde40c7378`，与基底逐字节一致，root 612 条目：`/etc/inject.conf` 553 字节含 callservicesd、`/bin/voicd` sha256 `c4d44058…`、`/lib/libhakios.call.dylib` sha256 `e2b8b7bc…`）；kernel 16,922,616 字节 sha256 `fc018d91c1b8c5860f394e81e18de4acec3577fa43d3a007173a16d35d88e897`（33 条已知 warning、0 error）；cmdline 520 字节/519 字符（`backlight=2`、`cp=6` 各 1 次）；userland 产物与 gl994 相同；XNU 源码无改动，空同步提交。待刷机验证三态路由：媒体仍双扬声器、拨通默认仅听筒、点 Speaker 仅底部主扬声器、切回仅听筒、挂断恢复双扬声器；确认后清理临时 gl994-diag 日志并打 tag。
- **gl994/gl995 实机确认与 tag**：gl994 刷入可开机但路由未生效（后查明静音位错误）；gl995 修复后用户确认听筒/免提三态切换正常（默认听筒、点免提仅底部、通话路由可用），但听筒存在破音。已补打 `bootable-gl994`（主 `26292981e09114d2f6cb8a126b3c49ba95668863` / XNU `52034b82e4181a7e1ebfd40df67b0d767c8f6d1f`）与 `bootable-gl995`（主 `17109fb1caa88dfe4aa817e8b6bff088fda5b89e` / XNU `23033fc25a4e366a949cdc1416dc0c40a1bc3bec`）tag。
- **gl996（听筒破音：按原厂配置听筒增益/数字音量 + 左声道 200Hz 高通滤波）**：排查原厂固件与驱动：① 原厂 `mixer_paths.xml` 默认启用 CS35L41 DSP1 Protection（`Left/Right DSP1 Firmware=Protection`, `PCM Source=DSP`, `DSP RX2 Source=ASPRX1`），vendor `/firmware` 有 `cs35l40-rcv-dsp1-spk-prot.{wmfw,bin,calib.bin}` 与 `cs35l40-bot-dsp1-spk-prot.*`，听筒/底部调音不同；我们的驱动是 ASPRX1 直通、无 DSP Protection。② 原厂 `mixer_gains.xml`：媒体双扬声器 `Left/Right AMP PCM Gain=17`, `Digital PCM Volume=817`；通话听筒/媒体听筒 `Left AMP PCM Gain=4`，通话 `Digital PCM Volume=789`（-3.5dB）、媒体听筒 `761`（-7dB）；我们的驱动从未写 `AMP_GAIN_CTRL (0x6C04)` 与数字音量（默认 DIG_VOL=0x8000 即 HPF+0dB）。③ `cs35l41_set_dai_fmt()` 中 DSP_A 对应 ASP_FMT=0（I2S 才写 2），确认 SP_FORMAT 0x10100040 为 DSP_A、slot0/1 正确。修复：`hakios.cs35l40.c` 新增 `AMP_GAIN_CTRL` PCM 增益与 `AMP_DIG_VOL_CTRL` 数字音量设置（`amp_volume()`）；`setup_one()` 为听筒 0x41 设置 Analog PCM Gain=4、Digital=0xBE40（-7dB + HPF）；`hakios_cs35l40_output()` 在 RECEIVER 模式用 0xBF20（-3.5dB + HPF），MEDIA/SPEAKER 模式用 0xBE40，底部 0x40 增益暂保持原状；`hakios.cs35l40_abox.c` 的 `fill_period()` 对左声道（slot0 听筒）加两级 200Hz Q15 高通滤波（右声道底部不动）。产物：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl996.tar` 34,140,160 字节 sha256 `caa36e391ff6377564ce84b0f4018b5faca98e6f24202b49791122ed63142273`；基底沿用 `gl994-base.tar` sha256 `f6d2bd163e14a5355a02ae6102ea149490ce9ab0b70759a2335c5f9bd158dbae`（ramdisk `ca754e74…`、612 条目不变）；kernel 16,922,680 字节 sha256 `fe15e153fd0c22245f3a1630818efe96891cc3870b92c8307bbcaaeec9b87257`；logs/build-gl996.log 33 条已知 warning、0 error；XNU 源码无改动，空同步提交。待刷机验证听筒破音是否消失；若仍有破音再考虑移植原厂 CS35L41 DSP Protection 固件或进一步滤波/排查硬件。
- **gl997（移植原厂 CS35L40 HALO DSP Protection 固件，移除软件滤波）**：gl996 实机确认听筒破音消失（用户：“听筒正常了”），但媒体双扬声器时听筒因数字音量 -7dB 叠加两级高通滤波明显偏小，用户要求“直接移植原厂 cs35l40-rcv/bot-dsp1-spk-prot 固件，做滤波声音会很奇怪”。改动：① 新增 `drivers/audio/codec/hakios.cs35l40_fw.h` 内嵌 S10 vendor `/firmware` 固件：`cs35l40_wmfw`（rcv/bot 的 `cs35l40-{rcv,bot}-dsp1-spk-prot.wmfw` 逐字节相同，28,380 字节 sha256 `0b04dd0a628554ebaed5daa28275e5368bcf74dc2c7de5690a0653eb4be0614a`）、`cs35l40_rcv_bin`（`cs35l40-rcv-dsp1-spk-prot.bin` 4,224 字节 sha256 `b763bf179d64c654000a8795c348d3966feca8f3f44c441e6e00f14f61a5cbe1`）、`cs35l40_bot_bin`（`cs35l40-bot-dsp1-spk-prot.bin` 4,216 字节 sha256 `3060abb531e1c79c080429e3edebd6fce7bf38a9688416bdb4a191e96c265d9d`）；`drivers/map` 增加 `audio/codec bsd/dev/hakios.cs35l40_fw.h` 供 `xnu/sync-drivers.sh` 同步到编译树。② `drivers/audio/codec/hakios.cs35l40.c` 移植 `cs_dsp`/`cs35l41` 最小 HALO 加载器：`write_block()` 以 128 字节分块、4 字节寄存器地址+连续 32 位大端寄存器值自动递增写入（同 regmap_raw_write）；`dsp_load_wmfw()` 校验 WMFW v3/核心 4（XM/YM/PM sizes 0xf6c/0x800/0xd00），写 XM_PACKED(0x02000000)、YM_PACKED(0x02C00000)、PM_PACKED(0x03800000) 窗口并跳过 0xf2/0xfe/0xff/0xfc 元数据，再从 XM_UNPACK24(0x02800000) 读回 halo header（core 0x40000、block_rev 0x30000、vendor 2、fw id 0x400a4、ver 1、n_algs 1）与算法 0xcd（ver 0x00120000、xm_base 0x83/size 0x93、ym_base 9/size 0x7f0）；`dsp_load_bin()` 解析 WMDR v1，跳过 0xfe00/0xff00/0xfc00，按算法 YM base 写 type 0x0006（YM_UNPACK24，base 0x03400000+ym_base*4+offset）与 type 0x0012（YM_PACKED，((0x02C00000+ym_base*3)&~3)+offset）；`dsp_write_cal()` 按原厂 `wm_halo_apply_calibration()` 在启动前写 CSPL 校准控制 CAL_R=8392、CAL_STATUS=1、CAL_CHECKSUM=8393（XM_UNPACK24 地址 0x02800224/0x0280022C/0x02800230）；`dsp_lock_memory()` 写 23 项 HALO MPU 配置（0x5555/0xAAAA 解锁、20 项 XMEM/YMEM/WINDOW/XREG/YREG 权限 0xFFFFFFFF、锁定 0）；`dsp_start()` 将 8 路 RX/8 路 TX 速率寄存器写 1（48kHz），使能 `DSP1_CCM_CORE_CTRL(0x02BC1000)` bit0，轮询 `DSP_MBOX_2(0x00013004)` 为 RUNNING(0)/PAUSED(1)，向 `DSP_VIRT1_MBOX_1(0x00013020)` 写 RESUME(2) 并等 RUNNING(0)；`dsp_boot()` 先写 CCM_CORE_CTRL=0、RX2_SRC=ASPRX1、RX5=VPMON(0x28)、RX6=CLASSH(0x21)、RX7=TEMPMON(0x3A)、RX8=RSVD(0x3B)，加载/启动成功后写 `DAC_PCM1_SRC(0x00004C00)=DSP(0x32)`，失败则回退 `DAC_PCM1_SRC=ASP(0x08)` 并关闭 DSP 核。③ `errata_a0` 按原厂 A0 errata 补齐 VIMON_SPKMON_RESYNC(0x4100)=0、0x4310=0、VPVBST_FS_SEL(0x4400)=0、DSP1_XM/YM_ACCEL_PL0_PRI=0、PWR_CTRL2=0、AMP_GAIN_CTRL=0、ASP_TX3/4_SRC=0。④ `setup_one()` 在打开功放前调用 `dsp_boot()`，成功后按原厂 `mixer_gains.xml` 初始化双功放 Analog PCM Gain=17、Digital PCM Volume=817（0 dB+HPF，寄存器 0x8000）；`hakios_cs35l40_output()` 在两颗 DSP 均运行时按原厂增益：MEDIA 两颗 17/0x8000、RECEIVER 听筒 4/0xBF20、SPEAKER 底部 17/0x8000；任一 DSP 未运行时回退 gl996 听筒 4/0xBE40 保守音量（不再做软件滤波）。⑤ `hakios.cs35l40_abox.c` 删除 gl996 左声道两级 200Hz 高通滤波（恢复 gl995 逐字节一致）。产物：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl997.tar` 34,191,360 字节 sha256 `a6f1609eded55a84e31dd1aeebf0bc2e6f39301f5f9491451fe28167de34b58c`；基底沿用 `gl994-base.tar` sha256 `f6d2bd163e14a5355a02ae6102ea149490ce9ab0b70759a2335c5f9bd158dbae`（ramdisk `ca754e74…`、612 条目不变）；kernel 16,972,248 字节 sha256 `c2d203939b9bb74aa9613ea90c8c8bb0d6e9e362cb51376feb4122e0dac72926`；logs/build-gl997.log 33 条已知 warning、0 error；新增 `archive/verify_gl997.py` 验证通过；临时 DSP 诊断 `say` 日志保留待实测确认；XNU 源码无改动，空同步提交。待刷机验证听筒破音消失且媒体双扬声器音量与原厂一致；若 DSP 启动失败可按串口日志排查。
- **gl998（按原厂 S10 驱动修正 DSP 启动顺序、校准/OTP trim、ASP_CONTROL4 与噪声门）**：抓取 `logs/usb-console-gl997.txt` 确认两颗功放 DSP 固件实际加载并启动：`1777:cs35l40: the bottom speaker (right): DSP protection running: alg cd/00000083/00000009 cal 00000001/000020c9 mbox 00000000 ccm 00000001 clk 00000003 sysid 68616c6f`、`1994:cs35l40: the receiver (left): DSP protection running: alg cd/00000083/00000009 cal 00000001/000020c9 mbox 00000000 ccm 00000001 clk 00000003 sysid 68616c6f`，且 `PCM1_SRC 00000032`；但用户实测双扬声器听筒仍破音（调小音量同样）。对照原厂 Exynos9820 `cs35l41.c`/`wm_adsp.c`/`cirrus-cal.c` 发现 gl997 与量产驱动有差异：① 原厂校准默认 `CAL_RDC=8580`、`CAL_AMBIENT=23`、`CAL_STATUS=1`、`CAL_CHECKSUM=8581`，且在 DSP 核启动之后写入；gl997 写的是 `8392/1/8393` 且未写 `CAL_AMBIENT`（运行值为 0），并在启动 DSP 前写。② 原厂 probe 执行 `cs35l41_otp_unpack()` 读取 OTPID 与 `OTP_MEM0..31` 按 `otp_map_1/2` 展开 trim，保存 `OTP_TRIM_30/31`，路由 DSP 时用 `cs35l41_cap_trim(false)`（解锁 test key 写入 `spk_3_trim/spk_4_trim`）；gl997 完全未做 OTP unpack/cap trim。③ 原厂 S10 DTS `cirrus,use-fsync-errata` 会写 `ASP_CONTROL4 (0x4854)=0x01010000`、`VIMON_SPKMON_RESYNC=0`、`0x4310=0`、`VPVBST_FS_SEL=0`；gl997 漏了 `ASP_CONTROL4`。④ 原厂在 `GLOBAL_EN` 之后发 `CSPL_MBOX_CMD_RESUME` 并轮询 `IRQ1_STATUS2` bit21 固件 ACK（之前清 `IRQ2_STATUS2`/`IRQ1_STATUS2` 粘滞位、操作 `IRQ2_MASK2` bit20）再确认 `CSPL_MBOX_STS=0`；gl997 启动核前就发了 RESUME 且未验 ACK。⑤ 原厂 DTS 噪声门 `hw-ng-select=0x3F, delay=2, threshold=6` → `NG_CFG=0x3F26`，并打开 `MIXER_NGATE_CH1/CH2_CFG` 的 DSP noise gate（enable+delay 2+threshold 6）；gl997 为 `0x3F66` 且未写 MIXER_NGATE。改动：新增 `drivers/audio/codec/hakios.cs35l40_otp.h`（从原厂 exynos9820 `cs35l41-tables.c` 的 `otp_map_1/2` 生成 99 项打包表），`drivers/map` 增加同步项；`hakios.cs35l40.c` 新增 `otp_unpack()`（test key 解锁→读 OTPID+32 word→校验 header `0x1500/0x300`→按位展开写 trim→保存 TRIM_30/31）、`cap_trim_dsp()`；errata_a0 改为原厂 A0+fsync 完整序列（保留原 0x3854/OTP_TRIM_30/0x3014/BSTCVRT_DCM_CTRL/0x54/IRQ_DB3，补 VIMON resync/0x4310/VPVBST_FS_SEL/DSP accel pri/`ASP_CONTROL4=0x01010000`，移除不适用的 B2-only PWR_CTRL2/AMP_GAIN/ASP_TX 清零）；`setup_one()` 在 A0 errata 后执行 OTP unpack 并保存 trims，`NG_CFG=0x3F26`、`MIXER_NGATE_CH1/2_CFG=0x00010206`；DSP 流程改为：加载 wmfw/bin → 写 8 RX/8 TX 速率 → MPU → 使能 DSP 核 → 写 `CAL_RDC=8580/CAL_AMBIENT=23/CAL_STATUS=1/CAL_CHECKSUM=8581` 并读回 → `cap_trim_dsp()` → `PCM1_SRC=DSP`；开启功放时先 `GLOBAL_EN`，再 `cspl_resume()`（`IRQ1_STATUS2` bit21 ACK + `MBOX_2=0` 校验），再 `BST_EN/AMP_EN`/解除静音/原厂增益；保留临时诊断日志：OTP id/trim、CAL 读回、YM 系数读回校验（word11=0x54f、packed k0/k100/k130(rcv 0xffff52/bot 0x74)/k1355 与 tail 0x6/0xffffff/0）、`CSPL_ENABLE/CSPL_STATE/HALO_STATE/MBOX`。产物：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl998.tar` 34,191,360 字节 sha256 `8f325d376ebc4854e035e31ae0cd3ce898a20c1eb18f917d26617a6c6e11f313`；基底沿用 `gl994-base.tar` sha256 `f6d2bd163e14a5355a02ae6102ea149490ce9ab0b70759a2335c5f9bd158dbae`（ramdisk `ca754e74…`，612 条目不变）；kernel 16,972,472 字节 sha256 `019a9421fd7fe20b5d3a8e672632511d9e57eb5b452e37ae35769d4d8c2671a2`；logs/build-gl998.log 33 条已知 warning、0 error；新增 `archive/verify_gl998.py` 验证通过；XNU 源码无改动，空同步提交。gl998 未实机确认，不打 tag；临时诊断日志待确认后清理。
- **gl999（修正 DSP 路径：`DAC_PCM1_SRC` 在 CSPL RESUME 前后被清 0）**：抓取 `logs/usb-console-gl998.txt` 确认 gl998 的 OTP unpack（两颗 OTP id 3，`TRIM_30 9091a1c8 / TRIM_31 00004803`）、YM 系数读回校验（`YM check OK: word11 54f(54f) k0 4 k100 8 k130 74(74) k1355 a tail 6/ffffff/0`，听筒 `k130 ffff52(ffff52)`）、CAL（`CAL RDC 8580 ambient 23 status 1 checksum 8581`）、CSPL 状态（`CSPL_ENABLE 00000001 STATE 00000000 HALO_STATE 00000002 MBOX 00000000`）和 mailbox ACK（`CSPL RESUME ack yes (IRQ1_STATUS2 05300000), MBOX status 00000000`）均正常，但最终读回 `PCM1_SRC 00000000`（gl997 为 `00000032`），说明 gl998 在 `cspl_resume()` 之前写的 `DAC_PCM1_SRC=DSP(0x32)` 未保持，DAC 未确认从 DSP 取音源，因此 gl998 不能验证保护 DSP 作用于音频；另 `PWR_CTRL2` 为 `00003321`（比 gl997 多 `0x3300` 的 VMON/IMON/VPMON/VBSTMON ADC 使能位，属复位/启动默认或 DAPM 使能，不影响结论）。gl999 改动：① `dsp_boot()` 按原厂 `cs35l41_pcm_source_event` 顺序，先写 `DAC_PCM1_SRC=PCM_SRC_DSP` 并读回（`pcm_set`），再执行 `cap_trim_dsp()` 并读回（`pcm_cap`），在 `DSP prepared` 日志中打印；② `setup_one()` 在 `GLOBAL_EN` + `cspl_resume()` 后读回并打印 `after RESUME PCM1_SRC`；在 `amp_volume()` 完成后重新写 `DAC_PCM1_SRC=PCM_SRC_DSP` 并读回打印 `rewrote route after amp on: PCM1_SRC`，确保最终寄存器为 0x32；其余 OTP/CAL/YM/CSPL 不变。产物：镜像 `dist/boot-beyond1lte-batt-c8-gpu-gl999.tar` 34,191,360 字节 sha256 `aeeec0b59e8eeddacf16ab0c450f4aeac5824f7e55277c71219d2c4b7ca833d9`；基底 `gl994-base.tar` sha256 `f6d2bd163e14a5355a02ae6102ea149490ce9ab0b70759a2335c5f9bd158dbae`（ramdisk `ca754e74…`，612 条目不变）；kernel 16,972,472 字节 sha256 `4c34e3a8dce90b691f35efb51f40d0a286bb4e3f00b5faed1377d696d251e167`；logs/build-gl999.log 33 条已知 warning、0 error；新增 `archive/verify_gl999.py`；XNU 源码无改动，空同步提交。gl999 未实机确认，不打 tag；临时诊断日志待确认后清理。
