#pragma once
#include "pch.h"
#include "UncompressedAudioSampleProvider.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

// Bale's Opus decoder ABI 1 (bale_opus_*), see bale_opus.h. Keep it after pch.h.
#include "bale_opus.h"
static_assert(sizeof(BaleOpusHead) == 40, "BaleOpusHead must match ABI 1");
static_assert(sizeof(BaleOpusBlock) == 32, "BaleOpusBlock must match ABI 1");

struct BaleOpusExports
{
    decltype(&bale_opus_abi_version) abiVersion = nullptr;
    decltype(&bale_opus_create) create = nullptr;
    decltype(&bale_opus_decode) decode = nullptr;
    decltype(&bale_opus_reset) reset = nullptr;
    decltype(&bale_opus_destroy) destroy = nullptr;
    // Fixed reason string when unavailable (for the open log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleOpusExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for every handle's lifetime.
        static const BaleOpusExports exports = []
        {
            BaleOpusExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_opus_abi_version"));
            api.create = reinterpret_cast<decltype(api.create)>(GetProcAddress(module, "bale_opus_create"));
            api.decode = reinterpret_cast<decltype(api.decode)>(GetProcAddress(module, "bale_opus_decode"));
            api.reset = reinterpret_cast<decltype(api.reset)>(GetProcAddress(module, "bale_opus_reset"));
            api.destroy = reinterpret_cast<decltype(api.destroy)>(GetProcAddress(module, "bale_opus_destroy"));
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
                BaleOpusExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }

    // Parses an OpusHead (RFC 7845 section 5.1) from the codec extradata. False when it is missing or
    // malformed; the caller then keeps FFmpeg's decoder. Pre-skip is not passed: it reaches the
    // provider as AV_PKT_DATA_SKIP_SAMPLES side data, as it reaches libavcodec.
    static bool ParseHead(const uint8_t* data, int size, BaleOpusHead& head)
    {
        head = BaleOpusHead{};
        if (!data || size < 19 || memcmp(data, "OpusHead", 8) != 0)
            return false;
        if ((data[8] & 0xF0) != 0) // major version must be 0
            return false;
        uint32_t channels = data[9];
        if (channels < 1 || channels > 8)
            return false;
        head.channels = channels;
        head.output_gain = static_cast<int16_t>(static_cast<uint16_t>(data[16] | (data[17] << 8)));
        head.mapping_family = data[18];
        if (head.mapping_family == 0)
        {
            if (channels > 2)
                return false;
            if (size >= 21 + static_cast<int>(channels))
            {
                head.stream_count = data[19];
                head.coupled_count = data[20];
                for (uint32_t c = 0; c < channels; c++)
                    head.mapping[c] = data[21 + c];
            }
            else
            {
                head.stream_count = 1;
                head.coupled_count = channels - 1;
                head.mapping[0] = 0;
                head.mapping[1] = 1;
            }
            return true;
        }
        if (size < 21 + static_cast<int>(channels))
            return false;
        head.stream_count = data[19];
        head.coupled_count = data[20];
        if (head.stream_count == 0 || head.coupled_count > head.stream_count)
            return false;
        for (uint32_t c = 0; c < channels; c++)
            head.mapping[c] = data[21 + c];
        return true;
    }
};

// Decodes an Opus stream with bale_opus_* instead of avcodec and hands the rest of the audio pipeline
// frames shaped like FFmpeg's decoder output (the codec context's sample format: FLTP from FFmpeg's
// opus decoder, FLT or S16 from libopus), 48 kHz, so the resampler, UniformPcm and bale_swr apply
// unchanged. Pre-skip and end padding are trimmed from AV_PKT_DATA_SKIP_SAMPLES side data exactly as
// libavcodec's decode.c does for the FFmpeg path. Owns the handle; Flush resets decoder state.
class BaleOpusAudioSampleProvider : public UncompressedAudioSampleProvider
{
public:
    BaleOpusAudioSampleProvider(
        std::shared_ptr<FFmpegReader> reader,
        AVFormatContext* avFormatCtx,
        AVCodecContext* avCodecCtx,
        winrt::FFmpegInteropX::MediaSourceConfig const& config,
        int streamIndex,
        const BaleOpusExports& exports,
        void* handle)
        : UncompressedAudioSampleProvider(reader, avFormatCtx, avCodecCtx, config, streamIndex)
        , api(exports)
        , opusHandle(handle)
    {
        auto fmt = avCodecCtx->sample_fmt;
        outputFormat = (fmt == AV_SAMPLE_FMT_FLT || fmt == AV_SAMPLE_FMT_S16) ? fmt : AV_SAMPLE_FMT_FLTP;
    }

