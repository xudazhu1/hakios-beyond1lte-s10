/*
 * The Samsung Exynos 9820 (S5E9820): its blocks, each number with the source named in soc.conf. Compile-tested at most; never booted.
 * Only numbers the sources give; a driver whose numbers are not all here is not built for this SoC (tools/soc-check.py).
 *
 * B  LineageOS/android_kernel_samsung_exynos9820@a412cfaf86b9 arch/arm64/boot/dts/exynos/exynos9820.dts
 * M  same tree, exynos9820-mali_common.dtsi and exynos9820-mfc.dtsi
 * D  same tree, drivers/video/fbdev/exynos/dpu20/cal_9820/regs-decon.h
 */
#ifndef _SYS_HAKIOS_EXYNOS9820_SOC_H_
#define _SYS_HAKIOS_EXYNOS9820_SOC_H_

/* The SoC */
#define EXYNOS_SOC_BASE_PA                    0x10000000UL   /* B */
#define EXYNOS_CHIPID_PA                      0x10000000UL   /* B */
#define EXYNOS_PRODUCT_ID                     0xE9820000u    /* B: include/linux/soc/samsung/exynos-soc.h */
#define EXYNOS_PMU_PA                         0x15860000UL   /* B */

/* Interrupts, timer, watchdog */
#define EXYNOS_GIC_DIST_PA                    0x10101000UL   /* B: GIC-400 */
#define EXYNOS_GIC_CPU_PA                     0x10102000UL   /* B */
#define EXYNOS_MCT_PA                         0x10040000UL   /* B */
#define EXYNOS_WDT_CL0_PA                     0x10050000UL   /* B */
#define EXYNOS_WDT_CL1_PA                     0x10060000UL   /* B */

/* The power processor */
#define EXYNOS_APM_MBOX_PA                    0x15900000UL   /* B */
#define EXYNOS_APM_SRAM_PA                    0x02039000UL   /* B */
#define EXYNOS_ACPM_SRAM_SIZE                 0x30000        /* B */
#define EXYNOS_ACPM_SRAM_FIRST                0x3000         /* guess: the 9810's */
#define EXYNOS_ACPM_INITDATA                  0x7000         /* B */
#define EXYNOS_ACPM_FVMAP_OFFSET              0xA400         /* B */

/* UFS */
#define EXYNOS_UFS_HCI_PA                     0x13D60000UL   /* B */
#define EXYNOS_UFS_VS_PA                      0x13D61100UL   /* B */
#define EXYNOS_UFS_UNIPRO_PA                  0x13D50000UL   /* B */
#define EXYNOS_UFS_PMA_PA                     0x13D64000UL   /* B */
#define EXYNOS_UFS_PMU_PHY_PA                 0x15860724UL   /* B: PMU UFS_PHY_CONTROL (PMU + 0x724) */
#define EXYNOS_UFS_SYSREG_COH_PA              0x13C10700UL   /* B */
#define EXYNOS_UFS_EXY_SYSREG_COH_BITS        0xC00000u      /* B */

/* USB */
#define EXYNOS_USB_DWC3_PA                    0x10C00000UL   /* B */
#define EXYNOS_USB_CON_PA                     0x10B00000UL   /* B: USB 3.1/2.0 PHY (USBCON) */
#define EXYNOS_USB_PMU_USB_PHY                0x072Cu        /* B: PMU + 0x72C, bit 0 out of isolation */
#define EXYNOS_USB_PMU_USB_DP_PHY             0x0704u        /* B: DP/SuperSpeed PHY, left alone */
#define EXYNOS_CMU_TOP_PA                     0x1A240000UL   /* B: CMU_CMU, where PLL_G3D is (+0x140) */
#define EXYNOS_CMU_FSYS0_PA                   0x10A00000UL   /* B: CMU_FSYS0A */
#define EXYNOS_USB_TOP_MUX_USB30DRD           0x1054u        /* B: CLKCMU_FSYS0A_USB31DRD */
#define EXYNOS_USB_TOP_DIV_USB30DRD           0x1848u
#define EXYNOS_USB_TOP_GATE_USB30DRD          0x2064u
#define EXYNOS_USB_FSYS0_USER_MUX             0x0120u        /* B: FSYS0A PLL_CON0 user mux */
#define EXYNOS_USB_FSYS0_REFCLK_GATE          0x2028u        /* B: USBDPPHY REF_SOC_PLL gate */
#define EXYNOS_USB_FSYS0_QCH_CTRL             0x302Cu        /* B: USB31DRD QCH SLV_CTRL */
#define EXYNOS_USB_FSYS0_QCH_LINK             0x3030u        /* B: USB31DRD QCH SLV_LINK */
#define EXYNOS_USB_FSYS0_QCH_DPPHY            0x3020u        /* B: USB31DRD QCH APB (DP/SS unused) */
#define EXYNOS_USB_FSYS0_QCH_PCS              0x3028u        /* B: USB31DRD QCH PCS */
#define EXYNOS_USB_ANDROID_TOP_MUX            1u              /* B: PLL_SHARED0_DIV4 */
#define EXYNOS_USB_ANDROID_TOP_DIV            7u              /* B: as Android leaves USB31DRD */

