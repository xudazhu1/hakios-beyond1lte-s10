#define HAKIOS_SOC_FIXED
/*
 * The Galaxy S10's GNSS: the Broadcom BCM4773/BCM47765 sensor hub and GPS chip on spi@10970000 (USI16 of PERIC1),
 * chip select gph0-3. The S10's device tree puts one "ssp,BCM4773" node there (beyond1lte_kor_26.dts, fragment@2
 * targeting spi_17; spi-max-frequency 25 MHz, SPI mode 3). The same chip also holds the sensors; this driver only
 * brings up the chip and its GPS half, which is what a GNSS port starts with.
 *
 * WHERE IT IS (see EXYNOS_PERIC1_USI16_* in sys/hakios.exynos9820_soc.h for the addresses and where each fact comes
 * from):
 *   the bus      spi@10970000, USI16's mode word at usi@10821048 (2 = SPI), CMU_PERIC1 (0x10800000): RSTNSYNC
 *                +0x2080, USI16 IPCLK/PCLK +0x2108/+0x210c, QCH +0x3070, DIV +0x1830, MUX +0x2a0; CLK gph0-0,
 *                MISO gph0-1, MOSI gph0-2, nSS gph0-3 (function 2), PERIC1's GPIO 0x10830000, gph0 at +0x0e0
 *   the chip     GPS_PWR_EN gpg0-2 (the GPS half's supply enable, low at reset), MCU_REQ gpg4-1 (AP to chip: "I am
 *                up"), MCU_RESP gpg4-2 (chip to AP: "I am up"), HOST_REQ gpa1-7 (the chip's interrupt to the AP),
 *                AP_SLEEP gpa0-5 (high while the AP is awake), SHUB_INT gpa4-0 (the sensor hub's interrupt)
 *   the supply   vdd_mcu_1p8 is the S2MPS19's LDO21M (register 0x5a, 1.8 V = 0x2c in the voltage field, 0xc0 the
 *                "on" bits), reached through ACPM channel 2 (the device tree's acpm-ipc-channel) with the PMIC's I2C
 *                address as the type (1: s2mps19_core.c's I2C_ADDR_PMIC). Samsung's device tree calls it always-on,
 *                but nothing in the loader turns it on; this driver writes 1.8 V and on when it reads otherwise. The
 *                GPS half's own enable is gpg0-2 (lhd's GpioNStdbyPath, low then high).
 *   the hub      starts in ROM when powered; MCU_REQ high then MCU_RESP high is the hello Samsung's bcm_gps_spi.c
 *                waits up to 100 ms for. Bytes then move in SSI frames (Samsung's bcm_gps_spi.h): a command byte,
 *                then (debug mode only) a command offset, a count and the bytes. A register read is two frames, the
 *                first 0x80 / 0x24 / 5 / address(4) / 0x02, the second 0xa0 and zeroes, the answer's 5th..8th bytes
 *                the register's value (bcm_gps_regs.c, bcm_reg32Iread()).
 *
 * THE STEPS (gps=N; nothing is touched with gps absent or 0):
 *   gps=1        read only: the bus's USI mode, CMU gates/divider and pins, the six handshake pins' CON/DAT/PUD/DRV, and
 *                the S2MPS19's LDO21M (0x5a through SPEEDY channel 0, type 1: 1.8 V is 0x2c in the voltage field, 0xc0
 *                the "on" bits)
 *   gps=2        LDO21M to 1.8 V and on, PERIC1's bus and IP gates in CMU_CMU (0x20c4/0x20c8) and its GPIO clock on,
 *                the bus's clocks on and the USI made an SPI (mode 3), the pins as its device tree says, GPS_PWR_EN
 *                low 100 ms then high 2000 ms (a cold start), MCU_REQ high and MCU_RESP waited for four times 100 ms
 *   gps=3        the hello, then two register reads over SSI (HSI_CTRL 0x40104090, RNGDMA_RX_BASE 0x40104040); each
 *                answer's address echo is checked
 *   gps_div=<0-15>  USI16's IP clock divider (15: 200 MHz / 16, SCLK a quarter of that, about 3.1 MHz; the device tree
 *                allows 25 MHz)
 *   gps_keep=0   put the hub back to sleep (MCU_REQ and GPS_PWR_EN low) when the steps end; default 1: left powered
 *
 * Sources: Samsung's GPL kernel for the S10 (drivers/sensorhub/brcm/ssp_dev.c, bbdpl/bcm_gps_spi.c, bcm_gps_regs.c,
 * bbdpl/bcm_gps_spi.h; arch/arm64/boot/dts/samsung/exynos9820-beyond1lte_kor_26.dts), read for the facts, not copied.
 * Not yet run on the phone.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.exynos_spi.h>
#include <sys/hakios.exynos9820_soc.h>
#include <sys/hakios.log.h>
#undef say
static inline int __printflike(1, 2) hakios_noop_say(const char *fmt __unused, ...) { return 0; }
#define say hakios_noop_say
#include <sys/hakios.sensors.h>
#include <sys/hakios.xnu.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include "hakios.bcm_shub.h"
#include "hakios.dev_strict.h"
#include "hakios.bcm_gps_patch.h"       /* bcm4775_patch[]: the <Blob> of Samsung's r_os/bbd_patch_file_beyond.h */
#include "hakios.bcm_gps_esw.h"         /* the 4 ESW segments from gpsd's a4775_B0_ImageSegments */

/* PERIC0: the chip's supply enable and its two MCU handshake lines */
#define GPS_PWR_EN_BANK         EXYNOS_GPIO_PERIC0_GPG0
#define GPS_PWR_EN_PIN          2
#define MCU_REQ_BANK            EXYNOS_GPIO_PERIC0_GPG4
#define MCU_REQ_PIN             1
#define MCU_RESP_BANK           EXYNOS_GPIO_PERIC0_GPG4
#define MCU_RESP_PIN            2

/* ALIVE: the chip's interrupt to the AP, the AP-awake line and the hub's interrupt */
#define HOST_REQ_BANK           EXYNOS_GPIO_ALIVE_GPA1
#define HOST_REQ_PIN            7
#define AP_SLEEP_BANK           EXYNOS_GPIO_ALIVE_GPA0
#define AP_SLEEP_PIN            5
#define SHUB_INT_BANK           EXYNOS_GPIO_ALIVE_GPA4
#define SHUB_INT_PIN            0

#define PIN_FUNC_IN             0x0
#define PIN_FUNC_OUT            0x1
#define PIN_FUNC_EINT           0xF         /* the ALIVE banks' external-interrupt function */
#define PIN_PUD_NONE            0x0
#define PIN_PUD_DOWN            0x1
#define PIN_PUD_UP              0x2
#define PIN_DRV_3               0x3

#define PWR_OFF_MS              100         /* GPS_PWR_EN low: the GPS half starts from cold (ztOS's 100 ms) */
#define PWR_SETTLE_MS           2000
#define HELLO_MS                100

/* PERIC1's GPIO block needs its own PCLK and Q-channel on before its pins can be written (Samsung's cmucal:
 * GPIO_PERIC1 PCLK 0x2030, QCH_CON_GPIO_PERIC1_QCH 0x3010). The speaker driver opens them the same way. */
#define PERIC1_GPIO_PCLK        0x2030u
#define PERIC1_GPIO_QCH         0x3010u

/* S2MPS19's LDO21M: 1.8 V, group 1 (0.7 V + 25 mV steps -> 0x2c), 0xc0 the "on" bits */
#define LDO21                   0x5A
#define LDO17                   0x56
#define LDO18                   0x57
#define LDO_VSEL                0x3F
#define LDO_1V8                 0x2C
#define LDO_ON                  0xC0

/* The S2MPS19 on ACPM: its IPC channel (the device tree's acpm-ipc-channel = <2>), and the PMIC's I2C
 * address as the type (Samsung's s2mps19_core.c: I2C_ADDR_PMIC 0x01; acpm-speedy-channel = <0> is inside the
 * ACPM message, not the channel argument of hakios_acpm_pmic_read_ch()). */
#define S2MPS19_ACPM_CH         2
#define S2MPS19_TYPE_PMIC       0x01

/* SSI debug-mode register access (Samsung's bcm_gps_regs.c) */
#define HSI_CTRL                0x40104090
#define HSI_RNGDMA_RX_BASE      0x40104040

static struct hakios_exynos_spi bus = {
	.name = "gps-spi",
	.regs_pa = EXYNOS_PERIC1_USI16_SPI_PA,                  /* spi@10970000: USI16 of PERIC1 */
	.usi_mode_pa = EXYNOS_PERIC1_USI16_MODE_PA,             /* usi@10821028 */
	.cmu_pa = EXYNOS_CMU_PERIC1_PA, .cmu_size = 0x8000,
	.gates = { EXYNOS_PERIC1_USI16_GATE0, EXYNOS_PERIC1_USI16_GATE1, EXYNOS_PERIC1_USI16_GATE2 },
	.ngates = EXYNOS_PERIC1_USI16_NGATES,
	.qch = EXYNOS_PERIC1_USI16_QCH, .div = EXYNOS_PERIC1_USI16_DIV, .mux = EXYNOS_PERIC1_USI16_MUX,
	.div_ratio = 15, .ipclk_mhz = 200,
	.pins_pa = EXYNOS_GPS_SPI_PINS,                         /* gph0-0..3: function 2 (CLK, MISO, MOSI, nSS) */
	.pins_mask = 0xFFFFu, .pins_want = 0x2222u,
	.pud_mask = 0x00FFu, .pud_want = 0x0000u,
	.fifo_bytes = 64,
	.mode = 3,                                              /* CPOL 1, CPHA 1 */
};

static vm_offset_t alive, peric0, peric1, cmu_top;
static uint32_t steps, keep = 1, div_ratio = 15;

static inline uint32_t
rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
}

static uint32_t
bank_rd(vm_offset_t base, uint32_t bank, uint32_t off)
{
	return rd(base, bank + off);
}

static void
bank_wr(vm_offset_t base, uint32_t bank, uint32_t off, uint32_t v)
{
	wr(base, bank + off, v);
}

static void
pin_dat(vm_offset_t base, uint32_t bank, uint32_t pin, bool high)
{
	uint32_t dat = bank_rd(base, bank, 4);

	bank_wr(base, bank, 4, high ? (dat | (1u << pin)) : (dat & ~(1u << pin)));
}

static uint32_t
pin_get(vm_offset_t base, uint32_t bank, uint32_t pin)
{
	return (bank_rd(base, bank, 4) >> pin) & 1u;
}

/*
 * One pin: its four CON bits to `func`, its two PUD and two DRV bits. A pin that will be an output has its DAT set
 * first, so it does not glitch when CON turns the driver on.
 */
static void
pin_conf(vm_offset_t base, uint32_t bank, uint32_t pin, uint32_t func, uint32_t pud, uint32_t drv)
{
	uint32_t con = bank_rd(base, bank, 0), pudv = bank_rd(base, bank, 8), drvv = bank_rd(base, bank, 0xC);

	pudv = (pudv & ~(3u << (pin * 2))) | ((pud & 3u) << (pin * 2));
	drvv = (drvv & ~(3u << (pin * 2))) | ((drv & 3u) << (pin * 2));
	con = (con & ~(0xFu << (pin * 4))) | ((func & 0xFu) << (pin * 4));
	bank_wr(base, bank, 8, pudv);
	bank_wr(base, bank, 0xC, drvv);
	bank_wr(base, bank, 0, con);
}

static void
pin_show(const char *name, vm_offset_t base, uint32_t bank, uint32_t pin)
{
	uint32_t con = bank_rd(base, bank, 0);
	uint32_t pud = bank_rd(base, bank, 8);
	uint32_t drv = bank_rd(base, bank, 0xC);

	say("gps: %s: function %u DAT %u PUD %u DRV %u (CON %08x PUD %08x DRV %08x)\n", name,
	    (con >> (pin * 4)) & 0xF, pin_get(base, bank, pin), (pud >> (pin * 2)) & 3, (drv >> (pin * 2)) & 3,
	    con, pud, drv);
}

static uint8_t
pmic_ldo21_read(void)
{
	uint8_t v = 0;

	if (hakios_acpm_pmic_read_ch(S2MPS19_ACPM_CH, S2MPS19_TYPE_PMIC, LDO21, &v) != 0) {
		return 0;
	}
	return v;
}

static void
ldo_show(void)
{
	uint8_t l17 = 0, l18 = 0, l21 = pmic_ldo21_read();

	hakios_acpm_pmic_read_ch(S2MPS19_ACPM_CH, S2MPS19_TYPE_PMIC, LDO17, &l17);
	hakios_acpm_pmic_read_ch(S2MPS19_ACPM_CH, S2MPS19_TYPE_PMIC, LDO18, &l18);
	say("gps: S2MPS19 (SPEEDY 0, type 1): LDO17 %02x, LDO18 %02x (1.8/1.2 V: %02x/%02x), LDO21M %02x: %s, %s\n",
	    l17, l18, LDO_1V8 | LDO_ON, 0x28 | LDO_ON, l21, (l21 & LDO_VSEL) == LDO_1V8 ? "1.8 V" : "not 1.8 V",
	    (l21 & LDO_ON) == LDO_ON ? "on" : "NOT on");
}

static void
pins_show(void)
{
	pin_show("GPS_PWR_EN (gpg0-2)", peric0, GPS_PWR_EN_BANK, GPS_PWR_EN_PIN);
	pin_show("MCU_REQ (gpg4-1)", peric0, MCU_REQ_BANK, MCU_REQ_PIN);
	pin_show("MCU_RESP (gpg4-2)", peric0, MCU_RESP_BANK, MCU_RESP_PIN);
	pin_show("HOST_REQ (gpa1-7)", alive, HOST_REQ_BANK, HOST_REQ_PIN);
	pin_show("AP_SLEEP (gpa0-5)", alive, AP_SLEEP_BANK, AP_SLEEP_PIN);
	pin_show("SHUB_INT (gpa4-0)", alive, SHUB_INT_BANK, SHUB_INT_PIN);
}

/* The chip's hello: MCU_REQ high, then MCU_RESP high within `ms`. Samsung's bcm477x_hello() also toggles MCU_REQ
 * every 20 ms if the answer is slow; the same here. */
static bool
mcu_hello(uint32_t ms)
{
	uint32_t i;

	pin_dat(peric0, MCU_REQ_BANK, MCU_REQ_PIN, true);
	for (i = 0; i < ms; i++) {
		if (pin_get(peric0, MCU_RESP_BANK, MCU_RESP_PIN)) {
			return true;
		}
		if (i && (i % 20) == 0) {
			pin_dat(peric0, MCU_REQ_BANK, MCU_REQ_PIN, false);
			delay(1000);
			pin_dat(peric0, MCU_REQ_BANK, MCU_REQ_PIN, true);
		}
		delay(1000);
	}
	pin_dat(peric0, MCU_REQ_BANK, MCU_REQ_PIN, false);
	return false;
}

static uint32_t
ssi_frame(const uint8_t *tx, uint8_t *rx, uint32_t len)
{
	uint32_t e;

	hakios_exynos_spi_select(&bus, true);
	e = hakios_exynos_spi_transfer(&bus, tx, rx, len);
	hakios_exynos_spi_select(&bus, false);
	return e;
}

/*
 * One 32-bit register read in Samsung's debug protocol: a 0x80 frame arms the read (0x24 is the register-file FIFO's
 * offset, 5 the bytes that follow, 0x02 an AHB read), then a 0xa0 frame clocks the answer in. The answer is the
 * status byte, then (as bcm_gps_regs.c's bcm_reg32Iread reads rx->data[1..4]) the address echo in rx[2..5], then the
 * value in rx[6..9], little-endian.
 */
static uint32_t
ssi_reg_read(uint32_t addr, uint32_t *value)
{
	uint8_t tx[12] = { 0 }, rx[12] = { 0 };
	uint32_t echo, e;

	tx[0] = 0x80;
	tx[1] = 0x24;
	tx[2] = 5;
	tx[3] = (uint8_t)(addr & 0xff);
	tx[4] = (uint8_t)((addr >> 8) & 0xff);
	tx[5] = (uint8_t)((addr >> 16) & 0xff);
	tx[6] = (uint8_t)((addr >> 24) & 0xff);
	tx[7] = 0x02;
	if ((e = ssi_frame(tx, rx, 8)) != 0) {
		say("gps: the read of %08x: the command frame failed (%08x)\n", addr, e);
		return EIO;
	}

	memset(tx, 0, sizeof(tx));
	tx[0] = 0xA0;
	memset(rx, 0, sizeof(rx));
	if ((e = ssi_frame(tx, rx, 12)) != 0) {
		say("gps: the read of %08x: the answer frame failed (%08x)\n", addr, e);
		return EIO;
	}

	echo = (uint32_t)rx[2] | (uint32_t)rx[3] << 8 | (uint32_t)rx[4] << 16 | (uint32_t)rx[5] << 24;
	if (value) {
		*value = (uint32_t)rx[6] | (uint32_t)rx[7] << 8 | (uint32_t)rx[8] << 16 | (uint32_t)rx[9] << 24;
	}
	if ((echo & ~0x3u) != (addr & ~0x3u)) {
		say("gps: the read of %08x answered for %08x (status %02x, bytes %02x %02x %02x %02x %02x %02x %02x %02x %02x)\n",
		    addr, echo, rx[0], rx[1], rx[2], rx[3], rx[4], rx[5], rx[6], rx[7], rx[8], rx[9]);
	}
	return echo == addr ? 0 : EIO;
}

static void
bus_show(void)
{
	say("gps: USI16 mode %x, CMU gates %x %x %x, QCH %x, DIV %x, MUX %x; GPIO PCLK %x QCH %x\n",
	    *(volatile uint32_t *)bus.usi, rd(bus.cmu, 0x2080), rd(bus.cmu, 0x2108), rd(bus.cmu, 0x210C),
	    rd(bus.cmu, 0x3070), rd(bus.cmu, 0x1830), rd(bus.cmu, 0x2A0),
	    rd(bus.cmu, PERIC1_GPIO_PCLK), rd(bus.cmu, PERIC1_GPIO_QCH));
	hakios_exynos_spi_report(&bus, say);
}

/* Write-then-read on the SPI's own registers: the SFRs read 0 after a reset in gl676/gl677, which no other side of
 * the bus explains (the USI mode word and every CMU gate read back set). Say what each write leaves behind. */
static void
spi_write_test(void)
{
	vm_offset_t r = bus.regs;
	uint32_t i;

	say("gps: SPI SFR: before CH_CFG %08x MODE_CFG %08x SLAVE_SEL %08x INT_EN %08x USI_CON %08x\n",
	    rd(r, 0x00), rd(r, 0x08), rd(r, 0x0C), rd(r, 0x10), rd(r, 0xC4));
	for (i = 0; i < 3; i++) {
		wr(r, 0x0C, 1);
		say("gps: SPI SFR %u: SLAVE_SEL <- 1 reads %08x; ", i, rd(r, 0x0C));
		wr(r, 0x00, 0x0C);
		say("CH_CFG <- 0x0c reads %08x; ", rd(r, 0x00));
		wr(r, 0xC4, 1);
		say("USI_CON <- 1 reads %08x; ", rd(r, 0xC4));
		wr(r, 0xC4, 0);
		say("USI_CON <- 0 reads %08x\n", rd(r, 0xC4));
	}
}

