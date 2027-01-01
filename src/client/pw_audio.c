#define _GNU_SOURCE
#include <stdatomic.h>
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "RT audio requires lock-free counters");
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <spa/param/audio/format-utils.h>
#include <pipewire/pipewire.h>
#include <opus/opus.h>

#include "pw_audio.h"

#define QR_PW_RATE          48000
#define QR_PW_CHANNELS      2
#define QR_PW_FRAME_SAMPLES 240  /* 5.0 ms @ 48 kHz */
#define QR_PW_PCM16_BYTES   (QR_PW_FRAME_SAMPLES * QR_PW_CHANNELS * 2) /* 960 B */
#define QR_PW_MAX_PKT       1024
#define QR_JITTER_SLOTS     64   /* 320 ms ring */
#define QR_MAX_TARGET       52   /* 260 ms, including paired wake margin */
#define QR_IDLE_TICKS       64
#define QR_JITTER_MASK      (QR_JITTER_SLOTS - 1)
#define QR_TARGET_FRAMES    3    /* covers 10 ms paired capture plus one lost packet */
#define QR_INCOMING_SLOTS (2 * QR_JITTER_SLOTS) /* paired redundancy */

typedef struct {
    uint32_t seq;
    uint16_t len;
    bool     valid;
    bool     reset;
    bool     is_pcm16;
    _Alignas(16) uint8_t data[QR_PW_MAX_PKT];
} AudioSlot;

struct QrPwAudio {
    struct pw_thread_loop *loop;
    struct pw_stream      *stream;
    OpusDecoder           *opus;

    // Single UDP producer, single PipeWire consumer. Only the consumer
    // touches the reorder buffer, decoder and playout state.
    _Atomic unsigned       write_pos;
    _Atomic unsigned       read_pos;
    AudioSlot              incoming[QR_INCOMING_SLOTS];
    AudioSlot              ring[QR_JITTER_SLOTS];
    uint32_t               next_seq;
    uint32_t               newest_seq;
    bool                   have_seq;
    bool                   priming;
    bool                   pending_reset;
    unsigned               waiting, target, clean, cooldown, gap;
    bool                   playing, concealed;
    float                  tail[2];

    // Residual PCM buffer to bridge 240-sample Opus frames to any PipeWire quantum
    float                  pcm_buf[QR_PW_FRAME_SAMPLES * QR_PW_CHANNELS];
    uint32_t               pcm_pos;
    uint32_t               pcm_len;
};

static inline int32_t seq_diff(uint32_t a, uint32_t b) {
    return (int32_t)(a - b);
}

static void drain_incoming(QrPwAudio *a) {
    unsigned r = atomic_load_explicit(&a->read_pos, memory_order_relaxed);
    const unsigned end = atomic_load_explicit(&a->write_pos, memory_order_acquire);
    if (r == end) return;
    // Snapshot the producer once to bound callback work even under a flood.
    for (; r != end; ++r) {
        const AudioSlot *in = &a->incoming[r & (QR_INCOMING_SLOTS - 1)];
        const uint32_t seq = in->seq;
        // A redundant reset must never rewind or clear queued successors.
        if (a->have_seq && seq_diff(seq, a->next_seq) < 0) continue;
        AudioSlot *existing = &a->ring[seq & QR_JITTER_MASK];
        if (a->have_seq && existing->valid && existing->seq == seq) continue;
        if (!a->have_seq || in->reset || seq_diff(seq, a->next_seq) >= QR_JITTER_SLOTS) {
            for (unsigned i = 0; i < QR_JITTER_SLOTS; ++i) a->ring[i].valid = false;
            a->next_seq = a->newest_seq = seq;
            a->have_seq = a->priming = true;
            a->pending_reset = true;
            a->target = QR_TARGET_FRAMES;
            a->waiting = a->clean = a->cooldown = a->gap = 0;
        }
        if (seq_diff(seq, a->newest_seq) > 0) {
            // Count playout ticks between new arrivals. Paired WASAPI wakes
            // give gap=2. Refresh the peak even when buffered PCM hid a stall.
            unsigned peak = a->gap < QR_MAX_TARGET ? a->gap : QR_MAX_TARGET;
            if (!a->priming && peak > QR_TARGET_FRAMES && peak >= a->target) {
                a->target = peak;
                a->clean = 0;
            }
            a->gap = 0;
            a->newest_seq = seq;
        }
        AudioSlot *dst = &a->ring[seq & QR_JITTER_MASK];
        dst->seq = seq;
        dst->len = in->len;
        dst->reset = in->reset;
        dst->is_pcm16 = in->is_pcm16;
        dst->valid = true;
        memcpy(dst->data, in->data, in->len);
    }
    atomic_store_explicit(&a->read_pos, r, memory_order_release);
}

