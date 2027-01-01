// Wayland on Linux: the connection, its windows, and one turn of the loop. On it stand the host contract (pkg/host/c/zh.h), with an event queue of
// ui_host_shim.c for each window, at the end of this file, and the windows of a desktop app in linux_windows.c.
#if defined(__linux__) && !defined(__ANDROID__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define ZLX_TABLES
#include "linux_host.h"
#include "ui_host_shim.h"
#include "zh.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>

enum { MAX_OUTPUTS = 8, MIN_W = 200, MIN_H = 120, ANSWER_MS = 5000 };
typedef struct output { void *proxy; uint32_t name; int32_t scale, mhz, x, y, w, h; bool turned; } output;

zlx_wl_fns zlx_wl;
zlx_state zlx;
zlx_win zlx_wins[ZLX_WINDOWS];
static uint32_t g_connected;     // how many need the connection
static output g_outputs[MAX_OUTPUTS];
static int g_wake = -1;
static volatile sig_atomic_t g_signal;
static uint32_t g_hearing;       // how many want the signals
static struct sigaction g_old_int, g_old_term;
static zlx_win *g_raised;        // the window that `g_token` is for
static void *g_token;

uint64_t zlx_now(void) { return zh_now_ns(); }

void zlx_wake(void) {
    uint64_t one = 1;
    if (g_wake >= 0) { ssize_t n = write(g_wake, &one, sizeof one); (void)n; }
}

bool zlx_load(const char *library, const zlx_symbol *symbols, size_t n) {
    void *lib = dlopen(library, RTLD_LAZY | RTLD_LOCAL);
    if (!lib) return false;
    for (size_t i = 0; i < n; i++) if (!(*symbols[i].at = dlsym(lib, symbols[i].name))) return false;
    return true;
}

void zlx_listen(void *proxy, zlx_dispatcher fn) { if (proxy) WL(wl_proxy_add_dispatcher)(proxy, fn, NULL, NULL); }

void zlx_drop(void **proxy, int32_t destroy_opcode) {
    if (!*proxy) return;
    if (destroy_opcode >= 0) REQ(*proxy, (uint32_t)destroy_opcode);
    WL(wl_proxy_destroy)(*proxy);
    *proxy = NULL;
}

// The dispatcher gets the window as `kind`, which libwayland only hands through.
void zlx_listen_for(void *proxy, zlx_dispatcher fn, zlx_win *w) { if (proxy) WL(wl_proxy_add_dispatcher)(proxy, fn, w, NULL); }

int zlx_memory(size_t size, void **map) {
    int fd = memfd_create("zrowui", MFD_CLOEXEC);
    if (fd < 0) return -1;
    *map = ftruncate(fd, (off_t)size) == 0 ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    if (*map == MAP_FAILED) { close(fd); return -1; }
    return fd;
}

// ---- Size and scale ----

static float output_scale(uint32_t on) {
    int32_t most = 0;
    for (int i = 0; i < MAX_OUTPUTS; i++) if (g_outputs[i].proxy && on & 1u << i && g_outputs[i].scale > most) most = g_outputs[i].scale;
    // Before the window is on a display the first one is as good a guess as any.
    for (int i = 0; i < MAX_OUTPUTS && !most; i++) if (g_outputs[i].proxy) most = g_outputs[i].scale;
    return most > 0 ? (float)most : 1.0f;
}

static float frame_ms(const zlx_win *w) {
    int32_t mhz = 0;
    for (int i = 0; i < MAX_OUTPUTS; i++) if (g_outputs[i].proxy && w->outputs & 1u << i && g_outputs[i].mhz > mhz) mhz = g_outputs[i].mhz;
    return mhz > 0 ? 1.0e6f / (float)mhz : 1000.0f / 60.0f;
}

uint32_t zlx_pixels(const zlx_win *w, uint32_t points) { return (uint32_t)(floorf((float)points * w->scale + 0.5f)); }

static void put_screen(const zlx_win *w) {
    zlx_look look = zlx_desktop_look();
    zh_screen_info s = { .w_px = zlx_pixels(w, w->w), .h_px = zlx_pixels(w, w->h), .scale = w->scale, .text_scale = look.text };
    if (look.dark) s.flags |= ZH_SCREEN_DARK;
    if (look.still) s.flags |= ZH_SCREEN_REDUCED_MOTION;
    if (look.contrast) s.flags |= ZH_SCREEN_CONTRAST;
    zh_put_screen(w->hosted, &s);
}

static void commit(const zlx_win *w) { if (w->mapped) REQ(w->surface, wl_surface_commit); }

// Tells the compositor of the size; the app draws a frame of it, and with that frame all of this is shown at once.
void zlx_put_size(zlx_win *w) {
    uint32_t bar = zlx_frame_bar(w);
    REQ(w->xdg_surface, xdg_surface_set_window_geometry, 0, -(int32_t)bar, (int32_t)w->w, (int32_t)(w->h + bar));
    if (w->viewport) REQ(w->viewport, wp_viewport_set_destination, (int32_t)w->w, (int32_t)w->h);
    else if (WL(wl_proxy_get_version)(w->surface) >= 3) REQ(w->surface, wl_surface_set_buffer_scale, (int32_t)w->scale);
    zlx_frame_put(w);
    if (w->hosted) put_screen(w);
    else w->calls->on_resize(w->calls->user, zlx_pixels(w, w->w), zlx_pixels(w, w->h), w->scale, 0);
}

static void rescale(zlx_win *w) {
    float s = w->said_scale > 0.0f ? w->said_scale : output_scale(w->outputs);
    // Without a viewport a pixel of a buffer is a whole part of a point.
    if (!w->viewport) s = ceilf(s);
    if (s < 0.5f || s > 8.0f || s == w->scale) return;
    w->scale = s;
    if (w->configured) zlx_put_size(w);
}

static void rescale_all(void) { for (int i = 0; i < ZLX_WINDOWS; i++) if (zlx_wins[i].used) rescale(&zlx_wins[i]); }

