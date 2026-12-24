#ifndef BALE_DEMUX_H
#define BALE_DEMUX_H

/* Container demux in Bale's bale_gpu.dll (bale_demux_*), ABI 1.
   Bale's own Rust demuxers, an alternative to libavformat that this fork uses when
   MediaSourceConfig.FFmpegOptions has bale_demux set (see "Option" below) and every export resolves.
   ABI 1 covers Matroska/WebM and MPEG-TS/M2TS; MP4 takes the same calls later (BALE_DEMUX_FORMAT_*).

   Matroska output follows FFmpeg's demuxer as the wrapper sees it (measured with FFmpeg 9.1 at 74e43935, the
   build the wrapper links, not translated):
   - stream indices: tracks in file order, then attachments (AVFormatContext.streams order);
   - time base 1/1000 (TimestampScale reduced); pts per frame, laced frames included: with a known block
     duration D (BlockDuration, else DefaultDuration x frames rounded to the nearest tick, halves up: 24000/1001
     fps gives 42) frame i of n starts at block + floor(i*D/n); otherwise each frame ends where the next starts,
     using the frame's own sample count floored to ticks, and a frame after one of unknown length (no sample
     count, e.g. TrueHD) has no pts or dts;
   - MP3 (parsed fully by FFmpeg): the duration is the frame's own sample count floored to ticks, whatever
     BlockDuration or DefaultDuration say;
   - VFW (V_MS/VFW/FOURCC) video: block timestamps are decode order: dts = the block timestamp, pts
     BALE_DEMUX_NOPTS, except MPEG-4 B-VOPs (first VOP's vop_coding_type 2), which get pts = dts as FFmpeg's
     generic layer gives them;
   - CodecDelay is subtracted from every timestamp (rounded half up to ticks); for audio it is also given as
     initial_padding and as skip_samples on the first packet; DiscardPadding becomes discard_padding on
     the block's last frame (a negative one skip_samples on its first frame) and the duration is left as the
     container states it;
   - other video dts is BALE_DEMUX_NOPTS (Matroska stores none; FFmpeg's guessed dts comes from its generic
     layer and the wrapper does not use it), audio/subtitle dts = pts;
   - after a seek, audio and video packets before the seek track's first keyframe are dropped; packets
     after it are kept even if their pts is earlier; subtitles are not dropped. TrueHD/MLP then drop frames
     until the first one with a major sync, which takes the pts, dts and pos of the first frame read after the
     seek (FFmpeg's parser starts out of sync).
   Known differences are listed in the A/B report (first AAC duration).

   MPEG-TS / M2TS (188-, 192- and 204-byte packets; FFmpeg's "mpegts"), packet for packet as FFmpeg's demuxer:
   - stream indices: the PMT ES loops, program by program in PAT order, fixed at open (streams of a later PMT
     version are dropped); a Blu-ray TrueHD PID gives two streams, TrueHD then its AC-3 core;
   - time base 1/90000 for every stream; pts and dts as the stream carries them (video dts included), signed:
     a start within 60 s of the 33-bit wrap gives negative timestamps before it; discontinuities are kept;
   - audio PES are split into frames (the first frame of a PES has its pts and pos, later ones running
     timestamps as av_add_stable gives them, and pos -1; durations one frame rounded down); H.264/HEVC are cut
     into access units where FFmpeg's parsers cut them (once a picture has begun: its next first slice, or an
     H.264 SEI/SPS/PPS/delimiter, HEVC VPS..EOB/prefix SEI; key: H.264 IDR or a recovery-point SEI before the
     first slice, HEVC IRAP); other video one packet per PES. After a seek the bytes before the first start
     code join the first access unit, and TrueHD waits for a major sync as in Matroska (the frames after it
     run on from the first frame's pts until the next PES timestamp);
   - BALE_DEMUX_PKT_CORRUPT on the packet after a continuity-counter gap; pos = offset of the transport packet
     (M2TS: of its 192-byte unit) where the PES starts, -1 when another packet took it;
   - track start_time and duration as in "Stream timings" below, the end of each stream from the last 256 KiB
     on a seekable source of known size (largest pts + one frame; a video PES counts one frame at the
     standard frame rate its dts steps fit, rounded down), unknown otherwise; language as the ISO 639, DVB
     subtitling (0x59) or teletext (0x56) descriptor states it (the first entry; "und" kept, as FFmpeg
     reports it); extradata of DVB subtitles 5 bytes per entry (page ids, subtitling type), of teletext 2
     per entry (type/magazine, page), as FFmpeg; disposition hearing/visual impaired and clean effects
     (0x80, 0x100, 0x200); no titles, chapters or attachments; H.264/HEVC width/height from bale_codecpar on
     the parameter sets (extradata);
   - open reads ~5 s of packets (they are kept for read_packet, nothing is read twice) through the TS demuxer's
     own 64 KiB buffer (read_chunk does not apply), plus the tail read for the duration. max_packet_bytes bounds
     one PES or access unit; all assembly buffers together are bounded by 64 MiB (or 2 x max_packet_bytes when
     larger), so a stream that never ends a PES cannot grow memory.

   Stream timings (start_time, duration, format start/duration) are FFmpeg's after avformat_find_stream_info
   (measured with ffprobe 9.0.2 on real files; libavformat's update_stream_timings/fill_all_stream_timings):
   - the probe window: from the start until every audio/video track has 8 packets (at most 2000 packets or
     max_packet_bytes queued) and, within FFmpeg's default bounds (5 MB of packet data, one audio/video stream
     spanning 5 s, at most 20000 packets), until every MPEG-1/2/4 video track without extradata has a packet;
     MPEG-TS reads to those bounds. FFmpeg also reads on until every PGS track has a packet (it decodes one for
     its size), and to the bounds in a file with a stream it has no codec for (an attachment of another MIME
     type): only with BALE_DEMUX_CFG_WHOLE_PROBE, for comparisons, as playback needs neither.
     The window's packets stay queued for read_packet; on a forward-only source nothing is read twice;
   - own start: audio/video, the earliest pts among the track's first packets plus its skipped samples
     (rescaled, rounded); subtitles and data, their first packet's pts in the window; MPEG-TS audio/video,
     their first pts at open; Matroska VFW video and cover art have none;
   - format start: the earliest audio/video start; a subtitle/data start less than 1 s earlier (or the only
     one) wins; every value rescaled to microseconds on its own (av_rescale_q, halves away from zero);
   - format duration: Matroska's Segment Duration; MPEG-TS the largest track duration or the latest track end
     (own start + duration, each rescaled) minus the format start, whichever is larger;
   - a track with no own start gets the format start and the format duration, rescaled to its time base
     (Matroska: subtitles not seen in the window, cover art, attachments, VFW video; MPEG-TS: streams with no
     packet in the window); other Matroska tracks have no duration, MPEG-TS tracks their end minus their own
     start.

   IO model: synchronous, positional pull. The caller's read_at runs on the calling thread only, inside
   open/read_packet/seek/read_attachment. Header elements go through one internal buffer of
   read_chunk bytes (default 64 KiB); the part of a frame payload not already in that buffer is read
   straight into packet memory when it is read_chunk/2 or more, otherwise copied out of the buffer: one
   copy per payload byte in all cases (no AVIO bounce buffer). Content-encoded (zlib) frames are inflated
   into a temporary buffer first. Every packet memory carries its own read; nothing is read twice.

   Errors and panics: every export checks its pointers and struct sizes first; E_ARG writes nothing, and
   so do EOF and the other errors (outputs are written only on success). An internal panic is caught and
   returns E_DATA; the handle is then poisoned (every later call but destroy returns E_DATA; destroy still
   releases the packet memory it holds).

   Layout: explicit padding (reserved fields, written as zero), fixed x64 offsets (Xbox / Windows x64 MSVC; the
   same under the System V x64 ABI of the Linux tests). Growth (ABI 1.x): fields are only ever appended. Each
   struct with struct_size must have it set to at least its BALE_DEMUX_*_SIZE_1; bale_gpu reads and writes only
   the ABI 1 bytes, so a larger caller struct keeps its extra bytes untouched.

   Threading: a handle is used by one thread at a time (the wrapper already serialises demux under
   FFmpegReader's demuxMutex); different handles are independent. No internal threads. No call logs
   anything; bale_demux_stats gives fixed counters for the caller's own fixed-string log lines.

   Option: MediaSourceConfig.FFmpegOptions bale_demux (decimal, 0-2, default 0):
     0 = upstream behaviour (libavformat only; nothing here is called);
     1 = shadow: libavformat demuxes; after avformat_find_stream_info the seam also opens bale_demux on
         a second view of the same stream, compares the format and track fields (count, codec, time
         base, extradata CRC, start_time, duration, disposition, language), logs one fixed line per
         mismatch and closes it. No packets are read twice;
     2 = use bale_demux for the formats in bale_demux_formats when probe and open succeed; any open
         failure falls back to libavformat on the same stream (rewound), so 2 never loses playback.
   bale_demux_formats (decimal bit mask, 1-15, default 1): which BALE_DEMUX_FORMAT_* bits to try
   (1 Matroska/WebM, 8 MPEG-TS/M2TS; later 2 MP4, 4 fragmented MP4 over a forward-only stream). */

