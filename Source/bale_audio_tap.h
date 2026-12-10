#ifndef BALE_AUDIO_TAP_H
#define BALE_AUDIO_TAP_H

/* Debug audio tap in Bale's bale_gpu.dll (bale_audio_tap_*), ABI 1: records decoded PCM at two points of
   playback so the audio can be checked on the console without anyone listening (DEBUG_SERVER
   GET /audio-tap, scripts/bale-debug.sh audio-tap). cdecl; resolve every export with GetProcAddress, since
   older DLLs lack them.

   Writer side (every build): the FFmpegInteropX wrapper (point PRE) and bale_gpu's own effect inside the
   media engine (point POST) test bale_audio_tap_armed per block (one atomic load) and only then call
   bale_audio_tap_write / bale_audio_tap_event. Release builds export no way to arm a capture, so there every
   write returns BALE_AUDIO_TAP_E_NOT_ARMED.

   App side (debug builds of bale_gpu only, feature debug-probes): arm, state, stop, take_wav, take_log,
   disarm, and the POST effect switch.

   A capture records the first N seconds after arm (1..30) and stops when full: no ring. Arm preallocates N s
   of 8 channels at 48 kHz (30 s is ~46 MB) plus a bounded event list; the first block fixes the format and so
   how many frames fit (min(N s at the stream's rate, the preallocation / channels)). A block whose format
   differs ends the capture (logged). No write allocates; each copies its block once under the point's lock,
   held only for that copy. Thread-safe. Disarm frees everything.

   Event log (bale_audio_tap_take_log, UTF-8 JSON, numbers and fixed names only):
     {"abi":1,"point":"pre"|"post","status":"idle"|"armed"|"full"|"stopped"|"format_changed",
      "requested_seconds":N,
      "format":{"channels":C,"sample_rate":R,"channel_mask":M,"sample_format":"float32"}|null,
      "frames":F,"capacity_frames":K,"first_pts_100ns":P|null,"last_pts_100ns":P|null,
      "start_pts_100ns":S,"start_pts_estimated":true|false,
      "counts":{"blocks":..,"gaps":..,"discontinuities":..,"switches":..,"errors":..,"events":..,"events_lost":..},
      "events":[{"kind":K,"offset":O,"pts_100ns":P,["pts_estimated":true,]"stream":S|null, ...per kind}]}
   An idle point's log is {"abi":1,"point":..,"status":"idle","format":null,"start_pts_100ns":0,"events":[]}.
   start_pts_100ns = the pts of WAV sample 0: the first block with a pts, back by the frames before it (estimated
   = no block had a pts: 0, a timeline from the capture's start). pts_100ns is always an integer: an event without
   a pts of its own gets start_pts_100ns + its offset's duration and "pts_estimated":true.
   offset = the frame in the WAV where the event happened. Kinds and their extra fields:
     gap             frames, expected_pts_100ns, delta_100ns
                                               a block's pts is more than 1 ms + one sample (10000 +
                                               ceil(1e7 / rate) units) away from the previous block's pts +
                                               duration (delta = pts - expected; negative = back); the 1 ms
                                               covers container rounding (MKV), and each block's own pts
                                               restarts the chain so rounding never accumulates
   Writes are not logged one by one (counts.blocks has them).
     discontinuity   -                         BALE_AUDIO_TAP_EVENT_DISCONTINUITY: no gap across it
     switch          -                         BALE_AUDIO_TAP_EVENT_SWITCH: no gap across it
     bad_args        frames, channels, sample_rate   a refused write while armed
     format_changed  frames, channels, sample_rate, channel_mask (of the refused block); the capture ended
     full            frames, dropped_frames    the capture is full and ended
   Events past 16384 are only counted (events_lost).

   WAV (bale_audio_tap_take_wav): RIFF/WAVE, WAVE_FORMAT_EXTENSIBLE, 32-bit IEEE float, the capture's channels,
   rate and channel mask (low 32 bits), a fact chunk, then the data. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BALE_AUDIO_TAP_PRE 1u   /* the wrapper: PCM handed to Media Foundation */
#define BALE_AUDIO_TAP_POST 2u  /* bale_gpu's effect inside the media engine */
#define BALE_AUDIO_TAP_EVENT_DISCONTINUITY 1u /* seek or flush: next block's pts restarts */
#define BALE_AUDIO_TAP_EVENT_SWITCH 2u        /* audio track switch (feed or Media Foundation switch) */

/* A block without a timestamp (no gap check; the expected pts carries on), and a writer without a container
   stream (the POST effect). */
#define BALE_AUDIO_TAP_PTS_NONE INT64_MIN
#define BALE_AUDIO_TAP_STREAM_UNKNOWN 0xFFFFFFFFu

/* Results: 0 is success. */
#define BALE_AUDIO_TAP_E_NOT_ARMED (-1) /* no capture records on that point */
#define BALE_AUDIO_TAP_E_ARG (-2)       /* bad point, kind, pointer, channels (1..32) or rate (1..768000) */
#define BALE_AUDIO_TAP_E_FORMAT (-3)    /* the block's format differs: the capture ended (logged) */
#define BALE_AUDIO_TAP_E_FULL (-4)      /* the capture is full: the block was cut and the capture ended */
#define BALE_AUDIO_TAP_E_EMPTY (-5)     /* take_wav: nothing captured */
#define BALE_AUDIO_TAP_E_SPACE (-6)     /* take_*: buffer null or too small; *size holds the bytes needed */
#define BALE_AUDIO_TAP_E_MEMORY (-7)    /* arm: the buffer could not be reserved */