zlx_win *zlx_win_of(void *surface) {
    for (int i = 0; surface && i < ZLX_WINDOWS; i++) {
        zlx_win *w = &zlx_wins[i];
        if (!w->used) continue;
        if (w->surface == surface) return w;
        for (int k = 0; k < ZLX_PIECES; k++) if (w->pieces[k].surface == surface) return w;
    }
    return NULL;
}

uint32_t zlx_displays(zlx_display *out, uint32_t cap) {
    uint32_t n = 0;
    for (int i = 0; i < MAX_OUTPUTS && n < cap; i++) {
        const output *o = &g_outputs[i];
        if (!o->proxy || o->w <= 0 || o->h <= 0) continue;
        float scale = o->scale > 0 ? (float)o->scale : 1.0f;
        out[n++] = (zlx_display){ .id = o->name, .x = (float)o->x, .y = (float)o->y, .w = (float)(o->turned ? o->h : o->w) / scale, .h = (float)(o->turned ? o->w : o->h) / scale, .scale = scale };
    }
    return n;
}

uint32_t zlx_display_of(const zlx_win *w) {
    for (int i = 0; i < MAX_OUTPUTS; i++) if (g_outputs[i].proxy && w->outputs & 1u << i) return g_outputs[i].name;
    return 0;
}

static void put_limits(const zlx_win *w);
static bool hear_wayland(int ms);

// ---- What the compositor says ----

static int on_output(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    (void)kind; (void)m;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        output *o = &g_outputs[i];
        if (o->proxy != target) continue;
        if (op == wl_output_EV_geometry) { o->x = a[0].i; o->y = a[1].i; o->turned = (a[7].i & 1) != 0; }
        if (op == wl_output_EV_mode && (a[0].u & 1u)) { o->w = a[1].i; o->h = a[2].i; o->mhz = a[3].i; }
        if (op == wl_output_EV_scale) o->scale = a[0].i;
        if (op == wl_output_EV_done) rescale_all();
    }
    return 0;
}

static int on_wm(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    (void)kind; (void)m;
    if (op == xdg_wm_base_EV_ping) REQ(target, xdg_wm_base_pong, a[0].u);
    return 0;
}

static int on_seat(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    (void)kind; (void)target; (void)m;
    if (op == wl_seat_EV_capabilities) zlx_input_seat(a[0].u);
    return 0;
}

static int on_nothing(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    (void)kind; (void)target; (void)op; (void)m; (void)a;
    return 0;
}

static void *take(uint32_t name, const struct wl_interface *iface, uint32_t has, uint32_t know) {
    uint32_t version = has < know ? has : know;
    return WL(wl_proxy_marshal_constructor_versioned)(zlx.registry, wl_registry_bind, iface, version, name, iface->name, version, NULL);
}

static int on_registry(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    (void)kind; (void)target; (void)m;
    if (op == wl_registry_EV_global_remove) {
        for (int i = 0; i < MAX_OUTPUTS; i++) {
            if (!g_outputs[i].proxy || g_outputs[i].name != a[0].u) continue;
            WL(wl_proxy_destroy)(g_outputs[i].proxy);
            memset(&g_outputs[i], 0, sizeof g_outputs[i]);
            for (int k = 0; k < ZLX_WINDOWS; k++) zlx_wins[k].outputs &= ~(1u << i);
        }
        return 0;
    }
    uint32_t name = a[0].u, has = a[2].u;
    const char *what = a[1].s;
    // The version is the newest one all of whose events are answered here.
    const struct { void **at; const struct wl_interface *iface; uint32_t know; zlx_dispatcher fn; } wanted[] = {
        { &zlx.compositor, &zlx_wl_compositor, 6, NULL }, { &zlx.subcompositor, &zlx_wl_subcompositor, 1, NULL }, { &zlx.shm, &zlx_wl_shm, 1, on_nothing },
        { &zlx.seat, &zlx_wl_seat, 8, on_seat }, { &zlx.wm, &zlx_xdg_wm_base, 6, on_wm }, { &zlx.viewporter, &zlx_wp_viewporter, 1, NULL },
        { &zlx.fractions, &zlx_wp_fractional_scale_manager_v1, 1, NULL }, { &zlx.decorations, &zlx_zxdg_decoration_manager_v1, 1, NULL },
        { &zlx.cursor_shapes, &zlx_wp_cursor_shape_manager_v1, 1, NULL }, { &zlx.texts, &zlx_zwp_text_input_manager_v3, 1, NULL },
        { &zlx.data_devices, &zlx_wl_data_device_manager, 3, NULL }, { &zlx.activation, &zlx_xdg_activation_v1, 1, NULL },
    };
    for (size_t i = 0; i < sizeof wanted / sizeof wanted[0]; i++) {
        if (*wanted[i].at || strcmp(what, wanted[i].iface->name)) continue;
        *wanted[i].at = take(name, wanted[i].iface, has, wanted[i].know);
        if (wanted[i].fn) zlx_listen(*wanted[i].at, wanted[i].fn);
        return 0;
    }
    if (strcmp(what, "wl_output")) return 0;
    for (int i = 0; i < MAX_OUTPUTS; i++) {
        if (g_outputs[i].proxy) continue;
        g_outputs[i] = (output){ .proxy = take(name, &zlx_wl_output, has, 4), .name = name, .scale = 1 };
        zlx_listen(g_outputs[i].proxy, on_output);
        break;
    }
    return 0;
}

static int on_surface(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    (void)target; (void)m;
    zlx_win *w = (zlx_win *)kind;
    if (op == wl_surface_EV_preferred_buffer_scale) {
        if (!w->fraction) w->said_scale = (float)a[0].i;
    } else if (op == wl_surface_EV_enter || op == wl_surface_EV_leave) {
        for (int i = 0; i < MAX_OUTPUTS; i++) {
            if (!g_outputs[i].proxy || g_outputs[i].proxy != a[0].o) continue;
            if (op == wl_surface_EV_enter) w->outputs |= 1u << i; else w->outputs &= ~(1u << i);
        }
    } else return 0;
    rescale(w);
    return 0;
}