/* PERIC0: the touch screen's HSI2C (USI03) and its pins */
#define EXYNOS_GPIO_PERIC0_PA                 0x10430000UL   /* B */
#define EXYNOS_GPIO_ALIVE_PA                  0x15850000UL   /* B */
/* (hakios, metal 379) the ALIVE block's banks for the keys, from Samsung's own pinctrl for this SoC
 * (pinctrl-exynos-arm64.c, exynos9820_pin_banks0): gpa0 +0x000, gpa1 +0x020, gpa2 +0x040, gpa3 +0x060.
 * The S9's values were +0x020 and +0x060, which on the S10 are gpa1 and gpa3 -- the driver read the
 * wrong banks, which is why no key ever responded. CON +0, DAT +4, PUD +8.
 */
#define EXYNOS_KEYS_BANK_GPA0                 0x000
#define EXYNOS_KEYS_BANK_GPA2                 0x040
#define EXYNOS_CMU_PERIC0_PA                  0x10400000UL   /* B */
/* USI01, the SPI the Madera codec sits on (spi@10470000, spi2 in this device tree: gpp0-4..7, function 2).
 * The 9810's numbers are NOT this SoC's: on the 9820 CMU_PERIC0's USI01 registers are at other offsets, and
 * reading the 9810's there is the SError that took 532 down. The values below are the 9820's, from Samsung's
 * own clock tables (drivers/soc/samsung/cal-if/exynos9820/cmucal-sfr.c: SFR(CLK_CON_GAT_GOUT_BLK_PERIC0_UID_
 * RSTNSYNC_CLK_PERIC0_USI01_USI_IPCLKPORT_CLK, 0x2030), _USI01_USI_IPCLKPORT_IPCLK 0x207c, _PCLK 0x2080,
 * QCH_CON_USI01_USI_QCH 0x302c, DIV_CLK_PERIC0_USI01_USI 0x1808, PLL_CON0_MUX_CLKCMU_PERIC0_USI01_USI_USER
 * 0x1a0; CMU_PERIC0 is a 0x8000 block at 0x10400000). The mode word: the 9820 keeps the USI mode registers
 * in their own block at 0x10421000 (the touch screen's USI03 is 0x1042101C and works), so USI01 is
 * 0x1042100C -- the same +0x100C the 9810 has, on the 9820's block. */
#define EXYNOS_PERIC0_USI01_MODE_PA           0x1042100CUL   /* B */
#define EXYNOS_PERIC0_USI01_SPI_PA            0x10470000UL   /* B */
#define EXYNOS_PERIC0_USI01_GATE0             0x2030u        /* B: RSTNSYNC_CLK_PERIC0_USI01_USI */
#define EXYNOS_PERIC0_USI01_GATE1             0x207Cu        /* B: USI01_USI IPCLK */
#define EXYNOS_PERIC0_USI01_GATE2             0x2080u        /* B: USI01_USI PCLK */
#define EXYNOS_PERIC0_USI01_GATE3             0x2074u        /* B: USI01_I2C IPCLK (unused; kept in the initializer) */
#define EXYNOS_PERIC0_USI01_NGATES            3
#define EXYNOS_PERIC0_USI01_QCH               0x302Cu        /* B: QCH_CON_USI01_USI_QCH */
#define EXYNOS_PERIC0_USI01_DIV               0x1808u        /* B: DIV_CLK_PERIC0_USI01_USI [3:0], busy bit 16 */
#define EXYNOS_PERIC0_USI01_MUX               0x01A0u        /* B: PLL_CON0_MUX_CLKCMU_PERIC0_USI01_USI_USER */
#define EXYNOS_PERIC0_USI03_MODE_PA           0x1042101CUL   /* B: usi_3's mode word */
#define EXYNOS_PERIC0_USI03_HSI2C_PA          0x104B0000UL   /* B: hsi2c_10 */
#define EXYNOS_PERIC0_USI03_GATE0             0x2038u        /* B: RSTNSYNC_CLK_PERIC0_USI03_USI */
#define EXYNOS_PERIC0_USI03_GATE1             0x209Cu        /* B: USI03_USI IPCLK */
#define EXYNOS_PERIC0_USI03_GATE2             0x20A0u        /* B: USI03_USI PCLK */
#define EXYNOS_PERIC0_USI03_GATE3             0x2094u        /* B: USI03_I2C IPCLK (unused; kept in the initializer) */
#define EXYNOS_PERIC0_USI03_NGATES            3
#define EXYNOS_PERIC0_USI03_QCH               0x303Cu        /* B: QCH_CON_USI03_USI_QCH */
#define EXYNOS_PERIC0_USI03_DIV               0x1810u
#define EXYNOS_PERIC0_USI03_MUX               0x01E0u

