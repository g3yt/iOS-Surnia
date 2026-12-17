#!/usr/bin/env python3
"""IMG3 container tool (iOS 4-6 firmware: kernelcache, DeviceTree, iBoot).

    img3.py info    FILE.img3
    img3.py decrypt FILE.img3 -o OUT --iv HEX --key HEX [--kbag HEX] [--decompress]
    img3.py decrypt FILE.img3 -o OUT --keys keys.json [--decompress]

--keys takes the ipsw.me v4 keys JSON for the build (the entry whose
"filename" matches FILE's name is used). Keys are checked before use: the
KBAG recorded with the key must equal the KBAG inside the file. With
--decompress, a "complzss" payload (kernelcache) is unpacked and its
Adler-32 verified, so a wrong key cannot pass silently.

Decryption runs through the system `openssl` (AES-CBC, no padding). The
ciphertext is the DATA tag body *including* its padding (whole blocks),
truncated afterwards to the tag's data length.
Nothing produced here may be committed: it is Apple's code.
"""
import argparse
import json
import os
import struct
import subprocess
import sys
import zlib

IMG3_MAGIC = b"3gmI"
# Tag bodies including their padding, from the last parse(). DATA is
# encrypted in whole AES blocks that run into the tag's padding, so the
# last partial block can only be decrypted with those padding bytes.
padded = {}


def tag_name(raw):
    return raw[::-1].decode("ascii", "replace")


def parse(blob):
    if blob[:4] != IMG3_MAGIC:
        raise ValueError("not an IMG3 file")
    full, _nopack, _sigarea, ident = struct.unpack_from("<III4s", blob, 4)
    if full > len(blob):
        raise ValueError("IMG3 truncated")
    tags = []
    padded.clear()
    off = 20
    while off + 12 <= full:
        magic, total, dlen = struct.unpack_from("<4sII", blob, off)
        if total < 12 or off + total > full or dlen > total - 12:
            raise ValueError(f"bad tag at {off:#x}")
        tags.append((tag_name(magic), blob[off + 12:off + 12 + dlen]))
        padded[tag_name(magic)] = (blob[off + 12:off + total], dlen)
        off += total
    return tag_name(ident), tags


def kbags(tags):
    """[(crypt_state, aes_bits, iv, key)] from KBAG tags."""
    out = []
    for name, data in tags:
        if name == "KBAG":
            state, bits = struct.unpack_from("<II", data, 0)
            klen = bits // 8
            out.append((state, bits, data[8:24], data[24:24 + klen]))
    return out


def aes_cbc_decrypt(data, key, iv):
    whole = len(data) // 16 * 16
    cipher = {16: "aes-128-cbc", 24: "aes-192-cbc", 32: "aes-256-cbc"}[len(key)]
    res = subprocess.run(["openssl", "enc", "-d", f"-{cipher}", "-nopad", "-K", key.hex(), "-iv", iv.hex()],
                         input=data[:whole], capture_output=True, check=True)
    return res.stdout + data[whole:]


def lzss_decompress(src, out_size):
    """Apple's LZSS (Okumura; N=4096, F=18, THRESHOLD=2, ring filled with spaces)."""
    N, F, TH = 4096, 18, 2
    ring = bytearray(b" " * (N - F) + b"\0" * F)
    r = N - F
    out = bytearray()
    i = 0
    n = len(src)
    flags = 0
    while i < n and len(out) < out_size:
        flags >>= 1
        if not flags & 0x100:
            flags = src[i] | 0xFF00
            i += 1
            if i >= n:
                break
        if flags & 1:
            c = src[i]
            i += 1
            out.append(c)
            ring[r] = c
            r = (r + 1) & (N - 1)
        else:
            if i + 1 >= n:
                break
            a, b = src[i], src[i + 1]
            i += 2
            pos = a | ((b & 0xF0) << 4)
            length = (b & 0x0F) + TH
            for k in range(length + 1):
                c = ring[(pos + k) & (N - 1)]
                out.append(c)
                ring[r] = c
                r = (r + 1) & (N - 1)
    return bytes(out[:out_size])


def uncomplzss(blob):
    if blob[:8] != b"complzss":
        raise ValueError("payload is not complzss")
    adler, usize, csize = struct.unpack_from(">III", blob, 8)
    data = lzss_decompress(blob[0x180:0x180 + csize], usize)
    if len(data) != usize:
        raise ValueError(f"LZSS gave {len(data)} bytes, header says {usize}")
    if zlib.adler32(data) != adler:
        raise ValueError("Adler-32 mismatch after decompression (wrong key?)")
    return data


def load_keys(path, filename):
    with open(path) as f:
        doc = json.load(f)
    base = os.path.basename(filename)
    for k in doc.get("keys", []):
        if os.path.basename(k.get("filename") or "") == base:
            return bytes.fromhex(k["iv"]), bytes.fromhex(k["key"]), bytes.fromhex(k.get("kbag") or "")
    raise SystemExit(f"no key entry for {base} in {path}")


def cmd_info(args):
    with open(args.file, "rb") as f:
        ident, tags = parse(f.read())
    print(f"type {ident}")
    for name, data in tags:
        print(f"  {name}  {len(data):#x} bytes")
    for state, bits, iv, key in kbags(tags):
        print(f"  KBAG state {state} AES-{bits} (wrapped with the device GID key): {(iv + key).hex()}")
    return 0


def cmd_decrypt(args):
    with open(args.file, "rb") as f:
        ident, tags = parse(f.read())
    data = next((d for n, d in tags if n == "DATA"), None)
    if data is None:
        raise SystemExit("no DATA tag")

    if args.keys:
        iv, key, kbag = load_keys(args.keys, args.file)
    else:
        iv, key = bytes.fromhex(args.iv), bytes.fromhex(args.key)
        kbag = bytes.fromhex(args.kbag) if args.kbag else b""
    file_kbags = [(iv_ + key_) for st, _, iv_, key_ in kbags(tags) if st == 1] or \
                 [(iv_ + key_) for _, _, iv_, key_ in kbags(tags)]
    if kbag and file_kbags and kbag != file_kbags[0]:
        raise SystemExit("the key's KBAG does not match this file's KBAG: wrong build or device")

    if file_kbags:
        body, dlen = padded["DATA"]
        plain = aes_cbc_decrypt(body, key, iv)[:dlen]
    else:
        plain = data
    if args.decompress:
        plain = uncomplzss(plain)
    with open(args.output, "wb") as f:
        f.write(plain)
    print(f"{ident}: {len(plain)} bytes -> {args.output}" + (" (KBAG matched)" if kbag else ""))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    i = sub.add_parser("info")
    i.add_argument("file")
    d = sub.add_parser("decrypt")
    d.add_argument("file")
    d.add_argument("-o", "--output", required=True)
    d.add_argument("--keys")
    d.add_argument("--iv")
    d.add_argument("--key")
    d.add_argument("--kbag")
    d.add_argument("--decompress", action="store_true")
    args = ap.parse_args(argv)
    if args.cmd == "decrypt" and not args.keys and not (args.iv and args.key):
        ap.error("decrypt needs --keys or --iv and --key")
    return cmd_info(args) if args.cmd == "info" else cmd_decrypt(args)


if __name__ == "__main__":
    sys.exit(main())
