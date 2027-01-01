#define _GNU_SOURCE
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <time.h>
#include <math.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <linux/input-event-codes.h>

#include <xf86drm.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "presentation-time-client-protocol.h"
#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "tearing-control-v1-client-protocol.h"
#include "linux-drm-syncobj-v1-client-protocol.h"

#include "wl_presenter.h"

#define QR_EV_QUEUE_CAP 256
#define QR_MAX_BUF_CACHE 16
#define QR_MAX_HELD_KEYS 16

typedef struct {
    struct wl_buffer *buf;
    int               fd;
    uint32_t          w, h, drm_format;
    uint64_t          mod;
    bool              busy;
    uint32_t          generation;
    // Explicit sync release timeline (wp_linux_drm_syncobj_v1)
    uint32_t                              rel_syncobj;
    struct wp_linux_drm_syncobj_timeline_v1 *rel_timeline;
    uint64_t                              rel_point;
} CachedBuffer;

static void buffer_release(void *data, struct wl_buffer *buffer) {
    CachedBuffer *cb = data;
    if (buffer == cb->buf) cb->busy = false;
}
static void shm_release(void *data, struct wl_buffer *buffer) {
    (void)buffer;
    *(bool *)data = false;
}
static const struct wl_buffer_listener shm_listener = { .release = shm_release };
static const struct wl_buffer_listener buffer_listener = { .release = buffer_release };

typedef struct {
    uint16_t scancode;
    bool     extended;
    uint32_t linux_key;
} HeldKey;

struct QrWlPresenter {
    struct wl_display    *display;
    struct wl_registry   *registry;
    struct wl_compositor *compositor;
    struct wl_subcompositor *subcompositor;
    struct wl_shm        *shm;
    struct wl_seat       *seat;
    struct wl_pointer    *pointer;
    struct wl_keyboard   *keyboard;
    struct xdg_wm_base   *xdg_wm_base;
    struct zwp_linux_dmabuf_v1 *dmabuf;
    struct wp_viewporter *viewporter;
    struct zwp_keyboard_shortcuts_inhibit_manager_v1 *shortcuts_mgr;
    struct zwp_keyboard_shortcuts_inhibitor_v1       *shortcuts_inh;
    struct zwp_relative_pointer_manager_v1           *rel_ptr_mgr;
    struct zwp_relative_pointer_v1                   *rel_ptr;
    struct zwp_pointer_constraints_v1                *ptr_constraints;
    struct zwp_confined_pointer_v1                   *confined_ptr;
    struct zwp_locked_pointer_v1                     *locked_ptr;
    struct wp_tearing_control_manager_v1             *tearing_mgr;
    struct wp_tearing_control_v1                     *tearing_ctrl;
    struct wp_linux_drm_syncobj_manager_v1           *syncobj_mgr;
    struct wp_linux_drm_syncobj_surface_v1           *syncobj_surface;
    struct wp_linux_drm_syncobj_timeline_v1          *acq_timeline;
    int                                               sync_drm_fd;
    uint32_t                                          acq_syncobj;
    uint32_t                                          tmp_syncobj;
    uint64_t                                          acq_point;
    bool                                              explicit_sync;

    struct wl_surface    *surface;
    struct wp_viewport   *viewport;
    uint32_t viewport_src_w, viewport_src_h, viewport_dst_w, viewport_dst_h;
    struct xdg_surface   *xdg_surface;
    struct xdg_toplevel  *xdg_toplevel;

    // Hardware cursor plane surface (wl_pointer_set_cursor: 0ms latency, preserves Direct Scanout!)
    struct wl_surface    *cur_surface;
    struct wl_shm_pool   *cur_shm_pool;
    struct wl_buffer     *cur_buf[2];
    uint8_t              *cur_shm_data;
    int                   cur_shm_fd;
    uint32_t              cur_buf_idx;
    uint16_t              cur_w, cur_h, cur_hot_x, cur_hot_y;
    uint64_t              cur_shape_hash;
    bool                  cur_busy[2];
    bool                  ptr_inside;

    // Zero-3D-GPU Performance HUD subsurface (Ctrl+Alt+O; detached when OFF for Direct Scanout)
    struct wl_surface    *hud_surface;
    struct wl_subsurface *hud_subsurface;
    struct wl_shm_pool   *hud_shm_pool;
    struct wl_buffer     *hud_buf[2];
    uint8_t              *hud_shm_data;
    int                   hud_shm_fd;
    uint32_t              hud_buf_idx;
    bool                  hud_busy[2];
    bool                  hud_visible;

    uint32_t win_w;
    uint32_t win_h;
    uint32_t opaque_w;
    uint32_t opaque_h;
    bool     configured;
    bool     fullscreen;
    bool     closed;

    // Input capture state:
    // - mouse_captured: Desktop capture (confine_pointer + 0ms HW cursor + MOUSE_ABS + kbd inhibit)
    // - mouse_rel_locked: FPS/3D relative lock (lock_pointer + relative_pointer + hidden cursor + MOUSE_REL)
    bool     mouse_captured;
    bool     mouse_rel_locked; // requested persistent constraint
    bool     lock_active; // confirmed by compositor
    bool     manual_rel_lock;
    bool     remote_rel_lock;
    bool     pending_mouse_capture;
    bool     kbd_captured;
    uint32_t ptr_enter_serial;
    int32_t  last_abs_x;
    int32_t  last_abs_y;
    bool     has_last_abs;
    double   rel_acc_x;
    double   rel_acc_y;
    double   wheel_acc_x;
    double   wheel_acc_y;
    bool     has_value120_y;
    bool     has_value120_x;

    // Modifier tracking for local escape chords (Ctrl+Alt+G / F / Q)
    bool     mod_ctrl;
    bool     mod_alt;

    // Held keys tracker (prevents stuck keys on focus loss / capture toggle / quit)
    HeldKey  held_keys[QR_MAX_HELD_KEYS];
    uint32_t held_count;

    // Event-driven key repeat state (follows Wayland wl_keyboard.repeat_info)
    int32_t  repeat_rate;       // keys/sec (0 = disabled)
    int32_t  repeat_delay_ms;   // initial delay in ms
    bool     repeat_active;
    uint32_t repeat_linux_key;
    uint16_t repeat_scancode;
    bool     repeat_extended;
    uint64_t repeat_next_us;

    CachedBuffer buf_cache[QR_MAX_BUF_CACHE];

    QrWlEvent ev_q[QR_EV_QUEUE_CAP];
    uint32_t  ev_head;
    uint32_t  ev_tail;
};

static void push_ev(QrWlPresenter *p, QrWlEvent ev) {
    // Coalesce only adjacent motion, never across a key or button edge.
    if (p->ev_head != p->ev_tail) {
        QrWlEvent *prev = &p->ev_q[(p->ev_head + QR_EV_QUEUE_CAP - 1) % QR_EV_QUEUE_CAP];
        if (prev->type == ev.type) {
            if (ev.type == QR_WL_EV_MOUSE_ABS) { *prev = ev; return; }
            if (ev.type == QR_WL_EV_MOUSE_REL || ev.type == QR_WL_EV_MOUSE_WHEEL) {
                int32_t x, y;
                if (!__builtin_add_overflow(prev->x, ev.x, &x) && !__builtin_add_overflow(prev->y, ev.y, &y)) {
                    prev->x = x;
                    prev->y = y;
                    return;
                }
            }
        }
    }
    uint32_t next = (p->ev_head + 1) % QR_EV_QUEUE_CAP;
    if (next == p->ev_tail) return;
    p->ev_q[p->ev_head] = ev;
    p->ev_head = next;
}

static bool is_modifier_key(uint32_t key) {
    switch (key) {
        case KEY_LEFTCTRL: case KEY_RIGHTCTRL:
        case KEY_LEFTALT:  case KEY_RIGHTALT:
        case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT:
        case KEY_LEFTMETA: case KEY_RIGHTMETA:
        case KEY_CAPSLOCK: case KEY_NUMLOCK: case KEY_SCROLLLOCK:
            return true;
        default:
            return false;
    }
}

static void release_all_held_keys(QrWlPresenter *p) {
    p->repeat_active = false;
    for (uint32_t i = 0; i < p->held_count; i++) {
        push_ev(p, (QrWlEvent){
            .type  = QR_WL_EV_KEY,
            .code  = p->held_keys[i].scancode,
            .flags = (uint8_t)(p->held_keys[i].extended ? 1 : 0), // down=0
        });
    }
    p->held_count = 0;
    p->mod_ctrl = false;
    p->mod_alt  = false;
}

static void track_key_down(QrWlPresenter *p, uint32_t linux_key, uint16_t sc, bool ext) {
    for (uint32_t i = 0; i < p->held_count; i++) {
        if (p->held_keys[i].linux_key == linux_key) return;
    }
    if (p->held_count < QR_MAX_HELD_KEYS) {
        p->held_keys[p->held_count++] = (HeldKey){ .scancode = sc, .extended = ext, .linux_key = linux_key };
    }
}

static void track_key_up(QrWlPresenter *p, uint32_t linux_key) {
    for (uint32_t i = 0; i < p->held_count; i++) {
        if (p->held_keys[i].linux_key == linux_key) {
            p->held_keys[i] = p->held_keys[p->held_count - 1];
            p->held_count--;
            return;
        }
    }
}

static void update_window_title(QrWlPresenter *p) {
    if (!p->xdg_toplevel) return;
    if (p->mouse_rel_locked) {
        xdg_toplevel_set_title(p->xdg_toplevel, "QuickRemote [FPS REL LOCK | Ctrl+Alt+R desktop | Ctrl+Alt+G release | Ctrl+Alt+Q quit]");
    } else if (p->mouse_captured) {
        xdg_toplevel_set_title(p->xdg_toplevel, "QuickRemote [CAPTURED 0ms HW CURSOR | Ctrl+Alt+G release | Ctrl+Alt+R FPS | Ctrl+Alt+Q quit]");
    } else if (p->kbd_captured) {
        xdg_toplevel_set_title(p->xdg_toplevel, "QuickRemote [KBD CAPTURED | Ctrl+Alt+G capture | Ctrl+Alt+R FPS | Ctrl+Alt+Q quit]");
    } else {
        xdg_toplevel_set_title(p->xdg_toplevel, "QuickRemote [Ctrl+Alt+G capture | Ctrl+Alt+R FPS | Ctrl+Alt+F fullscreen | Ctrl+Alt+Q quit]");
    }
}

static void apply_hw_cursor(QrWlPresenter *p);

