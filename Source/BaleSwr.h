#pragma once
#include "pch.h"
#include <cstddef>
#include <cstdint>

// Bale's audio conversion ABI 1 (bale_swr_*), see bale_swr.h. Keep it after pch.h.
#include "bale_swr.h"
static_assert(sizeof(BaleSwrParams) == 48, "BaleSwrParams must match ABI 1");

struct BaleSwrExports
{
    decltype(&bale_swr_abi_version) abiVersion = nullptr;
    decltype(&bale_swr_create) create = nullptr;
    decltype(&bale_swr_convert) convert = nullptr;
    decltype(&bale_swr_out_frames_max) outFramesMax = nullptr;
    decltype(&bale_swr_flush) flush = nullptr;
    decltype(&bale_swr_buffered_out_frames) bufferedOutFrames = nullptr;
    decltype(&bale_swr_reset) reset = nullptr;
    decltype(&bale_swr_destroy) destroy = nullptr;
    // Fixed reason string when unavailable (for the log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleSwrExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for every context's lifetime.
        static const BaleSwrExports exports = []
        {
            BaleSwrExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_swr_abi_version"));
            api.create = reinterpret_cast<decltype(api.create)>(GetProcAddress(module, "bale_swr_create"));
            api.convert = reinterpret_cast<decltype(api.convert)>(GetProcAddress(module, "bale_swr_convert"));
            api.outFramesMax = reinterpret_cast<decltype(api.outFramesMax)>(GetProcAddress(module, "bale_swr_out_frames_max"));
            api.flush = reinterpret_cast<decltype(api.flush)>(GetProcAddress(module, "bale_swr_flush"));
            api.bufferedOutFrames = reinterpret_cast<decltype(api.bufferedOutFrames)>(GetProcAddress(module, "bale_swr_buffered_out_frames"));
            api.reset = reinterpret_cast<decltype(api.reset)>(GetProcAddress(module, "bale_swr_reset"));
            api.destroy = reinterpret_cast<decltype(api.destroy)>(GetProcAddress(module, "bale_swr_destroy"));
            const char* reason = nullptr;
            if (!api.abiVersion || !api.create || !api.convert || !api.outFramesMax || !api.flush
                || !api.bufferedOutFrames || !api.reset || !api.destroy)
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
                BaleSwrExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }

    // Maps an FFmpeg sample format to a BALE_SWR_* format and the planar flag; false when unsupported.
    static bool MapSampleFormat(AVSampleFormat format, uint32_t& baleFormat, uint32_t& planar)
    {
        planar = av_sample_fmt_is_planar(format) ? 1 : 0;
        switch (av_get_packed_sample_fmt(format))
        {
        case AV_SAMPLE_FMT_U8: baleFormat = BALE_SWR_U8; return true;
        case AV_SAMPLE_FMT_S16: baleFormat = BALE_SWR_S16; return true;
        case AV_SAMPLE_FMT_S32: baleFormat = BALE_SWR_S32; return true;
        case AV_SAMPLE_FMT_FLT: baleFormat = BALE_SWR_FLT; return true;
        case AV_SAMPLE_FMT_DBL: baleFormat = BALE_SWR_DBL; return true;
        default: return false;
        }
    }

    // Channel mask of a native-order layout with 1..8 channels; false for any other layout.
    static bool MapChannelLayout(const AVChannelLayout& layout, uint64_t& mask)
    {
        if (layout.order != AV_CHANNEL_ORDER_NATIVE || layout.nb_channels < 1 || layout.nb_channels > 8)
        {
            return false;
        }
        if (av_popcount64(layout.u.mask) != layout.nb_channels)
        {
            return false;
        }
        mask = layout.u.mask;
        return true;
    }

    // Fills ABI 1 parameters for a conversion; false when bale_swr can't take it (swresample converts).
    static bool FillParams(AVSampleFormat inFormat, const AVChannelLayout& inLayout, int inRate,
        AVSampleFormat outFormat, const AVChannelLayout& outLayout, int outRate, BaleSwrParams& params)
    {
        params = {};
        params.struct_size = sizeof(BaleSwrParams);
        uint32_t outPlanar = 0;
        if (!MapSampleFormat(inFormat, params.in_format, params.in_planar)
            || !MapSampleFormat(outFormat, params.out_format, outPlanar) || outPlanar
            || !MapChannelLayout(inLayout, params.in_channel_mask)
            || !MapChannelLayout(outLayout, params.out_channel_mask)
            || inRate <= 0 || outRate <= 0)
        {
            return false;
        }
        if (params.out_format != BALE_SWR_S16 && params.out_format != BALE_SWR_S32 && params.out_format != BALE_SWR_FLT)
        {
            return false;
        }
        if (inRate != outRate && params.out_format != BALE_SWR_FLT)
        {
            return false;
        }
        params.in_channels = static_cast<uint32_t>(inLayout.nb_channels);
        params.in_rate = static_cast<uint32_t>(inRate);
        params.out_rate = static_cast<uint32_t>(outRate);
        params.flags = 0;
        return true;
    }
};
