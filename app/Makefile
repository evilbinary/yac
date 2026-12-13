YAC_ROOT ?= $(abspath ..)
YUI_ROOT ?= ../yui
YUI_LIBDIR ?= $(YUI_ROOT)/build/pc/None/None
# Prefer native yc_a from `make yc` (build/yc_tmp); .exe for PE hosts / Git Bash.
YC ?= $(firstword $(wildcard \
	$(YAC_ROOT)/yc \
	$(YAC_ROOT)/build/yc_tmp/yc_a.exe \
	$(YAC_ROOT)/build/yc_tmp/yc_a \
	$(YAC_ROOT)/yc_a.exe \
	$(YAC_ROOT)/yc_a) \
	$(YAC_ROOT)/build/yc_tmp/yc_a)
YC_PKG ?= --pkg src-self,pkg
YC_PKG_LLM ?= --pkg src-self,pkg,app/llm/transformer
YC_PKG_SNAP ?= --pkg src-self,pkg,app/llm/snapshot
# e.g. make lantern YC_FLAGS=-g  for nm/gdb function names
YC_FLAGS ?=

CC ?= gcc
# Drop -Dmain=SDL_main: the glue is a shared library, not the SDL entry point.
SDL_CFLAGS := $(shell pkg-config --cflags sdl2 SDL2_ttf SDL2_image 2>/dev/null | sed 's/-Dmain=SDL_main//')
SDL_LIBS := $(shell pkg-config --libs sdl2 SDL2_ttf SDL2_image)

# Prebuilt .a from ya is ASan-instrumented; the .so must match.
ASAN ?= -fsanitize=address

YUI_INC = -I$(YUI_ROOT)/src -I$(YUI_ROOT)/lib/cjson \
	-I$(YUI_ROOT)/lib/yaml2json -I$(YUI_ROOT)/platform/common

CFLAGS ?= -std=c11 -fPIC -O2 -g $(ASAN) $(SDL_CFLAGS) $(YUI_INC)

SO = native/libyui_yac.so
CANVAS_SO = native/libyui_canvas.so
CANVAS_LIBS := $(shell pkg-config --libs sdl2 SDL2_ttf SDL2_image 2>/dev/null | sed -e 's/-Dmain=SDL_main//' -e 's/-mwindows//' -e 's/-lmingw32//' -e 's/-lSDL2main//')
BOOT_C = $(YUI_ROOT)/platform/common/yui_boot.c

# DAG: glue → yui → yaml2json → yaml/cjson; tsm/socket leaf. No cycle.
YUI_LIBS = \
	$(YUI_LIBDIR)/libyui.a \
	$(YUI_LIBDIR)/libyaml2json.a \
	$(YUI_LIBDIR)/libyaml.a \
	$(YUI_LIBDIR)/libcjson.a \
	$(YUI_LIBDIR)/libtsm.a \
	$(YUI_LIBDIR)/libsocket.a \
	$(SDL_LIBS) -lfreetype -lm -ldl -lpthread \
	-ldwmapi -luser32 -lgdi32 -lcomdlg32 -lshell32 -lole32 -luuid -lwinmm \
	-lws2_32

.PHONY: all so canvas apps nogui counter hello lantern llm llm-trigram llm-transformer llm-train llm-infer llm-snapshot llm-snapshot-train llm-snapshot-infer clean

all: so apps

# No-GUI build: everything that needs no libyui_yac.so (no YUI tree / SDL2).
nogui: llm

so: $(SO)

# Standalone Canvas2D bridge used by the JS browser stub.  It links SDL_image
# for real PNG/JPEG decoding and does not need the external yui tree.
$(CANVAS_SO): native/yui_canvas.c
	$(CC) -std=c11 -fPIC -O2 -g -shared -o $@ $< $(SDL_CFLAGS) $(CANVAS_LIBS)

canvas: $(CANVAS_SO)

