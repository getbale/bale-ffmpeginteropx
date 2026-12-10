#pragma once
#include "pch.h"
#include "UncompressedAudioSampleProvider.h"
#include "BaleSkipSamples.h"
#include <cstddef>
#include <cstdint>
#include <cstring>

// Bale's ALAC decoder ABI 1 (bale_alac_*), see bale_alac.h. Keep it after pch.h.
#include "bale_alac.h"
static_assert(sizeof(BaleAlacBlock) == 40, "BaleAlacBlock must match ABI 1");

struct BaleAlacExports
{
    decltype(&bale_alac_abi_version) abiVersion = nullptr;
    decltype(&bale_alac_create) create = nullptr;
    decltype(&bale_alac_decode) decode = nullptr;
    decltype(&bale_alac_destroy) destroy = nullptr;
    // Fixed reason string when unavailable (for the open log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleAlacExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for every handle's lifetime.
        static const BaleAlacExports exports = []
        {
            BaleAlacExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_alac_abi_version"));
            api.create = reinterpret_cast<decltype(api.create)>(GetProcAddress(module, "bale_alac_create"));
            api.decode = reinterpret_cast<decltype(api.decode)>(GetProcAddress(module, "bale_alac_decode"));
            api.destroy = reinterpret_cast<decltype(api.destroy)>(GetProcAddress(module, "bale_alac_destroy"));
            const char* reason = nullptr;
            if (!api.abiVersion || !api.create || !api.decode || !api.destroy)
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
                BaleAlacExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }

    // Finds the 24-byte ALACSpecificConfig in the codec extradata, as FFmpeg's alac decoder accepts it:
    // the 36-byte 'alac' atom FFmpeg's demuxers hand over (12-byte size/tag/version-flags header first),
    // a bare config (alone or followed by a 'chan' atom), or a config after a 4-byte version/flags field.
    // Bounds-checked; the value checks are bale_alac_create's.
    static bool FindConfig(const uint8_t* extradata, int extradataSize, const uint8_t*& config)
    {
        config = nullptr;
        if (!extradata || extradataSize < BALE_ALAC_CONFIG_SIZE)
        {
            return false;
        }
        size_t size = static_cast<size_t>(extradataSize);
        if (size >= 12 + BALE_ALAC_CONFIG_SIZE && memcmp(extradata + 4, "alac", 4) == 0)
        {
            config = extradata + 12;
        }
        else if (size == BALE_ALAC_CONFIG_SIZE ||
            (size >= BALE_ALAC_CONFIG_SIZE + 8 && memcmp(extradata + BALE_ALAC_CONFIG_SIZE + 4, "chan", 4) == 0))
        {
            config = extradata;
        }
        else if (size == 4 + BALE_ALAC_CONFIG_SIZE)
        {
            config = extradata + 4;
        }
        return config != nullptr;
    }
};

// Decodes an ALAC stream with bale_alac_* instead of avcodec and hands the rest of the audio pipeline
// frames shaped like FFmpeg's alac output (the codec context's sample format: S16P for 16-bit, S32P with
// samples left-justified for 20/24/32-bit; packed S16/S32 are matched too), so the resampler, UniformPcm
// and format-change handling apply unchanged. One packet is one ALAC frame and frames decode
// independently, so there is no decoder state to flush. Owns the handle. The codec context stays open:
// the base class reads its format for the initial media type.
class BaleAlacAudioSampleProvider : public UncompressedAudioSampleProvider
{
public:
    BaleAlacAudioSampleProvider(
        std::shared_ptr<FFmpegReader> reader,
        AVFormatContext* avFormatCtx,
        AVCodecContext* avCodecCtx,
        winrt::FFmpegInteropX::MediaSourceConfig const& config,
        int streamIndex,
        const BaleAlacExports& exports,
        void* handle)
        : UncompressedAudioSampleProvider(reader, avFormatCtx, avCodecCtx, config, streamIndex)
        , api(exports)
        , alacHandle(handle)
    {
        // Match the format FFmpeg's decoder set at open; anything else falls back to its default.
        auto fmt = avCodecCtx->sample_fmt;
        if (fmt == AV_SAMPLE_FMT_S16 || fmt == AV_SAMPLE_FMT_S16P || fmt == AV_SAMPLE_FMT_S32 || fmt == AV_SAMPLE_FMT_S32P)
            outputFormat = fmt;
        else
            outputFormat = avCodecCtx->bits_per_raw_sample > 16 ? AV_SAMPLE_FMT_S32P : AV_SAMPLE_FMT_S16P;
    }

    virtual ~BaleAlacAudioSampleProvider()
    {
        if (alacHandle)
        {
            api.destroy(alacHandle);
            alacHandle = nullptr;
        }
    }

