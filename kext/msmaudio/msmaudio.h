#ifndef MSMAUDIO_H
#define MSMAUDIO_H

#define MSMAUDIO_BUNDLE_ID "org.surnia.driver.MSMAudio"   /* = tools/kextinject.py's */

void audio_meta_init(void);
void audio_meta_fini(void);

/* hw.c: the speaker path (LPAIF DMA, digital codec, PM8916 analog codec) */
int hw_init(int16_t *ring, uint32_t phys, uint32_t frames);
int hw_ready(void);
void hw_play(uint32_t phys, uint32_t bytes, uint32_t period_bytes);
void hw_stop(void);
int32_t hw_position(void);
void hw_report(uint32_t ring_phys, uint32_t ring_len);
void hw_gain(int db, int mute);
int hw_dry(void);               /* the DMA ran dry since the last call */
void hw_routing(int android);
void hw_dump(const char *what); /* LAT builds */

/* cpu.c: the CPU clock, read and measured */
struct cpu_report {
    uint32_t mux_cmd, mux_cfg, pll_mode, pll_l, pll_status, mhz, mhz_before, done;
    int boost;              /* cpu_boost(): 0 on the A53 PLL, else the step that failed */
};
void cpu_probe(void);
void cpu_report(void);

/* gpu.c: the Adreno 306 hardware layer (power, CP, ring, submits, fences) */
int gpu_hw_start(void);
int gpu_hw_up(void);
uint32_t gpu_hw_submit(const uint32_t *iova, const uint32_t *ndw, unsigned n);
uint32_t gpu_hw_retired(void);
uint32_t gpu_hw_freq(void);
uint64_t gpu_hw_busy_cycles(void);
uint32_t gpu_port_cfg(uint32_t cfg);
void gpu_port_clocks(uint32_t khz[3]);
uint32_t gpu_port_gating(uint32_t v);
void gpu_ramlog(const char *s);
/* The sound ring: the last 64 KB of the graphics pool's RAM (gpusvc.c keeps off it),
 * the only RAM this kernel maps uncached when asked (patches/hooks/poolmap.s). */
#define SOUND_RING_PHYS 0x9fff0000u
#define MIC_RING_PHYS   0x9ffe0000u     /* and the 64 KB before it: the microphone's */
/* kext/msmio (mic.c) sets it: told when the playback DMA has started (1) or stops (0). */
extern void (*volatile mic_hook)(int on);
#define MIC_HOOK_VOLUME 2               /* and when iOS has set mic_volume */
#define MIC_VOLUME_0DB  60u             /* mic_volume counts dB from -60 */
extern volatile uint32_t mic_volume;
void audio_jack(int in);                /* jack.c: headphones in or out */
#define IOS_HIGH_MAX 0x1fffffffu        /* mem_size below 512 MB: iOS starts above the pool */
extern uint32_t mem_size;
void watch_late(const char *who, uint32_t us, uint32_t slept);   /* watch.c */
void gpu_recorder_start(void);
void gpu_reg_dump(void);
void gpu_lab_start(void);   /* LAB=1 builds: gpulab.c */
int gpu_bimc_vote(uint32_t khz);
void gpu_bus_clocks(uint32_t khz[4]);
uint32_t gpu_hw_submitted(void);
void gpu_hw_dump(const char *why);
int gpu_hw_recover(void);
void gpu_hang_check(void);
void *gpu_pool_kva(uint32_t phys);
void gpu_hw_report(void);

/* gpusvc.c: the MSMGPU service (and gpuuc.c, its user client) */
void gpu_meta_init(void);
void wl_meta_init(void);                /* the Wi-Fi classes (wlanos.c), only with WCN or WIFI */
void gpu_meta_fini(void);
void gpu_report(void);

/* kext/msmfb/fb.c (called by address, Makefile AUDIO_FB_SYMS) */
int fb_scanout_claim(uint32_t surface_id, uint32_t out[5]);
void fb_scanout_mix(uint32_t phys);
void fb_scanout_release(void);
void fb_scanout_fence(uint32_t k, uint32_t seq, int (*retired)(uint32_t));
void fb_scanout_wait(uint32_t k);

/* smmu.c: the GPU SMMU (translation for non-contiguous memory) */
int gpu_smmu_prepare(void);
void gpu_smmu_enable(void);
void gpu_smmu_result(int ok, uint32_t in_target, uint32_t in_original);
int gpu_smmu_on(void);
int gpu_smmu_map(uint32_t va, const uint32_t *pa, uint32_t n);
void gpu_smmu_unmap(uint32_t va, uint32_t n);
void gpu_smmu_report(void);

#endif
