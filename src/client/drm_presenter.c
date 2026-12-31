#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <linux/input-event-codes.h>

#include <xf86drm.h>
#include <xf86drmMode.h>
#include <libseat.h>
#include <libinput.h>

#include "drm_presenter.h"

#define QR_DRM_EV_CAP     256
#define QR_DRM_FB_CACHE   16
#define QR_DRM_MAX_DEVS   32

typedef struct {
    int dev_id;
    int fd;
} SeatDev;

typedef struct {
    int      dmabuf_fd;
    uint32_t handle;
    uint32_t generation;
    uint32_t fb_id;
    uint32_t w, h, drm_format;
    uint64_t mod;
} CachedFb;

struct QrDrmPresenter {
    struct libseat  *seat;
    bool             seat_active;
    int              drm_fd;
    int              drm_dev_id;

    uint32_t         conn_id;
    uint32_t         crtc_id;
    uint32_t         plane_id;
    uint32_t         mode_blob_id;
    drmModeModeInfo  mode;
    drmModeCrtc     *saved_crtc;
    bool             first_modeset;
    drmModeAtomicReq *request;
    uint32_t         current_slot, previous_slot;

    // Atomic property IDs
    uint32_t prop_conn_crtc_id;
    uint32_t prop_crtc_active;
    uint32_t prop_crtc_mode_id;
    uint32_t prop_crtc_vrr;
    uint32_t prop_plane_fb_id;
    uint32_t prop_plane_crtc_id;
    uint32_t prop_plane_src_x;
    uint32_t prop_plane_src_y;
    uint32_t prop_plane_src_w;
    uint32_t prop_plane_src_h;
    uint32_t prop_plane_crtc_x;
    uint32_t prop_plane_crtc_y;
    uint32_t prop_plane_crtc_w;
    uint32_t prop_plane_crtc_h;

    CachedFb fb_cache[QR_DRM_FB_CACHE];

    // libinput raw evdev input
    struct libinput *li;
    SeatDev          input_devs[QR_DRM_MAX_DEVS];
    int              input_dev_count;
    double           ptr_x;
    double           ptr_y;
    bool             mod_ctrl;
    bool             mod_alt;
    bool             closed;

    QrWlEvent        ev_q[QR_DRM_EV_CAP];
    uint32_t         ev_head;
    uint32_t         ev_tail;
};

static void push_ev(QrDrmPresenter *p, QrWlEvent ev) {
    uint32_t next = (p->ev_head + 1) % QR_DRM_EV_CAP;
    if (next == p->ev_tail) return;
    p->ev_q[p->ev_head] = ev;
    p->ev_head = next;
}

static uint16_t linux_key_to_win_scancode(uint32_t key, bool *out_extended) {
    *out_extended = false;
    if (key >= 1 && key <= 88) return (uint16_t)key;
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
// libseat & libinput callbacks
// ---------------------------------------------------------------------------

static void on_seat_enable(struct libseat *seat, void *data) {
    (void)seat;
    QrDrmPresenter *p = (QrDrmPresenter *)data;
    p->seat_active = true;
}
static void on_seat_disable(struct libseat *seat, void *data) {
    QrDrmPresenter *p = (QrDrmPresenter *)data;
    p->seat_active = false;
    libseat_disable_seat(seat);
}
static const struct libseat_seat_listener seat_listener = {
    .enable_seat  = on_seat_enable,
    .disable_seat = on_seat_disable,
};

static int li_open_restricted(const char *path, int flags, void *user_data) {
    (void)flags;
    QrDrmPresenter *p = (QrDrmPresenter *)user_data;
    if (!p->seat || p->input_dev_count >= QR_DRM_MAX_DEVS) return -EACCES;
    int fd = -1;
    int dev_id = libseat_open_device(p->seat, path, &fd);
    if (dev_id < 0 || fd < 0) return -EACCES;
    p->input_devs[p->input_dev_count++] = (SeatDev){ .dev_id = dev_id, .fd = fd };
    return fd;
}
static void li_close_restricted(int fd, void *user_data) {
    QrDrmPresenter *p = (QrDrmPresenter *)user_data;
    for (int i = 0; i < p->input_dev_count; i++) {
        if (p->input_devs[i].fd == fd) {
            if (p->seat) libseat_close_device(p->seat, p->input_devs[i].dev_id);
            close(fd);
            p->input_devs[i] = p->input_devs[--p->input_dev_count];
            return;
        }
    }
    close(fd);
}
static const struct libinput_interface li_iface = {
    .open_restricted  = li_open_restricted,
    .close_restricted = li_close_restricted,
};

// ---------------------------------------------------------------------------
// DRM Atomic helpers
// ---------------------------------------------------------------------------

static uint32_t find_prop_id(int fd, uint32_t obj_id, uint32_t obj_type, const char *name) {
    drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj_id, obj_type);
    if (!props) return 0;
    uint32_t found = 0;
    for (uint32_t i = 0; i < props->count_props; i++) {
        drmModePropertyRes *pr = drmModeGetProperty(fd, props->props[i]);
        if (pr) {
            if (strcmp(pr->name, name) == 0) found = pr->prop_id;
            drmModeFreeProperty(pr);
            if (found) break;
        }
    }
    drmModeFreeObjectProperties(props);
    return found;
}

