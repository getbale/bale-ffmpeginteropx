#ifndef BALE_CODECPAR_H
#define BALE_CODECPAR_H

/* Video codec parameters in Bale's bale_gpu.dll (bale_codecpar_*), ABI 1. Derives what the wrapper takes from
   FFmpeg's AVCodecParameters and stream side data (codec profile and level, size, sample aspect ratio, colour,
   chroma location, field order, bit depth, HDR10 static metadata, the Dolby Vision configuration, NAL length size,
   decoded picture buffer and reorder depth) from the container's values (BaleContainerVideo), the codec
   configuration record and the first keyframe, so the wrapper's C++ SPS walkers (D3D11DecoderPoolSize.h) can go.
   Written from the codec specifications (no FFmpeg code); Linux A/B against ffprobe on 56 files (H.264, HEVC, AV1,
   VP9, MPEG-2; MKV/WebM/MP4/Annex B; Dolby Vision 5 and 8): every compared field equal or a listed FFmpeg
   convention, and the DPB equal to the wrapper's C++ walker on every H.264/HEVC file.

   Option: MediaSourceConfig.FFmpegOptions bale_codecpar (decimal, 0-2, default 0):
     0 = upstream behaviour (FFmpeg's codecpar only; nothing here is called);
     1 = shadow: also call bale_codecpar_video after avformat_find_stream_info, compare field by field, log one
         fixed line per mismatch, keep FFmpeg's values;
     2 = use these values (needs bale_demux; FFmpeg's values are then not available).

   Known FFmpeg conventions (expected shadow differences, not errors): FFmpeg's bits_per_raw_sample is 0 except
   for H.264 (bit_depth here is real for every codec); FFmpeg reports no VP9 level (here: the vpcC level);
   FFmpeg assumes 25 fps for raw elementary streams; raw HEVC field order is unknown in FFmpeg (progressive here);
   FFmpeg copies the container's HDR10 metadata onto frames (first_frame_* here is the bitstream's only).

   Pure parsing: no state between calls (bale_codecpar_keyframe keeps its state in the caller's BaleVideoParams),
   nothing allocated is kept, thread-safe, logs nothing. Input pointers are only read during the call and never
   kept; the output structs hold no pointers. A caught internal failure returns BALE_CODECPAR_E_DATA.
   Layout: every struct has explicit padding (reserved fields, written as zero) and fixed offsets for x64 (the only
   target: Xbox Series, Windows x64 MSVC; the offsets are the same under the System V x64 ABI of the Linux tests).
   Growth (ABI 1.x): fields are only ever appended. struct_size must be at least the ABI 1 size
   (BALE_CODECPAR_CONTAINER_SIZE_1 / BALE_CODECPAR_PARAMS_SIZE_1); bale_gpu reads and writes only the fields it
   knows, so a caller with a larger struct gets its extra bytes untouched.
   Colour values are ITU-T H.273 code points; range, chroma location and field order use FFmpeg's public
   AVColorRange / AVChromaLocation / AVFieldOrder numbering, and profiles the public AV_PROFILE_* numbers (listed
   below), so shadow mode compares 1:1. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Results. Values >= 0 are success. */
#define BALE_CODECPAR_OK 0
#define BALE_CODECPAR_SAME 1        /* bale_codecpar_keyframe: sequence parameter sets found, unchanged */
#define BALE_CODECPAR_CHANGED 2     /* bale_codecpar_keyframe: sequence parameter sets changed; *params updated */
#define BALE_CODECPAR_E_ARG (-1)    /* null pointer, struct_size too small, unknown codec value, an input larger than
                                       its limit below, or a NULL pointer with a non-zero size */
#define BALE_CODECPAR_E_DATA (-2)   /* no or unparsable sequence header in extradata and first_frame (e.g.
                                       first_frame is not a keyframe and the configuration has no parameter sets),
                                       or a caught internal failure; *out holds the container fields, `valid`
                                       says which. bale_codecpar_keyframe: *params is left unchanged */
#define BALE_CODECPAR_E_UNSUPPORTED (-3) /* the codec is known but ABI 1 derives no bitstream fields for it (VP8,
                                       MPEG-4 Part 2, VC-1, WMV3), or the stream uses a coding this ABI does not
                                       describe (H.264 MVC/SVC subset SPS only, HEVC general_profile_space != 0,
                                       an AV1 reduced still-picture header); *out holds the container fields; the
                                       caller keeps FFmpeg's values */

