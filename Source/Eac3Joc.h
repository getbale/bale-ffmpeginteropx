#pragma once
#include <cstddef>
#include <cstdint>

// Finds the E-AC-3 extension for object audio (joint object coding, "JOC", the format of Dolby Atmos in E-AC-3) in
// a packet's bitstream, for routes where the demuxer reports no codec profile.
//
// ETSI TS 103 420 V1.2.1, clause 8.3: a stream with the extension carries, in the addbsi field of the substream with
// its EMDF container (independent or dependent), 7 reserved bits, flag_ec3_extension_type_a (1 bit) and
// complexity_index_type_a (8 bits, the number of objects, at most 16). The bit stream information up to addbsi
// follows ETSI TS 102 366 V1.4.1 clause E.1.2.2 (identical to ATSC A/52:2018 Annex E); AC-3 syncframe sizes follow
// A/52 Table 5.18. Written from those documents, not from any decoder's source.
class Eac3Joc
{
public:
    static constexpr int Unknown = -1;

    // Looks at every syncframe in `data` (an access unit: an independent substream and its dependent ones).
    // 1 when one of them signals the extension (`complexity` gets its object count), 0 when at least one E-AC-3
    // syncframe was read to its end of bitstream information without it, Unknown when none could be read.
    static int Detect(const uint8_t* data, size_t size, int& complexity)
    {
        int result = Unknown;
        size_t offset = 0;
        while (data && size >= offset + 8)
        {
            const uint8_t* frame = data + offset;
            if (frame[0] != 0x0B || frame[1] != 0x77) break;
            uint32_t bsid = (frame[5] >> 3) & 0x1F; // bit 40 in both syntaxes
            size_t frameSize = 0;
            if (bsid <= 10)
            {
                frameSize = Ac3FrameSize(frame[4] >> 6, frame[4] & 0x3F);
            }
            else if (bsid <= 16)
            {
                frameSize = ((static_cast<size_t>(frame[2] & 0x07) << 8 | frame[3]) + 1) * 2;
                int signal = ReadExtensionFlag(frame, size - offset < frameSize ? size - offset : frameSize, complexity);
                if (signal == 1) return 1;
                if (signal == 0) result = 0;
            }
            if (frameSize == 0) break;
            offset += frameSize;
        }
        return result;
    }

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

