#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/IoLib.h>
#include <Library/UfsHostBridge.h>

/*
 * The Exynos 9820 in the Galaxy S10 (beyond1lte).
 *
 * Values from the phone's own device tree (arch/arm64/boot/dts/exynos/exynos9820.dts, ufs node):
 *   HCI       0x13D60000   vendor 0x13D61100   UniPro 0x13D50000   protector 0x13D70000
 *   PHY PMA   0x13D64000
 *   VCC       gpd0-2, active high
 *   RST_N     gpf3-1 (function 2), REFCLK gpf3-0
 *   coherency 0x13C10700, bits 22/23
 *   gear      3, two lanes
 * The UFS clock is left as S-Boot set it (S-Boot itself reads the boot image from UFS); if the
 * controller does not answer, the CMU FSYS1 UFS_EMBD mux/div is the next thing to program.
 */

/*
 * The kernel's UFS_EMBD vclk LUT (cmucal-vclklut.c) is {177667 kHz, {2, 1}}:
 * MUX_CLKCMU_FSYS1_UFS_EMBD = 1 (PLL_SHARED0_DIV4), DIV = 2 (divide by 3),
 * which is the 177.667 MHz the calibration tables were validated at.
 */
#define UFS_SCLK                       177667000UL
#define CNT_VAL_1US_MASK               0x3FFU
#define UFSHCI_VS_1US_TO_CNT_VAL       0x110CU
#define UFSHCI_VS_UFSHCI_V2P1_CTRL     0x118CU
#define IA_TICK_SEL                    (1U << 16)

#define CMU_CMU_BASE                   0x1A240000UL
#define MUX_CLKCMU_UFS_EMBD            (CMU_CMU_BASE + 0x1078)
#define DIV_CLKCMU_UFS_EMBD            (CMU_CMU_BASE + 0x1864)
#define GAT_CLKCMU_UFS_EMBD            (CMU_CMU_BASE + 0x2080)
#define CMU_FSYS1_BASE                 0x13C00000UL
#define QCH_CON_UFS_EMBD_QCH           (CMU_FSYS1_BASE + 0x3070)
#define UFS_CLKCMU_TIMEOUT             100

#define EXYNOS9820_UFS_BASE            0x13D60000UL
#define EXYNOS9820_UFS_VS_BASE         (EXYNOS9820_UFS_BASE + 0x1100)
#define EXYNOS9820_UNIPRO_BASE         0x13D50000UL
#define EXYNOS9820_UFS_PADDR           0x13D70000UL
#define EXYNOS9820_PHY_PMA_BASE        (EXYNOS9820_UFS_BASE + 0x4000)

#define EXYNOS9820_PMU_BASE            0x15860000UL
#define EXYNOS9820_PMU_UFS_PHY_CONTROL (EXYNOS9820_PMU_BASE + 0x724)

#define EXYNOS9820_PERIC1_BASE         0x10830000UL
#define EXYNOS9820_GPD0_CON            (EXYNOS9820_PERIC1_BASE + 0x0A0)
#define EXYNOS9820_GPD0_DAT            (EXYNOS9820_PERIC1_BASE + 0x0A4)
#define EXYNOS9820_GPD0_PUD            (EXYNOS9820_PERIC1_BASE + 0x0A8)

/* gpf3 lives in the FSYS1 pinctrl block; GpioDxe on this board cannot map it (EFI_NOT_READY). */
#define EXYNOS9820_FSYS1_GPIO_BASE     0x13C40000UL
#define EXYNOS9820_GPF3_CON            (EXYNOS9820_FSYS1_GPIO_BASE + 0x40)
#define EXYNOS9820_GPF3_PUD            (EXYNOS9820_FSYS1_GPIO_BASE + 0x48)

#define EXYNOS9820_UFS_IOCOHERENCY     0x13C10700UL

STATIC
VOID
UfsVsSet1usToCnt (
  struct UfsHost *Ufs
  )
{
  UINT32 Value = MmioRead32 ((UINTN)(Ufs->IoAddr + UFSHCI_VS_UFSHCI_V2P1_CTRL));

  Value |= IA_TICK_SEL;
  MmioWrite32 ((UINTN)(Ufs->IoAddr + UFSHCI_VS_UFSHCI_V2P1_CTRL), Value);
  MmioWrite32 ((UINTN)(Ufs->IoAddr + UFSHCI_VS_1US_TO_CNT_VAL), (UFS_SCLK / 1000000) & CNT_VAL_1US_MASK);
}

