// The windows of a desktop app on Linux, its loop and its clipboard: what `desktop_*` of zrowui_ui stands on (desktop_linux.blood). The connection, the windows
// themselves and one turn of the loop are in host_linux.c, input in linux_input.c. What Wayland has no request for (a place, a window raised, the pointer
// outside) is not here, and its function says so in Blood.
#if defined(__linux__) && !defined(__ANDROID__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "linux_host.h"
#include "zh.h"

#include <errno.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

// `DESKTOP_WIN_*` and `DESKTOP_LOOP_*` of Blood.
enum { WIN_OK = 0, WIN_FAILED = -1, WIN_UNAVAILABLE = -2 };
enum { LOOP_OK = 0, LOOP_STOPPING = 1, LOOP_NOT_MAIN = -1, LOOP_RUNNING = -2, LOOP_UNAVAILABLE = -3, LOOP_FAILED = -4 };
enum { WATCH_OK = 0, WATCH_NO_LOOP = -2, WATCH_BUSY = -3, WATCH_BAD_TARGET = -4, WATCH_NOT_WATCHING = -6 };
enum { REASON_SIGNAL = 2, REASON_DEADLINE = 5 };
enum { STYLE_RESIZABLE = 8, STYLE_PANEL = 64 };
enum { CHG_TITLE = 1, CHG_SIZE = 2, CHG_LIMITS = 8, CHG_STYLE = 16, CHG_BACKGROUND = 32 };
enum { INITIAL_ZOOMED = 1, INITIAL_MINIMIZED = 2, INITIAL_FULLSCREEN = 3 };

static bool on_main(void) { return getpid() == (pid_t)syscall(SYS_gettid); }

// ---- Windows ----

uint64_t zlx_id_of(const zlx_win *w) { return (uint64_t)w->generation << 32 | (uint64_t)(w - zlx_wins); }

// Also a window of the host contract, for what only asks of it or tells the compositor a wish.
static zlx_win *any_at(uint64_t id) {
    uint32_t slot = (uint32_t)id;
    if (slot >= ZLX_WINDOWS || !on_main()) return NULL;
    zlx_win *w = &zlx_wins[slot];
    return w->used && w->generation == (uint32_t)(id >> 32) ? w : NULL;
}

// The life, the look and the input of a hosted window are with zh_*.
static zlx_win *win_at(uint64_t id) { zlx_win *w = any_at(id); return w && !w->hosted ? w : NULL; }

static uint32_t points(float v) { return v >= 1.0f && v < 32768.0f ? (uint32_t)(v + 0.5f) : 0u; }

typedef struct sizes { float w, h, min_w, min_h, max_w, max_h; } sizes;   // 0 is no limit
typedef struct wishes { uint32_t style, bg, automation, initial; } wishes;

static zlx_wish read_wish(const sizes *s, const wishes *o, const char *title) {
    zlx_wish wish = { .title = title, .w = points(s->w), .h = points(s->h), .min_w = points(s->min_w), .min_h = points(s->min_h),
                      .max_w = points(s->max_w), .max_h = points(s->max_h), .bg = o->bg,
                      .maximized = o->initial == INITIAL_ZOOMED, .fullscreen = o->initial == INITIAL_FULLSCREEN };
    if (!(o->style & STYLE_RESIZABLE)) { wish.min_w = wish.max_w = wish.w; wish.min_h = wish.max_h = wish.h; }
    return wish;
}

int32_t zui_lx_win_open(const float *size, size_t sizes_len, const uint32_t *words, size_t words_len, const char *title, size_t title_len, uint64_t host,
                        uint64_t *out_id, uint64_t *out_surface) {
    if (!on_main() || !host || sizes_len != 6u || words_len != 4u) return WIN_FAILED;
    const sizes *s = (const sizes *)size;
    const wishes *o = (const wishes *)words;
    // A panel hangs at a place of the screen and stands above other windows. A window of Wayland can do neither.
    if (o->style & STYLE_PANEL) return WIN_UNAVAILABLE;
    if (!zlx_connect()) return WIN_UNAVAILABLE;
    char *name = strndup(title, title_len);
    zlx_wish wish = read_wish(s, o, name ? name : "");
    zlx_win *w = zlx_open((const zlx_calls *)(uintptr_t)host, false, &wish);
    free(name);
    if (!w) { zlx_disconnect(); return WIN_FAILED; }
    w->scripted = o->automation != 0u;
    w->frames = true;
    if (o->initial == INITIAL_MINIMIZED) REQ(w->toplevel, xdg_toplevel_set_minimized);
    *out_id = zlx_id_of(w);
    *out_surface = (uint64_t)(uintptr_t)w->surface;
    return WIN_OK;
}

