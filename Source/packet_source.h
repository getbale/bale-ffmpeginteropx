#ifndef PACKET_SOURCE_H
#define PACKET_SOURCE_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Zero descriptors including outputs, set struct_size to sizeof each.
 * All pointers required except ctx and documented nullable fields.
 * Larger sizes accepted. Supply aligned live disjoint pointers and UTF-8 strings.
 * Outputs change only on success. */
typedef struct pks_source pks_source;
enum { PKS_OK=0, PKS_END=1, PKS_END_EMPTY=2,
       PKS_E_ARG=-1, PKS_E_UNSUPPORTED=-2, PKS_E_DATA=-3, PKS_E_NETWORK=-4, PKS_E_LIST_STALLED=-5,
       PKS_E_NOT_LISTED=-6, PKS_E_CANCELLED=-7, PKS_E_NOMEM=-8, PKS_E_INTERNAL=-9, PKS_E_INTERRUPTED=-10 };
enum { PKS_LIST=1, PKS_INIT, PKS_MEDIA };                       /* request kinds */
enum { PKS_WORKING=1, PKS_WAITING_FOR_LIST, PKS_QUEUE_FULL, PKS_FINISHED };

/* Network functions
 *
 * Supply every callback. The worker calls all of them except interrupt.
 * Callbacks must never throw or call back into this library.
 *
 * open borrows the request and its UTF-8 URI for this call only.
 * The range uses bytes. Offset 0 and length UINT64_MAX select the whole resource.
 * Only media requests have a sequence number.
 *
 * Set the stream and return 0 once the request is sent. For lists, wait for
 * redirects first. final_uri returns NULL or a UTF-8 string valid until close.
 * Each successful open gets one close, even after cancellation.
 *
 * read starts at the beginning of the range and advances by the number of
 * bytes returned. Short reads are allowed. Return 0 at the end of the range.
 * Buffer at most 1 MiB per request.
 *
 * The caller of seek or cancel invokes interrupt under a lock. Return at once.
 * interrupt(1) unblocks pending calls and interrupts new ones until interrupt(0).
 * A pending call stays interrupted even if the flag clears before it wakes.
 * close must still work. Cancellation leaves the interrupt set.
 */
typedef struct pks_request { uint32_t struct_size, kind; const char *uri; uint64_t offset, len, sequence;
    uint64_t reserved[2];
} pks_request;

typedef struct pks_net {                /* supplied by the app */
    uint32_t struct_size; void *ctx;
    int32_t (*open)(void *ctx, const pks_request *, void **stream);
    int64_t (*read)(void *ctx, void *stream, uint8_t *, uint64_t len);   /* 0 = end, -1 = interrupted, below = failed */
    const char *(*final_uri)(void *ctx, void *stream);                   /* lists only: the address after redirects */
    void (*close)(void *ctx, void *stream);
    void (*interrupt)(void *ctx, int32_t on);
    void (*released)(void *ctx);                                         /* last call, exactly once */
    uint64_t reserved[2];
} pks_net;

typedef struct pks_config {
    uint32_t struct_size, list_wait_ms;                 /* 0 = 60,000 */
    int64_t  start_us;                                  /* from the start of the list, 0 = the beginning */
    uint64_t tolerance_us, queue_bytes;                 /* queue_bytes 0 = 16 MiB, may exceed by one allocation */
    uint64_t reserved[2];
} pks_config;

typedef struct pks_info {
    uint32_t struct_size, track_count;
    int64_t  landed_us, list_position_us, duration_us;  /* packet clock, position in the list, INT64_MIN = unknown */
    uint64_t reserved[2];
} pks_info;

typedef struct pks_state {                              /* short lock only */
    uint32_t struct_size, phase; int32_t status; int64_t net_error;
    uint64_t queued_bytes, queued_us; /* allocated packet bytes and longest queued track duration */
    uint64_t reserved[2];
} pks_state;

enum { PKS_VIDEO=1, PKS_AUDIO=2, PKS_H264=1, PKS_HEVC=2, PKS_AAC=16, PKS_AC3=17, PKS_EAC3=18 };
enum { PKS_NONE=0, PKS_LENGTH_1=1, PKS_LENGTH_2=2, PKS_LENGTH_4=4, PKS_ANNEX_B=8, PKS_ADTS=16 };
enum { PKS_KEY=1, PKS_CORRUPT=2 };
enum { PKS_PROGRESSIVE=1, PKS_TOP_FIRST, PKS_BOTTOM_FIRST, PKS_INTERLACED };
enum { PKS_WIDTH=1, PKS_HEIGHT=2, PKS_FPS=4, PKS_SAR=8, PKS_FIELD_ORDER=16, PKS_ROTATION=32,
       PKS_COLOR=64, PKS_FULL_RANGE=128, PKS_MASTERING=256, PKS_LIGHT=512, PKS_SAMPLE_RATE=1024, PKS_CHANNELS=2048 };

