#pragma once
#include "pch.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>

// Trims start padding and end padding from decoded audio exactly as libavcodec's generic decode path
// does with AV_PKT_DATA_SKIP_SAMPLES side data. Demuxers attach it for encoder delay and end padding
// (Matroska CodecDelay and DiscardPadding, MP4 edit lists, Ogg Opus pre-skip); a sample provider that
// decodes without avcodec must apply it itself, or its output starts early by the encoder delay.
//
// Use: OnPacket for every packet before its blocks, Trim for every decoded block in order, Reset on
// flush. A block trimmed at its start moves its pts later by the trimmed samples.
class BaleSkipSamples
{
public:
    // As decode.c: side data replaces the pending start skip; end padding applies to this packet's
    // output only.
    void OnPacket(const AVPacket* packet)
    {
        endDiscard = 0;
        size_t sideSize = 0;
        const uint8_t* side = packet ? av_packet_get_side_data(packet, AV_PKT_DATA_SKIP_SAMPLES, &sideSize) : nullptr;
        if (side && sideSize >= 10)
        {
            pendingSkip = static_cast<int64_t>(std::max<int32_t>(0, static_cast<int32_t>(ReadLe32(side))));
            endDiscard = ReadLe32(side + 4);
        }
    }

    // Trims a block of blockSamples samples. lastOfPacket is false for every block but the last a
    // packet gives, so end padding applies to the packet's last block. Returns false when the whole
    // block is dropped; otherwise offset and count give the samples to keep.
    bool Trim(int64_t blockSamples, int64_t& offset, int64_t& count, bool lastOfPacket = true)
    {
        offset = 0;
        count = 0;
        if (pendingSkip > 0)
        {
            if (pendingSkip >= blockSamples)
            {
                pendingSkip -= blockSamples;
                return false;
            }
            offset = pendingSkip;
            pendingSkip = 0;
        }
        int64_t skipEnd = 0;
        if (lastOfPacket && endDiscard > 0 && endDiscard <= static_cast<uint64_t>(blockSamples - offset))
        {
            skipEnd = static_cast<int64_t>(endDiscard);
        }
        count = blockSamples - offset - skipEnd;
        return count > 0;
    }

    void Reset()
    {
        pendingSkip = 0;
        endDiscard = 0;
    }

private:
    static uint32_t ReadLe32(const uint8_t* p)
    {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
            (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }

    int64_t pendingSkip = 0;
    uint64_t endDiscard = 0;
};
