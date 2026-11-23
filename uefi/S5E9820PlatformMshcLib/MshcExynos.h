/**
  Exynos 9820 microSD slot: controller timing, pins and supplies.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef _MSHC_EXYNOS_H_
#define _MSHC_EXYNOS_H_

//
// CLKSEL <div fine-drive drive sample>. The values are the ones Linux runs on
// this slot (exynos9820-beyond2lte.dts: samsung,dw-mshc-ciu-div = <3>,
// samsung,dw-mshc-sdr-timing = <0 2>; dw_mmc-exynos.c puts the divider value
// into the drive field for both UHS-I SDR modes). The sample phase of the UHS
// modes is a starting point only: CMD19 tuning replaces it.
//
#define MSHC_CLKSEL_DIV          (3)
#define MSHC_TIMING_SDR          CLKSEL_TIMING (3, 0, 2, 0)
#define MSHC_TIMING_SDR50        CLKSEL_TIMING (3, 0, 3, 0)
#define MSHC_TIMING_SDR104       CLKSEL_TIMING (3, 0, 3, 0)

//
// Controller registers the board library reads for its report, or sets once
// the bus runs at SDR104 (as Linux does for every SDR104 read): a read starts
// only when the FIFO has room for a whole 512-byte block, so the card clock
// is never stopped inside a block.
//
#define MSHC_REG_CLKDIV          (0x08)
#define MSHC_REG_VERID           (0x6C)
#define MSHC_REG_UHS             (0x74)
#define MSHC_REG_CDTHRCTL        (0x100)
#define MSHC_CDTHRCTL_READ_512   ((512U << 16) | 0x1)
#define MSHC_VERID_240A          (0x240A)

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
// (3 = on), bits 5:0 voltage, 1.8 V + 25 mV a step for LDO2 and LDO15
// (Linux drivers/regulator/s2mps11.c: regulator_desc_s2mps19_ldo(2,
// MIN_1800_MV, STEP_25_MV) and (15, ...); include/linux/mfd/samsung/s2mps19.h:
// L1CTRL = 0x46, vsel mask bits 5:0, enable mask bits 7:6). 1.8 V is
// selector 0: LDO2 on at 1.8 V reads 0xC0.
//
#define S2MPS19_SPEEDY_BUS       (0)
#define S2MPS19_PM_SLAVE         (0x01)
#define S2MPS19_LDO_CTRL(n)      (0x45 + (n))
#define S2MPS19_LDO_ON           (0xC0)
#define S2MPS19_LDO_VSEL_MASK    (0x3F)
#define S2MPS19_LDO_VSEL_2V8     (0x28)
#define S2MPS19_LDO_VSEL_1V8     (0x00)

#define SD_LDO_VMMC              (15)   // card supply
#define SD_LDO_VQMMC             (2)    // bus and pad supply

#endif /* _MSHC_EXYNOS_H_ */
