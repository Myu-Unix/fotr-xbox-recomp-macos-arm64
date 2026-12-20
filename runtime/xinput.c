/* XPP (the Xbox USB input stack) replaced at the six entry points game code calls (function-map: XPP section).
 * The original drives the MCPX's OHCI controller; here one standard gamepad sits in port 0, and memory units,
 * keyboards and the rest are absent.
 *
 * Input comes from the host (an SDL3 gamepad or the keyboard, read by the window: runtime/display.c), combined with
 * an optional script for unattended runs: FOTR_PAD="frame:buttons[,frame:buttons...]" holds the
 * button word from that XInputGetState call onwards (hex, XINPUT_GAMEPAD_* digital bits; analog buttons A B X Y
 * Black White LT RT as bits 16-23, pressed fully; the sticks pushed fully as bits 24-31: left stick up, down, left,
 * right, then the right stick the same). Example: FOTR_PAD=600:10,620:0 presses START at the 600th poll;
 * FOTR_PAD=1000:1000000,1300:0 walks forward for 300 polls.
 *
 * Calling conventions (observed at the call sites in 0xD13E0, 0xD29E0, 0xD3160 and the callees' `ret N`): all
 * stdcall. */
#include "kernel.h"
#include "display.h"
#include "cheats.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ARG(i) R32(c->esp + 4 + 4 * (i))
#define RET(n) (c->esp += 4 + 4 * (n))

#define XDEVICE_TYPE_GAMEPAD 0x001BF730u     /* the XPP_DEVICE_TYPE table the game passes for gamepads (0xD3179) */
#define PAD_HANDLE           0x50AD0001u     /* opaque; never dereferenced by game code */

static int g_trace_pad;
static int pad_reported, pad_open;
static uint32_t polls;
static struct { uint32_t at, buttons; } script[512];
static int nscript;

static void load_script(void) {
    const char *s = getenv("FOTR_PAD");
    g_trace_pad = getenv("FOTR_TRACE") != NULL;
    while (s && *s && nscript < 512) {
        char *e;
        uint32_t at = (uint32_t)strtoul(s, &e, 10);
        if (*e != ':') break;
        uint32_t b = (uint32_t)strtoul(e + 1, &e, 16);
        script[nscript].at = at; script[nscript].buttons = b; nscript++;
        s = *e == ',' ? e + 1 : e;
    }
}

/* VOID XInitDevices(DWORD dwPreallocTypeCount, PXDEVICE_PREALLOC_TYPE PreallocTypes) */
void f_001C0918(Cpu *c) {
    load_script();
    if (g_trace_pad) fprintf(stderr, "[xinput] XInitDevices(%u types)\n", ARG(0));
    RET(2);
}
void f_001C0002(Cpu *c) { f_001C0918(c); }

/* BOOL XGetDeviceChanges(PXPP_DEVICE_TYPE, PDWORD pdwInsertions, PDWORD pdwRemovals): the gamepad in port 0 is
 * reported inserted once. */
void f_001C091D(Cpu *c) {
    uint32_t type = ARG(0), ins = 0;
    if (type == XDEVICE_TYPE_GAMEPAD && !pad_reported) { ins = 1; pad_reported = 1; }
    W32(ARG(1), ins); W32(ARG(2), 0);
    c->eax = ins != 0;
    RET(3);
}

/* HANDLE XInputOpen(PXPP_DEVICE_TYPE, DWORD dwPort, DWORD dwSlot, PXINPUT_POLLING_PARAMETERS) */
void f_001C098A(Cpu *c) {
    uint32_t type = ARG(0), port = ARG(1);
    c->eax = type == XDEVICE_TYPE_GAMEPAD && port == 0 ? PAD_HANDLE : 0;
    if (c->eax) pad_open = 1;
    if (g_trace_pad) fprintf(stderr, "[xinput] XInputOpen(type 0x%X, port %u) -> 0x%X\n", type, port, c->eax);
    RET(4);
}

/* VOID XInputClose(HANDLE) */
void f_001C09E0(Cpu *c) { if (ARG(0) == PAD_HANDLE) pad_open = 0; RET(1); }

/* DWORD XInputGetState(HANDLE, PXINPUT_STATE): dwPacketNumber, then XINPUT_GAMEPAD {WORD wButtons;
 * BYTE bAnalogButtons[8]; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY} */
void f_001C09EC(Cpu *c) {
    uint32_t h = ARG(0), st = ARG(1);
    if (h != PAD_HANDLE || !pad_open) { c->eax = 1167; RET(2); return; }   /* ERROR_DEVICE_NOT_CONNECTED */
    uint32_t b = 0;
    for (int i = 0; i < nscript; i++) if (polls >= script[i].at) b = script[i].buttons;
    if (g_trace_pad && nscript && b) fprintf(stderr, "[xinput] poll %u: buttons %X\n", polls, b);
    HostPad h_;
    host_pad_get(&h_);
    if (cheats_autopilot(&b, &h_.thumbs[0], &h_.thumbs[1])) b &= ~0x0F000000u;   /* FOTR_GOTO steers the left stick */
    polls++;
    W32(st, polls);
    W16(st + 4, (uint16_t)((b & 0xFFFF) | h_.buttons));
    for (int i = 0; i < 8; i++) W8(st + 6 + i, (b >> (16 + i)) & 1 ? 0xFF : h_.analog[i]);
    for (int i = 0; i < 4; i++) {
        int v = h_.thumbs[i];
        int pos = (b >> (24 + (i >> 1) * 4 + ((i & 1) ? 0 : 3))) & 1;   /* X: right, Y: up */
        int neg = (b >> (24 + (i >> 1) * 4 + ((i & 1) ? 1 : 2))) & 1;   /* X: left, Y: down */
        if (pos) v = 32767; else if (neg) v = -32768;
        W16(st + 14 + 2 * i, (uint16_t)v);
    }
    c->eax = 0;
    RET(2);
}

/* DWORD XInputSetState(HANDLE, PXINPUT_FEEDBACK): rumble. The feedback header's status is set to done. */
void f_001C0A58(Cpu *c) {
    uint32_t fb = ARG(1);
    if (fb) W32(fb, 0);                       /* XINPUT_FEEDBACK_HEADER.dwStatus (offset 0): ERROR_SUCCESS */
    c->eax = ARG(0) == PAD_HANDLE ? 0 : 1167;
    RET(2);
}
