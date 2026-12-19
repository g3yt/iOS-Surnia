#!/usr/bin/env python3
"""Point iOS 6's OpenGLES at surnia's GL engine (GPU plan step 4), or back.

    cache_patch.py CACHE status|apply|revert

CACHE is the card's /System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7
(10B329). OpenGLES dlopens "<framework>/GLEngine.bundle/GLEngine"; Apple's
engine is in the shared cache, so dyld would always find that one. 'apply'
changes the string in OpenGLES (and only there: GLEngine's own install
name, the other match, is left alone) to ".../GLEngine.bundle/SurniaGL",
which no cache image has, so dyld loads the file the card holds at that path
(gpu/gli/build.sh's out/gli/SurniaGL). 'revert' puts the original back.

Checks the cache's size and the exact bytes first and changes 8 bytes at
most; anything unexpected stops it with nothing written.
"""
import os
import sys

CACHE_SIZE = 244881694          # 10B329 dyld_shared_cache_armv7
OFFSET = 0x25ce9a5              # OpenGLES's __cstring "/GLEngine.bundle/GLEngine" (va 0x325ce9a5)
ORIGINAL = b'/GLEngine.bundle/GLEngine\0'
PATCHED = b'/GLEngine.bundle/SurniaGL\0'


def main(argv):
    if len(argv) != 3 or argv[2] not in ('status', 'apply', 'revert'):
        raise SystemExit(__doc__)
    path, op = argv[1], argv[2]
    size = os.path.getsize(path)
    if size != CACHE_SIZE:
        raise SystemExit('%s: %d bytes, not the 10B329 cache (%d); nothing written' % (path, size, CACHE_SIZE))
    with open(path, 'r+b' if op != 'status' else 'rb') as f:
        f.seek(OFFSET)
        cur = f.read(len(ORIGINAL))
        state = 'apple' if cur == ORIGINAL else 'surnia' if cur == PATCHED else None
        if state is None:
            raise SystemExit('%s: unexpected bytes at %#x: %r; nothing written' % (path, OFFSET, cur))
        want = {'status': state, 'apply': 'surnia', 'revert': 'apple'}[op]
        if want != state:
            f.seek(OFFSET)
            f.write(PATCHED if want == 'surnia' else ORIGINAL)
            f.flush()
            os.fsync(f.fileno())
            f.seek(OFFSET)
            if f.read(len(ORIGINAL)) != (PATCHED if want == 'surnia' else ORIGINAL):
                raise SystemExit('%s: the write did not verify' % path)
        print('%s: OpenGLES loads %s\'s engine%s' % (path, 'surnia' if want == 'surnia' else 'Apple',
                                                    '' if want == state else ' (changed)'))


if __name__ == '__main__':
    main(sys.argv)
