/*
 * The Galaxy S10's Wi-Fi (beyond1lte, Exynos 9820): the PCIe root complex of channel 0, the first steps
 * toward the BCM4375 behind it.
 *
 * Channel 0 is Samsung's *older* glue after all: pcie_0@13ED0000 in exynos9820.dts is
 * "samsung,exynos-pcie", which is pcie-exynos-host-v0.c, and it is the WIFI0 interrupt line. The "v1"
 * driver (pcie-exynos-host-v1.c) is pcie_1@13120000, the modem's Gen3 link. So the register layout is the
 * v0 one -- LTSSM 0x02C, link state 0x074, PM state 0x088, QCH 0x2C8, soft core reset 0x1D0 -- and the
 * PHY is configured from pci-exynos9820_cal.c's channel-0 Gen2 tables. metal464 read the v1 offsets and
 * so read other registers.
 *
 * Only with boot-arg wifi_pcie=N:
 *   wifi_pcie=1   a look, reading only: the PMU's PHY isolation, CMU_FSYS1's gates of the Gen2 block,
 *                 SYSREG_FSYS1, ELBI. The DBI is not read: with the PHY isolated its clock is off and a
 *                 read of it stops the bus (metal 462 hung at exactly that point)
 *   wifi_pcie=2   the pins as Android sets them: WLAN_REG_ON high (gpg0-5), PERST# low (gpf2-2), CLKREQ#
 *                 to the controller (gpf2-0, function 2, pull-up), then 200 ms
 *   wifi_pcie=3   the PHY out of isolation and configured (pci-exynos9820_cal.c, channel 0), PERST# high,
 *                 then the state read back and the DBI's IDs read
 *   wifi_pcie=4   and the root complex set up (dw_pcie_setup_rc + exynos_pcie_setup_rc), then LTSSM enabled
 *                 and the link state polled
 *   wifi_pcie=5   and the ATU's viewports set, then the endpoint's configuration space read
 *   wifi_pcie=6   and the endpoint's BARs sized and placed, the bridge's memory window set, memory decoding on
 *   wifi_pcie=7   and the chip's own registers read through BAR0
 *   wifi_pcie=8   and the backplane's ChipCommon read through BAR0's window (the chip ID)
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/hakios.exynos_soc.h>
#include <sys/hakios.exynos9820_soc.h>
#include <sys/hakios.exynos_pcie.h>
#include <sys/hakios.log.h>
#include <sys/hakios.xnu.h>

#define CMU_FSYS1_PA    EXYNOS_CMU_FSYS1_PA
#define SYSREG_PA       EXYNOS_SYSREG_FSYS1_PA
#define PMU_PA          EXYNOS_PMU_PA
#define ELBI_PA         EXYNOS_PCIE_ELBI_PA
#define PHY_PA          EXYNOS_PCIE_PHY_PA
#define PCS_PA          EXYNOS_PCIE_PCS_PA
#define DBI_PA          EXYNOS_PCIE_DBI_PA
#define PERIC0_PA       EXYNOS_GPIO_PERIC0_PA
#define FSYS1_PA        0x13C40000UL   /* B: pinctrl@13C40000, gpf2 */

/* v0 ELBI (pcie-exynos-host-v0.h) -- channel 0, the Wi-Fi's */
#define ELBI_APP_LTSSM_ENABLE   0x02C
#define ELBI_RDLH_LINKUP        0x074
#define ELBI_PM_DSTATE          0x088
#define ELBI_APP_REQ_EXIT_L1_MODE 0xF4
#define ELBI_LINKDOWN_RST_CTRL_SEL 0x1B8
#define ELBI_SOFT_CORE_RESET    0x1D0
#define ELBI_PCS_G_RST          0x288
#define ELBI_PHY_PCS_PMA_RST    0x28C
#define ELBI_MAC_RST            0x290
#define ELBI_QCH_SEL            0x2C8

#define APP_REQ_EXIT_L1_MODE    (1u << 0)
#define L1_REQ_NAK_CONTROL_MASTER (1u << 4)
#define LINKDOWN_RST_MANUAL     (1u << 1)

/* the CMU_FSYS1 gates of the PCIe Gen2 block (cmucal-sfr.c) */
#define CMU_FSYS1_PCIE_MSTR     0x2038
#define CMU_FSYS1_PCIE_DBI      0x2030
#define CMU_FSYS1_PCIE_PCLK     0x2034

