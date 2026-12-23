#!/usr/bin/env python3
"""Register a system app on an iOS 6 root, as `uicache` does (GPU plan step 4).

    addapp.py ROOT /Applications/NAME.app
    addapp.py ROOT --containers

SpringBoard (10B329) lists apps from MobileInstallation's cache,
ROOT/private/var/mobile/Library/Caches/com.apple.mobile.installation.plist,
not from /Applications itself. This adds (or refreshes) the app's entry under
"System" in the shape of Apple's own entries there: the Info.plist keys the
cache lists in InfoPlistCachedKeys, "Path", "ApplicationType" = "System",
"CodeInfoIdentifier" and a new "SequenceNumber" (the cache's own, bumped). The first change keeps the original
next to it as .surnia-orig. No cache yet (a root never booted): nothing to
do, the first boot's scan finds the app.

SpringBoard itself asks LaunchServices ([LSApplicationWorkspace
installedApplications]), whose database (Caches/com.apple.LaunchServices-
NNN.csstore) is seeded from MobileInstallation's cache once per system
version and never again. A store that does not name the app is moved aside
(.surnia-old), so the next boot seeds a new one that does (2026-12-19: GL
Demo was in installd's cache and missing from the Home Screen).

--containers: Weather and WebViewService carry the entitlement
com.apple.private.security.container-required, and the sandbox kills them at
their start ("application requires container but none set", 2026-12-22) unless
installd named their folder; it does so at its own start, from "Container" in
this cache. Gives each such app what installd's setup_new_system_app_container
does: a folder in /var/mobile/Applications with the app linked into it, and
Container, Path and EnvironmentVariables in the cache.
Standard library only.
"""
import glob
import os
import plistlib
import shutil
import re
import sys
import uuid


CONTAINER_KEYS = ('Container', 'Path', 'EnvironmentVariables')


def main(argv):
    if len(argv) != 3:
        raise SystemExit(__doc__)
    root, app = argv[1], argv[2]
    if app == '--containers':
        return containers(root)
    cache = os.path.join(root, 'private/var/mobile/Library/Caches/com.apple.mobile.installation.plist')
    if not os.path.exists(cache):
        print('%s: no installation cache yet; the first boot will find %s' % (root, app))
        return
    register(cache, root, app)
    bid = read_info(root, app)['CFBundleIdentifier']
    for ls in glob.glob(os.path.join(os.path.dirname(cache), 'com.apple.LaunchServices-*.csstore')):
        with open(store, 'rb') as f:
            if bid.encode() in f.read():
                continue
        os.replace(ls, ls + '.surnia-old')
        print('%s: does not list %s; moved aside, the next boot seeds a new one' % (store, bid))


def read_info(root, app):
    with open(os.path.join(root, app.lstrip('/'), 'Info.plist'), 'rb') as f:
        return plistlib.load(f)


def register(cache, root, app):
    info = read_info(root, app)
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
    if 'Container' in old:                      # given by containers() below
        entry.update({k: old[k] for k in CONTAINER_KEYS if k in old})
    if old == entry:
        print('%s: %s already registered' % (cache, bid))
        return
    seq = int(d.get('SequenceNumber', 0)) + 1
    d['SequenceNumber'] = seq
    entry['SequenceNumber'] = seq
    if not os.path.exists(cache + '.surnia-orig'):
        shutil.copy2(cache, cache + '.surnia-orig')
    system[bid] = entry
    save(cache, raw, d)
    print('%s: registered %s at %s' % (cache, bid, app))


def save(cache, raw, d):
    fmt = plistlib.FMT_BINARY if raw.startswith(b'bplist') else plistlib.FMT_XML
    st = os.stat(cache)
    tmp = cache + '.tmp'
    with open(tmp, 'wb') as f:
        plistlib.dump(d, f, fmt=fmt)
    os.chown(tmp, st.st_uid, st.st_gid)
    os.chmod(tmp, st.st_mode & 0o7777)
    os.replace(tmp, cache)


