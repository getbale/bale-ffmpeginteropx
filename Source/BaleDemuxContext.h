#pragma once
#include "pch.h"
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>

extern "C"
{
#include <libavcodec/codec_desc.h>
#include <libavcodec/packet.h>
#include <libavutil/avstring.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
}

#include "BaleDemux.h"

static_assert(BALE_DEMUX_KIND_VIDEO == AVMEDIA_TYPE_VIDEO && BALE_DEMUX_KIND_AUDIO == AVMEDIA_TYPE_AUDIO &&
    BALE_DEMUX_KIND_DATA == AVMEDIA_TYPE_DATA && BALE_DEMUX_KIND_SUBTITLE == AVMEDIA_TYPE_SUBTITLE &&
    BALE_DEMUX_KIND_ATTACHMENT == AVMEDIA_TYPE_ATTACHMENT, "BaleDemuxTrack.kind must be in AVMediaType order");
static_assert(BALE_DEMUX_NOPTS == AV_NOPTS_VALUE, "bale_demux and FFmpeg share the unknown timestamp");

// Builds an AVFormatContext from an open bale_demux handle, for bale_demux=2 to play from (bale/demux-design.md,
// BaleDemuxReader.h). bale_demux=1 builds it too and compares it with libavformat's (BaleDemux::ShadowContext below).
//
// The context has no demuxer behind it (pb and priv_data are null): free it with Free, never with
// avformat_close_input. It owns copies of everything; it doesn't refer to the handle after Build.
//
// Cost: once per open. Copies extradata and, when asked for, attachments (at most 32 MiB each); no packet payload.
// bale_demux_video_params and _audio_params may read ahead to a track's first packets (they stay queued in the handle).
//
// Log (av_log INFO, numbers only):
//   Bale demux: context failed stream=%d reason=%d (%d)    (reason: FailReason; then the AVERROR)
//   Bale demux: context mismatch stream=%d field=%d ours=%lld ffmpeg=%lld    (stream -1 = format level)
//   Bale demux: context result=%d compared=%d mismatches=%d ms=%lld    (ms = Build)
//
// Field ids (the ones below 60 are in BaleDemux.h and BaleDemuxPackets.h):
//   Video (not cover art):
//    60 width    61 height    62 profile    63 level    64 format (AVPixelFormat)
//    65 stream SAR num    66 den    67 codecpar SAR num    68 den (only where FFmpeg has one)
//    69 avg_frame_rate num    70 den    71 codecpar framerate num    72 den (only where FFmpeg has one)
//    73 primaries    74 transfer    75 matrix    76 range    77 chroma location    78 field order
//    79 video_delay    80 bits_per_raw_sample    81 bit_rate    82 codec_tag
//    83 coded side data present: 1 mastering display, 2 content light, 4 Dolby Vision, 8 display matrix
//    84 mastering CRC-32 (of the values in 0.00002 / 0.0001 cd/m2 units)    85 content light CRC-32
//    86 Dolby Vision configuration CRC-32    87 display matrix CRC-32
//   Audio:
//    90 sample_rate    91 channels    92 channel mask (0 = not a native layout)    93 format (AVSampleFormat)
//    94 profile    95 frame_size    96 bits_per_raw_sample    97 bits_per_coded_sample    98 initial_padding
//    99 trailing_padding    100 seek_preroll    101 block_align    102 bit_rate
//   Subtitles: 110 width    111 height
//   Attachments (only when they are read): 112 extradata size    113 extradata CRC-32
//   Format: 120 bit_rate    121, 122, 123 av_find_best_stream for video, audio, subtitle
//    124 end of a chapter bale_demux leaves open (ns; stream = the chapter's index)
class BaleDemuxContext
{
public:
    static constexpr uint64_t MaxAttachmentSize = 32ull << 20;

    enum FailReason
    {
        NoInputFormat = 1,  // no AVInputFormat of that name in this FFmpeg
        DemuxCall = 2,      // bale_demux_format, _track or _chapter failed
        CodecNotMapped = 3, // audio or video codec unknown
        AudioValues = 4,    // audio without sample rate or channels
        VideoSize = 5,      // video without a size
        OutOfMemory = 6,
        BadValue = 7,       // a value FFmpeg's structures cannot hold
        AacUnsettled = 8,   // AAC whose sample rate only decoding tells (unstated SBR), or Matroska AAC without a config
        NoAudioParams = 9,  // this bale_gpu has no bale_demux_audio_params
        NotVerified = 10,   // a codec whose packets don't match libavformat's yet (VC-1, WMV3)
    };

    // Returns 0 and a context for Free, or a negative AVERROR with *out null.
    static int Build(void* handle, bool readAttachments, AVFormatContext** out)
    {
        *out = nullptr;
        int stream = -1;
        int reason = OutOfMemory;
        std::unique_ptr<AVFormatContext, Deleter> context(avformat_alloc_context());
        int result = context ? BuildImpl(handle, readAttachments, context.get(), stream, reason) : AVERROR(ENOMEM);
        if (result < 0)
        {
            if (result == AVERROR(ENOMEM)) reason = OutOfMemory;
            av_log(nullptr, AV_LOG_INFO, "Bale demux: context failed stream=%d reason=%d (%d)\n", stream, reason, result);
            return result;
        }
        *out = context.release();
        return 0;
    }

    static void Free(AVFormatContext** context)
    {
        avformat_free_context(*context);
        *context = nullptr;
    }

    // The AVERROR for a BALE_DEMUX_E_* code (negative).
    static int ErrorFor(int32_t result)
    {
        switch (result)
        {
        case BALE_DEMUX_E_IO: return AVERROR(EIO);
        case BALE_DEMUX_E_NOMEM: return AVERROR(ENOMEM);
        case BALE_DEMUX_E_ABORTED: return AVERROR_EXIT;
        default: return AVERROR_INVALIDDATA;
        }
    }

private:
    friend class BaleDemux;

