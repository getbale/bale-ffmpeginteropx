#pragma once
#include "pch.h"
#include "D3D11DecoderPoolSize.h"
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cmath>

extern "C"
{
#include <libavutil/dovi_meta.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
}

// Bale's video codec parameter parser ABI 1 (bale_codecpar_*), see bale_codecpar.h. Keep it after pch.h.
#include "bale_codecpar.h"
static_assert(sizeof(BaleContainerVideo) == BALE_CODECPAR_CONTAINER_SIZE_1, "BaleContainerVideo must match ABI 1");
static_assert(sizeof(BaleVideoParams) == BALE_CODECPAR_PARAMS_SIZE_1, "BaleVideoParams must match ABI 1");
static_assert(offsetof(BaleContainerVideo, dovi_record) == 72, "BaleContainerVideo layout");
static_assert(offsetof(BaleVideoParams, parameter_set_hash) == 112, "BaleVideoParams layout");
static_assert(offsetof(BaleVideoParams, first_frame_mastering_primaries) == 128, "BaleVideoParams layout");

// Shadow mode for bale_codecpar (MediaSourceConfig.FFmpegOptions bale_codecpar=1): at open, after
// avformat_find_stream_info, each video stream's parameters are derived again by bale_gpu's parser and
// compared field by field with what FFmpeg reports. Nothing is changed: FFmpeg's values stay in use.
// One call per video stream, on the open thread, no packet read and no frame copy.
//
// Inputs: BaleContainerVideo is filled from the AVStream (codec, size, the stream SAR, avg_frame_rate
// except for raw elementary streams, the coded side data's mastering display, content light level and
// Dolby Vision configuration, the latter re-serialised as a 5-byte dvcC record). Colour, chroma siting
// and field order are left "not stated" (FFmpeg's codecpar mixes container and bitstream values), so
// the parser's bitstream values are what is compared. FFmpeg's display matrix has no slot in ABI 1
// (it stays a demuxer field) and is not passed. first_frame is NULL: the packets
// avformat_find_stream_info buffered are not reachable through FFmpeg's public API, and reading one
// would disturb playback, so in-band-only parameter sets (avc3/hev1, Annex B, AV1 without config OBUs)
// give E_DATA in shadow mode.
//
// Log (av_log INFO, numbers only):
//   Bale codecpar: mismatch stream=%d field=%d ours=%lld ffmpeg=%lld      (one per unexpected difference)
//   Bale codecpar: stream=%d result=%d compared=%d mismatches=%d expected=%d us=%lld
// result is bale_codecpar_video's return; us its call time. On result < 0 nothing is compared.
//
// Field ids (compared only when the parser marks the field valid; FFmpeg's value in brackets):
//    1 codec (codec_id)               2 profile                   3 level
//    4 width                          5 height
//    6 SAR num, 7 SAR den, reduced (stream SAR, else codecpar SAR; both only when FFmpeg states one)
//    8 frame rate num, 9 den, reduced (codecpar framerate, else avg_frame_rate)
//   10 bit depth (pix_fmt luma depth, else bits_per_raw_sample)
//   11 chroma format (pix_fmt: 0 mono, 1 4:2:0, 2 4:2:2, 3 4:4:4)
//   12 primaries  13 transfer  14 matrix  15 range  16 chroma location  17 field order
//   18 NAL length size (avcC/hvcC lengthSizeMinusOne + 1, 0 = Annex B)
//   19 DPB size (the wrapper's C++ walker, D3D11DecoderPoolSize::DecodedPictureBuffer; when non-zero)
//   20 reorder frames (video_delay)
//   21 has mastering, 22-29 mastering primaries R x,y G x,y B x,y white x,y (0.00002), 30 max, 31 min (0.0001 cd/m2)
//   32 has CLL, 33 MaxCLL, 34 MaxFALL
//   35 has Dolby Vision, 36 version major, 37 minor, 38 profile, 39 level, 40 rpu, 41 el, 42 bl, 43 compat id
//      (35-43 only when FFmpeg has AV_PKT_DATA_DOVI_CONF)
// Coded size has no FFmpeg counterpart in codecpar and is not compared; first_frame_* are not compared
// (no frame at open).
//
// Expected differences (counted in expected=, not logged):
//   bit depth when FFmpeg has no pix_fmt and bits_per_raw_sample is 0 (it is set for H.264 only);
//   VP9 level (FFmpeg -99, ours the vpcC level);
//   frame rate 25/1 for raw elementary streams (FFmpeg's assumption);
//   field order of raw HEVC (FFmpeg unknown, ours progressive).
// FFmpeg also copies container HDR metadata onto frames; frame-level values are not compared here.
struct BaleCodecParExports
{
    decltype(&bale_codecpar_abi_version) abiVersion = nullptr;
    decltype(&bale_codecpar_video) video = nullptr;
    decltype(&bale_codecpar_keyframe) keyframe = nullptr;
    // Fixed reason string when unavailable (for the log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleCodecParExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for every handle's lifetime.
        static const BaleCodecParExports exports = []
        {
            BaleCodecParExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_codecpar_abi_version"));
            api.video = reinterpret_cast<decltype(api.video)>(GetProcAddress(module, "bale_codecpar_video"));
            api.keyframe = reinterpret_cast<decltype(api.keyframe)>(GetProcAddress(module, "bale_codecpar_keyframe"));
            const char* reason = nullptr;
            if (!api.abiVersion || !api.video || !api.keyframe)
            {
                reason = "exports missing";
            }
            else if (api.abiVersion() != 1)
            {
                reason = "ABI version not 1";
            }
            if (reason)
            {
                FreeLibrary(module);
                BaleCodecParExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }
};

class BaleCodecPar
{
public:
    // BALE_CODEC_* for an FFmpeg codec id; 0 for codecs ABI 1 does not know.
    static uint32_t CodecFor(AVCodecID codecId)
    {
        switch (codecId)
        {
        case AV_CODEC_ID_H264: return BALE_CODEC_H264;
        case AV_CODEC_ID_HEVC: return BALE_CODEC_HEVC;
        case AV_CODEC_ID_AV1: return BALE_CODEC_AV1;
        case AV_CODEC_ID_VP9: return BALE_CODEC_VP9;
        case AV_CODEC_ID_VP8: return BALE_CODEC_VP8;
        case AV_CODEC_ID_MPEG2VIDEO: return BALE_CODEC_MPEG2;
        case AV_CODEC_ID_VC1: return BALE_CODEC_VC1;
        case AV_CODEC_ID_WMV3: return BALE_CODEC_WMV3;
        case AV_CODEC_ID_MPEG4: return BALE_CODEC_MPEG4;
        default: return 0;
        }
    }

