#pragma once
#include <algorithm>
#include <climits>
#include <cstdint>
#include <iterator>
#include <memory>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
}

#include "BaleStreamParams.h"
#include "huitzil_packet_source.h"

static_assert(INT64_MIN == AV_NOPTS_VALUE, "huitzil_packet_source.h and FFmpeg share the unknown timestamp");

// Builds an AVFormatContext from the tracks of an open packet source (huitzil_packet_source.h), for PacketSourceReader.h
// to play from. At most one video track (H.264, HEVC) and one audio track (AAC, AC-3, E-AC-3).
//
// The context has no demuxer behind it (pb and priv_data are null): free it with avformat_free_context, never with
// avformat_close_input. It owns copies of everything; it doesn't refer to the source after Build.
//
// No WinRT and no library loading here, so that a Linux test compiles it: the caller passes bale_codecpar_video.
//
// Cost: once per open. Copies extradata only; no packet is read.
class PacketSourceContext
{
public:
    using VideoParams = decltype(&bale_codecpar_video);

    enum FailStep
    {
        Api = 1,          // the function table's size, version or a missing function
        WaitOpen = 2,     // wait_open (code: HUITZIL_PKS_*)
        TrackCall = 3,    // track (code: HUITZIL_PKS_*)
        TrackList = 4,    // no track, or a second one of a kind (code: how many tracks)
        TrackValue = 5,   // unknown kind, codec or packaging, or a value out of range
        Extradata = 6,    // missing, or not in the form the packaging states
        VideoValues = 7,  // no profile, size or pixel format (code: bale_codecpar_video's result, 0 without it)
        AudioValues = 8,  // no sample rate or channels
        InputFormat = 9,  // this FFmpeg has neither the hls nor the mpegts input format
        OutOfMemory = 10,
    };

    struct Failure
    {
        int step = OutOfMemory;
        int stream = -1;
        int code = 0;
    };

    // Returns 0 and a context, or a negative AVERROR with *out null and `failure` set.
    static int Build(const huitzil_pks_api* api, huitzil_pks_source* source, const huitzil_pks_info& info, VideoParams videoParams,
        AVFormatContext** out, Failure& failure)
    {
        *out = nullptr;
        failure = Failure{};
        std::unique_ptr<AVFormatContext, Deleter> context(avformat_alloc_context());
        int result = context ? BuildImpl(api, source, info, videoParams, context.get(), failure) : AVERROR(ENOMEM);
        if (result == AVERROR(ENOMEM)) failure.step = OutOfMemory;
        if (result < 0) return result;
        *out = context.release();
        return 0;
    }

    // The AVERROR for a HUITZIL_PKS_* result other than HUITZIL_PKS_OK (negative).
    static int ErrorFor(int32_t result)
    {
        switch (result)
        {
        case HUITZIL_PKS_END:
        case HUITZIL_PKS_END_EMPTY: return AVERROR_EOF;
        case HUITZIL_PKS_E_DATA: return AVERROR_INVALIDDATA;
        case HUITZIL_PKS_E_CANCELLED: return AVERROR_EXIT;
        case HUITZIL_PKS_E_NOMEM: return AVERROR(ENOMEM);
        case HUITZIL_PKS_E_INTERRUPTED: return AVERROR(EINTR);
        default: return AVERROR(EIO);
        }
    }

private:
    struct Deleter
    {
        void operator()(AVFormatContext* context) const { avformat_free_context(context); }
    };

    static int Fail(Failure& failure, FailStep step, int code = 0, int error = AVERROR_INVALIDDATA)
    {
        failure.step = step;
        failure.code = code;
        return error;
    }

