#pragma once
#include "pch.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

// Bale's debug audio tap ABI 1 (bale_audio_tap_*), see bale_audio_tap.h. Keep it after pch.h.
#include "bale_audio_tap.h"

// The tap's exports in bale_gpu.dll, loaded once per process. No key: bale_audio_tap_armed is the
// switch. Unavailable or not armed costs one call per sample, no copy and no allocation.
struct BaleAudioTapExports
{
    decltype(&bale_audio_tap_abi_version) abiVersion = nullptr;
    decltype(&bale_audio_tap_armed) armed = nullptr;
    decltype(&bale_audio_tap_write) write = nullptr;
    decltype(&bale_audio_tap_event) event = nullptr;
    // Fixed reason string when unavailable; nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleAudioTapExports& Get()
    {
        // One load attempt per process; a usable module stays loaded.
        static const BaleAudioTapExports exports = []
        {
            BaleAudioTapExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_audio_tap_abi_version"));
            api.armed = reinterpret_cast<decltype(api.armed)>(GetProcAddress(module, "bale_audio_tap_armed"));
            api.write = reinterpret_cast<decltype(api.write)>(GetProcAddress(module, "bale_audio_tap_write"));
            api.event = reinterpret_cast<decltype(api.event)>(GetProcAddress(module, "bale_audio_tap_event"));
            const char* reason = nullptr;
            if (!api.abiVersion || !api.armed || !api.write || !api.event)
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
                BaleAudioTapExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }

    // True when bale_gpu has the tap and the PRE point is armed.
    static bool Armed()
    {
        auto& api = Get();
        return api.Available() && api.armed(BALE_AUDIO_TAP_PRE) != 0;
    }

    static void Write(const float* pcm, uint32_t frames, uint32_t channels, uint32_t sampleRate, uint64_t channelMask, int64_t pts100ns, uint32_t streamIndex)
    {
        auto& api = Get();
        if (!api.Available()) return;
        Check(api.write(BALE_AUDIO_TAP_PRE, pcm, frames, channels, sampleRate, channelMask, pts100ns, streamIndex));
    }

    // Sends an event when the PRE point is armed.
    static void Event(uint32_t kind, int64_t pts100ns, int streamIndex)
    {
        if (!Armed()) return;
        Check(Get().event(BALE_AUDIO_TAP_PRE, kind, pts100ns, StreamId(streamIndex)));
    }

    // Converts packed PCM (as handed to Media Foundation) to interleaved float in scratch and writes it.
    // The source bytes are only read. Formats other than U8/S16/S32/FLT are skipped. Call only when
    // Armed(); scratch is the caller's (per provider, one thread at a time).
    static void WritePcm(const uint8_t* data, size_t length, AVSampleFormat format, int channels, int sampleRate,
        uint64_t channelMask, int64_t pts100ns, int streamIndex, std::vector<float>& scratch)
    {
        if (!data || channels <= 0 || sampleRate <= 0) return;
        int bytes = av_get_bytes_per_sample(format);
        if (bytes <= 0 || av_sample_fmt_is_planar(format)) return;
        size_t frameBytes = static_cast<size_t>(bytes) * static_cast<size_t>(channels);
        size_t frames = length / frameBytes;
        if (frames == 0 || frames > UINT32_MAX) return;
        size_t count = frames * static_cast<size_t>(channels);
        if (scratch.size() < count) scratch.resize(count);
        float* out = scratch.data();
        switch (format)
        {
        case AV_SAMPLE_FMT_U8:
            for (size_t i = 0; i < count; i++) out[i] = (static_cast<float>(data[i]) - 128.0f) / 128.0f;
            break;
        case AV_SAMPLE_FMT_S16:
            for (size_t i = 0; i < count; i++)
            {
                int16_t v;
                memcpy(&v, data + i * 2, 2);
                out[i] = static_cast<float>(v) / 32768.0f;
            }
            break;
        case AV_SAMPLE_FMT_S32:
            for (size_t i = 0; i < count; i++)
            {
                int32_t v;
                memcpy(&v, data + i * 4, 4);
                out[i] = static_cast<float>(static_cast<double>(v) / 2147483648.0);
            }
            break;
        case AV_SAMPLE_FMT_FLT:
            memcpy(out, data, count * sizeof(float));
            break;
        default:
            return;
        }
        Write(out, static_cast<uint32_t>(frames), static_cast<uint32_t>(channels), static_cast<uint32_t>(sampleRate),
            channelMask, pts100ns, StreamId(streamIndex));
    }

private:
    static uint32_t StreamId(int streamIndex)
    {
        return streamIndex < 0 ? BALE_AUDIO_TAP_STREAM_UNKNOWN : static_cast<uint32_t>(streamIndex);
    }

    // A capture that ended (full, disarmed between armed() and the call, or a new format, which the
    // tap logs itself) is normal; anything else is reported once.
    static void Check(int32_t result)
    {
        if (result != 0 && result != BALE_AUDIO_TAP_E_NOT_ARMED && result != BALE_AUDIO_TAP_E_FULL &&
            result != BALE_AUDIO_TAP_E_FORMAT)
            WarnOnce();
    }

    static void WarnOnce()
    {
        static std::atomic<bool> warned{ false };
        if (!warned.exchange(true))
            av_log(nullptr, AV_LOG_WARNING, "Bale audio tap: bale_gpu rejected a tap call; further failures not logged\n");
    }
};