/* PERIC1: the speaker amplifiers' HSI2C (USI17, hsi2c@109A0000) and their pins (the S10's device tree:
 * hsi2c@109A0000, cs35l40@40/@41; the clock IDs are include/dt-bindings/clock/exynos9820.h's GATE_USI17_I2C
 * (530+40) and DOUT_CLK_PERIC1_USI_I2C (530+43), and the offsets are Samsung's cmucal-sfr.c for this SoC). */
#define EXYNOS_GPIO_PERIC1_PA                 0x10830000UL
#define EXYNOS_CMU_PERIC1_PA                  0x10800000UL
#define EXYNOS_PERIC1_USI17_MODE_PA           0x1082102CUL   /* usi@1082102c, "i2c" */
#define EXYNOS_PERIC1_USI17_HSI2C_PA          0x109A0000UL   /* hsi2c@109A0000 (hsi2c38) */
#define EXYNOS_PERIC1_USI17_GATE0             0x2084u        /* RSTNSYNC_CLK_PERIC1_USI17_USI */
#define EXYNOS_PERIC1_USI17_GATE1             0x2110u        /* USI17_I2C IPCLK */
#define EXYNOS_PERIC1_USI17_GATE2             0x2114u        /* USI17_I2C PCLK */
#define EXYNOS_PERIC1_USI17_GATE3             0x2118u        /* USI17_USI IPCLK (unused) */
#define EXYNOS_PERIC1_USI17_NGATES            3
#define EXYNOS_PERIC1_USI17_QCH               0x3074u        /* QCH_CON_USI17_I2C_QCH */
#define EXYNOS_PERIC1_USI17_DIV               0x1834u        /* DIV_CLK_PERIC1_USI17_USI [3:0] */
#define EXYNOS_PERIC1_USI17_MUX               0x02C0u        /* PLL_CON0_MUX_CLKCMU_PERIC1_USI17_USI_USER */
#define EXYNOS_GPIO_PERIC1_GPH0               0x0E0u         /* the bank of SCL (pin 6) and SDA (pin 7) */
#define EXYNOS_GPIO_PERIC1_GPH1               0x100u         /* the bank of the two reset lines (pins 1, 2) */

/* PERIC1's USI10 (hsi2c_24, hsi2c@10920000): the camera/flash sub-PMIC S2MPB02 at 0x59
 * (beyond1lte_kor_26.dts fragment@74 -> hsi2c_24; dt-exynos9820.dts: usi_10 = /usi@10821038,
 * hsi2c24-bus = gpp6-0/1 func 2; cmucal-sfr.c: RSTNSYNC +0x2078, IPCLK +0x20E8, PCLK +0x20EC,
 * QCH +0x3060, DIV +0x1828, MUX +0x0260). */
#define EXYNOS_PERIC1_USI10_MODE_PA           0x10821038UL
#define EXYNOS_PERIC1_USI10_HSI2C0_PA         0x10920000UL
#define EXYNOS_PERIC1_USI10_GATE0             0x2078u
#define EXYNOS_PERIC1_USI10_GATE1             0x20E8u
#define EXYNOS_PERIC1_USI10_GATE2             0x20ECu
#define EXYNOS_PERIC1_USI10_QCH               0x3060u
#define EXYNOS_PERIC1_USI10_DIV               0x1828u
#define EXYNOS_PERIC1_USI10_MUX               0x0260u

