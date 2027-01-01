#ifndef QUICKREMOTE_WIN_CAPTURE_NVENC_H
#define QUICKREMOTE_WIN_CAPTURE_NVENC_H

#include <stdint.h>
#include <stdbool.h>
#include "win_usb_bridge.h"
#include "win_audio_wasapi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    QR_CAP_OK_FRAME       = 0,
    QR_CAP_OK_CURSOR_ONLY = 1,
    QR_CAP_TIMEOUT        = 2,
    QR_CAP_ACCESS_LOST    = 3,
    QR_CAP_ERROR          = -1
} QrCaptureStatus;

typedef struct {
    int16_t  x;
    int16_t  y;
    uint16_t hotspot_x;
    uint16_t hotspot_y;
    uint16_t width;
    uint16_t height;
    bool     visible;
    bool     pos_changed;
    bool     shape_changed;
    uint32_t shape_rgba_len;
    const uint8_t *shape_rgba; // Owned by QrServerEngine until next capture call
} QrCursorState;

typedef struct {
    const uint8_t *bitstream;
    uint32_t       bitstream_len;
    uint32_t       encode_us;
    uint32_t       capture_us;
    bool           is_idr;
} QrEncodedFrame;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate_bps;
    bool     chroma_444;
    uint32_t num_slices; // 1 or 4
} QrEncoderConfig;

typedef struct QrServerEngine QrServerEngine;

// Sets thread desktop to current active input desktop (Default / Winlogon / UAC)
bool qr_win_switch_input_desktop(void);

// Raises process/thread priority for low-jitter capture without starving user workloads
void qr_win_set_low_latency_priority(void);

// Creates DXGI Desktop Duplication + D3D11 + NVENC Async HEVC engine
QrServerEngine *qr_engine_create(const QrEncoderConfig *cfg, uint32_t *out_w, uint32_t *out_h);
void            qr_engine_destroy(QrServerEngine *eng);

// Re-acquires DXGI OutputDuplication after desktop switch (lock screen / UAC)
bool qr_engine_reacquire_duplication(QrServerEngine *eng);

// Dynamically updates NVENC target bitrate without restarting session or forcing IDR
bool qr_engine_set_bitrate(QrServerEngine *eng, uint32_t new_bitrate_bps);

// Dynamically switches NVENC chroma mode (4:4:4 Desktop <-> 4:2:0 Game) keeping DXGI alive
bool qr_engine_set_chroma_444(QrServerEngine *eng, bool chroma_444);

// Toggles strict CBR + 1.2-frame VBV (--ull) vs VBR to eliminate 3D camera-flick VBV bursts
bool qr_engine_set_low_latency(QrServerEngine *eng, bool low_latency);

// Triggers Windows Secure Attention Sequence (Ctrl+Alt+Del via sas.dll SendSAS)
bool qr_win_send_sas(void);

// Event-driven capture + VRAM DMA copy + NVENC Async encode (zero busy-wait)
QrCaptureStatus qr_engine_capture_and_encode(
    QrServerEngine *eng,
    uint32_t        timeout_ms,
    bool            force_idr,
    QrEncodedFrame *out_frame,
    QrCursorState  *out_cursor
);

// Unlocks bitstream buffer returned by qr_engine_capture_and_encode
void qr_engine_unlock_bitstream(QrServerEngine *eng);

// Input injection (Win32 SendInput: ScanCode keyboard, abs/rel mouse, wheel)
void qr_win_inject_mouse_abs(int32_t norm_x, int32_t norm_y);
void qr_win_inject_mouse_rel(int32_t dx, int32_t dy);
void qr_win_inject_mouse_button(uint16_t button_mask, bool down);
void qr_win_inject_mouse_button_at(uint16_t button_mask, bool down, bool has_abs, int32_t norm_x, int32_t norm_y);
void qr_win_inject_mouse_wheel(int32_t delta_y, int32_t delta_x);
void qr_win_inject_key_scancode(uint16_t scancode, bool extended, bool down);
bool qr_win_get_cursor_info(int16_t *out_x, int16_t *out_y, bool *out_visible);
bool qr_win_is_cursor_locked(void);
void qr_win_note_mouse_motion(void);

// Minimal Winsock2 UDP helpers (avoids Zig/Win32 socket ABI boilerplate)
typedef struct QrUdpSocket QrUdpSocket;
typedef struct {
    uint32_t ipv4_be;
    uint16_t port_be;
} QrPeerAddr;

QrUdpSocket *qr_udp_bind(uint16_t port);
void         qr_udp_close(QrUdpSocket *sock);
int32_t      qr_udp_recv_from(QrUdpSocket *sock, uint8_t *buf, uint32_t cap, uint32_t timeout_ms, QrPeerAddr *out_peer);
int32_t      qr_udp_send_to(QrUdpSocket *sock, const uint8_t *buf, uint32_t len, const QrPeerAddr *peer);
int32_t      qr_udp_send_uso_batch(QrUdpSocket *sock, const uint8_t *buf, uint32_t pkt_len, uint32_t pkt_count, const QrPeerAddr *peer);
bool         qr_udp_parse_ipv4(const char *ipv4_str, uint16_t port, QrPeerAddr *out_peer);
uint64_t     qr_win_now_us(void);
void         qr_win_sleep_us(uint32_t us);
void         qr_win_boost_input_thread(void);
// Wake monitor from Windows Display Sleep (VIDEOIDLE) and keep display awake while streaming
void         qr_win_wake_display(void);
void         qr_win_set_display_awake(bool awake);
// Force-reencode last staging frame (used for P-frame self-test & NACK IDR)
QrCaptureStatus qr_engine_encode_current_staging(QrServerEngine *eng, bool force_idr, QrEncodedFrame *out_frame);

#ifdef __cplusplus
}
#endif

#endif // QUICKREMOTE_WIN_CAPTURE_NVENC_H
