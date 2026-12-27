#pragma once
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixdesc.h>
}

#include "bale_codecpar.h"

// Fills an AVStream that has no demuxer behind it: the video parameters from the container's values and what
// bale_codecpar derived from the bitstream, extradata, and the audio sample format FFmpeg's decoders settle on.
// Free of WinRT, so it also compiles outside the wrapper.
class BaleStreamParams
{
public:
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

    // codecpar, aspect ratio, frame rate and side data. params' valid bits say which of its values count; the
    // container's are used for the others. rotation is in degrees, with av_display_rotation_get's sign.
    // AVERROR_INVALIDDATA = no usable size.
    static int FillVideo(const BaleContainerVideo& container, const BaleVideoParams& params, int rotation, AVStream* stream)
    {
        AVCodecParameters* par = stream->codecpar;
        const uint32_t valid = params.valid;

        uint32_t width = (valid & BALE_VP_SIZE) ? params.width : container.width;
        uint32_t height = (valid & BALE_VP_SIZE) ? params.height : container.height;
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
        return rotation != 0 ? AddDisplayMatrix(rotation, par) : 0;
    }

    // bits_per_raw_sample as FFmpeg's decoder sets it, from the codec configuration where that states it; 0 = unknown
    // or not set by that decoder.
    static int AudioRawSampleBits(const AVCodecParameters* par)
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

    // The sample format FFmpeg's decoder settles on (with no request_sample_fmt): the wrapper reads it before the
    // decoder has seen a packet. NONE for codecs not listed (the decoder's own init sets it, if it can).
    static AVSampleFormat AudioSampleFormat(const AVCodecParameters* par)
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

private:
    static bool IsLosslessDts(int profile)
    {
        return profile == AV_PROFILE_DTS_HD_MA || profile == AV_PROFILE_DTS_HD_MA_X || profile == AV_PROFILE_DTS_HD_MA_X_IMAX;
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
};
