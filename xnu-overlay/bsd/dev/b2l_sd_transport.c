/* SPDX-License-Identifier: BSD-2-Clause */
/* Exynos 9820 microSD slot (DesignWare host at 0x13d00000). The firmware's
 * MshcDxe powers the slot, sets pins and clocks, identifies and selects the
 * card, switches it to UHS-I (1.8 V, SDR104 or SDR50) when it can, and
 * leaves all of that in place. This transport inherits that state: it never
 * touches a regulator, a clock, a pin, the timing or the bus mode, never
 * re-identifies the card, and runs polled with the controller's interrupts
 * masked. Data moves by the controller's internal DMA through a bounce buffer
 * in loader-owned contiguous RAM, after a self-test against programmed I/O
 * that also picks how the engine is run (B2L_SD_DMA_* in b2l_sd_protocol.h);
 * programmed I/O remains the fallback (boot argument b2l_sd_dma=0: PIO only,
 * 2: DMA for reads only). A DMA read sleeps while the card sends, then asks
 * every 20 us (b2l_sd_sleep=0: asks all the time, as writes do). See b2l_sd_protocol.h for the data path. */
#if defined(ARM64_BOARD_CONFIG_B2L)
#include <sys/param.h>
#include <arm64/b2l_retained.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>
#include <arm/caches_internal.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <pexpert/arm64/b2l_ram.h>
#include <libkern/libkern.h>
#include "b2l_sd_transport.h"
#include "b2l_sd_protocol.h"

#define B2L_SD_BASE 0x13d00000ULL
#define B2L_SD_ATTEMPTS 3U
/* Descriptor ring (one page: 128 descriptors, 512 KiB) then the bounce
 * buffer, one physically contiguous allocation. */
#define B2L_SD_RING_BYTES 4096U
#define B2L_SD_DMA_BYTES (B2L_SD_RING_BYTES + B2L_SD_MAX_TRANSFER_BYTES)
/* Engine failures (after which a transfer was retried by PIO) before the
 * engine is given up for this boot. */
#define B2L_SD_DMA_FAILURE_LIMIT 3U
_Static_assert(B2L_SD_MAX_TRANSFER_BYTES % B2L_SD_DESC_BYTES == 0 &&
    B2L_SD_MAX_TRANSFER_BYTES / B2L_SD_DESC_BYTES <= B2L_SD_RING_BYTES / sizeof(struct b2l_sd_desc),
    "the ring covers the largest transfer");

extern vm_offset_t ml_io_map(vm_offset_t,vm_size_t);
extern ppnum_t pmap_find_phys(pmap_t,addr64_t);
static LCK_GRP_DECLARE(b2l_sd_group,"b2l_sd_transport");
static LCK_MTX_DECLARE(b2l_sd_mutex,&b2l_sd_group);
static struct {
    vm_offset_t base;
    struct b2l_sd_io io;
    struct b2l_sd_geometry geometry;
    int initialized,error,poisoned,write_reported;
    unsigned retries;
    /* DMA: the engine's memory, and what has been proven about it. */
    vm_offset_t dma_va;
    uint64_t dma_pa;
    struct b2l_sd_dma dma;
    int dma_write_verified,last_by_dma;
    unsigned dma_failures;
    struct b2l_sd_firmware_report report;
    int has_report;
    uint64_t waits;
} host;

static uint32_t native_read(void *unused,uint32_t offset)
{
    (void)unused; b2l_ret_enter(B2L_RET_SD,offset);
    uint32_t v=*(volatile uint32_t *)(host.base+offset); b2l_ret_leave(B2L_RET_SD); return v;
}
static void native_write(void *unused,uint32_t offset,uint32_t value)
{
    (void)unused; b2l_ret_enter(B2L_RET_SD,offset|1ull<<40);
    *(volatile uint32_t *)(host.base+offset)=value; __builtin_arm_dsb(0xf); b2l_ret_leave(B2L_RET_SD);
}
static uint64_t native_clock(void *unused)
{ (void)unused;return mach_absolute_time(); }
/* Not a spin: with no idle latency set (this port sets none) delay() blocks
 * the thread and arms a timer however short the time is, so every pause is a
 * wake-up and two context switches. */
