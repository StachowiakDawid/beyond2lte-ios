/* SPDX-License-Identifier: BSD-2-Clause */
#include "b2l_persistent_log.h"
#include <arm64/b2l_arm64e_compat.h>
#include <arm64/b2l_early.h>
#include <arm64/b2l_diag.h>
#include <arm64/b2l_retained.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <machine/machine_routines.h>
#include <mach/mach_time.h>
#include "b2l_cpu_clock.h"
#include "b2l_task_dump.h"
void b2l_cpu_clock_measure(void){b2l_cpu_clock_report();}
/* Scheduler ticks of all CPUs so far, for a load figure over an interval. */
void b2l_cpu_load_sample(uint64_t*busy,uint64_t*idle)
{
    *busy=*idle=0;
    for(unsigned cpu=0;cpu<real_ncpus&&cpu<16;cpu++){
        processor_t processor=cpu_to_processor((int)cpu);
        natural_t ticks[CPU_STATE_MAX]={0};
        if(processor==PROCESSOR_NULL)continue;
        processor_cpu_load_info(processor,ticks);
        *busy+=(uint64_t)ticks[CPU_STATE_USER]+ticks[CPU_STATE_SYSTEM];
        *idle+=ticks[CPU_STATE_IDLE];
    }
}
static struct b2l_log_ring console_ring;
static struct b2l_log_writer disk_writer;
static uint32_t start_state;
static uint64_t flush_failures;
static int last_error;
/* Console bytes known to be on the medium (the writer's cursor, republished
 * for readers on other CPUs). */
static uint64_t persisted;
#define B2L_LOG_CATCH_UP_BATCHES 16u
#define B2L_LOG_PANIC_WAIT_MS 2000u
void b2l_log_append(char c){b2l_log_ring_append(&console_ring,(uint8_t)c);b2l_retained_char((uint8_t)c);}
void b2l_log_append_bytes(const void*p,size_t n){b2l_log_ring_append_bytes(&console_ring,p,n);for(size_t i=0;i<n;i++)b2l_retained_char(((const uint8_t*)p)[i]);}
size_t b2l_log_tail(char*out,size_t cap,size_t want)
{
    uint64_t next=__atomic_load_n(&console_ring.next,__ATOMIC_ACQUIRE);
    if(want>cap)want=cap;
    if(want>B2L_LOG_TEXT_CAPACITY)want=B2L_LOG_TEXT_CAPACITY;
    uint64_t pos=next>want?next-want:0;size_t n=0;
    for(;pos<next&&n<cap;pos++){
        uint64_t slot=__atomic_load_n(&console_ring.slots[pos%B2L_LOG_TEXT_CAPACITY],__ATOMIC_ACQUIRE);
        if((slot>>8)==pos+1)out[n++]=(char)(slot&255);
    }
    return n;
}
static void b2l_log_worker(void*argument __unused,wait_result_t result __unused)
{
    unsigned reports=0,ticks=0;
    bool clocks_reported=false;
    for(;;){
        /* For the first 300 s, drain every second and leave a TICK line, so
         * the last line on disk dates a stall to within about one second. */
        uint64_t up=0;absolutetime_to_nanoseconds(mach_absolute_time(),&up);up/=NSEC_PER_SEC;
        bool early=up<300;
        if(early)b2l_early_trace("B2L TICK sec=%llu\n",up);
        /* Once, after SMP bring-up and before the UI loads the CPUs. */
        if(!clocks_reported&&up>=20){clocks_reported=true;b2l_cpu_clock_report();}
        /* A backlog (everything printed before the disk was up, or a burst)
         * is written out at once, in a bounded number of batches, instead of
         * one batch per wait: a boot that dies right after storage starts
         * still leaves its lines. */
        for(unsigned batch=0;batch<B2L_LOG_CATCH_UP_BATCHES;batch++){
            int err=b2l_log_writer_drain(&disk_writer,&console_ring,128);
            __atomic_store_n(&persisted,disk_writer.cursor,__ATOMIC_RELEASE);
            if(err){__atomic_fetch_add(&flush_failures,1,__ATOMIC_RELAXED);__atomic_store_n(&last_error,err,__ATOMIC_RELAXED);break;}
            if(b2l_log_ring_end(&console_ring)-disk_writer.cursor<B2L_LOG_RECORD_SPAN)break;
        }
        /* Outside every storage lock/callback. One bounded progress line per
         * ~30s distinguishes an awake scheduler from silent EL0 execution. */
        if(early){if(++ticks<5)goto sleep;ticks=0;}
        if(++reports==6){
            uint64_t v[4];b2l_arm64e_compat_snapshot(v);reports=0;
            uint64_t perf[6];b2l_arm64e_perf_snapshot(perf);
            uint64_t elided[2];b2l_arm64e_precompiled_snapshot(elided);
            b2l_early_trace("B2L EMU PERF: samples=%llu wrapper_ns=%llu vm_ns=%llu hash_ns=%llu paired=%llu pair_fallback=%llu elided=%llu lookups=%llu\n",
                perf[0],perf[1],perf[2],perf[3],perf[4],perf[5],elided[0],elided[1]);
            b2l_diag_progress();
            uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
            b2l_early_trace("B2L LIVE: traps=%llu done=%llu pid=%llu pc=0x%llx flush_errors=%llu last_error=%d sec=%llu pacga=%s\n",
                v[0],v[1],v[2],v[3],__atomic_load_n(&flush_failures,__ATOMIC_RELAXED),__atomic_load_n(&last_error,__ATOMIC_RELAXED),ns/1000000000,b2l_arm64e_pacga_name());
        }
sleep:
        assert_wait_timeout((event_t)&disk_writer,THREAD_UNINT,early?1:5,NSEC_PER_SEC);
        thread_block(THREAD_CONTINUE_NULL);
    }
}
int b2l_log_start(const struct b2l_log_sink*sink)
{
    uint32_t expected=0;
    if(!__atomic_compare_exchange_n(&start_state,&expected,1,0,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return B2L_LOG_BAD_ARGUMENT;
    int err=b2l_log_writer_open(&disk_writer,sink);
    if(err){__atomic_store_n(&start_state,0,__ATOMIC_RELEASE);return err;}
    thread_t worker; kern_return_t kr=kernel_thread_start(b2l_log_worker,0,&worker);
    if(kr!=KERN_SUCCESS){disk_writer.active=0;__atomic_store_n(&start_state,0,__ATOMIC_RELEASE);return (int)kr;}
    thread_deallocate(worker);__atomic_store_n(&start_state,2,__ATOMIC_RELEASE);return 0;
}
/* First panic, before the debugger stops the other CPUs: give the worker a
 * bounded moment to put what is already in the ring (including the first
 * panic lines) on the medium. Only from a context that could be preempted
 * anyway; the caller never takes a storage lock, so a panic inside the
 * storage path merely times out. The native panic text printed after this
 * returns is not persisted. */
void b2l_log_panic_drain(void)
{
    if(__atomic_load_n(&start_state,__ATOMIC_ACQUIRE)!=2)return;
    if(!ml_get_interrupts_enabled()||get_preemption_level()!=0||ml_at_interrupt_context())return;
    uint64_t target=b2l_log_ring_end(&console_ring);
    thread_wakeup((event_t)&disk_writer);
    for(unsigned ms=0;ms<B2L_LOG_PANIC_WAIT_MS;ms++){
        if(__atomic_load_n(&persisted,__ATOMIC_ACQUIRE)>=target)return;
        delay(1000);
    }
}
