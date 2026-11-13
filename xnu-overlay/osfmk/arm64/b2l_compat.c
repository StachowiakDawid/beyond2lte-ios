/* Independently implemented decoder for a deliberately stripped-pointer ABI.
 * Architectural encodings verified against LLVM assembly and public ISA
 * descriptions. No third-party emulator implementation is incorporated. */
#include "b2l_compat.h"
#include <stddef.h>

static uint64_t
reg_zr(const struct b2l_compat_ctx *c, unsigned r)
{
    return r == 31 ? UINT64_C(0) : c->x[r];
}

static uint64_t
reg_sp(const struct b2l_compat_ctx *c, unsigned r)
{
    return r == 31 ? c->sp : c->x[r];
}

static void
write_zr(struct b2l_compat_ctx *c, unsigned r, uint64_t value)
{
    if (r != 31) c->x[r] = value;
}

static int
is_identity_pauth(uint32_t i)
{
    /* PACIA/B/DA/DB and AUTIA/B/DA/DB, with register/SP modifier. */
    if ((i & UINT32_C(0xffffe000)) == UINT32_C(0xdac10000)) return 1;
    /* Zero-modifier variants require the reserved Rn field to be31. */
    if ((i & UINT32_C(0xffffe3e0)) == UINT32_C(0xdac123e0)) return 1;
    if ((i & UINT32_C(0xffffffe0)) == UINT32_C(0xdac143e0) ||
        (i & UINT32_C(0xffffffe0)) == UINT32_C(0xdac147e0)) return 1;
    /* PAC/AUT hint aliases, including XPACLRI. */
    switch (i) {
    case UINT32_C(0xd50320ff):
    case UINT32_C(0xd503211f): case UINT32_C(0xd503215f):
    case UINT32_C(0xd503219f): case UINT32_C(0xd50321df):
    case UINT32_C(0xd503231f): case UINT32_C(0xd503233f):
    case UINT32_C(0xd503235f): case UINT32_C(0xd503237f):
    case UINT32_C(0xd503239f): case UINT32_C(0xd50323bf):
    case UINT32_C(0xd50323df): case UINT32_C(0xd50323ff):
        return 1;
    default: return 0;
    }
}

