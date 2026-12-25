/* SPDX-License-Identifier: BSD-2-Clause
 * What a failed job chain looked like, for the log: which job of the chain
 * faulted, its descriptor, and the first instructions of the shaders it names,
 * as they are in memory. Status 0x51 (invalid instruction encoding) says a
 * core fetched something that is no Bifrost code; comparing the words here
 * with the compiler's tells a wrong pointer from code that had not reached
 * memory. Free of kernel types: tests/test_mali_fault.py runs it on the host.
 *
 * Job header, Bifrost (Mesa's genxml, "Job Header"): exception status, first
 * incomplete task, fault pointer (64 bits), type and index, dependencies,
 * next job (64 bits); the payload follows at 0x20.
 */
#ifndef _B2L_MALI_FAULT_H
#define _B2L_MALI_FAULT_H

#include <stdint.h>
#include <stddef.h>

#define B2L_MALI_FAULT_JOBS     64u     /* followed in one chain */
#define B2L_MALI_FAULT_WORDS    96u     /* of the failing job: header and payload */
#define B2L_MALI_FAULT_SHADERS  4u      /* pieces of code shown */
#define B2L_MALI_FAULT_DATA     32u     /* words around the fault pointer, when it is no code */

#define B2L_MALI_FAULT_MAPPED   1
#define B2L_MALI_FAULT_CODE     2       /* the GPU may execute there */

struct b2l_mali_fault_ops {
	void *ctx;
	/* Copy `bytes` from a GPU address. 0 when any of it is not the client's
	 * own memory; otherwise B2L_MALI_FAULT_MAPPED, with _CODE for shaders. */
	int (*read)(void *ctx, uint64_t va, void *out, uint32_t bytes);
	/* One line: a label, an address, and up to eight words. */
	void (*line)(void *ctx, const char *label, uint64_t va, const uint32_t *words, unsigned count);
};

static inline void
b2l_mali_fault_words(const struct b2l_mali_fault_ops *ops, const char *label, uint64_t va,
    const uint32_t *words, unsigned count)
{
	unsigned i;

	for (i = 0; i < count; i += 8) {
		ops->line(ops->ctx, label, va + 4ull * i, words + i, count - i < 8 ? count - i : 8);
	}
}

/* Show the code at `pointer` unless it is no shader or was shown already. */
static inline void
b2l_mali_fault_shader(const struct b2l_mali_fault_ops *ops, uint64_t pointer, uint64_t *seen, unsigned *shown)
{
	uint32_t code[16];
	uint64_t va = pointer & ~63ull;
	unsigned i;

	if (!va || *shown == B2L_MALI_FAULT_SHADERS) {
		return;
	}
	for (i = 0; i < *shown; i++) {
		if (seen[i] == va) {
			return;
		}
	}
	if (ops->read(ops->ctx, va, code, sizeof(code)) & B2L_MALI_FAULT_CODE) {
		seen[(*shown)++] = va;
		b2l_mali_fault_words(ops, "code", va, code, 16);
	}
}

/* Report the first job of the chain that ended badly. Returns the number of
 * jobs looked at; the chain is the client's memory, so nothing in it is
 * trusted: the walk is bounded and every address goes through ops->read. */
static inline unsigned
b2l_mali_fault_report(const struct b2l_mali_fault_ops *ops, uint64_t job)
{
	uint32_t words[B2L_MALI_FAULT_WORDS], header[8], state[16];
	uint64_t seen[B2L_MALI_FAULT_SHADERS];
	unsigned jobs = 0, shown = 0, count, i, k;

	while (job != 0 && !(job & 63) && jobs < B2L_MALI_FAULT_JOBS) {
		if (!ops->read(ops->ctx, job, header, sizeof(header))) {
			ops->line(ops->ctx, "job not mapped", job, NULL, 0);
			return jobs;
		}
		jobs++;
		if ((header[0] & 0xff) > 1) {
			break;          /* 0: not started; 1: done */
		}
		job = header[6] | ((uint64_t)header[7] << 32);
	}
	if (job == 0 || (job & 63) || (header[0] & 0xff) <= 1) {
		ops->line(ops->ctx, "no job in the chain carries a fault", job, NULL, 0);
		return jobs;
	}
	/* A payload that ends with its buffer is read as far as it goes. */
	for (count = B2L_MALI_FAULT_WORDS; count > 8 && !ops->read(ops->ctx, job, words, count * 4); count -= 8) {
	}
	if (count <= 8) {
		for (count = 0; count < 8; count++) {
			words[count] = header[count];
		}
	}
	b2l_mali_fault_words(ops, "job", job, words, count);
	/* 0x58, invalid data: the pointer names the descriptor the GPU could not read. */
	uint64_t fault = words[2] | ((uint64_t)words[3] << 32);
	uint32_t data[B2L_MALI_FAULT_DATA];
	for (i = B2L_MALI_FAULT_DATA; fault != 0 && i >= 16; i /= 2) {
		int kind = ops->read(ops->ctx, fault & ~63ull, data, i * 4);
		if (kind == B2L_MALI_FAULT_MAPPED) {
			b2l_mali_fault_words(ops, "data", fault & ~63ull, data, i);
		}
		if (kind) {
			break;
		}
	}
	b2l_mali_fault_shader(ops, fault, seen, &shown);
	/* The payload points at renderer state, and that at the shader. */
	for (i = 8; i + 1 < count; i += 2) {
		uint64_t pointer = words[i] | ((uint64_t)words[i + 1] << 32);

		b2l_mali_fault_shader(ops, pointer, seen, &shown);
		if ((pointer & ~63ull) == 0 || pointer >> 48 ||
		    ops->read(ops->ctx, pointer & ~63ull, state, sizeof(state)) != B2L_MALI_FAULT_MAPPED) {
			continue;
		}
		for (k = 0; k < 16; k += 2) {
			unsigned before = shown;

			b2l_mali_fault_shader(ops, state[k] | ((uint64_t)state[k + 1] << 32), seen, &shown);
			if (shown != before) {
				b2l_mali_fault_words(ops, "state", pointer & ~63ull, state, 16);
			}
		}
	}
	return jobs;
}

#endif /* _B2L_MALI_FAULT_H */
