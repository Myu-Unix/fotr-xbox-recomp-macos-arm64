# Build of the static recompilation. Everything it produces goes under build/ (git-ignored):
#
#   build/recomp/   lifted C from tools/lift.py: a translation of the game code, never committed
#   build/obj/      object files
#   build/bin/      test programs, and later the port's executable
#
#   make map        the function map from your Default.xbe (function-map/, also made on demand by the targets below)
#   make test       lift the tested functions, compile them with runtime/ and tests/, run the tests
#   make recomp     lift the whole program and compile it (build/obj/all.o)
#   make port       link it with the runtime: build/bin/fotr, run as build/bin/fotr [unpackedISO]
#   make app        a launcher app for the Dock: ~/Applications/FOTR.app (tools/make_app.sh)
#   make census     what the lifter cannot translate yet
#   make clean      remove build/
#
# Lifting needs capstone in .venv (docs/setup.md) and the function map, which `make map` builds from your own
# Default.xbe and the XbSymbolDatabase checkout (third_party/, docs/setup.md).

PY      ?= .venv/bin/python
ifeq ($(origin CXX),default)
CXX     := clang++
endif
ifeq ($(origin CC),default)
CC      := clang
endif
XBE     := unpackedISO/Default.xbe
B       := build
# -ffp-contract=off: x86 rounds every SSE/x87 operation; a fused multiply-add on arm64 would not
CFLAGS  ?= -O2
CFLAGS  += -std=c11 -ffp-contract=off -Wall -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable \
           -Wno-nullability-completeness -Iruntime

