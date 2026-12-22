// Tests Source/BaleDolbyLevel.h on Linux: the bitstream fields of AC-3/E-AC-3 frames the ffmpeg CLI encoded with
// known settings and of hand-built frames, and that options applied after open change the output like options
// given at open. Not part of CI (bale/tests/dolby-level/run.sh).
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "BaleDolbyLevel.h"

extern "C"
{
#include <libavformat/avformat.h>
}

static int failures = 0;
#define CHECK(x) do { if (!(x)) { failures++; printf("%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

// The first packet of the file at `path`.
static std::vector<uint8_t> FirstPacket(const std::string& path)
{
    std::vector<uint8_t> data;
    AVFormatContext* format = nullptr;
    if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0) return data;
    AVPacket* packet = av_packet_alloc();
    if (av_read_frame(format, packet) >= 0) data.assign(packet->data, packet->data + packet->size);
    av_packet_free(&packet);
    avformat_close_input(&format);
    return data;
}

// The first `count` packets of the file at `path`.
static std::vector<std::vector<uint8_t>> Packets(const std::string& path, int count)
{
    std::vector<std::vector<uint8_t>> packets;
    AVFormatContext* format = nullptr;
    if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0) return packets;
    AVPacket* packet = av_packet_alloc();
    while (static_cast<int>(packets.size()) < count && av_read_frame(format, packet) >= 0)
    {
        packets.emplace_back(packet->data, packet->data + packet->size);
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&format);
    return packets;
}

// Mean power in dB of the decoded file; mode 0 defaults, 1 options at open, 2 BaleDolbyLevel::Apply after open.
static double Power(const std::string& path, int mode, const BaleDolbyLevel::Bsi& bsi)
{
    AVFormatContext* format = nullptr;
    if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0 || avformat_find_stream_info(format, nullptr) < 0) return NAN;
    const AVCodec* codec = avcodec_find_decoder(format->streams[0]->codecpar->codec_id);
    AVCodecContext* context = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(context, format->streams[0]->codecpar);
    AVDictionary* options = nullptr;
    if (mode == 1)
    {
        av_dict_set_int(&options, "target_level", bsi.compre ? -20 : -31, 0);
        av_dict_set_int(&options, "heavy_compr", bsi.compre ? 1 : 0, 0);
    }
    avcodec_open2(context, codec, &options);
    av_dict_free(&options);
    if (mode == 2) CHECK(BaleDolbyLevel::Apply(context, bsi, 0));
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    double sum = 0;
    long count = 0;
    while (av_read_frame(format, packet) >= 0)
    {
        avcodec_send_packet(context, packet);
        av_packet_unref(packet);
        while (avcodec_receive_frame(context, frame) >= 0)
        {
            for (int c = 0; c < frame->ch_layout.nb_channels; c++)
            {
                auto samples = reinterpret_cast<const float*>(frame->extended_data[c]);
                for (int i = 0; i < frame->nb_samples; i++, count++) sum += samples[i] * samples[i];
            }
        }
    }
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&context);
    avformat_close_input(&format);
    return 10 * log10(sum / count);
}

static void SetBits(std::vector<uint8_t>& frame, size_t bit, int count, uint32_t value)
{
    for (int i = 0; i < count; i++, bit++)
    {
        uint8_t mask = static_cast<uint8_t>(0x80 >> (bit % 8));
        if ((value >> (count - 1 - i)) & 1) frame[bit / 8] |= mask;
        else frame[bit / 8] &= static_cast<uint8_t>(~mask);
    }
}

// The frame with compre set and an 8-bit compr word inserted after it (bit `compreBit`). E-AC-3 frames grow by
// one word (frmsiz follows); AC-3 frames keep their size code and lose their last byte (the check word).
static std::vector<uint8_t> WithCompr(const std::vector<uint8_t>& frame, size_t compreBit, bool eac3, uint8_t compr)
{
    std::vector<bool> bits;
    for (uint8_t b : frame) for (int i = 7; i >= 0; i--) bits.push_back((b >> i) & 1);
    bits[compreBit] = true;
    std::vector<bool> word;
    for (int i = 7; i >= 0; i--) word.push_back((compr >> i) & 1);
    bits.insert(bits.begin() + static_cast<long>(compreBit) + 1, word.begin(), word.end());
    if (eac3) bits.insert(bits.end(), 8, false);
    else bits.resize(bits.size() - 8);
    std::vector<uint8_t> out(bits.size() / 8, 0);
    for (size_t i = 0; i < bits.size(); i++) if (bits[i]) out[i / 8] |= static_cast<uint8_t>(0x80 >> (i % 8));
    if (eac3) SetBits(out, 21, 11, static_cast<uint32_t>(out.size() / 2 - 1));
    return out;
}