static bool init_drm_kms(QrDrmPresenter *p) {
    const char *cards[] = { "/dev/dri/card1", "/dev/dri/card0" };
    for (size_t c = 0; c < 2; c++) {
        int fd = -1;
        int dev_id = libseat_open_device(p->seat, cards[c], &fd);
        if (dev_id < 0 || fd < 0) continue;
        drmModeRes *res = drmModeGetResources(fd);
        if (res && res->count_connectors > 0 && res->count_crtcs > 0) {
            drmModeFreeResources(res);
            p->drm_fd = fd;
            p->drm_dev_id = dev_id;
            break;
        }
        if (res) drmModeFreeResources(res);
        libseat_close_device(p->seat, dev_id);
        close(fd);
    }
    if (p->drm_fd < 0) {
        fprintf(stderr, "[drm] Failed to open any DRM KMS card via libseat\n");
        return false;
    }

    drmSetClientCap(p->drm_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    drmSetClientCap(p->drm_fd, DRM_CLIENT_CAP_ATOMIC, 1);

    drmModeRes *res = drmModeGetResources(p->drm_fd);
    if (!res) return false;

    drmModeConnector *conn = NULL;
    for (int i = 0; i < res->count_connectors; i++) {
        drmModeConnector *c = drmModeGetConnector(p->drm_fd, res->connectors[i]);
        if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
            conn = c;
            break;
        }
        if (c) drmModeFreeConnector(c);
    }
    if (!conn) {
        drmModeFreeResources(res);
        fprintf(stderr, "[drm] No connected DRM display output found\n");
        return false;
    }

    p->conn_id = conn->connector_id;
    p->mode    = conn->modes[0];
    for (int i = 0; i < conn->count_modes; i++) {
        if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
            p->mode = conn->modes[i];
            break;
        }
    }

    // Pick CRTC
    uint32_t crtc_idx = 0;
    if (conn->encoder_id) {
        drmModeEncoder *enc = drmModeGetEncoder(p->drm_fd, conn->encoder_id);
        if (enc) {
            if (enc->crtc_id) p->crtc_id = enc->crtc_id;
            drmModeFreeEncoder(enc);
        }
    }
    if (!p->crtc_id && res->count_crtcs > 0) p->crtc_id = res->crtcs[0];
    for (int i = 0; i < res->count_crtcs; i++) {
        if (res->crtcs[i] == p->crtc_id) { crtc_idx = (uint32_t)i; break; }
    }
    p->saved_crtc = drmModeGetCrtc(p->drm_fd, p->crtc_id);
    drmModeFreeConnector(conn);
    drmModeFreeResources(res);

    // Find Primary Plane for this CRTC
    drmModePlaneRes *pres = drmModeGetPlaneResources(p->drm_fd);
    if (!pres) return false;
    for (uint32_t i = 0; i < pres->count_planes; i++) {
        drmModePlane *pl = drmModeGetPlane(p->drm_fd, pres->planes[i]);
        if (!pl) continue;
        if ((pl->possible_crtcs & (1u << crtc_idx)) != 0) {
            drmModeObjectProperties *props = drmModeObjectGetProperties(p->drm_fd, pl->plane_id, DRM_MODE_OBJECT_PLANE);
            if (props) {
                for (uint32_t j = 0; j < props->count_props; j++) {
                    drmModePropertyRes *pr = drmModeGetProperty(p->drm_fd, props->props[j]);
                    if (pr) {
                        if (strcmp(pr->name, "type") == 0 && props->prop_values[j] == DRM_PLANE_TYPE_PRIMARY) {
                            p->plane_id = pl->plane_id;
                        }
                        drmModeFreeProperty(pr);
                    }
                }
                drmModeFreeObjectProperties(props);
            }
        }
        drmModeFreePlane(pl);
        if (p->plane_id) break;
    }
    drmModeFreePlaneResources(pres);
    if (!p->plane_id) {
        fprintf(stderr, "[drm] No primary plane found for CRTC %u\n", p->crtc_id);
        return false;
    }

    drmModeCreatePropertyBlob(p->drm_fd, &p->mode, sizeof(p->mode), &p->mode_blob_id);

    p->prop_conn_crtc_id  = find_prop_id(p->drm_fd, p->conn_id,  DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
    p->prop_crtc_active   = find_prop_id(p->drm_fd, p->crtc_id,  DRM_MODE_OBJECT_CRTC,      "ACTIVE");
    p->prop_crtc_mode_id  = find_prop_id(p->drm_fd, p->crtc_id,  DRM_MODE_OBJECT_CRTC,      "MODE_ID");
    p->prop_crtc_vrr      = find_prop_id(p->drm_fd, p->crtc_id,  DRM_MODE_OBJECT_CRTC,      "VRR_ENABLED");
    p->prop_plane_fb_id   = find_prop_id(p->drm_fd, p->plane_id, DRM_MODE_OBJECT_PLANE,     "FB_ID");
    p->prop_plane_crtc_id = find_prop_id(p->drm_fd, p->plane_id, DRM_MODE_OBJECT_PLANE,     "CRTC_ID");
    p->prop_plane_src_x   = find_prop_id(p->drm_fd, p->plane_id, DRM_MODE_OBJECT_PLANE,     "SRC_X");
    p->prop_plane_src_y   = find_prop_id(p->drm_fd, p->plane_id, DRM_MODE_OBJECT_PLANE,     "SRC_Y");
    p->prop_plane_src_w   = find_prop_id(p->drm_fd, p->plane_id, DRM_MODE_OBJECT_PLANE,     "SRC_W");
    p->prop_plane_src_h   = find_prop_id(p->drm_fd, p->plane_id, DRM_MODE_OBJECT_PLANE,     "SRC_H");
    p->prop_plane_crtc_x  = find_prop_id(p->drm_fd, p->plane_id, DRM_MODE_OBJECT_PLANE,     "CRTC_X");
    p->prop_plane_crtc_y  = find_prop_id(p->drm_fd, p->plane_id, DRM_MODE_OBJECT_PLANE,     "CRTC_Y");
    p->prop_plane_crtc_w  = find_prop_id(p->drm_fd, p->plane_id, DRM_MODE_OBJECT_PLANE,     "CRTC_W");
    p->prop_plane_crtc_h  = find_prop_id(p->drm_fd, p->plane_id, DRM_MODE_OBJECT_PLANE,     "CRTC_H");

    p->first_modeset = true;
    p->ptr_x = (double)p->mode.hdisplay * 0.5;
    p->ptr_y = (double)p->mode.vdisplay * 0.5;
    fprintf(stderr, "[drm] Atomic KMS ready: %ux%u@%uHz conn=%u crtc=%u plane=%u vrr_prop=%u\n",
            p->mode.hdisplay, p->mode.vdisplay, p->mode.vrefresh,
            p->conn_id, p->crtc_id, p->plane_id, p->prop_crtc_vrr);
    return true;
}

