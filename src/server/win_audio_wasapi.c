#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <avrt.h>
#include <math.h>
#ifdef __AVX2__
#include <immintrin.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <opus.h>
#include "win_audio_wasapi.h"

// Local GUID constants (avoids MinGW uuid linkage issues)
static const GUID QR_CLSID_MMDeviceEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, { 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E }
};
static const GUID QR_IID_IMMDeviceEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, { 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6 }
};
static const GUID QR_IID_IAudioClient = {
    0x1CB9AD4C, 0xDBFA, 0x4C32, { 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2 }
};
static const GUID QR_IID_IAudioCaptureClient = {
    0xC8ADBD64, 0xE71E, 0x48A0, { 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17 }
};
static const GUID QR_SUBTYPE_IEEE_FLOAT = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 }
};
static const GUID QR_SUBTYPE_PCM = {
    0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 }
};

#define FIFO_CAP_FRAMES 4800 /* 100ms @ 48kHz stereo */
#define SILENCE_FRAMES_TO_DTX 40 /* 40 * 5ms = 200ms tail before pausing TX */

struct QrWinAudio {
    bool                  com_inited;
    IMMDeviceEnumerator  *enumerator;
    IMMDevice            *device;
    IAudioClient         *client;
    IAudioCaptureClient  *capture;
    OpusEncoder          *opus;
    HANDLE                ready;

    uint32_t              src_rate;
    uint16_t              src_channels;
    uint16_t              src_bits;
    bool                  src_is_float;

    // Resampler state (only active when Windows mix rate != 48000 Hz)
    double                rs_phase;
    float                 rs_prev_l;
    float                 rs_prev_r;

    // 48kHz stereo float32 FIFO (interleaved L, R)
    float                 fifo[FIFO_CAP_FRAMES * 2];
    uint32_t              fifo_head;
    uint32_t              fifo_count; // frames in fifo

    // Silence DTX state
    uint32_t              silent_run;
    bool                  in_silence;
    uint64_t              last_reopen_tick;
};

static void wasapi_close_device(QrWinAudio *a) {
    if (a->client)  { IAudioClient_Stop(a->client); }
    if (a->capture) { IAudioCaptureClient_Release(a->capture); a->capture = NULL; }
    if (a->client)  { IAudioClient_Release(a->client); a->client = NULL; }
    if (a->device)  { IMMDevice_Release(a->device); a->device = NULL; }
    if (a->ready) { CloseHandle(a->ready); a->ready = NULL; }
    a->fifo_head = a->fifo_count = 0;
    a->rs_prev_l = a->rs_prev_r = 0;
    a->rs_phase   = 0.0;
}

