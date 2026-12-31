#ifndef QUICKREMOTE_VA_HEVC_DEC_H
#define QUICKREMOTE_VA_HEVC_DEC_H

#include <stdint.h>
#include <stdbool.h>
#include <va/va.h>
#include <va/va_drmcommon.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int      dmabuf_fd;       // Owned by decoder pool (do NOT close)
    int      fence_fd;        // Optional exported DMA-BUF sync_file fd (caller must close if >= 0; -1 if already synced)
    uint32_t width;
    uint32_t height;
    uint32_t drm_format;      // DRM_FORMAT_NV12 / XYUV8888 / XRGB8888 ...
    uint64_t drm_modifier;
    uint32_t num_planes;
    uint32_t offset[4];
    uint32_t pitch[4];
    uint32_t decode_us;
    uint32_t sync_us; // vaSyncSurface portion of decode_us
    uint32_t vpp_us;
    uint32_t pool_generation;
    uint32_t slot_index;      // Stable index in surface pool (for wl_buffer cache!)
    int32_t  poc;
} QrDecodedFrame;

typedef struct QrVaHevcDecoder QrVaHevcDecoder;

// Opens /dev/dri/renderD128 and initializes libva (iHD).
// Actual VA context & DMA-BUF surface pool are created/recreated automatically when SPS arrives.
QrVaHevcDecoder *qr_dec_create(bool use_vpp_hq_scale, uint32_t vpp_out_w, uint32_t vpp_out_h);
void             qr_dec_destroy(QrVaHevcDecoder *dec);
// Only for headless submission benchmarks without a DMA-BUF consumer.
void             qr_dec_set_async(QrVaHevcDecoder *dec, bool enable);
// Export DMA-BUF sync_file fence right after vaEndPicture (non-blocking GPU completion for Explicit Sync / ppoll)
void             qr_dec_set_fence_export(QrVaHevcDecoder *dec, bool enable);
// Hardware VeBox Shadow Boost / High-Contrast (0=OFF, 1=Dark Detail, 2=Strong Dark Boost; 0% 3D GPU)
void             qr_dec_set_shadow_boost(QrVaHevcDecoder *dec, uint8_t level);
uint8_t          qr_dec_get_shadow_boost(const QrVaHevcDecoder *dec);
int              qr_dec_get_drm_fd(const QrVaHevcDecoder *dec);
void qr_dec_set_service(QrVaHevcDecoder *dec, void (*service)(void *), void *ctx);

// Decodes one Annex-B access unit (containing optional VPS/SPS/PPS + 1..N slice NALs).
// Zero reordering: returns immediately with the decoded frame's cached DMA-BUF descriptor.
bool qr_dec_decode_frame(
    QrVaHevcDecoder *dec,
    const uint8_t   *annexb_data,
    uint32_t         annexb_len,
    uint32_t         compositor_slots,
    QrDecodedFrame  *out_frame
);

// Returns total number of cached surface slots (stable for wl_buffer caching)
uint32_t qr_dec_pool_size(const QrVaHevcDecoder *dec);

#ifdef __cplusplus
}
#endif

#endif // QUICKREMOTE_VA_HEVC_DEC_H
