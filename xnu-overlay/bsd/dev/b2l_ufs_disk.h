/* SPDX-License-Identifier: MIT */
#ifndef B2L_UFS_DISK_H
#define B2L_UFS_DISK_H
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Called once after BSD pseudo devices and before root discovery. */
void b2l_ufs_disk_init(void);
/* Only the selected unique HFS node can become a native root: SYSTEM or
 * USERDATA on UFS, or b2lroot on the SD card when rd= names the card. */
int b2l_ufs_root_device(dev_t *dev);
/* "b2lufs0pN" or "b2lsd0pN" for a partition device of this driver. */
int b2l_ufs_root_name(dev_t dev, char *name, size_t size);
#ifdef __cplusplus
}
#endif
#endif
