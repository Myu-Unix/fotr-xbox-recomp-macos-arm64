/* The MCPX audio processor (APU, 0xFE800000, 512 KiB) and the AC'97 controller (0xFEC00000).
 * DSOUND runs as lifted code on the APU: the port's own (runtime/audio/), behind runtime/apu_backend.h.
 * The AC'97 controller is modelled here, as far as DSOUND waits on it; each such case gives its evidence. See
 * docs/runtime.md ("Audio"). */
#include "apu.h"
#include "apu_backend.h"
#include "mmio.h"
#include "kernel.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define APU_BASE  0xFE800000u
#define APU_SIZE  0x00080000u
#define ACI_BASE  0xFEC00000u
#define ACI_SIZE  0x00004000u       /* one host page; the controller uses 0x100-0x180 (inferred from DSOUND) */

static uint32_t *aci;
static int g_log;
static const ApuBackend *be;

/* The APU's registers are 32-bit; a narrow access reads the register and shifts, or merges into the register's
 * value, except for the interrupt status (NV_PAPU_ISTS, 0x1000), which is write-1-to-clear. */
static uint32_t apu_read(uint32_t a, int size) {
    uint32_t off = a - APU_BASE, v = be->read(off & ~3u);
    if (g_log) fprintf(stderr, "[apu] read  %08X -> %08X (%d)\n", a, v, size);
    if (size == 4) return v;
    unsigned sh = (off & 3) * 8;
    return size == 2 ? (v >> sh) & 0xFFFF : (v >> sh) & 0xFF;
}
static void apu_write(uint32_t a, int size, uint32_t v) {
    uint32_t off = a - APU_BASE;
    if (size != 4) {
        unsigned sh = (off & 3) * 8; uint32_t m = (size == 2 ? 0xFFFFu : 0xFFu) << sh;
        v = (v << sh) & m;
        if ((off & ~3u) != 0x1000) v |= be->read(off & ~3u) & ~m;
    }
    if (g_log) fprintf(stderr, "[apu] write %08X <- %08X (%d)\n", a, v, size);
    be->write(off & ~3u, v);
}

static uint32_t aci_read(uint32_t a, int size) {
    uint32_t off = a - ACI_BASE, r = off & ~3u, v = aci[r / 4];
    switch (r) {
    case 0x130: v |= 0x100; break;  /* global status: primary codec ready (0x17AEE5 waits 20 ms for it, else
                                     * DirectSoundCreate fails with DSERR_NODRIVER) */
    case 0x134: v &= ~1u; break;    /* codec access semaphore: free (0x17AE95 waits for bit 0 to clear) */
    }
    if (g_log) fprintf(stderr, "[aci] read  %08X -> %08X\n", a, v);
    if (size == 4) return v;
    unsigned sh = (off & 3) * 8;
    return size == 2 ? (v >> sh) & 0xFFFF : (v >> sh) & 0xFF;
}
static void aci_write(uint32_t a, int size, uint32_t v) {
    uint32_t off = a - ACI_BASE, r = off & ~3u;
    if (size != 4) { unsigned sh = (off & 3) * 8; uint32_t m = (size == 2 ? 0xFFFFu : 0xFFu) << sh; v = (aci[r / 4] & ~m) | ((v << sh) & m); }
    if (g_log) fprintf(stderr, "[aci] write %08X <- %08X\n", a, v);
    /* Bus-master channels (PCM out 0x110, S/PDIF out 0x170; AC'97 layout, observed from the writes): the control register (byte +0xB)
     * reset bit 1 clears itself, and the channel is then halted (status +6, DCH bit 0). 0x17B192 waits for it. */
    if ((r == 0x118 || r == 0x178) && (v & 0x02000000u)) {
        v &= ~0x03000000u;
        aci[(r - 4) / 4] = (aci[(r - 4) / 4] & 0xFFFFu) | 0x00010000u;
    }
    aci[r / 4] = v;
}

/* FOTR_AUDIO_WAV=file: what the APU plays, also written to a WAV file (48 kHz, 16-bit stereo), for listening
 * offline. The header's sizes are rewritten every second. */
static FILE *wav;
static uint32_t wav_bytes;
static void wav_header(void) {
    uint32_t h[11] = { 0x46464952, 36 + wav_bytes, 0x45564157, 0x20746D66, 16, 0x00020001, 48000, 48000 * 4, 0x00100004,
                       0x61746164, wav_bytes };
    fseek(wav, 0, SEEK_SET); fwrite(h, 4, 11, wav); fseek(wav, 0, SEEK_END);
}
void apu_wav_tap(const int16_t *stereo, int frames) {
    static int checked;
    if (!checked) {
        checked = 1;
        const char *p = getenv("FOTR_AUDIO_WAV");
        if (p && *p && (wav = fopen(p, "wb"))) wav_header();
    }
    if (!wav) return;
    fwrite(stereo, 4, (size_t)frames, wav);
    uint32_t before = wav_bytes;
    wav_bytes += (uint32_t)frames * 4;
    if (before / 192000 != wav_bytes / 192000) { wav_header(); fflush(wav); }
}

const char *apu_backend_name(void) { return be ? be->name : "none"; }

void apu_init(void) {
    aci = calloc(1, ACI_SIZE);
    const char *e = getenv("FOTR_APU");
    g_log = e ? atoi(e) : 0;
    be = &apu_backend_native;
    be->init();
    mmio_map(APU_BASE, APU_BASE + APU_SIZE, apu_read, apu_write);
    mmio_map(ACI_BASE, ACI_BASE + ACI_SIZE, aci_read, aci_write);
}
