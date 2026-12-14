/* Yac ↔ YUI glue. Register click handler before yui_init; poll clicks as ints. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET yac_sock;
#define yac_close closesocket
#else
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
typedef int yac_sock;
#define yac_close close
#endif

#include "yui_boot.h"
#include "event.h"
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <SDL2/SDL_image.h>
#include "layer.h"
#include "backend.h"
#include "game/game.h"
#include "layer_update.h"
#include "layer_lifecycle.h"
#include "layout.h"
#include "render.h"
#include "theme_manager.h"
#include "log.h"
#include "focus.h"
#include "perf/perf.h"
#include "cJSON.h"
#include "layer_properties.h"
#include "component_registry.h"

/* defined in the DOM bridge below; used by yui_yac_render_json above it */
int yui_dom_create(const char* parent_id, const char* json);

extern int yui_last_key_code;
extern int yui_last_key_type;

static char g_click[YUI_LAYER_ID_MAX];
static int g_have_click;
static int g_auto_left = -1;

/* Native key queue: the yui key listener runs before layer/focus handling.
 * Browser apps read keys through DOM listeners, so the bridge polls this
 * queue and dispatches DOM keydown/keyup. A single last-key global loses
 * events when a frame runs slower than typing. */
#define YAC_KEYQ 256
static int g_keyq_code[YAC_KEYQ];
static int g_keyq_type[YAC_KEYQ];
static int g_keyq_head, g_keyq_tail;
static int g_key_last_code, g_key_last_type;

static void yac_on_key(const KeyEvent* ev) {
    int next;
    if (!ev || (ev->type != KEY_EVENT_DOWN && ev->type != KEY_EVENT_UP)) return;
    /* SDL repeats a held key every frame; the DOM app treats each keydown as
     * a fresh transition, so repeats would start/navigate repeatedly. */
    if (ev->type == KEY_EVENT_DOWN && ev->data.key.repeat) return;
    next = (g_keyq_tail + 1) % YAC_KEYQ;
    if (next == g_keyq_head) return; /* drop on overflow, keep the loop alive */
    g_keyq_code[g_keyq_tail] = ev->data.key.key_code;
    g_keyq_type[g_keyq_tail] = (int)ev->type;
    g_keyq_tail = next;
}

/* Deepest layer under (x,y), front-most child first. The DOM bridge ids
 * every attached node, so this is the node the mouse actually hit. */
static Layer* yac_layer_at(Layer* l, int x, int y) {
    int i;
    if (!l || !l->visible) return NULL;
    if (x < l->rect.x || y < l->rect.y ||
        x >= l->rect.x + l->rect.w || y >= l->rect.y + l->rect.h) return NULL;
    for (i = l->child_count - 1; i >= 0; i--) {
        Layer* h = yac_layer_at(l->children[i], x, y);
        if (h) return h;
    }
    if (l->sub) {
        Layer* h = yac_layer_at(l->sub, x, y);
        if (h) return h;
    }
    return l;
}

/* YUI's named "yac_click" event is registered but never invoked by the
 * backend, so real mouse clicks never reached the bridge. A global pointer
 * listener plus a root hit-test is independent of component click handlers. */
static void yac_on_pointer(const PointerEvent* ev) {
    Layer *root, *hit;
    if (!ev) return;
    if (getenv("YAC_DEBUG_CLICK") && ev->device == POINTER_DEVICE_MOUSE &&
        (ev->phase == POINTER_DOWN || ev->phase == POINTER_UP)) {
        fprintf(stderr, "PTR phase=%d %d,%d button=%d\n", (int)ev->phase,
                ev->x, ev->y, ev->button);
    }
    if (ev->phase != POINTER_UP || ev->button != SDL_BUTTON_LEFT) return;
    root = yui_get_root();
    hit = yac_layer_at(root, ev->x, ev->y);
    if (getenv("YAC_DEBUG_CLICK")) {
        fprintf(stderr, "PTR up %d,%d root=%p hit=%p id=%s\n", ev->x, ev->y,
                (void*)root, (void*)hit, hit ? hit->id : "-");
    }
    while (hit && hit->id[0] == '\0') hit = hit->parent;
    if (!hit) return;
    if (getenv("YAC_DEBUG_CLICK")) {
        fprintf(stderr, "PTR click id=%s\n", hit->id);
    }
    strncpy(g_click, hit->id, sizeof(g_click) - 1);
    g_click[sizeof(g_click) - 1] = '\0';
    g_have_click = 1;
}

int yui_yac_key_poll(void) { return g_keyq_head != g_keyq_tail; }
int yui_yac_key_pop(void) {
    if (g_keyq_head == g_keyq_tail) return 0;
    g_key_last_code = g_keyq_code[g_keyq_head];
    g_key_last_type = g_keyq_type[g_keyq_head];
    g_keyq_head = (g_keyq_head + 1) % YAC_KEYQ;
    return g_key_last_code;
}
int yui_yac_key_pop_type(void) { return g_key_last_type; }
/* CI: enqueue the same record the yui key listener produces. */
void yui_yac_key_set(int code, int type) {
    int next = (g_keyq_tail + 1) % YAC_KEYQ;
    if (next == g_keyq_head) return;
    g_keyq_code[g_keyq_tail] = code;
    g_keyq_type[g_keyq_tail] = type;
    g_keyq_tail = next;
}

static void* yac_on_click(void* data) {
    Layer* layer = (Layer*)data;
    if (!layer || layer->id[0] == '\0') {
        return NULL;
    }
    strncpy(g_click, layer->id, sizeof(g_click) - 1);
    g_click[sizeof(g_click) - 1] = '\0';
    g_have_click = 1;
    if (strcmp(layer->id, "quit") == 0) {
        backend_request_quit(0);
    }
    return NULL;
}

int yui_yac_init(const char* json_path, const char* assets_dir) {
    /* We live in a shared library, not the SDL_main entry point. */
    SDL_SetMainReady();
    const char* assets = assets_dir;
    const char* af;
    g_have_click = 0;
    g_click[0] = '\0';
    if (getenv("YUI_HEADLESS") != NULL) {
        backend_set_headless(1);
    }
    af = getenv("YUI_AUTO_FRAMES");
    g_auto_left = (af && af[0]) ? atoi(af) : -1;
    register_event_handler("yac_click", yac_on_click);
    register_pointer_event_listener(yac_on_pointer);
    register_key_event_listener(yac_on_key);
    if (getenv("YAC_DEBUG_CLICK")) {
        fprintf(stderr, "YUI input hooks registered\n");
    }
    if (assets && assets[0] == '\0') {
        assets = NULL;
    }
    return yui_init(json_path, assets);
}

static void yui_yac_rgb(int rgb, Color* c) {
    c->r = (unsigned char)((rgb >> 16) & 255);
    c->g = (unsigned char)((rgb >> 8) & 255);
    c->b = (unsigned char)(rgb & 255);
    c->a = 255;
}

int yui_yac_game_boot(const char* scene_path) {
    srand((unsigned)backend_get_ticks());
    game_init();
    game_set_enabled(1);
    game_set_paused(0);
    if (!scene_path || scene_path[0] == '\0') {
        return 0;
    }
    if (!game_load_scene_json(scene_path)) {
        fprintf(stderr, "yui: game scene failed: %s\n", scene_path);
        return -1;
    }
    return 0;
}

int yui_yac_game_key(const char* name) {
    return name ? game_input_down(name) : 0;
}