static int on_fraction(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    (void)target; (void)m;
    zlx_win *w = (zlx_win *)kind;
    if (op == wp_fractional_scale_v1_EV_preferred_scale) { w->said_scale = (float)a[0].u / 120.0f; rescale(w); }
    return 0;
}

static int on_decoration(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    (void)target; (void)m;
    zlx_win *w = (zlx_win *)kind;
    if (op == zxdg_toplevel_decoration_v1_EV_configure) {
        bool own = a[0].u != 2u;  // 2: the desktop draws it
        if (own != w->own_frame) { w->own_frame = own; put_limits(w); }
    }
    return 0;
}

void zlx_ask_close(zlx_win *w) { w->calls->on_close(w->calls->user); }

static int on_toplevel(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    enum { MAXIMIZED = 1, FULLSCREEN = 2, ACTIVATED = 4, TILED_LEFT = 5, TILED_BOTTOM = 8, SUSPENDED = 9 };
    (void)target; (void)m;
    zlx_win *w = (zlx_win *)kind;
    if (op == xdg_toplevel_EV_close) zlx_ask_close(w);
    if (op != xdg_toplevel_EV_configure) return 0;
    w->want_w = a[0].i > 0 ? (uint32_t)a[0].i : 0u;
    w->want_h = a[1].i > 0 ? (uint32_t)a[1].i : 0u;
    w->new_max = w->new_full = w->new_tiled = w->new_active = w->new_suspended = false;
    const uint32_t *states = a[2].a->data;
    for (size_t i = 0; i < a[2].a->size / sizeof *states; i++) {
        if (states[i] == MAXIMIZED) w->new_max = true;
        if (states[i] == FULLSCREEN) w->new_full = true;
        if (states[i] == ACTIVATED) w->new_active = true;
        if (states[i] == SUSPENDED) w->new_suspended = true;
        if (states[i] >= TILED_LEFT && states[i] <= TILED_BOTTOM) w->new_tiled = true;
    }
    return 0;
}

static int on_xdg_surface(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    (void)target; (void)m;
    zlx_win *o = (zlx_win *)kind;
    if (op != xdg_surface_EV_configure) return 0;
    bool was_free = !o->maximized && !o->fullscreen && !o->tiled, first = !o->configured;
    bool turned = first || o->active != o->new_active || o->maximized != o->new_max || o->fullscreen != o->new_full, hid = o->suspended != o->new_suspended;
    o->maximized = o->new_max;
    o->fullscreen = o->new_full;
    o->tiled = o->new_tiled;
    o->active = o->new_active;
    o->suspended = o->new_suspended;
    bool is_free = !o->maximized && !o->fullscreen && !o->tiled;
    if (was_free && !is_free && !first) { o->float_w = o->w; o->float_h = o->h; }
    uint32_t bar = zlx_frame_bar(o), w = o->w, h = o->h;
    if (o->want_w && o->want_h) { w = o->want_w; h = o->want_h > bar ? o->want_h - bar : 1u; }
    else if (is_free && !was_free && o->float_w) { w = o->float_w; h = o->float_h; }
    bool same = w == o->w && h == o->h, was_rounded = o->corner_r > 0.0f;
    o->w = w;
    o->h = h;
    o->configured = true;
    REQ(o->xdg_surface, xdg_surface_ack_configure, a[0].u);
    zlx_put_size(o);
    // Hold commits across corner-shape changes until the app presents a matching buffer (even if repeated configures arrive).
    bool recut = !first && was_rounded != (o->corner_r > 0.0f);
    if (recut) o->recut_pending = true;
    if (same && !o->recut_pending) commit(o);
    // Seen again: what is on the surface may be old.
    if (o->hosted && (hid || recut)) zh_push(o->hosted, o->suspended ? ZH_EV_WAKE : ZH_EV_FRAME, NULL, 0, NULL, 0, 0, NULL, 0);
    else if (!o->hosted && (hid || recut)) o->calls->on_visibility(o->calls->user);
    else if (!o->hosted && turned) o->calls->on_state(o->calls->user);
    return 0;
}

static int on_frame(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    (void)target; (void)op; (void)m; (void)a;
    zlx_win *w = (zlx_win *)kind;
    WL(wl_proxy_destroy)(w->frame_done);
    w->frame_done = NULL;
    if (w->frames && w->hosted) zh_push_frame(w->hosted, frame_ms(w));
    else if (w->frames) w->calls->on_frame(w->calls->user);
    return 0;
}

// ---- Connection ----

static void on_signal(int number) { (void)number; g_signal = 1; zlx_wake(); }

// Like the system does without us: a program started with the signal ignored keeps ignoring it.
static void hear(int number, struct sigaction *old) {
    sigaction(number, NULL, old);
    if (old->sa_handler != SIG_DFL) return;
    struct sigaction mine = { .sa_handler = on_signal };
    sigaction(number, &mine, NULL);
}

static void deafen(int number, const struct sigaction *old) { if (old->sa_handler == SIG_DFL) sigaction(number, old, NULL); }

void zlx_signals(bool on) {
    if (on && g_hearing++ == 0u) {
        g_signal = 0;
        hear(SIGINT, &g_old_int);
        hear(SIGTERM, &g_old_term);
    } else if (!on && g_hearing > 0u && --g_hearing == 0u) {
        deafen(SIGINT, &g_old_int);
        deafen(SIGTERM, &g_old_term);
    }
}

static bool load_wayland(void) {
#define ROW(ret, name, args) { #name, (void **)&zlx_wl.name },
    static const zlx_symbol rows[] = { ZLX_WL(ROW) };
#undef ROW
    return zlx_load("libwayland-client.so.0", rows, sizeof rows / sizeof rows[0]);
}

void zlx_app_id(char *out, size_t cap) {
    if (*zh_app_id()) { snprintf(out, cap, "%s", zh_app_id()); return; }
    char path[1024];
    ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1u);
    path[n > 0 ? n : 0] = 0;
    const char *base = strrchr(path, '/');
    snprintf(out, cap, "%s", base ? base + 1 : "zrowui");
}