/* PERIC1's USI16: the GNSS hub's SPI (spi@10970000), and the chip's handshake pins on ALIVE and PERIC0.
 *   the bus     the S10's device tree (beyond1lte_kor_26.dts, fragment@2: target spi_17, BCM4773@0 with
 *               spi-max-frequency 25 MHz, spi-cpol, spi-cpha; spi17-bus gph0-0..2 and spi17-cs-func gph0-3,
 *               function 2). Its clocks, from Samsung's cmucal-sfr.c and exynos9820.h: GATE_USI16_USI is
 *               (530 + 39): RSTNSYNC +0x2080, IPCLK +0x2108, PCLK +0x210c; DOUT_CLK_PERIC1_USI16_USI
 *               (530 + 55) is DIV +0x1830; UMUX_CLKCMU_PERIC1_USI16_USI (530 + 14) is MUX +0x2a0;
 *               QCH_CON_USI16_USI_QCH +0x3070. The mode word is usi@10821028 (usi_v2_mode "spi": 2).
 *   the chip    ssp-gps-pwr-en gpg0-2 (output), ssp-host-req gpa1-7 (EINTW, the chip's interrupt to the AP),
 *               ssp-mcu-req gpg4-1 (output), ssp-mcu-resp gpg4-2 (input), ssp-batch-wake-irq gpa0-5 (output,
 *               high = AP awake), ssp-shub-int gpa4-0 (EINTW). Banks, from exynos9820_pin_banks0/5/6:
 *               ALIVE 0x15850000 gpa0 +0x000 gpa1 +0x020 gpa4 +0x080; PERIC0 0x10430000 gpg0 +0x080
 *               gpg4 +0x0e0; PERIC1 0x10830000 gph0 +0x0e0. CON +0, DAT +4, PUD +8, DRV +0xc; four bits a
 *               pin in CON, two in PUD and DRV.
 *   the supply  the hub's vdd_mcu_1p8 is the S2MPS19's LDO21M (the overlay's regulator-name "vdd_mcu_1p8",
 *               pin LDO21M, 1.8 V, regulator-always-on); the GPS half's own enable is gpg0-2.
 * Sources: Samsung's GPL drivers/sensorhub/brcm (ssp_dev.c, bbdpl/bcm_gps_spi.c), read for the facts. */
#define EXYNOS_GPIO_PERIC0_GPG0               0x080u
#define EXYNOS_GPIO_PERIC0_GPG4               0x0E0u
#define EXYNOS_GPIO_ALIVE_GPA0                0x000u
#define EXYNOS_GPIO_ALIVE_GPA1                0x020u
#define EXYNOS_GPIO_ALIVE_GPA4                0x080u
#define EXYNOS_PERIC1_USI16_MODE_PA           0x10821048UL   /* usi@10821048, the label usi_16 (the overlay's
                                                               * fragment@61 target); NOT usi@10821028, which is the
                                                               * alias usi16 but the SoC's hardware USI_8 */
#define EXYNOS_PERIC1_USI16_SPI_PA            0x10970000UL   /* spi@10970000 (spi17) */
#define EXYNOS_PERIC1_USI16_GATE0             0x2080u        /* RSTNSYNC_CLK_PERIC1_USI16_USI */
#define EXYNOS_PERIC1_USI16_GATE1             0x2108u        /* USI16_USI IPCLK */
#define EXYNOS_PERIC1_USI16_GATE2             0x210Cu        /* USI16_USI PCLK */
#define EXYNOS_PERIC1_USI16_NGATES            3
#define EXYNOS_PERIC1_USI16_QCH               0x3070u        /* QCH_CON_USI16_USI_QCH */
#define EXYNOS_PERIC1_USI16_DIV               0x1830u        /* DIV_CLK_PERIC1_USI16_USI [3:0] */
#define EXYNOS_PERIC1_USI16_MUX               0x02A0u        /* PLL_CON0_MUX_CLKCMU_PERIC1_USI16_USI_USER */
#define EXYNOS_GPS_SPI_PINS                   (EXYNOS_GPIO_PERIC1_PA + EXYNOS_GPIO_PERIC1_GPH0)
/* CMGP: the battery's MAX77705 (USI_CMGP03's I2C at hsi2c bus 45) and the battery's thermistor (the CMGP ADC) */
#define EXYNOS_CMU_CMGP_PA                    0x15C00000UL   /* (to be confirmed on this SoC) */
#define EXYNOS_CMGP_USI03_MODE_PA             0x15C22030UL   /* B: usi_03_cmgp, "i2c" */
#define EXYNOS_CMGP_USI03_HSI2C_PA            0x15D60000UL   /* B: the controller Mu's UsiLib pairs with 0x15C22030 */
#define EXYNOS_ADC_PA                         0x15C40000UL   /* B: adc@15C40000, the battery's thermistor on channel 4 */        /* B: PLL_CON0_MUX_CLKCMU_PERIC0_USI03_USI_USER */
#define EXYNOS_CMU_APM_PA                     0x15800000UL   /* B: CMU_APM, the CMGP bus's own gate */
#define EXYNOS_CMGP_USI03_GATES               { 0x2088u, 0x208Cu, 0x205Cu }   /* B: IPCLK, PCLK, RSTNSYNC (SYSREG: secure) */
#define EXYNOS_CMGP_USI03_NGATES              3
#define EXYNOS_CMGP_USI03_QCH                 0x304Cu
#define EXYNOS_CMGP_USI03_DIV                 0x1824u
#define EXYNOS_CMGP_USI03_MUX                 0x1020u
#define EXYNOS_CMGP_ADC_GATES                 { 0x2004u, 0x2008u }           /* B: ADC_CMGP PCLK S0, S1 */
#define EXYNOS_CMGP_ADC_QCH                   { 0x3008u, 0x300Cu }
#define EXYNOS_CMGP_APM_BUS_GATE              0x200Cu                        /* B: in CMU_APM */