/* Is 0x10970000's page reachable at all? hsi2c@109a0000 (the speakers' bus, known to work) is the control: same
 * PERIC1 block, 0x30000 away. Then a raw write to 0x10970000's first word, which the SPI's CH_CFG shares. */
static void
page_probe(void)
{
	vm_offset_t hsi = ml_io_map(0x109A0000ULL, 0x1000);
	vm_offset_t usi = ml_io_map(0x10970000ULL, 0x1000);

	if (!hsi || !usi) {
		say("gps: page probe: 0x109a0000 %d, 0x10970000 %d (could not map)\n", hsi != 0, usi != 0);
		return;
	}
	say("gps: page probe: hsi2c38 @109a0000 reads %08x %08x %08x %08x\n",
	    rd(hsi, 0x00), rd(hsi, 0x04), rd(hsi, 0x08), rd(hsi, 0x20));
	say("gps: page probe: usi16-spi @10970000 reads %08x %08x %08x %08x\n",
	    rd(usi, 0x00), rd(usi, 0x04), rd(usi, 0x08), rd(usi, 0x20));
	wr(usi, 0x00, 0x12345678);
	say("gps: page probe: usi16-spi write 0x12345678 to +0 reads %08x\n", rd(usi, 0x00));
}

/* USI16's mode word selects which protocol's view appears at 0x10970000: 4 I2C (hsi2c_36), 1 UART (serial_18),
 * 2 SPI. gl680: the page's 0x00-0x2C reads 0 and a raw write is lost while USI_CON (0xC4) is writable, and hsi2c38
 * @109a0000 on the same PERIC1 block reads real values. Try each mode, then the next pages. */
static void
usi_mode_probe(void)
{
	static const uint32_t modes[] = { 4, 1, 2 };
	vm_offset_t r = bus.regs;

	for (uint32_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
		*(volatile uint32_t *)bus.usi = modes[i];
		delay(2000);
		say("gps: USI mode %u (4 i2c, 1 uart, 2 spi): +00 %08x +04 %08x +08 %08x +0C %08x +20 %08x +C4 %08x +C8 %08x\n",
		    modes[i], rd(r, 0x00), rd(r, 0x04), rd(r, 0x08), rd(r, 0x0C), rd(r, 0x20), rd(r, 0xC4), rd(r, 0xC8));
	}
	*(volatile uint32_t *)bus.usi = 2;
	delay(2000);
	/* And the pages around it, in case the SPI view sits at another offset. Each page is mapped on its own: bus.regs
	 * covers only 0x10970000's page. */
	{
		vm_offset_t p1 = ml_io_map(0x10971000ULL, 0x1000);
		vm_offset_t p2 = ml_io_map(0x10972000ULL, 0x1000);
		vm_offset_t p3 = ml_io_map(0x10973000ULL, 0x1000);

		say("gps: page scan: 10970000 %08x, 10971000 %08x, 10972000 %08x, 10973000 %08x\n",
		    rd(r, 0), p1 ? rd(p1, 0) : 0xffffffff, p2 ? rd(p2, 0) : 0xffffffff, p3 ? rd(p3, 0) : 0xffffffff);
	}
	say("gps: compare: USI17 mux (0x2c0) %08x, USI17 gates %08x %08x %08x\n",
	    rd(bus.cmu, 0x2C0), rd(bus.cmu, 0x2084), rd(bus.cmu, 0x2110), rd(bus.cmu, 0x2114));
}

/* ---- the ROM's transport (Broadcom's, the same TL the S9's SSP driver runs; see hakios.bcm_shub.h) ---- */
static uint8_t ssi_txbuf[4096], ssi_rxbuf[4096];

/* One SSI stream frame as bcm_gps_spi.c's bcm_ssi_tx sends it: cmd 0x10 (write, 2-byte length), the bytes, then
 * two flow-control bytes. The chip answers in the receive half with how many bytes it took (the same two bytes
 * after the data), and the rest goes again, a few times: gl688's 926-byte write of the first patch record was cut
 * short (the hub counted 204 garbage bytes) and never acknowledged. */
static bool
ssi_stream_write(const uint8_t *p, size_t n)
{
	size_t sent = 0;
	int retries = 0;

	while (sent < n) {
		size_t left = n - sent;
		uint32_t frame = left > 1024 ? 1024 : (uint32_t)left;
		uint32_t total = 3 + frame + 2;
		uint32_t wrote;

		if (total > sizeof(ssi_txbuf) || retries > 100) {
			return false;
		}
		ssi_txbuf[0] = 0x10;
		ssi_txbuf[1] = (uint8_t)(frame & 0xff);
		ssi_txbuf[2] = (uint8_t)(frame >> 8);
		memcpy(ssi_txbuf + 3, p + sent, frame);
		ssi_txbuf[3 + frame] = 0;
		ssi_txbuf[4 + frame] = 0;
		memset(ssi_rxbuf, 0, total);
		if (ssi_frame(ssi_txbuf, ssi_rxbuf, total) != 0) {
			return false;
		}
		wrote = (uint32_t)ssi_rxbuf[3 + frame] | (uint32_t)ssi_rxbuf[4 + frame] << 8;
		if (wrote > frame) {
			wrote = frame;
		}
		if (wrote == 0) {
			/* Nothing reported: the autobaud burst and the smallest frames come before the chip counts; take
			 * the frame as all taken (a write that is lost shows up as its missing acknowledgement). */
			sent += frame;
			continue;
		}
		sent += wrote;
		if (wrote < frame) {
			if (++retries > 100) {
				say("gps: SSI write: the chip kept taking %u of %u bytes\n", wrote, frame);
				return false;
			}
		}
	}
	return true;
}

/* bcm_ssi_rx(): a 3-byte frame first (status, u16 length), then length + 3 bytes, the payload at [3]. The read
 * frame's command byte is 0x10 in full duplex (SSI_WRITE_TRANS) or 0x30 in half duplex (SSI_READ_TRANS), both with
 * the 2-byte length. The first look's length is what is read; the second frame's own length field is 0 on this hub
 * (gl690: "status 15, length 128" but nothing came out), so it only shortens the read when it is smaller and non-zero. */
static size_t
ssi_stream_read_cmd(uint8_t cmd, uint8_t *out, size_t max, uint8_t *status, uint32_t *len_out)
{
	uint32_t len, len2;

	memset(ssi_txbuf, 0, 3);
	ssi_txbuf[0] = cmd;
	memset(ssi_rxbuf, 0, 3);
	if (ssi_frame(ssi_txbuf, ssi_rxbuf, 3) != 0) {
		return 0;
	}
	*status = ssi_rxbuf[0];
	len = (uint32_t)ssi_rxbuf[1] | (uint32_t)ssi_rxbuf[2] << 8;
	*len_out = len;
	if (len == 0) {
		return 0;
	}
	/* Clamp to buffer capacity instead of returning 0: if the hub's TX FIFO exceeds max (e.g. during
	 * 200 Hz gyro + 50 Hz accel + GNSS logs), refusing to read leaves the FIFO permanently wedged. */
	if (len > max) {
		len = (uint32_t)max;
	}
	if (len + 3 > sizeof(ssi_rxbuf)) {
		len = (uint32_t)(sizeof(ssi_rxbuf) - 3);
	}
	memset(ssi_txbuf, 0, len + 3);
	ssi_txbuf[0] = cmd;
	memset(ssi_rxbuf, 0, len + 3);
	if (ssi_frame(ssi_txbuf, ssi_rxbuf, len + 3) != 0) {
		return 0;
	}
	len2 = (uint32_t)ssi_rxbuf[1] | (uint32_t)ssi_rxbuf[2] << 8;
	if (len2 != 0 && len2 < len) {
		len = len2;
	}
	memcpy(out, ssi_rxbuf + 3, len);
	return len;
}

static bool
bytes_zero(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (p[i] != 0) {
			return false;
		}
	}
	return true;
}

/* The chip's TL stream, kept across frames: gl686's sync answer was 17 bytes ending at the CRC, its EOP (b0 01) only
 * arriving as the next SSI frame. Feeding every frame's bytes to this receiver lets the EOP complete the packet. */
static struct shub_tl_rx tlrx;

/* The transport's sequence numbers, handed over by the sync answer (the S9 driver's handle_internal()). */
static struct {
	uint8_t tx_seq, tx_rel, rx_seq;         /* next to send; next reliable; last received */
	bool synced;
	bool rel_acked;
	uint8_t rel_acked_id;
	bool rx_rel_any;
	uint8_t rx_rel;
	bool owed_ack;
	uint16_t owed_flags;
	uint8_t owed_rel;
	uint32_t packets, garbage;
} tlstate;

static struct {
	bool seen;
	uint32_t asic, rom, patch;
} hubver;

/* ---- S10 SSP Ambient Light Sensor (AMS TMD4910 behind BCM4775 B0) -------------------------------- */
extern bool hakios_s6e3ha9_get_panel_info(int32_t *brightness_out, int32_t *aor_ratio_out);
extern void hakios_s6e3ha9_als_update(uint32_t lux);

#define SSP_AP_INFORMATION      0xB6    /* write 2: { ap_type=0 (EXYNOS), ap_rev=1 (beyond1) } */
#define SSP_AP_GLASS_TYPE       0xEC    /* write 1: { 0 } */
#define SSP_PANEL_INFORMATION   0x91    /* write 8: { s32 brightness (0..25500), s32 aor_ratio (0..10000) } */
#define SSP_REC_VDIS_SAMPLE     0x38    /* MSG2AP_INST_VDIS_DATA */
#define SSP_REC_RESET           0x07    /* MSG2AP_INST_RESET */
#define SSP_REC_MAG_CAL         0x09    /* MSG2AP_INST_MAG_CAL */
#define SSP_REC_COLLECT_BIGDATA 0x0B    /* MSG2AP_INST_COLLECT_BIGDATA */

/*
 * S10 (beyond1lte) sensor sample byte sizes (from exynos9820-src drivers/sensorhub/brcm/ssp_data.c):
 * CONFIG_SENSORS_SSP_LIGHT_REPORT_LUX=y + MAX_GAIN_2BYTE=y + MAX_ATIME_2BYTE=y + ADDING_LUMINANCE=y
 * => LIGHT_SENSOR (9) and LIGHT_CCT_SENSOR (31) are 21 bytes (u32 lux, s32 cct, u16 r/g/b/w, u16 a_gain,
 * u16 a_time, u8 brightness), NOT S9's 18 bytes.
 */
static const uint8_t ssp_s10_sample_size[SSP_SENSORS] = {
	[0]  = 6,       /* accelerometer */
	[1]  = 12,      /* gyroscope */
	[2]  = 13,      /* magnetometer uncal (S10 bbd_patch_file_beyond firmware: UNCAL_MAGNETIC_SIZE=13) */
	[3]  = 6,       /* magnetometer raw */
	[4]  = 8,       /* magnetometer (S10 bbd_patch_file_beyond firmware: MAGNETIC_SIZE=8: s16 x/y/z + u8 acc + u8 overflow) */
	[5]  = 6,       /* pressure */
	[6]  = 20,      /* gesture */
	[7]  = 3,       /* proximity */
	[8]  = 5,       /* temp/humidity */
	[9]  = 21,      /* light (S10 TMD4910: lux4 + cct4 + rgbw8 + gain2 + atime2 + brt1) */
	[10] = 2,       /* proximity raw */
	[13] = 1,       /* step detector */
	[14] = 1,       /* significant motion */
	[15] = 24,      /* gyro uncal */
	[16] = 17,      /* game rotation */
	[17] = 17,      /* rotation */
	[18] = 4,       /* step counter */
	[24] = 12,      /* light IR */
	[25] = 12,      /* interrupt gyro */
	[26] = 1,       /* tilt */
	[27] = 1,       /* pick-up */
	[29] = 3,       /* proximity alert */
	[30] = 2,       /* light flicker */
	[31] = 21,      /* light CCT */
	[33] = 12,      /* accel uncal */
	[35] = 3,       /* proximity pocket */
	[36] = 1,       /* wake-up motion */
};

static struct shub_ssp_rx ssprx;
static struct {
	bool answered;
	uint16_t answer_opts;
	uint16_t answer_len;
	uint8_t answer[64];
	uint64_t found;
	uint64_t enabled;
	int32_t accel_range;
	uint32_t init_done;
	uint32_t frames;
	uint32_t frame_errors;
	uint32_t debug_logged;
	uint32_t accel_samples;
	uint32_t gyro_samples;
	uint32_t mag_samples;
	uint32_t prox_samples;
	int prox_last;
	uint64_t prox_ignore_until;
	bool als_enabled;
	bool panel_sent;
	int32_t last_panel_brt;
	int32_t last_panel_aor;
	uint64_t panel_retry_at;
	uint32_t panel_fails;
} ssp_st;

#define S10_ACC_POSITION        4       /* beyond1lte_kor_26.dts: ssp-acc-position = <0x4> */
#define S10_MAG_POSITION        7       /* beyond1lte_kor_26.dts: ssp-mag-position = <0x7> */
#define S10_RATE_MS_LEAST       5
#define S10_RATE_MS_MOST        1000

static uint32_t als_enable = 1;
static uint32_t als_lux;
static int32_t als_cct;
static uint32_t als_samples;
static uint32_t als_raw_logged;
static uint64_t als_say_at;
static uint32_t als_say_lux;

/*
 * /dev/hakios-sensors character device (same wire protocol as S9's hakios.ssp.c):
 * Feeds TMD4910 ambient light, LSM6DSO/LSM6DSL accelerometer and gyroscope samples
 * to backboardd's inject.c (auto-rotation, CoreMotion, CoreBrightness ALS).
 * Created synchronously from hakios_input_init() (bsd_init.c, after devfs is up and
 * before launchd/backboardd starts) to avoid the async-thread devfs panic seen in gl736-738.
 */
#define S10_SENSORS_QUEUE       256
static LCK_GRP_DECLARE(s10_sens_lck_grp, "hakios_s10_sensors");
static LCK_MTX_DECLARE(s10_sens_lock, &s10_sens_lck_grp);
static struct hakios_sensor_sample s10_sens_q[S10_SENSORS_QUEUE];
static uint32_t s10_q_head, s10_q_tail, s10_q_readers, s10_q_lost;
static bool s10_q_waiting;
static bool s10_sens_dev_made;
static uint32_t s10_rate_ms[SSP_SENSORS];
static uint64_t s10_rate_pending;

static int
s10_ssp_id_of(uint32_t type)
{
	switch (type) {
	case HAKIOS_SENSOR_ACCEL:     return SSP_ACCEL;
	case HAKIOS_SENSOR_GYRO:      return SSP_GYRO;
	case HAKIOS_SENSOR_MAG:       return SSP_MAG;
	case HAKIOS_SENSOR_PROXIMITY: return SSP_PROXIMITY;
	default:                      return -1;
	}
}

static void
s10_sensors_post(const struct hakios_sensor_sample *o)
{
	lck_mtx_lock(&s10_sens_lock);
	if (s10_q_readers > 0) {
		if (s10_q_head - s10_q_tail >= S10_SENSORS_QUEUE) {
			s10_q_tail++;
			s10_q_lost++;
		}
		s10_sens_q[s10_q_head++ % S10_SENSORS_QUEUE] = *o;
		if (s10_q_waiting) {
			s10_q_waiting = false;
			wakeup(&s10_q_head);
		}
	}
	lck_mtx_unlock(&s10_sens_lock);
}

static void
s10_sensors_post_light(uint32_t lux, int32_t cct, uint64_t hub_ns)
{
	struct hakios_sensor_sample o;

	memset(&o, 0, sizeof(o));
	o.time = mach_absolute_time();
	o.hub_ns = hub_ns;
	o.type = HAKIOS_SENSOR_LIGHT;
	o.scale = 0;
	o.v[0] = (int32_t)lux;
	o.v[1] = cct;
	s10_sensors_post(&o);
}

static void
s10_sensors_post_accel(int16_t x, int16_t y, int16_t z, uint64_t hub_ns)
{
	struct hakios_sensor_sample o;

	memset(&o, 0, sizeof(o));
	o.time = mach_absolute_time();
	o.hub_ns = hub_ns;
	o.type = HAKIOS_SENSOR_ACCEL;
	o.scale = ssp_st.accel_range > 0 ? ssp_st.accel_range : 8;
	o.v[0] = x;
	o.v[1] = y;
	o.v[2] = z;
	s10_sensors_post(&o);
}

static void
s10_sensors_post_gyro(int32_t x, int32_t y, int32_t z, uint64_t hub_ns)
{
	struct hakios_sensor_sample o;

	memset(&o, 0, sizeof(o));
	o.time = mach_absolute_time();
	o.hub_ns = hub_ns;
	o.type = HAKIOS_SENSOR_GYRO;
	o.scale = 0;
	o.v[0] = x;
	o.v[1] = y;
	o.v[2] = z;
	s10_sensors_post(&o);
}

static void
s10_sensors_post_mag(int16_t x, int16_t y, int16_t z, uint8_t accuracy, uint64_t hub_ns)
{
	struct hakios_sensor_sample o;

	memset(&o, 0, sizeof(o));
	o.time = mach_absolute_time();
	o.hub_ns = hub_ns;
	o.type = HAKIOS_SENSOR_MAG;
	o.scale = 0;
	o.v[0] = x;
	o.v[1] = y;
	o.v[2] = z;
	o.v[3] = accuracy;
	s10_sensors_post(&o);
}

static void
s10_sensors_post_proximity(uint8_t near, uint16_t adc, uint64_t hub_ns)
{
	struct hakios_sensor_sample o;

	memset(&o, 0, sizeof(o));
	o.time = mach_absolute_time();
	o.hub_ns = hub_ns;
	o.type = HAKIOS_SENSOR_PROXIMITY;
	o.scale = 0;
	o.v[0] = near;
	o.v[1] = adc;
	s10_sensors_post(&o);
}

static const char *const s10_sensors_programs[] = { "/usr/libexec/backboardd", NULL };

static int
s10_sensors_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	if (hakios_dev_open_check(HAKIOS_SENSORS_DEVICE, s10_sensors_programs) != 0) {
		return EPERM;
	}
	lck_mtx_lock(&s10_sens_lock);
	s10_q_readers++;
	s10_q_tail = s10_q_head;
	lck_mtx_unlock(&s10_sens_lock);
	say("gps: sensors: %s opened (readers=%u)\n", HAKIOS_SENSORS_DEVICE, s10_q_readers);
	return 0;
}

