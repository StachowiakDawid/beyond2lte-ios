/* SPDX-License-Identifier: BSD-2-Clause */
/* Exynos 9820 microSD slot (DesignWare host at 0x13d00000). The firmware's
 * MshcDxe powers the slot, sets pins and clocks, identifies and selects the
 * card and leaves all of that in place. This transport inherits that state:
 * it never touches a regulator, a clock, a pin or the bus mode, never
 * re-identifies the card, and runs polled with the controller's interrupts
 * masked. See b2l_sd_protocol.h for the data path. */
#if defined(ARM64_BOARD_CONFIG_B2L)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <pexpert/device_tree.h>
#include <libkern/libkern.h>
#include "b2l_sd_transport.h"
#include "b2l_sd_protocol.h"

#define B2L_SD_BASE 0x13d00000ULL
#define B2L_SD_ATTEMPTS 3U

extern vm_offset_t ml_io_map(vm_offset_t,vm_size_t);
static LCK_GRP_DECLARE(b2l_sd_group,"b2l_sd_transport");
static LCK_MTX_DECLARE(b2l_sd_mutex,&b2l_sd_group);
static struct {
    vm_offset_t base;
    struct b2l_sd_io io;
    struct b2l_sd_geometry geometry;
    int initialized,error,poisoned,write_reported;
    unsigned retries;
} host;