/* a gate's bits, as the S9 driver reads them (and the same shape in this SoC's cmucal-sfr.c) */
#define GATE_MANUAL             (1u << 20)
#define GATE_CG_VAL             (1u << 21)

/* the pins (pinctrl-exynos-arm64.c, exynos9820_pin_banks4/5: the same banks as the S9) */
#define BANK_GPF2               0x020   /* FSYS1: PERST# gpf2-2, CLKREQ# gpf2-0 */
#define BANK_GPG0               0x080   /* PERIC0: WLAN_REG_ON gpg0-5 */

/* SYSREG_FSYS1's PCIe words (dts: pcie_0's sysreg is 0x13C11044, so +0 and +0xC) */
#define SYSREG_PCIE0            0x044
#define SYSREG_PCIE0_LANE       0x050

/*
 * pci-exynos9820_cal.c, exynos_pcie_phy_config(), channel 0, 26 MHz Gen2: the common block (PHY + 0x000,
 * 48 words) and the transceiver/receiver block (PHY + 0xC0, 80 words).
 */
static const uint32_t phy_cmn_ch0[48] = {
	0x01, 0xE1, 0x05, 0x00, 0x88, 0x88, 0x88, 0x0C,
	0x61, 0x45, 0x65, 0x24, 0x33, 0x18, 0xE3, 0xFC,
	0xD8, 0x05, 0xE6, 0x80, 0x00, 0x00, 0x00, 0x00,
	0x60, 0x11, 0x00, 0xA0, 0x05, 0x04, 0x18, 0x88,
	0xC0, 0xFF, 0x9B, 0x52, 0x22, 0x30, 0x4F, 0xDC,
	0x40, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x80,
};

static const uint32_t phy_trsv_ch0[80] = {
	0x31, 0x40, 0x37, 0x99, 0x85, 0x00, 0xC0, 0xFF,
	0xFF, 0x3F, 0x8C, 0xC8, 0x02, 0x01, 0x88, 0x80,
	0x06, 0x90, 0x6C, 0x66, 0x09, 0x61, 0x42, 0x44,
	0xC6, 0x50, 0x0A, 0x33, 0x58, 0xE7, 0x20, 0x22,
	0x80, 0x38, 0x05, 0x85, 0x00, 0x00, 0x00, 0x7E,
	0x00, 0x00, 0x55, 0x15, 0xAC, 0xAA, 0x3E, 0x00,
	0x00, 0x00, 0x20, 0x3F, 0x00, 0x03, 0x01, 0x00,
	0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40,
	0x05, 0x85, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00,
};

static uint32_t
rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

/* what stage 6 placed and stage 9 hands over */
static vm_offset_t g_elbi, g_cfg, g_dbi, g_peric0, g_fsys1;
static uint64_t g_bar_address[6], g_bar_size[6];
static bool g_handed, g_reg_on;

static void
wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(base + off) = v;
}

static void
wr16(vm_offset_t base, uint32_t off, uint16_t v)
{
	*(volatile uint16_t *)(base + off) = v;
}

static void
set_bits(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t v)
{
	wr(base, off, (rd(base, off) & ~mask) | (v & mask));
}

static void
us(unsigned n)
{
	delay_for_interval(n, NSEC_PER_USEC);
}

static void
pin_out(vm_offset_t g, uint32_t bank, unsigned pin, unsigned level)
{
	set_bits(g, bank + 4, 1u << pin, (uint32_t)level << pin);
	set_bits(g, bank, 0xfu << (4 * pin), 1u << (4 * pin));
}

static void
say32(const char *what, vm_offset_t base, uint32_t off)
{
	if (base != 0) {
		say("wifi: %s (+%#x) %08x\n", what, off, rd(base, off));
	}
}

/*
 * exynos_pcie_phy_config(), channel 0 of pci-exynos9820_cal.c: SYSREG's lane, PCS gated reset, the two
 * tables, channel 0's PCS tweaks, the MAC and PCS/PMA resets, CDR reset.
 */
