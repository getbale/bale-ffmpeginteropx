#ifndef BALE_SUB_DVB_H
#define BALE_SUB_DVB_H

/* DVB subtitle (ETSI EN 300 743) decode in Bale's bale_gpu.dll (bale_sub_dvb_*), ABI 1: Bale's own Rust
   decoder, an alternative to FFmpeg's `dvbsub` decoder that the FFmpegInteropX fork uses when
   MediaSourceConfig.FFmpegOptions has bale_sub_dvb_decoder=1 and every export below resolves. Output as
   FFmpeg's decoder with its default options: one rect per displayed region that has had an object drawn into
   it, in reverse page-composition order, positioned by the page composition plus the display-definition
   window; the region's CLUT for its depth (4, 16 or 256 entries) or the standard's default CLUT; start 0
   and end page_time_out * 1000 ms; an event with no rects clears the screen. Page and region state (regions,
   CLUTs, versions, display definition) carries across packets, so call reset on every seek or flush.

   Known, deliberate differences from FFmpeg, where the standard is followed instead: with no CLUT segment the
   standard's default CLUT is used (FFmpeg's default compute_clut=auto invents a grey ramp instead); the last
   2-bit-coded (reduced) CLUT entry of a segment is applied (FFmpeg drops it); pixels skipped by the
   non-modifying colour flag keep the x position advancing (FFmpeg packs the rest of the line to the left); the
   canvas is always the display definition or 720x576 (FFmpeg reports 0x0 until a packet carries a full page).
   Linux A/B against FFmpeg 9.0.2: 640 of 656 packets in 32 fixtures identical (a real broadcast sample and
   hand-built sets), the other 16 are these four differences.

   Limits: a region over 4096x2160, more than 16 MiB of regions in total, or more than 64 regions or CLUTs is
   rejected (E_SIZE); at most 256 object references per region and 64 page-composition entries are kept, so an
   event has at most 64 rects. Packets are parsed in place, so their size is not limited.

   Threading: a handle is used by one thread at a time (the caller serialises); different handles are
   independent. No call logs anything but fixed strings and numbers. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* bale_sub_dvb_decode results (same values as bale_sub_dvd_*). */
#define BALE_SUB_DVB_EVENT 1     /* *event was filled (count may be 0: clear the screen) */
#define BALE_SUB_DVB_NONE 0      /* the packet only updated state (e.g. a display set split over packets) */
#define BALE_SUB_DVB_E_ARG (-1)  /* null handle/pointer */
#define BALE_SUB_DVB_E_DATA (-2) /* malformed segment; it and the rest of the packet are dropped, segments
                                    before it stay applied, the handle stays usable */
#define BALE_SUB_DVB_E_SIZE (-3) /* a region over 4096x2160, over 16 MiB of regions in total, or over 64
                                    regions/CLUTs; that segment and the rest of the packet are dropped */

/* The rect of Bale's bitmap subtitle sink (bale_sub_bitmap_* ABI 1, BaleSubtitleSink.h): x, y, w, h,
   linesize (= w), nb_colors (4, 16 or 256), indices, palette as native-endian 0xAARRGGBB, straight alpha. */
struct BaleSubBitmapRect;

typedef struct BaleSubDvbEvent {
    uint32_t start_ms;              /* relative to the packet's pts; always 0 */
    uint32_t end_ms;                /* relative; page_time_out * 1000, 0 = no time-out (use the packet
                                       duration, or show until the next event) */
    int32_t canvas_w, canvas_h;     /* the display definition segment's size (kept until a new one, as FFmpeg
                                       does), else 720x576 */
    const struct BaleSubBitmapRect* rects; /* owned by the handle, valid until the next decode, reset or
                                       destroy; NULL when count is 0 */
    int32_t count;                  /* 0..64; 0 = clear */
    uint32_t reserved[3];           /* zero */
} BaleSubDvbEvent;                  /* 40 bytes on 64-bit, like BaleSubDvdEvent */

uint32_t bale_sub_dvb_abi_version(void); /* returns 1 */

/* codec_private: the Matroska CodecPrivate / FFmpeg extradata (composition page id, ancillary page id,
   subtitling type per language; may be NULL with size 0). It is kept for a later page filter and does not
   change the output in ABI 1: like FFmpeg's default (dvb_substream=-1), segments of every page are used.
   NULL on failure. */
void* bale_sub_dvb_create(const uint8_t* codec_private, size_t size);

/* Decodes one packet: a PES data field with or without its leading 0x20 0x00 (FFmpeg's demuxers strip it).
   Returns EVENT, NONE or a negative error. An event is emitted at the end-of-display-set segment, or at the
   end of a packet that held page, region, CLUT and object segments without one (as FFmpeg does). */
int32_t bale_sub_dvb_decode(void* handle, const uint8_t* data, size_t size, BaleSubDvbEvent* event);

/* Drops all page, region, CLUT and display-definition state (seek or flush). */
void bale_sub_dvb_reset(void* handle);

void bale_sub_dvb_destroy(void* handle);

#ifdef __cplusplus
}
#endif
#endif /* BALE_SUB_DVB_H */