static bool wasapi_try_open(QrWinAudio *a, bool event_mode) {
    wasapi_close_device(a);
    if (!a->enumerator) return false;

    HRESULT hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(a->enumerator, eRender, eConsole, &a->device);
    if (FAILED(hr) || !a->device) {
        hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(a->enumerator, eRender, eMultimedia, &a->device);
        if (FAILED(hr) || !a->device) return false;
    }

    hr = IMMDevice_Activate(a->device, &QR_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&a->client);
    if (FAILED(hr) || !a->client) {
        wasapi_close_device(a);
        return false;
    }

    WAVEFORMATEX *wfx = NULL;
    hr = IAudioClient_GetMixFormat(a->client, &wfx);
    if (FAILED(hr) || !wfx) {
        wasapi_close_device(a);
        return false;
    }

    a->src_rate     = wfx->nSamplesPerSec;
    a->src_channels = wfx->nChannels;
    a->src_bits     = wfx->wBitsPerSample;
    a->src_is_float = false;
    if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        a->src_is_float = true;
    } else if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
        const WAVEFORMATEXTENSIBLE *wfxe = (const WAVEFORMATEXTENSIBLE *)wfx;
        if (memcmp(&wfxe->SubFormat, &QR_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) == 0) {
            a->src_is_float = true;
        } else if (memcmp(&wfxe->SubFormat, &QR_SUBTYPE_PCM, sizeof(GUID)) == 0) {
            a->src_is_float = false;
        }
    }

    // The allocation duration is not the engine period. Ask for an event
    // on each ready packet without changing the shared endpoint period.
    if (event_mode) a->ready = CreateEventW(NULL, FALSE, FALSE, NULL);
    hr = IAudioClient_Initialize(
        a->client,
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_LOOPBACK | (a->ready ? AUDCLNT_STREAMFLAGS_EVENTCALLBACK : 0),
        200000,
        0,
        wfx,
        NULL
    );
    CoTaskMemFree(wfx);
    if (FAILED(hr)) {
        fprintf(stderr, "[audio] WASAPI Initialize(LOOPBACK) failed: 0x%08lx\n", (unsigned long)hr);
        wasapi_close_device(a);
        return false;
    }

    hr = IAudioClient_GetService(a->client, &QR_IID_IAudioCaptureClient, (void **)&a->capture);
    if (FAILED(hr) || !a->capture) {
        wasapi_close_device(a);
        return false;
    }

    if (a->ready && FAILED(IAudioClient_SetEventHandle(a->client, a->ready))) {
        wasapi_close_device(a);
        return false;
    }
    hr = IAudioClient_Start(a->client);
    if (FAILED(hr)) {
        wasapi_close_device(a);
        return false;
    }

    fprintf(stderr, "[audio] WASAPI Loopback active: %lu Hz %u ch %u-bit %s -> Opus 48kHz 5ms 160kbps (RESTRICTED_LOWDELAY)\n",
            (unsigned long)a->src_rate, (unsigned)a->src_channels, (unsigned)a->src_bits,
            a->src_is_float ? "float32" : "pcm");
    REFERENCE_TIME period = 0;
    if (SUCCEEDED(IAudioClient_GetDevicePeriod(a->client, &period, NULL)))
        fprintf(stderr, "[audio] default period %lld us, wake=%s\n",
                (long long)(period / 10), a->ready ? "event" : "timer");
    a->in_silence = true;
    a->silent_run = SILENCE_FRAMES_TO_DTX;
    return true;
}

static bool wasapi_open_default(QrWinAudio *a) {
    return wasapi_try_open(a, true) || wasapi_try_open(a, false);
}

bool qr_win_audio_wait(QrWinAudio *a) {
    if (!a->ready) return false;
    // Timeout keeps shutdown and endpoint invalidation bounded on silence.
    return WaitForSingleObject(a->ready, 25) != WAIT_FAILED;
}

void qr_win_audio_suspend(QrWinAudio *a) {
    wasapi_close_device(a);
    a->last_reopen_tick = 0;
}

void qr_win_audio_boost_thread(void) {
    DWORD task_idx = 0;
    HANDLE av = AvSetMmThreadCharacteristicsA("Pro Audio", &task_idx);
    if (av) {
        AvSetMmThreadPriority(av, AVRT_PRIORITY_HIGH);
    } else {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }
    SetThreadPriorityBoost(GetCurrentThread(), FALSE);
}

