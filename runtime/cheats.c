/* Developer content the retail game leaves out of reach, driven by the settings menu (runtime/display.c).
 *
 * Arena warp. The disc holds three combat test arenas, Scenes\Rivendell\CombatRange (Frodo), CombatRange1 (Aragorn)
 * and CombatRange2 (Gandalf), listed in Scene.bin. Their only way in is a narrator question in Bilbo's room
 * (Rivendell\Bilbos_room lua.bin: "ANSWER 1: FRODO" -> TransitionToArea("CombatRange"), ...) behind the variables
 * /Global/CombatTest/Enabled and /Bilbos_room/GloinSurprise/Found, which no script visibly sets (docs/formats.md).
 * Their exits go back to Bilbos_Room.
 *
 * The warp replaces the arguments of the game's next TransitionToArea call, the script function at 0x112F30
 * (lua_State in ecx; arguments are Lua stack slots of 16 bytes from *[L+4] to [L+0], type at +0 (1 number,
 * 2 string), value at +8; a string's characters at +0x10). With one argument it moves within the current region; with
 * more it changes region: (area, region, loading text ID, [movie]); the third is copied with strcpy, so it must be
 * given. The warp always uses the region form: ("CombatRange", "Rivendell", "Trans_Weathertop_Rivendell"), the
 * text ID the game itself uses when it enters Rivendell (Weathertop\Troll_shaws). The strings are fake Lua strings
 * in kernel data (header zeroed, length at +0xC): the function only reads their characters, and the slots are
 * popped when it returns. A C function is given at least 20 free stack slots, so three arguments always fit.
 * Being a region change, it goes through the world map screen ("A Continue"), then loads the arena.
 *
 * FOTR_WARP=area,region,text warps to any area the same way, e.g. FOTR_WARP=2nd_Hall,Moria,Trans_Rivendell_Moria
 * (region and text as in the game's own calls into that region; a scene's TransitionToArea calls show them).
 *
 * FOTR_GIVE=item[,item...] (with FOTR_ARENA_AT) calls the script function AddToInventory (0x9E920) for each item just
 * before the warp, with the same stand-in lua_State. It only reads the name (slot 0): it looks the object up in the
 * current scene's object lists (0x1F7310, 5 lists) and calls its pick-up method (vtable +0x30), so the item must
 * exist in the scene the warp leaves. A new game's Frodo gets the One Ring ("Ring") only after a Bag End scene
 * (Frodo.lua getRing); FOTR_GIVE=Ring gives it from Bag End.
 *
 * FOTR_ARENA=1-3 asks for the warp from the start. FOTR_ARENA_AT=n (for unattended runs, which cannot walk to a door)
 * makes it happen at the n-th D3DDevice_Swap (0x192BD0, called by the frame function 0xD6D80): TransitionToArea is
 * called there with a stand-in lua_State, a block holding only what the function reads (top at +0, +4 pointing to a
 * cell holding the base). Observed 2026-12-15: at swap 1200 of a scripted new game (in Bag End) the world map shows,
 * A loads Rivendell\CombatRange, and the game goes on (pause and inventory menus open). */
#include "cheats.h"
#include "x86.h"
#include "kernel.h"
#include "framerate.h"
#include "widescreen.h"
#include "display.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

const char *const arena_label[ARENA_COUNT] = {"off", "Frodo", "Aragorn", "Gandalf"};
static const char *const arena_area[ARENA_COUNT] = {0, "CombatRange", "CombatRange1", "CombatRange2"};
static atomic_int pending;
static atomic_int warp_pending;      /* FOTR_WARP, once */
static char warp_to[3][64];          /* area, region, loading text ID */

/* FOTR_ARENA=1-3: the warp asked for from the start (as if chosen in the menu) */
__attribute__((constructor)) static void cheats_env(void) {
    const char *e = getenv("FOTR_ARENA");
    if (e) cheats_set_arena(atoi(e));
    if ((e = getenv("FOTR_WARP")) &&
        sscanf(e, "%63[^,],%63[^,],%63s", warp_to[0], warp_to[1], warp_to[2]) == 3)
        atomic_store(&warp_pending, 1);
}

