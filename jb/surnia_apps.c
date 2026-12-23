/*
 * surnia_apps: gives apps that need a folder of their own (Weather) theirs
 * back after Cydia's uicache, which rebuilds the installed-apps list from the
 * apps' Info.plists alone and so drops it; without it the kernel kills such an
 * app at start ("requires container but none set").
 *
 * tools/addapp.py --containers makes the folders and saves the three keys of
 * each app in private/var/surnia-containers.plist. launchd starts this when
 * the list changes (WatchPaths); it changes nothing when nothing is missing.
 * installd reads the list only when it starts, so it is ended after a change
 * (launchd starts it again when it is needed); uicache does the same.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define LIST  "/private/var/mobile/Library/Caches/com.apple.mobile.installation.plist"
#define SAVED "/private/var/surnia-containers.plist"

static CFMutableDictionaryRef load(const char *path)
{
    CFURLRef u = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)__builtin_strlen(path), false);
    CFReadStreamRef s = CFReadStreamCreateWithFile(NULL, u);
    CFPropertyListRef p = NULL;
    if (s && CFReadStreamOpen(s))
        p = CFPropertyListCreateWithStream(NULL, s, 0, kCFPropertyListMutableContainers, NULL, NULL);
    if (p && CFGetTypeID(p) != CFDictionaryGetTypeID())
        p = NULL;
    return (CFMutableDictionaryRef)p;
}

int main(int argc, char **argv)
{
    const char *list = argc > 2 ? argv[1] : LIST, *saved = argc > 2 ? argv[2] : SAVED;
    char tmp[512];
    struct stat st;
    if (argc <= 2)
        sleep(3);                       /* uicache still works on it */
    CFMutableDictionaryRef keep = load(saved), all = load(list);
    if (!keep || !all || stat(list, &st))
        return 0;
    CFMutableDictionaryRef sys = (CFMutableDictionaryRef)CFDictionaryGetValue(all, CFSTR("System"));
    if (!sys || CFGetTypeID(sys) != CFDictionaryGetTypeID())
        return 0;
    CFIndex n = CFDictionaryGetCount(keep);
    if (n < 1 || n > 32)
        return 0;
    const void *id[32], *keys[32];
    int fixed = 0;
    CFDictionaryGetKeysAndValues(keep, id, keys);
    for (CFIndex i = 0; i < n; i++) {
        CFMutableDictionaryRef app = (CFMutableDictionaryRef)CFDictionaryGetValue(sys, id[i]);
        if (!app || CFDictionaryContainsKey(app, CFSTR("Container")) || CFGetTypeID(keys[i]) != CFDictionaryGetTypeID())
            continue;
        const void *k[8], *v[8];
        CFIndex m = CFDictionaryGetCount(keys[i]);
        if (m > 8)
            continue;
        CFDictionaryGetKeysAndValues(keys[i], k, v);
        for (CFIndex j = 0; j < m; j++)
            CFDictionarySetValue(app, k[j], v[j]);
        fixed++;
    }
    if (!fixed)
        return 0;
    CFDataRef out = CFPropertyListCreateData(NULL, all, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
    snprintf(tmp, sizeof tmp, "%s.surnia-new", list);
    FILE *f = out ? fopen(tmp, "wb") : NULL;
    if (!f)
        return 1;
    size_t len = (size_t)CFDataGetLength(out);
    int bad = fwrite(CFDataGetBytePtr(out), 1, len, f) != len;
    bad |= fclose(f) != 0;
    if (bad || chmod(tmp, st.st_mode & 0777) || chown(tmp, st.st_uid, st.st_gid) || rename(tmp, list)) {
        unlink(tmp);
        return 1;
    }
    printf("surnia_apps: %d apps have their folder back\n", fixed);
    fflush(stdout);
    if (argc <= 2) {
        char *a[] = { "/bin/launchctl", "stop", "com.apple.mobile.installd", NULL }, *e[] = { NULL };
        pid_t pid;
        int rc;
        if (!posix_spawn(&pid, a[0], NULL, NULL, a, e))
            waitpid(pid, &rc, 0);
    }
    return 0;
}