/*
 * Bluetooth: the S10's BT is the same Samsung bcm43xx shape as the S9's, but on its own lines --
 * UART_BT at the same address, BT_EN on a SoC pin (CMGP gpm8-0) rather than the S9's PCAL6524
 * expander, and not one clock gate but three (cmucal-sfr.c: PCLK +0x209C, RSTNSYNC +0x2020,
 * IPCLK +0x2098, QCH +0x3038; DIV +0x1814 and the user MUX +0x1C0 as on the S9).
 * The bluetooth node of exynos9820-beyond1lte_eur_open_26.dts: gpios = <&gpm8 0>, <&gpg2 0>,
 * <&gpa2 3>; pinctrl@15C30000 is CMGP, pinctrl@10430000 PERIC0, pinctrl@15850000 ALIVE.
 */
#define EXYNOS_UART_BT_PA                     0x10840000UL   /* B: serial_1, USI_PERIC1_UART_BT */
#define EXYNOS_CMU_PERIC1_PA                  0x10800000UL   /* B: cmucal-sfr.c SFR_BLOCK(CMU_PERIC1, 0x10800000, 0x8000) */
#define EXYNOS_GPIO_PERIC1_PA                 0x10830000UL   /* B: pinctrl@10830000 */
#define EXYNOS_GPIO_CMGP_PA                   0x15C30000UL   /* B: pinctrl@15C30000, BT_EN is gpm8-0 here */
#define EXYNOS_BT_EN_BANK                     0x100          /* B: exynos9820_pin_banks2, gpm8 at 0x100 */
#define EXYNOS_BT_EN_PIN                      0
#define EXYNOS_PERIC1_UART_BT_PCLK            0x209Cu        /* B: CLK_CON_GAT_GOUT_..._UART_BT_IPCLKPORT_PCLK */
#define EXYNOS_PERIC1_UART_BT_RSTNSYNC        0x2020u        /* B: ...RSTNSYNC_CLK_PERIC1_UART_BT... */
#define EXYNOS_PERIC1_UART_BT_IPCLK           0x2098u        /* B: ...UART_BT_IPCLKPORT_IPCLK */
#define EXYNOS_PERIC1_UART_BT_QCH             0x3038u        /* B: QCH_CON_UART_BT_QCH */
#define EXYNOS_PERIC1_UART_BT_DIV             0x1814u        /* B: CLK_CON_DIV_DIV_CLK_PERIC1_UART_BT */
#define EXYNOS_PERIC1_UART_BT_MUX             0x1C0u         /* B: PLL_CON0_MUX_CLKCMU_PERIC1_UART_BT_USER */
#define EXYNOS_PWM_PA                         0x10510000UL   /* B: pwm@10510000 (the haptic motor) */
#define EXYNOS_PWM_GATE                       0x2020u        /* B: CLK_CON_GAT_GOUT_BLK_PERIC0_UID_PWM_IPCLKPORT_I_PCLK_S0 */
#define EXYNOS_PWM_QCH                        0x3014u        /* B: QCH_CON_PWM_QCH */