/* Input limits (bytes). Parameter sets are small; a larger input is a caller error (E_ARG). */
#define BALE_CODECPAR_MAX_EXTRADATA (1u << 20)   /* 1 MiB */
#define BALE_CODECPAR_MAX_PACKET (64u << 20)     /* 64 MiB: first_frame and bale_codecpar_keyframe's packet */
#define BALE_CODECPAR_MAX_DOVI_RECORD 1024u
/* Within those, the parsers bound their own work: at most 4096 NAL units per buffer are looked at, parameter-set
   and SEI NAL units over 64 KiB are skipped (an oversized SPS is neither parsed nor hashed), and only the first
   64 bytes of a slice are read (its header). */

/* Codecs (BaleContainerVideo.codec, BaleVideoParams.codec). */
#define BALE_CODEC_H264 1
#define BALE_CODEC_HEVC 2
#define BALE_CODEC_AV1 3
#define BALE_CODEC_VP9 4
#define BALE_CODEC_VP8 5
#define BALE_CODEC_MPEG2 6
#define BALE_CODEC_VC1 7
#define BALE_CODEC_WMV3 8
#define BALE_CODEC_MPEG4 9

/* Profiles: FFmpeg's public AV_PROFILE_* values (libavcodec/defs.h), so CodecChecker's lists keep their meaning.
   H.264: profile_idc, | 0x200 for Constrained Baseline (constraint_set1 with profile_idc 66), | 0x800 for the Intra
   variants (constraint_set3 with profile_idc 110, 122 or 244). HEVC: general_profile_idc. AV1: seq_profile. VP9:
   profile. MPEG-2: the 3 profile bits of profile_and_level_indication (the 4:2:2 escape codes give 0). -99 =
   unknown. */
#define BALE_PROFILE_UNKNOWN (-99)
#define BALE_PROFILE_H264_CONSTRAINED 0x200
#define BALE_PROFILE_H264_INTRA 0x800
#define BALE_PROFILE_H264_BASELINE 66
#define BALE_PROFILE_H264_CONSTRAINED_BASELINE (66 | BALE_PROFILE_H264_CONSTRAINED)
#define BALE_PROFILE_H264_MAIN 77
#define BALE_PROFILE_H264_EXTENDED 88
#define BALE_PROFILE_H264_HIGH 100
#define BALE_PROFILE_H264_HIGH_10 110
#define BALE_PROFILE_H264_HIGH_10_INTRA (110 | BALE_PROFILE_H264_INTRA)
#define BALE_PROFILE_H264_HIGH_422 122
#define BALE_PROFILE_H264_HIGH_422_INTRA (122 | BALE_PROFILE_H264_INTRA)
#define BALE_PROFILE_H264_HIGH_444_PREDICTIVE 244
#define BALE_PROFILE_H264_HIGH_444_INTRA (244 | BALE_PROFILE_H264_INTRA)
#define BALE_PROFILE_H264_CAVLC_444 44
#define BALE_PROFILE_HEVC_MAIN 1
#define BALE_PROFILE_HEVC_MAIN_10 2
#define BALE_PROFILE_HEVC_MAIN_STILL_PICTURE 3
#define BALE_PROFILE_HEVC_REXT 4
#define BALE_PROFILE_HEVC_SCC 9
#define BALE_PROFILE_AV1_MAIN 0
#define BALE_PROFILE_AV1_HIGH 1
#define BALE_PROFILE_AV1_PROFESSIONAL 2
#define BALE_PROFILE_VP9_0 0
#define BALE_PROFILE_VP9_1 1
#define BALE_PROFILE_VP9_2 2
#define BALE_PROFILE_VP9_3 3
#define BALE_PROFILE_MPEG2_422 0
#define BALE_PROFILE_MPEG2_HIGH 1
#define BALE_PROFILE_MPEG2_SS 2
#define BALE_PROFILE_MPEG2_SNR_SCALABLE 3
#define BALE_PROFILE_MPEG2_MAIN 4
#define BALE_PROFILE_MPEG2_SIMPLE 5
#define BALE_LEVEL_UNKNOWN (-99)

/* "Not stated" for the container's 8-bit fields. */
#define BALE_CODECPAR_UNSET 0xFF

/* ABI 1 struct sizes (struct_size must be at least these). */
#define BALE_CODECPAR_CONTAINER_SIZE_1 112u
#define BALE_CODECPAR_PARAMS_SIZE_1 192u

/* What the container says. The C++ seam fills it from FFmpeg's AVStream and coded side data in shadow mode, and
   bale_demux fills it later. Read during the call only. */
