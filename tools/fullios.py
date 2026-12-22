#!/usr/bin/env python3
"""Put back the parts of iOS 6.1.3 that tools/rootfs_trim.sh left out.

    fullios.py FULL CARD [--siri] [--dry-run] [--log FILE]
    fullios.py --remove FILE CARD

FULL is Apple's complete root filesystem, mounted read-only with ownership on
(fw/rootfs/rootfs.udif.dmg); CARD is the card's mounted root. The trim was for
a root in RAM; the card has room for everything (about 700 MB).

Only paths that are missing on the card are copied (ditto: owners, modes and
HFS compression kept), and only inside the places the trim cut (SCOPE), so
nothing the port changed or took away on purpose comes back: keybagd's job,
VirtualAudio, locationd's job. Not copied: baseband and boot firmware updates
(usr/standalone/update), /Developer, and Siri (its servers no longer answer
iOS 6, and without it holding Home opens Voice Control) unless --siri.

New apps are registered as `uicache` does (addapp.py), and SpringBoard's saved
icon layout is moved aside (.surnia-old), so it starts from Apple's own.

The path being copied is noted on the card first (private/var/surnia-full.now):
after an interrupted run it is copied again from the start. What was added is
appended to --log; --remove deletes the paths in such a file.

Standard library only; run as root for real owners (sd_update.sh does).
"""
import contextlib
import io
import os
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import addapp  # noqa: E402

SIRI = ['System/Library/Assistant', 'System/Library/SpringBoardPlugins/Assistant.uibundle']
SCOPE = [
    'Applications',
    'Library/Ringtones',
    'Library/Wallpaper',
    'System/Library/CoreServices/VoiceOverTouch.app',
    'System/Library/Fonts/Cache',
    'System/Library/Frameworks/CoreLocation.framework/Support/factory.db',
    'System/Library/Frameworks/GameKit.framework',
    'System/Library/LinguisticData',
    'System/Library/PrivateFrameworks/CoreHandwriting.framework',
    'System/Library/PrivateFrameworks/GeoServices.framework',
    'System/Library/PrivateFrameworks/ProofReader.framework',
    'System/Library/PrivateFrameworks/SportsWorkout.framework',
    'System/Library/PrivateFrameworks/VoiceServices.framework',
    'System/Library/TextInput',
    'private/var/mobile/Library/PreinstalledAssets',
    'usr/share/langid',
    'usr/share/mecabra',
    'usr/share/tokenizer',
]
NOW = 'private/var/surnia-full.now'
CACHE = 'private/var/mobile/Library/Caches/com.apple.mobile.installation.plist'
ICONS = 'private/var/mobile/Library/SpringBoard/IconState.plist'


def missing(full, card, rel, out):
    """The topmost paths under rel that FULL has and CARD does not."""
    s, d = os.path.join(full, rel), os.path.join(card, rel)
    if not os.path.lexists(s):
        return
    if not os.path.lexists(d):
        out.append(rel)
    elif os.path.isdir(s) and not os.path.islink(s) and os.path.isdir(d) and not os.path.islink(d):
        for n in sorted(os.listdir(s)):
            missing(full, card, os.path.join(rel, n), out)


def parents(full, card, rel):
    """rel's missing parent folders, with Apple's owner and mode."""
    parts = os.path.dirname(rel).split('/')
    for i in range(1, len(parts) + 1):
        p = '/'.join(parts[:i])
        d = os.path.join(card, p)
        if p and not os.path.isdir(d):
            st = os.stat(os.path.join(full, p))
            os.mkdir(d)
            own(d, st)


def own(path, st):
    if os.geteuid() == 0:
        os.lchown(path, st.st_uid, st.st_gid)
    if not os.path.islink(path):
        os.chmod(path, st.st_mode & 0o7777)


def delete(path):
    if os.path.islink(path) or os.path.isfile(path):
        os.remove(path)
    elif os.path.isdir(path):
        shutil.rmtree(path)


def copy(full, card, rel):
    s, d = os.path.join(full, rel), os.path.join(card, rel)
    if os.path.islink(s):
        os.symlink(os.readlink(s), d)
        own(d, os.lstat(s))
    else:
        subprocess.run(['/usr/bin/ditto', s, d], check=True)


def verify(full, card, rel):
    """Everything under rel is there with the same type, size, mode and owner."""
    bad, n = [], 0
    root = os.geteuid() == 0
    todo = [rel]
    while todo:
        r = todo.pop()
        n += 1
        a = os.lstat(os.path.join(full, r))
        try:
            b = os.lstat(os.path.join(card, r))
        except OSError:
            bad.append(r + ': missing')
            continue
        isdir = os.path.isdir(os.path.join(full, r)) and not os.path.islink(os.path.join(full, r))
        if (a.st_mode | 0o6000) != (b.st_mode | 0o6000) or (root and a.st_mode != b.st_mode):
            bad.append('%s: mode %o, not %o' % (r, b.st_mode, a.st_mode))
        if not isdir and a.st_size != b.st_size:
            bad.append('%s: %d bytes, not %d' % (r, b.st_size, a.st_size))
        if root and (a.st_uid, a.st_gid) != (b.st_uid, b.st_gid):
            bad.append('%s: owner %d:%d, not %d:%d' % (r, b.st_uid, b.st_gid, a.st_uid, a.st_gid))
        if isdir:
            todo += [os.path.join(r, x) for x in os.listdir(os.path.join(full, r))]
    return n, bad