        // Skips `count` bits when `present` (the bit just read) is set.
        void SkipIf(uint32_t present, int count) { if (present) bit += static_cast<size_t>(count); }
        void Skip(size_t count) { bit += count; }
        bool Ok() const { return bit <= size * 8; }
    };

    // A/52 Table 5.18 in words of 16 bits: 48 kHz = 2 words per kbit/s, 32 kHz = 3, 44.1 kHz = 320/147 rounded
    // down, plus one for odd codes. 0 for reserved codes.
    static size_t Ac3FrameSize(uint32_t fscod, uint32_t frmsizecod)
    {
        static constexpr uint16_t kbps[19] = { 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512, 576, 640 };
        if (frmsizecod >= 38 || fscod == 3) return 0;
        uint32_t rate = kbps[frmsizecod >> 1];
        uint32_t words = fscod == 0 ? rate * 2 : fscod == 2 ? rate * 3 : rate * 320 / 147 + (frmsizecod & 1);
        return static_cast<size_t>(words) * 2;
    }

    // One E-AC-3 syncframe's bit stream information (TS 102 366 E.1.2.2) up to addbsi: 1 or 0 for the flag,
    // Unknown when the frame ends first.
    static int ReadExtensionFlag(const uint8_t* frame, size_t size, int& complexity)
    {
        BitReader bits{ frame, size, 16 };
        uint32_t strmtyp = bits.Read(2);
        bits.Skip(3 + 11);                         // substreamid, frmsiz
        uint32_t fscod = bits.Read(2);
        uint32_t numblkscod = 3;                   // with fscod 3 the field is fscod2, and there are 6 blocks
        if (fscod == 3) bits.Skip(2);
        else numblkscod = bits.Read(2);
        uint32_t acmod = bits.Read(3);
        uint32_t lfeon = bits.Read(1);
        bits.Skip(5 + 5);                          // bsid, dialnorm
        bits.SkipIf(bits.Read(1), 8);              // compre, compr
        if (acmod == 0)
        {
            bits.Skip(5);                          // dialnorm2
            bits.SkipIf(bits.Read(1), 8);          // compr2e, compr2
        }
        if (strmtyp == 1) bits.SkipIf(bits.Read(1), 16); // chanmape, chanmap
        if (bits.Read(1))                          // mixmdate
        {
            if (acmod > 2) bits.Skip(2);           // dmixmod
            if ((acmod & 1) && acmod > 2) bits.Skip(6); // ltrtcmixlev, lorocmixlev
            if (acmod & 4) bits.Skip(6);           // ltrtsurmixlev, lorosurmixlev
            if (lfeon) bits.SkipIf(bits.Read(1), 5); // lfemixlevcode, lfemixlevcod
            if (strmtyp == 0)
            {
                bits.SkipIf(bits.Read(1), 6);      // pgmscle, pgmscl
                if (acmod == 0) bits.SkipIf(bits.Read(1), 6); // pgmscl2e, pgmscl2
                bits.SkipIf(bits.Read(1), 6);      // extpgmscle, extpgmscl
                uint32_t mixdef = bits.Read(2);
                if (mixdef == 1) bits.Skip(5);     // premixcmpsel, drcsrc, premixcmpscl
                else if (mixdef == 2) bits.Skip(12); // mixdata
                else if (mixdef == 3) bits.Skip(8 * (static_cast<size_t>(bits.Read(5)) + 2)); // mixdeflen; mixdata to mixdatafill
                if (acmod < 2)
                {
                    bits.SkipIf(bits.Read(1), 14); // paninfoe, panmean, paninfo
                    if (acmod == 0) bits.SkipIf(bits.Read(1), 14); // paninfo2e, panmean2, paninfo2
                }
                if (bits.Read(1))                  // frmmixcfginfoe
                {
                    static constexpr int blocks[4] = { 1, 2, 3, 6 };
                    if (numblkscod == 0) bits.Skip(5); // blkmixcfginfo[0]
                    else for (int blk = 0; blk < blocks[numblkscod]; blk++) bits.SkipIf(bits.Read(1), 5);
                }
            }
        }
        if (bits.Read(1))                          // infomdate
        {
            bits.Skip(3 + 1 + 1);                  // bsmod, copyrightb, origbs
            if (acmod == 2) bits.Skip(2 + 2);      // dsurmod, dheadphonmod
            if (acmod >= 6) bits.Skip(2);          // dsurexmod
            bits.SkipIf(bits.Read(1), 8);          // audprodie, mixlevel, roomtyp, adconvtyp
            if (acmod == 0) bits.SkipIf(bits.Read(1), 8); // audprodi2e, mixlevel2, roomtyp2, adconvtyp2
            if (fscod < 3) bits.Skip(1);           // sourcefscod
        }
        if (strmtyp == 0 && numblkscod != 3) bits.Skip(1); // convsync
        if (strmtyp == 2)
        {
            uint32_t blkid = numblkscod == 3 ? 1 : bits.Read(1);
            if (blkid) bits.Skip(6);               // frmsizecod
        }
        int flag = 0;
        if (bits.Read(1))                          // addbsie
        {
            uint32_t addbsil = bits.Read(6);
            bits.Skip(7);                          // reserved
            flag = static_cast<int>(bits.Read(1)); // flag_ec3_extension_type_a
            uint32_t index = addbsil >= 1 ? bits.Read(8) : 0; // complexity_index_type_a
            if (flag) complexity = static_cast<int>(index);
        }
        return bits.Ok() ? flag : Unknown;
    }
};