typedef struct BaleContainerVideo {
    uint32_t struct_size;            /*  0: sizeof(BaleContainerVideo), at least BALE_CODECPAR_CONTAINER_SIZE_1 */
    uint32_t codec;                  /*  4: BALE_CODEC_* */
    uint32_t width;                  /*  8: track header size; 0 = not stated (informational) */
    uint32_t height;                 /* 12 */
    uint32_t sar_num;                /* 16: MKV DisplayWidth/Height or MP4 pasp, reduced; 0 = not stated */
    uint32_t sar_den;                /* 20 */
    uint32_t frame_rate_num;         /* 24: MKV DefaultDuration or MP4 stts average; 0 = not stated */
    uint32_t frame_rate_den;         /* 28 */
    uint8_t primaries;               /* 32: H.273; BALE_CODECPAR_UNSET = not stated (2 = stated as unspecified,
                                               which counts as not stated) */
    uint8_t transfer;                /* 33 */
    uint8_t matrix;                  /* 34 */
    uint8_t range;                   /* 35: 0 unspecified, 1 limited, 2 full; UNSET = not stated (0 counts as not
                                               stated) */
    uint8_t chroma_siting_h;         /* 36: MKV ChromaSitingHorz (0 unspecified, 1 left, 2 half); UNSET */
    uint8_t chroma_siting_v;         /* 37: MKV ChromaSitingVert (0, 1 top, 2 half); UNSET */
    uint8_t flag_interlaced;         /* 38: MKV FlagInterlaced (0 undetermined, 1 interlaced, 2 progressive); UNSET */
    uint8_t field_order;             /* 39: MKV FieldOrder (0, 1, 2, 6, 9, 14); UNSET. Used only with
                                               flag_interlaced 1 (as FFmpeg) */
    uint8_t has_mastering;           /* 40: 1 = mastering_* valid */
    uint8_t has_cll;                 /* 41: 1 = max_cll/max_fall valid */
    uint8_t reserved0[2];            /* 42: zero */
    uint16_t mastering_primaries[8]; /* 44: R x,y, G x,y, B x,y, white x,y in 0.00002 units */
    uint32_t mastering_max;          /* 60: 0.0001 cd/m2 */
    uint32_t mastering_min;          /* 64: 0.0001 cd/m2 */
    uint16_t max_cll;                /* 68: cd/m2 */
    uint16_t max_fall;               /* 70 */
    const uint8_t* dovi_record;      /* 72: dvcC/dvvC/dvwC payload or MKV BlockAddIDExtraData; NULL = none.
                                               Read during the call only */
    uint64_t dovi_record_size;       /* 80: at most BALE_CODECPAR_MAX_DOVI_RECORD; fewer than 5 bytes = none */
    uint32_t reserved1[6];           /* 88: zero */
} BaleContainerVideo;                /* 112 */

/* BaleVideoParams.valid bits. */
#define BALE_VP_PROFILE          (1u << 0)
#define BALE_VP_LEVEL            (1u << 1)
#define BALE_VP_SIZE             (1u << 2)  /* width, height */
#define BALE_VP_CODED_SIZE       (1u << 3)  /* coded_width, coded_height */
#define BALE_VP_SAR              (1u << 4)
#define BALE_VP_FRAME_RATE       (1u << 5)
#define BALE_VP_BIT_DEPTH        (1u << 6)
#define BALE_VP_CHROMA_FORMAT    (1u << 7)
#define BALE_VP_COLOUR           (1u << 8)  /* primaries, transfer, matrix, range (resolved) */
#define BALE_VP_BITSTREAM_COLOUR (1u << 9)  /* bitstream_* (the sequence header said something) */
#define BALE_VP_CHROMA_LOCATION  (1u << 10)
#define BALE_VP_FIELD_ORDER      (1u << 11)
#define BALE_VP_NAL_LENGTH_SIZE  (1u << 12) /* H.264/HEVC: nal_length_size (0 = Annex B) */
#define BALE_VP_DPB              (1u << 13) /* dpb_size */
#define BALE_VP_REORDER          (1u << 14) /* reorder_frames */
#define BALE_VP_MASTERING        (1u << 15) /* stream-level (container), as FFmpeg's coded side data */
#define BALE_VP_CLL              (1u << 16)
#define BALE_VP_DOVI             (1u << 17)
#define BALE_VP_FIRST_FRAME_HDR  (1u << 18) /* first_frame_* were looked for (H.264/HEVC SEI, AV1 metadata OBUs) */
#define BALE_VP_FILM_GRAIN       (1u << 19)

/* BaleVideoParams.container_fields bits: which resolved values came from the container. bale_codecpar_keyframe
   keeps those and re-derives the others. */
