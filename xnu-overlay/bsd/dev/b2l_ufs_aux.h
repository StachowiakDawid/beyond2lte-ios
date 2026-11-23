/* SPDX-License-Identifier: MIT */
#ifndef B2L_UFS_AUX_H
#define B2L_UFS_AUX_H
#include "b2l_ufs_core.h"
#define B2L_SYSTEM_LOG_BYTES (16ULL * 1024 * 1024)
struct b2l_ufs_aux_layout { uint64_t partition_base,partition_size,hfs_size,log_base,log_size; unsigned index; };
int b2l_ufs_aux_layout(const struct b2l_gpt *,unsigned,uint32_t,uint64_t,struct b2l_ufs_aux_layout *);
/* Same SYSTEM layout when the root is not on this disk (SD card root): the
 * unique SYSTEM partition alone, with no USERDATA volume to relate it to. */
int b2l_ufs_aux_layout_detached(const struct b2l_gpt *,uint32_t,uint64_t,struct b2l_ufs_aux_layout *);
int b2l_ufs_aux_hfs(const unsigned char *,const unsigned char *,uint64_t);
#endif
