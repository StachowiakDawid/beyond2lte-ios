#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Showing a surface without copying it: b2l_scanout.h and the flip, settle,
copy and blanking code of B2LFramebuffer.cpp against a simulated display that
takes new addresses at a frame start, only if the global bit was set too."""
from pathlib import Path
import subprocess, tempfile
root = Path(__file__).resolve().parents[1]
s = (root / 'xnu-overlay/iokit/Kernel/arm/B2LFramebuffer.cpp').read_text()


def cut(begin, end):
    a = s.index(begin)
    return s[a:s.index(end, a + len(begin))]


members = cut('	struct b2l_scanout fOut;\n', '	bool start(IOService *provider)')
panic = s[s.index('static void\nb2l_fb_panic(void)'):]
panic = panic[:panic.index('\n}\n') + 3]
flip = cut('/* Wait until the display reads what it was last given;', '/* Copy the queued layers into the panel, then release them and go idle. */')
copy = cut('/* Copy the queued layers into the panel, then release them and go idle. */', '/* Queue each enabled layer')
power = s[s.index('bool\nAppleCLCD::displayPower('):]
power = power[:power.index('\n}\n') + 3]

code = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include "B2LBlit.h"
#include "b2l_scanout.h"
#define B2L_FB_LAYERS 4
#define B2L_FB_FORMAT_BGRA 0x42475241
#define THREAD_UNINT 0
#define FALSE 0
#define NSEC_PER_SEC 1000000000ull
#define NSEC_PER_MSEC 1000000ull
typedef uint64_t addr64_t;
/* The panel: 16 pixels a row, 2 rows beside the camera, 6 rows for iOS. A
 * surface's rows are 32 pixels long. Memory is simulated at 0x10000 up. */
enum { W=16, H=6, INSET=2, ROWS=H+INSET, PROW=64, SROW=128, LEAD=4096 };
alignas(64) static uint8_t ram[0x20000];
enum { PANEL=0x1000, BLOCK0=0x4000 };
static uint32_t decon[0x2000/4], dma[0x2000/4];
static bool follows=true;       /* the display takes what it is given */
static unsigned frames,sleeps,flushes,logs;static uint64_t now;
static uint8_t seen[ROWS][W*4];  /* what the panel showed at its last frame */
static void frame(){
 ++frames;
 /* DECON's own rule, not the header's constant: global bit 31 and window 5's bit. */
 if((decon[0x60/4]&0x80000020u)==0x80000020u&&follows){
  dma[B2L_SCANOUT_BASE_NOW]=dma[B2L_SCANOUT_BASE];dma[0x1810/4]=dma[B2L_SCANOUT_SRC];decon[B2L_SCANOUT_REQ]=0;
 }
 uint32_t base=dma[B2L_SCANOUT_BASE_NOW],px=dma[0x1810/4]&0xffff;
 for(unsigned y=0;y<ROWS;++y)memcpy(seen[y],ram+base+y*px*4,W*4);
}
static uint64_t mach_absolute_time(){return now+=1000;}
static void absolutetime_to_nanoseconds(uint64_t t,uint64_t *ns){*ns=t;}
static void IOSleepWithLeeway(unsigned ms,unsigned){++sleeps;now+=ms*NSEC_PER_MSEC;if(sleeps%8==0)frame();}
static void b2l_diag_record(const char*,...){++logs;}
enum{B2L_RET_DISPLAY};static void b2l_ret_enter(unsigned,unsigned long long){}static void b2l_ret_leave(unsigned){}
static void IOLog(const char*,...){}
static void flush_dcache64(addr64_t,unsigned n,int){assert(n==SROW*H);++flushes;}
struct IOLock{bool held=false;};
static void IOLockLock(IOLock*l){assert(!l->held);l->held=true;}
static void IOLockUnlock(IOLock*l){assert(l->held);l->held=false;}
static void IOLockWakeup(IOLock*,void*,bool){}
static void IOLockSleep(IOLock*,void*,int){assert(!"nothing is queued here");}
static bool PE_parse_boot_argn(const char*,void*,int){return false;}
static void b2l_early_gui_present(){}
struct Memory{uint64_t length;uint64_t getLength(){return length;}};
struct B2LSurface{
 uint32_t width=W,height=H,bytesPerRow=SROW,offset=0,pixelFormat=B2L_FB_FORMAT_BGRA,allocSize=SROW*H;
 uint32_t bytesPerElement=4,elementWidth=1,elementHeight=1,seed=1,id=0;
 Memory backing{SROW*H};Memory*memory=&backing;int refs=1;
 int block=0;uint32_t scanoutBase=0;bool displayClean=false;uint32_t displaySeed=0;volatile uint32_t leaving=0;
 uint8_t*px=nullptr;uintptr_t kernelAddress(){return(uintptr_t)px;}
 void retain(){++refs;}void release(){assert(refs>1);--refs;}
};
static uint32_t b2l_surface_current_seed(B2LSurface*s){return s->seed;}
static unsigned gpuWaits;static bool b2l_surface_gpu_wait(B2LSurface*,uint32_t){++gpuWaits;return true;}
static B2LSurface*volatile b2l_fb_leaving;
class AppleCLCD{
 public:
 uintptr_t fPixels,fPanelPixels;uint32_t fTopInset=INSET,fWidth=W,fHeight=H,fRowBytes=PROW;
 IOLock lock1,lock2;IOLock*fLock=&lock1;bool fConsolePaused=true;
 uint32_t fPerfCopies=0,fPerfFull=0,fPerfWaits=0,fCopyLogs=64,fFrames=0;
 uint64_t fPerfPixels=0,fPerfTicks=0,fPerfMaxTicks=0,fPerfWritten=0,fPerfWaitTicks=0;
 struct Layer{B2LSurface*s;int32_t sx,sy,dx,dy,w,h;};
 struct Job{uint32_t count;Layer layer[B2L_FB_LAYERS];};
 Job fJob{};bool fBusy=false;uint8_t*fShadow=nullptr;bool fShadowValid=false;
 bool fDark=false;uint8_t*fDarkRow=nullptr;uint32_t fPowerLogs=0;
 volatile uint32_t*fDecon=decon,*fDma=dma;
 void runCopy(void);bool displayPower(bool on);void waitIdle(void){}
 void swapWaitLocked(void){}
''' + members + r'''
};
static AppleCLCD*gB2LFB;
''' + panic + flip + copy + power + r'''
static AppleCLCD*fb;static uint8_t shadow[PROW*H],black[PROW];
static B2LSurface sf[5];
static void fill(B2LSurface&s,unsigned v){for(unsigned y=0;y<H;++y)for(unsigned x=0;x<W;++x){uint32_t c=0xff000000|v<<16|y<<8|x;memcpy(s.px+y*SROW+x*4,&c,4);}}
static bool shows(B2LSurface&s){for(unsigned y=0;y<H;++y)if(memcmp(seen[y+INSET],s.px+y*SROW,W*4))return false;return true;}
static void blackAbove(){for(unsigned y=0;y<INSET;++y)assert(!memcmp(seen[y],black,W*4));}
static void present(B2LSurface&s,int w=W,int h=H,int dx=0,int dy=0){s.retain();fb->fJob.count=1;fb->fJob.layer[0]={&s,0,0,dx,dy,w,h};fb->fBusy=true;fb->runCopy();assert(!fb->fBusy);}
static void boot(bool good=true){
 delete fb;fb=new AppleCLCD();gB2LFB=fb;b2l_fb_leaving=nullptr;follows=true;
 memset(ram,0,sizeof(ram));memset(decon,0,sizeof(decon));memset(dma,0,sizeof(dma));memset(shadow,0,sizeof(shadow));
 for(unsigned i=0;i<W;++i){uint32_t c=0xff000000;memcpy(black+i*4,&c,4);}
 for(unsigned y=0;y<ROWS;++y)memcpy(ram+PANEL+y*PROW,black,PROW);
 decon[B2L_SCANOUT_WIN5]=0x102;dma[B2L_SCANOUT_SRC]=ROWS<<16|W;dma[0x1810/4]=ROWS<<16|W;
 dma[B2L_SCANOUT_BASE]=dma[B2L_SCANOUT_BASE_NOW]=good?PANEL:PANEL+64;
 fb->fPanelPixels=(uintptr_t)ram+PANEL;fb->fPixels=fb->fPanelPixels+INSET*PROW;
 fb->fOut.decon=decon;fb->fOut.dma=dma;fb->fOut.panel=PANEL;fb->fOut.panel_px=W;fb->fOut.rows=ROWS;fb->fOut.want=0;
 fb->fFlipLock=&fb->lock2;fb->fScanout=true;fb->fShadow=shadow;fb->fDarkRow=black;
 fb->fChecked=fb->fPending=fb->fFlipped=false;fb->fShown=nullptr;
 fb->fPerfFlips=fb->fPerfFallbacks=fb->fFlipLogs=0;fb->fPerfFlipTicks=fb->fPerfCleanTicks=fb->fPerfTakeTicks=0;
 for(unsigned i=0;i<5;++i){
  sf[i]=B2LSurface();sf[i].id=i+1;
  uint32_t at=BLOCK0+i*0x4000;for(unsigned n=0;n<LEAD;n+=4)memcpy(ram+at+n,black,4);
  sf[i].px=ram+at+LEAD;sf[i].memory=&sf[i].backing;fill(sf[i],i+1);
  if(i<3){sf[i].block=i+1;sf[i].scanoutBase=b2l_scanout_base(at+LEAD,SROW,H,INSET,LEAD);assert(sf[i].scanoutBase==at+LEAD-INSET*SROW);}
 }
 frame();
}
static void idle(){assert(!fb->lock1.held&&!fb->lock2.held);}
int main(){
 /* Addresses the display cannot be given. */
 assert(!b2l_scanout_base(0x10000,SROW,H,INSET,SROW)&&!b2l_scanout_base(0x10020,SROW,H,INSET,LEAD));
 assert(!b2l_scanout_base(0xffffff00ull,SROW,H,INSET,LEAD)&&!b2l_scanout_base(0x100010000ull,SROW,H,INSET,LEAD));
 assert(!b2l_scanout_base(0,SROW,H,INSET,LEAD)&&!b2l_scanout_base(0x10000,SROW+4,H,INSET,LEAD));

 /* Pictures one after another: nothing is copied, and each is what the panel shows. */
 boot();
 for(unsigned n=0;n<30;++n){
  B2LSurface&s=sf[n%3];
  /* Whoever draws in it waits first; then the display must not read it. */
  b2l_fb_let_go(&s);assert(!s.leaving&&dma[B2L_SCANOUT_BASE_NOW]!=s.scanoutBase);
  fill(s,100+n);++s.seed;
  present(s);idle();assert(fb->fFlipped&&fb->fShown==&s&&fb->fPerfFlips==n+1);
  if(n%2)frame();
  if(n%2){assert(shows(s));blackAbove();}
 }
 assert(fb->fPerfCopies==0&&fb->fPerfWritten==0&&flushes==30&&gpuWaits>=30);
 /* References: the one on screen, and the one leaving until it has left. */
 frame();b2l_fb_let_go(&sf[1]);b2l_fb_let_go(&sf[0]);b2l_fb_let_go(&sf[2]);
 assert(sf[2].refs==2&&sf[0].refs==1&&sf[1].refs==1&&b2l_fb_leaving==nullptr);
 /* The same picture again changes nothing; an unchanged seed cleans nothing. */
 unsigned f=flushes;present(sf[2]);assert(!fb->fPending&&flushes==f&&sf[2].refs==2);

 /* A frame the display cannot take: the panel is changed over only when the
  * whole picture is in its memory, so no frame shows anything else. */
 fill(sf[3],200);present(sf[3],4,2,4,1);
 assert(!fb->fFlipped&&fb->fPending&&fb->fPerfFallbacks==1);
 uint8_t want[H][W*4];for(unsigned y=0;y<H;++y)memcpy(want[y],sf[2].px+y*SROW,W*4);
 for(unsigned y=0;y<2;++y)memcpy(want[y+1]+16,sf[3].px+y*SROW,16);
 frame();for(unsigned y=0;y<H;++y)assert(!memcmp(seen[y+INSET],want[y],W*4)&&!memcmp(shadow+y*PROW,want[y],W*4));
 blackAbove();
 present(sf[4]);frame();assert(shows(sf[4]));      /* no block: copied */
 present(sf[0]);frame();assert(fb->fFlipped&&shows(sf[0]));

 /* Off and on while the display reads a surface. */
 assert(fb->displayPower(false)&&fb->fDark&&!fb->fFlipped);frame();
 for(unsigned y=0;y<ROWS;++y)assert(!memcmp(seen[y],black,W*4));
 assert(fb->displayPower(true)&&!fb->fDark);frame();assert(shows(sf[0]));
 present(sf[1]);frame();assert(fb->fFlipped&&shows(sf[1]));
 assert(fb->displayPower(false));present(sf[2]);frame();assert(!fb->fFlipped&&!memcmp(seen[INSET],black,W*4));
 assert(fb->displayPower(true));frame();assert(shows(sf[2]));

 /* A panic draws in the panel memory: the display reads it from the next frame. */
 present(sf[1]);frame();assert(shows(sf[1]));
 memset(ram+PANEL,0x5a,PROW);b2l_fb_panic();frame();assert(seen[0][0]==0x5a);

 /* The display does not follow (as in build 0148): say so, and copy for good. */
 boot();present(sf[0]);frame();follows=false;present(sf[1]);
 unsigned l=logs;uint64_t t=now;present(sf[2]);
 assert(!fb->fScanout&&!fb->fFlipped&&logs>l&&now-t<300*NSEC_PER_MSEC&&b2l_fb_leaving!=&sf[2]);idle();
 follows=true;frame();assert(shows(sf[2]));
 present(sf[0]);frame();assert(shows(sf[0])&&!fb->fFlipped&&sf[0].refs==1&&sf[1].refs<=2);

 /* A display set up differently is left alone. */
 boot(false);uint32_t before=dma[B2L_SCANOUT_BASE];present(sf[0]);
 assert(!fb->fScanout&&dma[B2L_SCANOUT_BASE]==before&&!decon[B2L_SCANOUT_REQ]);

 /* Any order of frames, sizes, sleeps and refreshes. */
 srand(11);boot();
 for(unsigned n=0;n<20000;++n){
  unsigned k=rand()%5;B2LSurface&s=sf[k];
  if(fb->fShown!=&s){b2l_fb_let_go(&s);assert(!(fb->fFlipped&&dma[B2L_SCANOUT_BASE_NOW]==s.scanoutBase&&s.block));fill(s,rand()%250);++s.seed;}
  present(s);idle();
  if(rand()%3==0){frame();if(!fb->fDark)assert(shows(s));}
  if(rand()%50==0)assert(fb->displayPower(fb->fDark));
  int refs=0;for(auto&x:sf)refs+=x.refs-1;assert(refs==(fb->fShown!=nullptr)+(b2l_fb_leaving!=nullptr));
 }
 assert(fb->fScanout&&fb->fPerfFlips>5000);
 delete fb;
}
'''
use = r'''
#include <cassert>
#include <cstdlib>
#include <thread>
#include "b2l_surface_use.h"
int main(){
 volatile int32_t page[2]={0,0};b2l_surface_use a{},b{};
 assert(b2l_surface_use_change(&a,page,0,1)&&page[0]==1&&page[1]==0);
 assert(b2l_surface_use_change(&b,page,0,1)&&page[0]==2);
 assert(b2l_surface_use_change(&a,page,0,-1)&&page[0]==1);
 assert(!b2l_surface_use_change(&a,page,2,1)&&!b2l_surface_use_change(&a,page,~0ull,1));
 /* "Last" overtakes "first": free again afterwards. */
 b2l_surface_use_change(&a,page,1,-1);b2l_surface_use_change(&a,page,1,1);assert(page[1]==0);
 /* A process that dies takes its counts along, and only those. */
 b2l_surface_use_change(&a,page,1,1);b2l_surface_use_drop(&a,page);assert(page[0]==1&&page[1]==0);
 b2l_surface_use_drop(&a,page);b2l_surface_use_drop(&b,page);assert(page[0]==0);
 /* Processes at the same time. */
 std::thread t[4];for(auto&x:t)x=std::thread([&]{b2l_surface_use u{};for(int i=0;i<100000;++i)b2l_surface_use_change(&u,page,i&1,(i&2)?-1:1);b2l_surface_use_change(&u,page,0,1);b2l_surface_use_drop(&u,page);});
 for(auto&x:t)x.join();assert(page[0]==0&&page[1]==0);
}
'''
with tempfile.TemporaryDirectory(prefix='b2l-scanout-') as tmp:
    tmp = Path(tmp)
    for name, text in (('scanout', code), ('use', use)):
        src = tmp / f'{name}.cpp'
        src.write_text(text)
        subprocess.run(['clang++', '-std=c++17', '-g', '-O1', '-Wall', '-Wextra', '-fsanitize=address,undefined',
                        '-fno-omit-frame-pointer', '-I', str(root / 'xnu-overlay/iokit/Kernel/arm'), str(src), '-o',
                        str(tmp / name)], check=True)
        subprocess.run([str(tmp / name)], check=True)
print('PASS: scanout from surfaces against a simulated display: flips, waits, fallback without flicker, blanking, panic, '
      'a display that does not follow; surface use counts (ASan/UBSan)')