int yui_yac_game_vel(const char* id, int vx, int vy) {
    GameEntity* e = game_find(id);
    if (!e) {
        return -1;
    }
    e->vx = (float)vx;
    e->vy = (float)vy;
    return 0;
}

int yui_yac_game_get(const char* id, int which) {
    GameEntity* e = game_find(id);
    if (!e) {
        return 0;
    }
    if (which == 1) {
        return (int)e->y;
    }
    if (which == 2) {
        return e->alive;
    }
    return (int)e->x;
}

int yui_yac_game_pos(const char* id, int x, int y) {
    GameEntity* e = game_find(id);
    if (!e) {
        return -1;
    }
    e->x = (float)x;
    e->y = (float)y;
    return 0;
}

int yui_yac_game_spawn(const char* id, const char* tag, int x, int y, int rgb) {
    static int seq;
    char auto_id[GAME_ID_LEN];
    const char* use = id;
    GameEntity* e;
    Color c;
    if (!tag || tag[0] == '\0') {
        return -1;
    }
    if (!use || use[0] == '\0') {
        snprintf(auto_id, sizeof(auto_id), "%s_%d", tag, seq++);
        use = auto_id;
    }
    e = game_spawn(use);
    if (!e) {
        return -1;
    }
    strncpy(e->tag, tag, GAME_ID_LEN - 1);
    e->tag[GAME_ID_LEN - 1] = '\0';
    e->x = (float)x;
    e->y = (float)y;
    e->z = 5.0f;
    e->w = 16.0f;
    e->h = 16.0f;
    e->cw = 16.0f;
    e->ch = 16.0f;
    yui_yac_rgb(rgb, &c);
    e->color = c;
    return 0;
}

int yui_yac_game_box(const char* id, int w, int h) {
    GameEntity* e = game_find(id);
    if (!e) {
        return -1;
    }
    e->w = w > 0 ? (float)w : e->w;
    e->h = h > 0 ? (float)h : e->h;
    e->cw = e->w;
    e->ch = e->h;
    return 0;
}

int yui_yac_game_hit(const char* id, const char* tag) {
    GameEntity* p = game_find(id);
    GameEntity* hits[32];
    int n;
    int i;
    if (!p || !tag) {
        return 0;
    }
    n = game_find_all_by_tag(tag, hits, 32);
    for (i = 0; i < n; i++) {
        if (hits[i] && game_entities_overlap(p, hits[i])) {
            game_destroy(hits[i]);
            return 1;
        }
    }
    return 0;
}

int yui_yac_game_cull(const char* tag, int y_max) {
    GameEntity* hits[64];
    int n;
    int i;
    int gone = 0;
    if (!tag || tag[0] == '\0') {
        return 0;
    }
    n = game_find_all_by_tag(tag, hits, 64);
    for (i = 0; i < n; i++) {
        if (hits[i] && hits[i]->alive && (int)hits[i]->y > y_max) {
            game_destroy(hits[i]);
            gone++;
        }
    }
    return gone;
}

int yui_yac_game_burst(int x, int y, int rgb) {
    Color c;
    yui_yac_rgb(rgb, &c);
    return game_spawn_particles((float)x, (float)y, 14, c, 90.0f, 0.45f);
}

int yui_yac_rand(int n) {
    if (n <= 0) {
        return 0;
    }
    return rand() % n;
}

/* Game-canvas mode: the browser presents the Pixi canvas directly. YUI's
 * DIRTY full-window frame would be copied over it (black client area) and is
 * slow, so only pump SDL events here; rendering is left to yui_canvas_present. */
static int g_canvas_only = 0;

int yui_yac_set_canvas_only(int on) {
    g_canvas_only = on ? 1 : 0;
    if (getenv("YAC_DEBUG_PRESENT")) {
        printf("CANVAS_ONLY %d\n", g_canvas_only);
        fflush(stdout);
    }
    return g_canvas_only;
}

static void yac_pump_sdl_keys(void) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) {
            backend_request_quit(0);
        } else if (ev.type == SDL_KEYDOWN || ev.type == SDL_KEYUP) {
            KeyEvent ke;
            memset(&ke, 0, sizeof(ke));
            ke.type = (ev.type == SDL_KEYDOWN) ? KEY_EVENT_DOWN : KEY_EVENT_UP;
            ke.data.key.key_code = ev.key.keysym.sym;
            ke.data.key.mod = ev.key.keysym.mod;
            ke.data.key.repeat = ev.key.repeat;
            yac_on_key(&ke);
        }
    }
}

int yui_yac_tick(void) {
    if (g_canvas_only) {
        yac_pump_sdl_keys();
        return backend_should_quit();
    }
    yui_tick();
    if (g_auto_left >= 0) {
        if (g_auto_left == 0) {
            backend_request_quit(0);
        } else {
            g_auto_left--;
        }
    }
    backend_delay(16);
    return backend_should_quit();
}

int yui_yac_set_text(const char* id, const char* text) {
    Layer* root = yui_get_root();
    Layer* layer;
    if (!root || !id) {
        return -1;
    }
    layer = find_layer_by_id(root, id);
    if (!layer) {
        return -1;
    }
    layer_set_text(layer, text ? text : "");
    return 0;
}

/* ---- YUI.* parity with yui/docs/yui-js-api.md ---------------------------
 * The mquickjs/QuickJS bindings expose YUI.setText/getText/setBgColor/hide/
 * show/renderFromJson/update/resize/inspect.*; those engines resolve an id to
 * a Layer inside the binding. A yac program reaches the same surface through
 * pkg/gui/yui.yac, so the id-addressed entry points live here -- the library
 * functions (yui_set_text, yui_set_visible, yui_update) take a Layer*. */
extern int yui_inspect_mode_enabled;
extern int yui_inspect_show_bounds;
extern int yui_inspect_show_info;

static Layer* yac_layer(const char* id) {
    Layer* root = yui_get_root();
    if (!root || !id || !id[0]) {
        return NULL;
    }
    return find_layer_by_id(root, id);
}

const char* yui_yac_get_text(const char* id) {
    Layer* layer = yac_layer(id);
    const char* text;
    if (!layer) {
        return "";
    }
    text = layer_get_text(layer);
    return text ? text : "";
}

int yui_yac_set_visible(const char* id, int visible) {
    Layer* layer = yac_layer(id);
    if (!layer) {
        return -1;
    }
    layer_set_visible(layer, visible != 0);
    return 0;
}

int yui_yac_update_json(const char* json) {
    Layer* root = yui_get_root();
    if (!root || !json) {
        return -1;
    }
    return yui_update(root, json);
}

int yui_yac_resize(int width, int height) {
    yui_resize(width, height);
    return 0;
}

int yui_yac_inspect(int enabled) {
    yui_inspect_mode_enabled = enabled != 0;
    return yui_inspect_mode_enabled;
}

int yui_yac_inspect_bounds(int show) {
    yui_inspect_show_bounds = show != 0;
    return yui_inspect_show_bounds;
}

int yui_yac_inspect_info(int show) {
    yui_inspect_show_info = show != 0;
    return yui_inspect_show_info;
}

/* YUI.inspect.setLayer(layerId, enabled): per-layer flag (Layer.inspect_enabled). */
int yui_yac_inspect_layer(const char* id, int enabled) {
    Layer* layer = yac_layer(id);
    if (!layer) {
        return -1;
    }
    layer->inspect_enabled = enabled != 0;
    return layer->inspect_enabled;
}

