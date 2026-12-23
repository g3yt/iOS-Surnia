/*
 * Kext glue for org.surnia.driver.MSMAudio: kmod_info (named by the
 * kernelcache's _PrelinkKmodInfo, see tools/kextinject.py --kext audio) and
 * the static constructor that registers the MSMAudio class.
 *
 * A second kext because the first one's prelinked slot (AppleH4PCLCD's,
 * 0xe000 bytes) is full. This one takes AppleD1881PMU's (0x18000 bytes at
 * 0x80ae9000): the N94 PMU driver, whose device tree node the shim disables
 * and which no other kext lists as a library.
 */
#include "kern.h"
#include "msmaudio.h"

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
    .name = MSMAUDIO_BUNDLE_ID,
    .version = "1.0.0",
    .start = kmod_start,
    .stop = kmod_stop,
};

/* The kext's classes: MSMAudio, and MSMGPU with its user client. */
static void kext_init(void)
{
    audio_meta_init();
    gpu_meta_init();
#ifdef WCN
    wl_meta_init();
#endif
}

static void kext_fini(void)
{
    gpu_meta_fini();
    audio_meta_fini();
}

__attribute__((used, section(".mod_init_func"))) static void (*const init_fn)(void) = kext_init;
__attribute__((used, section(".mod_term_func"))) static void (*const term_fn)(void) = kext_fini;
