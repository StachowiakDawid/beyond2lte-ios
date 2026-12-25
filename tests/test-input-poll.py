#!/usr/bin/env python3
"""Run the actual B2LInput::poll body with a scripted sec_ts bus and real parser."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1];arm=root/'xnu-overlay/iokit/Kernel/arm'
s=(arm/'B2LInput.cpp').read_text();body=s[s.index('void B2LInput::flushFrame('):s.index('void B2LInput::stop(')]
pre=r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>
#include <array>
#include <tuple>
#include <algorithm>
#include <cstdarg>
extern "C" {
#include "B2LSecTsParser.h"
}
#include "hid/b2l_touch.h"
struct OSObject{};
struct IOTimerEventSource{unsigned ms=0;void setTimeoutMS(unsigned n){ms=n;}};
static uint64_t tick=1;
static std::vector<std::tuple<int,int,int,int>> delivered;
static std::vector<unsigned> frames;
void b2l_hid_key(int,int){}
void b2l_power_request_recovery(const char*){assert(!"no volume keys here");}
extern "C" void b2l_hid_touch_frame(const b2l_touch_sample*s,unsigned n){
 assert(n&&n<=B2L_TOUCH_FINGERS);unsigned seen=0;frames.push_back(n);
 for(unsigned i=0;i<n;i++){assert(!(seen&(1u<<s[i].finger)));seen|=1u<<s[i].finger;delivered.emplace_back(s[i].finger,s[i].down,s[i].x,s[i].y);}
}
void IOLog(const char*,...){}
void b2l_diag_record(const char*,...){}
using Event=std::array<uint8_t,8>;
struct Read{uint8_t cmd;std::vector<uint8_t> bytes;bool ok;};
static Event event(unsigned action,unsigned x,unsigned y,unsigned remaining,unsigned id=1){
 Event e={};e[0]=(action<<6)|(id<<2);e[1]=x>>4;e[2]=y>>4;e[3]=((x&15)<<4)|(y&15);e[6]=1;e[7]=remaining;return e;
}
class B2LInput:public OSObject{
public:
 alignas(uint32_t) uint8_t backing[128]={};uint8_t*gpio=backing;
 bool stable[4]={},candidate[4]={},touch=true;
 unsigned debounce[4]={},failures=0,keyLogs=0;
 B2L_SEC_TS_POINTER contacts[B2L_SEC_TS_CONTACTS]={};b2l_touch_sample frame[B2L_SEC_TS_CONTACTS]={};
 unsigned frameCount=0,maxContacts=0;uint32_t suspect=0;uint64_t suspectSinceUS=0;
 void flushFrame();void deliver(unsigned);void record(const uint8_t*);void lift(uint32_t);uint32_t activeContacts();
 uint64_t pollCount=0,eventCount=0,updateCount=0,bulkCount=0,transferFailures=0;
 uint64_t chordStart=0,lastPollStart=0,lastDiagnostic=0,maxPollGapUS=0,maxPollWorkUS=0;
 unsigned maxPending=0,quiesced=0;
 unsigned initAttempts=0,initCalls=0;bool initPending=false;uint64_t nextInitUS=0;
 uint64_t transferTimeUS=0,maxTransferUS=0;
 std::vector<Read> script;size_t next=0;
 B2LInput(){memset(backing,0xff,sizeof(backing));}
 static uint64_t uptimeUS(){return tick++;}
 void quiesce(){quiesced++;}
 bool command(uint8_t cmd,uint8_t*out,unsigned n){
  assert(n&&n<=256&&next<script.size());const auto&r=script[next++];assert(r.cmd==cmd&&r.bytes.size()==n);
  if(r.ok)memcpy(out,r.bytes.data(),n);return r.ok;
 }
 void add(uint8_t cmd,const std::vector<Event>&events,bool ok=true){
  Read r={cmd,{},ok};for(auto&e:events)r.bytes.insert(r.bytes.end(),e.begin(),e.end());script.push_back(r);
 }
 void initializeTouch(){assert(initPending&&uptimeUS()>=nextInitUS);++initCalls;++initAttempts;initPending=false;touch=true;}
 static void poll(OSObject*,IOTimerEventSource*);
};
'''
post=r'''
int main(){
 IOTimerEventSource timer;
 {B2LInput s;s.add(0x60,{Event{}});B2LInput::poll(&s,&timer);assert(s.next==1&&!s.eventCount&&timer.ms==20);}
 // Deferred retry runs after its deadline and preserves the GPIO/poll cadence.
 {B2LInput s;s.touch=false;s.initPending=true;s.nextInitUS=tick+1000000;
  B2LInput::poll(&s,&timer);assert(!s.initCalls&&s.initPending&&timer.ms==20);
  tick=s.nextInitUS;s.add(0x60,{Event{}});B2LInput::poll(&s,&timer);
  assert(s.initCalls==1&&s.touch&&!s.initPending&&s.next==1&&timer.ms==20);
 }
 // Preserve a press, 30 moves and release in chronological order using 2 bus commands.
 {B2LInput s;delivered.clear();std::vector<Event> bulk;
  s.add(0x60,{event(1,100,200,31)});
  for(unsigned i=0;i<30;i++)bulk.push_back(event(2,101+i,201+i,30-i));
  bulk.push_back(event(3,140,240,0));s.add(0x61,bulk);
  B2LInput::poll(&s,&timer);assert(s.next==2&&s.eventCount==32&&s.updateCount==32&&s.bulkCount==1);
  assert(delivered.size()==32&&std::get<1>(delivered.front())==1&&std::get<1>(delivered.back())==0);
  assert(std::get<2>(delivered[1])==101&&std::get<2>(delivered[30])==130&&!s.contacts[0].Active);
 }
 // 63 remaining is legitimate backlog: bounded 248-byte bulk, no clear/reset/drop.
 {B2LInput s;delivered.clear();std::vector<Event> bulk(31,event(2,150,250,32));
  s.add(0x60,{event(1,100,200,63)});s.add(0x61,bulk);
  B2LInput::poll(&s,&timer);assert(s.eventCount==32&&s.maxPending==63&&s.touch&&!s.failures);
  s.add(0x60,{event(3,150,250,0)});B2LInput::poll(&s,&timer);assert(!s.contacts[0].Active&&s.eventCount==33);
 }
 // First event survives a failed bulk read. No uninitialized bulk bytes dispatched.
 {B2LInput s;delivered.clear();s.add(0x60,{event(1,10,20,1)});s.add(0x61,{event(3,10,20,0)},false);
  B2LInput::poll(&s,&timer);assert(delivered.size()==1&&s.contacts[0].Active&&s.failures==1&&s.transferFailures==1);
  s.add(0x60,{event(3,10,20,0)});B2LInput::poll(&s,&timer);assert(delivered.size()==2&&!s.contacts[0].Active&&!s.failures);
 }
 // Existing three-consecutive-failure cutoff releases contact once, leaves GPIO alive.
 {B2LInput s;delivered.clear();s.add(0x60,{event(1,10,20,0)});B2LInput::poll(&s,&timer);
  for(unsigned i=0;i<3;i++){s.add(0x60,{Event{}},false);B2LInput::poll(&s,&timer);}
  assert(!s.touch&&s.transferFailures==3&&s.quiesced==1&&delivered.size()==2&&std::get<1>(delivered.back())==0);
  B2LInput::poll(&s,&timer);assert(s.next==4&&timer.ms==20&&!s.initCalls);
  // A second later the controller is started afresh and the next press counts.
  assert(s.initPending&&!s.initAttempts&&!s.failures&&!s.contacts[0].Active);
  tick=s.nextInitUS;s.add(0x60,{event(1,30,40,0)});B2LInput::poll(&s,&timer);
  assert(s.initCalls==1&&s.touch&&s.contacts[0].Active&&delivered.size()==3&&std::get<1>(delivered.back())==1);
 }
#define IS(i,f,d,x) (std::get<0>(delivered[i])==f&&std::get<1>(delivered[i])==d&&std::get<2>(delivered[i])==x)
 // A pinch: each scan's two records become one frame; each finger keeps its order.
 {B2LInput s;delivered.clear();frames.clear();
  s.add(0x60,{event(1,100,100,6)});
  s.add(0x61,{event(1,900,900,5,2),event(2,110,110,4),event(2,890,890,3,2),event(2,120,120,2),event(3,880,880,1,2),event(3,120,120,0)});
  B2LInput::poll(&s,&timer);
  assert((frames==std::vector<unsigned>{2,2,2,1})&&delivered.size()==7&&!s.activeContacts()&&s.maxContacts==2);
  assert(IS(0,0,1,100)&&IS(1,1,1,900)&&IS(2,0,1,110)&&IS(3,1,1,890)&&IS(4,0,1,120)&&IS(5,1,0,880)&&IS(6,0,0,120));
 }
 // The first finger lifts and comes back under its old ID while the second stays.
 {B2LInput s;delivered.clear();
  s.add(0x60,{event(1,10,10,4)});s.add(0x61,{event(1,20,20,3,2),event(3,10,10,2),event(2,21,21,1,2),event(1,30,30,0)});
  B2LInput::poll(&s,&timer);assert(s.activeContacts()==3&&IS(2,0,0,10)&&IS(3,1,1,21)&&IS(4,0,1,30));
 }
 // Ten contacts; IDs beyond, ID 0, other events and palms make none.
 {B2LInput s;delivered.clear();std::vector<Event> bulk;for(unsigned id=2;id<=10;id++)bulk.push_back(event(1,id,id,0,id));
  bulk.push_back(event(1,1,1,0,11));bulk.push_back(event(1,1,1,0,15));bulk.push_back(event(1,1,1,0,0));
  Event status={};status[0]=(1<<6)|(3<<2)|1;bulk.push_back(status);
  s.add(0x60,{event(1,1,1,(unsigned)bulk.size())});s.add(0x61,bulk);B2LInput::poll(&s,&timer);
  assert(s.activeContacts()==0x3ff&&delivered.size()==10&&s.maxContacts==10);
  B2LInput q;delivered.clear();Event palm=event(1,5,5,0);palm[6]|=1<<6;palm[7]|=1<<6;/* type 5 */
  q.add(0x60,{palm});B2LInput::poll(&q,&timer);assert(!q.activeContacts()&&delivered.empty());
  // The palm turns into a finger: its next move begins the contact.
  q.add(0x60,{event(2,6,6,0)});B2LInput::poll(&q,&timer);assert(q.activeContacts()==1&&delivered.size()==1&&IS(0,0,1,6));
 }
 // A lift lost with a failed read: the silent finger goes up after 500 ms, the moving one stays.
 {B2LInput s;delivered.clear();s.add(0x60,{event(1,10,10,1)});s.add(0x61,{event(1,20,20,0,2)});B2LInput::poll(&s,&timer);
  s.add(0x60,{Event{}},false);B2LInput::poll(&s,&timer);assert(s.suspect==3&&delivered.size()==2);
  s.add(0x60,{event(2,11,11,0)});B2LInput::poll(&s,&timer);assert(s.suspect==2&&s.activeContacts()==3);
  s.add(0x60,{Event{}});B2LInput::poll(&s,&timer);assert(s.activeContacts()==3);
  tick=s.suspectSinceUS+500000;s.add(0x60,{Event{}});B2LInput::poll(&s,&timer);
  assert(s.activeContacts()==1&&!s.suspect&&delivered.size()==4&&IS(3,1,0,20));
  // It was only held still after all: moving puts it down again.
  s.add(0x60,{event(2,25,25,0,2)});B2LInput::poll(&s,&timer);assert(s.activeContacts()==3&&IS(4,1,1,25));
  // Without a failure a finger may be still for as long as it likes.
  tick+=60000000;s.add(0x60,{Event{}});B2LInput::poll(&s,&timer);assert(s.activeContacts()==3);
 }
 // A press of a finger that is down: iOS hears the lost lift first.
 {B2LInput s;delivered.clear();s.add(0x60,{event(1,10,10,0)});B2LInput::poll(&s,&timer);
  s.add(0x60,{event(1,500,500,0)});B2LInput::poll(&s,&timer);assert(delivered.size()==3&&IS(1,0,0,10)&&IS(2,0,1,500));
 }
 // The three-failure cutoff lifts every finger, in one frame.
 {B2LInput s;delivered.clear();frames.clear();s.add(0x60,{event(1,10,10,1)});s.add(0x61,{event(1,20,20,0,2)});B2LInput::poll(&s,&timer);
  for(unsigned i=0;i<3;i++){s.add(0x60,{Event{}},false);B2LInput::poll(&s,&timer);}
  assert(!s.touch&&!s.activeContacts()&&!s.suspect&&(frames==std::vector<unsigned>{2,2})&&IS(2,0,0,10)&&IS(3,1,0,20));
 }
 // Diagnostics expose scheduling gaps without changing GPIO debounce cadence.
 {B2LInput s;s.add(0x60,{Event{}});B2LInput::poll(&s,&timer);tick+=75000;
  s.add(0x60,{Event{}});B2LInput::poll(&s,&timer);assert(s.maxPollGapUS>=75000&&s.maxPollWorkUS&&timer.ms==20);}
}
'''
with tempfile.TemporaryDirectory(prefix='b2l-input-poll-') as td:
 p=Path(td);(p/'test.cpp').write_text(pre+body+post)
 subprocess.run(['clang','-std=c11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I',str(arm),'-c',str(arm/'B2LSecTsParser.c'),'-o',str(p/'parser.o')],check=True)
 subprocess.run(['clang++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I',str(arm),str(p/'test.cpp'),str(p/'parser.o'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
print('actual poll + real parser: FIFO ordering, 32-record bound, 63 backlog, partial failure, cutoff, timing, pinch, ten contacts, lost lift and press PASS')
