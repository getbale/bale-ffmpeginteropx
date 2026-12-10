#ifndef BALE_MPA_H
#define BALE_MPA_H

/* MPEG-1/2 audio Layer I/II decode in Bale's bale_gpu.dll (bale_mpa_*), ABI 1: the Rust nanomp3-core crate 0.2.0
   (github.com/robbie01/nanomp3, MIT OR Apache-2.0; a port of minimp3, CC0), an alternative to FFmpeg's `mp2` /
   `mp1` decoders that this fork uses when MediaSourceConfig.FFmpegOptions has bale_mp2_decoder=1 and every export
   below resolves. Linux A/B against FFmpeg's mp2float: identical sample counts on 68 Layer II files (mono, stereo,
   joint stereo, dual channel; 16-48 kHz; raw, Matroska, MP4, MPEG-TS), 118-124 dB SNR (max difference
   2.25e-6); 0 panics over 200k corrupted packets. Layer I is accepted but was not A/B-tested (no encoder).

   One demuxed packet is one frame (Matroska, MP4, and FFmpeg's mpegaudio parser for raw/TS deliver whole frames);
   a packet must end exactly at the frame's end. Layer I/II frames have no bit reservoir and no decoder delay;
   the synthesis filterbank carries a few samples of state from frame to frame, as FFmpeg's does;
   bale_mpa_reset clears it after a seek or flush.

   Threading: a handle is used by one thread at a time (the caller serialises); different handles are
   independent. The PCM buffer (1152 samples x 2 channels) is allocated once at create; no allocation per
   packet. No call logs anything. A caught internal failure in any call returns E_DATA (or NULL from create). */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* bale_mpa_decode results. */
#define BALE_MPA_BLOCK 1       /* *block was filled */
#define BALE_MPA_E_ARG (-1)    /* null handle/pointer or empty packet */
#define BALE_MPA_E_DATA (-2)   /* no valid frame in the packet (corrupt, truncated, or an internal failure); drop it
                                  and continue, the handle stays usable */
#define BALE_MPA_E_FORMAT (-3) /* a frame decoded, but its sample rate, channel count or layer differs from create
                                  (Layer III included); *block is not filled, the handle stays usable */

/* bale_mpa_create layers bits. */
#define BALE_MPA_LAYER_1 1u
#define BALE_MPA_LAYER_2 2u

#define BALE_MPA_MAX_SAMPLES 1152 /* per channel, per frame */

typedef struct BaleMpaBlock {
    /* Interleaved float samples, `samples * channels` of them, nominally -1..1 (not clipped). Owned by the
       handle; valid until the next decode, reset or destroy on it. */
    const float* pcm;
    uint32_t channels;    /* 1 or 2, from create (the MPEG-2 BC multichannel extension is ignored, as FFmpeg
                             does: the stereo base is output) */
    uint32_t sample_rate; /* from create: 16000, 22050, 24000, 32000, 44100 or 48000 */
    uint32_t samples;     /* per channel: 384 (Layer I) or 1152 (Layer II) */
    uint32_t layer;       /* 1 or 2 */
    uint32_t reserved[2]; /* zero */
} BaleMpaBlock;

uint32_t bale_mpa_abi_version(void); /* returns 1 */

/* channels 1 or 2; sample_rate one of the six above (MPEG-1 and MPEG-2 LSF; no MPEG-2.5); layers a non-zero
   bitmask of BALE_MPA_LAYER_1 | BALE_MPA_LAYER_2 (bit 2, Layer III, and higher bits are refused in ABI 1).
   Returns NULL for anything else or on failure; the caller then keeps FFmpeg's decoder. */
void* bale_mpa_create(uint32_t channels, uint32_t sample_rate, uint32_t layers);

/* Decodes one packet holding one whole frame. Returns BLOCK or a negative error. */
int32_t bale_mpa_decode(void* handle, const uint8_t* data, size_t size, BaleMpaBlock* block);

/* Clears the state carried from frame to frame (the synthesis filterbank); call it after a seek or flush, so the
   next frame decodes as on a new handle. Null is a no-op. */
void bale_mpa_reset(void* handle);

void bale_mpa_destroy(void* handle);

#ifdef __cplusplus
}
#endif
#endif /* BALE_MPA_H */
