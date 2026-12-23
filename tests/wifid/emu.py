"""Runs functions of Apple's wifid (iOS 6.1.3, armv7) on the Mac, in the Unicorn
CPU emulator. CoreFoundation and libc are small stand-ins written here; objects
are Python values known by their address. Used by run.py."""
import struct,os,sys
from unicorn import *
from unicorn.arm_const import *
d=open(sys.argv[1],"rb").read()
TRAP=0x70000000; HEAP=0x20000000; STACK=0x60000000; STOP=TRAP+0xf0000
class Num(object):
    def __init__(s,t,v): s.t=t; s.v=v
    def __repr__(s): return "#%r"%s.v
class Bool(object):
    def __init__(s,v): s.v=v
    def __repr__(s): return str(bool(s.v))
class Str(str): pass
class Mstr(object):
    def __init__(s): s.v=""
SZ={1:1,2:2,3:4,4:8,5:4,6:8,7:1,8:2,9:4,10:4,11:8,12:4,13:8,14:4,15:4,16:4}
FM={1:"b",2:"h",3:"i",4:"q",5:"f",6:"d",7:"b",8:"h",9:"i",10:"i",11:"q",12:"f",13:"d",14:"i",15:"i",16:"f"}
class Emu:
    def __init__(s,ioctl=None,verbose=0):
        u=s.u=Uc(UC_ARCH_ARM,UC_MODE_THUMB); s.verbose=verbose; s.ioctl=ioctl
        u.mem_map(0x1000,0xa0000); u.mem_map(HEAP,0x4000000); u.mem_map(STACK,0x200000); u.mem_map(TRAP,0x100000)
        s.brk=HEAP; s.obj={}; s.imp=[]; s.calls=[]; s.errno=0
        o=28
        for i in range(struct.unpack_from("<I",d,16)[0]):
            c,z=struct.unpack_from("<II",d,o)
            if c==1:
                va,vs,fo,fs=struct.unpack_from("<4I",d,o+24)
                if va and va<0x95000: u.mem_write(va,d[fo:fo+fs])
                for k in range(struct.unpack_from("<I",d,o+48)[0]):
                    q=o+56+68*k; n=d[q:q+16].strip(b"\0"); a,l=struct.unpack_from("<II",d,q+32); r1=struct.unpack_from("<I",d,q+60)[0]
                    if n==b"__lazy_symbol": lz=(a,l,r1)
                    if n==b"__nl_symbol_ptr": nl=(a,l,r1)
            if c==2: so,ns,sto,_=struct.unpack_from("<4I",d,o+8)
            if c==11: io=struct.unpack_from("<I",d,o+56)[0]
            o+=z
        def name(i):
            k=struct.unpack_from("<I",d,io+4*i)[0]
            if k>=ns: return None
            x=struct.unpack_from("<I",d,so+12*k)[0]; e=d.find(b"\0",sto+x); return d[sto+x:e].decode()
        for i in range(lz[1]//4):
            s.imp.append(name(lz[2]+i)); s.w32(lz[0]+4*i,TRAP+4*(len(s.imp)-1))
        s.true=s.new(Bool(1)); s.false=s.new(Bool(0))
        for i in range(nl[1]//4):
            n=name(nl[2]+i)
            if not n: continue
            p=s.alloc(64); s.w32(nl[0]+4*i,p)
            if n=="_kCFBooleanTrue": s.w32(p,s.true)
            elif n=="_kCFBooleanFalse": s.w32(p,s.false)
            elif n.startswith("_kCF") and "CallBacks" not in n and "Allocator" not in n: s.w32(p,s.new(Str(n)))
            elif n=="___stack_chk_guard": s.w32(p,0x12345678)
        # VFP on
        u.reg_write(UC_ARM_REG_C1_C0_2,u.reg_read(UC_ARM_REG_C1_C0_2)|(0xf<<20)); u.reg_write(UC_ARM_REG_FPEXC,0x40000000)
        u.hook_add(UC_HOOK_CODE,s.trap,begin=TRAP,end=TRAP+0xfffff)
        s.unk=set(); u.mem_write(TRAP,b'\x1e\xff\x2f\xe1'*0x3c000)
    def alloc(s,n,fill=b""):
        p=s.brk; s.brk+=(n+31)&~15; s.u.mem_write(p,fill.ljust(n,b"\0")); return p
    def new(s,o): 
        p=s.alloc(16); s.obj[p]=o; return p
    def w32(s,a,v): s.u.mem_write(a,struct.pack("<I",v&0xffffffff))
    def r32(s,a): return struct.unpack("<I",s.u.mem_read(a,4))[0]
    def rd(s,a,n): return bytes(s.u.mem_read(a,n))
    def cstr(s,a):
        b=b""
        while 1:
            c=s.rd(a,1)
            if c==b"\0": return b
            b+=c; a+=1
    def o(s,p):
        if p in s.obj: return s.obj[p]
        if 0x885f8<=p<0x93ed8: return Str(s.cstr(s.r32(p+8)).decode("latin1"))
        return None
    def py(s,p):
        o=s.o(p) if isinstance(p,int) else p
        if isinstance(o,dict): return {s.py(v[0]):s.py(v[1]) for v in o.values()}
        if isinstance(o,list): return [s.py(x) for x in o]
        if isinstance(o,(Num,Bool)): return o.v if isinstance(o,Num) else bool(o.v)
        if isinstance(o,Mstr): return "~"+o.v
        if isinstance(o,Str): return str(o)
        if isinstance(o,bytearray): return bytes(o)
        return o if o is not None else ("ptr",hex(p))
    def cf(s,v):
        if isinstance(v,bool): return s.true if v else s.false
        if isinstance(v,int): return s.new(Num(3,v))
        if isinstance(v,str): return s.new(Str(v))
        if isinstance(v,(bytes,bytearray)): return s.bytes(v)
        if isinstance(v,list): return s.new([s.cf(x) for x in v])
        if isinstance(v,dict): return s.new({s.key(s.cf(k)):(s.cf(k),s.cf(x)) for k,x in v.items()})
    def bytes(s,b):
        p=s.new(bytearray(b)); return p
    def key(s,p):
        o=s.o(p); return str(o) if isinstance(o,Str) else p
    def arg(s,i):
        if i<4: return s.u.reg_read(UC_ARM_REG_R0+i)
        return s.r32(s.u.reg_read(UC_ARM_REG_SP)+4*(i-4))
    def call(s,f,*a):
        u=s.u; sp=STACK+0x1f0000
        ex=a[4:]
        sp-=(4*len(ex)+15)&~15
        for i,x in enumerate(ex): s.w32(sp+4*i,x)
        for i,x in enumerate(a[:4]): u.reg_write(UC_ARM_REG_R0+i,x&0xffffffff)
        u.reg_write(UC_ARM_REG_SP,sp); u.reg_write(UC_ARM_REG_LR,STOP)
        u.emu_start(f|1,STOP,count=20000000); return u.reg_read(UC_ARM_REG_R0)
    def trap(s,u,a,size,x):
        if a==STOP: u.emu_stop(); return
        n=s.imp[(a-TRAP)//4]; h=getattr(s,"i"+n,None); lr=u.reg_read(UC_ARM_REG_LR); A=[s.arg(i) for i in range(4)]
        if h: r=h(*A)
        else:
            r=0
            if n not in s.unk: s.unk.add(n); print("  [stand-in missing: %s from %x]"%(n,lr))
        if s.verbose: print("   %x %s(%s) = %s"%(lr,n,",".join("%x"%v if s.o(v) is None else repr(s.py(v))[:60] for v in A),r))
        if isinstance(r,tuple): u.reg_write(UC_ARM_REG_R0,r[0]); u.reg_write(UC_ARM_REG_R1,r[1])
        else: u.reg_write(UC_ARM_REG_R0,(r or 0)&0xffffffff)
    # libc
    def i_memset(s,p,c,n,_): s.u.mem_write(p,bytes([c&255])*n) if n else 0; return p
    def i_bzero(s,p,n,*_): s.u.mem_write(p,b"\0"*n)
    def i_memcpy(s,p,q,n,_): s.u.mem_write(p,s.rd(q,n)) if n else 0; return p
    i_memmove=i_memcpy
    def i___memcpy_chk(s,p,q,n,_): return s.i_memcpy(p,q,n,_)
    def i___memset_chk(s,p,c,n,_): return s.i_memset(p,c,n,_)
    def i_memcmp(s,p,q,n,_): a,b=s.rd(p,n),s.rd(q,n); return 0 if a==b else 1 if a>b else -1
    i_bcmp=i_memcmp
    def i___strcpy_chk(s,p,q,*_): s.u.mem_write(p,s.cstr(q)+b"\0"); return p
    def i_strlen(s,p,*_): return len(s.cstr(p))
    def i_strcmp(s,p,q,*_): a,b=s.cstr(p),s.cstr(q); return 0 if a==b else 1 if a>b else -1
    def i_strncmp(s,p,q,n,_): a,b=s.cstr(p)[:n],s.cstr(q)[:n]; return 0 if a==b else 1 if a>b else -1
    def i_malloc(s,n,*_): return s.alloc(n)
    def i_calloc(s,n,m,*_): return s.alloc(n*m)
    def i_free(s,*_): return 0
    def i___error(s,*_):
        if not hasattr(s,"ep"): s.ep=s.alloc(4)
        s.w32(s.ep,s.errno); return s.ep
    def i_ether_ntoa(s,p,*_): return s.alloc(32,":".join("%x"%b for b in s.rd(p,6)).encode())
    def i_ether_aton(s,p,*_):
        try: b=bytes(int(x,16) for x in s.cstr(p).split(b":")); return s.alloc(8,b) if len(b)==6 else 0
        except ValueError: return 0
    def i_syslog(s,l,f,*_): print("  syslog:",s.cstr(f).decode())
    def i_pthread_mutex_lock(s,*_): return 0
    i_pthread_mutex_unlock=i_pthread_mutex_init=i_close=i_usleep=i_pthread_mutex_lock
    def i_pthread_self(s,*_): return 77
    def i_socket(s,*_): return 5
    def i_ioctl(s,fd,cmd,p,_):
        r=s.ioctl(s,cmd,p) if s.ioctl else 25
        if r: s.errno=r; return -1
        return 0
    def i_read(s,fd,p,n,_):
        b=s.reads.pop(0) if getattr(s,"reads",None) else event(10); s.u.mem_write(p,b) if b else 0; return len(b)
    def i_select(s,*_): return 1
    def i_gettimeofday(s,p,*_): s.w32(p,1000); s.w32(p+4,0); return 0
    def i_strcpy(s,p,q,*_): s.u.mem_write(p,s.cstr(q)+b"\0"); return p
    def i_getifaddrs(s,p,*_):
        a=0
        for n in (b"en0",b"lo0"): a=s.alloc(28,struct.pack("<II",a,s.alloc(8,n)))
        s.w32(p,a); return 0
    i_freeifaddrs=i_free
    # CoreFoundation
    def i_CFRetain(s,p,*_): return p
    def i_CFRelease(s,*_): return 0
    def i_CFDictionaryCreateMutable(s,*_): return s.new({})
    def i_CFDictionaryCreateMutableCopy(s,a,n,p,_): return s.new(dict(s.o(p)))
    def i_CFDictionaryCreateCopy(s,a,p,*_): return s.new(dict(s.o(p)))
    def i_CFDictionaryCreate(s,a,k,v,n): return s.new({s.key(s.r32(k+4*i)):(s.r32(k+4*i),s.r32(v+4*i)) for i in range(n)})
    def i_CFDictionarySetValue(s,p,k,v,_): s.o(p)[s.key(k)]=(k,v)
    i_CFDictionaryAddValue=i_CFDictionarySetValue
    def i_CFDictionaryRemoveValue(s,p,k,*_): s.o(p).pop(s.key(k),0)
    def i_CFDictionaryGetValue(s,p,k,*_): return (s.o(p) or {}).get(s.key(k),(0,0))[1]
    def i_CFDictionaryContainsKey(s,p,k,*_): return s.key(k) in s.o(p)
    def i_CFDictionaryGetCount(s,p,*_): return len(s.o(p))
    def i_CFArrayCreateMutable(s,*_): return s.new([])
    def i_CFArrayCreateMutableCopy(s,a,n,p,_): return s.new(list(s.o(p)))
    def i_CFArrayCreate(s,a,v,n,_): return s.new([s.r32(v+4*i) for i in range(n)])
    def i_CFArrayAppendValue(s,p,v,*_): s.o(p).append(v)
    def i_CFArrayGetCount(s,p,*_): return len(s.o(p) or [])
    def i_CFArrayGetValueAtIndex(s,p,i,*_): return s.o(p)[i]
    def i_CFArrayRemoveValueAtIndex(s,p,i,*_): del s.o(p)[i]
    def i_CFArrayContainsValue(s,p,a,n,v): return any(s.py(x)==s.py(v) for x in s.o(p)[a:a+n])
    def i_CFNumberCreate(s,a,t,p,_): return s.new(Num(t,struct.unpack("<"+FM[t],s.rd(p,SZ[t]))[0]))
    def i_CFNumberGetValue(s,p,t,q,_):
        o=s.o(p); v=o.v if o else 0; f=FM[t]
        if f in "bhiq": v=int(v)&((1<<8*SZ[t])-1); f=f.upper()
        s.u.mem_write(q,struct.pack("<"+f,v)); return 1
    def i_CFNumberCompare(s,a,b,*_): x,y=s.o(a).v,s.o(b).v; return (x>y)-(x<y)
    def i_CFBooleanGetValue(s,p,*_): return int(bool(s.o(p).v))
    def i_CFEqual(s,a,b,*_): return s.py(a)==s.py(b) and type(s.o(a)).__name__==type(s.o(b)).__name__
    TY={"dict":18,"list":19,"bytearray":20,"Str":7,"Num":22,"Bool":21,"NoneType":0,"Mstr":7}
    def i_CFGetTypeID(s,p,*_): return s.TY[type(s.o(p)).__name__]
    def i_CFDictionaryGetTypeID(s,*_): return 18
    def i_CFArrayGetTypeID(s,*_): return 19
    def i_CFDataGetTypeID(s,*_): return 20
    def i_CFStringGetTypeID(s,*_): return 7
    def i_CFNumberGetTypeID(s,*_): return 22
    def i_CFBooleanGetTypeID(s,*_): return 21
    def i_CFDataCreate(s,a,p,n,_): return s.bytes(s.rd(p,n) if n else b"")
    def i_CFDataCreateMutable(s,*_): return s.bytes(b"")
    def i_CFDataAppendBytes(s,p,q,n,_): s.obj[p]+=s.rd(q,n)
    def i_CFDataGetLength(s,p,*_): return len(s.o(p))
    def i_CFDataSetLength(s,p,n,*_): b=s.o(p); s.obj[p]=bytearray(bytes(b[:n]).ljust(n,b"\0"))
    def i_CFDataGetBytePtr(s,p,*_): b=bytes(s.o(p)); return s.alloc(len(b)+1,b)
    def i_CFDataGetMutableBytePtr(s,p,*_): s.mut=(p,s.alloc(len(s.o(p))+1,bytes(s.o(p)))); return s.mut[1]
    def i_CFDataGetBytes(s,p,loc,n,q): s.u.mem_write(q,bytes(s.o(p)[loc:loc+n])) if n else 0
    def i_CFStringCreateWithCString(s,a,p,e,_): return s.new(Str(s.cstr(p).decode("utf8","replace")))
    def i_CFStringCreateWithBytes(s,a,p,n,e):
        try: return s.new(Str(s.rd(p,n).decode("utf8")))
        except UnicodeDecodeError: return 0
    def i_CFStringGetLength(s,p,*_): return len(s.o(p))
    def i_CFStringGetCString(s,p,q,n,e): b=s.o(p).encode()+b"\0"; ok=len(b)<=n; s.u.mem_write(q,b) if ok else 0; return ok
    def i_CFStringCreateMutable(s,*_): return s.new(Mstr())
    def i_CFStringAppendCString(s,p,q,e,_): s.o(p).v+=s.cstr(q).decode("latin1")
    def i_CFStringGetCStringPtr(s,*_): return 0
    def i_CFStringGetBytes(s,p,loc,n,e):
        q,mx,used=s.arg(6),s.arg(7),s.arg(8); b=s.o(p)[loc:loc+n].encode()
        if q: b=b[:mx]; s.u.mem_write(q,b) if b else 0
        if used: s.w32(used,len(b))
        return n
    def i_CFStringGetMaximumSizeForEncoding(s,n,*_): return 3*n
    def i_CFStringCompare(s,a,b,*_): return 0 if s.py(a)==s.py(b) else 1
    def i_CFAbsoluteTimeGetCurrent(s,*_): return struct.unpack("<II",struct.pack("<d",4e8))
    def i_CFRunLoopTimerSetNextFireDate(s,*_): return 0
    def i_CFSocketGetNative(s,*_): return 6
    def i_SCPrint(s,c,f,fmt,*_): print("  SCPrint:",s.py(fmt))
    def i_SCLog(s,c,l,fmt,*_): print("  SCLog:",s.py(fmt))
    def handle(s,ifn=b"en0"): return s.alloc(904,struct.pack("<i",3)+ifn)
def req(e,p):
    r=e.rd(p,32); n=r[:16].split(b"\0")[0]; t,v,l,q=struct.unpack("<iiII",r[16:]); return n,t,v,l,q

def event(code,data=b"",ifn=b"en0"):
    return struct.pack("<6I",40+len(data),1,6,1,0,code)+ifn.ljust(16,b"\0")+data
