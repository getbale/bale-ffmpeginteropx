#pragma once
#include <cstddef>
#include <cstdint>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
}

// Bale (bale_dolby_level_match=1): gives AC-3/E-AC-3 decoded by FFmpeg the loudness of the console's system
// Dolby decoder, which plays 7-11 dB louder than FFmpeg's default output. Bale measured it with the audio tap
// against the ffmpeg CLI on the same samples:
//   - a stream whose bitstream information carries a compr word (compre = 1): the system output matches
//     FFmpeg's documented decoder options target_level=-20 with heavy_compr=1 within 0.2 dB (3 films, dialnorm
//     -27 and -31; AC-3 5.1, AC-3 2.0, E-AC-3 5.1);
//   - without one (usual for FFmpeg-encoded tracks): target_level=-31, heavy_compr=0 (dialnorm -31, -27, -20 and
//     -12; AC-3 and E-AC-3). -20 there would clip.
// drc_scale stays at its default. Output stays float and is not clipped here (it may exceed 1.0 slightly).
//
// The system decoder follows compre per syncframe, in both directions and without delay (Bale, console: an AC-3
// 2.0 stream spliced from 3 s sections without and with compr played 0 / 11 / 0 / 11 dB above target_level=-31,
// and the reverse order 11 / 0 / 11 / 0; a film whose first second has no compr and the rest has). So Follower
// reads compre from each packet's first independent syncframe before the decoder sees it and changes the
// options when it differs from the last packet's. Setting them on the open decoder gives the same output as
// setting them at open, and a change between packets takes effect at the next packet (checked with FFmpeg 9.1's
// ac3 and eac3 decoders, neither threaded; bale/tests/dolby-level). A packet with several syncframes follows its
// first one. After a seek or switch the next packet decides again.
//
// The bitstream fields come from ATSC A/52 (AC-3 bsi; Annex E for E-AC-3), not from any decoder's source.
//
// Log (av_log INFO, numbers only):
//   Bale audio: Dolby stream %d level match target_level=%d heavy_compr=%d (dialnorm -%d dB, compr %d)
//   Bale audio: Dolby stream %d level match not applied (no syncframe in %d packets)
//   Bale audio: Dolby stream %d level match changed %d time(s)            (at close, after a first choice)
class BaleDolbyLevel
{
public:
    struct Bsi
    {
        bool eac3 = false;
        int dialnorm = 0; // dB below full scale, 1-31 (a coded 0 reads as 31, as A/52 specifies)
        bool compre = false;
    };

    // The bitstream information of the first independent syncframe in `data` (a packet, starting with a
    // syncframe). E-AC-3 dependent substreams are skipped by their frame size. False when none is found.
    static bool ParseFirstIndependent(const uint8_t* data, size_t size, Bsi& bsi)
    {
        size_t offset = 0;
        while (data && size - offset >= 8)
        {
            const uint8_t* frame = data + offset;
            if (frame[0] != 0x0B || frame[1] != 0x77) return false;
            BitReader bits{ frame, size - offset, 16 };
            uint32_t bsid = (frame[5] >> 3) & 0x1F; // bit 40 in both syntaxes
            if (bsid <= 10)
            {
                // AC-3: crc1, fscod, frmsizecod, bsid, bsmod, acmod, then the mix levels acmod calls for.
                bits.Skip(16 + 2 + 6 + 5 + 3);
                uint32_t acmod = bits.Read(3);
                if ((acmod & 1) && acmod != 1) bits.Skip(2); // cmixlev
                if (acmod & 4) bits.Skip(2);                 // surmixlev
                if (acmod == 2) bits.Skip(2);                // dsurmod
                bits.Skip(1);                                // lfeon
                return ReadLevel(bits, false, bsi);
            }
            if (bsid > 16) return false;
            // E-AC-3: strmtyp, substreamid, frmsiz, fscod, fscod2 or numblkscod, acmod, lfeon, bsid.
            uint32_t strmtyp = bits.Read(2);
            bits.Skip(3);
            uint32_t frmsiz = bits.Read(11);
            if (strmtyp != 1)
            {
                bits.Skip(2 + 2 + 3 + 1 + 5);
                return ReadLevel(bits, true, bsi);
            }
            offset += (static_cast<size_t>(frmsiz) + 1) * 2; // a dependent substream: the next syncframe
            if (offset > size) return false;
        }
        return false;
    }