#include <stddef.h>
#include <stdint.h>

#include "bale_codecpar.h" /* BaleContainerVideo, BaleVideoParams, BALE_CODEC_* (video codec numbers) */

#ifdef __cplusplus
extern "C" {
#endif

/* Results. Values >= 0 are success. */
#define BALE_DEMUX_OK 0
#define BALE_DEMUX_EOF 1                /* read_packet: no more packets */
#define BALE_DEMUX_E_ARG (-1)           /* null handle/pointer, struct_size too small, index out of range */
#define BALE_DEMUX_E_DATA (-2)          /* malformed data. At open: not usable, fall back to FFmpeg. In
                                           read_packet: the bad element is skipped and the next call resyncs
                                           at the next cluster, MPEG-TS at the next sync byte run (the wrapper's
                                           SkipErrors counter applies;
                                           forward-only: scans on from the bytes not yet read) */
#define BALE_DEMUX_E_IO (-3)            /* read_at returned an error; seekable source: the handle is usable
                                           after seek/reset; forward-only source: every later read_packet
                                           returns E_SEEK (the wrapper remounts) */
#define BALE_DEMUX_E_UNSUPPORTED (-4)   /* valid file using a feature ABI 1 does not handle (content
                                           encryption, an unknown ContentCompression, EBMLMaxSizeLength > 8);
                                           at open: fall back to FFmpeg */
