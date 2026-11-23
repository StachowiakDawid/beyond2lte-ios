#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Read the B2L persistent console and decode it; never write a device.

Without --raw: the SYSTEM log tail, from rooted recovery over adb (--serial).
With --raw PATH: the microSD b2llog partition, either its block device (run on
the phone under Linux, e.g. --raw /dev/disk/by-partlabel/b2llog) or a copy of
it in a file. One 16 MiB region per boot; all boots found are decoded, oldest
first. b2l-log-region.py has to sit next to this file.
"""
import argparse,importlib.util,json,os,re,shlex,struct,subprocess,sys,zlib
from pathlib import Path
REGION=16*1024*1024
PAGE=4096
SD_MAGIC=b'B2LSDLG1'
SD_SLOTS_OFFSET=1024*1024
SD_MAX_SLOTS=64

def region_tool():
 spec=importlib.util.spec_from_file_location('b2l_log_region',Path(__file__).resolve().with_name('b2l-log-region.py'))
 module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module);return module

def sd_slots(size):
 if size<SD_SLOTS_OFFSET+REGION or size%PAGE:return 0
 return min((size-SD_SLOTS_OFFSET)//REGION,SD_MAX_SLOTS)

def sd_super(q,size):
 """Boot number of a valid superblock of a partition of this size, else None."""
 if len(q)!=PAGE or q[:8]!=SD_MAGIC:return None
 ver,hbytes,psize,slots,slot,offset,boot,crc,zero,sbytes=struct.unpack_from('<IIQIIQQIIQ',q,8)
 body=bytearray(q);body[48:52]=bytes(4)
 if (ver,hbytes,psize,slots,offset,zero,sbytes)!=(1,PAGE,size,sd_slots(size),SD_SLOTS_OFFSET,0,REGION):return None
 if crc!=zlib.crc32(body)&0xffffffff or any(q[64:]) or not boot or slot!=(boot-1)%slots:return None
 return boot

def decode_sd(f,size):
 """All boots in an open b2llog partition/image: (summary, [(entry, text)]) oldest first."""
 slots=sd_slots(size)
 if not slots:raise ValueError('not a b2llog partition: %d bytes'%size)
 tool=region_tool();boots=[]
 for i in range(2):
  f.seek(i*PAGE);boots.append(sd_super(f.read(PAGE),size))
 current=max((b for b in boots if b),default=None);found=[]
 for slot in range(slots):
  decoded=tool.decode_region(f,SD_SLOTS_OFFSET+slot*REGION)
  if decoded is None:continue
  entry,text=decoded
  # The region epoch is 2n+1 once boot n started logging, 2n if it only took the slot.
  entry=dict(entry,boot=entry['epoch']//2,slot=slot,logging=bool(entry['epoch']&1))
  found.append((entry,text))
 found.sort(key=lambda x:x[0]['boot'])
 return {'partition_bytes':size,'slots':slots,'superblocks':boots,'current_boot':current,
         'boots':[e for e,_ in found]},found

def read_raw(a,p):
 # O_RDONLY only: nothing in this path can modify the partition.
 fd=os.open(a.raw,os.O_RDONLY)
 with os.fdopen(fd,'rb') as f:
  size=f.seek(0,os.SEEK_END)
  try:summary,found=decode_sd(f,size)
  except ValueError as e:p.error(str(e))
 summary['device_writes']=False
 if summary['current_boot'] is None:print('warning: no valid b2llog superblock; slots decoded on their own',file=sys.stderr)
 if a.boot=='last':chosen=found[-1:]
 elif a.boot=='all':chosen=found
 else:
  chosen=[x for x in found if x[0]['boot']==int(a.boot)]
  if not chosen:p.error('boot %s is not in the log; see --list'%a.boot)
 if not a.list:
  text=bytearray()
  for entry,body in chosen:
   text+=('===== B2L boot %d (slot %d, %d bytes) =====\n'%(entry['boot'],entry['slot'],len(body))).encode()
   text+=body
   if body and not body.endswith(b'\n'):text+=b'\n'
  if a.output:
   a.output.parent.mkdir(parents=True,exist_ok=True)
   try:
    with a.output.open('xb') as out:out.write(text)
   except FileExistsError:p.error('output already exists; choose a new path')
  else:sys.stdout.buffer.write(text);sys.stdout.buffer.flush()
 print(json.dumps(summary),file=sys.stdout if a.list or a.output else sys.stderr)

def main():
 p=argparse.ArgumentParser(description=__doc__,formatter_class=argparse.RawDescriptionHelpFormatter)
 p.add_argument('--serial');p.add_argument('--output',type=Path);p.add_argument('--adb',default='adb')
 p.add_argument('--raw',help='b2llog partition device or image file (read-only)')
 p.add_argument('--boot',default='all',help='with --raw: all (default), last, or a boot number')
 p.add_argument('--list',action='store_true',help='with --raw: only list the boots found, as JSON')
 a=p.parse_args()
 if a.raw:
  if a.serial:p.error('--raw reads a local path; --serial does not apply')
  if a.boot not in('all','last') and not a.boot.isdigit():p.error('--boot takes all, last or a number')
  return read_raw(a,p)
 if not a.serial or not a.output:p.error('--serial and --output are required without --raw')
 adb=[a.adb,'-s',a.serial]
 def shell(command):return subprocess.check_output(adb+['shell','-T',command],text=True).strip()
 if subprocess.check_output(adb+['get-state'],text=True).strip()!='recovery':p.error('device must be in recovery')
 if shell('getprop ro.product.device')!='beyond2lte' or shell('id -u')!='0':p.error('expected rooted beyond2lte recovery')
 dev=shell('readlink -f /dev/block/by-name/system')
 if not re.fullmatch(r'/dev/block/sd[a-z][0-9]+',dev):p.error('unexpected SYSTEM block path')
 size=int(shell('blockdev --getsize64 '+shlex.quote(dev)))
 if size<=REGION+1024*1024 or size%4096:p.error('invalid SYSTEM geometry')
 raw=a.output.with_suffix('.region.bin')
 if a.output.exists() or raw.exists():p.error('output already exists; choose a new path')
 a.output.parent.mkdir(parents=True,exist_ok=True)
 command=f'dd if={shlex.quote(dev)} bs=4096 skip={(size-REGION)//4096} count={REGION//4096} 2>/dev/null'
 data=subprocess.check_output(adb+['exec-out','sh','-c',command])
 if len(data)!=REGION:p.error('short recovery read')
 with raw.open('xb') as f:f.write(data)
 subprocess.run([sys.executable,str(Path(__file__).with_name('b2l-log-region.py')),'decode',str(raw),'--text',str(a.output)],check=True)
 print(json.dumps({'raw_bytes':len(data),'text_bytes':a.output.stat().st_size,'device_writes':False}))

if __name__=='__main__':main()
