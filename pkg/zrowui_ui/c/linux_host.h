// What the parts of the Linux host share: host_linux.c has the window and the loop, linux_input.c the keyboard, the pointer and the clipboard,
// linux_frame.c the frame around a window where the desktop draws none, linux_desktop.c the settings of the desktop and its folders.
//
// Nothing of Wayland is linked: a program for Linux starts on a machine without it, and builds on one without its headers.
#ifndef ZROWUI_LINUX_HOST_H
#define ZROWUI_LINUX_HOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wl_tables.h"

struct wl_array { size_t size, alloc; void *data; };
union wl_argument { int32_t i; uint32_t u; int32_t f; const char *s; void *o; uint32_t n; struct wl_array *a; int32_t h; };
typedef int (*zlx_dispatcher)(const void *kind, void *target, uint32_t opcode, const struct wl_message *msg, union wl_argument *args);

// Of libwayland-client.so.0
#define ZLX_WL(X) \
    X(void *, wl_display_connect, (const char *name)) \
    X(void, wl_display_disconnect, (void *d)) \
    X(int, wl_display_get_fd, (void *d)) \
    X(int, wl_display_get_error, (void *d)) \
    X(uint32_t, wl_display_get_protocol_error, (void *d, const struct wl_interface **iface, uint32_t *id)) \
    X(int, wl_display_roundtrip, (void *d)) \
    X(int, wl_display_flush, (void *d)) \
    X(int, wl_display_prepare_read, (void *d)) \
    X(int, wl_display_read_events, (void *d)) \
    X(void, wl_display_cancel_read, (void *d)) \
    X(int, wl_display_dispatch, (void *d)) \
    X(int, wl_display_dispatch_pending, (void *d)) \
    X(void, wl_proxy_marshal, (void *p, uint32_t opcode, ...)) \
    X(void *, wl_proxy_marshal_constructor, (void *p, uint32_t opcode, const struct wl_interface *iface, ...)) \
    X(void *, wl_proxy_marshal_constructor_versioned, (void *p, uint32_t opcode, const struct wl_interface *iface, uint32_t version, ...)) \
    X(int, wl_proxy_add_dispatcher, (void *p, zlx_dispatcher fn, const void *kind, void *data)) \
    X(uint32_t, wl_proxy_get_version, (void *p)) \
    X(void, wl_proxy_destroy, (void *p))

#define ZLX_FIELD(ret, name, args) ret (*name) args;
typedef struct zlx_wl_fns { ZLX_WL(ZLX_FIELD) } zlx_wl_fns;
extern zlx_wl_fns zlx_wl;
#define WL(name) zlx_wl.name
#define REQ(p, ...) WL(wl_proxy_marshal)((p), __VA_ARGS__)
#define NEW(p, op, iface, ...) WL(wl_proxy_marshal_constructor)((p), (op), &zlx_##iface, __VA_ARGS__)

// Fills a table of functions from a library, `false` when one is missing.
typedef struct zlx_symbol { const char *name; void **at; } zlx_symbol;
bool zlx_load(const char *library, const zlx_symbol *symbols, size_t n);

// The first slots of `zw_host` (pkg/platform_macos/c/window_abi.h), the callbacks of ui_host_shim.c: what is called here.
struct in_event;
struct in_wheel;
struct key_platform;
typedef struct zlx_rect { float x, y, w, h; } zlx_rect;
typedef struct zlx_calls {
    void *user;
    void (*on_frame)(void *user);
    void (*on_resize)(void *user, uint32_t w_px, uint32_t h_px, float scale, int live);
    void (*on_close)(void *user);
    void (*on_visibility)(void *user);
    void (*on_input)(void *user, const struct in_event *e);
    void (*on_wheel)(void *user, const struct in_wheel *e);
    void (*on_state)(void *user);
    uint32_t (*text_state)(void *user);
    void *slots_9_14[6];
    int (*text_insert)(void *user, const char *utf8, uint32_t bytes, uint32_t rloc, uint32_t rlen);
    int (*text_mark)(void *user, const char *utf8, uint32_t bytes, uint32_t sloc, uint32_t slen, uint32_t rloc, uint32_t rlen);
    void (*text_unmark)(void *user);
    int (*text_rect)(void *user, uint32_t loc, uint32_t len, zlx_rect *rect, uint32_t *al, uint32_t *an);
    void *slots_19_23[5];
    uint32_t (*drop_update)(void *user, float x, float y, uint32_t kinds);
    void (*drop_leave)(void *user);
    uint32_t (*drop_perform)(void *user, float x, float y, uint32_t kinds, uint32_t count, const uint8_t *items, uint32_t len);
    uint32_t (*key_route)(void *user, uint32_t phase, struct in_event *e, const struct key_platform *p, const void *host);
} zlx_calls;
_Static_assert(offsetof(zlx_calls, text_insert) == 15u * sizeof(void *) && offsetof(zlx_calls, drop_update) == 24u * sizeof(void *) &&
               offsetof(zlx_calls, key_route) == 27u * sizeof(void *), "the slots of zw_host");

