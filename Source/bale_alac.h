#ifndef BALE_ALAC_H
#define BALE_ALAC_H

/* ALAC (Apple Lossless) decode in Bale's bale_gpu.dll (bale_alac_*), ABI 1: the Rust `alac` crate
   (github.com/ebarnard/alac.rs, MIT OR Apache-2.0; bale_gpu carries its git master, which holds fuzzing fixes
   never released after 0.5.0, with the create-time limits below), an alternative to FFmpeg's `alac` decoder
   that this fork uses when MediaSourceConfig.FFmpegOptions has bale_alac_decoder=1 and every export below
   resolves. Linux A/B: bit-exact with the source PCM on 54 files (16/20/24/32-bit, mono to 7.1, 44.1-192 kHz,
   MP4 and Matroska), as FFmpeg's decoder is; 0 panics over 260k corrupted packets.

   One demuxed packet is one ALAC frame and frames decode independently, so there is no reset.

   Threading: a handle is used by one thread at a time (the caller serialises); different handles are
   independent. Buffers are sized once at create from the config's frame length and channels; no allocation
   per packet. No call logs anything but fixed strings and numbers. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* bale_alac_decode results. */
#define BALE_ALAC_BLOCK 1     /* *block was filled */
#define BALE_ALAC_E_ARG (-1)  /* null handle/pointer or empty packet */
#define BALE_ALAC_E_DATA (-2) /* the frame failed to decode (corrupt, truncated, or an element the decoder doesn't
                                 take); drop it and continue, the handle stays usable */

#define BALE_ALAC_CONFIG_SIZE 24 /* ALACSpecificConfig */

typedef struct BaleAlacBlock {
    /* Interleaved samples, `samples * channels` of them, each the signed value right-justified (a 24-bit
       sample is in -8388608..8388607; the caller shifts it to its output format). Channel order: ascending
       bits of channel_mask, i.e. WAVEFORMATEXTENSIBLE / FFmpeg native order, as FFmpeg's `alac` decoder
       outputs it; bale_gpu converts from ALAC order with FFmpeg's ff_alac_channel_layout_offsets
       (out[map[i]] = alac[i]: 3 ch 2 0 1; 4 ch 2 0 1 3; 5 ch 2 0 1 3 4; 6 ch 2 0 1 4 5 3; 7 ch 2 0 1 4 5 6 3;
       8 ch 2 6 7 0 1 4 5 3). Owned by the handle; valid until the next decode or destroy on it. */
    const int32_t* pcm;
    uint64_t channel_mask;    /* FFmpeg's ALAC layouts: 1 0x4, 2 0x3, 3 0x7, 4 0x107, 5 0x37, 6 0x3F, 7 0x13F,
                                 8 0xFF */
    uint32_t channels;        /* 1..8, from the config */
    uint32_t bits_per_sample; /* 16, 20, 24 or 32, from the config */
    uint32_t sample_rate;     /* from the config */
    uint32_t samples;         /* per channel, 1..frame length (the last frame of a stream is short) */
    uint32_t reserved[2];     /* zero */
} BaleAlacBlock;

uint32_t bale_alac_abi_version(void); /* returns 1 */

/* Takes the 24-byte ALACSpecificConfig (big-endian frameLength, compatibleVersion, bitDepth, pb, mb, kb,
   numChannels, maxRun, maxFrameBytes, avgBitRate, sampleRate). The caller strips the container's wrapping:
   FFmpeg's 36-byte extradata carries a 12-byte atom header ('alac' size, tag, version/flags) before it.
   Returns NULL unless frameLength is 1..65536, numChannels 1..8, bitDepth 16, 20, 24 or 32, kb 1..31 and
   sampleRate > 0 (FFmpeg allows frame lengths to 4096*4096, but every known encoder uses 4096 and the limit
   keeps a crafted header from reserving gigabytes), or on failure; the caller then keeps FFmpeg's decoder. */
void* bale_alac_create(const uint8_t* config, size_t config_size);

/* Decodes one packet holding one whole ALAC frame. Returns BLOCK or a negative error. */
int32_t bale_alac_decode(void* handle, const uint8_t* data, size_t size, BaleAlacBlock* block);

void bale_alac_destroy(void* handle);

#ifdef __cplusplus
}
#endif
#endif /* BALE_ALAC_H */