static void
phy_config_ch0(vm_offset_t phy, vm_offset_t pcs, vm_offset_t sysreg, vm_offset_t elbi)
{
	uint32_t v;
	int i;

	/* PCS_HIGH_SPEED, then lane 0 enabled */
	wr(sysreg, SYSREG_PCIE0, rd(sysreg, SYSREG_PCIE0) | (1u << 1));
	v = rd(sysreg, SYSREG_PCIE0_LANE);
	v &= ~(0xfu << 4);
	v &= ~(0xfu << 2);
	v |= (0x3u << 2);
	v &= ~(1u << 1);
	wr(sysreg, SYSREG_PCIE0_LANE, v);
	wr(sysreg, SYSREG_PCIE0_LANE, rd(sysreg, SYSREG_PCIE0_LANE) | (1u << 12));

	/* pcs_g_rst: 1, 0, 1 */
	wr(elbi, ELBI_PCS_G_RST, 1);
	us(10);
	wr(elbi, ELBI_PCS_G_RST, 0);
	us(10);
	wr(elbi, ELBI_PCS_G_RST, 1);
	us(10);

	for (i = 0; i < 48; i++) {
		wr(phy, (uint32_t)i * 4, phy_cmn_ch0[i]);
	}
	for (i = 0; i < 80; i++) {
		wr(phy, (uint32_t)(0x30 + i) * 4, phy_trsv_ch0[i]);
	}

	/* channel 0's PCS: tx latency, refclk out, L1SS timeout */
	wr(pcs, 0x0F8, 0x70);
	wr(pcs, 0x100, 0x87);
	wr(pcs, 0x104, 0x50);
	v = rd(pcs, 0x00C);
	v &= ~(1u << 1);
	v |= (1u << 4);
	wr(pcs, 0x00C, v);

	/* PCIE_MAC RST: 1, 0, 1 */
	wr(elbi, ELBI_MAC_RST, 1);
	us(10);
	wr(elbi, ELBI_MAC_RST, 0);
	us(10);
	wr(elbi, ELBI_MAC_RST, 1);
	us(10);

	/* PCIE_PHY PCS&PMA(CMN)_RST: 1, 0, 1 */
	wr(elbi, ELBI_PHY_PCS_PMA_RST, 1);
	us(10);
	wr(elbi, ELBI_PHY_PCS_PMA_RST, 0);
	us(10);
	wr(elbi, ELBI_PHY_PCS_PMA_RST, 1);
	us(100);

	/* CDR reset */
	v = rd(pcs, 0x0D0);
	v |= (0x3u << 6);
	wr(pcs, 0x0D0, v);
	us(20);
	v = rd(pcs, 0x0D0);
	v &= ~(0x3u << 6);
	v |= (0x2u << 6);
	wr(pcs, 0x0D0, v);
	v &= ~(0x3u << 6);
	wr(pcs, 0x0D0, v);
}

/* dw_pcie_setup() + dw_pcie_setup_rc(), one lane, on the DBI the root complex answers on */
static void
rc_dw_setup(vm_offset_t dbi)
{
	uint32_t v;

	/* dw_pcie_setup: num-lanes = 1 */
	v = rd(dbi, 0x710);
	v = (v & ~(0x3fu << 16)) | (1u << 16);
	wr(dbi, 0x710, v);
	v = rd(dbi, 0x80C);
	v = (v & ~(0x1fu << 8)) | (1u << 8);
	wr(dbi, 0x80C, v);

	/* dw_pcie_setup_rc: RC BARs */
	wr(dbi, 0x010, 0x00000004);
	wr(dbi, 0x014, 0x00000000);

	/* interrupt pins */
	set_bits(dbi, 0x8BC, 1, 1);
	v = rd(dbi, 0x03C);
	v = (v & 0xffff00ffu) | 0x00000100u;
	wr(dbi, 0x03C, v);
	set_bits(dbi, 0x8BC, 1, 0);

	/* bus numbers */
	v = rd(dbi, 0x018);
	v = (v & 0xff000000u) | 0x00ff0100u;
	wr(dbi, 0x018, v);

	/* command: IO, memory, master, SERR */
	v = rd(dbi, 0x004);
	v = (v & 0xffff0000u) | 0x00000107u;
	wr(dbi, 0x004, v);

	/*
	 * No ATU here: the Exynos glue has rd_other_conf of its own and dw_pcie_setup_rc skips the ATU
	 * for that; the viewports are the next step.
	 */
	wr(dbi, 0x010, 0x00000000);

	/* class: PCI bridge */
	set_bits(dbi, 0x8BC, 1, 1);
	wr16(dbi, 0x00A, 0x0604);
	set_bits(dbi, 0x8BC, 1, 0);

	/* ask for a speed change */
	v = rd(dbi, 0x80C);
	v |= (1u << 17);
	wr(dbi, 0x80C, v);
}