// One of the four surfaces of the frame that is drawn here.
enum { ZLX_PIECES = 4 };
typedef struct zlx_piece { void *surface, *sub, *viewport; int32_t x, y, w, h; bool shown; } zlx_piece;

// The text field with the caret, which the input method has to know.
typedef struct zlx_editor { bool on, secure, multiline; float caret[4]; } zlx_editor;

typedef struct zlx_win {
    uint32_t generation;        // of the slot; 0 while no window was in it
    bool used;
    uint32_t hosted;            // its number in the host contract: zh_* hears of its size and its life. 0 is another one, which calls `calls`
    const zlx_calls *calls;     // who gets the input
    void *surface, *viewport, *fraction, *xdg_surface, *toplevel, *decoration;
    void *frame_done;           // asked for, not answered
    bool frames;                // the app wants to hear of the next frame
    uint32_t w, h;              // of the content, in points
    uint32_t min_w, min_h, max_w, max_h;  // the least size is never 0; 0 is no largest one
    char *title;
    float scale, said_scale;    // said by the compositor, 0 when it said nothing
    bool configured, mapped, own_frame, titlebar, maximized, fullscreen, tiled, active, suspended;
    uint32_t want_w, want_h, float_w, float_h;
    bool new_max, new_full, new_tiled, new_active, new_suspended;
    uint32_t outputs;           // the displays it is on, a bit each
    uint32_t bg;                // 0xBBGGRR
    int cursor;
    zlx_piece pieces[ZLX_PIECES];
    float corner_r;             // lower corner radius in physical pixels when we draw the frame; 0 leaves corners square
    bool recut_pending;         // true after corner shape changed until the next frame buffer is presented
    uint32_t hover;
    bool scripted;              // takes events that a test makes up
    zlx_editor editor;
} zlx_win;
enum { ZLX_WINDOWS = 16 };
extern zlx_win zlx_wins[ZLX_WINDOWS];

// The connection, which all windows share.
typedef struct zlx_state {
    void *display, *registry, *compositor, *subcompositor, *shm, *seat, *wm, *viewporter, *fractions, *decorations, *cursor_shapes, *texts, *data_devices, *activation;
    uint32_t serial;            // of the last press, for what the compositor lets only a person do
    uint32_t press_serial;      // of the last press of a button
    zlx_win *pointer_win;       // the window under the pointer, with its frame
    void *pointer_on;           // the surface of it
    uint32_t pointer_serial;
    zlx_win *keys;              // the window that has the keyboard
} zlx_state;
extern zlx_state zlx;

uint64_t zlx_now(void);
void zlx_wake(void);
void zlx_listen(void *proxy, zlx_dispatcher fn);
void zlx_listen_for(void *proxy, zlx_dispatcher fn, zlx_win *w);  // `kind` of the dispatcher is the window
void zlx_drop(void **proxy, int32_t destroy_opcode);  // -1: it has no request for it
int zlx_memory(size_t size, void **map);              // a file in memory that a compositor can map

