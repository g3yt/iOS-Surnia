#!/usr/bin/env python3
"""Cydia with apt and dpkg on an iOS 6 root (2026-12-22).

    cydia.py fetch               the packages into fw/cydia (git-ignored), checked
    cydia.py install ROOT [LOG]  onto a mounted root; LOG: every path it added
    cydia.py remove ROOT LOG     takes those off again (not what Cydia installed later)
    cydia.py unstash ROOT        puts back the folders Cydia moved to /var/stash

The packages are saurik's own, from https://apt.saurik.com/ (Telesphoreo, the
last iOS 6 set); PACKAGES pins each one's SHA-256. They are unpacked as dpkg
would, with these differences:

  - a file iOS has is never replaced. firmware-sbin holds empty stand-ins for
    iOS's own fsck, mount, nvram: its scripts shuffle them on a phone.
  - no package script runs. The only work a fresh root needs from them is done
    here (Cydia's folders, its sources). Cydia's own would also move
    /Applications to /var/stash, for phones with a small system partition.
    Cydia itself did so at its first start (2026-12-22): apps may not read there,
    so Safari and Mail hung without /usr/share/icu until iOS ended them.
    /.cydia_no_stash keeps it from doing that; unstash undoes it.
  - an existing /var/lib/dpkg/status means it is there: nothing is touched.

"firmware" and the like (what packages depend on) are written here too; Cydia's
start job replaces them at each boot. No
Substrate (what tweaks need) yet: docs/FULL-IOS.md.
Standard library only.
"""
import gzip
import hashlib
import io
import lzma
import os
import plistlib
import stat
import sys
import tarfile
import urllib.parse
import urllib.request

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEBS = os.path.join(HERE, 'fw', 'cydia')
BASE = 'https://apt.saurik.com/debs/'
PACKAGES = {
    'apt7-key_0.7.25.3-3_iphoneos-arm.deb': '5f96dcc9778aea3d5f0a02a035f14426d257c2ffe328984c8226b48ae03b77ff',
    'apt7-lib_0.7.25.3-16_iphoneos-arm.deb': 'dc31276fb9c912c0b731f69abc49d29f5489bfc1f002a03014ca3d055183c985',
    'base_1-4_iphoneos-arm.deb': '447b0251ce391afdd70224402c07d0976f50b9f9fbc7f71258cdcd9683e5685d',
    'bash_4.0.44-16_iphoneos-arm.deb': 'f66313093e9ccadd856491aba8dbda0dd58a336663d1555641e4cf8c58010bef',
    'bzip2_1.0.5-8_iphoneos-arm.deb': 'ad0cb4b6333a32423bafbac36da54f149dbe395f1083a1bdeaded46fa545e7cc',
    'coreutils-bin_8.12-9_iphoneos-arm.deb': '9ebee84e65b1a3ccf76190286e24ca8b80081ba7b2deda7d31a6122d744292e2',
    'cydia-lproj_1.1.12_iphoneos-arm.deb': 'be77311b214122e5ff7dabd001c96b8cd8a4e479362f3163a557d8dd9b520f31',
    'cydia_1.1.29_iphoneos-arm.deb': 'e74854dc8892551fed817b5dd70c15052631009bfd6fab5d5134381f4be366a5',
    'darwintools_1-5_iphoneos-arm.deb': 'e188cb79f4065207463d1fab1ac69fb1be66d78c91df52c2149a97bb5bd24474',
    'debianutils_3.3.3ubuntu1-1p_iphoneos-arm.deb': '2d0f2b0e05bbd99c2ac3850dd68dc750f90d9d8ab8f60f91aab606c5efab707a',
    'diffutils_2.8.1-6_iphoneos-arm.deb': '308f3835cf81a3c519eaa89d5b8f8c6bfbbab03ab2fc486e8a9beac129ecdfb0',
    'dpkg_1.18.10-12_iphoneos-arm.deb': '87482e0c005a152f269f5c78a753ff514db5736b579cf870bd7dcba96f1463c2',
    'findutils_4.2.33-7_iphoneos-arm.deb': '6f0154ab3a0d8a04a128163c7ef49f0d425e1225f176fa16eca72a36492c48d0',
    'firmware-sbin_0-1_iphoneos-arm.deb': '17c2a22ee7e46d6d261967e4a75ba3f89062ca5f8f27f6bcaa870706c25e378e',
    'gnupg_1.4.8-4_iphoneos-arm.deb': '9ead71f65ad62e95b31cc821dd6e7b6a3dbd930a7a49e96f280a2988288f5187',
    'grep_2.5.4-3_iphoneos-arm.deb': 'd518772e85b0c2438371913de18678b60fc8c5f999aa3e16ed639b05245cf618',
    'gzip_1.6-7_iphoneos-arm.deb': '78a687909cbef8e67c2f1e706160aff67cab52d4409f21399208cd7cc84254bf',
    'lzma_4.32.7-5_iphoneos-arm.deb': 'eeb6f7a7859d3f5233bc422d01a54fbdde48490be438131ccbd14df4f24998e8',
    'ncurses_5.7-15_iphoneos-arm.deb': 'd8fa54475605a6c48c3b1647e936da4b11b5029890174c8cb19cc99b6216b3da',
    'org.thebigboss.repo.icons_1.0.deb': '30076cf7179cc1a25a8c33242b4ca6b8b70edf172d16b1368c232b16e4f93e9f',
    'pam-modules_36.1-5_iphoneos-arm.deb': 'c72d01a5b48b9d1ae91cbbed1e6d1b071ab4a5f806cc6f2f0f7edb889682640a',
    'pam_32.1-4_iphoneos-arm.deb': '5480e9721aec54d3e2c67b07cd676218947daa9d2120570a2bd243b4a0b86533',
    'readline_6.0-8_iphoneos-arm.deb': 'bc26a670d3e0987085b6296f4f94f60c540c2e0e77f52e637aee7b452d9d18c0',
    'sed_4.1.5-8_iphoneos-arm.deb': '60c88d55b75517d1673980819a5b95dc5787c089f9951d9232048e8ff289acf7',
    'shell-cmds_118-7_iphoneos-arm.deb': 'd5a2d17f76eb8d133d712401204da4f281127a9b929433f02b5d9541a64f7dd9',
    'system-cmds_433.8-14_iphoneos-arm.deb': '33f5bf0ad1360c5a5134d95cb329fe80b30738caee064b613a5101d141afdbe9',
    'tar_1.29-10_iphoneos-arm.deb': 'aab3c8563228b46e354eaffcead7eefe79d197a370d590952f37c6e99181941e',
    'uikittools_1.1.10_iphoneos-arm.deb': '84750a60a4fc16b36325041dd81da16d6d18ba48ad440d7a5f7836c07f146f8c',
}
SOURCES = '''deb http://apt.saurik.com/ ios/793.00 main
deb http://apt.thebigboss.org/repofiles/cydia/ stable main
'''