// Relative pointer listener (active ONLY during FPS/3D relative lock mode)
static void on_rel_ptr_motion(
    void *data,
    struct zwp_relative_pointer_v1 *rp,
    uint32_t utime_hi,
    uint32_t utime_lo,
    wl_fixed_t dx,
    wl_fixed_t dy,
    wl_fixed_t dx_unaccel,
    wl_fixed_t dy_unaccel
) {
    (void)rp; (void)utime_hi; (void)utime_lo; (void)dx; (void)dy;
    QrWlPresenter *p = (QrWlPresenter *)data;
    if (!p->lock_active || rp != p->rel_ptr) return;

    p->rel_acc_x += wl_fixed_to_double(dx_unaccel);
    p->rel_acc_y += wl_fixed_to_double(dy_unaccel);
    int32_t ix = (int32_t)trunc(p->rel_acc_x);
    int32_t iy = (int32_t)trunc(p->rel_acc_y);
    if (ix != 0 || iy != 0) {
        p->rel_acc_x -= (double)ix;
        p->rel_acc_y -= (double)iy;
        push_ev(p, (QrWlEvent){ .type = QR_WL_EV_MOUSE_REL, .x = ix, .y = iy });
    }
}
static const struct zwp_relative_pointer_v1_listener rel_ptr_listener = {
    .relative_motion = on_rel_ptr_motion,
};

static void on_confined_ptr_confined(void *d, struct zwp_confined_pointer_v1 *cp) { (void)d; (void)cp; }
static void on_confined_ptr_unconfined(void *d, struct zwp_confined_pointer_v1 *cp) { (void)d; (void)cp; }
static const struct zwp_confined_pointer_v1_listener confined_ptr_listener = {
    .confined   = on_confined_ptr_confined,
    .unconfined = on_confined_ptr_unconfined,
};

static void on_locked_ptr_locked(void *d, struct zwp_locked_pointer_v1 *lp) {
    QrWlPresenter *p = d;
    if (p->locked_ptr == lp) p->lock_active = true;
}
static void on_locked_ptr_unlocked(void *d, struct zwp_locked_pointer_v1 *lp) {
    QrWlPresenter *p = d;
    if (p->locked_ptr != lp) return;
    p->lock_active = false;
    p->rel_acc_x = p->rel_acc_y = 0;
}
static const struct zwp_locked_pointer_v1_listener locked_ptr_listener = {
    .locked   = on_locked_ptr_locked,
    .unlocked = on_locked_ptr_unlocked,
};

static void set_kbd_capture(QrWlPresenter *p, bool enable) {
    if (enable) {
        if (!p->shortcuts_inh && p->shortcuts_mgr && p->surface && p->seat) {
            p->shortcuts_inh = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(
                p->shortcuts_mgr, p->surface, p->seat
            );
            p->kbd_captured = (p->shortcuts_inh != NULL);
        }
    } else {
        if (p->shortcuts_inh) {
            zwp_keyboard_shortcuts_inhibitor_v1_destroy(p->shortcuts_inh);
            p->shortcuts_inh = NULL;
        }
        p->kbd_captured = false;
    }
}

static void apply_hw_cursor(QrWlPresenter *p) {
    if (!p->pointer || !p->ptr_inside) return;
    if (p->mouse_rel_locked) {
        wl_pointer_set_cursor(p->pointer, p->ptr_enter_serial, NULL, 0, 0);
    } else if (p->cur_surface && p->cur_buf[p->cur_buf_idx]) {
        p->cur_busy[p->cur_buf_idx] = true;
        wl_surface_attach(p->cur_surface, p->cur_buf[p->cur_buf_idx], 0, 0);
        wl_surface_damage_buffer(p->cur_surface, 0, 0, p->cur_w, p->cur_h);
        wl_surface_commit(p->cur_surface);
        wl_pointer_set_cursor(p->pointer, p->ptr_enter_serial, p->cur_surface, p->cur_hot_x, p->cur_hot_y);
    }
    wl_display_flush(p->display);
}

static void init_default_arrow_cursor(QrWlPresenter *p) {
    // Crisp 12x18 white arrow with black outline until Windows sends its first cursor shape
    static const char *arrow[18] = {
        "X...........",
        "XX..........",
        "X#X.........",
        "X##X........",
        "X###X.......",
        "X####X......",
        "X#####X.....",
        "X######X....",
        "X#######X...",
        "X########X..",
        "X#####XXXXX.",
        "X##X##X.....",
        "X#X.X##X....",
        "XX..X##X....",
        "X....X##X...",
        ".....X##X...",
        "......XX....",
        "............",
    };
    uint8_t bgra[12 * 18 * 4];
    for (int y = 0; y < 18; y++) {
        for (int x = 0; x < 12; x++) {
            uint8_t *px = &bgra[(y * 12 + x) * 4];
            char ch = arrow[y][x];
            if (ch == 'X') { px[0]=0; px[1]=0; px[2]=0; px[3]=255; }
            else if (ch == '#') { px[0]=255; px[1]=255; px[2]=255; px[3]=255; }
            else { px[0]=0; px[1]=0; px[2]=0; px[3]=0; }
        }
    }
    qr_wl_set_remote_cursor_shape(p, 12, 18, 0, 0, bgra, sizeof(bgra));
}

static void clear_pointer_constraints(QrWlPresenter *p) {
    p->lock_active = false;
    p->has_last_abs = false;
    if (p->rel_ptr)      { zwp_relative_pointer_v1_destroy(p->rel_ptr); p->rel_ptr = NULL; }
    if (p->locked_ptr)   { zwp_locked_pointer_v1_destroy(p->locked_ptr); p->locked_ptr = NULL; }
    if (p->confined_ptr) { zwp_confined_pointer_v1_destroy(p->confined_ptr); p->confined_ptr = NULL; }
}

static void set_mouse_capture(QrWlPresenter *p, bool enable, bool rel_fps) {
    if (!enable) {
        clear_pointer_constraints(p);
        p->mouse_captured   = false;
        p->mouse_rel_locked = false;
        set_kbd_capture(p, p->fullscreen);
        fprintf(stderr, "[wayland] Input capture OFF (mouse released)\n");
    } else if (rel_fps) {
        if (!p->ptr_constraints || !p->rel_ptr_mgr || !p->pointer || !p->surface) {
            fprintf(stderr, "[wayland] Relative pointer lock protocols unavailable\n");
            return;
        }
        clear_pointer_constraints(p);
        p->locked_ptr = zwp_pointer_constraints_v1_lock_pointer(
            p->ptr_constraints, p->surface, p->pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT
        );
        if (p->locked_ptr) zwp_locked_pointer_v1_add_listener(p->locked_ptr, &locked_ptr_listener, p);
        p->rel_ptr = zwp_relative_pointer_manager_v1_get_relative_pointer(p->rel_ptr_mgr, p->pointer);
        if (p->rel_ptr) zwp_relative_pointer_v1_add_listener(p->rel_ptr, &rel_ptr_listener, p);
        p->rel_acc_x = 0.0;
        p->rel_acc_y = 0.0;
        p->mouse_captured   = true;
        p->mouse_rel_locked = true;
        set_kbd_capture(p, true);
        fprintf(stderr, "[wayland] FPS relative mouse lock ON (raw unaccelerated deltas)\n");
    } else {
        clear_pointer_constraints(p);
        if (p->ptr_constraints && p->pointer && p->surface) {
            p->confined_ptr = zwp_pointer_constraints_v1_confine_pointer(
                p->ptr_constraints, p->surface, p->pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT
            );
            if (p->confined_ptr) zwp_confined_pointer_v1_add_listener(p->confined_ptr, &confined_ptr_listener, p);
        }
        p->mouse_captured   = true;
        p->mouse_rel_locked = false;
        set_kbd_capture(p, true);
        fprintf(stderr, "[wayland] Desktop capture ON (confined 0ms HW cursor + 1:1 absolute sync)\n");
    }
    update_window_title(p);
    apply_hw_cursor(p);
    wl_display_flush(p->display);
}

// Linux evdev keycode -> Windows Set-1 ScanCode
static uint16_t linux_key_to_win_scancode(uint32_t key, bool *out_extended) {
    *out_extended = false;
    if (key >= 1 && key <= 88) {
        return (uint16_t)key;
    }
    switch (key) {
        case KEY_KPENTER:    *out_extended = true; return 0x1C;
        case KEY_RIGHTCTRL:  *out_extended = true; return 0x1D;
        case KEY_KPSLASH:    *out_extended = true; return 0x35;
        case KEY_SYSRQ:      *out_extended = true; return 0x37;
        case KEY_RIGHTALT:   *out_extended = true; return 0x38;
        case KEY_HOME:       *out_extended = true; return 0x47;
        case KEY_UP:         *out_extended = true; return 0x48;
        case KEY_PAGEUP:     *out_extended = true; return 0x49;
        case KEY_LEFT:       *out_extended = true; return 0x4B;
        case KEY_RIGHT:      *out_extended = true; return 0x4D;
        case KEY_END:        *out_extended = true; return 0x4F;
        case KEY_DOWN:       *out_extended = true; return 0x50;
        case KEY_PAGEDOWN:   *out_extended = true; return 0x51;
        case KEY_INSERT:     *out_extended = true; return 0x52;
        case KEY_DELETE:     *out_extended = true; return 0x53;
        case KEY_LEFTMETA:   *out_extended = true; return 0x5B;
        case KEY_RIGHTMETA:  *out_extended = true; return 0x5C;
        case KEY_COMPOSE:    *out_extended = true; return 0x5D;
        case KEY_YEN:        return 0x7D;
        case KEY_RO:         return 0x73;
        case KEY_MUHENKAN:   return 0x7B;
        case KEY_HENKAN:     return 0x79;
        case KEY_KATAKANAHIRAGANA: return 0x70;
        default:             return 0;
    }
}

// ---------------------------------------------------------------------------
// Wayland Listeners
// ---------------------------------------------------------------------------

static void on_xdg_wm_base_ping(void *data, struct xdg_wm_base *wm, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm, serial);
}
static const struct xdg_wm_base_listener xdg_wm_base_listener = { .ping = on_xdg_wm_base_ping };

static void on_xdg_surface_configure(void *data, struct xdg_surface *s, uint32_t serial) {
    QrWlPresenter *p = (QrWlPresenter *)data;
    xdg_surface_ack_configure(s, serial);
    p->configured = true;
}
static const struct xdg_surface_listener xdg_surface_listener = { .configure = on_xdg_surface_configure };

static void on_xdg_toplevel_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h, struct wl_array *states) {
    (void)tl; (void)states;
    QrWlPresenter *p = (QrWlPresenter *)data;
    if (w > 0 && h > 0) {
        p->win_w = (uint32_t)w;
        p->win_h = (uint32_t)h;
    }
}
static void on_xdg_toplevel_close(void *data, struct xdg_toplevel *tl) {
    (void)tl;
    QrWlPresenter *p = (QrWlPresenter *)data;
    release_all_held_keys(p);
    p->closed = true;
    push_ev(p, (QrWlEvent){ .type = QR_WL_EV_QUIT });
}
static void on_xdg_toplevel_configure_bounds(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h) {
    (void)data; (void)tl; (void)w; (void)h;
}
static void on_xdg_toplevel_wm_caps(void *data, struct xdg_toplevel *tl, struct wl_array *caps) {
    (void)data; (void)tl; (void)caps;
}
static const struct xdg_toplevel_listener xdg_toplevel_listener = {
    .configure        = on_xdg_toplevel_configure,
    .close            = on_xdg_toplevel_close,
    .configure_bounds = on_xdg_toplevel_configure_bounds,
    .wm_capabilities  = on_xdg_toplevel_wm_caps,
};

