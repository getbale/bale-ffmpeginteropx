// Tests Source/Eac3Joc.h on Linux against FFmpeg used as a black box: in E-AC-3 frames the ffmpeg CLI encoded with
// various bit stream information, an addbsi field carrying the JOC flag (ETSI TS 103 420 clause 8.3) is inserted at
// every candidate bit position. FFmpeg's decoder reporting the Atmos profile marks where addbsie really is;
// Eac3Joc must find the flag at exactly that position. Not part of CI (bale/tests/dolby-level/run.sh).
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "Eac3Joc.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

static int failures = 0;
#define CHECK(x) do { if (!(x)) { failures++; printf("%s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

using Bits = std::vector<bool>;

static Bits ToBits(const std::vector<uint8_t>& bytes)
{
    Bits bits;
    for (uint8_t b : bytes) for (int i = 7; i >= 0; i--) bits.push_back((b >> i) & 1);
    return bits;
}

static std::vector<uint8_t> ToBytes(const Bits& bits)
{
    std::vector<uint8_t> bytes((bits.size() + 7) / 8, 0);
    for (size_t i = 0; i < bits.size(); i++) if (bits[i]) bytes[i / 8] |= static_cast<uint8_t>(0x80 >> (i % 8));
    return bytes;
}

static void Put(Bits& bits, size_t at, int count, uint32_t value)
{
    for (int i = 0; i < count; i++) bits[at + i] = (value >> (count - 1 - i)) & 1;
}

// The E-AC-3 frame with its bit at `at` (taken as addbsie = 0) replaced by addbsie = 1, addbsil = 1 and two addbsi
// bytes: 7 reserved bits, the flag, the complexity index. frmsiz grows to match; the rest is shifted.
static std::vector<uint8_t> InsertAddbsi(const std::vector<uint8_t>& frame, size_t at, bool flag, int complexity)
{
    Bits bits = ToBits(frame);
    Bits field(1 + 6 + 16);
    Put(field, 0, 1, 1);
    Put(field, 1, 6, 1);
    Put(field, 7, 7, 0);
    Put(field, 14, 1, flag ? 1 : 0);
    Put(field, 15, 8, static_cast<uint32_t>(complexity));
    bits.erase(bits.begin() + static_cast<long>(at));
    bits.insert(bits.begin() + static_cast<long>(at), field.begin(), field.end());
    while (bits.size() % 16) bits.push_back(false);
    Put(bits, 21, 11, static_cast<uint32_t>(bits.size() / 16 - 1)); // frmsiz
    return ToBytes(bits);
}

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

