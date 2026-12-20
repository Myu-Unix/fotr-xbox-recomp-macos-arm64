/* The settings menu (F2, or on a gamepad Back+Start or the touchpad click): a Dear ImGui window over the game.
 *
 * Dear ImGui (third_party/imgui, MIT, docs/setup.md) with its SDL3 platform backend and SDL_Renderer backend: the
 * window's frame is drawn by SDL_Renderer (runtime/display.c), and the menu is drawn after it, before the present.
 * ImGui only runs while the menu is open; the game gets no input then (display.c).
 *
 * Each setting is a row "Label   < value >" (no drop-down lists: they take three presses on a gamepad).
 * Gamepad: up/down (D-pad or left stick) choose a row, left/right change its value, A steps to the next value
 * (wrapping), B closes. Keyboard: the arrows, Space or Return, Escape. Mouse: click the arrows, or the row.
 *
 * The settings themselves live with what they change: nv2a.c (resolution scale), framerate.c, widescreen.c,
 * cheats.c; the info overlay and the debug log panel are display.c's. Every change except the arena warp is saved to
 * ./fotr.ini (runtime/config.c). Renderer, audio and language rows only edit the file: they apply at the next start. */
#include <string.h>
#include "settings_ui.h"
#include "config.h"
#include "imgui.h"
#include "imgui_internal.h"   /* SetKeyOwner, IsKeyPressed with an owner: left/right go to the row, not navigation */
#include "backends/imgui_impl_sdl3.h"
#include "backends/imgui_impl_sdlrenderer3.h"
#include <stdio.h>

extern "C" {
void nv2a_set_scale(int n);
int nv2a_scale(void);
int nv2a_scale_supported(void);
int framerate_60(void);
void framerate_set_60(int on);
int widescreen(void);
void widescreen_set(int on);
extern const char *const arena_label[];
void cheats_set_arena(int n);
int cheats_arena(void);
}
enum { ARENAS = 4 };   /* ARENA_COUNT in cheats.h */

static SDL_Window *g_win;
static SDL_Renderer *g_ren;
static SDL_Gamepad *g_pads[1];
static bool g_open, g_ready;
static ImGuiStyle g_base_style;
static float g_scale = -1;

void settings_ui_init(SDL_Window *win, SDL_Renderer *ren) {
    g_win = win; g_ren = ren;
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = NULL;                                       /* no imgui.ini */
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.ConfigNavCursorVisibleAlways = true;                     /* the selection shows from the first frame */
    ImGui::StyleColorsDark();
    ImGuiStyle &st = ImGui::GetStyle();
    st.WindowRounding = 6; st.FrameRounding = 4; st.GrabRounding = 4; st.PopupRounding = 4;
    st.WindowPadding = ImVec2(14, 12); st.ItemSpacing = ImVec2(10, 8); st.FramePadding = ImVec2(8, 4);
    st.FontSizeBase = 16;
    g_base_style = st;
    io.Fonts->AddFontDefaultVector();
    ImGui_ImplSDL3_InitForSDLRenderer(win, ren);
    ImGui_ImplSDLRenderer3_Init(ren);
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, g_pads, 0);
    g_ready = true;
}

void settings_ui_set_gamepad(SDL_Gamepad *pad) {
    if (!g_ready) return;
    g_pads[0] = pad;
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, g_pads, pad ? 1 : 0);
}

int settings_ui_is_open(void) { return g_open; }

void settings_ui_set_open(int open) {
    if (!g_ready || open == (int)g_open) return;
    g_open = open;
    if (open) {                     /* forget what ImGui saw last time: keys held then may be up long since */
        ImGuiIO &io = ImGui::GetIO();
        io.ClearEventsQueue();
        io.ClearInputKeys();
    }
}

void settings_ui_event(const SDL_Event *e) {
    if (g_ready && g_open) ImGui_ImplSDL3_ProcessEvent(e);
}

/* The UI grows with the window: 1 at 720 pixels high */
static void apply_scale(void) {
    int w = 0, h = 0;
    SDL_GetWindowSize(g_win, &w, &h);
    float s = h > 0 ? h / 720.0f : 1;
    s = s < 0.75f ? 0.75f : s > 3 ? 3 : s;
    if (s == g_scale) return;
    g_scale = s;
    ImGuiStyle &st = ImGui::GetStyle();
    st = g_base_style;
    st.ScaleAllSizes(s);
    st.FontScaleMain = s;
}

static const char *g_desc;   /* the focused or hovered row's description, shown under the rows */

/* A row "label   < value >": left/right change the value (stopping at the ends), A / Return / Space or a click on
 * the row step to the next (wrapping), a click on an arrow steps that way. Returns 1 if *v changed. */
