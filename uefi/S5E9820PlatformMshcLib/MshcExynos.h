/**
  Exynos 9820 microSD slot: controller timing, pins and supplies.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef _MSHC_EXYNOS_H_
#define _MSHC_EXYNOS_H_

//
// Same CLKSEL values as the Exynos 990: <div fine-drive drive sample>.
//
#define MSHC_CLKSEL_DIV          (3)
#define MSHC_TIMING_SDR          CLKSEL_TIMING (3, 0, 2, 0)
#define MSHC_TIMING_SDR50        CLKSEL_TIMING (3, 0, 4, 2)
#define MSHC_TIMING_SDR104       CLKSEL_TIMING (3, 0, 3, 0)

//
// Pin banks. CON, DAT, PUD and DRV at +0x0, +0x4, +0x8, +0xC; four bits a pin
// in CON, PUD and DRV.
//
#define GPF1_BASE                (0x13C40000)   // clk, cmd, d0..d3 = pins 0..5
#define GPA1_BASE                (0x15850020)   // pin 5 = tray detect, low = in

#define GPIO_CON                 (0x0)
#define GPIO_DAT                 (0x4)
#define GPIO_PUD                 (0x8)
#define GPIO_DRV                 (0xC)

#define GPIO_FIELD(Pin, Value)   ((UINT32)(Value) << ((Pin) * 4))
#define GPIO_FIELD_MASK(Pin)     GPIO_FIELD (Pin, 0xF)

#define GPIO_FUNC_INPUT          (0x0)
#define GPIO_FUNC_SD             (0x2)
#define GPIO_PULL_NONE           (0x0)
#define GPIO_PULL_UP             (0x3)
#define GPIO_DRV_CLK             (0x4)
#define GPIO_DRV_DATA            (0x3)

#define SD_CARD_DETECT_PIN       (5)

//
// S2MPS19 on Speedy bus 0. One control byte per LDO: bits 7:6 output mode
// (3 = on), bits 5:0 voltage, 1.8 V + 25 mV a step for LDO2 and LDO15.
//
#define S2MPS19_SPEEDY_BUS       (0)
#define S2MPS19_PM_SLAVE         (0x01)
#define S2MPS19_LDO_CTRL(n)      (0x45 + (n))
#define S2MPS19_LDO_ON           (0xC0)
#define S2MPS19_LDO_VSEL_MASK    (0x3F)
#define S2MPS19_LDO_VSEL_2V8     (0x28)

#define SD_LDO_VMMC              (15)   // card supply
#define SD_LDO_VQMMC             (2)    // bus and pad supply

#endif /* _MSHC_EXYNOS_H_ */