// Whether FFmpeg's eac3 decoder reports the Atmos profile after decoding `packets`; `decoded`: whether it took
// every packet and output a frame for each.
static bool FfmpegSaysJoc(const std::vector<std::vector<uint8_t>>& packets, bool* decoded = nullptr)
{
    int frames = 0;
    bool errors = false;
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_EAC3);
    AVCodecContext* context = avcodec_alloc_context3(codec);
    avcodec_open2(context, codec, nullptr);
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    for (auto& data : packets)
    {
        av_new_packet(packet, static_cast<int>(data.size()));
        memcpy(packet->data, data.data(), data.size());
        errors |= avcodec_send_packet(context, packet) < 0;
        av_packet_unref(packet);
        int result;
        while ((result = avcodec_receive_frame(context, frame)) >= 0) frames++;
        errors |= result != AVERROR(EAGAIN);
    }
    bool joc = context->profile == AV_PROFILE_EAC3_DDP_ATMOS;
    if (decoded) *decoded = !errors && frames == static_cast<int>(packets.size());
    av_frame_free(&frame);
    av_packet_free(&packet);
    avcodec_free_context(&context);
    return joc;
}

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    std::string dir = argv[1];
    av_log_set_level(AV_LOG_QUIET);

    for (const char* name : { "eac3-mono.eac3", "eac3-stereo-info.eac3", "eac3-51-mix.eac3", "eac3-51-44k.eac3", "eac3-51-32k.eac3" })
    {
        auto packets = Packets(dir + "/" + name, 4);
        CHECK(packets.size() == 4);
        if (packets.empty()) continue;
        int complexity = -1;
        CHECK(Eac3Joc::Detect(packets[0].data(), packets[0].size(), complexity) == 0);
        CHECK(!FfmpegSaysJoc(packets));

        // Where FFmpeg and Eac3Joc read JOC must be the same set of positions (among the frames FFmpeg decodes). It can hold more than the real one:
        // an insert a few bits early can shift bits into a valid shorter addbsi with the flag set. The real one is
        // the only position where the complexity index reads back too.
        std::vector<size_t> ffmpegAt;
        std::vector<size_t> parserAt;
        std::vector<size_t> exactAt;
        size_t bsiBits = 400; // well past any bit stream information these frames have
        for (size_t at = 18; at < bsiBits; at++)
        {
            std::vector<std::vector<uint8_t>> changed;
            for (auto& p : packets) changed.push_back(InsertAddbsi(p, at, true, 12));
            bool decoded = false;
            if (FfmpegSaysJoc(changed, &decoded)) ffmpegAt.push_back(at);
            if (!decoded) continue; // a header FFmpeg refuses says nothing about addbsi
            complexity = -1;
            if (Eac3Joc::Detect(changed[0].data(), changed[0].size(), complexity) == 1)
            {
                parserAt.push_back(at);
                if (complexity == 12) exactAt.push_back(at);
            }
        }
        printf("%s: FFmpeg reports JOC with addbsie at bit", name);
        for (size_t at : ffmpegAt) printf(" %zu", at);
        printf("; Eac3Joc at bit");
        for (size_t at : parserAt) printf(" %zu", at);
        printf("; with the complexity index at bit");
        for (size_t at : exactAt) printf(" %zu", at);
        printf("\n");
        CHECK(!ffmpegAt.empty());
        CHECK(parserAt == ffmpegAt);
        CHECK(exactAt.size() == 1);
        if (exactAt.size() != 1) continue;
        size_t at = exactAt[0];

        // The flag cleared (complexity still set): no JOC for either.
        std::vector<std::vector<uint8_t>> cleared;
        for (auto& p : packets) cleared.push_back(InsertAddbsi(p, at, false, 12));
        CHECK(Eac3Joc::Detect(cleared[0].data(), cleared[0].size(), complexity) == 0);
        CHECK(!FfmpegSaysJoc(cleared));

        // Cut inside the bit stream information: unknown.
        auto joc = InsertAddbsi(packets[0], at, true, 12);
        CHECK(Eac3Joc::Detect(joc.data(), (at + 10) / 8, complexity) == Eac3Joc::Unknown);

        // The flag in a dependent substream after a plain independent one: found (TS 103 420 puts it in the
        // substream with the EMDF container, which may be either). A minimal dependent frame: strmtyp 1, 2/0,
        // no metadata, addbsi with the flag, padded to its frmsiz.
        Bits dependent(16 * 16, false);
        Put(dependent, 0, 16, 0x0B77);
        Put(dependent, 16, 2, 1);          // strmtyp
        Put(dependent, 21, 11, 15);        // frmsiz
        Put(dependent, 34, 2, 3);          // numblkscod
        Put(dependent, 36, 3, 2);          // acmod
        Put(dependent, 40, 5, 16);         // bsid
        Put(dependent, 45, 5, 27);         // dialnorm; compre, chanmape, mixmdate, infomdate 0 (bits 50-53)
        Put(dependent, 54, 1, 1);          // addbsie
        Put(dependent, 55, 6, 1);          // addbsil
        Put(dependent, 61 + 7, 1, 1);      // flag_ec3_extension_type_a
        Put(dependent, 69, 8, 7);          // complexity_index_type_a
        auto unit = packets[0];
        auto bytes = ToBytes(dependent);
        unit.insert(unit.end(), bytes.begin(), bytes.end());
        complexity = -1;
        CHECK(Eac3Joc::Detect(unit.data(), unit.size(), complexity) == 1 && complexity == 7);
        // Without the flag there: none.
        Put(dependent, 68, 1, 0);
        bytes = ToBytes(dependent);
        unit = packets[0];
        unit.insert(unit.end(), bytes.begin(), bytes.end());
        CHECK(Eac3Joc::Detect(unit.data(), unit.size(), complexity) == 0);
    }

    // AC-3 syncframes are skipped by their size (A/52 Table 5.18), also at 44.1 kHz where odd codes add a word:
    // a JOC dependent substream after AC-3 frames of every size found.
    for (const char* name : { "ac3-48k-448.ac3", "ac3-44k-192.ac3", "ac3-44k-640.ac3", "ac3-32k-96.ac3" })
    {
        auto packets = Packets(dir + "/" + name, 8);
        CHECK(packets.size() == 8);
        Bits dependent(16 * 16, false);
        Put(dependent, 0, 16, 0x0B77);
        Put(dependent, 16, 2, 1);
        Put(dependent, 21, 11, 15);
        Put(dependent, 34, 2, 3);
        Put(dependent, 36, 3, 2);
        Put(dependent, 40, 5, 16);
        Put(dependent, 54, 1, 1);
        Put(dependent, 55, 6, 1);
        Put(dependent, 68, 1, 1);
        auto bytes = ToBytes(dependent);
        for (auto& p : packets)
        {
            int complexity = -1;
            CHECK(Eac3Joc::Detect(p.data(), p.size(), complexity) == Eac3Joc::Unknown); // AC-3 alone: no E-AC-3 frame
            auto unit = p;
            unit.insert(unit.end(), bytes.begin(), bytes.end());
            CHECK(Eac3Joc::Detect(unit.data(), unit.size(), complexity) == 1);
        }
    }

    {
        int complexity = 0;
        std::vector<uint8_t> junk(64, 0x55);
        CHECK(Eac3Joc::Detect(junk.data(), junk.size(), complexity) == Eac3Joc::Unknown);
        CHECK(Eac3Joc::Detect(nullptr, 0, complexity) == Eac3Joc::Unknown);
    }

    printf(failures ? "%d checks failed\n" : "all checks passed\n", failures);
    return failures ? 1 : 0;
}
