"""run.py WIFID LIBRARY: Apple's own Wi-Fi code (wifid's Apple80211 part) scans,
reads the list, joins and asks for the connection's state against
kext/msmaudio/a80211.c. Needs the unicorn package and wifid out of the iOS
image; `make wifidtest` builds the library and runs it."""
import ctypes, hashlib, hmac, struct, sys
from emu import *
L = ctypes.CDLL(sys.argv[2])
L.t_pmk.restype = ctypes.POINTER(ctypes.c_uint8)
fails = 0
def check(what, ok, got=""):
    global fails
    fails += not ok
    print("%-62s %s" % (what, "ok" if ok else "FAILED %r" % (got,)))

asked = []
def ioctl(e, cmd, p):
    if cmd == 0x800c6502: return 0                      # the event socket's filter
    if cmd == 0xc0286938:                               # SIOCGIFMEDIA, as wlanif.c answers
        e.w32(p + 16, 0x80); e.w32(p + 24, 1); e.w32(p + 28, 0x80); return 0
    if cmd not in (0x802069c8, 0xc02069c9): return 25
    name, t, v, n, data = req(e, p)
    asked.append((cmd & 255 == 0xc9, t))
    if name != b"en0": return 6
    if cmd == 0x802069c8:
        rc = L.t_set(t, v, e.rd(data, n) if data and n else b"", n)
        if t == 20 and not rc: L.t_joined(e.outcome)
        if t == 22 and not rc: L.t_left()
        return rc
    if t in (11, 103):
        out = ctypes.create_string_buffer(140); ie = ctypes.POINTER(ctypes.c_uint8)(); m = ctypes.c_uint32()
        rc = L.t_scan(out, ctypes.byref(ie), ctypes.byref(m), 5000) if t == 11 else L.t_current(out, ctypes.byref(ie), ctypes.byref(m))
        if rc: return rc
        room, to = struct.unpack("<H", e.rd(data + 134, 2))[0], e.r32(data + 136)
        k = min(room, m.value)
        e.u.mem_write(to, bytes(ie[:k])); e.u.mem_write(data, out.raw[:134]); e.u.mem_write(data + 134, struct.pack("<H", k))
        return 0
    val, ln = ctypes.c_int32(v), ctypes.c_uint32(min(n, 1544)); out = ctypes.create_string_buffer(1544)
    rc = L.t_get(t, ctypes.byref(val), out, ctypes.byref(ln))
    if rc: return rc
    e.w32(p + 20, val.value)
    if data and n: e.u.mem_write(data, out.raw[:ln.value]); e.w32(p + 24, ln.value)
    return 0

def hmac_sha1(e, alg, key, klen, data):
    n, out = e.arg(4), e.arg(5)
    e.u.mem_write(out, hmac.new(e.rd(key, klen), e.rd(data, n), hashlib.sha1).digest())
Emu.i_CCHmac = hmac_sha1
def read(e, fd, p, n, _):                               # the driver's events: the scan is done
    if L.t_wants() & 1: L.t_scanned()
    b = event(10); e.u.mem_write(p, b); return len(b)
Emu.i_read = read

RSN = bytes.fromhex("30140100000fac040100000fac040100000fac020c00")
def beacon(mac, ssid, ch, rsn=RSN, caps=0x431):
    return (b"\x80\0\0\0" + b"\xff" * 6 + mac * 2 + b"\0\0" + b"\0" * 8 + struct.pack("<HH", 100, caps) + bytes([0, len(ssid)]) +
            ssid + bytes.fromhex("010882848b960c121824") + bytes([3, 1, ch]) + rsn + bytes.fromhex("32043048606c"))
AP1, AP2, AP3 = b"\x02\x11\x22\x33\x44\x55", b"\x02\x11\x22\x33\x44\x66", b"\x02\x11\x22\x33\x44\x77"
for f, r in ((beacon(AP1, b"Home net", 6), -48), (beacon(AP2, b"Caf\xc3\xa9", 11, b"", 0x401), -71), (beacon(AP3, b"Home net", 1), -80)):
    check("beacon taken", L.t_beacon(f, len(f), ctypes.c_int(r), 4000) == 0)

e = Emu(ioctl); e.outcome = 1
h = e.handle()
def getter(t, kind):
    out = e.alloc(4); rc = e.call(0x4afc0, h, t, 0, out); return e.py(e.r32(out)) if not rc and e.r32(out) else hex(rc)

out = e.alloc(4); rc = e.call(0x4a6f4, h, out)
check("wifid finds en0 to be the Wi-Fi interface", rc == 0 and e.py(e.r32(out)) == ["en0"], hex(rc))
# The interface is taken for a Wi-Fi one, and its abilities read.
rc = e.call(0x4a93c, h, e.cf("en0"))
check("wifid binds to en0", rc == 0, hex(rc))
check("  and reads: AES and WPA2 only", e.rd(h + 40, 5) == b"\x08\x40\0\0\0", e.rd(h + 40, 5))
out = e.alloc(4); rc = e.call(0x4b324, h, out)
check("the radio is on", rc == 0 and e.r32(out) == 1, (hex(rc), e.r32(out)))
check("13 channels", [c["SUP_CHANNEL"] for c in getter(27, 0)] == list(range(1, 14)))

