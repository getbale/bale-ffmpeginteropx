#ifndef BALE_SUB_PGS_H
#define BALE_SUB_PGS_H

/* PGS (Blu-ray) subtitle decode in Bale's bale_gpu.dll (bale_sub_pgs_*), ABI 1: Bale's own Rust decoder, an
   alternative to FFmpeg's `pgssub` decoder that this fork uses when MediaSourceConfig.FFmpegOptions has
   bale_sub_pgs_decoder=1 and every export below resolves.

   A packet holds segments as Matroska and MPEG-TS store them: type (1 byte), size (2 bytes), body, without the
   "PG" header of .sup files. Usually it is a whole display set. A set split over several packets is joined, and
   the event comes with the packet that holds its END segment. Objects, palettes and windows stay valid for later
   sets of the same epoch, so call reset on every seek or flush.

   Threading: a handle is used by one thread at a time (the caller serialises); different handles are
   independent. No call logs anything but fixed strings and numbers. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* bale_sub_pgs_decode results. */
#define BALE_SUB_PGS_EVENT 1     /* *event was filled */
#define BALE_SUB_PGS_NONE 0      /* nothing to show yet: the set isn't complete */
#define BALE_SUB_PGS_E_ARG (-1)  /* null handle/pointer */
#define BALE_SUB_PGS_E_DATA (-2) /* malformed segment; its display set is dropped, the handle stays usable */
#define BALE_SUB_PGS_E_SIZE (-3) /* an object, canvas or number of objects beyond the decoder's limits; dropped */

/* The rect of Bale's bitmap subtitle sink (bale_sub_bitmap_* ABI 1: x, y, w, h, linesize, nb_colors, indices,
   palette as native-endian 0xAARRGGBB with straight alpha; defined in BaleSubtitleSink.h), so the caller passes
   rects on unchanged. */
struct BaleSubBitmapRect;

/* What is on the screen from the packet's pts until the next event. */
typedef struct BaleSubPgsEvent {
    int32_t canvas_w, canvas_h;     /* the size the positions refer to, from the set's composition */
    const struct BaleSubBitmapRect* rects; /* owned by the handle, valid until the next decode, reset or destroy;
                                       palettes have 256 entries. NULL when count is 0 */
    int32_t count;                  /* 0 to 2; 0 = clears the screen */
    uint32_t forced;                /* bit i = rects[i] is a forced subtitle */
    uint32_t reserved[2];           /* zero */
} BaleSubPgsEvent;

uint32_t bale_sub_pgs_abi_version(void); /* returns 1 */

/* PGS has no setup bytes. NULL on failure. */
void* bale_sub_pgs_create(void);

/* Decodes one packet. Returns EVENT, NONE or a negative error. If a packet holds several sets, the last one counts. */
int32_t bale_sub_pgs_decode(void* handle, const uint8_t* data, size_t size, BaleSubPgsEvent* event);

/* Drops everything (seek or flush). */
void bale_sub_pgs_reset(void* handle);

void bale_sub_pgs_destroy(void* handle);

#ifdef __cplusplus
}
#endif
#endif /* BALE_SUB_PGS_H */
