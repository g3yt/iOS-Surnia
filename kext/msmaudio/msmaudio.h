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

#endif