void zlx_disconnect(void) {
    if (g_connected == 0u || --g_connected > 0u) return;
    zlx_input_close();
    void **globals[] = { &zlx.registry, &zlx.compositor, &zlx.subcompositor, &zlx.shm, &zlx.seat, &zlx.wm, &zlx.viewporter, &zlx.fractions,
                         &zlx.decorations, &zlx.cursor_shapes, &zlx.texts, &zlx.data_devices, &zlx.activation };
    for (size_t i = 0; i < sizeof globals / sizeof globals[0]; i++) zlx_drop(globals[i], -1);
    for (int i = 0; i < MAX_OUTPUTS; i++) if (g_outputs[i].proxy) WL(wl_proxy_destroy)(g_outputs[i].proxy);
    WL(wl_display_flush)(zlx.display);
    WL(wl_display_disconnect)(zlx.display);
    memset(&zlx, 0, sizeof zlx);
    memset(g_outputs, 0, sizeof g_outputs);
}

static void complain(const char *why) { fprintf(stderr, "zrowui: no window can be opened: %s\n", why); }

bool zlx_connect(void) {
    if (g_connected > 0u) { g_connected++; return true; }
    if (g_wake < 0 && (g_wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) < 0) { complain("the system has no event file left"); return false; }
    if (!load_wayland()) { complain("libwayland-client.so.0 is missing or too old. Install the package libwayland-client0 (libwayland-client on Fedora, wayland on Arch)"); return false; }
    zlx_desktop_start();
    zlx.display = WL(wl_display_connect)(NULL);
    if (!zlx.display) {
        complain(getenv("WAYLAND_DISPLAY") ? "the Wayland compositor does not answer"
                                           : "there is no Wayland session (WAYLAND_DISPLAY is not set). A session of X11 is not supported: log in with Wayland");
        return false;
    }
    g_connected = 1u;
    zlx.registry = NEW(zlx.display, 1u /* get_registry */, wl_registry, NULL);
    zlx_listen(zlx.registry, on_registry);
    WL(wl_display_roundtrip)(zlx.display);
    WL(wl_display_roundtrip)(zlx.display);
    if (!zlx.compositor || !zlx.wm || !zlx.shm) { complain("the Wayland compositor has no xdg_wm_base"); zlx_disconnect(); return false; }
    zlx_input_ready();
    return true;
}

// ---- Windows ----

static void leave_role(zlx_win *w) {
    zlx_drop(&w->frame_done, -1);
    zlx_drop(&w->decoration, zxdg_toplevel_decoration_v1_destroy);
    zlx_drop(&w->toplevel, xdg_toplevel_destroy);
    zlx_drop(&w->xdg_surface, xdg_surface_destroy);
}

void zlx_destroy(zlx_win *w) {
    if (!w || !w->used) return;
    zlx_input_gone(w);
    if (g_raised == w) { g_raised = NULL; zlx_drop(&g_token, xdg_activation_token_v1_destroy); }
    zlx_frame_close(w);
    leave_role(w);
    zlx_drop(&w->fraction, wp_fractional_scale_v1_destroy);
    zlx_drop(&w->viewport, wp_viewport_destroy);
    zlx_drop(&w->surface, wl_surface_destroy);
    WL(wl_display_flush)(zlx.display);
    free(w->title);
    uint32_t generation = w->generation;
    memset(w, 0, sizeof *w);
    w->generation = generation;
}

static void put_limits(const zlx_win *w) {
    int32_t bar = (int32_t)zlx_frame_bar(w);
    REQ(w->toplevel, xdg_toplevel_set_min_size, (int32_t)w->min_w, (int32_t)w->min_h + bar);
    REQ(w->toplevel, xdg_toplevel_set_max_size, (int32_t)w->max_w, w->max_h ? (int32_t)w->max_h + bar : 0);
}

// Makes the surface a window and says all there is to say of it; then it waits for the size it gets.
static bool take_role(zlx_win *w, bool maximized, bool fullscreen) {
    w->configured = false;
    w->own_frame = true;
    w->xdg_surface = NEW(zlx.wm, xdg_wm_base_get_xdg_surface, xdg_surface, NULL, w->surface);
    zlx_listen_for(w->xdg_surface, on_xdg_surface, w);
    w->toplevel = NEW(w->xdg_surface, xdg_surface_get_toplevel, xdg_toplevel, NULL);
    zlx_listen_for(w->toplevel, on_toplevel, w);
    char id[256];
    zlx_app_id(id, sizeof id);
    REQ(w->toplevel, xdg_toplevel_set_app_id, id);
    REQ(w->toplevel, xdg_toplevel_set_title, w->title ? w->title : "");
    put_limits(w);
    if (maximized) REQ(w->toplevel, xdg_toplevel_set_maximized);
    if (fullscreen) REQ(w->toplevel, xdg_toplevel_set_fullscreen, NULL);
    if (zlx.decorations) {
        w->decoration = NEW(zlx.decorations, zxdg_decoration_manager_v1_get_toplevel_decoration, zxdg_toplevel_decoration_v1, NULL, w->toplevel);
        zlx_listen_for(w->decoration, on_decoration, w);
        REQ(w->decoration, zxdg_toplevel_decoration_v1_set_mode, w->titlebar ? 1u : 2u);
    }
    // A commit without a picture asks for a size, and only after the answer a picture may come.
    REQ(w->surface, wl_surface_commit);
    for (uint64_t until = zlx_now() + (uint64_t)ANSWER_MS * 1000000ull; !w->configured;) if (zlx_now() > until || !hear_wayland(50)) return false;
    return true;
}

// Waits a little for the compositor and takes what it says. False when the connection is lost.
static bool hear_wayland(int ms) {
    while (WL(wl_display_prepare_read)(zlx.display) != 0) if (WL(wl_display_dispatch_pending)(zlx.display) < 0) return false;
    WL(wl_display_flush)(zlx.display);
    struct pollfd p = { .fd = WL(wl_display_get_fd)(zlx.display), .events = POLLIN };
    if (poll(&p, 1, ms) > 0) { if (WL(wl_display_read_events)(zlx.display) < 0) return false; }
    else WL(wl_display_cancel_read)(zlx.display);
    return WL(wl_display_dispatch_pending)(zlx.display) >= 0;
}