// ---- host_linux.c: the connection, its windows, and one turn of the loop ----
bool zlx_connect(void);                               // counted; says on stderr why not
void zlx_disconnect(void);
typedef struct zlx_wish { const char *title; uint32_t w, h, min_w, min_h, max_w, max_h, bg; bool maximized, fullscreen, titlebar; } zlx_wish;
zlx_win *zlx_open(const zlx_calls *calls, uint32_t hosted, const zlx_wish *wish);  // waits until the compositor has said a size; NULL says why on stderr
void zlx_destroy(zlx_win *w);
zlx_win *zlx_win_of(void *surface);                   // also for a surface of its frame
void zlx_put_size(zlx_win *w);
void zlx_ask_close(zlx_win *w);
void zlx_limits(zlx_win *w, uint32_t min_w, uint32_t min_h, uint32_t max_w, uint32_t max_h);  // 0 is no limit
void zlx_name(zlx_win *w, const char *title);
bool zlx_hide(zlx_win *w);
void zlx_raise(zlx_win *w);                           // before the others, with the keys, if the compositor lets it
uint32_t zlx_display_of(const zlx_win *w);            // the id of the first display it is on, 0 for none
uint32_t zlx_pixels(const zlx_win *w, uint32_t points);
uint64_t zlx_id_of(const zlx_win *w);                 // linux_windows.c: what `zui_lx_win_*` know it by, never 0
struct pollfd;
enum { ZLX_TURN_LOST = -1, ZLX_TURN_INPUT = 1, ZLX_TURN_WOKEN = 2, ZLX_TURN_SIGNAL = 4 };
// Sleeps until something comes, for `timeout_ms` at most, and hands it on. `more` are descriptors of the caller, looked at with the rest.
int32_t zlx_turn(uint32_t timeout_ms, struct pollfd *more, uint32_t count);
// linux_windows.c: `zlx_turn` with the watches, for the loop of the host and that of `desktop_*`.
int32_t zlx_turn_watching(uint32_t timeout_ms);
int32_t zui_lx_watch_fd(uint32_t slot, int32_t fd, uint32_t want_write);
int32_t zui_lx_watch_proc(uint32_t slot, int32_t pid);
int32_t zui_lx_watch_take(uint32_t slot);
int32_t zui_lx_watch_cancel(uint32_t slot);
uint64_t zui_lx_watch_ready(void);
void zlx_signals(bool on);                            // SIGINT and SIGTERM end the turn; counted
typedef struct zlx_display { uint32_t id; float x, y, w, h, scale; } zlx_display;
uint32_t zlx_displays(zlx_display *out, uint32_t cap);

// ---- linux_frame.c ----
enum { ZLX_BAR = 36, ZLX_MARGIN = 14 };
enum { ZLX_HIT_NONE = 0, ZLX_HIT_MOVE = 16, ZLX_HIT_MIN = 17, ZLX_HIT_MAX = 18, ZLX_HIT_CLOSE = 19 };  // 1..10 are the edges of xdg_toplevel.resize
uint32_t zlx_frame_bar(const zlx_win *w);             // points the bar takes now
void zlx_frame_put(zlx_win *w);                       // after a change of the size, the scale or the state; shown with the next commit
float zlx_frame_corner_radius(const zlx_win *w);      // lower corner radius in physical pixels; 0 when square
uint32_t zlx_corner_inset(float radius_px, uint32_t row, uint32_t max_n);  // pixels to leave out on each side of bottom `row`
void zlx_frame_colour(zlx_win *w, uint32_t bg);
uint32_t zlx_frame_hit(const zlx_win *w, void *surface, float x, float y);
void zlx_frame_hover(zlx_win *w, uint32_t hit);
void zlx_frame_close(zlx_win *w);

// ---- linux_input.c ----
void zlx_input_seat(uint32_t capabilities);
void zlx_input_ready(void);                           // all globals are known
void zlx_input_cursor(zlx_win *w, int kind);
void zlx_input_gone(const zlx_win *w);                // the window goes away
void zlx_input_editor(zlx_win *w, const zlx_editor *e);
uint32_t zlx_input_timers(uint64_t now);              // runs what is due; ms until the next
int zlx_input_fds(int *fds, int cap);                 // pipes a paste is read from
void zlx_input_readable(int fd);
int32_t zlx_input_copy(const char *text, size_t len);
int32_t zlx_input_paste(uint64_t id);
bool zlx_input_has_board(void);
char *zlx_input_board(int kind, size_t *len);         // waits for the application that has it
char *zlx_input_files(const char *list, size_t len, size_t *out_len, uint32_t *count);
uint32_t zlx_input_carry(zlx_win *w);                 // moves the window with the last press
void zlx_input_unmark(const zlx_win *w);
typedef struct zlx_synth { uint32_t kind, button, modifiers, keycode; float x, y; uint32_t repeat; char chars[20]; } zlx_synth;  // zw_synth
int32_t zlx_input_synth(zlx_win *w, const zlx_synth *s);
void zlx_input_close(void);

// ---- linux_desktop.c ----
typedef struct zlx_look { bool dark, contrast, still; float text; } zlx_look;
void zlx_desktop_start(void);
bool zlx_desktop_wait(uint32_t ms);                   // for the first answer
zlx_look zlx_desktop_look(void);
int32_t zlx_desktop_ask(uint64_t id, const char *json, size_t len);
// What the app calls itself (`zh_set_app_id`), or the file name of the program.
void zlx_app_id(char *out, size_t cap);
int32_t zlx_desktop_info(uint32_t what, char *out, size_t cap);

#endif
