/**
  Bring-up policy of the beyond2lte SD slot. scripts/import-sd-firmware.py
  rewrites this file in the firmware tree; this copy is the default.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef _B2L_SD_POLICY_H_
#define _B2L_SD_POLICY_H_

//
// 1: print the clock, pin and regulator state and leave the slot untouched.
// Nothing is written to the PMIC, the clock controller or a pin, and no
// card is reported.
//
#define B2L_SD_PROBE_ONLY  0

#endif /* _B2L_SD_POLICY_H_ */