enum b2l_compat_result
b2l_compat_emulate_reference(uint32_t i, struct b2l_compat_ctx *c,
                   const struct b2l_compat_ops *o)
{
    enum { IDENTITY, BRANCH, GENERIC, LOAD_AUTH, LOAD_ACQUIRE } kind;
    unsigned rn = (i >> 5) & 31u, rd = i & 31u;
    unsigned rm = (i >> 16) & 31u, width = 8;
    int link = 0, wb = 0;
    uint64_t next, value = 0, address = 0, a = 0, b = 0;
    struct b2l_compat_ctx candidate;

    if (c == NULL) return B2L_COMPAT_FAULT;
    if (is_identity_pauth(i)) {
        kind = IDENTITY;
    } else if ((i & UINT32_C(0xffe0fc00)) == UINT32_C(0x9ac03000)) {
        kind = GENERIC;
    } else if ((i & UINT32_C(0xfffff800)) == UINT32_C(0xd71f0800) ||
               (i & UINT32_C(0xfffff800)) == UINT32_C(0xd73f0800)) {
        kind = BRANCH;
        link = (i & UINT32_C(0x00200000)) != 0;
    } else if ((i & UINT32_C(0xfffff81f)) == UINT32_C(0xd61f081f) ||
               (i & UINT32_C(0xfffff81f)) == UINT32_C(0xd63f081f)) {
        kind = BRANCH;
        link = (i & UINT32_C(0x00200000)) != 0;
    } else if (i == UINT32_C(0xd65f0bff) || i == UINT32_C(0xd65f0fff)) {
        kind = BRANCH;
        rn = 30;
    } else if ((i & UINT32_C(0xff200400)) == UINT32_C(0xf8200400)) {
        kind = LOAD_AUTH;
        wb = (i & UINT32_C(0x800)) != 0;
        /* Architecture permits constrained-unpredictable behavior here.
         * Never choose an outcome that silently destroys the base. */
        if (wb && rn == rd && rn != 31) return B2L_COMPAT_FAULT;
    } else if ((i & UINT32_C(0x3ffffc00)) == UINT32_C(0x38bfc000)) {
        kind = LOAD_ACQUIRE;
        width = 1u << (i >> 30);
    } else {
        return B2L_COMPAT_UNHANDLED;
    }

    if (o == NULL || o->mode != B2L_COMPAT_MODE_STRIPPED ||
        o->validate_pc == NULL || (c->pc & 3u) != 0 ||
        c->pc > UINT64_MAX - 4u) return B2L_COMPAT_FAULT;
    next = c->pc + 4u;
    if (kind == BRANCH) next = reg_zr(c, rn);
    if ((next & 3u) != 0 || o->validate_pc(next, o->opaque) != 0)
        return B2L_COMPAT_FAULT;

    /* Snapshot operands before any destination register changes. */
    if (kind == GENERIC) {
        a = reg_zr(c, rn);           /* Rn31 is XZR, unlike Rm31. */
        b = reg_sp(c, rm);
        if (o->pacga == NULL || o->pacga(a, b, &value, o->opaque) != 0)
            return B2L_COMPAT_FAULT;
        value &= UINT64_C(0xffffffff00000000);
    } else if (kind == LOAD_AUTH || kind == LOAD_ACQUIRE) {
        address = reg_sp(c, rn);
        if (rn == 31 && (address & 15u) != 0) return B2L_COMPAT_FAULT;
        if (kind == LOAD_AUTH) {
            /* LDRA authenticates BASE, then adds signed scaled10-bit offset.
             * Identity authentication leaves that base untouched here. */
            unsigned imm10 = ((i >> 12) & 511u) | ((i >> 13) & 512u);
            int offset = (imm10 >= 512u ? (int)imm10 - 1024 : (int)imm10) * 8;
            address += (uint64_t)(int64_t)offset;
            if (address > UINT64_MAX - 7u || o->read == NULL ||
                o->read(address, 8, &value, o->opaque) != 0)
                return B2L_COMPAT_FAULT;
        } else {
            if ((address & (width - 1u)) != 0 ||
                address > UINT64_MAX - (width - 1u) ||
                o->read_acquire == NULL ||
                o->read_acquire(address, width, &value, o->opaque) != 0)
                return B2L_COMPAT_FAULT;
            if (width != 8) value &= (UINT64_C(1) << (width * 8u)) - 1u;
        }
    }
    candidate = *c;
    candidate.pc = next;
    if (kind == BRANCH && link) candidate.x[30] = c->pc + 4u;
    if (kind == GENERIC || kind == LOAD_AUTH || kind == LOAD_ACQUIRE)
        write_zr(&candidate, rd, value);
    if (kind == LOAD_AUTH && wb) {
        if (rn == 31) candidate.sp = address;
        else candidate.x[rn] = address;
    }
    *c = candidate;
    return B2L_COMPAT_OK;
}

#ifdef B2L_COMPAT_USE_ASM
_Static_assert(offsetof(struct b2l_compat_ctx, sp) == 248, "asm sp layout");
_Static_assert(offsetof(struct b2l_compat_ctx, pc) == 256, "asm pc layout");
_Static_assert(offsetof(struct b2l_compat_ctx, cpsr) == 264, "asm cpsr layout");
_Static_assert(sizeof(struct b2l_compat_ctx) == 272, "asm context size");
extern int b2l_compat_fast_candidate(uint32_t,
    const struct b2l_compat_ctx *, struct b2l_compat_ctx *);
#endif

