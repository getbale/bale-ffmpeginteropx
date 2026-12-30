// Tests Source/PacketSourceReader.h and PacketSourceContext.h against a scripted packet source (fake_source.h) and a
// real FFmpeg. Run it with run.sh.
#include <chrono>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>

#include "fake_source.h"
#include "PacketSourceReader.h"

static int failures = 0;

#define CHECK(condition) \
    do { if (!(condition)) { failures++; printf("%s:%d: %s\n", __FILE__, __LINE__, #condition); } } while (0)
// For conditions the rest of a test depends on.
#define REQUIRE(condition) \
    do { if (!(condition)) { failures++; printf("%s:%d: %s\n", __FILE__, __LINE__, #condition); return; } } while (0)

static const huitzil_pks_api api = fake::Api();

static std::string log_;
static void Log(void*, int, const char* format, va_list arguments)
{
    char line[512];
    vsnprintf(line, sizeof(line), format, arguments);
    if (strncmp(line, "Packet source:", 14) == 0) log_ += line;
}

// bale_codecpar_video

static BaleContainerVideo seenContainer;
static std::vector<uint8_t> seenExtradata;
static std::vector<uint8_t> seenDovi;
static bool seenFirstFrame;
static int32_t parserResult;
static BaleVideoParams parserParams;

static int32_t FakeVideoParams(const BaleContainerVideo* container, const uint8_t* extradata, uint64_t extradataSize,
    const uint8_t* firstFrame, uint64_t firstFrameSize, BaleVideoParams* out)
{
    seenContainer = *container;
    seenExtradata.assign(extradata, extradata + extradataSize);
    seenDovi.assign(container->dovi_record, container->dovi_record + container->dovi_record_size);
    seenFirstFrame = firstFrame || firstFrameSize;
    if (container->struct_size != sizeof(BaleContainerVideo) || out->struct_size != sizeof(BaleVideoParams)) return BALE_CODECPAR_E_ARG;
    if (parserResult == BALE_CODECPAR_E_ARG) return parserResult;
    *out = parserParams;
    out->struct_size = sizeof(BaleVideoParams);
    return parserResult;
}

static void ResetParser(int32_t profile, uint8_t bitDepth)
{
    parserResult = BALE_CODECPAR_OK;
    parserParams = {};
    parserParams.valid = BALE_VP_PROFILE | BALE_VP_LEVEL | BALE_VP_SIZE | BALE_VP_BIT_DEPTH | BALE_VP_CHROMA_FORMAT | BALE_VP_REORDER;
    parserParams.profile = profile;
    parserParams.level = 40;
    parserParams.width = 1920;
    parserParams.height = 1080;
    parserParams.bit_depth = bitDepth;
    parserParams.chroma_format = 1;
    parserParams.reorder_frames = 2;
}

// Tracks

static const uint8_t annexB[] = { 0, 0, 0, 1, 0x67, 0x64, 0, 0x28, 0, 0, 1, 0x68 };
static const uint8_t avcC[] = { 1, 0x64, 0, 0x28, 0xff, 0xe1, 0, 1, 0x67, 1, 0, 1, 0x68 };
// av1C: marker and version 1, Main profile level 4.0, 8-bit 4:2:0, then a sequence header OBU (with a size).
static const uint8_t av1C[] = { 0x81, 0x08, 0x0c, 0x00, 0x0a, 0x0b, 0x00, 0x00, 0x00, 0x24, 0xc4, 0xff, 0xdf, 0x00, 0x68, 0x02 };
static const uint8_t hvcC[23] = { 1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xf0, 0, 0xfc, 0xfd, 0xfa, 0xfa, 0, 0, 0, 3, 0 };
static const uint8_t aacLc[] = { 0x11, 0x90 };

static huitzil_pks_track Video(uint32_t codec, uint32_t packaging, const uint8_t* extradata, size_t size)
{
    huitzil_pks_track track{};
    track.struct_size = sizeof(huitzil_pks_track);
    track.kind = HUITZIL_PKS_VIDEO;
    track.codec = codec;
    track.packaging = packaging;
    track.tb_num = 1;
    track.tb_den = 90000;
    track.start = 900000;
    track.extradata = extradata;
    track.extradata_size = size;
    return track;
}

static huitzil_pks_track H264() { return Video(HUITZIL_PKS_H264, HUITZIL_PKS_ANNEX_B, annexB, sizeof(annexB)); }

static huitzil_pks_track Audio(uint32_t codec, uint32_t packaging, const uint8_t* extradata = nullptr, size_t size = 0)
{
    huitzil_pks_track track = Video(codec, packaging, extradata, size);
    track.kind = HUITZIL_PKS_AUDIO;
    track.start = 895500;
    track.valid = HUITZIL_PKS_SAMPLE_RATE | HUITZIL_PKS_CHANNELS;
    track.sample_rate = 48000;
    track.channels = 2;
    return track;
}

// An opened source with its reader and context, closed and checked for leaks at the end of the scope.
struct Opened
{
    huitzil_pks_source source;
    std::shared_ptr<PacketSourceReader> reader;
    AVFormatContext* context = nullptr;
    int result = 0;

    explicit Opened(std::vector<huitzil_pks_track> tracks, int64_t landedUs = 10000000)
    {
        source.tracks = std::move(tracks);
        source.info.landed_us = landedUs;
        source.info.duration_us = 60000000;
        result = PacketSourceReader::Open(&api, &source, FakeVideoParams, reader, &context);
        CHECK(result >= 0);
        CHECK(result < 0 || source.references == 2);
    }

    ~Opened()
    {
        if (reader) reader->Close();
        avformat_free_context(context);
        CHECK(source.references == 1);
    }

    int Read(AVPacket* packet) { return reader->Read(context, packet); }
    AVCodecParameters* Par(int index) { return context->streams[index]->codecpar; }
};

static const AVPacketSideData* SideData(const AVCodecParameters* par, AVPacketSideDataType type)
{
    return av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, type);
}

// Context

static void TestAnnexBContext()
{
    ResetParser(BALE_PROFILE_H264_HIGH, 8);
    auto video = H264();
    video.valid = HUITZIL_PKS_WIDTH | HUITZIL_PKS_HEIGHT | HUITZIL_PKS_FPS | HUITZIL_PKS_SAR | HUITZIL_PKS_FIELD_ORDER | HUITZIL_PKS_COLOR | HUITZIL_PKS_FULL_RANGE | HUITZIL_PKS_ROTATION;
    video.width = 1280;
    video.height = 720;
    video.fps_num = 30000;
    video.fps_den = 1001;
    video.sar_num = 4;
    video.sar_den = 3;
    video.field_order = HUITZIL_PKS_PROGRESSIVE;
    video.rotation = 90;
    video.primaries = 1;
    video.transfer = 13;
    video.matrix = 6;
    video.full_range = 0;
    parserParams.valid |= BALE_VP_COLOUR | BALE_VP_FIELD_ORDER | BALE_VP_CHROMA_LOCATION;
    parserParams.primaries = 1;
    parserParams.transfer = 13;
    parserParams.matrix = 6;
    parserParams.range = 1;
    parserParams.field_order = AV_FIELD_PROGRESSIVE;
    parserParams.chroma_location = AVCHROMA_LOC_LEFT;
    Opened opened({ video, Audio(HUITZIL_PKS_AAC, HUITZIL_PKS_ADTS) });
    REQUIRE(opened.context && opened.context->nb_streams == 2);

    // What the parser was told.
    CHECK(seenContainer.codec == BALE_CODEC_H264 && seenContainer.width == 1280 && seenContainer.height == 720);
    CHECK(seenContainer.frame_rate_num == 30000 && seenContainer.frame_rate_den == 1001);
    CHECK(seenContainer.sar_num == 4 && seenContainer.sar_den == 3);
    CHECK(seenContainer.primaries == 1 && seenContainer.transfer == 13 && seenContainer.matrix == 6 && seenContainer.range == 1);
    CHECK(seenContainer.flag_interlaced == 2 && seenContainer.field_order == BALE_CODECPAR_UNSET);
    CHECK(seenContainer.chroma_siting_h == BALE_CODECPAR_UNSET && seenContainer.chroma_siting_v == BALE_CODECPAR_UNSET);
    CHECK(!seenContainer.has_mastering && !seenContainer.has_cll && !seenContainer.dovi_record && !seenFirstFrame);
    CHECK(seenExtradata == std::vector<uint8_t>(std::begin(annexB), std::end(annexB)));

    AVFormatContext* context = opened.context;
    CHECK(std::string(context->iformat->name).find("hls") != std::string::npos);
    CHECK(context->url && !context->url[0] && !context->pb);
    // Audio starts 50 ms earlier: the player's zero stays the keyframe.
    CHECK(context->start_time == 10000000 && context->duration == 60000000);
    CHECK(context->streams[0]->start_time == 900000 && context->streams[1]->start_time == 895500);
    CHECK(context->streams[0]->time_base.num == 1 && context->streams[0]->time_base.den == 90000);

    AVCodecParameters* par = opened.Par(0);
    CHECK(par->codec_type == AVMEDIA_TYPE_VIDEO && par->codec_id == AV_CODEC_ID_H264);
    CHECK(par->extradata_size == sizeof(annexB) && !memcmp(par->extradata, annexB, sizeof(annexB)) && par->extradata != annexB);
    CHECK(par->width == 1920 && par->height == 1080 && par->profile == AV_PROFILE_H264_HIGH && par->level == 40);
    CHECK(par->format == AV_PIX_FMT_YUV420P && par->bits_per_raw_sample == 8 && par->video_delay == 2);
    CHECK(par->color_primaries == AVCOL_PRI_BT709 && par->color_trc == AVCOL_TRC_IEC61966_2_1);
    CHECK(par->color_space == AVCOL_SPC_SMPTE170M && par->color_range == AVCOL_RANGE_MPEG);
    CHECK(par->field_order == AV_FIELD_PROGRESSIVE && par->chroma_location == AVCHROMA_LOC_LEFT);
    CHECK(par->framerate.num == 30000 && par->framerate.den == 1001 && context->streams[0]->avg_frame_rate.num == 30000);
    CHECK(context->streams[0]->sample_aspect_ratio.num == 4 && par->sample_aspect_ratio.den == 3);
    auto matrix = SideData(par, AV_PKT_DATA_DISPLAYMATRIX);
    REQUIRE(matrix);
    CHECK(av_display_rotation_get(reinterpret_cast<const int32_t*>(matrix->data)) == -90); // 90 clockwise

    par = opened.Par(1);
    CHECK(par->codec_type == AVMEDIA_TYPE_AUDIO && par->codec_id == AV_CODEC_ID_AAC && par->extradata_size == 0);
    CHECK(par->sample_rate == 48000 && par->ch_layout.nb_channels == 2 && par->ch_layout.order == AV_CHANNEL_ORDER_NATIVE);
    CHECK(par->format == AV_SAMPLE_FMT_FLTP && par->frame_size == 1024 && par->profile == AV_PROFILE_UNKNOWN && par->bit_rate == 0);
    CHECK(av_find_best_stream(context, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0) == 0);
    CHECK(av_find_best_stream(context, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0) == 1);
}

// The zero in microseconds and the first picture in ticks must not differ by the rounding of either.
static void TestStartTimeRounding()
{
    ResetParser(BALE_PROFILE_H264_HIGH, 8);
    auto video = H264();
    video.start = 900030; // 10000333.33 us
    for (int64_t landed : { 10000333, 10000334 })
    {
        Opened opened({ video }, landed);
        REQUIRE(opened.context);
        CHECK(opened.context->start_time == 10000333);
    }
    // A real difference stays.
    Opened opened({ video }, 10000300);
    REQUIRE(opened.context);
    CHECK(opened.context->start_time == 10000300);
}

static void TestAv1Context()
{
    ResetParser(BALE_PROFILE_AV1_MAIN, 10);
    Opened opened({ Video(HUITZIL_PKS_AV1, HUITZIL_PKS_NONE, av1C, sizeof(av1C)) });
    REQUIRE(opened.context);
    AVCodecParameters* par = opened.Par(0);
    CHECK(par->codec_type == AVMEDIA_TYPE_VIDEO && par->codec_id == AV_CODEC_ID_AV1);
    // The whole record, as libavformat sets it: rav1g strips its four bytes by the marker bit.
    CHECK(par->extradata_size == sizeof(av1C) && memcmp(par->extradata, av1C, sizeof(av1C)) == 0);
    CHECK(seenContainer.codec == BALE_CODEC_AV1 && seenExtradata.size() == sizeof(av1C) && !seenFirstFrame);
    CHECK(par->format == AV_PIX_FMT_YUV420P10 && par->profile == BALE_PROFILE_AV1_MAIN && par->width == 1920);
}

static void TestLengthPrefixedContext()
{
    ResetParser(BALE_PROFILE_H264_HIGH, 8);
    Opened opened({ Video(HUITZIL_PKS_H264, HUITZIL_PKS_LENGTH_4, avcC, sizeof(avcC)), Audio(HUITZIL_PKS_AAC, HUITZIL_PKS_NONE, aacLc, sizeof(aacLc)) });
    REQUIRE(opened.context);
    CHECK(opened.Par(0)->extradata[0] == 1 && opened.Par(0)->extradata_size == sizeof(avcC));
    CHECK(seenContainer.primaries == BALE_CODECPAR_UNSET && seenContainer.range == BALE_CODECPAR_UNSET);
    CHECK(seenContainer.width == 0 && seenContainer.flag_interlaced == BALE_CODECPAR_UNSET);
    CHECK(opened.Par(0)->nb_coded_side_data == 0);
    CHECK(opened.Par(1)->extradata_size == 2 && opened.Par(1)->profile == AV_PROFILE_AAC_LOW);
}

static void TestHdrContext()
{
    ResetParser(BALE_PROFILE_HEVC_MAIN_10, 10);
    static const uint8_t dovi[] = { 1, 0, 0x10, 0x35, 0x18, 0, 0, 0 };
    auto video = Video(HUITZIL_PKS_HEVC, HUITZIL_PKS_LENGTH_4, hvcC, sizeof(hvcC));
    video.valid = HUITZIL_PKS_COLOR | HUITZIL_PKS_FULL_RANGE | HUITZIL_PKS_MASTERING | HUITZIL_PKS_LIGHT | HUITZIL_PKS_FIELD_ORDER;
    video.primaries = 9;
    video.transfer = 16;
    video.matrix = 9;
    video.full_range = 1;
    video.field_order = HUITZIL_PKS_BOTTOM_FIRST;
    const uint16_t primaries[8] = { 34000, 16000, 13250, 34500, 7500, 3000, 15635, 16450 };
    memcpy(video.mastering_xy, primaries, sizeof(primaries));
    video.max_luminance = 10000000;
    video.min_luminance = 50;
    video.max_cll = 100000;
    video.max_fall = 400;
    video.dolby_vision = dovi;
    video.dolby_vision_size = sizeof(dovi);

    parserParams.valid |= BALE_VP_MASTERING | BALE_VP_CLL | BALE_VP_DOVI;
    parserParams.has_mastering = parserParams.has_cll = parserParams.has_dovi = 1;
    memcpy(parserParams.mastering_primaries, primaries, sizeof(primaries));
    parserParams.mastering_max = 10000000;
    parserParams.mastering_min = 50;
    parserParams.max_cll = 1000;
    parserParams.max_fall = 400;
    parserParams.dv_version_major = 1;
    parserParams.dv_profile = 8;
    parserParams.dv_level = 6;
    parserParams.dv_rpu_present = parserParams.dv_bl_present = 1;
    parserParams.dv_bl_compat_id = 1;
    Opened opened({ video });
    REQUIRE(opened.context);

    CHECK(seenContainer.codec == BALE_CODEC_HEVC && seenContainer.range == 2 && seenContainer.transfer == 16);
    CHECK(seenContainer.flag_interlaced == 1 && seenContainer.field_order == 6);
    CHECK(seenContainer.has_mastering && !memcmp(seenContainer.mastering_primaries, primaries, sizeof(primaries)));
    CHECK(seenContainer.mastering_max == 10000000 && seenContainer.mastering_min == 50);
    CHECK(seenContainer.has_cll && seenContainer.max_cll == 65535 && seenContainer.max_fall == 400);
    CHECK(seenDovi == std::vector<uint8_t>(std::begin(dovi), std::end(dovi)));

    AVCodecParameters* par = opened.Par(0);
    CHECK(par->codec_id == AV_CODEC_ID_HEVC && par->format == AV_PIX_FMT_YUV420P10 && par->profile == AV_PROFILE_HEVC_MAIN_10);
    auto mastering = SideData(par, AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
    auto light = SideData(par, AV_PKT_DATA_CONTENT_LIGHT_LEVEL);
    auto record = SideData(par, AV_PKT_DATA_DOVI_CONF);
    REQUIRE(mastering && light && record);
    auto display = reinterpret_cast<const AVMasteringDisplayMetadata*>(mastering->data);
    CHECK(av_q2d(display->display_primaries[0][0]) == 0.68 && av_q2d(display->display_primaries[2][1]) == 0.06);
    CHECK(av_q2d(display->white_point[0]) == 0.3127 && av_q2d(display->max_luminance) == 1000 && av_q2d(display->min_luminance) == 0.005);
    CHECK(reinterpret_cast<const AVContentLightMetadata*>(light->data)->MaxCLL == 1000);
    auto config = reinterpret_cast<const AVDOVIDecoderConfigurationRecord*>(record->data);
    CHECK(config->dv_profile == 8 && config->dv_level == 6 && config->rpu_present_flag && config->dv_md_compression == 2);
}

static void TestAudioContexts()
{
    {
        auto track = Audio(HUITZIL_PKS_AC3, HUITZIL_PKS_NONE);
        track.channels = 6;
        Opened opened({ track });
        REQUIRE(opened.context);
        CHECK(opened.Par(0)->codec_id == AV_CODEC_ID_AC3 && opened.Par(0)->frame_size == 1536 && opened.Par(0)->extradata_size == 0);
        CHECK(opened.Par(0)->ch_layout.nb_channels == 6 && opened.Par(0)->format == AV_SAMPLE_FMT_FLTP);
    }
    {
        Opened opened({ Audio(HUITZIL_PKS_EAC3, HUITZIL_PKS_NONE) });
        REQUIRE(opened.context);
        CHECK(opened.Par(0)->codec_id == AV_CODEC_ID_EAC3 && opened.Par(0)->frame_size == 0);
    }
    {
        static const uint8_t heAac[] = { 0x2b, 0x11, 0x88, 0 };
        Opened opened({ Audio(HUITZIL_PKS_AAC, HUITZIL_PKS_NONE, heAac, sizeof(heAac)) });
        REQUIRE(opened.context);
        CHECK(opened.Par(0)->profile == AV_PROFILE_AAC_HE);
    }
    {
        static const uint8_t usac[] = { 0xf9, 0x40 }; // escape: 32 + 10 = 42
        Opened opened({ Audio(HUITZIL_PKS_AAC, HUITZIL_PKS_NONE, usac, sizeof(usac)) });
        REQUIRE(opened.context);
        CHECK(opened.Par(0)->profile == 41);
    }
}

// Failing opens

// Opens, expects the step and AVERROR, and that nothing is left behind.
static void ExpectFailure(int line, huitzil_pks_source& source, int step, int error, const huitzil_pks_api* table = &api,
    PacketSourceContext::VideoParams parser = FakeVideoParams)
{
    log_.clear();
    std::shared_ptr<PacketSourceReader> reader;
    AVFormatContext* context = nullptr;
    int result = PacketSourceReader::Open(table, &source, parser, reader, &context);
    std::string expected = "Packet source: open failed step=" + std::to_string(step) + " ";
    bool ok = result == error && !reader && !context && source.references == 1 && log_.rfind(expected, 0) == 0 &&
        log_.find('\n') == log_.size() - 1;
    if (ok) return;
    failures++;
    printf("%s:%d: result=%d references=%d log=%s", __FILE__, line, result, source.references.load(), log_.c_str());
}

static void TestRefusedTracks()
{
    ResetParser(BALE_PROFILE_H264_HIGH, 8);
    auto refuse = [](int line, std::vector<huitzil_pks_track> tracks, int step)
    {
        huitzil_pks_source source;
        source.tracks = std::move(tracks);
        ExpectFailure(line, source, step, AVERROR_INVALIDDATA);
    };
    auto changed = [](huitzil_pks_track track, const std::function<void(huitzil_pks_track&)>& change)
    {
        change(track);
        return track;
    };
    auto aac = Audio(HUITZIL_PKS_AAC, HUITZIL_PKS_ADTS);
    refuse(__LINE__, {}, PacketSourceContext::TrackList);
    refuse(__LINE__, { H264(), H264() }, PacketSourceContext::TrackList);

    refuse(__LINE__, { changed(H264(), [](huitzil_pks_track& t) { t.kind = 0; }) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { changed(H264(), [](huitzil_pks_track& t) { t.kind = 5; }) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { changed(H264(), [](huitzil_pks_track& t) { t.kind = HUITZIL_PKS_SUBTITLE; }) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { changed(H264(), [](huitzil_pks_track& t) { t.codec = 3; }) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { changed(H264(), [](huitzil_pks_track& t) { t.codec = HUITZIL_PKS_AAC; }) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { changed(aac, [](huitzil_pks_track& t) { t.codec = HUITZIL_PKS_H264; }) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { changed(H264(), [](huitzil_pks_track& t) { t.tb_num = 0; }) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { changed(H264(), [](huitzil_pks_track& t) { t.tb_den = 0; }) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { changed(aac, [](huitzil_pks_track& t) { t.tb_den = 0x80000000u; }) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { changed(H264(), [](huitzil_pks_track& t) { t.packaging = HUITZIL_PKS_NONE; }) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { changed(aac, [](huitzil_pks_track& t) { t.packaging = HUITZIL_PKS_LENGTH_4; }) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { Audio(HUITZIL_PKS_AC3, HUITZIL_PKS_ADTS) }, PacketSourceContext::TrackValue);

    refuse(__LINE__, { Video(HUITZIL_PKS_H264, HUITZIL_PKS_ANNEX_B, nullptr, 0) }, PacketSourceContext::Extradata);
    refuse(__LINE__, { Video(HUITZIL_PKS_H264, HUITZIL_PKS_ANNEX_B, nullptr, 12) }, PacketSourceContext::Extradata);
    refuse(__LINE__, { Video(HUITZIL_PKS_H264, HUITZIL_PKS_ANNEX_B, avcC, sizeof(avcC)) }, PacketSourceContext::Extradata);
    refuse(__LINE__, { Video(HUITZIL_PKS_H264, HUITZIL_PKS_LENGTH_4, annexB, sizeof(annexB)) }, PacketSourceContext::Extradata);
    refuse(__LINE__, { Video(HUITZIL_PKS_H264, HUITZIL_PKS_LENGTH_2, avcC, sizeof(avcC)) }, PacketSourceContext::Extradata);
    refuse(__LINE__, { Video(HUITZIL_PKS_HEVC, HUITZIL_PKS_LENGTH_4, hvcC, sizeof(hvcC) - 1) }, PacketSourceContext::Extradata);
    refuse(__LINE__, { Audio(HUITZIL_PKS_AAC, HUITZIL_PKS_NONE) }, PacketSourceContext::Extradata);
    refuse(__LINE__, { Video(HUITZIL_PKS_AV1, HUITZIL_PKS_ANNEX_B, av1C, sizeof(av1C)) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { Video(HUITZIL_PKS_AV1, HUITZIL_PKS_LENGTH_4, av1C, sizeof(av1C)) }, PacketSourceContext::TrackValue);
    refuse(__LINE__, { Video(HUITZIL_PKS_AV1, HUITZIL_PKS_NONE, nullptr, 0) }, PacketSourceContext::Extradata);
    refuse(__LINE__, { Video(HUITZIL_PKS_AV1, HUITZIL_PKS_NONE, av1C, 4) }, PacketSourceContext::Extradata);
    refuse(__LINE__, { Video(HUITZIL_PKS_AV1, HUITZIL_PKS_NONE, av1C + 4, sizeof(av1C) - 4) }, PacketSourceContext::Extradata); // bare OBUs
    refuse(__LINE__, { Video(HUITZIL_PKS_AV1, HUITZIL_PKS_NONE, avcC, sizeof(avcC)) }, PacketSourceContext::Extradata);
    refuse(__LINE__, { Audio(HUITZIL_PKS_AAC, HUITZIL_PKS_ADTS, aacLc, sizeof(aacLc)) }, PacketSourceContext::Extradata);

    refuse(__LINE__, { changed(aac, [](huitzil_pks_track& t) { t.valid = HUITZIL_PKS_CHANNELS; }) }, PacketSourceContext::AudioValues);
    refuse(__LINE__, { changed(aac, [](huitzil_pks_track& t) { t.valid = HUITZIL_PKS_SAMPLE_RATE; }) }, PacketSourceContext::AudioValues);
    refuse(__LINE__, { changed(aac, [](huitzil_pks_track& t) { t.sample_rate = 0; }) }, PacketSourceContext::AudioValues);
    refuse(__LINE__, { changed(aac, [](huitzil_pks_track& t) { t.channels = 0; }) }, PacketSourceContext::AudioValues);

    // The parser: no profile, size or pixel format, a refusal, or no parser.
    for (uint32_t missing : { BALE_VP_PROFILE, BALE_VP_SIZE, BALE_VP_BIT_DEPTH, BALE_VP_CHROMA_FORMAT })
    {
        ResetParser(BALE_PROFILE_H264_HIGH, 8);
        parserResult = BALE_CODECPAR_E_DATA;
        parserParams.valid &= ~missing;
        refuse(__LINE__, { H264() }, PacketSourceContext::VideoValues);
    }
    parserResult = BALE_CODECPAR_E_ARG;
    refuse(__LINE__, { H264() }, PacketSourceContext::VideoValues);
    ResetParser(BALE_PROFILE_H264_HIGH, 8);
    huitzil_pks_source source;
    source.tracks = { aac, H264() };
    ExpectFailure(__LINE__, source, PacketSourceContext::VideoValues, AVERROR_INVALIDDATA, &api, nullptr);
}

static void TestFailingOpenSteps()
{
    ResetParser(BALE_PROFILE_H264_HIGH, 8);
    huitzil_pks_source source;
    source.tracks = { H264() };

    ExpectFailure(__LINE__, source, PacketSourceContext::Api, AVERROR(EINVAL), nullptr);
    huitzil_pks_api table = api;
    table.struct_size = offsetof(huitzil_pks_api, window) - 1;
    ExpectFailure(__LINE__, source, PacketSourceContext::Api, AVERROR(EINVAL), &table);
    {
        // A library from before window was added still opens.
        table.struct_size = offsetof(huitzil_pks_api, window);
        std::shared_ptr<PacketSourceReader> reader;
        AVFormatContext* context = nullptr;
        CHECK(PacketSourceReader::Open(&table, &source, FakeVideoParams, reader, &context) == 0 && reader && context);
        if (reader) reader->Close();
        avformat_free_context(context);
        CHECK(source.references == 1);
    }
    for (uint32_t version : { 1u, 3u })
    {
        table = api;
        table.version = version;
        ExpectFailure(__LINE__, source, PacketSourceContext::Api, AVERROR(EINVAL), &table);
    }
    table = api;
    table.free_packet = nullptr;
    ExpectFailure(__LINE__, source, PacketSourceContext::Api, AVERROR(EINVAL), &table);

    source.openResult = HUITZIL_PKS_E_NETWORK;
    ExpectFailure(__LINE__, source, PacketSourceContext::WaitOpen, AVERROR(EIO));
    source.openResult = HUITZIL_PKS_E_CANCELLED;
    ExpectFailure(__LINE__, source, PacketSourceContext::WaitOpen, AVERROR_EXIT);
    source.openResult = HUITZIL_PKS_OK;

    source.trackResult = HUITZIL_PKS_E_INTERNAL;
    ExpectFailure(__LINE__, source, PacketSourceContext::TrackCall, AVERROR(EIO));
    source.trackResult = HUITZIL_PKS_OK;

    source.info.landed_us = INT64_MIN;
    ExpectFailure(__LINE__, source, PacketSourceContext::TrackValue, AVERROR_INVALIDDATA);
    source.info.landed_us = 0;

    av_max_alloc(1);
    ExpectFailure(__LINE__, source, PacketSourceContext::OutOfMemory, AVERROR(ENOMEM));
    av_max_alloc(INT_MAX);
}

// Packets

static void TestPackets()
{
    ResetParser(BALE_PROFILE_H264_HIGH, 8);
    AVPacket* packet = av_packet_alloc();
    AVPacket* late = av_packet_alloc();
    {
        Opened opened({ H264(), Audio(HUITZIL_PKS_AAC, HUITZIL_PKS_ADTS) });
        auto& source = opened.source;
        REQUIRE(opened.context);

        auto step = source.Packet(1, 5, 1000);
        const uint8_t* payload = step.packet.data;
        source.Push(std::move(step));
        CHECK(opened.Read(packet) == 0);
        CHECK(packet->data == payload && packet->size == 5 && packet->stream_index == 1); // not copied
        CHECK(packet->buf && packet->buf->size == 5 + 64 && av_buffer_is_writable(packet->buf));
        CHECK(packet->pts == 1000 && packet->dts == 999 && packet->duration == 10 && packet->pos == -1);
        CHECK(packet->flags == AV_PKT_FLAG_KEY && packet->side_data_elems == 0);
        CHECK(packet->time_base.num == 1 && packet->time_base.den == 90000);
        CHECK(fakeTokens.Live() == 1);
        av_packet_unref(packet);
        CHECK(fakeTokens.Live() == 0);

        // Unknown times, a corrupt packet, new extradata (the source's copy goes at its next call).
        step = source.Packet(0, 3, 0);
        step.packet.pts = step.packet.dts = step.packet.duration = INT64_MIN;
        step.packet.flags = HUITZIL_PKS_CORRUPT | 0x100;
        step.newExtradata = { 0, 0, 0, 1, 0x67, 9 };
        source.Push(std::move(step));
        source.PushResult(HUITZIL_PKS_E_DATA);
        CHECK(opened.Read(packet) == 0);
        CHECK(packet->pts == AV_NOPTS_VALUE && packet->dts == AV_NOPTS_VALUE && packet->duration == 0);
        CHECK(packet->flags == AV_PKT_FLAG_CORRUPT);
        source.borrowed.assign(source.borrowed.size(), 0xee);
        size_t size = 0;
        auto extradata = av_packet_get_side_data(packet, AV_PKT_DATA_NEW_EXTRADATA, &size);
        CHECK(extradata && size == 6 && extradata[4] == 0x67 && extradata[5] == 9);
        av_packet_unref(packet);
        CHECK(opened.Read(packet) == AVERROR_INVALIDDATA);

        // Empty.
        step = FakeStep{};
        step.packet.struct_size = sizeof(huitzil_pks_packet);
        step.packet.pts = 7;
        source.Push(std::move(step));
        CHECK(opened.Read(packet) == 0);
        CHECK(packet->data && packet->size == 0 && packet->buf && packet->buf->size >= AV_INPUT_BUFFER_PADDING_SIZE && packet->pts == 7);
        av_packet_unref(packet);

        // Lives past Close, the context and the source.
        source.Push(source.Packet(0, 4, 5));
        CHECK(opened.Read(late) == 0);
    }
    CHECK(fakeTokens.Live() == 1 && late->data[0] == 1 && late->data[3] == 4);
    std::thread([&] { av_packet_unref(late); }).join();
    CHECK(fakeTokens.Balanced());
    av_packet_free(&late);
    av_packet_free(&packet);
}

static void TestRefusedPackets()
{
    ResetParser(BALE_PROFILE_H264_HIGH, 8);
    AVPacket* packet = av_packet_alloc();
    {
        Opened opened({ H264() });
        auto& source = opened.source;
        REQUIRE(opened.context);
        // The token is freed at once, the packet stays blank, and the next read works.
        auto refuse = [&](int line, int error, const std::function<void(huitzil_pks_packet&)>& change, size_t maxAlloc = INT_MAX)
        {
            auto step = source.Packet(0, 100, 1);
            change(step.packet);
            source.Push(std::move(step));
            av_max_alloc(maxAlloc);
            int result = opened.Read(packet);
            av_max_alloc(INT_MAX);
            if (result == error && !packet->buf && !packet->data && !packet->side_data && fakeTokens.Balanced()) return;
            failures++;
            printf("%s:%d: result=%d live=%zu wrong=%d\n", __FILE__, line, result, fakeTokens.Live(), fakeTokens.wrongFrees);
        };
        static const uint8_t bytes[4] = {};
        refuse(__LINE__, AVERROR_INVALIDDATA, [](huitzil_pks_packet& p) { p.track = 1; });
        refuse(__LINE__, AVERROR_INVALIDDATA, [](huitzil_pks_packet& p) { p.size = static_cast<uint64_t>(INT_MAX) - 63; });
        refuse(__LINE__, AVERROR_INVALIDDATA, [](huitzil_pks_packet& p) { p.size = UINT64_MAX; });
        refuse(__LINE__, AVERROR_INVALIDDATA, [](huitzil_pks_packet& p) { p.data = nullptr; });
        refuse(__LINE__, AVERROR_INVALIDDATA, [](huitzil_pks_packet& p) { p.new_extradata_size = 4; });
        refuse(__LINE__, AVERROR_INVALIDDATA, [](huitzil_pks_packet& p) { p.new_extradata = bytes; p.new_extradata_size = UINT64_MAX; });
        // The owner record, then av_buffer_create (its AVBuffer is larger), then the side data.
        refuse(__LINE__, AVERROR(ENOMEM), [](huitzil_pks_packet&) {}, 1);
        refuse(__LINE__, AVERROR(ENOMEM), [](huitzil_pks_packet&) {}, 16);
        refuse(__LINE__, AVERROR(ENOMEM), [](huitzil_pks_packet& p) { p.new_extradata = p.data; p.new_extradata_size = 100; }, 128);
        // An empty packet with a token against the contract: the token still goes back.
        auto step = source.Packet(0, 8, 1);
        step.packet.size = 0;
        source.Push(std::move(step));
        CHECK(opened.Read(packet) == 0 && packet->size == 0 && fakeTokens.Balanced());
        av_packet_unref(packet);
        source.Push(source.Packet(0, 8, 1));
        CHECK(opened.Read(packet) == 0);
        av_packet_unref(packet);
    }
    CHECK(fakeTokens.Balanced());
    av_packet_free(&packet);
}

static void TestReadResults()
{
    ResetParser(BALE_PROFILE_H264_HIGH, 8);
    AVPacket* packet = av_packet_alloc();
    Opened opened({ H264() });
    REQUIRE(opened.context);
    struct { int32_t result; int error; bool ends; } cases[] = {
        { HUITZIL_PKS_END, AVERROR_EOF, false }, { HUITZIL_PKS_END_EMPTY, AVERROR_EOF, false }, // FFmpegReader ends at EOF itself
        { HUITZIL_PKS_E_DATA, AVERROR_INVALIDDATA, false }, { HUITZIL_PKS_E_INTERRUPTED, PacketReader::Interrupted, false },
        { HUITZIL_PKS_E_CANCELLED, AVERROR_EXIT, true }, { HUITZIL_PKS_E_NOMEM, AVERROR(ENOMEM), true },
        { HUITZIL_PKS_E_ARG, AVERROR(EIO), true }, { HUITZIL_PKS_E_UNSUPPORTED, AVERROR(EIO), true }, { HUITZIL_PKS_E_NETWORK, AVERROR(EIO), true },
        { HUITZIL_PKS_E_LIST_STALLED, AVERROR(EIO), true }, { HUITZIL_PKS_E_NOT_LISTED, AVERROR(EIO), true },
        { HUITZIL_PKS_E_INTERNAL, AVERROR(EIO), true }, { 77, AVERROR(EIO), true }, { -77, AVERROR(EIO), true },
    };
    for (auto& c : cases)
    {
        opened.source.PushResult(c.result);
        CHECK(opened.Read(packet) == c.error);
        CHECK(opened.reader->EndsReading(c.error) == c.ends);
        CHECK(!packet->buf);
    }
    av_packet_free(&packet);
}

// Threads

static void TestInterrupt()
{
    ResetParser(BALE_PROFILE_H264_HIGH, 8);
    AVPacket* packet = av_packet_alloc();
    Opened opened({ H264() });
    REQUIRE(opened.context);
    // A blocked read.
    int result = 0;
    std::thread reading([&] { result = opened.Read(packet); });
    opened.source.WaitForReader();
    opened.reader->Interrupt(true);
    reading.join();
    CHECK(result == PacketReader::Interrupted && !packet->buf);
    // Reads while it is on take nothing; the packet comes after it is off.
    opened.source.Push(opened.source.Packet(0, 4, 42));
    CHECK(opened.Read(packet) == PacketReader::Interrupted);
    opened.reader->Interrupt(false);
    CHECK(opened.Read(packet) == 0 && packet->pts == 42);
    av_packet_free(&packet);
    CHECK(fakeTokens.Balanced());
}

static void TestCloseDuringRead()
{
    ResetParser(BALE_PROFILE_H264_HIGH, 8);
    for (int round = 0; round < 50; round++)
    {
        Opened opened({ H264() });
        REQUIRE(opened.context);
        std::thread reading([&]
            {
                AVPacket* packet = av_packet_alloc();
                int result = 0;
                while ((result = opened.Read(packet)) == 0) av_packet_unref(packet);
                CHECK(result == AVERROR_EXIT);
                CHECK(opened.Read(packet) == AVERROR_EXIT);
                av_packet_free(&packet);
            });
        opened.source.Push(opened.source.Packet(0, 4, 1));
        if (round % 2) opened.source.WaitForReader();
        // Cancel and Interrupt race with Close, as a second Close of the media source or a seek would.
        std::thread cancelling([&] { opened.reader->Cancel(); opened.reader->Interrupt(true); opened.reader->Interrupt(false); });
        opened.reader->Close();
        CHECK(opened.source.references == 1);
        opened.reader->Close();
        cancelling.join();
        reading.join();
        // The fake drops queued packets on cancel only here.
        for (auto& step : opened.source.steps) fake::FreePacket(step.packet.token);
        CHECK(opened.reader->Seek(opened.context, 0, 0, 0, 0, 0) == AVERROR_EXIT);
    }
    CHECK(fakeTokens.Balanced());
}

// Seeks

static void TestSeek()
{
    ResetParser(BALE_PROFILE_H264_HIGH, 8);
    Opened opened({ H264() });
    auto& source = opened.source;
    REQUIRE(opened.context);
    auto seek = [&](int64_t min, int64_t ts, int64_t max) { return opened.reader->Seek(opened.context, 0, min, ts, max, 0); };

    CHECK(seek(INT64_MIN, 1800000, 1800000) == 0 && source.seekTarget == 20000000 && source.seekTolerance == 0);
    CHECK(seek(INT64_MIN, 3003, INT64_MAX) == 0 && source.seekTarget == 33367); // 33366.67 us
    // Never below the exact time, or a seek to a keyframe would land on the one before it: 333333.33 us.
    CHECK(seek(INT64_MIN, 30000, INT64_MAX) == 0 && source.seekTarget == 333334);
    CHECK(seek(INT64_MIN, 1800000, 900000) == 0 && source.seekTarget == 10000000); // max before the target
    CHECK(seek(1700000, 1800000, INT64_MAX) == 0 && source.seekTarget == 20000000); // min doesn't change it
    CHECK(seek(INT64_MIN, -9000, INT64_MAX) == 0 && source.seekTarget == -100000);

    source.seekResult = HUITZIL_PKS_E_NOT_LISTED;
    CHECK(seek(INT64_MIN, 90, 90) < 0);
    source.seekResult = HUITZIL_PKS_E_NETWORK;
    CHECK(seek(INT64_MIN, 90, 90) < 0);
    int calls = source.seekCalls;
    CHECK(opened.reader->Seek(opened.context, 1, 0, 0, 0, 0) < 0 && opened.reader->Seek(opened.context, -1, 0, 0, 0, 0) < 0);
    CHECK(source.seekCalls == calls);

    log_.clear();
    opened.reader->Close();
    CHECK(log_ == "Packet source: closed packets=0 errors=0 seeks=8 seek_errors=2\n");
}

static void TestParseAddress()
{
    uintptr_t address = 0;
    CHECK(PacketSourceReader::ParseAddress("140737488355328", address) && address == 140737488355328u);
    CHECK(PacketSourceReader::ParseAddress("18446744073709551615", address) && address == UINTPTR_MAX);
    CHECK(PacketSourceReader::ParseAddress("00000000000000000001", address) && address == 1);
    for (auto text : { "", "0", "000", "18446744073709551616", "99999999999999999999", "000000000000000000001", "-1", "+1", " 1", "1 ", "0x10", "1a" })
    {
        address = 5;
        CHECK(!PacketSourceReader::ParseAddress(text, address) && address == 5);
    }
}

int main()
{
    av_log_set_callback(Log);
    TestAnnexBContext();
    TestStartTimeRounding();
    TestLengthPrefixedContext();
    TestAv1Context();
    TestHdrContext();
    TestAudioContexts();
    TestRefusedTracks();
    TestFailingOpenSteps();
    TestPackets();
    TestRefusedPackets();
    TestReadResults();
    TestInterrupt();
    TestCloseDuringRead();
    TestSeek();
    TestParseAddress();
    CHECK(fakeTokens.Balanced());
    printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}
