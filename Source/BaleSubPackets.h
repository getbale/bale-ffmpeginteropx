#pragma once
#include "pch.h"
#include <cstddef>
#include <cstdint>

extern "C"
{
#include <libavcodec/codec_id.h>
}

// Undecoded subtitle packet ABI 1 (bale_sub_packets_*), mirrored from Bale's bale_gpu.dll. With
// bale_sub_packets=1 a sink stream of PGS, DVD or DVB subtitles hands every packet to the app's subtitle
// decoder as it is, also one without a pts; the app decodes and times the events itself, and
// bale_sub_bitmap_flush on the same token still means "forget everything". No WinRT/public ABI changes.
struct BaleSubPacket
{
    uint32_t struct_size; // sizeof(BaleSubPacket)
    uint32_t codec;       // BaleSubPacketCodec
    const uint8_t* data;
    size_t size;
    const uint8_t* extradata; // the stream's setup bytes, the same with every packet
    size_t extradata_size;
    int64_t pts_us;       // media timeline (as ConvertPosition gives it), INT64_MIN if the packet has none
    int64_t duration_us;  // 0 if unknown
    int32_t video_w, video_h; // as in BaleSubBitmapEvent
};
static_assert(sizeof(BaleSubPacket) == 64);

enum BaleSubPacketCodec : uint32_t
{
    BaleSubPacketPgs = 1,
    BaleSubPacketDvd = 2,
    BaleSubPacketDvb = 3,
};

struct BaleSubPacketsExports
{
    uint32_t (__cdecl* abiVersion)() = nullptr;
    int32_t (__cdecl* push)(uint64_t token, const BaleSubPacket* packet) = nullptr; // copies; negative HRESULT if no overlay is bound
    // Fixed reason string when unavailable (for the open log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleSubPacketsExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for the process lifetime.
        static const BaleSubPacketsExports exports = []
        {
            BaleSubPacketsExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_sub_packets_abi_version"));
            api.push = reinterpret_cast<decltype(api.push)>(GetProcAddress(module, "bale_sub_packets_push"));
            const char* reason = nullptr;
            if (!api.abiVersion || !api.push)
            {
                reason = "exports missing";
            }
            else if (api.abiVersion() != 1)
            {
                reason = "ABI version not 1";
            }
            if (reason)
            {
                FreeLibrary(module);
                BaleSubPacketsExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }

    // The ABI's codec number for an FFmpeg subtitle codec, 0 for the others.
    static uint32_t CodecFor(AVCodecID codecId)
    {
        switch (codecId)
        {
        case AV_CODEC_ID_HDMV_PGS_SUBTITLE: return BaleSubPacketPgs;
        case AV_CODEC_ID_DVD_SUBTITLE: return BaleSubPacketDvd;
        case AV_CODEC_ID_DVB_SUBTITLE: return BaleSubPacketDvb;
        default: return 0;
        }
    }
};