static bool stepper(const char *label, int *v, int n, const char *const *names, const char *tip) {
    using namespace ImGui;
    ImGuiStyle &st = GetStyle();
    float fs = GetFontSize(), h = GetFrameHeight();
    float row_w = fs * 24, val_x = fs * 11, arrow_w = fs * 1.6f;
    ImVec2 p = GetCursorScreenPos();
    PushID(label);
    bool pressed = Selectable("##row", false, ImGuiSelectableFlags_None, ImVec2(row_w, h));
    ImGuiID id = GetItemID();
    bool focused = IsItemFocused();
    PopID();
    int d = 0;
    if (focused) {                  /* the row takes left/right from navigation, which would do nothing with them */
        static const ImGuiKey left[] = { ImGuiKey_LeftArrow, ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadLStickLeft };
        static const ImGuiKey right[] = { ImGuiKey_RightArrow, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickRight };
        for (int i = 0; i < 3; i++) {
            SetKeyOwner(left[i], id); SetKeyOwner(right[i], id);
            if (IsKeyPressed(left[i], ImGuiInputFlags_Repeat, id)) d = -1;
            if (IsKeyPressed(right[i], ImGuiInputFlags_Repeat, id)) d = 1;
        }
    }
    float vx0 = p.x + val_x, vx1 = p.x + row_w - st.FramePadding.x;
    int old = *v, nv = old;
    if (pressed) {
        float mx = GetIO().MousePos.x;
        bool mouse = IsItemHovered() && IsMouseReleased(ImGuiMouseButton_Left);
        if (mouse && mx >= vx0 && mx < vx0 + arrow_w) d = -1;
        else if (mouse && mx >= vx1 - arrow_w && mx < vx1) d = 1;
        else nv = (old + 1) % n;
    }
    if (d) nv = old + d < 0 ? 0 : old + d >= n ? n - 1 : old + d;
    *v = nv;

    ImDrawList *dl = GetWindowDrawList();
    float ty = p.y + (h - fs) * 0.5f;
    ImU32 text = GetColorU32(ImGuiCol_Text), dim = GetColorU32(ImGuiCol_TextDisabled);
    dl->AddText(ImVec2(p.x + st.FramePadding.x, ty), text, label);
    dl->AddRectFilled(ImVec2(vx0, p.y + 2), ImVec2(vx1, p.y + h - 2), GetColorU32(ImGuiCol_FrameBg), st.FrameRounding);
    float aw = fs * 0.32f, cy = p.y + h * 0.5f;      /* the arrows: dim at the ends */
    ImVec2 lc(vx0 + arrow_w * 0.5f, cy), rc(vx1 - arrow_w * 0.5f, cy);
    dl->AddTriangleFilled(ImVec2(lc.x - aw, cy), ImVec2(lc.x + aw * 0.7f, cy - aw), ImVec2(lc.x + aw * 0.7f, cy + aw),
                          nv > 0 ? text : dim);
    dl->AddTriangleFilled(ImVec2(rc.x + aw, cy), ImVec2(rc.x - aw * 0.7f, cy + aw), ImVec2(rc.x - aw * 0.7f, cy - aw),
                          nv < n - 1 ? text : dim);
    const char *name = names[nv];
    float tw = CalcTextSize(name).x;
    dl->AddText(ImVec2((vx0 + vx1 - tw) * 0.5f, ty), text, name);
    if (tip && (focused || IsItemHovered())) g_desc = tip;
    return nv != old;
}