# --export-all-symbols is REQUIRED: libcjson.a carries dllexport attributes
# (cJSON's CJSON_PUBLIC), and one explicit dllexport turns OFF ld's default
# auto-export for the whole link. Without it the .so exported only the 78
# cJSON_* names, GetProcAddress("yui_yac_init") returned 0, and the yac side
# called address 0 -> SIGSEGV with rip=0 at yui init (2026-10-28, domtest).
$(SO): native/yui_yac.c $(BOOT_C) $(YUI_LIBDIR)/libyui.a
	mkdir -p native
	$(CC) $(CFLAGS) -shared -o $@ native/yui_yac.c $(BOOT_C) $(YUI_LIBS) \
		-Wl,--export-all-symbols

apps: counter hello lantern llm

counter: $(SO)
	mkdir -p $(YAC_ROOT)/build/app
	cd $(YAC_ROOT) && $(YC) $(YC_PKG) $(YC_FLAGS) app/counter/main.yac -o app/counter/counter
	chmod +x counter/counter

hello: $(SO)
	mkdir -p $(YAC_ROOT)/build/app
	cd $(YAC_ROOT) && $(YC) $(YC_PKG) $(YC_FLAGS) app/hello/main.yac -o app/hello/hello
	chmod +x hello/hello

lantern: $(SO)
	mkdir -p $(YAC_ROOT)/build/app
	cd $(YAC_ROOT) && $(YC) $(YC_PKG) $(YC_FLAGS) app/lantern/main.yac -o app/lantern/lantern
	chmod +x lantern/lantern

# No YUI. Examples live in app/llm/<name>/ ; shared corpus at app/llm/corpus.txt.
llm: llm-trigram

llm-trigram:
	mkdir -p $(YAC_ROOT)/build/app
	cd $(YAC_ROOT) && $(YC) $(YC_PKG) $(YC_FLAGS) app/llm/trigram/main.yac -o app/llm/trigram/trigram
	chmod +x llm/trigram/trigram

llm-transformer: llm-train llm-infer

llm-train:
	mkdir -p $(YAC_ROOT)/build/app
	cd $(YAC_ROOT) && $(YC) $(YC_PKG_LLM) $(YC_FLAGS) app/llm/transformer/train.yac -o app/llm/transformer/train
	chmod +x llm/transformer/train

llm-infer:
	mkdir -p $(YAC_ROOT)/build/app
	cd $(YAC_ROOT) && $(YC) $(YC_PKG_LLM) $(YC_FLAGS) app/llm/transformer/infer.yac -o app/llm/transformer/infer
	chmod +x llm/transformer/infer

llm-snapshot: llm-snapshot-train llm-snapshot-infer

llm-snapshot-train:
	mkdir -p $(YAC_ROOT)/build/app
	cd $(YAC_ROOT) && $(YC) $(YC_PKG_SNAP) $(YC_FLAGS) app/llm/snapshot/train.yac -o app/llm/snapshot/train
	chmod +x llm/snapshot/train

llm-snapshot-infer:
	mkdir -p $(YAC_ROOT)/build/app
	cd $(YAC_ROOT) && $(YC) $(YC_PKG_SNAP) $(YC_FLAGS) app/llm/snapshot/infer.yac -o app/llm/snapshot/infer
	chmod +x llm/snapshot/infer

clean:
	rm -f $(SO) $(CANVAS_SO) native/yui_host counter/counter hello/hello lantern/lantern \
		llm/llm llm/llm.exe llm/trigram/trigram llm/trigram/trigram.exe \
		llm/train llm/train.exe llm/infer llm/infer.exe llm/transformer.w \
		llm/transformer/train llm/transformer/train.exe \
		llm/transformer/infer llm/transformer/infer.exe \
		llm/transformer/transformer.w \
		llm/snapshot/train llm/snapshot/train.exe \
		llm/snapshot/infer llm/snapshot/infer.exe \
		llm/snapshot/snapshot.w
	rm -rf $(YAC_ROOT)/build/app
