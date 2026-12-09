#ifndef BALE_SWR_H
#define BALE_SWR_H

/* Audio sample conversion in Bale's bale_gpu.dll (bale_swr_*), ABI 1: sample format conversion, channel
   mapping and rate conversion (the Rust `rubato` crate, MIT OR Apache-2.0, FFT resampler), an alternative
   to libswresample that this fork uses when MediaSourceConfig.FFmpegOptions has bale_swr=1 and every
   export below resolves.

   Behaviour against swresample's defaults (swr_alloc_set_opts2 without options), Linux A/B:
   - Same rate: output is bit-exact with swresample (format conversion and the swr channel matrix, upmix
     onto 7.1 and the default stereo downmix, for mono through 7.1 layouts), with one deliberate
     difference: integer output clips where swresample's s16 remix wraps around.
   - Rate change: not bit-exact; flatter passband and far lower aliasing than swresample's default filter.
     The output has the same length as swresample's, ceil(in_frames * out_rate / in_rate) over a stream.

   Timing: the output is aligned with the input (the resampler's own delay is compensated), so output frame
   n of a stream belongs at the time of input frame 0 plus n / out_rate. Unlike swresample, up to ~40 ms of
   output can be held inside, so the first converts may return no frames: stamp output from a running
   count since the last create/reset, not from the input frame's timestamp.

   Threading: a context is used by one thread at a time (the caller serialises); different contexts are
   independent. No allocation per convert once the first frames have passed. No call logs anything but
   fixed strings and numbers. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Results. */
#define BALE_SWR_OK 0
#define BALE_SWR_E_ARG (-1)         /* null pointer, wrong struct_size, or output capacity too small */
#define BALE_SWR_E_UNSUPPORTED (-2) /* format, layout or rate combination not supported: use swresample */
#define BALE_SWR_E_MEMORY (-3)

/* Sample formats (FFmpeg's AV_SAMPLE_FMT_* without the planar variants; planar is a separate flag).
   Integer samples are left-justified in their word, as FFmpeg decoders emit them. */
#define BALE_SWR_U8 0
#define BALE_SWR_S16 1
#define BALE_SWR_S32 2
#define BALE_SWR_FLT 3
#define BALE_SWR_DBL 4

typedef struct BaleSwrParams {
    uint32_t struct_size;      /* sizeof(BaleSwrParams) == 48 */
    uint32_t in_format;        /* BALE_SWR_U8 .. BALE_SWR_DBL */
    uint32_t in_planar;        /* 0 interleaved, 1 one plane per channel */
    uint32_t in_channels;      /* 1..8 */
    uint64_t in_channel_mask;  /* AV_CH_* / WAVE bits in FFmpeg native order, popcount == in_channels */
    uint32_t in_rate;          /* Hz, 8000..384000 */
    uint32_t out_format;       /* BALE_SWR_S16, S32 or FLT; FLT when the rates differ. Output is interleaved. */
    uint64_t out_channel_mask; /* e.g. 7.1 (FL FR FC LFE BL BR SL SR) or stereo */
    uint32_t out_rate;         /* Hz, 8000..384000 */
    uint32_t flags;            /* 0 (reserved) */
} BaleSwrParams;

uint32_t bale_swr_abi_version(void); /* returns 1 */

/* Returns OK and *context, or an error (E_UNSUPPORTED means the caller keeps swresample). */
int32_t bale_swr_create(const BaleSwrParams* params, void** context);

/* Converts in_frames input frames. in: one pointer per channel when planar, else one pointer. out:
   interleaved, room for out_capacity frames (bale_swr_out_frames_max(in_frames) always suffices).
   *out_frames receives the frames written, possibly 0. */
int32_t bale_swr_convert(void* context, const uint8_t* const* in, uint32_t in_frames, uint8_t* out,
    uint32_t out_capacity, uint32_t* out_frames);

/* Upper bound of the output frames one convert of in_frames input frames can write. */
uint32_t bale_swr_out_frames_max(void* context, uint32_t in_frames);

/* At the end of the stream: writes the remaining output (repeat until *out_frames is 0). */
int32_t bale_swr_flush(void* context, uint8_t* out, uint32_t out_capacity, uint32_t* out_frames);

/* Output frames held inside that later converts or flush will write (swr_get_delay at the output rate). */
uint64_t bale_swr_buffered_out_frames(void* context);

/* Drops everything held inside (a seek or discontinuity); the next input frame is frame 0 again. */
void bale_swr_reset(void* context);

void bale_swr_destroy(void* context);

#ifdef __cplusplus
}
#endif
#endif /* BALE_SWR_H */