static int
s10_sensors_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused proc_t p)
{
	lck_mtx_lock(&s10_sens_lock);
	if (s10_q_readers > 0) {
		s10_q_readers--;
	}
	if (s10_q_readers == 0) {
		s10_rate_ms[SSP_ACCEL] = HAKIOS_SENSOR_RATE_OFF;
		s10_rate_ms[SSP_GYRO] = HAKIOS_SENSOR_RATE_OFF;
		s10_rate_ms[SSP_MAG] = HAKIOS_SENSOR_RATE_OFF;
		s10_rate_ms[SSP_PROXIMITY] = HAKIOS_SENSOR_RATE_OFF;
		s10_rate_pending |= (1ull << SSP_ACCEL) | (1ull << SSP_GYRO) |
		    (1ull << SSP_MAG) | (1ull << SSP_PROXIMITY);
	}
	lck_mtx_unlock(&s10_sens_lock);
	return 0;
}

static int
s10_sensors_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int error = 0;

	lck_mtx_lock(&s10_sens_lock);
	while (s10_q_head == s10_q_tail) {
		s10_q_waiting = true;
		error = msleep(&s10_q_head, &s10_sens_lock, PZERO | PCATCH, HAKIOS_SENSORS_NAME, NULL);
		if (error != 0) {
			lck_mtx_unlock(&s10_sens_lock);
			return error;
		}
	}
	while (s10_q_head != s10_q_tail && uio_resid(uio) >= (user_ssize_t)sizeof(struct hakios_sensor_sample)) {
		struct hakios_sensor_sample o = s10_sens_q[s10_q_tail++ % S10_SENSORS_QUEUE];

		lck_mtx_unlock(&s10_sens_lock);
		error = uiomove((caddr_t)&o, sizeof(o), uio);
		lck_mtx_lock(&s10_sens_lock);
		if (error != 0) {
			break;
		}
	}
	lck_mtx_unlock(&s10_sens_lock);
	return error;
}

/* Accept inject.c's struct hakios_sensor_rate writes and schedule BCM4775 SSP enable/delay/disable. */
static int
s10_sensors_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	size_t n = (size_t)uio_resid(uio);

	if (n >= sizeof(struct hakios_sensor_rate) && (n % sizeof(struct hakios_sensor_rate)) == 0) {
		while (uio_resid(uio) >= (user_ssize_t)sizeof(struct hakios_sensor_rate)) {
			struct hakios_sensor_rate r;
			int error = uiomove((caddr_t)&r, sizeof(r), uio);
			int id;

			if (error != 0) {
				return error;
			}
			id = s10_ssp_id_of(r.type);
			if (id < 0) {
				continue;
			}
			if (r.period_ms != HAKIOS_SENSOR_RATE_OFF && r.period_ms != HAKIOS_SENSOR_RATE_BOOT &&
			    (r.period_ms < S10_RATE_MS_LEAST || r.period_ms > S10_RATE_MS_MOST)) {
				continue;
			}
			lck_mtx_lock(&s10_sens_lock);
			if (s10_rate_ms[id] != r.period_ms) {
				s10_rate_ms[id] = r.period_ms;
				s10_rate_pending |= (1ull << id);
			}
			lck_mtx_unlock(&s10_sens_lock);
		}
		return 0;
	}
	uio_setresid(uio, 0);
	return 0;
}

static const struct cdevsw s10_sensors_cdevsw = {
	.d_open = s10_sensors_open,
	.d_close = s10_sensors_close,
	.d_read = s10_sensors_read,
	.d_write = s10_sensors_write,
	.d_ioctl = eno_ioctl,
	.d_stop = eno_stop,
	.d_reset = eno_reset,
	.d_select = eno_select,
	.d_mmap = eno_mmap,
	.d_strategy = eno_strat,
	.d_type = 0,
};

void hakios_bcm_gps_sensors_init(void);

void
hakios_bcm_gps_sensors_init(void)
{
	uint32_t g = 0, a = 1;
	int major;

	if (s10_sens_dev_made) {
		return;
	}
	if (!PE_parse_boot_argn("gps", &g, sizeof(g)) || g == 0) {
		return;
	}
	if (PE_parse_boot_argn("als", &a, sizeof(a)) && a == 0) {
		return;
	}
	major = cdevsw_add(-1, &s10_sensors_cdevsw);
	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666,
	    HAKIOS_SENSORS_NAME) == NULL) {
		say("gps: sensors: /dev/%s could not be made\n", HAKIOS_SENSORS_NAME);
		return;
	}
	s10_sens_dev_made = true;
	say("gps: sensors: /dev/%s made (for backboardd CoreBrightness ALS)\n", HAKIOS_SENSORS_NAME);
}

static void ssp_rx_rpc(const uint8_t *d, uint16_t len);

/* A few of the application's RPCs, in hex and text, then quiet (it streams data). */
static uint32_t rpc_logged;

/* gl751: with the facilities on, the engine logs hundreds of lines a second (137k
 * in 300 s). Keep ONCHIP_NMEA and the handful of lines that show engine state;
 * gps_log_all=1 restores the full log. */
static uint32_t hub_log_shown;
static uint32_t log_all;

static void meif_rx(const uint8_t *d, uint16_t n);

static void
tl_hex(char *out, size_t room, const uint8_t *p, uint16_t n)
{
	size_t k = 0;

	for (uint16_t i = 0; i < n && k + 4 < room; i++) {
		k += (size_t)snprintf(out + k, room - k, " %02x", p[i]);
	}
}

static void
tl_ascii(char *out, size_t room, const uint8_t *p, uint16_t n)
{
	size_t k = 0;

	for (uint16_t i = 0; i < n && k + 1 < room; i++) {
		out[k++] = (p[i] >= 0x20 && p[i] < 0x7f) ? (char)p[i] : '.';
	}
	out[k] = 0;
}

/* ---- the on-chip engine's NMEA, for user space --------------------------------- */
/*
 * ONCHIP_NMEA arrives inside the hub's log text (RPC 0x19): "ONCHIP_NMEA[0][$GPGGA,...]".
 * gnssd reads the sentences from /dev/hakios-nmea exactly as it reads a FIFO (-n) and hands
 * the fixes to locationd over Apple's gpsd protocol. This is the split Samsung's lhd/gpsd
 * have: the transport in the kernel, the NMEA/gpsd state machine in user space.
 */
SYSCTL_DECL(_kern_hakios);      /* the node is drivers/core/hakios.platform.c's */

#define NMEA_RING (16 * 1024)
static uint8_t nmea_ring[NMEA_RING];
static uint32_t nmea_head, nmea_tail;
static LCK_GRP_DECLARE(nmea_lck_grp, "hakios_nmea");
static LCK_MTX_DECLARE(nmea_lock, &nmea_lck_grp);

static void
nmea_post(const char *line, size_t n)
{
	lck_mtx_lock(&nmea_lock);
	if (NMEA_RING - (nmea_head - nmea_tail) > n) {
		for (size_t i = 0; i < n; i++) {
			nmea_ring[nmea_head++ % NMEA_RING] = (uint8_t)line[i];
		}
		nmea_ring[nmea_head++ % NMEA_RING] = '\n';
	}
	lck_mtx_unlock(&nmea_lock);
}

/* kern.hakios.nmea: everything posted since the last read, as text. gnssd polls it (its -n
 * "sysctl:kern.hakios.nmea"): a cdev made from this driver's thread panicked the serial console
 * in gl736-gl738 ("Console I/O from interrupt-disabled context"), so this path never touches
 * devfs. */
static int
nmea_sysctl SYSCTL_HANDLER_ARGS
{
	uint8_t buf[1024];
	size_t n = 0;

	lck_mtx_lock(&nmea_lock);
	while (nmea_head != nmea_tail && n < sizeof(buf)) {
		buf[n++] = nmea_ring[nmea_tail++ % NMEA_RING];
	}
	lck_mtx_unlock(&nmea_lock);
	if (n == 0) {
		return 0;
	}
	return SYSCTL_OUT(req, buf, n);
}
SYSCTL_PROC(_kern_hakios, OID_AUTO, nmea, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    nmea_sysctl, "A", "the on-chip GNSS engine's ONCHIP_NMEA sentences since the last read");
SYSCTL_UINT(_kern_hakios, OID_AUTO, als_lux, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &als_lux, 0,
    "ambient light in lux (Galaxy S10 BCM4775 SSP TMD4910)");
SYSCTL_INT(_kern_hakios, OID_AUTO, als_cct, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &als_cct, 0,
    "ambient color temperature in K (Galaxy S10 BCM4775 SSP TMD4910)");
SYSCTL_UINT(_kern_hakios, OID_AUTO, als_samples, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_KERN, &als_samples, 0,
    "ambient light sample count (Galaxy S10 BCM4775 SSP TMD4910)");

static const char *
tl_find(const char *text, const char *needle)
{
	for (size_t i = 0; text[i] != 0; i++) {
		size_t j = 0;

		while (needle[j] != 0 && text[i + j] == needle[j]) {
			j++;
		}
		if (needle[j] == 0) {
			return text + i;
		}
	}
	return NULL;
}

/* "ONCHIP_NMEA[0][$GPGGA,...]" -> the sentence between the second '[' and the ']'. */
static void
nmea_take(const char *text)
{
	const char *s = tl_find(text, "ONCHIP_NMEA[");
	const char *e;

	if (s == NULL) {
		return;
	}
	s = tl_find(s, "][");
	if (s == NULL) {
		return;
	}
	s += 2;
	e = tl_find(s, "]");
	if (e != NULL && e > s) {
		nmea_post(s, (size_t)(e - s));
	}
}

/* A plain substring test: the kernel's libkern has no strstr. */
static bool
tl_has(const char *text, const char *needle)
{
	for (size_t i = 0; text[i] != 0; i++) {
		size_t j = 0;

		while (needle[j] != 0 && text[i + j] == needle[j]) {
			j++;
		}
		if (needle[j] == 0) {
			return true;
		}
	}
	return false;
}

/* The RPCs of a packet's payload: RPC 0x03 is the version [u32 asic][u32 rom][u32 patch level]; the app's
 * SENSOR_RSP (0x21) and SENSOR_REQ (0x20) carry its sensor frames, and everything else is logged for the record. */
static void
tl_rpcs(const uint8_t *p, uint16_t n)
{
	size_t at = 0;
	uint16_t id, len;
	const uint8_t *d;

	while (shub_rpc_next(p, n, &at, &id, &d, &len) == 1) {
		char hex[400], text[72];

		if (id == SHUB_RPC_VERSION && len >= 12) {
			hubver.asic = shub_le32(d);
			hubver.rom = shub_le32(d + 4);
			hubver.patch = shub_le32(d + 8);
			hubver.seen = true;
			say("gps: ROM: version: ASIC %08x, ROM %08x, patch %08x\n", hubver.asic, hubver.rom, hubver.patch);
			continue;
		}
		/* The GNSS side's RPCs (lhd's names: 0x1C Start, 0x1E TxNavigation, 0x1F RxNavigation, 0x38 GnssControl)
		 * are always shown; the rest is limited, because the app streams its logs. The hub log (0x19) is
		 * what carries the on-chip engine's ONCHIP_NMEA lines, so it is shown too. */
		if (id == SHUB_RPC_LOG && len >= 2) {
			uint16_t tn = shub_le16(d);

			if (tn <= len - 2) {
				char ltext[200];

				tl_ascii(ltext, sizeof(ltext), d + 2, tn);
				nmea_take(ltext);
				if (tl_has(ltext, "ONCHIP_NMEA")) {
					if (log_all) {
						say("gps: NMEA: %s\n", ltext);
					}
				} else if (log_all || hub_log_shown < 16) {
					say("gps: GNSS: hub log: %s\n", ltext);
					hub_log_shown++;
				}
			}
			continue;
		}
		if (id == 0x18) {
			/* the hub's assert record: always show it, even after the RPC log limit */
			tl_hex(hex, sizeof(hex), d, len < 80 ? len : 80);
			tl_ascii(text, sizeof(text), d, len < 60 ? len : 60);
			say("gps: app: RPC 18 ASSERT, %u bytes:%s |%s|\n", len, len ? hex : " (none)", text);
			continue;
		}
		if (id == SHUB_RPC_SENSOR_RSP) {
			ssp_rx_rpc(d, len);
			if (rpc_logged < 8) {
				rpc_logged++;
				tl_hex(hex, sizeof(hex), d, len < 80 ? len : 80);
				tl_ascii(text, sizeof(text), d, len < 60 ? len : 60);
				say("gps: app: RPC %x, %u bytes:%s |%s|\n", id, len, len ? hex : " (none)", text);
			}
			continue;
		}
		if (id != 0x1c && id != 0x1e && id != 0x1f && id != 0x38 && rpc_logged >= 40) {
			continue;
		}
		rpc_logged++;
		if (id == 0x1f) {
			meif_rx(d, len);
		}
		tl_hex(hex, sizeof(hex), d, len < 80 ? len : 80);
		tl_ascii(text, sizeof(text), d, len < 60 ? len : 60);
		say("gps: app: RPC %x, %u bytes:%s |%s|\n", id, len, len ? hex : " (none)", text);
	}
}

static int
tl_feed(const char *what, const uint8_t *d, size_t n)
{
	int packets = 0;

	for (size_t i = 0; i < n; i++) {
		struct shub_pkt p;
		char line[160];
		size_t k = 0;
		int r;

		if (shub_tl_byte(&tlrx, d[i]) != SHUB_TL_PACKET) {
			continue;
		}
		r = shub_tl_parse(tlrx.buf, tlrx.len, &p);
		if (r != SHUB_TL_OK) {
			say("gps: ROM: %s: a %zu-byte packet, refused (%d)\n", what, tlrx.len, r);
			continue;
		}
		packets++;
		tlstate.packets++;
		if (p.flags & SHUB_F_RELIABLE_ACK) {
			tlstate.rel_acked_id = p.detail[2];
			tlstate.rel_acked = true;
		}
		if (p.flags & SHUB_F_INTERNAL) {
			if (p.size >= 8 && p.payload[0] == SHUB_TLI_SEQ_RESPONSE) {
				tlstate.tx_seq = (uint8_t)(p.payload[2] + 1);
				tlstate.tx_rel = (uint8_t)(p.payload[4] + 1);
				tlstate.rx_seq = p.payload[5];
				tlstate.synced = true;
				say("gps: ROM: sync answered: next seq %u, next reliable %u\n", tlstate.tx_seq, tlstate.tx_rel);
			}
			continue;
		}
		tlstate.rx_seq = p.seq;
		if (p.flags & SHUB_F_RELIABLE) {
			uint8_t rel = p.detail[1];

			if (tlstate.rx_rel_any && rel == tlstate.rx_rel) {
				tlstate.owed_ack = true;
				tlstate.owed_flags = SHUB_F_RELIABLE_ACK;
				tlstate.owed_rel = rel;
				continue;
			}
			tlstate.rx_rel = rel;
			tlstate.rx_rel_any = true;
			tlstate.owed_ack = true;
			tlstate.owed_flags = SHUB_F_RELIABLE_ACK;
			tlstate.owed_rel = rel;
		}
		tl_rpcs(p.payload, p.size);
		if (p.size > 0) {
			if (log_all || tlstate.packets <= 100) {
				for (uint16_t j = 0; j < p.size && j < 20 && k + 4 < sizeof(line); j++) {
					k += (size_t)snprintf(line + k, sizeof(line) - k, " %02x", p.payload[j]);
				}
				say("gps: ROM: %s: packet seq %u flags %x size %u:%s\n", what, p.seq, p.flags, p.size, line);
			}
		} else if ((p.flags & SHUB_F_GARBAGE) && tlstate.garbage++ < 4) {
			say("gps: ROM: %s: the hub saw %u garbage bytes\n", what, p.detail[5]);
		}
	}
	return packets;
}

static void
tl_pay_ack(void)
{
	struct shub_pkt p = { 0 };
	uint8_t b[32];
	size_t n;

	if (!tlstate.owed_ack) {
		return;
	}
	tlstate.owed_ack = false;
	p.seq = tlstate.tx_seq;
	p.flags = (uint16_t)(SHUB_F_ACK | tlstate.owed_flags);
	p.detail[0] = tlstate.rx_seq;
	p.detail[2] = tlstate.owed_rel;
	p.detail[3] = tlstate.owed_rel;
	n = shub_tl_build(b, sizeof(b), &p);
	if (n != 0 && ssi_stream_write(b, n)) {
		tlstate.tx_seq++;
	}
}