#define BALE_CF_PRIMARIES       (1u << 0)
#define BALE_CF_TRANSFER        (1u << 1)
#define BALE_CF_MATRIX          (1u << 2)
#define BALE_CF_RANGE           (1u << 3)
#define BALE_CF_SAR             (1u << 4)
#define BALE_CF_FRAME_RATE      (1u << 5)
#define BALE_CF_CHROMA_LOCATION (1u << 6)
#define BALE_CF_FIELD_ORDER     (1u << 7)

/* Filled by bale_codecpar_video (every field it knows is written; unknown ones are 0 or the UNKNOWN value), then
   read and updated by bale_codecpar_keyframe. The caller owns it; it holds no pointers. */
typedef struct BaleVideoParams {
    uint32_t struct_size;            /*   0: caller sets sizeof(BaleVideoParams), >= BALE_CODECPAR_PARAMS_SIZE_1 */
    uint32_t valid;                  /*   4: BALE_VP_* */
    int32_t profile;                 /*   8: BALE_PROFILE_* */
    int32_t level;                   /*  12: H.264 level_idc (9 = 1b), HEVC general_level_idc, AV1 seq_level_idx of
                                                operating point 0, VP9 vpcC level, MPEG-2 level nibble;
                                                BALE_LEVEL_UNKNOWN */
    uint32_t width;                  /*  16: display size from the sequence header (cropped) */
    uint32_t height;                 /*  20 */
    uint32_t coded_width;            /*  24: before cropping (H.264 macroblocks, HEVC luma samples) */
    uint32_t coded_height;           /*  28 */
    uint32_t sar_num;                /*  32: container first, then bitstream (the wrapper's rule) */
    uint32_t sar_den;                /*  36 */
    uint32_t frame_rate_num;         /*  40: container first, then VUI/sequence header timing */
    uint32_t frame_rate_den;         /*  44 */
    uint8_t bit_depth;               /*  48: luma; real for every codec (FFmpeg's bits_per_raw_sample is 0 except
                                                for H.264) */
    uint8_t chroma_format;           /*  49: 0 monochrome, 1 4:2:0, 2 4:2:2, 3 4:4:4 */
    uint8_t primaries;               /*  50: resolved: the container's if stated, else the bitstream's, else 2 */
    uint8_t transfer;                /*  51 */
    uint8_t matrix;                  /*  52 */
    uint8_t range;                   /*  53: AVColorRange: 0 unspecified, 1 limited, 2 full */
    uint8_t bitstream_primaries;     /*  54: the sequence header's own values (2 / range 0 when absent) */
    uint8_t bitstream_transfer;      /*  55 */
    uint8_t bitstream_matrix;        /*  56 */
    uint8_t bitstream_range;         /*  57 */
                                     /*     HEVC: with a VUI present these are always reported
                                                (BALE_VP_BITSTREAM_COLOUR set): the parser stores 2/2/2 when
                                                colour_description is absent, and the range from
                                                video_full_range_flag, which then counts as stated */
    uint8_t chroma_location;         /*  58: AVChromaLocation: 0 unspecified, 1 left, 2 center, 3 topleft, 4 top,
                                                5 bottomleft, 6 bottom */
    uint8_t field_order;             /*  59: AVFieldOrder: 0 unknown, 1 progressive, 2 tt, 3 bb, 4 tb, 5 bt */
    uint8_t full_range_pix_fmt;      /*  60: 1 = FFmpeg would report yuvj* (bitstream full range, 8-bit
                                                H.264/HEVC) */
    uint8_t nal_length_size;         /*  61: 1, 2 or 4 for avcC/hvcC; 0 = Annex B */
    uint8_t dpb_size;                /*  62: pictures the decoder keeps, current one included (2-17; VP9 9); the
                                                largest over the stream's SPSs, as D3D11DecoderPoolSize */
    uint8_t reorder_frames;          /*  63: frames held back for output order (FFmpeg's has_b_frames) */
    uint8_t has_mastering;           /*  64: container (stream-level) mastering display */
    uint8_t has_cll;                 /*  65: container content light level */
    uint8_t first_frame_has_mastering; /* 66: SEI 137 / AV1 metadata OBU type 2 in the first keyframe */
    uint8_t first_frame_has_cll;     /*  67: SEI 144 / AV1 metadata OBU type 1 */
    uint16_t mastering_primaries[8]; /*  68: as in BaleContainerVideo */
    uint32_t mastering_max;          /*  84 */
    uint32_t mastering_min;          /*  88 */
    uint16_t max_cll;                /*  92 */
    uint16_t max_fall;               /*  94 */
    uint8_t has_dovi;                /*  96 */
    uint8_t dv_version_major;        /*  97 */
    uint8_t dv_version_minor;        /*  98 */
    uint8_t dv_profile;              /*  99 */
    uint8_t dv_level;                /* 100 */
    uint8_t dv_rpu_present;          /* 101 */
    uint8_t dv_el_present;           /* 102 */
    uint8_t dv_bl_present;           /* 103 */
    uint8_t dv_bl_compat_id;         /* 104 */
    uint8_t film_grain;              /* 105: AV1 film_grain_params_present */
    uint8_t level_lenient;           /* 106: 1 = the stated level is too low for the picture size; parsed anyway */
    uint8_t interlaced_coding;       /* 107: H.264 frame_mbs_only_flag == 0, MPEG-2 progressive_sequence == 0, HEVC
                                                field_seq_flag */
    uint32_t codec;                  /* 108: BALE_CODEC_* (copied from the container; bale_codecpar_keyframe reads
                                                it) */
    uint64_t parameter_set_hash;     /* 112: 64-bit FNV-1a over the SPS NAL units last parsed (as coded, header
                                                byte(s) included, in stream order); 0 = none. Set by
                                                bale_codecpar_video, read and updated by bale_codecpar_keyframe */
    uint32_t container_fields;       /* 120: BALE_CF_* */
    uint32_t reserved0;              /* 124: zero */
    uint16_t first_frame_mastering_primaries[8]; /* 128: as mastering_primaries (AV1's 0.16 fixed point converted) */
    uint32_t first_frame_mastering_max; /* 144: 0.0001 cd/m2 */
    uint32_t first_frame_mastering_min; /* 148: 0.0001 cd/m2 */
    uint16_t first_frame_max_cll;    /* 152 */
    uint16_t first_frame_max_fall;   /* 154 */
    uint32_t reserved1[9];           /* 156: zero */
} BaleVideoParams;                   /* 192 */

