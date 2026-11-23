/**
  Exynos 9820 clock path of the microSD controller.

  PLL_MMC (inside CMU_FSYS1) -> MUX_CLK_FSYS1_MMC_CARD -> DIV_CLK_FSYS1_MMC_CARD
  -> SDCLKIN. The bootloader leaves PLL_MMC locked and selected.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef _CMU_H_
#define _CMU_H_

#define CMU_FSYS1_BASE                     0x13C00000

#define PLL_CON0_MUX_FSYS1_MMC_CARD_USER   (CMU_FSYS1_BASE + 0x0120)
#define PLL_CON0_PLL_MMC                   (CMU_FSYS1_BASE + 0x01A0)
#define CLK_CON_MUX_CLK_FSYS1_MMC_CARD     (CMU_FSYS1_BASE + 0x1004)
#define CLK_CON_DIV_CLK_FSYS1_MMC_CARD     (CMU_FSYS1_BASE + 0x1804)
#define CLK_CON_GAT_MMC_CARD_I_ACLK        (CMU_FSYS1_BASE + 0x2028)
#define CLK_CON_GAT_MMC_CARD_SDCLKIN       (CMU_FSYS1_BASE + 0x202C)
#define QCH_CON_MMC_CARD_QCH               (CMU_FSYS1_BASE + 0x3030)

#define CMU_PLL_ENABLE                     (0x1U << 31)
#define CMU_PLL_STABLE                     (0x1U << 29)

#define CMU_MUX_SEL_PLL_MMC                (0x1)
#define CMU_MUX_BUSY                       (0x1 << 16)

#define CMU_DIV_RATIO_MASK                 (0x1FF)
#define CMU_DIV_BUSY                       (0x1 << 16)

//
// Measured under Linux on this phone: 806,000,396 Hz.
//
#define MSHC_CIU_CLOCK_PLL_HZ              (806000000)

#define MSHC_CCLKIN_MIN                    (25000000)

#define CMU_TIMEOUT_COUNT                  (10000)

#endif /* _CMU_H_ */
