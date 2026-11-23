/* SPDX-License-Identifier: BSD-2-Clause */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../uefi/XnuLoader/BootDevicePath.h"
int main(void)
{
    unsigned char path[67]={1,4,21,0,0x91,0x8e,0x2c,0x5f,0x3d,0x7a,0x6e,0x4b,
        0x9c,0x14,0xf0,0x2a,0x68,0xb7,0x3d,0xc1,3,
        4,1,42,0};
    path[61]=2;path[62]=2;path[63]=0x7f;path[64]=0xff;path[65]=4;
    b2l_u32 lun=99;
    assert(!b2l_boot_ufs_lun(path,sizeof(path),&lun) && lun==3);
    for(size_t length=0;length<sizeof(path);length++)assert(b2l_boot_ufs_lun(path,length,&lun));
    unsigned char bad[sizeof(path)];
    memcpy(bad,path,sizeof(path));bad[20]=8;assert(b2l_boot_ufs_lun(bad,sizeof(bad),&lun));
    memcpy(bad,path,sizeof(path));bad[4]^=1;assert(b2l_boot_ufs_lun(bad,sizeof(bad),&lun));
    memcpy(bad,path,sizeof(path));bad[23]=0;assert(b2l_boot_ufs_lun(bad,sizeof(bad),&lun));
    memcpy(bad,path,sizeof(path));bad[62]=0;assert(b2l_boot_ufs_lun(bad,sizeof(bad),&lun));
    memcpy(bad,path,sizeof(path));bad[64]=1;assert(b2l_boot_ufs_lun(bad,sizeof(bad),&lun));
    memcpy(bad,path,sizeof(path));bad[2]=0xff;bad[3]=0xff;assert(b2l_boot_ufs_lun(bad,sizeof(bad),&lun));
    assert(b2l_boot_ufs_lun(path,25,&lun));
    /* MshcDxe: vendor node with controller 0, then end or one GPT partition. */
    unsigned char card[25]={1,4,21,0,0x8e,0x5d,0x2d,0x1e,0x4a,0x7c,0x19,0x4f,
        0x9a,0x6b,0x30,0x88,0x21,0x4d,0xc1,0x02,0, 0x7f,0xff,4,0};
    unsigned char part[67]={1,4,21,0,0x8e,0x5d,0x2d,0x1e,0x4a,0x7c,0x19,0x4f,
        0x9a,0x6b,0x30,0x88,0x21,0x4d,0xc1,0x02,0, 4,1,42,0};
    part[61]=2;part[62]=2;part[63]=0x7f;part[64]=0xff;part[65]=4;
    int partition=9;
    assert(!b2l_boot_sd_path(card,sizeof(card),&partition) && partition==0);
    assert(!b2l_boot_sd_path(part,sizeof(part),&partition) && partition==1);
    for(size_t length=0;length<sizeof(part);length++)if(length!=sizeof(card))assert(b2l_boot_sd_path(part,length,&partition));
    for(size_t length=0;length<sizeof(card);length++)assert(b2l_boot_sd_path(card,length,&partition));
    assert(b2l_boot_sd_path(part,sizeof(card),&partition));
    /* The UFS path is not a card and the card is not a UFS LUN. */
    assert(b2l_boot_sd_path(path,sizeof(path),&partition) && b2l_boot_ufs_lun(part,sizeof(part),&lun));
    memcpy(bad,part,sizeof(part));bad[20]=1;assert(b2l_boot_sd_path(bad,sizeof(bad),&partition));
    memcpy(bad,part,sizeof(part));bad[5]^=1;assert(b2l_boot_sd_path(bad,sizeof(bad),&partition));
    memcpy(bad,part,sizeof(part));bad[2]=20;assert(b2l_boot_sd_path(bad,sizeof(bad),&partition));
    memcpy(bad,part,sizeof(part));bad[61]=1;assert(b2l_boot_sd_path(bad,sizeof(bad),&partition));
    memcpy(bad,part,sizeof(part));bad[23]=41;assert(b2l_boot_sd_path(bad,sizeof(bad),&partition));
    memcpy(bad,part,sizeof(part));bad[66]=1;assert(b2l_boot_sd_path(bad,sizeof(bad),&partition));
    memcpy(bad,part,sizeof(part));bad[63]=4;assert(b2l_boot_sd_path(bad,sizeof(bad),&partition));
    assert(b2l_boot_sd_path(NULL,25,&partition) && b2l_boot_sd_path(card,sizeof(card),NULL));
    puts("EFI BOOT vendor LUN, SD card path and malformed-node bounds tests passed");
}
