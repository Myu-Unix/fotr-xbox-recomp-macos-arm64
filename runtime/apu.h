/* The MCPX audio processor and AC'97 controller (runtime/apu.c). */
#ifndef FOTR_APU_H
#define FOTR_APU_H
#include <stdint.h>
void apu_init(void);
const char *apu_backend_name(void);   /* "native" */
/* Called by the backends with what they play (FOTR_AUDIO_WAV) */
void apu_wav_tap(const int16_t *stereo, int frames);
#endif