/* Video uses a 1, 2 or 4 byte length prefix or Annex B (8).
 * PKS_ADTS means every AAC packet includes its ADTS header.
 * For ADTS, extradata is NULL and extradata_size is zero. Other audio uses PKS_NONE.
 * Zero-based tracks. Borrowed bytes survive until last release. Check valid bits.
 * Width and height in pixels, sample rate in Hz, fps and SAR as ratios.
 * Times in ticks of tb_num/tb_den seconds, INT64_MIN if unknown. */
typedef struct pks_track {
    uint32_t struct_size, kind, codec, packaging, tb_num, tb_den;
    int64_t start; /* first queued packet */
    const uint8_t *extradata;
    uint64_t extradata_size;
    uint32_t valid, width, height, fps_num, fps_den, sar_num, sar_den, field_order, rotation; /* clockwise degrees for display */
    uint32_t primaries, transfer, matrix, full_range; /* CICP including unspecified 2, then independent boolean */
    uint16_t mastering_xy[8]; /* R,G,B,white x/y pairs in 0.00002 */
    uint32_t max_luminance, min_luminance; /* 0.0001 cd/m2 */
    uint32_t max_cll, max_fall; /* cd/m2 */
    const uint8_t *dolby_vision; /* raw container record */
    uint64_t dolby_vision_size;
    uint32_t sample_rate, channels; /* for explicit HE-AAC the output rate */
    uint64_t reserved[2];
} pks_track;

typedef struct pks_packet {
    uint32_t struct_size, track, flags;
    int64_t pts, dts, duration; /* track ticks, INT64_MIN if unknown */
    uint8_t *data; /* writable, aligned to 64 with 64 zero bytes after payload */
    uint64_t size;
    void *token; /* empty packets have NULL data and token */
    const uint8_t *new_extradata; /* apply before decoding, borrowed until next read, seek or last release */
    uint64_t new_extradata_size;
    uint64_t reserved[2];
} pks_packet;

/* Threads
 *
 * Hold a reference throughout each call. Serialize read and seek with each other.
 * Other calls may run concurrently. Only wait_open, read and seek may block.
 * interrupt_read(1) makes read return PKS_E_INTERRUPTED without consuming a
 * packet. Call interrupt_read(0) to resume reading.
 *
 * Opening and seeking
 *
 * create copies the inputs and returns one reference. If it fails, the worker
 * never calls released. Repeated calls to wait_open return the same result.
 * Until opening succeeds, track, read and seek return PKS_E_ARG.
 * Seek targets use packet clock microseconds. A seek may land early within
 * the requested tolerance. PKS_E_NOT_LISTED preserves playback. Other seek
 * errors persist until a successful seek.
 *
 * Errors
 *
 * open and read on the network return -1 on interruption or a lower value
 * on failure. A request that returns -1 without an interrupt also fails.
 * Network failure stops loading until a seek. net_error holds the host code.
 *
 * state.status is zero while loading. It shows the final status immediately.
 * read delivers queued packets before returning that status. PKS_E_DATA may
 * be recoverable. PKS_END follows at least one packet since opening or seeking.
 * PKS_END_EMPTY means there were none.
 *
 * Closing
 *
 * cancel discards queued packets and wakes all waiters. From then on,
 * wait_open, track, read and seek return PKS_E_CANCELLED.
 * The last release cancels automatically. Neither call joins the worker.
 * Keep ctx alive through released. The worker calls it exactly once after
 * closing every stream. It is the last callback.
 *
 * Memory
 *
 * Call free_packet once per non-NULL token. Any thread can do this, even
 * after released. Keep the library loaded until the worker has exited and
 * all packets have been freed.
 */
typedef struct pks_api {
    uint32_t struct_size, version;
    int32_t (*create)(const char *uri, const pks_net *, const pks_config *, pks_source **);
    int32_t (*wait_open)(pks_source *, pks_info *);
    int32_t (*track)(pks_source *, uint32_t index, pks_track *);
    int32_t (*read)(pks_source *, pks_packet *);
    int32_t (*seek)(pks_source *, int64_t target_us, uint64_t tolerance_us, int64_t *landed_us);
    void (*state)(pks_source *, pks_state *);
    void (*interrupt_read)(pks_source *, int32_t on);
    void (*cancel)(pks_source *);
    void (*retain)(pks_source *);
    void (*release)(pks_source *);
    void (*free_packet)(void *token);
    uint64_t reserved[2];
} pks_api;

/* Static table, NULL unless version is 1. */
const pks_api *packet_source_get_api(uint32_t version);
#ifdef __cplusplus
}
#endif
#endif