/* Parse an S10 HUB2AP SSP data frame (21-byte LIGHT_SENSOR samples). */
static void
ssp_parse_s10_frame(const uint8_t *p, size_t len)
{
	size_t at = 0;

	ssp_st.frames++;
	while (at < len) {
		size_t rec_at = at;
		uint8_t rec = p[at++];

		switch (rec) {
		case SSP_REC_SENSOR_INIT:
			ssp_st.init_done++;
			break;
		case SSP_REC_TIME_SYNC:
		case SSP_REC_RESET:
			break;
		case SSP_REC_TIMESTAMP_OFF:
			if (at + 8 > len) {
				goto bad;
			}
			at += 8;
			break;
		case SSP_REC_META:
			if (at + 2 > len) {
				goto bad;
			}
			at += 2;
			break;
		case SSP_REC_GYRO_CAL:
			if (at + 12 > len) {
				goto bad;
			}
			at += 12;
			break;
		case SSP_REC_MAG_CAL:
			if (at + 13 > len) {
				goto bad;
			}
			at += 13;
			break;
		case SSP_REC_COLLECT_BIGDATA:
			if (at + 2 > len) {
				goto bad;
			}
			if (p[at] == 0x01 && (p[at + 1] == SSP_ACCEL || p[at + 1] == SSP_GYRO)) {
				if (at + 19 > len) {
					goto bad;
				}
				at += 19;
			} else {
				at += 2;
			}
			break;
		case SSP_REC_SCONTEXT:
			if (at + 72 > len) {
				goto bad;
			}
			at += 72;
			break;
		case SSP_REC_DEBUG: {
			size_t n;

			if (at + 2 > len) {
				goto bad;
			}
			n = shub_le16(p + at);
			at += 2;
			if (at + n > len) {
				goto bad;
			}
			if (ssp_st.debug_logged < 16) {
				char txt[160];

				tl_ascii(txt, sizeof(txt), p + at, (uint16_t)(n < 150 ? n : 150));
				if (ssp_st.debug_logged < 4 || tl_has(txt, "LIGHT") || tl_has(txt, "Light") ||
				    tl_has(txt, "ALS") || tl_has(txt, "TMD") || tl_has(txt, "4910") ||
				    tl_has(txt, "PANEL") || tl_has(txt, "Panel") || tl_has(txt, "Brt")) {
					say("gps: SSP: dbg: %s\n", txt);
					ssp_st.debug_logged++;
				}
			}
			at += n;
			break;
		}
		case SSP_REC_SAMPLE:
		case SSP_REC_VDIS_SAMPLE: {
			uint8_t sensor, sz;

			if (at >= len) {
				goto bad;
			}
			sensor = p[at++];
			sz = sensor < SSP_SENSORS ? ssp_s10_sample_size[sensor] : 0;
			if (sz == 0 || at + sz + 8 > len) {
				goto bad;
			}
			if (sensor == SSP_ACCEL) {
				const uint8_t *d = p + at;
				int16_t x = (int16_t)shub_le16(d);
				int16_t y = (int16_t)shub_le16(d + 2);
				int16_t z = (int16_t)shub_le16(d + 4);
				uint64_t hub_ns = (uint64_t)shub_le32(d + sz) | ((uint64_t)shub_le32(d + sz + 4) << 32);

				if (ssp_st.accel_samples < 3) {
					say("gps: ACCEL: raw[%u] x=%d y=%d z=%d (range=%dg)\n",
					    ssp_st.accel_samples, x, y, z, ssp_st.accel_range > 0 ? ssp_st.accel_range : 8);
				}
				ssp_st.accel_samples++;
				s10_sensors_post_accel(x, y, z, hub_ns);
			} else if (sensor == SSP_GYRO) {
				const uint8_t *d = p + at;
				int32_t x = (int32_t)shub_le32(d);
				int32_t y = (int32_t)shub_le32(d + 4);
				int32_t z = (int32_t)shub_le32(d + 8);
				uint64_t hub_ns = (uint64_t)shub_le32(d + sz) | ((uint64_t)shub_le32(d + sz + 4) << 32);

				if (ssp_st.gyro_samples < 3) {
					say("gps: GYRO: raw[%u] x=%d y=%d z=%d\n", ssp_st.gyro_samples, x, y, z);
				}
				ssp_st.gyro_samples++;
				s10_sensors_post_gyro(x, y, z, hub_ns);
			} else if (sensor == SSP_MAG) {
				const uint8_t *d = p + at;
				int16_t x = (int16_t)shub_le16(d);
				int16_t y = (int16_t)shub_le16(d + 2);
				int16_t z = (int16_t)shub_le16(d + 4);
				uint8_t accuracy = d[6];
				uint64_t hub_ns = (uint64_t)shub_le32(d + sz) | ((uint64_t)shub_le32(d + sz + 4) << 32);

				/* diag_start_xudaz */
				if (ssp_st.mag_samples < 3 ||
				    (ssp_st.mag_samples <= 200 && (ssp_st.mag_samples % 40) == 0)) {
					hakios_say("[gl1500-diag] gps: MAG raw[%u] x=%d y=%d z=%d acc=%u ovf=%u\n",
					    ssp_st.mag_samples, (int)x, (int)y, (int)z, (unsigned)accuracy, (unsigned)d[7]);
				}
				/* diag_end_xudaz */
				ssp_st.mag_samples++;
				s10_sensors_post_mag(x, y, z, accuracy, hub_ns);
			} else if (sensor == SSP_PROXIMITY) {
				const uint8_t *d = p + at;
				uint8_t near = d[0];
				uint16_t adc = shub_le16(d + 1);
				uint64_t hub_ns = (uint64_t)shub_le32(d + sz) | ((uint64_t)shub_le32(d + sz + 4) << 32);

				ssp_st.prox_samples++;
				if (ssp_st.prox_ignore_until != 0 && mach_absolute_time() < ssp_st.prox_ignore_until) {
					/* TMD4910 emits a transient near=1 sample ~100 ms after power-on before auto-cal settles. */
				} else {
					ssp_st.prox_ignore_until = 0;
					ssp_st.prox_last = near ? 1 : 0;
					s10_sensors_post_proximity(near, adc, hub_ns);
				}
			} else if (sensor == SSP_LIGHT) {
				const uint8_t *d = p + at;
				uint32_t lux = shub_le32(d);
				int32_t cct = (int32_t)shub_le32(d + 4);
				uint16_t r = shub_le16(d + 8);
				uint16_t g = shub_le16(d + 10);
				uint16_t b = shub_le16(d + 12);
				uint16_t w = shub_le16(d + 14);
				uint16_t gain = shub_le16(d + 16);
				uint16_t atime = shub_le16(d + 18);
				uint8_t brt = d[20];
				uint64_t now = mach_absolute_time(), five_s;

				uint64_t hub_ns = (uint64_t)shub_le32(d + sz) | ((uint64_t)shub_le32(d + sz + 4) << 32);

				if (als_raw_logged < 5) {
					char rhex[3 * 24 + 1];

					tl_hex(rhex, sizeof(rhex), d, sz);
					say("gps: ALS: raw[%u] (%u bytes):%s\n", als_raw_logged, sz, rhex);
					als_raw_logged++;
				}
				als_lux = lux;
				als_cct = cct;
				als_samples++;
				s10_sensors_post_light(lux, cct, hub_ns);
				nanoseconds_to_absolutetime(5ULL * NSEC_PER_SEC, &five_s);
				uint32_t diff = lux > als_say_lux ? lux - als_say_lux : als_say_lux - lux;
				if (als_samples <= 10 || als_say_at == 0 || now - als_say_at >= five_s ||
				    (diff >= 5u && diff * 4u >= als_say_lux)) {
					say("gps: ALS: lux=%u cct=%d rgbw=%u/%u/%u/%u gain=%u atime=%u brt=%u (samples=%u readers=%u)\n",
					    lux, cct, r, g, b, w, gain, atime, brt, als_samples, s10_q_readers);
					als_say_at = now;
					als_say_lux = lux;
				}
				hakios_s6e3ha9_als_update(lux);
			}
			at += sz + 8;
			break;
		}
		default:
			goto bad;
		}
		continue;
bad:
		if (ssp_st.frame_errors++ < 8) {
			char fhex[3 * 36 + 1];

			tl_hex(fhex, sizeof(fhex), p + rec_at, (uint16_t)((len - rec_at) < 36 ? (len - rec_at) : 36));
			say("gps: SSP: frame (%zu bytes) stopped at %zu (rec 0x%02x):%s\n", len, rec_at, rec, fhex);
			/* diag_start_xudaz */
			hakios_say("[gl1500-diag] gps: SSP: bad frame (%zu bytes) at %zu rec=0x%02x:%s\n", len, rec_at, rec, fhex);
			/* diag_end_xudaz */
		}
		return;
	}
}

static void
ssp_drain_rx(void)
{
	uint16_t opts;
	const uint8_t *d;
	size_t n, used;
	int k;

	while ((k = shub_ssp_rx_peek(&ssprx, &opts, &d, &n, &used)) != SSP_RX_NONE) {
		if (k == SSP_RX_DATA) {
			ssp_parse_s10_frame(d, n);
		} else {
			ssp_st.answered = true;
			ssp_st.answer_opts = opts;
			ssp_st.answer_len = (uint16_t)(n < sizeof(ssp_st.answer) ? n : sizeof(ssp_st.answer));
			memcpy(ssp_st.answer, d, ssp_st.answer_len);
			ssprx.want_read = 0;
		}
		shub_ssp_rx_consume(&ssprx, used);
	}
}

static void
ssp_rx_rpc(const uint8_t *d, uint16_t len)
{
	uint16_t plen;
	size_t take;

	if (len < 2) {
		return;
	}
	plen = shub_le16(d);
	take = plen <= (uint16_t)(len - 2) ? (size_t)plen : (size_t)(len - 2);
	if (take == 0) {
		return;
	}
	shub_ssp_rx_add(&ssprx, d + 2, take);
	ssp_drain_rx();
}

static void ssp_apply_rates(void);
static bool ssp_applying_rates;

/* Read SSI stream frames for `ms`, both read commands, and hand every byte to the TL receiver. */
static int
ssi_tl_read_ex(const char *what, int ms, bool quiet)
{
	static uint8_t d[4096];
	uint8_t status = 0;
	uint32_t len = 0;
	size_t n;
	int packets = 0, rawonly = 0;
	unsigned reads = 0, empty = 0;

	for (int i = 0; i < ms / 10; i++) {
		int got;

		n = ssi_stream_read_cmd(0x10, d, sizeof(d), &status, &len);
		if (n == 0) {
			n = ssi_stream_read_cmd(0x30, d, sizeof(d), &status, &len);
		}
		if (n != 0) {
			/* gl749: after the ME log stopped, the hub returned status 16, length 128,
			 * all-zero payloads for ~110 s and then suddenly released 34 real packets
			 * (ff22-ff27). Try the half-duplex READ_TRANS command when that happens:
			 * the write-transaction form may be what leaves the hub's TX path stuck. */
			if (bytes_zero(d, n)) {
				uint8_t status2 = 0;
				uint32_t len2 = 0;
				size_t n2 = ssi_stream_read_cmd(0x30, d, sizeof(d), &status2, &len2);

				if (n2 != 0 && !bytes_zero(d, n2)) {
					n = n2;
					status = status2;
					len = len2;
				}
			}
			/* a packet may continue in the next frame */
			reads++;
			got = tl_feed(what, d, n);
			tl_pay_ack();
			packets += got;
			if (got == 0) {
				/* gl744: with the log facilities on, the hub kept HOST_REQ high and
				 * returned status 15, length 128 with no TL bytes in them (the same
				 * "status 15, length 128" gl690 saw; gl745 showed those 128 bytes are
				 * all zero). Looping on those without a pause burned the whole 120 s
				 * window in seconds, so ff01 and the engine's lines were never read.
				 * Pace them like idle reads, and show what it was the first three times. */
				empty++;
				if (!quiet && rawonly < 3) {
					char hex[3 * 24 + 1];
					size_t k = 0, m = n < 24 ? n : 24;

					for (size_t j = 0; j < m; j++) {
						k += (size_t)snprintf(hex + k, sizeof(hex) - k, " %02x", d[j]);
					}
					say("gps: ROM: %s: %zu bytes without a packet (status %02x, len %u):%s\n",
					    what, n, status, len, hex);
					rawonly++;
				}
				delay(10000);
			}
		} else {
			empty++;
			delay(10000);
		}
		if (ssp_st.als_enabled && !ssp_applying_rates && (i % 5) == 4 && s10_rate_pending != 0) {
			ssp_apply_rates();
		}
		if (!quiet && (i % 1000) == 999) {
			say("gps: ROM: %s: %d s: %d packets, %u reads, %u empty, last status %02x len %u, "
			    "HOST_REQ %u MCU_RESP %u\n", what, (i + 1) / 100, packets, reads, empty, status, len,
			    pin_get(alive, HOST_REQ_BANK, HOST_REQ_PIN), pin_get(peric0, MCU_RESP_BANK, MCU_RESP_PIN));
		}
	}
	if (!quiet && packets == 0) {
		say("gps: ROM: %s: nothing (last status %02x, length %u, HOST_REQ %u, MCU_RESP %u)\n", what, status, len,
		    pin_get(alive, HOST_REQ_BANK, HOST_REQ_PIN), pin_get(peric0, MCU_RESP_BANK, MCU_RESP_PIN));
	}
	return packets;
}

static int
ssi_tl_read(const char *what, int ms)
{
	return ssi_tl_read_ex(what, ms, false);
}

/* One reliable packet, resent until the hub's RELIABLE_ACK names this reliable sequence number (the S9 driver's
 * send_reliable()). Everything read meanwhile goes through the TL receiver. `ack_ms` is how long each try waits:
 * 300 ms is right for the small RPCs, but the ESW block writes at 0x44b00 (gl707) took longer. */
static bool
tl_send_reliable_ms(const uint8_t *payload, uint16_t size, int ack_ms)
{
	uint8_t pkt[SHUB_TL_MAX + 32];
	struct shub_pkt p = { 0 };

	for (int tries = 0; tries < 6; tries++) {
		size_t n;

		p.seq = tlstate.tx_seq;
		p.flags = SHUB_F_RELIABLE;
		p.detail[1] = tlstate.tx_rel;
		p.payload = payload;
		p.size = size;
		n = shub_tl_build(pkt, sizeof(pkt), &p);
		if (n == 0 || !ssi_stream_write(pkt, n)) {
			return false;
		}
		tlstate.rel_acked = false;
		for (int i = 0; i < ack_ms / 10; i++) {          /* the acknowledgement */
			static uint8_t d[2048];
			uint8_t status = 0;
			uint32_t len = 0;
			size_t got;

			got = ssi_stream_read_cmd(0x10, d, sizeof(d), &status, &len);
			if (got == 0) {
				got = ssi_stream_read_cmd(0x30, d, sizeof(d), &status, &len);
			}
			/* gl759: the hub answers status 16/len 128 with all-zero payloads while its log
			 * stream is running; without the half-duplex retry the ACK behind them never comes out. */
			if (got != 0 && bytes_zero(d, got)) {
				uint8_t status2 = 0;
				uint32_t len2 = 0;
				size_t got2 = ssi_stream_read_cmd(0x30, d, sizeof(d), &status2, &len2);

				if (got2 != 0 && !bytes_zero(d, got2)) {
					got = got2;
				}
			}
			if (got != 0) {
				(void)tl_feed("reliable", d, got);
				tl_pay_ack();
				if (tlstate.rel_acked && tlstate.rel_acked_id == tlstate.tx_rel) {
					tlstate.tx_rel++;
					tlstate.tx_seq++;
					return true;
				}
			}
			delay(10000);
		}
	}
	return false;
}

static bool
tl_send_reliable(const uint8_t *payload, uint16_t size)
{
	return tl_send_reliable_ms(payload, size, 300);
}

/* autobaud, the transport's sync, and the version: false when the hub did not answer the sync or the version. */
static bool
rom_sync(void)
{
	uint8_t burst[36], pkt[64], payload[8];
	struct shub_pkt p = { 0 };
	uint8_t req[2] = { SHUB_TLI_SEQ_REQUEST, 1 };
	size_t n;

	memset(burst, 0x80, sizeof(burst));
	if (!ssi_stream_write(burst, sizeof(burst))) {
		say("gps: ROM: the autobaud burst not sent\n");
		return false;
	}
	delay(100000);

	p.seq = 1;
	p.flags = SHUB_F_INTERNAL | SHUB_F_IGNORE_SEQID;
	p.payload = req;
	p.size = sizeof(req);
	n = shub_tl_build(pkt, sizeof(pkt), &p);
	if (n == 0 || !ssi_stream_write(pkt, n)) {
		say("gps: ROM: the sync request not sent\n");
		return false;
	}
	(void)ssi_tl_read("sync answer", 1000);
	if (!tlstate.synced) {
		say("gps: ROM: no sync answer\n");
		return false;
	}

	/* The version is a reliable RPC 0x00 (the S9 driver's ask_version()); the hub answers a RELIABLE_ACK and then
	 * RPC 0x03 [u32 asic][u32 rom][u32 patch]. */
	p.size = (uint16_t)shub_rpc_put(payload, SHUB_RPC_VERSION_REQ, NULL, 0);
	if (!tl_send_reliable(payload, p.size)) {
		say("gps: ROM: the version request not acknowledged\n");
		return false;
	}
	for (int i = 0; i < 100 && !hubver.seen; i++) {
		uint8_t d[600];
		uint8_t status = 0;
		uint32_t len = 0;
		size_t got;

		got = ssi_stream_read_cmd(0x10, d, sizeof(d), &status, &len);
		if (got == 0) {
			got = ssi_stream_read_cmd(0x30, d, sizeof(d), &status, &len);
		}
		if (got != 0) {
			(void)tl_feed("version", d, got);
			continue;
		}
		delay(10000);
	}
	return hubver.seen;
}

/* Write the application: every record of the patch as RPC 0x05 [u32 address][u16 n][data] in a reliable packet,
 * acknowledged before the next (the S9 driver's load_patch()). */
static bool
rom_download(void)
{
	struct shub_patch_info info;
	size_t at = 0;
	uint32_t addr, sent = 0;
	const uint8_t *rec;
	uint16_t n;
	uint8_t pay[SHUB_TL_MAX];

	if (!shub_patch_check(bcm4775_patch, BCM4775_PATCH_SIZE, &info)) {
		say("gps: ROM: the patch is not writes only\n");
		return false;
	}
	say("gps: ROM: patch: %u writes, %u bytes, %08x-%08x; sending\n", info.records, info.bytes, info.lo, info.hi);
	while (shub_patch_next(bcm4775_patch, BCM4775_PATCH_SIZE, &at, &addr, &rec, &n) == 1) {
		uint8_t body[6 + SHUB_PATCH_MAX_RECORD];
		size_t k;

		shub_put32(body, addr);
		body[4] = (uint8_t)n;
		body[5] = (uint8_t)(n >> 8);
		memcpy(body + 6, rec, n);
		k = shub_rpc_put(pay, SHUB_RPC_WRITE_MEM, body, (uint16_t)(6 + n));
		if (!tl_send_reliable(pay, (uint16_t)k)) {
			say("gps: ROM: write %u of %u (%08x, %u bytes) not acknowledged; stopping\n", sent + 1, info.records,
			    addr, n);
			return false;
		}
		sent++;
		if (sent % 50 == 0) {
			say("gps: ROM: %u of %u written\n", sent, info.records);
		}
	}
	/* gl771: S10 stock gpsd's GlMeSrdRfInit4755::ProgramArRegs() (0x35ac78) skips all AR register writes
	 * for RF rev 4 modes 1, 2, 5 (mask 0x26), letting the 4-seg ESW (@394878) keep its own analog radio
	 * configuration. The 2017 bcm_sensorhub_a1 patch's ProgramArRegs (0x008626a0) still writes a 104-entry
	 * legacy AR table at 0x00831744 (mode 1) via ROM loader 0x000d5a61, which stops at reg == 0xFFFF
	 * (native terminator at 0x00831a84 is u32 0x0000ffff, u32 0x0000ffff). Overwrite the first entry at
	 * 0x00831744 with that terminator before starting the hub so mode 1 matches stock gpsd. */
	{
		static const uint8_t ar_term[8] = { 0xff, 0xff, 0x00, 0x00, 0xff, 0xff, 0x00, 0x00 };
		uint8_t body[6 + sizeof(ar_term)];
		size_t k;

		shub_put32(body, 0x00831744u);
		body[4] = (uint8_t)sizeof(ar_term);
		body[5] = 0;
		memcpy(body + 6, ar_term, sizeof(ar_term));
		k = shub_rpc_put(pay, SHUB_RPC_WRITE_MEM, body, (uint16_t)sizeof(body));
		if (tl_send_reliable(pay, (uint16_t)k)) {
			say("gps: ROM: AR table cut applied at 00831744 (mode 1 -> 0 writes, matching stock gpsd)\n");
		} else {
			say("gps: ROM: AR table cut at 00831744 not acknowledged\n");
		}
	}
	say("gps: ROM: all %u writes sent; starting it at 00800161\n", sent);
	return true;
}

/* A MEIF message to the on-chip engine (Scion's S9 reading of gpsd): [u16 id][u16 len][u16 serial][payload]
 * [u16 sum], framed as A5 93 ... A5 68 with every A5 doubled; sent in RPC 0x1E [u16 n][bytes]. len covers
 * everything before the sum, and the sum adds those bytes. */