#define BALE_DEMUX_E_NOMEM (-5)         /* the allocator returned NULL */
#define BALE_DEMUX_E_LIMIT (-6)         /* a size above a BaleDemuxConfig limit; at open: fall back; in
                                           read_packet the block (MPEG-TS: the PES) holding the packet is
                                           skipped and the next call continues after it */
#define BALE_DEMUX_E_SEEK (-7)          /* the operation needs a backward read on a forward-only source, or a
                                           seek found no place to land (see bale_demux_seek) */
#define BALE_DEMUX_E_ABORTED (-8)       /* io->aborted returned nonzero (AVIOInterruptCB equivalent) */

#define BALE_DEMUX_NOPTS INT64_MIN
#define BALE_DEMUX_UNKNOWN_SIZE UINT64_MAX
/* Zeroed bytes after every packet's data, as libavcodec requires (AV_INPUT_BUFFER_PADDING_SIZE). */
#define BALE_DEMUX_PADDING 64

/* Formats: bale_demux_probe result, BaleDemuxFormat.format, the bale_demux_formats mask bits. */
#define BALE_DEMUX_FORMAT_NONE 0
#define BALE_DEMUX_FORMAT_MATROSKA 1u   /* Matroska and WebM (ABI 1) */
#define BALE_DEMUX_FORMAT_MP4 2u        /* ISO BMFF, progressive and fragmented, seekable source (later) */
#define BALE_DEMUX_FORMAT_FMP4_STREAM 4u /* fragmented MP4 on a forward-only source (later) */
#define BALE_DEMUX_FORMAT_MPEGTS 8u     /* 188-, 192-byte (M2TS) and 204-byte transport streams (ABI 1) */

/* ABI 1 struct sizes (struct_size must be at least these). */
#define BALE_DEMUX_IO_SIZE_1 56u
#define BALE_DEMUX_CONFIG_SIZE_1 48u
#define BALE_DEMUX_FORMAT_SIZE_1 80u
#define BALE_DEMUX_TRACK_SIZE_1 200u
#define BALE_DEMUX_AUDIO_PARAMS_SIZE_1 80u
#define BALE_DEMUX_CHAPTER_SIZE_1 56u
#define BALE_DEMUX_PACKET_SIZE_1 144u
#define BALE_DEMUX_STATS_SIZE_1 64u

/* Track kinds (AVMediaType order, attachment last). */
#define BALE_DEMUX_KIND_VIDEO 0
#define BALE_DEMUX_KIND_AUDIO 1
#define BALE_DEMUX_KIND_DATA 2
#define BALE_DEMUX_KIND_SUBTITLE 3
#define BALE_DEMUX_KIND_ATTACHMENT 4

/* Audio and subtitle codecs (BaleDemuxTrack.codec). Video codecs use bale_codecpar's BALE_CODEC_*
   (1-255); 0 = not in these lists (codec_name still says what FFmpeg would call it). */
#define BALE_DEMUX_CODEC_AAC 0x101
#define BALE_DEMUX_CODEC_AC3 0x102
#define BALE_DEMUX_CODEC_EAC3 0x103
#define BALE_DEMUX_CODEC_DTS 0x104
#define BALE_DEMUX_CODEC_TRUEHD 0x105
#define BALE_DEMUX_CODEC_MP3 0x106
#define BALE_DEMUX_CODEC_MP2 0x107
#define BALE_DEMUX_CODEC_MP1 0x108
#define BALE_DEMUX_CODEC_OPUS 0x109
#define BALE_DEMUX_CODEC_VORBIS 0x10A
#define BALE_DEMUX_CODEC_FLAC 0x10B
#define BALE_DEMUX_CODEC_ALAC 0x10C
#define BALE_DEMUX_CODEC_PCM_S16LE 0x10D
#define BALE_DEMUX_CODEC_PCM_S16BE 0x10E
#define BALE_DEMUX_CODEC_PCM_S24LE 0x10F
#define BALE_DEMUX_CODEC_PCM_S24BE 0x110
#define BALE_DEMUX_CODEC_PCM_S32LE 0x111
#define BALE_DEMUX_CODEC_PCM_S32BE 0x112
#define BALE_DEMUX_CODEC_PCM_F32LE 0x113
#define BALE_DEMUX_CODEC_PCM_F64LE 0x114
#define BALE_DEMUX_CODEC_PCM_U8 0x115
#define BALE_DEMUX_CODEC_SUBRIP 0x201
#define BALE_DEMUX_CODEC_ASS 0x202
#define BALE_DEMUX_CODEC_WEBVTT 0x203
#define BALE_DEMUX_CODEC_DVD_SUBTITLE 0x204
#define BALE_DEMUX_CODEC_DVB_SUBTITLE 0x205
#define BALE_DEMUX_CODEC_HDMV_PGS 0x206
#define BALE_DEMUX_CODEC_MOV_TEXT 0x207
#define BALE_DEMUX_CODEC_DVB_TELETEXT 0x208 /* MPEG-TS teletext (FFmpeg: dvb_teletext; not rendered by Bale) */
#define BALE_DEMUX_CODEC_ATTACHMENT 0x301 /* fonts and other files; image attachments are video tracks */
#define BALE_DEMUX_CODEC_MJPEG 0x302      /* cover art (FFmpeg: video stream, disposition ATTACHED_PIC) */
#define BALE_DEMUX_CODEC_PNG 0x303
#define BALE_DEMUX_CODEC_BIN_DATA 0x304 /* MPEG-TS private data streams (FFmpeg: bin_data) */

