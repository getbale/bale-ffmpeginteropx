#pragma once
#include "pch.h"
#include "UncompressedAudioSampleProvider.h"
#include "BaleSkipSamples.h"
#include <cstddef>
#include <cstdint>

// Bale's TrueHD decoder ABI 1 (bale_truehd_*), see bale_truehd.h. Keep it after pch.h.
#include "bale_truehd.h"
static_assert(sizeof(BaleTrueHdBlock) == 48, "BaleTrueHdBlock must match ABI 1");

struct BaleTrueHdExports
{
    decltype(&bale_truehd_abi_version) abiVersion = nullptr;
    decltype(&bale_truehd_create) create = nullptr;
    decltype(&bale_truehd_push) push = nullptr;
    decltype(&bale_truehd_pull) pull = nullptr;
    decltype(&bale_truehd_reset) reset = nullptr;
    decltype(&bale_truehd_destroy) destroy = nullptr;
    // Fixed reason string when unavailable (for the open log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleTrueHdExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for every handle's lifetime.
        static const BaleTrueHdExports exports = []
        {
            BaleTrueHdExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_truehd_abi_version"));
            api.create = reinterpret_cast<decltype(api.create)>(GetProcAddress(module, "bale_truehd_create"));
            api.push = reinterpret_cast<decltype(api.push)>(GetProcAddress(module, "bale_truehd_push"));
            api.pull = reinterpret_cast<decltype(api.pull)>(GetProcAddress(module, "bale_truehd_pull"));
            api.reset = reinterpret_cast<decltype(api.reset)>(GetProcAddress(module, "bale_truehd_reset"));
            api.destroy = reinterpret_cast<decltype(api.destroy)>(GetProcAddress(module, "bale_truehd_destroy"));
            const char* reason = nullptr;
            if (!api.abiVersion || !api.create || !api.push || !api.pull || !api.reset || !api.destroy)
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
                BaleTrueHdExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }
};

// Decodes a TrueHD stream with bale_truehd_* instead of avcodec and hands the rest of the audio
// pipeline frames shaped like FFmpeg's truehd output (S32 interleaved, native channel order, mask
// layout), so the resampler, UniformPcm and format-change handling apply unchanged. Owns the handle.
// The codec context stays open: the base class reads its format for the initial media type.
class BaleTrueHdAudioSampleProvider : public UncompressedAudioSampleProvider
{
public:
    BaleTrueHdAudioSampleProvider(
        std::shared_ptr<FFmpegReader> reader,
        AVFormatContext* avFormatCtx,
        AVCodecContext* avCodecCtx,
        winrt::FFmpegInteropX::MediaSourceConfig const& config,
        int streamIndex,
        const BaleTrueHdExports& exports,
        void* handle)
        : UncompressedAudioSampleProvider(reader, avFormatCtx, avCodecCtx, config, streamIndex)
        , api(exports)
        , trueHdHandle(handle)
    {
    }

    virtual ~BaleTrueHdAudioSampleProvider()
    {
        if (trueHdHandle)
        {
            api.destroy(trueHdHandle);
            trueHdHandle = nullptr;
        }
    }

    HRESULT GetFrameFromFFmpegDecoder(AVFrame** avFrame, int64_t& framePts, int64_t& frameDuration, int64_t& firstPacketPos) override
    {
        HRESULT hr = S_OK;
        while (SUCCEEDED(hr))
        {
            BaleTrueHdBlock block{};
            auto result = needInput ? BALE_TRUEHD_NEED_INPUT : api.pull(trueHdHandle, &block);
            if (result == BALE_TRUEHD_NEED_INPUT)
            {
                needInput = true;
                hr = FeedPacketToDecoder(firstPacketPos);
                if (hr == S_FALSE)
                {
                    DebugMessage(L"End of stream reached. No more samples in decoder.\n");
                    break;
                }
                continue;
            }
            if (result == BALE_TRUEHD_E_DATA)
            {
                if (dataErrors++ < 5)
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: TrueHD access unit failed to decode (bale_gpu), continuing\n");
                }
                continue;
            }
            if (result == BALE_TRUEHD_E_LAYOUT)
            {
                // The block holds the first unit in the new layout; CreateBufferFromFrame's format
                // check updates the media type and rebuilds the resampler.
                av_log(nullptr, AV_LOG_INFO, "Bale audio: TrueHD layout changed to %u ch %u Hz\n", block.channels, block.sample_rate);
                result = BALE_TRUEHD_BLOCK;
            }
            if (result != BALE_TRUEHD_BLOCK)
            {
                DebugMessage(L"Failed to get a frame from the decoder\n");
                hr = E_FAIL;
                break;
            }
            // Start padding from AV_PKT_DATA_SKIP_SAMPLES (an MP4 edit list that starts inside a unit)
            // is trimmed as libavcodec does. End padding is not: blocks are pulled apart from the
            // packets they came from, so a packet's last block is not known.
            int64_t keepOffset = 0;
            int64_t keepCount = 0;
            bool keep = skip.Trim(block.samples, keepOffset, keepCount, false);
            hr = FillFrame(*avFrame, block, static_cast<int>(keepOffset), static_cast<int>(keepCount), keep);
            if (hr == S_FALSE)
            {
                hr = S_OK;
                continue;
            }
            if (SUCCEEDED(hr))
            {
                framePts = (*avFrame)->pts;
                frameDuration = (*avFrame)->duration;
            }
            break;
        }
        return hr;
    }

    HRESULT FeedPacketToDecoder(int64_t& firstPacketPos) override
    {
        AVPacket* avPacket = NULL;
        LONGLONG pts = 0;
        LONGLONG dur = 0;

        HRESULT hr = GetNextPacket(&avPacket, pts, dur);
        if (hr == S_OK)
        {
            if (!firstPacketPos)
                firstPacketPos = avPacket->pos;
            skip.OnPacket(avPacket);
            auto pushResult = api.push(trueHdHandle, avPacket->data, static_cast<size_t>(avPacket->size));
            if (pushResult == BALE_TRUEHD_E_DATA)
            {
                // The decoder failed internally and rebuilt itself without this packet: drop it,
                // rebase the timeline on a later packet and keep feeding.
                if (dataErrors++ < 5)
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: TrueHD decoder reset after an internal failure (bale_gpu), continuing\n");
                }
                hasTimeline = false;
            }
            else if (pushResult != 0)
            {
                DebugMessage(L"Decoder failed on the sample.\n");
                hr = E_FAIL;
            }
            else
            {
                needInput = false;
                // Rebase the timeline on this packet unless units of earlier packets may still be
                // pending output (no block since the last rebase): then skipped_units counts from there.
                if (!hasTimeline || blockSinceRebase)
                {
                    timelinePts = pts;
                    timelineSamples = 0;
                    timelineRate = 0;
                    hasTimeline = true;
                    blockSinceRebase = false;
                }
            }
        }
        av_packet_free(&avPacket);
        return hr;
    }

    void Flush(bool flushBuffers) override
    {
        UncompressedAudioSampleProvider::Flush(flushBuffers);
        api.reset(trueHdHandle);
        needInput = true;
        hasTimeline = false;
        skip.Reset();
    }