// Pointer callbacks
static void push_abs_from_fixed(QrWlPresenter *p, wl_fixed_t sx, wl_fixed_t sy) {
    if (p->win_w == 0 || p->win_h == 0) return;
    double x = wl_fixed_to_double(sx);
    double y = wl_fixed_to_double(sy);
    int32_t nx = (int32_t)(((x + 0.5) / (double)p->win_w) * 65535.0);
    int32_t ny = (int32_t)(((y + 0.5) / (double)p->win_h) * 65535.0);
    if (nx < 0) nx = 0;
    if (nx > 65535) nx = 65535;
    if (ny < 0) ny = 0;
    if (ny > 65535) ny = 65535;
    p->last_abs_x = nx;
    p->last_abs_y = ny;
    p->has_last_abs = true;
    push_ev(p, (QrWlEvent){ .type = QR_WL_EV_MOUSE_ABS, .x = nx, .y = ny });
}
static void on_ptr_enter(void *data, struct wl_pointer *ptr, uint32_t serial, struct wl_surface *s, wl_fixed_t sx, wl_fixed_t sy) {
    (void)ptr; (void)s;
    QrWlPresenter *p = (QrWlPresenter *)data;
    p->ptr_enter_serial = serial;
    p->ptr_inside = true;
    if (p->pending_mouse_capture && !p->mouse_captured) {
        p->pending_mouse_capture = false;
        set_mouse_capture(p, true, p->remote_rel_lock);
    } else {
        apply_hw_cursor(p);
    }
    if (!p->mouse_rel_locked) {
        push_abs_from_fixed(p, sx, sy);
    }
}
static void on_ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial, struct wl_surface *s) {
    (void)ptr; (void)serial; (void)s;
    QrWlPresenter *p = (QrWlPresenter *)data;
    p->ptr_inside = false;
}
static void on_ptr_motion(void *data, struct wl_pointer *ptr, uint32_t time, wl_fixed_t sx, wl_fixed_t sy) {
    (void)ptr; (void)time;
    QrWlPresenter *p = (QrWlPresenter *)data;
    if (p->mouse_rel_locked) return; // Relative pointer handles FPS lock mode
    push_abs_from_fixed(p, sx, sy);
}
static void on_ptr_button(void *data, struct wl_pointer *ptr, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
    (void)ptr; (void)serial; (void)time;
    QrWlPresenter *p = (QrWlPresenter *)data;
    uint16_t mask = 0;
    if (button == BTN_LEFT) mask = 1;
    else if (button == BTN_RIGHT) mask = 2;
    else if (button == BTN_MIDDLE) mask = 4;
    else if (button == BTN_SIDE || button == BTN_BACK) mask = 8;      // XBUTTON1 (Back)
    else if (button == BTN_EXTRA || button == BTN_FORWARD) mask = 16; // XBUTTON2 (Forward)
    else return;
    uint8_t flags = (state == WL_POINTER_BUTTON_STATE_PRESSED) ? 1 : 0;
    int32_t bx = 0, by = 0;
    if (!p->mouse_rel_locked && p->has_last_abs) {
        flags |= 2; // Carry exact absolute coords atomically with button event!
        bx = p->last_abs_x;
        by = p->last_abs_y;
    }
    push_ev(p, (QrWlEvent){
        .type  = QR_WL_EV_MOUSE_BUTTON,
        .code  = mask,
        .flags = flags,
        .x     = bx,
        .y     = by,
    });
}
static void on_ptr_axis(void *data, struct wl_pointer *ptr, uint32_t time, uint32_t axis, wl_fixed_t value) {
    (void)ptr; (void)time;
    QrWlPresenter *p = (QrWlPresenter *)data;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
        if (p->has_value120_y) return;
        p->wheel_acc_y += -wl_fixed_to_double(value) * 14.0;
        int32_t dy = (int32_t)trunc(p->wheel_acc_y);
        if (dy != 0) {
            p->wheel_acc_y -= (double)dy;
            push_ev(p, (QrWlEvent){ .type = QR_WL_EV_MOUSE_WHEEL, .y = dy });
        }
    } else {
        if (p->has_value120_x) return;
        p->wheel_acc_x += wl_fixed_to_double(value) * 14.0;
        int32_t dx = (int32_t)trunc(p->wheel_acc_x);
        if (dx != 0) {
            p->wheel_acc_x -= (double)dx;
            push_ev(p, (QrWlEvent){ .type = QR_WL_EV_MOUSE_WHEEL, .x = dx });
        }
    }
}
static void on_ptr_frame(void *d, struct wl_pointer *ptr) {
    (void)ptr;
    QrWlPresenter *p = (QrWlPresenter *)d;
    p->has_value120_y = false;
    p->has_value120_x = false;
}
static void on_ptr_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void on_ptr_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void on_ptr_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static void on_ptr_axis_value120(void *d, struct wl_pointer *ptr, uint32_t axis, int32_t value120) {
    (void)ptr;
    QrWlPresenter *p = (QrWlPresenter *)d;
    // Wayland value120 matches Windows WHEEL_DELTA (120 per detent) 1:1!
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
        p->has_value120_y = true;
        push_ev(p, (QrWlEvent){ .type = QR_WL_EV_MOUSE_WHEEL, .y = -value120 });
    } else {
        p->has_value120_x = true;
        push_ev(p, (QrWlEvent){ .type = QR_WL_EV_MOUSE_WHEEL, .x = value120 });
    }
}
static void on_ptr_axis_rel_dir(void *d, struct wl_pointer *p, uint32_t a, uint32_t dir) { (void)d; (void)p; (void)a; (void)dir; }

static const struct wl_pointer_listener pointer_listener = {
    .enter                   = on_ptr_enter,
    .leave                   = on_ptr_leave,
    .motion                  = on_ptr_motion,
    .button                  = on_ptr_button,
    .axis                    = on_ptr_axis,
    .frame                   = on_ptr_frame,
    .axis_source             = on_ptr_axis_source,
    .axis_stop               = on_ptr_axis_stop,
    .axis_discrete           = on_ptr_axis_discrete,
    .axis_value120           = on_ptr_axis_value120,
    .axis_relative_direction = on_ptr_axis_rel_dir,
};

// Keyboard callbacks
static void on_kb_keymap(void *d, struct wl_keyboard *k, uint32_t f, int fd, uint32_t sz) {
    (void)d; (void)k; (void)f; (void)sz;
    close(fd);
}
static void on_kb_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *keys) {
    (void)d; (void)k; (void)s; (void)sf; (void)keys;
}
static void on_kb_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) {
    (void)k; (void)s; (void)sf;
    QrWlPresenter *p = (QrWlPresenter *)d;
    release_all_held_keys(p);
}
static void on_kb_key(void *data, struct wl_keyboard *kb, uint32_t serial, uint32_t time, uint32_t key, uint32_t state) {
    (void)kb; (void)serial; (void)time;
    QrWlPresenter *p = (QrWlPresenter *)data;
    bool down = (state == WL_KEYBOARD_KEY_STATE_PRESSED);

    if (key == KEY_LEFTCTRL || key == KEY_RIGHTCTRL) p->mod_ctrl = down;
    if (key == KEY_LEFTALT  || key == KEY_RIGHTALT)  p->mod_alt  = down;

    // Local control chords (Ctrl + Alt + Q / G / F): release held modifiers on Windows first!
    if (down && p->mod_ctrl && p->mod_alt) {
        if (key == KEY_Q) {
            release_all_held_keys(p);
            p->closed = true;
            push_ev(p, (QrWlEvent){ .type = QR_WL_EV_QUIT });
            return;
        }
        if (key == KEY_G) {
            release_all_held_keys(p);
            p->manual_rel_lock = false;
            set_mouse_capture(p, !p->mouse_captured, p->remote_rel_lock);
            return;
        }
        if (key == KEY_R) {
            release_all_held_keys(p);
            if (p->mouse_rel_locked) {
                p->manual_rel_lock = true; // Pin desktop until Ctrl+Alt+G restores auto.
                set_mouse_capture(p, true, false); // Back to Desktop 0ms HW cursor capture
            } else {
                p->manual_rel_lock = true;
                set_mouse_capture(p, true, true);  // Enter manual FPS relative lock
            }
            return;
        }
        if (key == KEY_M) {
            release_all_held_keys(p);
            push_ev(p, (QrWlEvent){ .type = QR_WL_EV_TOGGLE_CHROMA });
            return;
        }
        if (key == KEY_END) {
            release_all_held_keys(p);
            push_ev(p, (QrWlEvent){ .type = QR_WL_EV_SEND_SAS });
            return;
        }
        if (key == KEY_O) {
            release_all_held_keys(p);
            qr_wl_set_hud_visible(p, !p->hud_visible);
            return;
        }
        if (key == KEY_B) {
            release_all_held_keys(p);
            push_ev(p, (QrWlEvent){ .type = QR_WL_EV_TOGGLE_SHADOW });
            return;
        }
        if (key == KEY_F) {
            release_all_held_keys(p);
            p->fullscreen = !p->fullscreen;
            if (p->fullscreen) {
                xdg_toplevel_set_fullscreen(p->xdg_toplevel, NULL);
                set_kbd_capture(p, true);
                if (p->tearing_ctrl) wp_tearing_control_v1_set_presentation_hint(p->tearing_ctrl, WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
            } else {
                xdg_toplevel_unset_fullscreen(p->xdg_toplevel);
                if (!p->mouse_captured) set_kbd_capture(p, false);
                if (p->tearing_ctrl) wp_tearing_control_v1_set_presentation_hint(p->tearing_ctrl, WP_TEARING_CONTROL_V1_PRESENTATION_HINT_VSYNC);
            }
            update_window_title(p);
            wl_display_flush(p->display);
            return;
        }
    }

    bool ext = false;
    uint16_t sc = linux_key_to_win_scancode(key, &ext);
    if (sc == 0) return;

    if (down) {
        track_key_down(p, key, sc, ext);
        if (!is_modifier_key(key) && p->repeat_rate > 0) {
            p->repeat_active    = true;
            p->repeat_linux_key = key;
            p->repeat_scancode  = sc;
            p->repeat_extended  = ext;
            p->repeat_next_us   = qr_posix_now_us() + (uint64_t)p->repeat_delay_ms * 1000ULL;
        }
    } else {
        track_key_up(p, key);
        if (p->repeat_active && p->repeat_linux_key == key) {
            p->repeat_active = false;
        }
    }

    push_ev(p, (QrWlEvent){
        .type  = QR_WL_EV_KEY,
        .code  = sc,
        .flags = (uint8_t)((ext ? 1 : 0) | (down ? 2 : 0)),
    });
}
static void on_kb_modifiers(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dep, uint32_t lat, uint32_t loc, uint32_t grp) {
    (void)d; (void)k; (void)s; (void)dep; (void)lat; (void)loc; (void)grp;
}
static void on_kb_repeat(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {
    (void)k;
    QrWlPresenter *p = (QrWlPresenter *)d;
    p->repeat_rate     = rate > 0 ? rate : 0;
    p->repeat_delay_ms = delay > 0 ? delay : 300;
}
static const struct wl_keyboard_listener keyboard_listener = {
    .keymap      = on_kb_keymap,
    .enter       = on_kb_enter,
    .leave       = on_kb_leave,
    .key         = on_kb_key,
    .modifiers   = on_kb_modifiers,
    .repeat_info = on_kb_repeat,
};

static void on_seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    QrWlPresenter *p = (QrWlPresenter *)data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !p->pointer) {
        p->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(p->pointer, &pointer_listener, p);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !p->keyboard) {
        p->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(p->keyboard, &keyboard_listener, p);
    }
}
static void on_seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener seat_listener = { .capabilities = on_seat_caps, .name = on_seat_name };

