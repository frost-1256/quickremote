#ifndef QUICKREMOTE_WL_PRESENTER_H
#define QUICKREMOTE_WL_PRESENTER_H

#include <stdint.h>
#include <stdbool.h>
#include "va_hevc_dec.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QR_RX_BATCH 16

typedef enum {
    QR_WL_EV_NONE         = 0,
    QR_WL_EV_MOUSE_ABS    = 1,
    QR_WL_EV_MOUSE_REL    = 2,
    QR_WL_EV_MOUSE_BUTTON = 3,
    QR_WL_EV_MOUSE_WHEEL  = 4,
    QR_WL_EV_KEY          = 5,
    QR_WL_EV_QUIT         = 6,
    QR_WL_EV_TOGGLE_FS    = 7,
    QR_WL_EV_TOGGLE_CHROMA = 8,
    QR_WL_EV_SEND_SAS     = 9,
    QR_WL_EV_TOGGLE_SHADOW = 10
} QrWlEventType;

typedef struct {
    QrWlEventType type;
    uint16_t      code;     // Windows Set-1 ScanCode (key) or button mask (1=L,2=R,4=M)
    uint8_t       flags;    // KEY: bit0=extended, bit1=down; BUTTON: bit0=down
    int32_t       x;
    int32_t       y;
} QrWlEvent;

typedef struct QrWlPresenter QrWlPresenter;

typedef struct {
    uint32_t len;
    uint32_t addr_be;
    uint16_t port_be;
    uint16_t _pad;
} QrRxInfo;

QrWlPresenter *qr_wl_create(uint32_t initial_w, uint32_t initial_h, bool fullscreen, bool capture_on_start);
void           qr_wl_destroy(QrWlPresenter *p);

// Wayland display fd & compositor-owned buffer mask
int      qr_wl_get_fd(const QrWlPresenter *p);
uint32_t qr_wl_busy_slots(const QrWlPresenter *p);

// Event-driven Wayland dispatch & key repeat (0% CPU busy-wait)
int      qr_wl_prepare_poll(QrWlPresenter *p, bool *writable);
bool     qr_wl_dispatch_pending(QrWlPresenter *p, bool readable);
uint64_t qr_wl_next_repeat_us(const QrWlPresenter *p, uint64_t now_us);
void     qr_wl_tick_repeat(QrWlPresenter *p, uint64_t now_us);
bool     qr_wl_pop_event(QrWlPresenter *p, QrWlEvent *out_ev);

// Enable Wayland wp_linux_drm_syncobj_v1 Explicit Sync if compositor supports it (returns true when active)
bool qr_wl_enable_explicit_sync(QrWlPresenter *p, int drm_fd);

// Zero-copy DMA-BUF present (caches wl_buffer per decoder pool slot)
bool qr_wl_present_dmabuf(QrWlPresenter *p, const QrDecodedFrame *frame);

// Async Wayland subsurface hardware cursor overlay (visible during mouse lock capture)
void qr_wl_set_remote_cursor_pos(QrWlPresenter *p, int32_t srv_x, int32_t srv_y, uint32_t srv_w, uint32_t srv_h, bool visible);
void qr_wl_set_remote_rel_lock(QrWlPresenter *p, bool locked);
void qr_wl_set_remote_cursor_shape(QrWlPresenter *p, uint16_t w, uint16_t h, uint16_t hot_x, uint16_t hot_y, const uint8_t *bgra, uint32_t len);

// Zero-3D-GPU Wayland subsurface Performance Overlay (toggled with Ctrl+Alt+O; detached when OFF for Direct Scanout)
bool qr_wl_hud_visible(const QrWlPresenter *p);
bool qr_wl_is_rel_locked(const QrWlPresenter *p);
bool qr_wl_is_captured(const QrWlPresenter *p);
void qr_wl_set_hud_visible(QrWlPresenter *p, bool visible);
void qr_wl_update_hud(QrWlPresenter *p, const char *text);

// Minimal POSIX Non-Blocking UDP helpers (recvmmsg batch + verified peer tracking)
int      qr_posix_udp_connect(const char *host_ipv4, uint16_t port);
int32_t  qr_posix_udp_send(int fd, const uint8_t *buf, uint32_t len);
int32_t  qr_posix_udp_send_to(int fd, const uint8_t *buf, uint32_t len, uint32_t addr_be, uint16_t port_be);
bool     qr_posix_udp_parse_ipv4(const char *host_ipv4, uint16_t port, uint32_t *out_addr_be, uint16_t *out_port_be);
int      qr_posix_udp_recv_batch(int fd, uint8_t *buf, uint32_t stride, QrRxInfo *info, unsigned count);
void     qr_posix_udp_accept_peer(const QrRxInfo *info);
int      qr_posix_poll2(int fd0, int fd1, int timeout_ms, bool *r0, bool *r1);
int      qr_posix_ppoll3_us(int udp_fd, int wl_fd, int usb_fd, bool want_write, uint64_t timeout_us, bool *r_udp, bool *r_wl, bool *r_usb);
int      qr_posix_ppoll4_us(int udp_fd, int wl_fd, int usb_fd, int fence_fd, bool want_write, uint64_t timeout_us, bool *r_udp, bool *r_wl, bool *r_usb, bool *r_fence);
int      qr_posix_fence_poll_status(int fence_fd);
bool     qr_posix_fence_signaled(int fence_fd);
void     qr_posix_close_fd(int fd);
uint64_t qr_posix_now_us(void);
bool     qr_posix_lock_memory(void);
bool     qr_posix_lock_range(const void *addr, size_t len);
void     qr_posix_tune_realtime(void);
void     qr_posix_udp_set_busy_poll(int fd, int us);
bool     qr_posix_gpu_boost_enable(void);
void     qr_posix_gpu_boost_restore(void);

#ifdef __cplusplus
}
#endif

#endif // QUICKREMOTE_WL_PRESENTER_H