def deb(name):
    """The package's bytes, checked."""
    with open(os.path.join(DEBS, urllib.parse.quote(name)), 'rb') as f:
        b = f.read()
    if hashlib.sha256(b).hexdigest() != PACKAGES[name]:
        raise SystemExit('%s: not the file it should be; run: python3 tools/cydia.py fetch' % name)
    return b


def fetch():
    os.makedirs(DEBS, exist_ok=True)
    for name in PACKAGES:
        p = os.path.join(DEBS, urllib.parse.quote(name))
        if os.path.exists(p):
            with open(p, 'rb') as f:
                if hashlib.sha256(f.read()).hexdigest() == PACKAGES[name]:
                    continue
        q = urllib.request.Request(BASE + urllib.parse.quote(name, safe=':'), headers={'User-Agent': 'curl/8'})
        b = urllib.request.urlopen(q, timeout=60).read()
        if hashlib.sha256(b).hexdigest() != PACKAGES[name]:
            raise SystemExit('%s: wrong checksum, not kept' % name)
        with open(p, 'wb') as f:
            f.write(b)
    print('%d packages in %s, all checked' % (len(PACKAGES), DEBS))


def members(b):
    """An ar archive's {name: bytes}."""
    if b[:8] != b'!<arch>\n':
        raise SystemExit('not a package')
    out, p = {}, 8
    while p + 60 <= len(b):
        n = int(b[p + 48:p + 58])
        out[b[p:p + 16].decode().strip().rstrip('/')] = b[p + 60:p + 60 + n]
        p += 60 + n + (n & 1)
    return out


def tar(ar, what):
    for name, b in ar.items():
        if name.startswith(what + '.tar'):
            b = gzip.decompress(b) if name.endswith('.gz') else lzma.decompress(b) if name.endswith(('.lzma', '.xz')) else b
            return tarfile.open(fileobj=io.BytesIO(b))
    raise SystemExit('no %s in the package' % what)


def inside(root, path):
    """path on the phone -> path here, following the root's own links (/var, /etc)."""
    todo = [c for c in path.split('/') if c not in ('', '.')]
    at, hops = [], 0
    while todo:
        c = todo.pop(0)
        if c == '..':
            at = at[:-1]
            continue
        here = os.path.join(root, *at, c)
        if todo and os.path.islink(here):
            hops += 1
            if hops > 20:
                raise SystemExit('%s: too many links' % path)
            to = os.readlink(here)
            if to.startswith('/'):
                at = []
            todo = [x for x in to.split('/') if x not in ('', '.')] + todo
            continue
        at.append(c)
    return os.path.join(root, *at)


