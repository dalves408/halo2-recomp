"""The combiner shaders a map's materials can ask for, read from the map files.

    python -I scripts/shader_keys_from_maps.py <maps folder or .map> [...] -o <out.bin>

Writes a key list (merge_shader_keys.py's format, Windows keys) of every pass of every material ('shad' tags and the
particles' own) in the maps: the shaders no test session has met yet. Merge it with scripts/merge_shader_keys.py;
convert_shader_keys.py to-vulkan makes the Linux and Android ones. The game's maps come to about 460 shaders, and
community maps are built from the same shader templates. How a material leads to a pass (levels of detail, layers,
passes, their register-combiner programs, whole or put together from parts) follows the notes and code of
kirklandsig/halo2-decompiled (GPL-3.0), port/graphics/graphics_level.c.
"""
import collections
import mmap
import os
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from merge_shader_keys import HEADER, MAGIC, clean

U = struct.unpack_from
ZENABLE = 143           # D3DRS_ZENABLE's place in the state table: 0 in a pass means no w-buffer
FMT=[[0x19,0,1,0x1a,255,255,5,255,2,4,7,6,255,255,0xc,0xe,0xf,0xb,0xb,255,255,255,0x28,0x28],[0x1f,0x13,0x1b,0x20,255,255,0x11,255,0x10,0x1d,0x1e,0x12]+[255]*10+[0x17,0x17]]

def load(path):
    """(file, tags, what to take from a tag's address for its place in the file)"""
    f = open(path, 'rb')
    b = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    if b[:4] != b'daeh' or U('<I', b, 4)[0] != 8:
        raise ValueError('not a Halo 2 (Xbox) map')
    index, size = U('<2I', b, 0x10)
    magic = U('<I', b, index)[0] - (index + 32)
    table = U('<I', b, index + 8)[0] - magic
    tags = [U('<4sIII', b, table + 16 * i) for i in range(U('<I', b, index + 0x18)[0])]
    first = next(t[2] for t in tags if t[2])
    return b, tags, first - (index + size)


def pack(k):
    return clean(struct.pack('<40I', *k[:40]) + b''.join(k[40:44]) + struct.pack('<3I', *k[44:47]))


