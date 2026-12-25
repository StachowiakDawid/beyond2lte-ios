#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Actual bounded byte/GPT code plus BSD strategy/ioctl bodies, ASan/UBSan.

All disk fixtures are synthetic and generated in the test. No device sectors,
GUIDs, serials or private headers are included.
"""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


def function(text, name):
    start = text.index("\n" + name + "(") + 1
    # Include the immediately preceding return type, e.g. static int.
    start = text.rfind("\n", 0, start - 1) + 1
    if text[start:].startswith("b2l_"):
        raise AssertionError(name)
    opening = text.index("{", start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end] + "\n"


def main():
    xnu = Path(sys.argv[1]).resolve()
    dev_root = (Path(__file__).resolve().parent.parent / "xnu-overlay/bsd/dev"
                if "--overlay" in sys.argv[2:] else xnu / "bsd/dev")
    source = (dev_root / "b2l_ufs_disk.c").read_text()
    # The per-disk state is taken from the driver itself, not restated here.
    begin = source.index("#define B2L_DISK_UFS 0U")
    disk_types = source[begin:source.index("static LCK_GRP_DECLARE", begin)]
    begin = source.index("static struct b2l_disk b2l_disks[B2L_DISK_UNITS] = {")
    disk_table = source[begin:source.index("};", begin) + 3]
    pre = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/fcntl.h>
#include <time.h>
#include "b2l_ufs_core.h"
#include "b2l_ufs_transport.h"
#include "b2l_sd_transport.h"
#ifndef FWRITE
#define FWRITE 2
#endif
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#undef minor
#undef makedev
#define minor(x) ((unsigned)(x) & 0xffffU)
#define makedev(m,n) ((dev_t)(((unsigned)(m)<<16)|(n)))
#define B_READ 1
#define B_ASYNC 2
#define B_CLUSTER 0x40
#define B_PAGEIO 0x80
#define DKIOCGETBLOCKSIZE 1
#define DKIOCGETPHYSICALBLOCKSIZE 2
#define DKIOCGETBLOCKCOUNT 3
#define DKIOCSETBLOCKSIZE 4
#define DKIOCISWRITABLE 5
#define DKIOCISSOLIDSTATE 6
#define DKIOCGETBASE 7
#define DKIOCGETFEATURES 8
#define DKIOCGETMAXBLOCKCOUNTREAD 9
#define DKIOCGETMAXBYTECOUNTREAD 10
#define DKIOCGETMAXSEGMENTCOUNTREAD 11
#define DKIOCGETMAXBLOCKCOUNTWRITE 12
#define DKIOCGETMAXBYTECOUNTWRITE 13
#define DKIOCGETMAXSEGMENTCOUNTWRITE 14
#define DKIOCSYNCHRONIZE 15
#define DKIOCSYNCHRONIZECACHE 16
#define UIO_READ 0
#define UIO_WRITE 1
struct proc;
struct uio { int64_t offset, resid; int rw; unsigned char *data; size_t cursor; size_t iov_len[8]; unsigned iov_index,iov_count; };
struct buf { dev_t dev; uint32_t count,resid; int flags,error,completed,mapped; int64_t blkno; unsigned char *data; void *drv; };
static unsigned held, read_calls, write_calls, sync_calls, map_calls, fault_call, fault_write_call;
static int map_error, sync_error, move_error, move_calls, fault_move_call, b2l_ufs_disk_lock;
static unsigned char image[256*4096], scratch[4096], sd_scratch[4096];
static uint32_t bs=4096;
struct b2l_ufs_view { uint64_t base,size; uint32_t sector_size; int ready,writable; void *block_node,*char_node; };
DISK_TYPES
DISK_TABLE
/* Every existing assertion below addresses the UFS disk, unit 0. */
#define b2l_reader b2l_disks[B2L_DISK_UFS].reader
#define b2l_partitions b2l_disks[B2L_DISK_UFS].partitions
#define b2l_views b2l_disks[B2L_DISK_UFS].views
#define b2l_root_index b2l_disks[B2L_DISK_UFS].root_index
#define b2l_aux_cache_index b2l_disks[B2L_DISK_UFS].aux_cache_index
#define b2l_aux_cache_size b2l_disks[B2L_DISK_UFS].aux_cache_size
#define UFS (&b2l_disks[B2L_DISK_UFS])
#define SD (&b2l_disks[B2L_DISK_SD])
static int b2l_block_major = 42, b2l_char_major = 43;
static const char *boot_rd;
static int PE_parse_boot_argn(const char*name,void*out,size_t n){assert(!strcmp(name,"rd"));if(!boot_rd)return 0;assert(n);size_t len=strlen(boot_rd);if(len>=n)len=n-1;memcpy(out,boot_rd,len);((char*)out)[len]=0;return 1;}
#define DEVFS_BLOCK 1
#define DEVFS_CHAR 2
#define UID_ROOT 0
#define GID_OPERATOR 5
static unsigned published_mode[2][1024];
static char published_name[2][1024][24];
static void*devfs_make_node(dev_t dev,int type,int uid,int gid,unsigned mode,const char*fmt,...){assert(uid==UID_ROOT&&gid==GID_OPERATOR);assert(type==DEVFS_BLOCK||type==DEVFS_CHAR);assert(minor(dev)<1024);published_mode[type-1][minor(dev)]=mode;va_list ap;va_start(ap,fmt);vsnprintf(published_name[type-1][minor(dev)],24,fmt,ap);va_end(ap);return (void*)(uintptr_t)(minor(dev)+1);}
static void devfs_remove(void*node){assert(node);}
static char last_log[512];
static int host_printf(const char *fmt,...){va_list ap;va_start(ap,fmt);int n=vsnprintf(last_log,sizeof(last_log),fmt,ap);va_end(ap);return n;}
#define printf host_printf
static void lck_mtx_lock(int *l){(void)l; assert(!held);held=1;}
static void lck_mtx_unlock(int *l){(void)l;assert(held);held=0;}
static dev_t buf_device(struct buf*b){return b->dev;}
typedef int lck_mtx_t;
#define PRIBIO 16
static void *buf_drvdata(struct buf*b){return b->drv;}
static void buf_setdrvdata(struct buf*b,void*p){b->drv=p;}
static unsigned sleeps,wakeups;static uint64_t host_now;
static void wakeup(void*c){(void)c;wakeups++;}
static int msleep(void*c,lck_mtx_t*l,int pri,const char*why,struct timespec*t){(void)c;(void)l;(void)pri;(void)why;assert(held&&t);sleeps++;return 35;}
static uint64_t mach_absolute_time(void){return ++host_now;}
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t*ns){*ns=t*1000;}
static uint32_t buf_count(struct buf*b){return b->count;}
static void buf_setresid(struct buf*b,uint32_t n){b->resid=n;}
static int buf_flags(struct buf*b){return b->flags;}
static int64_t buf_blkno(struct buf*b){return b->blkno;}
static void buf_seterror(struct buf*b,int e){b->error=e;}
static void buf_biodone(struct buf*b){assert(!b->completed);b->completed=1;}
static int buf_map(struct buf*b,caddr_t*out){map_calls++;if(map_error)return map_error;b->mapped=1;*out=(void*)b->data;return 0;}
static void buf_unmap(struct buf*b){assert(b->mapped);b->mapped=0;}
static int uio_rw(struct uio*u){return u->rw;}
static int64_t uio_resid(struct uio*u){return u->resid;}
static int64_t uio_offset(struct uio*u){return u->offset;}
static size_t uio_curriovlen(struct uio*u){return u->iov_index<u->iov_count?u->iov_len[u->iov_index]:0;}
static struct uio*uio_duplicate(struct uio*u){struct uio*p=malloc(sizeof(*p));if(p)*p=*u;return p;}
static void uio_free(struct uio*u){free(u);}
/* Faithful XNU contract: update ONLY current iovec but subtract full n/resid. */
static void uio_update(struct uio*u,size_t n){
 if(u->iov_index>=u->iov_count)return;assert(n<=(uint64_t)u->resid);
 size_t take=n>u->iov_len[u->iov_index]?u->iov_len[u->iov_index]:n;
 u->iov_len[u->iov_index]-=take;u->cursor+=take;u->offset+=n;u->resid-=n;
 while(u->iov_index<u->iov_count&&!u->iov_len[u->iov_index])u->iov_index++;
}
static int uiomove(caddr_t data,int count,struct uio*u){
 assert(!held);move_calls++;if(move_error)return move_error;
 assert(count>=0&&count<=u->resid);size_t remaining=(size_t)count;
 while(remaining){uio_update(u,0);size_t n=uio_curriovlen(u);assert(n);if(n>remaining)n=remaining;
  if(fault_move_call&&move_calls==fault_move_call){if(n>1)n/=2;
   if(u->rw==UIO_WRITE)memcpy(data,u->data+u->cursor,n);else memcpy(u->data+u->cursor,data,n);
   uio_update(u,n);return EFAULT;}
  if(u->rw==UIO_WRITE)memcpy(data,u->data+u->cursor,n);else memcpy(u->data+u->cursor,data,n);
  uio_update(u,n);data+=n;remaining-=n;
 }return 0;
}
static struct uio make_uio(int64_t offset,int64_t count,unsigned char*data){
 struct uio u={.offset=offset,.resid=count,.rw=UIO_WRITE,.data=data,.iov_len={(size_t)count},.iov_count=1};return u;
}
static int media_read(uint64_t lba,uint32_t count,void*out){
 read_calls++;if(fault_call&&read_calls==fault_call)return EIO;
 assert(count==1&&lba<256);memcpy(out,image+lba*bs,bs);return 0;
}
static int media_write(uint64_t lba,uint32_t count,const void*in){
 write_calls++;if(fault_write_call&&write_calls==fault_write_call)return EIO;
 assert(count&&count*bs<=65536&&lba<256&&count<=256-lba);
 assert(lba*bs>=b2l_reader.writable_base&&(lba+count)*bs<=b2l_reader.writable_base+b2l_reader.writable_size);
 memcpy(image+lba*bs,in,count*bs);return 0;
}
int b2l_ufs_transport_sync(void){assert(held);sync_calls++;return sync_error;}
/* The card: 512-byte blocks over the same image, whole runs per call. */
static unsigned sd_read_calls,sd_write_calls,sd_sync_calls,sd_last_count;
static int sd_read(uint64_t lba,uint32_t count,void*out){
 sd_read_calls++;sd_last_count=count;assert(count&&count<=128&&lba<2048&&count<=2048-lba);memcpy(out,image+lba*512,count*512);return 0;
}
static int sd_write(uint64_t lba,uint32_t count,const void*in){
 sd_write_calls++;assert(count&&count<=128&&lba<2048&&count<=2048-lba);
 assert(lba*512>=SD->reader.writable_base&&(lba+count)*512<=SD->reader.writable_base+SD->reader.writable_size);
 memcpy(image+lba*512,in,count*512);return 0;
}
static int sd_sync(void){assert(held);sd_sync_calls++;return 0;}
'''.replace("DISK_TYPES", disk_types).replace("DISK_TABLE", disk_table)
    queue = "static int b2l_sd_queue_lock;\n" + (dev_root / "b2l_sd_readahead.h").read_text() + \
        (dev_root / "b2l_sd_trace.h").read_text() + "static struct b2l_sd_trace b2l_sd_trace;\n" + \
        "static struct b2l_ra_queue b2l_sd_queue = { .lock = &b2l_sd_queue_lock };\n"
    bodies = queue + "\n".join(function(source, name) for name in
                         ("b2l_disk_of", "b2l_view", "b2l_minor", "b2l_open", "b2l_sd_us", "b2l_strategy_now", "b2l_strategy", "b2l_write", "b2l_ioctl_common",
                          "b2l_root_on_sd", "b2l_probe_selected", "b2l_root_holder", "b2l_root_disk", "b2l_ufs_root_device",
                          "b2l_ufs_root_name", "b2l_publish"))
    post = r'''
static void w32(unsigned char*p,uint32_t n){for(unsigned i=0;i<4;i++)p[i]=(unsigned char)(n>>(8*i));}
static void w64(unsigned char*p,uint64_t n){w32(p,(uint32_t)n);w32(p+4,(uint32_t)(n>>32));}
static uint32_t crc(const unsigned char*p,size_t n){uint32_t c=UINT32_MAX;while(n--){c^=*p++;for(unsigned j=0;j<8;j++)c=(c>>1)^(0xedb88320U&(0U-(c&1)));}return c^UINT32_MAX;}
static uint64_t backup_table(void){return 255-(8*128+bs-1)/bs;}
static unsigned char*entry(unsigned index){return image+2*bs+index*128;}
static void fix_header(unsigned char*h){w32(h+16,0);w32(h+16,crc(h,92));}
static void retable(void){
 uint32_t c=crc(image+2*bs,8*128);memcpy(image+backup_table()*bs,image+2*bs,8*128);
 w32(image+bs+88,c);w32(image+255*bs+88,c);
 fix_header(image+bs);fix_header(image+255*bs);
}
static void fixture(uint32_t block_size){
 bs=block_size;read_calls=write_calls=sync_calls=fault_call=fault_write_call=map_calls=map_error=sync_error=move_error=move_calls=fault_move_call=held=0;memset(image,0,sizeof(image));
 b2l_reader=(struct b2l_ufs_reader){.block_count=256,.block_size=bs,.read=media_read,.scratch=scratch,.write=media_write};
 UFS->sync=b2l_ufs_transport_sync;memset(&SD->reader,0,sizeof(SD->reader));SD->root_index=0;memset(SD->views,0,sizeof(SD->views));
 b2l_root_index=0;boot_rd=NULL;
 for(unsigned k=0;k<2;k++){
  unsigned char*h=image+(k?255:1)*bs;memcpy(h,"EFI PART",8);w32(h+8,0x10000);w32(h+12,92);
  w64(h+24,k?255:1);w64(h+32,k?1:255);w64(h+40,8);w64(h+48,252);
  /* Deliberately synthetic GUID, never derived from a device. */
  h[56]=0x11;w64(h+72,k?backup_table():2);w32(h+80,8);w32(h+84,128);
 }
 for(unsigned k=0;k<2;k++){
  unsigned char*p=entry(k);p[0]=0x22;p[16]=(unsigned char)(k+1);
  w64(p+32,k?32:16);w64(p+40,k?47:23);
  const char*name=k?"super":"SYSTEM";for(unsigned i=0;name[i];i++)p[56+2*i]=(unsigned char)name[i];
 }
 retable();
}
static void gpt_tests(void){
 struct b2l_gpt*g=malloc(sizeof(*g));assert(g);
 for(unsigned n=0;n<2;n++){
  fixture(n?4096:512);assert(!b2l_gpt_read(&b2l_reader,g));
  assert(g->entry_count==8&&g->partition_count==2&&g->partitions[0].first_lba==16&&g->partitions[0].block_count==8);
  assert(b2l_gpt_label_equal(g->partitions[0].name,"system"));assert(!b2l_gpt_label_equal(g->partitions[0].name,"system_a"));
  assert(g->partitions[1].index==2&&!strcmp(g->partitions[1].name,"super"));
 }
 fixture(4096);image[bs+16]^=1;assert(b2l_gpt_read(&b2l_reader,g)==EINVAL&&g->partition_count==0);
 fixture(4096);image[255*bs+16]^=1;assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 fixture(4096);image[2*bs+100]^=1;assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 fixture(4096);image[backup_table()*bs+100]^=1;assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 fixture(4096);w64(image+bs+72,8);fix_header(image+bs);assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 fixture(4096);w64(image+255*bs+72,252);fix_header(image+255*bs);assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 fixture(4096);w64(image+bs+24,2);fix_header(image+bs);assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 fixture(4096);w64(image+bs+32,254);fix_header(image+bs);assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 fixture(4096);w32(image+bs+80,UINT32_MAX);fix_header(image+bs);assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 fixture(4096);w32(image+bs+84,384);fix_header(image+bs);assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 fixture(4096);w64(entry(0)+32,253);w64(entry(0)+40,254);retable();assert(b2l_gpt_read(&b2l_reader,g)==EINVAL&&g->partition_count==0);
 fixture(4096);w64(entry(0)+40,15);retable();assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 fixture(4096);w64(entry(1)+32,20);retable();assert(b2l_gpt_read(&b2l_reader,g)==EINVAL&&g->partition_count==0);
 fixture(4096);memset(entry(0)+16,0,16);retable();assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 fixture(4096);entry(0)[57]=0xd8;retable();assert(!b2l_gpt_read(&b2l_reader,g)&&g->partitions[0].name[0]=='?');
 fixture(4096);fault_call=3;assert(b2l_gpt_read(&b2l_reader,g)==EIO&&g->partition_count==0);
 fixture(4096);b2l_reader.block_count=UINT64_MAX;assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 fixture(4096);b2l_reader.block_size=768;assert(b2l_gpt_read(&b2l_reader,g)==EINVAL);
 free(g);
}
static void read_tests(void){
 fixture(4096);for(size_t i=0;i<sizeof(image);i++)image[i]=(unsigned char)(i*17+i/4096);
 unsigned char out[8200];size_t done;memset(out,0xa5,sizeof(out));
 assert(!b2l_ufs_read_bytes(&b2l_reader,4095,8192,out+1,&done)&&done==8192);
 assert(!memcmp(out+1,image+4095,8192)&&out[0]==0xa5&&out[8193]==0xa5);
 unsigned before=read_calls;assert(b2l_ufs_read_view(&b2l_reader,UINT64_MAX,UINT64_MAX,UINT64_MAX,SIZE_MAX,1,NULL,&done)==EROFS&&done==0&&read_calls==before);
 assert(b2l_ufs_read_view(&b2l_reader,UINT64_MAX,1,0,1,0,out,&done)==EINVAL);
 assert(b2l_ufs_read_view(&b2l_reader,4096,4096,4097,1,0,out,&done)==EINVAL);
 assert(!b2l_ufs_read_view(&b2l_reader,4096,4096,4096,1,0,out,&done)&&done==0);
 assert(!b2l_ufs_read_view(&b2l_reader,4096,4096,4090,100,0,out,&done)&&done==6&&!memcmp(out,image+8186,6));
 before=read_calls;fault_call=before+2;assert(b2l_ufs_read_view(&b2l_reader,0,sizeof(image),0,8192,0,out,&done)==EIO&&done==4096);
 fault_call=0;assert(b2l_ufs_read_bytes(&b2l_reader,0,1,NULL,&done)==EINVAL);
}
static void write_view_tests(void){
 fixture(4096);for(size_t i=0;i<sizeof(image);i++)image[i]=(unsigned char)(i*23+i/4096);
 unsigned char *before=malloc(sizeof(image));assert(before);memcpy(before,image,sizeof(image));
 unsigned char data[131072];for(size_t i=0;i<sizeof(data);i++)data[i]=(unsigned char)(i*11+19);
 size_t done=99;
 assert(b2l_ufs_write_view(&b2l_reader,4096,131072,0,512,data,&done)==EROFS&&done==0&&!write_calls);
 b2l_reader.writable_base=4096;b2l_reader.writable_size=131072;
 /* Whole-LU aliases and any neighboring partition remain read-only. */
 assert(b2l_ufs_write_view(&b2l_reader,0,sizeof(image),4096,512,data,&done)==EROFS&&!write_calls&&!read_calls);
 assert(b2l_ufs_write_view(&b2l_reader,8192,4096,0,512,data,&done)==EROFS&&!write_calls);
 /* Request crosses the end: fail BEFORE writing even the in-range prefix. */
 assert(b2l_ufs_write_view(&b2l_reader,4096,131072,131071,2,data,&done)==EINVAL&&done==0&&!write_calls&&!read_calls);
 assert(b2l_ufs_write_view(&b2l_reader,4096,131072,UINT64_MAX,SIZE_MAX,data,&done)==EINVAL&&!write_calls);
 assert(b2l_ufs_write_view(&b2l_reader,4096,131072,0,1,NULL,&done)==EINVAL&&!write_calls);
 /* Cross two 4KiB boundaries; preserve every byte outside requested payload. */
 assert(!b2l_ufs_write_view(&b2l_reader,4096,131072,4095,8192,data,&done)&&done==8192);
 assert(write_calls==3&&read_calls==2&&!memcmp(image+8191,data,8192));
 assert(!memcmp(image,before,8191)&&!memcmp(image+16383,before+16383,sizeof(image)-16383));
 /* Native aligned multi-block writes batch at the transport's 64KiB ceiling. */
 read_calls=write_calls=0;assert(!b2l_ufs_write_view(&b2l_reader,4096,131072,0,sizeof(data),data,&done));
 assert(done==sizeof(data)&&write_calls==2&&!read_calls);
 unsigned prev=write_calls;fault_call=read_calls+1;
 assert(b2l_ufs_write_view(&b2l_reader,4096,131072,1,1,data,&done)==EIO&&done==0&&write_calls==prev);
 fault_call=0;read_calls=write_calls=0;fault_write_call=2;
 assert(b2l_ufs_write_view(&b2l_reader,4096,131072,4095,8192,data,&done)==EIO&&done==1&&write_calls==2);
 fault_write_call=0;assert(!b2l_ufs_write_view(&b2l_reader,4096,131072,131072,0,NULL,&done)&&done==0);
 free(before);
}
static void strategy_tests(void){
 fixture(4096);for(size_t i=0;i<sizeof(image);i++)image[i]=(unsigned char)(i*7+i/512);
 memset(b2l_views,0,sizeof(b2l_views));b2l_views[1]=(struct b2l_ufs_view){.base=4096,.size=8192,.sector_size=512,.ready=1};
 unsigned char out[10000];memset(out,0xa5,sizeof(out));
 struct buf b={.dev=1,.count=1024,.flags=B_READ,.blkno=1,.data=out+1};b2l_strategy(&b);
 assert(b.completed&&!b.error&&!b.resid&&!b.mapped&&!held&&!memcmp(out+1,image+4608,1024)&&out[0]==0xa5&&out[1025]==0xa5);
 unsigned before=read_calls,maps=map_calls;b=(struct buf){.dev=1,.count=512,.flags=0,.data=out};b2l_strategy(&b);
 assert(b.completed&&b.error==EROFS&&b.resid==512&&read_calls==before&&map_calls==maps);
 b=(struct buf){.dev=1,.count=512,.flags=B_READ,.blkno=-1,.data=out};b2l_strategy(&b);assert(b.error==EINVAL&&read_calls==before);
 b=(struct buf){.dev=1,.count=512,.flags=B_READ,.blkno=INT64_MAX,.data=out};b2l_strategy(&b);assert(b.error==EINVAL&&read_calls==before);
 b=(struct buf){.dev=999,.count=512,.flags=B_READ,.data=out};b2l_strategy(&b);assert(b.error==ENXIO&&b.resid==512);
 b=(struct buf){.dev=1,.count=1024,.flags=B_READ,.blkno=15,.data=out};b2l_strategy(&b);assert(!b.error&&b.resid==512);
 b=(struct buf){.dev=1,.count=512,.flags=B_READ,.blkno=16,.data=out};b2l_strategy(&b);assert(!b.error&&b.resid==512);
 b=(struct buf){.dev=1,.count=512,.flags=B_READ,.blkno=17,.data=out};b2l_strategy(&b);assert(b.error==EINVAL&&b.resid==512);
 map_error=ENOMEM;b=(struct buf){.dev=1,.count=512,.flags=B_READ,.data=out};b2l_strategy(&b);assert(b.error==ENOMEM&&!b.mapped&&!held);map_error=0;
 fault_call=read_calls+2;b=(struct buf){.dev=1,.count=8192,.flags=B_READ,.data=out};b2l_strategy(&b);assert(b.error==EIO&&b.resid==4096&&!b.mapped&&!held);fault_call=0;
 assert(b2l_open(1,FWRITE,0,NULL)==EROFS&&b2l_open(999,0,0,NULL)==ENXIO&&!b2l_open(1,0,0,NULL));
 assert(b2l_write(1,NULL,0)==EROFS);
 uint64_t value=99;assert(!b2l_ioctl_common(1,DKIOCISWRITABLE,(void*)&value,0)&&value==0);
 assert(!b2l_ioctl_common(1,DKIOCGETPHYSICALBLOCKSIZE,(void*)&value,0)&&value==4096);
 value=0;assert(!b2l_ioctl_common(1,DKIOCGETBLOCKCOUNT,(void*)&value,0)&&value==16);
 value=4096;assert(!b2l_ioctl_common(1,DKIOCSETBLOCKSIZE,(void*)&value,0));
 value=0;assert(!b2l_ioctl_common(1,DKIOCGETBLOCKCOUNT,(void*)&value,0)&&value==2);
 value=1024;assert(b2l_ioctl_common(1,DKIOCSETBLOCKSIZE,(void*)&value,0)==EINVAL);
 value=512;assert(b2l_ioctl_common(1,DKIOCSETBLOCKSIZE,(void*)&value,1)==ENODEV);
 assert(!b2l_ioctl_common(1,DKIOCSETBLOCKSIZE,(void*)&value,0));
 assert(b2l_ioctl_common(1,999,(void*)&value,0)==ENOTTY&&!held);
}
static void write_adapter_tests(void){
 fixture(4096);memset(b2l_views,0,sizeof(b2l_views));
 b2l_views[0]=(struct b2l_ufs_view){.base=0,.size=sizeof(image),.sector_size=512,.ready=1};
 b2l_views[1]=(struct b2l_ufs_view){.base=4096,.size=8192,.sector_size=512,.ready=1,.writable=1};
 b2l_reader.writable_base=4096;b2l_reader.writable_size=8192;
 unsigned char in[9000];for(size_t i=0;i<sizeof(in);i++)in[i]=(unsigned char)(i*13);
 struct buf b={.dev=1,.count=1024,.flags=0,.blkno=1,.data=in};b2l_strategy(&b);
 assert(b.completed&&!b.error&&!b.resid&&!held&&!memcmp(image+4608,in,1024));
 unsigned before=write_calls,reads=read_calls;
 b=(struct buf){.dev=0,.count=512,.flags=0,.blkno=8,.data=in};b2l_strategy(&b);
 assert(b.completed&&b.error==EROFS&&write_calls==before&&read_calls==reads);
 b=(struct buf){.dev=1,.count=1024,.flags=0,.blkno=15,.data=in};b2l_strategy(&b);
 assert(b.completed&&b.error==EINVAL&&b.resid==1024&&write_calls==before&&read_calls==reads);
 assert(!b2l_open(1,FWRITE,0,NULL)&&b2l_open(0,FWRITE,0,NULL)==EROFS);
 uint64_t value=0;assert(!b2l_ioctl_common(1,DKIOCISWRITABLE,(void*)&value,0)&&value==1);
 assert(!b2l_ioctl_common(1,DKIOCGETMAXBYTECOUNTWRITE,(void*)&value,0)&&value==65536);
 assert(!b2l_ioctl_common(1,DKIOCGETMAXBLOCKCOUNTWRITE,(void*)&value,0)&&value==128);
 assert(!b2l_ioctl_common(1,DKIOCGETMAXSEGMENTCOUNTWRITE,(void*)&value,0)&&value==1);
 assert(!b2l_ioctl_common(1,DKIOCSYNCHRONIZECACHE,NULL,0)&&sync_calls==1);
 sync_error=EIO;assert(b2l_ioctl_common(1,DKIOCSYNCHRONIZE,NULL,0)==EIO&&sync_calls==2);sync_error=0;
 assert(b2l_ioctl_common(0,DKIOCSYNCHRONIZECACHE,NULL,0)==EROFS&&sync_calls==2);
 /* Character copyin is unlocked; original UIO advances only for completed writes. */
 struct uio u=make_uio(4095,4097,in);
 assert(!b2l_write(1,&u,0)&&u.resid==0&&u.offset==8192&&u.cursor==4097&&!held);
 assert(!memcmp(image+8191,in,4097));
 before=write_calls;u=make_uio(8191,2,in);
 assert(b2l_write(1,&u,0)==EINVAL&&u.resid==2&&u.offset==8191&&write_calls==before);
 move_error=EFAULT;u=make_uio(0,512,in);
 assert(b2l_write(1,&u,0)==EFAULT&&u.resid==512&&write_calls==before);move_error=0;
 fault_write_call=write_calls+1;u=make_uio(0,512,in);
 assert(b2l_write(1,&u,0)==EIO&&u.resid==512&&u.offset==0);fault_write_call=0;
 /* Leading/embedded zero iovecs and fragments smaller than the 4KiB bounce. */
 u=(struct uio){.offset=0,.resid=4097,.rw=UIO_WRITE,.data=in,.iov_len={0,1,0,1000,3096},.iov_count=5};
 assert(!b2l_write(1,&u,0)&&!u.resid&&u.offset==4097&&u.cursor==4097&&u.iov_index==5);
 assert(!memcmp(image+4096,in,4097));
 /* Fault halfway through the second iovec: only first iovec reaches media. */
 u=(struct uio){.offset=0,.resid=1024,.rw=UIO_WRITE,.data=in,.iov_len={512,512},.iov_count=2};
 move_calls=0;fault_move_call=2;before=write_calls;
 assert(b2l_write(1,&u,0)==EFAULT&&u.resid==512&&u.offset==512&&u.cursor==512&&u.iov_index==1);
 assert(write_calls==before+1&&u.iov_len[1]==512);fault_move_call=0;
}
static void be32(unsigned char*p,uint32_t n){for(unsigned i=0;i<4;i++)p[i]=(unsigned char)(n>>(24-8*i));}
static void hfs_header(unsigned lba,unsigned version){
 unsigned char *h=image+lba*bs+1024;h[0]='H';h[1]=version==5?'X':'+';h[2]=0;h[3]=(unsigned char)version;
 be32(h+40,512);be32(h+44,8*bs/512);be32(h+48,0);
}
static void signature_tests(void){
 fixture(4096);assert(!b2l_gpt_read(&b2l_reader,&b2l_partitions));
 /* A partition named SYSTEM can really be the Android dynamic container. */
 unsigned char *magic=image+16*bs+4096;magic[0]=0x67;magic[1]=0x44;magic[2]=0x6c;magic[3]=0x61;
 b2l_probe_selected(UFS);assert(strstr(last_log,"SYSTEM p1")&&strstr(last_log,"container signature=Android LP geometry"));
 memset(magic,0,4);image[16*bs+1024]='H';image[16*bs+1025]='+';
 b2l_probe_selected(UFS);assert(strstr(last_log,"partition signature=HFS+/HFSX"));
 image[16*bs+1024]=0;image[16*bs+1025]=0;image[16*bs+1080]=0x53;image[16*bs+1081]=0xef;
 b2l_probe_selected(UFS);assert(strstr(last_log,"signature=ext4-family"));
 strcpy(b2l_partitions.partitions[1].name,"system");unsigned before=read_calls;
 b2l_probe_selected(UFS);assert(strstr(last_log,"matches=2")&&read_calls==before);
 assert(!b2l_root_index&&!b2l_reader.writable_size);
 fixture(4096);assert(!b2l_gpt_read(&b2l_reader,&b2l_partitions));hfs_header(16,4);
 b2l_probe_selected(UFS);assert(b2l_root_index==1&&b2l_reader.writable_base==16*bs&&b2l_reader.writable_size==8*bs);
 /* SYSTEM is selected, not a separate super or the containing whole-LU alias. */
 assert(strstr(last_log,"SYSTEM read-write authorized"));
 memset(b2l_views,0,sizeof(b2l_views));b2l_views[1]=(struct b2l_ufs_view){.ready=1,.writable=1};
 dev_t dev=0;assert(!b2l_ufs_root_device(&dev)&&dev==makedev(42,1));
 b2l_views[1].writable=0;assert(b2l_ufs_root_device(&dev)==ENXIO);assert(b2l_ufs_root_device(NULL)==EINVAL);
 /* Invalid geometry and wrong HFS version do not grant any writes. */
 be32(image+16*bs+1024+44,UINT32_MAX);b2l_probe_selected(UFS);assert(!b2l_root_index&&!b2l_reader.writable_size);
 hfs_header(16,4);image[16*bs+1024+3]=5;b2l_probe_selected(UFS);assert(!b2l_root_index);
 /* A uniquely named super is allowed only as the absence-of-SYSTEM fallback. */
 fixture(4096);assert(!b2l_gpt_read(&b2l_reader,&b2l_partitions));strcpy(b2l_partitions.partitions[0].name,"VENDOR");hfs_header(32,5);
 b2l_probe_selected(UFS);assert(b2l_root_index==2&&b2l_reader.writable_base==32*bs);
 strcpy(b2l_partitions.partitions[0].name,"super");before=read_calls;b2l_probe_selected(UFS);
 assert(!b2l_root_index&&!b2l_reader.writable_size&&read_calls==before);
}
static void userdata_selector_tests(void){
 fixture(4096);assert(!b2l_gpt_read(&b2l_reader,&b2l_partitions));
 strcpy(b2l_partitions.partitions[1].name,"UsErDaTa");hfs_header(16,4);hfs_header(32,5);
 /* Without an explicit USERDATA alias, the existing SYSTEM choice remains. */
 b2l_probe_selected(UFS);assert(b2l_root_index==1&&b2l_reader.writable_base==16*bs);
 boot_rd="b2l-system";b2l_probe_selected(UFS);assert(b2l_root_index==1);
 /* Both volumes are valid HFS. Only the explicitly selected USERDATA is writable. */
 boot_rd="b2l-userdata";b2l_probe_selected(UFS);assert(b2l_root_index==2&&b2l_reader.writable_base==32*bs&&b2l_reader.writable_size==16*bs);
 assert(strstr(last_log,"USERDATA read-write authorized"));
 memset(b2l_views,0,sizeof(b2l_views));assert(!b2l_publish(UFS,0,0,sizeof(image)));
 assert(!b2l_publish(UFS,1,16*bs,8*bs)&&!b2l_publish(UFS,2,32*bs,16*bs));
 assert(!b2l_views[0].writable&&!b2l_views[1].writable&&b2l_views[2].writable);
 assert(published_mode[0][0]==0400&&published_mode[1][0]==0400&&published_mode[0][1]==0400&&published_mode[1][1]==0400&&published_mode[0][2]==0600&&published_mode[1][2]==0600);
 dev_t root=0;assert(!b2l_ufs_root_device(&root)&&root==makedev(42,2));
 assert(b2l_open(0,FWRITE,0,NULL)==EROFS&&b2l_open(1,FWRITE,0,NULL)==EROFS&&!b2l_open(2,FWRITE,0,NULL));
 unsigned char data[512];memset(data,0x73,sizeof(data));unsigned before=write_calls,reads=read_calls;
 struct buf b={.dev=0,.count=512,.blkno=32*bs/512,.data=data};b2l_strategy(&b);assert(b.error==EROFS&&write_calls==before&&read_calls==reads);
 b=(struct buf){.dev=1,.count=512,.blkno=0,.data=data};b2l_strategy(&b);assert(b.error==EROFS&&write_calls==before&&read_calls==reads);
 b=(struct buf){.dev=2,.count=512,.blkno=1,.data=data};b2l_strategy(&b);assert(!b.error&&!b.resid&&!memcmp(image+32*bs+512,data,512));
 before=write_calls;reads=read_calls;b=(struct buf){.dev=2,.count=512,.blkno=16*bs/512,.data=data};b2l_strategy(&b);assert(b.error==EINVAL&&b.resid==512&&write_calls==before&&read_calls==reads);
 size_t done=99;assert(b2l_ufs_write_view(&b2l_reader,16*bs,8*bs,0,sizeof(data),data,&done)==EROFS&&done==0&&write_calls==before&&read_calls==reads);
 /* USERDATA absence or ambiguity never falls back to the valid SYSTEM volume. */
 strcpy(b2l_partitions.partitions[1].name,"VENDOR");before=read_calls;b2l_probe_selected(UFS);assert(!b2l_root_index&&!b2l_reader.writable_size&&read_calls==before);
 strcpy(b2l_partitions.partitions[1].name,"userdata");strcpy(b2l_partitions.partitions[0].name,"USERDATA");before=read_calls;b2l_probe_selected(UFS);assert(!b2l_root_index&&!b2l_reader.writable_size&&read_calls==before);
 strcpy(b2l_partitions.partitions[0].name,"SYSTEM");image[32*bs+1024]='x';b2l_probe_selected(UFS);assert(!b2l_root_index&&!b2l_reader.writable_size);
 hfs_header(32,5);be32(image+32*bs+1024+44,UINT32_MAX);b2l_probe_selected(UFS);assert(!b2l_root_index&&!b2l_reader.writable_size);
}
static void auxiliary_view_test(void){
 fixture(4096);b2l_root_index=2;b2l_aux_cache_index=1;b2l_aux_cache_size=4096;
 assert(!b2l_publish(UFS,1,16*bs,8*bs));assert(b2l_views[1].size==4096&&!b2l_views[1].writable);
 unsigned before=write_calls;unsigned char data[512]={0};struct buf b={.dev=1,.count=512,.data=data};
 b2l_strategy(&b);assert(b.error==EROFS&&before==write_calls);b2l_aux_cache_index=0;b2l_aux_cache_size=0;
}
/* The card as a second disk: 512-byte blocks, same image, its own nodes. */
static void sd_fixture(void){
 fixture(512);SD->reader=(struct b2l_ufs_reader){.block_count=256,.block_size=512,.read=sd_read,.scratch=sd_scratch,.write=sd_write,.read_batch_bytes=65536};
 SD->sync=sd_sync;sd_read_calls=sd_write_calls=sd_sync_calls=0;
 assert(!b2l_gpt_read(&b2l_reader,&b2l_partitions));assert(!b2l_gpt_read(&SD->reader,&SD->partitions));
 assert(SD->partitions.partition_count==2);strcpy(SD->partitions.partitions[1].name,"B2LRoot");
 /* p1 SYSTEM at block 16 (8 blocks), p2 at block 32 (16 blocks); both valid HFS. */
 hfs_header(16,4);be32(image+16*512+1024+44,8);hfs_header(32,5);be32(image+32*512+1024+44,16);
}
static void sd_disk_tests(void){
 dev_t dev=0;char name[32];
 /* Without an SD root argument the card is read-only and UFS is unchanged. */
 sd_fixture();b2l_probe_selected(SD);
 assert(!SD->root_index&&!SD->reader.writable_size&&strstr(last_log,"B2L SD: rd=(none) keeps the root off this disk"));
 b2l_probe_selected(UFS);assert(b2l_root_index==1&&strstr(last_log,"B2L UFS: GPT SYSTEM p1")&&strstr(last_log,"SYSTEM read-write authorized"));
 boot_rd="b2l-userdata";b2l_probe_selected(SD);assert(!SD->root_index&&!sd_write_calls);
 boot_rd="b2lufs0p1";b2l_probe_selected(SD);assert(!SD->root_index);
 /* rd=b2l-sd: the card's b2lroot is the only writable view anywhere. */
 for(unsigned alias=0;alias<2;alias++){
  sd_fixture();boot_rd=alias?"b2lsd0p2":"b2l-sd";
  b2l_probe_selected(UFS);assert(!b2l_root_index&&!b2l_reader.writable_size&&strstr(last_log,"B2L UFS: rd=b2l")&&strstr(last_log,"keeps the root off this disk"));
  b2l_probe_selected(SD);assert(SD->root_index==2&&SD->reader.writable_base==32*512&&SD->reader.writable_size==16*512);
  assert(strstr(last_log,"B2L SD: GPT B2LRoot p2")&&strstr(last_log,"b2lroot read-write authorized"));
  assert(b2l_root_holder()==SD&&b2l_ufs_root_device(&dev)==ENXIO);
  memset(b2l_views,0,sizeof(b2l_views));
  assert(!b2l_publish(UFS,0,0,256*512)&&!b2l_publish(UFS,1,16*512,8*512)&&!b2l_publish(UFS,2,32*512,16*512));
  assert(!b2l_publish(SD,0,0,256*512)&&!b2l_publish(SD,1,16*512,8*512)&&!b2l_publish(SD,2,32*512,16*512));
  assert(!strcmp(published_name[0][0],"b2lufs0")&&!strcmp(published_name[1][0],"rb2lufs0")&&!strcmp(published_name[0][2],"b2lufs0p2"));
  assert(!strcmp(published_name[0][512],"b2lsd0")&&!strcmp(published_name[1][512],"rb2lsd0")&&!strcmp(published_name[0][514],"b2lsd0p2")&&!strcmp(published_name[1][513],"rb2lsd0p1"));
  assert(published_mode[0][512]==0400&&published_mode[0][513]==0400&&published_mode[0][514]==0600&&published_mode[1][514]==0600&&published_mode[0][2]==0400);
  assert(!b2l_ufs_root_device(&dev)&&dev==makedev(42,514));
  assert(!b2l_ufs_root_name(dev,name,sizeof(name))&&!strcmp(name,"b2lsd0p2"));
  assert(!b2l_ufs_root_name(makedev(42,25),name,sizeof(name))&&!strcmp(name,"b2lufs0p25"));
  assert(b2l_ufs_root_name(makedev(42,512),name,sizeof(name))==EINVAL&&b2l_ufs_root_name(makedev(42,1024+1),name,sizeof(name))==EINVAL&&b2l_ufs_root_name(dev,NULL,0)==EINVAL);
  /* Opens and writes: card root only. */
  assert(!b2l_open(514,FWRITE,0,NULL)&&b2l_open(513,FWRITE,0,NULL)==EROFS&&b2l_open(512,FWRITE,0,NULL)==EROFS);
  assert(b2l_open(0,FWRITE,0,NULL)==EROFS&&b2l_open(1,FWRITE,0,NULL)==EROFS&&b2l_open(2,FWRITE,0,NULL)==EROFS&&b2l_open(515,0,0,NULL)==ENXIO);
  unsigned char data[1024];memset(data,0x5c,sizeof(data));unsigned ufs_writes=write_calls;
  struct buf b={.dev=514,.count=1024,.blkno=2,.data=data};b2l_strategy(&b);
  assert(b.completed&&!b.error&&!b.resid&&!memcmp(image+34*512,data,1024)&&sd_write_calls==1&&write_calls==ufs_writes);
  b=(struct buf){.dev=514,.count=512,.blkno=16,.data=data};b2l_strategy(&b);assert(b.error==EINVAL&&sd_write_calls==1);
  b=(struct buf){.dev=512,.count=512,.blkno=34,.data=data};b2l_strategy(&b);assert(b.error==EROFS&&sd_write_calls==1);
  b=(struct buf){.dev=513,.count=512,.blkno=0,.data=data};b2l_strategy(&b);assert(b.error==EROFS&&sd_write_calls==1);
  b=(struct buf){.dev=2,.count=512,.blkno=2,.data=data};b2l_strategy(&b);assert(b.error==EROFS&&write_calls==ufs_writes&&sd_write_calls==1);
  /* Aligned reads reach the card as one run; UFS still reads block by block. */
  unsigned char out[8192+2];memset(out,0xa5,sizeof(out));sd_read_calls=0;
  b=(struct buf){.dev=512,.count=8192,.flags=B_READ,.blkno=4,.data=out+1};b2l_strategy(&b);
  assert(!b.error&&!b.resid&&sd_read_calls==1&&sd_last_count==16&&!memcmp(out+1,image+4*512,8192)&&out[0]==0xa5&&out[8193]==0xa5);
  unsigned before=read_calls;b=(struct buf){.dev=0,.count=8192,.flags=B_READ,.blkno=4,.data=out+1};b2l_strategy(&b);
  assert(!b.error&&read_calls==before+16&&sd_read_calls==1);
  /* Flush goes to the disk that owns the node. */
  uint64_t value=0;assert(!b2l_ioctl_common(514,DKIOCSYNCHRONIZECACHE,NULL,0)&&sd_sync_calls==1&&!sync_calls);
  assert(b2l_ioctl_common(513,DKIOCSYNCHRONIZECACHE,NULL,0)==EROFS&&b2l_ioctl_common(2,DKIOCSYNCHRONIZE,NULL,0)==EROFS&&sd_sync_calls==1&&!sync_calls);
  assert(!b2l_ioctl_common(514,DKIOCGETPHYSICALBLOCKSIZE,(void*)&value,0)&&value==512);
  value=0;assert(!b2l_ioctl_common(514,DKIOCGETBLOCKCOUNT,(void*)&value,0)&&value==16);
  value=0;assert(!b2l_ioctl_common(514,DKIOCISWRITABLE,(void*)&value,0)&&value==1);
  value=9;assert(!b2l_ioctl_common(512,DKIOCISWRITABLE,(void*)&value,0)&&value==0);
  /* Each disk advertises and keeps to its own transfer ceiling: the card's
   * reader may carry more than UFS's 64 KiB (here a small one, to see the
   * split); UFS is unchanged. */
  SD->reader.max_io_bytes=1024;
  value=0;assert(!b2l_ioctl_common(514,DKIOCGETMAXBYTECOUNTREAD,(void*)&value,0)&&value==1024);
  value=0;assert(!b2l_ioctl_common(514,DKIOCGETMAXBYTECOUNTWRITE,(void*)&value,0)&&value==1024);
  value=0;assert(!b2l_ioctl_common(514,DKIOCGETMAXBLOCKCOUNTWRITE,(void*)&value,0)&&value==2);
  value=0;assert(!b2l_ioctl_common(512,DKIOCGETMAXBYTECOUNTWRITE,(void*)&value,0)&&value==0);
  value=0;assert(!b2l_ioctl_common(2,DKIOCGETMAXBYTECOUNTREAD,(void*)&value,0)&&value==65536);
  {unsigned writes=sd_write_calls;unsigned char four[2048];memset(four,0x3c,sizeof(four));
   b=(struct buf){.dev=514,.count=2048,.blkno=4,.data=four};b2l_strategy(&b);
   assert(!b.error&&!b.resid&&sd_write_calls==writes+2&&!memcmp(image+36*512,four,2048));
   sd_read_calls=0;b=(struct buf){.dev=512,.count=2048,.flags=B_READ,.blkno=36,.data=out+1};b2l_strategy(&b);
   assert(!b.error&&sd_read_calls==2&&sd_last_count==2&&!memcmp(out+1,four,2048));}
  SD->reader.max_io_bytes=0;
  /* Character writes use the same authorization. */
  struct uio u=make_uio(1,700,data);assert(!b2l_write(514,&u,0)&&!u.resid&&!memcmp(image+32*512+1,data,700));
  u=make_uio(0,512,data);assert(b2l_write(513,&u,0)==EROFS&&b2l_write(1,&u,0)==EROFS);
 }
 /* No b2lroot, two of them, or a non-HFS one: nothing becomes writable, and
  * the card never falls back to a partition called SYSTEM or userdata. */
 sd_fixture();boot_rd="b2l-sd";strcpy(SD->partitions.partitions[1].name,"userdata");b2l_probe_selected(SD);
 assert(!SD->root_index&&strstr(last_log,"B2L SD: b2lroot probe unavailable (matches=0)"));
 sd_fixture();boot_rd="b2l-sd";strcpy(SD->partitions.partitions[0].name,"b2lroot");b2l_probe_selected(SD);
 assert(!SD->root_index&&strstr(last_log,"matches=2"));
 sd_fixture();boot_rd="b2l-sd";image[32*512+1024]='x';b2l_probe_selected(SD);assert(!SD->root_index&&!SD->reader.writable_size);
 sd_fixture();boot_rd="b2l-sd";be32(image+32*512+1024+44,17);b2l_probe_selected(SD);assert(!SD->root_index&&strstr(last_log,"read-only"));
 sd_fixture();boot_rd="b2l-sd";SD->reader.write=NULL;b2l_probe_selected(SD);assert(!SD->root_index);
 b2l_probe_selected(UFS);assert(!b2l_root_index&&!b2l_root_holder()&&b2l_ufs_root_device(&dev)==ENXIO);
}
/* Which transfers the caller does and which the worker gets. */
static void read_ahead_tests(void){
 unsigned char out[8192],in[512];memset(in,0x77,sizeof(in));
 const int ahead=B_READ|B_ASYNC|B_CLUSTER;struct buf b;
 sd_fixture();boot_rd="b2l-sd";b2l_probe_selected(SD);memset(b2l_views,0,sizeof(b2l_views));
 assert(!b2l_publish(UFS,0,0,256*512)&&!b2l_publish(SD,0,0,256*512)&&!b2l_publish(SD,2,32*512,16*512));
 struct b2l_ra_queue *q=&b2l_sd_queue;q->stats=(struct b2l_ra_stats){0};
#define GO(DEV,FLAGS,BLOCK,BYTES,DATA) (b=(struct buf){.dev=(DEV),.count=(BYTES),.flags=(FLAGS),.blkno=(BLOCK),.data=(DATA)},b2l_strategy(&b))
 /* Off: everything in the caller. */
 q->enabled=0;GO(512,ahead,4,8192,out);assert(b.completed&&!b.error&&!q->depth&&!memcmp(out,image+4*512,8192)&&!q->demand);
 q->enabled=1;
 /* Not queued: reads somebody waits for, page-ins, buffers without a UPL, writes, UFS. */
 const int inline_flags[]={B_READ|B_CLUSTER,ahead|B_PAGEIO,B_READ|B_ASYNC,B_READ};
 for(unsigned i=0;i<4;i++){GO(512,inline_flags[i],4,512,out);assert(b.completed&&!q->depth&&!q->demand);}
 GO(514,B_ASYNC|B_CLUSTER,2,512,in);assert(b.completed&&!b.error&&!q->depth&&!memcmp(image+34*512,in,512));
 GO(0,ahead,4,512,out);assert(b.completed&&!q->depth);
 assert(q->stats.kind[B2L_RA_DEMAND].ops==5&&q->stats.kind[B2L_RA_WRITE].ops==1&&q->stats.kind[B2L_RA_WRITE].bytes==512&&!q->stats.queued);
 /* Queued, untouched until the worker takes it, in order. */
 struct buf many[B2L_RA_DEPTH+1];
 for(unsigned i=0;i<=B2L_RA_DEPTH;i++){
  many[i]=(struct buf){.dev=512,.count=512,.flags=ahead,.blkno=i,.data=out};unsigned calls=sd_read_calls;b2l_strategy(&many[i]);
  assert(many[i].completed==(i==B2L_RA_DEPTH)&&sd_read_calls==calls+(i==B2L_RA_DEPTH));
 }
 assert(q->depth==B2L_RA_DEPTH&&q->deepest==B2L_RA_DEPTH&&q->stats.full==1&&q->stats.queued==B2L_RA_DEPTH);
 for(unsigned i=0;i<B2L_RA_DEPTH;i++){
  struct buf*n=b2l_ra_next(q,1);assert(n==&many[i]&&!n->completed);b2l_strategy_now(n,1);
  assert(n->completed&&!n->error&&!n->resid&&!n->mapped&&!memcmp(out,image+i*512,512));
 }
 assert(!q->depth&&!q->head&&!q->tail&&q->stats.kind[B2L_RA_AHEAD].ops==B2L_RA_DEPTH);
 unsigned slept=sleeps;assert(!b2l_ra_next(q,1)&&sleeps==slept+1);
 /* Held back once while somebody waits, never for good. */
 GO(512,ahead,1,512,out);b2l_ra_demand_begin(q);slept=sleeps;
 assert(b2l_ra_next(q,1)==&b&&sleeps==slept+1&&q->stats.held==1);b2l_ra_demand_end(q);b2l_strategy_now(&b,1);assert(b.completed);
 /* A short read and errors reach the buffer from the worker as well. */
 GO(512,ahead,255,1024,out);assert(!b.completed&&b2l_ra_next(q,1)==&b);b2l_strategy_now(&b,1);assert(b.completed&&!b.error&&b.resid==512);
 GO(512,ahead,-1,512,out);assert(b2l_ra_next(q,1)==&b);b2l_strategy_now(&b,1);assert(b.completed&&b.error==EINVAL&&b.resid==512);
 GO(515,ahead,0,512,out);assert(b2l_ra_next(q,1)==&b);b2l_strategy_now(&b,1);assert(b.completed&&b.error==ENXIO&&b.resid==512);
 /* The trace: whole-card blocks of what was transferred, by kind; no UFS,
  * nothing that failed, nothing once full or closed. */
 {struct b2l_sd_trace_entry e[6];struct b2l_sd_trace*t=&b2l_sd_trace;*t=(struct b2l_sd_trace){.entry=e,.capacity=6,.open=1};
  GO(514,B_READ|B_CLUSTER|B_PAGEIO,2,1024,out);GO(512,B_READ|B_CLUSTER,7,512,out);GO(512,B_READ,9,512,out);GO(514,B_CLUSTER,2,512,in);
  GO(0,B_READ,4,512,out);GO(515,B_READ,0,512,out);GO(512,B_READ,-1,512,out);
  GO(512,ahead,1,512,out);assert(b2l_ra_next(q,1)==&b);b2l_strategy_now(&b,1);
  const struct{char kind;uint32_t block;uint16_t blocks;}want[]={{'p',34,2},{'r',7,1},{'m',9,1},{'w',34,1},{'a',1,1}};
  assert(t->count==5&&!t->lost);for(unsigned i=0;i<5;i++)assert(e[i].kind==want[i].kind&&e[i].block==want[i].block&&e[i].blocks==want[i].blocks);
  GO(512,B_READ,1,512,out);GO(512,B_READ,1,512,out);assert(t->count==6&&t->lost==1);
  t->open=0;GO(512,B_READ,1,512,out);assert(t->count==6&&t->lost==1);*t=(struct b2l_sd_trace){0};}
 /* The report: what is new since the last one, and nothing for nothing. */
 struct b2l_ra_stats last={0},d;unsigned deep;uint64_t longest;
 assert(b2l_ra_delta(q,&last,&d,&deep,&longest)&&d.queued==q->stats.queued&&deep==B2L_RA_DEPTH&&longest);
 assert(!b2l_ra_delta(q,&last,&d,&deep,&longest)&&!d.queued&&!deep&&!longest);
 GO(512,B_READ,0,8192,out);assert(b2l_ra_delta(q,&last,&d,&deep,&longest)&&d.kind[B2L_RA_DEMAND].ops==1&&d.kind[B2L_RA_DEMAND].bytes==8192&&d.size[0]==1&&longest);
 q->enabled=0;boot_rd=NULL;
}
static void run_read_tests(void){
 /* Opt-in whole-block runs: unaligned head and tail still go through scratch. */
 sd_fixture();for(size_t i=0;i<sizeof(image);i++)image[i]=(unsigned char)(i*29+i/512);
 unsigned char *out=malloc(70000+2);assert(out);memset(out,0xa5,70002);size_t done=0;
 sd_read_calls=0;
 assert(!b2l_ufs_read_bytes(&SD->reader,100,70000,out+1,&done)&&done==70000);
 assert(!memcmp(out+1,image+100,70000)&&out[0]==0xa5&&out[70001]==0xa5);
 /* 412-byte head, one full 128-block run, a 7-block run, 468-byte tail. */
 assert(sd_read_calls==4);
 sd_read_calls=0;assert(!b2l_ufs_read_bytes(&SD->reader,512,512,out,&done)&&done==512&&sd_read_calls==1&&sd_last_count==1);
 SD->reader.read_batch_bytes=3*512;sd_read_calls=0;
 assert(!b2l_ufs_read_bytes(&SD->reader,0,4096,out,&done)&&done==4096&&sd_read_calls==3&&!memcmp(out,image,4096));
 assert(b2l_ufs_read_bytes(&SD->reader,255*512,1024,out,&done)==EINVAL&&done==0);
 free(out);
}
int main(void){sd_disk_tests();read_ahead_tests();run_read_tests();auxiliary_view_test();gpt_tests();read_tests();write_view_tests();strategy_tests();write_adapter_tests();signature_tests();userdata_selector_tests();puts("UFS and SD GPT/root selection, write boundaries, RMW, strategy and flush tests passed");return 0;}
'''
    with tempfile.TemporaryDirectory(prefix="b2l-ufs-test-") as td:
        path = Path(td)
        cfile = path / "test.c"
        cfile.write_text(pre + bodies + post)
        binary = path / "test"
        compiler = shlex.split(os.environ.get("CC", "clang"))
        subprocess.run(compiler + ["-std=c11", "-D_DARWIN_C_SOURCE", "-DB2L_UFS_HOST_TEST",
                       "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-g", "-O1",
                       "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                       "-I" + str(dev_root), str(cfile),
                       str(dev_root / "b2l_ufs_core.c"), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
