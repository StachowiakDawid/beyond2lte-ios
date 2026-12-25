#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Compile the actual B2LHIDTouch::frame and b2l_hid_touch_frame from B2LHID.cpp and
check the events that iOS gets for several fingers."""
from pathlib import Path
import re, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
HID = ROOT / 'xnu-overlay/iokit/Kernel/arm/hid'
src = (HID / 'B2LHID.cpp').read_text()
def cut(start, end):
    a = src.index(start); return src[a:src.index(end, a)]
types = (HID / 'IOHIDEventTypes.h').read_text()
masks = ''.join(f'const uint32_t {n}=1u<<{b};\n' for n, b in re.findall(r'(kIOHIDDigitizerEvent(?:Range|Touch|Position|Identity|FromEdgeTip))\s*=\s*1<<(\d+)', types))
assert masks.count('\n') == 5
edge = cut('extern "C" int\nb2l_hid_touch_starts_at_edge(', 'class B2LHIDTouch')
PROGRAM = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>
#include "b2l_tap_wake.h"
#include "b2l_touch.h"
using IOFixed=int32_t;using UInt32=uint32_t;
''' + masks + ''.join(re.findall(r'#define B2L_TOUCH_(?:WIDTH_MM|HEIGHT_MM|EDGE_UM).*\n', src)) + r'''
enum{kIOHIDDigitizerTransducerTypeHand=3,kIOHIDDigitizerTransducerTypeFinger=2,TRUE=1};
enum F{kIOHIDEventFieldDigitizerCollection,kIOHIDEventFieldDigitizerIndex,kIOHIDEventFieldDigitizerIdentity,kIOHIDEventFieldDigitizerTouch,
 kIOHIDEventFieldDigitizerEventMask,kIOHIDEventFieldDigitizerX,kIOHIDEventFieldDigitizerY,kIOHIDEventFieldDigitizerRange,kIOHIDEventFieldDigitizerButtonMask};
static int live;
struct IOHIDEvent{
 int refs=1;std::map<int,int64_t> v;std::vector<IOHIDEvent*> kids;bool range=false;
 IOHIDEvent(){live++;}
 static IOHIDEvent*digitizerEvent(uint64_t,uint32_t,int,bool range,int,IOFixed x,IOFixed y){auto*e=new IOHIDEvent;e->range=range;e->v[kIOHIDEventFieldDigitizerX]=x;e->v[kIOHIDEventFieldDigitizerY]=y;return e;}
 void setIntegerValue(int f,int64_t n){v[f]=n;} void setFixedValue(int f,IOFixed n){v[f]=n;}
 void appendChild(IOHIDEvent*c){c->refs++;kids.push_back(c);}
 void release(){if(!--refs){for(auto*k:kids)k->release();live--;delete this;}}
};
struct Child{int64_t index,identity,touch,mask,x;};struct Got{int64_t x,touch,mask;std::vector<Child> kids;};
static std::vector<Got> got;static std::vector<int> keys;static int off;static unsigned locked;
typedef int IOLock;static void IOLockLock(IOLock*){assert(!locked++);}static void IOLockUnlock(IOLock*){assert(locked--==1);}
static uint64_t mach_absolute_time(){static uint64_t t;return t+=1000000;}
static void absolutetime_to_nanoseconds(uint64_t a,uint64_t*ns){*ns=a;}
static void PE_parse_boot_argn(const char*,void*,size_t){} static void IOLog(const char*,...){} static void IOSleep(int){}
extern "C" int b2l_fb_display_off(void){return off;} extern "C" void b2l_hid_key(int k,int d){keys.push_back(k*2+d);}
extern "C" int b2l_hid_touch_display_y(int y,uint32_t,uint32_t){return y;}
static uint32_t gB2LTouchInset,gB2LTouchPanelRows;
''' + edge + r'''
class B2LHIDTouch{public:
 IOLock*fLock=nullptr;bool fDown[B2L_TOUCH_FINGERS]={},fFromEdge[B2L_TOUCH_FINGERS]={};IOFixed fX[B2L_TOUCH_FINGERS]={},fY[B2L_TOUCH_FINGERS]={};
 void frame(const struct b2l_touch_sample*,unsigned);uint64_t getRegistryEntryID(){return 1;}
 void dispatchEvent(IOHIDEvent*e){assert(!locked);Got g{e->v[kIOHIDEventFieldDigitizerX],e->v[kIOHIDEventFieldDigitizerTouch],e->v[kIOHIDEventFieldDigitizerEventMask],{}};
  assert(e->v[kIOHIDEventFieldDigitizerCollection]==1&&e->v[kIOHIDEventFieldDigitizerRange]==g.touch);
  for(auto*k:e->kids){assert(k->range==(k->v[kIOHIDEventFieldDigitizerTouch]!=0));g.kids.push_back({k->v[kIOHIDEventFieldDigitizerIndex],k->v[kIOHIDEventFieldDigitizerIdentity],k->v[kIOHIDEventFieldDigitizerTouch],k->v[kIOHIDEventFieldDigitizerEventMask],k->v[kIOHIDEventFieldDigitizerX]});}
  got.push_back(g);}
};
static B2LHIDTouch*gB2LTouch;
''' + cut('void\nB2LHIDTouch::frame(', '/* key: 0 power') + src[src.index('extern "C" void\nb2l_hid_touch_frame('):] + r'''
static void send(std::vector<b2l_touch_sample> v){b2l_hid_touch_frame(v.data(),(unsigned)v.size());}
static IOFixed fx(int x){return(IOFixed)(((int64_t)x<<16)/4095);}
int main(){
 B2LHIDTouch t;gB2LTouch=&t;
 const auto begin=kIOHIDDigitizerEventTouch|kIOHIDDigitizerEventRange|kIOHIDDigitizerEventPosition|kIOHIDDigitizerEventIdentity,lift=kIOHIDDigitizerEventTouch|kIOHIDDigitizerEventRange;
 send({{0,true,1000,1000}});assert(got.size()==1&&got[0].kids.size()==1&&got[0].kids[0].mask==begin&&got[0].x==fx(1000)&&got[0].touch==1);
 // The second finger joins: both are children, the first unchanged; the hand is between them.
 send({{1,true,3000,3000}});assert(got.size()==2&&got[1].kids.size()==2);
 assert(got[1].kids[0].touch&&!got[1].kids[0].mask&&got[1].kids[1].index==1&&got[1].kids[1].identity==3&&got[1].kids[1].mask==begin&&got[1].x==(fx(1000)+fx(3000))/2);
 // Both move in one event.
 send({{0,true,1100,1000},{1,true,2900,3000}});assert(got.size()==3&&got[2].kids[0].mask==kIOHIDDigitizerEventPosition&&got[2].kids[1].mask==kIOHIDDigitizerEventPosition&&got[2].kids[1].x==fx(2900));
 // Nothing new, nothing sent.
 send({{0,true,1100,1000},{1,true,2900,3000}});send({{5,false,9,9}});send({{10,true,9,9},{200,true,9,9}});assert(got.size()==3);
 // The first lifts, the second stays; then the hand ends where the last finger left.
 send({{0,false,1100,1000}});assert(got.size()==4&&got[3].kids.size()==2&&!got[3].kids[0].touch&&got[3].kids[0].mask==lift&&got[3].kids[1].touch&&got[3].touch&&got[3].x==fx(2900));
 send({{1,false,2900,3000}});assert(got.size()==5&&got[4].kids.size()==1&&!got[4].touch&&got[4].x==fx(2900)&&got[4].kids[0].mask==lift);
 // Edge marks belong to the finger that began there, until and with its lift.
 got.clear();send({{0,true,2000,4090},{1,true,2000,2000}});send({{0,true,2000,3000},{1,true,2100,2000}});send({{0,false,2000,3000}});send({{0,true,2000,2500}});
 for(int i=0;i<3;i++)assert((got[i].kids[0].mask&kIOHIDDigitizerEventFromEdgeTip)&&!(got[i].kids[1].mask&kIOHIDDigitizerEventFromEdgeTip));
 assert(!(got[3].mask&kIOHIDDigitizerEventFromEdgeTip));send({{0,false,0,0},{1,false,0,0}});assert(!got.back().touch&&got.back().kids.size()==2);
 // Display off: one tap wakes, two fingers do not, and iOS sees neither.
 got.clear();off=1;send({{0,true,2000,2000},{1,true,3000,3000}});send({{0,false,2000,2000},{1,false,3000,3000}});assert(got.empty()&&keys.empty());
 send({{0,true,2000,2000}});send({{0,false,2000,2000}});assert(got.empty()&&(keys==std::vector<int>{7,6}));off=0;
 // At random: a finger's children go down, move and up in order, and the end finds all of them up.
 srand(5);bool down[10]={},seen[10]={};got.clear();
 for(int i=0;i<20000;i++){std::vector<b2l_touch_sample> v;for(int f=0;f<10;f++)if(!(rand()%3)){down[f]=rand()%4!=0;v.push_back({(uint8_t)f,down[f],rand()%4096,rand()%4096});}if(!v.empty())send(v);}
 send([&]{std::vector<b2l_touch_sample> v;for(int f=0;f<10;f++)v.push_back({(uint8_t)f,false,0,0});return v;}());
 for(auto&g:got){bool any=false;unsigned in=0;for(auto&k:g.kids){in|=1u<<k.index;bool turns=(k.mask&kIOHIDDigitizerEventTouch)!=0;assert(turns==(seen[k.index]!=(k.touch!=0)));seen[k.index]=k.touch;any|=seen[k.index];}
  for(int f=0;f<10;f++)assert(!seen[f]||(in&(1u<<f)));assert(any==(g.touch!=0));}
 for(bool s:seen)assert(!s);
 assert(!live);puts("multitouch: pinch, staggered lifts, edge marks, taps with the display off, random contacts PASS");
}
'''
with tempfile.TemporaryDirectory() as td:
    d = Path(td); (d / 't.cpp').write_text(PROGRAM)
    subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', str(HID), str(d / 't.cpp'), '-o', str(d / 't')], check=True)
    subprocess.run([str(d / 't')], check=True)