/* BaleDemuxIo.flags */
#define BALE_DEMUX_IO_SEEKABLE 1u /* read_at accepts any offset. Without it the source is forward-only
                                     (an IInputStream): offsets never go below the end of the last read;
                                     a forward gap is the callee's to skip (read and drop) */

/* Source. read_at fills buf[0..size) from absolute byte offset `offset` and returns the bytes read:
   size, or fewer only at the end of the source; 0 = at or past the end; negative = error (the demuxer
   returns E_IO and keeps no partial packet). It may block (network); it is never called concurrently
   for one handle. aborted may be NULL; it is checked before each read_at and between clusters. */
typedef struct BaleDemuxIo {
    uint32_t struct_size;                                                          /*  0 */
    uint32_t flags;                                                                /*  4 */
    uint64_t size;                                                                 /*  8: total bytes or BALE_DEMUX_UNKNOWN_SIZE */
    void* opaque;                                                                  /* 16 */
    int64_t (*read_at)(void* opaque, uint64_t offset, uint8_t* buf, uint64_t size); /* 24 */
    int32_t (*aborted)(void* opaque);                                              /* 32 */
    uint32_t reserved[4];                                                          /* 40: zero */
} BaleDemuxIo;                                                                     /* 56 */

/* Packet memory. alloc returns at least size + BALE_DEMUX_PADDING writable bytes and a token, or NULL.
   The demuxer writes the payload, zeroes the padding and hands data and token out in BaleDemuxPacket;
   from then on the caller owns them. release is called only for memory the demuxer never hands out
   (a read error or a seek in the middle of a block). The wrapper implements alloc with
   av_buffer_alloc(size + AV_INPUT_BUFFER_PADDING_SIZE), token = the AVBufferRef, and wraps the packet
   with pkt->buf = token: no copy between demuxer and decoder. Called on the demuxing thread only. */
typedef struct BaleDemuxAlloc {
    void* opaque;                                                     /*  0 */
    uint8_t* (*alloc)(void* opaque, uint64_t size, void** token);     /*  8 */
    void (*release)(void* opaque, void* token);                       /* 16 */
} BaleDemuxAlloc;                                                     /* 24 */

/* BaleDemuxConfig.flags */
#define BALE_DEMUX_CFG_EAGER_INDEX 1u /* read the seek index (Cues) at open; default: on the first seek, as
                                         FFmpeg (saves one remote range read at open on direct play) */
#define BALE_DEMUX_CFG_WHOLE_PROBE 2u /* read FFmpeg's whole probe window ("Stream timings" above), up to 5 MB
                                         more at open: to compare every value with FFmpeg's */

/* Limits; 0 = the default given. Each is a bound for malformed input, not a buffer that is allocated. */
typedef struct BaleDemuxConfig {
    uint32_t struct_size;        /*  0 */
    uint32_t flags;              /*  4 */
    uint32_t max_packet_bytes;   /*  8: default 32 MiB. Largest legitimate frames seen: ~4 MB (UHD Blu-ray
                                    HEVC intra at 128 Mbit/s peaks); 32 MiB is <1% of the 3328 MiB app
                                    budget, so a corrupt size field cannot exhaust shared CPU/GPU memory */
    uint32_t max_header_bytes;   /* 12: default 16 MiB, all Tracks/Tags/Chapters/CodecPrivate together.
                                    Attachments do not count: they are never read at open */
    uint32_t max_index_entries;  /* 16: default 1 << 20 (24 MiB at 24 bytes each). A 3-hour file with
                                    one cue per second per track has ~11k per track */
    uint32_t read_chunk;         /* 20: header buffer, default 65536, clamped to 4 KiB-16 MiB. All 17 real MKV/WebM samples had
                                    EBML header + SeekHead + Info + Tracks inside the first 64 KiB, so
                                    open costs one read (plus the Cues/Tags targets of the SeekHead).
                                    64 KiB sits inside one 1 MiB block of bale-core's range cache */
    uint32_t reserved[6];        /* 24: zero */
} BaleDemuxConfig;               /* 48 */

/* BaleDemuxFormat.flags */
#define BALE_DEMUX_FMT_INDEX 1u  /* a seek index exists (Cues); without it the first seek scans cluster
                                    headers once (payloads skipped) and keeps what it saw */
#define BALE_DEMUX_FMT_LIVE 2u   /* unknown-size Segment or Clusters; MPEG-TS on a forward-only source:
                                    duration may be NOPTS */