enum b2l_compat_result
b2l_compat_emulate(uint32_t i, struct b2l_compat_ctx *c,
                   const struct b2l_compat_ops *o)
{
#ifdef B2L_COMPAT_USE_ASM
    struct b2l_compat_ctx candidate;
    if (c == NULL) return B2L_COMPAT_FAULT;
    if (b2l_compat_fast_candidate(i, c, &candidate)) {
        if (o == NULL || o->mode != B2L_COMPAT_MODE_STRIPPED ||
            o->validate_pc == NULL || (c->pc & 3u) != 0 ||
            c->pc > UINT64_MAX - 4u || (candidate.pc & 3u) != 0 ||
            o->validate_pc(candidate.pc, o->opaque) != 0)
            return B2L_COMPAT_FAULT;
        *c = candidate;
        return B2L_COMPAT_OK;
    }
#endif
    return b2l_compat_emulate_reference(i, c, o);
}

/* Test plans (b2l_slow): which process receives a send right of the current
 * task. -1 if the name is not a send right or nobody holds the receive right. */
#include <ipc/ipc_port.h>
#include <ipc/ipc_space.h>
#include <kern/task.h>
int b2l_port_receiver_pid(mach_port_name_t name);
int
b2l_port_receiver_pid(mach_port_name_t name)
{
	ipc_port_t port = IP_NULL;
	int pid = -1;

	if (!MACH_PORT_VALID(name)) {
		return -1;
	}
	if (ipc_port_translate_send(current_space(), name, &port) == KERN_SUCCESS && port != IP_NULL) {
		pid = ipc_port_get_receiver_task_locked(port, NULL);
		ip_mq_unlock(port);
	}
	return pid;
}

/*
 * Boot-latency sampler: the user stack of a task's first (main) thread, read
 * from its saved registers and frame-pointer chain through the task's map.
 * The thread is not stopped; a frame that changes underneath only ends the
 * walk early. Pointer authentication bits are stripped.
 */
#include <vm/vm_map_xnu.h>
int b2l_task_main_stack(task_t task, uint64_t *pcs, int max);
int
b2l_task_main_stack(task_t task, uint64_t *pcs, int max)
{
	thread_t th = THREAD_NULL;
	int n = 0;

	if (task == TASK_NULL || max < 2) {
		return 0;
	}
	task_lock(task);
	if (!queue_empty(&task->threads)) {
		th = (thread_t)queue_first(&task->threads);
		thread_reference(th);
	}
	task_unlock(task);
	if (th == THREAD_NULL) {
		return 0;
	}
	arm_saved_state_t *st = get_user_regs(th);
	if (st != NULL) {
		const uint64_t mask = 0x0000007fffffffffULL;
		pcs[n++] = get_saved_state_pc(st) & mask;
		pcs[n++] = get_saved_state_lr(st) & mask;
		uint64_t fp = get_saved_state_fp(st);
		vm_map_t map = get_task_map_reference(task);
		while (map != VM_MAP_NULL && n < max && fp != 0 && (fp & 7) == 0) {
			uint64_t frame[2];
			if (vm_map_read_user(map, (vm_map_address_t)fp, frame, sizeof(frame)) != KERN_SUCCESS) {
				break;
			}
			pcs[n++] = frame[1] & mask;
			if (frame[0] <= fp) {
				break;
			}
			fp = frame[0];
		}
		if (map != VM_MAP_NULL) {
			vm_map_deallocate(map);
		}
	}
	thread_deallocate(th);
	return n;
}

/* Each thread's saved user PC and LR (pairs), for profiling a busy process. */
int b2l_task_thread_pcs(task_t task, uint64_t *out, int max_threads);
int
b2l_task_thread_pcs(task_t task, uint64_t *out, int max_threads)
{
	thread_t th;
	int n = 0;
	const uint64_t mask = 0x0000007fffffffffULL;

	if (task == TASK_NULL) {
		return 0;
	}
	task_lock(task);
	queue_iterate(&task->threads, th, thread_t, task_threads) {
		if (n >= max_threads) {
			break;
		}
		arm_saved_state_t *st = get_user_regs(th);
		out[2 * n] = st ? (get_saved_state_pc(st) & mask) : 0;
		out[2 * n + 1] = st ? (get_saved_state_lr(st) & mask) : 0;
		n++;
	}
	task_unlock(task);
	return n;
}
