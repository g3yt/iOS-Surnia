"""pm4.py CAP.bin [MESA_REGISTERS_DIR]: list the Adreno 306 commands in a capture (tools/android/gpucap.h):
register writes with their fields named from Mesa's a3xx.xml, packets, and the draws."""
import sys,struct,re,xml.etree.ElementTree as E
d=open(sys.argv[1],'rb').read(); xd=sys.argv[2] if len(sys.argv)>2 else 'out/mesa/mesa-25.0.7/src/freedreno/registers/adreno'
bufs=[]; ibs=[]; p=0
while p<len(d):
    tag,a,n=struct.unpack_from('<4sII',d,p); p+=12
    if tag==b'BUF\0': bufs.append((a,n,p)); p+=n
    else: ibs.append((a,n))
def mem(a,n):
    for b,l,o in bufs:
        if b<=a and a+n<=b+l: return d[o+a-b:o+a-b+n]
t=lambda e:e.tag.split('}')[-1]
enums={}; bitsets={}; regs={}
def fields(e): return [(b.get('name'),int(b.get('low',b.get('pos') or 0)),int(b.get('high',b.get('pos') or 0)),b.get('type'),b.get('shr')) for b in e if t(b)=='bitfield']
for f in ('adreno_common.xml','a3xx.xml','adreno_pm4.xml'):
    for e in E.parse(xd+'/'+f).getroot().iter():
        if t(e)=='enum': enums[e.get('name')]={int(v.get('value'),0):v.get('name') for v in e if t(v)=='value' and v.get('value')}
        if t(e)=='bitset': bitsets[e.get('name')]=fields(e)
def walk(e,base,name):
    for c in e:
        k=t(c)
        if k=='reg32': regs[base+int(c.get('offset'),0)]=(name+c.get('name'),fields(c) or bitsets.get(c.get('type'),[]),c.get('type'))
        elif k=='array':
            for i in range(int(c.get('length'),0)): walk(c,base+int(c.get('offset'),0)+i*int(c.get('stride'),0),'%s%s[%d].'%(name,c.get('name'),i))
for e in E.parse(xd+'/a3xx.xml').getroot():
    if t(e)=='domain' and e.get('name')=='A3XX': walk(e,0,'')
def show(r,v):
    n,fs,ty=regs.get(r,('reg_%04x'%r,[],None)); out=[]
    for fn,lo,hi,ft,sh in fs:
        x=v>>lo&((1<<hi-lo+1)-1)
        if x: out.append('%s=%s'%(fn,enums.get(ft,{}).get(x,'%#x'%x)) if hi>lo or ft in enums else fn)
    return '%-34s %08x  %s'%(n,v,' | '.join(out))
ops=enums['adreno_pm4_type3_packets']; state={}
def run(a,n,ind=0):
    b=mem(a,4*n)
    if b is None: print(' '*ind+'(no memory for %08x)'%a); return
    w=struct.unpack('<%dI'%n,b); i=0
    while i<n:
        h=w[i]; i+=1; k=h>>30
        if k==2 or h==0: continue
        c=(h>>16&0x3fff)+1; x=w[i:i+c]; i+=c
        if k==0:
            r=h&0x7fff
            for j,v in enumerate(x):
                rr=r if h&0x8000 else r+j; mark='' if state.get(rr)==v else '*'; state[rr]=v; print(' '*ind+'%04x%-1s '%(rr,mark)+show(rr,v))
        elif k==3:
            op=h>>8&0xff; nm=ops.get(op,'op%02x'%op); print(' '*ind+'## %s %s'%(nm,' '.join('%08x'%v for v in x[:12])+(' ...%d'%len(x) if len(x)>12 else '')))
            if op in(0x37,0x3f): run(x[0],x[1]&0xfffff,ind+2)
            if op==0x30 and len(x)==2 and x[1]&~3:
                cnt=x[0]>>22; blk=x[0]>>19&7; q=mem(x[1]&~3,min(cnt*(32 if x[1]&3==0 and blk in(4,6) else 16),256))
                if q: print(' '*ind+'     '+' '.join('%08x'%v for v in struct.unpack('<%dI'%(len(q)//4),q)))
        else: print(' '*ind+'?? %08x at %d'%(h,i-1)); return
if __name__=='__main__':
    for a,n in ibs: print('==== IB %08x %d'%(a,n)); run(a,n)
