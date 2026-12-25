#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Metal's extended-range formats 552-555 (the Astronomy wallpaper's layer).
Kernel half: the real b2l_surface_layout of B2LSurface.cpp keeps CAMetalLayer's
'w40a' and 'w30r' surfaces as BGRA in the rows the client asked for, and every
other surface as it came. Driver half: tests/metal/xr_formats.ll drawn into
each format through the host build of libhakiosair, the bytes checked on
softpipe, and once on panfrost with the model of B2LMali. The driver half
needs scripts/build-metal.py --target host (another set: B2L_METAL_SET) and an
llvm-as."""
from pathlib import Path
import os, shutil, subprocess, tempfile
ROOT = Path(__file__).resolve().parents[1]
SET = Path(os.environ.get('B2L_METAL_SET', ROOT / 'out/metal/host/b2l-metal'))
AS = shutil.which('llvm-as') or next((p for p in ('/opt/homebrew/opt/llvm/bin/llvm-as', '/usr/local/opt/llvm/bin/llvm-as')
                                      if Path(p).exists()), None)
SOURCE = (ROOT / 'xnu-overlay/iokit/Kernel/arm/B2LSurface.cpp').read_text()
HARNESS = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#define OSDynamicCast(T,p) dynamic_cast<T*>(p)
#define round_page(x) (((x)+16383ull)&~16383ull)
typedef int IOReturn;
enum{kIOReturnSuccess,kIOReturnBadArgument,kIOReturnNoMemory};
#define B2L_SURFACE_MAX_DIM 16384
#define B2L_SURFACE_MAX_ALLOC (256u<<20)
#define B2L_SURFACE_ROW_ALIGN 64
#define B2L_SURFACE_MAX_PLANES 4
struct OSObject{virtual~OSObject(){}};
struct OSNumber:OSObject{uint32_t v;OSNumber(uint32_t n):v(n){}uint32_t unsigned32BitValue(){return v;}};
struct OSDictionary:OSObject{std::map<std::string,OSObject*>d;OSObject*getObject(const char*k){auto i=d.find(k);return i==d.end()?nullptr:i->second;}};
struct OSArray:OSObject{std::vector<OSObject*>a;unsigned getCount(){return a.size();}OSObject*getObject(unsigned i){return a[i];}};
struct b2l_surface_plane{uint32_t width,height,bytesPerRow,offset,size;uint16_t bytesPerElement;uint8_t elementWidth,elementHeight;};
struct B2LSurface{uint32_t width,height,bytesPerRow,offset,pixelFormat,cacheMode,allocSize,planeCount;uint16_t bytesPerElement;uint8_t elementWidth,elementHeight;b2l_surface_plane planes[4];uint32_t extended[4][4];};
static bool PE_parse_boot_argn(const char*k,void*p,int){assert(!strcmp(k,"b2l_surf_xr"));if(XR)return false;*(int*)p=0;return true;}
%s
static B2LSurface make(uint32_t f,uint32_t bpe,uint32_t row=0){
 OSDictionary d;d.d={{"IOSurfaceWidth",new OSNumber(1440)},{"IOSurfaceHeight",new OSNumber(2904)},{"IOSurfaceBytesPerElement",new OSNumber(bpe)},{"IOSurfacePixelFormat",new OSNumber(f)}};
 if(row)d.d["IOSurfaceBytesPerRow"]=new OSNumber(row);
 B2LSurface s{};assert(b2l_surface_layout(&s,&d)==kIOReturnSuccess);return s;}
int main(){
 const uint32_t w40a=0x77343061,w30r=0x77333072,bgra=0x42475241,rgha=0x52476841;
 B2LSurface a=make(w40a,8),b=make(w30r,4),c=make(rgha,8),d=make(w40a,8,12288),e=make(bgra,4);
 assert(a.pixelFormat==(XR?bgra:w40a)&&a.bytesPerElement==(XR?4:8)&&a.bytesPerRow==11520&&a.allocSize>=11520u*2904);
 assert(b.pixelFormat==(XR?bgra:w30r)&&b.bytesPerElement==4&&b.bytesPerRow==5760);
 assert(c.pixelFormat==rgha&&c.bytesPerElement==8&&c.bytesPerRow==11520);
 assert(d.bytesPerRow==12288&&d.pixelFormat==(XR?bgra:w40a));
 assert(e.pixelFormat==bgra&&e.bytesPerElement==4);
 // The edges CoreVideo adds, by name: right, bottom, left, top; none unless named.
 const char*names[4]={"IOSurfacePlaneExtendedPixelsOnRight","IOSurfacePlaneExtendedPixelsOnBottom","IOSurfacePlaneExtendedPixelsOnLeft","IOSurfacePlaneExtendedPixelsOnTop"};
 for(auto&p:e.extended)for(uint32_t v:p)assert(v==0);
 OSDictionary flat,planar,luma,chroma;OSArray planes;planes.a={&luma,&chroma};
 flat.d={{"IOSurfaceWidth",new OSNumber(240)},{"IOSurfaceHeight",new OSNumber(312)}};planar.d=flat.d;planar.d["IOSurfacePlaneInfo"]=&planes;
 for(uint32_t i=0;i<4;i++){flat.d[names[i]]=new OSNumber(i+1);luma.d[names[i]]=new OSNumber(i+5);if(i==1)chroma.d[names[i]]=new OSNumber(4);}
 chroma.d["IOSurfacePlaneHeight"]=new OSNumber(156);
 B2LSurface f{};memset(f.extended,9,sizeof(f.extended));assert(b2l_surface_layout(&f,&flat)==kIOReturnSuccess);
 B2LSurface g{};memset(g.extended,9,sizeof(g.extended));assert(b2l_surface_layout(&g,&planar)==kIOReturnSuccess&&g.planeCount==2);
 for(uint32_t i=0;i<4;i++)assert(f.extended[0][i]==i+1&&f.extended[1][i]==0&&g.extended[0][i]==i+5&&g.extended[1][i]==(i==1?4:0)&&g.extended[2][i]==0);
}
'''
if not AS or not (SET / 'libhakiosair.dylib').exists():
    raise SystemExit('SKIPPED: needs llvm-as and scripts/build-metal.py --target host')


def run(*command, **env):
    done = subprocess.run(command, capture_output=True, text=True, errors='replace', timeout=120,
                          env=dict(os.environ, MESA_SHADER_CACHE_DISABLE='true', **env))
    assert done.returncode == 0, (env, done.returncode, done.stdout[-1500:], done.stderr[-1500:])
    return done.stdout + done.stderr


with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    layout = SOURCE[SOURCE.index('static uint32_t\nb2l_dict_u32('):SOURCE.index('/* Per-client mapping of one surface. */')]
    (tmp / 'layout.cpp').write_text(HARNESS.replace('%s', layout))
    for on in ('1', '0'):
        subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wno-unused-function', '-fsanitize=address,undefined', '-DXR=' + on,
                        tmp / 'layout.cpp', '-o', tmp / ('layout' + on)], check=True)
        subprocess.run([tmp / ('layout' + on)], check=True)
    print('surface layout passed')
    subprocess.run([AS, ROOT / 'tests/metal/xr_formats.ll', '-o', tmp / 'xr.bc'], check=True)
    subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'userspace/metal/air',
                    ROOT / 'tests/metal/xr_formats_test.c', SET / 'libhakiosair.dylib', '-Wl,-rpath,' + str(SET),
                    '-o', tmp / 'test'], check=True)
    for env in ({'RWA_SOFTWARE': '1'}, {'RWA_SOFTWARE': '0', 'B2L_METAL_FAKE': '1'}):
        said = run(tmp / 'test', tmp / 'xr.bc', **env)
        assert 'PASS on' in said, said[-1500:]
        print(said.strip().splitlines()[-1])
print('extended-range format tests passed')