zlx_win *zlx_open(const zlx_calls *calls, uint32_t hosted, const zlx_wish *wish) {
    zlx_win *w = NULL;
    for (int i = 0; i < ZLX_WINDOWS && !w; i++) if (!zlx_wins[i].used) w = &zlx_wins[i];
    if (!w || !zlx.display) return NULL;
    w->used = true;
    if (++w->generation == 0u) w->generation = 1u;
    w->hosted = hosted;
    w->calls = calls;
    w->surface = NEW(zlx.compositor, wl_compositor_create_surface, wl_surface, NULL);
    if (!w->surface) { complain("no memory"); w->used = false; return NULL; }
    zlx_listen_for(w->surface, on_surface, w);
    if (zlx.viewporter) w->viewport = NEW(zlx.viewporter, wp_viewporter_get_viewport, wp_viewport, NULL, w->surface);
    if (w->viewport && zlx.fractions) {
        w->fraction = NEW(zlx.fractions, wp_fractional_scale_manager_v1_get_fractional_scale, wp_fractional_scale_v1, NULL, w->surface);
        zlx_listen_for(w->fraction, on_fraction, w);
    }
    w->min_w = wish->min_w ? wish->min_w : MIN_W;
    w->min_h = wish->min_h ? wish->min_h : MIN_H;
    w->w = wish->w < w->min_w ? w->min_w : wish->w;
    w->h = wish->h < w->min_h ? w->min_h : wish->h;
    w->bg = wish->bg;
    w->scale = w->viewport ? output_scale(0) : ceilf(output_scale(0));
    w->max_w = wish->max_w;
    w->max_h = wish->max_h;
    w->titlebar = wish->titlebar;
    w->title = strdup(wish->title);
    if (take_role(w, wish->maximized, wish->fullscreen)) return w;
    complain("the Wayland compositor does not answer");
    zlx_destroy(w);
    return NULL;
}

void zlx_name(zlx_win *w, const char *title) {
    free(w->title);
    w->title = strdup(title);
    REQ(w->toplevel, xdg_toplevel_set_title, title);
}

static int on_token(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    (void)kind; (void)m;
    if (op != xdg_activation_token_v1_EV_done) return 0;
    if (g_raised) REQ(zlx.activation, xdg_activation_v1_activate, a[0].s, g_raised->surface);
    g_raised = NULL;
    g_token = NULL;
    zlx_drop(&target, xdg_activation_token_v1_destroy);
    return 0;
}

// The compositor decides, by what the person did last: a token that no press stands behind may do nothing.
void zlx_raise(zlx_win *w) {
    if (!zlx.activation || w->active) return;
    zlx_drop(&g_token, xdg_activation_token_v1_destroy);
    g_raised = w;
    g_token = NEW(zlx.activation, xdg_activation_v1_get_activation_token, xdg_activation_token_v1, NULL);
    zlx_listen(g_token, on_token);
    if (zlx.seat && zlx.serial) REQ(g_token, xdg_activation_token_v1_set_serial, zlx.serial, zlx.seat);
    if (zlx.keys) REQ(g_token, xdg_activation_token_v1_set_surface, zlx.keys->surface);
    REQ(g_token, xdg_activation_token_v1_commit);
}

void zlx_limits(zlx_win *w, uint32_t min_w, uint32_t min_h, uint32_t max_w, uint32_t max_h) {
    w->min_w = min_w ? min_w : MIN_W;
    w->min_h = min_h ? min_h : MIN_H;
    w->max_w = max_w;
    w->max_h = max_h;
    put_limits(w);
}

// Takes the picture away and with it the role of a window, for a compositor forgets all it knew of a window without a picture. The surface gets a new role at
// once, up to the size it is told: the next picture shows it again.
bool zlx_hide(zlx_win *w) {
    bool maximized = w->maximized, fullscreen = w->fullscreen;
    zlx_input_gone(w);
    REQ(w->surface, wl_surface_attach, NULL, 0, 0);
    REQ(w->surface, wl_surface_commit);
    leave_role(w);
    w->mapped = w->active = w->suspended = false;
    w->outputs = 0;
    return take_role(w, maximized, fullscreen);
}

// ---- One turn ----

static int32_t lost(void) {
    const struct wl_interface *iface = NULL;
    uint32_t id = 0;
    int e = WL(wl_display_get_error)(zlx.display);
    if (e == EPROTO) {
        uint32_t code = WL(wl_display_get_protocol_error)(zlx.display, &iface, &id);
        fprintf(stderr, "zrowui: the Wayland compositor refused a request: %s, error %u\n", iface ? iface->name : "?", code);
    } else fprintf(stderr, "zrowui: the connection to the Wayland compositor is lost: %s\n", strerror(e));
    return ZLX_TURN_LOST;
}