void cheats_set_arena(int n) { atomic_store(&pending, n >= 0 && n < ARENA_COUNT ? n : 0); }
int cheats_arena(void) { return atomic_load(&pending); }

/* A fake Lua string in guest memory (guest lock held) */
static uint32_t lua_fake_string(const char *s) {
    uint32_t n = (uint32_t)strlen(s), a = kernel_data_alloc(0x10 + n + 1, 8);
    W32(a + 0xC, n);
    memcpy(g_mem + a + 0x10, s, n + 1);
    return a;
}

static void set_arg(uint32_t slot, uint32_t str) {
    W32(slot, 2); W32(slot + 4, 0); W32(slot + 8, str); W32(slot + 12, 0);
}

void f_00112F30_lifted(Cpu *c);

/* 0x112F30 TransitionToArea (script function): lua_State in ecx, returns the number of results in eax */
void f_00112F30(Cpu *c) {
    int n = atomic_exchange(&pending, 0);
    if (n > 0) {
        static uint32_t area[ARENA_COUNT], region, text;
        if (!region) {
            for (int i = 1; i < ARENA_COUNT; i++) area[i] = lua_fake_string(arena_area[i]);
            region = lua_fake_string("Rivendell");
            text = lua_fake_string("Trans_Weathertop_Rivendell");
        }
        uint32_t L = c->ecx, base = R32(R32(L + 4)), top = R32(L);
        char was[64] = "?";
        if (top > base && R32(base) == 2) {
            uint32_t s = R32(base + 8) + 0x10;
            size_t i = 0;
            while (i < sizeof was - 1 && (was[i] = (char)R8(s + (uint32_t)i))) i++;
            was[i] = 0;
        }
        set_arg(base, area[n]); set_arg(base + 16, region); set_arg(base + 32, text);
        W32(L, base + 48);
        fprintf(stderr, "[cheats] TransitionToArea(\"%s\", ...) -> (\"%s\", \"Rivendell\", \"Trans_Weathertop_Rivendell\")\n",
                was, arena_area[n]);
    } else if (atomic_exchange(&warp_pending, 0)) {
        uint32_t L = c->ecx, base = R32(R32(L + 4));
        for (int i = 0; i < 3; i++) set_arg(base + 16 * (uint32_t)i, lua_fake_string(warp_to[i]));
        W32(L, base + 48);
        fprintf(stderr, "[cheats] TransitionToArea -> (\"%s\", \"%s\", \"%s\")\n", warp_to[0], warp_to[1], warp_to[2]);
    }
    f_00112F30_lifted(c);
}

void f_00192BD0_lifted(Cpu *c);
void f_0009E920(Cpu *c);

/* FOTR_GIVE: AddToInventory(name) for each comma-separated name (guest lock held, called from the swap hook) */
static void give_items(Cpu *c) {
    const char *e = getenv("FOTR_GIVE");
    char item[64];
    while (e && *e && sscanf(e, "%63[^,]", item) == 1) {
        uint32_t L = kernel_data_alloc(8 + 4 * 16 + 16, 16), cell = L + 8, base = L + 16;
        W32(cell, base); W32(L + 4, cell); W32(L, base + 16);
        set_arg(base, lua_fake_string(item));
        Cpu saved = *c;
        c->esp -= 4; W32(c->esp, 0); c->ecx = L;
        f_0009E920(c);
        *c = saved;
        fprintf(stderr, "[cheats] AddToInventory(\"%s\")\n", item);
        e += strlen(item);
        if (*e == ',') e++;
    }
}

/* 0x192BD0 D3DDevice_Swap: FOTR_ARENA_AT; the swap rate log (runtime/framerate.c); a widescreen change
 * (runtime/widescreen.c) */