class Root:
    def __init__(self, root):
        self.root, self.added = root, []
        self.own = os.geteuid() == 0

    def note(self, p):
        self.added.append('/' + os.path.relpath(p, self.root))

    def done(self, p, uid, gid, mode=None):
        self.note(p)
        if self.own:
            os.lchown(p, uid, gid)
        if mode is not None:
            os.chmod(p, mode)                   # after chown, which clears set-id bits

    def folder(self, path, mode=0o755, uid=0, gid=0):
        p = inside(self.root, path)
        if os.path.isdir(p):
            return
        up = os.path.dirname(path.rstrip('/'))
        if up not in ('', '/'):
            self.folder(up)
        os.mkdir(p)
        self.done(p, uid, gid, mode)

    def file(self, path, b, mode=0o644, uid=0, gid=0):
        """False if something is already there with other contents."""
        self.folder(os.path.dirname(path))
        p = inside(self.root, path)
        if os.path.lexists(p):
            if os.path.islink(p) or not os.path.isfile(p) or open(p, 'rb').read() != b:
                return False
            self.done(p, uid, gid, mode)        # ours, from a run that was cut short
            return True
        with open(p, 'wb') as f:
            f.write(b)
        self.done(p, uid, gid, mode)
        return True

    def link(self, path, to):
        self.folder(os.path.dirname(path))
        p = inside(self.root, path)
        if os.path.lexists(p):
            if not os.path.islink(p) or os.readlink(p) != to:
                return False
        else:
            os.symlink(to, p)
        self.done(p, 0, 0)
        return True


def virtual(root):
    """The entries /usr/libexec/cydia/firmware.sh makes for this phone, but the "gsc" ones."""
    with open(os.path.join(root, 'System/Library/CoreServices/SystemVersion.plist'), 'rb') as f:
        ios = plistlib.load(f)['ProductVersion']
    return [(n, 'Package: %s\nEssential: yes\nStatus: install ok installed\nPriority: required\nSection: System\n'
                'Installed-Size: 0\nArchitecture: iphoneos-arm\nVersion: %s\nDescription: %s\n'
                'Maintainer: Jay Freeman (saurik) <saurik@saurik.com>\nTag: role::cydia\n%s' % (n, v, d, x))
            for n, v, d, x in (('firmware', ios, 'almost impressive Apple frameworks', 'Name: iOS Firmware\n'),
                               ('cy+os.ios', ios, 'virtual operating system dependency', ''),
                               ('cy+cpu.arm', '0', 'virtual CPU dependency', ''),
                               ('cy+model.iphone', '4.1', 'virtual model dependency', ''),
                               ('cy+kernel.darwin', '13.0.0', 'virtual kernel dependency', ''),
                               ('cy+lib.corefoundation', '793.00', 'virtual corefoundation dependency', ''))]


def install(root, log):
    if not os.path.isfile(os.path.join(root, 'System/Library/CoreServices/SystemVersion.plist')):
        raise SystemExit('%s: not an iOS root' % root)
    if os.path.exists(inside(root, '/var/lib/dpkg/status')):
        print('Cydia: already on the card, left as it is')
        return
    r, status, kept = Root(root), [], []
    for name in PACKAGES:
        ar = members(deb(name))
        control = tar(ar, 'control')
        info = {os.path.normpath(m.name): control.extractfile(m).read() for m in control if m.isfile()}
        fields = info.pop('control').decode('utf8').strip('\n').split('\n')
        pkg = next(f for f in fields if f.startswith('Package: ')).split()[1]
        data, listed = tar(ar, 'data'), ['/.']
        for m in data:
            path = '/' + os.path.normpath(m.name)
            if path in ('/.', '//.'):
                continue
            listed.append(path)
            if m.isdir():
                r.folder(path, m.mode & 0o7777, m.uid, m.gid)
            elif m.issym():
                if not r.link(path, m.linkname):
                    kept.append(path)
            elif m.isfile() or m.islnk():
                if not r.file(path, data.extractfile(m).read(), m.mode & 0o7777, m.uid, m.gid):
                    kept.append(path)
            else:
                raise SystemExit('%s: %s is neither file, folder nor link' % (name, path))
        r.file('/var/lib/dpkg/info/%s.list' % pkg, ('\n'.join(listed) + '\n').encode())
        for n, b in info.items():
            r.file('/var/lib/dpkg/info/%s.%s' % (pkg, n), b, 0o755 if n in ('preinst', 'postinst', 'prerm', 'postrm', 'extrainst_') else 0o644)
        fields.insert(1, 'Status: install ok installed')
        status.append('\n'.join(fields) + '\n')
    for n, text in virtual(root):
        r.file('/var/lib/dpkg/info/%s.list' % n, b'/.\n')
        status.append(text)
    for d in ('/var/lib/dpkg/updates', '/var/lib/dpkg/triggers', '/var/lib/dpkg/parts', '/var/cache/apt/archives/partial',
              '/var/lib/apt/lists/partial', '/var/log/apt'):
        r.folder(d)
    for d in ('/var/mobile/Library/Cydia', '/var/mobile/Library/Caches/com.saurik.Cydia',
              '/var/mobile/Library/Caches/com.saurik.Cydia/lists', '/var/mobile/Library/Caches/com.saurik.Cydia/lists/partial',
              '/var/mobile/Library/Caches/com.saurik.Cydia/archives', '/var/mobile/Library/Caches/com.saurik.Cydia/archives/partial'):
        r.folder(d, 0o755, 501, 501)
    r.file('/var/lib/dpkg/available', b'')
    r.file('/var/lib/cydia/firmware.ver', b'6\n')               # else its first start rebuilds the app list
    src = inside(root, '/etc/apt/sources.list.d/cydia.list')    # empty in the package
    with open(src, 'w') as f:
        f.write(SOURCES)
    if log:
        with open(log, 'w') as f:
            f.write('\n'.join(r.added + ['/private/var/lib/dpkg/status']) + '\n')
    # last: from here on it counts as installed
    r.file('/var/lib/dpkg/status', ('\n'.join(status) + '\n').encode())
    print('Cydia: %d packages, %d paths added; left as iOS has them: %s' % (len(PACKAGES), len(r.added), ' '.join(kept) or 'none'))