void settings_ui_draw(int *overlay, int *debuglog, int base_w, int base_h) {
    if (!g_ready || !g_open) return;
    apply_scale();
    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();

    ImGuiIO &io = ImGui::GetIO();
    /* B or Escape closes */
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) g_open = false;

    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowFocus();
    bool keep = true;
    ImGuiWindowFlags wf = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove |
                          ImGuiWindowFlags_NoSavedSettings;
    bool shown = g_open;
    if (shown && ImGui::Begin("Settings", &keep, wf)) {
        g_desc = NULL;
        ImGui::SeparatorText("Display");
        char items[4][48];
        const char *scales[4];
        for (int i = 0; i < 4; i++) {
            if (base_w > 0) snprintf(items[i], sizeof items[i], "%dx  (%dx%d)", i + 1, base_w * (i + 1), base_h * (i + 1));
            else snprintf(items[i], sizeof items[i], "%dx", i + 1);
            scales[i] = items[i];
        }
        static const char *const fps_names[2] = { "30 FPS (original)", "60 FPS (experimental)" };
        static const char *const wide_names[2] = { "4:3", "16:9" };
        static const char *const shown_names[2] = { "Hidden", "Shown" };
        int v = nv2a_scale() - 1;
        if (!nv2a_scale_supported()) {   /* the native renderer: 1x only for now; the row says so instead of refusing */
            snprintf(items[0], sizeof items[0], "1x  (native: 1x only)");
            v = 0;
            stepper("Resolution scale", &v, 1, scales, "The renderer draws at the game's own size only, for now.");
        } else if (stepper("Resolution scale", &v, 4, scales, "The GPU renders the game at this multiple of its own size.")) {
            nv2a_set_scale(v + 1);
            config_set_int("scale", v + 1);
        }
        v = framerate_60();
        if (stepper("Frame rate", &v, 2, fps_names,
                    "60 FPS: the game presents at every vertical blank instead of every second one. "
                    "Experimental: the gameplay timing at 60 FPS is not fully tested.")) {
            framerate_set_60(v);
            config_set_int("60fps", v);
        }
        v = widescreen();
        if (stepper("Widescreen", &v, 2, wide_names, "The game's own widescreen mode: a wider horizontal field of view.")) {
            widescreen_set(v);
            config_set_int("widescreen", v);
        }

        ImGui::SeparatorText("Overlays");
        if (stepper("Info overlay (F1)", overlay, 2, shown_names, "Frame rate, GPU, renderer and platform in the top-left corner."))
            config_set_int("overlay", *overlay);
        if (stepper("Debug log", debuglog, 2, shown_names, "The game's debug output in a panel at the bottom."))
            config_set_int("debuglog", *debuglog);

        ImGui::SeparatorText("At the next start");
        {   /* what fotr.ini holds, not what runs: these need a restart */
            static const char *const lang_keys[5] = { "en", "de", "fr", "es", "it" };
            static const char *const lang_names[5] = { "English", "Deutsch", "Fran\xc3\xa7" "ais", "Espa\xc3\xb1" "ol", "Italiano" };
            static char lang_tip[160];
            const char *l = config_get("lang");
            v = 0;
            for (int i = 0; i < 5; i++) if (l && !strcasecmp(l, lang_keys[i])) v = i;
            snprintf(lang_tip, sizeof lang_tip, "The console's language: the game's subtitles, voices, menus and movies. "
                     "Saved in fotr.ini, applied at the next start.");
            if (stepper("Language", &v, 5, lang_names, lang_tip)) config_set("lang", lang_keys[v]);
            static const char *const player_names[2] = { "Frodo", "Bilbo" };
            const char *b = config_get("bilbo");
            v = b && *b && strcmp(b, "0") ? 1 : 0;
            if (stepper("Player model", &v, 2, player_names, "Bilbo: Frodo drawn with Bilbo's model, for fun. He has "
                        "only his own few animations. Needs `make bilbo`; applied at the next start."))
                config_set("bilbo", v ? "1" : "0");
        }

        ImGui::SeparatorText("Developer");
        v = cheats_arena();
        if (stepper("Arena warp", &v, ARENAS, arena_label,
                    "The next door or area exit leads to this unused combat test arena instead (once)."))
            cheats_set_arena(v);
        ImGui::TextDisabled("%s", cheats_arena() ? "Pending: on the next door or area exit" : " ");

        ImGui::Separator();
        /* the description: two lines kept, so the window does not change size */
        float fs = ImGui::GetFontSize();
        ImVec2 dp = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(fs * 24, ImGui::GetTextLineHeight() * 2 + ImGui::GetStyle().ItemSpacing.y));
        if (g_desc) {
            ImGui::GetWindowDrawList()->AddText(NULL, 0, dp, ImGui::GetColorU32(ImGuiCol_Text), g_desc, NULL, fs * 24);
        }
        ImGui::Separator();
        if (ImGui::Button("Close")) g_open = false;
        ImGui::SameLine();
        ImGui::TextDisabled(g_pads[0] ? "Left/Right change   B close" : "Left/Right change   Esc or F2 close");
    }
    if (shown) ImGui::End();
    if (!keep) g_open = false;

    ImGui::Render();
    /* ImGui draws in window coordinates: the game's letterboxed logical presentation is off meanwhile */
    int lw, lh; SDL_RendererLogicalPresentation lm;
    SDL_GetRenderLogicalPresentation(g_ren, &lw, &lh, &lm);
    SDL_SetRenderLogicalPresentation(g_ren, 0, 0, SDL_LOGICAL_PRESENTATION_DISABLED);
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), g_ren);
    SDL_SetRenderLogicalPresentation(g_ren, lw, lh, lm);
}