// The swapchain has to be let go of before.
void zui_lx_win_destroy(uint64_t id) {
    zlx_win *w = win_at(id);
    if (!w) return;
    zlx_destroy(w);
    zlx_disconnect();
}

// The first frame on the surface is what shows a window; it is on it already, or it comes with the redraw that `on_visibility` asks for.
void zui_lx_win_show(uint64_t id) {
    zlx_win *w = win_at(id);
    if (!w || w->mapped) return;
    w->mapped = true;
    w->calls->on_visibility(w->calls->user);
}

void zui_lx_win_hide(uint64_t id) {
    zlx_win *w = win_at(id);
    if (!w || !w->mapped) return;
    zlx_hide(w);
    w->calls->on_visibility(w->calls->user);
}

void zui_lx_win_apply(uint64_t id, const float *size, size_t sizes_len, const uint32_t *words, size_t words_len, const char *title, size_t title_len, uint32_t mask) {
    zlx_win *w = win_at(id);
    if (!w || sizes_len != 6u || words_len != 4u) return;
    char *name = strndup(title, title_len);
    zlx_wish wish = read_wish((const sizes *)size, (const wishes *)words, name ? name : "");
    if (mask & CHG_TITLE) zlx_name(w, wish.title);
    free(name);
    if (mask & (CHG_LIMITS | CHG_STYLE)) zlx_limits(w, wish.min_w, wish.min_h, wish.max_w, wish.max_h);
    if (mask & CHG_SIZE && wish.w && wish.h && !w->maximized && !w->fullscreen && !w->tiled) {
        w->w = wish.w < w->min_w ? w->min_w : wish.w;
        w->h = wish.h < w->min_h ? w->min_h : wish.h;
        zlx_put_size(w);
    }
    if (mask & CHG_BACKGROUND) zlx_frame_colour(w, wish.bg);
    if (w->mapped && !(mask & CHG_SIZE)) REQ(w->surface, wl_surface_commit);
}

// `out`: width and height in pixels, the flags of `DesktopWinState`, the display, 1 when it can be seen. `size`: width, height and scale. 0 for no such window.
int32_t zui_lx_win_facts(uint64_t id, uint32_t *out, size_t out_len, float *size, size_t size_len) {
    enum { KEY = 1, MAIN = 2, FULLSCREEN = 4, ZOOMED = 16, OCCLUDED = 32 };
    const zlx_win *w = any_at(id);
    if (!w || out_len < 5u || size_len < 3u) return 0;
    bool seen = w->mapped && !w->suspended;
    out[0] = zlx_pixels(w, w->w);
    out[1] = zlx_pixels(w, w->h);
    out[2] = (w->active ? KEY | MAIN : 0u) | (w->fullscreen ? FULLSCREEN : 0u) | (w->maximized ? ZOOMED : 0u) | (seen ? 0u : OCCLUDED);
    out[3] = zlx_display_of(w);
    out[4] = seen;
    size[0] = (float)w->w;
    size[1] = (float)w->h;
    size[2] = w->scale;
    return 1;
}

uint32_t zui_lx_displays(float *out, size_t len) {
    zlx_display all[16];
    uint32_t n = on_main() ? zlx_displays(all, 16u) : 0u;
    if (n > len / 6u) n = (uint32_t)(len / 6u);
    for (uint32_t i = 0; i < n; i++) {
        const float row[6] = { (float)all[i].id, all[i].x, all[i].y, all[i].w, all[i].h, all[i].scale };
        memcpy(out + i * 6u, row, sizeof row);
    }
    return n;
}