void f_00192BD0(Cpu *c) {
    framerate_swap();
    widescreen_swap(c);
    static unsigned n;
    static int at = -1;
    if (at < 0) at = getenv("FOTR_ARENA_AT") ? atoi(getenv("FOTR_ARENA_AT")) : 0;
    if (at && ++n == (unsigned)at && (cheats_arena() || atomic_load(&warp_pending))) {
        uint32_t L = kernel_data_alloc(8 + 4 * 16 + 16, 16), cell = L + 8, base = L + 16;
        W32(cell, base); W32(L + 4, cell); W32(L, base + 16);    /* one argument; f_00112F30 rewrites them */
        set_arg(base, lua_fake_string("Bag_End"));
        Cpu saved = *c;
        c->esp -= 4; W32(c->esp, 0); c->ecx = L;
        give_items(c);
        fprintf(stderr, "[cheats] warp at swap %u\n", n);
        f_00112F30(c);
        *c = saved;
    }
    f_00192BD0_lifted(c);
    framerate_swap_done();
    display_swap_done(framerate_swaps());
}

void f_000B4670_lifted(Cpu *c);
static void ap_note_player(Cpu *c, uint32_t player);
static int ap_ready;
static float rf(uint32_t a);

/* An object's name: [obj+4] points to a block whose first field is the name's characters (as GetName, 0xA03F0) */
static void obj_name(uint32_t o, char *out, size_t n) {
    out[0] = 0;
    if (!o || !R32(o + 4) || !R32(R32(o + 4))) return;
    uint32_t s = R32(R32(o + 4));
    size_t i = 0;
    while (i < n - 1 && (out[i] = (char)R8(s + (uint32_t)i))) i++;
    out[i] = 0;
}

/* 0xB4670: the nearest of the player's Ring targets. The player (edi) keeps a list of objects at +0x9B4 (count +0x9B8),
 * built at area load (0xB5480) from the objects with byte +0x1EF set; this returns the nearest one within the area's
 * "Ring min spin range" (eax) and stores its distance through the stack argument. The HUD Ring spins faster as that
 * distance falls (0x9A070). FOTR_RINGLOG=1 prints the list when it changes, the first target's position (its bounds' centre,
 * vtable +0xBC, as 0xB46D1) and the player's every 300 calls, and the nearest target in range when it changes. */
void f_000B4670(Cpu *c) {
    static int on = -1;
    if (on < 0) on = getenv("FOTR_RINGLOG") != 0;
    uint32_t player = c->edi, out = R32(c->esp + 4);
    f_000B4670_lifted(c);
    ap_note_player(c, player);
    if (!on) return;
    static uint32_t last_list, last_count, last_near;
    static unsigned calls;
    char nm[64];
    uint32_t list = R32(player + 0x9B4), count = R32(player + 0x9B8);
    if (list != last_list || count != last_count) {
        fprintf(stderr, "[ring] %u targets:", count);
        for (uint32_t i = 0; i < count && i < 64; i++) { obj_name(R32(list + 4 * i), nm, sizeof nm); fprintf(stderr, " %s", nm); }
        fprintf(stderr, "\n");
        last_list = list; last_count = count;
    }
    /* FOTR_TELEPORT=x,y,z: once the area is armed (FOTR_GOTO's 100 calls), find every copy of the player's position
     * (x, y, z within 0.5) in the first 64 MiB of guest memory, then write the target into all of them for 30 calls */
    static uint32_t tp_addr[64]; static int tp_n = -1, tp_left = 30;
    const char *tp = getenv("FOTR_TELEPORT");
    float tx, ty, tz;
    if (tp && ap_ready && tp_left > 0 && sscanf(tp, "%f,%f,%f", &tx, &ty, &tz) == 3) {
        if (tp_n < 0) {
            float px = rf(player + 0x110), py = rf(player + 0x114), pz = rf(player + 0x118);
            tp_n = 0;
            for (uint32_t a = 0x10000; a + 12 < 0x4000000 && tp_n < 64; a += 4)
                if (fabsf(rf(a) - px) < 0.5f && fabsf(rf(a + 4) - py) < 0.5f && fabsf(rf(a + 8) - pz) < 0.5f) {
                    tp_addr[tp_n++] = a;
                    fprintf(stderr, "[ring] position copy at 0x%X (player+0x%X)\n", a, a - player);
                }
        }
        for (int i = 0; i < tp_n; i++) {
            uint32_t u;
            memcpy(&u, &tx, 4); W32(tp_addr[i], u); memcpy(&u, &ty, 4); W32(tp_addr[i] + 4, u); memcpy(&u, &tz, 4); W32(tp_addr[i] + 8, u);
        }
        if (--tp_left == 0) fprintf(stderr, "[ring] teleported to (%.1f %.1f %.1f): %d copies written\n", tx, ty, tz, tp_n);
    }
    if (++calls % 300 == 1 && count) {           /* positions: the Placement matrix (+0xE0), translation in its last row */
        uint32_t o = R32(list);
        float m[16], p[16];
        for (int i = 0; i < 16; i++) { uint32_t a = R32(o + 0xE0 + 4 * (uint32_t)i), b = R32(player + 0xE0 + 4 * (uint32_t)i); memcpy(&m[i], &a, 4); memcpy(&p[i], &b, 4); }
        Cpu saved = *c;                            /* its bounds (vtable +0xBC, as 0xB46D1): centre at +0x50 */
        c->ecx = o; PUSH32(c, 0); guest_call(c, R32(R32(o) + 0xBC));
        uint32_t bv = c->eax;
        *c = saved;
        if (bv) for (int i = 0; i < 3; i++) { uint32_t a = R32(bv + 0x50 + 4 * (uint32_t)i); memcpy(&m[12 + i], &a, 4); }
        obj_name(o, nm, sizeof nm);
        fprintf(stderr, "[ring] %s at (%.1f %.1f %.1f), player at (%.1f %.1f %.1f)\n", nm, m[12], m[13], m[14], p[12], p[13], p[14]);
    }
    if (c->eax != last_near || (c->eax && calls % 120 == 0)) {
        float dist = 0;
        if (out) { uint32_t b = R32(out); memcpy(&dist, &b, 4); }
        obj_name(c->eax, nm, sizeof nm);
        fprintf(stderr, "[ring] nearest: %s at %.1f\n", c->eax ? nm : "(none in range)", c->eax ? dist : 0.0f);
        last_near = c->eax;
    }
}