/* The chip answers SPI frames only while MCU_RESP is high: after a RESET the ME reinitialises the baseband (its
 * own bri pass), MCU_RESP dips, and frames sent in that window are dropped (gl709: SW_UPLOAD and IDLE got no
 * acknowledgement, and the read right after said MCU_RESP 0). Wait for the pin, and keep reading the SSI stream
 * while doing so: gl711 waited on the pin alone and the chip stayed low (its transmit buffer was never drained). */
static bool
mcu_ready(uint32_t ms)
{
	if (pin_get(peric0, MCU_RESP_BANK, MCU_RESP_PIN)) {
		return true;
	}
	for (uint32_t i = 0; i < ms; i++) {
		static uint8_t d[2048];
		uint8_t status = 0;
		uint32_t len = 0;
		size_t got;

		if (pin_get(peric0, MCU_RESP_BANK, MCU_RESP_PIN)) {
			return true;
		}
		got = ssi_stream_read_cmd(0x10, d, sizeof(d), &status, &len);
		if (got == 0) {
			got = ssi_stream_read_cmd(0x30, d, sizeof(d), &status, &len);
		}
		if (got != 0) {
			(void)tl_feed("mcu", d, got);
			tl_pay_ack();
			continue;
		}
		/* Samsung's bcm477x_hello() (bcm_gps_spi.c): while the chip has not answered,
		 * pulse MCU_REQ low for 1 ms and high again every 20 ms. A level held high since
		 * power-on is not a hello edge; after the ME's own reset the ESW came back but
		 * left MCU_RESP low (gl729: RESET #2, then 0 packets and the pin never rose). */
		if (i && (i % 20) == 0) {
			pin_dat(peric0, MCU_REQ_BANK, MCU_REQ_PIN, false);
			delay(1000);
			pin_dat(peric0, MCU_REQ_BANK, MCU_REQ_PIN, true);
		}
		delay(1000);
	}
	return pin_get(peric0, MCU_RESP_BANK, MCU_RESP_PIN);
}

/* Send raw SSP bytes inside RPC 0x20 [u16 len][bytes] on the shared BCM4775 TL stream. */
static bool
ssp_send_raw(const uint8_t *buf, uint16_t len)
{
	uint8_t body[2 + 64], pay[16 + 2 + 64], pkt[128];
	struct shub_pkt p = { 0 };
	size_t k, n;

	if (len > 64) {
		return false;
	}
	(void)mcu_ready(1000);
	body[0] = (uint8_t)len;
	body[1] = (uint8_t)(len >> 8);
	memcpy(body + 2, buf, len);
	k = shub_rpc_put(pay, SHUB_RPC_SENSOR_REQ, body, (uint16_t)(len + 2));
	p.seq = tlstate.tx_seq;
	p.flags = 0;
	if (tlstate.owed_ack) {
		p.flags = (uint16_t)(SHUB_F_ACK | tlstate.owed_flags);
		p.detail[0] = tlstate.rx_seq;
		p.detail[2] = tlstate.owed_rel;
		p.detail[3] = tlstate.owed_rel;
		tlstate.owed_ack = false;
	}
	p.payload = pay;
	p.size = (uint16_t)k;
	n = shub_tl_build(pkt, sizeof(pkt), &p);
	if (n == 0 || !ssi_stream_write(pkt, n)) {
		return false;
	}
	tlstate.tx_seq++;
	return true;
}

static bool
ssp_wait_answer(int ms)
{
	static uint8_t d[4096];
	uint8_t status = 0;
	uint32_t len = 0;
	uint64_t deadline, dur;

	nanoseconds_to_absolutetime((uint64_t)ms * NSEC_PER_MSEC, &dur);
	deadline = mach_absolute_time() + dur;
	while (!ssp_st.answered && mach_absolute_time() < deadline) {
		size_t got = ssi_stream_read_cmd(0x10, d, sizeof(d), &status, &len);

		if (got == 0) {
			got = ssi_stream_read_cmd(0x30, d, sizeof(d), &status, &len);
		}
		if (got != 0 && bytes_zero(d, got)) {
			uint8_t status2 = 0;
			uint32_t len2 = 0;
			size_t got2 = ssi_stream_read_cmd(0x30, d, sizeof(d), &status2, &len2);

			if (got2 != 0 && !bytes_zero(d, got2)) {
				got = got2;
			}
		}
		if (got != 0) {
			(void)tl_feed("ssp", d, got);
			tl_pay_ack();
			if (ssp_st.answered) {
				return true;
			}
		} else {
			delay(2000);
		}
	}
	return ssp_st.answered;
}

static bool
ssp_cmd_ms(uint8_t cmd, uint16_t type, uint32_t arg, uint8_t *buf, uint16_t len, int timeout_ms, bool quiet)
{
	uint8_t h[9];

	shub_ssp_header(h, cmd, len, type, arg);
	ssp_st.answered = false;
	ssprx.want_read = (type == SSP_AP2HUB_READ) ? len : 0;
	if (!ssp_send_raw(h, sizeof(h))) {
		ssprx.want_read = 0;
		return false;
	}
	if (len == 0) {
		return true;
	}
	if (!ssp_wait_answer(timeout_ms) || SSP_TYPE(ssp_st.answer_opts) != SSP_TYPE(type)) {
		if (!quiet) {
			say("gps: SSP: cmd 0x%02x (type %u len %u): %s (opts 0x%x)\n", cmd, type, len,
			    ssp_st.answered ? "unexpected answer" : "no answer", ssp_st.answered ? ssp_st.answer_opts : 0);
		}
		ssprx.want_read = 0;
		return false;
	}
	if (type == SSP_AP2HUB_READ) {
		uint16_t copy = len < ssp_st.answer_len ? len : ssp_st.answer_len;

		memcpy(buf, ssp_st.answer, copy);
		return true;
	}
	return ssp_send_raw(buf, len);
}

static bool
ssp_cmd(uint8_t cmd, uint16_t type, uint32_t arg, uint8_t *buf, uint16_t len)
{
	return ssp_cmd_ms(cmd, type, arg, buf, len, 1000, false);
}

static void
ssp_send_timestamp(void)
{
	uint8_t m[9 + 8];
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	shub_ssp_header(m, SSP_CURRENT_TIMESTAMP, 8, SSP_AP2HUB_WRITE, 0);
	for (int i = 0; i < 8; i++) {
		m[9 + i] = (uint8_t)(ns >> (8 * i));
	}
	(void)ssp_send_raw(m, sizeof(m));
}

static void
ssp_send_panel_info(bool force)
{
	int32_t brt = 0, aor = 0;
	uint8_t b[8];
	uint64_t now = mach_absolute_time();

	if (!hakios_s6e3ha9_get_panel_info(&brt, &aor)) {
		return;
	}
	if (!force && ssp_st.panel_sent && brt == ssp_st.last_panel_brt && aor == ssp_st.last_panel_aor) {
		return;
	}
	if (!force && ssp_st.panel_retry_at != 0 && now < ssp_st.panel_retry_at) {
		return;
	}
	shub_put32(b, (uint32_t)brt);
	shub_put32(b + 4, (uint32_t)aor);
	if (ssp_cmd_ms(SSP_PANEL_INFORMATION, SSP_AP2HUB_WRITE, 0, b, sizeof(b), force ? 1000 : 800,
	    ssp_st.panel_fails >= 3)) {
		uint64_t pace;

		if (force || !ssp_st.panel_sent) {
			say("gps: SSP: PANEL_INFORMATION (0x91) sent: brightness=%d aor_ratio=%d\n", brt, aor);
		}
		ssp_st.last_panel_brt = brt;
		ssp_st.last_panel_aor = aor;
		ssp_st.panel_sent = true;
		ssp_st.panel_fails = 0;
		nanoseconds_to_absolutetime(500ULL * NSEC_PER_MSEC, &pace);
		ssp_st.panel_retry_at = now + pace;
	} else {
		uint64_t backoff;

		ssp_st.panel_fails++;
		nanoseconds_to_absolutetime(2ULL * NSEC_PER_SEC, &backoff);
		ssp_st.panel_retry_at = now + backoff;
	}
}

static bool
ssp_sensor_on(uint8_t id, uint32_t ms)
{
	uint8_t b[10];

	memset(b, 0, sizeof(b));
	b[0] = id;
	shub_put32(b + 1, ms);
	shub_put32(b + 5, 0u);
	b[9] = 0;
	if (ssp_cmd_ms(SSP_SENSOR_ADD, SSP_AP2HUB_WRITE, 0, b, sizeof(b), 500, false)) {
		ssp_st.enabled |= (1ull << id);
		if (id == SSP_PROXIMITY) {
			uint64_t hold;
			nanoseconds_to_absolutetime(350ULL * NSEC_PER_MSEC, &hold);
			ssp_st.prox_ignore_until = mach_absolute_time() + hold;
			ssp_st.prox_last = 0;
		}
		return true;
	}
	return false;
}

static void
ssp_apply_rates(void)
{
	uint64_t pending;
	uint32_t want[SSP_SENSORS];

	if (ssp_applying_rates) {
		return;
	}
	ssp_applying_rates = true;
	lck_mtx_lock(&s10_sens_lock);
	pending = s10_rate_pending;
	s10_rate_pending = 0;
	memcpy(want, s10_rate_ms, sizeof(want));
	lck_mtx_unlock(&s10_sens_lock);

	for (uint8_t id = 0; pending != 0 && id < SSP_SENSORS; id++) {
		uint32_t ms;
		uint8_t b[10];

		if (!(pending & (1ull << id))) {
			continue;
		}
		pending &= ~(1ull << id);
		if (!(ssp_st.found & (1ull << id))) {
			continue;
		}
		ms = want[id] == HAKIOS_SENSOR_RATE_BOOT ? (id == SSP_ACCEL ? 40u : 0u) : want[id];
		memset(b, 0, sizeof(b));
		b[0] = id;
		if (ms == 0) {
			if ((ssp_st.enabled & (1ull << id)) &&
			    ssp_cmd_ms(SSP_SENSOR_REMOVE, SSP_AP2HUB_WRITE, 0, b, 5, 500, false)) {
				ssp_st.enabled &= ~(1ull << id);
			}
			say("gps: SSP: sensor %u off (asked by user space)%s\n", id,
			    (ssp_st.enabled & (1ull << id)) ? ": NOT taken" : "");
			continue;
		}
		if (ssp_st.enabled & (1ull << id)) {
			shub_put32(b + 1, ms);
			if (ssp_cmd_ms(SSP_CHANGE_DELAY, SSP_AP2HUB_WRITE, 0, b, sizeof(b), 500, false)) {
				say("gps: SSP: sensor %u every %u ms (asked by user space)\n", id, ms);
				continue;
			}
			if (ssp_cmd_ms(SSP_SENSOR_REMOVE, SSP_AP2HUB_WRITE, 0, b, 5, 500, false)) {
				ssp_st.enabled &= ~(1ull << id);
			}
		}
		bool on_ok = ssp_sensor_on(id, ms);
		say("gps: SSP: sensor %u every %u ms (asked by user space): %s\n", id, ms,
		    on_ok ? "on" : "NOT taken");
		/* diag_start_xudaz */
		if (id == SSP_MAG) {
			hakios_say("[gl1500-diag] gps: SSP: MAG on(%u ms) -> %s (found=%u)\n",
			    ms, on_ok ? "ok" : "FAILED", (unsigned)((ssp_st.found >> SSP_MAG) & 1ULL));
		}
		/* diag_end_xudaz */
	}
	ssp_applying_rates = false;
}

static void
ssp_als_init(void)
{
	uint8_t b[10];
	bool who_ok = false;
	uint32_t acc_pos = S10_ACC_POSITION;

	if (!als_enable || ssp_st.als_enabled) {
		return;
	}
	PE_parse_boot_argn("shub_acc_pos", &acc_pos, sizeof(acc_pos));
	if (acc_pos > 7) {
		acc_pos = S10_ACC_POSITION;
	}
	for (int w = 0; w < 10 && ssp_st.init_done == 0; w++) {
		(void)ssi_tl_read_ex("ssp", 100, true);
	}
	say("gps: SSP: init_done=%u frames=%u; probing WHOAMI\n", ssp_st.init_done, ssp_st.frames);
	for (int t = 0; t < 3 && !who_ok; t++) {
		if (t != 0) {
			(void)ssi_tl_read_ex("ssp", 150, true);
		}
		b[0] = 0;
		if (ssp_cmd(SSP_WHOAMI, SSP_AP2HUB_READ, 0, b, 1) && b[0] == SSP_WHOAMI_ANSWER) {
			who_ok = true;
		}
	}
	if (!who_ok) {
		say("gps: SSP: WHOAMI failed (got 0x%02x, want 0x55); ALS not started\n", b[0]);
		return;
	}
	/* Samsung S10 ssp_dev.c init sequence: AP info, glass type, sensor formation, wakeup/resume, timestamp, scan, range, panel info, add light */
	b[0] = 0;       /* AP_TYPE_EXYNOS */
	b[1] = 1;       /* beyond1lte ssp-ap-rev = <0x01> */
	(void)ssp_cmd(SSP_AP_INFORMATION, SSP_AP2HUB_WRITE, 0, b, 2);
	b[0] = 0;       /* beyond1lte ssp-glass-type = <0x00> */
	(void)ssp_cmd(SSP_AP_GLASS_TYPE, SSP_AP2HUB_WRITE, 0, b, 1);
	b[0] = (uint8_t)acc_pos;
	b[1] = (uint8_t)acc_pos;
	b[2] = S10_MAG_POSITION;
	if (ssp_cmd(SSP_SENSOR_FORMATION, SSP_AP2HUB_WRITE, 0, b, 3)) {
		say("gps: SSP: formation A=%u G=%u M=%u\n", acc_pos, acc_pos, S10_MAG_POSITION);
	}
	(void)ssp_cmd(SSP_AP_STATUS_WAKEUP, SSP_AP2HUB_WRITE, 0, NULL, 0);
	(void)ssp_cmd(SSP_AP_STATUS_RESUME, SSP_AP2HUB_WRITE, 0, NULL, 0);
	ssp_send_timestamp();

	memset(b, 0, 8);
	if (ssp_cmd(SSP_SENSOR_SCANNING, SSP_AP2HUB_READ, 0, b, 8)) {
		ssp_st.found = (uint64_t)shub_le32(b) | ((uint64_t)shub_le32(b + 4) << 32);
	}
	ssp_st.accel_range = 8;
	b[0] = 0;
	if (ssp_cmd(SSP_GET_ACCEL_RANGE, SSP_AP2HUB_READ, 0, b, 1) &&
	    (b[0] == 2 || b[0] == 4 || b[0] == 8 || b[0] == 16)) {
		ssp_st.accel_range = (int32_t)b[0];
	}
	say("gps: SSP: WHOAMI 0x55; sensors found %016llx (ACC=%u GYRO=%u LIGHT=%u, accel_range=%dg)\n",
	    ssp_st.found, (unsigned)((ssp_st.found >> SSP_ACCEL) & 1ULL),
	    (unsigned)((ssp_st.found >> SSP_GYRO) & 1ULL),
	    (unsigned)((ssp_st.found >> SSP_LIGHT) & 1ULL), ssp_st.accel_range);

	/* beyond1lte ssp-mag-array (27-byte AKM PDC static matrix, from overlay-0..5.dts). */
	if (ssp_st.found & (1ull << SSP_MAG)) {
		static const uint8_t s10_mag_matrix[27] = {
			0x69, 0x53, 0xba, 0x25, 0x91, 0x0a, 0x00, 0xdb, 0xd3,
			0x37, 0x5f, 0xee, 0xe1, 0x19, 0x00, 0xa8, 0xff, 0x6c,
			0x86, 0x07, 0xbf, 0xfd, 0x5c, 0x63, 0x0a, 0x99, 0x1c,
		};
		uint8_t mat[27];
		bool mat_ok;

		memcpy(mat, s10_mag_matrix, sizeof(mat));
		mat_ok = ssp_cmd(SSP_SET_MAG_MATRIX, SSP_AP2HUB_WRITE, 0, mat, sizeof(mat));
		/* diag_start_xudaz */
		hakios_say("[gl1500-diag] gps: SSP: MAG static matrix (0xFD): %s\n", mat_ok ? "ok" : "failed");
		/* diag_end_xudaz */
	}

	ssp_send_panel_info(true);

	/* MSG2SSP_INST_BYPASS_SENSOR_ADD (0xA1): [sensor=9][delay_ms=200][batch_ms=0][flags=0] */
	if (ssp_sensor_on(SSP_LIGHT, 200u)) {
		ssp_st.als_enabled = true;
		say("gps: ALS: TMD4910 light sensor enabled (200 ms, panel compensation active)\n");
	} else {
		say("gps: ALS: failed to enable TMD4910 light sensor (0xA1)\n");
	}
	/* Start accelerometer immediately (40 ms) so orientation works right away without waiting for GNSS ESW download. */
	if ((ssp_st.found & (1ull << SSP_ACCEL)) && !(ssp_st.enabled & (1ull << SSP_ACCEL))) {
		if (ssp_sensor_on(SSP_ACCEL, 40u)) {
			say("gps: SSP: accelerometer enabled at boot (40 ms)\n");
		}
	}
	/* Proximity stays off at boot so the under-display LED does not blink on the home screen;
	 * backboardd enables it at 20 ms on demand during calls (active detection mode). */
	ssp_st.prox_last = -1;
	ssp_apply_rates();
}

static bool
meif_send_ms(uint16_t id, const uint8_t *payload, uint16_t n, uint8_t serial, int ack_ms)
{
	/* The ESW blocks are ~1030 bytes of payload: msg is 6 + n + 2, and the framed copy can double every A5, so
	 * these are static (and not 160/400 as before, which gl705 overran and crashed the kernel on). */
	static uint8_t msg[1200], frame[2600], body[2700], pay[2800];
	size_t m = 0, at = 0, k;
	uint16_t sum = 0, len = (uint16_t)(6 + n);

	if (!mcu_ready(3000)) {
		say("gps: GNSS: MEIF 0x%x: MCU_RESP stayed low for 3 s\n", id);
	}

	msg[m++] = (uint8_t)(id & 0xff);
	msg[m++] = (uint8_t)(id >> 8);
	msg[m++] = (uint8_t)(len & 0xff);
	msg[m++] = (uint8_t)(len >> 8);
	msg[m++] = serial;
	msg[m++] = 0;
	if (n > 0) {
		memcpy(msg + m, payload, n);
		m += n;
	}
	for (size_t i = 0; i < m; i++) {
		sum = (uint16_t)(sum + msg[i]);
	}
	msg[m++] = (uint8_t)(sum & 0xff);
	msg[m++] = (uint8_t)(sum >> 8);

	frame[at++] = 0xa5;
	frame[at++] = 0x93;
	for (size_t i = 0; i < m; i++) {
		frame[at++] = msg[i];
		if (msg[i] == 0xa5) {
			frame[at++] = 0xa5;
		}
	}
	frame[at++] = 0xa5;
	frame[at++] = 0x68;

	body[0] = (uint8_t)(at & 0xff);
	body[1] = (uint8_t)(at >> 8);
	memcpy(body + 2, frame, at);
	k = shub_rpc_put(pay, 0x1e, body, (uint16_t)(2 + at));
	if (k > SHUB_TL_MAX) {
		/* gl706: the 1020-byte ESW blocks framed to more than the transport's largest packet, and
		 * shub_tl_build() only said 0, so seg 1 never went out. Say the sizes when it happens. */
		say("gps: GNSS: MEIF 0x%x: %u payload -> %zu escaped -> %zu TL, over the %u maximum\n", id, n, at, k,
		    SHUB_TL_MAX);
		return false;
	}
	return tl_send_reliable_ms(pay, (uint16_t)k, ack_ms);
}