    virtual ~BaleOpusAudioSampleProvider()
    {
        if (opusHandle)
        {
            api.destroy(opusHandle);
            opusHandle = nullptr;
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

            // As decode.c: side data replaces the pending start skip; end padding applies to this
            // packet only.
            uint32_t discardPadding = 0;
            size_t sideSize = 0;
            const uint8_t* side = av_packet_get_side_data(avPacket, AV_PKT_DATA_SKIP_SAMPLES, &sideSize);
            if (side && sideSize >= 10)
            {
                pendingSkip = static_cast<int64_t>(std::max<int32_t>(0, static_cast<int32_t>(ReadLe32(side))));
                discardPadding = ReadLe32(side + 4);
            }

            BaleOpusBlock block{};
            auto result = api.decode(opusHandle, avPacket->data, static_cast<size_t>(avPacket->size), &block);
            int64_t packetPts = pts;
            av_packet_free(&avPacket);

            if (result == BALE_OPUS_E_DATA)
            {
                if (dataErrors++ < 5)
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: Opus packet failed to decode (bale_gpu), continuing\n");
                }
                continue;
            }
            if (result != BALE_OPUS_BLOCK)
            {
                DebugMessage(L"Failed to get a frame from the decoder\n");
                hr = E_FAIL;
                break;
            }

            int64_t samples = block.samples;
            int64_t skipStart = 0;
            if (pendingSkip > 0)
            {
                if (pendingSkip >= samples)
                {
                    pendingSkip -= samples;
                    continue;
                }
                skipStart = pendingSkip;
                pendingSkip = 0;
            }
            int64_t skipEnd = 0;
            if (discardPadding > 0 && discardPadding <= static_cast<uint64_t>(samples - skipStart))
            {
                skipEnd = discardPadding;
            }
            if (samples - skipStart - skipEnd <= 0)
            {
                continue;
            }

            hr = FillFrame(*avFrame, block, static_cast<int>(skipStart), static_cast<int>(samples - skipStart - skipEnd), packetPts);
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
        api.reset(opusHandle);
        pendingSkip = 0;
    }

private:
    static uint32_t ReadLe32(const uint8_t* p)
    {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
            (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }

    HRESULT FillFrame(AVFrame* frame, const BaleOpusBlock& block, int offset, int samples, int64_t packetPts)
    {
        if (!block.pcm || block.channels == 0 || samples <= 0)
        {
            return E_FAIL;
        }
        int channels = static_cast<int>(block.channels);
        if (m_pAvCodecCtx->ch_layout.nb_channels != channels)
        {
            return E_FAIL;
        }
        av_frame_unref(frame);
        frame->format = outputFormat;
        frame->sample_rate = 48000;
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

        // The one copy, in the decoder's format. The handle's buffer is only valid until the next call.
        const float* src = block.pcm + static_cast<size_t>(offset) * channels;
        size_t count = static_cast<size_t>(samples) * channels;
        if (outputFormat == AV_SAMPLE_FMT_FLT)
        {
            memcpy(frame->data[0], src, count * sizeof(float));
        }
        else if (outputFormat == AV_SAMPLE_FMT_S16)
        {
            auto dst = reinterpret_cast<int16_t*>(frame->data[0]);
            for (size_t i = 0; i < count; i++)
            {
                long v = lrintf(src[i] * 32768.0f);
                dst[i] = static_cast<int16_t>(std::clamp(v, -32768L, 32767L));
            }
        }
        else
        {
            for (int c = 0; c < channels; c++)
            {
                auto dst = reinterpret_cast<float*>(frame->extended_data[c]);
                for (int i = 0; i < samples; i++)
                    dst[i] = src[static_cast<size_t>(i) * channels + c];
            }
        }

        // As decode.c: a frame trimmed at its start moves later by the trimmed samples.
        AVRational sampleBase{ 1, 48000 };
        int64_t pts = packetPts != AV_NOPTS_VALUE ? packetPts : nextFramePts;
        if (offset > 0)
            pts += av_rescale_q(offset, sampleBase, m_pAvStream->time_base);
        frame->pts = pts;
        frame->best_effort_timestamp = pts;
        frame->duration = av_rescale_q(samples, sampleBase, m_pAvStream->time_base);
        nextFramePts = pts + frame->duration;
        return S_OK;
    }

    const BaleOpusExports& api;
    void* opusHandle = nullptr;
    AVSampleFormat outputFormat = AV_SAMPLE_FMT_FLTP;
    int64_t pendingSkip = 0;
    int64_t nextFramePts = 0;
    unsigned dataErrors = 0;
};
