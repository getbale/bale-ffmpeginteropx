// Tests the tracks of interface version 2 (PacketSourceContext.h, PacketSourceReader.h) as a file source lists them:
// several audio tracks, unread tracks, subtitles, every sound format and the samples to drop at a packet's start and
// end. The sound formats are checked against FFmpeg itself: each is encoded with FFmpeg's encoder, described as a
// packet source would, read through the reader and decoded with FFmpeg's decoder from what the context states.
// Run it with run.sh.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "fake_source.h"
#include "PacketSourceReader.h"

static int failures = 0;

#define CHECK(condition) \
    do { if (!(condition)) { failures++; printf("%s:%d: %s\n", __FILE__, __LINE__, #condition); } } while (0)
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

// bale_codecpar_video, for the one video track of the file tests.
static int32_t FakeVideoParams(const BaleContainerVideo*, const uint8_t*, uint64_t, const uint8_t*, uint64_t, BaleVideoParams* out)
{
    *out = {};
    out->struct_size = sizeof(BaleVideoParams);
    out->valid = BALE_VP_PROFILE | BALE_VP_LEVEL | BALE_VP_SIZE | BALE_VP_BIT_DEPTH | BALE_VP_CHROMA_FORMAT;
    out->profile = BALE_PROFILE_H264_HIGH;
    out->level = 40;
    out->width = 1920;
    out->height = 1080;
    out->bit_depth = 8;
    out->chroma_format = 1;
    return BALE_CODECPAR_OK;
}

static const uint8_t annexB[] = { 0, 0, 0, 1, 0x67, 0x64, 0, 0x28, 0, 0, 1, 0x68 };

static huitzil_pks_track Track(uint32_t kind, uint32_t codec)
{
    huitzil_pks_track track{};
    track.struct_size = sizeof(huitzil_pks_track);
    track.kind = kind;
    track.codec = codec;
    track.tb_num = 1;
    track.tb_den = 1000;
    track.start = 0;
    return track;
}

static huitzil_pks_track H264()
{
    auto track = Track(HUITZIL_PKS_VIDEO, HUITZIL_PKS_H264);
    track.packaging = HUITZIL_PKS_ANNEX_B;
    track.extradata = annexB;
    track.extradata_size = sizeof(annexB);
    return track;
}

static huitzil_pks_track Sound(uint32_t codec, uint32_t rate = 48000, uint32_t channels = 2)
{
    auto track = Track(HUITZIL_PKS_AUDIO, codec);
    track.tb_den = rate;
    track.valid = HUITZIL_PKS_SAMPLE_RATE | HUITZIL_PKS_CHANNELS;
    track.sample_rate = rate;
    track.channels = channels;
    return track;
}

static huitzil_pks_track Claims24(huitzil_pks_track track)
{
    track.valid |= HUITZIL_PKS_BITS;
    track.bits_per_sample = 24;
    return track;
}

static huitzil_pks_track NotRead(huitzil_pks_track track)
{
    track.flags |= HUITZIL_PKS_NOT_READ;
    return track;
}

// A file source with its reader and context, closed and checked for leaks at the end of the scope.
struct OpenedFile
{
    huitzil_pks_source source;
    std::shared_ptr<PacketSourceReader> reader;
    AVFormatContext* context = nullptr;
    int result = 0;

    OpenedFile(std::vector<huitzil_pks_track> tracks, uint32_t container = HUITZIL_PKS_MKV, int64_t zeroUs = 2000000,
        int64_t landedUs = 62000000)
    {
        source.tracks = std::move(tracks);
        source.info.container = container;
        source.info.zero_us = zeroUs;
        source.info.landed_us = landedUs;
        source.info.list_position_us = zeroUs == INT64_MIN ? landedUs : landedUs - zeroUs;
        source.info.duration_us = 7200000000;
        result = PacketSourceReader::Open(&api, &source, FakeVideoParams, reader, &context);
    }

    ~OpenedFile()
    {
        if (reader) reader->Close();
        avformat_free_context(context);
        CHECK(source.references == 1);
    }

    AVCodecParameters* Par(int index) { return context->streams[index]->codecpar; }

    // Queues a packet with a copy of `payload`.
    void Push(uint32_t track, std::vector<uint8_t> const& payload, int64_t pts, uint32_t trimStart = 0, uint32_t trimEnd = 0)
    {
        FakeStep step;
        auto token = fakeTokens.Make(payload.size());
        if (!payload.empty()) memcpy(token->data, payload.data(), payload.size());
        step.packet = { sizeof(huitzil_pks_packet), track, HUITZIL_PKS_KEY, pts, pts, INT64_MIN, token->data, payload.size(), token,
            nullptr, 0, trimStart, trimEnd, {} };
        source.Push(std::move(step));
    }
};

// Tracks of a file

static void TestFileTracks()
{
    auto font = NotRead(Track(HUITZIL_PKS_OTHER, 0));
    font.tb_num = font.tb_den = 0;
    auto pgs = Track(HUITZIL_PKS_SUBTITLE, HUITZIL_PKS_PGS);
    pgs.valid = HUITZIL_PKS_WIDTH | HUITZIL_PKS_HEIGHT;
    pgs.width = 1920;
    pgs.height = 1080;
    auto dts = Sound(HUITZIL_PKS_DTS, 48000, 6);
    dts.start = 2000; // ms, before the picture
    auto video = H264();
    video.start = 2042;
    std::vector<huitzil_pks_track> tracks = { video, Sound(HUITZIL_PKS_AC3, 48000, 6), dts, Claims24(Sound(HUITZIL_PKS_EAC3)),
        Sound(HUITZIL_PKS_MP3, 44100), Sound(HUITZIL_PKS_MP2, 44100), NotRead(Track(HUITZIL_PKS_SUBTITLE, HUITZIL_PKS_SRT)), pgs,
        NotRead(Track(HUITZIL_PKS_SUBTITLE, 0)), font, NotRead(Track(HUITZIL_PKS_VIDEO, 0)) };
    OpenedFile opened(tracks);
    REQUIRE(opened.result == 0 && opened.context);
    AVFormatContext* context = opened.context;
    CHECK(strcmp(context->iformat->name, "matroska,webm") == 0);
    CHECK(context->start_time == 2000000 && context->duration == 7200000000);
    REQUIRE(context->nb_streams == tracks.size());

    // Same numbers as the file's tracks, five audio tracks in their order.
    const AVMediaType types[] = { AVMEDIA_TYPE_VIDEO, AVMEDIA_TYPE_AUDIO, AVMEDIA_TYPE_AUDIO, AVMEDIA_TYPE_AUDIO, AVMEDIA_TYPE_AUDIO,
        AVMEDIA_TYPE_AUDIO, AVMEDIA_TYPE_SUBTITLE, AVMEDIA_TYPE_SUBTITLE, AVMEDIA_TYPE_SUBTITLE, AVMEDIA_TYPE_DATA, AVMEDIA_TYPE_DATA };
    const AVCodecID codecs[] = { AV_CODEC_ID_H264, AV_CODEC_ID_AC3, AV_CODEC_ID_DTS, AV_CODEC_ID_EAC3, AV_CODEC_ID_MP3, AV_CODEC_ID_MP2,
        AV_CODEC_ID_SUBRIP, AV_CODEC_ID_HDMV_PGS_SUBTITLE, AV_CODEC_ID_NONE, AV_CODEC_ID_NONE, AV_CODEC_ID_NONE };
    for (unsigned i = 0; i < context->nb_streams; i++)
    {
        CHECK(opened.Par(i)->codec_type == types[i]);
        CHECK(opened.Par(i)->codec_id == codecs[i]);
        CHECK(context->streams[i]->time_base.num > 0 && context->streams[i]->time_base.den > 0);
    }
    CHECK(context->streams[2]->start_time == 2000 && context->streams[2]->time_base.den == 48000);
    CHECK(opened.Par(2)->format == AV_SAMPLE_FMT_FLTP && opened.Par(2)->ch_layout.nb_channels == 6);
    CHECK(opened.Par(5)->sample_rate == 44100);
    CHECK(opened.Par(3)->bits_per_coded_sample == 0); // E-AC-3 that claims 24 bits
    CHECK(opened.Par(7)->width == 1920 && opened.Par(7)->height == 1080);
    CHECK(context->streams[9]->time_base.num == 1 && context->streams[9]->time_base.den == 1000);

    // Packets of every read track come through with their track's number.
    AVPacket* packet = av_packet_alloc();
    for (uint32_t track : { 0u, 4u, 7u })
    {
        opened.Push(track, { 1, 2, 3 }, 5000);
        CHECK(opened.reader->Read(context, packet) == 0);
        CHECK(packet->stream_index == static_cast<int>(track) && packet->side_data_elems == 0);
        av_packet_unref(packet);
    }
    // Samples to drop, as libavformat states them.
    opened.Push(2, { 1, 2, 3 }, 5000, 312, 1000);
    CHECK(opened.reader->Read(context, packet) == 0);
    size_t size = 0;
    const uint8_t* skip = av_packet_get_side_data(packet, AV_PKT_DATA_SKIP_SAMPLES, &size);
    CHECK(skip && size == 10 && AV_RL32(skip) == 312 && AV_RL32(skip + 4) == 1000 && skip[8] == 0 && skip[9] == 0);
    av_packet_unref(packet);
    opened.Push(2, { 1 }, 5001, 0, 7);
    CHECK(opened.reader->Read(context, packet) == 0);
    skip = av_packet_get_side_data(packet, AV_PKT_DATA_SKIP_SAMPLES, &size);
    CHECK(skip && AV_RL32(skip) == 0 && AV_RL32(skip + 4) == 7);
    av_packet_unref(packet);
    av_packet_free(&packet);
}

// Sound the source can't describe is listed as unread audio: it keeps the audio ordinals of the later tracks, as a
// libavformat stream that doesn't open does, and no decoder opens it.
static void TestUnreadAudio()
{
    auto unknown = NotRead(Sound(0));
    unknown.tb_num = unknown.tb_den = 0;
    auto named = NotRead(Sound(HUITZIL_PKS_AAC)); // a codec it names is not used
    OpenedFile opened({ H264(), Sound(HUITZIL_PKS_AC3), unknown, named, Sound(HUITZIL_PKS_EAC3) });
    REQUIRE(opened.result == 0 && opened.context && opened.context->nb_streams == 5);
    for (int i = 1; i <= 4; i++) CHECK(opened.Par(i)->codec_type == AVMEDIA_TYPE_AUDIO);
    CHECK(opened.Par(1)->codec_id == AV_CODEC_ID_AC3 && opened.Par(4)->codec_id == AV_CODEC_ID_EAC3);
    CHECK(opened.Par(2)->codec_id == AV_CODEC_ID_NONE && opened.Par(3)->codec_id == AV_CODEC_ID_NONE);
    CHECK(opened.Par(3)->extradata_size == 0 && opened.Par(3)->sample_rate == 0);
    CHECK(!avcodec_find_decoder(opened.Par(2)->codec_id));
    CHECK(opened.context->streams[2]->time_base.den == 1000);
}

static void TestMp4AndHls()
{
    {
        OpenedFile opened({ H264(), Sound(HUITZIL_PKS_AC3) }, HUITZIL_PKS_MP4, -21333, 0);
        REQUIRE(opened.context);
        CHECK(strncmp(opened.context->iformat->name, "mov,", 4) == 0 && opened.context->start_time == -21333);
    }
    // HLS keeps its zero at the keyframe it landed on, and may now have several audio tracks too.
    for (uint32_t container : { 0u, static_cast<uint32_t>(HUITZIL_PKS_HLS) })
    {
        OpenedFile opened({ H264(), Sound(HUITZIL_PKS_AC3), Sound(HUITZIL_PKS_EAC3) }, container, INT64_MIN, 10000000);
        REQUIRE(opened.context);
        CHECK(opened.context->start_time == 10000000 && opened.context->nb_streams == 3);
    }
}

static void ExpectRefused(int line, std::vector<huitzil_pks_track> tracks, int step, uint32_t container = HUITZIL_PKS_MKV,
    int64_t zeroUs = 0)
{
    log_.clear();
    OpenedFile opened(std::move(tracks), container, zeroUs);
    std::string expected = "Packet source: open failed step=" + std::to_string(step) + " ";
    if (opened.result == AVERROR_INVALIDDATA && !opened.context && !opened.reader && log_.rfind(expected, 0) == 0) return;
    failures++;
    printf("%s:%d: result=%d log=%s", __FILE__, line, opened.result, log_.c_str());
}

static void TestRefusedFiles()
{
    auto pcm = Sound(HUITZIL_PKS_PCM);
    ExpectRefused(__LINE__, { H264(), Sound(0) }, PacketSourceContext::TrackValue);
    ExpectRefused(__LINE__, { H264(), Track(HUITZIL_PKS_SUBTITLE, 0) }, PacketSourceContext::TrackValue);
    ExpectRefused(__LINE__, { H264(), Track(HUITZIL_PKS_SUBTITLE, HUITZIL_PKS_AAC) }, PacketSourceContext::TrackValue);
    ExpectRefused(__LINE__, { H264(), Track(HUITZIL_PKS_OTHER + 1, 0) }, PacketSourceContext::TrackValue);
    ExpectRefused(__LINE__, { H264(), H264() }, PacketSourceContext::TrackList);
    ExpectRefused(__LINE__, { NotRead(Sound(0)) }, PacketSourceContext::TrackList);
    ExpectRefused(__LINE__, { NotRead(Track(HUITZIL_PKS_SUBTITLE, HUITZIL_PKS_SRT)), Track(HUITZIL_PKS_SUBTITLE, HUITZIL_PKS_PGS) },
        PacketSourceContext::TrackList);
    ExpectRefused(__LINE__, { H264() }, PacketSourceContext::TrackValue, 4);
    ExpectRefused(__LINE__, { H264() }, PacketSourceContext::TrackValue, HUITZIL_PKS_MP4, INT64_MIN);
    // PCM needs its sample size, and FFmpeg has no codec for some.
    ExpectRefused(__LINE__, { pcm }, PacketSourceContext::TrackValue);
    pcm.valid |= HUITZIL_PKS_BITS;
    pcm.pcm = HUITZIL_PKS_INT_LE;
    for (uint32_t bits : { 0u, 12u, 20u, 64u }) // 20-bit PCM: FFmpeg reads it as 24-bit; the source states the packing
    {
        pcm.bits_per_sample = bits;
        ExpectRefused(__LINE__, { pcm }, PacketSourceContext::TrackValue);
    }
    pcm.pcm = HUITZIL_PKS_UNSIGNED;
    pcm.bits_per_sample = 16;
    ExpectRefused(__LINE__, { pcm }, PacketSourceContext::TrackValue);
    // The configurations FFmpeg's decoders need.
    ExpectRefused(__LINE__, { Sound(HUITZIL_PKS_FLAC) }, PacketSourceContext::Extradata);
    ExpectRefused(__LINE__, { Sound(HUITZIL_PKS_ALAC) }, PacketSourceContext::Extradata);
    ExpectRefused(__LINE__, { Sound(HUITZIL_PKS_OPUS) }, PacketSourceContext::Extradata);
    ExpectRefused(__LINE__, { Sound(HUITZIL_PKS_VORBIS) }, PacketSourceContext::Extradata);
}

// Sound formats, against FFmpeg

struct Encoded
{
    std::vector<uint8_t> extradata;
    std::vector<std::vector<uint8_t>> packets;
    AVSampleFormat format = AV_SAMPLE_FMT_NONE; // the encoder's input
};

// A quiet sine, so that every encoder codes real content.
static void FillSine(AVFrame* frame, int64_t first)
{
    auto packed = av_get_packed_sample_fmt(static_cast<AVSampleFormat>(frame->format));
    bool planar = av_sample_fmt_is_planar(static_cast<AVSampleFormat>(frame->format)) != 0;
    int channels = frame->ch_layout.nb_channels;
    for (int i = 0; i < frame->nb_samples; i++)
    {
        double value = 0.25 * sin(2 * M_PI * 440 * static_cast<double>(first + i) / frame->sample_rate);
        for (int c = 0; c < channels; c++)
        {
            int at = planar ? i : i * channels + c;
            uint8_t* data = frame->extended_data[planar ? c : 0];
            switch (packed)
            {
            case AV_SAMPLE_FMT_U8: data[at] = static_cast<uint8_t>(128 + value * 127); break;
            case AV_SAMPLE_FMT_S16: reinterpret_cast<int16_t*>(data)[at] = static_cast<int16_t>(value * 32767); break;
            case AV_SAMPLE_FMT_S32: reinterpret_cast<int32_t*>(data)[at] = static_cast<int32_t>(value * 8388607) * 256; break;
            case AV_SAMPLE_FMT_S64: reinterpret_cast<int64_t*>(data)[at] = static_cast<int64_t>(value * 8388607) * 256; break;
            case AV_SAMPLE_FMT_FLT: reinterpret_cast<float*>(data)[at] = static_cast<float>(value); break;
            case AV_SAMPLE_FMT_DBL: reinterpret_cast<double*>(data)[at] = value; break;
            default: break;
            }
        }
    }
}

static bool Receive(AVCodecContext* encoder, Encoded& out)
{
    AVPacket* packet = av_packet_alloc();
    int result = 0;
    while ((result = avcodec_receive_packet(encoder, packet)) == 0)
    {
        out.packets.emplace_back(packet->data, packet->data + packet->size);
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    return result == AVERROR(EAGAIN) || result == AVERROR_EOF;
}

// The encoder's first sample format with `bits`-bit samples (any size when 0).
static AVSampleFormat EncoderFormat(const AVCodecContext* encoder, const AVCodec* codec, int bits)
{
    const void* formats = nullptr;
    int count = 0;
    if (avcodec_get_supported_config(encoder, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, &formats, &count) < 0 || !formats) return AV_SAMPLE_FMT_NONE;
    auto list = static_cast<const AVSampleFormat*>(formats);
    for (int i = 0; i < count; i++)
    {
        int size = av_get_bytes_per_sample(list[i]) * 8;
        if (bits == 0 || (bits <= 16 ? size == bits || (bits == 8 && size == 8) : size == 32)) return list[i];
    }
    return AV_SAMPLE_FMT_NONE;
}

static bool Encode(const char* name, int rate, int channels, int bits, int frames, Encoded& out)
{
    const AVCodec* codec = avcodec_find_encoder_by_name(name);
    if (!codec) return false;
    AVCodecContext* encoder = avcodec_alloc_context3(codec);
    encoder->sample_fmt = EncoderFormat(encoder, codec, bits);
    encoder->sample_rate = rate;
    av_channel_layout_default(&encoder->ch_layout, channels);
    encoder->bits_per_raw_sample = bits;
    encoder->time_base = { 1, rate };
    encoder->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    encoder->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
    if (strcmp(name, "truehd") == 0) encoder->frame_size = 40; // its default for 48 kHz, stated
    bool ok = encoder->sample_fmt != AV_SAMPLE_FMT_NONE && avcodec_open2(encoder, codec, nullptr) >= 0;
    AVFrame* frame = av_frame_alloc();
    for (int i = 0; ok && i < frames; i++)
    {
        frame->format = encoder->sample_fmt;
        frame->sample_rate = rate;
        frame->nb_samples = encoder->frame_size > 0 ? encoder->frame_size : 1024;
        av_channel_layout_copy(&frame->ch_layout, &encoder->ch_layout);
        frame->pts = static_cast<int64_t>(i) * frame->nb_samples;
        ok = av_frame_get_buffer(frame, 0) >= 0;
        if (ok) FillSine(frame, frame->pts);
        ok = ok && avcodec_send_frame(encoder, frame) >= 0 && Receive(encoder, out);
        av_frame_unref(frame);
    }
    ok = ok && avcodec_send_frame(encoder, nullptr) >= 0 && Receive(encoder, out);
    if (ok) out.extradata.assign(encoder->extradata, encoder->extradata + encoder->extradata_size);
    out.format = encoder->sample_fmt;
    av_frame_free(&frame);
    avcodec_free_context(&encoder);
    return ok && !out.packets.empty();
}

struct Decoded
{
    bool opened = false;
    AVSampleFormat openFormat = AV_SAMPLE_FMT_NONE;   // after avcodec_open2
    AVSampleFormat frameFormat = AV_SAMPLE_FMT_NONE;  // of the frames, which all agree when formatChanges is 0
    int formatChanges = 0;
    int64_t samples = 0;
};

// Decodes `packets` as the wrapper does, from the stream's parameters, without request_sample_fmt.
static Decoded Decode(const AVCodecParameters* par, std::vector<AVPacket*> const& packets)
{
    Decoded result;
    const AVCodec* codec = avcodec_find_decoder(par->codec_id);
    AVCodecContext* decoder = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!decoder || avcodec_parameters_to_context(decoder, par) < 0 || avcodec_open2(decoder, codec, nullptr) < 0)
    {
        avcodec_free_context(&decoder);
        return result;
    }
    result.opened = true;
    result.openFormat = decoder->sample_fmt;
    AVFrame* frame = av_frame_alloc();
    auto drain = [&]
    {
        while (avcodec_receive_frame(decoder, frame) == 0)
        {
            auto format = static_cast<AVSampleFormat>(frame->format);
            if (result.frameFormat != AV_SAMPLE_FMT_NONE && format != result.frameFormat) result.formatChanges++;
            result.frameFormat = format;
            result.samples += frame->nb_samples;
            av_frame_unref(frame);
        }
    };
    for (AVPacket* packet : packets)
    {
        avcodec_send_packet(decoder, packet);
        drain();
    }
    avcodec_send_packet(decoder, nullptr);
    drain();
    av_frame_free(&frame);
    avcodec_free_context(&decoder);
    return result;
}

static const char* Name(AVSampleFormat format)
{
    const char* name = av_get_sample_fmt_name(format);
    return name ? name : "none";
}

struct SoundCase
{
    const char* encoder;
    uint32_t codec;
    int rate;
    int channels;
    int bits;          // stated in the track (and the encoder's sample size) when not 0
    uint32_t pcm;
};

// Encodes, opens a file source with that track, reads every packet through the reader (the first with `trimStart`
// samples to drop, the last with `trimEnd`) and decodes them.
static Decoded RoundTrip(const SoundCase& sound, Encoded const& encoded, uint32_t trimStart, uint32_t trimEnd, AVSampleFormat& stated)
{
    auto track = Sound(sound.codec, static_cast<uint32_t>(sound.rate), static_cast<uint32_t>(sound.channels));
    if (sound.bits)
    {
        track.valid |= HUITZIL_PKS_BITS;
        track.bits_per_sample = static_cast<uint32_t>(sound.bits);
    }
    track.pcm = sound.pcm;
    track.extradata = encoded.extradata.empty() ? nullptr : encoded.extradata.data();
    track.extradata_size = encoded.extradata.size();
    OpenedFile opened({ track }, HUITZIL_PKS_MP4, 0, 0);
    if (opened.result < 0)
    {
        failures++;
        printf("%s:%d: %s refused (%d)\n", __FILE__, __LINE__, sound.encoder, opened.result);
        return {};
    }
    stated = static_cast<AVSampleFormat>(opened.Par(0)->format);
    // The encoders' last packet may be empty (FLAC's, with the final STREAMINFO): the end trim goes on the last sound.
    std::vector<AVPacket*> packets;
    size_t last = encoded.packets.size() - 1;
    while (last > 0 && encoded.packets[last].empty()) last--;
    for (size_t i = 0; i < encoded.packets.size(); i++)
    {
        opened.Push(0, encoded.packets[i], static_cast<int64_t>(i), i == 0 ? trimStart : 0, i == last ? trimEnd : 0);
        AVPacket* packet = av_packet_alloc();
        CHECK(opened.reader->Read(opened.context, packet) == 0);
        packets.push_back(packet);
    }
    Decoded decoded = Decode(opened.Par(0), packets);
    for (AVPacket* packet : packets) av_packet_free(&packet);
    return decoded;
}

static void TestSoundFormats()
{
    const SoundCase cases[] = {
        { "aac", HUITZIL_PKS_AAC, 48000, 2, 0, 0 },
        { "ac3", HUITZIL_PKS_AC3, 48000, 6, 0, 0 },
        { "eac3", HUITZIL_PKS_EAC3, 48000, 6, 0, 0 },
        { "dca", HUITZIL_PKS_DTS, 48000, 2, 0, 0 },
        { "truehd", HUITZIL_PKS_TRUEHD, 48000, 2, 24, 0 },
        { "flac", HUITZIL_PKS_FLAC, 48000, 2, 16, 0 },
        { "flac", HUITZIL_PKS_FLAC, 96000, 6, 24, 0 },
        { "opus", HUITZIL_PKS_OPUS, 48000, 2, 0, 0 },
        { "vorbis", HUITZIL_PKS_VORBIS, 44100, 2, 0, 0 },
        { "mp2", HUITZIL_PKS_MP2, 48000, 2, 0, 0 },
        { "alac", HUITZIL_PKS_ALAC, 44100, 2, 16, 0 },
        { "alac", HUITZIL_PKS_ALAC, 96000, 2, 24, 0 },
        { "pcm_u8", HUITZIL_PKS_PCM, 48000, 2, 8, HUITZIL_PKS_UNSIGNED },
        { "pcm_s8", HUITZIL_PKS_PCM, 48000, 2, 8, HUITZIL_PKS_INT_LE },
        { "pcm_s16le", HUITZIL_PKS_PCM, 48000, 2, 16, HUITZIL_PKS_INT_LE },
        { "pcm_s16be", HUITZIL_PKS_PCM, 48000, 2, 16, HUITZIL_PKS_INT_BE },
        { "pcm_s24le", HUITZIL_PKS_PCM, 48000, 6, 24, HUITZIL_PKS_INT_LE },
        { "pcm_s24be", HUITZIL_PKS_PCM, 48000, 2, 24, HUITZIL_PKS_INT_BE },
        { "pcm_s32le", HUITZIL_PKS_PCM, 48000, 2, 32, HUITZIL_PKS_INT_LE },
        { "pcm_s32be", HUITZIL_PKS_PCM, 48000, 2, 32, HUITZIL_PKS_INT_BE },
        { "pcm_f32le", HUITZIL_PKS_PCM, 48000, 2, 32, HUITZIL_PKS_FLOAT_LE },
        { "pcm_f32be", HUITZIL_PKS_PCM, 48000, 2, 32, HUITZIL_PKS_FLOAT_BE },
        { "pcm_f64le", HUITZIL_PKS_PCM, 48000, 2, 64, HUITZIL_PKS_FLOAT_LE },
        { "pcm_f64be", HUITZIL_PKS_PCM, 48000, 2, 64, HUITZIL_PKS_FLOAT_BE },
    };
    for (const SoundCase& sound : cases)
    {
        Encoded encoded;
        bool pcm = sound.codec == HUITZIL_PKS_PCM;
        if (!Encode(sound.encoder, sound.rate, sound.channels, pcm ? 0 : sound.bits, 12, encoded))
        {
            failures++;
            printf("%s:%d: %s did not encode\n", __FILE__, __LINE__, sound.encoder);
            continue;
        }
        // A start trim replaces the lead-in a decoder drops by itself (Opus, Vorbis), as libavformat's side data does,
        // so only the difference between two trims is the same for every format: 150 more at the start, 50 at the end.
        AVSampleFormat stated = AV_SAMPLE_FMT_NONE;
        Decoded less = RoundTrip(sound, encoded, 100, 0, stated);
        Decoded more = RoundTrip(sound, encoded, 250, 50, stated);
        // What the wrapper declares is the decoder's format after it opened with the stated one.
        bool sameFormat = less.opened && less.frameFormat != AV_SAMPLE_FMT_NONE && less.formatChanges == 0 &&
            less.openFormat == less.frameFormat;
        // FFmpeg's TrueHD decoder drops the packets before the first major sync, the ones the trims are on (Bale's
        // own decoder in BaleTrueHd.h trims itself).
        bool trimmed = sound.codec == HUITZIL_PKS_TRUEHD || (more.opened && less.samples - more.samples == 200);
        printf("%-10s %2d bits: stated %-4s open %-4s frames %-4s samples %lld, more trimmed %lld\n", sound.encoder, sound.bits,
            Name(stated), Name(less.openFormat), Name(less.frameFormat), static_cast<long long>(less.samples),
            static_cast<long long>(more.samples));
        if (!sameFormat || !trimmed)
        {
            failures++;
            printf("%s:%d: %s %d bits: format or trim wrong\n", __FILE__, __LINE__, sound.encoder, sound.bits);
        }
    }
}

// MP3 has no encoder in FFmpeg: what the context states, and that the decoder opens with it.
static void TestMp3()
{
    OpenedFile opened({ Sound(HUITZIL_PKS_MP3, 44100) }, HUITZIL_PKS_MP4, 0, 0);
    REQUIRE(opened.context);
    CHECK(opened.Par(0)->codec_id == AV_CODEC_ID_MP3 && opened.Par(0)->format == AV_SAMPLE_FMT_FLTP);
    Decoded decoded = Decode(opened.Par(0), {});
    CHECK(decoded.opened && decoded.openFormat == AV_SAMPLE_FMT_FLTP);
}

int main()
{
    av_log_set_callback(Log);
    TestFileTracks();
    TestUnreadAudio();
    TestMp4AndHls();
    TestRefusedFiles();
    TestSoundFormats();
    TestMp3();
    CHECK(fakeTokens.Balanced());
    printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}