// Mean power in dB per section of `sectionFrames` decoded frames, leaving out each section's first two frames
// (an overlap of the previous section's gain). mode 0: Follower; 1: fixed for no compr; 2: fixed for compr.
static std::vector<double> SectionPower(const std::vector<std::vector<uint8_t>>& packets, AVCodecID id, int mode,
    int sectionFrames, int* changes)
{
    const AVCodec* codec = avcodec_find_decoder(id);
    AVCodecContext* context = avcodec_alloc_context3(codec);
    AVDictionary* options = nullptr;
    if (mode > 0)
    {
        av_dict_set_int(&options, "target_level", mode == 2 ? -20 : -31, 0);
        av_dict_set_int(&options, "heavy_compr", mode == 2 ? 1 : 0, 0);
    }
    avcodec_open2(context, codec, &options);
    av_dict_free(&options);
    BaleDolbyLevel::Follower follower;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    std::vector<double> sums, counts;
    int index = 0;
    for (auto& data : packets)
    {
        if (mode == 0) follower.BeforePacket(context, data.data(), data.size(), 0);
        av_new_packet(packet, static_cast<int>(data.size()));
        memcpy(packet->data, data.data(), data.size());
        CHECK(avcodec_send_packet(context, packet) >= 0);
        av_packet_unref(packet);
        while (avcodec_receive_frame(context, frame) >= 0)
        {
            size_t section = static_cast<size_t>(index / sectionFrames);
            if (sums.size() <= section) { sums.push_back(0); counts.push_back(0); }
            if (index++ % sectionFrames < 2) continue;
            for (int c = 0; c < frame->ch_layout.nb_channels; c++)
            {
                auto samples = reinterpret_cast<const float*>(frame->extended_data[c]);
                for (int i = 0; i < frame->nb_samples; i++) sums[section] += samples[i] * samples[i];
                counts[section] += frame->nb_samples;
            }
        }
    }
    CHECK(index == static_cast<int>(packets.size()));
    if (changes) *changes = follower.Changes();
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&context);
    std::vector<double> power;
    for (size_t i = 0; i < sums.size(); i++) power.push_back(10 * log10(sums[i] / counts[i]));
    return power;
}

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    std::string dir = argv[1];
    av_log_set_level(AV_LOG_ERROR);

    // name, E-AC-3, dialnorm (dB below full scale), bit of compre (AC-3: depends on acmod's optional fields)
    struct Case { const char* name; bool eac3; int dialnorm; size_t compreBit; };
    for (Case c : { Case{ "ac3-mono-12", false, 12, 57 }, Case{ "ac3-stereo-20", false, 20, 59 },
             Case{ "ac3-51-27", false, 27, 61 }, Case{ "ac3-51-31", false, 31, 61 },
             Case{ "eac3-stereo-20", true, 20, 50 }, Case{ "eac3-51-27", true, 27, 50 } })
    {
        auto frame = FirstPacket(dir + "/" + c.name + (c.eac3 ? ".eac3" : ".ac3"));
        BaleDolbyLevel::Bsi bsi;
        bool parsed = BaleDolbyLevel::ParseFirstIndependent(frame.data(), frame.size(), bsi);
        CHECK(parsed && bsi.eac3 == c.eac3 && bsi.dialnorm == c.dialnorm && !bsi.compre);
        if (!parsed) printf("  %s\n", c.name);
        // The encoder writes no compr word: setting compre by hand must be what is read.
        SetBits(frame, c.compreBit, 1, 1);
        CHECK(BaleDolbyLevel::ParseFirstIndependent(frame.data(), frame.size(), bsi) && bsi.compre && bsi.dialnorm == c.dialnorm);
        // A coded dialnorm of 0 reads as 31.
        SetBits(frame, c.compreBit - 5, 5, 0);
        CHECK(BaleDolbyLevel::ParseFirstIndependent(frame.data(), frame.size(), bsi) && bsi.dialnorm == 31);
    }

    // E-AC-3: a dependent substream first is skipped by its frame size.
    {
        auto independent = FirstPacket(dir + "/eac3-51-27.eac3");
        std::vector<uint8_t> dependent(8 * 2, 0);
        dependent[0] = 0x0B;
        dependent[1] = 0x77;
        SetBits(dependent, 16, 2, 1);      // strmtyp: dependent
        SetBits(dependent, 21, 11, 7);     // frmsiz: (7 + 1) words = 16 bytes
        SetBits(dependent, 40, 5, 16);     // bsid
        SetBits(dependent, 45, 5, 5);      // a dialnorm that must not be read
        std::vector<uint8_t> packet = dependent;
        packet.insert(packet.end(), independent.begin(), independent.end());
        BaleDolbyLevel::Bsi bsi;
        CHECK(BaleDolbyLevel::ParseFirstIndependent(packet.data(), packet.size(), bsi) && bsi.eac3 && bsi.dialnorm == 27);
        // Only the dependent one: none found.
        CHECK(!BaleDolbyLevel::ParseFirstIndependent(dependent.data(), dependent.size(), bsi));
    }

    // Not a syncframe, too short, unknown bsid, null.
    {
        BaleDolbyLevel::Bsi bsi;
        std::vector<uint8_t> junk(64, 0x55);
        CHECK(!BaleDolbyLevel::ParseFirstIndependent(junk.data(), junk.size(), bsi));
        auto frame = FirstPacket(dir + "/ac3-51-27.ac3");
        CHECK(!BaleDolbyLevel::ParseFirstIndependent(frame.data(), 7, bsi));
        SetBits(frame, 40, 5, 20);
        CHECK(!BaleDolbyLevel::ParseFirstIndependent(frame.data(), frame.size(), bsi));
        CHECK(!BaleDolbyLevel::ParseFirstIndependent(nullptr, 0, bsi));
    }

    // Applied after open = given at open, and the gain is the one asked for: -31 - (-27) = -4 dB without compr.
    for (const char* name : { "ac3-51-27.ac3", "eac3-51-27.eac3" })
    {
        std::string path = dir + "/" + name;
        BaleDolbyLevel::Bsi bsi;
        bsi.dialnorm = 27;
        for (bool compre : { false, true })
        {
            bsi.compre = compre;
            double atOpen = Power(path, 1, bsi);
            double applied = Power(path, 2, bsi);
            CHECK(std::fabs(atOpen - applied) < 1e-9);
            if (!compre) CHECK(std::fabs(applied - Power(path, 0, bsi) + 4.0) < 0.1);
            else CHECK(applied - Power(path, 0, bsi) > 3.0);
        }
    }

    // compre changing between packets (Bale's spliced stream): sections of 31 frames (~1 s) without and with a
    // compr word, both orders. The options set per packet must give each section the level of the fixed
    // options for its compre, and the two fixed levels must differ (the change matters).
    for (bool eac3 : { false, true })
    {
        auto source = Packets(dir + (eac3 ? "/eac3-stereo-31-long.eac3" : "/ac3-stereo-31-long.ac3"), 124);
        CHECK(source.size() == 124);
        for (bool comprFirst : { false, true })
        {
            std::vector<std::vector<uint8_t>> packets;
            for (size_t i = 0; i < source.size(); i++)
            {
                bool withCompr = ((i / 31) % 2 == 1) != comprFirst;
                packets.push_back(withCompr ? WithCompr(source[i], eac3 ? 50 : 59, eac3, 0x10) : source[i]);
            }
            int changes = 0;
            auto follow = SectionPower(packets, eac3 ? AV_CODEC_ID_EAC3 : AV_CODEC_ID_AC3, 0, 31, &changes);
            auto plain = SectionPower(packets, eac3 ? AV_CODEC_ID_EAC3 : AV_CODEC_ID_AC3, 1, 31, nullptr);
            auto heavy = SectionPower(packets, eac3 ? AV_CODEC_ID_EAC3 : AV_CODEC_ID_AC3, 2, 31, nullptr);
            CHECK(follow.size() == 4 && plain.size() == 4 && heavy.size() == 4);
            CHECK(changes == 3);
            printf("%s, %s first: per packet", eac3 ? "E-AC-3" : "AC-3", comprFirst ? "compr" : "no compr");
            for (size_t i = 0; i < follow.size(); i++) printf(" %.2f", follow[i]);
            printf(" dB; fixed -31");
            for (size_t i = 0; i < plain.size(); i++) printf(" %.2f", plain[i]);
            printf("; fixed -20 heavy");
            for (size_t i = 0; i < heavy.size(); i++) printf(" %.2f", heavy[i]);
            printf("\n");
            for (size_t i = 0; i < follow.size() && i < plain.size() && i < heavy.size(); i++)
            {
                bool withCompr = (i % 2 == 1) != comprFirst;
                CHECK(std::fabs(follow[i] - (withCompr ? heavy[i] : plain[i])) < 0.05);
                if (withCompr) CHECK(heavy[i] - plain[i] > 3.0);
            }
        }
    }

    printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}