// Linear bridge from the last output sample to the new waveform on every
// discontinuous transition. The ordinary uninterrupted path remains bit-exact.
static void bridge(QrPwAudio *a, float *pcm) {
    for (int i = 0; i < 96; ++i) {
        const float t = (float)i / 96.f;
        for (int c = 0; c < 2; ++c)
            pcm[2*i+c] = a->tail[c] * (1.f-t) + pcm[2*i+c] * t;
    }
}

static void decode_next_240(QrPwAudio *a, float *out) {
    if (a->have_seq) ++a->gap;
    drain_incoming(a);
    const size_t bytes = QR_PW_FRAME_SAMPLES * 2 * sizeof(float);
    int32_t span = seq_diff(a->newest_seq, a->next_seq) + 1;
    if (!a->have_seq || (a->priming && span < (int)a->target) || span <= 0) {
        // Do not consume a sequence number on a late WASAPI pair. Hold the
        // decoder state until data arrives, even when the graph outputs silence.
        if (a->have_seq && ++a->waiting >= QR_IDLE_TICKS) {
            a->have_seq = false;
            a->target = QR_TARGET_FRAMES;
        }
        memset(out, 0, bytes);
        if (a->playing) bridge(a, out);
        a->playing = false;
        a->tail[0] = a->tail[1] = 0;
        return;
    }

    // Recent maximum playout starvation in 5 ms ticks, decaying one tick
    // per clean second. A delayed burst already supplies the added cushion.
    if (!a->priming && a->waiting) {
        unsigned peak = QR_TARGET_FRAMES + a->waiting;
        if (peak > QR_MAX_TARGET) peak = QR_MAX_TARGET;
        if (peak > a->target) a->target = peak;
        a->clean = 0;
    } else if (++a->clean >= 200) {
        if (a->target > QR_TARGET_FRAMES) --a->target;
        a->clean = 0;
    }
    bool transition = !a->playing || a->pending_reset;
    a->priming = false;
    a->waiting = 0;
    if (a->pending_reset) {
        opus_decoder_ctl(a->opus, OPUS_RESET_STATE);
        a->pending_reset = false;
    }
    // At most one extra decode every 100 ms. Preserve Opus history while
    // gradually removing excess backlog, even after a long scheduler pause.
    if (a->cooldown) --a->cooldown;
    if (!a->cooldown && span > (int)a->target + 2) {
        AudioSlot *old = &a->ring[a->next_seq & QR_JITTER_MASK];
        bool valid = old->valid && old->seq == a->next_seq;
        if (!valid || !old->is_pcm16) {
            int skipped = opus_decode_float(a->opus, valid ? old->data : NULL, valid ? old->len : 0,
                                    out, QR_PW_FRAME_SAMPLES, 0);
            if (skipped != QR_PW_FRAME_SAMPLES) opus_decoder_ctl(a->opus, OPUS_RESET_STATE);
        }
        old->valid = false;
        ++a->next_seq;
        a->cooldown = 20;
        transition = true;
    }
    AudioSlot *slot = &a->ring[a->next_seq & QR_JITTER_MASK];
    bool valid = slot->valid && slot->seq == a->next_seq;
    int n = 0;
    if (valid && slot->is_pcm16 && slot->len == QR_PW_PCM16_BYTES) {
        // 0-ns codec decode: direct int16 -> float32 into mapped PipeWire buffer!
        const int16_t *src = (const int16_t *)slot->data;
        const float inv = 1.0f / 32768.0f;
        for (int i = 0; i < QR_PW_FRAME_SAMPLES * QR_PW_CHANNELS; i++) {
            out[i] = (float)src[i] * inv;
        }
        n = QR_PW_FRAME_SAMPLES;
    } else {
        n = opus_decode_float(a->opus, valid ? slot->data : NULL, valid ? slot->len : 0,
                              out, QR_PW_FRAME_SAMPLES, 0);
    }
    slot->valid = false;
    ++a->next_seq;
    if (n != QR_PW_FRAME_SAMPLES) {
        memset(out, 0, bytes);
        valid = false;
    }
    if (transition || !valid || a->concealed) bridge(a, out);
    a->concealed = !valid;
    a->playing = true;
    a->tail[0] = out[478];
    a->tail[1] = out[479];
}

