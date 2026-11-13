/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef B2L_BOOT_METADATA_H
#define B2L_BOOT_METADATA_H
/* Optional BOOT-v2 reserved field, 32 bytes after the seed:
 *   0..15  WiFi:        "B2LWIFI1", six address octets, two zero bytes
 *   16..31 run control: "B2LR", u16 watchdog seconds, u16 flags,
 *                       u32 run seconds, u32 zero
 * Either half may be all zero, meaning absent. Device-specific bytes belong in
 * local packaging input, never in this source or a printed manifest. The run
 * control half is meant to be rewritten in place on the BOOT partition, so
 * changing it needs no rebuild. */
#define B2L_WIFI_MAC_BYTES 6U
#define B2L_BOOT_METADATA_BYTES 32U
#define B2L_RUN_CONTROL_OFFSET 16U
#define B2L_WDT_MAX_SECONDS 80U          /* 26 MHz / 128 / 256 into a 16-bit count */
/* At the run limit, stop feeding the watchdog instead of restarting: proves
 * that a watchdog reset reaches recovery. */
#define B2L_RUN_FLAG_WDT_TEST 0x1U
#define B2L_RUN_FLAGS_KNOWN B2L_RUN_FLAG_WDT_TEST
static inline int b2l_wifi_mac_valid(const unsigned char mac[6])
{
    unsigned any=0;
    for(unsigned i=0;i<6;i++)any|=mac[i];
    return any && !(mac[0]&1U);
}
/* 0: legacy absent field; 1: valid WiFi metadata; -1: malformed field.
 * All six output bytes are cleared even on absence or failure. */
static inline int b2l_boot_wifi_decode(const unsigned char field[32],unsigned char mac[6])
{
    static const unsigned char tag[8]={'B','2','L','W','I','F','I','1'};
    unsigned any=0;
    for(unsigned i=0;i<6;i++)mac[i]=0;
    for(unsigned i=0;i<B2L_RUN_CONTROL_OFFSET;i++)any|=field[i];
    if(!any)return 0;
    for(unsigned i=0;i<8;i++)if(field[i]!=tag[i])return -1;
    for(unsigned i=14;i<B2L_RUN_CONTROL_OFFSET;i++)if(field[i])return -1;
    if(!b2l_wifi_mac_valid(field+8))return -1;
    for(unsigned i=0;i<6;i++)mac[i]=field[8+i];
    return 1;
}
struct b2l_run_control {
    unsigned wdt_seconds;   /* 0: hardware watchdog left off */
    unsigned run_seconds;   /* 0: no run limit */
    unsigned flags;
};
/* 0: absent (both zero); 1: valid; -1: malformed (both zero on return). */
static inline int b2l_boot_run_decode(const unsigned char field[32],struct b2l_run_control *rc)
{
    const unsigned char *p=field+B2L_RUN_CONTROL_OFFSET;
    unsigned any=0;
    rc->wdt_seconds=0;rc->run_seconds=0;rc->flags=0;
    for(unsigned i=0;i<16;i++)any|=p[i];
    if(!any)return 0;
    if(p[0]!='B'||p[1]!='2'||p[2]!='L'||p[3]!='R')return -1;
    if(p[12]|p[13]|p[14]|p[15])return -1;
    unsigned flags=(unsigned)p[6]|(unsigned)p[7]<<8;
    if(flags&~B2L_RUN_FLAGS_KNOWN)return -1;
    unsigned wdt=(unsigned)p[4]|(unsigned)p[5]<<8;
    unsigned run=(unsigned)p[8]|(unsigned)p[9]<<8|(unsigned)p[10]<<16|(unsigned)p[11]<<24;
    if(wdt>B2L_WDT_MAX_SECONDS||(wdt&&wdt<20))return -1;
    if((flags&B2L_RUN_FLAG_WDT_TEST)&&(!wdt||!run))return -1;
    rc->wdt_seconds=wdt;rc->run_seconds=run;rc->flags=flags;
    return 1;
}
#endif