static void native_pause(void *unused)
{ (void)unused;host.waits++;delay(1); }
static void native_sleep(void *unused,uint64_t ticks)
{ (void)unused;host.waits++;clock_delay_until(mach_absolute_time()+ticks); }
static void native_clean(void *unused,void *va,size_t bytes)
{ (void)unused; CleanPoC_DcacheRegion((vm_offset_t)va,bytes); __builtin_arm_dsb(0xf); }
static void native_flush(void *unused,void *va,size_t bytes)
{ (void)unused; FlushPoC_DcacheRegion((vm_offset_t)va,bytes); __builtin_arm_dsb(0xf); }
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
static const char *variant_name(int variant)
{
    switch(variant) {
    case B2L_SD_DMA_LINUX:return "linux-thresholds";
    case B2L_SD_DMA_SINGLE:return "single-item-bursts";
    case B2L_SD_DMA_NO_READ_THRESHOLD:return "no-read-threshold";
    default:return "?";
    }
}
/* A failed engine transfer (self-test or later), with everything that tells
 * how far it got: enough to decide the next step without another build. */
static void dma_report(struct b2l_sd_io *io,int variant,int error)
{
    const struct b2l_sd_dma_dump *d=&io->dma->dump;
    if(!d->valid) {
        printf("B2L SD: IDMAC failed variant=%d (%s) error=%d: transfer completed, data differs from PIO; FIFOTH=0x%x\n",
            variant,variant_name(variant),error,b2l_sd_dma_fifoth(io,variant));
        return;
    }
    printf("B2L SD: IDMAC failed variant=%d (%s) error=%d RINTSTS=0x%x STATUS=0x%x (fifo=%u rx-mark=%u mc-busy=%u dma-req=%u dma-ack=%u) IDSTS=0x%x (fsm=%u eb=%u)\n",
        variant,variant_name(variant),error,d->rintsts,d->status,B2L_SD_STATUS_FIFO(d->status),
        d->status&B2L_SD_STATUS_RX_MARK?1:0,d->status&B2L_SD_STATUS_MC_BUSY?1:0,
        d->status&B2L_SD_STATUS_DMA_REQ?1:0,d->status&B2L_SD_STATUS_DMA_ACK?1:0,
        d->idsts,B2L_SD_IDSTS_FSM(d->idsts),B2L_SD_IDSTS_EB(d->idsts));
    printf("B2L SD: IDMAC dump variant=%d CTRL=0x%x BMOD=0x%x FIFOTH=0x%x HCON=0x%x CDTHRCTL=0x%x AXI=0x%x IDINTEN=0x%x DBADDR=0x%llx DSCADDR=0x%llx BUFADDR=0x%llx BYTCNT=%u TCBCNT=%u TBBCNT=%u desc=%u des0-first=0x%x des0-last=0x%x ring=0x%llx bounce=0x%llx\n",
        variant,d->ctrl,d->bmod,d->fifoth,io->hcon,d->cdthrctl,d->axi,d->idinten,d->dbaddr,d->dscaddr,
        d->bufaddr,d->bytcnt,d->tcbcnt,d->tbbcnt,d->descriptors,d->first_des0,d->last_des0,
        io->dma->ring_pa,io->dma->buffer_pa);
}
/* See b2l_sd_transfer for the retry rule. Only failures are logged. */
static int transfer(int write,uint64_t lba,uint32_t blocks,void *in_out)
{
    struct b2l_sd_result result;
    int error=b2l_sd_transfer(&host.io,write,(uint32_t)lba,blocks,in_out,B2L_SD_ATTEMPTS,&result);
    /* The data of a successful transfer moved by DMA (no PIO retry). */
    host.last_by_dma=!error && result.dma && !result.dma_errors;
    if(result.error) {
        host.retries+=result.attempts-1;
        printf("B2L SD: %s lba=%llu blocks=%u first error=%d RINTSTS=0x%x STATUS=0x%x R1=0x%x IDSTS=0x%x attempts=%u dma=%u result=%d\n",
            write?"write":"read",lba,blocks,result.error,result.rintsts,result.status,
            result.response,result.idsts,result.attempts,result.dma,error);
    }
    if(result.dma_errors && host.io.dma && host.dma.dump.valid) {
        dma_report(&host.io,host.dma.variant,B2L_SD_DMA_ERROR);
        host.dma.dump.valid=0;
    }
    if(result.dma_errors && host.io.dma) {
        host.dma_failures+=result.dma_errors;
        if(host.dma_failures>=B2L_SD_DMA_FAILURE_LIMIT) {
            host.io.dma=NULL;
            printf("B2L SD: IDMAC given up after %u engine failures; polled PIO from now on\n",host.dma_failures);
        }
    }
    if(result.lost) {
        host.poisoned=1;
        printf("B2L SD: card did not return to the transfer state error=%d R1=0x%x; card disabled\n",
            result.lost,host.io.last_response);
    }
    return to_errno(error);
}
/* The engine's memory: kernel-allocated, physically contiguous, inside RAM
 * the loader owns, never a hole or a reserved bank (as for UFS). Then a
 * self-test of both ends of the card against programmed I/O. Any failure
 * leaves programmed I/O in charge. */
