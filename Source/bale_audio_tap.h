#ifndef BALE_AUDIO_TAP_H
#define BALE_AUDIO_TAP_H

/* Debug audio tap in Bale's bale_gpu.dll (bale_audio_tap_*), ABI 1. Mirrors Bale's
   native/bale-gpu/include/bale_audio_tap.h; keep the names and values identical (this copy is replaced
   by Bale's header once it is published there).

   Debug only: lets tools check the audio the player renders without listening to it. bale_gpu decides
   whether a point is armed; when it is not (or the exports are missing) the caller copies nothing.

   Points:
     BALE_AUDIO_TAP_POINT_PRE (1): this wrapper; every PCM audio sample handed to Media Foundation,
       exactly as Media Foundation receives it (timestamp and samples), converted to float for the tap.

   Threading: bale_gpu serialises calls; callers may call from any thread. Calls must return quickly.
   No call logs anything but fixed strings and numbers; no media identifiers are passed. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BALE_AUDIO_TAP_POINT_PRE 1

#define BALE_AUDIO_TAP_EVENT_DISCONTINUITY 1 /* seek or flush */
#define BALE_AUDIO_TAP_EVENT_TRACK_SWITCH 2  /* audio track switch (feed switch or Media Foundation stream switch) */

uint32_t bale_audio_tap_abi_version(void); /* returns 1 */

/* Nonzero when the point is armed. Cheap: callers check it for every sample. */
int32_t bale_audio_tap_armed(uint32_t point);

/* One block of interleaved 32-bit float PCM, frames * channels values, valid only during the call.
   channel_mask: WAVE / AV_CH_* bits (channel order = ascending bits). pts_100ns: the sample's
   timestamp. stream_index: the container stream the samples were decoded from. 0 = taken. */
int32_t bale_audio_tap_write(uint32_t point, const float* pcm, uint32_t frames, uint32_t channels,
    uint32_t sample_rate, uint64_t channel_mask, int64_t pts_100ns, uint32_t stream_index);

/* An event (BALE_AUDIO_TAP_EVENT_*) at pts_100ns on stream_index. 0 = taken. */
int32_t bale_audio_tap_event(uint32_t point, uint32_t kind, int64_t pts_100ns, uint32_t stream_index);

#ifdef __cplusplus
}
#endif
#endif /* BALE_AUDIO_TAP_H */
