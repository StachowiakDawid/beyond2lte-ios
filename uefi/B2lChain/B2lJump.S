// SPDX-License-Identifier: BSD-2-Clause
// VOID B2lJump (UINT64 Entry): leave the caller's EL1 translation regime the
// way S-Boot hands over to a kernel and branch to Entry. Nothing here touches
// memory between the cache clean and the MMU switch-off, so no dirty line
// can be stranded behind the disabled cache.
#include <AsmMacroLib.h>

ASM_FUNC(B2lJump)
  mov   x19, x0
  msr   daifset, #0xf

  // Clean and invalidate every data/unified cache level up to LoC, by set/way.
  mrs   x0, clidr_el1
  and   x3, x0, #0x07000000
  lsr   x3, x3, #23              // LoC * 2
  cbz   x3, 5f
  mov   x10, #0                  // level * 2 (CSSELR format)
1:
  add   x2, x10, x10, lsr #1     // level * 3
  lsr   x1, x0, x2
  and   x1, x1, #7               // cache type at this level
  cmp   x1, #2
  b.lt  4f                       // instruction cache only, or none
  msr   csselr_el1, x10
  isb
  mrs   x1, ccsidr_el1
  and   x2, x1, #7
  add   x2, x2, #4               // log2 (line bytes)
  mov   x4, #0x3ff
  and   x4, x4, x1, lsr #3       // ways - 1
  clz   w5, w4                   // way field shift
  mov   x7, #0x7fff
  and   x7, x7, x1, lsr #13      // sets - 1
2:
  mov   x9, x4
3:
  lsl   x6, x9, x5
  orr   x11, x10, x6
  lsl   x6, x7, x2
  orr   x11, x11, x6
  dc    cisw, x11
  subs  x9, x9, #1
  b.ge  3b
  subs  x7, x7, #1
  b.ge  2b
4:
  add   x10, x10, #2
  cmp   x3, x10
  b.gt  1b
5:
  dsb   sy
  isb

  // MMU, data cache and instruction cache off.
  mrs   x0, sctlr_el1
  bic   x0, x0, #(1 << 0)
  bic   x0, x0, #(1 << 2)
  bic   x0, x0, #(1 << 12)
  msr   sctlr_el1, x0
  isb
  ic    iallu
  tlbi  vmalle1
  dsb   sy
  isb

  mov   x0, xzr
  mov   x1, xzr
  mov   x2, xzr
  mov   x3, xzr
  br    x19