static void dma_setup(void)
{
    int mode=1,error,lost=0;
    if(PE_parse_boot_argn("b2l_sd_dma",&mode,sizeof(mode)) && mode==0) {
        printf("B2L SD: b2l_sd_dma=0; polled PIO\n");return;
    }
    if(!b2l_sd_dma_capable(&host.io)) {
        printf("B2L SD: no 64-bit internal DMA (HCON=0x%x); polled PIO\n",host.io.hcon);return;
    }
    if(!host.dma_va) {
        if(kmem_alloc_contig(kernel_map,&host.dma_va,B2L_SD_DMA_BYTES,PAGE_MASK,0,0,
            KMA_DATA|KMA_ZERO|KMA_PERMANENT,VM_KERN_MEMORY_IOKIT)!=KERN_SUCCESS) {
            host.dma_va=0;printf("B2L SD: no contiguous DMA memory; polled PIO\n");return;
        }
        ppnum_t page=pmap_find_phys(kernel_pmap,(addr64_t)host.dma_va);
        host.dma_pa=page?ptoa_64(page):0;
        int contiguous=page && !(host.dma_pa&4095) && b2l_ram_contains_range(b2l_owned_ram,
            b2l_owned_ram_count,host.dma_pa,B2L_SD_DMA_BYTES);
        for(uint32_t off=0;contiguous && off<B2L_SD_DMA_BYTES;off+=PAGE_SIZE)
            contiguous=ptoa_64(pmap_find_phys(kernel_pmap,(addr64_t)host.dma_va+off))==host.dma_pa+off;
        if(!contiguous) {
            /* Permanent: kept, never used. */
            printf("B2L SD: DMA extent pa=0x%llx bytes=%u not contiguous owned RAM; polled PIO\n",
                host.dma_pa,B2L_SD_DMA_BYTES);
            host.dma_pa=0;return;
        }
    }
    if(!host.dma_pa)return;
    host.dma=(struct b2l_sd_dma){
        .ring=(struct b2l_sd_desc *)host.dma_va,.ring_pa=host.dma_pa,
        .ring_count=B2L_SD_RING_BYTES/sizeof(struct b2l_sd_desc),
        .buffer=(unsigned char *)host.dma_va+B2L_SD_RING_BYTES,.buffer_pa=host.dma_pa+B2L_SD_RING_BYTES,
        .buffer_bytes=B2L_SD_MAX_TRANSFER_BYTES,.clean=native_clean,.flush=native_flush,
        .reads_only=mode==2};
    host.io.dma=&host.dma;
    /* What the engine starts from (firmware ran the card by PIO). */
    printf("B2L SD: IDMAC before use CTRL=0x%x BMOD=0x%x FIFOTH=0x%x HCON=0x%x VERID=0x%x CDTHRCTL=0x%x AXI=0x%x IDINTEN=0x%x IDSTS=0x%x DBADDR=0x%x%08x\n",
        native_read(NULL,B2L_SD_CTRL),native_read(NULL,B2L_SD_BMOD),host.io.fifoth,host.io.hcon,
        native_read(NULL,B2L_SD_VERID),host.io.cdthrctl,native_read(NULL,B2L_SD_AXI_CTRL),
        native_read(NULL,B2L_SD_IDINTEN),native_read(NULL,B2L_SD_IDSTS),
        native_read(NULL,B2L_SD_DBADDRU),native_read(NULL,B2L_SD_DBADDRL));
    /* The front of the card (MBR, GPT header and entries) and its last
     * blocks (backup GPT), each as one multi-block DMA read, for each way
     * of running the engine until one matches programmed I/O. */
    uint32_t front=host.geometry.block_count<128?(uint32_t)host.geometry.block_count:128;
    error=b2l_sd_dma_probe(&host.io,0,front,(uint32_t)(host.geometry.block_count-8),8,dma_report,&lost);
    if(error) {
        printf("B2L SD: IDMAC self-test failed in every variant, last error=%d%s; polled PIO\n",
            error,lost?", card not recovered":"");
        if(lost)host.poisoned=1;
        host.io.dma=NULL;
        return;
    }
    printf("B2L SD: IDMAC ring pa=0x%llx bounce pa=0x%llx %u KiB; self-test %u+8 blocks matched PIO; variant=%d (%s) FIFOTH=0x%x (PIO 0x%x) AXI=0x%x\n",
        host.dma.ring_pa,host.dma.buffer_pa,B2L_SD_MAX_TRANSFER_BYTES/1024,front,
        host.dma.variant,variant_name(host.dma.variant),b2l_sd_dma_fifoth(&host.io,host.dma.variant),
        host.io.fifoth,native_read(NULL,B2L_SD_AXI_CTRL));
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
        if(r.version==B2L_SD_REPORT_VERSION) {
            host.report=r;host.has_report=1;
            printf("B2L SD: firmware mode=%s card-clock=%u Hz CLKSEL=0x%x UHS_REG=0x%x tuning-pass=0x%02x runs=%u LDO2-1.8V=%02x\n",
                b2l_sd_mode_name(r.mode),r.card_clock_hz,r.clksel,r.uhs_reg,r.tuning_pass,
                r.tuning_runs,r.ldo2_uhs);
        }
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
    /* Both ends must answer before anything trusts the reported capacity
     * (programmed I/O: the engine is not set up yet). */
    error=transfer(0,0,1,probe);
    if(!error)error=transfer(0,handoff.block_count-1,1,probe);
    if(error || host.poisoned) { if(!error)error=EIO;goto done; }
    {
        int on=1;
        (void)PE_parse_boot_argn("b2l_sd_sleep",&on,sizeof(on));
        if(on) {
            /* 512 bytes on four lines: 1024 clocks. An unknown clock leaves
             * out the first sleep; fewer lines only make it too short. */
            uint32_t hz=host.has_report?host.report.card_clock_hz:0;
            if(hz>=1000000)nanoseconds_to_absolutetime(1024ULL*NSEC_PER_SEC/hz,&host.io.block_ticks);
            nanoseconds_to_absolutetime(20ULL*NSEC_PER_USEC,&host.io.poll_ticks);
            host.io.sleep=native_sleep;
        }
        printf("B2L SD: DMA reads %s\n",on?"sleep while the card sends":"poll all the time (b2l_sd_sleep=0)");
    }
    dma_setup();
    if(host.poisoned) { error=EIO;goto done; }
    {
        uint32_t clock=host.has_report?host.report.card_clock_hz:0;
        const char *mode=host.has_report?b2l_sd_mode_name(host.report.mode):"unreported";
        printf("B2L SD: inherited card blocks=%llu (%llu MiB) %u-bit %s %s card-clock=%u.%01u MHz FIFO-words=%u CDTHRCTL=0x%x; %s; writes restricted by the root adapter\n",
            host.geometry.block_count,host.geometry.block_count>>11,
            native_read(NULL,B2L_SD_CTYPE)&1?4:1,mode,host.io.uhs_reg&B2L_SD_UHS_1V8?"1.8V":"3.3V",
            clock/1000000,(clock/100000)%10,host.io.fifo_words,host.io.cdthrctl,
            host.io.dma?(host.dma.reads_only?"IDMAC DMA reads, PIO writes":"IDMAC DMA reads+writes"):"polled PIO");
        if(host.has_report && host.report.mode==B2L_SD_MODE_SDR104 && !(host.io.cdthrctl&B2L_SD_CDTHRCTL_READ))
            printf("B2L SD: SDR104 without the card read threshold; reads may see clock stops inside a block\n");
    }
done:
    host.error=error;
    if(!error)*out=host.geometry;
    lck_mtx_unlock(&b2l_sd_mutex);
    return error;
}
uint64_t b2l_sd_transport_waits(void)
{ return __atomic_load_n(&host.waits,__ATOMIC_RELAXED); }
int b2l_sd_transport_read(uint64_t lba,uint32_t blocks,void *out)
{
    int error;
    lck_mtx_lock(&b2l_sd_mutex);
    if(!host.initialized || host.error || host.poisoned)error=ENXIO;
    else if(bounds(lba,blocks,out))error=EINVAL;
    else error=blocks?transfer(0,lba,blocks,out):0;
    lck_mtx_unlock(&b2l_sd_mutex);return error;
}
/* The first DMA write is read back by programmed I/O and compared: missing
 * cache maintenance or a wrong address on the way out would otherwise be
 * written to the card with a correct CRC. On a difference the blocks are
 * written again by PIO, checked the same way, and DMA keeps to reads. */