/* ---- FOTR_WHERE and FOTR_GOTO: find named objects, walk the player to points (for checks the pad script cannot aim) */

static uint32_t ap_player;           /* the player object, from 0xB4670's edi */
/* ap_ready: an area with the player is running (declared above) */

static float rf(uint32_t a) { uint32_t u = R32(a); float f; memcpy(&f, &u, 4); return f; }

void f_000FC0E0(Cpu *c);

/* An object of the current area by name: 0xFC0E0 (ecx the lists [0x1F7310], eax the list 0-4, the name's characters on
 * the stack, ret 4), as AddToInventory does. Guest lock held. */
static uint32_t find_object(Cpu *c, const char *name) {
    uint32_t s = lua_fake_string(name) + 0x10;
    for (uint32_t i = 0; i < 5; i++) {
        Cpu saved = *c;
        c->ecx = R32(0x1F7310); c->eax = i;
        PUSH32(c, s); PUSH32(c, 0);
        f_000FC0E0(c);
        uint32_t o = c->eax;
        *c = saved;
        if (o) return o;
    }
    return 0;
}

/* FOTR_WHERE=name,...: each object's Placement translation and bounds centre (vtable +0xBC, +0x50) */
static void where_objects(Cpu *c) {
    const char *e = getenv("FOTR_WHERE");
    char nm[64];
    while (e && *e && sscanf(e, "%63[^,]", nm) == 1) {
        uint32_t o = find_object(c, nm);
        if (!o) fprintf(stderr, "[where] %s: not found\n", nm);
        else {
            Cpu saved = *c;
            c->ecx = o; PUSH32(c, 0); guest_call(c, R32(R32(o) + 0xBC));
            uint32_t bv = c->eax;
            *c = saved;
            fprintf(stderr, "[where] %s: placement (%.1f %.1f %.1f)", nm, rf(o + 0x110), rf(o + 0x114), rf(o + 0x118));
            if (bv) fprintf(stderr, ", bounds centre (%.1f %.1f %.1f)", rf(bv + 0x50), rf(bv + 0x54), rf(bv + 0x58));
            fprintf(stderr, "\n");
        }
        e += strlen(nm);
        if (*e == ',') e++;
    }
}