static void on_pw_process(void *userdata) {
    QrPwAudio *a = (QrPwAudio *)userdata;
    struct pw_buffer *b = pw_stream_dequeue_buffer(a->stream);
    if (!b) return;

    struct spa_buffer *buf = b->buffer;
    float *dst = (float *)buf->datas[0].data;
    if (!dst) {
        pw_stream_queue_buffer(a->stream, b);
        return;
    }

    uint32_t stride = sizeof(float) * QR_PW_CHANNELS;
    uint32_t max_frames = buf->datas[0].maxsize / stride;
    // A missing request is not permission to fill the entire mapped pool.
    uint32_t n_frames = b->requested == 0 ? QR_PW_FRAME_SAMPLES :
        (b->requested < max_frames ? (uint32_t)b->requested : max_frames);
    if (n_frames > max_frames) n_frames = max_frames;

    uint32_t written = 0;
    while (written < n_frames) {
        if (a->pcm_pos >= a->pcm_len) {
            if (n_frames - written >= QR_PW_FRAME_SAMPLES) {
                decode_next_240(a, dst + written * QR_PW_CHANNELS);
                written += QR_PW_FRAME_SAMPLES;
                continue;
            }
            decode_next_240(a, a->pcm_buf);
            a->pcm_pos = 0;
            a->pcm_len = QR_PW_FRAME_SAMPLES;
        }
        uint32_t avail = a->pcm_len - a->pcm_pos;
        uint32_t take  = n_frames - written;
        if (take > avail) take = avail;
        memcpy(dst + written * QR_PW_CHANNELS,
               a->pcm_buf + a->pcm_pos * QR_PW_CHANNELS,
               take * stride);
        a->pcm_pos += take;
        written += take;
    }

    buf->datas[0].chunk->offset = 0;
    buf->datas[0].chunk->stride = (int32_t)stride;
    buf->datas[0].chunk->size   = written * stride;
    pw_stream_queue_buffer(a->stream, b);
}

static const struct pw_stream_events pw_events = {
    PW_VERSION_STREAM_EVENTS,
    .process = on_pw_process,
};