int32_t zlx_turn(uint32_t timeout_ms, struct pollfd *more, uint32_t count) {
    enum { PASTES = 6, OWN = 2 + PASTES, MORE = 64 };
    if (count > MORE) count = MORE;
    bool retry_recut = false;
    // An empty commit carries the question for the next frame, whether or not a frame was drawn just now.
    for (int i = 0; i < ZLX_WINDOWS; i++) {
        zlx_win *w = &zlx_wins[i];
        if (!w->used || !w->frames || w->frame_done || !w->mapped) continue;
        if (w->recut_pending) { retry_recut = true; continue; }
        w->frame_done = NEW(w->surface, wl_surface_frame, wl_callback, NULL);
        zlx_listen_for(w->frame_done, on_frame, w);
        commit(w);
    }
    if (retry_recut && timeout_ms > 8u) timeout_ms = 8u;
    while (WL(wl_display_prepare_read)(zlx.display) != 0) {
        if (WL(wl_display_dispatch_pending)(zlx.display) < 0) return lost();
        timeout_ms = 0;
    }
    uint32_t due = zlx_input_timers(zlx_now());
    if (due < timeout_ms) timeout_ms = due;
    struct pollfd fds[OWN + MORE] = { { .fd = WL(wl_display_get_fd)(zlx.display), .events = POLLIN }, { .fd = g_wake, .events = POLLIN } };
    int pipes[PASTES];
    int reading = zlx_input_fds(pipes, PASTES);
    for (int i = 0; i < reading; i++) fds[2 + i] = (struct pollfd){ .fd = pipes[i], .events = POLLIN };
    for (uint32_t i = 0; i < count; i++) fds[2 + reading + (int)i] = more[i];
    if (WL(wl_display_flush)(zlx.display) < 0) {
        if (errno == EAGAIN) fds[0].events |= POLLOUT;
        else if (errno != EPIPE) { WL(wl_display_cancel_read)(zlx.display); return lost(); }
    }
    int n = poll(fds, (nfds_t)(2 + reading) + count, timeout_ms > 0x7FFFFFFFu ? -1 : (int)timeout_ms);
    int32_t out = 0;
    if (n > 0 && (fds[0].revents & (POLLIN | POLLERR | POLLHUP))) {
        if (WL(wl_display_read_events)(zlx.display) < 0) return lost();
        out |= ZLX_TURN_INPUT;
    } else WL(wl_display_cancel_read)(zlx.display);
    if (WL(wl_display_dispatch_pending)(zlx.display) < 0) return lost();
    if (n == 0 && retry_recut) {
        for (int i = 0; i < ZLX_WINDOWS; i++) {
            zlx_win *w = &zlx_wins[i];
            if (w->used && w->frames && w->recut_pending && w->hosted) zh_push(w->hosted, ZH_EV_FRAME, NULL, 0, NULL, 0, 0, NULL, 0);
        }
        out |= ZLX_TURN_WOKEN;
    }
    if (n > 0 && (fds[1].revents & POLLIN)) {
        uint64_t times;
        ssize_t got = read(g_wake, &times, sizeof times);
        (void)got;
        out |= ZLX_TURN_WOKEN;
    }
    for (int i = 0; i < reading && n > 0; i++) if (fds[2 + i].revents) zlx_input_readable(pipes[i]);
    for (uint32_t i = 0; i < count; i++) more[i].revents = n > 0 ? fds[2 + reading + (int)i].revents : 0;
    zlx_input_timers(zlx_now());
    if (g_signal) { g_signal = 0; out |= ZLX_TURN_SIGNAL; }
    return out;
}

// ---- The contract ----

typedef struct lx_win {
    uint64_t queue;              // zui_macos_host_*: events of input for the app
    zlx_win *w;                  // both 0 while no window has the number
} lx_win;

static lx_win g_wins[ZH_WINDOWS + 1u];  // by number
static uint32_t g_open, g_heard, g_life;  // how many there are, whose event was polled last, and ZH_LIFE_* as it was told last
static bool g_stopped, g_asked;           // a signal asks, the next one stops

// ---- Triple-buffered wl_shm CPU boot presenter, for the first window ----

static zlx_win *boot_win(void) { return g_wins[ZH_FIRST].w; }

enum { ZLX_SHM_SLOTS = 3 };
typedef struct zlx_shm_slot {
    int fd;
    void *map;
    size_t size;
    uint32_t w, h;
    void *buffer;
    bool busy;
    bool retired;
} zlx_shm_slot;

static zlx_shm_slot g_shm_slots[ZLX_SHM_SLOTS] = { { .fd = -1 }, { .fd = -1 }, { .fd = -1 } };
static bool g_shm_retired;

static void shm_slot_free(zlx_shm_slot *s) {
    if (s->buffer) {
        REQ(s->buffer, wl_buffer_destroy);
        WL(wl_proxy_destroy)(s->buffer);
        s->buffer = NULL;
    }
    if (s->map && s->size > 0u) munmap(s->map, s->size);
    if (s->fd >= 0) close(s->fd);
    *s = (zlx_shm_slot){ .fd = -1 };
}

static int on_shm_buffer(const void *kind, void *target, uint32_t op, const struct wl_message *m, union wl_argument *a) {
    (void)target; (void)m; (void)a;
    if (op != wl_buffer_EV_release) return 0;
    zlx_shm_slot *s = (zlx_shm_slot *)kind;
    s->busy = false;
    if (s->retired) shm_slot_free(s);
    return 0;
}

static bool shm_slot_ensure(zlx_shm_slot *s, uint32_t w, uint32_t h) {
    if (s->w == w && s->h == h && s->buffer && s->map) return true;
    if ((uint64_t)w > (uint64_t)INT32_MAX / 4u || (uint64_t)w * (uint64_t)h > (uint64_t)INT32_MAX / 4u) return false;
    shm_slot_free(s);
    size_t size = (size_t)w * (size_t)h * 4u;
    void *map = NULL;
    int fd = zlx_memory(size, &map);
    if (fd < 0) return false;
    s->fd = fd;
    s->map = map;
    s->size = size;
    s->w = w;
    s->h = h;
    void *pool = NEW(zlx.shm, wl_shm_create_pool, wl_shm_pool, NULL, fd, (int32_t)size);
    if (!pool) { shm_slot_free(s); return false; }
    void *buffer = NEW(pool, wl_shm_pool_create_buffer, wl_buffer, NULL, 0, (int32_t)w, (int32_t)h, (int32_t)(w * 4u), 0u /* WL_SHM_FORMAT_ARGB8888 */);
    zlx_drop(&pool, wl_shm_pool_destroy);
    close(fd);
    s->fd = -1;
    if (!buffer) { shm_slot_free(s); return false; }
    WL(wl_proxy_add_dispatcher)(buffer, on_shm_buffer, s, NULL);
    s->buffer = buffer;
    return true;
}

static int32_t linux_cpu_boot_enabled(void) {
    const char *env = getenv("ZROWUI_CPU_BOOT");
    if (env && (strcasecmp(env, "0") == 0 || strcasecmp(env, "off") == 0 ||
                strcasecmp(env, "false") == 0 || strcasecmp(env, "no") == 0)) {
        return 0;
    }
    return (boot_win() && zlx.shm && !g_shm_retired) ? 1 : 0;
}