    // Sets the decoder options for `bsi` on an open ac3/eac3 decoder, logging them when `log`. False when FFmpeg
    // refused them.
    static bool Apply(AVCodecContext* context, const Bsi& bsi, int stream, bool log = true)
    {
        int targetLevel = bsi.compre ? -20 : -31;
        int heavy = bsi.compre ? 1 : 0;
        bool ok = av_opt_set_int(context, "target_level", targetLevel, AV_OPT_SEARCH_CHILDREN) >= 0 &&
            av_opt_set_int(context, "heavy_compr", heavy, AV_OPT_SEARCH_CHILDREN) >= 0;
        if (!log && ok) return true;
        av_log(nullptr, AV_LOG_INFO, "Bale audio: Dolby stream %d level match target_level=%d heavy_compr=%d (dialnorm -%d dB, compr %d)%s\n",
            stream, targetLevel, heavy, bsi.dialnorm, bsi.compre ? 1 : 0, ok ? "" : " refused by the decoder");
        return ok;
    }

    // At most this many packets are looked at for a first syncframe; then the decoder keeps its defaults.
    static constexpr int MaxPackets = 16;

    // The options of one stream, kept in step with each packet's compre.
    class Follower
    {
    public:
        // Before `data` (a packet) goes to the decoder.
        void BeforePacket(AVCodecContext* context, const uint8_t* data, size_t size, int stream)
        {
            if (packetsWithout < 0) return;
            Bsi bsi;
            if (!ParseFirstIndependent(data, size, bsi))
            {
                // Without a first choice: give up after MaxPackets. After one, the options stay as they are.
                if (compre < 0 && ++packetsWithout >= MaxPackets)
                {
                    av_log(nullptr, AV_LOG_INFO, "Bale audio: Dolby stream %d level match not applied (no syncframe in %d packets)\n",
                        stream, MaxPackets);
                    packetsWithout = -1;
                }
                return;
            }
            int now = bsi.compre ? 1 : 0;
            if (now == compre) return;
            bool first = compre < 0;
            if (Apply(context, bsi, stream, first))
            {
                if (!first) changes++;
                compre = now;
            }
        }

        // At close.
        void LogChanges(int stream) const
        {
            if (compre < 0) return;
            av_log(nullptr, AV_LOG_INFO, "Bale audio: Dolby stream %d level match changed %d time(s)\n", stream, changes);
        }

        int Changes() const { return changes; }

    private:
        int compre = -1;          // of the options set last; -1 = none yet
        int changes = 0;
        int packetsWithout = 0;   // packets without a syncframe before the first choice; -1 = given up
    };

private:
    struct BitReader
    {
        const uint8_t* data;
        size_t size;
        size_t bit;

        uint32_t Read(int count)
        {
            uint32_t value = 0;
            for (int i = 0; i < count; i++, bit++)
            {
                uint32_t b = bit / 8 < size ? (data[bit / 8] >> (7 - bit % 8)) & 1 : 0;
                value = (value << 1) | b;
            }
            return value;
        }

        void Skip(int count) { bit += static_cast<size_t>(count); }
        bool Ok() const { return bit <= size * 8; }
    };

    static bool ReadLevel(BitReader& bits, bool eac3, Bsi& bsi)
    {
        uint32_t dialnorm = bits.Read(5);
        bool compre = bits.Read(1) != 0;
        if (!bits.Ok()) return false;
        bsi.eac3 = eac3;
        bsi.dialnorm = dialnorm == 0 ? 31 : static_cast<int>(dialnorm);
        bsi.compre = compre;
        return true;
    }
};