static void init_libinput(QrDrmPresenter *p) {
    p->li = libinput_path_create_context(&li_iface, p);
    if (!p->li) return;
    DIR *d = opendir("/dev/input");
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0) continue;
        char path[256];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);
        libinput_path_add_device(p->li, path);
    }
    closedir(d);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

QrDrmPresenter *qr_drm_create(void) {
    QrDrmPresenter *p = (QrDrmPresenter *)calloc(1, sizeof(QrDrmPresenter));
    if (!p) return NULL;
    p->drm_fd = -1;
    p->drm_dev_id = -1;
    for (int i = 0; i < QR_DRM_FB_CACHE; i++) p->fb_cache[i].dmabuf_fd = -1;

    p->seat = libseat_open_seat(&seat_listener, p);
    if (!p->seat) {
        fprintf(stderr, "[drm] libseat_open_seat failed (run from a TTY with seatd/logind active)\n");
        free(p);
        return NULL;
    }
    for (int i = 0; i < 20 && !p->seat_active; i++) {
        libseat_dispatch(p->seat, 50);
    }
    if (!p->seat_active || !init_drm_kms(p)) {
        qr_drm_destroy(p);
        return NULL;
    }
    p->request = drmModeAtomicAlloc();
    if (!p->request) { qr_drm_destroy(p); return NULL; }
    init_libinput(p);
    return p;
}