/*
 * PCIe (Wi-Fi): the Exynos 9820's controller, channel 0, and the BCM4375 behind it (exynos9820.dts
 * pcie_0@13ED0000). Its compatible is "samsung,exynos-pcie", which is pcie-exynos-host-v0.c, so the
 * register layout is the S9's v0 one: LTSSM at ELBI+0x02C, the link state at +0x074, the PM state at
 * +0x088, QCH at +0x2C8, the resets at +0x1D0/+0x288/+0x28C/+0x290. The "v1" driver is pcie_1, the modem.
 */
#define EXYNOS_CMU_FSYS1_PA                   0x13C00000UL   /* B */
#define EXYNOS_SYSREG_FSYS1_PA                0x13C11000UL   /* B: pcie_0's sysreg 0x13C11044 */
#define EXYNOS_PCIE_ELBI_PA                   0x13ED0000UL   /* B */
#define EXYNOS_PCIE_PHY_PA                    0x13EF0000UL   /* B */
#define EXYNOS_PCIE_PCS_PA                    0x13EE0000UL   /* B */
#define EXYNOS_PCIE_DBI_PA                    0x13F00000UL   /* B */
#define EXYNOS_PCIE_CFG_PA                    0x14FFE000UL   /* B */
#define EXYNOS_PCIE_MEM_PA                    0x14000000UL   /* B: ranges, 0xFF0000 */
#define EXYNOS_PCIE_IA_PA                     0x13EC0000UL   /* B */
#define EXYNOS_PCIE_PMU_PCIE_PHY_CONTROL      0x71C          /* B: PMU + 0x71C, bit 0 = the PHY out of isolation */
#define EXYNOS_PCIE_PMU_WAKEUP_MASK           0x610          /* B */
#define EXYNOS_PCIE_GATE_SYSMMU               0x2098         /* B: SYSMMU_PCIE's gate in CMU_FSYS1 */
/* the touch screen supplies in the S2MPS19: tsp_io (LDO19, 1.8 V) and tsp_avdd (LDO27, 3.0 V) */
#define EXYNOS_TOUCH_LDO_DVDD                 0x58u         /* B: S2MPS19_PMIC_REG_L19CTRL */
#define EXYNOS_TOUCH_LDO_AVDD                 0x60u         /* B: S2MPS19_PMIC_REG_L27CTRL */

/* Display */
#define EXYNOS_DECON_PA                       0x19030000UL   /* B */
#define EXYNOS_DPP_PA                         0x19020000UL   /* B */
#define EXYNOS_DPU_DMA_PA                     0x19070000UL   /* B */
#define EXYNOS_DSIM0_PA                       0x19080000UL   /* B */

/* The G3D, a Mali-G76 MP12: its power domain, its PLL and its clock, from Samsung's flexpmu_cal_local_exynos9820.h and
   cmucal-sfr.c (SFR_BLOCK(CMU_G3D, 0x18400000), PLL_G3D in CMU_CMU at +0x140, lock time at +0x8). The pd node's reg
   0x15862100 is the EMBEDDED_G3D_CONFIGURATION/STATUS pair at PMU +0x2100/+0x2104. */
#define EXYNOS_CMU_G3D_PA                     0x18400000UL     /* B */
#define EXYNOS_MALI_PLL_PA                     0x1A240000UL     /* B: CMU_CMU (EXYNOS_CMU_TOP_PA) */
#define EXYNOS_MALI_PLL_LOCKTIME               0x008u
#define EXYNOS_MALI_PMU_G3D_CONFIGURATION      0x2100u          /* PMU + 0x2100: EMBEDDED_G3D_CONFIGURATION, bit 0 on */
#define EXYNOS_MALI_PMU_G3D_STATUS             0x2104u
#define EXYNOS_MALI_PMU_G3D_ON                 0x1u
#define EXYNOS_MALI_PMU_BLK_CONFIGURATION      0x2380u          /* PMU + 0x2380: G3D_CONFIGURATION (the blkpwr's switch) */
#define EXYNOS_MALI_PMU_BLK_STATUS             0x2384u
#define EXYNOS_MALI_PMU_G3D_OUT                0x2120u          /* PMU + 0x2120: EMBEDDED_G3D_OUT, set at +0xC000 */
#define EXYNOS_MALI_PMU_SIZE                   0x10000u         /* through the atomic alias at +0xE120 */
#define EXYNOS_MALI_DTZPC_G3D                  0x18410204u      /* the pd node's need_smc */
#define EXYNOS_MALI_DTZPC_GROUP                2u               /* RUNTIME_PM_TZPC_GROUP (exynos-el3_mon.h) */
#define EXYNOS_MALI_GPU_ID                     0x7211u          /* GPU_ID >> 16: a Mali-G76 */
#define EXYNOS_MALI_NAME                       "Mali-G76"
#define EXYNOS_MALI_DVFS_INDEX                 10u              /* acpm_dvfs_exynos9820.h: dvfs_g3d */

