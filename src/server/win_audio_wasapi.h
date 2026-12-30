#ifndef QUICKREMOTE_WIN_AUDIO_WASAPI_H
#define QUICKREMOTE_WIN_AUDIO_WASAPI_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QR_AUDIO_SAMPLE_RATE    48000
#define QR_AUDIO_CHANNELS       2
#define QR_AUDIO_FRAME_SAMPLES  240   /* 5.0 ms @ 48 kHz */
#define QR_AUDIO_PCM16_BYTES    (QR_AUDIO_FRAME_SAMPLES * QR_AUDIO_CHANNELS * 2) /* 960 B */
#define QR_AUDIO_MAX_PACKET     1024

typedef struct QrWinAudio QrWinAudio;

// Creates WASAPI loopback + Opus RESTRICTED_LOWDELAY (5ms, 160kbps) or 0-ns PCM16 capture.
// Must be created, polled, and destroyed on the same dedicated audio thread (COM MTA).
QrWinAudio *qr_win_audio_create(void);
bool        qr_win_audio_wait(QrWinAudio *a);
void        qr_win_audio_suspend(QrWinAudio *a);
void        qr_win_audio_destroy(QrWinAudio *a);

// Polls WASAPI loopback and emits one 5ms frame as Opus (raw_pcm16=false) or raw 960B PCM16 (raw_pcm16=true).
int32_t qr_win_audio_poll_frame(
    QrWinAudio *a,
    bool        raw_pcm16,
    uint8_t    *out_buf,
    uint32_t    out_cap,
    bool       *out_stream_reset
);

// Compatibility wrapper for Opus encoding.
int32_t qr_win_audio_poll_opus(
    QrWinAudio *a,
    uint8_t    *out_buf,
    uint32_t    out_cap,
    bool       *out_stream_reset
);

// Raises current thread priority to Pro Audio / Time Critical for low-jitter capture.
void qr_win_audio_boost_thread(void);

#ifdef __cplusplus
}
#endif

#endif // QUICKREMOTE_WIN_AUDIO_WASAPI_H