LIFT_DEPS := tools/lift.py function-map/functions.json symbols/manual.json $(XBE)
RUNTIME_H := $(wildcard runtime/*.h runtime/gpu/*.h runtime/audio/*.h)
LIFT      := $(PY) tools/lift.py

TESTS := crt_leaf x87_math simd

.PHONY: map test recomp port bilbo census app clean

# The function map (docs/setup.md): the analyzer, the XDK signatures matched against it, the analyzer again
map: function-map/functions.json
function-map/functions.json: analyze_xbe.py tools/match_xdk.py symbols/manual.json $(XBE)
	@test -f $(XBE) || { echo "$(XBE) not found: extract your disc there first (README, The game files)"; exit 1; }
	@test -d third_party/XbSymbolDatabase/src || { echo "third_party/XbSymbolDatabase not found: see README (Dependencies)"; exit 1; }
	$(PY) analyze_xbe.py
	python3 tools/match_xdk.py
	$(PY) analyze_xbe.py
.DELETE_ON_ERROR:

test: $(TESTS:%=$(B)/bin/%_test) $(B)/bin/chain_test
	@for t in $(TESTS) chain; do echo "== $$t"; $(B)/bin/$${t}_test $(XBE) || exit 1; done

# ---- lifted units for the tests
CRT_LEAF := strlen _allmul memset memmove memcpy memcmp strcmp strncmp strcpy strcat strchr strrchr strncpy strstr \
            strpbrk strcspn _alldiv _allrem _aulldiv _aullrem _allshr _aullshr
X87_MATH := _ftol2 sqrt _CIsqrt sin _CIsin cos _CIcos tan _CItan atan _CIatan atan2 _CIatan2 asin _CIasin acos \
            _CIacos exp _CIexp log _CIlog log10 _CIlog10 pow _CIpow floor ceil fmod _CIfmod ldexp frexp
# game vector math (by address) and the XGRPH swizzlers, with what they call
SIMD     := 0x117A0 0x11BE50 0x11A60 0x1A510 --closure --names XGSwizzleRect XGUnswizzleRect

$(B)/recomp/crt_leaf.c: $(LIFT_DEPS)
	$(LIFT) --names $(CRT_LEAF) -o $@
$(B)/recomp/x87_math.c: $(LIFT_DEPS)
	$(LIFT) --closure --names $(X87_MATH) -o $@
$(B)/recomp/simd.c: $(LIFT_DEPS)
	$(LIFT) $(SIMD) -o $@

$(B)/bin/%_test: $(B)/recomp/%.c tests/%_test.c runtime/guest.c $(RUNTIME_H)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(B)/recomp/$*.c runtime/guest.c tests/$*_test.c -lm -o $@

# chain_test runs on the whole lifted program with the kernel replaced (needs build/obj/all.o: make recomp)
$(B)/bin/chain_test: $(B)/obj/all.o $(B)/obj/rt_guest.o $(B)/obj/rt_kernel.o $(B)/obj/rt_xapi.o $(B)/obj/rt_debuglog.o $(B)/obj/rt_widescreen.o \
                    tests/chain_test.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $^ -lm -o $@

# ---- the whole program
recomp: $(B)/obj/all.o

# game functions the runtime wraps: their translation is also named f_X_lifted (runtime/wrap.list)
$(B)/recomp/all.c: $(LIFT_DEPS) runtime/wrap.list
	$(LIFT) --all --wrap runtime/wrap.list -o $@
$(B)/obj/all.o: $(B)/recomp/all.c $(RUNTIME_H)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS:-O2=-O1) -c $< -o $@

# ---- the port: the whole program with the runtime (kernel replaced)
RUNTIME_SRC := runtime/guest.c runtime/kernel.c runtime/xapi.c runtime/mmio.c runtime/nv2a.c runtime/gpu/fifo.c runtime/gpu/pgraph.c runtime/gpu/draw.c runtime/gpu/vsh.c runtime/gpu/tex.c runtime/gpu/psh.c runtime/gpu/vk.c runtime/apu.c runtime/audio/apu.c runtime/audio/voice.c runtime/xinput.c \
               runtime/display.c runtime/debuglog.c runtime/cheats.c runtime/framerate.c runtime/widescreen.c runtime/watchdog.c \
               runtime/config.c runtime/main.c
RUNTIME_OBJ := $(RUNTIME_SRC:runtime/%.c=$(B)/obj/rt_%.o)

# SDL3, MoltenVK, glslang and the Vulkan headers from Homebrew.
# Homebrew's prefix (/opt/homebrew on Apple silicon); `make BREW=...` for another
BREW       ?= $(shell brew --prefix 2>/dev/null || echo /opt/homebrew)
SDL_CFLAGS := $(shell pkg-config --cflags sdl3)
SDL_LIBS   := $(shell pkg-config --libs sdl3)
VK_LIBS    := -L$(BREW)/lib -lMoltenVK -lglslang -lglslang-default-resource-limits -lc++
# An explicit SDK root: the default search puts /usr/local/include first, whose copies of the C headers shadow libc++
CXX_STDINC := -isysroot $(shell xcrun --show-sdk-path)

port: $(B)/bin/fotr

$(B)/obj/rt_%.o: runtime/%.c $(RUNTIME_H)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@
$(B)/obj/rt_audio/apu.o: CFLAGS += $(SDL_CFLAGS)
$(B)/obj/rt_display.o: CFLAGS += $(SDL_CFLAGS)
$(B)/obj/rt_gpu/vk.o: CFLAGS += -I$(BREW)/opt/vulkan-headers/include -I$(BREW)/opt/glslang/include
# The settings menu: Dear ImGui (third_party/imgui, MIT, docs/setup.md) with its SDL3 and SDL_Renderer backends
IMGUI_DIR  := third_party/imgui
IMGUI_SRC  := $(addprefix $(IMGUI_DIR)/, imgui.cpp imgui_draw.cpp imgui_tables.cpp imgui_widgets.cpp \
              backends/imgui_impl_sdl3.cpp backends/imgui_impl_sdlrenderer3.cpp)
IMGUI_OBJ  := $(IMGUI_SRC:$(IMGUI_DIR)/%.cpp=$(B)/obj/imgui/%.o) $(B)/obj/rt_settings_ui.o
IMGUI_CXXFLAGS := -O2 -std=c++17 $(CXX_STDINC) -I$(IMGUI_DIR) $(SDL_CFLAGS)
$(B)/obj/imgui/%.o: $(IMGUI_DIR)/%.cpp
	@mkdir -p $(@D)
	$(CXX) $(IMGUI_CXXFLAGS) -w -c $< -o $@
$(B)/obj/rt_settings_ui.o: runtime/settings_ui.cpp runtime/settings_ui.h
	@mkdir -p $(@D)
	$(CXX) $(IMGUI_CXXFLAGS) -Wall -c $< -o $@

$(B)/bin/fotr: $(B)/obj/all.o $(RUNTIME_OBJ) $(IMGUI_OBJ)
	@mkdir -p $(@D)
	$(CC) $^ $(SDL_LIBS) $(VK_LIBS) -lm -o $@

# fotr.ini `bilbo = 1`: Frodo with Bilbo's model, from the disc's files (tools/bilbo_mod.py)
DISC ?= unpackedISO
bilbo:
	python3 tools/bilbo_mod.py $(DISC) $(B)/mods/bilbo

census:
	$(LIFT) --census

app:
	sh tools/make_app.sh

clean:
	rm -rf $(B)