/* GPU */
#define EXYNOS_MALI_PA                          0x18500000UL     /* M */

/* Video: Exynos 9820 MFC (ip_ver 0x1300), from Samsung's exynos9820 DTS, cmucal-sfr.c and flexpmu_cal_local_exynos9820.h. */
#define EXYNOS_MFC_PA                         0x188D0000UL   /* M: mfc0@188d0000 */
#define EXYNOS_CMU_MFC_PA                     0x18800000UL   /* cmucal-sfr.c: CMU_MFC */
#define EXYNOS_CMU_BUSC_PA                    0x1A200000UL   /* cmucal-sfr.c: CMU_BUSC */
#define EXYNOS_MFC_PMU_CONFIG                 0x2600         /* pd-mfc@15862600 */
#define EXYNOS_MFC_PMU_STATUS                 0x2604
#define EXYNOS_MFC_PD_ON                      0x1u           /* flexpmu_cal_local_exynos9820.h: mfc_on bit 0 */
#define EXYNOS_MFC_TOP_MUX                    0x109C         /* CLK_CON_MUX_MUX_CLKCMU_MFC_MFC */
#define EXYNOS_MFC_TOP_DIV                    0x188C         /* CLK_CON_DIV_CLKCMU_MFC_MFC */
#define EXYNOS_MFC_TOP_GATE                   0x20A8         /* CLK_CON_GAT_GATE_CLKCMU_MFC_MFC */
#define EXYNOS_MFC_MFC_QCH_FIRST              0x300C         /* QCH_CON_BTM_MFCD0_QCH */
#define EXYNOS_MFC_MFC_QCH_LAST               0x3060         /* QCH_CON_WFD_QCH */
#define EXYNOS_MFC_BUSC_QCH0                  0x3104         /* QCH_CON_LHM_AXI_D0_MFC_QCH */
#define EXYNOS_MFC_BUSC_QCH1                  0x3110         /* QCH_CON_LHM_AXI_D1_MFC_QCH */
#define EXYNOS_MFC_BUSC_QCH2                  0x315C         /* QCH_CON_LHS_AXI_P_MFC_QCH */
#define EXYNOS_MFC_SYSMMU0_PA                 0x18890000UL   /* sysmmu_mfc0 = /sysmmu@18890000 */
#define EXYNOS_MFC_SYSMMU1_PA                 0x188B0000UL   /* sysmmu_mfc1 = /sysmmu@188B0000 */
#define EXYNOS_MFC_DTZPC_MFC                  0x18820204u    /* pd-mfc need_smc */
#define EXYNOS_MFC_DTZPC_GROUP                2u             /* RUNTIME_PM_TZPC_GROUP (same as 9820 G3D) */
#define EXYNOS_MFC_MFC_INTID                  (338 + 32)     /* mfc0 interrupts = <0 0x152 0> */
#define EXYNOS_MFC_MEM_PA                     0xC2000000ULL  /* 128 MB below S10 UEFI framebuffer (0xCA000000) */
#define EXYNOS_MFC_MEM_END                    0xCA000000ULL
#define EXYNOS_MFC_NO_MIF_LOOK                1

