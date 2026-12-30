#ifndef QUICKREMOTE_USB_USBFS_H
#define QUICKREMOTE_USB_USBFS_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QrUsbExporter QrUsbExporter;

// Lists all locally attached Linux USB devices from sysfs (VID:PID, busid, speed, product)
void qr_usb_list_devices(void);

// Creates a pure Linux usbfs USB/IP v1.1.1 exporter for the given selector ("VID:PID" or sysfs busid e.g. "3-4")
QrUsbExporter *qr_usb_create(const char *selector);
void           qr_usb_destroy(QrUsbExporter *exp);

// Returns pollable usbfs fd (POLLOUT fires when async URB finishes), or -1 if not yet imported
int qr_usb_get_fd(const QrUsbExporter *exp);

// Resets USB/IP session state (called when Win11 usbip-win2 opens a fresh TCP connection)
void qr_usb_on_reset(QrUsbExporter *exp);

// Feeds incoming bytes from the reliable UsbStream channel (OP_REQ_*, USBIP_CMD_SUBMIT/UNLINK)
void qr_usb_feed_rx(QrUsbExporter *exp, const uint8_t *data, uint32_t len);

// Reaps any completed async URBs from usbfs (non-blocking USBDEVFS_REAPURBNDELAY)
void qr_usb_reap_urbs(QrUsbExporter *exp);

// Drains outbound USB/IP reply bytes destined for the reliable UsbStream channel
uint32_t qr_usb_pop_tx(QrUsbExporter *exp, uint8_t *dst, uint32_t cap);
uint32_t qr_usb_tx_pending(const QrUsbExporter *exp);

#ifdef __cplusplus
}
#endif

#endif // QUICKREMOTE_USB_USBFS_H