typedef struct BaleDemuxFormat {
    uint32_t struct_size;  /*  0 */
    uint32_t format;       /*  4: BALE_DEMUX_FORMAT_* */
    const char* name;      /*  8: FFmpeg's AVInputFormat.name ("matroska,webm", "mpegts"), static */
    uint32_t nb_tracks;    /* 16: = AVFormatContext.nb_streams (attachments included) */
    uint32_t nb_chapters;  /* 20: first edition only, as FFmpeg */
    int64_t start_time;    /* 24: microseconds (AV_TIME_BASE), see "Stream timings" above. The first
                              bale_demux_format/bale_demux_track call reads the probe window ahead; its packets
                              stay queued for read_packet, nothing is read twice */
    int64_t duration;      /* 32: microseconds; Segment Info Duration (MPEG-TS: from the track ends, see
                              "Stream timings"), NOPTS if unknown */
    int64_t bit_rate;      /* 40: bits/s from size and duration, 0 = unknown */
    const char* title;     /* 48: Segment Info Title, UTF-8, NUL-terminated, NULL = none; owned by the handle */
    uint32_t flags;        /* 56 */
    uint32_t reserved[5];  /* 60: zero */
} BaleDemuxFormat;         /* 80 */

/* BaleDemuxTrack.flags */
#define BALE_DEMUX_TRACK_ATTACHED_PIC 1u /* image attachment shown as a video track; its bytes come from
                                            bale_demux_read_attachment (the seam fills AVStream.attached_pic) */
#define BALE_DEMUX_TRACK_ENCODED 2u      /* ContentEncoding (header stripping or zlib) is undone per packet */

/* One AVStream. Strings and extradata are owned by the handle and valid until destroy. */
typedef struct BaleDemuxTrack {
    uint32_t struct_size;            /*   0 */
    uint32_t index;                  /*   4: = AVStream.index */
    uint32_t kind;                   /*   8: BALE_DEMUX_KIND_* */
    uint32_t codec;                  /*  12: BALE_CODEC_* / BALE_DEMUX_CODEC_*, 0 = other */
    const char* codec_name;          /*  16: FFmpeg's codec name ("h264", "dvd_subtitle"), static; the
                                             container's CodecID when FFmpeg has none; attachments by MIME
                                             type as FFmpeg ("ttf", "otf"), "" when FFmpeg has none */
    uint32_t time_base_num;          /*  24 */
    uint32_t time_base_den;          /*  28 */
    int64_t start_time;              /*  32: time base; see "Stream timings" above (own start, else the
                                             format start); NOPTS = unknown */
    int64_t duration;                /*  40: time base; see "Stream timings" (tracks without an own start:
                                             the format duration); NOPTS = unknown */
    uint32_t disposition;            /*  48: AV_DISPOSITION_* values (default 1, original 4, comment 8,
                                             forced 0x40, hearing 0x80, visual 0x100, attached_pic 0x400) */
    char language[4];                /*  52: ISO 639-2 + NUL from the Language element (spec default
                                             "eng" when absent; LanguageBCP47 ignored, as FFmpeg);
                                             "" when "und" */
    const char* title;               /*  56: Name, UTF-8, NUL-terminated, NULL = none */
    const uint8_t* extradata;        /*  64: in FFmpeg's form (codecpar.extradata): VFW minus the
                                             40-byte BITMAPINFOHEADER, ACM cbSize bytes, ALAC with its
                                             12-byte atom header, FLAC the 34-byte STREAMINFO, VP8/VP9
                                             none, otherwise CodecPrivate; MPEG-1/2/4 video without one: the
                                             headers before the first picture of the track's first packet
                                             (FFmpeg's extract_extradata, e.g. an MPEG-4 VOL); NULL = none */
    uint64_t extradata_size;         /*  72 */
    uint32_t codec_tag;              /*  80: fourcc FFmpeg would set (VFW biCompression, ACM wFormatTag), 0 */
    uint32_t bit_rate;               /*  84: bits/s, 0 = unknown */
    uint32_t sample_rate;            /*  88: audio */
    uint32_t channels;               /*  92 */
    uint64_t channel_mask;           /*  96: AV_CH_* bits when the container states a layout, 0 = by count */
    uint32_t bits_per_coded_sample;  /* 104: BitDepth, 0 */
    uint32_t block_align;            /* 108: ACM nBlockAlign, 0 */
    uint32_t frame_size;             /* 112: samples per frame when fixed (AAC 1024/960, AC-3 1536), 0 */
    uint32_t initial_padding;        /* 116: samples (CodecDelay) = codecpar.initial_padding */
    uint32_t trailing_padding;       /* 120: samples, 0 (MKV states it per block, see packet) */
    uint32_t seek_preroll;           /* 124: samples (SeekPreRoll), = codecpar.seek_preroll */
    uint32_t width;                  /* 128: video PixelWidth; VobSub canvas (CodecPrivate "size:"); PGS: the
                                             video size of its first packet, 0 when the probe window has
                                             none (each packet states it, too); 0 for cover
                                             art (its bytes are not read at open) */
    uint32_t height;                 /* 132 */
    int32_t rotation;                /* 136: display matrix degrees, av_display_rotation_get sign (MKV
                                             Projection / MP4 tkhd); 0 = none */
    uint32_t flags;                  /* 140: BALE_DEMUX_TRACK_* */
    const char* file_name;           /* 144: attachment FileName, UTF-8, NULL */
    const char* mime_type;           /* 152: attachment MediaType, NULL */
    uint64_t attachment_size;        /* 160: bytes, read on demand */
    uint32_t reserved[8];            /* 168: zero */
} BaleDemuxTrack;                    /* 200 */

