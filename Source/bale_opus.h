#ifndef BALE_OPUS_H
#define BALE_OPUS_H

/* Opus decode in Bale's bale_gpu.dll (bale_opus_*), ABI 1: the Rust `opus-pure` crate
   (github.com/stephenberry/opus-pure, BSD-3-Clause), an alternative to FFmpeg's `opus`/`libopus` decoders
   that this fork uses when MediaSourceConfig.FFmpegOptions has bale_opus_decoder=1 and every export below
   resolves. Linux A/B: all 24 RFC 8251 test vectors pass (opus_compare), SILK output bit-exact with libopus,
   CELT within 62-68 dB of libopus (as FFmpeg's own decoder is).

   The caller handles timing and trimming: pre-skip / codec delay and end padding come to it as FFmpeg's
   AV_PKT_DATA_SKIP_SAMPLES side data, as they do to libavcodec. bale_opus decodes every sample.

   Threading: a handle is used by one thread at a time (the caller serialises); different handles are
   independent. No allocation per packet after the first. No call logs anything but fixed strings and
   numbers. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* bale_opus_decode results. */
#define BALE_OPUS_BLOCK 1     /* *block was filled */
#define BALE_OPUS_E_ARG (-1)  /* null handle/pointer */
#define BALE_OPUS_E_DATA (-2) /* the packet failed to decode (corrupt or empty); drop it and continue */

typedef struct BaleOpusHead {
    /* The OpusHead fields (RFC 7845 section 5.1; Matroska CodecPrivate / FFmpeg extradata). */
    uint32_t channels;        /* output channels, 1..8 */
    uint32_t mapping_family;  /* 0 (mono/stereo) or 1 (Vorbis order, 1..8 channels) */
    uint32_t stream_count;    /* family 1: N; family 0: 1 */
    uint32_t coupled_count;   /* family 1: M; family 0: channels - 1 */
    uint8_t mapping[8];       /* family 1: the channel mapping table; family 0: 0, 1 */
    int32_t output_gain;      /* Q7.8 dB, applied by bale_gpu as FFmpeg does */
    uint32_t reserved[3];     /* zero */
} BaleOpusHead;

typedef struct BaleOpusBlock {
    /* Interleaved 32-bit float samples, `samples * channels` of them, nominal range -1..1 (not clipped).
       Channel order: ascending bits of channel_mask, i.e. WAVEFORMATEXTENSIBLE / FFmpeg native order, as
       FFmpeg's decoders output it; bale_gpu converts from Opus's Vorbis order (5.1: FL FC FR BL BR LFE ->
       FL FR FC LFE BL BR). Owned by the handle; valid until the next decode, reset or destroy on it. */
    const float* pcm;
    uint64_t channel_mask; /* WAVE / AV_CH_* bits as FFmpeg's Vorbis-order layouts; popcount == channels */
    uint32_t channels;
    uint32_t samples;      /* per channel at 48 kHz, 120..5760 (2.5-120 ms) */
    uint32_t reserved[2];  /* zero */
} BaleOpusBlock;

uint32_t bale_opus_abi_version(void); /* returns 1 */

/* Returns NULL for an unsupported head (another mapping family, or a family 1 stream/coupled/mapping layout
   the decoder doesn't take; the caller then keeps FFmpeg's decoder) or on failure. Output is always 48 kHz. */
void* bale_opus_create(const BaleOpusHead* head);

/* Decodes one Opus packet (one to 48 frames, as Matroska, MP4 and Ogg deliver them). */
int32_t bale_opus_decode(void* handle, const uint8_t* data, size_t size, BaleOpusBlock* block);

/* Drops decoder state (a seek or flush). */
void bale_opus_reset(void* handle);

void bale_opus_destroy(void* handle);

#ifdef __cplusplus
}
#endif
#endif /* BALE_OPUS_H */