void zui_lx_win_paused(uint64_t id, uint32_t paused) { zlx_win *w = win_at(id); if (w) w->frames = !paused; }
void zui_lx_win_cursor(uint64_t id, int32_t kind) { zlx_win *w = win_at(id); if (w) zlx_input_cursor(w, kind); }
uint32_t zui_lx_win_carry(uint64_t id) { zlx_win *w = win_at(id); return w ? zlx_input_carry(w) : 0u; }
void zui_lx_win_unmark(uint64_t id) { zlx_win *w = win_at(id); if (w) zlx_input_unmark(w); }
int32_t zui_lx_win_ask_close(uint64_t id) { zlx_win *w = win_at(id); if (!w) return WIN_FAILED; zlx_ask_close(w); return WIN_OK; }
void zui_lx_win_automation(uint64_t id, uint32_t on) { zlx_win *w = win_at(id); if (w) w->scripted = on != 0u; }
uint64_t zui_lx_display(void) { return (uint64_t)(uintptr_t)zlx.display; }

// `cmd` as the menu knows it: 1 minimize, 2 zoom, 3 full screen. `on`: 0 goes back from it, which a client of Wayland cannot do for 1.
int32_t zui_lx_win_command(uint64_t id, uint32_t cmd, uint32_t on) {
    zlx_win *w = any_at(id);
    if (!w) return WIN_FAILED;
    switch (cmd) {
        case 1u: if (!on) return WIN_UNAVAILABLE; REQ(w->toplevel, xdg_toplevel_set_minimized); break;
        case 2u: REQ(w->toplevel, on ? xdg_toplevel_set_maximized : xdg_toplevel_unset_maximized); break;
        case 3u: if (on) REQ(w->toplevel, xdg_toplevel_set_fullscreen, NULL); else REQ(w->toplevel, xdg_toplevel_unset_fullscreen); break;
        default: return WIN_UNAVAILABLE;
    }
    return WIN_OK;
}

int32_t zui_lx_win_synth(uint64_t id, const uint32_t *words, size_t words_len, const float *at, size_t at_len, const char *chars, size_t chars_len) {
    zlx_win *w = win_at(id);
    if (!w || words_len != 5u || at_len != 2u) return WIN_FAILED;
    if (!w->scripted) return WIN_UNAVAILABLE;
    zlx_synth s = { .kind = words[0], .button = words[1], .modifiers = words[2], .keycode = words[3], .x = at[0], .y = at[1], .repeat = words[4] };
    memcpy(s.chars, chars, chars_len < sizeof s.chars - 1u ? chars_len : sizeof s.chars - 1u);
    return zlx_input_synth(w, &s) == ZH_OK ? WIN_OK : WIN_FAILED;
}

// ---- Loop ----

typedef struct loop_calls {
    void *user;
    int (*on_ready)(void *user);
    void (*on_stopped)(void *user);
    void (*on_wake)(void *user);
    int (*on_trigger)(void *user, uint32_t reason, uint32_t arg);
} loop_calls;

enum { SLOTS = 64 };
typedef struct watch { bool used, armed, ready, own; int fd; short events; } watch;
static struct { bool on, stopping, signals; loop_calls calls; uint64_t deadline; uint32_t wake_runs; } g_loop;
static watch g_watch[SLOTS];
static atomic_uint g_wakes, g_off_main;
static atomic_bool g_running;

int32_t zui_lx_loop_begin(uint64_t user, uint64_t on_ready, uint64_t on_stopped, uint64_t on_wake, uint64_t on_trigger, uint32_t signals, uint32_t deadline_ms) {
    if (!on_main()) { atomic_fetch_add(&g_off_main, 1u); return LOOP_NOT_MAIN; }
    if (g_loop.on) return LOOP_RUNNING;
    if (!zlx_connect()) return LOOP_UNAVAILABLE;
    memset(&g_loop, 0, sizeof g_loop);
    g_loop.on = true;
    g_loop.calls = (loop_calls){ (void *)(uintptr_t)user, (int (*)(void *))(uintptr_t)on_ready, (void (*)(void *))(uintptr_t)on_stopped,
                                 (void (*)(void *))(uintptr_t)on_wake, (int (*)(void *, uint32_t, uint32_t))(uintptr_t)on_trigger };
    if (deadline_ms) g_loop.deadline = zlx_now() + (uint64_t)deadline_ms * 1000000ull;
    atomic_store(&g_wakes, 0u);
    atomic_store(&g_off_main, 0u);
    atomic_store(&g_running, true);
    g_loop.signals = signals != 0u;
    if (g_loop.signals) zlx_signals(true);
    if (g_loop.calls.on_ready) g_loop.calls.on_ready(g_loop.calls.user);
    return LOOP_OK;
}

static void trigger(uint32_t reason) {
    // Without anybody to ask, a signal and the end of the time both end the loop.
    if (!g_loop.calls.on_trigger || g_loop.calls.on_trigger(g_loop.calls.user, reason, 0u)) g_loop.stopping = true;
}