    // Raw elementary stream demuxers, whose frame rate FFmpeg assumes and which carry no container fields.
    static bool IsRawStream(const AVFormatContext* formatCtx)
    {
        if (!formatCtx || !formatCtx->iformat || !formatCtx->iformat->name) return false;
        const char* name = formatCtx->iformat->name;
        return strcmp(name, "h264") == 0 || strcmp(name, "hevc") == 0 || strcmp(name, "mpegvideo") == 0 ||
            strcmp(name, "obu") == 0 || strcmp(name, "m4v") == 0 || strcmp(name, "vc1") == 0;
    }

    // Fills the container description from FFmpeg's stream. doviRecord (at least 5 bytes) holds the
    // re-serialised Dolby Vision record while container is in use.
    static void FillContainer(const AVFormatContext* formatCtx, const AVStream* stream, BaleContainerVideo& container, uint8_t (&doviRecord)[24])
    {
        const AVCodecParameters* par = stream->codecpar;
        container = BaleContainerVideo{};
        container.struct_size = sizeof(BaleContainerVideo);
        container.codec = CodecFor(par->codec_id);
        container.width = par->width > 0 ? static_cast<uint32_t>(par->width) : 0;
        container.height = par->height > 0 ? static_cast<uint32_t>(par->height) : 0;
        if (stream->sample_aspect_ratio.num > 0 && stream->sample_aspect_ratio.den > 0)
        {
            int num = 0, den = 0;
            av_reduce(&num, &den, stream->sample_aspect_ratio.num, stream->sample_aspect_ratio.den, INT32_MAX);
            container.sar_num = static_cast<uint32_t>(num);
            container.sar_den = static_cast<uint32_t>(den);
        }
        if (!IsRawStream(formatCtx) && stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0)
        {
            container.frame_rate_num = static_cast<uint32_t>(stream->avg_frame_rate.num);
            container.frame_rate_den = static_cast<uint32_t>(stream->avg_frame_rate.den);
        }
        // FFmpeg's codecpar colour is container and bitstream merged; not stated, so the parser's own
        // values are compared.
        container.primaries = BALE_CODECPAR_UNSET;
        container.transfer = BALE_CODECPAR_UNSET;
        container.matrix = BALE_CODECPAR_UNSET;
        container.range = BALE_CODECPAR_UNSET;
        container.chroma_siting_h = BALE_CODECPAR_UNSET;
        container.chroma_siting_v = BALE_CODECPAR_UNSET;
        container.flag_interlaced = BALE_CODECPAR_UNSET;
        container.field_order = BALE_CODECPAR_UNSET;

        auto mastering = Mastering(par);
        if (mastering)
        {
            container.has_mastering = 1;
            for (int i = 0; i < 3; i++)
            {
                container.mastering_primaries[i * 2] = Chromaticity(mastering->display_primaries[i][0]);
                container.mastering_primaries[i * 2 + 1] = Chromaticity(mastering->display_primaries[i][1]);
            }
            container.mastering_primaries[6] = Chromaticity(mastering->white_point[0]);
            container.mastering_primaries[7] = Chromaticity(mastering->white_point[1]);
            container.mastering_max = Luminance(mastering->max_luminance);
            container.mastering_min = Luminance(mastering->min_luminance);
        }
        auto cll = ContentLight(par);
        if (cll)
        {
            container.has_cll = 1;
            container.max_cll = static_cast<uint16_t>((std::min)(cll->MaxCLL, 65535u));
            container.max_fall = static_cast<uint16_t>((std::min)(cll->MaxFALL, 65535u));
        }
        auto dovi = DoviConfig(par);
        if (dovi)
        {
            // FFmpeg keeps the parsed record only; this is its dvcC/dvvC layout (the rest reserved, zero).
            memset(doviRecord, 0, sizeof(doviRecord));
            doviRecord[0] = dovi->dv_version_major;
            doviRecord[1] = dovi->dv_version_minor;
            doviRecord[2] = static_cast<uint8_t>(((dovi->dv_profile & 0x7f) << 1) | ((dovi->dv_level >> 5) & 1));
            doviRecord[3] = static_cast<uint8_t>(((dovi->dv_level & 0x1f) << 3) | ((dovi->rpu_present_flag & 1) << 2) |
                ((dovi->el_present_flag & 1) << 1) | (dovi->bl_present_flag & 1));
            doviRecord[4] = static_cast<uint8_t>((dovi->dv_bl_signal_compatibility_id & 0x0f) << 4);
            container.dovi_record = doviRecord;
            container.dovi_record_size = sizeof(doviRecord);
        }
    }

