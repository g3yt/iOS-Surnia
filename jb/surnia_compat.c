/*
 * SurniaCompat.dylib: what installed apps call and iOS 6 does not have.
 *
 * Substrate loads it into programs that use UIKit; it acts only in those under
 * /var/mobile/Applications.
 *
 *  -[UIApplication beginBackgroundTaskWithName:expirationHandler:]  (iOS 7)
 *      Minecraft PE 0.14.3 says it runs on iOS 6, but calls this each time it
 *      leaves the screen, and ended there (2026-12-28). Here: the iOS 4 method
 *      without the name, which is only for the developer.
 */
#include <mach-o/dyld.h>
#include <stdint.h>
#include <string.h>

typedef struct objc_class *Class;
typedef struct objc_object *id;
typedef struct objc_selector *SEL;
Class objc_getClass(const char *name);
SEL sel_registerName(const char *name);
signed char class_addMethod(Class c, SEL s, void *imp, const char *types);  /* does nothing if the class has it */
id objc_msgSend(id self, SEL s, ...);

static unsigned long begin_task(id self, SEL s, id name, id handler)
{
    (void)s;
    (void)name;
    return ((unsigned long (*)(id, SEL, id))objc_msgSend)(self, sel_registerName("beginBackgroundTaskWithExpirationHandler:"), handler);
}

__attribute__((constructor)) static void start(void)
{
    char path[1024];
    uint32_t n = sizeof path;
    const char *p = path;
    if (_NSGetExecutablePath(path, &n))
        return;
    if (!strncmp(p, "/private/", 9))
        p += 8;
    if (strncmp(p, "/var/mobile/Applications/", 25))
        return;
    Class app = objc_getClass("UIApplication");
    if (app)
        class_addMethod(app, sel_registerName("beginBackgroundTaskWithName:expirationHandler:"), (void *)begin_task, "L@:@@?");
}