static void on_reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
    QrWlPresenter *p = (QrWlPresenter *)data;
    if (strcmp(iface, "wl_compositor") == 0) {
        p->compositor = (struct wl_compositor *)wl_registry_bind(reg, name, &wl_compositor_interface, ver < 5 ? ver : 5);
    } else if (strcmp(iface, "wl_subcompositor") == 0) {
        p->subcompositor = (struct wl_subcompositor *)wl_registry_bind(reg, name, &wl_subcompositor_interface, 1);
    } else if (strcmp(iface, "wl_shm") == 0) {
        p->shm = (struct wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, "wl_seat") == 0) {
        p->seat = (struct wl_seat *)wl_registry_bind(reg, name, &wl_seat_interface, ver < 7 ? ver : 7);
        wl_seat_add_listener(p->seat, &seat_listener, p);
    } else if (strcmp(iface, "xdg_wm_base") == 0) {
        p->xdg_wm_base = (struct xdg_wm_base *)wl_registry_bind(reg, name, &xdg_wm_base_interface, ver < 5 ? ver : 5);
        xdg_wm_base_add_listener(p->xdg_wm_base, &xdg_wm_base_listener, p);
    } else if (strcmp(iface, "zwp_linux_dmabuf_v1") == 0) {
        p->dmabuf = (struct zwp_linux_dmabuf_v1 *)wl_registry_bind(reg, name, &zwp_linux_dmabuf_v1_interface, ver < 4 ? ver : 4);
    } else if (strcmp(iface, "wp_viewporter") == 0) {
        p->viewporter = (struct wp_viewporter *)wl_registry_bind(reg, name, &wp_viewporter_interface, 1);
    } else if (strcmp(iface, "zwp_keyboard_shortcuts_inhibit_manager_v1") == 0) {
        p->shortcuts_mgr = (struct zwp_keyboard_shortcuts_inhibit_manager_v1 *)wl_registry_bind(reg, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1);
    } else if (strcmp(iface, "zwp_relative_pointer_manager_v1") == 0) {
        p->rel_ptr_mgr = (struct zwp_relative_pointer_manager_v1 *)wl_registry_bind(reg, name, &zwp_relative_pointer_manager_v1_interface, 1);
    } else if (strcmp(iface, "zwp_pointer_constraints_v1") == 0) {
        p->ptr_constraints = (struct zwp_pointer_constraints_v1 *)wl_registry_bind(reg, name, &zwp_pointer_constraints_v1_interface, 1);
    } else if (strcmp(iface, "wp_tearing_control_manager_v1") == 0) {
        p->tearing_mgr = (struct wp_tearing_control_manager_v1 *)wl_registry_bind(reg, name, &wp_tearing_control_manager_v1_interface, 1);
    } else if (strcmp(iface, "wp_linux_drm_syncobj_manager_v1") == 0) {
        p->syncobj_mgr = (struct wp_linux_drm_syncobj_manager_v1 *)wl_registry_bind(reg, name, &wp_linux_drm_syncobj_manager_v1_interface, 1);
    }
}
static void on_reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener reg_listener = { .global = on_reg_global, .global_remove = on_reg_remove };

// ---------------------------------------------------------------------------
// Public Presenter API
// ---------------------------------------------------------------------------

QrWlPresenter *qr_wl_create(uint32_t initial_w, uint32_t initial_h, bool fullscreen, bool capture_on_start) {
    QrWlPresenter *p = (QrWlPresenter *)calloc(1, sizeof(QrWlPresenter));
    if (!p) return NULL;
    p->win_w           = initial_w > 0 ? initial_w : 1920;
    p->win_h           = initial_h > 0 ? initial_h : 1200;
    p->fullscreen      = fullscreen;
    p->repeat_rate     = 33;
    p->repeat_delay_ms = 300;
    p->cur_shm_fd      = -1;
    p->hud_shm_fd      = -1;
    p->sync_drm_fd     = -1;
    for (int i = 0; i < QR_MAX_BUF_CACHE; i++) p->buf_cache[i].fd = -1;

    p->display = wl_display_connect(NULL);
    if (!p->display) { free(p); return NULL; }

    p->registry = wl_display_get_registry(p->display);
    wl_registry_add_listener(p->registry, &reg_listener, p);
    wl_display_roundtrip(p->display);
    wl_display_roundtrip(p->display);

    if (!p->compositor || !p->xdg_wm_base || !p->dmabuf) {
        fprintf(stderr, "[wayland] Missing required globals (compositor/xdg_wm_base/dmabuf)\n");
        qr_wl_destroy(p);
        return NULL;
    }

    p->surface = wl_compositor_create_surface(p->compositor);
    if (p->viewporter) {
        p->viewport = wp_viewporter_get_viewport(p->viewporter, p->surface);
    }
    if (p->tearing_mgr) {
        p->tearing_ctrl = wp_tearing_control_manager_v1_get_tearing_control(p->tearing_mgr, p->surface);
        if (p->tearing_ctrl && fullscreen) {
            wp_tearing_control_v1_set_presentation_hint(p->tearing_ctrl, WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC);
        }
    }
    p->xdg_surface = xdg_wm_base_get_xdg_surface(p->xdg_wm_base, p->surface);
    xdg_surface_add_listener(p->xdg_surface, &xdg_surface_listener, p);
    p->xdg_toplevel = xdg_surface_get_toplevel(p->xdg_surface);
    xdg_toplevel_add_listener(p->xdg_toplevel, &xdg_toplevel_listener, p);
    xdg_toplevel_set_app_id(p->xdg_toplevel, "quickremote");

    // Setup hardware cursor surface (double-buffered wl_shm -> DRM hardware cursor plane, 0ms latency!)
    if (p->shm) {
        const size_t shm_sz = 2 * 128 * 128 * 4;
        p->cur_shm_fd = memfd_create("qr-cursor", MFD_CLOEXEC);
        if (p->cur_shm_fd >= 0 && ftruncate(p->cur_shm_fd, (off_t)shm_sz) == 0) {
            void *ptr = mmap(NULL, shm_sz, PROT_READ | PROT_WRITE, MAP_SHARED, p->cur_shm_fd, 0);
            if (ptr != MAP_FAILED) {
                p->cur_shm_data = (uint8_t *)ptr;
                p->cur_shm_pool = wl_shm_create_pool(p->shm, p->cur_shm_fd, (int32_t)shm_sz);
                p->cur_surface  = wl_compositor_create_surface(p->compositor);
                init_default_arrow_cursor(p);
            }
        }
    }

    // Setup Performance HUD subsurface (720x28 double-buffered wl_shm, click-through, detached by default)
    if (p->shm && p->subcompositor) {
        const uint32_t hw = 720, hh = 28;
        const size_t hud_sz = (size_t)2 * hw * hh * 4;
        p->hud_shm_fd = memfd_create("qr-hud", MFD_CLOEXEC);
        if (p->hud_shm_fd >= 0 && ftruncate(p->hud_shm_fd, (off_t)hud_sz) == 0) {
            void *ptr = mmap(NULL, hud_sz, PROT_READ | PROT_WRITE, MAP_SHARED, p->hud_shm_fd, 0);
            if (ptr != MAP_FAILED) {
                p->hud_shm_data = (uint8_t *)ptr;
                p->hud_shm_pool = wl_shm_create_pool(p->shm, p->hud_shm_fd, (int32_t)hud_sz);
                p->hud_buf[0]   = wl_shm_pool_create_buffer(p->hud_shm_pool, 0, (int32_t)hw, (int32_t)hh, (int32_t)(hw * 4), WL_SHM_FORMAT_ARGB8888);
                p->hud_buf[1]   = wl_shm_pool_create_buffer(p->hud_shm_pool, (int32_t)(hw * hh * 4), (int32_t)hw, (int32_t)hh, (int32_t)(hw * 4), WL_SHM_FORMAT_ARGB8888);
                for (unsigned i = 0; i < 2; ++i)
                    if (p->hud_buf[i]) wl_buffer_add_listener(p->hud_buf[i], &shm_listener, &p->hud_busy[i]);
                p->hud_surface  = wl_compositor_create_surface(p->compositor);
                // Empty input region so clicks pass straight through the HUD
                struct wl_region *empty = wl_compositor_create_region(p->compositor);
                wl_surface_set_input_region(p->hud_surface, empty);
                wl_region_destroy(empty);
                p->hud_subsurface = wl_subcompositor_get_subsurface(p->subcompositor, p->hud_surface, p->surface);
                wl_subsurface_set_desync(p->hud_subsurface);
                wl_subsurface_set_position(p->hud_subsurface, 14, 14);
                wl_surface_commit(p->hud_surface);
            }
        }
    }

    // Inhibit compositor shortcuts (Super, Alt+Tab, etc.) whenever focused
    set_kbd_capture(p, true);
    if (fullscreen) {
        xdg_toplevel_set_fullscreen(p->xdg_toplevel, NULL);
    }
    if (capture_on_start) {
        // Defer pointer lock until wl_pointer.enter after surface is mapped on compositor
        p->pending_mouse_capture = true;
    }
    update_window_title(p);

    wl_surface_commit(p->surface);
    wl_display_roundtrip(p->display);
    return p;
}