    struct Deleter
    {
        void operator()(AVFormatContext* context) const { avformat_free_context(context); }
    };

    static int BuildImpl(void* handle, bool readAttachments, AVFormatContext* context, int& stream, int& reason)
    {
        auto& api = BaleDemuxExports::Get();
        BaleDemuxFormat format{};
        format.struct_size = sizeof(BaleDemuxFormat);
        reason = DemuxCall;
        int32_t result = api.format(handle, &format);
        if (result < 0) return ErrorFor(result);

        // Before the streams: avformat_new_stream sets them up as a demuxer's only when there is an iformat.
        context->iformat = InputFormat(format.name);
        reason = NoInputFormat;
        if (!context->iformat) return AVERROR_DEMUXER_NOT_FOUND;
        context->url = av_strdup("");
        if (!context->url) return AVERROR(ENOMEM);
        context->start_time = format.start_time;
        context->duration = format.duration;
        context->bit_rate = format.bit_rate;
        int error = SetTag(&context->metadata, "title", format.title);
        if (error < 0) return error;

        for (uint32_t i = 0; i < format.nb_tracks; i++)
        {
            stream = static_cast<int>(i);
            BaleDemuxTrack track{};
            track.struct_size = sizeof(BaleDemuxTrack);
            reason = DemuxCall;
            result = api.track(handle, i, &track);
            if (result < 0) return ErrorFor(result);
            error = AddStream(handle, track, i, readAttachments, context, reason);
            if (error < 0) return error;
        }
        stream = -1;
        return AddChapters(handle, format, context, reason);
    }

    // The input format of the first of FFmpeg's comma-separated names.
    static const AVInputFormat* InputFormat(const char* names)
    {
        if (!names) return nullptr;
        char name[32] = {};
        size_t length = strcspn(names, ",");
        if (length == 0 || length >= sizeof(name)) return nullptr;
        memcpy(name, names, length);
        return av_find_input_format(name);
    }

    static int SetTag(AVDictionary** metadata, const char* key, const char* value)
    {
        return value && value[0] ? av_dict_set(metadata, key, value, 0) : 0;
    }

    static int AddStream(void* handle, const BaleDemuxTrack& track, uint32_t index, bool readAttachments,
        AVFormatContext* context, int& reason)
    {
        reason = BadValue;
        if (track.kind > BALE_DEMUX_KIND_ATTACHMENT || track.time_base_num == 0 || track.time_base_den == 0 ||
            track.time_base_num > INT_MAX || track.time_base_den > INT_MAX)
        {
            return AVERROR_INVALIDDATA;
        }
        AVStream* stream = avformat_new_stream(context, nullptr);
        if (!stream) return AVERROR(ENOMEM);
        stream->time_base = { static_cast<int>(track.time_base_num), static_cast<int>(track.time_base_den) };
        stream->start_time = track.start_time;
        stream->duration = track.duration;
        bool coverArt = (track.flags & BALE_DEMUX_TRACK_ATTACHED_PIC) != 0;
        stream->disposition = static_cast<int>(track.disposition) | (coverArt ? AV_DISPOSITION_ATTACHED_PIC : 0);
        int error = 0;
        if ((error = SetTag(&stream->metadata, "title", track.title)) < 0 ||
            (error = SetTag(&stream->metadata, "language", track.language)) < 0 ||
            (error = SetTag(&stream->metadata, "filename", track.file_name)) < 0 ||
            (error = SetTag(&stream->metadata, "mimetype", track.mime_type)) < 0)
        {
            return error;
        }

        AVCodecParameters* par = stream->codecpar;
        par->codec_type = static_cast<AVMediaType>(track.kind);
        par->codec_id = CodecId(track, par->codec_type);
        par->codec_tag = track.codec_tag;
        par->bit_rate = track.bit_rate;
        if ((error = SetExtradata(par, track.extradata, track.extradata_size)) < 0) return error;

        bool played = !coverArt && (par->codec_type == AVMEDIA_TYPE_VIDEO || par->codec_type == AVMEDIA_TYPE_AUDIO);
        reason = CodecNotMapped;
        if (played && par->codec_id == AV_CODEC_ID_NONE) return AVERROR_DECODER_NOT_FOUND;

        // FFmpeg's VC-1 parser gives some packets a key flag and a pts that bale_demux doesn't.
        reason = NotVerified;
        if (played && (par->codec_id == AV_CODEC_ID_VC1 || par->codec_id == AV_CODEC_ID_WMV3)) return AVERROR_PATCHWELCOME;

        switch (par->codec_type)
        {
        case AVMEDIA_TYPE_VIDEO:
            return coverArt ? 0 : FillVideo(handle, track, index, stream, reason);
        case AVMEDIA_TYPE_AUDIO:
            return FillAudio(handle, track, index, context, par, reason);
        case AVMEDIA_TYPE_SUBTITLE:
            par->width = static_cast<int>(track.width);
            par->height = static_cast<int>(track.height);
            return 0;
        case AVMEDIA_TYPE_ATTACHMENT:
            reason = DemuxCall;
            return readAttachments ? ReadAttachment(handle, track, index, par) : 0;
        default:
            return 0;
        }
    }