/* YUI.log(msg): yui_log is variadic, so pass a format and the message. */
int yui_yac_log(const char* msg) {
    yui_log(YUI_LOG_INFO, "yac", "%s", msg ? msg : "");
    return 0;
}

/* YUI.themeLoad / themeSetCurrent / themeUnload / themeApplyToTree. */
int yui_yac_theme_load(const char* path) {
    if (!path || !path[0]) {
        return -1;
    }
    return theme_manager_load_theme(path) ? 0 : -1;
}

int yui_yac_theme_current(const char* name) {
    if (!name) {
        return -1;
    }
    return theme_manager_set_current(name);
}

int yui_yac_theme_unload(const char* name) {
    if (!name) {
        return -1;
    }
    theme_manager_unload_theme(name);
    return 0;
}

int yui_yac_theme_apply(void) {
    Layer* root = yui_get_root();
    if (!root) {
        return -1;
    }
    theme_manager_apply_to_tree(root);
    return 0;
}

/* ---- parity with lib/jsmodule-mquickjs (yui_stdlib.c register table) -----
 * These are the entries the doc does not list (it is behind the code):
 * exit, gc, keyCode, the focus family, getProperty, renderFromJson's append
 * flag, getWindowSize, readFile, listDir, resizeRoot, call, dump, spawn,
 * screenshot, the perf family and setEvent. */
int yui_yac_exit(void) {
    backend_request_quit(0);
    return 0;
}

int yui_yac_key_code(void) {
    return yui_last_key_code;
}

int yui_yac_focus(const char* id) {
    Layer* layer = yac_layer(id);
    if (!layer) {
        return -1;
    }
    return focus_set(layer);
}

int yui_yac_focus_move(int dir) {
    Layer* root = yui_get_root();
    if (!root) {
        return -1;
    }
    return focus_move(root, (FocusDirection)dir);
}

int yui_yac_focus_clear(void) {
    focus_clear();
    return 0;
}

const char* yui_yac_focus_get(void) {
    Layer* layer = focus_get();
    return layer ? layer->id : "";
}

/* JSON text of one layer property; static buffer because ccall cannot own it. */
const char* yui_yac_get_property(const char* id, const char* key) {
    static char buf[2048];
    Layer* layer = yac_layer(id);
    cJSON* value;
    char* text;
    buf[0] = '\0';
    if (!layer || !key || !key[0]) {
        return buf;
    }
    value = layer_get_property_as_json(layer, key);
    if (!value) {
        return buf;
    }
    text = cJSON_PrintUnformatted(value);
    if (text) {
        snprintf(buf, sizeof(buf), "%s", text);
        free(text);
    }
    cJSON_Delete(value);
    return buf;
}

/* YUI.renderFromJson(layer_id, json, append): mquickjs defaults append to 0,
 * i.e. REPLACE, and falls back to the root when the id is unknown. */
int yui_yac_render_json(const char* id, const char* json, int append) {
    Layer* root = yui_get_root();
    Layer* parent;
    if (!root || !json) {
        return -1;
    }
    if (!id || !id[0]) {
        parent = root;
    } else {
        parent = find_layer_by_id(root, id);
        if (!parent) {
            parent = root;
        }
    }
    if (!append) {
        yui_remove_all_children(parent);
    }
    return yui_dom_create(parent == root ? "" : parent->id, json);
}

/* (width << 16) | height -- ccall cannot return a struct. */
int yui_yac_window_size(void) {
    int w = 0;
    int h = 0;
    backend_get_windowsize(&w, &h);
    return (w << 16) | (h & 0xffff);
}

int yui_yac_spawn(const char* cmd) {
    return cmd ? backend_spawn(cmd) : -1;
}

static void yac_mark_all(Layer* layer) {
    int i;
    if (!layer) {
        return;
    }
    mark_layer_dirty(layer, DIRTY_ALL);
    for (i = 0; i < layer->child_count; i++) {
        yac_mark_all(layer->children[i]);
    }
}

/* Screenshot that actually has content: backend_screenshot re-renders the tree
 * with force=0, and DIRTY mode skips every layer whose flags the last tick
 * already cleared, so the image came out as the clear colour only
 * (2026-10-29). Marking the whole tree dirty first fixes that. */
int yui_yac_shoot(const char* path) {
    yac_mark_all(yui_get_root());
    return backend_screenshot(path);
}

int yui_yac_screenshot(const char* path) {
    return path ? backend_screenshot(path) : -1;
}

int yui_yac_perf(int on) {
    perf_enable(on);
    return on != 0;
}

int yui_yac_perf_reset(void) {
    perf_reset();
    return 0;
}

int yui_yac_perf_overlay(int on) {
    Layer* root = yui_get_root();
    if (!root) {
        return -1;
    }
    perf_set_overlay(on);
    perf_draw_overlay(root);
    return on != 0;
}

int yui_yac_perf_topn(int n) {
    perf_set_top_n(n);
    return n;
}

int yui_yac_perf_watch(const char* id) {
    return id ? perf_watch(id) : -1;
}

int yui_yac_perf_unwatch(const char* id) {
    return id ? perf_unwatch(id) : -1;
}

/* Diagnostics: dump one layer's layout state (temporary). */
extern Layer* g_ui_root;

/* Diagnostics: walk the live tree from the root. */
static void yac_dump_layer(Layer* layer, int depth) {
    int i;
    if (!layer) {
        return;
    }
    printf("[tree] %*s%s type=%d %d,%d %dx%d vis=%d render=%p comp=%p text='%s'\n",
           depth * 2, "", layer->id, (int)layer->type, layer->rect.x, layer->rect.y,
           layer->rect.w, layer->rect.h, (int)layer->visible,
           (void*)layer->render, (void*)layer->component, layer_get_text(layer));
    for (i = 0; i < layer->child_count; i++) {
        yac_dump_layer(layer->children[i], depth + 1);
    }
}

int yui_yac_debug_dump(void) {
    Layer* root = yui_get_root();
    if (!root) {
        printf("[tree] no root\n");
        fflush(stdout);
        return -1;
    }
    printf("[tree] roots boot=%p backend=%p same=%d\n",
           (void*)root, (void*)g_ui_root, g_ui_root == root);
    yac_dump_layer(root, 0);
    fflush(stdout);
    return 0;
}


/* Diagnostics: what the last frame did. which 0=draw 1=visit 2=skip 3=root_dirty. */
int yui_yac_render_stats(int which) {
    int visit = 0;
    int skip = 0;
    int draw = 0;
    int aref = 0;
    unsigned rdirty = 0;
    render_last_stats(&visit, &skip, &draw, &rdirty, &aref);
    if (which == 0) return draw;
    if (which == 1) return visit;
    if (which == 2) return skip;
    return (int)rdirty;
}


int yui_yac_debug_layer(const char* id) {
    printf("[dbg] roots: boot=%p backend=%p same=%d\n",
           (void*)yui_get_root(), (void*)g_ui_root, g_ui_root == yui_get_root());
    Layer* layer = yac_layer(id);
    if (!layer) {
        printf("[dbg] layer '%s' not found\n", id ? id : "");
        return -1;
    }
    printf("[dbg] types=%d\n", yui_type_count());
    printf("[dbg] %s type=%d rect=%d,%d %dx%d vis=%d render=%p component=%p text='%s' font=%p\n",
           layer->id, (int)layer->type, layer->rect.x, layer->rect.y,
           layer->rect.w, layer->rect.h, (int)layer->visible,
           (void*)layer->render, (void*)layer->component, layer_get_text(layer),
           (void*)(layer->font ? layer->font->default_font : NULL));
    if (layer->font) {
        printf("[dbg]   fontpath=%s size=%d\n", layer->font->path, layer->font->size);
    }
    fflush(stdout);
    return layer->child_count;
}