/* exynos_pcie_setup_rc(): the RC's IDs, one lane at 5 GT/s, 26 MHz aux clock, retrain */
static void
rc_exynos_setup(vm_offset_t dbi)
{
	uint32_t v;

	set_bits(dbi, 0x8BC, 1, 1);
	wr16(dbi, 0x000, 0x144d);        /* PCI_VENDOR_ID_SAMSUNG */
	wr16(dbi, 0x002, 0xecec);        /* PCI_DEVICE_ID_EXYNOS + ch_num (0) */

	/* link capabilities: 1 lane, L1 exit latency 64 us, 5 GT/s */
	v = rd(dbi, 0x07C);
	v &= ~((0x7u << 15) | (0x3fu << 4) | 0xfu);
	v |= (0x7u << 15) | (1u << 4) | 0x2u;
	wr(dbi, 0x07C, v);

	wr(dbi, 0xB40, 0x1A);            /* auxiliary clock: 26 MHz */
	wr(dbi, 0xB44, 0xEA);            /* L1.2 durations */
	wr(dbi, 0x044, 0x00000000);      /* PM control and status */

	/* retrain */
	v = rd(dbi, 0x080);
	v |= 0x20u;
	wr(dbi, 0x080, v);

	/* target link speed from the device tree: GEN1 */
	v = rd(dbi, 0x0A0);
	v &= ~0x0fu;
	v |= 0x1u;
	wr(dbi, 0x0A0, v);
}

/* stage 6: the endpoint's BARs sized and placed in the memory window, its memory decoding on */
static void
ep_enumerate(vm_offset_t dbi, vm_offset_t cfg)
{
	uint32_t id, class, hdr, sub, next = 0x14000000u, at, v;
	int b;

	id = rd(cfg, 0x000);
	if ((id & 0xffffu) == 0xffffu || id == 0) {
		say("wifi: 6: nothing answers at 1:00.0 (%08x)\n", id);
		return;
	}
	class = rd(cfg, 0x008);
	hdr = rd(cfg, 0x00C);
	sub = rd(cfg, 0x02C);
	say("wifi: 6: 1:00.0 is %04x:%04x%s, class %06x rev %02x, header %02x, subsystem %04x:%04x\n",
	    id & 0xffffu, id >> 16, (id & 0xffffu) == 0x14e4u ? " (Broadcom)" : " (NOT Broadcom)",
	    class >> 8, class & 0xffu, (hdr >> 16) & 0x7fu, sub & 0xffffu, sub >> 16);

	/* the capabilities, walking the list */
	at = rd(cfg, 0x034) & 0xfcu;
	if (at != 0) {
		say("wifi: 6: capabilities:");
		for (int n = 0; at >= 0x40 && n < 24; n++) {
			uint32_t cap = rd(cfg, at);

			say(" %02x@%02x", cap & 0xffu, at);
			at = (cap >> 8) & 0xfcu;
		}
		say("\n");
	}
	if (((hdr >> 16) & 0x7fu) != 0) {
		say("wifi: 6: not an endpoint's header: the BARs are left alone\n");
		return;
	}

	/* size every BAR with decoding off (it is, after reset), then place it, aligned to its size */
	for (b = 0; b < 6; b++) {
		uint32_t off = 0x010u + 4u * (uint32_t)b;
		uint32_t was = rd(cfg, off), lo, hi = 0xffffffffu;
		bool is64 = (was & 0x7u) == 0x4u;
		uint64_t mask, size;

		wr(cfg, off, 0xffffffffu);
		lo = rd(cfg, off);
		wr(cfg, off, was);
		if (is64 && b < 5) {
			uint32_t was_hi = rd(cfg, off + 4);

			wr(cfg, off + 4, 0xffffffffu);
			hi = rd(cfg, off + 4);
			wr(cfg, off + 4, was_hi);
		}
		if (lo == 0) {
			continue;
		}
		if (was & 1u) {
			say("wifi: 6: BAR%d: I/O (%08x), left alone\n", b, lo);
			continue;
		}
		mask = ((uint64_t)hi << 32) | (lo & ~0xfu);
		size = ~mask + 1;
		if (!is64) {
			size &= 0xffffffffu;
		}
		next = (uint32_t)((next + (uint32_t)size - 1u) & ~((uint32_t)size - 1u));
		if (size == 0 || next + (uint32_t)size > 0x14000000u + 0xFF0000u) {
			say("wifi: 6: BAR%d: %s, %llu bytes: does not fit the window, left unplaced\n", b,
			    is64 ? "64-bit" : "32-bit", size);
		} else {
			wr(cfg, off, next | (was & 0xfu));
			if (is64) {
				wr(cfg, off + 4, 0);
			}
			say("wifi: 6: BAR%d: %s%s, %llu bytes (%llu KB), placed at %#x (read back %08x, %08x)\n", b,
			    is64 ? "64-bit" : "32-bit", (was & 8u) ? " prefetchable" : "", size, size >> 10, next,
			    rd(cfg, off), rd(cfg, off + 4));
			g_bar_address[b] = next;
			g_bar_size[b] = size;
			next = next + (uint32_t)size;
		}
		if (is64) {
			b++;
		}
	}

	/* the bridge's own memory window: 0x14000000 to 0x14FEFFFF, 1 MB granules */
	wr(dbi, 0x020, (0x14FEu << 16) | 0x1400u);

	/* the endpoint's memory decoding on (bus mastering stays off for now) */
	v = rd(cfg, 0x004);
	wr(cfg, 0x004, (v & 0xffffu) | 0x2u);
	say("wifi: 6: command/status now %08x (memory decoding on)\n", rd(cfg, 0x004));
}