def unstash(root):
    """Each _.XXXXXX.lnk names the folder that _.XXXXXX/<its name> was. Only renames,
    and only over the link Cydia left; anything else found is reported and kept."""
    bad = 0
    for store in ('/private/var/db/stash', '/private/var/stash'):
        s = inside(root, store)
        if os.path.islink(s) or not os.path.isdir(s):
            continue
        for lnk in sorted(n for n in os.listdir(s) if n.startswith('_.') and n.endswith('.lnk')):
            with open(os.path.join(s, lnk)) as f:
                path = f.read().strip()
            box = os.path.join(s, lnk[:-4])
            name = os.path.basename(path)
            kept, home = os.path.join(box, name), inside(root, path)
            if not path.startswith('/') or not name or name == '..':
                raise SystemExit('unstash: %s names no folder' % lnk)
            if os.path.isdir(kept):
                if os.path.islink(home) and os.readlink(home).endswith('stash/%s/%s' % (lnk[:-4], name)):
                    os.unlink(home)
                if os.path.lexists(home):
                    print('unstash: %s is there already; the other copy stays in %s' % (path, box))
                    bad += 1
                    continue
                os.rename(kept, home)           # also when a run ended between the two
                print('unstash: %s is back in its place' % path)
            if os.path.isdir(home) and not os.path.islink(home):
                if os.path.isdir(box):
                    os.rmdir(box)
                os.unlink(os.path.join(s, lnk))
            if os.path.lexists(home + '.moved'):
                print('unstash: %s.moved is left over from an interrupted move' % path)
        if not os.listdir(s):
            os.rmdir(s)
            link = inside(root, '/private/var/stash')
            if os.path.islink(link):
                os.unlink(link)
    for path in ('/Applications', '/usr/share', '/usr/include', '/Library/Ringtones', '/Library/Wallpaper'):
        if os.path.islink(inside(root, path)):
            print('unstash: %s is still a link to %s' % (path, os.readlink(inside(root, path))))
            bad += 1
    flag = os.path.join(root, '.cydia_no_stash')
    if not os.path.lexists(flag):
        open(flag, 'w').close()
        os.chmod(flag, 0o644)
        if os.geteuid() == 0:
            os.chown(flag, 0, 0)
    if bad:
        raise SystemExit('unstash: %d things need a look; nothing was deleted' % bad)


def remove(root, log):
    n = 0
    for path in reversed(open(log).read().split('\n')):
        p = os.path.join(root, path.lstrip('/'))
        if not path or not os.path.lexists(p):
            continue
        try:
            os.rmdir(p) if stat.S_ISDIR(os.lstat(p).st_mode) else os.unlink(p)
            n += 1
        except OSError:
            pass                                # a folder with something later in it
    print('Cydia: %d paths removed' % n)


if __name__ == '__main__':
    a = sys.argv[1:]
    if a == ['fetch']:
        fetch()
    elif len(a) in (2, 3) and a[0] == 'install':
        install(a[1], a[2] if len(a) == 3 else None)
    elif len(a) == 2 and a[0] == 'unstash':
        unstash(a[1])
    elif len(a) == 3 and a[0] == 'remove':
        remove(a[1], a[2])
    else:
        raise SystemExit(__doc__)