/* BaleDemuxAudioParams.valid: which values are settled. A clear bit = unknown: the header data read so far does not
   decide it, or FFmpeg has no value there either (no profile, bit rate or frame size); its field is then 0
   (profile -99). */
#define BALE_AP_CODEC 0x001u                 /* codec */
#define BALE_AP_PROFILE 0x002u               /* profile */
#define BALE_AP_SAMPLE_RATE 0x004u           /* sample_rate */
#define BALE_AP_CHANNELS 0x008u              /* channels */
#define BALE_AP_CHANNEL_MASK 0x010u          /* channel_mask (0 with the bit set = ordered by count only) */
#define BALE_AP_BITS_PER_RAW_SAMPLE 0x020u   /* bits_per_raw_sample (0 with the bit set = FFmpeg reports none) */
#define BALE_AP_BITS_PER_CODED_SAMPLE 0x040u /* bits_per_coded_sample */
#define BALE_AP_BIT_RATE 0x080u              /* bit_rate */
#define BALE_AP_FRAME_SIZE 0x100u            /* frame_size */

/* An audio stream's codecpar as FFmpeg 9.1 has it after avformat_find_stream_info (bale_demux_audio_params). */
typedef struct BaleDemuxAudioParams {
    uint32_t struct_size;            /*   0 */
    uint32_t valid;                  /*   4: BALE_AP_* */
    uint32_t codec;                  /*   8: BALE_DEMUX_CODEC_*; differs from the track's where the frames say so
                                             (E-AC-3 in an AC-3 track, another MPEG audio layer) */
    int32_t profile;                 /*  12: AV_PROFILE_*: AAC LC/HE, EAC3_DDP_ATMOS, TRUEHD_ATMOS, DTS_* */
    uint32_t sample_rate;            /*  16: Hz, after SBR and the DTS extensions */
    uint32_t channels;               /*  20: with E-AC-3 dependent substreams and DTS extensions */
    uint64_t channel_mask;           /*  24: AV_CH_* bits */
    uint32_t bits_per_raw_sample;    /*  32: TrueHD/MLP, DTS-HD MA, FLAC, ALAC, 24/32-bit PCM */
    uint32_t bits_per_coded_sample;  /*  36: the container's BitDepth; PCM: the sample size */
    uint64_t bit_rate;               /*  40: bits/s */
    uint32_t frame_size;             /*  48: samples (AAC, TrueHD/MLP, MPEG audio) */
    uint32_t reserved[7];            /*  52: zero */
} BaleDemuxAudioParams;              /*  80 */

typedef struct BaleDemuxChapter {
    uint32_t struct_size;  /*  0 */
    uint32_t reserved0;    /*  4: zero */
    int64_t start_ns;      /*  8 */
    int64_t end_ns;        /* 16: NOPTS = until the next chapter */
    uint64_t uid;          /* 24 */
    const char* title;     /* 32: first ChapString, UTF-8, NULL */
    uint32_t reserved[4];  /* 40: zero */
} BaleDemuxChapter;        /* 56 */

/* BaleDemuxPacket.flags: the AV_PKT_FLAG_* values. */
#define BALE_DEMUX_PKT_KEY 1u      /* SimpleBlock keyframe bit, or a BlockGroup without ReferenceBlock */
#define BALE_DEMUX_PKT_CORRUPT 2u  /* MPEG-TS continuity-counter gap */
#define BALE_DEMUX_PKT_DISCARD 4u  /* decode but do not output (MP4 priming before the edit list, later) */

/* One AVPacket. data/buffer come from BaleDemuxAlloc and belong to the caller after the call; the side
   pointers belong to the handle and are valid until the next read_packet, seek, reset or destroy. */
typedef struct BaleDemuxPacket {
    uint32_t struct_size;            /*   0 */
    uint32_t track;                  /*   4: stream index */
    int64_t pts;                     /*   8: track time base, NOPTS */
    int64_t dts;                     /*  16: NOPTS for Matroska video; MPEG-TS: the stream's */
    int64_t duration;                /*  24: 0 = unknown */
    int64_t pos;                     /*  32: byte offset of the Block payload (MPEG-TS: of the PES start),
                                             FFmpeg's pkt->pos, -1 */
    uint8_t* data;                   /*  40: NULL when size is 0 */
    void* buffer;                    /*  48: alloc token */
    uint64_t size;                   /*  56 */
    uint32_t flags;                  /*  64: BALE_DEMUX_PKT_* */
    uint32_t skip_samples;           /*  68: AV_PKT_DATA_SKIP_SAMPLES start (first packet: CodecDelay) */
    uint32_t discard_padding;        /*  72: AV_PKT_DATA_SKIP_SAMPLES end (DiscardPadding) */
    uint32_t reserved0;              /*  76: zero */
    const uint8_t* new_extradata;    /*  80: AV_PKT_DATA_NEW_EXTRADATA (MP4 stsd change, later), NULL */
    uint64_t new_extradata_size;     /*  88 */
    const uint8_t* block_additional; /*  96: Matroska BlockAdditional: the HDR10+ BlockMore, else
                                             the first, NULL */
    uint64_t block_additional_size;  /* 104 */
    uint64_t block_add_id;           /* 112: its BlockAddID (4 = ITU-T T.35 (HDR10+), also when a
                                             BlockAdditionMapping gives T.35 another ID) */
    uint32_t reserved[6];            /* 120: zero */
} BaleDemuxPacket;                   /* 144 */

