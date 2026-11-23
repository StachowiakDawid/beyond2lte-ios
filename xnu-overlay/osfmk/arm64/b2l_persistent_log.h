/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef B2L_PERSISTENT_LOG_H
#define B2L_PERSISTENT_LOG_H
#include "b2l_log_core.h"
/* Append is safe before VM/scheduler initialization. It does not access disk. */
void b2l_log_append(char c);
void b2l_log_append_bytes(const void*,size_t);
/* Call once after native UFS is ready, outside its mutex. No formatting occurs. */
int b2l_log_start(const struct b2l_log_sink *sink);
/* The last `want` console bytes still in RAM, oldest first; bytes being written
 * concurrently or already overwritten are skipped. Returns the count copied. */
size_t b2l_log_tail(char *out, size_t cap, size_t want);
/* Bounded wait for the worker to persist what the ring holds; a no-op unless
 * the caller is preemptible with interrupts enabled. For the first panic. */
void b2l_log_panic_drain(void);
#endif