    static AVCodecID CodecId(const BaleDemuxTrack& track, AVMediaType type)
    {
        AVCodecID codecId = BaleDemux::CodecIdFor(track.codec);
        if (codecId != AV_CODEC_ID_NONE || !track.codec_name || !track.codec_name[0]) return codecId;
        auto descriptor = avcodec_descriptor_get_by_name(track.codec_name);
        if (!descriptor) return AV_CODEC_ID_NONE;
        // Fonts are attachments with a data codec; everything else must agree.
        return type == AVMEDIA_TYPE_ATTACHMENT || descriptor->type == type ? descriptor->id : AV_CODEC_ID_NONE;
    }

    // Zeroed, with the padding decoders need; par owns it.
    static int AllocExtradata(AVCodecParameters* par, uint64_t size)
    {
        if (size > static_cast<uint64_t>(INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE)) return AVERROR_INVALIDDATA;
        par->extradata = static_cast<uint8_t*>(av_mallocz(static_cast<size_t>(size) + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!par->extradata) return AVERROR(ENOMEM);
        par->extradata_size = static_cast<int>(size);
        return 0;
    }

    static int SetExtradata(AVCodecParameters* par, const uint8_t* data, uint64_t size)
    {
        if (!data || size == 0) return 0;
        int error = AllocExtradata(par, size);
        if (error >= 0) memcpy(par->extradata, data, static_cast<size_t>(size));
        return error;
    }

    // An attachment that cannot be read stays empty (a missing font must not fail the open).
    static int ReadAttachment(void* handle, const BaleDemuxTrack& track, uint32_t index, AVCodecParameters* par)
    {
        if (track.attachment_size == 0 || track.attachment_size > MaxAttachmentSize) return 0;
        av_freep(&par->extradata);
        par->extradata_size = 0;
        int error = AllocExtradata(par, track.attachment_size);
        if (error < 0) return error;
        uint64_t done = 0;
        while (done < track.attachment_size)
        {
            int64_t read = BaleDemuxExports::Get().readAttachment(handle, index, done, par->extradata + done, track.attachment_size - done);
            if (read <= 0 || static_cast<uint64_t>(read) > track.attachment_size - done)
            {
                av_freep(&par->extradata);
                par->extradata_size = 0;
                return read == BALE_DEMUX_E_ABORTED ? AVERROR_EXIT : 0;
            }
            done += static_cast<uint64_t>(read);
        }
        return 0;
    }

    // Video

    static int FillVideo(void* handle, const BaleDemuxTrack& track, uint32_t index, AVStream* stream, int& reason)
    {
        auto& api = BaleDemuxExports::Get();
        AVCodecParameters* par = stream->codecpar;
        BaleContainerVideo container{};
        container.struct_size = sizeof(BaleContainerVideo);
        if (api.containerVideo(handle, index, &container) < 0) container = BaleContainerVideo{};
        // E_DATA and E_UNSUPPORTED still fill the container's values, and valid says which. E_ARG (a codec
        // bale_codecpar doesn't know) writes nothing.
        BaleVideoParams params{};
        params.struct_size = sizeof(BaleVideoParams);
        if (api.videoParams(handle, index, &params) == BALE_CODECPAR_E_ARG) params = BaleVideoParams{};
        const uint32_t valid = params.valid;

        uint32_t width = (valid & BALE_VP_SIZE) ? params.width : container.width;
        uint32_t height = (valid & BALE_VP_SIZE) ? params.height : container.height;
        if (width == 0 || height == 0)
        {
            width = track.width;
            height = track.height;
        }
        reason = VideoSize;
        if (width == 0 || height == 0 || width > INT_MAX || height > INT_MAX) return AVERROR_INVALIDDATA;
        par->width = static_cast<int>(width);
        par->height = static_cast<int>(height);

        if (valid & BALE_VP_PROFILE) par->profile = params.profile;
        // FFmpeg has no VP9 level.
        if ((valid & BALE_VP_LEVEL) && par->codec_id != AV_CODEC_ID_VP9) par->level = params.level;

        // The stream's aspect ratio is the container's, as in FFmpeg; codecpar's falls back on the bitstream's.
        stream->sample_aspect_ratio = Ratio(container.sar_num, container.sar_den);
        par->sample_aspect_ratio = (valid & BALE_VP_SAR) ? Ratio(params.sar_num, params.sar_den) : stream->sample_aspect_ratio;
        AVRational rate = (valid & BALE_VP_FRAME_RATE) ? Ratio(params.frame_rate_num, params.frame_rate_den)
            : Ratio(container.frame_rate_num, container.frame_rate_den);
        stream->avg_frame_rate = rate;
        par->framerate = rate;

        if (valid & BALE_VP_COLOUR)
        {
            par->color_primaries = static_cast<AVColorPrimaries>(params.primaries);
            par->color_trc = static_cast<AVColorTransferCharacteristic>(params.transfer);
            par->color_space = static_cast<AVColorSpace>(params.matrix);
            par->color_range = static_cast<AVColorRange>(params.range);
        }
        if (valid & BALE_VP_CHROMA_LOCATION) par->chroma_location = static_cast<AVChromaLocation>(params.chroma_location);
        if (valid & BALE_VP_FIELD_ORDER) par->field_order = static_cast<AVFieldOrder>(params.field_order);
        if (valid & BALE_VP_REORDER) par->video_delay = params.reorder_frames;
        if ((valid & BALE_VP_BIT_DEPTH) && par->codec_id == AV_CODEC_ID_H264) par->bits_per_raw_sample = params.bit_depth;
        par->format = PixelFormat(par->codec_id, params);

        int error = 0;
        if ((valid & BALE_VP_MASTERING) && params.has_mastering && (error = AddMastering(params, par)) < 0) return error;
        if ((valid & BALE_VP_CLL) && params.has_cll && (error = AddContentLight(params, par)) < 0) return error;
        if ((valid & BALE_VP_DOVI) && params.has_dovi && (error = AddDovi(params, container, par)) < 0) return error;
        return track.rotation != 0 ? AddDisplayMatrix(track.rotation, par) : 0;
    }

    static AVRational Ratio(uint32_t num, uint32_t den)
    {
        AVRational ratio = { 0, 1 };
        if (num > 0 && den > 0) av_reduce(&ratio.num, &ratio.den, num, den, INT_MAX);
        return ratio;
    }

    // What FFmpeg's decoder of that codec reports; NONE when unknown.
    static AVPixelFormat PixelFormat(AVCodecID codecId, const BaleVideoParams& params)
    {
        switch (codecId)
        {
        case AV_CODEC_ID_VP8:
        case AV_CODEC_ID_MPEG4:
        case AV_CODEC_ID_VC1:
        case AV_CODEC_ID_WMV3:
            return AV_PIX_FMT_YUV420P; // bale_codecpar derives nothing for these
        default:
            break;
        }
        constexpr uint32_t needed = BALE_VP_BIT_DEPTH | BALE_VP_CHROMA_FORMAT;
        if ((params.valid & needed) != needed || params.chroma_format > 3 || params.bit_depth < 8) return AV_PIX_FMT_NONE;

        static constexpr const char* sampling[] = { "400", "420", "422", "444" };
        int chroma = params.chroma_format;
        if (chroma == 0 && codecId == AV_CODEC_ID_H264) chroma = 1; // the H.264 decoder outputs grey as 4:2:0
        uint8_t matrix = (params.valid & BALE_VP_BITSTREAM_COLOUR) ? params.bitstream_matrix : params.matrix;
        bool rgb = chroma == 3 && (params.valid & (BALE_VP_BITSTREAM_COLOUR | BALE_VP_COLOUR)) && matrix == AVCOL_SPC_RGB;
        char name[32] = {};
        if (chroma == 0)
            snprintf(name, sizeof(name), "gray");
        else if (rgb)
            snprintf(name, sizeof(name), "gbrp");
        else
            snprintf(name, sizeof(name), "yuv%s%sp", params.full_range_pix_fmt && params.bit_depth == 8 ? "j" : "", sampling[chroma]);
        if (params.bit_depth > 8)
        {
            size_t length = strlen(name);
            snprintf(name + length, sizeof(name) - length, "%dle", params.bit_depth);
        }
        return av_get_pix_fmt(name);
    }

    // Hands data (av_malloc'd, may be null) to the side data list.
    static int AddSideData(AVCodecParameters* par, AVPacketSideDataType type, void* data, size_t size)
    {
        if (!data) return AVERROR(ENOMEM);
        if (av_packet_side_data_add(&par->coded_side_data, &par->nb_coded_side_data, type, data, size, 0)) return 0;
        av_free(data);
        return AVERROR(ENOMEM);
    }

    static int AddMastering(const BaleVideoParams& params, AVCodecParameters* par)
    {
        size_t size = 0;
        auto metadata = av_mastering_display_metadata_alloc_size(&size);
        if (metadata)
        {
            for (int i = 0; i < 3; i++)
            {
                metadata->display_primaries[i][0] = av_make_q(params.mastering_primaries[i * 2], 50000);
                metadata->display_primaries[i][1] = av_make_q(params.mastering_primaries[i * 2 + 1], 50000);
            }
            metadata->white_point[0] = av_make_q(params.mastering_primaries[6], 50000);
            metadata->white_point[1] = av_make_q(params.mastering_primaries[7], 50000);
            metadata->max_luminance = av_make_q(static_cast<int>((std::min)(params.mastering_max, static_cast<uint32_t>(INT_MAX))), 10000);
            metadata->min_luminance = av_make_q(static_cast<int>((std::min)(params.mastering_min, static_cast<uint32_t>(INT_MAX))), 10000);
            metadata->has_primaries = 1;
            metadata->has_luminance = 1;
        }
        return AddSideData(par, AV_PKT_DATA_MASTERING_DISPLAY_METADATA, metadata, size);
    }

    static int AddContentLight(const BaleVideoParams& params, AVCodecParameters* par)
    {
        size_t size = 0;
        auto metadata = av_content_light_metadata_alloc(&size);
        if (metadata)
        {
            metadata->MaxCLL = params.max_cll;
            metadata->MaxFALL = params.max_fall;
        }
        return AddSideData(par, AV_PKT_DATA_CONTENT_LIGHT_LEVEL, metadata, size);
    }

    static int AddDovi(const BaleVideoParams& params, const BaleContainerVideo& container, AVCodecParameters* par)
    {
        size_t size = 0;
        auto record = av_dovi_alloc(&size);
        if (record)
        {
            record->dv_version_major = params.dv_version_major;
            record->dv_version_minor = params.dv_version_minor;
            record->dv_profile = params.dv_profile;
            record->dv_level = params.dv_level;
            record->rpu_present_flag = params.dv_rpu_present;
            record->el_present_flag = params.dv_el_present;
            record->bl_present_flag = params.dv_bl_present;
            record->dv_bl_signal_compatibility_id = params.dv_bl_compat_id;
            // Not in BaleVideoParams: the two bits after the compatibility id of the container's record.
            if (container.dovi_record && container.dovi_record_size >= 5)
                record->dv_md_compression = (container.dovi_record[4] >> 2) & 3;
        }
        return AddSideData(par, AV_PKT_DATA_DOVI_CONF, record, size);
    }

    static int AddDisplayMatrix(int rotation, AVCodecParameters* par)
    {
        constexpr size_t size = 9 * sizeof(int32_t);
        auto matrix = static_cast<int32_t*>(av_mallocz(size));
        // av_display_rotation_get returns the negative of what _set was given.
        if (matrix) av_display_rotation_set(matrix, static_cast<double>(-static_cast<int64_t>(rotation)));
        return AddSideData(par, AV_PKT_DATA_DISPLAYMATRIX, matrix, size);
    }

    // Audio

    // The container's values, overwritten by the ones bale_demux_audio_params has settled (its valid bits).
    static int FillAudio(void* handle, const BaleDemuxTrack& track, uint32_t index, const AVFormatContext* context,
        AVCodecParameters* par, int& reason)
    {
        reason = BadValue;
        if (track.sample_rate > INT_MAX || track.channels > INT_MAX || track.bits_per_coded_sample > INT_MAX ||
            track.block_align > INT_MAX || track.frame_size > INT_MAX || track.initial_padding > INT_MAX ||
            track.trailing_padding > INT_MAX || track.seek_preroll > INT_MAX)
        {
            return AVERROR_INVALIDDATA;
        }

        auto audioParams = BaleDemuxExports::Get().audioParams;
        reason = NoAudioParams;
        if (!audioParams) return AVERROR(ENOSYS);
        BaleDemuxAudioParams params{};
        params.struct_size = sizeof(BaleDemuxAudioParams);
        reason = DemuxCall;
        int32_t result = audioParams(handle, index, &params);
        if (result < 0) return ErrorFor(result);
        const uint32_t valid = params.valid;
        reason = BadValue;
        if (params.sample_rate > INT_MAX || params.channels > INT_MAX || params.bits_per_raw_sample > INT_MAX ||
            params.bits_per_coded_sample > INT_MAX || params.frame_size > INT_MAX || params.bit_rate > INT64_MAX)
        {
            return AVERROR_INVALIDDATA;
        }

        // The frames may say more than the track, e.g. E-AC-3 in an AC-3 track.
        AVCodecID codecId = (valid & BALE_AP_CODEC) ? BaleDemux::CodecIdFor(params.codec) : AV_CODEC_ID_NONE;
        if (codecId != AV_CODEC_ID_NONE) par->codec_id = codecId;
        if (par->codec_id == AV_CODEC_ID_AAC)
        {
            // FFmpeg makes up a config for Matroska AAC without one; the wrapper would take it for ADTS.
            bool noConfig = par->extradata_size == 0 && av_match_name("matroska", context->iformat->name);
            reason = AacUnsettled;
            if (noConfig || !(valid & BALE_AP_SAMPLE_RATE)) return AVERROR_INVALIDDATA;
        }

        if (valid & BALE_AP_PROFILE) par->profile = params.profile;
        par->sample_rate = static_cast<int>((valid & BALE_AP_SAMPLE_RATE) ? params.sample_rate : track.sample_rate);
        if (valid & BALE_AP_BIT_RATE) par->bit_rate = static_cast<int64_t>(params.bit_rate);
        SetChannelLayout(par, static_cast<int>((valid & BALE_AP_CHANNELS) ? params.channels : track.channels),
            (valid & BALE_AP_CHANNEL_MASK) ? params.channel_mask : track.channel_mask, (valid & BALE_AP_CHANNEL_MASK) != 0);
        par->bits_per_coded_sample = static_cast<int>((valid & BALE_AP_BITS_PER_CODED_SAMPLE) ? params.bits_per_coded_sample
            : track.bits_per_coded_sample);
        if (par->bits_per_coded_sample == 0) par->bits_per_coded_sample = av_get_bits_per_sample(par->codec_id);
        par->block_align = static_cast<int>(track.block_align);
        par->frame_size = static_cast<int>(params.frame_size); // 0 where FFmpeg has none, whatever the track says
        par->initial_padding = static_cast<int>(track.initial_padding);
        par->trailing_padding = static_cast<int>(track.trailing_padding);
        par->seek_preroll = static_cast<int>(track.seek_preroll);

        par->bits_per_raw_sample = (valid & BALE_AP_BITS_PER_RAW_SAMPLE) ? static_cast<int>(params.bits_per_raw_sample) : RawSampleBits(par);
        par->format = SampleFormat(par);
        reason = AudioValues;
        return par->sample_rate > 0 && par->ch_layout.nb_channels > 0 ? 0 : AVERROR_INVALIDDATA;
    }

    // countOnly: a mask of 0 is known to mean no positions (FFmpeg's unspecified order), not "not stated".
    static void SetChannelLayout(AVCodecParameters* par, int channels, uint64_t mask, bool countOnly)
    {
        if (mask != 0)
        {
            if (av_channel_layout_from_mask(&par->ch_layout, mask) < 0 || (channels > 0 && par->ch_layout.nb_channels != channels))
            {
                av_channel_layout_uninit(&par->ch_layout);
            }
        }
        if (par->ch_layout.nb_channels != 0 || channels <= 0) return;
        if (mask == 0 && countOnly)
        {
            par->ch_layout.order = AV_CHANNEL_ORDER_UNSPEC;
            par->ch_layout.nb_channels = channels;
        }
        else
        {
            av_channel_layout_default(&par->ch_layout, channels);
        }
    }

    // bits_per_raw_sample as FFmpeg's decoder sets it, from the codec configuration where that states it; 0 = unknown
    // or not set by that decoder.
    static int RawSampleBits(const AVCodecParameters* par)
    {
        switch (par->codec_id)
        {
        case AV_CODEC_ID_FLAC: // STREAMINFO: 20 bits sample rate, 3 bits channels - 1, 5 bits depth - 1, from byte 10
            if (par->extradata_size >= 34) return (((par->extradata[12] & 1) << 4) | (par->extradata[13] >> 4)) + 1;
            return par->bits_per_coded_sample;
        case AV_CODEC_ID_ALAC: // 12-byte atom header, then the magic cookie with its bit depth at byte 5
            return par->extradata_size >= 36 ? par->extradata[17] : par->bits_per_coded_sample;
        case AV_CODEC_ID_TRUEHD:
            return par->bits_per_coded_sample;
        case AV_CODEC_ID_DTS:
            return IsLosslessDts(par->profile) ? (par->bits_per_coded_sample == 16 ? 16 : 24) : 0;
        case AV_CODEC_ID_PCM_S24LE:
        case AV_CODEC_ID_PCM_S24BE:
            return 24;
        case AV_CODEC_ID_PCM_S32LE:
        case AV_CODEC_ID_PCM_S32BE:
            return 32;
        default:
            return 0;
        }
    }

    static bool IsLosslessDts(int profile)
    {
        return profile == AV_PROFILE_DTS_HD_MA || profile == AV_PROFILE_DTS_HD_MA_X || profile == AV_PROFILE_DTS_HD_MA_X_IMAX;
    }

    // The sample format FFmpeg's decoder settles on (with no request_sample_fmt): the wrapper reads it before the
    // decoder has seen a packet. NONE for codecs not listed (the decoder's own init sets it, if it can).
    static AVSampleFormat SampleFormat(const AVCodecParameters* par)
    {
        int bits = par->bits_per_raw_sample;
        switch (par->codec_id)
        {
        case AV_CODEC_ID_AAC:
        case AV_CODEC_ID_AC3:
        case AV_CODEC_ID_EAC3:
        case AV_CODEC_ID_OPUS:
        case AV_CODEC_ID_VORBIS:
        case AV_CODEC_ID_MP1:
        case AV_CODEC_ID_MP2:
        case AV_CODEC_ID_MP3:
            return AV_SAMPLE_FMT_FLTP;
        case AV_CODEC_ID_DTS: // core, High Resolution and Express are float
            if (!IsLosslessDts(par->profile)) return AV_SAMPLE_FMT_FLTP;
            return bits == 16 ? AV_SAMPLE_FMT_S16P : AV_SAMPLE_FMT_S32P;
        case AV_CODEC_ID_TRUEHD: // 24 bits when the container doesn't say
            return bits > 0 && bits <= 16 ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_S32;
        case AV_CODEC_ID_FLAC:
            if (bits == 0) return AV_SAMPLE_FMT_NONE;
            return bits <= 16 ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_S32;
        case AV_CODEC_ID_ALAC:
            if (bits == 0) return AV_SAMPLE_FMT_NONE;
            return bits <= 16 ? AV_SAMPLE_FMT_S16P : AV_SAMPLE_FMT_S32P;
        case AV_CODEC_ID_PCM_U8:
            return AV_SAMPLE_FMT_U8;
        case AV_CODEC_ID_PCM_S16LE:
        case AV_CODEC_ID_PCM_S16BE:
            return AV_SAMPLE_FMT_S16;
        case AV_CODEC_ID_PCM_S24LE:
        case AV_CODEC_ID_PCM_S24BE:
        case AV_CODEC_ID_PCM_S32LE:
        case AV_CODEC_ID_PCM_S32BE:
            return AV_SAMPLE_FMT_S32;
        case AV_CODEC_ID_PCM_F32LE:
            return AV_SAMPLE_FMT_FLT;
        case AV_CODEC_ID_PCM_F64LE:
            return AV_SAMPLE_FMT_DBL;
        default:
            return AV_SAMPLE_FMT_NONE;
        }
    }

    // Chapters

    // avformat_free_context frees the array, and each chapter with its metadata.
    static int AddChapters(void* handle, const BaleDemuxFormat& format, AVFormatContext* context, int& reason)
    {
        if (format.nb_chapters == 0) return 0;
        context->chapters = static_cast<AVChapter**>(av_calloc(format.nb_chapters, sizeof(AVChapter*)));
        if (!context->chapters) return AVERROR(ENOMEM);
        for (uint32_t i = 0; i < format.nb_chapters; i++)
        {
            BaleDemuxChapter source{};
            source.struct_size = sizeof(BaleDemuxChapter);
            reason = DemuxCall;
            int32_t result = BaleDemuxExports::Get().chapter(handle, i, &source);
            if (result < 0) return ErrorFor(result);
            auto chapter = static_cast<AVChapter*>(av_mallocz(sizeof(AVChapter)));
            if (!chapter) return AVERROR(ENOMEM);
            context->chapters[context->nb_chapters++] = chapter;
            chapter->id = static_cast<int64_t>(source.uid);
            chapter->time_base = { 1, 1000000000 };
            chapter->start = source.start_ns;
            chapter->end = source.end_ns;
            int error = SetTag(&chapter->metadata, "title", source.title);
            if (error < 0) return error;
        }

        // An open end: the next chapter's start, else the end of the file, else its own start.
        int64_t fileEnd = INT64_MAX;
        if (format.duration > 0)
        {
            int64_t start = format.start_time == BALE_DEMUX_NOPTS ? 0 : format.start_time;
            fileEnd = av_rescale(av_sat_add64(start, format.duration), 1000, 1);
        }
        for (unsigned i = 0; i < context->nb_chapters; i++)
        {
            AVChapter* chapter = context->chapters[i];
            if (chapter->end != AV_NOPTS_VALUE) continue;
            int64_t end = fileEnd;
            if (i + 1 < context->nb_chapters && context->chapters[i + 1]->start > chapter->start)
            {
                end = (std::min)(end, context->chapters[i + 1]->start);
            }
            chapter->end = end == INT64_MAX || end < chapter->start ? chapter->start : end;
        }
        return 0;
    }

    // Comparison with libavformat's context (bale_demux=1)

    struct Comparison
    {
        int compared = 0;
        int mismatches = 0;

        void Check(int stream, int field, long long ours, long long ffmpeg)
        {
            compared++;
            if (ours == ffmpeg) return;
            mismatches++;
            av_log(nullptr, AV_LOG_INFO, "Bale demux: context mismatch stream=%d field=%d ours=%lld ffmpeg=%lld\n", stream, field, ours, ffmpeg);
        }

        // Fields `field` (numerator) and `field` + 1; an unset ratio (0/0 or 0/1) is 0/1.
        void CheckRatio(int stream, int field, AVRational ours, AVRational ffmpeg)
        {
            if (ours.num == 0) ours.den = 1;
            if (ffmpeg.num == 0) ffmpeg.den = 1;
            Check(stream, field, ours.num, ffmpeg.num);
            Check(stream, field + 1, ours.den, ffmpeg.den);
        }
    };

    // `theirs` is only read: av_find_best_stream takes it non-const but changes nothing.
    static void Compare(void* handle, AVFormatContext* ours, const AVFormatContext* theirs, bool readAttachments, Comparison& c)
    {
        unsigned count = (std::min)(ours->nb_streams, theirs->nb_streams);
        for (unsigned i = 0; i < count; i++)
        {
            const AVStream* a = ours->streams[i];
            const AVStream* b = theirs->streams[i];
            if (a->codecpar->codec_type != b->codecpar->codec_type) continue; // field 10 has logged it
            int index = static_cast<int>(i);
            switch (a->codecpar->codec_type)
            {
            case AVMEDIA_TYPE_VIDEO:
                // FFmpeg decodes cover art for its size; ours isn't read.
                if (((a->disposition | b->disposition) & AV_DISPOSITION_ATTACHED_PIC) == 0) CompareVideo(index, a, b, c);
                break;
            case AVMEDIA_TYPE_AUDIO:
                CompareAudio(index, a->codecpar, b->codecpar, c);
                break;
            case AVMEDIA_TYPE_SUBTITLE:
                c.Check(index, 110, a->codecpar->width, b->codecpar->width);
                c.Check(index, 111, a->codecpar->height, b->codecpar->height);
                break;
            case AVMEDIA_TYPE_ATTACHMENT:
                if (readAttachments && static_cast<uint64_t>(b->codecpar->extradata_size) <= MaxAttachmentSize)
                {
                    c.Check(index, 112, a->codecpar->extradata_size, b->codecpar->extradata_size);
                    c.Check(index, 113, ExtradataCrc(a->codecpar), ExtradataCrc(b->codecpar));
                }
                break;
            default:
                break;
            }
        }

        c.Check(-1, 120, ours->bit_rate, theirs->bit_rate);
        // As InitFFmpegContext calls it: the video one only counts streams with a decoder.
        auto best = [](const AVFormatContext* context, AVMediaType type)
        {
            const AVCodec* decoder = nullptr;
            return av_find_best_stream(const_cast<AVFormatContext*>(context), type, -1, -1, type == AVMEDIA_TYPE_VIDEO ? &decoder : nullptr, 0);
        };
        c.Check(-1, 121, best(ours, AVMEDIA_TYPE_VIDEO), best(theirs, AVMEDIA_TYPE_VIDEO));
        c.Check(-1, 122, best(ours, AVMEDIA_TYPE_AUDIO), best(theirs, AVMEDIA_TYPE_AUDIO));
        c.Check(-1, 123, best(ours, AVMEDIA_TYPE_SUBTITLE), best(theirs, AVMEDIA_TYPE_SUBTITLE));

        // Field 6 compares the ends bale_demux states.
        unsigned chapters = (std::min)(ours->nb_chapters, theirs->nb_chapters);
        for (unsigned i = 0; i < chapters; i++)
        {
            BaleDemuxChapter source{};
            source.struct_size = sizeof(BaleDemuxChapter);
            if (BaleDemuxExports::Get().chapter(handle, i, &source) < 0 || source.end_ns != BALE_DEMUX_NOPTS) continue;
            const AVChapter* chapter = theirs->chapters[i];
            c.Check(static_cast<int>(i), 124, ours->chapters[i]->end, av_rescale_q(chapter->end, chapter->time_base, { 1, 1000000000 }));
        }
    }

    static void CompareVideo(int index, const AVStream* a, const AVStream* b, Comparison& c)
    {
        const AVCodecParameters* ours = a->codecpar;
        const AVCodecParameters* theirs = b->codecpar;
        c.Check(index, 60, ours->width, theirs->width);
        c.Check(index, 61, ours->height, theirs->height);
        c.Check(index, 62, ours->profile, theirs->profile);
        c.Check(index, 63, ours->level, theirs->level);
        c.Check(index, 64, ours->format, theirs->format);
        c.CheckRatio(index, 65, a->sample_aspect_ratio, b->sample_aspect_ratio);
        // FFmpeg's codecpar ratios are the bitstream's alone; ours may be the container's.
        if (theirs->sample_aspect_ratio.num != 0) c.CheckRatio(index, 67, ours->sample_aspect_ratio, theirs->sample_aspect_ratio);
        c.CheckRatio(index, 69, a->avg_frame_rate, b->avg_frame_rate);
        if (theirs->framerate.num != 0) c.CheckRatio(index, 71, ours->framerate, theirs->framerate);
        c.Check(index, 73, ours->color_primaries, theirs->color_primaries);
        c.Check(index, 74, ours->color_trc, theirs->color_trc);
        c.Check(index, 75, ours->color_space, theirs->color_space);
        c.Check(index, 76, ours->color_range, theirs->color_range);
        c.Check(index, 77, ours->chroma_location, theirs->chroma_location);
        c.Check(index, 78, ours->field_order, theirs->field_order);
        c.Check(index, 79, ours->video_delay, theirs->video_delay);
        c.Check(index, 80, ours->bits_per_raw_sample, theirs->bits_per_raw_sample);
        c.Check(index, 81, ours->bit_rate, theirs->bit_rate);
        c.Check(index, 82, ours->codec_tag, theirs->codec_tag);
        c.Check(index, 83, SideDataMask(ours), SideDataMask(theirs));
        c.Check(index, 84, MasteringCrc(ours), MasteringCrc(theirs));
        c.Check(index, 85, SideDataCrc(ours, AV_PKT_DATA_CONTENT_LIGHT_LEVEL), SideDataCrc(theirs, AV_PKT_DATA_CONTENT_LIGHT_LEVEL));
        c.Check(index, 86, SideDataCrc(ours, AV_PKT_DATA_DOVI_CONF), SideDataCrc(theirs, AV_PKT_DATA_DOVI_CONF));
        c.Check(index, 87, SideDataCrc(ours, AV_PKT_DATA_DISPLAYMATRIX), SideDataCrc(theirs, AV_PKT_DATA_DISPLAYMATRIX));
    }

    static void CompareAudio(int index, const AVCodecParameters* ours, const AVCodecParameters* theirs, Comparison& c)
    {
        auto mask = [](const AVCodecParameters* par)
        {
            return par->ch_layout.order == AV_CHANNEL_ORDER_NATIVE ? static_cast<long long>(par->ch_layout.u.mask) : 0;
        };
        c.Check(index, 90, ours->sample_rate, theirs->sample_rate);
        c.Check(index, 91, ours->ch_layout.nb_channels, theirs->ch_layout.nb_channels);
        c.Check(index, 92, mask(ours), mask(theirs));
        c.Check(index, 93, ours->format, theirs->format);
        c.Check(index, 94, ours->profile, theirs->profile);
        c.Check(index, 95, ours->frame_size, theirs->frame_size);
        c.Check(index, 96, ours->bits_per_raw_sample, theirs->bits_per_raw_sample);
        c.Check(index, 97, ours->bits_per_coded_sample, theirs->bits_per_coded_sample);
        c.Check(index, 98, ours->initial_padding, theirs->initial_padding);
        c.Check(index, 99, ours->trailing_padding, theirs->trailing_padding);
        c.Check(index, 100, ours->seek_preroll, theirs->seek_preroll);
        c.Check(index, 101, ours->block_align, theirs->block_align);
        c.Check(index, 102, ours->bit_rate, theirs->bit_rate);
    }

    static long long ExtradataCrc(const AVCodecParameters* par)
    {
        return par->extradata_size > 0 ? BaleDemux::Crc(par->extradata, static_cast<uint64_t>(par->extradata_size)) : 0;
    }

    static const AVPacketSideData* SideData(const AVCodecParameters* par, AVPacketSideDataType type)
    {
        return av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, type);
    }