int yui_yac_perf_clear_watch(void) {
    perf_clear_watch();
    return 0;
}

int yui_yac_click_is(const char* id) {
    if (!id || !g_have_click) {
        return 0;
    }
    if (strcmp(g_click, id) != 0) {
        return 0;
    }
    g_have_click = 0;
    g_click[0] = '\0';
    return 1;
}

void yui_yac_click_set(const char* id) {
    if (!id) return;
    strncpy(g_click, id, sizeof(g_click) - 1);
    g_click[sizeof(g_click) - 1] = '\0';
    g_have_click = 1;
}

void yui_yac_shutdown(void) {
    game_shutdown();
    yui_shutdown();
    g_have_click = 0;
    g_click[0] = '\0';
}

/* ---- DOM bridge: dynamic layers addressed by id (yui_dom_*) --------------
 * The browser.yac DOM stubs create real yui layers so a translated web app
 * renders in a yui window. Ids are minted by the caller (browser.yac keeps a
 * counter); the JSON fragment carries the same id. */
int yui_dom_create(const char* parent_id, const char* json) {
    Layer* root = yui_get_root();
    Layer* parent;
    Layer* nl;
    if (!root || !parent_id || !json) {
        return -1;
    }
    parent = parent_id[0] == '\0' ? root : find_layer_by_id(root, parent_id);
    if (!parent) {
        return -2;
    }
    nl = parse_layer_from_string(json, parent);
    if (!nl) {
        return -3;
    }
    /* Show it through the API so lifecycle/on_show and focus bookkeeping run
     * (a raw `nl->visible = IN_VISIBLE` here once made every DOM layer
     * invisible -- note VISIBLE is 0, IN_VISIBLE is 1). */
    layer_set_visible(nl, VISIBLE);
    {
        Layer** nc = realloc(parent->children, sizeof(Layer*) * (parent->child_count + 1));
        if (!nc) {
            layer_lifecycle_before_destroy(nl);
            destroy_layer(nl);
            return -4;
        }
        parent->children = nc;
        parent->children[parent->child_count] = nl;
        parent->child_count++;
    }
    layout_layer(parent);
    load_all_fonts(nl);
    theme_manager_apply_to_tree(nl);
    /* DIRTY mode skips any subtree whose dirty_flags is DIRTY_NONE once the
     * first frame has been rendered -- a layer added later would never paint
     * (2026-10-29). */
    mark_layer_dirty(nl, DIRTY_ALL);
    mark_layer_dirty(parent, DIRTY_ALL);
    return 0;
}

int yui_dom_remove(const char* parent_id, const char* child_id) {
    Layer* root = yui_get_root();
    Layer* parent;
    if (!root || !parent_id) {
        return -1;
    }
    parent = find_layer_by_id(root, parent_id);
    if (!parent) {
        return -2;
    }
    return yui_remove_child(parent, child_id);
}

int yui_dom_set_bg(const char* id, const char* hex) {
    Layer* root = yui_get_root();
    Layer* l;
    if (!root || !id) {
        return -1;
    }
    l = find_layer_by_id(root, id);
    if (!l) {
        return -2;
    }
    yui_set_bg_color(l, hex ? hex : "#000000");
    return 0;
}

/* ---- Yac canvas bridge (Canvas2D framebuffer + present) -----------------
 * A canvas is a CPU ARGB8888 buffer; present uploads it to an SDL texture and
 * draws that on top of the current YUI window frame. The browser layer
 * (app/js/browser.yac) owns the JS-visible Canvas2D API and calls these. */

extern SDL_Window* window;
extern SDL_Renderer* renderer;

/* Pixi's CanvasPool allocates several scratch canvases; 8 slots exhausted
 * before the display canvas was created, so canvas id 0 made drawing a
 * no-op. */
#define YAC_CANVAS_MAX 64

typedef struct {
    int used;
    int w, h;
    Uint32* px;
    SDL_Texture* tex;
} YacCanvas;

static YacCanvas g_yac_cv[YAC_CANVAS_MAX];

static Uint32 yac_cv_blend(Uint32 dst, Uint32 src) {
    unsigned sa = (src >> 24) & 255u;
    if (sa == 255u) return src;
    if (sa == 0u) return dst;
    unsigned sr = (src >> 16) & 255u, sg = (src >> 8) & 255u, sb = src & 255u;
    unsigned dr = (dst >> 16) & 255u, dg = (dst >> 8) & 255u, db = dst & 255u;
    unsigned ia = 255u - sa;
    unsigned r = (sr * sa + dr * ia) / 255u;
    unsigned g = (sg * sa + dg * ia) / 255u;
    unsigned b = (sb * sa + db * ia) / 255u;
    return (255u << 24) | (r << 16) | (g << 8) | b;
}

/* Headless fast-forward flag: while set, raster ops are no-ops. Kept in the
 * same translation unit as the canvas registry and all draw entry points, so
 * every canvas symbol resolves to one library/one state. */
static int g_yac_skip_draw = 0;
void yui_yac_canvas_set_draw(int on) { g_yac_skip_draw = on ? 0 : 1; }

static YacCanvas* yac_cv(int id) {
    if (id < 1 || id > YAC_CANVAS_MAX) return NULL;
    if (!g_yac_cv[id - 1].used) return NULL;
    return &g_yac_cv[id - 1];
}

int yui_yac_canvas_new(int w, int h) {
    int i;
    if (w <= 0 || h <= 0) return 0;
    for (i = 0; i < YAC_CANVAS_MAX; i++) {
        if (!g_yac_cv[i].used) {
            YacCanvas* c = &g_yac_cv[i];
            c->px = (Uint32*)calloc((size_t)w * (size_t)h, sizeof(Uint32));
            if (!c->px) return 0;
            c->used = 1;
            c->w = w;
            c->h = h;
            c->tex = NULL;
            return i + 1;
        }
    }
    return 0;
}

int yui_yac_canvas_resize(int id, int w, int h) {
    YacCanvas* c = yac_cv(id);
    Uint32* np;
    if (!c || w <= 0 || h <= 0) return -1;
    np = (Uint32*)calloc((size_t)w * (size_t)h, sizeof(Uint32));
    if (!np) return -1;
    free(c->px);
    c->px = np;
    c->w = w;
    c->h = h;
    if (c->tex) {
        SDL_DestroyTexture(c->tex);
        c->tex = NULL;
    }
    return 0;
}

int yui_yac_canvas_free(int id) {
    YacCanvas* c = yac_cv(id);
    if (!c) return -1;
    free(c->px);
    if (c->tex) SDL_DestroyTexture(c->tex);
    memset(c, 0, sizeof(*c));
    return 0;
}

void yui_yac_canvas_clear(int id, unsigned color) {
    YacCanvas* c = yac_cv(id);
    long i, n;
    if (!c) return;
    n = (long)c->w * (long)c->h;
    for (i = 0; i < n; i++) c->px[i] = color;
}