static int32_t linux_cpu_boot_present(uint32_t w, uint32_t h, const float *clear_4, size_t clear_len,
                                      uint64_t instances_ptr, uint32_t instance_count,
                                      const uint32_t *batches_7, size_t batches_len,
                                      const uint8_t *mask_px, size_t mask_len, uint32_t mask_w, uint32_t mask_h,
                                      const uint8_t *color_px, size_t color_len, uint32_t color_w, uint32_t color_h) {
    const zlx_win *win = boot_win();
    if (!win || !zlx.shm || g_shm_retired) return 0;
    if (w == 0u || h == 0u || !clear_4 || clear_len < 4u || (batches_len % 7u) != 0u) return 0;
    if (instance_count > 0u && instances_ptr == 0u) return 0;
    if (batches_len / 7u > (size_t)UINT32_MAX) return 0;
    const void *insts = (const void *)(uintptr_t)instances_ptr;
    uint32_t batch_count = (uint32_t)(batches_len / 7u);
    if (!zh_cpu_boot_can_raster(insts, instance_count, batches_7, batch_count)) return 0;

    zlx_shm_slot *slot = NULL;
    for (int attempt = 0; attempt < 2 && !slot; attempt++) {
        if (attempt == 1) (void)WL(wl_display_dispatch_pending)(zlx.display);
        for (int i = 0; i < ZLX_SHM_SLOTS; i++) {
            zlx_shm_slot *s = &g_shm_slots[i];
            if (s->busy || s->retired) continue;
            if (s->w == w && s->h == h && s->buffer) { slot = s; break; }
            if (!slot) slot = s;
        }
    }
    if (!slot || !shm_slot_ensure(slot, w, h)) return 0;
    if (!zh_cpu_boot_raster((uint8_t *)slot->map, w * 4u, w, h, 0 /* ARGB8888 BGRA */,
                            clear_4[0], clear_4[1], clear_4[2], clear_4[3],
                            insts, instance_count, batches_7, batch_count,
                            mask_px, mask_len, mask_w, mask_h,
                            color_px, color_len, color_w, color_h)) {
        return 0;
    }
    if (win->corner_r > 0.0f) {
        float max_r = (float)(w < h ? w : h) * 0.5f, r = win->corner_r < max_r ? win->corner_r : max_r;
        for (uint32_t row = 0; (float)row + 0.5f < r && row < h; row++) {
            uint32_t n = zlx_corner_inset(r, row, w / 2u);
            if (!n) continue;
            uint32_t *line = (uint32_t *)slot->map + (size_t)(h - 1u - row) * w;
            memset(line, 0, n * 4u);
            memset(line + w - n, 0, n * 4u);
        }
    }
    ((zlx_win *)win)->recut_pending = false;
    slot->busy = true;
    REQ(win->surface, wl_surface_attach, slot->buffer, 0, 0);
    REQ(win->surface, wl_surface_damage, 0, 0, 0x7FFFFFFF, 0x7FFFFFFF);
    REQ(win->surface, wl_surface_commit);
    WL(wl_display_flush)(zlx.display);
    return 1;
}

static void linux_cpu_boot_retire(void) {
    g_shm_retired = true;
    for (int i = 0; i < ZLX_SHM_SLOTS; i++) {
        zlx_shm_slot *s = &g_shm_slots[i];
        if (!s->buffer && !s->map && s->fd < 0) continue;
        if (!s->busy) shm_slot_free(s);
        else s->retired = true;
    }
}

static void linux_cpu_boot_resume(void) { if (boot_win()) g_shm_retired = false; }

static int32_t linux_open(uint32_t win, const char *title, uint32_t w, uint32_t h, uint32_t bg_rgb, uint32_t flags, void *gpu_device) {
    (void)gpu_device;
    if (!zlx_connect()) return ZH_UNAVAILABLE;
    lx_win *at = &g_wins[win];
    const zlx_wish wish = { .title = title, .w = w, .h = h, .bg = bg_rgb, .titlebar = (flags & ZH_OPEN_TITLEBAR) != 0u };
    at->queue = zui_macos_host_create();
    if (at->queue) zui_macos_host_take_drops(at->queue, 3u);
    at->w = at->queue ? zlx_open((const zlx_calls *)(uintptr_t)zui_macos_host_ptr(at->queue), win, &wish) : NULL;
    if (!at->w) {
        if (at->queue) zui_macos_host_destroy(at->queue);
        *at = (lx_win){ 0 };
        zlx_disconnect();
        return ZH_UNAVAILABLE;
    }
    if (g_open++ == 0u) { g_stopped = g_asked = g_shm_retired = false; g_life = 0u; }
    zlx_signals(true);
    zh_put_surface(win, at->w->surface, ZH_SURFACE_WAYLAND);
    return ZH_OK;
}

static void linux_close(uint32_t win) {
    lx_win *at = &g_wins[win];
    if (win == ZH_FIRST) {
        for (int i = 0; i < ZLX_SHM_SLOTS; i++) shm_slot_free(&g_shm_slots[i]);
        g_shm_retired = true;
    }
    zlx_destroy(at->w);
    zui_macos_host_destroy(at->queue);
    *at = (lx_win){ 0 };
    if (g_heard == win) g_heard = 0u;
    g_open--;
    zlx_signals(false);
    zlx_disconnect();
}

// The first frame is on the surface, which is what shows a window of Wayland.
static void linux_show(uint32_t win) { g_wins[win].w->mapped = true; }

// The compositor tells no client where its window stands.
static uint32_t linux_stand(uint32_t win, float place[4]) { (void)place; return g_wins[win].w->suspended ? 0u : ZH_STAND_SEEN; }

static uint64_t linux_native(uint32_t win) { return zlx_id_of(g_wins[win].w); }

static uint32_t linux_displays(float *rows, uint32_t cap) {
    zlx_display all[MAX_OUTPUTS];
    uint32_t n = zlx_displays(all, MAX_OUTPUTS);
    for (uint32_t i = 0; i < n && i < cap; i++) memcpy(rows + i * 4u, (float[]){ all[i].x, all[i].y, all[i].w, all[i].h }, 4u * sizeof *rows);
    return n;
}