    static long long SideDataMask(const AVCodecParameters* par)
    {
        return (SideData(par, AV_PKT_DATA_MASTERING_DISPLAY_METADATA) ? 1 : 0) | (SideData(par, AV_PKT_DATA_CONTENT_LIGHT_LEVEL) ? 2 : 0) |
            (SideData(par, AV_PKT_DATA_DOVI_CONF) ? 4 : 0) | (SideData(par, AV_PKT_DATA_DISPLAYMATRIX) ? 8 : 0);
    }

    static long long SideDataCrc(const AVCodecParameters* par, AVPacketSideDataType type)
    {
        auto data = SideData(par, type);
        return data ? BaleDemux::Crc(data->data, data->size) : 0;
    }

    // Over the values in the units of BaleVideoParams: the same value may be a different fraction in FFmpeg's.
    static long long MasteringCrc(const AVCodecParameters* par)
    {
        auto data = SideData(par, AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
        if (!data || data->size < sizeof(AVMasteringDisplayMetadata)) return 0;
        auto metadata = reinterpret_cast<const AVMasteringDisplayMetadata*>(data->data);
        auto scaled = [](AVRational value, double scale)
        {
            return value.den == 0 ? 0 : static_cast<int64_t>(std::llround(av_q2d(value) * scale));
        };
        int64_t values[12] = { metadata->has_primaries, metadata->has_luminance };
        if (metadata->has_primaries)
        {
            for (int i = 0; i < 6; i++) values[2 + i] = scaled(metadata->display_primaries[i / 2][i % 2], 50000.0);
            for (int i = 0; i < 2; i++) values[8 + i] = scaled(metadata->white_point[i], 50000.0);
        }
        if (metadata->has_luminance)
        {
            values[10] = scaled(metadata->max_luminance, 10000.0);
            values[11] = scaled(metadata->min_luminance, 10000.0);
        }
        return BaleDemux::Crc(reinterpret_cast<const uint8_t*>(values), sizeof(values));
    }
};

// Declared in BaleDemux.h, which this file includes.
inline void BaleDemux::ShadowContext(void* handle, const AVFormatContext* formatCtx, bool readAttachments)
{
    auto start = std::chrono::steady_clock::now();
    AVFormatContext* context = nullptr;
    int result = BaleDemuxContext::Build(handle, readAttachments, &context);
    long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    BaleDemuxContext::Comparison c;
    if (context)
    {
        BaleDemuxContext::Compare(handle, context, formatCtx, readAttachments, c);
        BaleDemuxContext::Free(&context);
    }
    av_log(nullptr, AV_LOG_INFO, "Bale demux: context result=%d compared=%d mismatches=%d ms=%lld\n", result, c.compared, c.mismatches, ms);
}
