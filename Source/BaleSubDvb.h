#pragma once
#include "pch.h"
#include "BaleSubtitleSink.h"
#include <cstddef>
#include <cstdint>

// Bale's DVB subtitle decoder ABI 1 (bale_sub_dvb_*), see bale_sub_dvb.h. Keep it after
// BaleSubtitleSink.h, which defines the BaleSubBitmapRect the event points to.
#include "bale_sub_dvb.h"
static_assert(sizeof(BaleSubDvbEvent) == 40, "BaleSubDvbEvent must match ABI 1");

struct BaleSubDvbExports
{
    decltype(&bale_sub_dvb_abi_version) abiVersion = nullptr;
    decltype(&bale_sub_dvb_create) create = nullptr;
    decltype(&bale_sub_dvb_decode) decode = nullptr;
    decltype(&bale_sub_dvb_reset) reset = nullptr;
    decltype(&bale_sub_dvb_destroy) destroy = nullptr;
    // Fixed reason string when unavailable (for the open log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleSubDvbExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for every handle's lifetime.
        static const BaleSubDvbExports exports = []
        {
            BaleSubDvbExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_sub_dvb_abi_version"));
            api.create = reinterpret_cast<decltype(api.create)>(GetProcAddress(module, "bale_sub_dvb_create"));
            api.decode = reinterpret_cast<decltype(api.decode)>(GetProcAddress(module, "bale_sub_dvb_decode"));
            api.reset = reinterpret_cast<decltype(api.reset)>(GetProcAddress(module, "bale_sub_dvb_reset"));
            api.destroy = reinterpret_cast<decltype(api.destroy)>(GetProcAddress(module, "bale_sub_dvb_destroy"));
            const char* reason = nullptr;
            if (!api.abiVersion || !api.create || !api.decode || !api.reset || !api.destroy)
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
                BaleSubDvbExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }
};
