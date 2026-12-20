/* Widescreen: the game's own 16:9 mode, which the retail game enables from the Xbox dashboard's video setting.
 *
 * Observed in the code (2026-12-15):
 * - The device setup 0xCE1A0 (this in ecx) calls XGetVideoFlags (0x6FC91: ExQueryNonVolatileSetting(XC_VIDEO_FLAGS
 *   = 8), the flags in the value's high word). With XC_VIDEO_FLAGS_WIDESCREEN (bit 0) it sets the byte
 *   [[0x1F72C8]+0x30] and asks D3D for D3DPRESENTFLAG_WIDESCREEN (0x10, the TV encoder's anamorphic mode). The
 *   back buffer stays 640x480: the frame is anamorphic, meant to be stretched to 16:9 by the TV.
 * - That byte is read again wherever an aspect ratio is chosen: 16/9 (0x3FE38E39) or 4/3 (0x3FAAAAAB) in the camera
 *   setup 0x9A630, in 0xD3C60 and in 0x10DBF0 (called from script functions); the camera methods 0x1C5D0 and 0x982D0
 *   pick a different stored matrix; 0xCF280 (the screen inset, called by 0xCE1A0) uses 0.1333 x 0.1 instead of
 *   0.15 x 0.15.
 * - The projection (0x5843E, from 0x9A630) is m[0] = cot(fovy/2) / aspect, m[5] = cot(fovy/2): the vertical field
 *   of view stays the same and 16:9 widens the horizontal one (Hor+); more is seen at the sides, nothing is cut.
 * - 0xD3C60 (called by 0xCE1A0 in widescreen only) sets the view cone of the camera at [[0x1F72C8]+8] to
 *   1.5184 rad (87 degrees) x (16/9) / (4/3) = 116 degrees; its 4:3 branch sets 1.5184.
 *
 * Boot: XC_VIDEO_FLAGS reports the widescreen bit when FOTR_WIDESCREEN=1 (runtime/kernel.c), so the game sets itself
 * up exactly as on a console set to widescreen. A change while it runs (the F2 menu) is applied at the next
 * D3DDevice_Swap: the byte is written and the two device-setup steps that depend on it, 0xCF280 (eax = the 0xCE1A0
 * object) and 0xD3C60 (eax = [0x1F72C8]), are run again. FOTR_WIDESCREEN_AT=n makes that switch at the n-th swap
 * (unattended tests). The window shows the frame at 16:9 (runtime/display.c). */
#include "widescreen.h"
#include "kernel.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GAME_OBJ_PTR 0x1F72C8u      /* [this]: the object holding the widescreen byte at +0x30 */

static atomic_int wanted = -1;
static uint32_t device_this;        /* ecx of 0xCE1A0, 0 until the device is set up */
static int applied = -1;            /* what the game was last set to */

int widescreen(void) {
    int w = atomic_load(&wanted);
    if (w < 0) {
        const char *e = getenv("FOTR_WIDESCREEN");
        w = e && strcmp(e, "0") ? 1 : 0;
        atomic_store(&wanted, w);
    }
    return w;
}
void widescreen_set(int on) { widescreen(); atomic_store(&wanted, !!on); }

void f_000CE1A0_lifted(Cpu *c);

/* 0xCE1A0: the game's device setup (thiscall) */
void f_000CE1A0(Cpu *c) {
    device_this = c->ecx;
    f_000CE1A0_lifted(c);
    uint32_t obj = R32(GAME_OBJ_PTR);
    applied = obj ? R8(obj + 0x30) != 0 : -1;
    fprintf(stderr, "[widescreen] device set up: %s\n", applied == 1 ? "16:9" : "4:3");
}

void f_000CF280(Cpu *c);
void f_000D3C60(Cpu *c);

/* call a game function taking its argument in eax, from a hook (guest lock held) */
static void call_eax(Cpu *c, void (*fn)(Cpu *), uint32_t eax) {
    Cpu saved = *c;
    c->esp -= 4; W32(c->esp, 0); c->eax = eax;
    fn(c);
    *c = saved;
}

void widescreen_swap(Cpu *c) {
    static unsigned n;
    static int at = -1;          /* FOTR_WIDESCREEN_AT=n: switch at the n-th swap, for unattended tests */
    if (at < 0) at = getenv("FOTR_WIDESCREEN_AT") ? atoi(getenv("FOTR_WIDESCREEN_AT")) : 0;
    if (at && ++n == (unsigned)at) widescreen_set(!widescreen());
    int w = widescreen();
    if (!device_this || applied < 0 || w == applied) return;
    uint32_t obj = R32(GAME_OBJ_PTR);
    if (!obj) return;
    W8(obj + 0x30, (uint8_t)w);
    call_eax(c, f_000CF280, device_this);
    call_eax(c, f_000D3C60, obj);
    applied = w;
    fprintf(stderr, "[widescreen] switched to %s\n", w ? "16:9" : "4:3");
}
