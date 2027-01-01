// Local, device-free test of the exact PipeWire playout path. Build standalone
// with the command in docs/low-layer-audit.md, without linking pw_audio.c twice.
#include "../client/pw_audio.c"
#include <assert.h>
#include <math.h>
#include <time.h>

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

int main(void) {
    QrPwAudio a = {0};
    int err;
    a.opus = opus_decoder_create(48000, 2, &err);
    assert(a.opus && err == OPUS_OK);
    OpusEncoder *enc = opus_encoder_create(48000, 2, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
    assert(enc && err == OPUS_OK);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(160000));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(5));

    float input[480], output[480];
    uint8_t packets[64][512];
    int len[64], redundancy = 0;
    for (int k = 0; k < 64; ++k) {
        for (int i = 0; i < 480; ++i) input[i] = .3f * sinf((k * 480 + i) * .031f);
        len[k] = opus_encode_float(enc, input, 240, packets[k], 512);
        assert(len[k] > 0);
        redundancy += opus_packet_has_lbrr(packets[k], len[k]);
    }

    qr_audio_push_opus(&a, 0, packets[0], len[0], true);
    uint64_t start = now_ns();
    double checksum = 0;
    for (unsigned i = 1; i <= 20000; ++i) {
        qr_audio_push_opus(&a, i, packets[i % 64], len[i % 64], false);
        decode_next_240(&a, output);
        checksum += output[45];
    }
    printf("push + decode %.1f ns, checksum %.8f, LBRR %d/64\n",
           (now_ns() - start) / 20000., checksum, redundancy);
    start = now_ns();
    for (int i = 0; i < 200000; ++i) decode_next_240(&a, output);
    printf("idle %.1f ns\n", (now_ns() - start) / 200000.);
    assert(!a.have_seq);

    // Cross both sequence and queue-counter wrap, including reordering.
    atomic_store(&a.read_pos, UINT32_MAX - 1);
    atomic_store(&a.write_pos, UINT32_MAX - 1);
    qr_audio_push_opus(&a, UINT32_MAX - 1, packets[0], len[0], true);
    decode_next_240(&a, output);
    assert(a.priming);
    for (int i = 0; i < 480; ++i) assert(output[i] == 0);
    qr_audio_push_opus(&a, 0, packets[2], len[2], false);
    qr_audio_push_opus(&a, UINT32_MAX, packets[1], len[1], false);
    for (int i = 0; i < 3; ++i) decode_next_240(&a, output);
    assert(a.next_seq == 1);

    // Conceal a gap, play the following packet, then enter idle.
    qr_audio_push_opus(&a, 2, packets[4], len[4], false);
    decode_next_240(&a, output);
    assert(a.next_seq == 2);
    decode_next_240(&a, output);
    assert(a.next_seq == 3);
    for (int i = 0; i < QR_IDLE_TICKS; ++i) decode_next_240(&a, output);
    assert(!a.have_seq);

    // Full jitter ring. Gradual catch-up must preserve decoder history.
    for (unsigned i = 0; i < QR_JITTER_SLOTS; ++i)
        qr_audio_push_opus(&a, 500 + i, packets[i], len[i], i == 0);
    decode_next_240(&a, output);
    assert(a.next_seq == 502 && !a.pending_reset);
    qr_audio_push_opus(&a, 500 + QR_JITTER_SLOTS, packets[32], len[32], false);
    decode_next_240(&a, output);
    assert(a.next_seq == 503);
    for (int i = 0; i < 480; ++i) assert(isfinite(output[i]));

    // An isolated loss in either half of a WASAPI pair must match clean PCM.
    QrPwAudio ref = {0}, red = {0};
    ref.opus = opus_decoder_create(48000, 2, &err);
    red.opus = opus_decoder_create(48000, 2, &err);
    float expected[480];
    unsigned recovered = 0;
    for (unsigned tick = 0; tick < 2000; ++tick) {
        if (!(tick & 1)) for (unsigned k = tick; k < tick + 2; ++k) {
            qr_audio_push_opus(&ref, k, packets[k%64], len[k%64], k == 0);
            if (k % 17 == 0) { ++recovered; continue; }
            if (k) qr_audio_push_opus(&red, k-1, packets[(k-1)%64], len[(k-1)%64], k == 1);
            qr_audio_push_opus(&red, k, packets[k%64], len[k%64], k == 0);
        }
        decode_next_240(&ref, expected);
        decode_next_240(&red, output);
        assert(!memcmp(expected, output, sizeof(expected)));
    }
    printf("Isolated drops %u, 2000 bit-identical PCM blocks\n", recovered);
    opus_decoder_destroy(ref.opus);
    opus_decoder_destroy(red.opus);

    // Continuous 440 Hz, paired wakes, deterministic random loss and 40 ms
    // delivery stalls. Test every adjacent stereo sample including boundaries.
    QrPwAudio jitter = {0};
    jitter.opus = opus_decoder_create(48000, 2, &err);
    opus_encoder_ctl(enc, OPUS_RESET_STATE);
    uint32_t rng = 42, sent = 0, loss = 0, peak = 0, concealed = 0, silent = 0;
    float last[2] = {0}, step = 0;
    for (unsigned tick = 0; tick < 6000; ++tick) {
        if (!(tick & 1) && tick % 250 < 242) while (sent < tick + 2) {
            unsigned k = sent++;
            for (int i = 0; i < 240; ++i)
                input[2*i] = input[2*i+1] = .3 * sin((k * 240 + i) * (2*M_PI*440/48000));
            len[k%64] = opus_encode_float(enc, input, 240, packets[k%64], 512);
            assert(len[k%64] > 0);
            rng = rng * 1664525u + 1013904223u;
            if (rng % 100 < 5) { ++loss; continue; }
            if (k) qr_audio_push_opus(&jitter, k-1, packets[(k-1)%64], len[(k-1)%64], k == 1);
            qr_audio_push_opus(&jitter, k, packets[k%64], len[k%64], k == 0);
        }
        decode_next_240(&jitter, output);
        if (jitter.target > peak) peak = jitter.target;
        concealed += jitter.concealed && jitter.playing;
        silent += !jitter.playing;
        for (int i = 0; i < 480; ++i) {
            assert(isfinite(output[i]));
            step = fmaxf(step, fabsf(output[i] - last[i%2]));
            last[i%2] = output[i];
        }
    }
    printf("Random drops %u/%u, 40ms stalls, peak target %ums, PLC %u, idle %u, max step %.6f\n",
           loss, sent, 5*peak, concealed, silent, step);
    assert(step < .04f && peak >= 8 && silent < 250 && concealed < 70);
    // FIFO link alternating 10 and 250 ms OWD every 500 ms. The
    // shorter path releases queued packets together, without reordering.
    opus_encoder_ctl(enc, OPUS_RESET_STATE);
    QrPwAudio swing = {0};
    swing.opus = opus_decoder_create(48000, 2, &err);
    unsigned next = 0, resets = 0, idle = 0;
    peak = 0;
    step = last[0] = last[1] = 0;
    for (unsigned tick = 0; tick < 6000; ++tick) {
        while (next + ((next / 100) % 2 ? 50 : 2) <= tick) {
            for (int i = 0; i < 240; ++i)
                input[2*i] = input[2*i+1] = .3 * sin((next * 240 + i) * (2*M_PI*440/48000));
            int n = opus_encode_float(enc, input, 240, packets[0], 512);
            assert(n > 0);
            qr_audio_push_opus(&swing, next, packets[0], n, next == 0);
            ++next;
        }
        bool active = swing.have_seq;
        decode_next_240(&swing, output);
        resets += active && !swing.have_seq;
        idle += !swing.playing;
        if (swing.target > peak) peak = swing.target;
        for (int i = 0; i < 480; ++i) {
            assert(isfinite(output[i]));
            step = fmaxf(step, fabsf(output[i] - last[i%2]));
            last[i%2] = output[i];
        }
    }
    printf("10-250ms swing: resets %u, idle %u, peak %ums, max step %.6f\n", resets, idle, peak*5, step);
    assert(!resets && idle < 65 && peak >= 48 && step < .04f);
    opus_decoder_destroy(swing.opus);
    // The incoming SPSC queue must never overwrite an unread reset.
    for (unsigned i = 0; i <= QR_INCOMING_SLOTS; ++i)
        qr_audio_push_opus(&jitter, 7000+i, packets[0], len[0], i == 0);
    assert(atomic_load(&jitter.write_pos) - atomic_load(&jitter.read_pos) == QR_INCOMING_SLOTS);
    assert(jitter.incoming[atomic_load(&jitter.read_pos) % QR_INCOMING_SLOTS].reset);
    opus_decoder_destroy(jitter.opus);
    opus_encoder_destroy(enc);
    opus_decoder_destroy(a.opus);
    puts("Audio queue checks passed");
}
