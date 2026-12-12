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