    // Runs the parser for one video stream and logs the comparison. Changes nothing.
    static void Shadow(const AVFormatContext* formatCtx, const AVStream* stream, int index)
    {
        auto& api = BaleCodecParExports::Get();
        if (!api.Available())
        {
            static bool logged = false;
            if (!logged)
            {
                logged = true;
                av_log(nullptr, AV_LOG_INFO, "Bale codecpar: unavailable (%s)\n", api.unavailableReason);
            }
            return;
        }
        const AVCodecParameters* par = stream->codecpar;
        if (CodecFor(par->codec_id) == 0)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale codecpar: stream=%d codec not in ABI 1, skipped\n", index);
            return;
        }
        if (par->extradata_size < 0 || static_cast<uint64_t>(par->extradata_size) > BALE_CODECPAR_MAX_EXTRADATA)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale codecpar: stream=%d extradata over the limit, skipped\n", index);
            return;
        }

        BaleContainerVideo container{};
        uint8_t doviRecord[24] = {};
        FillContainer(formatCtx, stream, container, doviRecord);
        BaleVideoParams ours{};
        ours.struct_size = sizeof(BaleVideoParams);

        // No keyframe: FFmpeg's buffered probe packets are not public (see the header comment).
        av_log(nullptr, AV_LOG_INFO, "Bale codecpar: stream=%d no keyframe passed (first_frame NULL)\n", index);
        auto start = std::chrono::steady_clock::now();
        int32_t result = api.video(&container, par->extradata_size > 0 ? par->extradata : nullptr,
            par->extradata_size > 0 ? static_cast<uint64_t>(par->extradata_size) : 0, nullptr, 0, &ours);
        long long us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();

