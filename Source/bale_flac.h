#ifndef BALE_FLAC_H
#define BALE_FLAC_H

/* FLAC decode in Bale's bale_gpu.dll (bale_flac_*), ABI 1: the Rust `claxon` crate
   (github.com/ruuda/claxon, Apache-2.0; bale_gpu carries a patched copy for depths the frame header
   leaves to STREAMINFO and for 32-bit), an alternative to FFmpeg's `flac` decoder that this fork uses
   when MediaSourceConfig.FFmpegOptions has bale_flac_decoder=1 and every export below resolves.

   One demuxed packet is one FLAC frame (Matroska, MP4, Ogg and FFmpeg's flac parser all deliver whole
   frames), and frames decode independently, so there is no buffered state: no push/pull, no reset.

   Threading: a handle is used by one thread at a time (the caller serialises); different handles are
   independent. The sample buffer grows to the largest frame seen and is then reused. No call logs
   anything but fixed strings and numbers. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* bale_flac_decode results. */
#define BALE_FLAC_BLOCK 1       /* *block was filled */
#define BALE_FLAC_E_ARG (-1)    /* null handle/pointer or empty packet */
#define BALE_FLAC_E_DATA (-2)   /* the frame failed to parse or decode (bad CRC, truncated, unsupported
                                   coding); drop it and continue with the next packet */
#define BALE_FLAC_E_FORMAT (-3) /* the frame decoded, but its channel count or bit depth differs from the
                                   values given to bale_flac_create; *block is not filled */

typedef struct BaleFlacBlock {
    /* Interleaved samples, `samples * channels` of them, each the frame's signed value right-justified
       (a 16-bit sample is in -32768..32767; the caller shifts it to its output format). Channel order is
       FLAC's, which for 1-8 channels is WAVEFORMATEXTENSIBLE / FFmpeg native order. Owned by the handle;
       valid until the next decode or destroy on it. */
    const int32_t* pcm;
    uint32_t channels;        /* as given to bale_flac_create */
    uint32_t bits_per_sample; /* as given to bale_flac_create */
    uint32_t samples;         /* per channel, > 0 (the frame's block size) */
    uint32_t reserved[3];     /* zero */
} BaleFlacBlock;

uint32_t bale_flac_abi_version(void); /* returns 1 */

/* channels 1-8 and bits_per_sample 4-32 from the stream's STREAMINFO (FFmpeg's codec parameters). Frames
   whose header leaves the depth to STREAMINFO (any depth without a header code) decode with this value;
   32-bit streams need the 33-bit side channel of stereo decorrelation, which bale_gpu handles. Returns
   NULL for values outside those ranges (the caller then keeps FFmpeg's decoder) or on failure. An older
   bale_gpu may accept only 8, 12, 16, 20 and 24 and return NULL for the rest. */
void* bale_flac_create(uint32_t channels, uint32_t bits_per_sample);

/* Decodes one packet holding one whole FLAC frame (bytes after the frame are ignored). Returns BLOCK or a
   negative error; after any error the handle stays usable for the next packet. */
int32_t bale_flac_decode(void* handle, const uint8_t* data, size_t size, BaleFlacBlock* block);

void bale_flac_destroy(void* handle);

#ifdef __cplusplus
}
#endif
#endif /* BALE_FLAC_H */