STATIC
VOID
UfsSetUniProClk (
  struct UfsHost *Ufs
  )
{
  UINT32 Timeout;
  UINT32 Register;

  /* Select PLL_SHARED0_DIV4, then divide by 3 -> 177.667 MHz. */
  MmioWrite32 (MUX_CLKCMU_UFS_EMBD, 1);
  for (Timeout = 0; (MmioRead32 (MUX_CLKCMU_UFS_EMBD) & BIT16) && (Timeout < UFS_CLKCMU_TIMEOUT); Timeout++)
    ;

  MmioWrite32 (DIV_CLKCMU_UFS_EMBD, 2);
  for (Timeout = 0; (MmioRead32 (DIV_CLKCMU_UFS_EMBD) & BIT16) && (Timeout < UFS_CLKCMU_TIMEOUT); Timeout++)
    ;

  /* Ungate the divider output (MANUAL=1, CG_VAL=1). */
  Register = MmioRead32 (GAT_CLKCMU_UFS_EMBD);
  Register |= (BIT20 | BIT21);
  MmioWrite32 (GAT_CLKCMU_UFS_EMBD, Register);

  /* Force the UFS QCH clock request on (ENABLE=1 means "skip handshake"). */
  Register = MmioRead32 (QCH_CON_UFS_EMBD_QCH);
  Register |= BIT0;
  MmioWrite32 (QCH_CON_UFS_EMBD_QCH, Register);

  UfsVsSet1usToCnt (Ufs);
}

EFI_STATUS
UfsBoardInit (
  struct UfsHost *Ufs
  )
{
  UINT32 Register;

  DEBUG ((EFI_D_INFO, "UFS: beyond1lte board init\n"));

  Ufs->IoAddr     = (VOID *)(UINTN)EXYNOS9820_UFS_BASE;
  Ufs->VsAddr     = (VOID *)(UINTN)EXYNOS9820_UFS_VS_BASE;
  Ufs->UniProAddr = (VOID *)(UINTN)EXYNOS9820_UNIPRO_BASE;
  Ufs->UfsPaddr   = (VOID *)(UINTN)EXYNOS9820_UFS_PADDR;
  Ufs->PhyPma     = (VOID *)(UINTN)EXYNOS9820_PHY_PMA_BASE;
  Ufs->DevPwrAddr = (VOID *)(UINTN)EXYNOS9820_GPD0_DAT;
  Ufs->DevPwrShift = 2;
  Ufs->PhyIsoAddr = (VOID *)(UINTN)EXYNOS9820_PMU_UFS_PHY_CONTROL;
  Ufs->MclkRate   = UFS_SCLK;
  Ufs->GearMode   = 3;

  UfsSetUniProClk (Ufs);

  /*
   * gpf3-0 = REFCLK, gpf3-1 = RST_N: function 2 (UFS), no pull.
   * The FSYS1 pinctrl bank is programmed directly: GpioDxe's controller 3 is not mapped
   * on this board and returns EFI_NOT_READY before any pin is touched.
   */
  Register = MmioRead32 (EXYNOS9820_GPF3_CON);
  Register = (Register & ~0xFFU) | 0x22U;
  MmioWrite32 (EXYNOS9820_GPF3_CON, Register);
  Register = MmioRead32 (EXYNOS9820_GPF3_PUD);
  Register &= ~0xFU;
  MmioWrite32 (EXYNOS9820_GPF3_PUD, Register);

  /* gpd0-2 = UFS VCC: output, driven high (PERIC1 pinctrl). */
  Register = MmioRead32 (EXYNOS9820_GPD0_CON);
  Register = (Register & ~0xF00U) | 0x100U;
  MmioWrite32 (EXYNOS9820_GPD0_CON, Register);
  Register = MmioRead32 (EXYNOS9820_GPD0_DAT);
  Register |= BIT2;
  MmioWrite32 (EXYNOS9820_GPD0_DAT, Register);
  Register = MmioRead32 (EXYNOS9820_GPD0_PUD);
  Register &= ~(0x3U << 4);
  MmioWrite32 (EXYNOS9820_GPD0_PUD, Register);

  /* UFS I/O coherency: the phone's ufs-io-coherency node */
  Register = MmioRead32 (EXYNOS9820_UFS_IOCOHERENCY);
  Register |= (BIT22 | BIT23);
  MmioWrite32 (EXYNOS9820_UFS_IOCOHERENCY, Register);

  return EFI_SUCCESS;
}
