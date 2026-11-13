/* SPDX-License-Identifier: BSD-2-Clause */
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include "../uefi/XnuLoader/BootMetadata.h"
static void run_field3(unsigned char *f,unsigned wdt,unsigned run,unsigned flags){
 memcpy(f+16,"B2LR",4);f[20]=wdt&255;f[21]=wdt>>8;f[22]=flags&255;f[23]=flags>>8;
 for(unsigned i=0;i<4;i++)f[24+i]=(run>>(8*i))&255;
 memset(f+28,0,4);
}
static void run_field(unsigned char *f,unsigned wdt,unsigned run){run_field3(f,wdt,run,0);}
int main(void){
 unsigned char field[32]={0},mac[6];memset(mac,255,6);
 struct b2l_run_control rc={9,9,9};
 assert(b2l_boot_wifi_decode(field,mac)==0 && !memcmp(mac,(unsigned char[6]){0},6));
 assert(b2l_boot_run_decode(field,&rc)==0 && rc.wdt_seconds==0 && rc.run_seconds==0);
 memcpy(field,"B2LWIFI1",8);field[8]=2;field[13]=1;
 assert(b2l_boot_wifi_decode(field,mac)==1 && mac[0]==2 && mac[5]==1);
 for(unsigned i=14;i<16;i++){field[i]=1;assert(b2l_boot_wifi_decode(field,mac)==-1);assert(!memcmp(mac,(unsigned char[6]){0},6));field[i]=0;}
 /* Run control is independent of the WiFi half, in both directions. */
 run_field(field,60,900);
 assert(b2l_boot_wifi_decode(field,mac)==1 && mac[0]==2);
 assert(b2l_boot_run_decode(field,&rc)==1 && rc.wdt_seconds==60 && rc.run_seconds==900);
 unsigned char nowifi[32]={0};run_field(nowifi,0,0x01020304);
 assert(b2l_boot_wifi_decode(nowifi,mac)==0);
 assert(b2l_boot_run_decode(nowifi,&rc)==1 && rc.wdt_seconds==0 && rc.run_seconds==0x01020304);
 for(unsigned i=16;i<32;i++){
  if(i>=20&&i<22)continue; if(i>=24&&i<28)continue;
  field[i]^=0x40;assert(b2l_boot_run_decode(field,&rc)==-1 && rc.wdt_seconds==0 && rc.run_seconds==0);field[i]^=0x40;
 }
 run_field(field,81,0);assert(b2l_boot_run_decode(field,&rc)==-1);
 run_field(field,19,0);assert(b2l_boot_run_decode(field,&rc)==-1);
 run_field(field,80,0);assert(b2l_boot_run_decode(field,&rc)==1 && rc.wdt_seconds==80);
 run_field(field,20,0);assert(b2l_boot_run_decode(field,&rc)==1 && rc.wdt_seconds==20);
 run_field3(field,60,600,1);assert(b2l_boot_run_decode(field,&rc)==1 && rc.flags==1);
 run_field3(field,60,600,2);assert(b2l_boot_run_decode(field,&rc)==-1 && rc.flags==0);
 run_field3(field,0,600,1);assert(b2l_boot_run_decode(field,&rc)==-1);
 run_field3(field,60,0,1);assert(b2l_boot_run_decode(field,&rc)==-1);
 memset(field+16,0,16);
 field[0]^=1;assert(b2l_boot_wifi_decode(field,mac)==-1);field[0]^=1;
 field[8]=1;assert(b2l_boot_wifi_decode(field,mac)==-1);
 field[8]=0;field[13]=0;assert(b2l_boot_wifi_decode(field,mac)==-1);
 puts("Optional BOOT metadata: WiFi and run-control legacy, valid, corrupt and bound checks passed");
 return 0;
}