private:
    // Places the block on the timeline and fills the frame with samples [offset, offset + samples).
    // S_FALSE when keep is false: the block is trimmed whole and only moves the timeline.
    HRESULT FillFrame(AVFrame* frame, const BaleTrueHdBlock& block, int offset, int samples, bool keep)
    {
        if (!block.pcm || block.channels == 0 || block.samples == 0 || block.sample_rate == 0)
        {
            return E_FAIL;
        }
        if (!keep)
        {
            PlaceOnTimeline(block);
            timelineSamples += block.samples;
            return S_FALSE;
        }
        av_frame_unref(frame);
        frame->format = AV_SAMPLE_FMT_S32;
        frame->sample_rate = static_cast<int>(block.sample_rate);
        frame->nb_samples = samples;
        if (av_channel_layout_from_mask(&frame->ch_layout, block.channel_mask) < 0 ||
            frame->ch_layout.nb_channels != static_cast<int>(block.channels))
        {
            av_channel_layout_uninit(&frame->ch_layout);
            av_channel_layout_default(&frame->ch_layout, static_cast<int>(block.channels));
        }
        if (av_frame_get_buffer(frame, 0) < 0)
        {
            return E_OUTOFMEMORY;
        }
        // The one copy: the handle's buffer is only valid until the next call on it.
        memcpy(frame->data[0], block.pcm + static_cast<size_t>(offset) * block.channels,
            static_cast<size_t>(samples) * block.channels * sizeof(int32_t));

        PlaceOnTimeline(block);
        AVRational sampleBase{ 1, static_cast<int>(block.sample_rate) };
        auto timeBase = m_pAvStream->time_base;
        // As decode.c: a frame trimmed at its start moves later by the trimmed samples.
        frame->pts = hasTimeline ? timelinePts + av_rescale_q(timelineSamples + offset, sampleBase, timeBase) : AV_NOPTS_VALUE;
        frame->best_effort_timestamp = frame->pts;
        frame->duration = av_rescale_q(samples, sampleBase, timeBase);
        timelineSamples += block.samples;
        if (frame->pts == AV_NOPTS_VALUE)
        {
            frame->pts = frame->best_effort_timestamp = nextFramePts;
        }
        nextFramePts = frame->pts + frame->duration;
        return S_OK;
    }

    // Place the block on the packet timeline: skipped units first, then the samples so far.
    void PlaceOnTimeline(const BaleTrueHdBlock& block)
    {
        if (timelineRate != block.sample_rate && timelineRate != 0)
        {
            // Rate change mid-packet: carry the elapsed time over to the new rate.
            timelineSamples = av_rescale(timelineSamples, block.sample_rate, timelineRate);
        }
        timelineRate = block.sample_rate;
        timelineSamples += static_cast<int64_t>(block.skipped_units) * block.samples_per_unit;
        blockSinceRebase = true;
    }

    const BaleTrueHdExports& api;
    void* trueHdHandle = nullptr;
    bool needInput = true;
    bool hasTimeline = false;
    bool blockSinceRebase = false;
    int64_t timelinePts = 0;
    int64_t timelineSamples = 0;
    uint32_t timelineRate = 0;
    BaleSkipSamples skip;
    int64_t nextFramePts = 0;
    unsigned dataErrors = 0;
};
