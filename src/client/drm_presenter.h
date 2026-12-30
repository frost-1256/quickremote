#ifndef QUICKREMOTE_DRM_PRESENTER_H
#define QUICKREMOTE_DRM_PRESENTER_H

#include <stdint.h>
#include <stdbool.h>
#include "va_hevc_dec.h"
#include "wl_presenter.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QrDrmPresenter QrDrmPresenter;

// Creates compositor-less TTY DRM/KMS Atomic + VRR + libseat + libinput presenter
QrDrmPresenter *qr_drm_create(void);
void            qr_drm_destroy(QrDrmPresenter *p);

// Pollable libinput fd (for event-driven wakeup, 0% busy-wait)
int  qr_drm_get_input_fd(const QrDrmPresenter *p);
bool qr_drm_dispatch_input(QrDrmPresenter *p);
bool qr_drm_pop_event(QrDrmPresenter *p, QrWlEvent *out_ev);

// Zero-copy DMA-BUF atomic flip directly to Xe2 primary plane (1680x1050 -> 1920x1200 HW scaler + VRR!)
uint32_t qr_drm_busy_slots(const QrDrmPresenter *p);
bool qr_drm_present_dmabuf(QrDrmPresenter *p, const QrDecodedFrame *frame);

#ifdef __cplusplus
}
#endif

#endif // QUICKREMOTE_DRM_PRESENTER_H
