#ifndef QUICKREMOTE_PW_AUDIO_H
#define QUICKREMOTE_PW_AUDIO_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct QrPwAudio QrPwAudio;

// Creates ultra-low-latency PipeWire native (5ms quantum) + Opus decoder playback stream.
QrPwAudio *qr_audio_create(void);
void       qr_audio_destroy(QrPwAudio *a);

// Pushes a received 5ms (240 samples @ 48kHz stereo) Opus packet from the UDP RX loop.
// Thread-safe, non-blocking, zero heap allocations.
void qr_audio_push_opus(
    QrPwAudio     *a,
    uint32_t       seq,
    const uint8_t *opus_data,
    uint32_t       opus_len,
    bool           stream_reset
);

// Pushes a received 5ms (240 samples @ 48kHz stereo = 960B) uncompressed PCM16 packet (0-ns decode!).
void qr_audio_push_pcm16(
    QrPwAudio     *a,
    uint32_t       seq,
    const uint8_t *pcm16_data,
    uint32_t       pcm16_len,
    bool           stream_reset
);

#ifdef __cplusplus
}
#endif

#endif // QUICKREMOTE_PW_AUDIO_H