static bool
meif_send(uint16_t id, const uint8_t *payload, uint16_t n, uint8_t serial)
{
	return meif_send_ms(id, payload, n, serial, 300);
}

/* MEIF CONFIG_SET (id 6) with gpsd's logging sub-block 0x8001, the one that makes the ME's own log lines
 * (GlMe/GlMeSrd) come back as MEIF DEBUG/LOGGING: [u16 count][u16 0x8001][u16 16][u16 priority][u16 0][u32 mask]
 * [u32 0]. 24 bytes of MEIF length, as gpsd's ConfigureMeLogging sends. */
static bool
meif_logging_on(uint8_t serial)
{
	uint8_t body[18];

	body[0] = 0x01;
	body[1] = 0x00;                         /* one sub-block */
	body[2] = 0x01;
	body[3] = 0x80;                         /* 0x8001 LOGGINGS_CONFIG */
	body[4] = 0x10;
	body[5] = 0x00;                         /* 16 bytes */
	body[6] = 0xff;
	body[7] = 0x00;                         /* priority */
	body[8] = 0x00;
	body[9] = 0x00;
	body[10] = 0xff;                        /* every facility */
	body[11] = 0xff;
	body[12] = 0xff;
	body[13] = 0xff;
	body[14] = 0x00;
	body[15] = 0x00;
	body[16] = 0x00;
	body[17] = 0x00;
	return meif_send_ms(6, body, sizeof(body), serial, 1200);
}

/* CONFIG_SET (id 6) without item 10 (EXT_OSC 49.152 MHz / 300 ppb): gl769b empirically proved
 * that restoring item 10 with present=1 collapses acquisition under 4-seg ESW (AddSatCarr dropped
 * 200 -> 17, first track delayed 206 s, MeMeas avg 4.6 -> 0.81, unique GPGSV 7 -> 2), because
 * HakiOS never boots the Exynos CP/modem that supplies the 49.152 MHz CNTIN reference clock.
 * Keep 6 items (5, 8, 0x8002, 0x8006, 7, 0x8001) and item5 u16[6] = 6. */
static bool
meif_config_set_full(uint8_t serial)
{
	uint8_t body[96];
	size_t at = 0;
	static const uint8_t item5[12] = { 0xe8, 0x03, 0x01, 0x00, 0x00, 0x03, 0x06, 0x00,
	    0x0a, 0x00, 0x0a, 0x00 };
	static const uint8_t item8[4] = { 0x00, 0x02, 0x01, 0x00 };
	static const uint8_t misc[12] = { 0x01, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	static const uint8_t logs[12] = { 0xff, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0 };

	body[at++] = 6;
	body[at++] = 0;                                 /* six items: no EXT_OSC */
	body[at++] = 5; body[at++] = 0; body[at++] = 16; body[at++] = 0;
	memcpy(body + at, item5, sizeof(item5)); at += sizeof(item5);
	body[at++] = 8; body[at++] = 0; body[at++] = 8; body[at++] = 0;
	memcpy(body + at, item8, sizeof(item8)); at += sizeof(item8);
	body[at++] = 0x02; body[at++] = 0x80; body[at++] = 16; body[at++] = 0;
	memcpy(body + at, misc, sizeof(misc)); at += sizeof(misc);
	body[at++] = 0x06; body[at++] = 0x80; body[at++] = 8; body[at++] = 0;
	memset(body + at, 0, 4); at += 4;
	body[at++] = 7; body[at++] = 0; body[at++] = 8; body[at++] = 0;
	memset(body + at, 0, 4); at += 4;
	body[at++] = 0x01; body[at++] = 0x80; body[at++] = 16; body[at++] = 0;
	memcpy(body + at, logs, sizeof(logs)); at += sizeof(logs);
	return meif_send_ms(6, body, (uint16_t)at, serial, 1200);
}

/* MEIF 0x17 SetOnChipConfigParameters. gpsd's GlPe_MeIfImpl::meif_state_report_msg (0x44d3d4) builds:
 *   snprintf("%s;lna_mask:%d;rf_mode:%d;gps_carrier_type:", OnChipConfigParameters, GetOnChipLnaMask(),
 *            GetOnChipRfMode()); then appends the 32 GetOnChipGpsCarrierType() bytes + '0' ('1' when 1).
 * ApplyGllConfigToGlEngine maps gps.xml onto those settings: OnChipConfigParameters is empty,
 * MultiCarrLnaMask=L1_EXT_ON -> 1, MultiCarrRFMode=GL_MULTI_CARR_RF_MODE_L1 -> 1, and the 32 carrier-type
 * bytes keep their GlSettingsImpl ctor default of 1 -> 32 '1's. GlPe_MeIfImpl::SetOnChipConfigParameters
 * (0x450e38) sends it as MEIF id 0x17: payload [u16 strlen][string][zero pad], with the header length field
 * equal to 10 + strlen + (4 - strlen % 4). gl768: this message was never sent, so the on-chip engine ran
 * with none of the LNA-mask / RF-mode / carrier-type configuration gpsd normally gives it. */
static bool
meif_onchip_config(uint8_t serial)
{
	static const char text[] =
	    ";lna_mask:1;rf_mode:1;gps_carrier_type:11111111111111111111111111111111";
	uint8_t body[96];
	size_t n = sizeof(text) - 1;
	size_t pad = 4 - (n & 3);
	size_t at = 0;

	if (n > 0x5f7) {
		return false;
	}
	body[at++] = (uint8_t)(n & 0xff);
	body[at++] = (uint8_t)(n >> 8);
	memcpy(body + at, text, n);
	at += n;
	memset(body + at, 0, 2 + pad);
	at += 2 + pad;
	return meif_send_ms(0x17, body, (uint16_t)at, serial, 1200);
}

/* CONFIG_SET with EXT_LNA (sub-block 25 = 1), Scion's gnssd sends it between the config and IDLE. */
static bool
meif_ext_lna(uint8_t serial)
{
	uint8_t body[10];

	body[0] = 1;
	body[1] = 0;                                    /* one item */
	body[2] = 25; body[3] = 0; body[4] = 8; body[5] = 0;
	body[6] = 1; body[7] = 0; body[8] = 0; body[9] = 0;
	return meif_send_ms(6, body, sizeof(body), serial, 1200);
}

/* MEIF SW_UPLOAD (id 0x10): [u16 type][u32 arg][text][zero pad to 4]. Type 0x8000 carries the config strings, e.g.
 * `lte_band_13:0;esw_ctrl:1,1,0;` (Scion's S9 sequence: Retain ESW, Load ESW, no dynamic power). */
static bool
meif_sw_upload(const char *text, uint32_t arg, uint8_t serial)
{
	uint8_t body[96];
	size_t n = strlen(text);
	size_t len = 6 + n;
	size_t padded = (len + 3) & ~(size_t)3;

	if (padded > sizeof(body)) {
		return false;
	}
	memset(body, 0, padded);
	body[0] = 0x00;
	body[1] = 0x80;                         /* type 0x8000 */
	shub_put32(body + 2, arg);
	memcpy(body + 6, text, n);
	return meif_send_ms(0x10, body, (uint16_t)padded, serial, 1200);
}

/* MEIF PASS_THRU (id 0x8002): [u16 n][n bytes], an odd n padded; the raw bri bytes to the baseband. */
static bool
meif_passthru_ms(const uint8_t *p, uint16_t n, uint8_t serial, int ack_ms)
{
	static uint8_t body[1100];
	size_t padded = (n + 1) & ~(size_t)1;

	if (2 + padded > sizeof(body)) {
		return false;
	}
	body[0] = (uint8_t)(n & 0xff);
	body[1] = (uint8_t)(n >> 8);
	memcpy(body + 2, p, n);
	if (padded > n) {
		body[2 + n] = 0;
	}
	return meif_send_ms(0x8002, body, (uint16_t)(2 + padded), serial, ack_ms);
}

static bool
meif_passthru(const uint8_t *p, uint16_t n, uint8_t serial)
{
	return meif_passthru_ms(p, n, serial, 300);
}

/* The baseband's answers, taken out of MEIF PASS_THRU (0x8002) frames: [u16 n][n bytes] inside
 * `a5 93 <msg> a5 68` (every A5 of msg doubled). */
static uint8_t bri_rx[600];
static size_t bri_rx_len;
static uint8_t bri_serial = 1;

static void
meif_rx(const uint8_t *d, uint16_t n)
{
	uint8_t msg[300];
	size_t m = 0, i;

	if (n < 8 || d[2] != 0xa5 || d[3] != 0x93) {
		return;
	}
	for (i = 4; i < n; i++) {
		if (d[i] == 0xa5) {
			if (++i >= n) {
				break;
			}
			if (d[i] == 0xa5) {
				msg[m++] = 0xa5;
			} else if (d[i] == 0x68) {
				break;                  /* EOP */
			} else {
				break;                  /* the MEIF framing doubles only A5 */
			}
			continue;
		}
		if (m < sizeof(msg)) {
			msg[m++] = d[i];
		}
	}
	if (m < 8) {
		return;
	}
	{
		uint16_t id = (uint16_t)(msg[0] | (uint16_t)msg[1] << 8);

		if (id != 0x8002) {
			/* gl762 diagnostic: the engine's MEIF DEBUG/LOGGING messages (0xD/0x8000) were
			 * dropped here. Show the first few so we can see what the ME/GLL says when PEX
			 * time aiding arrives. */
			static unsigned other_shown;
			char hex[64], text[100];

			if (other_shown < 60) {
				other_shown++;
				tl_hex(hex, sizeof(hex), msg, m < 20 ? (uint16_t)m : 20);
				tl_ascii(text, sizeof(text), msg + 6, m > 6 ? (uint16_t)(m - 6) : 0);
				say("gps: GNSS: MEIF msg %04x, %u bytes:%s |%s|\n", id, (unsigned)m, hex, text);
			}
			return;
		}
	}
	{
		uint16_t len = (uint16_t)(msg[6] | (uint16_t)msg[7] << 8);

		if ((size_t)len + 8 <= m && len <= sizeof(bri_rx)) {
			memcpy(bri_rx, msg + 8, len);
			bri_rx_len = len;
		}
	}
}

/* One bri transaction: the request through PASS_THRU, then SSI frames until `want` bytes of the answer are in. */
static bool
bri_xfer(const uint8_t *req, size_t n, size_t want, int ms)
{
	bri_rx_len = 0;
	if (!meif_passthru_ms(req, (uint16_t)n, bri_serial++, 1200)) {
		return false;
	}
	for (int i = 0; i < ms / 10; i++) {
		uint8_t d[600];
		uint8_t status = 0;
		uint32_t len = 0;
		size_t got;

		got = ssi_stream_read_cmd(0x10, d, sizeof(d), &status, &len);
		if (got == 0) {
			got = ssi_stream_read_cmd(0x30, d, sizeof(d), &status, &len);
		}
		if (got != 0) {
			(void)tl_feed("bri", d, got);
			if (bri_rx_len >= want) {
				return true;
			}
			continue;
		}
		delay(10000);
	}
	return false;
}

/* bri CRC-8 for the block check: 0x4D, MSB first, initial 0, no final XOR (Scion's GlUtlCrc). */
static uint8_t
bri_crc8(const uint8_t *p, size_t n)
{
	uint8_t c = 0;

	while (n-- > 0) {
		c ^= *p++;
		for (int b = 0; b < 8; b++) {
			c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x4d) : (uint8_t)(c << 1);
		}
	}
	return c;
}

/* Load the ESW through bri: blocks of 768 bytes (`fe <words-1> fd 4c <addr> <data> fc`), each verified by
 * `fe 00 fd 4a <addr> <u16 size> fc` -> `fe 00 fd xa <addr> <u24 sum> <crc8> fc`. The blocks were 1020 bytes in
 * gl705/706, but the MEIF/A5 escaping then takes the RPC past SHUB_TL_MAX (1100) on any block with a few A5s:
 * gl706's seg 1 +0 was refused by shub_tl_build() before it even reached the bus.
 *
 * gl766: write all four segments of S10 gpsd's a4775_B0_ImageSegments (528 @ 0x5fdf0, 25844 @ 0x78000, 117480 @
 * 0x40000, 69136 @ 0x60000 = 213 KB). gl716..gl765 wrote only segments 0 and 1 (the 26 KB S9 layout): gl709-715
 * loaded four segments and failed after the second RESET (MCU_RESP stayed low, IDLE "GPS BB not responding"), but
 * that was before the gl734+ bring-up order, mcu_ready()/retry handling and the 0x30 SSI fallback; the S10 ME
 * firmware is the 4-segment image (segments 2/3 carry the S10 search/tracking code) and is what gpsd loads. */
static bool
bri_esw_load(void)
{
	static const uint8_t *const data[] = { bcm4775_esw_seg0, bcm4775_esw_seg1, bcm4775_esw_seg2,
	    bcm4775_esw_seg3 };
	static const uint32_t addr[] = { 0x5fdf0, 0x78000, 0x40000, 0x60000 };
	static const uint32_t size[] = { BCM4775_ESW_SEG0_SIZE, BCM4775_ESW_SEG1_SIZE, BCM4775_ESW_SEG2_SIZE,
	    BCM4775_ESW_SEG3_SIZE };
	static uint8_t req[1024];

	for (unsigned s = 0; s < 4; s++) {
		uint32_t off = 0;

		while (off < size[s]) {
			uint8_t crc[16];
			uint32_t n = size[s] - off, sum = 0, got;
			uint8_t c;

			if (n > 768) {
				n = 768;
			}
			n &= ~3u;
			/* Let the engine's log stream (RPC 0x21) drain before writing: its traffic is what makes the
			 * SSI link busy right after a block goes in. */
			(void)ssi_tl_read("esw", 30);
			req[0] = 0xfe;
			req[1] = (uint8_t)(n / 4 - 1);
			req[2] = 0xfd;
			req[3] = 0x4c;
			shub_put32(req + 4, addr[s] + off);
			memcpy(req + 8, data[s] + off, n);
			req[8 + n] = 0xfc;
			for (uint32_t i = 0; i < n; i++) {
				sum += data[s][off + i];
			}
			sum &= 0xffffff;
			c = bri_crc8(data[s] + off, n);
			crc[0] = 0xfe;
			crc[1] = 0;
			crc[2] = 0xfd;
			crc[3] = 0x4a;
			shub_put32(crc + 4, addr[s] + off);
			crc[8] = (uint8_t)n;
			crc[9] = (uint8_t)(n >> 8);
			crc[10] = 0xfc;
			{
				/* gl716: at seg 1 +10752 three CRC queries in a row were never answered. A block
				 * write is idempotent, so repeat the whole round (write, then check) - the chip's
				 * bri side drops a block or an answer now and then. */
				bool block_ok = false;

				for (int r = 0; r < 4 && !block_ok; r++) {
					bool sent = false, asked = false;

					if (r != 0) {
						delay(50000);
						(void)ssi_tl_read("esw retry", 50);
					}
					for (int t = 0; t < 3 && !sent; t++) {
						if (t != 0) {
							delay(20000);
							(void)ssi_tl_read("esw retry", 20);
						}
						sent = meif_passthru_ms(req, (uint16_t)(9 + n), bri_serial++, 1200);
					}
					if (!sent) {
						continue;
					}
					for (int t = 0; t < 3 && !asked; t++) {
						if (t != 0) {
							delay(20000);
							(void)ssi_tl_read("esw crc", 20);
						}
						asked = bri_xfer(crc, 11, 13, 1000);
					}
					if (!asked) {
						continue;
					}
					got = (uint32_t)bri_rx[8] | (uint32_t)bri_rx[9] << 8 | (uint32_t)bri_rx[10] << 16;
					if (((uint32_t)bri_rx[4] | (uint32_t)bri_rx[5] << 8 | (uint32_t)bri_rx[6] << 16 |
					    (uint32_t)bri_rx[7] << 24) == addr[s] + off && got == sum && bri_rx[11] == c) {
						block_ok = true;
					} else {
						say("gps: GNSS: ESW seg %u +%u: answer %02x%02x%02x addr %02x%02x%02x%02x crc %02x, want %06x %02x\n",
						    s, off, bri_rx[8], bri_rx[9], bri_rx[10], bri_rx[4], bri_rx[5], bri_rx[6],
						    bri_rx[7], bri_rx[11], sum, c);
					}
				}
				if (!block_ok) {
					say("gps: GNSS: ESW seg %u +%u: gave up after 4 rounds\n", s, off);
					return false;
				}
			}
			off += n;
			if ((off / 768) % 32 == 0) {
				say("gps: GNSS: ESW seg %u: %u of %u bytes\n", s, off, size[s]);
			}
		}
		say("gps: GNSS: ESW seg %u (%u bytes) written\n", s, size[s]);
	}
	{
		/* gpsd's S9 load ends by rewriting the 12-byte word at 0x5fff0: seg 0 has the first variant
		 * (...00 00 00 01) there, and the loader's retention/jump flag picks the second one
		 * (...03 00 00 00 01) instead. Scion's working load wrote it after the two segments. */
		static const uint8_t stub[12] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01 };
		uint8_t req[32], crc[16], sum = 0, c;
		bool sent = false;

		for (int t = 0; t < 3 && !sent; t++) {
			if (t != 0) {
				delay(20000);
				(void)ssi_tl_read("esw stub", 20);
			}
			req[0] = 0xfe;
			req[1] = 2;             /* three words */
			req[2] = 0xfd;
			req[3] = 0x4c;
			shub_put32(req + 4, 0x5fff0);
			memcpy(req + 8, stub, sizeof(stub));
			req[20] = 0xfc;
			sent = meif_passthru_ms(req, 21, bri_serial++, 1200);
		}
		if (sent) {
			for (int i = 0; i < 12; i++) {
				sum = (uint8_t)(sum + stub[i]);
			}
			c = bri_crc8(stub, sizeof(stub));
			crc[0] = 0xfe;
			crc[1] = 0;
			crc[2] = 0xfd;
			crc[3] = 0x4a;
			shub_put32(crc + 4, 0x5fff0);
			crc[8] = 12;
			crc[9] = 0;
			crc[10] = 0xfc;
			if (bri_xfer(crc, 11, 13, 1000)) {
				uint32_t got = (uint32_t)bri_rx[8] | (uint32_t)bri_rx[9] << 8 |
				    (uint32_t)bri_rx[10] << 16;

				say("gps: GNSS: ESW stub at 5fff0: sum %06x (want %02x), crc %02x (want %02x)\n",
				    got, sum, bri_rx[11], c);
			}
			say("gps: GNSS: ESW stub 00 00 00 00 00 00 00 03 00 00 00 01 written\n");
		} else {
			say("gps: GNSS: ESW stub write not sent\n");
		}
	}
	{
		/* gpsd's bri rodata also carries `fe 00 fd 43 6c 00 00 c0 07 00 00 00 fc`: a write of 7 to
		 * 0xC000006C, the baseband's retain/overlay control, right next to the load messages. Without
		 * it the RESET after the load resets the baseband to its bare ROM (gl710/712's IDLE said
		 * "GPS BB not responding"; gl715-718's MCU_RESP stayed low). */
		static const uint8_t ctl[] = { 0xfe, 0x00, 0xfd, 0x43, 0x6c, 0x00, 0x00, 0xc0,
		    0x07, 0x00, 0x00, 0x00, 0xfc };
		bool sent = false;

		for (int t = 0; t < 3 && !sent; t++) {
			if (t != 0) {
				delay(20000);
				(void)ssi_tl_read("esw ctl", 20);
			}
			sent = meif_passthru_ms(ctl, sizeof(ctl), bri_serial++, 1200);
		}
		if (sent) {
			say("gps: GNSS: bri write C000006C <- 7 (retain/overlay) sent\n");
		} else {
			say("gps: GNSS: bri write C000006C <- 7 not sent\n");
		}
	}
	return true;
}