        Comparison c{ index };
        if (result >= 0)
        {
            Compare(formatCtx, stream, ours, c);
        }
        av_log(nullptr, AV_LOG_INFO, "Bale codecpar: stream=%d result=%d compared=%d mismatches=%d expected=%d us=%lld\n",
            index, result, c.compared, c.mismatches, c.expected, us);
    }

private:
    struct Comparison
    {
        int stream = 0;
        int compared = 0;
        int mismatches = 0;
        int expected = 0;

        void Check(int field, long long ours, long long ffmpeg, bool expectedDifference = false)
        {
            compared++;
            if (ours == ffmpeg) return;
            if (expectedDifference)
            {
                expected++;
                return;
            }
            mismatches++;
            av_log(nullptr, AV_LOG_INFO, "Bale codecpar: mismatch stream=%d field=%d ours=%lld ffmpeg=%lld\n", stream, field, ours, ffmpeg);
        }
    };

    static void Compare(const AVFormatContext* formatCtx, const AVStream* stream, const BaleVideoParams& ours, Comparison& c)
    {
        const AVCodecParameters* par = stream->codecpar;
        bool raw = IsRawStream(formatCtx);
        uint32_t v = ours.valid;

        c.Check(1, ours.codec, CodecFor(par->codec_id));
        if (v & BALE_VP_PROFILE) c.Check(2, ours.profile, par->profile);
        if (v & BALE_VP_LEVEL) c.Check(3, ours.level, par->level, par->codec_id == AV_CODEC_ID_VP9 && par->level == AV_LEVEL_UNKNOWN);
        if (v & BALE_VP_SIZE)
        {
            c.Check(4, ours.width, par->width);
            c.Check(5, ours.height, par->height);
        }

        AVRational sar = stream->sample_aspect_ratio.num > 0 ? stream->sample_aspect_ratio : par->sample_aspect_ratio;
        if ((v & BALE_VP_SAR) && sar.num > 0 && sar.den > 0)
        {
            int num = 0, den = 0;
            av_reduce(&num, &den, sar.num, sar.den, INT32_MAX);
            int oursNum = 0, oursDen = 0;
            av_reduce(&oursNum, &oursDen, ours.sar_num, ours.sar_den > 0 ? ours.sar_den : 1, INT32_MAX);
            c.Check(6, oursNum, num);
            c.Check(7, oursDen, den);
        }

        AVRational rate = par->framerate.num > 0 && par->framerate.den > 0 ? par->framerate : stream->avg_frame_rate;
        if ((v & BALE_VP_FRAME_RATE) && rate.num > 0 && rate.den > 0)
        {
            int num = 0, den = 0;
            av_reduce(&num, &den, rate.num, rate.den, INT32_MAX);
            int oursNum = 0, oursDen = 0;
            av_reduce(&oursNum, &oursDen, ours.frame_rate_num, ours.frame_rate_den > 0 ? ours.frame_rate_den : 1, INT32_MAX);
            bool assumed = raw && num == 25 && den == 1;
            c.Check(8, oursNum, num, assumed);
            c.Check(9, oursDen, den, assumed);
        }

        auto desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(par->format));
        if (v & BALE_VP_BIT_DEPTH)
        {
            if (desc && desc->nb_components > 0)
                c.Check(10, ours.bit_depth, desc->comp[0].depth);
            else
                c.Check(10, ours.bit_depth, par->bits_per_raw_sample, par->bits_per_raw_sample == 0 && par->codec_id != AV_CODEC_ID_H264);
        }
        if ((v & BALE_VP_CHROMA_FORMAT) && desc && !(desc->flags & AV_PIX_FMT_FLAG_RGB))
        {
            int format = desc->nb_components < 3 ? 0
                : desc->log2_chroma_w == 1 && desc->log2_chroma_h == 1 ? 1
                : desc->log2_chroma_w == 1 && desc->log2_chroma_h == 0 ? 2
                : desc->log2_chroma_w == 0 && desc->log2_chroma_h == 0 ? 3 : -1;
            if (format >= 0) c.Check(11, ours.chroma_format, format);
        }
        if (v & BALE_VP_COLOUR)
        {
            c.Check(12, ours.primaries, par->color_primaries);
            c.Check(13, ours.transfer, par->color_trc);
            c.Check(14, ours.matrix, par->color_space);
            c.Check(15, ours.range, par->color_range);
        }
        if (v & BALE_VP_CHROMA_LOCATION) c.Check(16, ours.chroma_location, par->chroma_location);
        if (v & BALE_VP_FIELD_ORDER)
        {
            bool rawHevc = raw && par->codec_id == AV_CODEC_ID_HEVC && par->field_order == AV_FIELD_UNKNOWN;
            c.Check(17, ours.field_order, par->field_order, rawHevc);
        }

        bool hevc = par->codec_id == AV_CODEC_ID_HEVC;
        if ((v & BALE_VP_NAL_LENGTH_SIZE) && (hevc || par->codec_id == AV_CODEC_ID_H264))
        {
            c.Check(18, ours.nal_length_size, NalLengthSize(par, hevc));
        }
        if (v & BALE_VP_DPB)
        {
            // The wrapper's walker reads only codec_id and extradata.
            AVCodecContext context{};
            context.codec_id = par->codec_id;
            context.extradata = par->extradata;
            context.extradata_size = par->extradata_size;
            int dpb = D3D11DecoderPoolSize::DecodedPictureBuffer(&context);
            if (dpb > 0) c.Check(19, ours.dpb_size, dpb);
        }
        if (v & BALE_VP_REORDER) c.Check(20, ours.reorder_frames, par->video_delay);

        auto mastering = Mastering(par);
        if (v & BALE_VP_MASTERING)
        {
            c.Check(21, ours.has_mastering, mastering ? 1 : 0);
            if (mastering && ours.has_mastering)
            {
                for (int i = 0; i < 3; i++)
                {
                    c.Check(22 + i * 2, ours.mastering_primaries[i * 2], Chromaticity(mastering->display_primaries[i][0]));
                    c.Check(23 + i * 2, ours.mastering_primaries[i * 2 + 1], Chromaticity(mastering->display_primaries[i][1]));
                }
                c.Check(28, ours.mastering_primaries[6], Chromaticity(mastering->white_point[0]));
                c.Check(29, ours.mastering_primaries[7], Chromaticity(mastering->white_point[1]));
                c.Check(30, ours.mastering_max, Luminance(mastering->max_luminance));
                c.Check(31, ours.mastering_min, Luminance(mastering->min_luminance));
            }
        }
        auto cll = ContentLight(par);
        if (v & BALE_VP_CLL)
        {
            c.Check(32, ours.has_cll, cll ? 1 : 0);
            if (cll && ours.has_cll)
            {
                c.Check(33, ours.max_cll, (std::min)(cll->MaxCLL, 65535u));
                c.Check(34, ours.max_fall, (std::min)(cll->MaxFALL, 65535u));
            }
        }
        auto dovi = DoviConfig(par);
        if (dovi)
        {
            c.Check(35, (v & BALE_VP_DOVI) && ours.has_dovi ? 1 : 0, 1);
            if ((v & BALE_VP_DOVI) && ours.has_dovi)
            {
                c.Check(36, ours.dv_version_major, dovi->dv_version_major);
                c.Check(37, ours.dv_version_minor, dovi->dv_version_minor);
                c.Check(38, ours.dv_profile, dovi->dv_profile);
                c.Check(39, ours.dv_level, dovi->dv_level);
                c.Check(40, ours.dv_rpu_present, dovi->rpu_present_flag);
                c.Check(41, ours.dv_el_present, dovi->el_present_flag);
                c.Check(42, ours.dv_bl_present, dovi->bl_present_flag);
                c.Check(43, ours.dv_bl_compat_id, dovi->dv_bl_signal_compatibility_id);
            }
        }
    }

    // As D3D11DecoderPoolSize::NalLengthSize: avcC/hvcC lengthSizeMinusOne + 1, 0 for Annex B.
    static int NalLengthSize(const AVCodecParameters* par, bool hevc)
    {
        const uint8_t* data = par->extradata;
        int size = par->extradata_size;
        if (!data || size < 1 || data[0] != 1) return 0;
        if (hevc) return size >= 22 ? (data[21] & 3) + 1 : 4;
        return size >= 5 ? (data[4] & 3) + 1 : 4;
    }

    static const AVMasteringDisplayMetadata* Mastering(const AVCodecParameters* par)
    {
        auto sd = av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
        if (!sd || sd->size < sizeof(AVMasteringDisplayMetadata)) return nullptr;
        auto metadata = reinterpret_cast<const AVMasteringDisplayMetadata*>(sd->data);
        return metadata->has_primaries && metadata->has_luminance ? metadata : nullptr;
    }

    static const AVContentLightMetadata* ContentLight(const AVCodecParameters* par)
    {
        auto sd = av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_CONTENT_LIGHT_LEVEL);
        if (!sd || sd->size < sizeof(AVContentLightMetadata)) return nullptr;
        return reinterpret_cast<const AVContentLightMetadata*>(sd->data);
    }

    static const AVDOVIDecoderConfigurationRecord* DoviConfig(const AVCodecParameters* par)
    {
        auto sd = av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, AV_PKT_DATA_DOVI_CONF);
        if (!sd || sd->size < sizeof(AVDOVIDecoderConfigurationRecord)) return nullptr;
        return reinterpret_cast<const AVDOVIDecoderConfigurationRecord*>(sd->data);
    }

    // Chromaticity in 0.00002 units, luminance in 0.0001 cd/m2 (the HEVC SEI / MKV / mdcv units).
    static uint16_t Chromaticity(AVRational value)
    {
        double scaled = std::lround(av_q2d(value) * 50000.0);
        return static_cast<uint16_t>(scaled < 0 ? 0 : scaled > 65535 ? 65535 : scaled);
    }

    static uint32_t Luminance(AVRational value)
    {
        double scaled = std::llround(av_q2d(value) * 10000.0);
        return static_cast<uint32_t>(scaled < 0 ? 0 : scaled > 4294967295.0 ? 4294967295.0 : scaled);
    }
};
