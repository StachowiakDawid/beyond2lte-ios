/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef B2L_DIAG_H
#define B2L_DIAG_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Keys below are already obfuscated scalar snapshots, never label pointers. */
void b2l_diag_mach_construct(uint32_t,uint32_t,uint32_t,uint32_t,uint64_t,uint64_t,int);
void b2l_diag_mach_validate(uint32_t,uint32_t,uint32_t,uint64_t,uint64_t,uint32_t,uint64_t,uint64_t,int,unsigned);
void b2l_diag_progress(void);
void b2l_diag_record(const char*,...) __attribute__((format(printf,1,2)));
/* b2l_diag=1 and not b2l_diag_off=1; cached, re-read when a test plan changes the boot arguments. */
int b2l_diag_enabled(void);
void b2l_diag_wait(const char*,uint64_t,uint64_t,uint64_t);
void b2l_diag_ipc(int,uint64_t,uint32_t,uint32_t,int32_t,uint32_t,uint32_t,uint32_t);
void b2l_diag_send_done(uint64_t start,int32_t id,uint32_t mr);
void b2l_diag_trap_done(int trap,uint64_t start,int result);
void b2l_diag_receive(uint64_t,uint32_t,uint32_t,uint64_t,uint32_t,uint64_t);
void b2l_diag_ports(int,int32_t,uint32_t,uint64_t,uint64_t,uint32_t,uint32_t);
void b2l_diag_sonce(uint64_t,uint32_t,uint64_t);
void b2l_diag_checkpoint(void);
void b2l_diag_syscall(unsigned,int,const uint64_t*);
void b2l_diag_service(const char*,const char*,uint64_t);
/* Test plans: log every failing syscall of processes named like this (p_comm). */
void b2l_trace_set(unsigned index,const char *name);
#ifdef __cplusplus
}
#endif
#endif