/* the ATU's two outbound windows: memory (region 0) and configuration (region 1, bus 1) */
static void
rc_atu(vm_offset_t dbi)
{
	/* memory: CPU 0x14000000 -> bus 0x14000000, 0xFF0000 */
	wr(dbi, 0x900, 0x0);                 /* outbound, region 0 */
	wr(dbi, 0x90C, 0x14000000);
	wr(dbi, 0x910, 0x0);
	wr(dbi, 0x914, 0x14000000 + 0xFF0000 - 1);
	wr(dbi, 0x918, 0x14000000);
	wr(dbi, 0x91C, 0x0);
	wr(dbi, 0x904, 0x0);                 /* PCIE_ATU_TYPE_MEM */
	wr(dbi, 0x908, 1u << 31);            /* enable */

	/* configuration: CPU 0x14FFE000 -> bus 1, dev 0, function 0 */
	wr(dbi, 0x900, 0x1);                 /* outbound, region 1 */
	wr(dbi, 0x90C, 0x14FFE000);
	wr(dbi, 0x910, 0x0);
	wr(dbi, 0x914, 0x14FFE000 + 0x2000 - 1);
	wr(dbi, 0x918, (1u << 24));          /* PCIE_ATU_BUS(1) */
	wr(dbi, 0x91C, 0x0);
	wr(dbi, 0x904, 0x4);                 /* PCIE_ATU_TYPE_CFG0 */
	wr(dbi, 0x908, 1u << 31);            /* enable */
}