/* BaleAudioTapState.status */
#define BALE_AUDIO_TAP_STATUS_IDLE 0u           /* no capture */
#define BALE_AUDIO_TAP_STATUS_ARMED 1u          /* recording */
#define BALE_AUDIO_TAP_STATUS_FULL 2u           /* ended: full */
#define BALE_AUDIO_TAP_STATUS_STOPPED 3u        /* ended: stop or take */
#define BALE_AUDIO_TAP_STATUS_FORMAT_CHANGED 4u /* ended: a block in another format */

#define BALE_AUDIO_TAP_MAX_SECONDS 30u

/* BaleAudioTapEffectInfo */
#define BALE_AUDIO_TAP_EFFECT_NOT_TRIED 1 /* insert_hr before an engine open tried */
#define BALE_AUDIO_TAP_EFFECT_FORMAT_NONE 0u
#define BALE_AUDIO_TAP_EFFECT_FORMAT_FLOAT32 1u
#define BALE_AUDIO_TAP_EFFECT_FORMAT_PCM16 2u
#define BALE_AUDIO_TAP_EFFECT_FORMAT_PCM24 3u /* packed or in 32-bit containers */
#define BALE_AUDIO_TAP_EFFECT_FORMAT_PCM32 4u

typedef struct BaleAudioTapState {
    uint32_t armed;             /* 1 while recording */
    uint32_t status;            /* BALE_AUDIO_TAP_STATUS_* */
    uint32_t channels;          /* 0 until the first block */
    uint32_t sample_rate;
    uint64_t channel_mask;
    uint64_t frames;            /* captured */
    uint64_t capacity_frames;   /* 0 until the first block fixes the format */
    uint32_t requested_seconds;
    uint32_t blocks;
    uint32_t gaps;
    uint32_t discontinuities;
    uint32_t switches;
    uint32_t errors;
    uint32_t events;            /* kept in the log */
    uint32_t events_lost;       /* past the log's limit */
    int64_t first_pts_100ns;    /* BALE_AUDIO_TAP_PTS_NONE until a block with a pts */
    int64_t last_pts_100ns;
} BaleAudioTapState;

typedef struct BaleAudioTapEffectInfo {
    int32_t requested;      /* 1: every engine open inserts the POST effect before it loads the source */
    int32_t insert_hr;      /* the last InsertAudioEffect HRESULT, or BALE_AUDIO_TAP_EFFECT_NOT_TRIED */
    uint32_t attempts;      /* engine opens that tried to insert it */
    uint32_t input_format;  /* BALE_AUDIO_TAP_EFFECT_FORMAT_* of the type Media Foundation set */
    uint32_t channels;
    uint32_t sample_rate;
    uint64_t samples;       /* IMFSamples that passed through (0: Media Foundation never used the effect) */
    uint64_t frames;
    int32_t last_error_hr;  /* the last failure inside the effect or a tap write (0 none); playback goes on */
    uint32_t type_refusals; /* media types refused (not float32 / 16, 24, 32-bit PCM) */
} BaleAudioTapEffectInfo;

/* ---- Writer side: every build ---- */

uint32_t bale_audio_tap_abi_version(void); /* 1 */
/* Nonzero while a capture is armed on that point; cheap (one atomic load), callers test it per block. */
int32_t bale_audio_tap_armed(uint32_t point);
/* Copies interleaved float32 frames into the point's capture. Returns 0, or a negative error (not armed,
   bad args, format changed: a new format ends the capture with a note in the log). Never blocks for long, never allocates
   after arm, thread-safe. pts in 100 ns units of the playback timeline, stream_index = container stream. */
int32_t bale_audio_tap_write(uint32_t point, const float* pcm, uint32_t frames, uint32_t channels,
                             uint32_t sample_rate, uint64_t channel_mask, int64_t pts_100ns, uint32_t stream_index);
int32_t bale_audio_tap_event(uint32_t point, uint32_t kind, int64_t pts_100ns, uint32_t stream_index);

/* ---- App side: debug builds only ---- */

/* Arms the point for 1..30 s, replacing and freeing an earlier capture there. */
int32_t bale_audio_tap_arm(uint32_t point, uint32_t seconds);
/* The point's capture state (zeros when there is none). */
int32_t bale_audio_tap_state(uint32_t point, BaleAudioTapState* out);
/* Ends recording and keeps the data. */
int32_t bale_audio_tap_stop(uint32_t point);
/* Stop, then the WAV into out. *size gets the WAV's size; a null or smaller out gets BALE_AUDIO_TAP_E_SPACE and
   nothing written (call again with *size bytes). BALE_AUDIO_TAP_E_EMPTY when nothing was captured. */
int32_t bale_audio_tap_take_wav(uint32_t point, uint8_t* out, uint64_t capacity, uint64_t* size);
/* Stop, then the JSON event log (above) into out, with the same size protocol. */
int32_t bale_audio_tap_take_log(uint32_t point, uint8_t* out, uint64_t capacity, uint64_t* size);
/* Ends and frees the capture. */
int32_t bale_audio_tap_disarm(uint32_t point);
/* POST effect switch: mode 1 = every following engine open inserts it (optional, before SetSource), 0 = no
   longer, -1 = unchanged; fills *info when non-null. Returns 0 or BALE_AUDIO_TAP_E_ARG. Windows only. */
int32_t bale_audio_tap_effect(int32_t mode, BaleAudioTapEffectInfo* info);

#ifdef __cplusplus
}
#endif
#endif /* BALE_AUDIO_TAP_H */