void qr_wl_destroy(QrWlPresenter *p) {
    if (!p) return;
    clear_pointer_constraints(p);
    if (p->cur_buf[0])      wl_buffer_destroy(p->cur_buf[0]);
    if (p->cur_buf[1])      wl_buffer_destroy(p->cur_buf[1]);
    if (p->cur_surface)     wl_surface_destroy(p->cur_surface);
    if (p->cur_shm_pool)    wl_shm_pool_destroy(p->cur_shm_pool);
    if (p->cur_shm_data)    munmap(p->cur_shm_data, 2 * 128 * 128 * 4);
    if (p->cur_shm_fd >= 0) close(p->cur_shm_fd);
    if (p->hud_buf[0])      wl_buffer_destroy(p->hud_buf[0]);
    if (p->hud_buf[1])      wl_buffer_destroy(p->hud_buf[1]);
    if (p->hud_subsurface)  wl_subsurface_destroy(p->hud_subsurface);
    if (p->hud_surface)     wl_surface_destroy(p->hud_surface);
    if (p->hud_shm_pool)    wl_shm_pool_destroy(p->hud_shm_pool);
    if (p->hud_shm_data)    munmap(p->hud_shm_data, (size_t)2 * 720 * 28 * 4);
    if (p->hud_shm_fd >= 0) close(p->hud_shm_fd);
    for (int i = 0; i < QR_MAX_BUF_CACHE; i++) {
        if (p->buf_cache[i].buf) wl_buffer_destroy(p->buf_cache[i].buf);
        if (p->buf_cache[i].rel_timeline) wp_linux_drm_syncobj_timeline_v1_destroy(p->buf_cache[i].rel_timeline);
        if (p->buf_cache[i].rel_syncobj && p->sync_drm_fd >= 0) drmSyncobjDestroy(p->sync_drm_fd, p->buf_cache[i].rel_syncobj);
    }
    if (p->acq_timeline)    wp_linux_drm_syncobj_timeline_v1_destroy(p->acq_timeline);
    if (p->syncobj_surface) wp_linux_drm_syncobj_surface_v1_destroy(p->syncobj_surface);
    if (p->syncobj_mgr)     wp_linux_drm_syncobj_manager_v1_destroy(p->syncobj_mgr);
    if (p->acq_syncobj && p->sync_drm_fd >= 0) drmSyncobjDestroy(p->sync_drm_fd, p->acq_syncobj);
    if (p->tmp_syncobj && p->sync_drm_fd >= 0) drmSyncobjDestroy(p->sync_drm_fd, p->tmp_syncobj);
    if (p->shortcuts_inh)   zwp_keyboard_shortcuts_inhibitor_v1_destroy(p->shortcuts_inh);
    if (p->tearing_ctrl)    wp_tearing_control_v1_destroy(p->tearing_ctrl);
    if (p->xdg_toplevel)    xdg_toplevel_destroy(p->xdg_toplevel);
    if (p->xdg_surface)     xdg_surface_destroy(p->xdg_surface);
    if (p->viewport)        wp_viewport_destroy(p->viewport);
    if (p->surface)         wl_surface_destroy(p->surface);
    if (p->keyboard)        wl_keyboard_destroy(p->keyboard);
    if (p->pointer)         wl_pointer_destroy(p->pointer);
    if (p->seat)            wl_seat_destroy(p->seat);
    if (p->ptr_constraints) zwp_pointer_constraints_v1_destroy(p->ptr_constraints);
    if (p->tearing_mgr)     wp_tearing_control_manager_v1_destroy(p->tearing_mgr);
    if (p->rel_ptr_mgr)     zwp_relative_pointer_manager_v1_destroy(p->rel_ptr_mgr);
    if (p->shortcuts_mgr)   zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(p->shortcuts_mgr);
    if (p->viewporter)      wp_viewporter_destroy(p->viewporter);
    if (p->dmabuf)          zwp_linux_dmabuf_v1_destroy(p->dmabuf);
    if (p->xdg_wm_base)     xdg_wm_base_destroy(p->xdg_wm_base);
    if (p->shm)             wl_shm_destroy(p->shm);
    if (p->subcompositor)   wl_subcompositor_destroy(p->subcompositor);
    if (p->compositor)      wl_compositor_destroy(p->compositor);
    if (p->registry)        wl_registry_destroy(p->registry);
    if (p->display)         wl_display_disconnect(p->display);
    free(p);
}

void qr_wl_set_remote_cursor_pos(QrWlPresenter *p, int32_t srv_x, int32_t srv_y, uint32_t srv_w, uint32_t srv_h, bool visible) {
    // Hardware cursor plane tracks local Wayland pointer at 0ms latency (zero WAN jitter!).
    (void)p; (void)srv_x; (void)srv_y; (void)srv_w; (void)srv_h; (void)visible;
}

void qr_wl_set_remote_rel_lock(QrWlPresenter *p, bool locked) {
    if (!p) return;
    p->remote_rel_lock = locked;
    if (!p->mouse_captured || p->manual_rel_lock) return;
    if (locked && !p->mouse_rel_locked) {
        fprintf(stderr, "[wayland] Auto FPS relative mouse lock ON (remote game captured cursor)\n");
        set_mouse_capture(p, true, true);
    } else if (!locked && p->mouse_rel_locked) {
        fprintf(stderr, "[wayland] Auto FPS relative mouse lock OFF (returned to desktop cursor)\n");
        set_mouse_capture(p, true, false);
    }
}

void qr_wl_set_remote_cursor_shape(QrWlPresenter *p, uint16_t w, uint16_t h, uint16_t hot_x, uint16_t hot_y, const uint8_t *bgra, uint32_t len) {
    if (!p || !p->cur_shm_pool || !p->cur_shm_data || w == 0 || h == 0 || w > 128 || h > 128) return;
    uint32_t need = (uint32_t)w * (uint32_t)h * 4u;
    if (len < need) return;

    // FNV-1a dedup: ignore redundant SetCursor updates (common in Unity/VRChat/browsers)
    // so Wayland never stutters recreating identical HW cursor buffers.
    uint64_t h64 = 14695981039346656037ULL;
    h64 = (h64 ^ w) * 1099511628211ULL;
    h64 = (h64 ^ h) * 1099511628211ULL;
    h64 = (h64 ^ hot_x) * 1099511628211ULL;
    h64 = (h64 ^ hot_y) * 1099511628211ULL;
    for (uint32_t i = 0; i < need; i++) h64 = (h64 ^ bgra[i]) * 1099511628211ULL;
    if (h64 == p->cur_shape_hash && p->cur_buf[p->cur_buf_idx]) return;

    const uint32_t slot_sz = 128u * 128u * 4u;
    uint32_t next_idx = p->cur_buf_idx ^ 1u;
    if (p->cur_busy[next_idx]) return;
    uint8_t *dst = p->cur_shm_data + next_idx * slot_sz;

    // Convert straight BGRA -> premultiplied ARGB8888 (same BGRA byte order on little-endian)
    for (uint32_t i = 0; i < need; i += 4) {
        uint32_t a = bgra[i + 3];
        dst[i + 0] = (uint8_t)((bgra[i + 0] * a + 127) / 255);
        dst[i + 1] = (uint8_t)((bgra[i + 1] * a + 127) / 255);
        dst[i + 2] = (uint8_t)((bgra[i + 2] * a + 127) / 255);
        dst[i + 3] = (uint8_t)a;
    }

    if (p->cur_buf[next_idx]) wl_buffer_destroy(p->cur_buf[next_idx]);
    p->cur_buf[next_idx] = wl_shm_pool_create_buffer(
        p->cur_shm_pool, (int32_t)(next_idx * slot_sz),
        (int32_t)w, (int32_t)h, (int32_t)(w * 4), WL_SHM_FORMAT_ARGB8888
    );
    if (!p->cur_buf[next_idx]) return;
    wl_buffer_add_listener(p->cur_buf[next_idx], &shm_listener, &p->cur_busy[next_idx]);
    p->cur_shape_hash = h64;
    p->cur_buf_idx = next_idx;
    p->cur_w       = w;
    p->cur_h       = h;
    p->cur_hot_x   = hot_x;
    p->cur_hot_y   = hot_y;
    apply_hw_cursor(p);
}

// ---------------------------------------------------------------------------
// Zero-3D-GPU Performance HUD Subsurface (compact 5x7@2x bitmap font)
// ---------------------------------------------------------------------------

