#!/usr/bin/env python3
"""Register a system app on an iOS 6 root, as `uicache` does (GPU plan step 4).

    addapp.py ROOT /Applications/NAME.app

SpringBoard (10B329) lists apps from MobileInstallation's cache,
ROOT/private/var/mobile/Library/Caches/com.apple.mobile.installation.plist,
not from /Applications itself. This adds (or refreshes) the app's entry under
"System" in the shape of Apple's own entries there: the Info.plist keys the
cache lists in InfoPlistCachedKeys, "Path", "ApplicationType" = "System",
"CodeInfoIdentifier" and a new "SequenceNumber" (the cache's own, bumped). The first change keeps the original
next to it as .surnia-orig. No cache yet (a root never booted): nothing to
do, the first boot's scan finds the app. Standard library only.
"""
import os
import plistlib
import shutil
import sys


def main(argv):
    if len(argv) != 3:
        raise SystemExit(__doc__)
    root, app = argv[1], argv[2]
    cache = os.path.join(root, 'private/var/mobile/Library/Caches/com.apple.mobile.installation.plist')
    if not os.path.exists(cache):
        print('%s: no installation cache yet; the first boot will find %s' % (root, app))
        return
    with open(os.path.join(root, app.lstrip('/'), 'Info.plist'), 'rb') as f:
        info = plistlib.load(f)
    with open(cache, 'rb') as f:
        raw = f.read()
    d = plistlib.loads(raw)
    system = d.get('System')
    if not isinstance(system, dict) or 'com.apple.Preferences' not in system:
        raise SystemExit('%s: not the expected installation cache; nothing written' % cache)
    bid = info['CFBundleIdentifier']
    keys = set(d.get('InfoPlistCachedKeys') or info)
    entry = {k: v for k, v in info.items() if k in keys}
    entry.update(Path=app, ApplicationType='System', CodeInfoIdentifier=bid)
    old = dict(system.get(bid) or {})
    old.pop('SequenceNumber', None)
    if old == entry:
        print('%s: %s already registered' % (cache, bid))
        return
    seq = int(d.get('SequenceNumber', 0)) + 1
    d['SequenceNumber'] = seq
    entry['SequenceNumber'] = seq
    if not os.path.exists(cache + '.surnia-orig'):
        shutil.copy2(cache, cache + '.surnia-orig')
    system[bid] = entry
    fmt = plistlib.FMT_BINARY if raw.startswith(b'bplist') else plistlib.FMT_XML
    st = os.stat(cache)
    tmp = cache + '.tmp'
    with open(tmp, 'wb') as f:
        plistlib.dump(d, f, fmt=fmt)
    os.chown(tmp, st.st_uid, st.st_gid)
    os.chmod(tmp, st.st_mode & 0o7777)
    os.replace(tmp, cache)
    print('%s: registered %s at %s' % (cache, bid, app))


if __name__ == '__main__':
    main(sys.argv)