QrWinAudio *qr_win_audio_create(void) {
    QrWinAudio *a = (QrWinAudio *)calloc(1, sizeof(QrWinAudio));
    if (!a) return NULL;

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) {
        a->com_inited = SUCCEEDED(hr);
    } else {
        free(a);
        return NULL;
    }

    hr = CoCreateInstance(
        &QR_CLSID_MMDeviceEnumerator,
        NULL,
        CLSCTX_ALL,
        &QR_IID_IMMDeviceEnumerator,
        (void **)&a->enumerator
    );
    if (FAILED(hr) || !a->enumerator) {
        fprintf(stderr, "[audio] CoCreateInstance(MMDeviceEnumerator) failed: 0x%08lx\n", (unsigned long)hr);
        if (a->com_inited) CoUninitialize();
        free(a);
        return NULL;
    }

    int err = 0;
    a->opus = opus_encoder_create(QR_AUDIO_SAMPLE_RATE, QR_AUDIO_CHANNELS, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
    if (!a->opus || err != OPUS_OK) {
        fprintf(stderr, "[audio] opus_encoder_create failed: %d\n", err);
        IMMDeviceEnumerator_Release(a->enumerator);
        if (a->com_inited) CoUninitialize();
        free(a);
        return NULL;
    }
    opus_encoder_ctl(a->opus, OPUS_SET_BITRATE(160000));
    opus_encoder_ctl(a->opus, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(a->opus, OPUS_SET_VBR(1));
    opus_encoder_ctl(a->opus, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(a->opus, OPUS_SET_PACKET_LOSS_PERC(5));

    // Open lazily on the first active session.
    return a;
}

void qr_win_audio_destroy(QrWinAudio *a) {
    if (!a) return;
    wasapi_close_device(a);
    if (a->opus)       opus_encoder_destroy(a->opus);
    if (a->enumerator) IMMDeviceEnumerator_Release(a->enumerator);
    if (a->com_inited) CoUninitialize();
    free(a);
}

static inline void fifo_push_stereo(QrWinAudio *a, float l, float r) {
    if (a->fifo_count >= FIFO_CAP_FRAMES) {
        // Drop oldest 240 frames if consumer fell behind (never build latency!)
        uint32_t drop = QR_AUDIO_FRAME_SAMPLES;
        a->fifo_head = (a->fifo_head + drop) % FIFO_CAP_FRAMES;
        a->fifo_count -= drop;
    }
    uint32_t tail = a->fifo_head + a->fifo_count;
    if (tail >= FIFO_CAP_FRAMES) tail -= FIFO_CAP_FRAMES;
    a->fifo[tail * 2] = l;
    a->fifo[tail * 2 + 1] = r;
    a->fifo_count++;
}

static void ingest_wasapi_frames(QrWinAudio *a, const uint8_t *data, uint32_t num_frames, bool silent) {
    const uint32_t ch = a->src_channels;
    const bool need_resample = (a->src_rate != QR_AUDIO_SAMPLE_RATE && a->src_rate > 0);
    const double step = need_resample ? ((double)a->src_rate / (double)QR_AUDIO_SAMPLE_RATE) : 1.0;

    // Native Windows mix format. Two spans suffice even across a wrap.
    if (!need_resample && num_frames <= FIFO_CAP_FRAMES - a->fifo_count &&
        (silent || (ch == 2 && a->src_is_float && a->src_bits == 32 && data))) {
        uint32_t tail = (a->fifo_head + a->fifo_count) % FIFO_CAP_FRAMES;
        uint32_t n = FIFO_CAP_FRAMES - tail;
        if (n > num_frames) n = num_frames;
        const size_t first = (size_t)n * 2 * sizeof(float);
        const size_t rest = (size_t)(num_frames - n) * 2 * sizeof(float);
        if (silent) {
            memset(a->fifo + tail * 2, 0, first);
            if (rest) memset(a->fifo, 0, rest);
        } else {
            memcpy(a->fifo + tail * 2, data, first);
            if (rest) memcpy(a->fifo, data + first, rest);
        }
        a->fifo_count += num_frames;
        return;
    }
    for (uint32_t i = 0; i < num_frames; i++) {
        float l = 0.0f, r = 0.0f;
        if (!silent && data) {
            if (a->src_is_float && a->src_bits == 32) {
                const float *f = (const float *)data + (size_t)i * ch;
                if (ch == 1) {
                    l = r = f[0];
                } else if (ch == 2) {
                    l = f[0]; r = f[1];
                } else {
                    // Downmix multi-channel (5.1/7.1) FL/FR + FC + surrounds
                    l = f[0]; r = f[1];
                    if (ch >= 3) { float c = f[2] * 0.7071f; l += c; r += c; }
                    if (ch >= 6) { l += f[4] * 0.5f; r += f[5] * 0.5f; }
                }
            } else if (!a->src_is_float && a->src_bits == 16) {
                const int16_t *s = (const int16_t *)data + (size_t)i * ch;
                const float inv = 1.0f / 32768.0f;
                l = s[0] * inv;
                r = (ch >= 2 ? s[1] : s[0]) * inv;
            } else if (!a->src_is_float && a->src_bits == 32) {
                const int32_t *s = (const int32_t *)data + (size_t)i * ch;
                const float inv = 1.0f / 2147483648.0f;
                l = (float)s[0] * inv;
                r = (float)(ch >= 2 ? s[1] : s[0]) * inv;
            }
        }

        if (!need_resample) {
            fifo_push_stereo(a, l, r);
        } else {
            // Simple linear interpolation resampler (zero-latency, only used if rate != 48kHz)
            while (a->rs_phase < 1.0) {
                float t = (float)a->rs_phase;
                float ol = a->rs_prev_l + (l - a->rs_prev_l) * t;
                float or_ = a->rs_prev_r + (r - a->rs_prev_r) * t;
                fifo_push_stereo(a, ol, or_);
                a->rs_phase += step;
            }
            a->rs_phase -= 1.0;
            a->rs_prev_l = l;
            a->rs_prev_r = r;
        }
    }
}

static inline bool frame_audible(const float *frame) {
    const int count = QR_AUDIO_FRAME_SAMPLES * QR_AUDIO_CHANNELS;
#ifdef __AVX2__
    _Static_assert((QR_AUDIO_FRAME_SAMPLES * QR_AUDIO_CHANNELS) % 8 == 0, "whole AVX vectors");
    const __m256 sign = _mm256_set1_ps(-0.0f);
    const __m256 threshold = _mm256_set1_ps(1e-5f);
    for (int i = 0; i < count; i += 8) {
        __m256 mag = _mm256_andnot_ps(sign, _mm256_loadu_ps(frame + i));
        if (_mm256_movemask_ps(_mm256_cmp_ps(mag, threshold, _CMP_GE_OQ))) return true;
    }
#else
    for (int i = 0; i < count; ++i)
        if (fabsf(frame[i]) >= 1e-5f) return true;
#endif
    return false;
}

static inline void pack_pcm(const float *frame, uint8_t *out_buf) {
    const int count = QR_AUDIO_FRAME_SAMPLES * QR_AUDIO_CHANNELS;
#ifdef __AVX2__
    // cvtps_epi32 uses the same rounding mode as lrintf. Pack each
    // eight-sample group in interleaved stereo order, with unaligned stores.
    const __m256 lo = _mm256_set1_ps(-1.f), hi = _mm256_set1_ps(1.f);
    for (int i = 0; i < count; i += 8) {
        __m256 s = _mm256_loadu_ps(frame + i);
        // MAXPS would otherwise turn an invalid sample into full-scale audio.
        s = _mm256_and_ps(s, _mm256_cmp_ps(s, s, _CMP_ORD_Q));
        s = _mm256_min_ps(_mm256_max_ps(s, lo), hi);
        __m256i pcm = _mm256_cvtps_epi32(_mm256_mul_ps(s, _mm256_set1_ps(32767.f)));
        __m128i packed = _mm_packs_epi32(_mm256_castsi256_si128(pcm), _mm256_extracti128_si256(pcm, 1));
        _mm_storeu_si128((__m128i *)(out_buf + 2*i), packed);
    }
#else
    for (int i = 0; i < count; ++i) {
        float s = frame[i];
        if (isnan(s)) s = 0.f;
        else if (s > 1.f) s = 1.f;
        else if (s < -1.f) s = -1.f;
        int16_t sample = (int16_t)lrintf(s * 32767.f);
        memcpy(out_buf + 2*i, &sample, sizeof(sample));
    }
#endif
}

int32_t qr_win_audio_poll_frame(
    QrWinAudio *a,
    bool        raw_pcm16,
    uint8_t    *out_buf,
    uint32_t    out_cap,
    bool       *out_stream_reset
) {
    if (!a || !out_buf || out_cap < (raw_pcm16 ? QR_AUDIO_PCM16_BYTES : 64)) return -1;
    if (out_stream_reset) *out_stream_reset = false;

    // Auto-reopen default audio device if invalidated or unplugged (retry every 1s)
    if (!a->capture) {
        uint64_t now = GetTickCount64();
        if (now - a->last_reopen_tick >= 1000) {
            a->last_reopen_tick = now;
            if (wasapi_open_default(a)) a->last_reopen_tick = 0;
        }
        return 0;
    }

    // Drain any ready WASAPI loopback packets into our 48kHz stereo FIFO
    while (a->fifo_count < FIFO_CAP_FRAMES - 480) {
        UINT32 pkt_frames = 0;
        HRESULT hr = IAudioCaptureClient_GetNextPacketSize(a->capture, &pkt_frames);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
            fprintf(stderr, "[audio] WASAPI device invalidated (0x%08lx), will reopen default endpoint\n", (unsigned long)hr);
            wasapi_close_device(a);
            a->last_reopen_tick = 0;
            return 0;
        }
        if (FAILED(hr) || pkt_frames == 0) break;

        BYTE *data = NULL;
        UINT32 num_frames = 0;
        DWORD flags = 0;
        hr = IAudioCaptureClient_GetBuffer(a->capture, &data, &num_frames, &flags, NULL, NULL);
        if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
            wasapi_close_device(a);
            a->last_reopen_tick = 0;
            return 0;
        }
        if (FAILED(hr)) break;

        // A capture overrun is a real timeline discontinuity. Never splice
        // leftover partial PCM or resampler history onto a new audio segment.
        if (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) {
            a->fifo_head = a->fifo_count = 0;
            a->rs_prev_l = a->rs_prev_r = 0;
            a->rs_phase = 0;
            a->in_silence = true;
            a->silent_run = SILENCE_FRAMES_TO_DTX;
        }
        bool is_silent = ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0);
        if (num_frames > 0) {
            ingest_wasapi_frames(a, data, num_frames, is_silent);
        }
        IAudioCaptureClient_ReleaseBuffer(a->capture, num_frames);
    }

    // Emit one 5ms (240-sample) Opus frame if available
    while (a->fifo_count >= QR_AUDIO_FRAME_SAMPLES) {
        // Only whole 240-frame blocks are retired, so the encoder always
        // sees contiguous samples even when the ring wraps.
        _Static_assert(FIFO_CAP_FRAMES % QR_AUDIO_FRAME_SAMPLES == 0, "unaligned audio ring");
        const float *frame = a->fifo + a->fifo_head * 2;
        a->fifo_head = (a->fifo_head + QR_AUDIO_FRAME_SAMPLES) % FIFO_CAP_FRAMES;
        a->fifo_count -= QR_AUDIO_FRAME_SAMPLES;

        const bool audible = frame_audible(frame);
        if (!audible) {
            if (a->silent_run < SILENCE_FRAMES_TO_DTX) {
                a->silent_run++;
            } else {
                a->in_silence = true;
                continue; // 0% CPU & 0% UDP bandwidth during silence!
            }
        } else {
            if (a->in_silence) {
                a->in_silence = false;
                opus_encoder_ctl(a->opus, OPUS_RESET_STATE);
                if (out_stream_reset) *out_stream_reset = true;
            }
            a->silent_run = 0;
        }

        if (raw_pcm16) {
            pack_pcm(frame, out_buf);
            return QR_AUDIO_PCM16_BYTES;
        }

        opus_int32 n = opus_encode_float(
            a->opus,
            frame,
            QR_AUDIO_FRAME_SAMPLES,
            out_buf,
            (opus_int32)out_cap
        );
        if (n > 0) return (int32_t)n;
    }

    return 0;
}

int32_t qr_win_audio_poll_opus(
    QrWinAudio *a,
    uint8_t    *out_buf,
    uint32_t    out_cap,
    bool       *out_stream_reset
) {
    return qr_win_audio_poll_frame(a, false, out_buf, out_cap, out_stream_reset);
}
