#ifndef BALE_VORBIS_H
#define BALE_VORBIS_H

/* Vorbis decode in Bale's bale_gpu.dll (bale_vorbis_*), ABI 1: the Rust `lewton` crate
   (github.com/RustAudio/lewton, MIT OR Apache-2.0; 0.10.2 with header-size limits patched in), an
   alternative to FFmpeg's `vorbis` decoder that this fork uses when MediaSourceConfig.FFmpegOptions has
   bale_vorbis_decoder=1 and every export below resolves. Linux A/B (libvorbis 1.3.7 streams, mono to 7.1,
   22.05-96 kHz, q0-q10): within 1e-8..2e-7 of FFmpeg's decoder (~131 dB SNR, as close as FFmpeg's native and
   libvorbis decoders are to each other); same total sample count before end trimming.

   Packets are raw Vorbis packets as Matroska, MP4 and Ogg (demuxed) deliver them. The caller splits the codec
   extradata (Xiph lacing) into the three header packets and passes the identification and setup headers; the
   comment header is not needed and is never parsed.

   Output differs from FFmpeg's in how samples are split across packets (at long/short block changes lewton
   returns e.g. 1024 + 128 where FFmpeg returns 576 + 576), never in total, so the caller stamps output from a
   running sample count, not from each packet's pts. The first packet after create or reset yields 0 samples,
   as in FFmpeg. End padding comes to the caller as AV_PKT_DATA_SKIP_SAMPLES side data, as to libavcodec;
   bale_vorbis decodes every sample.

   Threading: a handle is used by one thread at a time (the caller serialises); different handles are
   independent. Memory is bounded by the headers' limits below (codebooks at most 16 dimensions and 65536
   entries, as FFmpeg's decoder). No call logs anything but fixed strings and numbers. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* bale_vorbis_decode results. */
#define BALE_VORBIS_BLOCK 1     /* *block was filled (samples may be 0) */
#define BALE_VORBIS_E_ARG (-1)  /* null handle/pointer */
#define BALE_VORBIS_E_DATA (-2) /* the packet failed to decode (corrupt, or a header packet); drop it and
                                   continue, the handle stays usable */

#define BALE_VORBIS_MAX_HEADER_SIZE (1u << 20) /* create rejects a larger identification or setup header */

typedef struct BaleVorbisBlock {
    /* Interleaved 32-bit float samples, `samples * channels` of them, nominal range -1..1 (not clipped).
       Channel order: ascending bits of channel_mask, i.e. WAVEFORMATEXTENSIBLE / FFmpeg native order, as
       FFmpeg's `vorbis` decoder outputs it; bale_gpu converts from Vorbis order (out[i] = vorbis[map[i]]:
       3 ch 0 2 1; 5 ch 0 2 1 3 4; 6 ch 0 2 1 5 3 4; 7 ch 0 2 1 6 5 3 4; 8 ch 0 2 1 7 5 6 3 4). Owned by the
       handle; valid until the next decode, reset or destroy on it. */
    const float* pcm;
    uint64_t channel_mask; /* FFmpeg's Vorbis layouts: 1 FC 0x4, 2 0x3, 3 0x7, 4 0x33, 5 0x37, 6 0x3F,
                              7 0x70F, 8 0x63F */
    uint32_t channels;     /* 1..8 */
    uint32_t sample_rate;  /* from the identification header */
    uint32_t samples;      /* per channel; 0 for the first packet after create/reset */
    uint32_t primed_samples; /* first packet after create/reset: the samples FFmpeg's decoder outputs for it
                                and discards (its first-frame skip, lewton get_decoded_sample_count); a
                                start skip in that packet's side data counts them first. 0 otherwise, and
                                0 from a bale_gpu that predates the field (the caller then also drops that many
                                real samples at the start of a stream). */
    uint32_t reserved[2];  /* zero */
} BaleVorbisBlock;

uint32_t bale_vorbis_abi_version(void); /* returns 1 */

/* Takes the identification and setup header packets (each at most BALE_VORBIS_MAX_HEADER_SIZE). Returns NULL
   on a header that fails to parse, more than 8 channels, a sample rate of 0, or a codebook beyond the limits
   above (the caller then keeps FFmpeg's decoder). */
void* bale_vorbis_create(const uint8_t* ident, size_t ident_size, const uint8_t* setup, size_t setup_size);

/* Decodes one audio packet. */
int32_t bale_vorbis_decode(void* handle, const uint8_t* data, size_t size, BaleVorbisBlock* block);

/* Drops the overlap window (a seek or flush); the next packet yields 0 samples. */
void bale_vorbis_reset(void* handle);

void bale_vorbis_destroy(void* handle);

#ifdef __cplusplus
}
#endif
#endif /* BALE_VORBIS_H */