void qr_drm_destroy(QrDrmPresenter *p) {
    if (!p) return;
    if (p->request) drmModeAtomicFree(p->request);
    if (p->li) libinput_unref(p->li);
    for (int i = 0; i < QR_DRM_FB_CACHE; i++) {
        if (p->fb_cache[i].fb_id) drmModeRmFB(p->drm_fd, p->fb_cache[i].fb_id);
        if (p->fb_cache[i].handle) {
            struct drm_gem_close gc = { .handle = p->fb_cache[i].handle };
            drmIoctl(p->drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
        }
    }
    if (p->saved_crtc && p->drm_fd >= 0) {
        drmModeSetCrtc(p->drm_fd, p->saved_crtc->crtc_id, p->saved_crtc->buffer_id,
                       p->saved_crtc->x, p->saved_crtc->y, &p->conn_id, 1, &p->saved_crtc->mode);
        drmModeFreeCrtc(p->saved_crtc);
    }
    if (p->mode_blob_id && p->drm_fd >= 0) drmModeDestroyPropertyBlob(p->drm_fd, p->mode_blob_id);
    if (p->drm_fd >= 0) {
        if (p->seat && p->drm_dev_id >= 0) libseat_close_device(p->seat, p->drm_dev_id);
        close(p->drm_fd);
    }
    if (p->seat) libseat_close_seat(p->seat);
    free(p);
}

int qr_drm_get_input_fd(const QrDrmPresenter *p) {
    return (p && p->li) ? libinput_get_fd(p->li) : -1;
}

bool qr_drm_dispatch_input(QrDrmPresenter *p) {
    if (!p) return false;
    if (p->seat) libseat_dispatch(p->seat, 0);
    if (!p->li) return !p->closed;

    libinput_dispatch(p->li);
    struct libinput_event *ev;
    while ((ev = libinput_get_event(p->li)) != NULL) {
        enum libinput_event_type t = libinput_event_get_type(ev);
        if (t == LIBINPUT_EVENT_KEYBOARD_KEY) {
            struct libinput_event_keyboard *ke = libinput_event_get_keyboard_event(ev);
            uint32_t key = libinput_event_keyboard_get_key(ke);
            bool down = (libinput_event_keyboard_get_key_state(ke) == LIBINPUT_KEY_STATE_PRESSED);
            if (key == KEY_LEFTCTRL || key == KEY_RIGHTCTRL) p->mod_ctrl = down;
            if (key == KEY_LEFTALT  || key == KEY_RIGHTALT)  p->mod_alt  = down;
            if (down && p->mod_ctrl && p->mod_alt) {
                if (key == KEY_Q) {
                    p->closed = true;
                    push_ev(p, (QrWlEvent){ .type = QR_WL_EV_QUIT });
                } else if (key == KEY_M) {
                    push_ev(p, (QrWlEvent){ .type = QR_WL_EV_TOGGLE_CHROMA });
                } else if (key == KEY_END) {
                    push_ev(p, (QrWlEvent){ .type = QR_WL_EV_SEND_SAS });
                }
            } else {
                bool ext = false;
                uint16_t sc = linux_key_to_win_scancode(key, &ext);
                if (sc != 0) {
                    push_ev(p, (QrWlEvent){
                        .type  = QR_WL_EV_KEY,
                        .code  = sc,
                        .flags = (uint8_t)((ext ? 1 : 0) | (down ? 2 : 0)),
                    });
                }
            }
        } else if (t == LIBINPUT_EVENT_POINTER_MOTION) {
            struct libinput_event_pointer *pe = libinput_event_get_pointer_event(ev);
            p->ptr_x += libinput_event_pointer_get_dx(pe);
            p->ptr_y += libinput_event_pointer_get_dy(pe);
            if (p->ptr_x < 0) p->ptr_x = 0;
            if (p->ptr_y < 0) p->ptr_y = 0;
            if (p->ptr_x >= p->mode.hdisplay) p->ptr_x = (double)p->mode.hdisplay - 1.0;
            if (p->ptr_y >= p->mode.vdisplay) p->ptr_y = (double)p->mode.vdisplay - 1.0;
            int32_t nx = (int32_t)(((p->ptr_x + 0.5) / (double)p->mode.hdisplay) * 65535.0);
            int32_t ny = (int32_t)(((p->ptr_y + 0.5) / (double)p->mode.vdisplay) * 65535.0);
            push_ev(p, (QrWlEvent){ .type = QR_WL_EV_MOUSE_ABS, .x = nx, .y = ny });
        } else if (t == LIBINPUT_EVENT_POINTER_BUTTON) {
            struct libinput_event_pointer *pe = libinput_event_get_pointer_event(ev);
            uint32_t btn = libinput_event_pointer_get_button(pe);
            bool down = (libinput_event_pointer_get_button_state(pe) == LIBINPUT_BUTTON_STATE_PRESSED);
            uint16_t mask = (btn == BTN_LEFT) ? 1
                          : (btn == BTN_RIGHT) ? 2
                          : (btn == BTN_MIDDLE) ? 4
                          : (btn == BTN_SIDE || btn == BTN_BACK) ? 8
                          : (btn == BTN_EXTRA || btn == BTN_FORWARD) ? 16
                          : 0;
            if (mask) push_ev(p, (QrWlEvent){ .type = QR_WL_EV_MOUSE_BUTTON, .code = mask, .flags = down ? 1 : 0 });
        } else if (t == LIBINPUT_EVENT_POINTER_SCROLL_WHEEL || t == LIBINPUT_EVENT_POINTER_SCROLL_FINGER) {
            struct libinput_event_pointer *pe = libinput_event_get_pointer_event(ev);
            if (libinput_event_pointer_has_axis(pe, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL)) {
                double v = libinput_event_pointer_get_scroll_value(pe, LIBINPUT_POINTER_AXIS_SCROLL_VERTICAL);
                int32_t dy = (int32_t)(-v * 12.0);
                if (dy != 0) push_ev(p, (QrWlEvent){ .type = QR_WL_EV_MOUSE_WHEEL, .y = dy });
            }
        }
        libinput_event_destroy(ev);
    }
    return !p->closed;
}

bool qr_drm_pop_event(QrDrmPresenter *p, QrWlEvent *out_ev) {
    if (!p || p->ev_head == p->ev_tail) return false;
    *out_ev = p->ev_q[p->ev_tail];
    p->ev_tail = (p->ev_tail + 1) % QR_DRM_EV_CAP;
    return true;
}

uint32_t qr_drm_busy_slots(const QrDrmPresenter *p) {
    // A nonblocking commit may still be waiting for vblank. EBUSY must
    // preserve both the previous scanout and the accepted pending flip.
    return p->previous_slot | p->current_slot;
}

bool qr_drm_present_dmabuf(QrDrmPresenter *p, const QrDecodedFrame *frame) {
    if (!p || !frame || !p->seat_active || frame->slot_index >= QR_DRM_FB_CACHE) return false;

    CachedFb *cf = &p->fb_cache[frame->slot_index];
    if (!cf->fb_id || cf->generation != frame->pool_generation || cf->dmabuf_fd != frame->dmabuf_fd || cf->w != frame->width ||
        cf->h != frame->height || cf->drm_format != frame->drm_format || cf->mod != frame->drm_modifier) {
        if (cf->fb_id) { drmModeRmFB(p->drm_fd, cf->fb_id); cf->fb_id = 0; }
        if (cf->handle) {
            struct drm_gem_close gc = { .handle = cf->handle };
            drmIoctl(p->drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
            cf->handle = 0;
        }
        uint32_t h = 0;
        if (drmPrimeFDToHandle(p->drm_fd, frame->dmabuf_fd, &h) != 0) return false;

        uint32_t handles[4] = {0}, pitches[4] = {0}, offsets[4] = {0};
        uint64_t mods[4] = {0};
        for (uint32_t i = 0; i < frame->num_planes && i < 4; i++) {
            handles[i] = h;
            pitches[i] = frame->pitch[i];
            offsets[i] = frame->offset[i];
            mods[i]    = frame->drm_modifier;
        }
        uint32_t fb_id = 0;
        if (drmModeAddFB2WithModifiers(p->drm_fd, frame->width, frame->height, frame->drm_format,
                                       handles, pitches, offsets, mods, &fb_id, DRM_MODE_FB_MODIFIERS) != 0) {
            struct drm_gem_close gc = { .handle = h };
            drmIoctl(p->drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
            return false;
        }
        cf->generation = frame->pool_generation;
        cf->dmabuf_fd  = frame->dmabuf_fd;
        cf->handle     = h;
        cf->fb_id      = fb_id;
        cf->w          = frame->width;
        cf->h          = frame->height;
        cf->drm_format = frame->drm_format;
        cf->mod        = frame->drm_modifier;
    }

    drmModeAtomicReq *req = p->request;
    drmModeAtomicSetCursor(req, 0);

    uint32_t flags = DRM_MODE_ATOMIC_NONBLOCK;
    if (p->first_modeset) {
        flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
        drmModeAtomicAddProperty(req, p->conn_id, p->prop_conn_crtc_id, p->crtc_id);
        drmModeAtomicAddProperty(req, p->crtc_id, p->prop_crtc_active,  1);
        drmModeAtomicAddProperty(req, p->crtc_id, p->prop_crtc_mode_id, p->mode_blob_id);
        if (p->prop_crtc_vrr) drmModeAtomicAddProperty(req, p->crtc_id, p->prop_crtc_vrr, 1);
    }

    drmModeAtomicAddProperty(req, p->plane_id, p->prop_plane_fb_id,   cf->fb_id);
    drmModeAtomicAddProperty(req, p->plane_id, p->prop_plane_crtc_id, p->crtc_id);
    drmModeAtomicAddProperty(req, p->plane_id, p->prop_plane_src_x,   0);
    drmModeAtomicAddProperty(req, p->plane_id, p->prop_plane_src_y,   0);
    drmModeAtomicAddProperty(req, p->plane_id, p->prop_plane_src_w,   (uint64_t)frame->width << 16);
    drmModeAtomicAddProperty(req, p->plane_id, p->prop_plane_src_h,   (uint64_t)frame->height << 16);
    drmModeAtomicAddProperty(req, p->plane_id, p->prop_plane_crtc_x,  0);
    drmModeAtomicAddProperty(req, p->plane_id, p->prop_plane_crtc_y,  0);
    drmModeAtomicAddProperty(req, p->plane_id, p->prop_plane_crtc_w,  p->mode.hdisplay);
    drmModeAtomicAddProperty(req, p->plane_id, p->prop_plane_crtc_h,  p->mode.vdisplay);

    int rc = drmModeAtomicCommit(p->drm_fd, req, flags, NULL);
    if (rc != 0) return false;
    p->first_modeset = false;
    p->previous_slot = p->current_slot;
    p->current_slot = 1u << frame->slot_index;
    return true;
}
