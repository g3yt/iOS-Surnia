#!/usr/bin/env python3
"""Small changes to iOS 6's shared library cache, and back.

    cache_patch.py CACHE status|apply|revert [engine|photo]

engine (when nothing is named): OpenGLES loads surnia's GL engine (GPU plan step 4).
CACHE is the card's /System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7
(10B329). OpenGLES dlopens "<framework>/GLEngine.bundle/GLEngine"; Apple's
engine is in the shared cache, so dyld would always find that one. 'apply'
changes the string in OpenGLES (and only there: GLEngine's own install
name, the other match, is left alone) to ".../GLEngine.bundle/SurniaGL",
which no cache image has, so dyld loads the file the card holds at that path
(gpu/gli/build.sh's out/gli/SurniaGL). 'revert' puts the original back.

photo: Celestial makes a photo's JPEG in software when there is no
AppleJPEGDriver (a 4S's chip). Its _FigAspenCreateJPEGFromCVPixelBuffer does so
only after the chip has failed; without the driver it gives up (33dec138: beq to
the end). The branch now goes where a failure goes (33dec1cc): one byte.

Checks the cache's size and the exact bytes first and changes 8 bytes at
most; anything unexpected stops it with nothing written.
"""
import os
import sys

CACHE_SIZE = 244881694          # 10B329 dyld_shared_cache_armv7
# name: (offset, Apple's bytes, ours, what it means with Apple's, with ours)
PATCHES = {
    # OpenGLES's __cstring (va 0x325ce9a5)
    'engine': (0x25ce9a5, b'/GLEngine.bundle/GLEngine\0', b'/GLEngine.bundle/SurniaGL\0',
               "OpenGLES loads Apple's engine", "OpenGLES loads surnia's engine"),
    # va 0x33dec130: mov r5, r0; movt fp, #0xb; cmp r5, #0; beq; str.w r8, [sp, #0x1c]
    'photo': (0x3dec130, bytes.fromhex('0546cef2000b002d59d0cdf81c80'), bytes.fromhex('0546cef2000b002d48d0cdf81c80'),
              'photos need the JPEG chip', 'photos are encoded in software'),
}


def main(argv):
    if len(argv) not in (3, 4) or argv[2] not in ('status', 'apply', 'revert') or argv[3:4] and argv[3] not in PATCHES:
        raise SystemExit(__doc__)
    path, op = argv[1], argv[2]
    offset, original, patched, apples, ours = PATCHES[argv[3] if len(argv) == 4 else 'engine']
    size = os.path.getsize(path)
    if size != CACHE_SIZE:
        raise SystemExit('%s: %d bytes, not the 10B329 cache (%d); nothing written' % (path, size, CACHE_SIZE))
    with open(path, 'r+b' if op != 'status' else 'rb') as f:
        f.seek(offset)
        cur = f.read(len(original))
        if cur not in (original, patched):
            raise SystemExit('%s: unexpected bytes at %#x: %r; nothing written' % (path, offset, cur))
        want = {'status': cur, 'apply': patched, 'revert': original}[op]
        if want != cur:
            f.seek(offset)
            f.write(want)
            f.flush()
            os.fsync(f.fileno())
            f.seek(offset)
            if f.read(len(original)) != want:
                raise SystemExit('%s: the write did not verify' % path)
        print('%s: %s%s' % (path, ours if want == patched else apples, '' if want == cur else ' (changed)'))


if __name__ == '__main__':
    main(sys.argv)
