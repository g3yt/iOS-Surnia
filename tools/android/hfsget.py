"""hfsget.py OUTDIR [PATH ...]: read files from the HFS+ root partition of the card in the phone, through
root on Android; a PATH ending in / is every file in that folder (raw block reads only; nothing on the card is written)."""
import subprocess,struct,sys,os,time
import tempfile
T=tempfile.mkdtemp()
def root(cmd,wait=60):
    open(T+"/cmd.sh","w").write(cmd+"\n")
    subprocess.run(["adb","shell","rm -f /data/local/tmp/out.txt"],capture_output=True)
    subprocess.run(["adb","push",T+"/cmd.sh","/data/local/tmp/cmd.sh"],capture_output=True)
    for _ in range(wait*2):
        if b"out.txt" in subprocess.run(["adb","shell","ls /data/local/tmp/"],capture_output=True).stdout: break
        time.sleep(.5)
    return subprocess.run(["adb","shell","cat /data/local/tmp/out.txt"],capture_output=True).stdout.decode(errors="replace")
DEV="/dev/block/mmcblk1"
def helper():           # the phone's dd cannot go past 2 GB (rdat.c)
    src=os.path.join(os.path.dirname(os.path.abspath(__file__)),"rdat.c")
    subprocess.run(["arm-none-eabi-gcc","-Os","-marm","-march=armv7-a","-nostdlib","-static","-ffreestanding","-w","-Wl,-e,_start",
                    "-Wl,--no-warn-rwx-segments","-o",T+"/rdat",src],check=True)
    subprocess.run(["adb","push",T+"/rdat","/data/local/tmp/rdat"],capture_output=True,check=True)
    subprocess.run(["adb","shell","chmod 755 /data/local/tmp/rdat"],check=True)
helper()
def rd(ranges):          # [(byte off, len)] 4K-aligned -> bytes
    c="rm -f /data/local/tmp/b.bin; : > /data/local/tmp/b.bin\n"
    for o,l in ranges:
        assert o%4096==0 and l%4096==0
        c+="/data/local/tmp/rdat %s %d %d >> /data/local/tmp/b.bin || echo READ FAILED\n"%(DEV,o//4096,l//4096)
    c+="chmod 666 /data/local/tmp/b.bin"
    if "FAILED" in root(c): print("  the card could not be read there",ranges[:3])
    subprocess.run(["adb","pull","/data/local/tmp/b.bin",T+"/b.bin"],capture_output=True)
    return open(T+"/b.bin","rb").read()
up=lambda x:(x+4095)&~4095
print(root("ls -l /dev/block/mmcblk1*; mount | grep mmcblk1; cat /proc/partitions | grep mmcblk1").strip())
mbr=rd([(0,4096)]); part=None
for i in range(4):
    e=mbr[446+16*i:462+16*i]
    if e[4]==0xAF: part=struct.unpack_from("<I",e,8)[0]*512
print("partition at",part)
base=part&~4095; d=part-base
v=rd([(base,8192)])[d+1024:]
assert v[:2] in (b"H+",b"HX"),v[:4]
bs=struct.unpack_from(">I",v,40)[0]
def fork(b,o): 
    size=struct.unpack_from(">Q",b,o)[0]; ex=[struct.unpack_from(">II",b,o+16+8*i) for i in range(8)]
    return size,[e for e in ex if e[1]]
def read_fork(size,ex,limit=None):
    want=min(size,limit) if limit else size; rs=[]; got=0; segs=[]
    for s,n in ex:
        if got>=want: break
        l=min(n*bs,((want-got)+bs-1)//bs*bs); a=part+s*bs; x=a&~4095; L=up(a+l-x); rs.append((x,L)); segs.append((a-x,l,L)); got+=l
    raw=rd(rs); out=b""; p=0
    for o,l,L in segs: out+=raw[p+o:p+o+l]; p+=L
    return out[:want]
csize,cex=fork(v,272)
print("block",bs,"catalog",csize,cex)
cat=read_fork(csize,cex); print("catalog read",len(cat))
ns=struct.unpack_from(">H",cat,14+18)[0]
# extents overflow: files in more than 8 pieces keep the rest here
xsize,xex=fork(v,192)
xt=read_fork(xsize,xex) if xsize else b""
xns=struct.unpack_from(">H",xt,14+18)[0] if xt else 512
over={}
for n in range(len(xt)//xns):
    N=xt[n*xns:(n+1)*xns]
    if N[8]!=0xff: continue
    for r in range(struct.unpack_from(">H",N,10)[0]):
        o=struct.unpack_from(">H",N,xns-2-2*r)[0]
        kl,ft,_,fid,sb=struct.unpack_from(">HBBII",N,o)
        if ft==0: over.setdefault(fid,[]).append((sb,[struct.unpack_from(">II",N,o+2+kl+8*i) for i in range(8)]))
def file_read(e):
    size,ex=fork(e[2],88)
    for sb,more in sorted(over.get(e[1],[])):
        if sb==sum(n for _,n in ex): ex+=[x for x in more if x[1]]
    have=sum(n for _,n in ex)*bs
    if have<size: print("  SHORT: only %d of %d bytes mapped"%(have,size))
    return size,read_fork(size,ex) if size else b""
ents={}
for n in range(len(cat)//ns):
    N=cat[n*ns:(n+1)*ns]
    if N[8]!=0xff: continue
    for r in range(struct.unpack_from(">H",N,10)[0]):
        o=struct.unpack_from(">H",N,ns-2-2*r)[0]
        if o+8>ns: continue
        kl,par,nl=struct.unpack_from(">HIH",N,o); name=N[o+8:o+8+2*nl].decode("utf-16-be","replace"); q=o+2+kl
        if q+2>ns: continue
        t=struct.unpack_from(">H",N,q)[0]
        if t in(1,2): ents[(par,name)]=(t,struct.unpack_from(">I",N,q+8)[0],N[q:q+248])
def look(path):
    c=2
    for x in path.strip("/").split("/"):
        e=ents.get((c,x)); 
        if not e: return None
        c=e[1]
    return e
out=sys.argv[1]; os.makedirs(out,exist_ok=True)
vd=look("/private/var")
names=sys.argv[2:] or ["/private/var/"+n for (p,n),e in ents.items() if p==vd[1] and n.startswith("surnia-") and n.endswith(".txt") and "mesa" not in n]+["/private/var/log/syslog"]
for p in [p for p in names if p.endswith("/")]:     # "DIR/": every file right in it
    names.remove(p); e=look(p)
    names+=[p+n for (c,n),x in ents.items() if e and c==e[1] and x[0]==2]
for p in names:
    e=look(p)
    if not e or e[0]!=2: print("missing",p); continue
    size,data=file_read(e)
    if not size: continue
    open(out+"/"+p.split("/")[-1],"wb").write(data); print(p,size,len(data))
