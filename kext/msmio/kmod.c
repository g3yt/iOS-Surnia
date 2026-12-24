/*
 * Kext glue for org.surnia.driver.MSMIO: kmod_info (named by the
 * kernelcache's _PrelinkKmodInfo, see tools/kextinject.py --kext io) and the
 * static constructor that registers its classes.
 *
 * The third kext: the other two slots are full. This one takes
 * AppleVXE380's (0x6f000 bytes at 0x80c42000), the A5's video encoder, which
 * no other kext lists as a library and whose hardware is not here.
 */
#include "kern.h"
#include "msmio.h"

struct kmod_info {
    struct kmod_info *next;
    int32_t info_version;
    uint32_t id;
    char name[64];
    char version[64];
    int32_t reference_count;
    void *reference_list;
    uint32_t address, size, hdr_size;
    int (*start)(struct kmod_info *, void *);
    int (*stop)(struct kmod_info *, void *);
};
_Static_assert(sizeof(struct kmod_info) == 168, "kmod_info");

static int kmod_start(struct kmod_info *ki, void *data) { return 0; }
static int kmod_stop(struct kmod_info *ki, void *data) { return 0; }

__attribute__((used)) struct kmod_info kmod_info = {
    .info_version = 1,
    .name = MSMIO_BUNDLE_ID,
    .version = "1.0.0",
    .start = kmod_start,
    .stop = kmod_stop,
};

static void kext_init(void)
{
    sens_meta_init();
    vib_meta_init();
    rtc_meta_init();
    show_init();
    cam_meta_init();
}

static void kext_fini(void)
{
    cam_meta_fini();
    rtc_meta_fini();
    vib_meta_fini();
    sens_meta_fini();
}

__attribute__((used, section(".mod_init_func"))) static void (*const init_fn)(void) = kext_init;
__attribute__((used, section(".mod_term_func"))) static void (*const term_fn)(void) = kext_fini;