def remove(listfile, card):
    with open(listfile) as f:
        rels = [x.rstrip('\n') for x in f if x.strip()]
    for rel in rels:
        if rel.startswith('/') or '..' in rel.split('/') or not any(
                rel == s or rel.startswith(s + '/') for s in SCOPE + SIRI):
            raise SystemExit('%s: not one of ours; nothing more removed' % rel)
        delete(os.path.join(card, rel))
    print('fullios: %d paths removed; the apps leave the Home Screen once iOS rescans' % len(rels))


def main(argv):
    if len(argv) == 4 and argv[1] == '--remove':
        return remove(argv[2], argv[3])
    log = None
    args = argv[1:]
    if '--log' in args:
        i = args.index('--log')
        log = args[i + 1]
        del args[i:i + 2]
    flags = {a for a in args if a.startswith('--')}
    args = [a for a in args if not a.startswith('--')]
    if len(args) != 2 or flags - {'--siri', '--dry-run'}:
        raise SystemExit(__doc__)
    full, card = args
    for r in (full, card):
        if not os.path.isfile(os.path.join(r, 'System/Library/CoreServices/SystemVersion.plist')):
            raise SystemExit('%s: not an iOS root' % r)
    with open(os.path.join(full, 'System/Library/CoreServices/SystemVersion.plist'), 'rb') as a, \
            open(os.path.join(card, 'System/Library/CoreServices/SystemVersion.plist'), 'rb') as b:
        if a.read() != b.read():
            raise SystemExit('the card and the full system are not the same iOS version')
    now = os.path.join(card, NOW)
    if os.path.exists(now) and '--dry-run' not in flags:
        with open(now) as f:
            rel = f.read().strip()
        if rel and any(rel == s or rel.startswith(s + '/') for s in SCOPE + SIRI):
            print('fullios: %s was interrupted last time; copying it again' % rel)
            delete(os.path.join(card, rel))
        os.remove(now)
    todo = []
    for rel in SCOPE + (SIRI if '--siri' in flags else []):
        missing(full, card, rel, todo)
    size = 0
    for rel in todo:
        p = os.path.join(full, rel)
        size += int(subprocess.run(['/usr/bin/du', '-sk', p], capture_output=True, text=True).stdout.split()[0])
    st = os.statvfs(card)
    free = st.f_bavail * st.f_frsize // 1024
    print('fullios: %d paths to add, %d MB; %d MB free on the card' % (len(todo), size // 1024, free // 1024))
    if size + 200 * 1024 > free:
        raise SystemExit('fullios: not enough room on the card (tools/sd_grow.py); nothing added')
    if '--dry-run' in flags:
        for rel in todo:
            print('  ' + rel)
        return
    files, bad = 0, []
    for k, rel in enumerate(todo):
        parents(full, card, rel)
        with open(now, 'w') as f:
            f.write(rel + '\n')
        copy(full, card, rel)
        n, b = verify(full, card, rel)
        files += n
        bad += b
        if log:
            with open(log, 'a') as f:
                f.write(rel + '\n')
        if k % 100 == 99:
            print('fullios: %d of %d' % (k + 1, len(todo)))
    if os.path.exists(now):
        os.remove(now)
    for b in bad[:20]:
        print('fullios: BAD ' + b, file=sys.stderr)
    print('fullios: %d files and folders added and checked, %d bad' % (files, len(bad)))
    if bad:
        raise SystemExit(1)
    # Every app both have, not only the new ones: an earlier run may have been
    # interrupted between the copy and this.
    said = io.StringIO()
    with contextlib.redirect_stdout(said):
        for n in sorted(os.listdir(os.path.join(full, 'Applications'))):
            if n.endswith('.app') and os.path.isfile(os.path.join(card, 'Applications', n, 'Info.plist')):
                addapp.main(['addapp', card, '/Applications/' + n])
    lines = said.getvalue().splitlines()
    new = sum(': registered ' in x for x in lines)
    print('fullios: %d apps registered, %d already were' % (new, sum('already registered' in x for x in lines))
          if os.path.exists(os.path.join(card, CACHE)) else 'fullios: no app list yet; the first boot makes one')
    icons = os.path.join(card, ICONS)
    if new and os.path.exists(icons):
        os.replace(icons, icons + '.surnia-old')
        print("fullios: the old icon layout moved aside; Apple's own comes back")


if __name__ == '__main__':
    main(sys.argv)