/* Seek flags. */
#define BALE_DEMUX_SEEK_ANY 1u /* the landing packet may be a non-keyframe (AVSEEK_FLAG_ANY) */

/* Diagnostics: counters only, for the caller's fixed-string log lines. */
typedef struct BaleDemuxStats {
    uint32_t struct_size;   /*  0 */
    uint32_t resyncs;       /*  4: E_DATA recoveries */
    uint64_t read_calls;    /*  8 */
    uint64_t read_bytes;    /* 16 */
    uint64_t direct_bytes;  /* 24: payload bytes read straight into packet memory */
    uint64_t seeks;         /* 32: non-contiguous read_at offsets */
    uint64_t dropped;       /* 40: packets skipped (discarded tracks, pre-keyframe after seek) */
    uint32_t reserved[4];   /* 48: zero */
} BaleDemuxStats;           /* 64 */

uint32_t bale_demux_abi_version(void); /* returns 1 */

/* Sniffs the first bytes of a source (4096 recommended; any size works). total_size may be
   BALE_DEMUX_UNKNOWN_SIZE. Returns one BALE_DEMUX_FORMAT_* bit or BALE_DEMUX_FORMAT_NONE. Pure. */
uint32_t bale_demux_probe(const uint8_t* head, uint64_t size, uint64_t total_size);

/* Opens a source: reads the headers (no packets, no attachments; Cues only with EAGER_INDEX).
   formats: BALE_DEMUX_FORMAT_* bits to accept. config may be NULL (defaults). io and alloc are copied.
   On success *handle is set; on any error nothing is left allocated and the caller rewinds and opens
   libavformat instead. */
int32_t bale_demux_open(const BaleDemuxIo* io, const BaleDemuxAlloc* alloc, const BaleDemuxConfig* config,
                        uint32_t formats, void** handle);

int32_t bale_demux_format(void* handle, BaleDemuxFormat* out);
int32_t bale_demux_track(void* handle, uint32_t index, BaleDemuxTrack* out);
int32_t bale_demux_chapter(void* handle, uint32_t index, BaleDemuxChapter* out);

/* Video tracks: the container half of bale_codecpar, filled from the track header (PixelWidth/Height,
   DisplayWidth/Height, DefaultDuration, Colour, MasteringMetadata, FieldOrder, FlagInterlaced,
   BlockAdditionMapping dvcC/dvvC as dovi_record; the pointer is owned by the handle until destroy).
   E_ARG for a non-video track (cover art included). */
int32_t bale_demux_container_video(void* handle, uint32_t index, BaleContainerVideo* out);

/* Video tracks: bale_codecpar_video run on the container fields, the extradata and the track's first
   keyframe, which the demuxer reads at the first call (it stays queued for read_packet; no copy).
   Read-ahead is bounded like the start-time probe (2000 packets or max_packet_bytes queued); without a
   keyframe in that window first_frame is empty. Returns bale_codecpar's result codes; *out is written unless
   E_ARG. */
int32_t bale_demux_video_params(void* handle, uint32_t index, BaleVideoParams* out);

/* Audio tracks: the stream parameters FFmpeg 9.1 reports after avformat_find_stream_info, from the container, the
   extradata and the header of the track's first packet; nothing is decoded. Values that stay open have their
   BALE_AP_* bit clear, never a guess:
   - AAC whose config does not say whether it has SBR: FFmpeg asks the first frame. A frame that cannot hold SBR
     settles it; one that can leaves sample_rate, profile and frame_size clear (mono: channels too). AAC other
     than Main/LC/SSR/LTP with SBR/PS: everything clear.
   - Headers that do not parse: the values they would settle.
   Call it before the first bale_demux_read_packet: the first call reads ahead to the track's first packet, bounded like
   the start-time probe (2000 packets or max_packet_bytes queued); the packets stay queued for read_packet.
   A track without a packet in that window keeps the container's and the extradata's values and returns OK.
   E_ARG for a track that is not audio. */
int32_t bale_demux_audio_params(void* handle, uint32_t index, BaleDemuxAudioParams* out);

