#pragma once
#include "pch.h"
#include "UncompressedAudioSampleProvider.h"
#include "BaleSkipSamples.h"
#include <cstddef>
#include <cstdint>

// Bale's FLAC decoder ABI 1 (bale_flac_*), see bale_flac.h. Keep it after pch.h.
#include "bale_flac.h"
static_assert(sizeof(BaleFlacBlock) == 32, "BaleFlacBlock must match ABI 1");

struct BaleFlacExports
{
    decltype(&bale_flac_abi_version) abiVersion = nullptr;
    decltype(&bale_flac_create) create = nullptr;
    decltype(&bale_flac_decode) decode = nullptr;
    decltype(&bale_flac_destroy) destroy = nullptr;
    // Fixed reason string when unavailable (for the open log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleFlacExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for every handle's lifetime.
        static const BaleFlacExports exports = []
        {
            BaleFlacExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_flac_abi_version"));
            api.create = reinterpret_cast<decltype(api.create)>(GetProcAddress(module, "bale_flac_create"));
            api.decode = reinterpret_cast<decltype(api.decode)>(GetProcAddress(module, "bale_flac_decode"));
            api.destroy = reinterpret_cast<decltype(api.destroy)>(GetProcAddress(module, "bale_flac_destroy"));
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
                BaleFlacExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }
};

// Decodes a FLAC stream with bale_flac_* instead of avcodec and hands the rest of the audio pipeline
// frames shaped like FFmpeg's flac output (the codec context's sample format: S16 or S32, interleaved
// or planar, samples left-justified), so the resampler, UniformPcm and format-change handling apply
// unchanged. One packet is one FLAC frame and frames decode independently, so there is no decoder
// state to flush. Owns the handle. The codec context stays open: the base class reads its format for
// the initial media type.
class BaleFlacAudioSampleProvider : public UncompressedAudioSampleProvider
{
public:
    BaleFlacAudioSampleProvider(
        std::shared_ptr<FFmpegReader> reader,
        AVFormatContext* avFormatCtx,
        AVCodecContext* avCodecCtx,
        winrt::FFmpegInteropX::MediaSourceConfig const& config,
        int streamIndex,
        const BaleFlacExports& exports,
        void* handle,
        uint32_t bitsPerSample)
        : UncompressedAudioSampleProvider(reader, avFormatCtx, avCodecCtx, config, streamIndex)
        , api(exports)
        , flacHandle(handle)
        , bitsPerSample(bitsPerSample)
    {
        // Match the format FFmpeg's decoder set at open; anything else falls back to its default.
        auto fmt = avCodecCtx->sample_fmt;
        bool wide = bitsPerSample > 16;
        if (wide && (fmt == AV_SAMPLE_FMT_S32 || fmt == AV_SAMPLE_FMT_S32P))
            outputFormat = fmt;
        else if (!wide && (fmt == AV_SAMPLE_FMT_S16 || fmt == AV_SAMPLE_FMT_S16P))
            outputFormat = fmt;
        else
            outputFormat = wide ? AV_SAMPLE_FMT_S32 : AV_SAMPLE_FMT_S16;
    }

    virtual ~BaleFlacAudioSampleProvider()
    {
        if (flacHandle)
        {
            api.destroy(flacHandle);
            flacHandle = nullptr;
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
            BaleFlacBlock block{};
            auto result = api.decode(flacHandle, avPacket->data, static_cast<size_t>(avPacket->size), &block);
            // GetNextPacket's pts falls back to the dts after a seek and to the previous packet's end,
            // as FFmpeg's decode path does.
            int64_t packetPts = pts;
            av_packet_free(&avPacket);

            if (result == BALE_FLAC_E_FORMAT)
            {
                if (!formatErrorLogged)
                {
                    formatErrorLogged = true;
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: FLAC frame differs from STREAMINFO (%d ch %u bit expected), dropped\n",
                        m_pAvCodecCtx->ch_layout.nb_channels, bitsPerSample);
                }
                result = BALE_FLAC_E_DATA;
            }
            if (result == BALE_FLAC_E_DATA)
            {
                if (dataErrors++ < 5)
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: FLAC frame failed to decode (bale_gpu), continuing\n");
                }
                continue;
            }
            if (result != BALE_FLAC_BLOCK)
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
    HRESULT FillFrame(AVFrame* frame, const BaleFlacBlock& block, int offset, int samples, int64_t packetPts)
    {
        if (!block.pcm || block.channels == 0 || block.samples == 0 || m_pAvCodecCtx->sample_rate <= 0)
        {
            return E_FAIL;
        }
        av_frame_unref(frame);
        int channels = static_cast<int>(block.channels);
        frame->format = outputFormat;
        frame->sample_rate = m_pAvCodecCtx->sample_rate;
        frame->nb_samples = samples;
        if (m_pAvCodecCtx->ch_layout.nb_channels != channels ||
            av_channel_layout_copy(&frame->ch_layout, &m_pAvCodecCtx->ch_layout) < 0)
        {
            av_channel_layout_uninit(&frame->ch_layout);
            av_channel_layout_default(&frame->ch_layout, channels);
        }
        if (av_frame_get_buffer(frame, 0) < 0)
        {
            return E_OUTOFMEMORY;
        }

        // The one copy: shift each right-justified sample to the top of the output word, as FFmpeg's
        // flac decoder does. The handle's buffer is only valid until the next call on it.
        const int32_t* src = block.pcm + static_cast<size_t>(offset) * channels;
        bool planar = av_sample_fmt_is_planar(outputFormat) != 0;
        if (outputFormat == AV_SAMPLE_FMT_S16 || outputFormat == AV_SAMPLE_FMT_S16P)
        {
            int shift = 16 - static_cast<int>(bitsPerSample);
            if (planar)
            {
                for (int c = 0; c < channels; c++)
                {
                    auto dst = reinterpret_cast<int16_t*>(frame->extended_data[c]);
                    for (int i = 0; i < samples; i++)
                        dst[i] = static_cast<int16_t>(src[i * channels + c] * (1 << shift));
                }
            }
            else
            {
                auto dst = reinterpret_cast<int16_t*>(frame->data[0]);
                size_t count = static_cast<size_t>(samples) * channels;
                for (size_t i = 0; i < count; i++)
                    dst[i] = static_cast<int16_t>(src[i] * (1 << shift));
            }
        }
        else
        {
            int shift = 32 - static_cast<int>(bitsPerSample);
            if (planar)
            {
                for (int c = 0; c < channels; c++)
                {
                    auto dst = reinterpret_cast<int32_t*>(frame->extended_data[c]);
                    for (int i = 0; i < samples; i++)
                        dst[i] = static_cast<int32_t>(static_cast<uint32_t>(src[i * channels + c]) << shift);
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

        // FLAC has no decoder delay: the frame starts at its packet's pts, or, as decode.c, later by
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

    const BaleFlacExports& api;
    void* flacHandle = nullptr;
    uint32_t bitsPerSample = 16;
    AVSampleFormat outputFormat = AV_SAMPLE_FMT_S16;
    bool formatErrorLogged = false;
    BaleSkipSamples skip;
    int64_t nextFramePts = 0;
    unsigned dataErrors = 0;
};