void
hakios_exynos9820_pcie_init(void)
{
	uint32_t step = 0;
	vm_offset_t pmu = 0, cmu = 0, sysreg = 0, elbi = 0, peric0 = 0, fsys1 = 0;
	vm_offset_t phy = 0, pcs = 0, dbi = 0, cfg = 0, bar0 = 0;
	uint32_t mstr, dbig, pclk;
	uint32_t i, v, lc, ep;
	bool open;

	if (!PE_parse_boot_argn("wifi_pcie", &step, sizeof(step)) || step == 0) {
		return;
	}
	say("wifi: pcie ch0 (S10, beyond1lte): stage %u\n", step);
	pmu = ml_io_map(PMU_PA, 0x1000);
	cmu = ml_io_map(CMU_FSYS1_PA, 0x4000);
	sysreg = ml_io_map(SYSREG_PA, 0x1000);
	if (pmu == 0 || cmu == 0 || sysreg == 0) {
		say("wifi: a block could not be mapped: not looked at\n");
		return;
	}
	say32("PMU PCIE_PHY_CONTROL", pmu, EXYNOS_PCIE_PMU_PCIE_PHY_CONTROL);
	say32("CMU_FSYS1 MSTR_ACLK", cmu, CMU_FSYS1_PCIE_MSTR);
	say32("CMU_FSYS1 DBI_ACLK", cmu, CMU_FSYS1_PCIE_DBI);
	say32("CMU_FSYS1 PCLK", cmu, CMU_FSYS1_PCIE_PCLK);

	mstr = rd(cmu, CMU_FSYS1_PCIE_MSTR);
	dbig = rd(cmu, CMU_FSYS1_PCIE_DBI);
	pclk = rd(cmu, CMU_FSYS1_PCIE_PCLK);
	open = !(mstr & GATE_MANUAL) && (mstr & GATE_CG_VAL) &&
	       !(dbig & GATE_MANUAL) && (dbig & GATE_CG_VAL) &&
	       !(pclk & GATE_MANUAL) && (pclk & GATE_CG_VAL);
	if (!open) {
		say("wifi: PCIe gates MSTR %08x DBI %08x PCLK %08x: closed, ELBI not read\n", mstr, dbig, pclk);
		return;
	}
	say("wifi: PCIe gates open\n");

	elbi = ml_io_map(ELBI_PA, 0x1000);
	if (elbi == 0) {
		say("wifi: ELBI could not be mapped\n");
		return;
	}
	say32("ELBI APP_LTSSM_ENABLE", elbi, ELBI_APP_LTSSM_ENABLE);
	say32("ELBI RDLH_LINKUP", elbi, ELBI_RDLH_LINKUP);
	say32("ELBI PM_DSTATE", elbi, ELBI_PM_DSTATE);
	if (step < 2) {
		say("wifi: stage 1: read only (DBI not read: its clock follows the PHY)\n");
		return;
	}

	peric0 = ml_io_map(PERIC0_PA, 0x1000);
	fsys1 = ml_io_map(FSYS1_PA, 0x1000);
	if (peric0 == 0 || fsys1 == 0) {
		say("wifi: the pins could not be mapped\n");
		return;
	}
	say("wifi: 2: WLAN_REG_ON high (gpg0-5), PERST# low (gpf2-2), CLKREQ# function 2 with pull-up (gpf2-0), 200 ms\n");
	pin_out(peric0, BANK_GPG0, 5, 1);
	pin_out(fsys1, BANK_GPF2, 2, 0);
	set_bits(fsys1, BANK_GPF2 + 8, 0xfu << 0, 0x3u << 0);   /* pull-up on gpf2-0 */
	set_bits(fsys1, BANK_GPF2, 0xfu << 0, 0x2u << 0);       /* gpf2-0 to the controller */
	delay_for_interval(200, NSEC_PER_MSEC);
	say("wifi: 2: done; ELBI LTSSM %08x, LINKUP %08x, PM_DSTATE %08x\n",
	    rd(elbi, ELBI_APP_LTSSM_ENABLE), rd(elbi, ELBI_RDLH_LINKUP), rd(elbi, ELBI_PM_DSTATE));
	if (step < 3) {
		say("wifi: stage %u: the radio is powered, the PHY not out of isolation yet\n", step);
		return;
	}

	phy = ml_io_map(PHY_PA, 0x1000);
	pcs = ml_io_map(PCS_PA, 0x1000);
	if (phy == 0 || pcs == 0) {
		say("wifi: the PHY or its PCS could not be mapped\n");
		return;
	}

	/* PMU: the PHY out of isolation (probe does this before anything touches the PHY) */
	say("wifi: 3: PMU PCIE_PHY_CONTROL was %08x\n", rd(pmu, EXYNOS_PCIE_PMU_PCIE_PHY_CONTROL));
	set_bits(pmu, EXYNOS_PCIE_PMU_PCIE_PHY_CONTROL, 1, 1);
	delay_for_interval(1, NSEC_PER_MSEC);
	say("wifi: 3: PMU PCIE_PHY_CONTROL now %08x\n", rd(pmu, EXYNOS_PCIE_PMU_PCIE_PHY_CONTROL));

	/* soft core reset: 0, then 1 (establish_link) */
	wr(elbi, ELBI_SOFT_CORE_RESET, 0);
	us(20);
	wr(elbi, ELBI_SOFT_CORE_RESET, 1);

	/* PERST# high, and settle */
	pin_out(fsys1, BANK_GPF2, 2, 1);
	delay_for_interval(20, NSEC_PER_MSEC);

	/* APP_REQ_EXIT_L1_MODE: hardware mode, L1 NAK from the master */
	set_bits(elbi, ELBI_APP_REQ_EXIT_L1_MODE, APP_REQ_EXIT_L1_MODE | L1_REQ_NAK_CONTROL_MASTER,
		 APP_REQ_EXIT_L1_MODE | L1_REQ_NAK_CONTROL_MASTER);
	wr(elbi, ELBI_LINKDOWN_RST_CTRL_SEL, LINKDOWN_RST_MANUAL);

	/* Q-CH: no clock gating in the PMU, APB or AXI (ip_ver >= 0x889500) */
	set_bits(elbi, ELBI_QCH_SEL, (0xfu << 8) | (0xfu << 4) | (0xfu << 0), 0);

	phy_config_ch0(phy, pcs, sysreg, elbi);

	say("wifi: 3: PHY configured, PERST high, LTSSM not enabled\n");
	say32("SYSREG_FSYS1 PCIe word 0", sysreg, SYSREG_PCIE0);
	say32("SYSREG_FSYS1 PCIe word 1", sysreg, SYSREG_PCIE0_LANE);
	say32("ELBI APP_LTSSM_ENABLE", elbi, ELBI_APP_LTSSM_ENABLE);
	say32("ELBI RDLH_LINKUP", elbi, ELBI_RDLH_LINKUP);
	say32("ELBI PM_DSTATE", elbi, ELBI_PM_DSTATE);
	say32("ELBI QCH_SEL", elbi, ELBI_QCH_SEL);
	say32("PCS CDR_EN", pcs, 0x0D0);
	say32("PCS refclk out", pcs, 0x100);

	dbi = ml_io_map(DBI_PA, 0x1000);
	if (dbi != 0) {
		say32("DBI vendor/device", dbi, 0x000);
		say32("DBI class/revision", dbi, 0x008);
	}
	say("wifi: stage 3: the PHY is out of isolation; the link waits for LTSSM\n");
	if (step < 4 || dbi == 0) {
		return;
	}

	/* stage 4: the root complex, then LTSSM */
	rc_dw_setup(dbi);
	rc_exynos_setup(dbi);
	say("wifi: 4: root complex set up (1 lane, 5 GT/s, 26 MHz aux, retrain)\n");
	say32("DBI link control 0x80", dbi, 0x080);
	say32("ELBI PM_DSTATE", elbi, ELBI_PM_DSTATE);

	wr(elbi, ELBI_APP_LTSSM_ENABLE, 1);
	say("wifi: 4: LTSSM enabled, polling the link state\n");
	for (i = 0; i < 2400; i++) {
		v = rd(elbi, ELBI_RDLH_LINKUP) & 0x1fu;
		if (v >= 0x0du && v <= 0x14u) {
			break;
		}
		us(10);
	}
	v = rd(elbi, ELBI_RDLH_LINKUP);
	say("wifi: 4: LINKUP %08x after %u polls, PM_DSTATE %08x\n", v, i, rd(elbi, ELBI_PM_DSTATE));
	if ((v & 0x1fu) >= 0x0du && (v & 0x1fu) <= 0x14u) {
		lc = rd(dbi, 0x080);
		say("wifi: 4: link up: GEN%u, width %u\n", (lc >> 16) & 0xfu, (lc >> 20) & 0x3fu);
	} else {
		say("wifi: 4: the link did not come up\n");
	}
	if (step < 5) {
		return;
	}

	/* stage 5: the viewports (ATU), then the endpoint's configuration space */
	rc_atu(dbi);
	cfg = ml_io_map(EXYNOS_PCIE_CFG_PA, 0x2000);
	if (cfg == 0) {
		say("wifi: 5: the configuration space could not be mapped\n");
		return;
	}
	say("wifi: 5: ATU set (mem 0x14000000 -> bus 0x14000000, cfg bus 1 dev 0)\n");
	say32("EP vendor/device", cfg, 0x000);
	say32("EP command/status", cfg, 0x004);
	say32("EP class/revision", cfg, 0x008);
	say32("EP BAR0", cfg, 0x010);
	say32("EP BAR1", cfg, 0x014);
	say32("EP capability list", cfg, 0x034);
	ep = rd(cfg, 0x000);
	if (ep == 0xffffffffu) {
		say("wifi: 5: no endpoint answered (all ones)\n");
	} else if ((ep & 0xffffu) == 0x14e4u) {
		say("wifi: 5: Broadcom endpoint on the link, device %#x\n", ep >> 16);
	} else {
		say("wifi: 5: an endpoint answered, vendor %#x device %#x\n", ep & 0xffffu, ep >> 16);
	}
	if (step < 6) {
		return;
	}
	ep_enumerate(dbi, cfg);
	if (step < 7) {
		return;
	}

	/* stage 7: the chip's own registers, through the BAR it now has */
	bar0 = ml_io_map(0x14000000, 0x10000);
	if (bar0 == 0) {
		say("wifi: 7: BAR0 could not be mapped\n");
		return;
	}
	say("wifi: 7: BAR0 mapped at 0x14000000, 64 KB\n");
	say32("BAR0 +0x0000", bar0, 0x0000);
	say32("BAR0 +0x0004", bar0, 0x0004);
	say32("BAR0 +0x1000", bar0, 0x1000);
	say32("BAR0 +0x4000 (PCIe2 core)", bar0, 0x4000);
	say32("BAR0 +0x4004", bar0, 0x4004);
	if (step < 8) {
		return;
	}

	/*
	 * stage 8: the chip's backplane through BAR0's window. Broadcom's PCIe core takes the window's base in the
	 * endpoint's configuration space at 0x80 (BRCMF_PCIE_BAR0_WINDOW, 4 KB granules) and the offset inside BAR0.
	 * ChipCommon is at 0x18000000 on the BCM4361; its first word is the chip ID.
	 */
	say("wifi: 8: backplane: config 0x80 = 0x18000000, then BAR0+0\n");
	wr(cfg, 0x080, 0x18000000u);
	say("wifi: 8: config 0x80 now %08x\n", rd(cfg, 0x080));
	say32("backplane 0x18000000 +0x00 (chip ID)", bar0, 0x0000);
	say32("backplane 0x18000000 +0x04", bar0, 0x0004);
	say32("backplane 0x18000000 +0x08", bar0, 0x0008);
	say32("backplane 0x18000000 +0x0c", bar0, 0x000C);
	if (step < 9) {
		return;
	}

	/* stage 9: the config window back to the endpoint's own (bus 1, device 0), then the hand-over */
	wr(cfg, 0x080, 0x0);
	rc_atu(dbi);
	g_elbi = elbi;
	g_cfg = cfg;
	g_dbi = dbi;
	g_peric0 = peric0;
	g_fsys1 = fsys1;
	g_reg_on = true;
	{
		uint32_t cmd = rd(cfg, 0x004);

		wr(cfg, 0x004, (cmd & 0xffffu) | 0x2u);
		say("wifi: 9: 1:00.0 memory decoding on (command %08x), handing it to brcmfmac\n", rd(cfg, 0x004));
	}
	g_handed = true;
	hakios_brcmfmac_start();
}