static int verify_first_dma_write(uint64_t lba,uint32_t blocks,const void *in)
{
    int check=b2l_sd_pio_compare(&host.io,(uint32_t)lba,blocks,in);
    if(!check) {
        host.dma_write_verified=1;
        printf("B2L SD: first DMA write lba=%llu blocks=%u read back by PIO and verified\n",lba,blocks);
        return 0;
    }
    printf("B2L SD: first DMA write lba=%llu blocks=%u failed its PIO read-back error=%d; rewriting by PIO, DMA for reads only\n",
        lba,blocks,check);
    host.dma.reads_only=1;
    int error=transfer(1,lba,blocks,(void *)(uintptr_t)in);
    if(!error)error=b2l_sd_pio_compare(&host.io,(uint32_t)lba,blocks,in)?EIO:0;
    return error;
}
int b2l_sd_transport_write(uint64_t lba,uint32_t blocks,const void *in)
{
    int error;
    lck_mtx_lock(&b2l_sd_mutex);
    if(!host.initialized || host.error || host.poisoned)error=ENXIO;
    else if(bounds(lba,blocks,in))error=EINVAL;
    else {
        error=blocks?transfer(1,lba,blocks,(void *)(uintptr_t)in):0;
        /* Only a write that really went by DMA proves anything. */
        if(!error && blocks && host.last_by_dma && !host.dma_write_verified)
            error=verify_first_dma_write(lba,blocks,in);
    }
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