QrPwAudio *qr_audio_create(void) {
    static bool pw_inited = false;
    if (!pw_inited) {
        pw_init(NULL, NULL);
        pw_inited = true;
    }

    QrPwAudio *a = (QrPwAudio *)calloc(1, sizeof(QrPwAudio));
    if (!a) return NULL;
    atomic_init(&a->read_pos, 0);
    atomic_init(&a->write_pos, 0);
    a->priming = true;

    int err = 0;
    a->opus = opus_decoder_create(QR_PW_RATE, QR_PW_CHANNELS, &err);
    if (!a->opus || err != OPUS_OK) {
        fprintf(stderr, "[audio] opus_decoder_create failed: %d\n", err);
        free(a);
        return NULL;
    }

    a->loop = pw_thread_loop_new("quickremote-audio", NULL);
    if (!a->loop) {
        opus_decoder_destroy(a->opus);
        free(a);
        return NULL;
    }

    pw_thread_loop_lock(a->loop);

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE,     "Audio",
        PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_MEDIA_ROLE,     "Game",
        PW_KEY_APP_NAME,       "QuickRemote",
        PW_KEY_NODE_NAME,      "quickremote-audio",
        PW_KEY_NODE_LATENCY,   "240/48000",
        NULL
    );

    a->stream = pw_stream_new_simple(
        pw_thread_loop_get_loop(a->loop),
        "QuickRemote Audio",
        props,
        &pw_events,
        a
    );
    if (!a->stream) {
        pw_thread_loop_unlock(a->loop);
        pw_thread_loop_destroy(a->loop);
        opus_decoder_destroy(a->opus);
        free(a);
        return NULL;
    }

    uint8_t pod_buf[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    struct spa_audio_info_raw info = SPA_AUDIO_INFO_RAW_INIT(
        .format   = SPA_AUDIO_FORMAT_F32,
        .channels = QR_PW_CHANNELS,
        .rate     = QR_PW_RATE
    );
    const struct spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);

    int rc = pw_stream_connect(
        a->stream,
        PW_DIRECTION_OUTPUT,
        PW_ID_ANY,
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS,
        params,
        1
    );
    pw_thread_loop_unlock(a->loop);

    if (rc < 0 || pw_thread_loop_start(a->loop) < 0) {
        fprintf(stderr, "[audio] PipeWire stream connect/start failed (%d)\n", rc);
        qr_audio_destroy(a);
        return NULL;
    }

    fprintf(stderr, "[audio] PipeWire low-latency stream active (48kHz stereo, 5ms quantum, 15ms adaptive jitter target)\n");
    return a;
}

void qr_audio_destroy(QrPwAudio *a) {
    if (!a) return;
    if (a->loop) {
        pw_thread_loop_stop(a->loop);
        if (a->stream) {
            pw_stream_destroy(a->stream);
            a->stream = NULL;
        }
        pw_thread_loop_destroy(a->loop);
        a->loop = NULL;
    }
    if (a->opus) {
        opus_decoder_destroy(a->opus);
        a->opus = NULL;
    }
    free(a);
}

void qr_audio_push_opus(
    QrPwAudio     *a,
    uint32_t       seq,
    const uint8_t *opus_data,
    uint32_t       opus_len,
    bool           stream_reset
) {
    if (!a || !opus_data || opus_len == 0 || opus_len > QR_PW_MAX_PKT) return;

    const unsigned w = atomic_load_explicit(&a->write_pos, memory_order_relaxed);
    const unsigned r = atomic_load_explicit(&a->read_pos, memory_order_acquire);
    if (w - r >= QR_INCOMING_SLOTS) return;
    AudioSlot *sl = &a->incoming[w & (QR_INCOMING_SLOTS - 1)];
    sl->seq = seq;
    sl->len = (uint16_t)opus_len;
    sl->reset = stream_reset;
    sl->is_pcm16 = false;
    memcpy(sl->data, opus_data, opus_len);
    atomic_store_explicit(&a->write_pos, w + 1, memory_order_release);
}

void qr_audio_push_pcm16(
    QrPwAudio     *a,
    uint32_t       seq,
    const uint8_t *pcm16_data,
    uint32_t       pcm16_len,
    bool           stream_reset
) {
    if (!a || !pcm16_data || pcm16_len != QR_PW_PCM16_BYTES) return;

    const unsigned w = atomic_load_explicit(&a->write_pos, memory_order_relaxed);
    const unsigned r = atomic_load_explicit(&a->read_pos, memory_order_acquire);
    if (w - r >= QR_INCOMING_SLOTS) return;
    AudioSlot *sl = &a->incoming[w & (QR_INCOMING_SLOTS - 1)];
    sl->seq = seq;
    sl->len = (uint16_t)pcm16_len;
    sl->reset = stream_reset;
    sl->is_pcm16 = true;
    memcpy(sl->data, pcm16_data, pcm16_len);
    atomic_store_explicit(&a->write_pos, w + 1, memory_order_release);
}