# The scan, as Settings has it done.
out = e.alloc(4); rc = e.call(0x4d218, h, out, e.cf({"SCAN_MERGE": False}))
nets = [e.o(x) for x in e.o(e.r32(out))] if not rc else []
got = [e.py(n) for n in ({k: v for k, v in x.items()} for x in nets)]
check("the scan gives three networks", len(got) == 3, (hex(rc), len(got)))
def net(mac): return next(x for x in e.o(e.r32(out)) if e.py(x)["BSSID"] == mac)
one = e.py(net("2:11:22:33:44:55")); two = e.py(net("2:11:22:33:44:66"))
check("  name", one["SSID"] == b"Home net" and one["SSID_STR"] == "Home net", one)
check("  a name with an accent", two["SSID_STR"] == "Café", two)
check("  channel, signal, noise, age", (one["CHANNEL"], one["RSSI"], one["NOISE"], one["AGE"]) == (6, -48, -92, 1000), one)
check("  rates", one["RATES"] == [1, 2, 5, 11, 6, 9, 12, 18, 24, 36, 48, 54], one["RATES"])
check("  protected with WPA2, by password", one.get("RSN_IE", {}).get("IE_KEY_RSN_AUTHSELS") == [2] and one["AP_MODE"] == 2, one)
check("  the open one is open", "RSN_IE" not in two and "WPA_IE" not in two, two)

b = getter(106, 0)
check("signal bounds for the page", isinstance(b, dict) and b["RSSI_MIN"] < b["RSSI_MAX"] < 0, b)
LIMIT = b["RSSI_THRESHOLD"] if isinstance(b, dict) else 10          # 10: Settings' own, without an answer
# The same the way Settings really asks: in the background, with its own options,
# at the phone's date (1969), up to the list wifid hands to its clients.
Emu.i_CFAbsoluteTimeGetCurrent = lambda s, *_: struct.unpack("<II", struct.pack("<d", -978307160.25))
Emu.i__CFRuntimeCreateInstance = lambda s, a, t, n, c: s.alloc(8 + n)
Emu.i_pthread_once = Emu.i_CFSetContainsValue = lambda s, *_: 0
def fn(name, h):                                        # one of ours, for Apple's code to call
    setattr(Emu, "i_" + name, h); e.imp.append("_" + name); return TRAP + 4 * (len(e.imp) - 1)
done, given = [], []
opts = e.cf({"SCAN_MERGE": 1, "SCAN_PHY_MODE": 14, "SCAN_NUM_SCANS": 1, "SCAN_TYPE": 1, "SCAN_MAXAGE": 2, "SCAN_RSSI_THRESHOLD": LIMIT,
             "SCAN_CHANNELS": [{"CHANNEL": c, "CHANNEL_FLAGS": 10} for c in range(1, 14)]})
e.w32(h + 32, fn("scanned", lambda s, *a: done.append(a) or 0))
rc = e.call(0x4e2b0, h, opts); L.t_scanned()
if not rc: e.call(0x53788, h)
check("a scan in the background ends without an error", len(done) == 1 and done[0][0] == 0, (hex(rc), done))
def finished(s, *a):                                    # (device, client, list, error)
    given.append((s.o(a[2]), a[3])); s.u.emu_stop()     # what follows needs the whole service
    return 0
dev = e.alloc(2048)
e.w32(dev + 8, h); e.w32(dev + 868, fn("finished", finished)); e.w32(dev + 972, e.cf([])); e.w32(dev + 964, opts)
if done: e.call(0x14474, dev, 0, done[0][3], 0)
names = [e.py(e.r32(n + 8))["SSID_STR"] for n in given[0][0]] if given else None
check("  and hands on every network", names == ["Home net", "Caf\u00e9"] and given[0][1] == 0, names)

# Joining: the key wifid makes from the password, and what it then sees.
def join(mac, password, flag=0): return e.call(0x4e7d8, h, net(mac), e.cf(password) if password else 0, flag, 0)
def current():                                          # what Settings shows as the network it is on
    out = e.alloc(4); rc = e.call(0x4fac8, h, out)
    return hex(rc) if rc or not e.r32(out) else e.py(e.r32(out))
check("on no network, for the page", isinstance(current(), str), current())
check("on no network yet", getter(9, 0)[:2] == "0x", getter(9, 0))
rc = join("2:11:22:33:44:55", "password123")
check("joins with a password", rc == 0, hex(rc))
check("  its key is the network's", bytes(L.t_pmk()[:32]) == hashlib.pbkdf2_hmac("sha1", b"password123", b"Home net", 4096, 32))
check("  network, address, channel, signal", (getter(1, 0), getter(9, 0), getter(4, 0)["CHANNEL"]) ==
      (b"Home net", "~2:11:22:33:44:55", 6), (getter(1, 0), getter(9, 0), getter(4, 0)))
r = getter(16, 0); print(r); check("  signal -48 dBm", r["RSSI_CTL_AGR"] == -48 and r.get("RSSI_CTL_LIST", [-48])[0] == -48, r)
c = current()
check("the page is told the network it is on", isinstance(c, dict) and (c["SSID_STR"], c["CHANNEL"], c["RSSI"]) == ("Home net", 6, -48) and "RSN_IE" in c, c)
e.call(0x4fb7c, h, 0, 0, 0)
check("  and that it is gone after leaving", isinstance(current(), str), current())
check("leaves", getter(9, 0)[:2] == "0x")
e.outcome = 21
rc = join("2:11:22:33:44:55", "password124")
check("a wrong password is told apart", struct.unpack("<i", struct.pack("<I", rc))[0] == 0xf0ac or (rc & 0xffff) == 0xf0ac, hex(rc))
e.outcome = 1
rc = join("2:11:22:33:44:66", None)
check("joins an open network", rc == 0 and not L.t_wpa2(), hex(rc))
check("nothing needed was missing", not e.unk - {"_pthread_cond_signal"}, e.unk)
print("asked for:", " ".join("%s%d" % ("" if g else "set ", t) for g, t in sorted(set(asked))))
print("%d failures" % fails)
sys.exit(fails != 0)
