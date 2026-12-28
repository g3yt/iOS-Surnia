#!/usr/bin/env python3
"""Small changes to iOS 6's shared library cache, and back.

    cache_patch.py CACHE status|apply|revert [engine|photo|delete]

engine (when nothing is named): OpenGLES loads surnia's GL engine (GPU plan step 4).
CACHE is the card's /System/Library/Caches/com.apple.dyld/dyld_shared_cache_armv7
(10B329). OpenGLES dlopens "<framework>/GLEngine.bundle/GLEngine"; Apple's
engine is in the shared cache, so dyld would always find that one. 'apply'
changes the string in OpenGLES (and only there: GLEngine's own install
name, the other match, is left alone) to ".../GLEngine.bundle/SurniaGL",
which no cache image has, so dyld loads the file the card holds at that path
(gpu/gli/build.sh's out/gli/SurniaGL). 'revert' puts the original back.

photo: Celestial makes a photo's JPEG in software when there is no
AppleJPEGDriver (a 4S's chip). Three places in Celestial:
  33deca7a  the run-once set-up asks whether the chip can scale; without a chip
            that question runs the same run-once set-up again, from inside itself,
            and waits for ever (the camera froze with the photo). Not asked any more.
  33debea4  the picture was first turned into the chip's format; now it goes
            to the software encoder at once.
  33dec138  a missing driver gave up; it now goes where a failed chip goes (the
            software encoder), for pictures already in the chip's format.

delete: SpringBoard shows the "Delete app?" question at once. It first asks the
iCloud documents service (Librarian's LBGetApplicationDocumentUsageInformation,
351ed0c0) and waits for the answer without a time limit; on 2026-12-27 none came,
and the Home Screen stood still for good. The function now answers "nothing known"
itself: block(info = NULL, error = NULL). Lost: the warning that an app has
documents in iCloud.

Checks the cache's size and the exact bytes of every place first; anything
unexpected stops it with nothing written.
"""
import os
import sys

CACHE_SIZE = 244881694          # 10B329 dyld_shared_cache_armv7
# name: (what it means with Apple's bytes, with ours, [(offset, Apple's bytes, ours)])
PATCHES = {
    # OpenGLES's __cstring (va 0x325ce9a5)
    'engine': ("OpenGLES loads Apple's engine", "OpenGLES loads surnia's engine", [
        (0x25ce9a5, b'/GLEngine.bundle/GLEngine\0', b'/GLEngine.bundle/SurniaGL\0')]),
    'photo': ('photos need the JPEG chip', 'photos are encoded in software', [
        # str r0, [r5]; bl __internalCheckSupportsDCTDownScaling -> nop.w; movw r0, #0x1726
        (0x3deca78, bytes.fromhex('286000f061f941f22670'), bytes.fromhex('2860aff3008041f22670')),
        # blx FigRegisterIOSurfacePixelTransferCapability -> ldr r5, [sp, #0x28]; b 33dec0e0; add r1, sp, #0x6c
        (0x3debea4, bytes.fromhex('93f0c4eb1ba9'), bytes.fromhex('0a9d1be11ba9')),
        # mov r5, r0; movt fp, #0xe000; cmp r5, #0; beq; str.w r8, [sp, #0x1c]
        (0x3dec130, bytes.fromhex('0546cef2000b002d59d0cdf81c80'), bytes.fromhex('0546cef2000b002d48d0cdf81c80'))]),
    'delete': ('deleting an app asks iCloud first', 'deleting an app does not ask iCloud', [
        # push..; add r7; push.w; -> mov r0, r2; ldr r3, [r0, #0xc]; movs r1, #0; movs r2, #0; bx r3
        (0x51ed0c0, bytes.fromhex('f0b503af2de9000dadf5'), bytes.fromhex('1046c368002100221847'))]),
}


def main(argv):
    if len(argv) not in (3, 4) or argv[2] not in ('status', 'apply', 'revert') or argv[3:4] and argv[3] not in PATCHES:
        raise SystemExit(__doc__)
    path, op = argv[1], argv[2]
    apples, ours, places = PATCHES[argv[3] if len(argv) == 4 else 'engine']
    size = os.path.getsize(path)
    if size != CACHE_SIZE:
        raise SystemExit('%s: %d bytes, not the 10B329 cache (%d); nothing written' % (path, size, CACHE_SIZE))
    with open(path, 'r+b' if op != 'status' else 'rb') as f:
        state = []
        for offset, original, patched in places:
            f.seek(offset)
            cur = f.read(len(original))
            if cur not in (original, patched):
                raise SystemExit('%s: unexpected bytes at %#x: %r; nothing written' % (path, offset, cur))
            state.append(cur)
        want = [(cur, p[1], p[2])[('status', 'revert', 'apply').index(op)] for cur, p in zip(state, places)]
        for (offset, _, _), cur, new in zip(places, state, want):
            if new != cur:
                f.seek(offset)
                f.write(new)
        if want != state:
            f.flush()
            os.fsync(f.fileno())
            for (offset, _, _), new in zip(places, want):
                f.seek(offset)
                if f.read(len(new)) != new:
                    raise SystemExit('%s: the write did not verify' % path)
        done = sum(new == p[2] for new, p in zip(want, places))
        what = ours if done == len(places) else apples if not done else '%s (%d of %d places)' % (apples, len(places) - done, len(places))
        print('%s: %s%s' % (path, what, '' if want == state else ' (changed)'))


if __name__ == '__main__':
    main(sys.argv)