// What the input method has to know of the field the caret stands in.
static void tell_editor(void) {
    zlx_win *w = zlx.keys;
    if (!w || w->hosted) return;
    zlx_rect r = { 0 };
    uint32_t al, an;
    bool on = w->calls->text_state(w->calls->user) != 0u;
    if (on) w->calls->text_rect(w->calls->user, 0u, 0u, &r, &al, &an);
    zlx_input_editor(w, &(zlx_editor){ .on = on, .multiline = true, .caret = { r.x, r.y, r.w, r.h } });
}

int32_t zlx_turn_watching(uint32_t timeout_ms) {
    struct pollfd fds[SLOTS];
    uint32_t slot_of[SLOTS], n = 0;
    for (uint32_t i = 0; i < SLOTS; i++) {
        if (!g_watch[i].used || !g_watch[i].armed || g_watch[i].ready) continue;
        fds[n] = (struct pollfd){ .fd = g_watch[i].fd, .events = g_watch[i].events };
        slot_of[n++] = i;
    }
    int32_t turn = zlx_turn(timeout_ms, fds, n);
    if (turn == ZLX_TURN_LOST) return turn;
    for (uint32_t i = 0; i < n; i++) {
        if (!fds[i].revents) continue;
        g_watch[slot_of[i]].ready = true;
        g_watch[slot_of[i]].armed = false;
    }
    return turn;
}

int32_t zui_lx_loop_step(uint32_t timeout_ms, uint32_t *out_events, uint32_t *out_woke) {
    *out_events = *out_woke = 0u;
    if (!on_main()) return LOOP_NOT_MAIN;
    if (!g_loop.on) return LOOP_UNAVAILABLE;
    if (g_loop.stopping) return LOOP_STOPPING;
    tell_editor();
    if (g_loop.deadline) {
        uint64_t now = zlx_now(), left = g_loop.deadline > now ? (g_loop.deadline - now + 999999ull) / 1000000ull : 0u;
        if (left < timeout_ms) timeout_ms = (uint32_t)left;
    }
    int32_t turn = zlx_turn_watching(timeout_ms);
    if (turn == ZLX_TURN_LOST) { g_loop.stopping = true; return LOOP_FAILED; }
    if (zui_lx_watch_ready()) *out_woke = 1u;
    *out_events = (turn & ZLX_TURN_INPUT) != 0;
    if (turn & ZLX_TURN_WOKEN) {
        *out_woke = 1u;
        g_loop.wake_runs++;
        if (g_loop.calls.on_wake) g_loop.calls.on_wake(g_loop.calls.user);
    }
    if (turn & ZLX_TURN_SIGNAL) trigger(REASON_SIGNAL);
    if (g_loop.deadline && zlx_now() >= g_loop.deadline) { g_loop.deadline = 0u; trigger(REASON_DEADLINE); }
    return g_loop.stopping ? LOOP_STOPPING : LOOP_OK;
}

static void forget(watch *w) {
    if (w->own && w->fd >= 0) close(w->fd);
    *w = (watch){ .fd = -1 };
}

int32_t zui_lx_loop_end(uint32_t *out, size_t len) {
    if (!on_main()) return LOOP_NOT_MAIN;
    if (!g_loop.on) return LOOP_UNAVAILABLE;
    if (g_loop.calls.on_stopped) g_loop.calls.on_stopped(g_loop.calls.user);
    for (uint32_t i = 0; i < SLOTS; i++) if (g_watch[i].used) forget(&g_watch[i]);
    if (len >= 3u) { out[0] = atomic_load(&g_wakes); out[1] = g_loop.wake_runs; out[2] = atomic_load(&g_off_main); }
    g_loop.on = false;
    atomic_store(&g_running, false);
    if (g_loop.signals) zlx_signals(false);
    zlx_disconnect();
    return LOOP_OK;
}

// From any thread. -1 when no loop is there to wake.
int32_t zui_lx_wake(void) {
    if (!atomic_load(&g_running)) return -1;
    atomic_fetch_add(&g_wakes, 1u);
    zlx_wake();
    return 0;
}