/* Multi-Scaler (MSCL, scaler@18B10000) in pd-g2d, from Samsung's exynos9820.dts, cmucal-sfr.c and flexpmu_cal_local_exynos9820.h. */
#define EXYNOS_MSCL_PA                        0x18B10000UL   /* B: scaler@18B10000, size 0x3000, dma-coherent */
#define EXYNOS_MSCL_SIZE                      0x3000UL
#define EXYNOS_CMU_G2D_PA                     0x18A00000UL   /* cmucal-sfr.c: CMU_G2D, size 0x8000 */
#define EXYNOS_G2D_PMU_CONFIG                 0x2300u        /* pd-g2d@15862300 */
#define EXYNOS_G2D_PMU_STATUS                 0x2304u
#define EXYNOS_G2D_PD_ON                      0x1u           /* flexpmu_cal_local_exynos9820.h: g2d_on bit 0 */
#define EXYNOS_G2D_DTZPC                      0x18A10204u    /* pd-g2d need_smc */
#define EXYNOS_G2D_DTZPC_GROUP                2u             /* RUNTIME_PM_TZPC_GROUP */
#define EXYNOS_MSCL_TOP_GATE                  0x2088u        /* CLK_CON_GAT_GATE_CLKCMU_G2D_MSCL */
#define EXYNOS_G2D_TOP_GATE                   0x2084u        /* CLK_CON_GAT_GATE_CLKCMU_G2D_G2D */
#define EXYNOS_G2D_USER_MUX_G2D               0x0100u        /* PLL_CON0_MUX_CLKCMU_G2D_G2D_USER */
#define EXYNOS_G2D_USER_MUX_MSCL              0x0120u        /* PLL_CON0_MUX_CLKCMU_G2D_MSCL_USER */
#define EXYNOS_G2D_QCH_FIRST                  0x3020u        /* QCH_CON_D_TZPC_G2D_QCH */
#define EXYNOS_G2D_QCH_LAST                   0x3074u        /* QCH_CON_VGEN_LITE_G2D_QCH */
#define EXYNOS_MSCL_SYSMMU_PA                 0x18B90000UL   /* sysmmu_g2d2 = /sysmmu@18B90000 (M2M scaler, SMFC) */
#define EXYNOS_MSCL_SYSMMU_SIZE               0x9000UL

/* CPU cluster PLL_CON0 registers for real-time frequency readout (cmucal-sfr.c) */
#define EXYNOS_CMU_CPUCL0_PA                  0x1D020000UL   /* LIT (A55) */
#define EXYNOS_CMU_CPUCL1_PA                  0x1D030000UL   /* MID (A75) */
#define EXYNOS_CMU_CPUCL2_PA                  0x1D120000UL   /* BIG (M4) */
#define EXYNOS_APLL_CPUCL0_OFF                0x100u         /* PLL_CON0_APLL_CPUCL0 */
#define EXYNOS_PLL_CPUCL0_OFF                 0x160u         /* PLL_CON0_PLL_CPUCL0 */
#define EXYNOS_MUX_PLL_CPUCL0_OFF             0x1008u        /* CLK_CON_MUX_MUX_PLL_CPUCL0 (bit 0: 0=PLL, 1=APLL) */
#define EXYNOS_PLL_CPUCL1_OFF                 0x120u         /* PLL_CON0_PLL_CPUCL1 */
#define EXYNOS_PLL_CPUCL2_OFF                 0x120u         /* PLL_CON0_PLL_CPUCL2 */

/* Exynos 9820 TMU_TOP (BIG/MID/LIT thermal sensors, exynos9820.dts & exynos_tmu.c) */
#define EXYNOS_CMU_PERIS_PA                   0x10020000UL   /* cmucal-sfr.c: CMU_PERIS */
#define EXYNOS_CMU_PERIS_TMU_TOP_GATE         0x204Cu        /* CLK_CON_GAT_GOUT_BLK_PERIS_UID_TMU_TOP_IPCLKPORT_PCLK */
#define EXYNOS_TMU_TOP_PA                     0x10090000UL   /* BIG/MID/LITTLE@10090000 */
#define EXYNOS_TMU_9820_CONTROL               0x50u          /* bit 0: CORE_EN */
#define EXYNOS_TMU_9820_CURRENT_TEMP1_0       0x84u          /* sensor s: + (s/2)*4, shift (s%2)*16, mask 0x1ff */
#define EXYNOS_TMU_9820_BIG_MASK              0x7C0u         /* sensors 6..10 */
#define EXYNOS_TMU_9820_MID_MASK              0x020u         /* sensor 5 */
#define EXYNOS_TMU_9820_LIT_MASK              0x010u         /* sensor 4 */

/*
 * The scion governor's limits (struct scion_soc, sys/hakios.scion_gov.h). The 9810's measured set for now (its rates
 * all exist in this SoC's tables): conservative, and only used with gov_policy=3, under cpufreq_gov=1.
 */
#define EXYNOS_SCION_GOV { \
	.big_limit = { { 2, 2314000 }, { 4, 1794000 } }, \
	.big_floor = 650000, .big_touch = 1469000, .big_frame = 1261000, .big_safe = 1261000, \
	.lit_floor = 1053000, .lit_touch = 1248000, .lit_safe = 1248000, \
	.heavy_pct = 62, .idle_pct = 11, .lit_heavy_pct = 20, \
	.change_ms = 100, \
	.park_under_mc = 70000, .unpark_at_mc = 78000, \
}

#endif /* _SYS_HAKIOS_EXYNOS9820_SOC_H_ */