def needs_container(root, app):
    exe = os.path.join(root, app.lstrip('/'), read_info(root, app).get('CFBundleExecutable', ''))
    if not os.path.isfile(exe):
        return False
    with open(exe, 'rb') as f:
        return re.search(rb'<key>com\.apple\.private\.security\.container-required</key>\s*<true/>', f.read()) is not None


def make_container(root, app):
    """The folder, owned by mobile; returns its path on the phone."""
    base = '/private/var/mobile/Applications'
    path = '%s/%s' % (base, str(uuid.uuid4()).upper())
    here = os.path.join(root, path.lstrip('/'))
    dirs = ['', 'Documents', 'Library', 'Library/Preferences', 'Library/Caches', 'tmp']
    links = {os.path.basename(app): app}
    for n in ('.GlobalPreferences.plist', 'com.apple.PeoplePicker.plist'):
        links['Library/Preferences/' + n] = '/private/var/mobile/Library/Preferences/' + n
    made = []
    if not os.path.isdir(os.path.dirname(here)):
        os.mkdir(os.path.dirname(here), 0o755)
        made.append(os.path.dirname(here))
    for d in dirs:
        q = os.path.join(here, d) if d else here
        os.mkdir(q)
        os.chmod(q, 0o755)
        made.append(q)
    for name, to in links.items():
        os.symlink(to, os.path.join(here, name))
        made.append(os.path.join(here, name))
    if os.geteuid() == 0:
        for q in made:
            os.lchown(q, 501, 501)
    return path


def containers(root):
    cache = os.path.join(root, 'private/var/mobile/Library/Caches/com.apple.mobile.installation.plist')
    if not os.path.exists(cache):
        return
    with open(cache, 'rb') as f:
        raw = f.read()
    d = plistlib.loads(raw)
    # What each app got, also for jb/surnia_apps.c, which puts it back on the
    # phone after Cydia rebuilt the list.
    store = os.path.join(root, 'private/var/surnia-containers.plist')
    saved = plistlib.load(open(store, 'rb')) if os.path.exists(store) else {}
    changed = []
    for bid, entry in d.get('System', {}).items():
        if 'Container' not in entry and bid in saved and \
                os.path.isdir(os.path.join(root, saved[bid]['Container'].lstrip('/'))):
            entry.update(saved[bid])            # the same folder as before, with what is in it
            changed.append(bid)
            continue
        app = entry.get('Path', '')
        have = entry.get('Container')
        if have and os.path.isdir(os.path.join(root, have.lstrip('/'))):
            continue
        app = '/Applications/' + os.path.basename(app)
        if not os.path.exists(os.path.join(root, app.lstrip('/'), 'Info.plist')) or not needs_container(root, app):
            continue
        path = make_container(root, app)
        d['SequenceNumber'] = int(d.get('SequenceNumber', 0)) + 1
        entry.update(Container=path, Path=path + '/' + os.path.basename(app), SequenceNumber=d['SequenceNumber'],
                     EnvironmentVariables={'HOME': path, 'CFFIXED_USER_HOME': path, 'TMPDIR': path + '/tmp'})
        changed.append(bid)
    keep = {b: {k: e[k] for k in CONTAINER_KEYS} for b, e in d.get('System', {}).items()
            if all(k in e for k in CONTAINER_KEYS)}
    if keep != saved:
        with open(store, 'wb') as f:
            plistlib.dump(keep, f)
        os.chmod(store, 0o644)
    if not changed:
        print('%s: every app that needs a folder of its own has one' % cache)
        return
    save(cache, raw, d)
    for ls in glob.glob(os.path.join(os.path.dirname(cache), 'com.apple.LaunchServices-*.csstore')):
        os.replace(ls, ls + '.surnia-old')        # the next boot seeds a new one, with the folders
    print('%s: a folder of its own for %s' % (cache, ', '.join(changed)))


if __name__ == '__main__':
    main(sys.argv)
