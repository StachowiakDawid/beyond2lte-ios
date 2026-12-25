#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""The ADB command `surfaces`: b2l_surface_list of the driver, as it is, over a
made-up table: sums by maker, order, a short buffer, more makers than lines."""
from pathlib import Path
import subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
driver = (ROOT / 'xnu-overlay/iokit/Kernel/arm/B2LSurface.cpp').read_text()
part = driver[driver.index('/* By maker, the largest first'):driver.index('static uint32_t *\nb2l_surface_seed(')]
TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <string>
#define B2L_SURFACE_MAX_ID 4096
struct B2LSurface{int ownerPid;char ownerName[24];uint32_t allocSize;};
static B2LSurface *b2l_surface_table[B2L_SURFACE_MAX_ID];static uint64_t b2l_surface_wired;static int held;static void*b2l_surface_lock;
#define IOLockLock(l) ((void)l,assert(!held++))
#define IOLockUnlock(l) ((void)l,assert(!--held))
#define IOMallocData malloc
#define IOFreeData(p,n) ((void)(n),free(p))
static uint64_t b2l_surface_wired_max(){return 1738ull<<20;}
@LIST@
int main(){char o[4096];size_t n=b2l_surface_list(o,sizeof o);assert(n==strlen(o));assert(!strcmp(o,"0 surfaces, 0 MiB of buffers, limit 1738 MiB\n"));
static B2LSurface s[200];for(int i=0;i<200;i++){s[i].ownerPid=i%3;snprintf(s[i].ownerName,24,"%s",i%3?i%3==1?"Maps":"backboardd":"");s[i].allocSize=1024*(1+i%3);b2l_surface_table[1+7*i]=&s[i];}
b2l_surface_wired=5<<20;n=b2l_surface_list(o,sizeof o);assert(!strcmp(o,"200 surfaces, 5 MiB of buffers, limit 1738 MiB\nbackboardd[2]: 66, 198 KiB\nMaps[1]: 67, 134 KiB\n?[0]: 67, 67 KiB\n"));
for(size_t c=1;c<200;c++){char*q=(char*)malloc(c);size_t m=b2l_surface_list(q,c);assert(m<c&&m==strlen(q)&&(m==0||q[m-1]=='\n'));free(q);}assert(b2l_surface_list(o,0)==0);
for(int i=0;i<200;i++){s[i].ownerPid=1000+i;}n=b2l_surface_list(o,sizeof o);assert(strstr(o,"136 more\n"));assert(!held);puts("PASS");}
'''
with tempfile.TemporaryDirectory() as tmp:
    source, program = Path(tmp) / 'list.cpp', Path(tmp) / 'list'
    source.write_text(TEST.replace('@LIST@', part))
    subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Wno-format', '-fsanitize=address,undefined',
                    str(source), '-o', str(program)], check=True)
    print(subprocess.run([str(program)], check=True, capture_output=True, text=True).stdout.strip())