/* RPC 0x401 GnssPvtDebugRequest: [u16 n][the text and its NUL][u8 0]. After the engine is ON, "gnss_start" is
 * what turns the ASIC on and loads the measurement engine (Scion's gnssd: UpdateOnchipRequest -> Asic On ->
 * LoadMeasEngine, MicroNav's full-sky search); "disable_indoor" keeps it from powering down again after 16 s
 * without satellites. */
static bool
pvt_text(const char *text)
{
	uint8_t pay[96], body[64];
	size_t len = strlen(text) + 1;          /* the text and its NUL */
	size_t k;

	if (len > sizeof(body) - 3) {
		return false;
	}
	body[0] = (uint8_t)len;
	body[1] = 0;
	memcpy(body + 2, text, len);
	body[2 + len] = 0;
	k = shub_rpc_put(pay, 0x401, body, (uint16_t)(2 + len + 1));
	return tl_send_reliable(pay, (uint16_t)k);
}

/* RPC 0x2B [u8 1][u8 facility][u32 0xffffffff] each, as gnssd's gc_log_facility() and lhd send it: the
 * on-chip engine's ONCHIP_NMEA lines arrive as RPC 0x19 text from these. Only after ON: turned on before
 * the bri session they upset the hub's RPC channel (gl731: PASSTHROUGH answered nothing, the ESW never
 * loaded) - gnssd's own bring-up waits three minutes after boot before it touches them for this reason. */
static int
meif_log_facilities(void)
{
	/* gl758 diagnostic: 0x16 back in, now that the 0x30 read fallback keeps the stream
	 * moving (gl750), to see the engine-side lines (SetRefClockParams, IsExtOsc,
	 * LoadMeasEngine, OnDisableIndoorDetection) that the other facilities do not carry. */
	static const uint8_t facilities[] = { 0x0e, 0x16, 0x4f, 0x97 };
	uint8_t pay[16];
	int ok = 0;

	for (unsigned f = 0; f < sizeof(facilities); f++) {
		uint8_t q[6] = { 1, facilities[f], 0xff, 0xff, 0xff, 0xff };
		size_t k = shub_rpc_put(pay, 0x2b, q, sizeof(q));

		if (tl_send_reliable(pay, (uint16_t)k)) {
			ok++;
		}
		/* Scion's gnssd turns the facilities on 2 s apart: turning the hub's log on
		 * in one burst has left the log stream stuck after its first lines (gl744:
		 * after ff00, gl745: after ff03). Read the log between them. */
		if (f + 1 < sizeof(facilities)) {
			(void)ssi_tl_read("log", 2000);
		}
	}
	return ok;
}

/* lhd's first GNSS step: RPC 0x1C [u8 1], "Start" (GnssTurnOn), then the ROM's PVT debug request 0x401
 * "gnss_start" (Scion's S9 work: [u16 n][text and its NUL][u8 0]), then read whatever the app answers: RPC 0x38 is
 * its `$pglirm,...` for the host, 0x1F is navigation data. */
static void
rom_gnss_start(void)
{
	uint8_t pay[64], on = 1;
	size_t n;
	int packets;

	/* lhd's own bring-up, from the S10 vendor image (lhd.conf: LhePinMux=P17=M1, and Broadcom
	 * LHD2 sends SetLoggingConfig once the transport syncs): the external LNA's pin mux, then the
	 * hub's logging facilities, before RPC 0x1C. Scion's gnssd does the same (pin mux 17 -> 1,
	 * then the log facilities). */
	{
		static const uint8_t pinmux[2] = { 17, 1 };
		static const uint8_t lg[6] = { 1, 7, 0xff, 0xdf, 0xff, 0xff };  /* on, level, 0xffffdfff */
		uint8_t k;

		k = shub_rpc_put(pay, 0x34, pinmux, sizeof(pinmux));
		if (tl_send_reliable(pay, (uint16_t)k)) {
			say("gps: GNSS: RPC 0x34 SetPinMuxing [17][1] acknowledged\n");
		} else {
			say("gps: GNSS: RPC 0x34 SetPinMuxing not acknowledged\n");
		}
		k = shub_rpc_put(pay, 0x2b, lg, sizeof(lg));
		if (tl_send_reliable(pay, (uint16_t)k)) {
			say("gps: GNSS: RPC 0x2B SetLoggingConfig acknowledged\n");
		} else {
			say("gps: GNSS: RPC 0x2B SetLoggingConfig not acknowledged\n");
		}
		/* The hub's log facilities were turned on after ON, not here: gl731 turned them on
		 * before the bri session and the baseband stopped answering (0 packets after
		 * PASSTHROUGH, ESW never loaded), exactly the "the hub's log facilities upset its
		 * RPC channel early after boot" that gnssd's bring-up waits three minutes to avoid. */
	}

	n = shub_rpc_put(pay, 0x1c, &on, 1);
	if (tl_send_reliable(pay, (uint16_t)n)) {
		say("gps: GNSS: RPC 0x1C Start(1) acknowledged\n");
	} else {
		say("gps: GNSS: RPC 0x1C Start(1) not acknowledged\n");
	}
	packets = ssi_tl_read("gnss", 2000);
	say("gps: GNSS: %d packets read after Start\n", packets);

	{
		static const char text[] = "gnss_start";
		uint8_t body[32];
		size_t len = sizeof(text);              /* the text and its NUL */
		size_t k;

		body[0] = (uint8_t)len;
		body[1] = 0;
		memcpy(body + 2, text, len);
		body[2 + len] = 0;
		k = shub_rpc_put(pay, 0x401, body, (uint16_t)(2 + len + 1));
		if (tl_send_reliable(pay, (uint16_t)k)) {
			say("gps: GNSS: RPC 0x401 gnss_start acknowledged\n");
		} else {
			say("gps: GNSS: RPC 0x401 gnss_start not acknowledged\n");
		}
	}
	packets = ssi_tl_read("gnss", 5000);
	say("gps: GNSS: %d packets read after gnss_start\n", packets);

	/* The answer to `$pglirm,req_breadcrumb,pvtOnChip` is gpsd's MEIF. Scion's S9 sequence: CONTROL(RESET), then
	 * straight to CONTROL(PASSTHROUGH) with no config in between, then the baseband's bri autobaud. The config
	 * (SW_UPLOAD/CONFIG_GET/CONFIG_SET) comes after the ESW is loaded, before IDLE. */
	{
		uint8_t st[2] = { 0, 0 };               /* state 0 = RESET */
		uint8_t pt[2] = { 10, 0 };              /* state 10 = PASSTHROUGH */
		uint8_t ab[16];

		if (meif_send(3, st, sizeof(st), 1)) {
			say("gps: GNSS: MEIF CONTROL(RESET) sent\n");
		}
		packets = ssi_tl_read("meif", 1000);
		say("gps: GNSS: %d packets after RESET\n", packets);
		if (meif_send(3, pt, sizeof(pt), 2)) {
			say("gps: GNSS: MEIF CONTROL(PASSTHROUGH) sent\n");
		}
		packets = ssi_tl_read("bri", 2000);
		say("gps: GNSS: %d packets after PASSTHROUGH\n", packets);
		memset(ab, 0x80, sizeof(ab));
		if (meif_passthru(ab, sizeof(ab), 1)) {
			say("gps: GNSS: bri autobaud (16 x 0x80) sent\n");
		}
		packets = ssi_tl_read("bri", 2000);
		say("gps: GNSS: %d packets after bri autobaud\n", packets);
		/* bri bring-up (Scion's S9 reading): hardware flow control, the HW version register, then the debug
		 * register at 0xC0000A54 (bit 2 = debugger; clear means the ESW load path is open). */
		{
			static const uint8_t fc[] = { 0xff, 0x00, 0xfd, 0x0f, 0x01, 0x33, 0x0e, 0x10, 0xfc };
			/* gpsd's rodata has this write to 0xC0000130 next to the flow-control echo: the hardware
			 * flow control's thresholds (8 bytes: 01 00 then 80 x6). */
			static const uint8_t fc2[] = { 0xfe, 0x01, 0xfd, 0x43, 0x30, 0x01, 0x00, 0xc0,
			    0x01, 0x00, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0xfc };
			static const uint8_t ver[] = { 0xff, 0x00, 0xfd, 0x09, 0x00, 0x00, 0x00, 0xc0, 0xfc };
			static const uint8_t dbg[] = { 0xff, 0x00, 0xfd, 0x09, 0x54, 0x0a, 0x00, 0xc0, 0xfc };

			bri_serial = 2;             /* 1 was the autobaud */
			if (bri_xfer(fc, sizeof(fc), 9, 1500)) {
				say("gps: GNSS: bri flow control echo: %02x %02x %02x %02x\n",
				    bri_rx[4], bri_rx[5], bri_rx[6], bri_rx[7]);
			} else {
				say("gps: GNSS: bri flow control: no answer (%zu bytes)\n", bri_rx_len);
			}
			(void)meif_passthru_ms(fc2, sizeof(fc2), bri_serial++, 1200);
			if (bri_xfer(ver, sizeof(ver), 13, 1500)) {
				uint32_t v = (uint32_t)bri_rx[8] | (uint32_t)bri_rx[9] << 8 | (uint32_t)bri_rx[10] << 16 |
				    (uint32_t)bri_rx[11] << 24;

				say("gps: GNSS: bri HW version: %08x\n", v);
			} else {
				say("gps: GNSS: bri HW version: no answer (%zu bytes)\n", bri_rx_len);
			}
			if (bri_xfer(dbg, sizeof(dbg), 13, 1500)) {
				uint32_t v = (uint32_t)bri_rx[8] | (uint32_t)bri_rx[9] << 8 | (uint32_t)bri_rx[10] << 16 |
				    (uint32_t)bri_rx[11] << 24;

				say("gps: GNSS: bri debug register: %08x (debugger %s)\n", v, (v & 4) ? "SET" : "clear");
			} else {
				say("gps: GNSS: bri debug register: no answer (%zu bytes)\n", bri_rx_len);
			}
			if (bri_esw_load()) {
				static const uint8_t go[] = { 0xff, 0x00, 0xfd, 0x05, 0x55, 0xaa, 0x00, 0xff, 0xfc };
				static const uint8_t idle[2] = { 4, 0 };        /* state 4 = IDLE */

				say("gps: GNSS: ESW loaded; GetOutOfLegacy sent\n");
				(void)meif_passthru(go, sizeof(go), bri_serial++);
				packets = ssi_tl_read("bri", 2000);
				say("gps: GNSS: %d packets after GetOutOfLegacy\n", packets);

				/* gl721: no second RESET. It wedged the ME's baseband bring-up in most boots
				 * (gl709/711/713/714/715-720: MCU_RESP low, nothing answered); the baseband is already
				 * running the ESW here (GetOutOfLegacy's `e0`). Go straight to the config and IDLE,
				 * with the MEIF serial continuing from the bri session (no reset, no restart at 1).
				 * gl721-724 got to IDLE that way (STATE_REPORT 4), but ON was always NACKed. Scion's
				 * gnssd (d8957eb run) has the working order: RESET (serial outside the count), then
				 * serials 1-5 - esw_ctrl:1,1,0, gpsd's full CONFIG_SET (no EXT_OSC), EXT_LNA, IDLE,
				 * ON, each confirmed by a STATE_REPORT. Follow that.
				 * gl725 (3 packets after e0) reset fine, gl726/727 (e0 alone) wedged MCU_RESP. A quiet
				 * stream does not mean the baseband is done - it can pause between packets - so wait
				 * a fixed ten seconds, reading, before the RESET. */
				{
					int total = packets;

					for (int i = 0; i < 100; i++) {
						total += ssi_tl_read("bri", 100);
					}
					say("gps: GNSS: %d packets in the 10 s after GetOutOfLegacy\n", total);
				}
				{
					bool reset_ok = false;

					for (int r = 0; r < 3 && !reset_ok; r++) {
						if (r != 0) {
							say("gps: GNSS: MCU_RESP did not come back; RESET #2 again (%d)\n", r + 1);
						}
						if (meif_send(3, st, sizeof(st), 0)) {
							say("gps: GNSS: MEIF CONTROL(RESET) #2 sent\n");
						}
						delay(3000);
						packets = ssi_tl_read("meif", 2000);
						say("gps: GNSS: %d packets after the second RESET\n", packets);
						reset_ok = mcu_ready(8000);
						if (reset_ok) {
							say("gps: GNSS: MCU_RESP came back after the second RESET\n");
						} else {
							say("gps: GNSS: MCU_RESP still low after the second RESET\n");
						}
					}
					if (!reset_ok) {
						say("gps: GNSS: the second RESET never brought MCU_RESP back\n");
					}
				}
				delay(500);
				bri_serial = 1;         /* serials restart at 1 after a RESET */
				if (meif_sw_upload("lte_band_13:0;esw_ctrl:1,1,0;", 0, bri_serial++)) {
					say("gps: GNSS: SW_UPLOAD lte_band_13:0;esw_ctrl:1,1,0; sent (serial 1)\n");
				} else {
					say("gps: GNSS: SW_UPLOAD not acknowledged (serial 1)\n");
				}
				packets = ssi_tl_read("meif", 1000);
				say("gps: GNSS: %d packets after SW_UPLOAD\n", packets);
				if (meif_config_set_full(bri_serial++)) {
					say("gps: GNSS: CONFIG_SET (six items, no EXT_OSC) sent (serial 2)\n");
				} else {
					say("gps: GNSS: CONFIG_SET (six items, no EXT_OSC) not acknowledged (serial 2)\n");
				}
				packets = ssi_tl_read("meif", 1000);
				say("gps: GNSS: %d packets after CONFIG_SET\n", packets);
				if (meif_onchip_config(bri_serial++)) {
					say("gps: GNSS: MEIF 0x17 SetOnChipConfigParameters (lna_mask:1;rf_mode:1;gps_carrier_type:32x1) acknowledged\n");
				} else {
					say("gps: GNSS: MEIF 0x17 SetOnChipConfigParameters not acknowledged\n");
				}
				packets = ssi_tl_read("meif", 1000);
				say("gps: GNSS: %d packets after MEIF 0x17\n", packets);
				if (meif_ext_lna(bri_serial++)) {
					say("gps: GNSS: EXT_LNA sent (serial 4)\n");
				} else {
					say("gps: GNSS: EXT_LNA not acknowledged (serial 4)\n");
				}
				packets = ssi_tl_read("meif", 1000);
				say("gps: GNSS: %d packets after EXT_LNA\n", packets);
				{
					bool idle_sent = false;
					uint8_t idle_serial = bri_serial++;

					for (int t = 0; t < 6 && !idle_sent; t++) {
						if (t != 0) {
							delay(500);
						}
						idle_sent = meif_send_ms(3, idle, sizeof(idle), idle_serial, 1500);
					}
					if (idle_sent) {
						say("gps: GNSS: MEIF CONTROL(IDLE) sent (serial %u)\n", idle_serial);
					} else {
						say("gps: GNSS: MEIF CONTROL(IDLE) not acknowledged (serial %u)\n", idle_serial);
					}
					packets = ssi_tl_read("meif", 5000);
					say("gps: GNSS: %d packets after IDLE\n", packets);
					if (idle_sent) {
						/* The engine is in IDLE now (STATE_REPORT's new state 4, then MEIF ASIC
						 * messages). CONTROL(ON) is the next step, serial 5 in Scion's order. */
						static const uint8_t on[2] = { 5, 0 };          /* state 5 = ON */
						bool on_sent = false;
						uint8_t on_serial = bri_serial++;

						delay(1000);
						for (int t = 0; t < 4 && !on_sent; t++) {
							if (t != 0) {
								delay(1000);
							}
							on_sent = meif_send_ms(3, on, sizeof(on), on_serial, 1500);
						}
						if (on_sent) {
							say("gps: GNSS: MEIF CONTROL(ON) sent (serial %u)\n", on_serial);
							packets = ssi_tl_read("meif", 3000);
							say("gps: GNSS: %d packets after ON\n", packets);
							/* ON alone leaves the ASIC in standby. Scion's gnssd: "gnss_start"
							 * with the engine ON drives UpdateOnchipRequest -> Asic On ->
							 * LoadMeasEngine, and the engine starts its full-sky search;
							 * "disable_indoor" keeps it from powering down after 16 s with no
							 * satellites. disable_indoor goes first (its ACK can be drowned by
							 * the hub's log burst, gl733); the logs come before gnss_start so
							 * that the engine's ONCHIP_NMEA is on when it starts (gl734). */
							/* gl734's real order (the one its log shows): disable_indoor and
							 * gnss_start go out while the hub's log is still quiet, so their
							 * reliable ACKs are not drowned; only then the log is turned on, and
							 * ONCHIP_NMEA comes out on these facilities. gl741-743 had this
							 * reversed (enable_log_to_host -> facilities first), which is why
							 * the PVT requests were not acknowledged and no NMEA came. */
							{
								bool ok = false;

								for (int t = 0; t < 3 && !ok; t++) {
									if (t != 0) {
										delay(500000);
									}
									ok = pvt_text("disable_indoor");
								}
								if (ok) {
									say("gps: GNSS: PVT disable_indoor acknowledged\n");
								} else {
									say("gps: GNSS: PVT disable_indoor not acknowledged\n");
								}
							}
							packets = ssi_tl_read("gnss", 500);
							say("gps: GNSS: %d packets after disable_indoor\n", packets);
							{
								bool ok = false;

								for (int t = 0; t < 3 && !ok; t++) {
									if (t != 0) {
										delay(500000);
									}
									ok = pvt_text("gnss_start");
								}
								if (ok) {
									say("gps: GNSS: PVT gnss_start acknowledged (Asic On, LoadMeasEngine)\n");
								} else {
									say("gps: GNSS: PVT gnss_start not acknowledged\n");
								}
							}
							/* Only now the hub's text: ONCHIP_NMEA goes out on these facilities. */
							if (pvt_text("enable_log_to_host_LOG_INFO_Overwrite")) {
								say("gps: GNSS: PVT enable_log_to_host acknowledged\n");
							} else {
								say("gps: GNSS: PVT enable_log_to_host not acknowledged\n");
							}
							{
								int ok = meif_log_facilities();

								say("gps: GNSS: RPC 0x2B log facilities 0e/16/4f/97: %d of 4 acknowledged\n", ok);
							}
							/* gl771: gl770 sent 0x00580011 (17 | GALILEO | GLONASS | BDS), which crashed the hub
							 * MCU immediately (status 56, len 128 all zeros -> 10 s watchdog reset). Disassembly of
							 * the MicroNav constructor (0x008162f4) vs 0x8183 handler (0x0082644e..0x00826512) shows
							 * the constructor only invokes ROM 0x000360f9(0x91e228, id) for id=0 (GPS) and id=1
							 * (GLONASS), never id=2 (GALILEO, bit 19). Use flags=0x00100011 (17 | bit20 GLONASS)
							 * and keep the MEIF serial fixed across retries (gl770 incremented bri_serial per retry). */
							{
								uint8_t cfg[10] = { 0 }, req[22] = { 0 };
								uint32_t mnav_flags = 17u | (1u << 20);
								uint8_t cfg_serial = bri_serial++;
								uint8_t req_serial = bri_serial++;
								bool ok = false;

								shub_put32(cfg + 2, mnav_flags);
								for (int t = 0; t < 3 && !ok; t++) {
									if (t != 0) {
										(void)ssi_tl_read("pex", 300);
									}
									ok = meif_send_ms(0x8183, cfg, sizeof(cfg), cfg_serial, 1500);
								}
								if (ok) {
									say("gps: GNSS: PEX MicroNav config (0x8183, flags 0x%08x) acknowledged\n",
									    mnav_flags);
								} else {
									say("gps: GNSS: PEX MicroNav config (0x8183, flags 0x%08x) not acknowledged\n",
									    mnav_flags);
								}
								(void)ssi_tl_read("pex", 300);
								req[0] = 1;                     /* request id 1 */
								req[2] = 1;                     /* period 1 s */
								ok = false;
								for (int t = 0; t < 3 && !ok; t++) {
									if (t != 0) {
										(void)ssi_tl_read("pex", 300);
									}
									ok = meif_send_ms(0x818e, req, sizeof(req), req_serial, 1500);
								}
								if (ok) {
									say("gps: GNSS: PEX batching request (0x818e, id 1, 1 s) acknowledged\n");
								} else {
									say("gps: GNSS: PEX batching request (0x818e, id 1, 1 s) not acknowledged\n");
								}
							}
						} else {
							say("gps: GNSS: MEIF CONTROL(ON) not acknowledged (serial %u)\n", on_serial);
						}
					}
				}
				/* gl751: the on-chip engine sends one ONCHIP_NMEA set per second, and
				 * gnssd reads them from kern.hakios.nmea. The read must not stop after
				 * the first window (gl750 ended after 300 s, leaving gnssd with nothing
				 * new). Keep serving the hub until the thread is gone. */
				if (!ssp_st.als_enabled || als_samples == 0) {
					ssp_st.als_enabled = false;
					ssp_als_init();
				}
				{
					unsigned total = 0, ticks = 0;

					/* gl767: no PEX 0x8181 UTC time aiding. gl763 (which never sent it) got a valid
					 * GlMicroNavFixStatusUtc(T)/GGA time once ephemeris decoded; gl765/766 sent 0x8181
					 * (flags 0) after NTP and Utc stayed F, so the hand-built aiding is removed until the
					 * chip's own GPS time can be observed cleanly. */
					for (;;) {
						int chunk = ssi_tl_read_ex("meif", 50, true);

						total += (unsigned)chunk;
						if (ssp_st.als_enabled) {
							ssp_apply_rates();
							ssp_send_panel_info(false);
						}
						if (++ticks >= 1200) {
							ticks = 0;
							say("gps: GNSS: %u packets after gnss_start in total "
							    "(ALS=%u lux=%u ACC=%u GYRO=%u)\n",
							    total, als_samples, als_lux, ssp_st.accel_samples,
							    ssp_st.gyro_samples);
						}
					}
				}
			}
		}
	}
}