class Lev:
    def __init__(s,m):
        s.b,s.T,s.sm=load(m); s.keys={}; s.stat=collections.Counter()
        s.lo=min(t[2] for t in s.T if t[2]); s.hi=max(t[2]+t[3] for t in s.T if t[2])
    def at(s,a,n):
        o=a-s.sm
        if a<s.lo or a+n>s.hi+0x400000 or o<0 or o+n>len(s.b): return None
        return s.b[o:o+n]
    def tag(s,h):
        if h==0xffffffff or (h&0xffff)>=len(s.T): return None
        return s.T[h&0xffff]
    def ent(s,t,i,n):
        if i>=t[0] or t[0]>0x100000: return None
        return s.at(t[1]+i*n,n)
    @staticmethod
    def tab(b,o): return U('<2I',b,o)
    @staticmethod
    def rng(b,o): p=U('<H',b,o)[0]; return p&0x1ff,p>>9
    def bitmap(s,h,i):   # -> (kind '2d'/'cube'/'vol', normalized) or None
        t=s.tag(h)
        if not t or not t[2]: return None
        e=s.at(t[2],0x4c)
        if not e: return None
        b=s.ent(s.tab(e,0x44),i,0x74)
        if not b: return None
        w,h_,d,_,ty,f,fl=U('<hhbBhhH',b,4)
        if w<=0 or h_<=0 or not 0<=f<24 or FMT[1 if fl&0x10 else 0][f]==255: return None
        return ('cube' if ty==2 else 'vol' if ty==1 else '2d', 0 if fl&0x10 else 1)
    def own(s,m,way):    # textures the game sets
        if m in (1,14,15): return ('2d',1)
        if m==9: return ('vol',1)                   # a light's falloff: a 3D texture
        if m in (10,12,26,27): return ('2d',1)
        if m==11: return ('2d',1)
        if m==16: return ('2d',1) if way==2 else ('2d',0)
        if m==4: return None
        if m==13: return ('depth',0)
        return ('2d',0)
    def impl(s,bm,lay,pl,t,tables,rec,layer,rank,way,kinds):
        rs={}; f,n=s.rng(rec,2)
        for i in range(n):
            b=s.ent(s.tab(t,0x10),f+i,5)
            if not b: return
            rs[b[0]]=U('<I',b,1)[0]
        tex=[None]*4; more=0; f,n=s.rng(rec,0)
        for i in range(n):
            b=s.ent(s.tab(t,8),f+i,4)
            if not b: return
            st=b[2]
            if st>=4: continue
            if b[0]!=0xff:
                for k in range(pl[1]):
                    p=s.ent(lay,pl[0]+k,4)
                    if not p or p[0]!=b[0]: continue
                    q=s.ent(bm,p[3],12)
                    tex[st]=(s.bitmap(*U('<2I',q)) if q else None) or ('2d',1)
            elif b[1]:
                tex[st]=s.own(b[1],way)
                if b[1]==16: more=1
        if more and not way: s.impl(bm,lay,pl,t,tables,rec,layer,rank+1,2,kinds)
        ak=0; f,n=s.rng(rec,4)
        for st in range(min(4,n)):
            b=s.ent(s.tab(t,0x18),f+st,0x18)
            if b and b[2]&15: ak|=1<<st
        if not rec[0xf7]&0xfe:
            d=U('<60I',rec,6); s.emit(d,tex,ak,rs,layer,rank); return
        f,n=s.rng(rec,0xf6); ways=[1]*8; op=[0]*8; ch=[0]*8
        for i in range(min(n,8)):
            b=s.ent(s.tab(t,0x20),f+i,4)
            if not b: return
            src=U('<H',b)[0]; bl=s.rng(b,2)
            if src==0xffff or not bl[1]: continue
            if src in (4,5):
                if kinds[src-4]>=bl[1]: return
                ch[i]=kinds[src-4]; continue
            op[i]=1; ways[i]=bl[1]
        for k in range(256):
            left=k; far=0; parts=list(ch)
            for i in range(min(n,8)):
                if op[i]: parts[i]=left%ways[i]; left//=ways[i]; far+=parts[i]!=0
            if left: break
            d=s.prog(t,rec,parts,f,min(n,8))
            if d: s.emit(d,tex,ak,rs,layer,rank+2*far)
    def prog(s,t,rec,parts,f,n):
        d=[0]*60; d[54],d[55],d[56]=U('<3I',rec,0xde); out=0; fin=0
        for i in range(n):
            b=s.ent(s.tab(t,0x20),f+i,4)
            if not b: return None
            bl=s.ent(s.tab(t,0x28),s.rng(b,2)[0]+parts[i],6)
            if not bl: return None
            sf,sn=s.rng(bl,4)
            for j in range(sn):
                v=s.ent(s.tab(t,0x30),sf+j,32)
                if not v: return None
                v=U('<8I',v)
                if bl[2]&1 and j+1==sn: d[8],d[9]=v[0],v[2]; fin=1; break
                if out>=8: return None
                d[34+out],d[45+out],d[out],d[26+out]=v[0],v[1],v[2],v[3]; out+=1
        if not fin: d[8],d[9]=0xc,0x2000
        d[53]=(out or 1)|0x11100; return d
    def emit(s,d,tex,ak,rs,layer,rank):
        sp=d[54]; v=[0]*4; nm=[0]*4; cu=[0]*4; de=[0]*4; dep=0
        for st in range(4):
            m=sp>>(st*5)&0x1f
            if m>=6: dep=1
            sam=m in (1,2,3,6,7,9,11,12,14,15,16,18); cm=m in (3,11,12,14,18); x=tex[st]
            if not x or not sam: continue
            if x[0]=='vol':
                if m==2: v[st]=nm[st]=1; cu[st]=2
                continue
            if x[0]=='cube' and not cm: continue
            v[st]=1; nm[st]=1 if cm else x[1]; cu[st]=1 if cm else 0
            if x[0]=='depth': de[st]=1
        # D3DPIXELSHADERDEF: alphaIn 0-7, final 8,9, c0 10-17, c1 18-25, alphaOut 26-33, rgbIn 34-41, compare 42, fc 43,44, rgbOut 45-52, count 53, modes 54, dot 55, input 56
        k=list(d[34:42])+list(d[0:8])+list(d[45:53])+list(d[26:34])+[d[8],d[9],d[53],sp,d[42],4 if any(de) else 0,(d[55]&0xfff) if dep else 0,(d[56]&0xff0000) if dep else 0,bytes(v),bytes(nm),bytes(cu),bytes(de)]
        k=pack(k+[0 if rs.get(ZENABLE)==0 else 1,ak,0])
        s.keys.setdefault(k,(layer,rank))
        o=s.keys[k]
        if rank<o[1]: s.keys[k]=(layer,rank)
    def material(s,p,kinds):
        q=s.at(p,0x40)
        if not q: return
        t=s.tag(U('<I',q)[0])
        if not t or not t[2]: return
        a=s.at(t[2],0x60)
        if not a: return
        T=s.at(U('<I',a,0x5c)[0],0x28)
        if not T: return
        s.stat['materials']+=1; bm=s.tab(q,4)
        for lod in range(min(16,U('<I',T)[0])):
            a=s.ent(s.tab(T,0),lod,10)
            if not a: return
            lf,ln=s.rng(a,0)
            for L in range(ln):
                a=s.ent(s.tab(T,8),lf+L,2)
                if not a: return
                pf,pn=s.rng(a,0)
                for P in range(pn):
                    a=s.ent(s.tab(T,0x10),pf+P,10)
                    if not a: return
                    lay=s.rng(a,8); t=s.tag(U('<I',a,4)[0])
                    if not t or not t[2]: continue
                    x=s.at(t[2],0x24); 
                    if not x: continue
                    tb=U('<I',x,0x20)[0]; tt=s.at(tb,0x38)
                    if not tt: continue
                    rc=s.tab(tt,0)
                    for i in range(min(lay[1],rc[0])):
                        a=s.ent(s.tab(T,0x18),lay[0]+i,6); r=s.at(rc[1]+i*0x132,0x132)
                        if not a or not r: break
                        s.stat['passes']+=1; s.impl(bm,s.tab(T,0x20),s.rng(a,0),tt,tb,r,L,1 if lod else 0,0,kinds)
    def run(s):
        for c,h,p,sz in s.T:
            if not p: continue
            if c[::-1]==b'shad':
                a=s.at(p,0x4c)
                if a: s.material(U('<I',a,0x24)[0],U('<2H',a,0x3e))
            elif c[::-1]==b'prt3': s.material(p+0x10,(0,0))
        return s


def main():
    a = sys.argv[1:]
    if '-o' not in a or len(a) < 3:
        sys.exit(__doc__)
    i = a.index('-o')
    out, src = a[i + 1], a[:i] + a[i + 2:]
    maps = [p for s in src for p in (sorted(Path(s).glob('*.map')) if os.path.isdir(s) else [Path(s)])]
    keys = {}
    for p in maps:
        try:
            v = Lev(p).run()
        except (ValueError, StopIteration, struct.error) as e:
            print(f'{p.name}: skipped ({e})')
            continue
        new = [k for k in v.keys if k not in keys]
        for k in new:
            keys[k] = v.keys[k]
        print(f'{p.name}: {v.stat["materials"]} materials, {len(v.keys)} shaders, {len(new)} new')
    Path(out).write_bytes(HEADER.pack(MAGIC, 188, 0) + b''.join(keys))
    print(f'{out}: {len(keys)} keys')


if __name__ == '__main__':
    main()