/* ---- what the radio's driver above sees (sys/hakios.exynos_pcie.h) ---------------------------------- */

bool
hakios_exynos_pcie_ready(void)
{
	return g_handed;
}

uint32_t
hakios_exynos_pcie_config_read(uint32_t offset)
{
	if (!g_handed || offset >= 0x2000) {
		return 0xffffffffu;
	}
	return rd(g_cfg, offset & ~3u);
}

void
hakios_exynos_pcie_config_write(uint32_t offset, uint32_t value)
{
	if (g_handed && offset < 0x2000) {
		wr(g_cfg, offset & ~3u, value);
	}
}

bool
hakios_exynos_pcie_bar(unsigned bar, uint64_t *address, uint64_t *size)
{
	if (!g_handed || bar >= 6 || g_bar_address[bar] == 0) {
		return false;
	}
	*address = g_bar_address[bar];
	*size = g_bar_size[bar];
	return true;
}

void
hakios_exynos_pcie_intx(bool on)
{
	if (!g_handed) {
		return;
	}
	wr(g_elbi, 0x00C, 0);
	wr(g_elbi, 0x000, rd(g_elbi, 0x000));
	if (on) {
		wr(g_elbi, 0x034, 0);
		wr(g_elbi, 0x038, 0);
		wr(g_elbi, 0x010, 0);
		wr(g_elbi, 0x014, 0);
		wr(g_elbi, 0x00C, 0x55u);
	}
}

uint32_t
hakios_exynos_pcie_intx_ack(void)
{
	uint32_t latched;

	if (!g_handed) {
		return 0;
	}
	latched = rd(g_elbi, 0x000);
	wr(g_elbi, 0x000, latched);
	return latched;
}

void
hakios_exynos_pcie_say_dma(const char *when)
{
	if (!g_handed) {
		return;
	}
	say("wifi: %s: root port command/status %08x, endpoint %08x, ELBI IRQ latch %08x\n", when,
	    rd(g_dbi, 0x004), rd(g_cfg, 0x004), rd(g_elbi, 0x000));
}

void
hakios_exynos_pcie_quiesce(void)
{
	if (!g_reg_on || g_peric0 == 0 || g_fsys1 == 0) {
		return;
	}
	if (g_handed) {
		wr(g_elbi, 0x00C, 0);
		wr(g_elbi, 0x000, rd(g_elbi, 0x000));
	}
	pin_out(g_fsys1, BANK_GPF2, 2, 0);
	pin_out(g_peric0, BANK_GPG0, 5, 0);
	g_reg_on = false;
	say("wifi: at the run's end: PERST# low, WLAN_REG_ON low\n");
}