    static int BuildImpl(const huitzil_pks_api* api, huitzil_pks_source* source, const huitzil_pks_info& info, VideoParams videoParams,
        AVFormatContext* context, Failure& failure)
    {
        // Before the streams: avformat_new_stream sets them up as a demuxer's only when there is an iformat.
        // The wrapper reads its name.
        context->iformat = av_find_input_format("hls");
        if (!context->iformat) context->iformat = av_find_input_format("mpegts");
        if (!context->iformat) return Fail(failure, InputFormat, 0, AVERROR_DEMUXER_NOT_FOUND);
        // FFmpegReader takes a null url for a local file, which turns on its clean-audio re-seek.
        context->url = av_strdup("");
        if (!context->url) return AVERROR(ENOMEM);

        // The player's zero is the first keyframe, not the earliest track: audio may start before it. The wrapper
        // subtracts start_time in 100 ns units.
        if (info.landed_us == AV_NOPTS_VALUE || info.landed_us > INT64_MAX / 10 || info.landed_us < INT64_MIN / 10)
        {
            return Fail(failure, TrackValue);
        }
        static_assert(AV_TIME_BASE == 1000000, "the source's microseconds are AV_TIME_BASE units");
        context->start_time = info.landed_us;
        context->duration = info.duration_us;

        if (info.track_count == 0 || info.track_count > 2) return Fail(failure, TrackList, ClampToInt(info.track_count));
        bool hasVideo = false;
        bool hasAudio = false;
        for (uint32_t i = 0; i < info.track_count; i++)
        {
            failure.stream = static_cast<int>(i);
            huitzil_pks_track track{};
            track.struct_size = sizeof(huitzil_pks_track);
            int32_t result = api->track(source, i, &track);
            if (result != HUITZIL_PKS_OK) return Fail(failure, TrackCall, result, ErrorFor(result));
            if (track.kind != HUITZIL_PKS_VIDEO && track.kind != HUITZIL_PKS_AUDIO) return Fail(failure, TrackValue);
            bool& seen = track.kind == HUITZIL_PKS_VIDEO ? hasVideo : hasAudio;
            if (seen) return Fail(failure, TrackList, ClampToInt(info.track_count));
            seen = true;
            int error = AddStream(track, videoParams, context, failure);
            if (error < 0) return error;
            if (track.kind == HUITZIL_PKS_VIDEO) AlignStartTime(context->streams[i], context);
        }
        return 0;
    }

    // Where start_time is the video's start apart from rounding, makes it the value MediaSampleProvider's
    // NotifyCreateSource computes from the stream. It then uses the precise start, and the first picture is at zero
    // instead of a fraction of a microsecond before it.
    static void AlignStartTime(const AVStream* video, AVFormatContext* context)
    {
        if (video->start_time == AV_NOPTS_VALUE) return;
        double ticks100ns = av_q2d(video->time_base) * 10000000 * video->start_time;
        if (ticks100ns >= 9e18 || ticks100ns <= -9e18) return;
        int64_t start = static_cast<int64_t>(ticks100ns) / 10;
        if (start - context->start_time >= -1 && start - context->start_time <= 1) context->start_time = start;
    }

    static int AddStream(const huitzil_pks_track& track, VideoParams videoParams, AVFormatContext* context, Failure& failure)
    {
        AVCodecID codecId = CodecId(track);
        if (codecId == AV_CODEC_ID_NONE || track.tb_num == 0 || track.tb_den == 0 || track.tb_num > INT_MAX || track.tb_den > INT_MAX)
        {
            return Fail(failure, TrackValue);
        }
        AVStream* stream = avformat_new_stream(context, nullptr);
        if (!stream) return AVERROR(ENOMEM);
        stream->time_base = { static_cast<int>(track.tb_num), static_cast<int>(track.tb_den) };
        stream->start_time = track.start;
        stream->codecpar->codec_type = track.kind == HUITZIL_PKS_VIDEO ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO;
        stream->codecpar->codec_id = codecId;
        if (track.extradata_size > 0 && !track.extradata) return Fail(failure, Extradata);
        int error = BaleStreamParams::SetExtradata(stream->codecpar, track.extradata, track.extradata_size);
        if (error < 0) return Fail(failure, Extradata, 0, error);
        return track.kind == HUITZIL_PKS_VIDEO ? FillVideo(track, videoParams, stream, failure) : FillAudio(track, stream->codecpar, failure);
    }

    // NONE when the codec is unknown or not of the track's kind.
    static AVCodecID CodecId(const huitzil_pks_track& track)
    {
        bool video = track.kind == HUITZIL_PKS_VIDEO;
        switch (track.codec)
        {
        case HUITZIL_PKS_H264: return video ? AV_CODEC_ID_H264 : AV_CODEC_ID_NONE;
        case HUITZIL_PKS_HEVC: return video ? AV_CODEC_ID_HEVC : AV_CODEC_ID_NONE;
        case HUITZIL_PKS_AAC: return video ? AV_CODEC_ID_NONE : AV_CODEC_ID_AAC;
        case HUITZIL_PKS_AC3: return video ? AV_CODEC_ID_NONE : AV_CODEC_ID_AC3;
        case HUITZIL_PKS_EAC3: return video ? AV_CODEC_ID_NONE : AV_CODEC_ID_EAC3;
        default: return AV_CODEC_ID_NONE;
        }
    }