void yui_yac_canvas_clear_rect(int id, int x, int y, int w, int h) {
    YacCanvas* c = yac_cv(id);
    int x0, y0, x1, y1, j;
    if (!c || w <= 0 || h <= 0) return;
    x0 = x < 0 ? 0 : x;
    y0 = y < 0 ? 0 : y;
    x1 = x + w > c->w ? c->w : x + w;
    y1 = y + h > c->h ? c->h : y + h;
    for (j = y0; j < y1; j++) {
        int i;
        Uint32* row = c->px + (size_t)j * (size_t)c->w;
        for (i = x0; i < x1; i++) row[i] = 0;
    }
}

void yui_yac_canvas_fill_rect(int id, int x, int y, int w, int h, unsigned color) {
    YacCanvas* c = yac_cv(id);
    int x0, y0, x1, y1, j;
    if (!c || w <= 0 || h <= 0) return;
    x0 = x < 0 ? 0 : x;
    y0 = y < 0 ? 0 : y;
    x1 = x + w > c->w ? c->w : x + w;
    y1 = y + h > c->h ? c->h : y + h;
    for (j = y0; j < y1; j++) {
        int i;
        Uint32* row = c->px + (size_t)j * (size_t)c->w;
        for (i = x0; i < x1; i++) row[i] = yac_cv_blend(row[i], color);
    }
}

void yui_yac_canvas_line(int id, int x1, int y1, int x2, int y2, int width, unsigned color) {
    YacCanvas* c = yac_cv(id);
    int dx, dy, sx, sy, err, e2, half;
    if (!c) return;
    if (width < 1) width = 1;
    half = width / 2;
    dx = x2 > x1 ? x2 - x1 : x1 - x2;
    dy = y2 > y1 ? y2 - y1 : y1 - y2;
    sx = x1 < x2 ? 1 : -1;
    sy = y1 < y2 ? 1 : -1;
    err = dx - dy;
    for (;;) {
        yui_yac_canvas_fill_rect(id, x1 - half, y1 - half, width, width, color);
        if (x1 == x2 && y1 == y2) break;
        e2 = err << 1;
        if (e2 > -dy) { err -= dy; x1 += sx; }
        if (e2 < dx) { err += dx; y1 += sy; }
    }
}

static TTF_Font* g_yac_fonts[160];
static int g_yac_ttf_init = 0;

static const char* yac_font_path(void) {
    static char path[1024];
    const char* env = getenv("YUI_FONT");
    if (env && env[0]) return env;
    env = getenv("YUI_ASSETS");
    if (!env || !env[0]) env = "../yui/app/assets";
    snprintf(path, sizeof(path), "%s/Roboto-Regular.ttf", env);
    return path;
}

static TTF_Font* yac_font(int size) {
    TTF_Font* f;
    if (size < 1) size = 1;
    if (size > 159) size = 159;
    if (!g_yac_ttf_init) {
        if (TTF_Init() != 0) return NULL;
        g_yac_ttf_init = 1;
    }
    if (g_yac_fonts[size]) return g_yac_fonts[size];
    f = TTF_OpenFont(yac_font_path(), size);
    g_yac_fonts[size] = f;
    return f;
}

int yui_yac_canvas_measure(const char* s, int size) {
    TTF_Font* f = yac_font(size);
    int w = 0, h = 0;
    if (!s) return 0;
    if (f && TTF_SizeUTF8(f, s, &w, &h) == 0) return w;
    return (int)(strlen(s) * (size * 0.55));
}

void yui_yac_canvas_text(int id, const char* s, int x, int y, int size,
                         unsigned color, int align, int baseline) {
    YacCanvas* c = yac_cv(id);
    TTF_Font* f;
    SDL_Color fg;
    SDL_Surface* surf;
    SDL_Surface* conv;
    int w = 0, h = 0, px, py, i, j;
    if (!c || !s || !s[0]) return;
    f = yac_font(size);
    if (!f) return;
    fg.r = (color >> 16) & 255u;
    fg.g = (color >> 8) & 255u;
    fg.b = color & 255u;
    fg.a = (color >> 24) & 255u;
    if (fg.a == 0) fg.a = 255;
    surf = TTF_RenderUTF8_Blended(f, s, fg);
    if (!surf) return;
    conv = SDL_ConvertSurfaceFormat(surf, SDL_PIXELFORMAT_ARGB8888, 0);
    SDL_FreeSurface(surf);
    if (!conv) return;
    w = conv->w;
    h = conv->h;
    px = x;
    py = y;
    if (align == 1) px = x - w / 2;
    else if (align == 2) px = x - w;
    if (baseline == 1) py = y - h / 2;
    else if (baseline == 2) py = y - h;
    for (j = 0; j < h; j++) {
        int cy = py + j;
        Uint32* orow;
        Uint32* irow;
        if (cy < 0 || cy >= c->h) continue;
        orow = c->px + (size_t)cy * (size_t)c->w;
        irow = (Uint32*)((Uint8*)conv->pixels + (size_t)j * (size_t)conv->pitch);
        for (i = 0; i < w; i++) {
            int cx = px + i;
            Uint32 sp;
            if (cx < 0 || cx >= c->w) continue;
            sp = irow[i];
            /* SDL_ttf blended pixels are already 0xAARRGGBB. */
            orow[cx] = yac_cv_blend(orow[cx], sp);
        }
    }
    SDL_FreeSurface(conv);
}

/* Packed canvas dimensions for the JS Image stub: (w << 16) | h. */
int yui_yac_canvas_size(int id) {
    YacCanvas* c = yac_cv(id);
    if (!c) return 0;
    return (c->w << 16) | (c->h & 0xffff);
}

/* Load a PNG/JPEG via SDL_image and blit it into a canvas. id==0 creates a
 * canvas sized to the image and returns its id. This lives in the same
 * library as canvas_new so the returned id is valid for draw_canvas: before,
 * the symbol fell back to libyui_canvas.so and produced a second, disjoint
 * canvas registry (texture ids silently sampled the wrong 6x1 canvas). */
int yui_yac_canvas_image(int id, const char* path, int dx, int dy, int dw, int dh) {
    static int img_ready = 0;
    YacCanvas* c;
    SDL_Surface* raw;
    SDL_Surface* s;
    Uint32* sp;
    int i, j;
    if (!path) return 0;
    if (!img_ready) {
        IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG);
        img_ready = 1;
    }
    raw = IMG_Load(path);
    if (!raw) return 0;
    s = SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_ARGB8888, 0);
    SDL_FreeSurface(raw);
    if (!s) return 0;
    if (id == 0) {
        id = yui_yac_canvas_new(s->w, s->h);
        dx = 0; dy = 0; dw = s->w; dh = s->h;
    }
    c = yac_cv(id);
    if (!c) { SDL_FreeSurface(s); return 0; }
    if (dw <= 0) dw = s->w;
    if (dh <= 0) dh = s->h;
    sp = (Uint32*)s->pixels;
    for (j = 0; j < dh; j++) {
        int cy = dy + j;
        int yy = (int)((long)j * (long)s->h / (long)dh);
        Uint32* orow;
        if (cy < 0 || cy >= c->h || yy < 0 || yy >= s->h) continue;
        orow = c->px + (size_t)cy * (size_t)c->w;
        for (i = 0; i < dw; i++) {
            int cx = dx + i;
            int xx = (int)((long)i * (long)s->w / (long)dw);
            Uint32 pixel;
            if (cx < 0 || cx >= c->w || xx < 0 || xx >= s->w) continue;
            pixel = sp[(size_t)yy * (size_t)(s->pitch / 4) + (size_t)xx];
            orow[cx] = yac_cv_blend(orow[cx], pixel);
        }
    }
    SDL_FreeSurface(s);
    return id;
}

