// SPDX-License-Identifier: MIT-0
/*
 * The cellular modem of the Galaxy S9 (starlte, SM-G960F; Exynos 9810, Samsung's ss360ap) and the Galaxy S10
 * (beyond1lte, SM-G973N/F; Exynos 9820, Samsung's S5000AP, built with HAKIOS_DEVICE_IS_BEYOND1LTE; the S10 section is
 * below). Only with boot-arg cp=N on this phone; with cp absent or 0 nothing below runs: no register is read, no
 * memory mapped, no call made to the secure world.
 *
 * THE GALAXY S10 (beyond1lte: Exynos 9820, Shannon S5000AP; Samsung modem_v1 "s5000ap", SIPC 5.0 over SBD)
 *   The same source is compiled for two SoCs. When the kernel is built for beyond1lte (HAKIOS_DEVICE_IS_BEYOND1LTE
 *   in bsd/dev/hakios.drivers.h), CP_S5000AP below is 1 and the numbers and power sequences are those of the Exynos
 *   9820 as Samsung's GPL kernel and the beyond1lte device tree give them:
 *   its memory      0xF0000000 + 0xB900000 ("modem_if", 185 MB). The CP sees it from 0x40000000. Its own layout is in
 *                   the memory map at BOOT + 0xA0 ("MEMn"): CP code/data up to the VSS placed at 0x7800000 (8 MB), L2B
 *                   at 0x8000000 (50 MB), IPC at 0xB200000 (5 MB, the same size as the S9's) and VPA (vparam) at
 *                   0xB700000 (2 MB). The driver reads the map from the RADIO image and uses the IPC offset and size
 *                   the image gives (device tree's shmem node agrees).
 *   its RADIO       the same table of contents (32-byte entries: TOC, BOOT, MAIN, VSS, NV, OFFSET), image and CRC
 *                   layout as the S9. Nothing of the EFS partition is written; NV is handled as the stages below say.
 *   the secure      the S9's SMC 0x82000700 (x1 2 open, 0 or CP memory address check; x2 BOOT size, x3 MAIN size;
 *   world           READ_CTRL 3 / WRITE_CTRL 4, REG 0 CP_CTRL_S / 1 CP_CTRL_NS) and clock 0x82001011 are the same on
 *                   the 9820 (Samsung pmucal_cp.c / pmucal_cp_exynos9820.h). The 9820 check may answer 0x100
 *                   ("signature check not finished") and then be continued with x1 = 8 until it answers something
 *                   else (Samsung link_device_shmem.c MODE_CP_CHECK_CONTINUE).
 *   the PMU         base 0x15860000. CP_CTRL_NS (offset 0x3010) and CP_CTRL_S (0x3014) go through the SMC (x3 is
 *                   still 0 for _S and 1 for _NS). CP_CONFIGURATION 0x3000 bit 0, CP_STATUS 0x3004 bit 0, CP_OUT 0x3020
 *                   bit 16 (dump_pc_no_pg), CP_IN 0x3024 bit 4. "cp_init" when CP_STATUS is 0: SMC write CP_CTRL_S
 *                   bit 3, set CP_CONFIGURATION bit 0, wait CP_STATUS bit 0 and CP_IN bit 4. Reset assert clears
 *                   CP_CONFIGURATION bit 0 and waits CP_STATUS bit 0 = 0; stop sets CP_OUT bit 16 first.
 *   AP2CP_CFG       0x15020000, bit 0, written 1 once the CP may run (s5000ap_on in Samsung modem_ctrl_s5000ap.c).
 *   the mailbox     0x15920000; the same register layout and word use as the S9 (words 0-9, the same sbi_* positions
 *                   of the beyond1lte device tree: cp_status 4:1, lte_active bit 5, pda_active bit 5 in the AP word,
 *                   ap_status 4:1, revision bits 13:6, dual SIM bits 15:14).
 *   the SBD          same PIO ring table as the S9 with the S5000AP's own iodev table: the first seven channels are
 *   ring table       cass, ipc0, ipc1, rfs0, csd, router and dm0, then the S10's ipc_loopback0 (channel 244), then the
 *                   two multipdp rings (channels 10 and 11, their buffers in the IPC memory as on the S9; the S10's
 *                   0xB700000/0xB900000 are left alone because cp_zc is not used before stage 7). Its 10 channels'
 *                   descriptors and the SBD layout (descriptor region at 2048, buffers at 64 KB) are those of
 *                   Samsung's link_device_memory_sbd.c/sbd.h for the 9820.
 *   Not yet ported for the S10: the zero-copy data path through the S10's L2B/ZMB region (stage 7's packet path),
 *   the S10's data-context ring format and the later stages. Stages 1-3 (look, load and SMC check, start and the
 *   SBD handshake) use the same code as the S9 with the numbers above.
 *
 * WHAT THE CP IS, AS THE AP SEES IT (the phone's device tree and Samsung's kernel, read as data)
 *   its memory     146 MB of the phone's DRAM at 0xF0000000 (the device tree's reserved "modem_if"), outside XNU's
 *                  RAM. The CP sees it at 0x40000000. The image's own table (below) divides it:
 *                    0x0000000  the CP's code and data, 121 MB (BOOT at 0, MAIN at 0x10000, NV at 0x4900000)
 *                    0x7900000  VSS, the voice processor's, 7 MB
 *                    0x8000000  IPC, 5 MB: the memory both sides talk through
 *                    0x8500000  ZMC, 11 MB: downlink packets' buffers (not used here)
 *                    0x9000000  VPA, 2 MB
 *   its image      the phone's RADIO partition, read only, used exactly as it is. It starts with a table of
 *                  contents of 32-byte entries (name[12], offset in the partition, address for the CP, size, CRC-32,
 *                  number): TOC, BOOT, MAIN, VSS, NV, OFFSET. An entry goes to (its address - BOOT's address) in the
 *                  CP's memory. NV has no bytes in RADIO: it is the place of the phone's own non-volatile data
 *                  (Android's boot daemon copies /efs/nv_data.bin there). This driver never writes the EFS partition
 *                  and never mounts it. With cp_nv=2 (the owner's decision of 13 Nov 2026) it READS /nv_data.bin out
 *                  of EFS at boot through a read-only ext4 reader (hakios.ext4ro.h over hakios_ufs_read_partition,
 *                  which has no write path), keeps it in RAM for the run and gives it to the CP; only its size and a
 *                  CRC prefix are logged. With cp_nv=1 it takes a file "nv_data.bin" that the boot image's builder
 *                  put beside the kernel (hakios_image_file("fw", ...)); without either the place is filled with zeros.
 *   the secure     the image is checked and the CP's memory closed by Samsung's EL3 monitor, not by us:
 *   world          SMC 0x82000700 with x1 = the mode (2: open the memory for loading; 0, or'ed with the memory's
 *                  address when the image carries its memory table: check BOOT and MAIN and lock), x2 = BOOT's size,
 *                  x3 = MAIN's size, each between SMC 0x82001011 x1 = 0 and x1 = 1 (the hash engine's clock on and
 *                  off). Its answer is 0 or one of Samsung's error numbers (smc_error below). If it refuses, this
 *                  driver stops: nothing is patched, skipped or retried another way.
 *   the PMU        0x14060000. CP_CTRL_NS (0x30) and CP_CTRL_S (0x34) belong to the secure world and are read and
 *                  written through the same SMC (x1 = 3 read, with x2 = 0 or 1 for the low and high half, x3 = 0 for
 *                  _S and 1 for _NS; x1 = 4 write, x2 = the value). CP_STAT 0x38, CENTRAL_SEQ_CP_CONFIGURATION 0x280
 *                  and _STATUS 0x284 (bits 23:16: 0x80 while the CP is held in reset), RESET_SEQUENCER_STATUS 0x504
 *                  (bits 2:0: 0 before the CP has ever been powered, 5 when it has), the CP's power-down
 *                  configuration 0x1320-0x1338, CLEANY_BUS_CP 0x3920/0x3924.
 *   AP2CP_CFG      0x14820000 bit 0: EL3 prepares the CP's view of the memory at cold boot; writing 1 here lets the
 *                  CP's processor run.
 *   the mailbox    0x14170000. INTGR1 (0x1C) bit n raises interrupt n at the CP; INTSR0 (0x14) bits 31:16 are the
 *                  CP's interrupts to the AP, cleared through INTCR0 (0x0C) and masked by INTMR0 (0x10); 64 shared
 *                  words ISSRn at 0x80 + 4n. This phone's use: word 0 the AP's message, word 1 the CP's, word 2 the
 *                  AP's state (bit 0 wake lock, 4:1 state, 5 "PDA active", 13:6 the board's revision, 15:14 dual
 *                  SIM), word 3 the CP's state (4:1 state, 5 "LTE active"). Interrupt 0 each way says "word 0/1 has
 *                  a message"; the AP's 1 is "wake up". Read by polling here (the interrupts stay masked).
 *   a message      bit 7 valid; with bit 6 a command in bits 5:0 (1 INIT_START, 2 INIT_END, 8 PHONE_START,
 *                  0xD PIF_INIT_DONE, 7 CRASH_RESET, 9 CRASH_EXIT); without it bit 0 "there is data in the rings".
 *   the IPC        its first words are a magic number and an "access" word, then the old two queues' pointers; the
 *   memory         boot loader of the CP talks through the old "raw" queue (to the CP at 12288, 2084864 bytes;
 *                  from it at 2097152, 2097152 bytes; head and tail words at 24/28 and 32/36) with the magic "BOOT"
 *                  (0x424F4F54). The running CP talks through rings of buffers (Samsung's "SBD"): at 2048 a table
 *                  the AP writes (version, channels, per channel and direction the ring's length, buffer size and
 *                  where its arrays of offsets and sizes are), the rings' read and write counters after it, the
 *                  buffers from 64 KB up; magic 0xAA and access 1 once the link is up.
 *   a frame        Samsung's SIPC5: a byte 0xF8 (bit 2: padded), the channel, the length (16 bits, header included),
 *                  then the message. Channels: 215 the boot loader, 235 the phone's control messages ("FMT"),
 *                  245 the CP's file requests to the AP ("RFS").
 *
 * THE STAGES (cp=N)
 *   1  a look, nothing changed: the PMU's and the mailbox's registers, the two secure words (the SMC's read),
 *      the first words of the CP's memory as the boot loader left it, RADIO's table of contents.
 *   2  that, and the image loaded and checked: the CP's power domain started if it never was (CP_CTRL_NS bit 1,
 *      CP_CTRL_S bit 3), the memory opened (mode 2), BOOT, MAIN and VSS copied from RADIO and compared with the
 *      table's CRCs, the NV place filled (zeros, or the builder's file with cp_nv=1), then the secure world's
 *      check (mode 0). Its answer is logged. The CP is not started.
 *   3  that, and the CP started: the mailbox cleared, the AP's state word set, AP2CP_CFG written, the CP's state
 *      waited for, the boot loader's two questions (0x900D, answer 0xA00D; 0x9F00, answer 0xAF00), then the
 *      running CP's INIT_START, the ring table written, PIF_INIT_DONE, and its PHONE_START: "THE CP IS UP".
 *      It is watched for cp_wait seconds (20) and then put back in reset.
 *   4  that, and the link, ONLY with the phone's own NV data loaded (cp_nv=1 or 2): the one command this driver ever
 *      sends that changes anything, "phone state: low power mode" (Samsung IPC's power group 0x01, number 0x07,
 *      "execute", the two bytes 01 00: what Android sends for airplane mode), is put in the ring first, then
 *      INIT_END is said (and said again on every PHONE_START until the CP stops repeating it: it looks at the one
 *      message word about every 100 ms, and anything written there sooner replaces INIT_END). The running
 *      CP otherwise goes to its NORMAL state by itself, receiver on, looking for a network (seen on 12 Nov 2026 with
 *      zeros for NV; never again: with zeros or without cp_nv=1/2 this stage is refused and the run stays at stage
 *      3). The CP is stopped at once if its next "phone state" is not low power, if none comes in 5 s, or if a
 *      registration state other than "none" is ever reported. Everything the CP sends is logged (the channel, the
 *      message's group, number and type, its length; the phone state, the SIM status bytes, the registration state;
 *      a file request's kind, name, offset and length), one harmless question is asked (the modem's software
 *      version) and its answer logged. The CP's file requests are NOT answered and nothing it wants stored is
 *      kept. After cp_wait seconds (25) the CP is put back in reset.
 *
 *   5  that, and, ONLY when the phone's owner has asked for it, the radio: with the CP confirmed in low power mode
 *      and the SIM's status "ready" (0x82 or 0x83; a locked SIM ends the run, no PIN is ever sent), "phone state:
 *      normal" is asked for (the bytes 02 02: what Android sends when airplane mode is switched off). The phone
 *      then registers on its network as it does under Android. Logged: the phone state, every registration state,
 *      the serving network's operator code, the signal words. Two minutes after it has registered (or 90 s after
 *      the request if it has not) low power mode is asked for again, confirmed, and the CP put back in reset.
 *      No call, message, network or band selection is ever asked for; a data session only in stage 6.
 *
 *   6  that, and, ONLY with an access point name given by the builder (cp_apn=NAME: the operator's published default
 *      one; none is built in), a data context: 5 s after the phone has registered the context is defined (Samsung
 *      IPC's packet group 0x0D, number 1, "set": enable, context 1, type 2, the name) and, if the CP's general
 *      response accepts that, activated (number 4, "set": enable, context 1, no user name or password). These are
 *      the layouts of the public numbering for older Samsung modems, NOT confirmed for this one: the CP's answer
 *      to each is the result of the stage, and a refusal ends it (no second form is tried). Logged: each result
 *      word, the packet group's notifications (the call status' bytes; of the address configuration its length,
 *      context and the first octet only), and how many packets the CP put on the data channels (their length and
 *      IP version; nothing is sent on them and none is passed on). 20 s later the context is deactivated, then
 *      low power mode, then reset, as in stage 5.
 *
 *   7  that, and three packets of our own through the context, made and checked in this file (no interface is
 *      made, nothing of the system's is carried): with the context's IPv4 address and first DNS server taken from
 *      the CP's address configuration (kept in memory for the run, never logged beyond one octet), one ICMP echo
 *      request (to cp_ping=A.B.C.D, or to that DNS server) and one DNS question for the A record of example.com go
 *      up, and whatever comes down is checked (lengths, header and data checksums, addresses, the echo's and the
 *      question's identifiers) and counted: answered, not ours, IPv6, malformed. The rings, as Samsung's kernel
 *      uses them on this phone (read as facts): a data packet has no frame header, its channel (10: context 1) is
 *      in the upper half of its ring slot's size word; up through the "data" ring; down either through the "high
 *      priority" ring or, for the "data" ring, into buffers of the 11 MB "ZMC" region behind the IPC memory: the
 *      AP writes each slot's 64-bit data offset (from the IPC memory's start) and moves the ring's read counter
 *      as its offer, the CP fills a buffer, sets the slot's size word and moves the write counter. Here slot k
 *      always has the same 4 KB cell k, the offsets are never read back for use, the CP's counter is checked
 *      against the ring's length and against what was offered, a length over 2048 is a malformed packet, and a
 *      packet is copied out before it is looked at.
 *
 * NEVER DONE HERE: no partition is written; EFS is read only with cp_nv=2 (read-only, never mounted, never written);
 * no request that sets an identity, a band, a power or a calibration value, no test or factory mode, no PIN; the radio
 * is on only in stage 5. An answer that could carry an identity is logged as its length only.
 *
 * kern.hakios.cp.state reads where it got to (the stage reached, 100 + a stage that failed, 200 stopped);
 * kern.hakios.cp.go: 1 the state printed, 2 the CP stopped (reset asserted), 3 the version asked again.
 *
 * THE ARGUMENTS
 *   cp=N         the first N of the Galaxy S9's modem's six stages (1 a look, 2 its image loaded and checked, 3 started, 4 the link, 5 the network, 6 a data context, 7 three packets through it); 0 or none: left alone
 *   cp_sim=1     in low power mode, once the SIM is ready, one read of its administrative data file (EF_AD, 4 bytes: no identity) is asked, to see if the modem takes the public numbering's SIM read (seen twice on an SM-G960F: refused, result 0x8001)
 *   cp_ping=A.B.C.D  the address stage 7 sends its one echo request to (none: the context's first DNS server)
 *   cp_apn=NAME  the access point name stage 6 asks the data context for (the operator's published default; none: no stage 6)
 *   cp_nv=1      the phone's own NV data, a file nv_data.bin the image's builder put beside the kernel, is given to the modem (none: zeros, and no stage 4)
 *   cp_if=1      with cp=6 or 7 and cp_apn: the active data context becomes a network interface, pdp_ip0 (IPv4, point to point, the CP's address for it), and stays up: no deactivation, no return to low power, no two-minute limit; the modem runs until kern.hakios.cp.go=2. Off: the stages end as before
 *   cp_if_kb=N   with cp_if=1: at most N KB through pdp_ip0 in a boot, both ways (0, the default: no limit), then it drops
 *   cp_route=1   with cp_if=1: an IPv4 default route through pdp_ip0 (only when there is none yet: Wi-Fi's wins)
 *   cp_nv=2      the phone's own NV data read at boot from the EFS partition (/nv_data.bin, read-only, never mounted, never written), kept in RAM only; the CP's file requests for it (RFS NV read/write) are answered from that copy and its writes kept there for the run, never written back
 *   cp_rfs=1     with cp_nv=2: the CP's file opens (RFS command 0x11, e.g. CP_OMC_AUDIO_SLSI.bin) answered "not there" (handle -1,
 *                ENOENT) from RAM; nothing is read or opened. Off: they stay unanswered
 *   cp_vss=0     the image's VSS part (the voice processor's) is not copied
 *   cp_rev=N     the board's revision told to the modem (26, this phone's)
 *   cp_ds=N      the dual SIM field told to the modem (0)
 *   cp_wait=N    seconds the started modem is watched before it is put back in reset (20; 25 with the link)
 *   cp_delay=N   seconds after the boot before the modem's driver does anything (30), so that its lines are in the log
 *   cp_warm=1    go on with a CP that an earlier kernel of this power-on started (after a warm restart), reading and writing its memory as before 18 Nov. Off: such a CP is left alone and the modem needs a cold boot (one such run panicked: an SError)
 *
 * WHERE IT MAY RUN. The CP's memory is fixed by the boot chain at 0xF0000000. On a tree whose loader puts XNU itself
 * there this driver must not load anything: it checks that no page of the 146 MB is XNU's and that the kernel is not in
 * it, and does nothing if either fails. The 16.5 line's UEFI lands the payload there (devices/starlte/docs/modem-plan.md,
 * 1.5); its loader moves the payload to 0xD0000000 first and keeps the CP's memory out of XNU's RAM
 * (xnuloader/platforms/starlte.c: payload_home, keep_out), so the check passes there as it does on the ios-27 tree.
 * Built for the 16.5 kernel (xnu-8796) since 17 November 2026; not yet run on a phone under iOS 16.5.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/hakios.input.h>
#include <sys/hakios.log.h>
#include <sys/hakios.physmap.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/hakios.xnu.h>
#include <sys/hakios.exynos_soc.h>       /* bsd/dev/hakios.drivers.h: HAKIOS_DEVICE_IS_BEYOND1LTE */
#include "hakios.ext4ro.h"
#include <net/kpi_interface.h>
#include <net/kpi_protocol.h>
#include <net/if_types.h>
#include <net/route.h>
#include <net/if_dl.h>
#include <netinet/in.h>
#include <netinet/in_var.h>
#include <netinet6/in6_var.h>
#include <netinet6/nd6.h>
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <sys/sockio.h>
#include <sys/socket.h>

/* ---- addresses ---- */

#if defined(HAKIOS_DEVICE_IS_BEYOND1LTE)        /* Galaxy S10: Exynos 9820, Shannon S5000AP */
#define CP_S5000AP              1
#define CP_MEM_BYTES            0x0B900000ULL   /* "modem_if": 185 MB (0xF0000000..0xFB8FFFFF) */
#define CP_IPC_OFFSET           0x0B200000u     /* shmem,ipc_offset; the image's memory map is checked against it */
#define CP_IPC_BYTES            0x00500000u     /* shmem,ipc_size */
#define CP_PMU_PA               0x15860000UL    /* exynos9820: PMU_CP_* at 0x3000.. */
#define CP_MBOX_PA              0x15920000UL
#define CP_CFG_PA               0x15020000UL    /* ap2cp_cfg_addr */
#else                                            /* Galaxy S9: Exynos 9810, Shannon ss360ap */
#define CP_S5000AP              0
#define CP_MEM_BYTES            0x09200000ULL
#define CP_IPC_OFFSET           0x08000000u     /* the device tree's; the image's table is checked against it */
#define CP_IPC_BYTES            0x00500000u
#define CP_PMU_PA               0x14060000UL
#define CP_MBOX_PA              0x14170000UL
#define CP_CFG_PA               0x14820000UL    /* AP2CP_CFG */
#endif
#define CP_MEM_PA               0xF0000000ULL   /* the device tree's "modem_if" (both) */
#define CP_PMU_BYTES            0x4000
#define CP_GICD_PA              0x10100000UL    /* the interrupt controller: one "pending" word read, nothing else */

#if CP_S5000AP
#define PMU_CP_CTRL_NS          0x3010          /* through the SMC (x3 = 1) */
#define PMU_CP_CTRL_S           0x3014          /* through the SMC (x3 = 0) */
#define PMU_CP_CONFIGURATION    0x3000
#define PMU_CP_STATUS           0x3004
#define PMU_CP_OUT              0x3020
#define PMU_CP_IN               0x3024
#else
#define PMU_CP_CTRL_NS          0x0030          /* through the SMC */
#define PMU_CP_CTRL_S           0x0034          /* through the SMC */
#define PMU_CP_STAT             0x0038
#define PMU_CENTRAL_SEQ_CP_CFG  0x0280
#define PMU_CENTRAL_SEQ_CP_STAT 0x0284
#define PMU_RESET_SEQ_STAT      0x0504
#define PMU_CP_PWR_FIRST        0x1320          /* RESET_AHEAD, CLEANY_BUS, LOGIC_RESET, TCXO_GATE, DISABLE_ISO, RESET_ISO, DUMP_PC */
#define PMU_CLEANY_BUS_CP_CFG   0x3920
#define PMU_CLEANY_BUS_CP_STAT  0x3924
#endif

#define NS_PWRON                (1u << 1)
#define NS_RESET_SET            (1u << 2)
#define NS_DUMP_PC_NO_PG        (1u << 17)
#define S_START                 (1u << 3)
#define CP_OUT_DUMP_PC_NO_PG    (1u << 16)      /* 9820: CP_OUT bit 16 */
#define CP_IN_READY             (1u << 4)       /* 9820: CP_IN bit 4 */
#define CP_STATUS_READY         (1u << 0)       /* 9820: CP_STATUS bit 0 */

#define MBOX_MCUCTLR            0x00
#define MBOX_INTGR0             0x08
#define MBOX_INTCR0             0x0c
#define MBOX_INTMR0             0x10
#define MBOX_INTSR0             0x14
#define MBOX_INTMSR0            0x18
#define MBOX_INTGR1             0x1c
#define MBOX_INTCR1             0x20
#define MBOX_INTMR1             0x24
#define MBOX_INTSR1             0x28
#define MBOX_ISSR(n)            (0x80 + 4 * (n))
#define MBOX_WORDS              64

/* this phone's use of the mailbox (the device tree's mif_pdata) */
#define WORD_AP_MSG             0
#define WORD_CP_MSG             1
#define WORD_AP_STATE           2
#define WORD_CP_STATE           3
#define INT_AP_MSG              0
#define INT_AP_WAKEUP           1
#define IRQ_CP_MSG              0
#define AP_STATE_STATUS(v)      (((v) & 0xfu) << 1)
#define AP_STATE_PDA_ACTIVE     (1u << 5)
#define AP_STATE_REV(v)         (((v) & 0xffu) << 6)
#define AP_STATE_DS(v)          (((v) & 0x3u) << 14)
#define CP_STATE_STATUS(w)      (((w) >> 1) & 0xfu)
#define CP_STATE_ACTIVE(w)      (((w) >> 5) & 1u)

#define MSG_VALID               0x80
#define MSG_CMD                 0x40
#define MSG_DATA                0x01
#define CMD_INIT_START          0x01
#define CMD_INIT_END            0x02
#define CMD_CRASH_RESET         0x07
#define CMD_PHONE_START         0x08
#define CMD_CRASH_EXIT          0x09
#define CMD_PIF_INIT_DONE       0x0d

#define SMC_CP                  0x82000700u
#define SMC_CP_READ             3
#define SMC_CP_WRITE            4
#define SMC_CP_REG_S            0
#define SMC_CP_REG_NS           1
#define SMC_SSS_CLK             0x82001011u

/* the IPC memory */
#define IPC_MAGIC               0
#define IPC_ACCESS              4
#define IPC_RAW_TX_HEAD         24
#define IPC_RAW_TX_TAIL         28
#define IPC_RAW_RX_HEAD         32
#define IPC_RAW_RX_TAIL         36
#define IPC_RAW_TX_BUF          12288u
#define IPC_RAW_TX_BYTES        2084864u
#define IPC_RAW_RX_BUF          2097152u
#define IPC_RAW_RX_BYTES        2097152u
#define MAGIC_BOOT              0x424F4F54u
#define MAGIC_IPC               0xAAu

#define SBD_DESC                2048u           /* the table, in the first 64 KB */
#define SBD_BUFFERS             65536u
#define SBD_MAX_CHANNELS        32
#define SBD_RB_CH               12u             /* u32 version, channels, counters' offset; then rb_ch[32] of 16 bytes */
#define SBD_RB_DESC             (SBD_RB_CH + SBD_MAX_CHANNELS * 16u)   /* rb_desc[32][2] of 20 bytes */
#define SBD_GLOBAL_BYTES        (SBD_RB_DESC + SBD_MAX_CHANNELS * 2u * 20u)

#define CH_BOOT                 215
#define CH_FMT                  235
#define CH_RFS                  245
#define DATA_CID                1               /* the internet data context (cid 1) */
#define IMS_CID                 2               /* the separate IMS APN context (cid 2) */
#define IMS_APN                 "ims"

/* the channels of this phone's device tree that get a ring, in its order (the ones for other regions left out) */
static const struct ring_cfg {
	uint16_t ch;
	uint16_t ul_len, ul_size, dl_len, dl_size;
	const char *name;
} ring_cfgs[] = {
#if CP_S5000AP
	/*
	 * The beyond1lte iodevs in Samsung's order that link_device_memory_sbd.c's init_ctrl_tables() gives an SBD ring:
	 * the seven common ones, the S10's ipc_loopback0 (channel 244), then the two multipdp rings (their channel is
	 * the QoS priority 10/11; dims from iodev 16/17). rmnet0..7 are packet-switched channels, umts_boot0 and
	 * umts_ramdump0 are boot/dump, and smd4/umts_ciq0 are option-region channels ("kor_skt"/"usa_spr"), so the
	 * total is ten (the buffers end at 4,366,336 bytes of the 5 MB IPC memory). The data ring's downlink is 1024
	 * slots of 8 bytes (DTS iodev 17 dl_num_buffers = <0x400>; Nuxel's live SBD log prints RB_DESC[9][DL]
	 * rb_len:1024, buff_rgn size:8192): gl905 had 2048 here, so the CP's zero-copy downlink looked past the end
	 * of its ring and it never wrote a slot.
	 */
	{ 35, 16, 2048, 16, 2048, "cass" },
	{ CH_FMT, 16, 4096, 32, 4096, "ipc0" },
	{ 236, 16, 4096, 32, 4096, "ipc1" },
	{ CH_RFS, 16, 2048, 512, 2048, "rfs0" },
	{ 1, 32, 2048, 64, 2048, "csd" },
	{ 25, 16, 2048, 16, 2048, "router" },
	{ 28, 16, 2048, 128, 2048, "dm0" },
	{ 244, 16, 2048, 32, 2048, "loopback0" },
	{ 10, 256, 2048, 256, 2048, "data, high priority" },
	{ 11, 512, 2048, 1024, 8, "data" },
#else
	{ 35, 16, 2048, 16, 2048, "cass" },
	{ CH_FMT, 16, 4096, 32, 4096, "ipc0" },
	{ 236, 16, 4096, 32, 4096, "ipc1" },
	{ CH_RFS, 16, 2048, 512, 2048, "rfs0" },
	{ 1, 32, 2048, 64, 2048, "csd" },
	{ 25, 16, 2048, 16, 2048, "router" },
	{ 28, 16, 2048, 128, 2048, "dm0" },
	{ 10, 256, 2048, 256, 2048, "data, high priority" },
	{ 11, 512, 2048, 2048, 8, "data" },     /* its downlink ring holds addresses of ZMC buffers: none given here */
#endif
};
#define NRINGS                  (sizeof(ring_cfgs) / sizeof(ring_cfgs[0]))

struct ring {
	uint16_t len, size;
	uint32_t addr_v, size_v;        /* offsets of the arrays in the IPC memory */
	uint32_t buffers;               /* offset of the first buffer */
	uint32_t rp, wp;                /* offsets of the 16-bit counters */
};

struct toc_entry {
	char name[12];
	uint32_t offset, address, size, crc, number;
};

static struct {
	uint32_t stage;                 /* cp=N */
	volatile uint32_t state;
	vm_offset_t pmu, mbox, cfg, gicd, mem;
	uint8_t *ipc;
	uint8_t *zmb;                   /* S5000AP: the ZMB region behind the IPC map (modem_spare's last 5 MB), mapped once */
	uint8_t *pktproc;               /* S5000AP: modem_spare's packet-processor ring (descriptors + data), mapped once */
	struct toc_entry toc[16];
	uint32_t ntoc;
	const struct toc_entry *boot, *main, *vss, *nv;
	bool mem_table;                 /* the image carries its memory table: the check gets the memory's address */
	bool started, up, link;
	bool nv_loaded;                 /* the phone's own NV data is in the CP's memory (not zeros) */
	bool stop;                      /* something seen that this driver stops the CP for */
	bool link_acked;                /* the CP has taken INIT_END: it no longer repeats PHONE_START */
	bool version_answered, bands_asked;
	/* stage 5 */
	int sim_status;                 /* the SIM's last status byte, -1 none yet */
	int reg_state;                  /* the last registration state reported, -1 none yet */
	bool normal_asked, back_asked;  /* "normal" was asked for; then "low power" again */
	uint64_t normal_ms, registered_ms, back_ms, sim_ms;
	uint32_t reg_changes, signals, writes_dropped;
	uint32_t oes_requests;          /* OES start-up requests answered (at most 3) */
	uint32_t sim_probe;             /* cp_sim=1 */
	bool sim_asked;
	/* stage 6 */
	char apn[64];                   /* cp_apn: letters, digits, '.' and '-' only */
	uint32_t data_step;             /* 0 not begun, 1 defined (asked), 2 activation asked, 3 active (watched), 4 deactivation asked, 5 over */
	bool data_over;                 /* S5000AP: the data stage ended; keep the network up and do not start it again */
	uint64_t data_ms;
	int data_result;                /* the general response's result word to the request waited for, -1 none yet */
	uint8_t data_seq;               /* that request's sequence */
	uint32_t data_notes, data_configs, data_packets, data_bytes;
	/* IMS APN context (cid 2) and IMS registration state */
	uint32_t ims_step;             /* 0 idle, 1 set-profile sent, 2 define sent, 3 activate sent, 4 verify, 5 active, 6 failed */
	int ims_result;                /* the general response result for the outstanding IMS command, -1 none yet */
	uint8_t ims_seq;               /* that command's sequence */
	uint64_t ims_ms;               /* when the current IMS step was sent or last checked */
	bool ims_attached;             /* the CP reported CID 2 data call connected */
	bool ims_have4, ims_have6;
	uint8_t ims_ip4[4], ims_ip6[16];
	uint8_t ims_pcscf4[3][4], ims_pcscf6[3][16];
	uint8_t ims_pcscf4_count, ims_pcscf6_count;
	uint16_t ims_mtu;
	char imsi[16];                  /* the SIM's IMSI digits */
	uint8_t imsi_len;
	bool imsi_asked, imsi_ready;
	/* SIP 401 challenge, USIM AKA, IPsec and the REGISTER/refresh state */
	char ims_realm[64], ims_nonce[128], ims_alg[24], ims_sec_server[320];
	uint8_t ims_phase;              /* 0 idle, 1 initial REGISTER sent, 2 AKA sent, 3 AKA ok/send auth, 4 auth sent, 5 failed, 6 registered, 7 refresh sent */
	bool ims_challenge, ims_aka_ok, ims_aka_fail;
	uint8_t ims_res[16], ims_res_len, ims_ck[16], ims_ik[16];
	uint32_t ims_reg_rnd;           /* Call-ID/From tag seed of the challenged initial REGISTER */
	uint64_t ims_phase_ms;
	uint32_t ims_srv_spi_c, ims_srv_spi_s;
	uint16_t ims_srv_port_c, ims_srv_port_s;
	uint32_t ims_esp_seq;
	bool ims_esp_rx;
	uint32_t ims_cseq, ims_expires_s;   /* IMS registration/refresh state */
	uint64_t ims_refresh_ms;        /* next scheduled refresh (80% of expiry, 30 s after failure) */
	bool ims_registered;
	uint8_t ims_renew_round;        /* fresh client port/SPI offered on each renewal REGISTER */
	bool ims_queried;
	/* SMS over IMS: SMSC address from the CP, registered public identity and Service-Route */
	uint8_t smsc[12], smsc_len, smsc_tries;
	uint64_t smsc_ms;
	bool smsc_asked;
	char ims_service_route[384], ims_public_impu[160];
	/* stage 7: the context's addresses are here for the run only and are never logged */
	uint8_t ip4[4], dns4[4], ping4[4];
	bool have4, ping_given;
	uint8_t ip6[16], dns6[2][16];
	bool have6;
	uint8_t prefix4;
	uint16_t ip_mtu;
	uint16_t zc_alloc, zc_pre;      /* the zero-copy ring: the next slot to offer, the next to take: ours, never read back */
	uint16_t dns_port, dns_id;
	uint64_t ping_sent_ms, ping_ms, dns_sent_ms, dns_ms;
	uint32_t data_up, data_up_bytes, data_bad, data_v6, data_other, dns_rcode, dns_answers;
	uint32_t pkt_fore, pkt_rear, pkt_bad;   /* S5000AP packet processor: last pointers seen, bad descriptors */
	uint64_t init_end_ms, phone_start_ms;
	uint64_t lpm_sent_ms;           /* when "low power mode" was asked */
	int phone_state;                /* the CP's last "phone state" notification: 1 low power, 2 normal; -1 none yet */
	struct ring ul[NRINGS], dl[NRINGS];
	uint8_t mseq;
	uint32_t frames[NRINGS], rfs_requests, fmt_messages, phone_starts;
	uint32_t rev, ds, wait_s, delay_s, nv_file, vss_on;
	uint32_t more[NRINGS];          /* bytes still to come of a frame longer than one buffer */
	bool multi[NRINGS];             /* the frames now coming on a ring are the rest of a message already seen */
	uint32_t rfs_more;              /* bytes of a file request still to come in later frames */
	/* cp_nv=2: the NV data in RAM (kernel memory only; never written anywhere) and an NV write being received */
	uint8_t *nv_ram;
	uint32_t nv_ram_size;
	bool w_active;
	uint8_t w_id;
	uint32_t w_off, w_len, w_got;
	uint32_t rfs_answered, nv_writes_kept, nv_reads_answered;
	uint32_t if_on, route_on;       /* cp_if=1, cp_route=1 */
	uint32_t if_kb;                 /* cp_if_kb=N */
	uint32_t dropped[NRINGS];       /* such frames dropped */
	/* the modem's state for user space (kern.hakios.cp.info; kern.hakios.cp.addr for root): no identity in any of it */
	uint8_t dns4b[4];               /* the context's second DNS server (never logged) */
	int tech, bars, dbm;            /* the registration's technology, the icon's bars, the strength in dBm; -1/0 none yet */
	char oper[8];                   /* the serving network's operator code (country + network: the same for everyone on it) */
	uint32_t gen;                   /* bumped on every change of the above */
	uint32_t rfs_open, rfs_opens;   /* cp_rfs=1: the CP's file opens answered "not there" (from RAM: nothing is read) */
	/* one EFS file read into RAM read-only for the CP's RFS OPEN FILE (FLL.bin), served as fd 1 */
	uint8_t *efs_file;
	uint32_t efs_file_size, efs_file_pos;
	bool efs_file_loaded, efs_file_open;
	uint64_t busy_ms;               /* the last time something came from the CP or waited to go to it */
	uint64_t lost_ms;               /* when a registration was lost (0: registered, or never was) */
} cp;

static int cp_go;
static int cp_state_out;

SYSCTL_DECL(_kern_hakios);
SYSCTL_NODE(_kern_hakios, OID_AUTO, cp, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "the cellular modem (Shannon; hakios.shannon.c, cp=N)");
SYSCTL_NODE(_kern_hakios_cp, OID_AUTO, ims, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "IMS registration and SMS over IMS (hakios.shannon.c)");
SYSCTL_INT(_kern_hakios_cp, OID_AUTO, state, CTLFLAG_RD | CTLFLAG_KERN | CTLFLAG_LOCKED, &cp_state_out, 0, "the stage reached (1 looked, 2 loaded and checked, 3 the CP up, 4 the link up), 100 + the stage that failed, 200 stopped");
SYSCTL_INT(_kern_hakios_cp, OID_AUTO, go, CTLFLAG_RW | CTLFLAG_KERN | CTLFLAG_LOCKED, &cp_go, 0, "set: 1 the state printed, 2 the CP stopped, 3 the version asked");

/* ---- small things ---- */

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

static inline uint32_t
ipc_rd32(uint32_t off)
{
	return *(volatile uint32_t *)(void *)(cp.ipc + off);
}

static inline void
ipc_wr32(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(void *)(cp.ipc + off) = v;
}

static inline uint16_t
ipc_rd16(uint32_t off)
{
	return *(volatile uint16_t *)(void *)(cp.ipc + off);
}

static inline void
ipc_wr16(uint32_t off, uint16_t v)
{
	*(volatile uint16_t *)(void *)(cp.ipc + off) = v;
}

static void
set_state(uint32_t s)
{
	cp.state = s;
	cp_state_out = (int)s;
}

static uint64_t
now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

static uint64_t
smc(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t a3)
{
	register uint64_t x0 __asm__("x0") = fid;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = a3;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3) : :
	    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

static const char *
smc_error(uint32_t e)
{
	static const char *const names[] = {
		"no error", "not aligned to 64 KB", "memory too big", "flag out of range", "wrong TZASC region number",
		"wrong boot loader size", "memory out of range", "not aligned to 16 bytes", "memory in secure DRAM",
		"ASP enable failed", "ASP disable failed", "CP not working", "CP already working", "CP already in dump mode",
		"not a valid magic", "CP should be disabled", "CP memory already enabled", "window already set",
		"failed to set the window", "invalid CP base", "corrupted CP memory information",
		"CP is checking the sign", "CP is not checking the sign", "CP is in an invalid state",
		"CP is in an invalid state (2)", "error while checking the CP's signature",
	};

	if (e == 0x100) {
		return "the signature check has not finished (0x100)";
	}
	return e < sizeof(names) / sizeof(names[0]) ? names[e] : "not one of the listed errors";
}

/* one of the two secure words: false if the secure world would not say */
static bool
secure_read(uint32_t which, uint32_t *value)
{
	uint32_t lo = (uint32_t)smc(SMC_CP, SMC_CP_READ, 0, which);
	uint32_t hi;

	if (lo & 0xffff) {
		return false;
	}
	hi = (uint32_t)smc(SMC_CP, SMC_CP_READ, 1, which);
	if (hi & 0xffff) {
		return false;
	}
	*value = (hi & 0xffff0000u) | (lo >> 16);
	return true;
}

/* bits set or cleared in one of the two secure words, as Samsung's PMU sequences do it: read, change, write, read */
static bool
secure_update(uint32_t which, uint32_t clear, uint32_t set, const char *why)
{
	uint32_t before, after = 0;
	uint32_t answer;

	if (!secure_read(which, &before)) {
		return false;
	}
	answer = (uint32_t)smc(SMC_CP, SMC_CP_WRITE, (before & ~clear) | set, which);
	(void)secure_read(which, &after);
	return answer == 0;
}

static bool
pmu_wait(uint32_t off, uint32_t mask, uint32_t want, uint32_t ms, const char *name)
{
	uint64_t until = now_ms() + ms;
	uint32_t v;

	do {
		v = rd(cp.pmu, off);
		if ((v & mask) == want) {
			return true;
		}
		delay(100);
	} while (now_ms() < until);
	return false;
}

#if !CP_S5000AP
/* the CP's own interrupt to the AP's interrupt controller, as Samsung's 9810 sequences wait for it: only looked at */
static bool
cp_irq_pending(void)
{
	return cp.gicd != 0 && (rd(cp.gicd, 0x238) & (1u << 28)) != 0;       /* GICD_ISPENDR14 (0x1238), bit 28 */
}
#endif

static void
mbox_raise(uint32_t n)
{
	wr(cp.mbox, MBOX_INTGR1, 1u << n);
}

static void
send_msg(uint16_t value)
{
	/* one word carries every message: the last one must have been taken (its interrupt no longer pending at the CP)
	 * before the next is written over it. Seen: a "data" message written 1 ms after INIT_END replaced it, and the CP
	 * never knew the link was up. 50 ms at most. */
	for (uint32_t i = 0; i < 200 && (rd(cp.mbox, MBOX_INTSR1) & (1u << INT_AP_MSG)) != 0; i++) {
		delay(250);
	}
	wr(cp.mbox, MBOX_ISSR(WORD_AP_MSG), value);
	mbox_raise(INT_AP_MSG);
}

static const uint32_t crc32_nibble[16] = {
	0x00000000, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
	0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c, 0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c,
};

/* the running CRC-32: start with 0xffffffffu, finish with ~c */
static uint32_t
crc32_feed(uint32_t c, const uint8_t *p, uint32_t n)
{
	while (n-- != 0) {
		c ^= *p++;
		c = crc32_nibble[c & 15] ^ (c >> 4);
		c = crc32_nibble[c & 15] ^ (c >> 4);
	}
	return c;
}

static uint32_t
crc32_of(const uint8_t *p, uint32_t n)
{
	return ~crc32_feed(0xffffffffu, p, n);
}

/* the CP's memory must be nobody's: not XNU's pages, not where the kernel itself was loaded */
extern boolean_t pmap_valid_page(ppnum_t pn);

static bool
memory_is_free(void)
{
	uint64_t here[2] = { kvtophys((vm_offset_t)&cp), kvtophys((vm_offset_t)&memory_is_free) };

	for (uint32_t i = 0; i < 2; i++) {
		if (here[i] >= CP_MEM_PA && here[i] < CP_MEM_PA + CP_MEM_BYTES) {
			return false;
		}
	}
	for (uint64_t pa = CP_MEM_PA; pa < CP_MEM_PA + CP_MEM_BYTES; pa += PAGE_SIZE) {
		if (pmap_valid_page((ppnum_t)(pa >> PAGE_SHIFT))) {
			return false;
		}
	}
	return true;
}

/* ---- stage 1: the look ---- */

static void
look_pmu(const char *when)
{
	uint32_t ns = 0, s = 0;
	bool have_ns = secure_read(SMC_CP_REG_NS, &ns), have_s = secure_read(SMC_CP_REG_S, &s);

#if CP_S5000AP
	/* Exynos 9820 (pmucal_cp_exynos9820.h): the normal PMU registers are 0x3000..0x3024; CP_CTRL_S/NS are read
	 * through the SMC only (never through the PMU window). */
	if (have_ns && have_s) {
	}
#else
	if (have_ns && have_s) {
	}
#endif
	/* AP2CP_CFG is NOT read here: it is in the CP's own power domain, and reading it before that domain was ever
	 * started, while the CP is held in reset, or while the running CP has put itself to sleep is a bus error (seen
	 * three times: an SError panic). It is touched once, at the start, as Samsung's driver does. */
}

static void
look_mbox(const char *when)
{
}

/* how much of a stretch of the CP's memory is not zero: a count, never the bytes */
static uint32_t
not_zero(uint32_t off, uint32_t bytes)
{
	const volatile uint32_t *p = (const volatile uint32_t *)(void *)((uint8_t *)cp.mem + off);
	uint32_t n = 0;

	for (uint32_t i = 0; i < bytes / 4; i++) {
		n += p[i] != 0;
	}
	return n * 4;
}

static void
look_mem(void)
{
	const volatile uint32_t *m = (const volatile uint32_t *)cp.mem;

#if CP_S5000AP
	/* The TOC's BOOT/MAIN/VSS/NV places are printed after read_toc(), which knows the S10 image's own map. */
#else
#endif
}

static const struct toc_entry *
toc_find(const char *name)
{
	for (uint32_t i = 0; i < cp.ntoc; i++) {
		if (strncmp(cp.toc[i].name, name, sizeof(cp.toc[i].name)) == 0) {
			return &cp.toc[i];
		}
	}
	return NULL;
}

static bool
read_toc(void)
{
	static uint8_t head[4096];
	uint64_t size = 0;
	int error = ENXIO;

	/* the storage may come up after this thread: two minutes for it */
	for (uint32_t waited = 0; waited < 240; waited++) {
		error = hakios_ufs_read_partition("RADIO", 0, NULL, 0, &size);
		if (error == 0) {
			break;
		}
		if (waited == 20) {
		}
		IOSleep(500);
	}
	if (error != 0 || size < sizeof(head)) {
		return false;
	}
	error = hakios_ufs_read_partition("RADIO", 0, head, sizeof(head), NULL);
	if (error != 0) {
		return false;
	}
	cp.ntoc = 0;
	for (uint32_t i = 0; i < 16; i++) {
		struct toc_entry *e = &cp.toc[cp.ntoc];

		memcpy(e, head + 32 * i, sizeof(*e));
		if (e->name[0] == 0) {
			break;
		}
		e->name[sizeof(e->name) - 1] = 0;
		cp.ntoc++;
	}
	cp.boot = toc_find("BOOT");
	cp.main = toc_find("MAIN");
	cp.vss = toc_find("VSS");
	cp.nv = toc_find("NV");
	if (cp.ntoc == 0 || strcmp(cp.toc[0].name, "TOC") != 0 || cp.boot == NULL || cp.main == NULL ||
	    cp.boot->address != 0x40000000u || cp.main->address <= cp.boot->address ||
	    (uint64_t)(cp.main->address - cp.boot->address) + cp.main->size > CP_IPC_OFFSET ||
	    (uint64_t)cp.boot->offset + cp.boot->size > size || (uint64_t)cp.main->offset + cp.main->size > size ||
	    cp.boot->size > cp.main->address - cp.boot->address) {
		return false;
	}
	/* the image's own memory table, 0xA0 into BOOT: "MEMn", the CP's size, the rest's size, a count, then
	 * (tag, offset, size) entries. Samsung's kernel gives the secure world the memory's address when it is there.
	 * Read from the RADIO partition at BOOT's offset (read through the partition reader, not assumed to be in the
	 * first 4 KB: the 9820 image's BOOT can sit further in). */
	{
		uint64_t at = (uint64_t)cp.boot->offset + 0xa0;
		uint8_t tab[16 + 12 * 10];
		uint32_t tag = 0, count = 0;

		bzero(tab, sizeof(tab));
		if (hakios_ufs_read_partition("RADIO", at, tab, sizeof(tab), NULL) == 0) {
			memcpy(&tag, tab, 4);
			memcpy(&count, tab + 12, 4);
		} else {
		}
		cp.mem_table = (tag & 0xffffff00u) == 0x4d454d00u && count >= 1 && count <= 10;     /* the 9820 map has up to 10 */
		if (cp.mem_table) {
			for (uint32_t i = 0; i < count; i++) {
				uint32_t t, a, s;

				memcpy(&t, tab + 16 + 12 * i, 4);
				memcpy(&a, tab + 20 + 12 * i, 4);
				memcpy(&s, tab + 24 + 12 * i, 4);
				if ((t & 0xffffff) == 0x495043 /* "IPC" */ && (a != CP_IPC_OFFSET || s != CP_IPC_BYTES)) {
					return false;
				}
			}
		} else {
		}
	}
	return true;
}

/* ---- stage 2: loaded and checked ---- */

static bool
cp_power_first(void)
{
#if CP_S5000AP
	/*
	 * Exynos 9820 (pmucal_cp_exynos9820.h, pmucal_cp.c): CP_STATUS bit 0 says the CP's power domain is
	 * initialised. S-Boot usually did that already on a cold boot; if not, Samsung's cp_init sequence is: SMC
	 * write CP_CTRL_S with bit 3, set CP_CONFIGURATION bit 0, wait for CP_STATUS bit 0 and then CP_IN bit 4.
	 * (link_device_shmem.c's shmem_security_request does the same when cal_cp_status() == 0.)
	 */
	if (rd(cp.pmu, PMU_CP_STATUS) & CP_STATUS_READY) {
		return true;
	}
	if (!secure_update(SMC_CP_REG_S, 0, S_START, "start")) {
		return false;
	}
	wr(cp.pmu, PMU_CP_CONFIGURATION, rd(cp.pmu, PMU_CP_CONFIGURATION) | 1u);
	if (!pmu_wait(PMU_CP_STATUS, CP_STATUS_READY, CP_STATUS_READY, 500, "CP_STATUS") ||
	    !pmu_wait(PMU_CP_IN, CP_IN_READY, CP_IN_READY, 500, "CP_IN")) {
		return false;
	}
	return true;
#else
	uint32_t seq = rd(cp.pmu, PMU_RESET_SEQ_STAT) & 7;

	if (seq != 0) {
		return true;
	}
	if (!secure_update(SMC_CP_REG_NS, 0, NS_PWRON, "power on") || !secure_update(SMC_CP_REG_S, 0, S_START, "start")) {
		return false;
	}
	delay(1024);
	if (!pmu_wait(PMU_RESET_SEQ_STAT, 7, 5, 500, "RESET_SEQUENCER_STATUS")) {
		return false;
	}
	for (uint32_t i = 0; i < 500 && !cp_irq_pending(); i++) {
		IOSleep(1);
	}
	return true;
#endif
}

#if CP_S5000AP
static int
radio_read_piece(const char *name, uint64_t chunk_off, uint32_t blocks, uint8_t *buf)
{
	uint32_t chunk_len = blocks << 12;
	uint32_t attempt;

	for (attempt = 0;; attempt++) {
		int error = hakios_ufs_read_partition("RADIO", chunk_off, buf, chunk_len, NULL);

		if (error == 0) {
			return 0;
		}
		if (attempt >= 3) {
			return error;
		}
		IOSleep(20);
	}
}

/*
 * S5000AP: read [src_off, src_off + size) of RADIO in 4 KB-aligned pieces of at most 32 blocks (128 KB), each one
 * SCSI request through the native UFS driver (its slot buffer is 256 KB, 64 blocks), and copy only the wanted bytes
 * into dst. Aligned 32-block pieces never ask for a lone block and never split. gl864-diag: every piece is read twice
 * into two scratch buffers and the two are compared (a difference is logged with its RADIO offset and CRCs); the CRC
 * of the bytes as read from RADIO, in the order they are copied, goes to *crc_out when not NULL, so the caller can
 * tell a wrong read from a wrong read-back of the CP's memory. Up to three retries per piece, each logged.
 * Returns 0, or the last error (after the failure was logged).
 */
static int
radio_read_aligned(const char *name, uint8_t *dst, uint32_t src_off, uint32_t size, uint32_t *crc_out)
{
	size_t scratch_bytes = 32u * 4096u;
	uint8_t *scratch = kalloc_data(scratch_bytes, Z_WAITOK);
	uint8_t *scratch2 = kalloc_data(scratch_bytes, Z_WAITOK);
	uint64_t src_end = (uint64_t)src_off + size;
	uint32_t first = src_off >> 12;
	uint32_t end = (uint32_t)((src_end + 0xfffu) >> 12);
	uint32_t b = first;
	uint32_t c = 0xffffffffu;
	uint32_t differs = 0, dstdiff = 0;

	if (scratch == NULL || scratch2 == NULL) {
		if (scratch != NULL) {
			kfree_data(scratch, scratch_bytes);
		}
		if (scratch2 != NULL) {
			kfree_data(scratch2, scratch_bytes);
		}
		return ENOMEM;
	}
	while (b < end) {
		uint32_t blocks = end - b < 32u ? end - b : 32u;
		uint64_t chunk_off = (uint64_t)b << 12;
		uint32_t chunk_len = blocks << 12;
		uint64_t chunk_end = chunk_off + chunk_len;
		uint64_t want_start = chunk_off > src_off ? chunk_off : src_off;
		uint64_t want_end = chunk_end < src_end ? chunk_end : src_end;
		uint32_t in_chunk = (uint32_t)(want_start - chunk_off);
		uint32_t want_len = (uint32_t)(want_end - want_start);
		uint32_t doff = (uint32_t)(want_start - src_off);
		int error;

		if ((error = radio_read_piece(name, chunk_off, blocks, scratch)) != 0 ||
		    (error = radio_read_piece(name, chunk_off, blocks, scratch2)) != 0) {
			kfree_data(scratch, scratch_bytes);
			kfree_data(scratch2, scratch_bytes);
			return error;
		}
		if (memcmp(scratch + in_chunk, scratch2 + in_chunk, want_len) != 0) {
			uint32_t k = 0, c1, c2;

			while (scratch[in_chunk + k] == scratch2[in_chunk + k]) {
				k++;
			}
			c1 = crc32_of(scratch + in_chunk, want_len);
			c2 = crc32_of(scratch2 + in_chunk, want_len);
			differs++;
		}
		if (crc_out != NULL) {
			c = crc32_feed(c, scratch + in_chunk, want_len);
		}
		memcpy(dst + doff, scratch + in_chunk, (size_t)want_len);
		__builtin_arm_dsb(0xf);
		if (memcmp(dst + doff, scratch + in_chunk, (size_t)want_len) != 0) {
			uint32_t k = 0;

			while (dst[doff + k] == scratch[in_chunk + k]) {
				k++;
			}
			if (dstdiff < 5) {
			}
			dstdiff++;
		}
		b += blocks;
	}
	if (crc_out != NULL) {
		*crc_out = ~c;
	}
	if (differs != 0 || dstdiff != 0) {
	}
	kfree_data(scratch, scratch_bytes);
	kfree_data(scratch2, scratch_bytes);
	return 0;
}
#endif

static bool
copy_entry(const struct toc_entry *e)
{
	uint32_t at = e->address - cp.boot->address;
	uint8_t *dst = (uint8_t *)cp.mem + at;
	uint64_t t0 = now_ms();
	uint32_t crc;
#if CP_S5000AP
	uint32_t read_crc = 0;

	if (radio_read_aligned(e->name, dst, e->offset, e->size, &read_crc) != 0) {
		return false;
	}
	__builtin_arm_dsb(0xf);         /* the stores to the CP's write-combined memory all done before they are read back */
#else
	for (uint32_t done = 0; done < e->size;) {
		uint32_t n = MIN(e->size - done, 1u << 20);
		int error = hakios_ufs_read_partition("RADIO", (uint64_t)e->offset + done, dst + done, n, NULL);

		if (error != 0) {
			return false;
		}
		done += n;
	}
#endif
	crc = crc32_of(dst, e->size);
#if CP_S5000AP
	{
		uint32_t crc_later;

		IOSleep(100);
		__builtin_arm_dsb(0xf);
		crc_later = crc32_of(dst, e->size);
		return crc_later == e->crc && crc == e->crc;
	}
#else
	return crc == e->crc;
#endif
}

/* cp_nv=2: EFS read through hakios_ufs_read_partition, which only reads (drivers/storage/ufs/hakios.ufs.c) */
static int
efs_read(__unused void *ctx, uint64_t off, void *dst, uint32_t len)
{
	return hakios_ufs_read_partition("EFS", off, dst, len, NULL);
}

struct efs_list {
	struct ext4ro *fs;
	int count;
};

static void
efs_nv_dirent(void *vctx, const char *name, uint8_t name_len, uint32_t ino)
{
	struct efs_list *l = vctx;
	uint8_t inode[256];
	char clean[65];
	uint32_t k, lim = name_len < sizeof(clean) - 1 ? name_len : (uint32_t)(sizeof(clean) - 1);
	uint16_t mode;
	uint64_t sz;

	if (l->count >= 48) {
		return;
	}
	for (k = 0; k < lim; k++) {
		clean[k] = (name[k] >= 0x20 && name[k] < 0x7f) ? name[k] : '?';
	}
	clean[lim] = 0;
	if (ext4ro_inode(l->fs, ino, inode) == 0) {
		mode = ext4ro_le16(inode) & 0xF000;
		sz = mode == 0x8000 ? ext4ro_size(inode) : 0;
	} else {
	}
	l->count++;
}

/* MD5, gl891 diagnostic only: compare the EFS NV image with the .md5 sidecar Android keeps */
static uint32_t
md5_rol(uint32_t x, uint32_t n)
{
	return (x << n) | (x >> (32 - n));
}

static void
md5_block(uint32_t st[4], const uint8_t *p)
{
	static const uint32_t k[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
		0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
		0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
		0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
		0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
		0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
		0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
		0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
	static const uint8_t s[64] = {
		7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
		5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
		4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
		6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
	uint32_t m[16], a = st[0], b = st[1], c = st[2], d = st[3];

	for (uint32_t i = 0; i < 16; i++) {
		m[i] = ext4ro_le32(p + 4 * i);
	}
	for (uint32_t i = 0; i < 64; i++) {
		uint32_t f, g, t;

		if (i < 16) {
			f = (b & c) | (~b & d);
			g = i;
		} else if (i < 32) {
			f = (d & b) | (~d & c);
			g = (5 * i + 1) & 15;
		} else if (i < 48) {
			f = b ^ c ^ d;
			g = (3 * i + 5) & 15;
		} else {
			f = c ^ (b | ~d);
			g = (7 * i) & 15;
		}
		t = d;
		d = c;
		c = b;
		b = b + md5_rol(a + f + k[i] + m[g], s[i]);
		a = t;
	}
	st[0] += a;
	st[1] += b;
	st[2] += c;
	st[3] += d;
}

static void
md5_hex(const uint8_t *data, uint32_t len, char out[33])
{
	uint32_t st[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
	uint8_t tail[64];
	uint64_t bits = (uint64_t)len * 8;
	uint32_t rem = len & 63;
	static const char hx[] = "0123456789abcdef";

	for (uint32_t off = 0; off + 64 <= len; off += 64) {
		md5_block(st, data + off);
	}
	bzero(tail, sizeof(tail));
	if (rem != 0) {
		memcpy(tail, data + (len - rem), rem);
	}
	tail[rem] = 0x80;
	if (rem >= 56) {
		md5_block(st, tail);
		bzero(tail, sizeof(tail));
	}
	for (int i = 0; i < 8; i++) {
		tail[56 + i] = (uint8_t)(bits >> (8 * i));
	}
	md5_block(st, tail);
	for (int i = 0; i < 4; i++) {
		for (int j = 0; j < 4; j++) {
			uint8_t b = (uint8_t)(st[i] >> (8 * j));
			out[(i * 4 + j) * 2] = hx[b >> 4];
			out[(i * 4 + j) * 2 + 1] = hx[b & 15];
		}
	}
	out[32] = 0;
}

static bool
md5_text_matches(const char *text, const char *sum)
{
	size_t n = strlen(text), m = strlen(sum);

	for (size_t i = 0; i + m <= n; i++) {
		size_t j;

		for (j = 0; j < m; j++) {
			char c = text[i + j];

			if (c >= 'A' && c <= 'Z') {
				c = (char)(c - 'A' + 'a');
			}
			if (c != sum[j]) {
				break;
			}
		}
		if (j == m) {
			return true;
		}
	}
	return false;
}

static void
efs_md5_sidecar(struct ext4ro *fs, const char *path, const char *sum)
{
	char p[80], txt[129];
	uint8_t buf[128];
	uint64_t got = 0;
	uint32_t k, j = 0;

	snprintf(p, sizeof(p), "%s.md5", path);
	if (ext4ro_read_file(fs, p, buf, sizeof(buf) - 1, &got) != 0 || got == 0) {
		return;
	}
	for (k = 0; k < got && j < sizeof(txt) - 1; k++) {
		if (buf[k] >= 0x20 && buf[k] < 0x7f) {
			txt[j++] = (char)buf[k];
		}
	}
	txt[j] = 0;
}

/*
 * cp_nv=2: /nv_data.bin of the EFS partition into cp.nv_ram (size bytes, the NV place's size), read-only. EFS is not
 * mounted and nothing is ever written to it: the reader has no write path, and the copy stays in kernel memory for the
 * run. Logged: sizes, CRC-32 prefix, MD5, non-zero bytes, sidecars; never the NV bytes.
 *
 * gl890's experiment (taking /.nv_data.bak when its CRC differed) made the CP die before PHONE STATE 1: that backup
 * is not a usable NV for this RADIO. gl891 therefore ALWAYS hands the CP /nv_data.bin (no automatic backup), and
 * only audits the EFS NV files/MD5 sidecars read-only to find out whether /nv_data.bin matches Android's checksum.
 */
static bool
nv_from_efs(uint32_t size)
{
	struct ext4ro fs = { .read = efs_read, .ctx = NULL };
	uint64_t part = 0, got = 0, t0 = now_ms();
	static const char *const nv_paths[] = { "/nv_data.bin", "/.nv_data.bak", "/.nv_data.bak2", "/nv_data.bin.bak",
	    "/nv_data.bin.bak2", "/nv_data.bin.old", NULL };
	int e;

	if ((e = hakios_ufs_read_partition("EFS", 0, NULL, 0, &part)) != 0) {
		return false;
	}
	if ((e = ext4ro_open(&fs)) != 0) {
		return false;
	}
	fs.blk = kalloc_data(fs.block_size, Z_WAITOK);
	fs.blk2 = kalloc_data(fs.block_size, Z_WAITOK);
	cp.nv_ram = kalloc_data(size, Z_WAITOK | Z_ZERO);
	if (fs.blk == NULL || fs.blk2 == NULL || cp.nv_ram == NULL) {
		e = ENOMEM;
	} else {
		e = ext4ro_read_file(&fs, "/nv_data.bin", cp.nv_ram, size, &got);
	}
	if (e == 0 && got == size) {
		char sum[33];
		uint32_t cur_crc = crc32_of(cp.nv_ram, size), nz = 0;
		uint8_t *cand;
		uint8_t state[16];
		uint64_t sgot = 0;

		for (uint32_t i = 0; i < size; i++) {
			if (cp.nv_ram[i] != 0) {
				nz++;
			}
		}
		md5_hex(cp.nv_ram, size, sum);
		efs_md5_sidecar(&fs, "/nv_data.bin", sum);

		/* diagnostic only: the backups' checksums (never loaded into the CP; gl890 showed /.nv_data.bak
		 * kills this CP at boot) */
		cand = kalloc_data(size, Z_WAITOK | Z_ZERO);
		for (int i = 1; cand != NULL && nv_paths[i] != NULL; i++) {
			uint64_t cgot = 0;
			int ce = ext4ro_read_file(&fs, nv_paths[i], cand, size, &cgot);

			if (ce == 0 && cgot == size) {
				uint32_t cc = crc32_of(cand, size), cnz = 0;
				char csum[33];

				for (uint32_t j = 0; j < size; j++) {
					if (cand[j] != 0) {
						cnz++;
					}
				}
				md5_hex(cand, size, csum);
				efs_md5_sidecar(&fs, nv_paths[i], csum);
			}
		}
		if (cand != NULL) {
			kfree_data(cand, size);
		}
		if (ext4ro_read_file(&fs, "/.nv_state", state, sizeof(state), &sgot) == 0 && sgot > 0) {
			char hex[33];
			uint32_t k = 0, lim = sgot < 12 ? (uint32_t)sgot : 12;

			for (uint32_t i = 0; i < lim; i++) {
				static const char hx[] = "0123456789abcdef";

				hex[k++] = hx[state[i] >> 4];
				hex[k++] = hx[state[i] & 15];
			}
			hex[k] = 0;
		}
		{
			struct efs_list l = { .fs = &fs, .count = 0 };

			(void)ext4ro_read_dir(&fs, EXT4RO_ROOT_INO, efs_nv_dirent, &l);
		}
	}
	if (fs.blk != NULL) {
		kfree_data(fs.blk, fs.block_size);
	}
	if (fs.blk2 != NULL) {
		kfree_data(fs.blk2, fs.block_size);
	}
	if (e != 0 || got != size) {
		if (cp.nv_ram != NULL) {
			bzero(cp.nv_ram, size);
			kfree_data(cp.nv_ram, size);
			cp.nv_ram = NULL;
		}
		return false;
	}
	cp.nv_ram_size = size;
	return true;
}

static bool
fill_nv(void)
{
	uint32_t at, size;
	uint8_t *dst;
	const uint8_t *file = NULL;
	uint64_t file_size = 0;

	if (cp.nv == NULL) {
		return true;
	}
	at = cp.nv->address - cp.boot->address;
	size = cp.nv->size;
	if (cp.nv->address < cp.main->address + cp.main->size || (uint64_t)at + size > CP_IPC_OFFSET || size > (4u << 20)) {
		return false;
	}
	dst = (uint8_t *)cp.mem + at;
	if (cp.nv_file == 2) {
		if (!nv_from_efs(size)) {
			return false;
		}
		memcpy(dst, cp.nv_ram, size);
		cp.nv_loaded = true;
	} else if (cp.nv_file) {
		file = hakios_image_file("fw", "nv_data.bin", &file_size, NULL);
		if (file == NULL || file_size != size) {
			return false;
		}
		memcpy(dst, file, size);
		cp.nv_loaded = true;
	} else {
		bzero(dst, size);
	}
	return true;
}

static bool
load_and_check(void)
{
	uint32_t answer;
	uint64_t mode;

#if CP_S5000AP
	/*
	 * gl867-diag: on the S10 the image is copied while the CP is still held in reset (CP_STATUS 0); only then is its
	 * power domain started (Samsung's 9820 cp_init) and the secure world asked (mode 2, mode 0). gl866-diag showed
	 * the CP's memory changing during and after the 9.4 s MAIN copy when cp_init was done before it: every piece
	 * matched right after its copy but the whole image's CRC differed and changed again 100 ms later, so the CP was
	 * already running while its image was written. (AP2CP_CFG is not touched here: reading it at this stage is a bus
	 * error, seen as an SError panic in gl865-diag; it is read and written only in start(), as on the S9.)
	 * On the S9 the order stays cp_init -> mode 2 -> copy -> mode 0.
	 */
	if (rd(cp.pmu, PMU_CP_STATUS) & CP_STATUS_READY) {
	}
#else
	if (!cp_power_first()) {
		return false;
	}
	smc(SMC_SSS_CLK, 0, 0, 0);
	answer = (uint32_t)smc(SMC_CP, 2, 0, 0);
	smc(SMC_SSS_CLK, 1, 0, 0);
	/* (Samsung's daemon goes on whatever this answers: "CP not working" is what a CP that never ran gives) */
#endif

	if (!copy_entry(cp.boot) || !copy_entry(cp.main)) {
		return false;
	}
#if CP_S5000AP
	/* The S10's table of contents is its first entry (TOC, for the CP at 0x40008000, 1040 bytes, CRC 0): copy it
	 * to the CP's memory in the gap between BOOT and MAIN (0x8000) too, so nothing there is left as found. */
	if (cp.ntoc >= 1 && strcmp(cp.toc[0].name, "TOC") == 0 && cp.toc[0].address >= cp.boot->address &&
	    (uint64_t)(cp.toc[0].address - cp.boot->address) + cp.toc[0].size <= CP_IPC_OFFSET) {
		uint32_t at = cp.toc[0].address - cp.boot->address;

		if (radio_read_aligned("TOC", (uint8_t *)cp.mem + at, cp.toc[0].offset, cp.toc[0].size, NULL) != 0) {
			return false;
		}
	}
#endif
	if (cp.vss != NULL && cp.vss_on) {
		if (cp.vss->address - cp.boot->address + (uint64_t)cp.vss->size > CP_IPC_OFFSET ||
		    cp.vss->address < cp.main->address + cp.main->size) {
		} else if (!copy_entry(cp.vss)) {
			return false;
		}
	}
	if (!fill_nv()) {
		return false;
	}

#if CP_S5000AP
	/* the image is in place: start the CP's power domain (Samsung's 9820 cp_init), then the secure world's mode 2
	 * and mode 0 (the image check). */
	if (!cp_power_first()) {
		return false;
	}
	smc(SMC_SSS_CLK, 0, 0, 0);
	answer = (uint32_t)smc(SMC_CP, 2, 0, 0);
	smc(SMC_SSS_CLK, 1, 0, 0);
#endif

	mode = cp.mem_table ? CP_MEM_PA : 0;
	smc(SMC_SSS_CLK, 0, 0, 0);
	answer = (uint32_t)smc(SMC_CP, mode, cp.boot->size, cp.main->size);
#if CP_S5000AP
	{
		/* Samsung 9820 link_device_shmem.c: answer 0x100 = CP_CHECK_SIGN_NOT_FINISH; continue with mode 8
		 * (MODE_CP_CHECK_CONTINUE) up to 0x1000 times until it answers something else. */
		uint32_t tries = 0;

		while (answer == 0x100 && tries < 0x1000) {
			tries++;
			answer = (uint32_t)smc(SMC_CP, 0x8, 0, 0);
		}
		if (tries != 0) {
		}
	}
#endif
	smc(SMC_SSS_CLK, 1, 0, 0);
	if (answer != 0) {
		return false;
	}
	return true;
}

/* ---- the CP back in reset (Samsung's "reset_assert") ---- */

static void
cp_stop(const char *why)
{
	if (!cp.started) {
		return;
	}
	mbox_raise(INT_AP_WAKEUP);
	IOSleep(5);
#if CP_S5000AP
	/* s5000ap_off / modem_shutdown: wake the CP, enable dump_pc_no_pg (CP_OUT bit 16), then reset assert
	 * (CP_CONFIGURATION bit 0 = 0 and wait for CP_STATUS bit 0 = 0). */
	wr(cp.pmu, PMU_CP_OUT, rd(cp.pmu, PMU_CP_OUT) | CP_OUT_DUMP_PC_NO_PG);
	wr(cp.pmu, PMU_CP_CONFIGURATION, rd(cp.pmu, PMU_CP_CONFIGURATION) & ~1u);
	delay(1024);
	if (pmu_wait(PMU_CP_STATUS, CP_STATUS_READY, 0, 200, "CP_STATUS")) {
	}
#else
	(void)secure_update(SMC_CP_REG_NS, 0, NS_DUMP_PC_NO_PG, "keep its program counter readable");
	wr(cp.pmu, 0x1320, rd(cp.pmu, 0x1320) & ~3u);
	wr(cp.pmu, 0x1324, rd(cp.pmu, 0x1324) & ~1u);
	wr(cp.pmu, 0x1328, rd(cp.pmu, 0x1328) & ~3u);
	wr(cp.pmu, 0x132c, rd(cp.pmu, 0x132c) & ~1u);
	wr(cp.pmu, 0x1330, rd(cp.pmu, 0x1330) | 1u);
	wr(cp.pmu, 0x1334, rd(cp.pmu, 0x1334) & ~1u);
	wr(cp.pmu, 0x1338, rd(cp.pmu, 0x1338) & ~1u);
	(void)secure_update(SMC_CP_REG_NS, 0, NS_RESET_SET, "reset");
	wr(cp.pmu, PMU_CENTRAL_SEQ_CP_CFG, rd(cp.pmu, PMU_CENTRAL_SEQ_CP_CFG) & ~(1u << 16));
	delay(1024);
	if (pmu_wait(PMU_CENTRAL_SEQ_CP_STAT, 0xffu << 16, 0x80u << 16, 200, "CENTRAL_SEQ_CP_STATUS")) {
	}
#endif
	/* the mailbox's interrupts to the AP masked and cleared, nothing pending for whoever boots next */
	wr(cp.mbox, MBOX_INTMR0, 0xffff0000u);
	wr(cp.mbox, MBOX_INTCR0, 0xffff0000u);
	cp.started = cp.up = cp.link = cp.link_acked = false;
	look_pmu("after the stop");
	look_mbox("after the stop");
}

/* ---- stage 3: started ---- */

/* a boot loader frame on the old raw queue */
static bool
boot_send(uint32_t word)
{
	uint8_t frame[8] = { 0xfc, CH_BOOT, 8, 0, (uint8_t)word, (uint8_t)(word >> 8), (uint8_t)(word >> 16), (uint8_t)(word >> 24) };
	uint32_t head = ipc_rd32(IPC_RAW_TX_HEAD), tail = ipc_rd32(IPC_RAW_TX_TAIL);

	if (head >= IPC_RAW_TX_BYTES || tail >= IPC_RAW_TX_BYTES) {
		return false;
	}
	for (uint32_t i = 0; i < sizeof(frame); i++) {
		cp.ipc[IPC_RAW_TX_BUF + (head + i) % IPC_RAW_TX_BYTES] = frame[i];
	}
	__builtin_arm_dsb(0xf);
	ipc_wr32(IPC_RAW_TX_HEAD, (head + sizeof(frame)) % IPC_RAW_TX_BYTES);
	return true;
}

static bool
boot_receive(uint32_t *word, uint32_t ms)
{
	uint64_t until = now_ms() + ms;

	do {
		uint32_t head = ipc_rd32(IPC_RAW_RX_HEAD), tail = ipc_rd32(IPC_RAW_RX_TAIL);
		uint32_t have;

		if (head < IPC_RAW_RX_BYTES && tail < IPC_RAW_RX_BYTES &&
		    (have = (head + IPC_RAW_RX_BYTES - tail) % IPC_RAW_RX_BYTES) >= 8) {
			uint8_t frame[8];

			for (uint32_t i = 0; i < 8; i++) {
				frame[i] = cp.ipc[IPC_RAW_RX_BUF + (tail + i) % IPC_RAW_RX_BYTES];
			}
			/* everything that was there is taken: the boot loader says one thing at a time */
			ipc_wr32(IPC_RAW_RX_TAIL, head);
			memcpy(word, frame + 4, 4);
			if ((frame[0] & 0xf8) != 0xf8 || frame[1] != CH_BOOT) {
				return false;
			}
			return true;
		}
		IOSleep(1);
	} while (now_ms() < until);
	return false;
}

static bool
boot_ask(uint32_t question, uint32_t expected)
{
	uint32_t answer = 0;
	uint64_t t0 = now_ms();

	if (!boot_send(question)) {
		return false;
	}
	if (!boot_receive(&answer, 5000)) {
		return false;
	}
	return answer == expected;
}

/* the table of rings the running CP reads when it is told PIF_INIT_DONE */
static void zc_offer(void);
#if CP_S5000AP
static void pktproc_init(void);
#endif

static void
write_rings(void)
{
	uint32_t desc = SBD_DESC + SBD_GLOBAL_BYTES;    /* the next free byte of the table's 62 KB */
	uint32_t buffers = SBD_BUFFERS;
	uint32_t counters;

#if CP_S5000AP
	pktproc_init();                 /* (Samsung's setup_pktproc order: before the ring table and PIF_INIT_DONE) */
#endif
	bzero(cp.ipc + SBD_DESC, SBD_BUFFERS - SBD_DESC);
	counters = desc;
	desc += 2 * 2 * 2 * NRINGS;                      /* u16 ul_rp[], ul_wp[], dl_rp[], dl_wp[] */
	ipc_wr32(SBD_DESC + 0, 1);                      /* version */
	ipc_wr32(SBD_DESC + 4, NRINGS);
	ipc_wr32(SBD_DESC + 8, counters);
	for (uint32_t i = 0; i < NRINGS; i++) {
		const struct ring_cfg *c = &ring_cfgs[i];

		for (uint32_t dir = 0; dir < 2; dir++) {
			struct ring *r = dir == 0 ? &cp.ul[i] : &cp.dl[i];
			uint32_t d = SBD_DESC + SBD_RB_DESC + (i * 2 + dir) * 20;

			r->len = dir == 0 ? c->ul_len : c->dl_len;
			r->size = dir == 0 ? c->ul_size : c->dl_size;
			r->buffers = buffers;
			buffers += (uint32_t)r->len * r->size;
			r->rp = counters + 2 * (NRINGS * (dir * 2 + 0) + i);
			r->wp = counters + 2 * (NRINGS * (dir * 2 + 1) + i);
			r->addr_v = desc;
			desc += 4u * r->len;
			r->size_v = desc;
			desc += 4u * r->len;
			for (uint32_t k = 0; k < r->len; k++) {
				ipc_wr32(r->addr_v + 4 * k, r->buffers + k * r->size);
			}
			/* the ring's descriptor: channel, 0, direction, signalling by interrupt, the message to send for it,
			 * length, number, buffer size, payload offset */
			ipc_wr16(d + 0, c->ch);
			ipc_wr16(d + 2, 0);
			ipc_wr16(d + 4, (uint16_t)dir);
			ipc_wr16(d + 6, 1);
			ipc_wr32(d + 8, MSG_VALID | MSG_DATA);
			ipc_wr16(d + 12, r->len);
			ipc_wr16(d + 14, (uint16_t)i);
			ipc_wr16(d + 16, r->size);
			ipc_wr16(d + 18, 0);
			/* the channel's entry: where its two descriptors and their offset arrays are */
			ipc_wr32(SBD_DESC + SBD_RB_CH + i * 16 + dir * 8 + 0, d);
			ipc_wr32(SBD_DESC + SBD_RB_CH + i * 16 + dir * 8 + 4, r->addr_v);
		}
	}
	__builtin_arm_dsb(0xf);
	cp.zc_alloc = cp.zc_pre = 0;
	zc_offer();                     /* (stage 7 only) */
}

/* ---- stage 4: the link ---- */

static bool fmt_send(uint8_t group, uint8_t index, uint8_t type, const uint8_t *data, uint16_t n);

static bool
ring_send(uint32_t i, const uint8_t *frame, uint32_t n, bool tell, uint32_t tag)
{
	struct ring *r = &cp.ul[i];
	uint16_t wp = ipc_rd16(r->wp), rp = ipc_rd16(r->rp);

	if (n > r->size || wp >= r->len || rp >= r->len || (uint16_t)((wp + 1) % r->len) == rp) {
		return false;
	}
	memcpy(cp.ipc + r->buffers + (uint32_t)wp * r->size, frame, n);
	ipc_wr32(r->size_v + 4u * wp, n | tag);         /* (a data ring: the packet's channel in the upper half) */
	__builtin_arm_dsb(0xf);
	ipc_wr16(r->wp, (uint16_t)((wp + 1) % r->len));
	__builtin_arm_dsb(0xf);
	if (tell) {
		send_msg(MSG_VALID | MSG_DATA);
	}
	return true;
}

/* one control message to the CP: the group, the number in it, the type (2: "get") */
static bool
fmt_send(uint8_t group, uint8_t index, uint8_t type, const uint8_t *data, uint16_t n)
{
	uint8_t frame[1024];
	uint16_t len = (uint16_t)(7 + n);

	if (!cp.link || n > sizeof(frame) - 11) {       /* (cp.link is set before INIT_END is sent) */
		return false;
	}
	frame[0] = 0xf8;
	frame[1] = CH_FMT;
	frame[2] = (uint8_t)(4 + len);
	frame[3] = (uint8_t)((4u + len) >> 8);
	frame[4] = (uint8_t)len;
	frame[5] = (uint8_t)(len >> 8);
	frame[6] = ++cp.mseq;
	frame[7] = 0;
	frame[8] = group;
	frame[9] = index;
	frame[10] = type;
	if (n != 0) {
		memcpy(frame + 11, data, n);
	}
	/* while the CP has not taken INIT_END the frame only waits in the ring: the "data" message would replace
	 * INIT_END in the one message word (the watch loop tells the CP once it has) */
	return ring_send(1, frame, 4u + len, cp.link_acked, 0);
}

/* the phone state asked for: 1 low power (bytes 01 00), 2 normal (02 02): Samsung IPC's power group 0x01, number
 * 0x07, "execute": what Android's RIL sends when airplane mode is switched on and off */
static void
ask_phone_state(int state)
{
	static const uint8_t low[2] = { 0x01, 0x00 }, normal[2] = { 0x02, 0x02 };

	(void)fmt_send(0x01, 0x07, 0x01, state == 2 ? normal : low, 2);
}

/* the band selection asked for (network group 0x08, number 7, "get", no data): what bands the modem is set to use.
 * It sets nothing and carries no identity; its answer is logged as its length and first bytes. */
static void
ask_bands(void)
{
	(void)fmt_send(0x08, 0x07, 0x02, NULL, 0);
}

/* the modem's software version asked for: Samsung IPC's "MISC" group (0x0A), number 1, "get", one byte 0xFF.
 * It sets nothing. (Number 3 of the same group is the serial number: never asked.) */
static void
ask_version(void)
{
	static const uint8_t all = 0xff;

	(void)fmt_send(0x0a, 0x01, 0x02, &all, 1);
}

static void
print_text(const char *what, const uint8_t *p, uint32_t n)
{
	char text[65];
	uint32_t k = 0;

	for (uint32_t i = 0; i < n && k < sizeof(text) - 1 && p[i] != 0; i++) {
		text[k++] = (p[i] >= 0x20 && p[i] < 0x7f) ? (char)p[i] : '.';
	}
	text[k] = 0;
}

#if CP_S5000AP
#define OES_CERT_CAP        (32u * 1024u)
#define OES_CERT_CHUNK      700u

static void
oes_respond(void)
{
	uint8_t payload[4 + OES_CERT_CHUNK];
	struct ext4ro fs = { .read = efs_read, .ctx = NULL };
	uint8_t *buf = NULL;
	uint64_t got = 0;
	int e = 0;
	bool read_ok = false;
	uint32_t sent = 0;
	uint8_t idx = 0;

	if (cp.oes_requests >= 3) {
		return;
	}
	cp.oes_requests++;
	(void)fmt_send(0x26, 0x01, 0x04, NULL, 0);       /* OES confirm */

	buf = kalloc_data(OES_CERT_CAP, Z_WAITOK | Z_ZERO);
	if (buf == NULL) {
		e = ENOMEM;
	} else if ((e = ext4ro_open(&fs)) == 0) {
		fs.blk = kalloc_data(fs.block_size, Z_WAITOK);
		fs.blk2 = kalloc_data(fs.block_size, Z_WAITOK);
		if (fs.blk == NULL || fs.blk2 == NULL) {
			e = ENOMEM;
		} else {
			e = ext4ro_read_file(&fs, "/DAK/sakeccert0.der", buf, OES_CERT_CAP, &got);
			if (e != 0) {
				e = ext4ro_read_file(&fs, "/dak/sakeccert0.der", buf, OES_CERT_CAP, &got);
			}
			if (e == 0 && got > 0) {
				read_ok = true;
			}
		}
		if (fs.blk != NULL) {
			kfree_data(fs.blk, fs.block_size);
		}
		if (fs.blk2 != NULL) {
			kfree_data(fs.blk2, fs.block_size);
		}
	}

	if (read_ok) {
		while (sent < (uint32_t)got) {
			uint32_t part = (uint32_t)got - sent;
			uint16_t wire;

			if (part > OES_CERT_CHUNK) {
				part = OES_CERT_CHUNK;
			}
			wire = (uint16_t)(part + 2);
			memset(payload, 0, sizeof(payload));
			payload[0] = (uint8_t)wire;
			payload[1] = (uint8_t)(wire >> 8);
			payload[2] = 0;                 /* result: certificate data follows */
			payload[3] = idx;
			memcpy(payload + 4, buf + sent, part);
			if (!fmt_send(0x26, 0x01, 0x05, payload, (uint16_t)(4 + OES_CERT_CHUNK))) {
				break;
			}
			sent += part;
			idx++;
		}
	} else {
		memset(payload, 0, sizeof(payload));
		payload[0] = 2;                         /* wire length: result and index only */
		payload[1] = 0;
		payload[2] = 1;                         /* result: certificate unavailable */
		payload[3] = 0;
		(void)fmt_send(0x26, 0x01, 0x05, payload, (uint16_t)(4 + OES_CERT_CHUNK));
	}
	if (buf != NULL) {
		kfree_data(buf, OES_CERT_CAP);
	}
}
#endif

static void
fmt_received(const uint8_t *m, uint32_t n)
{
	uint16_t len;
	uint8_t group, index, type;

	if (n < 7) {
		return;
	}
	memcpy(&len, m, 2);
	group = m[4];
	index = m[5];
	type = m[6];
	cp.fmt_messages++;
#if CP_S5000AP
	if (group == 0x26 && index == 0x01 && type == 0x01 && n >= 7 + 4) {
		oes_respond();
	}
#endif
	if (group == 0x0a && index == 0x01 && type == 2 && n >= 7 + 64) {
		/* the version answer: text fields of 32 bytes: software, hardware, calibration date (no identity in them) */
		print_text("software version", m + 7 + 1, 32);
		if (n >= 7 + 1 + 64) {
			print_text("hardware version", m + 7 + 33, 32);
		}
		if (n >= 7 + 1 + 96) {
			print_text("calibration date", m + 7 + 65, 32);
		}
		cp.version_answered = true;
	} else if (group == 0x04 && index == 0x0a && type == 2) {
		/* GetSmsc reply: [len][TOA][BCD digits], len = bytes following the length byte. */
		const uint8_t *p = m + 7;
		uint32_t plen = n - 7;

		if (plen >= 1 && p[0] <= 11 && plen >= 1u + p[0]) {
			uint32_t sl = 1u + p[0];
			bool ok = sl >= 2 && (p[1] & 0x80) != 0 && (p[1] & 0x70) != 0x50;

			for (uint32_t k = 2; ok && k < sl; k++) {
				uint8_t lo = p[k] & 15, hi = p[k] >> 4;

				if (lo > 9 || (hi > 9 && !(k == sl - 1 && hi == 15))) {
					ok = false;
				}
			}
			if (ok) {
				memcpy(cp.smsc, p, sl);
				cp.smsc_len = (uint8_t)sl;
			}
		}
	} else if (group == 0x05 && index == 0x09 && type == 2) {
		/* SEC 5/9 IpcRxSecImsAuth: [0]=2, [1]=result; result 0 carries four length-prefixed
		 * parts (RES 4..16, CK 16, IK 16, 8) and result 4/5 carries a 14-byte AUTS sync token.
		 * Secret material stays in kernel memory and is never logged. */
		const uint8_t *p = m + 7;
		uint32_t plen = n - 7;
		uint8_t result = (plen >= 2 && p[0] == 2) ? p[1] : 0xff;

		if (result == 0) {
			const uint8_t *part[4] = { NULL, NULL, NULL, NULL };
			uint32_t off = 2;
			bool shape = plen >= 2 + 4;

			for (unsigned i = 0; shape && i < 4; i++) {
				uint32_t l;

				if (off >= plen) {
					shape = false;
					break;
				}
				l = p[off++];
				if (l > plen - off) {
					shape = false;
					break;
				}
				part[i] = p + off;
				off += l;
				if (i == 0) {
					if (l < 4 || l > 16) {
						shape = false;
					} else {
						cp.ims_res_len = (uint8_t)l;
						memcpy(cp.ims_res, part[i], l);
					}
				} else if (i == 1) {
					if (l != 16) {
						shape = false;
					} else {
						memcpy(cp.ims_ck, part[i], 16);
					}
				} else if (i == 2) {
					if (l != 16) {
						shape = false;
					} else {
						memcpy(cp.ims_ik, part[i], 16);
					}
				} else if (l != 8) {
					shape = false;
				}
			}
			if (shape && off == plen) {
				cp.ims_aka_ok = true;
			} else {
				cp.ims_aka_fail = true;
			}
		} else {
			cp.ims_aka_fail = true;
		}
	} else if (group == 0x0a && index == 0x02 && type == 2) {
		/* the answer to GetImsi: a length byte then the IMSI's ASCII digits; kept for the IMS bring-up, never logged */
		const uint8_t *p = m + 7;
		uint32_t plen = n - 7;
		bool ok = plen >= 1 && p[0] >= 6 && p[0] <= 15 && plen == (uint32_t)p[0] + 1;
		uint8_t il = ok ? p[0] : 0;

		for (uint32_t k = 0; ok && k < il; k++) {
			if (p[1 + k] < '0' || p[1 + k] > '9') {
				ok = false;
			}
		}
		if (ok) {
			memcpy(cp.imsi, p + 1, il);
			cp.imsi[il] = 0;
			cp.imsi_len = il;
			cp.imsi_ready = true;
		}
	} else if (group == 0x08 && index == 0x07 && type == 2) {
	} else if (group == 0x80 && n >= 7 + 5) {
		/* the general response: which request it answers and a 16-bit result */
		if (m[7] == 0x0d && cp.data_step != 0 && cp.data_result < 0 && m[3] == cp.data_seq) {
			cp.data_result = m[10] | m[11] << 8;
		}
#if CP_S5000AP
		if (m[7] == 0x0d && cp.ims_step >= 1 && cp.ims_step <= 3 && cp.ims_result < 0 &&
		    m[3] == cp.ims_seq) {
			cp.ims_result = m[10] | m[11] << 8;
		}
#endif
	} else if (group == 0x0d && index == 0x10 && n >= 7 + 2) {
		/* the data call's status: context, state, then a cause: state words, no identity */
		cp.data_notes++;
#if CP_S5000AP
		if (m[7] == IMS_CID) {
			uint8_t st = m[8];

			cp.ims_attached = st == 1 || st == 10 || st == 11;
		}
#endif
	} else if (group == 0x0d && index == 0x09 && n >= 7 + 4) {
		/* the context's address configuration (GPRS_IP_CONFIGURATION): its context, flags and addresses; the
		 * addresses are not logged */
#if CP_S5000AP
		/*
		 * The S5000AP layout (Nuxel fmt_rx_ip, recovered from IpcRxIpConfiguration): [cid][flags u16 LE]
		 * then for bit 0 IPv4 + DNS4 (p+3..14), optional gateway4 (bit 3, p+15..18), optional mask
		 * (bit 4, p+19..22); for bit 6 IPv6 + DNS6 (p+35..130); for bit 13 a u32 MTU (p+152..155).
		 */
		const uint8_t *p = m + 7;
		uint32_t plen = n - 7;
		uint8_t cid = p[0];
		uint16_t flags = (uint16_t)(p[1] | ((uint16_t)p[2] << 8));
		bool v4 = false, v6 = false, has6 = false;
		uint8_t ip4[4] = { 0 }, dns4a[4] = { 0 }, dns4b[4] = { 0 }, prefix4 = 32;
		uint8_t ip6[16] = { 0 }, dns6a[16] = { 0 }, dns6b[16] = { 0 };
		uint16_t mtu = 0;

		cp.data_configs++;
		if ((flags & 1u) && plen >= 15) {
			memcpy(ip4, p + 3, 4);
			memcpy(dns4a, p + 7, 4);
			memcpy(dns4b, p + 11, 4);
			v4 = ip4[0] != 0 && ip4[0] != 127 && ip4[0] < 224;
			if ((flags & (1u << 4)) && plen >= 23) {
				uint8_t bits = 0;
				bool zero = false, bad = false;

				for (unsigned b = 0; b < 32; b++) {
					bool bit = (p[19 + b / 8] & (0x80u >> (b % 8))) != 0;

					if (bit && zero) {
						bad = true;
					}
					if (bit) {
						bits++;
					} else {
						zero = true;
					}
				}
				if (!bad) {
					prefix4 = bits;
				}
			}
		}
		if ((flags & (1u << 6)) && plen >= 131) {
			memcpy(ip6, p + 35, 16);
			memcpy(dns6a, p + 99, 16);
			memcpy(dns6b, p + 115, 16);
			has6 = true;
			v6 = ip6[0] != 0 && ip6[0] != 0xff;
		}
		if ((flags & (1u << 13)) && plen >= 156) {
			mtu = (uint16_t)(p[152] | ((uint16_t)p[153] << 8) | ((uint16_t)p[154] << 16) | ((uint16_t)p[155] << 24));
		}
		if (cid == DATA_CID && cp.data_step != 0) {
			cp.have4 = v4;
			cp.have6 = v6;
			cp.prefix4 = prefix4;
			cp.ip_mtu = mtu;
			if (has6) {
				memcpy(cp.ip6, ip6, 16);
				memcpy(cp.dns6[0], dns6a, 16);
				memcpy(cp.dns6[1], dns6b, 16);
			}
			if (v4) {
				memcpy(cp.ip4, ip4, 4);
				memcpy(cp.dns4, dns4a, 4);
				memcpy(cp.dns4b, dns4b, 4);
				if (!cp.ping_given) {
					memcpy(cp.ping4, dns4a, 4);
				}
			}
			cp.gen++;
		}
		if (cid == IMS_CID && cp.ims_step != 0) {
			uint8_t n4 = 0, n6 = 0;

			for (unsigned i = 0; i < 3; i++) {
				size_t o4 = 23u + 4u * i, o6 = 51u + 16u * i;

				if (plen >= o4 + 4 && (p[o4] | p[o4 + 1] | p[o4 + 2] | p[o4 + 3]) != 0 && p[o4] < 224) {
					memcpy(cp.ims_pcscf4[n4], p + o4, 4);
					n4++;
				}
				if (plen >= o6 + 16 && p[o6] != 0 && p[o6] != 0xff) {
					bool nz = false;

					for (unsigned k = 0; k < 16; k++) {
						if (p[o6 + k] != 0) {
							nz = true;
							break;
						}
					}
					if (nz) {
						memcpy(cp.ims_pcscf6[n6], p + o6, 16);
						n6++;
					}
				}
			}
			cp.ims_pcscf4_count = n4;
			cp.ims_pcscf6_count = n6;
			cp.ims_have4 = v4;
			cp.ims_have6 = v6;
			cp.ims_mtu = mtu;
			if (v4) {
				memcpy(cp.ims_ip4, ip4, 4);
			}
			if (v6) {
				memcpy(cp.ims_ip6, ip6, 16);
			}
		}
#else
		cp.data_configs++;
		uint32_t set = 0;

		for (uint32_t k = 0; k < 5 && n >= 7 + 3 + 4 * (k + 1); k++) {
			set |= (m[10 + 4 * k] | m[11 + 4 * k] | m[12 + 4 * k] | m[13 + 4 * k]) != 0 ? 1u << k : 0;
		}
		if (m[7] == DATA_CID && cp.data_step != 0 && n >= 7 + 3 + 8) {
			/* the address and the first DNS server, for stage 7: used only if both look like host addresses */
			memcpy(cp.ip4, m + 10, 4);
			memcpy(cp.dns4, m + 14, 4);
			if (n >= 7 + 3 + 12) {
				memcpy(cp.dns4b, m + 18, 4);
			}
			cp.gen++;
			cp.have4 = cp.ip4[0] != 0 && cp.ip4[0] != 127 && cp.ip4[0] < 224 && cp.dns4[0] != 0 &&
			    cp.dns4[0] != 127 && cp.dns4[0] < 224;
			if (!cp.ping_given) {
				memcpy(cp.ping4, cp.dns4, 4);
			}
		}
#endif
	} else if (group == 0x0d && index == 0x04 && type == 2 && n >= 7 + 1) {
#if CP_S5000AP
		const uint8_t *p = m + 7;
		uint32_t plen = n - 7;

		if (plen >= 1 && plen == 1u + 2u * p[0]) {
			for (uint32_t i = 0; i < p[0]; i++) {
				if (p[1 + 2 * i] == IMS_CID) {
					uint8_t st = p[2 + 2 * i];

					cp.ims_attached = st == 1 || st == 10 || st == 11;
					break;
				}
			}
		}
#endif
	} else if (group == 0x0d) {
		cp.data_notes++;
	} else if (group == 0x01 && index == 0x07 && n >= 7 + 1) {
		/* the phone state: 1 low power (the radio off), 2 normal */
		cp.phone_state = m[7];
		if (m[7] != 1 && (!cp.normal_asked || cp.back_asked)) {
			cp.stop = true;
		}
	} else if (group == 0x01 && n <= 7 + 8) {
		/* power group: short state words, no identity */
	} else if (group == 0x05 && (index == 0x01 || index == 0x07) && n <= 7 + 2) {
		/* the SIM's status (number 1: 0x00 initialising, 0x80 no card, 0x82 ready, 0x83 phone book ready, 1-8 a lock)
		 * and the card's type (number 7): no identity in either */
		if (index == 1 && n > 7) {
			cp.sim_status = m[7];
			cp.sim_ms = now_ms();
		}
	} else if (group == 0x05 && index == 0x05 && type == 2 && cp.sim_asked && n >= 7 + 3) {
		/* the answer to our one SIM file read (EF_AD): the card's two status words, the length, and of the data only
		 * how many digits the network code has (its fourth byte's low half) */
		uint32_t got = m[9];

	} else if (group == 0x08 && index == 0x05 && n >= 7 + 3) {
		/* the registration state: technology, domain, state (1 none, 2 home, 3 searching, 4 emergency only, 5 unknown,
		 * 6 roaming). The cell's numbers after them are not logged. */
#if CP_S5000AP
		{
			/* the S5000AP NET_REGIST state byte is its own wire enum (vendor IpcRxNetRegState:
			 * 1 NOT_REGISTERED, 2 REGISTERED_HOME, 3 SEARCHING, 4 DENIED, 5 UNKNOWN, 6 REGISTERED_ROAMING) */
			static const char *const reg_names[] = { "UNKNOWN", "NOT_REGISTERED", "REGISTERED_HOME", "SEARCHING",
			    "DENIED", "UNKNOWN", "REGISTERED_ROAMING", "UNKNOWN", "NOT_REGISTERED", "DENIED", "UNKNOWN" };

		}
#else
#endif
		if (m[9] != (uint8_t)cp.reg_state) {
			cp.reg_changes++;
		}
		if ((m[9] == 2 || m[9] == 6) != (cp.reg_state == 2 || cp.reg_state == 6)) {
			cp.lost_ms = (m[9] == 2 || m[9] == 6) ? 0 : now_ms();
		}
		cp.reg_state = m[9];
		cp.tech = m[7];
		cp.gen++;
		if ((m[9] == 2 || m[9] == 6) && cp.registered_ms == 0 && cp.normal_asked) {
			cp.registered_ms = now_ms();
		}
		if (m[9] != 1 && !cp.normal_asked) {
			cp.stop = true;
		}
	} else if (group == 0x08 && index == 0x03 && n >= 7 + 4) {
		/* the serving network: its operator code is the run of 5 or 6 digits in it (the country's and the network's
		 * numbers, the same for every subscriber of that network); nothing else of the message is logged */
		char code[8];
		uint32_t k = 0;

		for (uint32_t i = 7; i < n && k == 0; i++) {
			uint32_t d = 0;

			while (i + d < n && d < 6 && m[i + d] >= '0' && m[i + d] <= '9') {
				d++;
			}
			if (d >= 5) {
				memcpy(code, m + i, d);
				k = d;
			}
		}
		code[k] = 0;
		if (k != 0) {
			strlcpy(cp.oper, code, sizeof(cp.oper));
			cp.gen++;
		}
	} else if (group == 0x07 && index == 0x06 && n >= 7 + 4) {
#if CP_S5000AP
		/*
		 * The S5000AP DISP_RSSI_INFO (7/6) frames here carry 18-byte payloads. Parse the 12-byte
		 * Nuxel layout only when the payload is exactly 12 bytes; otherwise payload[0] is the RSSI
		 * magnitude (the 18-byte layout's RSRP offset is not known yet).
		 */
		if (n == 7 + 12) {
			uint32_t rssi = m[7];
			int rsrp = (int)(int8_t)m[13];
			uint8_t ratw = m[15];
			bool lte = ratw == 0x0e || ratw == 0x0f;

			cp.signals++;
			cp.gen++;
			if (lte && rsrp >= -160 && rsrp <= -30) {
				cp.dbm = rsrp;
			} else {
				cp.dbm = -(int)rssi;
			}
			if (cp.signals <= 6 || cp.signals % 10 == 0) {
			}
		} else {
			cp.signals++;
			cp.gen++;
			cp.dbm = -(int)m[7];
			if (cp.signals <= 6 || cp.signals % 10 == 0) {
			}
		}
#else
		/* signal strength (S9): the display group's strength word: minus dBm */
		cp.signals++;
		cp.dbm = -(int)m[7];
		cp.gen++;
		if (cp.signals <= 6 || cp.signals % 10 == 0) {
		}
#endif
	} else if (group == 0x07 && index == 0x01 && n >= 7 + 4) {
		/* signal: the display group's icon word: levels, no identity */
		cp.signals++;
		if ((m[7] & 1) != 0) {
			cp.bars = m[8];         /* the icon's flags (bit 0: the signal's part is valid), then its bars */
		}
		cp.gen++;
		if (cp.signals <= 6 || cp.signals % 10 == 0) {
		}
	}
	/* everything else: the header above and the length only (a message may carry an identity) */
}

#define RING_RFS                3u              /* ring_cfgs' "rfs0" */

/* cp_nv=2: an answer to the CP on the file channel: Samsung IPC's RFS header (length, command, id) and the body */
static bool
rfs_answer(uint8_t cmd, uint8_t id, const uint8_t *body, uint32_t n)
{
	uint8_t frame[2048];
	uint32_t len = 6 + n;

	if (4 + len > sizeof(frame) || 4 + len > cp.ul[RING_RFS].size) {
		return false;
	}
	frame[0] = 0xf8;
	frame[1] = CH_RFS;
	frame[2] = (uint8_t)(4 + len);
	frame[3] = (uint8_t)((4 + len) >> 8);
	frame[4] = (uint8_t)len;
	frame[5] = (uint8_t)(len >> 8);
	frame[6] = (uint8_t)(len >> 16);
	frame[7] = (uint8_t)(len >> 24);
	frame[8] = cmd;
	frame[9] = id;
	if (n != 0) {
		memcpy(frame + 10, body, n);
	}
	cp.rfs_answered++;
	return ring_send(RING_RFS, frame, 4 + len, cp.link_acked, 0);
}

/* the answer to an NV read or write: confirm (1 done, 0 refused), offset, length; a read's data follows */
static void
rfs_nv_answer(uint8_t cmd, uint8_t id, bool ok, uint32_t offset, uint32_t length)
{
	static uint8_t body[2048];
	uint32_t n = 9;

	body[0] = ok ? 1 : 0;
	memcpy(body + 1, &offset, 4);
	memcpy(body + 5, &length, 4);
	if (cmd == 1 && ok) {
		memcpy(body + 9, cp.nv_ram + offset, length);
		n += length;
	}
	(void)rfs_answer(cmd, id, body, n);
	bzero(body, n);
}

/* more bytes of an NV write being received (cp_nv=2): into the RAM copy only */
static void
rfs_write_data(const uint8_t *d, uint32_t n)
{
	uint32_t take = MIN(n, cp.w_len - cp.w_got);

	memcpy(cp.nv_ram + cp.w_off + cp.w_got, d, take);
	cp.w_got += take;
	if (cp.w_got == cp.w_len) {
		cp.w_active = false;
		cp.nv_writes_kept++;
		rfs_nv_answer(2, cp.w_id, true, cp.w_off, cp.w_len);
	}
}

/*
 * Bytes that continue a file request, however the link brings them: a frame of their own, the rest of a frame longer
 * than one buffer (rings_receive's cp.more[]), or the next frames of a multi-frame message. They are counted against
 * the request's own length and nothing else (cp.rfs_more: its first four bytes, which count its 6-byte header, as
 * Samsung's RFS header does); an NV write takes its data from them only. A write is accepted only when its data fit
 * its request (rfs_received), so it is complete when the request is; one that is not is refused when the request ends
 * and never takes the bytes of a later request.
 */
static void
rfs_continued(const uint8_t *m, uint32_t n)
{
	uint32_t k = MIN(n, cp.rfs_more);

	if (cp.w_active && k != 0) {
		rfs_write_data(m, k);
	}
	cp.rfs_more -= k;
	if (cp.rfs_more == 0 && cp.w_active) {
		cp.w_active = false;
		rfs_nv_answer(2, cp.w_id, false, cp.w_off, cp.w_len);
	}
}

/*
 * gl872-diag: file-level RFS commands that answer with the generic { int ret; int err; } (8 bytes, see
 * libsamsung-ipc's rfs.c). The driver never opens, creates, changes or removes anything on EFS: with cp_rfs=1
 * each of these is answered "not there" (ret -1, ENOENT) so the CP's file client does not wait. gl871-diag
 * showed the S5000AP asking UNLINK FILE (0x0b) before its first phone state, unanswered in that run.
 */
static const char *
rfs_file_cmd_name(uint8_t cmd)
{
	switch (cmd) {
	case 0x03: return "READ FILE";
	case 0x04: return "WRITE FILE";
	case 0x05: return "LSEEK FILE";
	case 0x06: return "CLOSE FILE";
	case 0x09: return "RENAME FILE";
	case 0x0b: return "UNLINK FILE";
	case 0x0c: return "MAKE DIR";
	case 0x0d: return "REMOVE DIR";
	case 0x0e: return "OPEN DIR";
	case 0x10: return "CLOSE DIR";
	case 0x12: return "FTRUNCATE FILE";
	case 0x13: return "GET HANDLE INFO";
	case 0x14: return "CREATE FILE";
	default: return NULL;
	}
}

/* gl872-diag: a file-level request carrying a path: int32 path_len at m[6..9], then the bytes (no NUL needed) */
static void
rfs_print_path(const uint8_t *m, uint32_t n)
{
	char text[129];
	uint32_t plen, k, lim;

	if (n < 10) {
		return;
	}
	plen = (uint32_t)m[6] | (uint32_t)m[7] << 8 | (uint32_t)m[8] << 16 | (uint32_t)m[9] << 24;
	lim = plen < n - 10 ? plen : n - 10;
	if (lim > sizeof(text) - 1) {
		lim = sizeof(text) - 1;
	}
	for (k = 0; k < lim; k++) {
		text[k] = (m[10 + k] >= 0x20 && m[10 + k] < 0x7f) ? (char)m[10 + k] : '.';
	}
	text[k] = 0;
}

/*
 * the path of an OPEN FILE request (command 0x11): int32 flags at m[6..9], int32 path_len at
 * m[10..13], the path bytes at m[14..]. True and NUL-terminated in out when it is all printable and fits;
 * a trailing NUL in the request is dropped.
 */
static bool
rfs_open_path(const uint8_t *m, uint32_t n, char *out, uint32_t outsz)
{
	uint32_t plen, lim, k;

	if (n < 14) {
		return false;
	}
	plen = (uint32_t)m[10] | (uint32_t)m[11] << 8 | (uint32_t)m[12] << 16 | (uint32_t)m[13] << 24;
	if (plen == 0 || plen > n - 14) {
		return false;
	}
	lim = plen;
	if (m[14 + lim - 1] == 0) {
		lim--;
	}
	if (lim == 0 || lim >= outsz) {
		return false;
	}
	for (k = 0; k < lim; k++) {
		if (m[14 + k] < 0x20 || m[14 + k] >= 0x7f) {
			return false;
		}
		out[k] = (char)m[14 + k];
	}
	out[lim] = 0;
	return true;
}

/* the first int32 of a READ FILE, LSEEK FILE or CLOSE FILE request: the fd the CP got from OPEN FILE */
static int32_t
rfs_req_fd(const uint8_t *m)
{
	return (int32_t)((uint32_t)m[6] | (uint32_t)m[7] << 8 | (uint32_t)m[8] << 16 | (uint32_t)m[9] << 24);
}

#define RFS_FILE_MAX        (1u << 20)  /* the one EFS file served is small; a larger one is not served */
#define RFS_FD_EFS_FILE     1           /* the fd given to the CP when it opens that EFS file */

/*
 * /FLL.bin of the EFS partition into cp.efs_file, read-only (hakios.ext4ro.h over
 * hakios_ufs_read_partition("EFS"); never mounted, never written). gl873-diag showed the S5000AP
 * opening FLL.bin by RFS in stage 5 and, answered ENOENT, sent no registration or signal report.
 * Logged: size and the first four hex digits of CRC-32 only.
 */
static bool
efs_file_load(void)
{
	struct ext4ro fs = { .read = efs_read, .ctx = NULL };
	uint64_t got = 0, t0 = now_ms();
	uint8_t *buf = NULL;
	int e;

	if (cp.efs_file_loaded) {
		return true;
	}
	if ((e = ext4ro_open(&fs)) != 0) {
		return false;
	}
	fs.blk = kalloc_data(fs.block_size, Z_WAITOK);
	fs.blk2 = kalloc_data(fs.block_size, Z_WAITOK);
	buf = kalloc_data(RFS_FILE_MAX, Z_WAITOK | Z_ZERO);
	if (fs.blk == NULL || fs.blk2 == NULL || buf == NULL) {
		e = ENOMEM;
	} else {
		e = ext4ro_read_file(&fs, "/FLL.bin", buf, RFS_FILE_MAX, &got);
	}
	if (fs.blk != NULL) {
		kfree_data(fs.blk, fs.block_size);
	}
	if (fs.blk2 != NULL) {
		kfree_data(fs.blk2, fs.block_size);
	}
	if (e != 0 || got == 0) {
		if (buf != NULL) {
			kfree_data(buf, RFS_FILE_MAX);
		}
		return false;
	}
	cp.efs_file = buf;
	cp.efs_file_size = (uint32_t)got;
	cp.efs_file_loaded = true;
	cp.efs_file_pos = 0;
	return true;
}

/* a file request of the CP: logged; with cp_nv=2 an NV read or write is answered from the RAM copy, nothing else is */
static void
rfs_received(const uint8_t *m, uint32_t n)
{
	uint32_t len = 0;
	uint8_t cmd, id;

	/* a file request is a stream: its first six bytes say how long it is, and a long one (an NV write with its
	 * data) goes on through the next frames with nothing to mark them. Those frames are data: counted, dropped,
	 * never looked into (seen twice: taken for requests, their first bytes were printed) */
	if (cp.rfs_more != 0) {
		rfs_continued(m, n);
		cp.dropped[3]++;
		return;
	}
	cp.rfs_requests++;
	if (n < 6) {
		return;
	}
	memcpy(&len, m, 4);
	cmd = m[4];
	id = m[5];
	if (len > n) {
		cp.rfs_more = len - n;
	}
	if ((cmd == 1 || cmd == 2) && n >= 14) {
		uint32_t offset, length;

		memcpy(&offset, m + 6, 4);
		memcpy(&length, m + 10, 4);
		if (cp.nv_ram != NULL) {
			bool fits = offset <= cp.nv_ram_size && length <= cp.nv_ram_size - offset;

			if (cmd == 1) {
				bool ok = fits && length <= 2048u - 4u - 6u - 9u;     /* one frame */

				rfs_nv_answer(1, id, ok, offset, ok ? length : 0);
				cp.nv_reads_answered += ok;
				return;
			}
			if (!fits || len < 14 || length > len - 14) {
				/* (its data must be in the NV data and in the request: 6 bytes of header, offset, length, data) */
				rfs_nv_answer(2, id, false, offset, length);
				return;
			}
			cp.w_active = true;
			cp.w_id = id;
			cp.w_off = offset;
			cp.w_len = length;
			cp.w_got = 0;
			rfs_write_data(m + 14, MIN(n - 14, length));
			return;
		}
		cp.writes_dropped += cmd == 2;
		return;
	}
	if (len > n) {
		/* longer than this buffer and not an NV read or write: its header only, no look for a name in data */
		return;
	}
	if (cmd == 0x11 && cp.rfs_open != 0 && cp.nv_ram != NULL) {
		/* cp_rfs=1: OPEN FILE: FLL.bin is served read-only from EFS (gl874-diag); any other name is not there
		 * (handle -1, errno 2, ENOENT). The confirmation is the RFS header and two 32-bit words. */
		static const int32_t none[2] = { -1, 2 };
		char path[64];

		cp.rfs_opens++;
		if (rfs_open_path(m, n, path, sizeof(path)) &&
		    (strcmp(path, "FLL.bin") == 0 || strcmp(path, "/FLL.bin") == 0 || strcmp(path, "/efs/FLL.bin") == 0) &&
		    efs_file_load()) {
			int32_t fd_ok[2] = { RFS_FD_EFS_FILE, 0 };

			cp.efs_file_open = true;
			cp.efs_file_pos = 0;
			(void)rfs_answer(0x11, id, (const uint8_t *)fd_ok, sizeof(fd_ok));
			return;
		}
		(void)rfs_answer(0x11, id, (const uint8_t *)none, sizeof(none));
	} else if (cp.rfs_open != 0 && cp.efs_file_open && n >= 10 && rfs_req_fd(m) == RFS_FD_EFS_FILE &&
	    ((cmd == 0x03 && n >= 14) || (cmd == 0x05 && n >= 18) || cmd == 0x06)) {
		/* the CP reads, seeks or closes the one EFS file served to it (FLL.bin), all from RAM */
		uint8_t body[8 + 1024];
		int32_t ret, err = 0;

		if (cmd == 0x03) {
			uint32_t want = (uint32_t)m[10] | (uint32_t)m[11] << 8 | (uint32_t)m[12] << 16 | (uint32_t)m[13] << 24;
			uint32_t req = want, left = cp.efs_file_size - cp.efs_file_pos;

			if (want > left) {
				want = left;
			}
			if (want > 1024) {
				want = 1024;            /* one frame: 4 + 6 + 8 + 1024 well under the 2048 buffer */
			}
			ret = (int32_t)want;
			memcpy(body, &ret, 4);
			memcpy(body + 4, &err, 4);
			if (want != 0) {
				memcpy(body + 8, cp.efs_file + cp.efs_file_pos, want);
			}
			(void)rfs_answer(0x03, id, body, 8 + want);
			cp.efs_file_pos += want;
			return;
		}
		if (cmd == 0x05) {
			int32_t off = (int32_t)((uint32_t)m[10] | (uint32_t)m[11] << 8 | (uint32_t)m[12] << 16 | (uint32_t)m[13] << 24);
			int32_t whence = (int32_t)((uint32_t)m[14] | (uint32_t)m[15] << 8 | (uint32_t)m[16] << 16 | (uint32_t)m[17] << 24);
			int64_t np = -1;

			if (whence == 0) {
				np = off;
			} else if (whence == 1) {
				np = (int64_t)cp.efs_file_pos + off;
			} else if (whence == 2) {
				np = (int64_t)cp.efs_file_size + off;
			}
			if (np < 0 || np > (int64_t)cp.efs_file_size) {
				ret = -1;
				err = EINVAL;
			} else {
				cp.efs_file_pos = (uint32_t)np;
				ret = (int32_t)np;
			}
			memcpy(body, &ret, 4);
			memcpy(body + 4, &err, 4);
			(void)rfs_answer(0x05, id, body, 8);
			return;
		}
		if (cmd == 0x06) {
			cp.efs_file_open = false;
			cp.efs_file_pos = 0;
			ret = 0;
			memcpy(body, &ret, 4);
			memcpy(body + 4, &err, 4);
			(void)rfs_answer(0x06, id, body, 8);
			return;
		}
	} else if (cp.rfs_open != 0 && cp.nv_ram != NULL && rfs_file_cmd_name(cmd) != NULL) {
		/* gl872-diag: a file-level command the CP may wait for. Nothing on EFS is touched; answer the
		 * generic { ret = -1, err = ENOENT } as cp_rfs's open does, so the CP's file client goes on. */
		static const int32_t none[2] = { -1, 2 };
		const char *what = rfs_file_cmd_name(cmd);

		cp.rfs_opens++;
		(void)rfs_answer(cmd, id, (const uint8_t *)none, sizeof(none));
		if (cmd == 0x09 || cmd == 0x0b || cmd == 0x0c || cmd == 0x0d || cmd == 0x0e) {
			rfs_print_path(m, n);
		}
		return;
	} else {
	}
	/* a path, if the request starts with one after a few words: printable text of 4 characters or more with a '/' or '.' */
	for (uint32_t i = 6; i + 4 < n && i < 64; i++) {
		uint32_t k = i;
		bool path = false;

		while (k < n && k - i < 63 && m[k] >= 0x20 && m[k] < 0x7f) {
			path = path || m[k] == '/' || m[k] == '.';
			k++;
		}
		if (k - i >= 4 && path && k < n && m[k] == 0) {
			print_text("it names", m + i, k - i + 1);
			break;
		}
	}
}

/* ---- the data rings (stage 7) ---- */

#if CP_S5000AP
#define RING_HIPRIO             8u              /* ring_cfgs' "data, high priority" (after ipc_loopback0) */
#define RING_DATA               9u              /* ring_cfgs' "data" */
#else
#define RING_HIPRIO             7u              /* ring_cfgs' "data, high priority": ordinary buffers both ways */
#define RING_DATA               8u              /* ring_cfgs' "data": up ordinary buffers, down the zero-copy slots */
#endif
#define CH_PDP0                 10u             /* context 1's channel */
#if CP_S5000AP
/*
 * S5000AP zero-copy downlink (Samsung modem_v1: link_rx_zerocopy.c): the "data" ring's downlink (ring 9, 2048
 * slots of 8 bytes) carries only 64-bit offsets into the ZMB region, not the packets themselves. With
 * CONFIG_CP_PKTPROC + CONFIG_CP_LINEAR_WA the ZMB region is the last 5 MB of modem_spare (CP 0x51100000, AP
 * 0xD0000000 + 0x100000 pktproc desc + 0x1000000 pktproc data = 0xD1100000); a slot's cell is
 * MIF_BUFF_DEFAULT_CELL_SIZE = 2048 + 512 = 2560 bytes, so 2048 slots fill the 5 MB exactly. The offset the CP
 * expects is relative to the IPC base: sl->shmem_size = 0x500000 (IPC) + 0x4900000 (CONFIG_CP_LINEAR_WA) +
 * 0x100000 (pktproc desc) + 0x1000000 (pktproc data) = 0x5F00000 (gl903 had 0x5E00000, one MB short: the CP saw
 * offsets in the pktproc data region, not the ZMB region, and wrote no slot).
 */
#define ZMB_PA                  0xD1100000ULL
#define ZMB_OFFSET              0x05F00000u
#define ZMB_BYTES               0x00500000u
#define ZMB_CELL                2560u
#else
#define ZMB_OFFSET              CP_IPC_BYTES    /* the "ZMC" region is right behind the IPC memory */
#define ZMB_BYTES               0x00b00000u
#define ZMB_CELL                4096u
#endif
#if CP_S5000AP
/*
 * gl908: the S5000AP's PS downlink goes through the CP's packet processor, not the SBD's zero-copy slots
 * (Samsung modem_v1 link_rx_pktproc.c; the stock beyond1lte defconfig has CONFIG_CP_PKTPROC=y). The stock kernel
 * wrote the packet processor's global descriptor when the CP said INIT_START and polled its ring for every
 * downlink packet; ring 9's 1024 x 8-byte slots are the legacy path (gl903..gl907: ring9 dl 0/1023, no CP packet).
 * modem_spare layout (shm_ipc.c; AP 0xD0000000.., CP 0x50000000..):
 *   0xD0000000   1 MB  descriptors: global 5 x u32 at +0, the array at +0x100 of 8192 x 24 bytes
 *   0xD0100000  16 MB  packet data, the descriptors' data_addr = 0x50000000 | (0x100000 + offset)
 *   0xD1100000   5 MB  ZMB (the zero-copy ring's cells)
 * The global descriptor is desc_base_addr, num_of_desc, data_base_addr, fore_ptr, rear_ptr. A descriptor
 * (packed, 24 bytes) is data_addr, information, reserve1, reserve2, filter_result, length (u16 at 16),
 * channel_id (u8 at 18), reserve3, reserve4. The CP fills from fore_ptr; the AP reads from rear_ptr and writes
 * rear_ptr back (Samsung pktproc_pio_rx).
 */
#define PKTPROC_PA             0xD0000000ULL
#define PKTPROC_BYTES          0x01100000u     /* 1 MB descriptors + 16 MB data */
#define PKTPROC_DESC_OFF       0x00000100u     /* PKTPROC_DESC_BASE_OFFSET */
#define PKTPROC_DESC_NUM       8192u           /* MAX_PKTPROC_DESC_NUM */
#define PKTPROC_DESC_SIZE      24u
#define PKTPROC_DATA_OFF       0x00100000u
#define PKTPROC_DATA_BYTES     0x01000000u
#define PKTPROC_MAX_LEN        2048u           /* MAX_PKTPROC_SKB_SIZE */
#define PKTPROC_CP_BASE_MASK   0x50000000u     /* PKTPROC_CP_BASE_ADDR_MASK */
#define PKTPROC_DATA_CP_OFF    0x00100000u     /* PKTPROC_DATA_BASE_OFFSET in the CP's 0x50000000 window */
#define PKTPROC_GDESC_FORE     12u
#define PKTPROC_GDESC_REAR     16u

static inline uint32_t
pkt_rd32(uint32_t off)
{
	return *(volatile uint32_t *)(void *)(cp.pktproc + off);
}

static inline uint16_t
pkt_rd16(uint32_t off)
{
	return *(volatile uint16_t *)(void *)(cp.pktproc + off);
}

static inline uint8_t
pkt_rd8(uint32_t off)
{
	return *(volatile uint8_t *)(void *)(cp.pktproc + off);
}

static inline void
pkt_wr32(uint32_t off, uint32_t v)
{
	*(volatile uint32_t *)(void *)(cp.pktproc + off) = v;
}

/* called when the CP says INIT_START, before the SBD ring table and PIF_INIT_DONE (Samsung's setup_pktproc order) */
static void
pktproc_init(void)
{
	if (cp.pktproc == NULL) {
		cp.pktproc = (uint8_t *)hakios_physmap_wc(PKTPROC_PA, PKTPROC_BYTES);
	}
	cp.pkt_fore = cp.pkt_rear = cp.pkt_bad = 0;
	if (cp.pktproc == NULL) {
		return;
	}
	pkt_wr32(0, PKTPROC_CP_BASE_MASK | PKTPROC_DESC_OFF);      /* desc_base_addr: 0x50000100 */
	pkt_wr32(4, PKTPROC_DESC_NUM);                             /* num_of_desc: 8192 */
	pkt_wr32(8, PKTPROC_CP_BASE_MASK | PKTPROC_DATA_CP_OFF);   /* data_base_addr: 0x50100000 */
	pkt_wr32(PKTPROC_GDESC_FORE, 0);
	pkt_wr32(PKTPROC_GDESC_REAR, 0);
	__builtin_arm_dsb(0xf);
}
#endif
#define ZMB_HEADROOM            64u
#define DATA_MAX                2048u
#define PING_ID                 0x5339u

/* where slot k's packet goes, counted from the IPC memory's start */
static inline uint32_t
zc_offset(uint32_t slot)
{
	return ZMB_OFFSET + slot * ZMB_CELL + ZMB_HEADROOM;
}

/* the bytes of zero-copy slot `slot` (the CP writes the packet there): in the ZMB mapping on the S5000AP, and in
 * the 11 MB ZMC region behind the IPC map on the S9 */
static uint8_t *
zc_data(uint32_t slot)
{
#if CP_S5000AP
	return cp.zmb + slot * ZMB_CELL + ZMB_HEADROOM;
#else
	return cp.ipc + ZMB_OFFSET + slot * ZMB_CELL + ZMB_HEADROOM;
#endif
}

/* true once the zero-copy downlink ring may be fed: its 2048 8-byte slots hold offsets into the ZMB region */
static bool
zc_live(void)
{
#if CP_S5000AP
	static bool tried, failed;

	if (cp.data_step != 3) {
		return false;
	}
	if (cp.zmb != NULL) {
		return true;
	}
	if (failed || tried) {
		return false;
	}
	tried = true;
	cp.zmb = (uint8_t *)hakios_physmap_wc(ZMB_PA, ZMB_BYTES);
	if (cp.zmb == NULL) {
		failed = true;
		return false;
	}
	return true;
#else
	return cp.stage >= 7;
#endif
}

/* every free slot of the zero-copy ring offered to the CP */
static void
zc_offer(void)
{
	struct ring *r = &cp.dl[RING_DATA];
	uint32_t n = 0;

	if (!zc_live() || r->len < 2 || r->size != 8 || (uint32_t)r->len * ZMB_CELL > ZMB_BYTES ||
	    cp.zc_alloc >= r->len || cp.zc_pre >= r->len) {
		return;
	}
	while ((uint16_t)((cp.zc_alloc + 1u) % r->len) != cp.zc_pre) {
		uint64_t offset = zc_offset(cp.zc_alloc);

		memcpy(cp.ipc + r->buffers + (uint32_t)cp.zc_alloc * 8u, &offset, 8);
		cp.zc_alloc = (uint16_t)((cp.zc_alloc + 1u) % r->len);
		n++;
	}
	if (n != 0) {
		__builtin_arm_dsb(0xf);
		ipc_wr16(r->rp, cp.zc_alloc);
		__builtin_arm_dsb(0xf);
	}
}

/* the Internet checksum over n bytes, begun with sum */
static uint16_t
ip_sum(const uint8_t *p, uint32_t n, uint32_t sum)
{
	for (uint32_t i = 0; i + 1 < n; i += 2) {
		sum += (uint32_t)p[i] << 8 | p[i + 1];
	}
	if (n & 1) {
		sum += (uint32_t)p[n - 1] << 8;
	}
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}
	return (uint16_t)~sum;
}

/* a packet from the CP (a copy, n >= 1 bytes of it): checked, counted, never passed on; the answers to our two */
/* ---- cp_if=1: the data context as the network interface pdp_ip0 ---- */

#define PDP_QUEUE               64u
#define PDP_MTU                 1400u

static LCK_GRP_DECLARE(pdp_lck_grp, "hakios.pdp");
static LCK_MTX_DECLARE(pdp_lock, &pdp_lck_grp);
static unsigned imsp_rtp_logged;

/* up: packets the stack gave pdp_ip0, waiting for the modem's thread to put them in the data ring */
static struct {
	ifnet_t ifp;
	uint16_t head, tail;
	uint16_t len[PDP_QUEUE];
	uint8_t pkt[PDP_QUEUE][DATA_MAX];
	uint64_t in, in_bytes, out, out_bytes, dropped_in, dropped_out;
	bool addressed, addressed6, routed, plumber;
	bool clat;                      /* iOS CLAT46 is configured on pdp_ip0 for the IPv6-only context */
} pdp;

#if CP_S5000AP
/* Temporary bring-up: the isolated IMS APN context (cid 2) as its own interface pdp_ip1, using the
 * CP's data channel CH_PDP0 + IMS_CID - 1 (0x0b, matching Nuxel's rmnet1). */
static struct {
	ifnet_t ifp;
	uint16_t head, tail;
	uint16_t len[PDP_QUEUE];
	uint8_t pkt[PDP_QUEUE][DATA_MAX];
	uint64_t in, in_bytes, out, out_bytes, dropped_in, dropped_out;
	bool addressed, routes_tried;
	uint8_t routes_added, probes;
	uint64_t next_probe_ms;
} imsp;
#endif

/* cp_if_kb: the boot's budget through pdp_ip0, both ways; past it everything is dropped (0: no limit) */
static bool
pdp_over_budget(uint32_t n)
{
	return cp.if_kb != 0 && pdp.in_bytes + pdp.out_bytes + n > (uint64_t)cp.if_kb * 1024;
}

/* gl964: the two system switches for the data path (written by telephonyd and SpringBoard).
 * Default data_enable to 0 at boot so no internet traffic leaks through pdp_ip0 before telephonyd
 * restores the user's persisted Cellular Data preference; IMS (pdp_ip1) is unaffected. */
static int cp_data_enable = 0;          /* kern.hakios.cp.data_enable: cellular data switch */
static int cp_airplane = 0;             /* kern.hakios.cp.airplane: airplane mode */

/* The internet bearer (pdp_ip0) is blocked by either switch; the IMS bearer (pdp_ip1) only by airplane mode. */
static bool
pdp_internet_blocked(void)
{
	return cp_data_enable == 0 || cp_airplane != 0;
}

static errno_t
pdp_output(ifnet_t ifp, mbuf_t m)
{
	size_t n = mbuf_pkthdr_len(m);
	uint16_t next;

#if CP_S5000AP
	if (ifp == imsp.ifp) {
		if (cp_airplane != 0) {
			lck_mtx_lock(&pdp_lock);
			imsp.dropped_out++;
			lck_mtx_unlock(&pdp_lock);
			ifnet_stat_increment_out(ifp, 0, 0, 1);
			mbuf_freem(m);
			return 0;
		}
	} else
#endif
	if (pdp_internet_blocked()) {
		lck_mtx_lock(&pdp_lock);
		pdp.dropped_out++;
		lck_mtx_unlock(&pdp_lock);
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		mbuf_freem(m);
		return 0;
	}

#if CP_S5000AP
	if (ifp == imsp.ifp) {
		uint8_t hdr[48];
		size_t hl = n < sizeof(hdr) ? n : sizeof(hdr);
		uint16_t sport = 0, dport = 0;
		bool rtp_like = false;

		if (hl >= 44 && mbuf_copydata(m, 0, hl, hdr) == 0 && (hdr[0] >> 4) == 6 && hdr[6] == 17) {
			sport = (uint16_t)(((uint16_t)hdr[40] << 8) | hdr[41]);
			dport = (uint16_t)(((uint16_t)hdr[42] << 8) | hdr[43]);
			if (dport != 5070 && dport != 5060 && dport != cp.ims_srv_port_s) {
				rtp_like = true;
			}
		}
		lck_mtx_lock(&pdp_lock);
		next = (uint16_t)((imsp.tail + 1) % PDP_QUEUE);
		if (n < 20 || n > DATA_MAX || next == imsp.head || mbuf_copydata(m, 0, n, imsp.pkt[imsp.tail]) != 0) {
			imsp.dropped_out++;
			lck_mtx_unlock(&pdp_lock);
			ifnet_stat_increment_out(ifp, 0, 0, 1);
			mbuf_freem(m);
			return 0;
		}
		imsp.len[imsp.tail] = (uint16_t)n;
		imsp.tail = next;
		lck_mtx_unlock(&pdp_lock);
		if (rtp_like && imsp_rtp_logged < 8) {
			imsp_rtp_logged++;
			say("[gl960-diag] cp: pdp1 out n=%zu sport=%u dport=%u\n", n, (unsigned)sport, (unsigned)dport);
		}
		ifnet_stat_increment_out(ifp, 1, (u_int32_t)n, 0);
		mbuf_freem(m);
		return 0;
	}
#endif
	lck_mtx_lock(&pdp_lock);
	next = (uint16_t)((pdp.tail + 1) % PDP_QUEUE);
	if (n < 20 || n > DATA_MAX || next == pdp.head || mbuf_copydata(m, 0, n, pdp.pkt[pdp.tail]) != 0) {
		pdp.dropped_out++;
		lck_mtx_unlock(&pdp_lock);
		ifnet_stat_increment_out(ifp, 0, 0, 1);
		mbuf_freem(m);
		return 0;
	}
	pdp.len[pdp.tail] = (uint16_t)n;
	pdp.tail = next;
	lck_mtx_unlock(&pdp_lock);
	ifnet_stat_increment_out(ifp, 1, (u_int32_t)n, 0);
	mbuf_freem(m);
	return 0;
}

/* the modem's thread: the waiting packets into the data ring of context DATA_CID */
static void
pdp_drain(void)
{
	static uint8_t b[DATA_MAX];

	for (;;) {
		uint16_t n;

		lck_mtx_lock(&pdp_lock);
		if (pdp.head == pdp.tail) {
			lck_mtx_unlock(&pdp_lock);
			return;
		}
		n = pdp.len[pdp.head];
		memcpy(b, pdp.pkt[pdp.head], n);
		pdp.head = (uint16_t)((pdp.head + 1) % PDP_QUEUE);
		lck_mtx_unlock(&pdp_lock);
		uint8_t version = b[0] >> 4;

		if ((version != 4 && version != 6) || pdp_over_budget(n) || pdp_internet_blocked() ||
		    !ring_send(RING_DATA, b, n, true, (CH_PDP0 + DATA_CID - 1u) << 16)) {
			pdp.dropped_out++;
		} else {
			pdp.out++;
			pdp.out_bytes += n;
			cp.data_up++;
			cp.data_up_bytes += n;
		}
		bzero(b, n);
	}
}

/* down: an IPv4 packet of the context to the stack */
static void
pdp_input(const uint8_t *p, uint32_t n)
{
	struct ifnet_stat_increment_param st;
	unsigned int chunks = 1;
	mbuf_t m = NULL;

	if (pdp.ifp == NULL || n == 0 || n > DATA_MAX || pdp_over_budget(n) || pdp_internet_blocked() ||
	    mbuf_allocpacket(MBUF_DONTWAIT, n, &chunks, &m) != 0) {
		pdp.dropped_in++;
		return;
	}
	if (mbuf_copyback(m, 0, n, p, MBUF_DONTWAIT) != 0) {
		mbuf_freem(m);
		pdp.dropped_in++;
		return;
	}
	mbuf_pkthdr_setrcvif(m, pdp.ifp);
	mbuf_pkthdr_setheader(m, mbuf_data(m));
	bzero(&st, sizeof(st));
	st.packets_in = 1;
	st.bytes_in = n;
	pdp.in++;
	pdp.in_bytes += n;
	ifnet_input(pdp.ifp, m, &st);
}

#if CP_S5000AP
#ifndef PF_KEY_V2
#define PF_KEY_V2 2
#endif
/* IMS IPsec: PF_KEY v2 SA/SPD installation for the XNU IPsec stack. Message layout follows
 * Samsung's libsec-ims.so IPSecInterface (SADB_ADD: msg/SA/SA2/address SRC/DST/key ENCRYPT/key AUTH;
 * SADB_X_SPDADD: msg/policy/ipsecrequest/address SRC/DST) and bsd/netkey/key.c requirements:
 *   - SA auth = SADB_AALG_SHA1HMAC (2), encrypt = SADB_EALG_NULL (3), mode transport (1), reqid 0;
 *   - the empty encrypt key extension is mandatory for ESP even with ealg=null;
 *   - key_auth is 20 bytes (IK || 0000) = 160 bits: key_mature requires 160 bits for hmac-sha1, and
 *     HMAC zero-pads keys to 64 bytes so IK16 and IK16||0000 yield the same ICV;
 *   - SPDADD must use satype UNSPEC (key_parse rejects ESP satype for SPD*), policy type IPSEC (2),
 *     level REQUIRE (2) with reqid 0 (matched by the reqid-0 SA), selector prefixes /128. */
struct ims_pfk_msg { uint8_t version, type, errno, satype; uint16_t len, reserved; uint32_t seq, pid; };
struct ims_pfk_sa { uint16_t len, exttype; uint32_t spi; uint8_t replay, state, auth, encrypt; uint32_t flags; };
struct ims_pfk_sa2 { uint16_t len, exttype; uint8_t mode, res1; uint16_t res2; uint32_t seq, reqid; };
struct ims_pfk_addr { uint16_t len, exttype; uint8_t proto, prefixlen; uint16_t reserved; };
struct ims_pfk_key { uint16_t len, exttype; uint16_t bits, reserved; };
struct ims_pfk_policy { uint16_t len, exttype, type; uint8_t dir, reserved; uint32_t id, reserved2; };
struct ims_pfk_req { uint16_t len, proto; uint8_t mode, level; uint16_t reqid; };

static socket_t ims_rx_so;

static int
ims_pfk_xchg(uint8_t *buf, size_t len)
{
	socket_t so = NULL;
	struct msghdr mh;
	struct iovec iov;
	uint8_t rbuf[512];
	size_t sent = 0, recvd = 0;
	errno_t e;
	int ack;

	e = sock_socket(PF_KEY, SOCK_RAW, PF_KEY_V2, NULL, NULL, &so);
	if (e != 0) {
		return -1;
	}
	bzero(&mh, sizeof(mh));
	bzero(&iov, sizeof(iov));
	iov.iov_base = buf;
	iov.iov_len = len;
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	e = sock_send(so, &mh, 0, &sent);
	if (e != 0 || sent != len) {
		sock_close(so);
		return -1;
	}
	bzero(&mh, sizeof(mh));
	bzero(&iov, sizeof(iov));
	iov.iov_base = rbuf;
	iov.iov_len = sizeof(rbuf);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	e = sock_receive(so, &mh, MSG_DONTWAIT, &recvd);
	sock_close(so);
	if (e != 0 || recvd < sizeof(struct ims_pfk_msg)) {
		return -1;
	}
	ack = rbuf[2];          /* sadb_msg_errno */
	return ack;
}

static size_t
ims_pfk_put_addr(uint8_t *buf, size_t off, uint16_t exttype, const uint8_t *addr, uint16_t port, uint8_t proto)
{
	struct ims_pfk_addr a;
	struct sockaddr_in6 sa6;

	bzero(&a, sizeof(a));
	a.len = 5;              /* 8-byte header + 28-byte sockaddr_in6 + 4 pad = 40 */
	a.exttype = exttype;
	a.proto = proto;
	a.prefixlen = 128;
	memcpy(buf + off, &a, sizeof(a));
	off += sizeof(a);
	bzero(&sa6, sizeof(sa6));
	sa6.sin6_len = sizeof(sa6);
	sa6.sin6_family = AF_INET6;
	sa6.sin6_port = htons(port);
	memcpy(&sa6.sin6_addr, addr, 16);
	memcpy(buf + off, &sa6, sizeof(sa6));
	return off + 28 + 4;
}

static int
ims_pfk_sa_add(uint32_t spi, const uint8_t *src, uint16_t sport, const uint8_t *dst, uint16_t dport)
{
	static uint8_t buf[256];
	static uint32_t seq = 0x100;
	struct ims_pfk_msg m;
	struct ims_pfk_sa sa;
	struct ims_pfk_sa2 sa2;
	struct ims_pfk_key ke, ka;
	uint8_t ikpad[20];
	size_t off = 0;
	int ack;

	bzero(buf, sizeof(buf));
	bzero(&m, sizeof(m));
	m.version = 2;          /* PF_KEY_V2 */
	m.type = 3;             /* SADB_ADD */
	m.satype = 3;           /* SADB_SATYPE_ESP */
	m.len = 21;             /* 168 bytes / 8 */
	m.seq = ++seq;
	memcpy(buf + off, &m, sizeof(m));
	off += sizeof(m);
	bzero(&sa, sizeof(sa));
	sa.len = 2;             /* 16 bytes / 8 */
	sa.exttype = 1;         /* SADB_EXT_SA */
	sa.spi = htonl(spi);
	sa.replay = 4;
	sa.state = 0;
	sa.auth = 2;            /* SADB_AALG_SHA1HMAC (XNU value) */
	sa.encrypt = 3;         /* SADB_EALG_NULL (XNU value) */
	memcpy(buf + off, &sa, sizeof(sa));
	off += sizeof(sa);
	bzero(&sa2, sizeof(sa2));
	sa2.len = 2;            /* 16 bytes / 8 */
	sa2.exttype = 19;       /* SADB_X_EXT_SA2 */
	sa2.mode = 1;           /* IPSEC_MODE_TRANSPORT */
	sa2.seq = 0;
	sa2.reqid = 0;
	memcpy(buf + off, &sa2, sizeof(sa2));
	off += sizeof(sa2);
	off = ims_pfk_put_addr(buf, off, 5, src, sport, 0);
	off = ims_pfk_put_addr(buf, off, 6, dst, dport, 0);
	bzero(&ke, sizeof(ke));
	ke.len = 1;             /* empty encrypt key extension, 8 bytes / 8 */
	ke.exttype = 9;         /* SADB_EXT_KEY_ENCRYPT */
	ke.bits = 0;
	memcpy(buf + off, &ke, sizeof(ke));
	off += sizeof(ke);
	bzero(&ka, sizeof(ka));
	ka.len = 4;             /* 8-byte header + 20-byte key + 4 pad = 32 */
	ka.exttype = 8;         /* SADB_EXT_KEY_AUTH */
	ka.bits = 160;          /* IK || 0000, see comment above */
	memcpy(buf + off, &ka, sizeof(ka));
	off += sizeof(ka);
	bzero(ikpad, sizeof(ikpad));
	memcpy(ikpad, cp.ims_ik, 16);
	memcpy(buf + off, ikpad, 20);
	bzero(ikpad, sizeof(ikpad));
	off += 20 + 4;
	if (off != 168) {
		return -1;
	}
	ack = ims_pfk_xchg(buf, off);
	bzero(buf, 32);
	return ack;
}

static int
ims_pfk_spd_add(uint8_t dir, const uint8_t *src, uint16_t sport, const uint8_t *dst, uint16_t dport)
{
	static uint8_t buf[256];
	static uint32_t seq = 0x200;
	struct ims_pfk_msg m;
	struct ims_pfk_policy p;
	struct ims_pfk_req r;
	size_t off = 0;
	int ack;

	bzero(buf, sizeof(buf));
	bzero(&m, sizeof(m));
	m.version = 2;
	m.type = 14;            /* SADB_X_SPDADD */
	m.satype = 0;           /* SADB_SATYPE_UNSPEC */
	m.len = 15;             /* 120 bytes / 8 */
	m.seq = ++seq;
	memcpy(buf + off, &m, sizeof(m));
	off += sizeof(m);
	bzero(&p, sizeof(p));
	p.len = 3;              /* 16-byte policy + 8-byte request = 24 / 8 */
	p.exttype = 18;         /* SADB_X_EXT_POLICY */
	p.type = 2;             /* IPSEC_POLICY_IPSEC */
	p.dir = dir;            /* 1 inbound / 2 outbound */
	memcpy(buf + off, &p, sizeof(p));
	off += sizeof(p);
	bzero(&r, sizeof(r));
	r.len = (uint16_t)sizeof(r);
	r.proto = 50;           /* IPPROTO_ESP */
	r.mode = 1;             /* IPSEC_MODE_TRANSPORT */
	r.level = 2;            /* IPSEC_LEVEL_REQUIRE */
	r.reqid = 0;
	memcpy(buf + off, &r, sizeof(r));
	off += sizeof(r);
	off = ims_pfk_put_addr(buf, off, 5, src, sport, 255);  /* IPSEC_ULPROTO_ANY (XNU ipsec.h) */
	off = ims_pfk_put_addr(buf, off, 6, dst, dport, 255);
	if (off != 120) {
		return -1;
	}
	ack = ims_pfk_xchg(buf, off);
	return ack;
}

static int
ims_pfk_install(void)
{
	int ack;

	/* Outbound SA: UE port-c 5070 -> P-CSCF port-s; SPI = Security-Server spi-s. */
	ack = ims_pfk_sa_add(cp.ims_srv_spi_s, cp.ims_ip6, 5070, cp.ims_pcscf6[0], cp.ims_srv_port_s);
	if (ack != 0) {
		return -1;
	}
	/* Inbound SA: P-CSCF port-c -> UE port-s 5071; SPI = our Security-Client spi-s (10753 = 0x2a01). */
	ack = ims_pfk_sa_add(0x2a01u, cp.ims_pcscf6[0], cp.ims_srv_port_c, cp.ims_ip6, 5071);
	if (ack != 0) {
		return -1;
	}
	ack = ims_pfk_spd_add(2, cp.ims_ip6, 5070, cp.ims_pcscf6[0], cp.ims_srv_port_s);
	if (ack != 0) {
		return -1;
	}
	ack = ims_pfk_spd_add(1, cp.ims_pcscf6[0], cp.ims_srv_port_c, cp.ims_ip6, 5071);
	if (ack != 0) {
		return -1;
	}
	return 0;
}

static errno_t
ims_auth_rx_open(void)
{
	socket_t so = NULL;
	struct sockaddr_in6 local;
	errno_t e;

	if (ims_rx_so != NULL) {
		return 0;
	}
	e = sock_socket(PF_INET6, SOCK_DGRAM, 0, NULL, NULL, &so);
	if (e != 0) {
		return e;
	}
	bzero(&local, sizeof(local));
	local.sin6_len = sizeof(local);
	local.sin6_family = AF_INET6;
	local.sin6_port = htons(5071);
	memcpy(&local.sin6_addr, cp.ims_ip6, 16);
	e = sock_bind(so, (struct sockaddr *)(void *)&local);
	if (e != 0) {
		sock_close(so);
		return e;
	}
	ims_rx_so = so;
	return 0;
}

static void
ims_auth_rx_close(void)
{
	if (ims_rx_so != NULL) {
		sock_close(ims_rx_so);
		ims_rx_so = NULL;
	}
}

/* Bounded header/base64 parsing for the 401 challenge nonce (RAND||AUTN). */
static uint32_t
ims_parse_expires(const uint8_t *b, size_t n)
{
	static const char key[] = "expires=";
	size_t i;

	for (i = 0; i + sizeof(key) - 1 <= n; i++) {
		size_t k;
		bool match = true;
		uint32_t v = 0;

		for (k = 0; k < sizeof(key) - 1; k++) {
			uint8_t c = b[i + k];

			if (c >= 'A' && c <= 'Z') {
				c = (uint8_t)(c - 'A' + 'a');
			}
			if (c != (uint8_t)key[k]) {
				match = false;
				break;
			}
		}
		if (!match) {
			continue;
		}
		i += sizeof(key) - 1;
		while (i < n && b[i] >= '0' && b[i] <= '9') {
			v = v * 10 + (uint32_t)(b[i] - '0');
			if (v > 1000000u) {
				return 0;
			}
			i++;
		}
		return (v >= 60 && v <= 86400) ? v : 0;
	}
	return 0;
}

static bool
ims_hdr_copy(const uint8_t *b, size_t n, const char *name, char *out, size_t cap)
{
	size_t nlen = strlen(name), pos = 0;

	if (out == NULL || cap == 0) {
		return false;
	}
	out[0] = 0;
	while (pos < n) {
		size_t end = pos;

		while (end < n && b[end] != '\r' && b[end] != '\n') {
			end++;
		}
		if (end > pos) {
			size_t ll = end - pos;

			if (ll > nlen && b[pos + nlen] == ':') {
				bool match = true;

				for (size_t k = 0; k < nlen; k++) {
					uint8_t c = b[pos + k];

					if (c >= 'A' && c <= 'Z') {
						c = (uint8_t)(c - 'A' + 'a');
					}
					if (c != (uint8_t)name[k]) {
						match = false;
						break;
					}
				}
				if (match) {
					size_t v = pos + nlen + 1, c;

					while (v < end && (b[v] == ' ' || b[v] == '\t')) {
						v++;
					}
					c = end - v;
					if (c >= cap) {
						c = cap - 1;
					}
					memcpy(out, b + v, c);
					out[c] = 0;
					return true;
				}
			}
		}
		pos = end;
		while (pos < n && (b[pos] == '\r' || b[pos] == '\n')) {
			pos++;
		}
	}
	return false;
}

static bool
ims_first_uri(const char *v, char *out, size_t cap)
{
	const char *a = strchr(v, '<'), *b;
	size_t c;

	if (a == NULL) {
		a = v;
		b = strchr(a, ',');
		c = b != NULL ? (size_t)(b - a) : strlen(a);
	} else {
		b = strchr(a + 1, '>');
		if (b == NULL) {
			return false;
		}
		a++;
		c = (size_t)(b - a);
	}
	while (c > 0 && (*a == ' ' || *a == '\t')) {
		a++;
		c--;
	}
	while (c > 0 && (a[c - 1] == ' ' || a[c - 1] == '\t')) {
		c--;
	}
	if (c == 0 || c >= cap) {
		return false;
	}
	memcpy(out, a, c);
	out[c] = 0;
	return true;
}

static void
ims_save_reg_hdrs(const uint8_t *b, size_t n)
{
	char v[384], uri[160];

	if (ims_hdr_copy(b, n, "service-route", v, sizeof(v)) && v[0] != 0) {
		strlcpy(cp.ims_service_route, v, sizeof(cp.ims_service_route));
	}
	if (ims_hdr_copy(b, n, "p-associated-uri", v, sizeof(v)) && v[0] != 0) {
		if (ims_first_uri(v, uri, sizeof(uri))) {
			strlcpy(cp.ims_public_impu, uri, sizeof(cp.ims_public_impu));
		}
	}
}

static bool
ims_smsc_uri(const uint8_t *p, size_t n, char *out, size_t cap)
{
	size_t k = 5;

	if (p == NULL || out == NULL || n < 3 || n > 12 || p[0] != n - 1 || p[1] != 0x91 || cap < 5) {
		return false;
	}
	memcpy(out, "tel:+", 5);
	for (size_t i = 2; i < n; i++) {
		for (unsigned half = 0; half < 2; half++) {
			unsigned d = (p[i] >> (4 * half)) & 15;

			if (d == 15 && i == n - 1 && half == 1) {
				continue;
			}
			if (d > 9 || k + 1 >= cap || k >= 20) {
				return false;
			}
			out[k++] = (char)('0' + d);
		}
	}
	if (k == 5 || k >= cap) {
		return false;
	}
	out[k] = 0;
	return true;
}

static const char *
ims_find(const char *s, const char *needle)
{
	size_t n = strlen(needle);

	if (n == 0) {
		return s;
	}
	for (; *s != 0; s++) {
		if (memcmp(s, needle, n) == 0) {
			return s;
		}
	}
	return NULL;
}

static bool
ims_wa_param(const char *wa, const char *key, char *out, size_t cap)
{
	const char *p = ims_find(wa, key);
	size_t o = 0;
	bool q;

	if (p == NULL || cap == 0) {
		return false;
	}
	p += strlen(key);
	while (*p == ' ' || *p == '\t') {
		p++;
	}
	q = (*p == '"');
	if (q) {
		p++;
	}
	while (*p != 0 && o + 1 < cap) {
		if (q) {
			if (*p == '"') {
				break;
			}
		} else if (*p == ',' || *p == ';' || *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
			break;
		}
		out[o++] = *p++;
	}
	out[o] = 0;
	if (q && *p != '"') {
		return false;
	}
	return o != 0;
}

static bool
ims_dec_u32(const char *s, uint32_t *out)
{
	uint32_t v = 0;

	if (s == NULL || *s < '0' || *s > '9') {
		return false;
	}
	for (; *s >= '0' && *s <= '9'; s++) {
		if (v > 429496729u) {
			return false;
		}
		v = v * 10 + (uint32_t)(*s - '0');
	}
	*out = v;
	return true;
}

static int
ims_b64_val(uint8_t c)
{
	if (c >= 'A' && c <= 'Z') {
		return c - 'A';
	}
	if (c >= 'a' && c <= 'z') {
		return c - 'a' + 26;
	}
	if (c >= '0' && c <= '9') {
		return c - '0' + 52;
	}
	if (c == '+') {
		return 62;
	}
	if (c == '/') {
		return 63;
	}
	return -1;
}

static size_t
ims_b64_decode(const char *in, uint8_t *out, size_t cap)
{
	size_t o = 0;
	uint32_t acc = 0;
	int bits = 0;

	for (; *in != 0; in++) {
		int v;

		if (*in == '=') {
			break;
		}
		v = ims_b64_val((uint8_t)*in);
		if (v < 0) {
			return 0;
		}
		acc = (acc << 6) | (uint32_t)v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (o >= cap) {
				return 0;
			}
			out[o++] = (uint8_t)((acc >> bits) & 0xff);
		}
	}
	return o;
}

/* the modem's thread: the IMS interface's packets into the data ring tagged with the CID-2 channel */
static void
ims_drain(void)
{
	static uint8_t b[DATA_MAX];
	static unsigned rtp_logged;

	for (;;) {
		uint16_t n, sport = 0, dport = 0;
		bool rtp_like = false, ok = false;

		lck_mtx_lock(&pdp_lock);
		if (imsp.head == imsp.tail) {
			lck_mtx_unlock(&pdp_lock);
			return;
		}
		n = imsp.len[imsp.head];
		memcpy(b, imsp.pkt[imsp.head], n);
		imsp.head = (uint16_t)((imsp.head + 1) % PDP_QUEUE);
		lck_mtx_unlock(&pdp_lock);
		if (n >= 44 && (b[0] >> 4) == 6 && b[6] == 17) {
			sport = (uint16_t)(((uint16_t)b[40] << 8) | b[41]);
			dport = (uint16_t)(((uint16_t)b[42] << 8) | b[43]);
			if (dport != 5070 && dport != 5060 && dport != cp.ims_srv_port_s) {
				rtp_like = true;
			}
		}
		if ((b[0] >> 4) == 6) {
			ok = ring_send(RING_DATA, b, n, true, (CH_PDP0 + IMS_CID - 1u) << 16);
		}
		if (!ok) {
			imsp.dropped_out++;
		} else {
			imsp.out++;
			imsp.out_bytes += n;
		}
		if (rtp_like && rtp_logged < 8) {
			rtp_logged++;
			say("[gl960-diag] cp: ims_drain out n=%u sport=%u dport=%u ok=%d\n", (unsigned)n,
			    (unsigned)sport, (unsigned)dport, ok ? 1 : 0);
		}
		bzero(b, n);
	}
}

/* down: a CID-2 packet to the IMS interface */
static void
ims_input(const uint8_t *p, uint32_t n)
{
	struct ifnet_stat_increment_param st;
	unsigned int chunks = 1;
	mbuf_t m = NULL;

	if (imsp.ifp == NULL || n == 0 || n > DATA_MAX ||
	    mbuf_allocpacket(MBUF_DONTWAIT, n, &chunks, &m) != 0) {
		imsp.dropped_in++;
		return;
	}
	if (mbuf_copyback(m, 0, n, p, MBUF_DONTWAIT) != 0) {
		mbuf_freem(m);
		imsp.dropped_in++;
		return;
	}
	mbuf_pkthdr_setrcvif(m, imsp.ifp);
	mbuf_pkthdr_setheader(m, mbuf_data(m));
	bzero(&st, sizeof(st));
	st.packets_in = 1;
	st.bytes_in = n;
	imsp.in++;
	imsp.in_bytes += n;
	if (!cp.ims_challenge && n >= 48 && p[6] == 17) {
		const uint8_t *u = p + 40;
		uint32_t ulen = (uint32_t)u[4] << 8 | u[5];

		if (ulen >= 8 && 40u + ulen <= n) {
			const uint8_t *pl = p + 48;
			uint32_t plen = ulen - 8;

			if (plen >= 12 && memcmp(pl, "SIP/2.0 ", 8) == 0) {
				char wa[240] = "", sec[320] = "";
				size_t pos = 0;

				while (pos < plen) {
					size_t end = pos;

					while (end < plen && pl[end] != '\r' && pl[end] != '\n') {
						end++;
					}
					if (end > pos) {
						size_t ll = end - pos;

						if (ll >= 15 && memcmp(pl + pos, "Security-Server", 15) == 0) {
							size_t c = ll < sizeof(sec) - 1 ? ll : sizeof(sec) - 1;

							for (size_t k = 0; k < c; k++) {
								uint8_t ch = pl[pos + k];

								sec[k] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '.';
							}
							sec[c] = 0;
						} else if (ll >= 16 && memcmp(pl + pos, "WWW-Authenticate", 16) == 0) {
							size_t c = ll < sizeof(wa) - 1 ? ll : sizeof(wa) - 1;

							for (size_t k = 0; k < c; k++) {
								uint8_t ch = pl[pos + k];

								wa[k] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '.';
							}
							wa[c] = 0;
						}
					}
					pos = end;
					while (pos < plen && (pl[pos] == '\r' || pl[pos] == '\n')) {
						pos++;
					}
				}
				if (wa[0] != 0 && sec[0] != 0) {
					bool rok = ims_wa_param(wa, "realm=", cp.ims_realm, sizeof(cp.ims_realm));
					bool nok = ims_wa_param(wa, "nonce=", cp.ims_nonce, sizeof(cp.ims_nonce));
					bool aok = ims_wa_param(wa, "algorithm=", cp.ims_alg, sizeof(cp.ims_alg));
					const char *sv = sec;
					char vtmp[24];
					uint32_t v1 = 0, v2 = 0, v3 = 0, v4 = 0;
					bool sok;

					if (memcmp(sv, "Security-Server: ", 17) == 0) {
						sv += 17;
					}
					strlcpy(cp.ims_sec_server, sv, sizeof(cp.ims_sec_server));
					sok = ims_wa_param(sec, "spi-c=", vtmp, sizeof(vtmp)) && ims_dec_u32(vtmp, &v1) &&
					    ims_wa_param(sec, "spi-s=", vtmp, sizeof(vtmp)) && ims_dec_u32(vtmp, &v2) &&
					    ims_wa_param(sec, "port-c=", vtmp, sizeof(vtmp)) && ims_dec_u32(vtmp, &v3) &&
					    ims_wa_param(sec, "port-s=", vtmp, sizeof(vtmp)) && ims_dec_u32(vtmp, &v4);
					if (rok && nok && aok && cp.ims_sec_server[0] != 0 && sok && v2 != 0 && v4 != 0 &&
					    v4 <= 65535) {
						cp.ims_srv_spi_c = v1;
						cp.ims_srv_spi_s = v2;
						cp.ims_srv_port_c = (uint16_t)(v3 <= 65535 ? v3 : 0);
						cp.ims_srv_port_s = (uint16_t)v4;
						cp.ims_challenge = true;
					}
				}
			}
		}
	}
	ifnet_input(imsp.ifp, m, &st);
}
#endif

static errno_t
pdp_demux(__unused ifnet_t ifp, __unused mbuf_t m, __unused char *frame_header, protocol_family_t *protocol)
{
#if CP_S5000AP
	/* raw IP frames: IPv6 is delivered to inet6 when the bearer has an IPv6 address */
	const uint8_t *p = m != NULL ? mbuf_data(m) : NULL;

	*protocol = (p != NULL && (p[0] >> 4) == 6) ? PF_INET6 : PF_INET;
#else
	*protocol = PF_INET;
#endif
	return 0;
}

static errno_t
pdp_add_proto(__unused ifnet_t ifp, protocol_family_t protocol, __unused const struct ifnet_demux_desc *d,
    __unused u_int32_t n)
{
#if CP_S5000AP
	return (protocol == PF_INET || protocol == PF_INET6) ? 0 : ENOPROTOOPT;
#else
	return protocol == PF_INET ? 0 : ENOPROTOOPT;
#endif
}

static errno_t
pdp_del_proto(__unused ifnet_t ifp, __unused protocol_family_t protocol)
{
	return 0;
}

static errno_t
pdp_ioctl(ifnet_t ifp, u_long command, __unused void *data)
{
	switch (command) {
	case SIOCSIFADDR:
	case SIOCAIFADDR:
	case SIOCSIFDSTADDR:
		ifnet_set_flags(ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
		return 0;
	case SIOCSIFFLAGS:
		ifnet_set_flags(ifp, (ifnet_flags(ifp) & IFF_UP) ? IFF_RUNNING : 0, IFF_RUNNING);
		return 0;
	case SIOCADDMULTI:
	case SIOCDELMULTI:
		return 0;
	default:
		return EOPNOTSUPP;
	}
}

static errno_t
pdp_proto_input(__unused ifnet_t ifp, protocol_family_t protocol, mbuf_t m, __unused char *header)
{
	if (proto_input(protocol, m) != 0) {
		mbuf_freem(m);
	}
	return 0;
}

static errno_t
pdp_proto_pre_output(__unused ifnet_t ifp, protocol_family_t protocol, __unused mbuf_t *m,
    __unused const struct sockaddr *dest, __unused void *route, char *frame_type, __unused char *link_layer_dest)
{
	*(protocol_family_t *)(void *)frame_type = protocol;
	return 0;
}

#if CP_S5000AP
/* PF_INET6's plumber for a cellular interface: inet6's SIOCPROTOATTACH_IN6/SIOCAIFADDR_IN6 look this up by
 * interface family; without it proto_plumb answers ENXIO and the IPv6 address cannot be added. */
static errno_t
pdp_plumb_inet6(ifnet_t ifp, protocol_family_t protocol)
{
	struct ifnet_attach_proto_param proto;

	bzero(&proto, sizeof(proto));
	proto.input = pdp_proto_input;
	proto.pre_output = pdp_proto_pre_output;
	return ifnet_attach_protocol(ifp, protocol, &proto);
}
#endif

/* pdp_ip0 made and attached once, the context's address put on it, a default route if asked and there is none */
static void
pdp_attach(void)
{
	struct ifnet_init_eparams init = {
		.ver = IFNET_INIT_CURRENT_VERSION,
		.len = sizeof(init),
		.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO,
		.uniqueid = "hakios-pdp0",
		.uniqueid_len = 11,
		.name = "pdp_ip",
		.unit = 0,
		.family = IFNET_FAMILY_CELLULAR,
		/* Raw-IP point-to-point bearer: IFT_CELLULAR makes XNU's nd6_need_cache() return 1, so every unicast
		 * IPv6 packet to the fe80::1 gateway is held for neighbor discovery (NS to a multicast address, no NA
		 * from the CP): the packet never reaches pdp_output. IFT_OTHER skips the neighbor cache; the family
		 * stays IFNET_FAMILY_CELLULAR for the IPv6 plumber. */
		.type = IFT_OTHER,
		.output = pdp_output,
		.demux = pdp_demux,
		.add_proto = pdp_add_proto,
		.del_proto = pdp_del_proto,
		.ioctl = pdp_ioctl,
	};
	struct ifnet_attach_proto_param proto;
	struct in_aliasreq ifra;
	socket_t so = NULL;
	ifnet_t ifp = NULL;
	errno_t e;

#if CP_S5000AP
	if (!pdp.plumber) {
		pdp.plumber = true;
		(void)proto_register_plumber(PF_INET6, IFNET_FAMILY_CELLULAR, pdp_plumb_inet6, NULL);
	}
#endif
	if (pdp.ifp == NULL) {
		if ((e = ifnet_allocate_extended(&init, &ifp)) != 0) {
			cp.if_on = 0;
			return;
		}
		ifnet_set_mtu(ifp, PDP_MTU);
		ifnet_set_flags(ifp, IFF_POINTOPOINT | IFF_MULTICAST | IFF_NOARP, 0xffff);
		ifnet_set_hdrlen(ifp, 0);
		ifnet_set_addrlen(ifp, 0);
		ifnet_set_baudrate(ifp, 50 * 1000 * 1000);
		if ((e = ifnet_attach(ifp, NULL)) != 0) {
			ifnet_release(ifp);
			cp.if_on = 0;
			return;
		}
		bzero(&proto, sizeof(proto));
		proto.input = pdp_proto_input;
		proto.pre_output = pdp_proto_pre_output;
		(void)ifnet_attach_protocol(ifp, PF_INET, &proto);
		pdp.ifp = ifp;
		ifnet_set_flags(ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
	}
	if (cp.have4 && !pdp.addressed && sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so) == 0) {
		struct sockaddr_in *a = (struct sockaddr_in *)&ifra.ifra_addr;
		struct sockaddr_in *d = (struct sockaddr_in *)&ifra.ifra_broadaddr;
		struct sockaddr_in *m = (struct sockaddr_in *)&ifra.ifra_mask;

		bzero(&ifra, sizeof(ifra));
		strlcpy(ifra.ifra_name, "pdp_ip0", sizeof(ifra.ifra_name));
		a->sin_len = d->sin_len = m->sin_len = sizeof(struct sockaddr_in);
		a->sin_family = d->sin_family = m->sin_family = AF_INET;
		memcpy(&a->sin_addr, cp.ip4, 4);
		memcpy(&d->sin_addr, cp.ip4, 4);        /* point to point: the peer as the CP gives it, its own address */
		m->sin_addr.s_addr = 0xffffffffu;
		e = sock_ioctl(so, SIOCAIFADDR, &ifra);
		pdp.addressed = e == 0;
		sock_close(so);
		so = NULL;
	}
	if (pdp.addressed && cp.route_on && !pdp.routed && sock_socket(PF_ROUTE, SOCK_RAW, AF_INET, NULL, NULL, &so) == 0) {
		struct {
			struct rt_msghdr h;
			struct sockaddr_in dst;
			struct sockaddr_dl gw;
			struct sockaddr_in mask;
		} msg;
		struct iovec iov = { &msg, sizeof(msg) };
		struct msghdr mh;
		size_t sent = 0;

		bzero(&msg, sizeof(msg));
		msg.h.rtm_msglen = sizeof(msg);
		msg.h.rtm_version = RTM_VERSION;
		msg.h.rtm_type = RTM_ADD;
		msg.h.rtm_flags = RTF_UP | RTF_STATIC;
		msg.h.rtm_addrs = RTA_DST | RTA_GATEWAY | RTA_NETMASK;
		msg.h.rtm_seq = 1;
		msg.dst.sin_len = msg.mask.sin_len = sizeof(struct sockaddr_in);
		msg.dst.sin_family = msg.mask.sin_family = AF_INET;
		msg.gw.sdl_len = sizeof(msg.gw);
		msg.gw.sdl_family = AF_LINK;
		msg.gw.sdl_index = (u_short)ifnet_index(pdp.ifp);
		msg.gw.sdl_type = IFT_CELLULAR;
		bzero(&mh, sizeof(mh));
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		e = sock_send(so, &mh, 0, &sent);
		pdp.routed = e == 0;
		sock_close(so);
		so = NULL;
	}
#if CP_S5000AP
	/* The S5000AP's LTE bearer can be IPv6-only (flags 0x40): attach inet6 like the XNU tests do (proto attach,
	 * no DAD on a point-to-point bearer, link-local), then add the context's global IPv6 address as a /64. */
	if (cp.have6 && !pdp.addressed6 && sock_socket(PF_INET6, SOCK_DGRAM, 0, NULL, NULL, &so) == 0) {
		struct in6_aliasreq ifra6, proto6;
		struct in6_ndireq nd;
		struct sockaddr_in6 *a6 = &ifra6.ifra_addr;
		struct sockaddr_in6 *m6 = &ifra6.ifra_prefixmask;
		errno_t plumb;

		bzero(&proto6, sizeof(proto6));
		strlcpy(proto6.ifra_name, "pdp_ip0", sizeof(proto6.ifra_name));
		plumb = sock_ioctl(so, SIOCPROTOATTACH_IN6, &proto6);
		if (plumb == EEXIST) {
			plumb = 0;
		}
		if (plumb == 0) {
			bzero(&nd, sizeof(nd));
			strlcpy(nd.ifname, "pdp_ip0", sizeof(nd.ifname));
			if (sock_ioctl(so, SIOCGIFINFO_IN6, &nd) == 0) {
				nd.ndi.flags &= ~(uint32_t)ND6_IFF_DAD;
				(void)sock_ioctl(so, SIOCSIFINFO_FLAGS, &nd);
			}
			(void)sock_ioctl(so, SIOCLL_START, &proto6);
			bzero(&ifra6, sizeof(ifra6));
			strlcpy(ifra6.ifra_name, "pdp_ip0", sizeof(ifra6.ifra_name));
			a6->sin6_len = m6->sin6_len = sizeof(struct sockaddr_in6);
			a6->sin6_family = m6->sin6_family = AF_INET6;
			memcpy(&a6->sin6_addr, cp.ip6, sizeof(cp.ip6));
			memset(&m6->sin6_addr, 0xff, 8);        /* the LTE address is a /64 */
			ifra6.ifra_lifetime.ia6t_vltime = ND6_INFINITE_LIFETIME;
			ifra6.ifra_lifetime.ia6t_pltime = ND6_INFINITE_LIFETIME;
			e = sock_ioctl(so, SIOCAIFADDR_IN6, &ifra6);
			if (e == 0) {
				pdp.addressed6 = true;
			}
		}
		sock_close(so);
		so = NULL;
	}
#endif
#if CP_S5000AP
	/*
	 * the S5000AP's IPv6-only context (the CP gives no IPv4 address, while the official Android
	 * gets IPv4+IPv6 on the same SIM/network). iOS can still carry IPv4 over it with its own CLAT46 (RFC 6877 /
	 * RFC 6146; XNU dlil_clat46()/dlil_clat64()): IPv4 sockets use 192.0.0.2/32 on pdp_ip0; dlil translates their
	 * packets to IPv6 to 64:ff9b::<v4> from a CLAT46 address in the context's /64, sent up the data ring, and
	 * translates the replies addressed to that CLAT46 address back to 192.0.0.2. The XNU pieces are enabled the
	 * way IPMonitor's CLAT setup does it: the NAT64 prefix (SIOCSIFNAT64PREFIX; XNU's prefix_len is in bytes, 12
	 * for /96), an IN6_IFF_CLAT46 address, IFEF_CLAT46 (SIOCCLAT46_START; it only sets the interface flag when
	 * there is no autoconf prefix), the CLAT IPv4 address and an IPv4 default route through pdp_ip0.
	 */
	if (cp.have6 && pdp.addressed6 && !pdp.clat) {
		struct if_nat64req {
			char ifnat64_name[IFNAMSIZ];
			struct {
				struct in6_addr ipv6_prefix;
				uint32_t prefix_len;
			} ifnat64_prefixes[4];
		} nr;
		struct in6_aliasreq clat6;
		struct in6_ifreq creq;
		struct in_aliasreq clat4;
		socket_t so6 = NULL;
		errno_t ep = -1, ec = -1, ef = -1, e4 = -1, er = -1;

		if (sock_socket(PF_INET6, SOCK_DGRAM, 0, NULL, NULL, &so6) == 0) {
			bzero(&nr, sizeof(nr));
			strlcpy(nr.ifnat64_name, "pdp_ip0", sizeof(nr.ifnat64_name));
			nr.ifnat64_prefixes[0].ipv6_prefix.s6_addr[0] = 0x00;
			nr.ifnat64_prefixes[0].ipv6_prefix.s6_addr[1] = 0x64;
			nr.ifnat64_prefixes[0].ipv6_prefix.s6_addr[2] = 0xff;
			nr.ifnat64_prefixes[0].ipv6_prefix.s6_addr[3] = 0x9b;
			nr.ifnat64_prefixes[0].prefix_len = 12;         /* 96 bits (bytes, as ifnet_set_nat64prefix expects) */
			ep = sock_ioctl(so6, SIOCSIFNAT64PREFIX, &nr);
			if (ep == 0) {
				/* the CLAT46 IPv6 address: the context's /64 prefix + ::192.0.0.2 */
				bzero(&clat6, sizeof(clat6));
				strlcpy(clat6.ifra_name, "pdp_ip0", sizeof(clat6.ifra_name));
				clat6.ifra_addr.sin6_len = clat6.ifra_prefixmask.sin6_len = sizeof(struct sockaddr_in6);
				clat6.ifra_addr.sin6_family = clat6.ifra_prefixmask.sin6_family = AF_INET6;
				memcpy(&clat6.ifra_addr.sin6_addr, cp.ip6, 8);
				clat6.ifra_addr.sin6_addr.s6_addr[12] = 0xc0;
				clat6.ifra_addr.sin6_addr.s6_addr[15] = 0x02;
				memset(&clat6.ifra_prefixmask.sin6_addr, 0xff, sizeof(struct in6_addr));
				clat6.ifra_lifetime.ia6t_vltime = ND6_INFINITE_LIFETIME;
				clat6.ifra_lifetime.ia6t_pltime = ND6_INFINITE_LIFETIME;
				clat6.ifra_flags = IN6_IFF_CLAT46 | IN6_IFF_NODAD;
				ec = sock_ioctl(so6, SIOCAIFADDR_IN6, &clat6);
				if (ec == 0) {
					bzero(&creq, sizeof(creq));
					strlcpy(creq.ifr_name, "pdp_ip0", sizeof(creq.ifr_name));
					ef = sock_ioctl(so6, SIOCCLAT46_START, &creq);
				}
			}
			sock_close(so6);
			so6 = NULL;
		}
		if (ep == 0 && ec == 0 && ef == 0) {
			socket_t so4 = NULL;

			if (sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so4) == 0) {
				struct sockaddr_in *a = (struct sockaddr_in *)&clat4.ifra_addr;
				struct sockaddr_in *d = (struct sockaddr_in *)&clat4.ifra_broadaddr;
				struct sockaddr_in *m = (struct sockaddr_in *)&clat4.ifra_mask;
				static const uint8_t clat4_addr[4] = { 192, 0, 0, 2 };

				bzero(&clat4, sizeof(clat4));
				strlcpy(clat4.ifra_name, "pdp_ip0", sizeof(clat4.ifra_name));
				a->sin_len = d->sin_len = m->sin_len = sizeof(struct sockaddr_in);
				a->sin_family = d->sin_family = m->sin_family = AF_INET;
				memcpy(&a->sin_addr, clat4_addr, 4);
				memcpy(&d->sin_addr, clat4_addr, 4);
				m->sin_addr.s_addr = 0xffffffffu;
				e4 = sock_ioctl(so4, SIOCAIFADDR, &clat4);
				sock_close(so4);
				so4 = NULL;
			}
		}
		if (e4 == 0 && !pdp.routed) {
			socket_t sor = NULL;

			if (sock_socket(PF_ROUTE, SOCK_RAW, AF_INET, NULL, NULL, &sor) == 0) {
				struct {
					struct rt_msghdr h;
					struct sockaddr_in dst;
					struct sockaddr_dl gw;
					struct sockaddr_in mask;
				} msg;
				struct iovec iov = { &msg, sizeof(msg) };
				struct msghdr mh;
				size_t sent = 0;

				bzero(&msg, sizeof(msg));
				msg.h.rtm_msglen = sizeof(msg);
				msg.h.rtm_version = RTM_VERSION;
				msg.h.rtm_type = RTM_ADD;
				msg.h.rtm_flags = RTF_UP | RTF_STATIC;
				msg.h.rtm_addrs = RTA_DST | RTA_GATEWAY | RTA_NETMASK;
				msg.h.rtm_seq = 1;
				msg.dst.sin_len = msg.mask.sin_len = sizeof(struct sockaddr_in);
				msg.dst.sin_family = msg.mask.sin_family = AF_INET;
				msg.gw.sdl_len = sizeof(msg.gw);
				msg.gw.sdl_family = AF_LINK;
				msg.gw.sdl_index = (u_short)ifnet_index(pdp.ifp);
				msg.gw.sdl_type = IFT_CELLULAR;
				bzero(&mh, sizeof(mh));
				mh.msg_iov = &iov;
				mh.msg_iovlen = 1;
				er = sock_send(sor, &mh, 0, &sent);
				if (er == 0) {
					pdp.routed = true;
				}
				sock_close(sor);
				sor = NULL;
			}
		}
		if (ep == 0 && ec == 0 && ef == 0 && e4 == 0) {
			pdp.clat = true;
		}
	}
#endif
}

/* kern.hakios.cp.info: the modem's state as one line for user space (scion-celld, the status bar's library):
 * registration, technology, bars, dBm, operator code, SIM status, phone state, data (1: pdp_ip0 up with its address),
 * bytes through pdp_ip0 this boot, the budget, and a counter that moves on every change. No identity in it. */
static int
cp_info_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char line[200];

	snprintf(line, sizeof(line), "stage=%u state=%u reg=%d tech=%d bars=%d dbm=%d oper=%s sim=%d phone=%d data=%d used=%llu "
	    "budget=%llu gen=%u", cp.stage, cp.state, cp.reg_state, cp.tech, cp.bars, cp.dbm, cp.oper[0] != 0 ? cp.oper : "-",
	    cp.sim_status, cp.phone_state, (pdp.addressed || pdp.addressed6) && cp.data_step == 3 ? 1 : 0, pdp.in_bytes + pdp.out_bytes,
	    (uint64_t)cp.if_kb * 1024, cp.gen);
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}

/* kern.hakios.cp.addr: "ADDRESS DNS1 DNS2" of the active context, root only (empty while there is none): what
 * scion-celld gives configd. Never logged. */
static int
cp_addr_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char line[64] = "";

	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (pdp.addressed && cp.have4 && cp.data_step == 3) {
		snprintf(line, sizeof(line), "%u.%u.%u.%u %u.%u.%u.%u %u.%u.%u.%u", cp.ip4[0], cp.ip4[1], cp.ip4[2], cp.ip4[3],
		    cp.dns4[0], cp.dns4[1], cp.dns4[2], cp.dns4[3], cp.dns4b[0], cp.dns4b[1], cp.dns4b[2], cp.dns4b[3]);
	} else if (pdp.clat && cp.data_step == 3) {
		/* gl911: the CP gave no IPv4 address, but CLAT46 put 192.0.0.2 on pdp_ip0: tell scion-celld (and configd/
		 * IPMonitor) that the service has IPv4 too, so iOS treats IPv4 as usable and sends IPv4 sockets through
		 * pdp_ip0 (no IPv4 DNS server exists: the context's DNS servers are the IPv6 ones in cp.addr6). */
		strlcpy(line, "192.0.0.2", sizeof(line));
	}
	int e = SYSCTL_OUT(req, line, strlen(line) + 1);
	bzero(line, sizeof(line));
	return e;
}

SYSCTL_PROC(_kern_hakios_cp, OID_AUTO, info, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, cp_info_sysctl, "A",
    "the modem's state for user space: registration, technology, bars, dBm, operator code, SIM, phone state, data");
SYSCTL_PROC(_kern_hakios_cp, OID_AUTO, addr, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, cp_addr_sysctl, "A",
    "the data context's address and DNS servers (root only; empty without one)");
#if CP_S5000AP
/* kern.hakios.cp.addr6: "IPV6 DNS61 DNS62" of the active context, root only (empty while there is none): what
 * scion-celld gives configd for an IPv6-only bearer. Never logged. */
static int
cp_addr6_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	struct in6_addr a6, d16, d26;
	char line[160] = "", a[64], d1[64], d2[64];

	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (pdp.addressed6 && cp.have6 && cp.data_step == 3) {
		memcpy(&a6, cp.ip6, sizeof(a6));
		memcpy(&d16, cp.dns6[0], sizeof(d16));
		memcpy(&d26, cp.dns6[1], sizeof(d26));
		strlcpy(a, ip6_sprintf(&a6), sizeof(a));
		strlcpy(d1, ip6_sprintf(&d16), sizeof(d1));
		strlcpy(d2, ip6_sprintf(&d26), sizeof(d2));
		snprintf(line, sizeof(line), "%s %s %s", a, d1, d2);
	}
	int e = SYSCTL_OUT(req, line, strlen(line) + 1);
	bzero(line, sizeof(line));
	bzero(a, sizeof(a));
	bzero(d1, sizeof(d1));
	bzero(d2, sizeof(d2));
	return e;
}
SYSCTL_PROC(_kern_hakios_cp, OID_AUTO, addr6, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, cp_addr6_sysctl, "A",
    "the data context's IPv6 address and DNS servers (root only; empty without one)");
#endif
/* gl964: the data path's two system switches, writable by telephonyd and SpringBoard */
SYSCTL_INT(_kern_hakios_cp, OID_AUTO, data_enable, CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &cp_data_enable, 0,
    "cellular data switch (1 on, 0: pdp_ip0 drops all traffic)");
SYSCTL_INT(_kern_hakios_cp, OID_AUTO, airplane, CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, &cp_airplane, 0,
    "airplane mode (1 on: pdp_ip0 and the IMS bearer drop all traffic)");
#if CP_S5000AP
/*
 * kern.hakios.cellular_*: the names the status bar hook (userland/src/inject_sb.c) and telephonyd
 * read from the redwood modem driver (hakios.mpss.c). Published once the S5000AP is registered;
 * its wire RAT 33 (LTE) is reported as 8, the QMI radio number the status bar and telephonyd expect.
 */
static int cellular_up, cellular_registered, cellular_bars, cellular_dbm, cellular_radio, cellular_sim;
static char cellular_operator[40], cellular_plmn[8];

SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_sim, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_sim, 0,
    "a SIM is ready in the modem (status 0x82 or 0x83)");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_plmn, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_plmn, 0,
    "the registered network's operator code, digits; empty when not registered");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_up, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_up, 0,
    "the modem runs and its network access service answers");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_registered, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_registered, 0,
    "registered with a network");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_bars, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_bars, 0, "signal, 0 to 4 bars");
SYSCTL_STRING(_kern_hakios, OID_AUTO, cellular_operator, CTLFLAG_RD | CTLFLAG_LOCKED, cellular_operator, 0,
    "the serving network: its name as the modem gives it; empty when none");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_dbm, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_dbm, 0, "signal, dBm; 0: none read");
SYSCTL_INT(_kern_hakios, OID_AUTO, cellular_radio, CTLFLAG_RD | CTLFLAG_LOCKED, &cellular_radio, 0,
    "the radio (QMI NAS): 4 GSM, 5 UMTS, 8 LTE, 12 NR");

/* S5000AP wire technology (Nuxel fmt_rx_rat) to the QMI NAS radio numbers the UI expects. */
static int
cellular_radio_from_tech(int tech)
{
	switch (tech) {
	case 33:                /* LTE */
		return 8;
	case 36:                /* NR */
		return 12;
	case 4: case 5: case 22: case 23: case 24:     /* UMTS, HSDPA, HSUPA, HSPA */
		return 5;
	case 1: case 2: case 3: /* GSM, GPRS, EDGE */
		return 4;
	default:
		return 0;
	}
}

static void
cellular_sync(void)
{
	bool reg = cp.normal_asked && cp.phone_state == 2 && cp.registered_ms != 0 &&
	    (cp.reg_state == 2 || cp.reg_state == 6);

	cellular_sim = (cp.sim_status == 0x82 || cp.sim_status == 0x83) ? 1 : 0;
	cellular_registered = reg ? 1 : 0;
	cellular_up = reg ? 1 : 0;
	cellular_bars = reg ? cp.bars : 0;
	cellular_dbm = (reg && cp.dbm < 0 && cp.dbm > -200) ? cp.dbm : 0;
	cellular_radio = reg ? cellular_radio_from_tech(cp.tech) : 0;
	if (reg) {
		strlcpy(cellular_plmn, cp.oper, sizeof(cellular_plmn));
		strlcpy(cellular_operator, cp.oper, sizeof(cellular_operator));
	} else {
		cellular_operator[0] = 0;
		cellular_plmn[0] = 0;
	}
}

static void
cellular_clear(void)
{
	cellular_up = cellular_registered = cellular_bars = cellular_dbm = cellular_radio = cellular_sim = 0;
	cellular_operator[0] = 0;
	cellular_plmn[0] = 0;
}
#endif


static void
data_received(uint8_t ch, const uint8_t *p, uint32_t n)
{
	uint32_t ihl, total, version = p[0] >> 4;

	(void)ch;

#if CP_S5000AP
	if (ch == (uint8_t)(CH_PDP0 + IMS_CID - 1u) && imsp.ifp != NULL) {
		if (version == 6 && n >= 40 && cp_airplane == 0) {
			ims_input(p, n);
		} else {
			imsp.dropped_in++;
		}
		return;
	}
#endif
	cp.data_packets++;
	cp.data_bytes += n;
	if (version == 6 && n >= 40) {
		cp.data_v6++;
#if CP_S5000AP
		if (pdp.ifp != NULL && cp.have6 && cp.data_step == 3) {
			pdp_input(p, n);
		}
#endif
		return;
	}

	ihl = (p[0] & 0xfu) * 4u;
	if (version != 4 || n < 20 || ihl < 20 || ihl > n) {
		cp.data_bad++;
		return;
	}
	total = (uint32_t)p[2] << 8 | p[3];
	if (total < ihl || total > n || ip_sum(p, ihl, 0) != 0) {
		cp.data_bad++;
		return;
	}
	if (pdp.ifp != NULL && cp.have4 && memcmp(p + 16, cp.ip4, 4) == 0) {
		pdp_input(p, total);            /* cp_if=1: to the stack (and still looked at below, for stage 7's own) */
	}
	if (!cp.have4 || memcmp(p + 16, cp.ip4, 4) != 0 || (p[6] & 0x3f) != 0 || p[7] != 0) {
		cp.data_other++;                /* not to our address, or a fragment */
		return;
	}
	if (p[9] == 1 && total >= ihl + 8) {
		const uint8_t *c = p + ihl;

		if (ip_sum(c, total - ihl, 0) != 0) {
			cp.data_bad++;
		} else if (c[0] == 0 && c[1] == 0 && memcmp(p + 12, cp.ping4, 4) == 0 && c[4] == (PING_ID >> 8) &&
		    c[5] == (PING_ID & 0xff) && c[6] == 0 && c[7] == 1 && cp.ping_sent_ms != 0 && cp.ping_ms == 0) {
			cp.ping_ms = MAX(now_ms() - cp.ping_sent_ms, 1);
		} else {
			cp.data_other++;
		}
	} else if (p[9] == 17 && total >= ihl + 8 + 12) {
		const uint8_t *u = p + ihl;
		uint32_t ulen = (uint32_t)u[4] << 8 | u[5];
		uint32_t pseudo = ((uint32_t)p[12] << 8 | p[13]) + ((uint32_t)p[14] << 8 | p[15]) + ((uint32_t)p[16] << 8 | p[17]) +
		    ((uint32_t)p[18] << 8 | p[19]) + 17u + ulen;

		if (ulen < 8 + 12 || ulen > total - ihl || ((u[6] | u[7]) != 0 && ip_sum(u, ulen, pseudo) != 0)) {
			cp.data_bad++;
		} else if (u[0] == 0 && u[1] == 53 && ((uint32_t)u[2] << 8 | u[3]) == cp.dns_port && memcmp(p + 12, cp.dns4, 4) == 0 &&
		    ((uint32_t)u[8] << 8 | u[9]) == cp.dns_id && (u[10] & 0x80) != 0 && cp.dns_sent_ms != 0 && cp.dns_ms == 0) {
			cp.dns_ms = MAX(now_ms() - cp.dns_sent_ms, 1);
			cp.dns_rcode = u[11] & 0xfu;
			cp.dns_answers = (uint32_t)u[14] << 8 | u[15];
		} else {
			cp.data_other++;
		}
	} else {
		cp.data_other++;
	}
}


/* what the CP put into the zero-copy slots */
static void
zc_receive(void)
{
	struct ring *r = &cp.dl[RING_DATA];
	uint16_t fill;
	uint32_t budget = 64;

	if (!zc_live() || r->len < 2 || r->size != 8 || cp.zc_pre >= r->len) {
		return;
	}
	fill = ipc_rd16(r->wp);
	if (fill >= r->len) {
		cp.data_bad++;                  /* a counter of the CP's outside the ring */
		return;
	}
	while (cp.zc_pre != fill && budget-- != 0) {
		static uint8_t packet[DATA_MAX];
		uint32_t word, n;
		uint64_t offset = 0;

		if (cp.zc_pre == cp.zc_alloc) {
			cp.data_bad++;          /* a slot filled that was never offered */
			break;
		}
		word = ipc_rd32(r->size_v + 4u * cp.zc_pre);
		n = word & 0xffff;
		memcpy(&offset, cp.ipc + r->buffers + (uint32_t)cp.zc_pre * 8u, 8);
		if (offset != zc_offset(cp.zc_pre) || n == 0 || n > DATA_MAX || n > ZMB_CELL - ZMB_HEADROOM) {
			cp.data_bad++;          /* the slot's offset is not the one given, or no packet's length */
		} else {
			memcpy(packet, zc_data(cp.zc_pre), n);
			data_received((uint8_t)(word >> 16), packet, n);
			bzero(packet, n);
		}
		cp.zc_pre = (uint16_t)((cp.zc_pre + 1u) % r->len);
	}
	zc_offer();
}

#if CP_S5000AP
/* what the CP put into its packet-processor ring (Samsung modem_v1 pktproc_pio_rx, link_rx_pktproc.c) */
static void
pktproc_receive(void)
{
	uint32_t fore, rear, budget = 64;

	if (cp.pktproc == NULL) {
		return;
	}
	fore = pkt_rd32(PKTPROC_GDESC_FORE);
	rear = pkt_rd32(PKTPROC_GDESC_REAR);
	cp.pkt_fore = fore;
	cp.pkt_rear = rear;
	if (fore >= PKTPROC_DESC_NUM || rear >= PKTPROC_DESC_NUM) {
		cp.pkt_bad++;
		return;
	}
	__builtin_arm_dsb(0xf);
	while (rear != fore && budget-- != 0) {
		static uint8_t packet[PKTPROC_MAX_LEN];
		uint32_t d = PKTPROC_DESC_OFF + rear * PKTPROC_DESC_SIZE;
		uint32_t data_addr = pkt_rd32(d + 0);
		uint32_t len = pkt_rd16(d + 16);
		uint32_t ch = pkt_rd8(d + 18);
		uint32_t off = (data_addr & ~PKTPROC_CP_BASE_MASK) - PKTPROC_DATA_CP_OFF;

		if (len == 0 || len > PKTPROC_MAX_LEN || ch == 0xff || off > PKTPROC_DATA_BYTES ||
		    len > PKTPROC_DATA_BYTES - off) {
			cp.pkt_bad++;
			cp.data_bad++;
		} else {
			memcpy(packet, cp.pktproc + PKTPROC_DATA_OFF + off, len);
			data_received((uint8_t)ch, packet, len);
			bzero(packet, len);
		}
		rear = (rear + 1u) % PKTPROC_DESC_NUM;
		cp.pkt_rear = rear;
		pkt_wr32(PKTPROC_GDESC_REAR, rear);
		__builtin_arm_dsb(0xf);
	}
}
#endif

/* one IPv4 packet of ours up through the data ring: the header made here, from the context's address */
static bool
data_send(uint8_t protocol, const uint8_t *to, const uint8_t *payload, uint32_t n)
{
	uint8_t packet[128];
	uint16_t sum;

	if (!cp.have4 || cp.data_step != 3 || n > sizeof(packet) - 20) {
		return false;
	}
	bzero(packet, 20);
	packet[0] = 0x45;
	packet[2] = (uint8_t)((20 + n) >> 8);
	packet[3] = (uint8_t)(20 + n);
	packet[4] = (uint8_t)(cp.dns_id >> 8);
	packet[5] = (uint8_t)(cp.dns_id + protocol);
	packet[6] = 0x40;               /* not to be fragmented */
	packet[8] = 64;
	packet[9] = protocol;
	memcpy(packet + 12, cp.ip4, 4);
	memcpy(packet + 16, to, 4);
	sum = ip_sum(packet, 20, 0);
	packet[10] = (uint8_t)(sum >> 8);
	packet[11] = (uint8_t)sum;
	memcpy(packet + 20, payload, n);
	if (!ring_send(RING_DATA, packet, 20 + n, true, (CH_PDP0 + DATA_CID - 1u) << 16)) {
		return false;
	}
	cp.data_up++;
	cp.data_up_bytes += 20 + n;
	return true;
}

static void
send_ping(void)
{
	uint8_t c[8 + 32];
	uint16_t sum;

	bzero(c, sizeof(c));
	c[0] = 8;                       /* echo request */
	c[4] = (uint8_t)(PING_ID >> 8);
	c[5] = (uint8_t)PING_ID;
	c[7] = 1;
	for (uint32_t i = 0; i < 32; i++) {
		c[8 + i] = (uint8_t)i;
	}
	sum = ip_sum(c, sizeof(c), 0);
	c[2] = (uint8_t)(sum >> 8);
	c[3] = (uint8_t)sum;
	cp.ping_sent_ms = now_ms();
	(void)data_send(1, cp.ping4, c, sizeof(c));
}

static void
send_dns(void)
{
	static const uint8_t question[] = { 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0, 0, 1, 0, 1 };
	uint8_t u[8 + 12 + sizeof(question)];
	uint32_t pseudo, ulen = sizeof(u);
	uint16_t sum;

	bzero(u, sizeof(u));
	u[0] = (uint8_t)(cp.dns_port >> 8);
	u[1] = (uint8_t)cp.dns_port;
	u[3] = 53;
	u[4] = (uint8_t)(ulen >> 8);
	u[5] = (uint8_t)ulen;
	u[8] = (uint8_t)(cp.dns_id >> 8);
	u[9] = (uint8_t)cp.dns_id;
	u[10] = 0x01;                   /* recursion wanted */
	u[13] = 1;                      /* one question */
	memcpy(u + 20, question, sizeof(question));
	pseudo = ((uint32_t)cp.ip4[0] << 8 | cp.ip4[1]) + ((uint32_t)cp.ip4[2] << 8 | cp.ip4[3]) + ((uint32_t)cp.dns4[0] << 8 |
	    cp.dns4[1]) + ((uint32_t)cp.dns4[2] << 8 | cp.dns4[3]) + 17u + ulen;
	sum = ip_sum(u, ulen, pseudo);
	if (sum == 0) {
		sum = 0xffff;
	}
	u[6] = (uint8_t)(sum >> 8);
	u[7] = (uint8_t)sum;
	cp.dns_sent_ms = now_ms();
	(void)data_send(17, cp.dns4, u, ulen);
}

static void
rings_receive(void)
{
#if CP_S5000AP
	pktproc_receive();              /* the PS downlink: the CP's packet-processor ring in modem_spare */
#endif
	for (uint32_t i = 0; i < NRINGS; i++) {
		struct ring *r = &cp.dl[i];
		uint16_t wp, rp;

		if (i == RING_DATA) {
			zc_receive();
			continue;
		}
		if (r->size < 64) {
			continue;       /* the data ring of addresses: nothing can arrive, no buffers were given */
		}
		wp = ipc_rd16(r->wp);
		rp = ipc_rd16(r->rp);
		while (rp != wp && wp < r->len && rp < r->len) {
			static uint8_t frame[4096];
			uint32_t word = ipc_rd32(r->size_v + 4u * rp);
			uint32_t n = word & 0xffff;
			uint32_t hdr;

			if (n > r->size) {
				n = r->size;
			}
			if (i == RING_HIPRIO) {
				/* a data ring: the packet itself, no frame header; its channel is in the size word's upper half */
				memcpy(frame, cp.ipc + r->buffers + (uint32_t)rp * r->size, n);
				rp = (uint16_t)((rp + 1) % r->len);
				ipc_wr16(r->rp, rp);
				cp.frames[i]++;
				if (n == 0) {
					cp.data_bad++;
				} else {
					data_received((uint8_t)(word >> 16), frame, n);
				}
				bzero(frame, n);
				continue;
			}
			if (cp.more[i] != 0) {
				/* the rest of a frame longer than one buffer (a file request with data): counted, not looked
				 * into; on the file ring the bytes of the request it continues (rfs_continued) */
				if (i == RING_RFS && cp.rfs_more != 0) {
					uint32_t k = MIN(n, cp.more[i]);

					memcpy(frame, cp.ipc + r->buffers + (uint32_t)rp * r->size, k);
					rfs_continued(frame, k);
					bzero(frame, k);
				}
				cp.more[i] -= MIN(cp.more[i], n);
				rp = (uint16_t)((rp + 1) % r->len);
				ipc_wr16(r->rp, rp);
				continue;
			}
			memcpy(frame, cp.ipc + r->buffers + (uint32_t)rp * r->size, n);
			rp = (uint16_t)((rp + 1) % r->len);
			ipc_wr16(r->rp, rp);
			cp.frames[i]++;
			hdr = n >= 1 && (frame[0] & 2) ? ((frame[0] & 3) == 3 ? 5 : 6) : 4;
			if (n >= 6 && (frame[0] & 0xf8) == 0xf8) {
				uint32_t total = hdr == 6 ? (uint32_t)(frame[2] | frame[3] << 8 | frame[4] << 16) | (uint32_t)frame[5] << 24 :
				    (uint32_t)(frame[2] | frame[3] << 8);

				if (total > n) {
					cp.more[i] = total - n;
				}
			}
			if (n >= 5 && (frame[0] & 0xf8) == 0xf8 && hdr == 5) {
				/* a message cut into several frames ("multi frame": a fifth header byte, bit 7 "more to come"):
				 * the CP's file requests with data come so. Only the first frame is looked into; the others are
				 * data, counted and dropped (seen: taken for requests, their first bytes were printed) */
				bool rest = cp.multi[i];

				cp.multi[i] = (frame[4] & 0x80) != 0;
				if (rest && i == RING_RFS && cp.rfs_more != 0) {
					rfs_continued(frame + hdr, n - hdr);
				}
				if (rest) {
					cp.frames[i]--;
					cp.dropped[i]++;
					bzero(frame, n);
					continue;
				}
			}
			if (n < hdr || (frame[0] & 0xf8) != 0xf8) {
			} else if (frame[1] == CH_FMT || frame[1] == 236) {
				fmt_received(frame + hdr, n - hdr);
			} else if (frame[1] == CH_RFS) {
				rfs_received(frame + hdr, n - hdr);
			} else {
			}
			bzero(frame, n);
		}
	}
}

/* ---- the CP's messages ---- */

/* false when the CP said it crashed */
static bool
handle_msg(uint16_t v)
{
	if (!(v & MSG_VALID)) {
		return true;
	}
	if (v & MSG_CMD) {
		switch (v & 0x3f) {
		case CMD_INIT_START:
			write_rings();
			send_msg(MSG_VALID | MSG_CMD | CMD_PIF_INIT_DONE);
			break;
		case CMD_PHONE_START:
			cp.phone_starts++;
			if (!cp.up) {
				/* the link's words as Samsung's kernel sets them when the CP reports itself started */
				ipc_wr32(IPC_ACCESS, 0);
				ipc_wr32(IPC_MAGIC, 0);
				ipc_wr32(IPC_RAW_TX_HEAD, 0);
				ipc_wr32(IPC_RAW_TX_TAIL, 0);
				ipc_wr32(IPC_RAW_RX_HEAD, 0);
				ipc_wr32(IPC_RAW_RX_TAIL, 0);
				ipc_wr32(8, 0);
				ipc_wr32(12, 0);
				ipc_wr32(16, 0);
				ipc_wr32(20, 0);
				ipc_wr32(IPC_MAGIC, MAGIC_IPC);
				ipc_wr32(IPC_ACCESS, 1);
				cp.up = true;
				set_state(3);
			} else if (cp.phone_starts < 5 || cp.phone_starts % 20 == 0) {
			}
			cp.phone_start_ms = now_ms();
			if (cp.link && !cp.link_acked) {
				/* it has not taken INIT_END yet (it looks at the message word about every 100 ms): told again, as
				 * Samsung's kernel does on every repeated PHONE_START */
				send_msg(MSG_VALID | MSG_CMD | CMD_INIT_END);
			}
			if (!cp.link && cp.stage >= 4 && !cp.nv_loaded) {
				if (cp.phone_starts == 1) {
				}
			} else if (!cp.link && cp.stage >= 4) {
				static const uint8_t lpm[2] = { 0x01, 0x00 };

				cp.link = true;
				set_state(4);
				/* first, so that it is the first thing the CP finds when its stack starts: the radio off. It waits in
				 * the ring; then INIT_END */
				(void)fmt_send(0x01, 0x07, 0x01, lpm, sizeof(lpm));
				send_msg(MSG_VALID | MSG_CMD | CMD_INIT_END);
				cp.init_end_ms = cp.lpm_sent_ms = now_ms();
			}
			break;
		case CMD_CRASH_RESET:
		case CMD_CRASH_EXIT:
			/* its reason, if it left text at the place Samsung's kernel reads one (the IPC memory's 2 KB at 2048 -
			 * the old layout - or 63488): printable text only */
			print_text("text at the IPC memory's 0x800:", cp.ipc + 0x800 + 4, 64);
			print_text("text at the IPC memory's 0xF800:", cp.ipc + 0xf800 + 4, 64);
			return false;
		default:
			break;
		}
	}
	if (cp.up && (v & MSG_DATA || !(v & MSG_CMD))) {
		rings_receive();
	}
	return true;
}

/* the mailbox looked at once: false when the CP crashed */
static bool
poll_once(void)
{
	static uint32_t last_state = 0xffffffffu;
	uint32_t pending = rd(cp.mbox, MBOX_INTSR0) & 0xffff0000u;
	uint32_t state = rd(cp.mbox, MBOX_ISSR(WORD_CP_STATE));
	bool alive = true;

	if (pending != 0) {
		uint16_t msg = (uint16_t)rd(cp.mbox, MBOX_ISSR(WORD_CP_MSG));

		cp.busy_ms = now_ms();

		wr(cp.mbox, MBOX_INTCR0, pending);
		if (pending & (1u << (16 + IRQ_CP_MSG))) {
			alive = handle_msg(msg);
		}
		if (pending & ~(1u << (16 + IRQ_CP_MSG))) {
		}
	}
	if (state != last_state) {
		last_state = state;
	}
	if (cp.up) {
		rings_receive();
	}
	return alive;
}

static bool
start(void)
{
	uint64_t until;
	uint32_t state = 0;

	/* the mailbox as Samsung's kernel has it before the CP runs: every word 0, then the AP's state */
	wr(cp.mbox, MBOX_INTMR0, 0xffff0000u);          /* its interrupts to the AP: looked at here, never delivered */
	wr(cp.mbox, MBOX_INTCR0, 0xffff0000u);
	wr(cp.mbox, MBOX_INTCR1, 0xffffu);
	for (uint32_t i = 0; i < MBOX_WORDS; i++) {
		wr(cp.mbox, MBOX_ISSR(i), 0);
	}
	wr(cp.mbox, MBOX_ISSR(WORD_AP_STATE), AP_STATE_REV(cp.rev) | AP_STATE_DS(cp.ds) | AP_STATE_PDA_ACTIVE);


	cp.started = true;
	wr(cp.cfg, 0, 1);

	until = now_ms() + 3000;
	do {
		state = rd(cp.mbox, MBOX_ISSR(WORD_CP_STATE));
		if (CP_STATE_STATUS(state) != 0) {
			break;
		}
		IOSleep(5);
	} while (now_ms() < until);
	if (CP_STATE_STATUS(state) == 0) {
		look_pmu("with the CP silent");
		look_mbox("with the CP silent");
		return false;
	}

	/* Android's order: only now, with the boot loader running, the old queues' pointers are zeroed and the magic
	 * "BOOT" written (the boot loader clears the memory's first words itself when it starts: a magic written before
	 * the start was gone, and the first question was never taken) */
	for (uint32_t off = 8; off <= IPC_RAW_RX_TAIL; off += 4) {
		ipc_wr32(off, 0);
	}
	ipc_wr32(IPC_MAGIC, MAGIC_BOOT);
	__builtin_arm_dsb(0xf);
	if (ipc_rd32(IPC_MAGIC) != MAGIC_BOOT) {
		return false;
	}
	/* and the AP's "boot confirm": its own state field 1 in its state word. The boot loader takes no question
	 * before it (seen: without it the first question lay in the queue untouched for 5 s) */
	wr(cp.mbox, MBOX_ISSR(WORD_AP_STATE), rd(cp.mbox, MBOX_ISSR(WORD_AP_STATE)) | AP_STATE_STATUS(1));
	if (!boot_ask(0x0000900d, 0x0000a00d) || !boot_ask(0x00009f00, 0x0000af00)) {
		return false;
	}

	until = now_ms() + 15000;
	while (!cp.up && now_ms() < until) {
		if (!poll_once()) {
			return false;
		}
		IOSleep(1);
	}
	if (!cp.up) {
		look_pmu("with no PHONE_START");
		look_mbox("with no PHONE_START");
		return false;
	}
	return true;
}

/* ---- stage 6: the data context ---- */


#if CP_S5000AP
/* Temporary bring-up: create pdp_ip1 for the IMS bearer, assign the CP's IMS IPv6 address with a /64
 * prefix, add host routes to the discovered P-CSCF(s) via pdp_ip1, and send a SIP OPTIONS probe to the
 * first P-CSCF on port 5060 so the uplink/downlink packet counters prove the CID-2 data path. */
static void
ims_if_attach(void)
{
	struct ifnet_init_eparams init = {
		.ver = IFNET_INIT_CURRENT_VERSION,
		.len = sizeof(init),
		.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO,
		.uniqueid = "hakios-pdp1",
		.uniqueid_len = 11,
		.name = "pdp_ip",
		.unit = 1,
		.family = IFNET_FAMILY_CELLULAR,
		.type = IFT_OTHER,
		.output = pdp_output,
		.demux = pdp_demux,
		.add_proto = pdp_add_proto,
		.del_proto = pdp_del_proto,
		.ioctl = pdp_ioctl,
	};
	struct in6_aliasreq proto6, ifra6;
	struct in6_ndireq nd;
	struct sockaddr_in6 *a6 = &ifra6.ifra_addr;
	struct sockaddr_in6 *m6 = &ifra6.ifra_prefixmask;
	ifnet_t ifp = NULL;
	socket_t so = NULL;
	errno_t e, plumb;

	if (imsp.ifp == NULL) {
		if (ifnet_allocate_extended(&init, &ifp) != 0) {
			return;
		}
		ifnet_set_mtu(ifp, cp.ims_mtu != 0 ? cp.ims_mtu : 1500);
		ifnet_set_flags(ifp, IFF_POINTOPOINT | IFF_MULTICAST | IFF_NOARP, 0xffff);
		ifnet_set_hdrlen(ifp, 0);
		ifnet_set_addrlen(ifp, 0);
		ifnet_set_baudrate(ifp, 50 * 1000 * 1000);
		if (ifnet_attach(ifp, NULL) != 0) {
			ifnet_release(ifp);
			return;
		}
		imsp.ifp = ifp;
		ifnet_set_flags(ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING);
	}
	if (imsp.addressed && imsp.routes_tried) {
		return;
	}
	if (!imsp.addressed && sock_socket(PF_INET6, SOCK_DGRAM, 0, NULL, NULL, &so) == 0) {
		bzero(&proto6, sizeof(proto6));
		strlcpy(proto6.ifra_name, "pdp_ip1", sizeof(proto6.ifra_name));
		plumb = sock_ioctl(so, SIOCPROTOATTACH_IN6, &proto6);
		if (plumb == EEXIST) {
			plumb = 0;
		}
		if (plumb == 0) {
			bzero(&nd, sizeof(nd));
			strlcpy(nd.ifname, "pdp_ip1", sizeof(nd.ifname));
			if (sock_ioctl(so, SIOCGIFINFO_IN6, &nd) == 0) {
				nd.ndi.flags &= ~(uint32_t)ND6_IFF_DAD;
				(void)sock_ioctl(so, SIOCSIFINFO_FLAGS, &nd);
			}
			(void)sock_ioctl(so, SIOCLL_START, &proto6);
			bzero(&ifra6, sizeof(ifra6));
			strlcpy(ifra6.ifra_name, "pdp_ip1", sizeof(ifra6.ifra_name));
			a6->sin6_len = m6->sin6_len = sizeof(struct sockaddr_in6);
			a6->sin6_family = m6->sin6_family = AF_INET6;
			memcpy(&a6->sin6_addr, cp.ims_ip6, 16);
			memset(&m6->sin6_addr, 0xff, 8);
			ifra6.ifra_lifetime.ia6t_vltime = ND6_INFINITE_LIFETIME;
			ifra6.ifra_lifetime.ia6t_pltime = ND6_INFINITE_LIFETIME;
			e = sock_ioctl(so, SIOCAIFADDR_IN6, &ifra6);
			if (e == 0) {
				imsp.addressed = true;
			}
		}
		sock_close(so);
		so = NULL;
	}
	if (imsp.addressed && !imsp.routes_tried && cp.ims_pcscf6_count != 0) {
		socket_t sor = NULL;
		uint8_t added = 0;

		imsp.routes_tried = true;
		if (sock_socket(PF_ROUTE, SOCK_RAW, AF_INET6, NULL, NULL, &sor) == 0) {
			for (unsigned i = 0; i < cp.ims_pcscf6_count && i < 3; i++) {
				struct {
					struct rt_msghdr h;
					struct sockaddr_in6 dst;
					struct sockaddr_dl gw;
					struct sockaddr_in6 mask;
				} msg;
				struct iovec iov = { &msg, sizeof(msg) };
				struct msghdr mh;
				size_t sent = 0;
				errno_t er;

				bzero(&msg, sizeof(msg));
				msg.h.rtm_msglen = sizeof(msg);
				msg.h.rtm_version = RTM_VERSION;
				msg.h.rtm_type = RTM_ADD;
				msg.h.rtm_flags = RTF_UP | RTF_STATIC | RTF_HOST;
				msg.h.rtm_addrs = RTA_DST | RTA_GATEWAY | RTA_NETMASK;
				msg.h.rtm_seq = 1;
				msg.dst.sin6_len = msg.mask.sin6_len = sizeof(struct sockaddr_in6);
				msg.dst.sin6_family = msg.mask.sin6_family = AF_INET6;
				memcpy(&msg.dst.sin6_addr, cp.ims_pcscf6[i], 16);
				memset(&msg.mask.sin6_addr, 0xff, 16);
				msg.gw.sdl_len = sizeof(msg.gw);
				msg.gw.sdl_family = AF_LINK;
				msg.gw.sdl_index = (u_short)ifnet_index(imsp.ifp);
				msg.gw.sdl_type = IFT_CELLULAR;
				bzero(&mh, sizeof(mh));
				mh.msg_iov = &iov;
				mh.msg_iovlen = 1;
				er = sock_send(sor, &mh, 0, &sent);
				if (er == 0) {
					added++;
				}
			}
			sock_close(sor);
		}
		imsp.routes_added = added;
	}
}

/* Send one UDP datagram to the P-CSCF from the IMS IPv6 address. */
static errno_t
ims_udp_xchg(const char *req, size_t rl, uint16_t sport, uint16_t dport)
{
	socket_t so = NULL;
	struct sockaddr_in6 to6, local;
	struct iovec iov;
	struct msghdr mh;
	errno_t ec;
	size_t sent = 0;

	if (sock_socket(PF_INET6, SOCK_DGRAM, 0, NULL, NULL, &so) != 0) {
		return ENOMEM;
	}
	bzero(&local, sizeof(local));
	local.sin6_len = sizeof(local);
	local.sin6_family = AF_INET6;
	local.sin6_port = htons(sport);
	memcpy(&local.sin6_addr, cp.ims_ip6, 16);
	(void)sock_bind(so, (struct sockaddr *)(void *)&local);
	bzero(&to6, sizeof(to6));
	to6.sin6_len = sizeof(to6);
	to6.sin6_family = AF_INET6;
	to6.sin6_port = htons(dport);
	memcpy(&to6.sin6_addr, cp.ims_pcscf6[0], 16);
	ec = sock_connect(so, (struct sockaddr *)(void *)&to6, 0);
	if (ec == 0) {
		bzero(&iov, sizeof(iov));
		bzero(&mh, sizeof(mh));
		iov.iov_base = __DECONST(void *, req);
		iov.iov_len = rl;
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		(void)sock_send(so, &mh, 0, &sent);
	}
	sock_close(so);
	return ec;
}

/* ---- SMS over IMS: userland interface ----
 * kern.hakios.cp.ims.status   "reg=.. ready=.. refresh_ms=.. smsc_uri=.. impu=.. pending=.. busy=.."
 * kern.hakios.cp.ims.sms_tx   write a hex TP-DU (SMS-SUBMIT/COMMAND) to send on the IMS bearer
 * kern.hakios.cp.ims.sms_rx   read and consume one pending event:
 *                                "tpdu:<hex>"          TPDU of an incoming RP-DATA (SMS-DELIVER/STATUS-REPORT)
 *                                "ack:<ref>"           RP-ACK from the network
 *                                "err:<code>:<ref>"    send failed (SIP status) or timed out (code 0)
 * The TP-DU codec (GSM 7-bit/UCS-2, concatenation, SMS-DELIVER decoding) lives in userland. */
#define IMS_SMS_EVQ 16
struct ims_sms_ev {
	uint8_t kind;                   /* 1 TPDU, 2 RP-ACK, 3 error */
	uint8_t ref, code, len;
	uint8_t data[256];
};
static struct ims_sms_ev ims_sms_evq[IMS_SMS_EVQ];
static uint8_t ims_sms_ev_head, ims_sms_ev_tail;
static uint8_t ims_tx_buf[256], ims_tx_len, ims_tx_pending, ims_tx_active, ims_tx_ref, ims_sms_mr;
static uint64_t ims_tx_ms;

static void
ims_sms_enqueue_locked(uint8_t kind, uint8_t code, uint8_t ref, const uint8_t *data, size_t len)
{
	uint8_t next = (uint8_t)((ims_sms_ev_tail + 1u) % IMS_SMS_EVQ);
	struct ims_sms_ev *ev;

	if (next == ims_sms_ev_head || len > sizeof(ims_sms_evq[0].data)) {
		return;
	}
	ev = &ims_sms_evq[ims_sms_ev_tail];
	bzero(ev, sizeof(*ev));
	ev->kind = kind;
	ev->code = code;
	ev->ref = ref;
	ev->len = (uint8_t)len;
	if (len != 0 && data != NULL) {
		memcpy(ev->data, data, len);
	}
	ims_sms_ev_tail = next;
}

static void
ims_sms_handle_sip_reply(int code)
{
	if (code < 200) {
		return;
	}
	lck_mtx_lock(&pdp_lock);
	if (ims_tx_active) {
		if (code >= 200 && code < 300) {
			/* accepted by the network: the RP-ACK event completes the submission */
		} else {
			ims_sms_enqueue_locked(3, (uint8_t)(code > 255 ? 255 : code), ims_tx_ref, NULL, 0);
			ims_tx_active = 0;
		}
	}
	lck_mtx_unlock(&pdp_lock);
}

/* Extract the request URI from a SIP From/To header value: "<sip:a@b>;tag=..." -> "sip:a@b". */
static bool
ims_sip_uri_extract(const char *hdr, char *out, size_t cap)
{
	const char *a = strchr(hdr, '<'), *b;

	if (a != NULL) {
		b = strchr(a + 1, '>');
		if (b == NULL || b == a + 1) {
			return false;
		}
		a++;
	} else {
		a = hdr;
		while (*a == ' ' || *a == '\t') {
			a++;
		}
		b = a;
		while (*b != 0 && *b != ';' && *b != ',' && *b != ' ' && *b != '\t') {
			b++;
		}
	}
	if ((size_t)(b - a) == 0 || (size_t)(b - a) + 1 > cap) {
		return false;
	}
	if (strncmp(a, "sip:", 4) != 0 && strncmp(a, "tel:", 4) != 0) {
		return false;
	}
	memcpy(out, a, (size_t)(b - a));
	out[b - a] = 0;
	return true;
}

/*
 * TS 24.011 / TS 24.341 5.3.2.4: confirm a network-to-MS RP-DATA (SIP MESSAGE) with an RP-ACK
 * (type 2, MS -> network) sent as its own SIP MESSAGE. The Request-URI and To are the IP-SM-GW
 * from the delivery's P-Asserted-Identity (From is the fallback) and In-Reply-To carries the
 * delivery's Call-ID; China Telecom's IP-SM-GW rejects an un-correlated RP-ACK (400 Cannot find
 * In-Reply-To). Correlation taken from github.com/Octo-o-o-o/bb10-volte (docs/SMS-ACK-NATIVE.md,
 * driver/sms_ack.c) and github.com/MengMengCode/VoCat (sendDeliveryReport in sms_runtime.go).
 * The ACK has its own Call-ID; Route stays the registered Service-Route.
 */
static void
ims_sms_send_rp_ack(const char *pai_hdr, const char *from_hdr, const char *call_id, uint64_t now,
    uint8_t ref)
{
	static char msg[1200];
	char uri[160], lip[80];
	struct in6_addr a6;
	const char *lip_s;
	unsigned rnd = (unsigned)(now ^ ((unsigned)ref << 13) ^ 0x616bu);
	size_t ml;
	uint8_t body[2];

	if (cp.ims_public_impu[0] == 0 || cp.ims_service_route[0] == 0 || call_id[0] == 0 ||
	    !((pai_hdr != NULL && pai_hdr[0] != 0 && ims_sip_uri_extract(pai_hdr, uri, sizeof(uri))) ||
	      ims_sip_uri_extract(from_hdr, uri, sizeof(uri)))) {
		return;
	}
	memcpy(&a6, cp.ims_ip6, 16);
	lip_s = ip6_sprintf(&a6);
	strlcpy(lip, lip_s != NULL ? lip_s : "", sizeof(lip));
	body[0] = 0x02;                 /* RP-ACK, MS -> network */
	body[1] = ref;
	ml = (size_t)snprintf(msg, sizeof(msg),
	    "MESSAGE %s SIP/2.0\r\n"
	    "Via: SIP/2.0/UDP [%s]:5071;branch=z9hG4bKhakios%08x\r\n"
	    "Max-Forwards: 70\r\n"
	    "From: <%s>;tag=hakios%08x\r\n"
	    "To: <%s>\r\n"
	    "Call-ID: hakios-smsa-%08x@[%s]\r\n"
	    "CSeq: 1 MESSAGE\r\n"
	    "Route: %s\r\n"
	    "P-Preferred-Identity: <%s>\r\n"
	    "In-Reply-To: %s\r\n"
	    "Content-Type: application/vnd.3gpp.sms\r\n"
	    "Content-Length: 2\r\n\r\n",
	    uri, lip, rnd, cp.ims_public_impu, rnd ^ 0x3c3cu, uri, rnd ^ 0x9e37u, lip,
	    cp.ims_service_route, cp.ims_public_impu, call_id);
	if (ml == 0 || ml + sizeof(body) >= sizeof(msg)) {
		return;
	}
	memcpy(msg + ml, body, sizeof(body));
	(void)ims_udp_xchg(msg, ml + sizeof(body), 5070, cp.ims_srv_port_s);
}

static void
ims_sms_handle_request(const uint8_t *b, size_t n, uint64_t now)
{
	char via[320], from[200], to[200], callid[200], cseq[80], tofull[240], pani[240] = "";
	const uint8_t *body = NULL;
	size_t blen = 0;
	bool rp_data_ack = false;
	uint8_t rp_ref = 0;

	for (size_t i = 0; i + 4 <= n; i++) {
		if (b[i] == '\r' && b[i + 1] == '\n' && b[i + 2] == '\r' && b[i + 3] == '\n') {
			body = b + i + 4;
			blen = n - (size_t)(body - b);
			break;
		}
	}
	if (body != NULL && blen >= 2) {
		uint8_t rp = body[0];

		if (rp == 0x03) {       /* RP-ACK, network to MS */
			lck_mtx_lock(&pdp_lock);
			ims_sms_enqueue_locked(2, 0, body[1], NULL, 0);
			if (ims_tx_active && ims_tx_ref == body[1]) {
				ims_tx_active = 0;
			}
			lck_mtx_unlock(&pdp_lock);
		} else if (rp == 0x01) {        /* RP-DATA, network to MS */
			size_t i = 2;

			if (i < blen) {
				i += 1 + (size_t)body[i];       /* RP-Originator Address */
			}
			if (i < blen) {
				i += 1 + (size_t)body[i];       /* RP-Destination Address */
			}
			if (i < blen) {
				size_t tlen = body[i++];

				if (tlen != 0 && i + tlen <= blen) {
					lck_mtx_lock(&pdp_lock);
					ims_sms_enqueue_locked(1, 0, 0, body + i, tlen);
					lck_mtx_unlock(&pdp_lock);
				}
				rp_data_ack = true;
				rp_ref = body[1];
			}
		} else if (rp == 0x05) {        /* RP-ERROR, network to MS */
			uint8_t cause = blen >= 4 ? (uint8_t)(body[3] & 0x7f) : 0;

			lck_mtx_lock(&pdp_lock);
			ims_sms_enqueue_locked(3, cause, body[1], NULL, 0);
			if (ims_tx_active && ims_tx_ref == body[1]) {
				ims_tx_active = 0;
			}
			lck_mtx_unlock(&pdp_lock);
		}
	}
	if (!ims_hdr_copy(b, n, "via", via, sizeof(via)) ||
	    !ims_hdr_copy(b, n, "from", from, sizeof(from)) ||
	    !ims_hdr_copy(b, n, "to", to, sizeof(to)) ||
	    !ims_hdr_copy(b, n, "call-id", callid, sizeof(callid)) ||
	    !ims_hdr_copy(b, n, "cseq", cseq, sizeof(cseq))) {
		return;
	}
	(void)ims_hdr_copy(b, n, "p-asserted-identity", pani, sizeof(pani));
	if (ims_find(to, ";tag=") == NULL) {
		snprintf(tofull, sizeof(tofull), "%s;tag=hakios%08x", to, (unsigned)(now ^ 0x7a11u));
	} else {
		strlcpy(tofull, to, sizeof(tofull));
	}
	{
		static char resp[1024];
		int rl = snprintf(resp, sizeof(resp),
		    "SIP/2.0 200 OK\r\n"
		    "Via: %s\r\n"
		    "From: %s\r\n"
		    "To: %s\r\n"
		    "Call-ID: %s\r\n"
		    "CSeq: %s\r\n"
		    "Content-Length: 0\r\n\r\n",
		    via, from, tofull, callid, cseq);

		if (rl > 0 && (size_t)rl < sizeof(resp)) {
			(void)ims_udp_xchg(resp, (size_t)rl, 5070, cp.ims_srv_port_s);
		}
	}
	if (rp_data_ack) {
		ims_sms_send_rp_ack(pani, from, callid, now, rp_ref);
	}
}

static int
ims_sms_send_tpdu(const char *lip, uint64_t now, uint8_t ref, const uint8_t *tpdu, size_t tlen)
{
	static char msg[1200];
	static uint8_t mbody[320];
	char to[32];
	unsigned rnd = (unsigned)(now ^ ((unsigned)ref << 9) ^ 0x6d73u);
	size_t rn, ml, mlen;

	if (cp.smsc_len == 0 || tlen == 0 || tlen > 255 || cp.ims_public_impu[0] == 0 ||
	    cp.ims_service_route[0] == 0) {
		return -1;
	}
	if (!ims_smsc_uri(cp.smsc, cp.smsc_len, to, sizeof(to))) {
		return -1;
	}
	mbody[0] = 0;                   /* RP-DATA MS -> network */
	mbody[1] = ref;
	mbody[2] = 0;                   /* empty RP-Originator Address */
	memcpy(mbody + 3, cp.smsc, cp.smsc_len);
	mbody[3 + cp.smsc_len] = (uint8_t)tlen;
	memcpy(mbody + 4 + cp.smsc_len, tpdu, tlen);
	rn = (size_t)4 + cp.smsc_len + tlen;
	ml = (size_t)snprintf(msg, sizeof(msg),
	    "MESSAGE %s SIP/2.0\r\n"
	    "Via: SIP/2.0/UDP [%s]:5071;branch=z9hG4bKhakios%08x\r\n"
	    "Max-Forwards: 70\r\n"
	    "From: <%s>;tag=hakios%08x\r\n"
	    "To: <%s>\r\n"
	    "Call-ID: hakios-sms-%08x@[%s]\r\n"
	    "CSeq: 1 MESSAGE\r\n"
	    "Route: %s\r\n"
	    "P-Preferred-Identity: <%s>\r\n"
	    "Content-Type: application/vnd.3gpp.sms\r\n"
	    "Content-Length: %u\r\n\r\n",
	    to, lip, rnd, cp.ims_public_impu, rnd ^ 0x3c3cu, to, rnd ^ 0x9e37u, lip,
	    cp.ims_service_route, cp.ims_public_impu, (uint32_t)rn);
	if (ml == 0 || ml + rn >= sizeof(msg)) {
		return -1;
	}
	memcpy(msg + ml, mbody, rn);
	mlen = ml + rn;
	msg[mlen] = 0;
	return ims_udp_xchg(msg, mlen, 5070, cp.ims_srv_port_s) == 0 ? 0 : -1;
}

static void
ims_sms_tx_poll(const char *lip, uint64_t now)
{
	uint8_t tpdu[256], ref = 0;
	size_t tlen = 0;
	bool send = false;

	lck_mtx_lock(&pdp_lock);
	if (ims_tx_active && now - ims_tx_ms > 20000) {
		ims_sms_enqueue_locked(3, 0, ims_tx_ref, NULL, 0);
		ims_tx_active = 0;
	}
	if (!ims_tx_active && ims_tx_pending && cp.ims_registered && cp.smsc_len != 0 &&
	    cp.ims_public_impu[0] != 0 && cp.ims_service_route[0] != 0) {
		tlen = ims_tx_len;
		memcpy(tpdu, ims_tx_buf, tlen);
		ref = ++ims_sms_mr;
		ims_tx_pending = 0;
		send = true;
	}
	lck_mtx_unlock(&pdp_lock);
	if (!send) {
		return;
	}
	if (ims_sms_send_tpdu(lip, now, ref, tpdu, tlen) == 0) {
		lck_mtx_lock(&pdp_lock);
		ims_tx_active = 1;
		ims_tx_ref = ref;
		ims_tx_ms = now;
		lck_mtx_unlock(&pdp_lock);
	} else {
		lck_mtx_lock(&pdp_lock);
		ims_sms_enqueue_locked(3, 0xff, ref, NULL, 0);
		lck_mtx_unlock(&pdp_lock);
	}
	bzero(tpdu, sizeof(tpdu));
}

static LCK_MTX_DECLARE(ic_lock, &pdp_lck_grp);

/* ---- VoLTE call: outgoing & incoming SIP INVITE dialog, AMR-NB SDP, media route -------------------------- */
#define IMS_CALL_RTP_PORT 50000
#define IMS_CALL_IDLE 0
#define IMS_CALL_DIALING 1
#define IMS_CALL_EARLY 2
#define IMS_CALL_ACTIVE 3
#define IMS_CALL_ENDING 4
#define IMS_CALL_ENDED 5
#define IMS_CALL_FAILED 6
#define IMS_CALL_INCOMING 7

static struct {
	uint8_t state;
	uint32_t local_cseq, invite_cseq, prack_cseq, bye_cseq, rseq;
	uint32_t rnd;
	uint32_t dtmf_seq;
	uint8_t dtmf_digit;
	uint8_t muted;
	uint8_t retrans;
	uint8_t codec_pt;
	bool incoming, ack_received, in_100rel;
	bool media_ready, ack_sent, bye_sent, cancel_sent, provisional_seen;
	uint16_t remote_port, local_port;
	int last_code;
	uint64_t tx_ms, start_ms, active_ms, ending_ms;
	char number[40];
	char call_id[96];
	char local_tag[40];
	char remote_tag[48];
	char target_uri[140];
	char remote_target[180];
	char media_ip[64];
	char invite_branch[48];
	char in_vias[768];
	char in_rroutes[768];
	char in_from[240];
	char in_to[240];
	char in_cseq[80];
	char invite_msg[1600];
	char prack_msg[800];
	char ack_msg[900];
	char ok200_msg[1800];
	char reason[48];
	size_t invite_len, prack_len, ack_len, ok200_len;
} ic;

static const char *
ims_call_state_name(void)
{
	switch (ic.state) {
	case IMS_CALL_DIALING: return "dialing";
	case IMS_CALL_EARLY: return "early";
	case IMS_CALL_ACTIVE: return "active";
	case IMS_CALL_ENDING: return "ending";
	case IMS_CALL_ENDED: return "ended";
	case IMS_CALL_FAILED: return "failed";
	case IMS_CALL_INCOMING: return "incoming";
	default: return "idle";
	}
}

static void
ims_call_set_reason(const char *s)
{
	strlcpy(ic.reason, s != NULL ? s : "", sizeof(ic.reason));
}

static void
ims_call_local_ip(char *out, size_t cap)
{
	struct in6_addr a6;
	const char *s;

	memcpy(&a6, cp.ims_ip6, 16);
	s = ip6_sprintf(&a6);
	strlcpy(out, s != NULL ? s : "", cap);
}

static unsigned
ims_call_uint(const char *s)
{
	unsigned v = 0, n = 0;

	while (*s >= '0' && *s <= '9' && n < 9) {
		v = v * 10u + (unsigned)(*s - '0');
		s++;
		n++;
	}
	return v;
}

static bool
ims_call_body(const uint8_t *b, size_t n, const uint8_t **body, size_t *blen)
{
	for (size_t i = 0; i + 4 <= n; i++) {
		if (b[i] == '\r' && b[i + 1] == '\n' && b[i + 2] == '\r' && b[i + 3] == '\n') {
			*body = b + i + 4;
			*blen = n - (i + 4);
			return *blen != 0;
		}
	}
	return false;
}

static bool
ims_call_param(const char *hdr, const char *key, char *out, size_t cap)
{
	const char *p = hdr;
	size_t kl = strlen(key);

	while ((p = ims_find(p, key)) != NULL) {
		if (p == hdr || p[-1] == ';' || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '>' || p[-1] == ',') {
			const char *q = p + kl;
			size_t n = 0;

			if (*q == '"') {
				q++;
			}
			while (q[n] != 0 && q[n] != ';' && q[n] != '>' && q[n] != ' ' && q[n] != '\t' &&
			    q[n] != ',' && q[n] != '"' && n + 1 < cap) {
				out[n] = q[n];
				n++;
			}
			out[n] = 0;
			return n != 0;
		}
		p += kl;
	}
	return false;
}

static int
ims_call_groups(char *str, uint16_t *out, int max)
{
	int n = 0;
	char *p = str;

	if (*p == 0) {
		return 0;
	}
	for (;;) {
		int digits = 0;
		unsigned v = 0;

		while (*p != 0 && *p != ':') {
			int h;

			if (*p >= '0' && *p <= '9') {
				h = *p - '0';
			} else if (*p >= 'a' && *p <= 'f') {
				h = *p - 'a' + 10;
			} else if (*p >= 'A' && *p <= 'F') {
				h = *p - 'A' + 10;
			} else {
				return -1;
			}
			v = (v << 4) | (unsigned)h;
			if (++digits > 4) {
				return -1;
			}
			p++;
		}
		if (digits == 0 || n >= max) {
			return -1;
		}
		out[n++] = (uint16_t)v;
		if (*p == 0) {
			break;
		}
		p++;
		if (*p == 0) {
			return -1;
		}
	}
	return n;
}

static bool
ims_call_ip6_parse(const char *s, uint8_t out[16])
{
	char tmp[72], *p = tmp, *dc;
	uint16_t w[8], t[8];
	int nl = 0, nr = 0, n = 0;

	if (s == NULL) {
		return false;
	}
	while (*s != 0 && *s != '/' && *s != '%' && *s != ' ' && *s != '\r' && *s != '\n') {
		if (p >= tmp + sizeof(tmp) - 1) {
			return false;
		}
		*p++ = *s++;
	}
	*p = 0;
	if (tmp[0] == 0) {
		return false;
	}
	dc = (char *)ims_find(tmp, "::");
	if (dc != NULL) {
		if (ims_find(dc + 2, "::") != NULL) {
			return false;
		}
		*dc = 0;
		nl = ims_call_groups(tmp, w, 8);
		nr = ims_call_groups(dc + 2, t, 8);
		if (nl < 0 || nr < 0 || nl + nr > 8) {
			return false;
		}
		n = 8 - nl - nr;
		for (int i = 0; i < nr; i++) {
			w[8 - nr + i] = t[i];
		}
		for (int i = 0; i < n; i++) {
			w[nl + i] = 0;
		}
		nl = 8;
	} else {
		nl = ims_call_groups(tmp, w, 8);
		if (nl != 8) {
			return false;
		}
	}
	for (int i = 0; i < 8; i++) {
		out[2 * i] = (uint8_t)(w[i] >> 8);
		out[2 * i + 1] = (uint8_t)(w[i] & 0xff);
	}
	return true;
}

static void
ims_call_route_media(void)
{
	static uint8_t routed[32][16];
	static int nrouted;
	uint8_t a[16];
	struct {
		struct rt_msghdr h;
		struct sockaddr_in6 dst;
		struct sockaddr_dl gw;
		struct sockaddr_in6 mask;
	} msg;
	socket_t sor = NULL;
	struct iovec iov;
	struct msghdr mh;
	size_t sent = 0;

	if (!ic.media_ready || !ims_call_ip6_parse(ic.media_ip, a) || imsp.ifp == NULL) {
		say("[gl960-diag] cp: call: media route skipped ready=%d parse=%d if=%d\n",
		    ic.media_ready ? 1 : 0, ims_call_ip6_parse(ic.media_ip, a) ? 1 : 0, imsp.ifp != NULL ? 1 : 0);
		return;
	}
	for (int i = 0; i < nrouted; i++) {
		if (memcmp(routed[i], a, 16) == 0) {
			return;
		}
	}
	if (sock_socket(PF_ROUTE, SOCK_RAW, AF_INET6, NULL, NULL, &sor) != 0) {
		say("[gl960-diag] cp: call: media route no route socket\n");
		return;
	}
	bzero(&msg, sizeof(msg));
	msg.h.rtm_msglen = sizeof(msg);
	msg.h.rtm_version = RTM_VERSION;
	msg.h.rtm_type = RTM_ADD;
	msg.h.rtm_flags = RTF_UP | RTF_STATIC | RTF_HOST;
	msg.h.rtm_addrs = RTA_DST | RTA_GATEWAY | RTA_NETMASK;
	msg.h.rtm_seq = 1;
	msg.dst.sin6_len = msg.mask.sin6_len = sizeof(struct sockaddr_in6);
	msg.dst.sin6_family = msg.mask.sin6_family = AF_INET6;
	memcpy(&msg.dst.sin6_addr, a, 16);
	memset(&msg.mask.sin6_addr, 0xff, 16);
	msg.gw.sdl_len = sizeof(msg.gw);
	msg.gw.sdl_family = AF_LINK;
	msg.gw.sdl_index = (u_short)ifnet_index(imsp.ifp);
	msg.gw.sdl_type = IFT_CELLULAR;
	bzero(&mh, sizeof(mh));
	bzero(&iov, sizeof(iov));
	iov.iov_base = &msg;
	iov.iov_len = sizeof(msg);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	{
		errno_t er = sock_send(sor, &mh, 0, &sent);

		say("[gl960-diag] cp: call: media route rc=%d sent=%zu if=%u\n", (int)er, sent,
		    (unsigned)ifnet_index(imsp.ifp));
	}
	sock_close(sor);
	if (nrouted < 32) {
		memcpy(routed[nrouted++], a, 16);
	}
}

static size_t
ims_call_sdp_pt(char *out, size_t cap, uint16_t port, const char *ip, uint64_t now, uint8_t pt)
{
	if (pt == 0) {
		pt = 98;
	}
	int n = snprintf(out, cap,
	    "v=0\r\n"
	    "o=- %u 1 IN IP6 %s\r\n"
	    "s=-\r\n"
	    "t=0 0\r\n"
	    "c=IN IP6 %s\r\n"
	    "m=audio %u RTP/AVP %u 101\r\n"
	    "a=sendrecv\r\n"
	    "a=rtpmap:%u AMR/8000/1\r\n"
	    "a=fmtp:%u mode-set=0,1,2,3,4,5,6,7;octet-align=1;mode-change-capability=2;max-red=0\r\n"
	    "a=rtpmap:101 telephone-event/8000\r\n"
	    "a=fmtp:101 0-15\r\n"
	    "a=ptime:20\r\n",
	    (unsigned)(now & 0x7fffffffu), ip, ip, (unsigned)port, (unsigned)pt, (unsigned)pt, (unsigned)pt);
	return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
}

static size_t
ims_call_sdp(char *out, size_t cap, uint16_t port, const char *ip, uint64_t now)
{
	return ims_call_sdp_pt(out, cap, port, ip, now, ic.codec_pt ? ic.codec_pt : 98);
}

static bool
ims_call_parse_sdp(const uint8_t *body, size_t blen)
{
	static char buf[3072];
	char addr[64] = "";
	char *p, *line;
	unsigned port = 0;
	bool has_addr = false, has_amr98 = false;
	uint8_t amr_pts[8];
	bool amr_oa[8];
	int namr = 0;
	uint8_t chosen_pt = 0;

	if (body == NULL || blen == 0 || blen >= sizeof(buf)) {
		return false;
	}
	memcpy(buf, body, blen);
	buf[blen] = 0;
	p = buf;
	while (p != NULL && *p != 0) {
		char *nl = strchr(p, '\n');
		size_t ll;

		if (nl != NULL) {
			*nl = 0;
			line = p;
			p = nl + 1;
		} else {
			line = p;
			p = NULL;
		}
		ll = strlen(line);
		while (ll > 0 && (line[ll - 1] == '\r' || line[ll - 1] == ' ')) {
			line[--ll] = 0;
		}
		if (strncmp(line, "c=IN ", 5) == 0) {
			char *sp = strchr(line + 5, ' ');

			if (sp != NULL && sp - (line + 5) == 3 && memcmp(line + 5, "IP6", 3) == 0) {
				char *a = sp + 1;
				size_t al = strlen(a);

				if (al > 0 && al < sizeof(addr)) {
					strlcpy(addr, a, sizeof(addr));
					has_addr = true;
				}
			}
		} else if (strncmp(line, "m=audio ", 8) == 0) {
			char *q = line + 8;
			char *sp = strchr(q, ' ');
			unsigned pt = 0;

			if (sp != NULL) {
				*sp = 0;
				pt = ims_call_uint(q);
				if (pt > 0 && pt <= 65535) {
					char *r = sp + 1;

					while (*r != 0) {
						char *e;
						size_t tl;

						while (*r == ' ') {
							r++;
						}
						if (*r == 0) {
							break;
						}
						e = r;
						while (*e != 0 && *e != ' ') {
							e++;
						}
						tl = (size_t)(e - r);
						if (tl == 2 && r[0] == '9' && r[1] == '8') {
							has_amr98 = true;
						}
						r = e;
					}
					port = pt;
				}
			}
		} else if (strncmp(line, "a=rtpmap:", 9) == 0) {
			unsigned pt = ims_call_uint(line + 9);
			char *sp = strchr(line + 9, ' ');

			if (pt >= 96 && pt <= 127 && sp != NULL &&
			    ims_find(sp + 1, "AMR/8000") != NULL && ims_find(sp + 1, "AMR-WB") == NULL) {
				if (namr < 8) {
					amr_pts[namr] = (uint8_t)pt;
					amr_oa[namr] = false;
					namr++;
				}
			}
		} else if (strncmp(line, "a=fmtp:", 7) == 0) {
			unsigned pt = ims_call_uint(line + 7);
			if (ims_find(line + 7, "octet-align=1") != NULL) {
				for (int i = 0; i < namr; i++) {
					if (amr_pts[i] == (uint8_t)pt) {
						amr_oa[i] = true;
					}
				}
			}
		}
	}
	for (int i = 0; i < namr; i++) {
		if (amr_oa[i]) {
			chosen_pt = amr_pts[i];
			break;
		}
	}
	if (chosen_pt == 0 && namr > 0) {
		chosen_pt = amr_pts[0];
	}
	if (chosen_pt == 0 && has_amr98) {
		chosen_pt = 98;
	}
	if (!has_addr || chosen_pt == 0 || port == 0) {
		return false;
	}
	strlcpy(ic.media_ip, addr, sizeof(ic.media_ip));
	ic.remote_port = (uint16_t)port;
	ic.codec_pt = chosen_pt;
	ic.media_ready = true;
	ims_call_route_media();
	return true;
}

static size_t
ims_hdr_copy_all(const uint8_t *b, size_t n, const char *name, const char *emit_name, char *out, size_t cap)
{
	size_t nl = strlen(name), o = 0, i = 0;

	if (cap == 0) {
		return 0;
	}
	out[0] = 0;
	while (i < n) {
		size_t ls = i, le = i;

		while (le < n && b[le] != '\n') {
			le++;
		}
		i = (le < n) ? le + 1 : le;
		if (le > ls && b[le - 1] == '\r') {
			le--;
		}
		if (le == ls) {
			break;
		}
		if (le - ls > nl && b[ls + nl] == ':') {
			bool match = true;

			for (size_t k = 0; k < nl; k++) {
				uint8_t c1 = b[ls + k], c2 = (uint8_t)name[k];

				if (c1 >= 'A' && c1 <= 'Z') {
					c1 = (uint8_t)(c1 + 32);
				}
				if (c2 >= 'A' && c2 <= 'Z') {
					c2 = (uint8_t)(c2 + 32);
				}
				if (c1 != c2) {
					match = false;
					break;
				}
			}
			if (match) {
				size_t vs = ls + nl + 1;
				int w;

				while (vs < le && (b[vs] == ' ' || b[vs] == '\t')) {
					vs++;
				}
				w = snprintf(out + o, cap - o, "%s: %.*s\r\n", emit_name, (int)(le - vs), (const char *)(b + vs));
				if (w <= 0 || o + (size_t)w >= cap) {
					break;
				}
				o += (size_t)w;
			}
		}
	}
	return o;
}

static void
ims_call_extract_number(const uint8_t *b, size_t n, char *out, size_t cap)
{
	char hdr[240];
	const char *p, *q;
	size_t o = 0;

	out[0] = 0;
	if (!ims_hdr_copy(b, n, "p-asserted-identity", hdr, sizeof(hdr)) &&
	    !ims_hdr_copy(b, n, "from", hdr, sizeof(hdr))) {
		strlcpy(out, "unknown", cap);
		return;
	}
	p = ims_find(hdr, "tel:");
	if (p != NULL) {
		p += 4;
	} else {
		p = ims_find(hdr, "sip:");
		if (p != NULL) {
			p += 4;
		} else {
			p = hdr;
		}
	}
	for (q = p; *q != 0 && *q != '@' && *q != ';' && *q != '>' && *q != ' ' && o + 1 < cap; q++) {
		if ((*q >= '0' && *q <= '9') || (*q == '+' && o == 0)) {
			out[o++] = *q;
		}
	}
	out[o] = 0;
	if (o == 0) {
		strlcpy(out, "unknown", cap);
	}
}

static size_t
ims_call_in_reply_build(char *resp, size_t cap, int code, const char *reason, const char *extra_hdrs,
    const char *ctype, const uint8_t *body, size_t blen)
{
	char lip[64], tofull[280];
	int rl;

	ims_call_local_ip(lip, sizeof(lip));
	if (ims_find(ic.in_to, ";tag=") == NULL && ic.local_tag[0] != 0) {
		snprintf(tofull, sizeof(tofull), "%s;tag=%s", ic.in_to, ic.local_tag);
	} else {
		strlcpy(tofull, ic.in_to, sizeof(tofull));
	}
	if (body != NULL && blen != 0) {
		rl = snprintf(resp, cap,
		    "SIP/2.0 %d %s\r\n"
		    "%s"
		    "%s"
		    "From: %s\r\n"
		    "To: %s\r\n"
		    "Call-ID: %s\r\n"
		    "CSeq: %s\r\n"
		    "Contact: <sip:%s@[%s]:5071;transport=udp>;+g.3gpp.icsi-ref=\"urn%%3Aurn-7%%3A3gpp-service.ims.icsi.mmtel\"\r\n"
		    "Allow: INVITE, ACK, CANCEL, BYE, PRACK, UPDATE, OPTIONS, MESSAGE, NOTIFY, INFO\r\n"
		    "%s"
		    "Content-Type: %s\r\n"
		    "Content-Length: %u\r\n\r\n",
		    code, reason, ic.in_vias, ic.in_rroutes, ic.in_from, tofull, ic.call_id, ic.in_cseq,
		    cp.imsi, lip, extra_hdrs != NULL ? extra_hdrs : "",
		    ctype != NULL ? ctype : "application/sdp", (unsigned)blen);
	} else {
		rl = snprintf(resp, cap,
		    "SIP/2.0 %d %s\r\n"
		    "%s"
		    "%s"
		    "From: %s\r\n"
		    "To: %s\r\n"
		    "Call-ID: %s\r\n"
		    "CSeq: %s\r\n"
		    "Contact: <sip:%s@[%s]:5071;transport=udp>;+g.3gpp.icsi-ref=\"urn%%3Aurn-7%%3A3gpp-service.ims.icsi.mmtel\"\r\n"
		    "%s"
		    "Content-Length: 0\r\n\r\n",
		    code, reason, ic.in_vias, ic.in_rroutes, ic.in_from, tofull, ic.call_id, ic.in_cseq,
		    cp.imsi, lip, extra_hdrs != NULL ? extra_hdrs : "");
	}
	if (rl <= 0 || (size_t)rl >= cap) {
		return 0;
	}
	if (body != NULL && blen != 0) {
		if ((size_t)rl + blen >= cap) {
			return 0;
		}
		memcpy(resp + rl, body, blen);
		rl += (int)blen;
	}
	return (size_t)rl;
}

static void
ims_call_in_reply_send(int code, const char *reason, const char *extra_hdrs, const char *ctype,
    const uint8_t *body, size_t blen)
{
	static char resp[1800];
	size_t rl = ims_call_in_reply_build(resp, sizeof(resp), code, reason, extra_hdrs, ctype, body, blen);

	if (rl != 0) {
		(void)ims_udp_xchg(resp, rl, 5070, cp.ims_srv_port_s);
	}
}

static void
ims_call_accept_invite_locked(const uint8_t *b, size_t n, uint64_t now)
{
	char cid[120], from[240], to[240], cseq[80], contact[240], req[160];
	const uint8_t *body = NULL;
	size_t blen = 0;
	uint64_t rnd = now ^ 0x4b71a3u;

	if (!ims_hdr_copy(b, n, "call-id", cid, sizeof(cid)) ||
	    !ims_hdr_copy(b, n, "from", from, sizeof(from)) ||
	    !ims_hdr_copy(b, n, "to", to, sizeof(to)) ||
	    !ims_hdr_copy(b, n, "cseq", cseq, sizeof(cseq))) {
		return;
	}
	bzero(&ic, sizeof(ic));
	ic.state = IMS_CALL_INCOMING;
	ic.incoming = true;
	ic.local_port = IMS_CALL_RTP_PORT;
	ic.codec_pt = 98;
	ic.rnd = (uint32_t)rnd;
	ic.start_ms = now;
	ic.tx_ms = now;
	ic.last_code = 180;
	strlcpy(ic.call_id, cid, sizeof(ic.call_id));
	strlcpy(ic.in_from, from, sizeof(ic.in_from));
	strlcpy(ic.in_to, to, sizeof(ic.in_to));
	strlcpy(ic.in_cseq, cseq, sizeof(ic.in_cseq));
	snprintf(ic.local_tag, sizeof(ic.local_tag), "hakios%08x", (unsigned)(rnd ^ 0x91c3u));
	(void)ims_hdr_copy_all(b, n, "via", "Via", ic.in_vias, sizeof(ic.in_vias));
	(void)ims_hdr_copy_all(b, n, "record-route", "Record-Route", ic.in_rroutes, sizeof(ic.in_rroutes));
	if (ims_hdr_copy(b, n, "contact", contact, sizeof(contact))) {
		const char *lt = strchr(contact, '<');
		const char *gt = lt != NULL ? strchr(lt + 1, '>') : NULL;

		if (lt != NULL && gt != NULL && (size_t)(gt - lt - 1) < sizeof(ic.remote_target)) {
			memcpy(ic.remote_target, lt + 1, (size_t)(gt - lt - 1));
			ic.remote_target[gt - lt - 1] = 0;
		}
	}
	ims_call_extract_number(b, n, ic.number, sizeof(ic.number));
	bool sdp_ok = false;
	if (ims_call_body(b, n, &body, &blen) && blen > 0) {
		sdp_ok = ims_call_parse_sdp(body, blen);
	}
	/* diag_start_xudaz */
	say("[gl1491-diag] cp: call: incoming INVITE len=%u blen=%u num=%s sdp_ok=%d pt=%u rport=%u media=%s\n",
	    (unsigned)n, (unsigned)blen, ic.number, sdp_ok ? 1 : 0, (unsigned)ic.codec_pt,
	    (unsigned)ic.remote_port, ic.media_ip);
	/* diag_end_xudaz */
	ic.in_100rel = ims_hdr_copy(b, n, "require", req, sizeof(req)) && ims_find(req, "100rel") != NULL;
	ims_call_set_reason("incoming");
	ims_call_in_reply_send(100, "Trying", NULL, NULL, NULL, 0);
	if (ic.in_100rel) {
		ims_call_in_reply_send(180, "Ringing", "Require: 100rel\r\nRSeq: 1\r\n", NULL, NULL, 0);
	} else {
		ims_call_in_reply_send(180, "Ringing", NULL, NULL, NULL, 0);
	}
}

static bool
ims_call_answer_locked(uint64_t now)
{
	char lip[64], sdp[600];
	size_t sdp_len;

	if (ic.state != IMS_CALL_INCOMING) {
		return false;
	}
	ims_call_local_ip(lip, sizeof(lip));
	sdp_len = ims_call_sdp_pt(sdp, sizeof(sdp), ic.local_port, lip, now, ic.codec_pt ? ic.codec_pt : 98);
	if (sdp_len == 0) {
		return false;
	}
	ic.ok200_len = ims_call_in_reply_build(ic.ok200_msg, sizeof(ic.ok200_msg), 200, "OK", NULL,
	    "application/sdp", (const uint8_t *)sdp, sdp_len);
	if (ic.ok200_len == 0) {
		return false;
	}
	(void)ims_udp_xchg(ic.ok200_msg, ic.ok200_len, 5070, cp.ims_srv_port_s);
	ic.state = IMS_CALL_ACTIVE;
	ic.last_code = 200;
	ic.active_ms = now;
	ic.tx_ms = now;
	ic.retrans = 0;
	ic.ack_received = false;
	ims_call_set_reason("answered");
	ims_call_route_media();
	return true;
}

static void
ims_call_reject_locked(void)
{
	if (ic.state != IMS_CALL_INCOMING) {
		return;
	}
	ims_call_in_reply_send(603, "Decline", NULL, NULL, NULL, 0);
	ic.last_code = 603;
	ic.state = IMS_CALL_ENDED;
	ims_call_set_reason("rejected");
}

static void
ims_call_reply(const uint8_t *b, size_t n, int code, const char *reason, const char *ctype,
    const uint8_t *body, size_t blen, uint64_t now)
{
	char via[320], from[200], to[240], callid[120], cseq[80], tofull[280];
	static char resp[1800];
	int rl;

	if (!ims_hdr_copy(b, n, "via", via, sizeof(via)) ||
	    !ims_hdr_copy(b, n, "from", from, sizeof(from)) ||
	    !ims_hdr_copy(b, n, "to", to, sizeof(to)) ||
	    !ims_hdr_copy(b, n, "call-id", callid, sizeof(callid)) ||
	    !ims_hdr_copy(b, n, "cseq", cseq, sizeof(cseq))) {
		return;
	}
	if (ims_find(to, ";tag=") == NULL) {
		snprintf(tofull, sizeof(tofull), "%s;tag=hakios%08x", to, (unsigned)(now ^ 0x7a11u));
	} else {
		strlcpy(tofull, to, sizeof(tofull));
	}
	if (body != NULL && blen != 0) {
		rl = snprintf(resp, sizeof(resp),
		    "SIP/2.0 %d %s\r\n"
		    "Via: %s\r\n"
		    "From: %s\r\n"
		    "To: %s\r\n"
		    "Call-ID: %s\r\n"
		    "CSeq: %s\r\n"
		    "Content-Type: %s\r\n"
		    "Content-Length: %u\r\n\r\n",
		    code, reason != NULL ? reason : "OK", via, from, tofull, callid, cseq,
		    ctype != NULL ? ctype : "application/sdp", (unsigned)blen);
	} else {
		rl = snprintf(resp, sizeof(resp),
		    "SIP/2.0 %d %s\r\n"
		    "Via: %s\r\n"
		    "From: %s\r\n"
		    "To: %s\r\n"
		    "Call-ID: %s\r\n"
		    "CSeq: %s\r\n"
		    "Content-Length: 0\r\n\r\n",
		    code, reason != NULL ? reason : "OK", via, from, tofull, callid, cseq);
	}
	if (rl <= 0 || (size_t)rl >= sizeof(resp)) {
		return;
	}
	if (body != NULL && blen != 0) {
		if ((size_t)rl + blen >= sizeof(resp)) {
			return;
		}
		memcpy(resp + rl, body, blen);
		rl += (int)blen;
	}
	(void)ims_udp_xchg(resp, (size_t)rl, 5070, cp.ims_srv_port_s);
}

static bool
ims_call_send_invite_locked(const char *number, uint64_t now)
{
	char lip[64], sdp[600];
	size_t sdp_len;
	int n, ec;
	uint64_t rnd = now ^ 0x5c3a91u;

	bzero(&ic, sizeof(ic));
	strlcpy(ic.number, number, sizeof(ic.number));
	ic.local_port = IMS_CALL_RTP_PORT;
	ic.codec_pt = 98;
	ic.start_ms = now;
	ic.tx_ms = now;
	ic.rnd = (uint32_t)rnd;
	ims_call_local_ip(lip, sizeof(lip));
	if (lip[0] == 0) {
		ic.state = IMS_CALL_FAILED;
		ims_call_set_reason("no local ip");
		return false;
	}
	/* China Telecom IMS: the called party is a TEL URI, not sip:<number>@home-domain
	 * (without ;user=phone the network plays "number incorrect"; Honor CN113542512B). */
	if (snprintf(ic.target_uri, sizeof(ic.target_uri), "tel:%s", number) >= (int)sizeof(ic.target_uri)) {
		ic.state = IMS_CALL_FAILED;
		ims_call_set_reason("uri too long");
		return false;
	}
	snprintf(ic.local_tag, sizeof(ic.local_tag), "hakios%08x%04x", (unsigned)ic.rnd,
	    (unsigned)((ic.rnd >> 16) ^ 0x51a7u) & 0xffffu);
	ic.rnd = ic.rnd * 1103515245u + 12345u;
	snprintf(ic.invite_branch, sizeof(ic.invite_branch), "z9hG4bKhakios%08x", (unsigned)ic.rnd);
	ic.rnd = ic.rnd * 1103515245u + 12345u;
	snprintf(ic.call_id, sizeof(ic.call_id), "hakios-call-%08x@[%s]", (unsigned)ic.rnd, lip);
	sdp_len = ims_call_sdp(sdp, sizeof(sdp), ic.local_port, lip, now);
	if (sdp_len == 0) {
		ic.state = IMS_CALL_FAILED;
		ims_call_set_reason("sdp build failed");
		return false;
	}
	n = snprintf(ic.invite_msg, sizeof(ic.invite_msg),
	    "INVITE %s SIP/2.0\r\n"
	    "Via: SIP/2.0/UDP [%s]:5071;branch=%s\r\n"
	    "Max-Forwards: 70\r\n"
	    "From: <%s>;tag=%s\r\n"
	    "To: <%s>\r\n"
	    "Call-ID: %s\r\n"
	    "CSeq: 1 INVITE\r\n"
	    "Route: %s\r\n"
	    "Contact: <sip:%s@[%s]:5071;transport=udp>\r\n"
	    "P-Preferred-Identity: <%s>\r\n"
	    "P-Access-Network-Info: 3GPP-E-UTRAN-FDD\r\n"
	    "Allow: INVITE, ACK, CANCEL, BYE, PRACK, UPDATE, OPTIONS, MESSAGE, NOTIFY, INFO\r\n"
	    "Supported: 100rel\r\n"
	    "User-Agent: Hakios/voLTE\r\n"
	    "Content-Type: application/sdp\r\n"
	    "Content-Length: %u\r\n\r\n",
	    ic.target_uri, lip, ic.invite_branch, cp.ims_public_impu, ic.local_tag, ic.target_uri,
	    ic.call_id, cp.ims_service_route, cp.imsi, lip, cp.ims_public_impu, (unsigned)sdp_len);
	if (n <= 0 || (size_t)n + sdp_len >= sizeof(ic.invite_msg)) {
		ic.state = IMS_CALL_FAILED;
		ims_call_set_reason("invite build failed");
		return false;
	}
	memcpy(ic.invite_msg + n, sdp, sdp_len);
	ic.invite_len = (size_t)n + sdp_len;
	ic.invite_cseq = 1;
	ic.local_cseq = 1;
	ic.state = IMS_CALL_DIALING;
	ec = (int)ims_udp_xchg(ic.invite_msg, ic.invite_len, 5070, cp.ims_srv_port_s);
	say("[gl960-diag] cp: call: INVITE sent=%d len=%u\n", ec == 0 ? 1 : 0, (unsigned)ic.invite_len);
	return true;
}

static void
ims_call_send_prack_locked(uint32_t rseq, uint64_t now)
{
	char lip[64], branch[48], extra[80];
	int n;

	ic.local_cseq++;
	ic.prack_cseq = ic.local_cseq;
	ic.rnd = ic.rnd * 1103515245u + 12345u;
	snprintf(branch, sizeof(branch), "z9hG4bKhakios%08x", (unsigned)ic.rnd);
	ims_call_local_ip(lip, sizeof(lip));
	snprintf(extra, sizeof(extra), "RAck: %u %u INVITE\r\n", (unsigned)rseq, (unsigned)ic.invite_cseq);
	n = snprintf(ic.prack_msg, sizeof(ic.prack_msg),
	    "PRACK %s SIP/2.0\r\n"
	    "Via: SIP/2.0/UDP [%s]:5071;branch=%s\r\n"
	    "Max-Forwards: 70\r\n"
	    "From: <%s>;tag=%s\r\n"
	    "To: <%s>;tag=%s\r\n"
	    "Call-ID: %s\r\n"
	    "CSeq: %u PRACK\r\n"
	    "Route: %s\r\n"
	    "P-Preferred-Identity: <%s>\r\n"
	    "%s"
	    "Content-Length: 0\r\n\r\n",
	    ic.remote_target[0] ? ic.remote_target : ic.target_uri, lip, branch,
	    cp.ims_public_impu, ic.local_tag, ic.target_uri, ic.remote_tag, ic.call_id,
	    (unsigned)ic.prack_cseq, cp.ims_service_route, cp.ims_public_impu, extra);
	if (n <= 0 || (size_t)n >= sizeof(ic.prack_msg)) {
		ic.prack_len = 0;
		return;
	}
	ic.prack_len = (size_t)n;
	(void)ims_udp_xchg(ic.prack_msg, ic.prack_len, 5070, cp.ims_srv_port_s);
	say("[gl960-diag] cp: call: PRACK sent rseq=%u cseq=%u\n", (unsigned)rseq, (unsigned)ic.prack_cseq);
}

static bool
ims_call_send_ack_locked(uint64_t now)
{
	char lip[64], branch[48];
	int n;

	ic.rnd = ic.rnd * 1103515245u + 12345u;
	snprintf(branch, sizeof(branch), "z9hG4bKhakios%08x", (unsigned)ic.rnd);
	ims_call_local_ip(lip, sizeof(lip));
	n = snprintf(ic.ack_msg, sizeof(ic.ack_msg),
	    "ACK %s SIP/2.0\r\n"
	    "Via: SIP/2.0/UDP [%s]:5071;branch=%s\r\n"
	    "Max-Forwards: 70\r\n"
	    "From: <%s>;tag=%s\r\n"
	    "To: <%s>;tag=%s\r\n"
	    "Call-ID: %s\r\n"
	    "CSeq: %u ACK\r\n"
	    "Route: %s\r\n"
	    "P-Preferred-Identity: <%s>\r\n"
	    "Content-Length: 0\r\n\r\n",
	    ic.remote_target[0] ? ic.remote_target : ic.target_uri, lip, branch,
	    cp.ims_public_impu, ic.local_tag, ic.target_uri, ic.remote_tag, ic.call_id,
	    (unsigned)ic.invite_cseq, cp.ims_service_route, cp.ims_public_impu);
	if (n <= 0 || (size_t)n >= sizeof(ic.ack_msg)) {
		ic.ack_len = 0;
		return false;
	}
	ic.ack_len = (size_t)n;
	(void)ims_udp_xchg(ic.ack_msg, ic.ack_len, 5070, cp.ims_srv_port_s);
	say("[gl960-diag] cp: call: ACK sent cseq=%u\n", (unsigned)ic.invite_cseq);
	return true;
}

static void
ims_call_send_bye_locked(uint64_t now)
{
	char lip[64], branch[48], msg[900];
	int n;

	if (ic.bye_sent) {
		return;
	}
	ic.local_cseq++;
	ic.bye_cseq = ic.local_cseq;
	ic.rnd = ic.rnd * 1103515245u + 12345u;
	snprintf(branch, sizeof(branch), "z9hG4bKhakios%08x", (unsigned)ic.rnd);
	ims_call_local_ip(lip, sizeof(lip));
	if (ic.incoming) {
		char from_hdr[280];

		if (ims_find(ic.in_to, ";tag=") == NULL && ic.local_tag[0] != 0) {
			snprintf(from_hdr, sizeof(from_hdr), "%s;tag=%s", ic.in_to, ic.local_tag);
		} else {
			strlcpy(from_hdr, ic.in_to, sizeof(from_hdr));
		}
		n = snprintf(msg, sizeof(msg),
		    "BYE %s SIP/2.0\r\n"
		    "Via: SIP/2.0/UDP [%s]:5071;branch=%s\r\n"
		    "Max-Forwards: 70\r\n"
		    "From: %s\r\n"
		    "To: %s\r\n"
		    "Call-ID: %s\r\n"
		    "CSeq: %u BYE\r\n"
		    "Route: %s\r\n"
		    "P-Preferred-Identity: <%s>\r\n"
		    "Content-Length: 0\r\n\r\n",
		    ic.remote_target[0] ? ic.remote_target : cp.ims_public_impu, lip, branch,
		    from_hdr, ic.in_from, ic.call_id,
		    (unsigned)ic.bye_cseq, cp.ims_service_route, cp.ims_public_impu);
	} else {
		n = snprintf(msg, sizeof(msg),
		    "BYE %s SIP/2.0\r\n"
		    "Via: SIP/2.0/UDP [%s]:5071;branch=%s\r\n"
		    "Max-Forwards: 70\r\n"
		    "From: <%s>;tag=%s\r\n"
		    "To: <%s>;tag=%s\r\n"
		    "Call-ID: %s\r\n"
		    "CSeq: %u BYE\r\n"
		    "Route: %s\r\n"
		    "P-Preferred-Identity: <%s>\r\n"
		    "Content-Length: 0\r\n\r\n",
		    ic.remote_target[0] ? ic.remote_target : ic.target_uri, lip, branch,
		    cp.ims_public_impu, ic.local_tag, ic.target_uri, ic.remote_tag, ic.call_id,
		    (unsigned)ic.bye_cseq, cp.ims_service_route, cp.ims_public_impu);
	}
	if (n > 0 && (size_t)n < sizeof(msg)) {
		(void)ims_udp_xchg(msg, (size_t)n, 5070, cp.ims_srv_port_s);
		ic.bye_sent = true;
		ic.state = IMS_CALL_ENDING;
		if (ic.ending_ms == 0) {
			ic.ending_ms = now;
		}
		say("[gl960-diag] cp: call: BYE sent cseq=%u\n", (unsigned)ic.bye_cseq);
	}
}

static void
ims_call_send_cancel_locked(uint64_t now)
{
	char lip[64], msg[900];
	int n;

	if (ic.cancel_sent) {
		return;
	}
	ims_call_local_ip(lip, sizeof(lip));
	n = snprintf(msg, sizeof(msg),
	    "CANCEL %s SIP/2.0\r\n"
	    "Via: SIP/2.0/UDP [%s]:5071;branch=%s\r\n"
	    "Max-Forwards: 70\r\n"
	    "From: <%s>;tag=%s\r\n"
	    "To: <%s>\r\n"
	    "Call-ID: %s\r\n"
	    "CSeq: %u CANCEL\r\n"
	    "Route: %s\r\n"
	    "P-Preferred-Identity: <%s>\r\n"
	    "Content-Length: 0\r\n\r\n",
	    ic.target_uri, lip, ic.invite_branch, cp.ims_public_impu, ic.local_tag, ic.target_uri,
	    ic.call_id, (unsigned)ic.invite_cseq, cp.ims_service_route, cp.ims_public_impu);
	if (n > 0 && (size_t)n < sizeof(msg)) {
		(void)ims_udp_xchg(msg, (size_t)n, 5070, cp.ims_srv_port_s);
		ic.cancel_sent = true;
		ic.state = IMS_CALL_ENDING;
		if (ic.ending_ms == 0) {
			ic.ending_ms = now;
		}
		say("[gl960-diag] cp: call: CANCEL sent cseq=%u\n", (unsigned)ic.invite_cseq);
	}
}

static void
ims_call_hangup_locked(uint64_t now)
{
	if (ic.state == IMS_CALL_IDLE || ic.state == IMS_CALL_ENDED || ic.state == IMS_CALL_FAILED ||
	    ic.state == IMS_CALL_ENDING) {
		return;
	}
	if (ic.state == IMS_CALL_INCOMING) {
		ims_call_reject_locked();
	} else if (ic.state == IMS_CALL_ACTIVE) {
		ims_call_send_bye_locked(now);
	} else {
		ims_call_send_cancel_locked(now);
	}
}

static bool
ims_call_handle_response_locked(const uint8_t *b, size_t n, int code, uint64_t now)
{
	char cid[120], cseq[80], to[240], contact[240], tmp[80], method[24];
	const uint8_t *body = NULL;
	size_t blen = 0;
	char *m;
	size_t k;

	if (ic.state == IMS_CALL_IDLE || ic.state == IMS_CALL_ENDED || ic.state == IMS_CALL_FAILED) {
		return false;
	}
	if (!ims_hdr_copy(b, n, "call-id", cid, sizeof(cid)) || strcmp(cid, ic.call_id) != 0) {
		return false;
	}
	if (!ims_hdr_copy(b, n, "cseq", cseq, sizeof(cseq))) {
		return false;
	}
	m = cseq;
	while (*m >= '0' && *m <= '9') {
		m++;
	}
	while (*m == ' ' || *m == '\t') {
		m++;
	}
	strlcpy(method, m, sizeof(method));
	for (k = strlen(method); k > 0 && (method[k - 1] == ' ' || method[k - 1] == '\t' ||
	    method[k - 1] == '\r'); k--) {
		method[k - 1] = 0;
	}
	(void)ims_call_body(b, n, &body, &blen);
	ic.last_code = code;
	if (code < 200) {
		ic.provisional_seen = true;
		if (code > 100) {
			if (ims_hdr_copy(b, n, "to", to, sizeof(to)) && ims_call_param(to, "tag=", tmp, sizeof(tmp)) &&
			    ic.remote_tag[0] == 0) {
				strlcpy(ic.remote_tag, tmp, sizeof(ic.remote_tag));
			}
			if (ic.remote_target[0] == 0 && ims_hdr_copy(b, n, "contact", contact, sizeof(contact))) {
				(void)ims_sip_uri_extract(contact, ic.remote_target, sizeof(ic.remote_target));
			}
			if (ic.state == IMS_CALL_DIALING) {
				ic.state = IMS_CALL_EARLY;
			}
			if (body != NULL && blen > 0 && body[0] == 'v') {
				(void)ims_call_parse_sdp(body, blen);
			}
		}
		if (ims_hdr_copy(b, n, "rseq", tmp, sizeof(tmp))) {
			uint32_t rs = ims_call_uint(tmp);

			if (rs > 0) {
				if (rs == ic.rseq) {
					if (ic.prack_len != 0) {
						(void)ims_udp_xchg(ic.prack_msg, ic.prack_len, 5070, cp.ims_srv_port_s);
					}
				} else {
					ic.rseq = rs;
					ims_call_send_prack_locked(rs, now);
				}
			}
		}
		if (code > 100) {
			char rh[72];

			rh[0] = 0;
			(void)ims_hdr_copy(b, n, "reason", rh, sizeof(rh));
			say("[gl960-diag] cp: call: rsp %d early method=%s reason=%s\n", code, method,
			    rh[0] != 0 ? rh : "-");
		}
		return true;
	}
	if (strcmp(method, "INVITE") == 0) {
		if (code >= 200 && code < 300) {
			if (ims_hdr_copy(b, n, "to", to, sizeof(to)) && ims_call_param(to, "tag=", tmp, sizeof(tmp))) {
				strlcpy(ic.remote_tag, tmp, sizeof(ic.remote_tag));
			}
			if (ims_hdr_copy(b, n, "contact", contact, sizeof(contact))) {
				(void)ims_sip_uri_extract(contact, ic.remote_target, sizeof(ic.remote_target));
			}
			if (ic.remote_target[0] == 0) {
				strlcpy(ic.remote_target, ic.target_uri, sizeof(ic.remote_target));
			}
			if (body != NULL && blen > 0 && body[0] == 'v') {
				(void)ims_call_parse_sdp(body, blen);
			}
			if (ic.remote_tag[0] == 0) {
				ic.state = IMS_CALL_FAILED;
				ims_call_set_reason("no to-tag");
				return true;
			}
			if (!ic.ack_sent) {
				(void)ims_call_send_ack_locked(now);
				ic.ack_sent = true;
			} else if (ic.ack_len != 0) {
				(void)ims_udp_xchg(ic.ack_msg, ic.ack_len, 5070, cp.ims_srv_port_s);
			}
			if (ic.cancel_sent) {
				ims_call_send_bye_locked(now);
			} else if (ic.media_ready) {
				ic.state = IMS_CALL_ACTIVE;
				ic.active_ms = now;
			} else {
				ic.state = IMS_CALL_FAILED;
				ims_call_set_reason("no media");
			}
		} else {
			if (ic.cancel_sent && code == 487) {
				ic.state = IMS_CALL_ENDED;
				ims_call_set_reason("cancelled");
			} else {
				ic.state = IMS_CALL_FAILED;
				snprintf(ic.reason, sizeof(ic.reason), "sip %d", code);
			}
		}
	} else if (strcmp(method, "BYE") == 0) {
		if (code >= 200) {
			ic.state = IMS_CALL_ENDED;
		}
	} else if (strcmp(method, "PRACK") == 0) {
		if (code >= 300) {
			say("[gl960-diag] cp: call: PRACK failed %d\n", code);
		}
	} else if (strcmp(method, "CANCEL") == 0) {
		/* final response to CANCEL; the INVITE's 487 ends the call */
	} else if (strcmp(method, "UPDATE") == 0) {
		if (code >= 300) {
			say("[gl960-diag] cp: call: UPDATE failed %d\n", code);
		}
	}
	say("[gl960-diag] cp: call: rsp %d method=%s state=%s\n", code, method, ims_call_state_name());
	return true;
}

static void
ims_call_handle_request_locked(const uint8_t *b, size_t n, uint64_t now)
{
	bool is_bye = n >= 4 && memcmp(b, "BYE ", 4) == 0;
	bool is_ack = n >= 4 && memcmp(b, "ACK ", 4) == 0;
	bool is_cancel = n >= 7 && memcmp(b, "CANCEL ", 7) == 0;
	bool is_invite = n >= 7 && memcmp(b, "INVITE ", 7) == 0;
	bool is_update = n >= 7 && memcmp(b, "UPDATE ", 7) == 0;
	bool is_prack = n >= 6 && memcmp(b, "PRACK ", 6) == 0;
	bool is_info = n >= 5 && memcmp(b, "INFO ", 5) == 0;
	char cid[120];
	const uint8_t *body = NULL;
	size_t blen = 0;

	if (!ims_hdr_copy(b, n, "call-id", cid, sizeof(cid))) {
		return;
	}
	if (ic.state != IMS_CALL_IDLE && ic.state != IMS_CALL_ENDED && ic.state != IMS_CALL_FAILED &&
	    strcmp(cid, ic.call_id) == 0) {
		if (is_ack) {
			ic.ack_received = true;
		} else if (is_bye) {
			ims_call_reply(b, n, 200, "OK", NULL, NULL, 0, now);
			ic.state = IMS_CALL_ENDED;
			ims_call_set_reason("remote bye");
		} else if (is_cancel && ic.state == IMS_CALL_INCOMING) {
			ims_call_reply(b, n, 200, "OK", NULL, NULL, 0, now);
			ims_call_in_reply_send(487, "Request Terminated", NULL, NULL, NULL, 0);
			ic.last_code = 487;
			ic.state = IMS_CALL_ENDED;
			ims_call_set_reason("remote cancel");
		} else if (is_invite && ic.state == IMS_CALL_INCOMING) {
			if (ic.in_100rel) {
				ims_call_in_reply_send(180, "Ringing", "Require: 100rel\r\nRSeq: 1\r\n", NULL, NULL, 0);
			} else {
				ims_call_in_reply_send(180, "Ringing", NULL, NULL, NULL, 0);
			}
		} else if (is_update) {
			if (ims_call_body(b, n, &body, &blen) && blen > 0) {
				char sdp[600], lip[64];
				size_t sl;

				(void)ims_call_parse_sdp(body, blen);
				ims_call_local_ip(lip, sizeof(lip));
				sl = ims_call_sdp(sdp, sizeof(sdp), ic.local_port, lip, now);
				if (sl != 0) {
					ims_call_reply(b, n, 200, "OK", "application/sdp", (const uint8_t *)sdp, sl, now);
				} else {
					ims_call_reply(b, n, 200, "OK", NULL, NULL, 0, now);
				}
			} else {
				ims_call_reply(b, n, 200, "OK", NULL, NULL, 0, now);
			}
		} else if (is_invite) {
			char sdp[600], lip[64];
			size_t sl;

			if (ims_call_body(b, n, &body, &blen) && blen > 0) {
				(void)ims_call_parse_sdp(body, blen);
			}
			ims_call_local_ip(lip, sizeof(lip));
			sl = ims_call_sdp(sdp, sizeof(sdp), ic.local_port, lip, now);
			if (sl != 0) {
				ims_call_reply(b, n, 200, "OK", "application/sdp", (const uint8_t *)sdp, sl, now);
			} else {
				ims_call_reply(b, n, 200, "OK", NULL, NULL, 0, now);
			}
		} else if (is_cancel || is_prack || is_info) {
			ims_call_reply(b, n, 200, "OK", NULL, NULL, 0, now);
		}
		return;
	}
	if (is_invite) {
		if ((ic.state == IMS_CALL_IDLE || ic.state == IMS_CALL_ENDED || ic.state == IMS_CALL_FAILED) &&
		    cp.ims_registered && imsp.addressed) {
			ims_call_accept_invite_locked(b, n, now);
		} else {
			ims_call_reply(b, n, 486, "Busy Here", NULL, NULL, 0, now);
		}
	}
}

static void
ims_call_tick_locked(uint64_t now)
{
	if (ic.state == IMS_CALL_DIALING) {
		uint64_t interval = 500u << (ic.retrans > 3 ? 3 : ic.retrans);

		if (ic.start_ms != 0 && now - ic.start_ms > 32000u) {
			ic.state = IMS_CALL_FAILED;
			ims_call_set_reason("timeout");
		} else if (!ic.provisional_seen && ic.invite_len != 0 && now - ic.tx_ms >= interval) {
			(void)ims_udp_xchg(ic.invite_msg, ic.invite_len, 5070, cp.ims_srv_port_s);
			ic.tx_ms = now;
			if (ic.retrans < 8) {
				ic.retrans++;
			}
		}
	} else if (ic.state == IMS_CALL_INCOMING) {
		if (ic.start_ms != 0 && now - ic.start_ms > 65000u) {
			ims_call_in_reply_send(480, "Temporarily Unavailable", NULL, NULL, NULL, 0);
			ic.last_code = 480;
			ic.state = IMS_CALL_ENDED;
			ims_call_set_reason("no answer");
		}
	} else if (ic.state == IMS_CALL_ACTIVE) {
		if (ic.incoming && !ic.ack_received && ic.ok200_len != 0 && ic.retrans < 6) {
			uint64_t interval = 500u << (ic.retrans > 3 ? 3 : ic.retrans);

			if (now - ic.tx_ms >= interval) {
				(void)ims_udp_xchg(ic.ok200_msg, ic.ok200_len, 5070, cp.ims_srv_port_s);
				ic.tx_ms = now;
				ic.retrans++;
			}
		}
	} else if (ic.state == IMS_CALL_EARLY) {
		if (ic.start_ms != 0 && now - ic.start_ms > 120000u) {
			ims_call_hangup_locked(now);
		}
	} else if (ic.state == IMS_CALL_ENDING) {
		if (ic.ending_ms == 0) {
			ic.ending_ms = now;
		}
		if (now - ic.ending_ms > 8000u) {
			ic.state = IMS_CALL_ENDED;
		}
	}
}

static bool
ims_call_is_request(const uint8_t *b, size_t n)
{
	if (n < 5) {
		return false;
	}
	return memcmp(b, "INVITE ", 7) == 0 || memcmp(b, "ACK ", 4) == 0 || memcmp(b, "BYE ", 4) == 0 ||
	    memcmp(b, "CANCEL ", 7) == 0 || memcmp(b, "PRACK ", 6) == 0 || memcmp(b, "UPDATE ", 7) == 0 ||
	    memcmp(b, "INFO ", 5) == 0;
}

static bool
ims_call_handle_response(const uint8_t *b, size_t n, int code, uint64_t now)
{
	bool r;

	lck_mtx_lock(&ic_lock);
	r = ims_call_handle_response_locked(b, n, code, now);
	lck_mtx_unlock(&ic_lock);
	return r;
}

static void
ims_call_handle_request(const uint8_t *b, size_t n, uint64_t now)
{
	lck_mtx_lock(&ic_lock);
	ims_call_handle_request_locked(b, n, now);
	lck_mtx_unlock(&ic_lock);
}

static void
ims_call_tick(uint64_t now)
{
	lck_mtx_lock(&ic_lock);
	ims_call_tick_locked(now);
	lck_mtx_unlock(&ic_lock);
}

static void
ims_rx_drain(uint64_t now, int *reg_code)
{
	static uint8_t b[4096];

	if (ims_rx_so == NULL) {
		return;
	}
	for (int i = 0; i < 32; i++) {
		struct msghdr mh;
		struct iovec iov;
		size_t rl = 0;
		errno_t re;

		bzero(&mh, sizeof(mh));
		bzero(&iov, sizeof(iov));
		iov.iov_base = b;
		iov.iov_len = sizeof(b);
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		re = sock_receive(ims_rx_so, &mh, MSG_DONTWAIT, &rl);
		if (re != 0 || rl < 12) {
			break;
		}
		if (rl >= 8 && memcmp(b, "MESSAGE ", 8) == 0) {
			ims_sms_handle_request(b, rl, now);
			continue;
		}
		if (ims_call_is_request(b, rl)) {
			ims_call_handle_request(b, rl, now);
			continue;
		}
		if (memcmp(b, "SIP/2.0 ", 8) == 0 && b[8] >= '1' && b[8] <= '6' &&
		    b[9] >= '0' && b[9] <= '9' && b[10] >= '0' && b[10] <= '9') {
			int code = (b[8] - '0') * 100 + (b[9] - '0') * 10 + (b[10] - '0');
			char cseq[96];
			bool is_reg, is_msg;

			if (code < 200) {
				(void)ims_call_handle_response(b, rl, code, now);
				continue;       /* provisional response */
			}
			is_reg = ims_hdr_copy(b, rl, "cseq", cseq, sizeof(cseq)) &&
			    ims_find(cseq, "REGISTER") != NULL;
			is_msg = ims_hdr_copy(b, rl, "cseq", cseq, sizeof(cseq)) &&
			    ims_find(cseq, "MESSAGE") != NULL;
			if (reg_code != NULL && is_reg) {
				if (code == 200) {
					uint32_t exp = ims_parse_expires(b, rl);

					ims_save_reg_hdrs(b, rl);
					if (exp == 0) {
						exp = cp.ims_expires_s != 0 ? cp.ims_expires_s : 600;
					}
					cp.ims_expires_s = exp;
					cp.ims_registered = true;
					cp.ims_refresh_ms = now + (uint64_t)exp * 800u;
				} else {
					cp.ims_refresh_ms = now + 30000u;
				}
				*reg_code = code;
			} else if (is_msg) {
				ims_sms_handle_sip_reply(code);
			} else {
				(void)ims_call_handle_response(b, rl, code, now);
			}
		}
	}
	bzero(b, sizeof(b));
}

static int
ims_hexval(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	return -1;
}

/*
 * imagent (which carries Messages' SMS) runs as mobile (uid 501); root and mobile may use these.
 * Non-root sysctl writes also need CTLFLAG_ANYBODY on the sms_tx OID (kern_newsysctl.c checks it
 * before the handler); the handler still enforces ims_sms_cred_ok().
 */
static bool
ims_sms_cred_ok(void)
{
	kauth_cred_t cred = kauth_cred_get();

	return kauth_cred_issuser(cred) || kauth_cred_getuid(cred) == 501;
}

static int
ims_sms_status_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char line[256], uri[32] = "";
	uint8_t pending, active;
	bool ready;

	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	if (!ims_sms_cred_ok()) {
		return EPERM;
	}
	if (cp.smsc_len != 0 && ims_smsc_uri(cp.smsc, cp.smsc_len, uri, sizeof(uri))) {
		/* uri is the SMSC as a tel: URI */
	} else {
		uri[0] = 0;
	}
	lck_mtx_lock(&pdp_lock);
	pending = ims_tx_pending;
	active = ims_tx_active;
	lck_mtx_unlock(&pdp_lock);
	ready = cp.ims_registered && uri[0] != 0 && cp.ims_public_impu[0] != 0 && cp.ims_service_route[0] != 0;
	snprintf(line, sizeof(line), "reg=%d ready=%d refresh_ms=%llu smsc_uri=%s impu=%s pending=%u busy=%u",
	    cp.ims_registered ? 1 : 0, ready ? 1 : 0, (unsigned long long)cp.ims_refresh_ms,
	    uri[0] != 0 ? uri : "-", cp.ims_public_impu[0] != 0 ? cp.ims_public_impu : "-", pending, active);
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}

static int
ims_sms_tx_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char hex[520];
	uint8_t tmp[256];
	size_t len, n;
	int e;

	if (req->newptr == USER_ADDR_NULL) {
		return SYSCTL_OUT(req, "", 1);
	}
	if (!ims_sms_cred_ok()) {
		return EPERM;
	}
	if (req->newlen == 0 || req->newlen >= sizeof(hex)) {
		return EINVAL;
	}
	bzero(hex, sizeof(hex));
	e = SYSCTL_IN(req, hex, req->newlen);
	if (e != 0) {
		return e;
	}
	hex[req->newlen] = 0;
	len = strlen(hex);
	while (len > 0 && (hex[len - 1] == '\n' || hex[len - 1] == '\r' || hex[len - 1] == ' ' ||
	    hex[len - 1] == '\t')) {
		hex[--len] = 0;
	}
	if (len == 0 || (len & 1u) != 0 || len > 510) {
		return EINVAL;
	}
	n = len / 2;
	for (size_t i = 0; i < n; i++) {
		int hi = ims_hexval(hex[2 * i]), lo = ims_hexval(hex[2 * i + 1]);

		if (hi < 0 || lo < 0) {
			return EINVAL;
		}
		tmp[i] = (uint8_t)((hi << 4) | lo);
	}
	lck_mtx_lock(&pdp_lock);
	if (ims_tx_pending || ims_tx_active) {
		lck_mtx_unlock(&pdp_lock);
		bzero(tmp, sizeof(tmp));
		bzero(hex, sizeof(hex));
		return EAGAIN;
	}
	memcpy(ims_tx_buf, tmp, n);
	ims_tx_len = (uint8_t)n;
	ims_tx_pending = 1;
	lck_mtx_unlock(&pdp_lock);
	bzero(tmp, sizeof(tmp));
	bzero(hex, sizeof(hex));
	return 0;
}

static int
ims_sms_rx_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char line[600];
	uint8_t have = 0;
	int e;

	if (req->newptr != USER_ADDR_NULL) {
		return EPERM;
	}
	if (!ims_sms_cred_ok()) {
		return EPERM;
	}
	line[0] = 0;
	lck_mtx_lock(&pdp_lock);
	if (ims_sms_ev_head != ims_sms_ev_tail) {
		struct ims_sms_ev *ev = &ims_sms_evq[ims_sms_ev_head];

		have = 1;
		if (ev->kind == 1) {
			size_t o = (size_t)snprintf(line, sizeof(line), "tpdu:");

			for (size_t i = 0; i < ev->len && o + 3 < sizeof(line); i++) {
				o += (size_t)snprintf(line + o, sizeof(line) - o, "%02x", ev->data[i]);
			}
		} else if (ev->kind == 2) {
			snprintf(line, sizeof(line), "ack:%u", (unsigned)ev->ref);
		} else {
			snprintf(line, sizeof(line), "err:%u:%u", (unsigned)ev->code, (unsigned)ev->ref);
		}
	}
	lck_mtx_unlock(&pdp_lock);
	e = SYSCTL_OUT(req, line, strlen(line) + 1);
	if (e == 0 && have && req->oldptr != USER_ADDR_NULL) {
		lck_mtx_lock(&pdp_lock);
		if (ims_sms_ev_head != ims_sms_ev_tail) {
			bzero(&ims_sms_evq[ims_sms_ev_head], sizeof(ims_sms_evq[0]));
			ims_sms_ev_head = (uint8_t)((ims_sms_ev_head + 1u) % IMS_SMS_EVQ);
		}
		lck_mtx_unlock(&pdp_lock);
	}
	return e;
}

static bool
ims_call_emergency(const char *num)
{
	static const char *const list[] = { "110", "112", "119", "120", "122", "911", "999", "000",
	    "101", "111", "118", "102", NULL };

	for (int i = 0; list[i] != NULL; i++) {
		if (strcmp(num, list[i]) == 0) {
			return true;
		}
	}
	return false;
}

static int
ims_call_sysctl SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char line[768], cmd[128], lip[64];
	size_t len;
	int e;
	uint64_t now = now_ms();

	if (req->newptr != USER_ADDR_NULL) {
		if (!ims_sms_cred_ok()) {
			return EPERM;
		}
		if (req->newlen == 0 || req->newlen >= sizeof(cmd)) {
			return EINVAL;
		}
		bzero(cmd, sizeof(cmd));
		e = SYSCTL_IN(req, cmd, req->newlen);
		if (e != 0) {
			return e;
		}
		cmd[sizeof(cmd) - 1] = 0;
		len = strlen(cmd);
		while (len > 0 && (cmd[len - 1] == '\n' || cmd[len - 1] == '\r' || cmd[len - 1] == ' ' ||
		    cmd[len - 1] == '\t')) {
			cmd[--len] = 0;
		}
		if (strncmp(cmd, "dial ", 5) == 0) {
			char *num = cmd + 5;

			while (*num == ' ' || *num == '\t') {
				num++;
			}
			len = strlen(num);
			if (len == 0 || len >= sizeof(ic.number)) {
				return EINVAL;
			}
			for (size_t i = 0; i < len; i++) {
				char c = num[i];

				if (!((c >= '0' && c <= '9') || c == '+' || c == '*' || c == '#')) {
					return EINVAL;
				}
			}
			if (ims_call_emergency(num)) {
				return ENOTSUP;
			}
			lck_mtx_lock(&ic_lock);
			if (ic.state != IMS_CALL_IDLE && ic.state != IMS_CALL_ENDED &&
			    ic.state != IMS_CALL_FAILED) {
				lck_mtx_unlock(&ic_lock);
				return EBUSY;
			}
			if (!cp.ims_registered || cp.ims_public_impu[0] == 0 || cp.ims_service_route[0] == 0 ||
			    !imsp.addressed || cp.imsi[0] == 0) {
				lck_mtx_unlock(&ic_lock);
				return ENETDOWN;
			}
			(void)ims_call_send_invite_locked(num, now);
			e = ic.state == IMS_CALL_FAILED ? EIO : 0;
			lck_mtx_unlock(&ic_lock);
			return e;
		}
		if (strncmp(cmd, "dtmf ", 5) == 0) {
			const char *d = cmd + 5;
			uint8_t code;

			while (*d == ' ' || *d == '\t') {
				d++;
			}
			if (d[0] == 0 || d[1] != 0) {
				return EINVAL;
			}
			if (d[0] >= '0' && d[0] <= '9') {
				code = (uint8_t)(d[0] - '0');
			} else if (d[0] == '*') {
				code = 10;
			} else if (d[0] == '#') {
				code = 11;
			} else {
				return EINVAL;
			}
			lck_mtx_lock(&ic_lock);
			if (ic.state != IMS_CALL_ACTIVE) {
				lck_mtx_unlock(&ic_lock);
				return EAGAIN;
			}
			ic.dtmf_digit = code;
			ic.dtmf_seq++;
			lck_mtx_unlock(&ic_lock);
			return 0;
		}
		if (strncmp(cmd, "mute ", 5) == 0) {
			const char *v = cmd + 5;

			while (*v == ' ' || *v == '\t') {
				v++;
			}
			if ((v[0] != '0' && v[0] != '1') || v[1] != 0) {
				return EINVAL;
			}
			lck_mtx_lock(&ic_lock);
			ic.muted = (uint8_t)(v[0] == '1');
			lck_mtx_unlock(&ic_lock);
			return 0;
		}
		if (strcmp(cmd, "answer") == 0) {
			bool ok;

			lck_mtx_lock(&ic_lock);
			ok = ims_call_answer_locked(now);
			lck_mtx_unlock(&ic_lock);
			return ok ? 0 : EAGAIN;
		}
		if (strcmp(cmd, "reject") == 0) {
			lck_mtx_lock(&ic_lock);
			ims_call_reject_locked();
			lck_mtx_unlock(&ic_lock);
			return 0;
		}
		if (strcmp(cmd, "hangup") == 0 || strcmp(cmd, "cancel") == 0) {
			lck_mtx_lock(&ic_lock);
			ims_call_hangup_locked(now);
			lck_mtx_unlock(&ic_lock);
			return 0;
		}
		return EINVAL;
	}
	if (!ims_sms_cred_ok()) {
		return EPERM;
	}
	ims_call_local_ip(lip, sizeof(lip));
	lck_mtx_lock(&ic_lock);
	snprintf(line, sizeof(line),
	    "state=%s number=%s remote=%s rport=%u lip=%s codec=AMR-NB pt=%u last=%d reason=%s elapsed_ms=%llu dtmf_seq=%u dtmf_digit=%u muted=%u",
	    ims_call_state_name(), ic.number, ic.media_ready ? ic.media_ip : "", (unsigned)ic.remote_port,
	    imsp.addressed ? lip : "", (unsigned)ic.codec_pt, ic.last_code, ic.reason,
	    (unsigned long long)(ic.state == IMS_CALL_ACTIVE && now >= ic.active_ms ? now - ic.active_ms :
	      (ic.start_ms != 0 && now >= ic.start_ms && ic.state != IMS_CALL_IDLE ? now - ic.start_ms : 0)),
	    (unsigned)ic.dtmf_seq, (unsigned)ic.dtmf_digit, (unsigned)ic.muted);
	lck_mtx_unlock(&ic_lock);
	return SYSCTL_OUT(req, line, strlen(line) + 1);
}

SYSCTL_PROC(_kern_hakios_cp_ims, OID_AUTO, call, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    ims_call_sysctl, "A", "VoLTE call: write dial <number>, dtmf <digit>, mute <0|1> or hangup; read call state/media (root and mobile)");
SYSCTL_PROC(_kern_hakios_cp_ims, OID_AUTO, status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    ims_sms_status_sysctl, "A", "IMS registration and SMS readiness (root and mobile)");
SYSCTL_PROC(_kern_hakios_cp_ims, OID_AUTO, sms_tx, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED, NULL, 0,
    ims_sms_tx_sysctl, "A", "write a hex TP-DU to submit over IMS SMS (root and mobile)");
SYSCTL_PROC(_kern_hakios_cp_ims, OID_AUTO, sms_rx, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0,
    ims_sms_rx_sysctl, "A", "read one pending IMS SMS event: tpdu:<hex>, ack:<ref> or err:<code>:<ref> (root and mobile)");

static void
ims_probe(void)
{
	uint64_t now = now_ms();
	struct in6_addr a6;
	const char *lip_s;
	char lip[48];
	char mcc[4] = "", mnc[4] = "0", dom[80], impi[96], impu[104];
	static char req[2304];
	static const char sec_multi[] =
	    "Security-Client: ipsec-3gpp;alg=hmac-sha-1-96;ealg=aes-cbc;prot=esp;mod=trans;"
	    "spi-c=10752;spi-s=10753;port-c=5070;port-s=5071, "
	    "ipsec-3gpp;alg=hmac-sha-1-96;ealg=null;prot=esp;mod=trans;"
	    "spi-c=10752;spi-s=10753;port-c=5070;port-s=5071\r\n";
	int rl;

	if (!imsp.addressed || cp.ims_pcscf6_count == 0 || !cp.imsi_ready) {
		return;
	}
	memcpy(&a6, cp.ims_ip6, 16);
	lip_s = ip6_sprintf(&a6);
	strlcpy(lip, lip_s != NULL ? lip_s : "", sizeof(lip));
	/* IMSI-derived temporary private/public identity (TS 23.003 / TS 24.229 5.1.1.2.1):
	 * MCC is digits 1..3, MNC is digits 4..5 zero-padded to three digits for this 2-digit MNC network. */
	memcpy(mcc, cp.imsi, 3);
	mcc[3] = 0;
	memcpy(mnc + 1, cp.imsi + 3, 2);
	mnc[3] = 0;
	snprintf(dom, sizeof(dom), "ims.mnc%s.mcc%s.3gppnetwork.org", mnc, mcc);
	snprintf(impi, sizeof(impi), "%s@%s", (const char *)cp.imsi, dom);
	snprintf(impu, sizeof(impu), "sip:%s", impi);

	if (cp.ims_phase == 0) {
		/* Initial REGISTER in the security-first form: Require/Proxy-Require: sec-agree,
		 * Security-Client offer, TS 24.229 5.1.1.2.2(a) empty AKA Authorization. */
		unsigned rnd = (unsigned)(now ^ 0x5b18u);
		char authhdr[320];

		cp.ims_reg_rnd = (uint32_t)rnd;
		snprintf(authhdr, sizeof(authhdr),
		    "Authorization: Digest username=\"%s\", realm=\"%s\", uri=\"sip:%s\", nonce=\"\", response=\"\"\r\n",
		    impi, dom, dom);
		rl = snprintf(req, sizeof(req),
		    "REGISTER sip:%s SIP/2.0\r\n"
		    "Via: SIP/2.0/UDP [%s]:5062;branch=z9hG4bKhakios%08x\r\n"
		    "Max-Forwards: 70\r\n"
		    "From: <%s>;tag=hakios%08x\r\n"
		    "To: <%s>\r\n"
		    "Call-ID: hakios%08x@[%s]\r\n"
		    "CSeq: 1 REGISTER\r\n"
		    "Contact: <sip:%s@[%s]:5062;transport=udp>;+g.3gpp.smsip;expires=3600\r\n"
		    "%s"
		    "P-Access-Network-Info: 3GPP-E-UTRAN-FDD\r\n"
		    "Require: sec-agree\r\n"
		    "Proxy-Require: sec-agree\r\n"
		    "%s"
		    "Supported: path, outbound, 100rel\r\n"
		    "Allow: REGISTER, MESSAGE, OPTIONS\r\n"
		    "Content-Length: 0\r\n\r\n",
		    dom, lip, rnd, impu, rnd ^ 0x3c3cu, impu, rnd ^ 0x9e37u, lip, cp.imsi, lip,
		    authhdr, sec_multi);
		if (rl <= 0 || (size_t)rl >= sizeof(req)) {
			cp.ims_phase = 5;
			return;
		}
		(void)ims_udp_xchg(req, (size_t)rl, 5062, 5060);
		cp.ims_phase = 1;
		cp.ims_phase_ms = now;
		return;
	}
	if (cp.ims_phase == 1) {
		if (cp.ims_challenge) {
			uint8_t raw[96], d[35];
			size_t rn = ims_b64_decode(cp.ims_nonce, raw, sizeof(raw));
			bool ok = false;

			if (rn >= 32) {
				bzero(d, sizeof(d));
				d[0] = 2;
				d[1] = 16;
				memcpy(d + 2, raw, 16);
				d[18] = 16;
				memcpy(d + 19, raw + 16, 16);
				ok = fmt_send(0x05, 0x09, 0x02, d, sizeof(d));
			}
			bzero(raw, sizeof(raw));
			bzero(d, sizeof(d));
			if (ok) {
				cp.ims_phase = 2;
				cp.ims_phase_ms = now;
			} else {
				cp.ims_phase = 5;
			}
		} else if (now - cp.ims_phase_ms > 15000) {
			cp.ims_phase = 5;
		}
		return;
	}
	if (cp.ims_phase == 2) {
		if (cp.ims_aka_ok) {
			cp.ims_phase = 3;
			cp.ims_phase_ms = now;
		} else if (cp.ims_aka_fail || now - cp.ims_phase_ms > 12000) {
			cp.ims_phase = 5;
			return;
		} else {
			return;
		}
	}
	if (cp.ims_phase == 3) {
		/* Authenticated REGISTER (AKAv1-MD5 per RFC 3310): same Call-ID/From tag as the challenged
		 * request, CSeq 2, fresh branch, byte-identical Security-Client, Security-Verify echoing the
		 * P-CSCF's Security-Server offer. It is sent inside a transport-mode ESP packet (ealg=null,
		 * hmac-sha-1-96) from the UE port-c 5070 to the P-CSCF port-s (Security-Server), with the
		 * advertised Via/Contact port set to the protected server port 5071 (TS 24.229 5.1.1.5.1). */
		char ha1[33], ha2[33], resp[33], a1[192], a2[192], hb[192], uri[96];
		unsigned branch = (unsigned)(now ^ 0x7b1du);
		int n;

		cp.ims_cseq = 2;
		snprintf(uri, sizeof(uri), "sip:%s", dom);
		n = snprintf(a1, sizeof(a1), "%s:%s:", impi, cp.ims_realm);
		if (n <= 0 || (size_t)n + cp.ims_res_len >= sizeof(a1)) {
			cp.ims_phase = 5;
			return;
		}
		memcpy(a1 + n, cp.ims_res, cp.ims_res_len);
		md5_hex((const uint8_t *)a1, (uint32_t)((size_t)n + cp.ims_res_len), ha1);
		bzero(a1, sizeof(a1));
		n = snprintf(a2, sizeof(a2), "REGISTER:%s", uri);
		md5_hex((const uint8_t *)a2, (uint32_t)n, ha2);
		bzero(a2, sizeof(a2));
		n = snprintf(hb, sizeof(hb), "%s:%s:%s", ha1, cp.ims_nonce, ha2);
		md5_hex((const uint8_t *)hb, (uint32_t)n, resp);
		bzero(hb, sizeof(hb));
		rl = snprintf(req, sizeof(req),
		    "REGISTER sip:%s SIP/2.0\r\n"
		    "Via: SIP/2.0/UDP [%s]:5071;branch=z9hG4bKhakios%08x\r\n"
		    "Max-Forwards: 70\r\n"
		    "From: <%s>;tag=hakios%08x\r\n"
		    "To: <%s>\r\n"
		    "Call-ID: hakios%08x@[%s]\r\n"
		    "CSeq: %u REGISTER\r\n"
		    "Contact: <sip:%s@[%s]:5071;transport=udp>;+g.3gpp.smsip;expires=3600\r\n"
		    "Authorization: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", "
		    "response=\"%s\", algorithm=%s\r\n"
		    "Security-Verify: %s\r\n"
		    "Require: sec-agree\r\n"
		    "Proxy-Require: sec-agree\r\n"
		    "%s"
		    "P-Access-Network-Info: 3GPP-E-UTRAN-FDD\r\n"
		    "Supported: path, outbound, 100rel\r\n"
		    "Allow: REGISTER, MESSAGE, OPTIONS\r\n"
		    "Content-Length: 0\r\n\r\n",
		    dom, lip, branch, impu, cp.ims_reg_rnd ^ 0x3c3cu, impu, cp.ims_reg_rnd ^ 0x9e37u, lip,
		    cp.ims_cseq, cp.imsi, lip, impi, cp.ims_realm, cp.ims_nonce, uri, resp, cp.ims_alg,
		    cp.ims_sec_server, sec_multi);
		if (rl <= 0 || (size_t)rl >= sizeof(req)) {
			cp.ims_phase = 5;
			return;
		}
		if (ims_auth_rx_open() != 0) {
			cp.ims_phase = 5;
			return;
		}
		if (ims_pfk_install() != 0) {
			ims_auth_rx_close();
			cp.ims_phase = 5;
			return;
		}
		(void)ims_udp_xchg(req, (size_t)rl, 5070, cp.ims_srv_port_s);
		cp.ims_esp_rx = false;
		cp.ims_phase = 4;
		cp.ims_phase_ms = now;
		return;
	}
	if (cp.ims_phase == 4) {
		if (ims_rx_so != NULL) {
			struct msghdr mh;
			struct iovec iov;
			static uint8_t rbuf[1200];
			size_t rl = 0;
			errno_t re;

			bzero(&mh, sizeof(mh));
			bzero(&iov, sizeof(iov));
			iov.iov_base = rbuf;
			iov.iov_len = sizeof(rbuf);
			mh.msg_iov = &iov;
			mh.msg_iovlen = 1;
			re = sock_receive(ims_rx_so, &mh, MSG_DONTWAIT, &rl);
			if (re == 0 && rl >= 12) {
				if (rl >= 11 && memcmp(rbuf, "SIP/2.0 200", 11) == 0) {
					uint32_t exp = ims_parse_expires(rbuf, rl);

					ims_save_reg_hdrs(rbuf, rl);
					if (exp == 0) {
						exp = 3600;
					}
					cp.ims_expires_s = exp;
					cp.ims_registered = true;
					cp.ims_refresh_ms = now + (uint64_t)exp * 800u;
				}
				cp.ims_esp_rx = true;
			}
		}
		if (cp.ims_esp_rx) {
			cp.ims_phase = cp.ims_registered ? 6 : 5;
			if (!cp.ims_registered) {
				ims_auth_rx_close();
			}
		} else if (now - cp.ims_phase_ms > 12000) {
			ims_auth_rx_close();
			cp.ims_phase = 5;
		}
		return;
	}
	if (cp.ims_phase == 6) {
		if (!cp.ims_registered) {
			return;
		}
		if (ims_rx_so == NULL && ims_auth_rx_open() != 0) {
			cp.ims_refresh_ms = now + 30000u;
			return;
		}
		ims_rx_drain(now, NULL);
		ims_sms_tx_poll(lip, now);
		ims_call_tick(now);
		if (now < cp.ims_refresh_ms) {
			return;
		}
		{
			char ha1[33], ha2[33], resp[33], a1[192], a2[192], hb[192], uri[96], sec_flush[360];
			unsigned branch = (unsigned)(now ^ 0x7b1du);
			unsigned round = ++cp.ims_renew_round;
			uint32_t rspic = 10752u + 2u * round, rspis = 10753u + 2u * round;
			uint16_t rsportc = (uint16_t)(5070u + 2u * round);
			int n;

			n = snprintf(sec_flush, sizeof(sec_flush),
			    "Security-Client: ipsec-3gpp;alg=hmac-sha-1-96;ealg=aes-cbc;prot=esp;mod=trans;"
			    "spi-c=%u;spi-s=%u;port-c=%u;port-s=5071, "
			    "ipsec-3gpp;alg=hmac-sha-1-96;ealg=null;prot=esp;mod=trans;"
			    "spi-c=%u;spi-s=%u;port-c=%u;port-s=5071\r\n",
			    rspic, rspis, rsportc, rspic, rspis, rsportc);
			if (n <= 0 || (size_t)n >= sizeof(sec_flush)) {
				cp.ims_refresh_ms = now + 30000u;
				return;
			}
			snprintf(uri, sizeof(uri), "sip:%s", dom);
			n = snprintf(a1, sizeof(a1), "%s:%s:", impi, cp.ims_realm);
			if (n <= 0 || (size_t)n + cp.ims_res_len >= sizeof(a1)) {
				cp.ims_refresh_ms = now + 30000u;
				return;
			}
			memcpy(a1 + n, cp.ims_res, cp.ims_res_len);
			md5_hex((const uint8_t *)a1, (uint32_t)((size_t)n + cp.ims_res_len), ha1);
			bzero(a1, sizeof(a1));
			n = snprintf(a2, sizeof(a2), "REGISTER:%s", uri);
			md5_hex((const uint8_t *)a2, (uint32_t)n, ha2);
			bzero(a2, sizeof(a2));
			n = snprintf(hb, sizeof(hb), "%s:%s:%s", ha1, cp.ims_nonce, ha2);
			md5_hex((const uint8_t *)hb, (uint32_t)n, resp);
			bzero(hb, sizeof(hb));
			cp.ims_cseq++;
			rl = snprintf(req, sizeof(req),
			    "REGISTER sip:%s SIP/2.0\r\n"
			    "Via: SIP/2.0/UDP [%s]:5071;branch=z9hG4bKhakios%08x\r\n"
			    "Max-Forwards: 70\r\n"
			    "From: <%s>;tag=hakios%08x\r\n"
			    "To: <%s>\r\n"
			    "Call-ID: hakios%08x@[%s]\r\n"
			    "CSeq: %u REGISTER\r\n"
			    "Contact: <sip:%s@[%s]:5071;transport=udp>;+g.3gpp.smsip;expires=3600\r\n"
			    "Authorization: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", "
			    "response=\"%s\", algorithm=%s\r\n"
			    "Security-Verify: %s\r\n"
			    "Require: sec-agree\r\n"
			    "Proxy-Require: sec-agree\r\n"
			    "%s"
			    "P-Access-Network-Info: 3GPP-E-UTRAN-FDD\r\n"
			    "Supported: path, outbound, 100rel\r\n"
			    "Allow: REGISTER, MESSAGE, OPTIONS\r\n"
			    "Content-Length: 0\r\n\r\n",
			    dom, lip, branch, impu, cp.ims_reg_rnd ^ 0x3c3cu, impu, cp.ims_reg_rnd ^ 0x9e37u, lip,
			    cp.ims_cseq, cp.imsi, lip, impi, cp.ims_realm, cp.ims_nonce, uri, resp, cp.ims_alg,
			    cp.ims_sec_server, sec_flush);
			if (rl <= 0 || (size_t)rl >= sizeof(req)) {
				cp.ims_refresh_ms = now + 30000u;
				return;
			}
			(void)ims_udp_xchg(req, (size_t)rl, 5070, cp.ims_srv_port_s);
			cp.ims_phase = 7;
			cp.ims_phase_ms = now;
		}
		return;
	}
	if (cp.ims_phase == 7) {
		int reg_code = 0;

		ims_rx_drain(now, &reg_code);
		if (reg_code != 0) {
			cp.ims_phase = 6;
		} else if (now - cp.ims_phase_ms > 12000) {
			cp.ims_refresh_ms = now + 30000u;
			cp.ims_phase = 6;
		}
		return;
	}
}
#endif

#if CP_S5000AP
/* Drive the isolated IMS APN context (cid 2) on the modem-managed IMS DataProfile (id 2,
 * label "ims") after the internet context (cid 1) is up. The sequence (SetDataProfile ->
 * DefinePdpContext -> activate CID 2 with CHAP, profile IPv4v6, DEFINE lowered to IPv4,
 * P-CSCF via PCO) mirrors Nuxel's live-verified S5000AP ims_pdn.c. */
static void
ims_stage(void)
{
	uint64_t now = now_ms();
	uint8_t d[200];

	if (cp.stage < 6 || !cp.normal_asked || cp.back_asked || cp.data_step != 3 || !cp.if_on) {
		return;
	}
	if (!cp.imsi_asked) {
		cp.imsi_asked = true;
		(void)fmt_send(0x0a, 0x02, 0x02, NULL, 0);
	}
	if (!cp.smsc_asked) {
		cp.smsc_asked = true;
		cp.smsc_ms = now;
		cp.smsc_tries = 1;
		(void)fmt_send(0x04, 0x07, 0x03, NULL, 0);
		(void)fmt_send(0x04, 0x0a, 0x02, NULL, 0);
	} else if (cp.smsc_len == 0 && cp.smsc_tries < 5 && now - cp.smsc_ms > 3000) {
		cp.smsc_tries++;
		cp.smsc_ms = now;
		(void)fmt_send(0x04, 0x0a, 0x02, NULL, 0);
	}
	if (cp.ims_step == 0) {
		if (now - cp.data_ms < 5000) {
			return;
		}
		bzero(d, sizeof(d));
		d[0] = 2;                       /* IMS DataProfile id 2 */
		memcpy(d + 1, "ims", 3);        /* 12-byte label, zero padded */
		d[21] = 0x04;                   /* profile IPV4V6 (wire 0x04) */
		memcpy(d + 22, IMS_APN, sizeof(IMS_APN) - 1);
		d[187] = 0;                     /* auth NONE */
		d[188] = 1;                     /* P-CSCF via PCO: 2=IP, 3=IPV6, 1=IPV4V6 */
		d[189] = 0;                     /* enabled */
		cp.ims_result = -1;
		if (!fmt_send(0x0d, 0x1b, 0x03, d, 196)) {
			cp.ims_step = 6;
			return;
		}
		cp.ims_seq = cp.mseq;
		cp.ims_ms = now;
		cp.ims_step = 1;
		return;
	}
	if (cp.ims_step >= 1 && cp.ims_step <= 3) {
		uint32_t step;
		uint16_t res;

		if (cp.ims_result < 0) {
			if (now - cp.ims_ms > 12000) {
				cp.ims_step = 6;
			}
			return;
		}
		step = cp.ims_step;
		res = (uint16_t)cp.ims_result;
		if (res != 0x8000) {
			cp.ims_step = 6;
			return;
		}
		cp.ims_result = -1;
		cp.ims_ms = now;
		if (step == 1) {
			bzero(d, sizeof(d));
			d[0] = 1;
			d[1] = 2;               /* IMS DataProfile/CID slot (Nuxel live-verified) */
			d[2] = 0x05;            /* DEFINE lowered to IPv4; the profile carries IPV4V6 */
			memcpy(d + 3, IMS_APN, sizeof(IMS_APN) - 1);
			d[126] = 2;             /* P-CSCF via PCO: IP */
			if (!fmt_send(0x0d, 0x01, 0x03, d, 127)) {
				cp.ims_step = 6;
				return;
			}
			cp.ims_seq = cp.mseq;
			cp.ims_step = 2;
		} else if (step == 2) {
			bzero(d, sizeof(d));
			d[0] = 1;               /* PDP type FULL */
			d[1] = IMS_CID;
			d[2] = 0x10;            /* credentials supplied */
			d[102] = 2;             /* CHAP, empty credentials */
			if (!fmt_send(0x0d, 0x04, 0x03, d, 105)) {
				cp.ims_step = 6;
				return;
			}
			cp.ims_seq = cp.mseq;
			cp.ims_step = 3;
		} else {
			cp.ims_step = 4;
		}
		return;
	}
	if (cp.ims_step == 4) {
		if (!cp.ims_queried && now - cp.ims_ms > 4000) {
			cp.ims_queried = true;
			(void)fmt_send(0x0d, 0x04, 0x02, NULL, 0);
		}
		if (cp.ims_attached && (cp.ims_have4 || cp.ims_have6) &&
		    (cp.ims_pcscf6_count != 0 || cp.ims_pcscf4_count != 0)) {
			cp.ims_step = 5;
		} else if (now - cp.ims_ms > 30000) {
			cp.ims_step = 6;
		}
	}
	if (cp.ims_step == 5) {
		ims_if_attach();
		ims_probe();
	}
}
#endif

/* one step of the data stage, called while the phone is registered: NULL while it goes on, else why it is over */
static const char *
data_stage(void)
{
	uint64_t now = now_ms();
	uint8_t d[200];

	bzero(d, sizeof(d));
	switch (cp.data_step) {
	case 0:
		if (now - cp.registered_ms < 5000) {
			return NULL;
		}
#if CP_S5000AP
		/*
		 * gl907: the post-registration data session sequence of Nuxel's live S5000AP flow (radiod.c
		 * data_session_emit / data_session.c; baseline journal data_session_ack SET_DATA_PROFILE, SET_LTE_ATTACH,
		 * DEFINE_PDP, ALWAYS_ON_PDN, DATA_CALL): mobile data 13/29 {1,1} (optional, CP answers 0x8003), then
		 * SetDataProfile 13/27 (profile 1 "lte_internet", IPV4V6 wire 0x04, as on the official phone's CTNET),
		 * SetLteAttachProfile 13/20 (flag 1, CID 1, IPv4 wire 0x05; CP refuses IPV4V6 here, gl901 result 0x4),
		 * then DefinePdpContext 13/1 below, then AlwaysOnPdn 13/34 and activation 13/4 in case 1. Before gl907
		 * only 13/1 and 13/4 were sent after registration and the profile commands were only sent in Stage 5
		 * before it, which is not the order that works on the reference.
		 */
		bzero(d, sizeof(d));
		d[0] = 1;
		d[1] = 1;
		(void)fmt_send(0x0d, 0x1d, 0x03, d, 2);         /* SetMobileDataSetting 13/29: enable, extra */
		bzero(d, sizeof(d));
		d[0] = 1;
		memcpy(d + 1, "lte_internet", 12);
		d[21] = 0x04;                                   /* IPV4V6 */
		memcpy(d + 22, cp.apn, strlen(cp.apn));
		(void)fmt_send(0x0d, 0x1b, 0x03, d, 196);       /* SetDataProfile 13/27 */
		bzero(d, sizeof(d));
		d[0] = 1;
		d[1] = 1;
		d[2] = 0x05;                                    /* attach profile IPv4 */
		memcpy(d + 3, cp.apn, strlen(cp.apn));
		d[191] = 0;
		d[192] = 0x05;
		(void)fmt_send(0x0d, 0x14, 0x03, d, 194);       /* SetLteAttachProfile 13/20 */
		bzero(d, sizeof(d));
#endif
		/* the context defined: enable, the context's number, protocol (S5000AP IPv4 wire byte 0x05; the S9's
		 * older type 2), the access point's name in 124 bytes */
		d[0] = 1;
		d[1] = DATA_CID;
#if CP_S5000AP
		d[2] = 0x05;
#else
		d[2] = 2;
#endif
		strlcpy((char *)d + 3, cp.apn, 124);
		cp.data_result = -1;
		if (!fmt_send(0x0d, 0x01, 0x03, d, 127)) {
			return "the data context's definition could not be sent";
		}
		cp.data_seq = cp.mseq;
		cp.data_step = 1;
		cp.data_ms = now;
		return NULL;
	case 1:
		if (cp.data_result < 0) {
			return now - cp.data_ms > 10000 ? "no answer to the data context's definition in 10 s" : NULL;
		}
		if (cp.data_result != 0x8000) {
			return "the CP refused the data context's definition";
		}
		/* accepted: the context activated: enable, the context's number, no user name, no password */
#if CP_S5000AP
		bzero(d, sizeof(d));
		d[0] = 1;
		d[1] = 1;
		(void)fmt_send(0x0d, 0x22, 0x03, d, 2);         /* SetAlwaysOnPdn 13/34: enable, profile 1 (Nuxel order) */
		bzero(d, sizeof(d));
#endif
		d[0] = 1;
		d[1] = DATA_CID;
		cp.data_result = -1;
#if CP_S5000AP
		if (!fmt_send(0x0d, 0x04, 0x03, d, 105)) {
#else
		if (!fmt_send(0x0d, 0x04, 0x03, d, 101)) {
#endif
			return "the activation could not be sent";
		}
		cp.data_seq = cp.mseq;
		cp.data_step = 2;
		cp.data_ms = now;
		return NULL;
	case 2:
		if (cp.data_result < 0) {
			return now - cp.data_ms > 30000 ? "no answer to the activation in 30 s" : NULL;
		}
		if (cp.data_result != 0x8000) {
			return "the CP refused the activation";
		}
		cp.data_step = 3;
		cp.data_ms = now;
		return NULL;
	case 3:
		if (cp.if_on && (cp.have4 || cp.have6)) {
			/* cp_if=1: the context stays; its packets go through pdp_ip0 until asked to stop */
			static uint64_t next_try;
			bool need_if = pdp.ifp == NULL || (cp.have4 && !pdp.addressed) || (cp.have6 && !pdp.addressed6);
			bool need_route = cp.route_on && cp.have4 && !pdp.routed && now - cp.data_ms < 60000;

			if ((need_if || need_route) && now - cp.data_ms >= 1000 && now >= next_try) {
				next_try = now + 5000;
				pdp_attach();
			}
			pdp_drain();
			return NULL;
		}
		if (cp.stage >= 7 && cp.have4) {
			/* stage 7: our two packets, 2 and 3 s after the activation; done 5 s after it at the earliest */
			if (cp.ping_sent_ms == 0 && now - cp.data_ms >= 2000) {
				send_ping();
			}
			if (cp.dns_sent_ms == 0 && now - cp.data_ms >= 3000) {
				send_dns();
			}
			if (now - cp.data_ms < 5000 || ((cp.ping_ms == 0 || cp.dns_ms == 0) && now - cp.data_ms < 12000)) {
				return NULL;
			}
		} else if (now - cp.data_ms < (cp.stage >= 7 ? 6000 : 20000)) {
			return NULL;
		}
		d[1] = DATA_CID;
		cp.data_result = -1;
#if CP_S5000AP
		if (!fmt_send(0x0d, 0x04, 0x03, d, 105)) {
#else
		if (!fmt_send(0x0d, 0x04, 0x03, d, 101)) {
#endif
			return "the deactivation could not be sent";
		}
		cp.data_seq = cp.mseq;
		cp.data_step = 4;
		cp.data_ms = now;
		return NULL;
	case 4:
		if (cp.data_result < 0 && now - cp.data_ms < 5000) {
			return NULL;
		}
		cp.data_step = 5;
		return "the data stage is over";
	default:
		return "the data stage is over";
	}
}

static void
print_state(void)
{
	for (uint32_t i = 0; i < NRINGS; i++) {
	}
	if (cp.ul[1].len != 0) {
	}
	if (cp.mbox != 0) {
		look_mbox("now");
		look_pmu("now");
	}
}

static void
cp_thread(__unused void *arg, __unused wait_result_t result)
{
	uint64_t until, asked = 0, kick = 0;
	const char *why = NULL, *why5 = NULL;
	bool alive = true;

	thread_set_thread_name(current_thread(), "hakios.shannon");
	/* not at once: the boot's own flood of lines would push these out of the log before the USB console has it */
	IOSleep(cp.delay_s * 1000);

	if (!memory_is_free()) {
		set_state(101);
		return;
	}
	cp.pmu = ml_io_map(CP_PMU_PA, CP_PMU_BYTES);
	cp.mbox = ml_io_map(CP_MBOX_PA, 0x1000);
	cp.cfg = ml_io_map(CP_CFG_PA, 0x1000);
#if CP_S5000AP
	cp.gicd = 0;                                             /* not used by the 9820 paths */
#else
	cp.gicd = ml_io_map(CP_GICD_PA + 0x1000, 0x1000);       /* the page of the "set pending" words */
#endif
	cp.mem = hakios_physmap_wc(CP_MEM_PA, CP_MEM_BYTES);
	if (cp.pmu == 0 || cp.mbox == 0 || cp.cfg == 0 || cp.mem == 0) {
		set_state(101);
		return;
	}
	cp.ipc = (uint8_t *)cp.mem + CP_IPC_OFFSET;

	look_pmu("as found");
	look_mbox("as found");
	/*
	 * A cold boot (S-Boot) leaves the CP's power domain never started (RESET_SEQUENCER_STATUS 0). Started already means
	 * an earlier kernel of this power-on ran the CP and the SoC was not reset since: the XNU fork's warm restart
	 * (sweetwarm=). That kernel's image check had the secure world take the CP's memory: after a warm restart on the
	 * phone (18 Nov) the memory read as zeros where a cold boot finds the loader's image, and this run panicked with
	 * an SError (delivered at an interrupt unmask, so the access is not named) while it loaded the CP. Until the way
	 * back (Samsung's daemon's mode 2 "re-init" after a reset assert and release, not run here) is tried on purpose with
	 * cp_warm=1, the CP is left alone: no memory read, no secure call.
	 */
#if !CP_S5000AP
	{
		uint32_t seq = rd(cp.pmu, PMU_RESET_SEQ_STAT) & 7, warm = 0;

		if (seq != 0 && (!PE_parse_boot_argn("cp_warm", &warm, sizeof(warm)) || warm == 0)) {
			set_state(101);
			return;
		}
	}
#endif
	look_mem();
	if (!read_toc()) {
		set_state(101);
		return;
	}
	set_state(1);
	if (cp.stage < 2) {
		return;
	}

	if (!load_and_check()) {
		set_state(102);
		look_pmu("after the failed load");
		return;
	}
	set_state(2);
	look_pmu("after the check");
	if (cp.stage < 3) {
		return;
	}

	if (!start()) {
		set_state(103);
		cp_stop("the start did not complete");
		return;
	}

#if CP_S5000AP
	uint64_t net_poll_ms = 0;
	bool net_auto_sent = false, net_repoke = false;

	cellular_clear();
#endif
	/* watching: everything the CP says, until the time is up or we are told to stop */
	until = now_ms() + (uint64_t)cp.wait_s * 1000;
	while (alive) {
		int go = cp_go;

		alive = poll_once();
#if CP_S5000AP
		{
			static uint32_t last_gen = ~0u;
			static int last_phone = -1;

			if (cp.gen != last_gen || cp.phone_state != last_phone) {
				last_gen = cp.gen;
				last_phone = cp.phone_state;
				cellular_sync();
			}
		}
		/*
		 * The S5000AP selects and registers on the network once NORMAL is confirmed: automatic
		 * selection (NET 8/2 type 3), CS+PS domain, LTE/WCDMA/GSM auto, PS-only voice domain and
		 * the ctnet LTE attach profile, then NET_REGIST (8/5 type 2, payload { 0xff, 0x03 }) and
		 * NET_SERVING_NETWORK (8/3 type 2) are polled every 3 s.
		 */
		if (cp.normal_asked && !cp.back_asked && cp.phone_state == 2) {
			static const uint8_t auto_sel[8] = { 2, 0, 0, 0, 0, 0, 0, 0xff };
			static const uint8_t reg_get[2] = { 0xff, 0x03 };
			static const uint8_t svc_cs_ps[1] = { 1 };
			static const uint8_t pref_lte_auto[1] = { 0x0b };
			static const uint8_t cap_ps_only[2] = { 1, 1 };
			static const uint8_t mobile_data[2] = { 1, 1 };      /* GPRS 13/29: enable, extra */

			if (!net_auto_sent) {
				/* CS+PS service domain, LTE/WCDMA/GSM auto, PS-only voice domain, ctnet LTE
				 * attach/data profile and automatic network selection; the CP's OES start-up
				 * request is answered by oes_respond(). */
				static const uint8_t always_on[2] = { 1, 1 };      /* GPRS 13/34: enable, profile 1 */
				uint8_t cfg[196];
				uint32_t alen = cp.apn[0] ? (uint32_t)strlen(cp.apn) : 0;

				net_auto_sent = true;
				net_poll_ms = now_ms() + 3000;
				if (alen > 100) {
					alen = 0;
				}
				(void)fmt_send(0x08, 0x02, 0x03, auto_sel, sizeof(auto_sel));
				(void)fmt_send(0x08, 0x08, 0x03, svc_cs_ps, sizeof(svc_cs_ps));
				(void)fmt_send(0x08, 0x0a, 0x03, pref_lte_auto, sizeof(pref_lte_auto));
				(void)fmt_send(0x0a, 0x2d, 0x02, NULL, 0);                 /* MISC GetDeviceCapa */
				(void)fmt_send(0x0a, 0x2d, 0x03, cap_ps_only, sizeof(cap_ps_only)); /* SetDeviceCapa PS-only */
				if (alen != 0) {
					/* gl902: 13/27 SetDataProfile asks for IPV4V6 (wire 0x04; IP=0x05, IPV6=0x06) as the
					 * official Android does for CTNET (APN Setting protocol IPV4V6, DataCallResponse
					 * 10.122.169.110/24 + 240e:45d:.../64). gl897/gl899 sent IPv4 (0x05) here and the CP
					 * answered GPRS_IP_CONFIGURATION with flags 0x2340 (IPv6 only, IPv4 none). gl901 also
					 * changed 13/20 SetLteAttachProfile to IPV4V6, and the CP REFUSED it: "a general response
					 * to group 0xd number 0x14 type 0x3: result 0x4", after which the phone never reached
					 * REGISTERED_HOME (state 7/1/8, 4 bars) and the data stage never began.
					 * 13/20 therefore stays IPv4 (0x05); 13/27 IPV4V6 was accepted (result 0x8000).
					 * 13/27 SetDataProfile: profile 1, label lte_internet, IPV4V6 0x04, APN, auth none, enabled */
					memset(cfg, 0, 196);
					cfg[0] = 1;
					memcpy(cfg + 1, "lte_internet", 12);
					cfg[21] = 0x04;
					memcpy(cfg + 22, cp.apn, alen);
					(void)fmt_send(0x0d, 0x1b, 0x03, cfg, 196);
					/* 13/20 SetLteAttachProfile: flag 1, CID 1, IPv4 0x05, APN, auth none, IPv4 0x05 (CP
					 * refuses IPV4V6 on this command: gl901 response result 0x4) */
					memset(cfg, 0, 194);
					cfg[0] = 1;
					cfg[1] = 1;
					cfg[2] = 0x05;
					memcpy(cfg + 3, cp.apn, alen);
					cfg[191] = 0;
					cfg[192] = 0x05;
					(void)fmt_send(0x0d, 0x14, 0x03, cfg, 194);
					/* 13/1 DefinePdpContext: [0] 1, [1] CID 1, [2] IP 0x05, [3..] APN. Nuxel: the CP takes
					 * only PDP wire types IP/IPV6 (0x05/0x06) here, and a dual-stack request defines IPv4;
					 * the dual-stack family is carried by SetDataProfile above. */
					memset(cfg, 0, 127);
					cfg[0] = 1;
					cfg[1] = 1;
					cfg[2] = 0x05;
					memcpy(cfg + 3, cp.apn, alen);
					(void)fmt_send(0x0d, 0x01, 0x03, cfg, 127);
				}
				(void)fmt_send(0x0d, 0x22, 0x03, always_on, sizeof(always_on));
				(void)fmt_send(0x08, 0x05, 0x02, reg_get, sizeof(reg_get));
				(void)fmt_send(0x08, 0x03, 0x02, NULL, 0);
			} else if (!net_repoke && cp.registered_ms == 0 && cp.signals == 0 && cp.reg_state == 1 &&
			    now_ms() - cp.normal_ms > 15000) {
				/* gl889: a CP given the current EFS NV copy accepted all of the above but never raised its
				 * radio mode or sent a signal report; send the configuration and NORMAL again once. */
				net_repoke = true;
				net_poll_ms = now_ms() + 3000;
				(void)fmt_send(0x08, 0x02, 0x03, auto_sel, sizeof(auto_sel));
				(void)fmt_send(0x08, 0x08, 0x03, svc_cs_ps, sizeof(svc_cs_ps));
				(void)fmt_send(0x08, 0x0a, 0x03, pref_lte_auto, sizeof(pref_lte_auto));
				(void)fmt_send(0x0a, 0x2d, 0x03, cap_ps_only, sizeof(cap_ps_only));
				(void)fmt_send(0x0d, 0x1d, 0x03, mobile_data, sizeof(mobile_data));
				ask_phone_state(2);
			} else if (now_ms() >= net_poll_ms) {
				net_poll_ms = now_ms() + 3000;
				(void)fmt_send(0x08, 0x05, 0x02, reg_get, sizeof(reg_get));
				(void)fmt_send(0x08, 0x03, 0x02, NULL, 0);
			}
		}
#endif
		if (cp.stop && (!cp.normal_asked || cp.back_asked)) {
			why = "it was not in low power mode, or reported a registration state";
			break;
		}
		if (cp.link && !cp.link_acked && now_ms() - cp.init_end_ms > 150 && now_ms() - cp.phone_start_ms > 350) {
			cp.link_acked = true;
			cp.lpm_sent_ms = now_ms();
		}
		if (cp.link && !cp.link_acked && now_ms() - cp.init_end_ms > 4000) {
			why = "it did not take INIT_END";
			break;
		}
		if (cp.link_acked && now_ms() >= kick && ipc_rd16(cp.ul[1].rp) != ipc_rd16(cp.ul[1].wp)) {
			/* what we sent is still in the ring: the CP is told again that there is data (it may not have been
			 * listening yet when it was first told) */
			send_msg(MSG_VALID | MSG_DATA);
			kick = now_ms() + 200;
		}
		if (cp.link_acked && cp.phone_state != 1 && !cp.normal_asked && now_ms() - cp.lpm_sent_ms > 5000) {
			why = "it did not confirm low power mode";
			break;
		}
		if (cp.stage >= 5 && cp.link_acked && cp.phone_state == 1 && !cp.normal_asked && cp.version_answered) {
			/* stage 5, step 1: the SIM's status, read in low power mode */
			uint64_t waited = now_ms() - cp.lpm_sent_ms;

			if ((cp.sim_status == 0x82 || cp.sim_status == 0x83) && now_ms() - cp.sim_ms > 2000) {
				cp.normal_asked = true;
				cp.normal_ms = now_ms();
				until = cp.normal_ms + 100000;          /* 100 s to register, at most */
				ask_phone_state(2);
			} else if (cp.sim_status >= 1 && cp.sim_status <= 8 && now_ms() - cp.sim_ms > 3000) {
				why5 = "the SIM is locked";
				break;
			} else if (waited > 20000) {
				why5 = "no SIM ready";
				break;
			}
		}
		if (cp.normal_asked && !cp.back_asked) {
			/* stage 5, steps 2 and 3: registered for two minutes, or not in time, then low power again */
			const char *back = NULL;

			if (!CP_S5000AP && cp.registered_ms != 0 && now_ms() - cp.registered_ms > 120000 && !cp.if_on) {
				back = "registered for two minutes";
			} else if (!cp.if_on && cp.registered_ms == 0 && now_ms() - cp.normal_ms > 90000) {
				back = "NOT registered 90 s after normal mode was asked for";
				why5 = "not registered in time";
			} else if (!cp.if_on && cp.registered_ms != 0 && cp.reg_state != 2 && cp.reg_state != 6 &&
			    now_ms() - cp.registered_ms > 5000) {
				/* Everyday mode (cp_if=1) never powers the modem down on temporary no-service/backoff. */
				back = "the registration was lost";
				why5 = "registration lost";
			} else if (cp.stop || go == 2) {
				back = "asked to stop";
			}
			if (back == NULL && cp.stage >= 6 && cp.apn[0] != 0 && cp.registered_ms != 0 && !cp.data_over) {
				back = data_stage();
#if CP_S5000AP
				/* The S10's data stage is experimental: its end or refusal must not take the
				 * registered network down while the cellular UI and voice work depend on it. */
				if (back != NULL) {
					cp.data_over = true;
					back = NULL;
				}
#endif
			}
			if (back != NULL) {
				cp.back_asked = true;
				cp.back_ms = now_ms();
				cp.phone_state = -1;
				cp.stop = false;
				until = cp.back_ms + 12000;
				ask_phone_state(1);
			} else {
				until = now_ms() + 30000;       /* the stage's own clocks decide */
			}
		}
#if CP_S5000AP
		if (cp.data_step == 3 && cp.if_on && cp.normal_asked && !cp.back_asked) {
			ims_stage();
			ims_drain();
		}
#endif
		if (cp.back_asked && cp.phone_state == 1 && now_ms() - cp.back_ms > 1500) {
			break;
		}
		if (go != 0) {
			cp_go = 0;
			if (go == 1) {
				print_state();
			} else if (go == 2 && !cp.normal_asked) {
				break;                          /* (in normal mode: low power is asked for first, above) */
			} else if (go == 3 && cp.link) {
				ask_version();
			}
		}
		if (cp.link_acked && cp.phone_state == 1 && asked == 0) {
			asked = now_ms() + 2000;        /* only once it has said it is in low power mode */
		}
		if (asked > 1 && now_ms() >= asked) {
			asked = 1;
			ask_version();
		}
		if (cp.sim_probe != 0 && !cp.sim_asked && cp.version_answered && cp.phone_state == 1 && !cp.normal_asked &&
		    cp.sim_status == 0x83 && now_ms() - cp.sim_ms > 2000) {
			/* (only once the SIM says "all its files are ready", 0x83: asked 2 s after "ready", 0x82, the read was
			 * refused with result 0x8001)
			 * Samsung IPC's SIM group (0x05), number 5 "get": the command (0xB0: read), the file (0x6FAD, low byte
			 * first), three parameters (offset 0, 0, 4 bytes): the public numbering's layout for older modems */
			static const uint8_t read_ad[6] = { 0xb0, 0xad, 0x6f, 0x00, 0x00, 0x04 };

			cp.sim_asked = true;
			(void)fmt_send(0x05, 0x05, 0x02, read_ad, sizeof(read_ad));
		}
		if (cp.version_answered && !cp.bands_asked && cp.phone_state == 1) {
			cp.bands_asked = true;
			ask_bands();
		}
		if (now_ms() >= until) {
			break;
		}
		if (cp.if_on && cp.data_step == 3 && pdp.ifp != NULL && cp.normal_asked && !cp.back_asked) {
			/* the everyday steady state (cp_if=1, the context up): every 1 ms while anything moves, every 10 ms after
			 * 0.3 s of quiet, every 50 ms after 5 s (the mailbox is polled: its interrupts stay masked) */
			uint64_t quiet;

			if (pdp.head != pdp.tail) {
				cp.busy_ms = now_ms();
			}
			quiet = now_ms() - cp.busy_ms;
			IOSleep(quiet > 5000 ? 50 : quiet > 300 ? 10 : 1);
		} else {
			IOSleep(1);
		}
	}
#if CP_S5000AP
	cellular_clear();
#endif
	if (cp.normal_asked) {
	}
	if (cp.data_step != 0) {
	}
	if (cp.stage >= 7 && cp.data_step != 0) {
	}
	bzero(cp.ip4, sizeof(cp.ip4));
	bzero(cp.dns4, sizeof(cp.dns4));
	cp.have4 = false;
	print_state();
	cp_stop(!alive ? "it crashed" : why != NULL ? why : why5 != NULL ? why5 : "the watch is over, or asked to");
	set_state(alive && why == NULL ? 200 : 104);
}

/* loader_return(): the CP in reset before the phone is handed back, if this run started it */
void hakios_shannon_quiesce(void);
void
hakios_shannon_quiesce(void)
{
	if (cp.started) {
		cp_go = 2;
		for (uint32_t i = 0; i < 500 && cp.started; i++) {
			IOSleep(10);
		}
	}
}

void hakios_shannon_init(void);
void
hakios_shannon_init(void)
{
	thread_t thread;
	uint32_t n = 0;

	if (!PE_parse_boot_argn("cp", &n, sizeof(n)) || n == 0) {
		return;
	}
	cp.stage = n > 7 ? 7 : n;
	cp.rev = 26;
	cp.wait_s = cp.stage >= 4 ? 25 : 20;
	cp.delay_s = 30;
	cp.phone_state = cp.sim_status = cp.reg_state = -1;
	cp.tech = cp.bars = -1;
	PE_parse_boot_argn("cp_rfs", &cp.rfs_open, sizeof(cp.rfs_open));
	cp.vss_on = 1;
	PE_parse_boot_argn("cp_nv", &cp.nv_file, sizeof(cp.nv_file));
	PE_parse_boot_argn("cp_if", &cp.if_on, sizeof(cp.if_on));
	PE_parse_boot_argn("cp_route", &cp.route_on, sizeof(cp.route_on));
	cp.if_kb = 0;                    /* no budget by default; cp_if_kb=N keeps an optional cap */
	PE_parse_boot_argn("cp_if_kb", &cp.if_kb, sizeof(cp.if_kb));
	PE_parse_boot_argn("cp_vss", &cp.vss_on, sizeof(cp.vss_on));
	PE_parse_boot_argn("cp_rev", &cp.rev, sizeof(cp.rev));
	PE_parse_boot_argn("cp_ds", &cp.ds, sizeof(cp.ds));
	PE_parse_boot_argn("cp_wait", &cp.wait_s, sizeof(cp.wait_s));
	PE_parse_boot_argn("cp_delay", &cp.delay_s, sizeof(cp.delay_s));
	PE_parse_boot_argn("cp_sim", &cp.sim_probe, sizeof(cp.sim_probe));
	if (PE_parse_boot_argn("cp_apn", cp.apn, sizeof(cp.apn))) {
		cp.apn[sizeof(cp.apn) - 1] = 0;
		for (uint32_t i = 0; cp.apn[i] != 0; i++) {
			char c = cp.apn[i];

			if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-')) {
				cp.apn[0] = 0;          /* not a name: no stage 6 */
				break;
			}
		}
	}
	cp.data_result = -1;
	{
		char text[20] = "";
		uint32_t part = 0, value = 0, digits = 0;
		bool good = PE_parse_boot_argn("cp_ping", text, sizeof(text));

		/* A.B.C.D, four numbers of at most 255 */
		text[sizeof(text) - 1] = 0;
		for (uint32_t i = 0; good; i++) {
			char c = text[i];

			if (c >= '0' && c <= '9') {
				value = value * 10 + (uint32_t)(c - '0');
				good = ++digits <= 3 && value <= 255;
			} else if (((c == '.' && part < 3) || (c == 0 && part == 3)) && digits != 0) {
				cp.ping4[part++] = (uint8_t)value;
				value = digits = 0;
				if (c == 0) {
					break;
				}
			} else {
				good = false;
			}
		}
		cp.ping_given = good && part == 4 && cp.ping4[0] != 0 && cp.ping4[0] != 127 && cp.ping4[0] < 224;
	}
	cp.dns_id = (uint16_t)(mach_absolute_time() >> 4);
	cp.dns_port = (uint16_t)(0xc000u | (mach_absolute_time() & 0x3fffu));
	if (cp.delay_s > 600) {
		cp.delay_s = 600;
	}
	if (cp.wait_s > 600) {
		cp.wait_s = 600;
	}
	if (kernel_thread_start(cp_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
	}
}

/* Graceful shutdown hook: ask the CP for LPM (EPS Detach) before AP reset/poweroff. */
void hakios_shannon_stop(void);

void
hakios_shannon_stop(void)
{
	if (cp.stage < 5 || !cp.normal_asked || cp.back_asked) {
		return;
	}
	cp_go = 2;
	for (int i = 0; i < 30; i++) {
		if (cp.back_asked && cp.phone_state == 1) {
			break;
		}
		IOSleep(50);
	}
}