/* AVStream.discard: 0 = deliver, 1 = drop (AVDISCARD_ALL). Dropped tracks' payloads are skipped without
   allocation or reading: the next read_at simply starts at a higher offset (on a forward-only source the
   callee skips the gap, see BALE_DEMUX_IO_SEEKABLE). MPEG-TS multiplexes every stream into one byte stream, so
   there its bytes are still read and parsed, but never copied into packet memory. Takes effect from the next
   block; packets already queued for the track are dropped.
   E_ARG for an index out of range or discard > 1. */
int32_t bale_demux_set_discard(void* handle, uint32_t index, uint32_t discard);

/* Next packet in file order. OK (packet filled), EOF, or an error (see the codes). Laced frames come
   one per call; the block's later frames are read when their turn comes. */
int32_t bale_demux_read_packet(void* handle, BaleDemuxPacket* out);

/* avformat_seek_file as FFmpeg 9.1 runs it for these containers, in `track`'s time base. Matroska and MPEG-TS
   have no read_seek2, so libavformat falls back to av_seek_frame: BACKWARD when ts is further from min_ts than
   from max_ts (unsigned distances; INT64_MIN/INT64_MAX ends count as far), forward otherwise. The wrapper's
   forward seek (min_ts between the position and ts, max_ts INT64_MAX) is forward; its backward seek
   (INT64_MIN, ts) and av_seek_frame(BACKWARD), (INT64_MIN, ts, ts), are backward. min_ts/max_ts do nothing else, except
   that min_ts bounds a Matroska forward seek past the last keyframe (below).
   Matroska: ts is raised to the first index entry; backward lands on the last keyframe of `track` at or before
   ts, forward on the first at or after it (Cues, else every keyframe: a one-time cluster scan plus a walk);
   when a forward seek finds none, on the last keyframe if that is at or after min_ts (avformat_seek_file's
   retry), else the seek fails with E_SEEK, as FFmpeg fails it: a forward seek never lands before min_ts (a
   backward one ignores min_ts). track = -1 uses the first
   non-discarded video track, else the first non-discarded track (none: no keyframe wait). Queued frames,
   partial laces and per-codec duration state are dropped. E_SEEK on a forward-only source (the app
   remounts instead, as it does today). E_ARG for an attachment or cover-art track, a discarded track or
   min_ts > max_ts. Never returns EOF. On any error (no keyframe to land on, E_DATA/E_IO/E_LIMIT while loading the index) the
   handle reads on exactly where it was, queued packets included. With BALE_DEMUX_SEEK_ANY the keyframe
   drop rule is not applied; Matroska instead drops whole audio/video blocks before ts until the first one at
   or after ts (subtitles pass), as FFmpeg does. Discarding the track a seek waits on ends the wait.
   Matroska without Cues lands where FFmpeg does (measured, independent of what was read before the seek),
   also on keyframes that are not their cluster's first. The scan keeps each cluster's first keyframe; the
   seek then walks block headers from the cluster of the last one at or before ts to the first keyframe after
   ts, at most 64 MiB: past that a backward seek lands on the last keyframe found within it, a forward one on
   the next scanned cluster at or after ts. FFmpeg differs only where its own index is incomplete or larger:
   blocks of a track it discarded while reading are not indexed, past 1 MiB of index per stream it thins the
   index, and with Cues it also indexes the keyframes it has read.
   MPEG-TS has no index: FFmpeg's generic timestamp search (ff_gen_search behaviour, measured). A probe demuxes
   from a byte offset (rounded up to the packet grid, nothing in flight) to the first packet of the seek track
   with a dts and a position at or after it; the search brackets ts between the file's first and last such
   packet (the last found stepping back from the end in doubling windows from 1 KiB), then interpolates,
   bisects when an interpolation did not move the bracket, and steps linearly after that. Forward lands on the
   first probed packet with dts at or after ts, backward on the last at or before it; reading starts at its
   transport packet, nothing is dropped (the first packets need not be keyframes; SEEK_ANY changes nothing).
   Each probe reads at most 64 MiB. FFmpeg also caches the probed packets as an index for later seeks; this
   search starts afresh each time. A seekable source of unknown size cannot search: E_SEEK. */
int32_t bale_demux_seek(void* handle, int32_t track, int64_t min_ts, int64_t ts, int64_t max_ts,
                        uint32_t flags);

/* Attachment bytes [offset, offset + size) of track `index` (kind ATTACHMENT or ATTACHED_PIC).
   Returns bytes copied or a negative error. Reads the source; call it from the demuxing thread.
   On a forward-only source only bytes still in the header buffer can be read (an attachment just passed
   at open); anything else is E_SEEK. */
int64_t bale_demux_read_attachment(void* handle, uint32_t index, uint64_t offset, uint8_t* buf, uint64_t size);

/* After E_IO or E_ABORTED: drops partial state and queued packets; the next read_packet resumes at the
   next cluster after the last complete block (seekable sources) or fails with E_SEEK (forward-only).
   MPEG-TS keeps no partial packet across the error: reading retries the transport packet it failed on
   (forward-only: E_SEEK if the failed read had already passed part of it). */
void bale_demux_reset(void* handle);

int32_t bale_demux_stats(void* handle, BaleDemuxStats* out);

void bale_demux_destroy(void* handle);

#ifdef __cplusplus
}
#endif
#endif /* BALE_DEMUX_H */