void yui_yac_canvas_draw_canvas(int dst, int src, int sx, int sy, int sw, int sh,
                                int dx, int dy, int dw, int dh) {
    YacCanvas* d = yac_cv(dst);
    YacCanvas* s = yac_cv(src);
    int i, j;
    if (!d || !s || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    for (j = 0; j < dh; j++) {
        int cy = dy + j;
        int yy;
        Uint32* orow;
        if (cy < 0 || cy >= d->h) continue;
        yy = sy + (int)((long)j * (long)sh / (long)dh);
        if (yy < 0 || yy >= s->h) continue;
        orow = d->px + (size_t)cy * (size_t)d->w;
        for (i = 0; i < dw; i++) {
            int cx = dx + i;
            int xx;
            Uint32 sp;
            if (cx < 0 || cx >= d->w) continue;
            xx = sx + (int)((long)i * (long)sw / (long)dw);
            if (xx < 0 || xx >= s->w) continue;
            sp = s->px[(size_t)yy * (size_t)s->w + (size_t)xx];
            orow[cx] = yac_cv_blend(orow[cx], sp);
        }
    }
}

void yui_yac_canvas_present(int id, int x, int y, int w, int h) {
    YacCanvas* c = yac_cv(id);
    SDL_Rect dst;
    if (!c || !renderer) return;
    if (!c->tex) {
        c->tex = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
                                   SDL_TEXTUREACCESS_STREAMING, c->w, c->h);
        if (!c->tex) return;
        SDL_SetTextureBlendMode(c->tex, SDL_BLENDMODE_BLEND);
    }
    int urc = SDL_UpdateTexture(c->tex, NULL, c->px, c->w * 4);
    if (urc != 0) return;
    dst.x = x;
    dst.y = y;
    dst.w = w > 0 ? w : c->w;
    dst.h = h > 0 ? h : c->h;
    SDL_SetRenderTarget(renderer, NULL);
    /* The game canvas is transparent outside the board (Pixi backgroundAlpha
     * is 0). Without an opaque backing the white YUI root shows through and
     * the window appears to flash white; fill the canvas rect dark first. */
    SDL_SetRenderDrawColor(renderer, 0x15, 0x15, 0x15, 0xFF);
    SDL_RenderFillRect(renderer, &dst);
    int crc = SDL_RenderCopy(renderer, c->tex, NULL, &dst);
    if (getenv("YAC_DEBUG_PRESENT")) {
        Uint32 rp = 0;
        SDL_Rect one = { 400, 300, 1, 1 };
        SDL_RenderReadPixels(renderer, &one, SDL_PIXELFORMAT_ARGB8888, &rp, 4);
        unsigned px = (c->w > 400 && c->h > 300) ? c->px[(size_t)300 * c->w + 400] : 0;
        printf("PRESENT id=%d %dx%d at %d,%d px=%08x rp=%08x urc=%d crc=%d\n",
               id, dst.w, dst.h, dst.x, dst.y, px, rp, urc, crc);
        fflush(stdout);
    }
    if (getenv("YAC_PRESENT_RED")) {
        SDL_SetRenderDrawColor(renderer, 255, 0, 0, 255);
        SDL_RenderClear(renderer);
    }
    SDL_RenderPresent(renderer);
}

int yui_yac_canvas_snapshot(int id, const char* path) {
    YacCanvas* c = yac_cv(id);
    SDL_Surface* surf;
    int rc;
    if (!c || !path) return -1;
    surf = SDL_CreateRGBSurfaceWithFormatFrom(c->px, c->w, c->h, 32, c->w * 4,
                                              SDL_PIXELFORMAT_ARGB8888);
    if (!surf) return -2;
    rc = SDL_SaveBMP(surf, path);
    SDL_FreeSurface(surf);
    return rc == 0 ? 0 : -3;
}

/* Test probe: read one 0xAARRGGBB pixel from the CPU buffer. */
int yui_yac_canvas_pixel(int id, int x, int y) {
    YacCanvas* c = yac_cv(id);
    if (!c || x < 0 || y < 0 || x >= c->w || y >= c->h) return -1;
    return (int)(c->px[(size_t)y * (size_t)c->w + (size_t)x]);
}

/* ---- minimal HTTP/1.1 client (session cookies kept across calls) ---- */
static int g_net_ready = 0;
static char g_cookie[8192];

static int yac_net_init(void) {
#ifdef _WIN32
    WSADATA w;
    if (!g_net_ready) {
        if (WSAStartup(MAKEWORD(2, 2), &w) != 0) return -1;
        g_net_ready = 1;
    }
#endif
    return 0;
}

static int yac_url_parts(const char* url, char* host, int hcap, int* port,
                         char* path, int pcap) {
    const char* p = url;
    const char* slash;
    int n;
    if (!url || !host || !path || !port) return -1;
    if (strncmp(p, "http://", 7) == 0) p += 7;
    else if (strncmp(p, "ws://", 5) == 0) p += 5;
    else if (strncmp(p, "https://", 8) == 0) return -2; /* no TLS here */
    else return -1;
    slash = strchr(p, '/');
    n = slash ? (int)(slash - p) : (int)strlen(p);
    if (n <= 0 || n >= hcap) return -1;
    memcpy(host, p, (size_t)n);
    host[n] = 0;
    *port = 80;
    {
        char* colon = strchr(host, ':');
        if (colon) {
            *colon = 0;
            *port = atoi(colon + 1);
        }
    }
    if (slash) {
        n = (int)strlen(slash);
        if (n >= pcap) n = pcap - 1;
        memcpy(path, slash, (size_t)n);
        path[n] = 0;
    } else {
        strcpy(path, "/");
    }
    return 0;
}

static yac_sock yac_connect_host(const char* host, int port) {
    struct addrinfo hints, *res = 0, *it;
    char ps[16];
    yac_sock s;
    if (yac_net_init() != 0) return (yac_sock)-1;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(ps, sizeof(ps), "%d", port);
    if (getaddrinfo(host, ps, &hints, &res) != 0) return (yac_sock)-1;
    s = (yac_sock)-1;
    for (it = res; it; it = it->ai_next) {
        s = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (s == (yac_sock)-1) continue;
        if (connect(s, it->ai_addr, (int)it->ai_addrlen) == 0) break;
        yac_close(s);
        s = (yac_sock)-1;
    }
    freeaddrinfo(res);
    return s;
}

/* yui_yac_http(method, url, body, out, cap) -> HTTP status or <0.
 * out receives the response body (NUL-terminated). Set-Cookie is remembered
 * for the next request and for the WebSocket handshake. */
