#!/usr/bin/env python3
"""wifinet.py: fw/wcnss.net, the network an image joins (make bootimg WCNNET=),
from fw/wifi.conf (line 1 its name, line 2 its password). Holds the name and the
WPA2 key worked out from both, not the password. Neither file is ever committed
(fw/ is ignored), and nothing of them is printed."""
import hashlib, os, struct, sys

FW = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fw")
with open(os.path.join(FW, "wifi.conf"), encoding="utf-8") as f:
    lines = f.read().split("\n")
name, password = lines[0].encode(), (lines[1] if len(lines) > 1 else "").encode()
if not 1 <= len(name) <= 32 or not 8 <= len(password) <= 63:
    sys.exit("fw/wifi.conf: line 1 the network's name (1-32 bytes), line 2 its password (8-63 characters)")
key = hashlib.pbkdf2_hmac("sha1", password, name, 4096, 32)
fd = os.open(os.path.join(FW, "wcnss.net"), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
os.fchmod(fd, 0o600)
os.write(fd, b"WNET" + struct.pack("<I", len(name)) + name.ljust(32, b"\0") + key)
os.close(fd)
print("fw/wcnss.net written")
