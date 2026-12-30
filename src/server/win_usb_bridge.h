#ifndef QUICKREMOTE_WIN_USB_BRIDGE_H
#define QUICKREMOTE_WIN_USB_BRIDGE_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QrWinUsbBridge QrWinUsbBridge;

// Creates a loopback-only (127.0.0.1:port, default 3240) non-blocking TCP listener for usbip-win2
QrWinUsbBridge *qr_win_usb_bridge_create(uint16_t port);
void            qr_win_usb_bridge_destroy(QrWinUsbBridge *b);

// Polls listener (accepts new local usbip.exe client) and checks connection health.
// Sets *out_new_conn = true if a brand-new local TCP client just connected (caller should RESET UsbStream).
// Sets *out_closed   = true if the active local TCP client disconnected.
void qr_win_usb_bridge_poll(QrWinUsbBridge *b, bool *out_new_conn, bool *out_closed);

bool    qr_win_usb_bridge_has_client(const QrWinUsbBridge *b);
int32_t qr_win_usb_bridge_recv(QrWinUsbBridge *b, uint8_t *dst, uint32_t cap);
int32_t qr_win_usb_bridge_send(QrWinUsbBridge *b, const uint8_t *src, uint32_t len);
void    qr_win_usb_bridge_close_client(QrWinUsbBridge *b);

#ifdef __cplusplus
}
#endif

#endif // QUICKREMOTE_WIN_USB_BRIDGE_H