// The app is active while one of its windows is. The keys go from one to the next within a turn, and that is not told.
static void tell_life(void) {
    uint32_t life = ZH_LIFE_INACTIVE;
    for (uint32_t win = ZH_FIRST; win <= ZH_WINDOWS; win++) if (g_wins[win].w && g_wins[win].w->active) life = ZH_LIFE_ACTIVE;
    if (life == g_life) return;
    g_life = life;
    zh_push(0, ZH_EV_LIFE, &life, 1, NULL, 0, 0, NULL, 0);
}

static int32_t linux_wait(uint32_t timeout_ms) {
    if (!g_open || g_stopped) return ZH_STOPPED;
    tell_life();
    int32_t turn = zlx_turn_watching(timeout_ms);
    bool again = turn != ZLX_TURN_LOST && turn & ZLX_TURN_SIGNAL && g_asked;
    if (turn == ZLX_TURN_LOST || again) { g_stopped = true; return ZH_STOPPED; }
    if (turn & ZLX_TURN_SIGNAL) { g_asked = true; zh_push(0, ZH_EV_QUIT, (uint32_t[]){ ZH_QUIT_SYSTEM }, 1, NULL, 0, 0, NULL, 0); }
    // The desktop may have become dark.
    if (turn & ZLX_TURN_WOKEN) for (uint32_t win = ZH_FIRST; win <= ZH_WINDOWS; win++) if (g_wins[win].w) put_screen(g_wins[win].w);
    tell_life();
    return ZH_OK;
}

static int32_t linux_poll(uint32_t *win, uint32_t *u, float *f, uint64_t *ts_ns, uint8_t *chars, uint32_t *chars_len) {
    uint32_t first = 0u;
    uint64_t place = 0u, at = 0u;
    for (uint32_t i = ZH_FIRST; i <= ZH_WINDOWS; i++) if (zui_macos_host_waits(g_wins[i].queue, &at) && (!first || at < place)) { place = at; first = i; }
    if (!first) return ZH_EV_NONE;
    *win = g_heard = first;
    return zui_macos_host_poll(g_wins[first].queue, u, 8, f, 4, ts_ns, chars, 16, chars_len);
}

static int32_t linux_text(uint8_t *out, size_t cap, uint32_t *len) { return g_heard ? zui_macos_host_event_text(g_wins[g_heard].queue, out, cap, len) : -1; }
static void linux_frames(uint32_t win, int on) { g_wins[win].w->frames = on != 0; }
static void linux_cursor(uint32_t win, int kind) { zlx_input_cursor(g_wins[win].w, kind); }
static void linux_ground(uint32_t win, uint32_t rgb) { zlx_frame_colour(g_wins[win].w, rgb); if (!g_wins[win].w->recut_pending) commit(g_wins[win].w); }
static void linux_front(uint32_t win) { zlx_raise(g_wins[win].w); }
static void linux_title(uint32_t win, const char *title) { zlx_name(g_wins[win].w, title); }
static void *linux_display(void) { return zlx.display; }
static float linux_corner_radius(uint32_t win) { const zlx_win *w = g_wins[win].w; return w ? zlx_frame_corner_radius(w) : 0.0f; }
static void linux_presented(uint32_t win) { if (g_wins[win].w) g_wins[win].w->recut_pending = false; }

static void linux_editor(uint32_t win, const zh_editor *e) {
    if (!e) return;
    zui_macos_host_set_text_active(g_wins[win].queue, e->active ? 1 : 0);
    zlx_editor at = { .on = e->active != 0, .secure = (e->traits & ZH_TRAIT_SECURE) != 0, .multiline = (e->traits & ZH_TRAIT_MULTILINE) != 0 };
    if (at.on) memcpy(at.caret, e->caret, sizeof at.caret);
    zlx_input_editor(g_wins[win].w, &at);
}

static int32_t watch_start(uint32_t slot, uint32_t what, int32_t of) {
    if (!g_open) return ZH_UNAVAILABLE;
    return (what == ZH_WATCH_EXIT ? zui_lx_watch_proc(slot, of) : zui_lx_watch_fd(slot, of, 0u)) ? ZH_STOPPED : ZH_OK;
}

static void watch_stop(uint32_t slot) { zui_lx_watch_cancel(slot); }

static uint64_t watch_told(void) {
    uint64_t told = zui_lx_watch_ready();
    for (uint32_t slot = 0; slot < ZH_WATCHES; slot++) if (told >> slot & 1u) zui_lx_watch_take(slot);
    return told;
}

static uint32_t linux_window_drag(uint32_t win) { return g_wins[win].w ? zlx_input_carry(g_wins[win].w) : 0u; }

static void linux_register_once(void) {
    static const zh_watcher watcher = { .start = watch_start, .stop = watch_stop, .told = watch_told };
    static zh_system s = {
        .open = linux_open, .show = linux_show, .close = linux_close, .wait = linux_wait, .poll = linux_poll, .text = linux_text, .frames = linux_frames,
        .editor = linux_editor, .cursor = linux_cursor, .ground = linux_ground, .title = linux_title, .window_drag = linux_window_drag, .front = linux_front,
        .stand = linux_stand, .displays = linux_displays, .native = linux_native, .ask = zlx_desktop_ask, .info = zlx_desktop_info, .wake = zlx_wake,
        .display = linux_display,
        .cpu_boot_enabled = linux_cpu_boot_enabled,
        .cpu_boot_present = linux_cpu_boot_present,
        .cpu_boot_retire = linux_cpu_boot_retire,
        .cpu_boot_resume = linux_cpu_boot_resume,
        .watcher = &watcher,
        .corner_radius = linux_corner_radius,
        .presented = linux_presented,
    };
    s.uses = UINT64_MAX;  // nothing has to be declared
    // Clipboard, OpenUrl, PickFile, PickFolder, SaveFile, RevealFile
    s.caps = ZH_CAN_MANY_WINDOWS | (1ull << 2) | (1ull << 6) | (1ull << 17) | (1ull << 38) | (1ull << 39) | (1ull << 40);
    zh_register(&s);
}

void zh_host_auto_register(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, linux_register_once);
}
#endif
