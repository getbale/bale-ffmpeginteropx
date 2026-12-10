#ifndef BALE_SUB_DVD_H
#define BALE_SUB_DVD_H

/* DVD subtitle (SPU / VobSub) decode in Bale's bale_gpu.dll (bale_sub_dvd_*), ABI 1: Bale's own Rust decoder,
   an alternative to FFmpeg's `dvdsub` decoder that this fork uses when MediaSourceConfig.FFmpegOptions has
   bale_sub_dvd_decoder=1 and every export below resolves. Same output as FFmpeg's decoder: rects cropped to
   their visible pixels (forced ones are not cropped), the palette from the CodecPrivate `palette:` line (alpha
   = contrast * 17) or FFmpeg's grey guess without one, times (date << 10) / 90 ms with the last stop command
   winning, and the state at display start (later colour, contrast or area changes are ignored, as FFmpeg
   does). Linux A/B: identical to FFmpeg 7.1 on all 289 packets of 9 fixtures (a real DVD rip and hand-built
   SPUs covering forced, delayed, faded, recoloured, partly transparent and empty subtitles); 0 panics over
   500k mutated packets and CodecPrivate strings.

   An SPU split over several packets is reassembled (at most 64 KiB, the format's own size field), so call
   reset on every seek or flush.

   Threading: a handle is used by one thread at a time (the caller serialises); different handles are
   independent. No call logs anything but fixed strings and numbers. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* bale_sub_dvd_decode results. */
#define BALE_SUB_DVD_EVENT 1     /* *event was filled */
#define BALE_SUB_DVD_NONE 0      /* nothing to show yet: a partial SPU, no start command, or nothing visible */
#define BALE_SUB_DVD_E_ARG (-1)  /* null handle/pointer */
#define BALE_SUB_DVD_E_DATA (-2) /* malformed SPU; dropped, the handle stays usable */
#define BALE_SUB_DVD_E_SIZE (-3) /* SPU over 64 KiB or an area over 1920x1080; dropped. (Only the first 64
                                    control sequences are read; later ones are ignored, not an error.) */

/* The rect of Bale's bitmap subtitle sink (bale_sub_bitmap_* ABI 1: x, y, w, h, linesize, nb_colors, indices,
   palette as native-endian 0xAARRGGBB with straight alpha; defined in BaleSubtitleSink.h), so the caller passes
   rects on unchanged. */
struct BaleSubBitmapRect;

typedef struct BaleSubDvdEvent {
    uint32_t start_ms;              /* relative to the packet's pts (AVSubtitle.start_display_time) */
    uint32_t end_ms;                /* relative; 0 = no stop command (the caller uses the packet duration) */
    int32_t canvas_w, canvas_h;     /* the CodecPrivate `size:` line, else the size given to create */
    const struct BaleSubBitmapRect* rects; /* owned by the handle, valid until the next decode, reset or destroy;
                                       palettes have 4 entries */
    int32_t count;                  /* 1 */
    uint32_t forced;                /* 1 = forced display (SPU command 0x00), AV_SUBTITLE_FLAG_FORCED */
    uint32_t reserved[2];           /* zero */
} BaleSubDvdEvent;

uint32_t bale_sub_dvd_abi_version(void); /* returns 1 */

/* codec_private: the Matroska CodecPrivate / FFmpeg extradata (the .idx header text; may be NULL with size 0).
   width, height: the stream's size, used when the header has no valid `size:` line. NULL on failure. */
void* bale_sub_dvd_create(const uint8_t* codec_private, size_t size, int32_t width, int32_t height);

/* Decodes one packet (a whole SPU or part of one). Returns EVENT, NONE or a negative error. */
int32_t bale_sub_dvd_decode(void* handle, const uint8_t* data, size_t size, BaleSubDvdEvent* event);

/* Drops a partly assembled SPU (seek or flush). */
void bale_sub_dvd_reset(void* handle);

void bale_sub_dvd_destroy(void* handle);

#ifdef __cplusplus
}
#endif
#endif /* BALE_SUB_DVD_H */
