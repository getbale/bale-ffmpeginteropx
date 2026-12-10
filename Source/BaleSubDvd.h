#pragma once
#include "pch.h"
#include "BaleSubtitleSink.h"
#include <cstddef>
#include <cstdint>

// Bale's DVD subtitle decoder ABI 1 (bale_sub_dvd_*), see bale_sub_dvd.h. Keep it after
// BaleSubtitleSink.h, which defines the BaleSubBitmapRect the event points to.
#include "bale_sub_dvd.h"
static_assert(sizeof(BaleSubDvdEvent) == 40, "BaleSubDvdEvent must match ABI 1");

struct BaleSubDvdExports
{
    decltype(&bale_sub_dvd_abi_version) abiVersion = nullptr;
    decltype(&bale_sub_dvd_create) create = nullptr;
    decltype(&bale_sub_dvd_decode) decode = nullptr;
    decltype(&bale_sub_dvd_reset) reset = nullptr;
    decltype(&bale_sub_dvd_destroy) destroy = nullptr;
    // Fixed reason string when unavailable (for the open log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleSubDvdExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for every handle's lifetime.
        static const BaleSubDvdExports exports = []
        {
            BaleSubDvdExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_sub_dvd_abi_version"));
            api.create = reinterpret_cast<decltype(api.create)>(GetProcAddress(module, "bale_sub_dvd_create"));
            api.decode = reinterpret_cast<decltype(api.decode)>(GetProcAddress(module, "bale_sub_dvd_decode"));
            api.reset = reinterpret_cast<decltype(api.reset)>(GetProcAddress(module, "bale_sub_dvd_reset"));
            api.destroy = reinterpret_cast<decltype(api.destroy)>(GetProcAddress(module, "bale_sub_dvd_destroy"));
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
                BaleSubDvdExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }
};