uint32_t bale_codecpar_abi_version(void); /* returns 1 */

/* extradata: CodecPrivate / avcC / hvcC / av1C / vpcC payload, or NULL. first_frame: the first KEYFRAME packet as
   demuxed (length-prefixed per the avcC/hvcC NAL length size, or Annex B; for Annex B input the whole access unit
   including its in-band SPS/PPS/VPS/SEI; AV1 a temporal unit of OBUs; VP9 a frame or superframe; MPEG-2 the
   picture with any sequence header in front of it). With in-band-only parameter sets (avc3/hev1, Annex B, an hvcC
   without arrays) first_frame must hold them; a non-keyframe first packet gives E_DATA, so the caller skips packets
   until the first keyframe (bounded, e.g. 300 packets or 2 MiB). *out is overwritten completely up to the ABI 1
   size (struct_size kept). Returns OK, E_ARG (nothing written), E_DATA or E_UNSUPPORTED. */
int32_t bale_codecpar_video(const BaleContainerVideo* container,
                            const uint8_t* extradata, uint64_t extradata_size,
                            const uint8_t* first_frame, uint64_t first_frame_size,
                            BaleVideoParams* out);

/* Per keyframe, for in-band parameter-set changes (replaces NoteInBandParameterSets): for H.264/HEVC
   (params->codec) walks the packet's NAL unit headers (params->nal_length_size, 0 = Annex B) and hashes the SPS
   NAL units it carries. Returns:
     OK      the packet has no SPS, or the codec is not H.264/HEVC (*params untouched);
     SAME    the SPSs hash to params->parameter_set_hash (*params untouched);
     CHANGED they differ and parse: *params is updated in place with the SPS-derived fields (profile, level, sizes,
             bit depth, chroma format, bitstream colour and the resolved values the container did not state
             (container_fields), chroma location, field order, SAR and frame rate likewise, dpb_size,
             reorder_frames, level_lenient, interlaced_coding, full_range_pix_fmt) and parameter_set_hash. The
             container's HDR10 and Dolby Vision fields and the first_frame_* fields are kept;
     E_DATA  they differ but do not parse (*params untouched, so the next keyframe tries again);
     E_ARG   null params, params->struct_size too small, a NULL packet with a non-zero size, or a packet over
             BALE_CODECPAR_MAX_PACKET.
   A bale_codecpar_video that returned E_DATA leaves parameter_set_hash 0, so the first keyframe with an SPS
   returns CHANGED and fills the bitstream fields. Cost: a NAL-header walk plus a hash of the SPS bytes; a parse
   only on change. */
int32_t bale_codecpar_keyframe(const uint8_t* packet, uint64_t size, BaleVideoParams* params);

#ifdef __cplusplus
}
#endif
#endif /* BALE_CODECPAR_H */
