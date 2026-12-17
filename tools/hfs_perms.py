#!/usr/bin/env python3
"""Copy owners, groups and modes from one HFS+/HFSX image's catalog to another's.

    hfs_perms.py SRC.img DST.img [--check]
    hfs_perms.py --set DST.img PATH=UID:GID:MODE...

Used to build the surnia root filesystem RAM disk without root: the trimmed
iOS root is copied with ditto into a fresh, compact HFSX image (as a normal
user, so every new file is owned by that user and setuid bits are dropped),
then this tool writes each path's BSD info (owner, group, admin/owner flags,
mode) from the original image's catalog into the new one, in place. launchd
skips LaunchDaemon plists that are not owned by root, so this matters.

Paths are matched by name from the root folder. Hard links (files of type
'hlnk', creator 'hfs+') are followed to their iNode files, whose numbers
differ between the images. A path missing from SRC, or whose file type
(S_IFMT) differs, is reported and left alone. --check only reports.

Images are raw: either a bare HFS+ volume (hdiutil -layout NONE, UDRW or
UDTO) or one with an Apple partition map, using the first Apple_HFS(X)
partition. The volume must be unmounted. Only the catalog's leaf records
are rewritten, at fixed offsets: no B-tree structure changes.

--set gives files that are not in Apple's image (surnia's own, such as
surniamon and its launchd job) an explicit owner, group and permission bits
(octal; the file type bits are kept).
"""
import struct
import sys

S_IFMT = 0o170000


def find_volume(f):
    """Byte offset of the HFS+ volume in a raw image."""
    f.seek(1024)
    if f.read(2) in (b"H+", b"HX"):
        return 0
    f.seek(0)
    ddm = f.read(512)
    if ddm[:2] != b"ER":
        raise ValueError("no HFS+ volume header and no Apple partition map")
    blk = struct.unpack_from(">H", ddm, 2)[0]
    for n in range(1, 64):
        f.seek(n * blk)
        e = f.read(512)
        if e[:2] != b"PM":
            break
        start = struct.unpack_from(">I", e, 8)[0]
        typ = e[48:80].split(b"\0")[0]
        if typ in (b"Apple_HFS", b"Apple_HFSX"):
            f.seek(start * blk + 1024)
            if f.read(2) in (b"H+", b"HX"):
                return start * blk
    raise ValueError("no HFS+ partition in the partition map")


class Catalog:
    def __init__(self, path, writable=False):
        self.f = open(path, "r+b" if writable else "rb")
        self.base = find_volume(self.f)
        self.f.seek(self.base + 1024)
        vh = self.f.read(512)
        self.bs = struct.unpack_from(">I", vh, 40)[0]
        o = 112 + 2 * 80                     # catalogFile fork
        lsize, _clump, total = struct.unpack_from(">QII", vh, o)
        self.extents = [struct.unpack_from(">II", vh, o + 16 + 8 * k) for k in range(8)]
        if sum(c for _s, c in self.extents) != total:
            raise ValueError(f"{path}: catalog has overflow extents (not handled)")
        self.size = lsize
        hdr = self.read_bytes(0, 512)
        (self.first_leaf,) = struct.unpack_from(">I", hdr, 14 + 10)
        (self.node_size,) = struct.unpack_from(">H", hdr, 14 + 18)

    def fork_off(self, pos):
        for start, count in self.extents:
            n = count * self.bs
            if pos < n:
                return self.base + start * self.bs + pos
            pos -= n
        raise ValueError("offset past the catalog")

    def read_bytes(self, pos, n):
        self.f.seek(self.fork_off(pos))
        return self.f.read(n)

    def node(self, i):
        # A node never straddles extents: extents are whole blocks and nodes are
        # at most one block or a divisor of the block size here; check anyway.
        a = self.fork_off(i * self.node_size)
        b = self.fork_off(i * self.node_size + self.node_size - 1)
        if b - a != self.node_size - 1:
            raise ValueError("catalog node straddles extents")
        self.f.seek(a)
        return bytearray(self.f.read(self.node_size)), a

    def records(self):
        """(node, file offset, record offset in node, parentID, name, record type)."""
        i = self.first_leaf
        while i:
            nd, at = self.node(i)
            flink, _blink, kind, _h, nrec = struct.unpack_from(">IIbBH", nd, 0)
            if kind != -1:
                raise ValueError(f"node {i} is not a leaf node")
            for r in range(nrec):
                (ro,) = struct.unpack_from(">H", nd, self.node_size - 2 * (r + 1))
                klen, parent, nlen = struct.unpack_from(">HIH", nd, ro)
                name = nd[ro + 8:ro + 8 + 2 * nlen].decode("utf-16-be")
                rec = ro + 2 + klen
                (rtype,) = struct.unpack_from(">H", nd, rec)
                yield nd, at, rec, parent, name, rtype
            i = flink