    HRESULT GetFrameFromFFmpegDecoder(AVFrame** avFrame, int64_t& framePts, int64_t& frameDuration, int64_t& firstPacketPos) override
    {
        HRESULT hr = S_OK;
        while (SUCCEEDED(hr))
        {
            AVPacket* avPacket = NULL;
            LONGLONG pts = 0;
            LONGLONG dur = 0;
            hr = GetNextPacket(&avPacket, pts, dur);
            if (hr == S_FALSE)
            {
                DebugMessage(L"End of stream reached. No more samples in decoder.\n");
                av_packet_free(&avPacket);
                break;
            }
            if (FAILED(hr))
            {
                av_packet_free(&avPacket);
                break;
            }
            if (!firstPacketPos)
                firstPacketPos = avPacket->pos;

            skip.OnPacket(avPacket);
            BaleAlacBlock block{};
            auto result = api.decode(alacHandle, avPacket->data, static_cast<size_t>(avPacket->size), &block);
            // GetNextPacket's pts falls back to the dts after a seek and to the previous packet's end,
            // as FFmpeg's decode path does.
            int64_t packetPts = pts;
            av_packet_free(&avPacket);

            if (result == BALE_ALAC_E_DATA)
            {
                if (dataErrors++ < 5)
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: ALAC frame failed to decode (bale_gpu), continuing\n");
                }
                continue;
            }
            if (result != BALE_ALAC_BLOCK)
            {
                DebugMessage(L"Failed to get a frame from the decoder\n");
                hr = E_FAIL;
                break;
            }
            int64_t keepOffset = 0;
            int64_t keepCount = 0;
            if (!skip.Trim(block.samples, keepOffset, keepCount))
            {
                continue;
            }
            hr = FillFrame(*avFrame, block, static_cast<int>(keepOffset), static_cast<int>(keepCount), packetPts);
            if (SUCCEEDED(hr))
            {
                framePts = (*avFrame)->pts;
                frameDuration = (*avFrame)->duration;
            }
            break;
        }
        return hr;
    }

    void Flush(bool flushBuffers) override
    {
        UncompressedAudioSampleProvider::Flush(flushBuffers);
        skip.Reset();
    }

private:
    HRESULT FillFrame(AVFrame* frame, const BaleAlacBlock& block, int offset, int samples, int64_t packetPts)
    {
        if (!block.pcm || block.channels == 0 || block.channels > 8 || block.samples == 0 ||
            block.bits_per_sample == 0 || block.bits_per_sample > 32)
        {
            return E_FAIL;
        }
        int channels = static_cast<int>(block.channels);
        if (m_pAvCodecCtx->ch_layout.nb_channels != channels || m_pAvCodecCtx->sample_rate <= 0 ||
            static_cast<uint32_t>(m_pAvCodecCtx->sample_rate) != block.sample_rate)
        {
            return E_FAIL;
        }
        av_frame_unref(frame);
        frame->format = outputFormat;
        frame->sample_rate = m_pAvCodecCtx->sample_rate;
        frame->nb_samples = samples;
        if (av_channel_layout_from_mask(&frame->ch_layout, block.channel_mask) < 0 ||
            frame->ch_layout.nb_channels != channels)
        {
            av_channel_layout_uninit(&frame->ch_layout);
            return E_FAIL;
        }
        if (av_frame_get_buffer(frame, 0) < 0)
        {
            return E_OUTOFMEMORY;
        }

        // The one copy: de-interleave (for planar output) and, for 32-bit output, shift each
        // right-justified sample to the top of the word as FFmpeg's alac decoder does (on uint32, so
        // the shift is defined for negative values). The handle's buffer is only valid until the next call.
        const int32_t* src = block.pcm + static_cast<size_t>(offset) * channels;
        bool planar = av_sample_fmt_is_planar(outputFormat) != 0;
        if (outputFormat == AV_SAMPLE_FMT_S16 || outputFormat == AV_SAMPLE_FMT_S16P)
        {
            if (block.bits_per_sample != 16)
            {
                return E_FAIL;
            }
            if (planar)
            {
                for (int c = 0; c < channels; c++)
                {
                    auto dst = reinterpret_cast<int16_t*>(frame->extended_data[c]);
                    for (int i = 0; i < samples; i++)
                        dst[i] = static_cast<int16_t>(src[static_cast<size_t>(i) * channels + c]);
                }
            }
            else
            {
                auto dst = reinterpret_cast<int16_t*>(frame->data[0]);
                size_t count = static_cast<size_t>(samples) * channels;
                for (size_t i = 0; i < count; i++)
                    dst[i] = static_cast<int16_t>(src[i]);
            }
        }
        else
        {
            int shift = 32 - static_cast<int>(block.bits_per_sample);
            if (planar)
            {
                for (int c = 0; c < channels; c++)
                {
                    auto dst = reinterpret_cast<int32_t*>(frame->extended_data[c]);
                    for (int i = 0; i < samples; i++)
                        dst[i] = static_cast<int32_t>(static_cast<uint32_t>(src[static_cast<size_t>(i) * channels + c]) << shift);
                }
            }
            else
            {
                auto dst = reinterpret_cast<int32_t*>(frame->data[0]);
                size_t count = static_cast<size_t>(samples) * channels;
                for (size_t i = 0; i < count; i++)
                    dst[i] = static_cast<int32_t>(static_cast<uint32_t>(src[i]) << shift);
            }
        }

        // ALAC has no decoder delay: the frame starts at its packet's pts, or, as decode.c, later by
        // the samples trimmed at its start.
        AVRational sampleBase{ 1, m_pAvCodecCtx->sample_rate };
        frame->pts = packetPts != AV_NOPTS_VALUE ? packetPts : nextFramePts;
        if (offset > 0)
            frame->pts += av_rescale_q(offset, sampleBase, m_pAvStream->time_base);
        frame->best_effort_timestamp = frame->pts;
        frame->duration = av_rescale_q(samples, sampleBase, m_pAvStream->time_base);
        nextFramePts = frame->pts + frame->duration;
        return S_OK;
    }

    const BaleAlacExports& api;
    void* alacHandle = nullptr;
    AVSampleFormat outputFormat = AV_SAMPLE_FMT_S16P;
    BaleSkipSamples skip;
    int64_t nextFramePts = 0;
    unsigned dataErrors = 0;
};