int yui_yac_http(const char* method, const char* url, const char* body,
                 char* out, int cap) {
    char host[256], path[1024], req[8192];
    int port = 80, total = 0, n, status = 0, blen;
    yac_sock s;
    char* rsp;
    char* hdr;
    char* payload;

    if (!out || cap <= 1) return -1;
    out[0] = 0;
    if (yac_url_parts(url, host, sizeof(host), &port, path, sizeof(path)) != 0)
        return -1;
    s = yac_connect_host(host, port);
    if (s == (yac_sock)-1) return -2;

    n = snprintf(req, sizeof(req),
                 "%s %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n"
                 "Accept: application/json\r\n",
                 (method && method[0]) ? method : "GET", path, host);
    if (n < 0 || n >= (int)sizeof(req)) { yac_close(s); return -3; }
    if (g_cookie[0] && n < (int)sizeof(req))
        n += snprintf(req + n, sizeof(req) - (size_t)n, "Cookie: %s\r\n",
                      g_cookie);
    if (body && body[0] && n < (int)sizeof(req))
        n += snprintf(req + n, sizeof(req) - (size_t)n,
                      "Content-Type: application/json\r\nContent-Length: %d\r\n",
                      (int)strlen(body));
    if (n < (int)sizeof(req))
        n += snprintf(req + n, sizeof(req) - (size_t)n, "\r\n");
    if (n < 0 || n >= (int)sizeof(req)) { yac_close(s); return -3; }
    if (send(s, req, n, 0) != n) { yac_close(s); return -4; }
    if (body && body[0] &&
        send(s, body, (int)strlen(body), 0) != (int)strlen(body)) {
        yac_close(s);
        return -4;
    }

    rsp = (char*)malloc((size_t)cap);
    if (!rsp) { yac_close(s); return -5; }
    while (total < cap - 1) {
        n = recv(s, rsp + total, cap - 1 - total, 0);
        if (n <= 0) break;
        total += n;
    }
    yac_close(s);
    rsp[total] = 0;

    hdr = strstr(rsp, "\r\n\r\n");
    if (!hdr) { free(rsp); return -6; }
    if (strncmp(rsp, "HTTP/", 5) == 0) status = atoi(rsp + 9);
    /* Remember session cookies (name=value up to ';'). */
    {
        char* p = rsp;
        while ((p = strstr(p, "Set-Cookie:")) != 0) {
            char* v = p + 11;
            char* e;
            while (*v == ' ') v++;
            e = strchr(v, ';');
            if (!e) e = strchr(v, '\r');
            if (e) {
                int l = (int)(e - v);
                if (l > 0 && l < (int)sizeof(g_cookie)) {
                    memcpy(g_cookie, v, (size_t)l);
                    g_cookie[l] = 0;
                }
            }
            p = v;
        }
    }
    payload = hdr + 4;
    blen = total - (int)(payload - rsp);
    if (blen < 0) blen = 0;
    if (blen >= cap) blen = cap - 1;
    memmove(out, payload, (size_t)blen);
    out[blen] = 0;
    free(rsp);
    return status;
}

const char* yui_yac_cookie(void) { return g_cookie; }

/* ---- minimal WebSocket client (RFC 6455, no extensions) ----
 * The game connects to /api/ws with the session cookie from /api/login.
 * Server frames are unmasked; client frames must be masked. Polling is
 * non-blocking so the browser frame loop can keep rendering. */
#define YAC_WS_MAX 8
#define YAC_WS_IN_CAP (1 << 20)
#define YAC_WS_MSG_CAP (4 << 20)
typedef struct {
    int used;
    yac_sock s;
    int open;
    int inlen, incap;
    unsigned char* in;
    unsigned char* msg;
    int msglen, msgcap, msg_op;
    int last_op;
} YacWs;
static YacWs g_ws[YAC_WS_MAX];

static void ws_consume(YacWs* w, int n) {
    if (n <= 0) return;
    if (n >= w->inlen) { w->inlen = 0; return; }
    memmove(w->in, w->in + n, (size_t)(w->inlen - n));
    w->inlen -= n;
}

static int ws_append(unsigned char** buf, int* len, int* cap,
                     const unsigned char* data, int n) {
    if (n <= 0) return 0;
    if (*len + n > *cap) {
        int nc = *cap ? *cap * 2 : 4096;
        while (nc < *len + n) nc *= 2;
        if (nc > YAC_WS_MSG_CAP) return -1;
        unsigned char* p = (unsigned char*)realloc(*buf, (size_t)nc);
        if (!p) return -1;
        *buf = p;
        *cap = nc;
    }
    memcpy(*buf + *len, data, (size_t)n);
    *len += n;
    return 0;
}