def scan(cat):
    """Paths -> (record file offset, id, type, BSD info bytes, file type, creator, special)."""
    ids = {}
    items = []
    for nd, at, rec, parent, name, rtype in cat.records():
        if rtype not in (1, 2):
            continue
        (cnid,) = struct.unpack_from(">I", nd, rec + 8)
        ids[cnid] = (parent, name)
        perm = bytes(nd[rec + 32:rec + 48])
        ftype = creator = b""
        if rtype == 2:
            ftype, creator = nd[rec + 48:rec + 52], nd[rec + 52:rec + 56]
        items.append((cnid, at + rec, rtype, perm, bytes(ftype), bytes(creator)))

    def path(cnid):
        parts = []
        while cnid != 2:
            if cnid not in ids:
                return None
            parent, name = ids[cnid]
            parts.append(name)
            cnid = parent
        return "/" + "/".join(reversed(parts))

    out = {}
    for cnid, off, rtype, perm, ftype, creator in items:
        p = path(cnid)
        if p is not None:
            out[p] = (off, cnid, rtype, perm, ftype, creator)
    return out


def inode_path(entries, special):
    for p in entries:
        if p.endswith(f"/iNode{special}") and "HFS+ Private Data" in p:
            return p
    return None


def set_perms(img, specs):
    """--set: PATH=UID:GID:MODE for each spec; returns the exit status."""
    cat = Catalog(img, writable=True)
    dst = scan(cat)
    bad = 0
    for spec in specs:
        path, _, own = spec.partition("=")
        try:
            uid, gid, mode = own.split(":")
            uid, gid, mode = int(uid), int(gid), int(mode, 8)
        except ValueError:
            print(f"bad spec (want PATH=UID:GID:OCTALMODE): {spec}", file=sys.stderr)
            bad += 1
            continue
        d = dst.get(path)
        if d is None:
            print(f"not in the image: {path}", file=sys.stderr)
            bad += 1
            continue
        owner, group, aflags, oflags, old, special = struct.unpack(">IIBBHI", d[3])
        new = struct.pack(">IIBBHI", uid, gid, aflags, oflags, (old & S_IFMT) | (mode & 0o7777), special)
        cat.f.seek(d[0] + 32)
        cat.f.write(new)
        print(f"{path}: {uid}:{gid} {(old & S_IFMT) | (mode & 0o7777):o}")
    cat.f.flush()
    return 1 if bad else 0


def main():
    if sys.argv[1:2] == ["--set"]:
        if len(sys.argv) < 4:
            print(__doc__.strip().splitlines()[3].strip(), file=sys.stderr)
            return 2
        return set_perms(sys.argv[2], sys.argv[3:])
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    check = "--check" in sys.argv[1:]
    if len(args) != 2:
        print(__doc__.strip().splitlines()[2].strip(), file=sys.stderr)
        return 2
    src = scan(Catalog(args[0]))
    dcat = Catalog(args[1], writable=not check)
    dst = scan(dcat)

    def bsd(perm):
        owner, group, aflags, oflags, mode, special = struct.unpack(">IIBBHI", perm)
        return owner, group, aflags, oflags, mode, special

    pairs = []
    for p, d in dst.items():
        s = src.get(p)
        if s is None:
            continue
        pairs.append((p, s, d))
        if d[4] == b"hlnk" and d[5] == b"hfs+" and s[4] == b"hlnk" and s[5] == b"hfs+":
            si = inode_path(src, bsd(s[3])[5])
            di = inode_path(dst, bsd(d[3])[5])
            if si and di:
                pairs.append((p + " (inode)", src[si], dst[di]))

    changed = missing = mismatched = 0
    for p, s, d in pairs:
        so, sg, sa, sof, sm, _ss = bsd(s[3])
        do_, dg, da, dof, dm, ds = bsd(d[3])
        if (sm & S_IFMT) != (dm & S_IFMT) or s[2] != d[2]:
            print(f"type differs, left alone: {p} ({sm:o} vs {dm:o})")
            mismatched += 1
            continue
        new = struct.pack(">IIBBHI", so, sg, sa, sof, sm, ds)
        if new != d[3]:
            changed += 1
            if not check:
                dcat.f.seek(d[0] + 32)
                dcat.f.write(new)
    for p in dst:
        if p not in src and "HFS+ Private Data" not in p:
            missing += 1
            print(f"not in the source image: {p}")
    if not check:
        dcat.f.flush()
    print(f"hfs_perms: {len(dst)} records, {changed} {'to change' if check else 'changed'}, "
          f"{missing} not in source, {mismatched} type mismatches")
    return 1 if mismatched else 0


if __name__ == "__main__":
    sys.exit(main())
