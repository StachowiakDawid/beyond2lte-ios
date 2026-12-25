/* SPDX-License-Identifier: BSD-2-Clause
 * Where a stuck process is: `stacks NAME` over ADB, or b2l_task_dump. User
 * addresses are as they are, after the boot's shared cache address; x16 names
 * the trap. Stacks are copied after the task lock is dropped, because
 * copyinmap can fault; nothing is suspended, so only a thread that waits (state
 * bit 0) has a stack to rely on. Kernel frames ("K") are without the slide.
 */
#ifndef B2L_TASK_DUMP_H
#define B2L_TASK_DUMP_H
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/locks.h>
#include <vm/vm_map.h>
#include <vm/vm_shared_region_xnu.h>
#include <kern/kalloc.h>
#include <mach/vm_param.h>
#include <arm/thread.h>

#define B2L_DUMP_THREADS 48
#define B2L_DUMP_FRAMES  40
#define B2L_DUMP_KFRAMES 12
#define B2L_DUMP_USER_VA 0x0000007fffffffffull

extern queue_head_t tasks;
extern kern_return_t vm_shared_region_start_address(struct vm_shared_region *region, mach_vm_offset_t *start);
extern lck_mtx_t tasks_threads_lock;
extern kern_return_t copyinmap(vm_map_t map, vm_map_offset_t from, void *to, vm_size_t length);

struct b2l_dump_thread {
    uint64_t id, pc, lr, fp, x16, wait;
    uint64_t kernel[B2L_DUMP_KFRAMES];
    int state;
};

/* The kernel frames of a thread that waits. Its stack may go at any moment. */
static void
b2l_dump_kernel(thread_t thread, uint64_t *frames)
{
    uint64_t low = thread->kernel_stack, fp;
    struct arm_kernel_saved_state saved;
    if (!(thread->state & TH_WAIT) || low == 0 || thread->machine.kstackptr == NULL ||
        ml_nofault_copy((vm_offset_t)thread->machine.kstackptr, (vm_offset_t)&saved, sizeof(saved)) != sizeof(saved)) {
        return;
    }
    frames[0] = VM_KERNEL_UNSLIDE(saved.lr);
    fp = saved.fp;
    for (unsigned i = 1; i < B2L_DUMP_KFRAMES; i++) {
        uint64_t pair[2];
        if ((fp & 7) || fp < low || fp + sizeof(pair) > low + kernel_stack_size ||
            ml_nofault_copy((vm_offset_t)fp, (vm_offset_t)pair, sizeof(pair)) != sizeof(pair) || pair[0] <= fp) {
            return;
        }
        frames[i] = VM_KERNEL_UNSLIDE(pair[1]);
        fp = pair[0];
    }
}

/* How many threads were written to the log; -1: no such process. */
int
b2l_task_dump(const char *name)
{
    struct b2l_dump_thread *found;
    unsigned count = 0;
    task_t target = TASK_NULL, task;

    lck_mtx_lock(&tasks_threads_lock);
    queue_iterate(&tasks, task, task_t, tasks) {
        void *proc = get_bsdtask_info(task);
        if (proc != NULL && strcmp(proc_best_name(proc), name) == 0) {
            target = task;
            task_reference(target);
            break;
        }
    }
    lck_mtx_unlock(&tasks_threads_lock);
    if (target == TASK_NULL) {
        b2l_early_trace("B2L TASK %s: not running\n", name);
        return -1;
    }
    found = kalloc_data(B2L_DUMP_THREADS * sizeof(*found), Z_WAITOK | Z_ZERO);
    if (found == NULL) {
        task_deallocate(target);
        return 0;
    }
    mach_vm_offset_t cache = 0;
    vm_shared_region_t region = vm_shared_region_get(target);
    if (region != NULL) {
        if (vm_shared_region_start_address(region, &cache) != KERN_SUCCESS) {
            cache = 0;
        }
        vm_shared_region_deallocate(region);
    }

    thread_t thread;
    task_lock(target);
    queue_iterate(&target->threads, thread, thread_t, task_threads) {
        if (count == B2L_DUMP_THREADS) {
            break;
        }
        const arm_saved_state_t *state = thread->machine.upcb;
        found[count] = (struct b2l_dump_thread){
            .id = thread->thread_id, .state = thread->state,
            .wait = VM_KERNEL_ADDRHIDE(thread->wait_event),
            .pc = state ? get_saved_state_pc(state) & B2L_DUMP_USER_VA : 0,
            .lr = state ? get_saved_state_lr(state) & B2L_DUMP_USER_VA : 0,
            .fp = state ? get_saved_state_fp(state) : 0,
            .x16 = state ? get_saved_state_reg(state, 16) : 0,
        };
        b2l_dump_kernel(thread, found[count].kernel);
        count++;
    }
    task_unlock(target);
    b2l_early_trace("B2L TASK %s: %u threads, shared cache at 0x%llx\n", name, count, (uint64_t)cache);

    for (unsigned i = 0; i < count; i++) {
        uint64_t fp = found[i].fp, frames[B2L_DUMP_FRAMES];
        unsigned depth = 0;
        while (depth < B2L_DUMP_FRAMES && fp != 0 && !(fp & 7) && fp < B2L_DUMP_USER_VA) {
            uint64_t pair[2];
            if (copyinmap(target->map, fp, pair, sizeof(pair)) != KERN_SUCCESS) {
                break;
            }
            frames[depth++] = pair[1] & B2L_DUMP_USER_VA;
            fp = pair[0];
        }
        b2l_early_trace("B2L TASK %s: tid=%llu state=0x%x wait=0x%llx x16=%lld pc=0x%llx lr=0x%llx\n", name, found[i].id,
            found[i].state, found[i].wait, (long long)found[i].x16, found[i].pc, found[i].lr);
        for (unsigned f = 0; f < B2L_DUMP_KFRAMES && found[i].kernel[f] != 0; f += 4) {
            b2l_early_trace("B2L TASK %s:  K%u 0x%llx 0x%llx 0x%llx 0x%llx\n", name, f, found[i].kernel[f],
                found[i].kernel[f + 1], found[i].kernel[f + 2], found[i].kernel[f + 3]);
        }
        for (unsigned f = 0; f < depth; f += 4) {
            b2l_early_trace("B2L TASK %s:  #%u 0x%llx 0x%llx 0x%llx 0x%llx\n", name, f, frames[f],
                f + 1 < depth ? frames[f + 1] : 0, f + 2 < depth ? frames[f + 2] : 0, f + 3 < depth ? frames[f + 3] : 0);
        }
    }
    kfree_data(found, B2L_DUMP_THREADS * sizeof(*found));
    task_deallocate(target);
    return (int)count;
}
#endif