static int ws_would_block(void) {
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

static int ws_wait_writable(yac_sock s) {
    fd_set wf;
    struct timeval tv;
    FD_ZERO(&wf);
    FD_SET(s, &wf);
    tv.tv_sec = 2;
    tv.tv_usec = 0;
    return select((int)s + 1, 0, &wf, 0, &tv) > 0 ? 0 : -1;
}

static int ws_send_all(yac_sock s, const unsigned char* data, int n) {
    int off = 0;
    while (off < n) {
        int r = send(s, (const char*)data + off, n - off, 0);
        if (r > 0) { off += r; continue; }
        if (r < 0 && ws_would_block() && ws_wait_writable(s) == 0) continue;
        return -1;
    }
    return 0;
}

static int ws_send_frame(YacWs* w, const unsigned char* data, int len, int op) {
    unsigned char hdr[14];
    unsigned char mask[4] = { 0x12, 0x34, 0x56, 0x78 };
    int hn = 0;
    if (!w || !w->open || w->s == (yac_sock)-1) return -1;
    hdr[0] = (unsigned char)(0x80 | (op & 0x0f));
    if (len < 126) {
        hdr[1] = (unsigned char)(0x80 | len);
        hn = 2;
    } else if (len < 65536) {
        hdr[1] = 0x80 | 126;
        hdr[2] = (unsigned char)((len >> 8) & 255);
        hdr[3] = (unsigned char)(len & 255);
        hn = 4;
    } else {
        hdr[1] = 0x80 | 127;
        hdr[2] = hdr[3] = hdr[4] = hdr[5] = 0;
        hdr[6] = (unsigned char)((len >> 24) & 255);
        hdr[7] = (unsigned char)((len >> 16) & 255);
        hdr[8] = (unsigned char)((len >> 8) & 255);
        hdr[9] = (unsigned char)(len & 255);
        hn = 10;
    }
    memcpy(hdr + hn, mask, 4);
    hn += 4;
    if (ws_send_all(w->s, hdr, hn) != 0) return -1;
    if (len > 0) {
        unsigned char* tmp = (unsigned char*)malloc((size_t)len);
        if (!tmp) return -1;
        for (int i = 0; i < len; i++) tmp[i] = data[i] ^ mask[i & 3];
        int r = ws_send_all(w->s, tmp, len);
        free(tmp);
        if (r != 0) return -1;
    }
    return 0;
}

/* Process one complete frame if available. Returns 1 when a whole data
 * message is ready, 0 when more bytes are needed, -1 when the peer closed. */
static int ws_parse(YacWs* w) {
    if (w->inlen < 2) return 0;
    unsigned char* p = w->in;
    int fin = (p[0] & 0x80) != 0;
    int op = p[0] & 0x0f;
    int masked = (p[1] & 0x80) != 0;
    unsigned long long len = (unsigned long long)(p[1] & 0x7f);
    int h = 2;
    if (len == 126) {
        if (w->inlen < 4) return 0;
        len = ((unsigned long long)p[2] << 8) | p[3];
        h = 4;
    } else if (len == 127) {
        if (w->inlen < 10) return 0;
        len = 0;
        for (int i = 0; i < 8; i++) len = (len << 8) | p[2 + i];
        h = 10;
    }
    if (masked) {
        if (w->inlen < h + 4) return 0;
        h += 4;
    }
    if (len > (unsigned long long)YAC_WS_MSG_CAP) { w->open = 0; return -1; }
    if ((unsigned long long)w->inlen < (unsigned long long)h + len) return 0;
    unsigned char* payload = w->in + h;
    if (masked) {
        unsigned char* m = w->in + h - 4;
        for (unsigned long long i = 0; i < len; i++) payload[i] ^= m[i & 3];
    }
    if (op == 0x8) {
        ws_send_frame(w, payload, (int)len, 0x8);
        w->open = 0;
        ws_consume(w, h + (int)len);
        return -1;
    }
    if (op == 0x9) {
        ws_send_frame(w, payload, (int)len, 0xA);
        ws_consume(w, h + (int)len);
        return 0;
    }
    if (op == 0xA) {
        ws_consume(w, h + (int)len);
        return 0;
    }
    if (op == 0x0 || op == 0x1 || op == 0x2) {
        if (op != 0) w->msg_op = op;
        /* Append payload to the message buffer. */
        if (w->msglen + (int)len > w->msgcap) {
            int nc = w->msgcap ? w->msgcap * 2 : 4096;
            while (nc < w->msglen + (int)len) nc *= 2;
            if (nc > YAC_WS_MSG_CAP) { w->open = 0; return -1; }
            unsigned char* np = (unsigned char*)realloc(w->msg, (size_t)nc);
            if (!np) return -1;
            w->msg = np;
            w->msgcap = nc;
        }
        memcpy(w->msg + w->msglen, payload, (size_t)len);
        w->msglen += (int)len;
        ws_consume(w, h + (int)len);
        return fin ? 1 : 0;
    }
    ws_consume(w, h + (int)len);
    return 0;
}

static int ws_pump(YacWs* w) {
    if (!w || !w->open) return -1;
    fd_set rf;
    struct timeval tv;
    FD_ZERO(&rf);
    FD_SET(w->s, &rf);
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    int sel = select((int)w->s + 1, &rf, 0, 0, &tv);
    if (sel < 0) return -1;
    if (sel > 0) {
        unsigned char tmp[8192];
        for (;;) {
            int r = recv(w->s, (char*)tmp, (int)sizeof(tmp), 0);
            if (r > 0) {
                if (ws_append(&w->in, &w->inlen, &w->incap, tmp, r) != 0) return -1;
                if (w->inlen >= YAC_WS_IN_CAP) break;
            } else if (r == 0) {
                w->open = 0;
                return -1;
            } else {
                break;
            }
        }
    }
    for (;;) {
        int before = w->inlen;
        int r = ws_parse(w);
        if (r == 1) return 1;
        if (r < 0) return -1;
        if (w->inlen == before) return 0;
    }
}

static void ws_set_nonblock(yac_sock s) {
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
#else
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
}

static int ws_base64_key(char* out, int cap) {
    static const char* key = "dGhlIHNhbXBsZSBub25jZQ==";
    int n = (int)strlen(key);
    if (n >= cap) return -1;
    memcpy(out, key, (size_t)n + 1);
    return 0;
}

int yui_yac_ws_open(const char* url, const char* cookie) {
    char host[256], path[1024], req[2048], key[64];
    int port = 80;
    int id = -1;
    for (int i = 0; i < YAC_WS_MAX; i++) {
        if (!g_ws[i].used) { id = i; break; }
    }
    if (id < 0) return -2;
    if (yac_url_parts(url, host, sizeof(host), &port, path, sizeof(path)) != 0)
        return -1;
    yac_sock s = yac_connect_host(host, port);
    if (s == (yac_sock)-1) return -2;
    if (ws_base64_key(key, sizeof(key)) != 0) { yac_close(s); return -3; }
    if ((!cookie || !cookie[0]) && g_cookie[0]) cookie = g_cookie;
    int n = snprintf(req, sizeof(req),
        "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\n"
        "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
        "Sec-WebSocket-Version: 13\r\n",
        path, host, key);
    if (n < 0 || n >= (int)sizeof(req)) { yac_close(s); return -3; }
    if (cookie && cookie[0] && n < (int)sizeof(req))
        n += snprintf(req + n, sizeof(req) - (size_t)n, "Cookie: %s\r\n", cookie);
    if (n < (int)sizeof(req))
        n += snprintf(req + n, sizeof(req) - (size_t)n, "\r\n");
    if (n < 0 || n >= (int)sizeof(req)) { yac_close(s); return -3; }
    if (ws_send_all(s, (const unsigned char*)req, n) != 0) { yac_close(s); return -4; }

    unsigned char* hdr = (unsigned char*)malloc(16384);
    if (!hdr) { yac_close(s); return -5; }
    int total = 0, hlen = -1;
    while (total < 16384 - 1) {
        int r = recv(s, (char*)hdr + total, 16384 - 1 - total, 0);
        if (r <= 0) break;
        total += r;
        hdr[total] = 0;
        for (int i = 0; i + 3 < total; i++) {
            if (hdr[i] == '\r' && hdr[i+1] == '\n' && hdr[i+2] == '\r' && hdr[i+3] == '\n') {
                hlen = i + 4;
                break;
            }
        }
        if (hlen >= 0) break;
    }
    if (hlen < 0 || total < 12 || strncmp((char*)hdr, "HTTP/1.1 101", 12) != 0) {
        free(hdr);
        yac_close(s);
        return -6;
    }
    YacWs* w = &g_ws[id];
    memset(w, 0, sizeof(*w));
    w->used = 1;
    w->s = s;
    w->open = 1;
    if (total > hlen) {
        w->inlen = total - hlen;
        w->incap = w->inlen + 4096;
        w->in = (unsigned char*)malloc((size_t)w->incap);
        if (!w->in) { free(hdr); yac_close(s); w->used = 0; return -5; }
        memcpy(w->in, hdr + hlen, (size_t)w->inlen);
    }
    free(hdr);
    ws_set_nonblock(s);
    return id;
}

int yui_yac_ws_state(int id) {
    if (id < 0 || id >= YAC_WS_MAX || !g_ws[id].used) return 0;
    return g_ws[id].open ? 1 : 0;
}

int yui_yac_ws_send(int id, const char* data, int len, int opcode) {
    if (id < 0 || id >= YAC_WS_MAX || !g_ws[id].used) return -1;
    return ws_send_frame(&g_ws[id], (const unsigned char*)data, len, opcode);
}

int yui_yac_ws_op(int id) {
    if (id < 0 || id >= YAC_WS_MAX || !g_ws[id].used) return 0;
    return g_ws[id].last_op;
}

/* 0 = no event, >0 = payload length, -1 = closed/error. The opcode of the
 * returned message is available through yui_yac_ws_op. */
int yui_yac_ws_poll(int id, char* out, int cap) {
    if (id < 0 || id >= YAC_WS_MAX || !g_ws[id].used || !out || cap <= 0) return -1;
    YacWs* w = &g_ws[id];
    int r = ws_pump(w);
    if (r < 0) return -1;
    if (r == 1) {
        int n = w->msglen;
        if (n > cap - 1) n = cap - 1;
        if (n > 0 && w->msg) memcpy(out, w->msg, (size_t)n);
        out[n] = 0;
        w->last_op = w->msg_op;
        w->msglen = 0;
        w->msg_op = 0;
        return n;
    }
    return 0;
}

void yui_yac_ws_close(int id) {
    if (id < 0 || id >= YAC_WS_MAX || !g_ws[id].used) return;
    YacWs* w = &g_ws[id];
    if (w->open) {
        ws_send_frame(w, (const unsigned char*)"", 0, 0x8);
        w->open = 0;
    }
    if (w->s != (yac_sock)-1) yac_close(w->s);
    free(w->in);
    free(w->msg);
    memset(w, 0, sizeof(*w));
    w->s = (yac_sock)-1;
}