/* Called from 0xB4670's wrapper each time: arms the autopilot and FOTR_WHERE 100 calls after an area load */
static void ap_note_player(Cpu *c, uint32_t player) {
    static uint32_t last; static unsigned n;
    /* the Ring target list, rebuilt at each area load (0xB5480): its buffer and count */
    uint32_t area = R32(player + 0x9B4) ^ (R32(player + 0x9B8) << 24);
    if (area != last) { last = area; n = 0; ap_ready = 0; }
    ap_player = player;
    if (++n == 100) { ap_ready = 1; where_objects(c); }
}

/* FOTR_GOTO=step;step;...: g:x,y walk to (x, y) (within 40 units); p:bits:n hold FOTR_PAD-style button bits for n
 * polls; w:n wait n polls. Starts when the area has run 100 calls of 0xB4670. Steering: the stick is camera-relative,
 * so the angle between stick and world movement (theta) is learned from the player's motion and corrected each poll. */
int cheats_autopilot(uint32_t *buttons, int16_t *lx, int16_t *ly) {
    static const char *p; static int started, done;
    static unsigned left, polls, stuck;
    static float theta, lastx, lasty, best;
    static char step[64];
    const char *env = getenv("FOTR_GOTO");
    if (!env || done || !ap_ready) return 0;
    if (!started) { started = 1; p = env; step[0] = 0; fprintf(stderr, "[goto] start\n"); }
    float px = rf(ap_player + 0x110), py = rf(ap_player + 0x114);
    polls++;
    if (polls % 15 == 0) fprintf(stderr, "[goto] poll %u: player (%.1f %.1f %.1f)\n", polls, px, py, rf(ap_player + 0x118));
    for (;;) {
        if (!step[0]) {
            if (!*p) { done = 1; fprintf(stderr, "[goto] done at (%.1f %.1f)\n", px, py); return 0; }
            size_t i = 0;
            while (*p && *p != ';' && i < sizeof step - 1) step[i++] = *p++;
            step[i] = 0;
            if (*p == ';') p++;
            left = 0; stuck = 0; best = 1e30f;
            fprintf(stderr, "[goto] step %s from (%.1f %.1f)\n", step, px, py);
        }
        if (step[0] == 'w' || step[0] == 'p') {
            unsigned n = 0, bits = 0;
            if (step[0] == 'w') sscanf(step, "w:%u", &n); else sscanf(step, "p:%x:%u", &bits, &n);
            if (left == 0) left = n + 1;
            if (--left == 0) { step[0] = 0; continue; }
            *buttons |= bits;
            return 0;
        }
        float tx, ty;
        if (sscanf(step, "g:%f,%f", &tx, &ty) != 2) { step[0] = 0; continue; }
        float dx = tx - px, dy = ty - py, d = sqrtf(dx * dx + dy * dy);
        if (d < 40) { fprintf(stderr, "[goto] reached (%.1f %.1f)\n", px, py); step[0] = 0; continue; }
        if (d < best - 5) { best = d; stuck = 0; } else if (++stuck == 400) fprintf(stderr, "[goto] stuck at (%.1f %.1f), %.0f from target\n", px, py, d);
        float want = atan2f(dy, dx), stick = want - theta;
        float mx = px - lastx, my = py - lasty;
        if (polls % 8 == 0) {
            if (mx * mx + my * my > 4 && mx * mx + my * my < 10000) {     /* moved: learn theta */
                float err = atan2f(my, mx) - want;
                while (err > 3.14159f) err -= 6.28318f;
                while (err < -3.14159f) err += 6.28318f;
                theta += 0.3f * err;
            }
            lastx = px; lasty = py;
        }
        *lx = (int16_t)(cosf(stick) * 32000);
        *ly = (int16_t)(sinf(stick) * 32000);
        if (polls % 120 == 0) fprintf(stderr, "[goto] at (%.1f %.1f), %.0f to go, theta %.2f\n", px, py, d, theta);
        return 1;
    }
}