static int32_t put_watch(uint32_t slot, watch w) {
    int32_t rc = !zlx.display ? WATCH_NO_LOOP : slot >= SLOTS || w.fd < 0 ? WATCH_BAD_TARGET : g_watch[slot].used ? WATCH_BUSY : WATCH_OK;
    if (rc != WATCH_OK) { if (w.own && w.fd >= 0) close(w.fd); return rc; }
    g_watch[slot] = w;
    return WATCH_OK;
}

int32_t zui_lx_watch_fd(uint32_t slot, int32_t fd, uint32_t want_write) {
    return put_watch(slot, (watch){ .used = true, .armed = true, .fd = fd, .events = want_write ? POLLOUT : POLLIN });
}

// Ready when the process has ended.
int32_t zui_lx_watch_proc(uint32_t slot, int32_t pid) {
    int fd = pid > 0 ? (int)syscall(SYS_pidfd_open, pid, 0u) : -1;
    return put_watch(slot, (watch){ .used = true, .armed = true, .own = true, .fd = fd, .events = POLLIN });
}

// A watch tells once; this makes it tell again.
int32_t zui_lx_watch_arm(uint32_t slot) {
    if (slot >= SLOTS || !g_watch[slot].used) return WATCH_NOT_WATCHING;
    g_watch[slot].armed = true;
    return WATCH_OK;
}

int32_t zui_lx_watch_take(uint32_t slot) {
    if (slot >= SLOTS || !g_watch[slot].ready) return 0;
    g_watch[slot].ready = false;
    return 1;
}

int32_t zui_lx_watch_cancel(uint32_t slot) {
    if (slot >= SLOTS || !g_watch[slot].used) return WATCH_NOT_WATCHING;
    forget(&g_watch[slot]);
    return WATCH_OK;
}

uint64_t zui_lx_watch_ready(void) {
    uint64_t mask = 0;
    for (uint32_t i = 0; i < SLOTS; i++) if (g_watch[i].ready) mask |= 1ull << i;
    return mask;
}

// ---- Clipboards ----

enum { BOARD_NONE = 0, BOARD_SYSTEM = 1, BOARD_FAILED = -1, BOARD_TOO_LARGE = -2 };
typedef struct own_board { char *text; size_t len; int64_t changes; } own_board;   // one that only this app sees
static int64_t g_changes;

// 1 is the clipboard of the desktop, any other handle a board of the app's own. 0: there is none.
uint64_t zui_lx_board_open(uint32_t own) {
    if (own) return (uint64_t)(uintptr_t)calloc(1u, sizeof(own_board));
    return zlx.display && zlx_input_has_board() ? BOARD_SYSTEM : BOARD_NONE;
}

void zui_lx_board_close(uint64_t board) {
    if (board == BOARD_NONE || board == BOARD_SYSTEM) return;
    own_board *b = (own_board *)(uintptr_t)board;
    free(b->text);
    free(b);
}

int64_t zui_lx_board_write(uint64_t board, const char *text, size_t len) {
    if (board == BOARD_NONE) return BOARD_FAILED;
    if (board == BOARD_SYSTEM) return zlx_input_copy(text, len) == ZH_OK ? ++g_changes : BOARD_FAILED;
    own_board *b = (own_board *)(uintptr_t)board;
    char *mine = malloc(len + 1u);
    if (!mine) return BOARD_FAILED;
    memcpy(mine, text, len);
    free(b->text);
    b->text = mine;
    b->len = len;
    return ++b->changes;
}

// Reads the board: its text (`kind` 0), its files as items of a drop (1) or its picture as PNG (2). How many bytes there are; `taken` is to be handed to
// `zui_lx_board_take`, which copies them and frees them. 0 when there is no such thing.
uint64_t zui_lx_board_read(uint64_t board, uint32_t kind, uint64_t *taken) {
    size_t len = 0;
    char *body = NULL;
    if (board == BOARD_SYSTEM) body = zlx.display ? zlx_input_board((int)kind, &len) : NULL;
    else if (board != BOARD_NONE && kind == 0u) {
        const own_board *b = (const own_board *)(uintptr_t)board;
        if (b->text && (body = malloc(b->len + 1u))) { memcpy(body, b->text, b->len); len = b->len; }
    }
    *taken = (uint64_t)(uintptr_t)body;
    return len;
}

void zui_lx_board_take(uint64_t taken, uint8_t *out, size_t len) {
    char *body = (char *)(uintptr_t)taken;
    if (!body) return;
    if (len) memcpy(out, body, len);
    free(body);
}
#endif