    static int ClampToInt(uint32_t value)
    {
        return static_cast<int>((std::min)(value, static_cast<uint32_t>(INT_MAX)));
    }

    // Video

    static int FillVideo(const huitzil_pks_track& track, VideoParams videoParams, AVStream* stream, Failure& failure)
    {
        if (track.packaging != HUITZIL_PKS_LENGTH_1 && track.packaging != HUITZIL_PKS_LENGTH_2 && track.packaging != HUITZIL_PKS_LENGTH_4 &&
            track.packaging != HUITZIL_PKS_ANNEX_B)
        {
            return Fail(failure, TrackValue);
        }
        AVCodecParameters* par = stream->codecpar;
        if (!ExtradataMatches(track)) return Fail(failure, Extradata);
        if (!videoParams) return Fail(failure, VideoValues);

        BaleContainerVideo container = Container(track);
        BaleVideoParams params{};
        params.struct_size = sizeof(BaleVideoParams);
        // No first frame: the parameter sets must be in the extradata. Where they are not, the checks below fail.
        int32_t result = videoParams(&container, track.extradata, track.extradata_size, nullptr, 0, &params);
        if (result == BALE_CODECPAR_E_ARG) params = BaleVideoParams{};
        constexpr uint32_t needed = BALE_VP_PROFILE | BALE_VP_SIZE;
        if ((params.valid & needed) != needed) return Fail(failure, VideoValues, result);
        int error = BaleStreamParams::FillVideo(container, params, Rotation(track), stream);
        if (error < 0) return Fail(failure, VideoValues, result, error);
        return par->format != AV_PIX_FMT_NONE ? 0 : Fail(failure, VideoValues, result);
    }

    // The sample providers tell Annex B from avcC and hvcC by the first bytes, and take the length size from it.
    static bool ExtradataMatches(const huitzil_pks_track& track)
    {
        const uint8_t* data = track.extradata;
        uint64_t size = track.extradata_size;
        if (track.packaging == HUITZIL_PKS_ANNEX_B)
        {
            return size >= 8 && data[0] == 0 && data[1] == 0 && (data[2] == 1 || (data[2] == 0 && data[3] == 1));
        }
        bool hevc = track.codec == HUITZIL_PKS_HEVC;
        if (size < (hevc ? 23u : 7u) || data[0] != 1) return false;
        return static_cast<uint32_t>(data[hevc ? 21 : 4] & 3) + 1 == track.packaging;
    }

    // What the track's valid bits state, in BaleContainerVideo's numbering; the rest is "not stated".
    static BaleContainerVideo Container(const huitzil_pks_track& track)
    {
        const uint32_t valid = track.valid;
        BaleContainerVideo container{};
        container.struct_size = sizeof(BaleContainerVideo);
        container.codec = track.codec == HUITZIL_PKS_HEVC ? BALE_CODEC_HEVC : BALE_CODEC_H264;
        if (valid & HUITZIL_PKS_WIDTH) container.width = track.width;
        if (valid & HUITZIL_PKS_HEIGHT) container.height = track.height;
        if (valid & HUITZIL_PKS_SAR)
        {
            container.sar_num = track.sar_num;
            container.sar_den = track.sar_den;
        }
        if (valid & HUITZIL_PKS_FPS)
        {
            container.frame_rate_num = track.fps_num;
            container.frame_rate_den = track.fps_den;
        }

        // Both are H.273 code points.
        bool colour = (valid & HUITZIL_PKS_COLOR) != 0;
        container.primaries = colour ? CodePoint(track.primaries) : BALE_CODECPAR_UNSET;
        container.transfer = colour ? CodePoint(track.transfer) : BALE_CODECPAR_UNSET;
        container.matrix = colour ? CodePoint(track.matrix) : BALE_CODECPAR_UNSET;
        // A flag here, 1 limited and 2 full there.
        container.range = !(valid & HUITZIL_PKS_FULL_RANGE) ? BALE_CODECPAR_UNSET : track.full_range ? 2 : 1;
        container.chroma_siting_h = BALE_CODECPAR_UNSET;
        container.chroma_siting_v = BALE_CODECPAR_UNSET;
        container.flag_interlaced = BALE_CODECPAR_UNSET;
        container.field_order = BALE_CODECPAR_UNSET;
        if (valid & HUITZIL_PKS_FIELD_ORDER) SetFieldOrder(track.field_order, container);

        // Same order (R, G, B, white) and units (0.00002, 0.0001 cd/m2).
        if (valid & HUITZIL_PKS_MASTERING)
        {
            container.has_mastering = 1;
            std::copy(std::begin(track.mastering_xy), std::end(track.mastering_xy), container.mastering_primaries);
            container.mastering_max = track.max_luminance;
            container.mastering_min = track.min_luminance;
        }
        if (valid & HUITZIL_PKS_LIGHT)
        {
            container.has_cll = 1;
            container.max_cll = static_cast<uint16_t>((std::min)(track.max_cll, 65535u));
            container.max_fall = static_cast<uint16_t>((std::min)(track.max_fall, 65535u));
        }
        if (track.dolby_vision && track.dolby_vision_size > 0)
        {
            container.dovi_record = track.dolby_vision;
            container.dovi_record_size = track.dolby_vision_size;
        }
        return container;
    }

