#!/usr/bin/env python3
"""netprefs.py VOLUME [remove]: a network service for en0 (the port's Wi-Fi
interface, kext/msmaudio/wlanif.c) in iOS's network settings on the card:
address, router and name servers by DHCP. Everything else in the file is kept;
a second run changes nothing. iOS makes no such service itself, since en0 is not
an IOKit interface. Also has Apple's Wi-Fi service and the Settings page say in
the system log what they do (their own switches); "remove" turns that off."""
import os, plistlib, sys

SERVICE = "5355524E-4941-4E45-5430-000000000001"
SET = "5355524E-4941-4E45-5430-000000000002"


def apply(d):
    services = d.setdefault("NetworkServices", {})
    services[SERVICE] = {
        "UserDefinedName": "Wi-Fi",
        "Interface": {"DeviceName": "en0", "Hardware": "AirPort", "Type": "Ethernet", "UserDefinedName": "Wi-Fi"},
        "IPv4": {"ConfigMethod": "DHCP"},
        "DNS": {},
        "Proxies": {},
    }
    sets = d.setdefault("Sets", {})
    current = d.get("CurrentSet", "").rpartition("/")[2]
    if current not in sets:
        current = SET
        sets[SET] = {"UserDefinedName": "Automatic"}
        d["CurrentSet"] = "/Sets/" + SET
    net = sets[current].setdefault("Network", {})
    net.setdefault("Service", {})[SERVICE] = {"__LINK__": "/NetworkServices/" + SERVICE}
    order = net.setdefault("Global", {}).setdefault("IPv4", {}).setdefault("ServiceOrder", [])
    if SERVICE not in order:
        order.insert(0, SERVICE)


def remove(d):
    d.get("NetworkServices", {}).pop(SERVICE, None)
    for s in d.get("Sets", {}).values():
        net = s.get("Network", {})
        net.get("Service", {}).pop(SERVICE, None)
        order = net.get("Global", {}).get("IPv4", {}).get("ServiceOrder", [])
        if SERVICE in order:
            order.remove(SERVICE)
    if d.get("Sets", {}).pop(SET, None) is not None and d.get("CurrentSet") == "/Sets/" + SET:
        del d["CurrentSet"]
    for k in ("NetworkServices", "Sets"):
        if k in d and not d[k]:
            del d[k]


# Apple's own switches: file under private/var, key, value, owner.
LOGGING = (
    ("Managed Preferences/mobile/com.apple.MobileWiFi.debug.plist", "WiFiManagerLoggingEnabled", "true"),
    ("mobile/Library/Preferences/com.apple.preferences.plist", "WiFiLogging", True),
)


def logging(volume, on):
    for name, key, value in LOGGING:
        path = os.path.join(volume, "private/var", name)
        d, fmt = {}, plistlib.FMT_BINARY
        if os.path.exists(path):
            with open(path, "rb") as f:
                raw = f.read()
            d = plistlib.loads(raw)
            fmt = plistlib.FMT_BINARY if raw.startswith(b"bplist") else plistlib.FMT_XML
        if d.get(key) == (value if on else None):
            continue
        d.pop(key, None)
        if on:
            d[key] = value
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path + ".new", "wb") as f:
            plistlib.dump(d, f, fmt=fmt)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(path + ".new", 0o644)
        if os.geteuid() == 0:
            os.chown(path + ".new", 501, 501)       # mobile
        os.replace(path + ".new", path)
        print("Wi-Fi log switch %s: %s" % (key, "on" if on else "off"))


def main():
    logging(sys.argv[1], sys.argv[2:] != ["remove"])
    path = os.path.join(sys.argv[1], "private/var/preferences/SystemConfiguration/preferences.plist")
    d, fmt = {}, plistlib.FMT_XML
    if os.path.exists(path):
        with open(path, "rb") as f:
            raw = f.read()
        d = plistlib.loads(raw)
        fmt = plistlib.FMT_BINARY if raw.startswith(b"bplist") else plistlib.FMT_XML
    before = plistlib.dumps(d)
    (remove if sys.argv[2:] == ["remove"] else apply)(d)
    if plistlib.dumps(d) == before:
        print("network settings: nothing to change")
        return
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + ".new", "wb") as f:
        plistlib.dump(d, f, fmt=fmt)
        f.flush()
        os.fsync(f.fileno())
    os.chmod(path + ".new", 0o644)
    if os.geteuid() == 0:
        os.chown(path + ".new", 0, 0)
    os.rename(path + ".new", path)
    print("network settings: en0 " + ("removed" if sys.argv[2:] == ["remove"] else "asks for its address (DHCP)"))


main()