static uint32_t native_read(void *unused,uint32_t offset)
{ (void)unused; return *(volatile uint32_t *)(host.base+offset); }
static void native_write(void *unused,uint32_t offset,uint32_t value)
{ (void)unused; *(volatile uint32_t *)(host.base+offset)=value; __builtin_arm_dsb(0xf); }
static uint64_t native_clock(void *unused)
{ (void)unused;return mach_absolute_time(); }
static void native_pause(void *unused)
{ (void)unused;delay(1); }
static int to_errno(int error)
{
    switch(error) {
    case B2L_SD_OK:return 0;
    case B2L_SD_BAD_ARGUMENT:return EINVAL;
    case B2L_SD_UNSUPPORTED:return ENOTSUP;
    case B2L_SD_BUSY:return EBUSY;
    case B2L_SD_TIMEOUT:return ETIMEDOUT;
    default:return EIO;
    }
}
static int bounds(uint64_t lba,uint32_t blocks,const void *buffer)
{
    return lba>host.geometry.block_count || blocks>host.geometry.block_count-lba ||
        blocks>B2L_SD_MAX_TRANSFER_BYTES/B2L_SD_BLOCK_SIZE || (blocks&&!buffer);
}
/* See b2l_sd_transfer for the retry rule. Only failures are logged. */
static int transfer(int write,uint64_t lba,uint32_t blocks,void *in_out)
{
    struct b2l_sd_result result;
    int error=b2l_sd_transfer(&host.io,write,(uint32_t)lba,blocks,in_out,B2L_SD_ATTEMPTS,&result);
    if(result.error) {
        host.retries+=result.attempts-1;
        printf("B2L SD: %s lba=%llu blocks=%u first error=%d RINTSTS=0x%x STATUS=0x%x R1=0x%x attempts=%u result=%d\n",
            write?"write":"read",lba,blocks,result.error,result.rintsts,result.status,
            result.response,result.attempts,error);
    }
    if(result.lost) {
        host.poisoned=1;
        printf("B2L SD: card did not return to the transfer state error=%d R1=0x%x; card disabled\n",
            result.lost,host.io.last_response);
    }
    return to_errno(error);
}
int b2l_sd_transport_init(struct b2l_sd_geometry *out)
{
    DTEntry chosen;
    const void *property;
    unsigned size;
    struct b2l_sd_handoff handoff;
    unsigned char probe[B2L_SD_BLOCK_SIZE];
    int error=0;
    if(!out)return EINVAL;
    lck_mtx_lock(&b2l_sd_mutex);
    if(host.initialized) { error=host.error;goto done; }
    host.initialized=1;
    if(SecureDTLookupEntry(NULL,"/chosen",&chosen)!=kSuccess) { error=ENOENT;goto done; }
    /* What firmware did with the slot, whether or not a card came of it. */
    if(SecureDTGetProperty(chosen,"b2l,sd-firmware",&property,&size)==kSuccess &&
        size==sizeof(struct b2l_sd_firmware_report)) {
        struct b2l_sd_firmware_report r;
        memcpy(&r,property,sizeof(r));
        printf("B2L SD: firmware stage=%u status=0x%x flags=0x%x PLL_CON0=0x%x MUX=0x%x DIV=0x%x GPA1=0x%x GPF1=0x%x LDO15=%02x->%02x LDO2=%02x->%02x cycles=%u\n",
            r.stage,r.status,r.flags,r.pll_con0,r.mux,r.div,r.gpa1_dat,r.gpf1_con,
            r.ldo15_before,r.ldo15_after,r.ldo2_before,r.ldo2_after,r.power_cycles);
    }
    if(SecureDTGetProperty(chosen,"b2l,sd-card",&property,&size)!=kSuccess) {
        error=ENOENT;goto done;
    }
    if(size!=sizeof(handoff)) { error=EINVAL;goto done; }
    memcpy(&handoff,property,sizeof(handoff));
    if(!b2l_sd_handoff_valid(&handoff)) {
        printf("B2L SD: unsupported card handoff blocks=%llu block-size=%u version=%u\n",
            handoff.block_count,handoff.block_size,handoff.version);
        error=ENOTSUP;goto done;
    }
    host.base=ml_io_map(B2L_SD_BASE,4096);
    if(!host.base) { error=ENOMEM;goto done; }
    host.io=(struct b2l_sd_io){.read=native_read,.write=native_write,.clock=native_clock,.pause=native_pause};
    nanoseconds_to_absolutetime(1ULL*NSEC_PER_SEC,&host.io.command_ticks);
    nanoseconds_to_absolutetime(5ULL*NSEC_PER_SEC,&host.io.data_ticks);
    nanoseconds_to_absolutetime(10ULL*NSEC_PER_SEC,&host.io.busy_ticks);
    error=b2l_sd_inherit(&host.io);
    if(error) {
        printf("B2L SD: inherited host unavailable error=%d CTRL=0x%x CLKENA=0x%x CTYPE=0x%x STATUS=0x%x R1=0x%x\n",
            error,native_read(NULL,B2L_SD_CTRL),native_read(NULL,B2L_SD_CLKENA),
            native_read(NULL,B2L_SD_CTYPE),native_read(NULL,B2L_SD_STATUS),host.io.last_response);
        error=to_errno(error);if(error==EINVAL)error=EIO;
        goto done;
    }
    host.geometry.block_count=handoff.block_count;host.geometry.block_size=B2L_SD_BLOCK_SIZE;
    /* Both ends must answer before anything trusts the reported capacity. */
    error=transfer(0,0,1,probe);
    if(!error)error=transfer(0,handoff.block_count-1,1,probe);
    if(error || host.poisoned) { if(!error)error=EIO;goto done; }
    printf("B2L SD: inherited card blocks=%llu (%llu MiB) %u-bit FIFO-words=%u; polled PIO; writes restricted by the root adapter\n",
        host.geometry.block_count,host.geometry.block_count>>11,
        native_read(NULL,B2L_SD_CTYPE)&1?4:1,host.io.fifo_words);
done:
    host.error=error;
    if(!error)*out=host.geometry;
    lck_mtx_unlock(&b2l_sd_mutex);
    return error;
}
int b2l_sd_transport_read(uint64_t lba,uint32_t blocks,void *out)
{
    int error;
    lck_mtx_lock(&b2l_sd_mutex);
    if(!host.initialized || host.error || host.poisoned)error=ENXIO;
    else if(bounds(lba,blocks,out))error=EINVAL;
    else error=blocks?transfer(0,lba,blocks,out):0;
    lck_mtx_unlock(&b2l_sd_mutex);return error;
}
int b2l_sd_transport_write(uint64_t lba,uint32_t blocks,const void *in)
{
    int error;
    lck_mtx_lock(&b2l_sd_mutex);
    if(!host.initialized || host.error || host.poisoned)error=ENXIO;
    else if(bounds(lba,blocks,in))error=EINVAL;
    else error=blocks?transfer(1,lba,blocks,(void *)(uintptr_t)in):0;
    if(!error && blocks && !host.write_reported) {
        host.write_reported=1;
        printf("B2L SD: first native write programmed and verified by card status\n");
    }
    lck_mtx_unlock(&b2l_sd_mutex);return error;
}
/* No volatile cache is enabled on the card, so a flush is the proof that
 * the last write finished programming without a card error. */
int b2l_sd_transport_sync(void)
{
    int error;
    lck_mtx_lock(&b2l_sd_mutex);
    if(!host.initialized || host.error || host.poisoned)error=ENXIO;
    else {
        error=b2l_sd_check(&host.io);
        if(error) {
            printf("B2L SD: status check failed error=%d R1=0x%x\n",error,host.io.last_response);
            if(b2l_sd_recover(&host.io))host.poisoned=1;
        }
        error=to_errno(error);
    }
    lck_mtx_unlock(&b2l_sd_mutex);return error;
}
#endif