/* RPC 0x2E [u32 entry]: start the application, then read the frames it streams. */
static void
rom_start(void)
{
	uint8_t pkt[64], pay[16], entry[4], burst[36];
	struct shub_pkt p = { 0 };
	size_t n;
	uint8_t next_seq;

	shub_put32(entry, 0x00800161u);
	p.seq = tlstate.tx_seq;
	p.flags = 0;
	p.size = (uint16_t)shub_rpc_put(pay, SHUB_RPC_START_APP, entry, sizeof(entry));
	p.payload = pay;
	n = shub_tl_build(pkt, sizeof(pkt), &p);
	if (n == 0 || !ssi_stream_write(pkt, n)) {
		say("gps: ROM: the start request not sent\n");
		return;
	}
	tlstate.tx_seq++;
	next_seq = tlstate.tx_seq;
	delay(40000);

	memset(&tlrx, 0, sizeof(tlrx));
	memset(&tlstate, 0, sizeof(tlstate));
	memset(&ssprx, 0, sizeof(ssprx));
	memset(&ssp_st, 0, sizeof(ssp_st));
	tlstate.tx_seq = next_seq;      /* the app saw the 0x2E packet; keep counting from its seq */
	memset(&hubver, 0, sizeof(hubver));
	/* The app is not the ROM: it does not answer the TL's SEQ_REQUEST, it streams its own frames. It takes a moment
	 * to finish its init, and its SSI may need the autobaud burst more than once (gl692 read nothing in 3 s, gl691
	 * read a full batch at once): try up to five rounds. */
	delay(500000);
	for (int round = 0; round < 5; round++) {
		int packets;

		memset(burst, 0x80, sizeof(burst));
		(void)ssi_stream_write(burst, sizeof(burst));
		delay(100000);
		say("gps: ROM: the application is running; reading its frames (round %d)\n", round + 1);
		packets = ssi_tl_read("application", 2000);
		if (packets != 0) {
			break;
		}
	}
	say("gps: ROM: the application's RPCs above: %u packets, %u RPCs logged\n", tlstate.packets, rpc_logged);
	ssp_als_init();
	rom_gnss_start();
	/* Fallback service loop if GNSS init exited early while SSP ALS is active. */
	if (ssp_st.als_enabled) {
		say("gps: ALS: GNSS init ended early; keeping SSP service loop running\n");
		for (;;) {
			(void)ssi_tl_read_ex("ssp", 50, true);
			ssp_apply_rates();
			ssp_send_panel_info(false);
		}
	}
}

static void
ssi_hello_try(void)
{
	uint8_t ab[16], rx[16] = { 0 };
	uint32_t v = 0;

	memset(ab, 0x80, sizeof(ab));
	memset(rx, 0, sizeof(rx));
	if (ssi_frame(ab, rx, sizeof(ab)) == 0) {
		say("gps: SPI autobaud (16 x 0x80) -> %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    rx[0], rx[1], rx[2], rx[3], rx[4], rx[5], rx[6], rx[7]);
	}
	if (ssi_reg_read(0x00000000, &v) == 0) {
		say("gps: SSI read 0 (ROM vector table, S9's SP is 0091fff8): %08x\n", v);
	}
	if (ssi_reg_read(0x00000004, &v) == 0) {
		say("gps: SSI read 4: %08x\n", v);
	}
	if (ssi_reg_read(HSI_CTRL, &v) == 0) {
		say("gps: SSI read HSI_CTRL %08x: %08x\n", HSI_CTRL, v);
	}
	if (!rom_sync()) {
		say("gps: ROM: the ROM did not answer; not downloading the application\n");
		return;
	}
	if (rom_download()) {
		rom_start();
	}
}

static bool
power_on(void)
{
	uint8_t ldo;
	bool answer;

	/* The chip's supply: vdd_mcu_1p8 is the S2MPS19's LDO21M, and nothing in the loader turns it on; Samsung's
	 * device tree has it always-on only because Android's boot loader got there first. Read what it is, write
	 * 1.8 V and on when it is not, and say what it reads afterwards. */
	ldo = pmic_ldo21_read();
	say("gps: 2: vdd_mcu_1p8 (LDO21M) reads %02x: %s, %s\n", ldo,
	    (ldo & LDO_VSEL) == LDO_1V8 ? "1.8 V" : "not 1.8 V", (ldo & LDO_ON) == LDO_ON ? "on" : "NOT on");
	if ((ldo & LDO_ON) == LDO_ON) {
		/* A warm PMIC leaves it on; a cold start for the chip needs the rail cycled. */
		say("gps: 2: LDO21M on already; off 100 ms for a cold start\n");
		(void)hakios_acpm_pmic_update_ch(S2MPS19_ACPM_CH, S2MPS19_TYPE_PMIC, LDO21, 0, LDO_ON);
		delay(100000);
	}
	(void)hakios_acpm_pmic_update_ch(S2MPS19_ACPM_CH, S2MPS19_TYPE_PMIC, LDO21, LDO_1V8, LDO_VSEL);
	(void)hakios_acpm_pmic_update_ch(S2MPS19_ACPM_CH, S2MPS19_TYPE_PMIC, LDO21, LDO_ON, LDO_ON);
	delay(100000);
	ldo = pmic_ldo21_read();
	say("gps: 2: LDO21M written 1.8 V and on; now reads %02x: %s, %s\n", ldo,
	    (ldo & LDO_VSEL) == LDO_1V8 ? "1.8 V" : "not 1.8 V", (ldo & LDO_ON) == LDO_ON ? "on" : "NOT on");

	/* PERIC1's IP clock comes from CLKCMU_PERIC1_IP, whose gate is in CMU_CMU (0x1a240000): 0x20c4 for the bus,
	 * 0x20c8 for the IP side; SYSREG_PERIC1's PCLK is 0x2094. gl678 showed the USI block's own registers
	 * writable (USI_CON 1 -> 1, 0 -> 0) while the SPI controller's read 0 after every write, which is what a
	 * stopped IP clock looks like. */
	wr(cmu_top, 0x20c4, rd(cmu_top, 0x20c4) | (1u << 20) | (1u << 21));
	wr(cmu_top, 0x20c8, rd(cmu_top, 0x20c8) | (1u << 20) | (1u << 21));
	wr(bus.cmu, 0x2094, rd(bus.cmu, 0x2094) | (1u << 20) | (1u << 21));
	say("gps: 2: PERIC1 bus gate %08x, IP gate %08x, SYSREG PCLK %08x; USI16 mux %08x\n",
	    rd(cmu_top, 0x20c4), rd(cmu_top, 0x20c8), rd(bus.cmu, 0x2094), rd(bus.cmu, 0x2A0));

	/* PERIC1's GPIO must have its own clock before gph0's CON can be written. */
	wr(bus.cmu, PERIC1_GPIO_PCLK, rd(bus.cmu, PERIC1_GPIO_PCLK) | (1u << 20) | (1u << 21));
	wr(bus.cmu, PERIC1_GPIO_QCH, rd(bus.cmu, PERIC1_GPIO_QCH) | 3);

	bus.div_ratio = div_ratio;
	hakios_exynos_spi_power(&bus);
	hakios_exynos_spi_reset(&bus);
	bus_show();
	say("gps: gph0 CON %08x PUD %08x DAT %08x (pins 0..3 should be function 2: CON low nibbles 0x2222)\n",
	    bank_rd(peric1, EXYNOS_GPIO_PERIC1_GPH0, 0), bank_rd(peric1, EXYNOS_GPIO_PERIC1_GPH0, 8),
	    bank_rd(peric1, EXYNOS_GPIO_PERIC1_GPH0, 4));
	page_probe();
	spi_write_test();
	usi_mode_probe();
	hakios_exynos_spi_reset(&bus);

	pin_dat(peric0, GPS_PWR_EN_BANK, GPS_PWR_EN_PIN, false);
	pin_conf(peric0, GPS_PWR_EN_BANK, GPS_PWR_EN_PIN, PIN_FUNC_OUT, PIN_PUD_DOWN, PIN_DRV_3);
	pin_dat(peric0, MCU_REQ_BANK, MCU_REQ_PIN, false);
	pin_conf(peric0, MCU_REQ_BANK, MCU_REQ_PIN, PIN_FUNC_OUT, PIN_PUD_NONE, PIN_DRV_3);
	pin_conf(peric0, MCU_RESP_BANK, MCU_RESP_PIN, PIN_FUNC_IN, PIN_PUD_NONE, PIN_DRV_3);
	pin_dat(alive, AP_SLEEP_BANK, AP_SLEEP_PIN, true);
	pin_conf(alive, AP_SLEEP_BANK, AP_SLEEP_PIN, PIN_FUNC_OUT, PIN_PUD_NONE, PIN_DRV_3);
	pin_conf(alive, HOST_REQ_BANK, HOST_REQ_PIN, PIN_FUNC_EINT, PIN_PUD_DOWN, PIN_DRV_3);
	pin_conf(alive, SHUB_INT_BANK, SHUB_INT_PIN, PIN_FUNC_EINT, PIN_PUD_NONE, PIN_DRV_3);
	pins_show();

	say("gps: 2: GPS_PWR_EN low %u ms, high %u ms (a cold start of the GPS half)\n", PWR_OFF_MS, PWR_SETTLE_MS);
	pin_dat(peric0, GPS_PWR_EN_BANK, GPS_PWR_EN_PIN, false);
	delay(PWR_OFF_MS * 1000);
	pin_dat(peric0, GPS_PWR_EN_BANK, GPS_PWR_EN_PIN, true);
	delay(PWR_SETTLE_MS * 1000);

	answer = false;
	for (uint32_t i = 0; !answer && i < 4; i++) {
		if (i) {
			delay(200000);
		}
		answer = mcu_hello(HELLO_MS);
		say("gps: 2: hello %u: %s; MCU_RESP %u HOST_REQ %u SHUB_INT %u\n", i + 1,
		    answer ? "answered" : "no answer", pin_get(peric0, MCU_RESP_BANK, MCU_RESP_PIN),
		    pin_get(alive, HOST_REQ_BANK, HOST_REQ_PIN), pin_get(alive, SHUB_INT_BANK, SHUB_INT_PIN));
	}
	say("gps: 2: MCU_RESP %s (4 x %u ms at most); HOST_REQ %u, SHUB_INT %u\n",
	    answer ? "answered" : "did NOT answer", HELLO_MS, pin_get(alive, HOST_REQ_BANK, HOST_REQ_PIN),
	    pin_get(alive, SHUB_INT_BANK, SHUB_INT_PIN));
	if (!answer) {
		ssi_hello_try();
		say("gps: 2: after the SPI try: MCU_RESP %u HOST_REQ %u SHUB_INT %u\n",
		    pin_get(peric0, MCU_RESP_BANK, MCU_RESP_PIN), pin_get(alive, HOST_REQ_BANK, HOST_REQ_PIN),
		    pin_get(alive, SHUB_INT_BANK, SHUB_INT_PIN));
	}
	pins_show();
	return answer;
}

static void
power_off(void)
{
	pin_dat(peric0, MCU_REQ_BANK, MCU_REQ_PIN, false);
	pin_dat(peric0, GPS_PWR_EN_BANK, GPS_PWR_EN_PIN, false);
	say("gps: the hub put back to sleep (gps_keep=0)\n");
}

static void
run(void)
{
	uint32_t v = 0;

	say("gps: the GNSS hub, %u step%s\n", steps, steps == 1 ? "" : "s");

	alive = ml_io_map(EXYNOS_GPIO_ALIVE_PA, 0x1000);
	peric0 = ml_io_map(EXYNOS_GPIO_PERIC0_PA, 0x1000);
	peric1 = ml_io_map(EXYNOS_GPIO_PERIC1_PA, 0x1000);
	cmu_top = ml_io_map(EXYNOS_CMU_TOP_PA, 0x4000);
	if (!alive || !peric0 || !peric1 || !cmu_top) {
		say("gps: the GPIO blocks could not be mapped\n");
		return;
	}
	if (!hakios_exynos_spi_map(&bus, say)) {
		say("gps: the bus could not be mapped\n");
		return;
	}

	if (steps >= 1) {
		say("gps: 1: read only\n");
		pins_show();
		ldo_show();
	}
	if (steps < 2) {
		return;
	}
	if (!power_on()) {
		if (!keep) {
			power_off();
		}
		return;
	}
	if (steps < 3) {
		if (!keep) {
			power_off();
		}
		return;
	}

	say("gps: 3: the chip answered the hello; reading two of its registers over SSI\n");
	if (ssi_reg_read(HSI_CTRL, &v) == 0) {
		say("gps: 3: HSI_CTRL %08x: %08x\n", HSI_CTRL, v);
	}
	if (ssi_reg_read(HSI_RNGDMA_RX_BASE, &v) == 0) {
		say("gps: 3: RNGDMA_RX_BASE %08x: %08x\n", HSI_RNGDMA_RX_BASE, v);
	}
	if (!keep) {
		power_off();
	}
}

static void
gps_thread(__unused void *arg, __unused wait_result_t result)
{
	delay(3000000);         /* 3 s: the devices and ACPM are up by then */
	run();
	thread_terminate(current_thread());
}

#if __has_include(<vm/vm_kern_xnu.h>)
void
hakios_bcm_gps_init(void)
#else
__startup_func
static void
bcm_gps_init(void)
#endif
{
	thread_t thread;

	if (!PE_parse_boot_argn("gps", &steps, sizeof(steps)) || steps == 0) {
		steps = 0;
		return;
	}
	if (!PE_parse_boot_argn("gps_keep", &keep, sizeof(keep))) {
		keep = 1;
	}
	if (PE_parse_boot_argn("gps_div", &div_ratio, sizeof(div_ratio)) && div_ratio > 0xF) {
		div_ratio = 0xF;
	}
	(void)PE_parse_boot_argn("gps_log_all", &log_all, sizeof(log_all));
	{
		uint32_t als_arg = 1;

		if (PE_parse_boot_argn("als", &als_arg, sizeof(als_arg))) {
			als_enable = als_arg != 0;
		}
	}
	if (kernel_thread_start(gps_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
#if !__has_include(<vm/vm_kern_xnu.h>)
STARTUP(EARLY_BOOT, STARTUP_RANK_LAST, bcm_gps_init);
#endif