    static uint8_t CodePoint(uint32_t value)
    {
        return value < BALE_CODECPAR_UNSET ? static_cast<uint8_t>(value) : BALE_CODECPAR_UNSET;
    }

    // To Matroska's FlagInterlaced (1 interlaced, 2 progressive) and FieldOrder (1 top first, 6 bottom first,
    // 2 undetermined).
    static void SetFieldOrder(uint32_t order, BaleContainerVideo& container)
    {
        switch (order)
        {
        case HUITZIL_PKS_PROGRESSIVE:
            container.flag_interlaced = 2;
            break;
        case HUITZIL_PKS_TOP_FIRST:
            container.flag_interlaced = 1;
            container.field_order = 1;
            break;
        case HUITZIL_PKS_BOTTOM_FIRST:
            container.flag_interlaced = 1;
            container.field_order = 6;
            break;
        case HUITZIL_PKS_INTERLACED:
            container.flag_interlaced = 1;
            container.field_order = 2;
            break;
        default:
            break;
        }
    }

    // The track's clockwise degrees with av_display_rotation_get's sign (counterclockwise), -179 to 180.
    static int Rotation(const huitzil_pks_track& track)
    {
        if (!(track.valid & HUITZIL_PKS_ROTATION)) return 0;
        int clockwise = static_cast<int>(track.rotation % 360);
        return clockwise >= 180 ? 360 - clockwise : -clockwise;
    }

    // Audio

    static int FillAudio(const huitzil_pks_track& track, AVCodecParameters* par, Failure& failure)
    {
        bool adts = track.packaging == HUITZIL_PKS_ADTS;
        if (!adts && track.packaging != HUITZIL_PKS_NONE) return Fail(failure, TrackValue);
        if (adts && track.codec != HUITZIL_PKS_AAC) return Fail(failure, TrackValue);
        // CreateAudioSampleProvider takes AAC without extradata for ADTS, and only that.
        if (track.codec == HUITZIL_PKS_AAC && adts != (par->extradata_size == 0)) return Fail(failure, Extradata);

        constexpr uint32_t needed = HUITZIL_PKS_SAMPLE_RATE | HUITZIL_PKS_CHANNELS;
        if ((track.valid & needed) != needed || track.sample_rate == 0 || track.sample_rate > INT_MAX ||
            track.channels == 0 || track.channels > MaxChannels)
        {
            return Fail(failure, AudioValues);
        }
        par->sample_rate = static_cast<int>(track.sample_rate);
        av_channel_layout_default(&par->ch_layout, static_cast<int>(track.channels));
        // What FFmpeg's decoders of these codecs output: the wrapper reads it before they have seen a packet.
        par->format = AV_SAMPLE_FMT_FLTP;
        if (track.codec == HUITZIL_PKS_AAC) par->frame_size = 1024;
        if (track.codec == HUITZIL_PKS_AC3) par->frame_size = 1536; // E-AC-3 frames vary: 256 to 1536
        if (track.codec == HUITZIL_PKS_AAC && !adts) par->profile = AacProfile(par);
        return 0;
    }

    // From the AudioSpecificConfig's object type (5 bits; 31 = 32 plus the next 6). FFmpeg's profiles are the object
    // type minus 1, also for explicit HE-AAC (5) and HE-AAC v2 (29).
    static int AacProfile(const AVCodecParameters* par)
    {
        int objectType = par->extradata[0] >> 3;
        if (objectType == 31)
        {
            if (par->extradata_size < 2) return AV_PROFILE_UNKNOWN;
            objectType = 32 + (((par->extradata[0] & 7) << 3) | (par->extradata[1] >> 5));
        }
        return objectType > 0 ? objectType - 1 : AV_PROFILE_UNKNOWN;
    }

    static constexpr uint32_t MaxChannels = 64;
};
