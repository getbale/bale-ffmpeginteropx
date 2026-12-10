#ifndef BALE_TRUEHD_H
#define BALE_TRUEHD_H

/* Dolby TrueHD decode in Bale's bale_gpu.dll (bale_truehd_*), ABI 1: the Rust `truehd` crate
   (github.com/truehdd/truehdd, Apache-2.0), an alternative to FFmpeg's `truehd` decoder that this fork
   uses when MediaSourceConfig.FFmpegOptions has bale_truehd_decoder=1 and every export below resolves.
   Channel-based presentations only: the Atmos object presentation is not part of ABI 1.

   Threading: a handle is used by one thread at a time (the caller serialises); different handles are
   independent. Buffers grow to the largest packet and access unit seen and are then reused. No call
   logs anything but fixed strings and numbers. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* bale_truehd_pull results. */
#define BALE_TRUEHD_BLOCK 1     /* *block was filled */
#define BALE_TRUEHD_NEED_INPUT 0 /* no complete access unit left: push the next packet */
#define BALE_TRUEHD_E_ARG (-1)   /* null handle/pointer */
#define BALE_TRUEHD_E_DATA (-2)  /* an access unit failed to parse or decode, or the decoder failed
                                    internally; it has already reset to the next major sync, so keep
                                    pulling/pushing */
#define BALE_TRUEHD_E_LAYOUT (-3) /* the presentation's channel count or rate changed mid-stream; the
                                     block is still filled (see bale_truehd_pull) */

typedef struct BaleTrueHdBlock {
    /* Interleaved samples, `samples * channels` of them: signed 24-bit values in the top 24 bits of each
       int32 (FFmpeg's AV_SAMPLE_FMT_S32 as its truehd decoder emits it). Owned by the handle; valid until
       the next push, pull, reset or destroy on it. */
    const int32_t* pcm;
    /* Channel order: ascending bits of channel_mask, i.e. WAVEFORMATEXTENSIBLE / FFmpeg native order
       (FL FR FC LFE BL BR SL SR for 7.1). bale_gpu converts from the crate's own order. */
    uint64_t channel_mask;      /* WAVE / AV_CH_* bits; popcount == channels */
    uint32_t channels;
    uint32_t sample_rate;       /* 44100, 48000, 88200, 96000, 176400 or 192000 */
    uint32_t samples;           /* per channel, > 0 */
    /* Access units of the most recently pushed packets that were consumed without producing output since
       the previous block (waiting for a major sync after a reset, or rejected): the caller advances its
       timeline by skipped_units * samples_per_unit before this block. */
    uint32_t skipped_units;
    uint32_t samples_per_unit;  /* 40 at 44.1/48 kHz, 80 at 88.2/96, 160 at 176.4/192 */
    uint32_t reserved[3];       /* zero */
} BaleTrueHdBlock;

uint32_t bale_truehd_abi_version(void); /* returns 1 */

/* max_channels: the largest channel-based presentation wanted, 2, 6 or 8; the decoder picks the highest
   channel-based presentation the stream has with at most that many channels (8 = the 7.1 presentation
   of an Atmos stream, never its object presentation). Returns NULL for any other value or on failure. */
void* bale_truehd_create(uint32_t max_channels);

/* Appends one demuxed packet (one or more whole access units, as Matroska/MP4/raw TrueHD carry them).
   Copies the bytes; returns 0, BALE_TRUEHD_E_ARG, or BALE_TRUEHD_E_DATA if the decoder failed internally
   (it has then been rebuilt with no buffered input, and output resumes at the next major sync). Call
   pull until NEED_INPUT before the next push. */
int32_t bale_truehd_push(void* handle, const uint8_t* data, size_t size);

/* Decodes the next access unit pushed so far. Returns BLOCK, NEED_INPUT or a negative error. On
   E_LAYOUT the block holds the first access unit in the new layout and the caller decides whether to
   continue (e.g. rebuild its resampler) or to stop using the handle. */
int32_t bale_truehd_pull(void* handle, BaleTrueHdBlock* block);

/* Drops buffered input and decoder state (a seek or flush); output resumes at the next major sync, with
   the units before it counted in skipped_units. */
void bale_truehd_reset(void* handle);

void bale_truehd_destroy(void* handle);

#ifdef __cplusplus
}
#endif
#endif /* BALE_TRUEHD_H */