static void hud_glyph_5x7(char ch, uint8_t rows[7]) {
    memset(rows, 0, 7);
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    static const uint8_t digits[10][7] = {
        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, // 0
        {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, // 1
        {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}, // 2
        {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}, // 3
        {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, // 4
        {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, // 5
        {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, // 6
        {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, // 7
        {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, // 8
        {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, // 9
    };
    static const uint8_t alpha[26][7] = {
        {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, // A
        {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}, // B
        {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, // C
        {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}, // D
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, // E
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}, // F
        {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, // G
        {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}, // H
        {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, // I
        {0x07,0x02,0x02,0x02,0x02,0x12,0x0C}, // J
        {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, // K
        {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}, // L
        {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, // M
        {0x11,0x19,0x15,0x13,0x11,0x11,0x11}, // N
        {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, // O
        {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}, // P
        {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, // Q
        {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}, // R
        {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, // S
        {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}, // T
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, // U
        {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}, // V
        {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}, // W
        {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}, // X
        {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}, // Y
        {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}, // Z
    };
    if (ch >= '0' && ch <= '9') { memcpy(rows, digits[ch - '0'], 7); return; }
    if (ch >= 'A' && ch <= 'Z') { memcpy(rows, alpha[ch - 'A'], 7); return; }
    switch (ch) {
        case '.': rows[5]=0x04; rows[6]=0x04; break;
        case ':': rows[2]=0x04; rows[5]=0x04; break;
        case '-': rows[3]=0x0E; break;
        case '/': rows[1]=0x01; rows[2]=0x02; rows[3]=0x04; rows[4]=0x08; rows[5]=0x10; break;
        case '|': for (int r = 0; r < 7; r++) rows[r] = 0x04; break;
        case '%': rows[1]=0x19; rows[2]=0x1A; rows[3]=0x04; rows[4]=0x0B; rows[5]=0x13; break;
        case '+': rows[2]=0x04; rows[3]=0x0E; rows[4]=0x04; break;
        default: break;
    }
}

static inline uint32_t premul_argb(uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
    uint32_t pr = ((uint32_t)r * a + 127) / 255;
    uint32_t pg = ((uint32_t)g * a + 127) / 255;
    uint32_t pb = ((uint32_t)b * a + 127) / 255;
    return ((uint32_t)a << 24) | (pr << 16) | (pg << 8) | pb;
}

bool qr_wl_hud_visible(const QrWlPresenter *p) { return p ? p->hud_visible : false; }
bool qr_wl_is_rel_locked(const QrWlPresenter *p) { return p ? p->mouse_rel_locked : false; }
bool qr_wl_is_captured(const QrWlPresenter *p) { return p ? p->mouse_captured : false; }

void qr_wl_set_hud_visible(QrWlPresenter *p, bool visible) {
    if (!p) return;
    p->hud_visible = visible;
    if (!visible && p->hud_surface) {
        // Detach buffer completely so Wayland Direct Scanout stays 100% active!
        wl_surface_attach(p->hud_surface, NULL, 0, 0);
        wl_surface_commit(p->hud_surface);
        wl_display_flush(p->display);
    }
    fprintf(stderr, "[wayland] Performance HUD %s (Ctrl+Alt+O)\n", visible ? "ON" : "OFF");
}

void qr_wl_update_hud(QrWlPresenter *p, const char *text) {
    if (!p || !p->hud_visible || !p->hud_surface || !p->hud_shm_data || !text) return;

    const uint32_t W = 720, H = 28;
    uint32_t next_idx = p->hud_buf_idx ^ 1u;
    if (p->hud_busy[next_idx]) next_idx ^= 1u;
    if (!p->hud_buf[next_idx] || p->hud_busy[next_idx]) return;
    p->hud_busy[next_idx] = true;
    uint32_t *px = (uint32_t *)(p->hud_shm_data + (size_t)next_idx * W * H * 4);
    memset(px, 0, (size_t)W * H * 4);

    size_t len = strlen(text);
    const uint32_t adv = 11; // 5x7 @ 2x = 10px + 1px gap
    uint32_t pill_w = (uint32_t)(len * adv) + 34;
    if (pill_w > W) pill_w = W;

    const uint32_t bg_col  = premul_argb(214, 11, 14, 20);
    const uint32_t bd_col  = premul_argb(230, 44, 58, 82);
    const uint32_t fg_col  = premul_argb(255, 241, 245, 249);
    const uint32_t sep_col = premul_argb(255, 96, 114, 142);
    const uint32_t dot_col = premul_argb(255, 16, 185, 129); // Emerald live dot

    // Rounded Obsidian pill background + 1px border
    const int rad = 8;
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < pill_w; x++) {
            int dx = 0, dy = 0;
            if ((int)x < rad) dx = rad - (int)x;
            else if ((int)x >= (int)pill_w - rad) dx = (int)x - ((int)pill_w - rad - 1);
            if ((int)y < rad) dy = rad - (int)y;
            else if ((int)y >= (int)H - rad) dy = (int)y - ((int)H - rad - 1);
            int d2 = dx * dx + dy * dy;
            if (d2 > rad * rad) continue;
            bool border = (x == 0 || y == 0 || x == pill_w - 1 || y == H - 1 || d2 >= (rad - 1) * (rad - 1));
            px[y * W + x] = border ? bd_col : bg_col;
        }
    }

    // Live emerald indicator dot (x=12..17, y=11..16)
    for (uint32_t y = 11; y <= 16; y++) {
        for (uint32_t x = 11; x <= 16; x++) {
            px[y * W + x] = dot_col;
        }
    }

    // Render crisp 2x bitmap text
    uint32_t cx = 24;
    for (size_t i = 0; i < len && cx + 10 < pill_w - 6; i++) {
        uint8_t rows[7];
        hud_glyph_5x7(text[i], rows);
        uint32_t col = (text[i] == '|') ? sep_col : fg_col;
        for (uint32_t r = 0; r < 7; r++) {
            for (uint32_t b = 0; b < 5; b++) {
                if ((rows[r] >> (4 - b)) & 1) {
                    uint32_t py = 7 + r * 2;
                    uint32_t gx = cx + b * 2;
                    px[py * W + gx]           = col;
                    px[py * W + gx + 1]       = col;
                    px[(py + 1) * W + gx]     = col;
                    px[(py + 1) * W + gx + 1] = col;
                }
            }
        }
        cx += adv;
    }

    p->hud_buf_idx = next_idx;
    wl_surface_attach(p->hud_surface, p->hud_buf[next_idx], 0, 0);
    wl_surface_damage_buffer(p->hud_surface, 0, 0, (int32_t)W, (int32_t)H);
    wl_surface_commit(p->hud_surface);
    wl_display_flush(p->display);
}

int qr_wl_get_fd(const QrWlPresenter *p) {
    return p && p->display ? wl_display_get_fd(p->display) : -1;
}

// A successful prepare must always be paired with read_events or cancel_read,
// including timeouts, EINTR and wakeups from other fds.
int qr_wl_prepare_poll(QrWlPresenter *p, bool *writable) {
    bool dispatched = false;
    while (wl_display_prepare_read(p->display) != 0) {
        if (wl_display_dispatch_pending(p->display) < 0) return -1;
        dispatched = true;
    }
    *writable = wl_display_flush(p->display) < 0;
    if (*writable && errno != EAGAIN) {
        wl_display_cancel_read(p->display);
        return -1;
    }
    return (dispatched || p->ev_head != p->ev_tail || p->closed) ? 1 : 0;
}

bool qr_wl_dispatch_pending(QrWlPresenter *p, bool readable) {
    if (readable) {
        if (wl_display_read_events(p->display) < 0) return false;
    } else wl_display_cancel_read(p->display);
    if (wl_display_dispatch_pending(p->display) < 0) return false;
    if (wl_display_flush(p->display) < 0 && errno != EAGAIN) return false;
    return !p->closed;
}

uint64_t qr_wl_next_repeat_us(const QrWlPresenter *p, uint64_t now_us) {
    if (!p || !p->repeat_active || p->repeat_rate <= 0) return UINT64_MAX;
    return p->repeat_next_us > now_us ? p->repeat_next_us : now_us;
}

void qr_wl_tick_repeat(QrWlPresenter *p, uint64_t now_us) {
    if (!p || !p->repeat_active || p->repeat_rate <= 0) return;
    if (now_us < p->repeat_next_us) return;

    uint64_t interval_us = 1000000ULL / (uint64_t)p->repeat_rate;
    if (interval_us < 10000ULL) interval_us = 10000ULL;

    // Emit at most 2 repeats per tick if system stalled slightly
    int emitted = 0;
    while (now_us >= p->repeat_next_us && emitted < 2) {
        push_ev(p, (QrWlEvent){
            .type  = QR_WL_EV_KEY,
            .code  = p->repeat_scancode,
            .flags = (uint8_t)((p->repeat_extended ? 1 : 0) | 2), // down=1
        });
        p->repeat_next_us += interval_us;
        emitted++;
    }
    if (p->repeat_next_us < now_us) p->repeat_next_us = now_us + interval_us;
}

bool qr_wl_pop_event(QrWlPresenter *p, QrWlEvent *out_ev) {
    if (!p || p->ev_head == p->ev_tail) return false;
    *out_ev = p->ev_q[p->ev_tail];
    p->ev_tail = (p->ev_tail + 1) % QR_EV_QUEUE_CAP;
    return true;
}

bool qr_wl_enable_explicit_sync(QrWlPresenter *p, int drm_fd) {
    if (!p || !p->syncobj_mgr || !p->surface || drm_fd < 0) return false;
    if (p->explicit_sync) return true;

    uint32_t acq_handle = 0, tmp_handle = 0;
    if (drmSyncobjCreate(drm_fd, 0, &acq_handle) != 0) return false;
    if (drmSyncobjCreate(drm_fd, 0, &tmp_handle) != 0) {
        drmSyncobjDestroy(drm_fd, acq_handle);
        return false;
    }
    int acq_fd = -1;
    if (drmSyncobjHandleToFD(drm_fd, acq_handle, &acq_fd) != 0 || acq_fd < 0) {
        drmSyncobjDestroy(drm_fd, tmp_handle);
        drmSyncobjDestroy(drm_fd, acq_handle);
        return false;
    }
    struct wp_linux_drm_syncobj_timeline_v1 *acq_tl =
        wp_linux_drm_syncobj_manager_v1_import_timeline(p->syncobj_mgr, acq_fd);
    close(acq_fd);
    if (!acq_tl) {
        drmSyncobjDestroy(drm_fd, tmp_handle);
        drmSyncobjDestroy(drm_fd, acq_handle);
        return false;
    }
    struct wp_linux_drm_syncobj_surface_v1 *ss =
        wp_linux_drm_syncobj_manager_v1_get_surface(p->syncobj_mgr, p->surface);
    if (!ss) {
        wp_linux_drm_syncobj_timeline_v1_destroy(acq_tl);
        drmSyncobjDestroy(drm_fd, tmp_handle);
        drmSyncobjDestroy(drm_fd, acq_handle);
        return false;
    }

    // Create per-slot release timelines
    for (int i = 0; i < QR_MAX_BUF_CACHE; i++) {
        uint32_t rh = 0;
        int rfd = -1;
        if (drmSyncobjCreate(drm_fd, 0, &rh) != 0 ||
            drmSyncobjHandleToFD(drm_fd, rh, &rfd) != 0 || rfd < 0) {
            if (rh) drmSyncobjDestroy(drm_fd, rh);
            for (int j = 0; j < i; j++) {
                if (p->buf_cache[j].rel_timeline) wp_linux_drm_syncobj_timeline_v1_destroy(p->buf_cache[j].rel_timeline);
                if (p->buf_cache[j].rel_syncobj) drmSyncobjDestroy(drm_fd, p->buf_cache[j].rel_syncobj);
                p->buf_cache[j].rel_timeline = NULL;
                p->buf_cache[j].rel_syncobj = 0;
            }
            wp_linux_drm_syncobj_surface_v1_destroy(ss);
            wp_linux_drm_syncobj_timeline_v1_destroy(acq_tl);
            drmSyncobjDestroy(drm_fd, tmp_handle);
            drmSyncobjDestroy(drm_fd, acq_handle);
            return false;
        }
        p->buf_cache[i].rel_syncobj  = rh;
        p->buf_cache[i].rel_timeline = wp_linux_drm_syncobj_manager_v1_import_timeline(p->syncobj_mgr, rfd);
        p->buf_cache[i].rel_point    = 0;
        close(rfd);
    }

    p->sync_drm_fd     = drm_fd;
    p->acq_syncobj     = acq_handle;
    p->tmp_syncobj     = tmp_handle;
    p->acq_timeline    = acq_tl;
    p->syncobj_surface = ss;
    p->acq_point       = 0;
    p->explicit_sync   = true;
    fprintf(stderr, "[wayland] Explicit Sync active (wp_linux_drm_syncobj_v1)\n");
    return true;
}

uint32_t qr_wl_busy_slots(const QrWlPresenter *p) {
    uint32_t mask = 0;
    for (unsigned i = 0; i < QR_MAX_BUF_CACHE; ++i) {
        CachedBuffer *cb = (CachedBuffer *)&p->buf_cache[i];
        if (!cb->busy) continue;
        if (p->explicit_sync && cb->rel_point > 0 && cb->rel_syncobj != 0) {
            if (drmSyncobjTimelineWait(p->sync_drm_fd, &cb->rel_syncobj, &cb->rel_point, 1, 0,
                                       DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, NULL) == 0) {
                cb->busy = false;
                continue;
            }
        }
        mask |= 1u << i;
    }
    return mask;
}

bool qr_wl_present_dmabuf(QrWlPresenter *p, const QrDecodedFrame *frame) {
    if (!p || !frame || frame->slot_index >= QR_MAX_BUF_CACHE) return false;

    // If stream format/resolution changed (e.g. dynamic 4:4:4 <-> 4:2:0 switch),
    // destroy all cached buffers from the old format so busy_slots never leaks stale bits!
    for (int i = 0; i < QR_MAX_BUF_CACHE; i++) {
        CachedBuffer *other = &p->buf_cache[i];
        if (other->buf && (other->generation != frame->pool_generation || other->w != frame->width || other->h != frame->height || other->drm_format != frame->drm_format)) {
            wl_buffer_destroy(other->buf);
            other->buf = NULL;
            other->fd = -1;
            other->busy = false;
        }
    }

    CachedBuffer *cb = &p->buf_cache[frame->slot_index];
    if (cb->busy) return false;
    if (!cb->buf || cb->fd != frame->dmabuf_fd || cb->w != frame->width ||
        cb->h != frame->height || cb->drm_format != frame->drm_format || cb->mod != frame->drm_modifier) {
        if (cb->buf) {
            wl_buffer_destroy(cb->buf);
            cb->buf = NULL;
            cb->busy = false;
        }
        struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(p->dmabuf);
        if (!params) return false;
        for (uint32_t i = 0; i < frame->num_planes; i++) {
            zwp_linux_buffer_params_v1_add(
                params,
                frame->dmabuf_fd,
                i,
                frame->offset[i],
                frame->pitch[i],
                (uint32_t)(frame->drm_modifier >> 32),
                (uint32_t)(frame->drm_modifier & 0xFFFFFFFFu)
            );
        }
        cb->buf = zwp_linux_buffer_params_v1_create_immed(
            params,
            (int32_t)frame->width,
            (int32_t)frame->height,
            frame->drm_format,
            0
        );
        zwp_linux_buffer_params_v1_destroy(params);
        if (!cb->buf) return false;
        wl_buffer_add_listener(cb->buf, &buffer_listener, cb);
        cb->generation = frame->pool_generation;
        cb->fd         = frame->dmabuf_fd;
        cb->w          = frame->width;
        cb->h          = frame->height;
        cb->drm_format = frame->drm_format;
        cb->mod        = frame->drm_modifier;
    }

    if (p->compositor && p->surface && p->win_w > 0 && p->win_h > 0 &&
        (p->win_w != p->opaque_w || p->win_h != p->opaque_h)) {
        struct wl_region *reg = wl_compositor_create_region(p->compositor);
        if (reg) {
            wl_region_add(reg, 0, 0, (int32_t)p->win_w, (int32_t)p->win_h);
            wl_surface_set_opaque_region(p->surface, reg);
            wl_region_destroy(reg);
            p->opaque_w = p->win_w;
            p->opaque_h = p->win_h;
        }
    }

    // Viewport state persists across wl_surface commits. Resend both
    // requests on resize, including the transition back to native 1:1.
    if (p->viewport && p->win_w > 0 && p->win_h > 0 &&
        (frame->width != p->viewport_src_w || frame->height != p->viewport_src_h ||
         p->win_w != p->viewport_dst_w || p->win_h != p->viewport_dst_h)) {
        p->viewport_src_w = frame->width;
        p->viewport_src_h = frame->height;
        p->viewport_dst_w = p->win_w;
        p->viewport_dst_h = p->win_h;
        if (frame->width == p->win_w && frame->height == p->win_h) {
            // Exact native 1:1 (e.g. --vpp 1920x1200 XRGB8888): unset viewport for optimal Niri Direct Scanout!
            wp_viewport_set_source(p->viewport, wl_fixed_from_int(-1), wl_fixed_from_int(-1), wl_fixed_from_int(-1), wl_fixed_from_int(-1));
            wp_viewport_set_destination(p->viewport, -1, -1);
        } else {
            wp_viewport_set_source(
                p->viewport,
                wl_fixed_from_int(0),
                wl_fixed_from_int(0),
                wl_fixed_from_int((int)frame->width),
                wl_fixed_from_int((int)frame->height)
            );
            wp_viewport_set_destination(p->viewport, (int32_t)p->win_w, (int32_t)p->win_h);
        }
    }

    if (p->explicit_sync && p->syncobj_surface && p->acq_timeline && cb->rel_timeline) {
        uint64_t acq_pt = ++p->acq_point;
        if (frame->fence_fd >= 0) {
            if (drmSyncobjImportSyncFile(p->sync_drm_fd, p->tmp_syncobj, frame->fence_fd) != 0 ||
                drmSyncobjTransfer(p->sync_drm_fd, p->acq_syncobj, acq_pt, p->tmp_syncobj, 0, 0) != 0) {
                // Fail-closed: never fake-signal an in-flight GPU buffer on fence import/transfer failure!
                p->acq_point--;
                return false;
            }
        } else {
            if (drmSyncobjTimelineSignal(p->sync_drm_fd, &p->acq_syncobj, &acq_pt, 1) != 0) {
                p->acq_point--;
                return false;
            }
        }
        uint64_t rel_pt = ++cb->rel_point;
        cb->busy = true;
        wl_surface_attach(p->surface, cb->buf, 0, 0);
        wl_surface_damage_buffer(p->surface, 0, 0, (int32_t)frame->width, (int32_t)frame->height);
        wp_linux_drm_syncobj_surface_v1_set_acquire_point(
            p->syncobj_surface, p->acq_timeline, (uint32_t)(acq_pt >> 32), (uint32_t)(acq_pt & 0xFFFFFFFFu));
        wp_linux_drm_syncobj_surface_v1_set_release_point(
            p->syncobj_surface, cb->rel_timeline, (uint32_t)(rel_pt >> 32), (uint32_t)(rel_pt & 0xFFFFFFFFu));
    } else {
        cb->busy = true;
        wl_surface_attach(p->surface, cb->buf, 0, 0);
        wl_surface_damage_buffer(p->surface, 0, 0, (int32_t)frame->width, (int32_t)frame->height);
    }
    wl_surface_commit(p->surface);
    wl_display_flush(p->display);
    return true;
}

// ---------------------------------------------------------------------------
// Minimal POSIX Non-Blocking UDP Helpers (recvmmsg batch + verified peer)
// ---------------------------------------------------------------------------

static struct sockaddr_in g_udp_peer;

int qr_posix_udp_connect(const char *host_ipv4, uint16_t port) {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP);
    if (fd < 0) return -1;

    int buf_sz = 4 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));

    memset(&g_udp_peer, 0, sizeof(g_udp_peer));
    g_udp_peer.sin_family = AF_INET;
    g_udp_peer.sin_port   = htons(port);
    if (inet_pton(AF_INET, host_ipv4, &g_udp_peer.sin_addr) != 1) {
        close(fd);
        return -1;
    }
    return fd;
}

int32_t qr_posix_udp_send(int fd, const uint8_t *buf, uint32_t len) {
    ssize_t n = sendto(fd, buf, len, MSG_DONTWAIT, (const struct sockaddr *)&g_udp_peer, sizeof(g_udp_peer));
    return n > 0 ? (int32_t)n : -1;
}

int32_t qr_posix_udp_send_to(int fd, const uint8_t *buf, uint32_t len, uint32_t addr_be, uint16_t port_be) {
    struct sockaddr_in to;
    memset(&to, 0, sizeof(to));
    to.sin_family      = AF_INET;
    to.sin_addr.s_addr = addr_be;
    to.sin_port        = port_be;
    ssize_t n = sendto(fd, buf, len, MSG_DONTWAIT, (const struct sockaddr *)&to, sizeof(to));
    return n > 0 ? (int32_t)n : -1;
}

bool qr_posix_udp_parse_ipv4(const char *host_ipv4, uint16_t port, uint32_t *out_addr_be, uint16_t *out_port_be) {
    if (!host_ipv4 || !out_addr_be || !out_port_be) return false;
    struct in_addr addr;
    if (inet_pton(AF_INET, host_ipv4, &addr) != 1) return false;
    *out_addr_be = addr.s_addr;
    *out_port_be = htons(port);
    return true;
}

int qr_posix_udp_recv_batch(int fd, uint8_t *buf, uint32_t stride, QrRxInfo *info, unsigned count) {
    struct mmsghdr msgs[QR_RX_BATCH] = {0};
    struct iovec iov[QR_RX_BATCH];
    struct sockaddr_in from[QR_RX_BATCH];
    if (!count || count > QR_RX_BATCH) return -1;
    for (unsigned i = 0; i < count; ++i) {
        iov[i] = (struct iovec){ .iov_base = buf + (size_t)i * stride, .iov_len = stride };
        msgs[i].msg_hdr.msg_iov = &iov[i];
        msgs[i].msg_hdr.msg_iovlen = 1;
        msgs[i].msg_hdr.msg_name = &from[i];
        msgs[i].msg_hdr.msg_namelen = sizeof(from[i]);
    }
    int n = recvmmsg(fd, msgs, count, MSG_DONTWAIT, NULL);
    for (int i = 0; i < n; ++i) {
        info[i].len = (msgs[i].msg_hdr.msg_flags & MSG_TRUNC) ? 0 : msgs[i].msg_len;
        info[i].addr_be = from[i].sin_addr.s_addr;
        info[i].port_be = from[i].sin_port;
    }
    return n;
}

void qr_posix_udp_accept_peer(const QrRxInfo *info) {
    g_udp_peer.sin_addr.s_addr = info->addr_be;
    g_udp_peer.sin_port = info->port_be;
}

int qr_posix_poll2(int fd0, int fd1, int timeout_ms, bool *r0, bool *r1) {
    return qr_posix_ppoll3_us(fd0, fd1, -1, false, (uint64_t)timeout_ms * 1000, r0, r1, NULL);
}

int qr_posix_ppoll3_us(int udp_fd, int wl_fd, int usb_fd, bool want_write, uint64_t timeout_us, bool *r_udp, bool *r_wl, bool *r_usb) {
    return qr_posix_ppoll4_us(udp_fd, wl_fd, usb_fd, -1, want_write, timeout_us, r_udp, r_wl, r_usb, NULL);
}

int qr_posix_ppoll4_us(int udp_fd, int wl_fd, int usb_fd, int fence_fd, bool want_write, uint64_t timeout_us, bool *r_udp, bool *r_wl, bool *r_usb, bool *r_fence) {
    struct pollfd fds[4];
    int nfds = 0;
    int idx_udp = -1, idx_wl = -1, idx_usb = -1, idx_fence = -1;
    if (udp_fd >= 0) {
        idx_udp = nfds++;
        fds[idx_udp].fd = udp_fd; fds[idx_udp].events = POLLIN; fds[idx_udp].revents = 0;
    }
    if (wl_fd >= 0) {
        idx_wl = nfds++;
        fds[idx_wl].fd = wl_fd; fds[idx_wl].events = POLLIN | (want_write ? POLLOUT : 0); fds[idx_wl].revents = 0;
    }
    if (usb_fd >= 0) {
        idx_usb = nfds++;
        // Linux usbfs signals completed async URBs with POLLOUT!
        fds[idx_usb].fd = usb_fd; fds[idx_usb].events = POLLOUT; fds[idx_usb].revents = 0;
    }
    if (fence_fd >= 0) {
        idx_fence = nfds++;
        // DMA-BUF sync_file signals GPU decode/VPP completion with POLLIN!
        fds[idx_fence].fd = fence_fd; fds[idx_fence].events = POLLIN; fds[idx_fence].revents = 0;
    }
    const struct timespec timeout = {
        .tv_sec = (time_t)(timeout_us / 1000000),
        .tv_nsec = (long)(timeout_us % 1000000) * 1000,
    };
    int ret = ppoll(fds, (nfds_t)nfds, &timeout, NULL);
    if (r_udp)   *r_udp   = (ret > 0 && idx_udp   >= 0 && (fds[idx_udp].revents   & POLLIN) != 0);
    if (r_wl)    *r_wl    = (ret > 0 && idx_wl    >= 0 && (fds[idx_wl].revents    & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) != 0);
    if (r_usb)   *r_usb   = (ret > 0 && idx_usb   >= 0 && (fds[idx_usb].revents   & (POLLOUT | POLLERR | POLLHUP)) != 0);
    if (r_fence) *r_fence = (ret > 0 && idx_fence >= 0 && (fds[idx_fence].revents & (POLLIN | POLLERR | POLLHUP)) != 0);
    return ret;
}

// Returns: 1 = signaled cleanly, 0 = still pending, -1 = fence error (POLLERR/POLLNVAL/POLLHUP)
int qr_posix_fence_poll_status(int fence_fd) {
    if (fence_fd < 0) return 1;
    struct pollfd pfd = { .fd = fence_fd, .events = POLLIN, .revents = 0 };
    int r = poll(&pfd, 1, 0);
    if (r < 0) return (errno == EINTR) ? 0 : -1;
    if (r == 0) return 0;
    if (pfd.revents & (POLLERR | POLLNVAL | POLLHUP)) return -1;
    return (pfd.revents & POLLIN) ? 1 : 0;
}

bool qr_posix_fence_signaled(int fence_fd) {
    return qr_posix_fence_poll_status(fence_fd) == 1;
}

void qr_posix_close_fd(int fd) {
    if (fd >= 0) close(fd);
}

uint64_t qr_posix_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;
}

bool qr_posix_lock_memory(void) {
    // Only lock current pages (never MCL_FUTURE, which breaks subsequent GPU/Wayland mmaps under 8 MiB RLIMIT_MEMLOCK)
    return mlockall(MCL_CURRENT) == 0;
}

bool qr_posix_lock_range(const void *addr, size_t len) {
    if (!addr || len == 0) return false;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0) ps = 4096;
    uintptr_t start = (uintptr_t)addr & ~((uintptr_t)ps - 1u);
    uintptr_t end   = ((uintptr_t)addr + len + (uintptr_t)ps - 1u) & ~((uintptr_t)ps - 1u);
    if (end <= start) return false;
    (void)madvise((void *)start, (size_t)(end - start), MADV_WILLNEED);
    return mlock((const void *)start, (size_t)(end - start)) == 0;
}

void qr_posix_tune_realtime(void) {
    // 1. Slash Linux default 50,000 ns timer slack down to 1 ns (0% extra idle CPU!)
    (void)prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL);
    // 2. Try lightweight SCHED_RR (succeeds if RLIMIT_RTPRIO / rtkit grants RT)
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = 5;
    if (sched_setscheduler(0, SCHED_RR, &sp) != 0) {
        // 3. Otherwise boost CFS/BORE nice priority so input/audio/decode preempt >90% CPU jobs
        if (setpriority(PRIO_PROCESS, 0, -15) != 0) {
            if (setpriority(PRIO_PROCESS, 0, -10) != 0) {
                (void)setpriority(PRIO_PROCESS, 0, -5);
            }
        }
    }
}

void qr_posix_udp_set_busy_poll(int fd, int us) {
    if (fd < 0 || us <= 0) return;
#ifdef SO_BUSY_POLL
    (void)setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL, &us, sizeof(us));
#else
    (void)us;
#endif
}

// ---------------------------------------------------------------------------
// Optional Media/Decode GPU Clock Boost (--gpu-boost) with Async-Signal-Safe Restore
// ---------------------------------------------------------------------------

static char   g_boost_path[256];
static char   g_boost_orig[32];
static size_t g_boost_orig_len = 0;
static volatile sig_atomic_t g_boost_active = 0;

static bool read_sysfs_token(const char *path, char *out, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n <= 0) return false;
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ' || out[n - 1] == '\t')) {
        out[--n] = '\0';
    }
    return n > 0;
}

static int write_sysfs_token(const char *path, const char *val, size_t len) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    ssize_t w = write(fd, val, len);
    int err = (w < 0) ? errno : 0;
    close(fd);
    return (w == (ssize_t)len) ? 0 : -(err ? err : EIO);
}

void qr_posix_gpu_boost_restore(void) {
    if (!g_boost_active || g_boost_path[0] == '\0' || g_boost_orig_len == 0) return;
    g_boost_active = 0;
    int fd = open(g_boost_path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, g_boost_orig, g_boost_orig_len);
        close(fd);
    }
}

static void gpu_boost_signal_handler(int sig) {
    qr_posix_gpu_boost_restore();
    raise(sig);
}

static bool try_boost_pair(const char *min_path, const char *max_path, const char *fixed_target, int *out_err) {
    char orig[32];
    if (!read_sysfs_token(min_path, orig, sizeof(orig))) return false;
    char target[32];
    if (fixed_target) {
        snprintf(target, sizeof(target), "%s", fixed_target);
    } else {
        if (!read_sysfs_token(max_path, target, sizeof(target))) return false;
    }
    if (strcmp(orig, target) == 0) {
        fprintf(stderr, "[gpu-boost] Already at target (%s = %s)\n", min_path, target);
        return true;
    }
    int rc = write_sysfs_token(min_path, target, strlen(target));
    if (rc != 0) {
        if (out_err) *out_err = -rc;
        return false;
    }
    snprintf(g_boost_path, sizeof(g_boost_path), "%s", min_path);
    snprintf(g_boost_orig, sizeof(g_boost_orig), "%s", orig);
    g_boost_orig_len = strlen(g_boost_orig);
    g_boost_active = 1;

    atexit(qr_posix_gpu_boost_restore);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = gpu_boost_signal_handler;
    sa.sa_flags   = SA_RESETHAND;
    sigaction(SIGINT,  &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    fprintf(stderr, "[gpu-boost] Boosted %s: %s -> %s (auto-restores on exit)\n", min_path, orig, target);
    return true;
}

bool qr_posix_gpu_boost_enable(void) {
    int last_err = 0;
    char p_min[256], p_max[256];
    char blocked_path[256] = {0};

    for (int card = 0; card < 4; card++) {
        // 1. Intel xe Media GT (gt1 = dedicated VDBox/VeBox engine on Lunar Lake / Meteor Lake / Battlemage)
        snprintf(p_min, sizeof(p_min), "/sys/class/drm/card%d/device/tile0/gt1/freq0/min_freq", card);
        snprintf(p_max, sizeof(p_max), "/sys/class/drm/card%d/device/tile0/gt1/freq0/rp0_freq", card);
        if (access(p_min, F_OK) == 0) {
            if (try_boost_pair(p_min, p_max, NULL, &last_err)) return true;
            if (blocked_path[0] == '\0') snprintf(blocked_path, sizeof(blocked_path), "%s", p_min);
        }

        // 2. Intel xe Render/Primary GT fallback (gt0) if no separate Media GT exists
        snprintf(p_min, sizeof(p_min), "/sys/class/drm/card%d/device/tile0/gt0/freq0/min_freq", card);
        snprintf(p_max, sizeof(p_max), "/sys/class/drm/card%d/device/tile0/gt0/freq0/rp0_freq", card);
        if (access(p_min, F_OK) == 0 && blocked_path[0] == '\0') {
            if (try_boost_pair(p_min, p_max, NULL, &last_err)) return true;
            if (blocked_path[0] == '\0') snprintf(blocked_path, sizeof(blocked_path), "%s", p_min);
        }

        // 3. Legacy Intel i915 (Media gt1 or primary gt_min_freq_mhz)
        snprintf(p_min, sizeof(p_min), "/sys/class/drm/card%d/gt/gt1/rps_min_freq_mhz", card);
        snprintf(p_max, sizeof(p_max), "/sys/class/drm/card%d/gt/gt1/rps_RP0_freq_mhz", card);
        if (access(p_min, F_OK) == 0) {
            if (try_boost_pair(p_min, p_max, NULL, &last_err)) return true;
            if (blocked_path[0] == '\0') snprintf(blocked_path, sizeof(blocked_path), "%s", p_min);
        }
        snprintf(p_min, sizeof(p_min), "/sys/class/drm/card%d/gt_min_freq_mhz", card);
        snprintf(p_max, sizeof(p_max), "/sys/class/drm/card%d/gt_RP0_freq_mhz", card);
        if (access(p_min, F_OK) == 0) {
            if (try_boost_pair(p_min, p_max, NULL, &last_err)) return true;
            if (blocked_path[0] == '\0') snprintf(blocked_path, sizeof(blocked_path), "%s", p_min);
        }

        // 4. AMD amdgpu DPM performance level
        snprintf(p_min, sizeof(p_min), "/sys/class/drm/card%d/device/power_dpm_force_performance_level", card);
        if (access(p_min, F_OK) == 0) {
            if (try_boost_pair(p_min, NULL, "high", &last_err)) return true;
            if (blocked_path[0] == '\0') snprintf(blocked_path, sizeof(blocked_path), "%s", p_min);
        }
    }

    if (blocked_path[0] != '\0' && (last_err == EACCES || last_err == EPERM)) {
        fprintf(stderr, "[gpu-boost] Permission denied writing %s (run a udev rule or: sudo chmod g+w %s && sudo chgrp wheel %s)\n",
                blocked_path, blocked_path, blocked_path);
    } else {
        fprintf(stderr, "[gpu-boost] No supported GPU frequency sysfs node found\n");
    }
    return false;
}
