#pragma once
#include "pch.h"
#include "UncompressedAudioSampleProvider.h"
#include "BaleSkipSamples.h"
#include <cstddef>
#include <cstdint>
#include <cstring>

// Bale's PCM/LPCM decoder ABI 1 (bale_pcm_*), see bale_pcm.h. Keep it after pch.h.
#include "bale_pcm.h"
static_assert(sizeof(BalePcmBlock) == 48, "BalePcmBlock must match ABI 1");

struct BalePcmExports
{
    decltype(&bale_pcm_abi_version) abiVersion = nullptr;
    decltype(&bale_pcm_create) create = nullptr;
    decltype(&bale_pcm_decode) decode = nullptr;
    decltype(&bale_pcm_reset) reset = nullptr;
    decltype(&bale_pcm_destroy) destroy = nullptr;
    // Fixed reason string when unavailable (for the open log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BalePcmExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for every handle's lifetime.
        static const BalePcmExports exports = []
        {
            BalePcmExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_pcm_abi_version"));
            api.create = reinterpret_cast<decltype(api.create)>(GetProcAddress(module, "bale_pcm_create"));
            api.decode = reinterpret_cast<decltype(api.decode)>(GetProcAddress(module, "bale_pcm_decode"));
            api.reset = reinterpret_cast<decltype(api.reset)>(GetProcAddress(module, "bale_pcm_reset"));
            api.destroy = reinterpret_cast<decltype(api.destroy)>(GetProcAddress(module, "bale_pcm_destroy"));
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
                BalePcmExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }

    // The create codec id for an FFmpeg codec id; 0 for codecs bale_pcm does not handle.
    static uint32_t CodecFor(AVCodecID codecId)
    {
        switch (codecId)
        {
        case AV_CODEC_ID_PCM_U8: return BALE_PCM_CODEC_U8;
        case AV_CODEC_ID_PCM_S8: return BALE_PCM_CODEC_S8;
        case AV_CODEC_ID_PCM_S16LE: return BALE_PCM_CODEC_S16LE;
        case AV_CODEC_ID_PCM_S16BE: return BALE_PCM_CODEC_S16BE;
        case AV_CODEC_ID_PCM_S24LE: return BALE_PCM_CODEC_S24LE;
        case AV_CODEC_ID_PCM_S24BE: return BALE_PCM_CODEC_S24BE;
        case AV_CODEC_ID_PCM_S32LE: return BALE_PCM_CODEC_S32LE;
        case AV_CODEC_ID_PCM_S32BE: return BALE_PCM_CODEC_S32BE;
        case AV_CODEC_ID_PCM_F32LE: return BALE_PCM_CODEC_F32LE;
        case AV_CODEC_ID_PCM_F32BE: return BALE_PCM_CODEC_F32BE;
        case AV_CODEC_ID_PCM_F64LE: return BALE_PCM_CODEC_F64LE;
        case AV_CODEC_ID_PCM_F64BE: return BALE_PCM_CODEC_F64BE;
        case AV_CODEC_ID_PCM_BLURAY: return BALE_PCM_CODEC_BLURAY;
        case AV_CODEC_ID_PCM_DVD: return BALE_PCM_CODEC_DVD;
        default: return 0;
        }
    }

    // Blu-ray and DVD LPCM take rate and layout from each packet's header.
    static bool IsDiscCodec(uint32_t codec)
    {
        return codec == BALE_PCM_CODEC_BLURAY || codec == BALE_PCM_CODEC_DVD;
    }

    // Opens a handle for the codec context. Container PCM passes the context's channel count, and its
    // mask only when the layout is native order with exactly that many channels (else 0, unspecified);
    // Blu-ray/DVD pass 0/0. Null (with a fixed reason) when FFmpeg should decode.
    void* Open(const AVCodecContext* ctx, const char*& reason) const
    {
        reason = nullptr;
        if (!Available())
        {
            reason = unavailableReason;
            return nullptr;
        }
        uint32_t codec = CodecFor(ctx->codec_id);
        if (codec == 0)
        {
            reason = "codec";
            return nullptr;
        }
        uint32_t channels = 0;
        uint64_t mask = 0;
        if (!IsDiscCodec(codec))
        {
            int count = ctx->ch_layout.nb_channels;
            if (count < 1 || count > BALE_PCM_MAX_CHANNELS)
            {
                reason = "channel count";
                return nullptr;
            }
            channels = static_cast<uint32_t>(count);
            if (ctx->ch_layout.order == AV_CHANNEL_ORDER_NATIVE &&
                av_popcount64(ctx->ch_layout.u.mask) == count)
            {
                mask = ctx->ch_layout.u.mask;
            }
        }
        void* handle = create(codec, channels, mask);
        if (!handle)
            reason = "create failed";
        return handle;
    }
};

// Unpacks PCM/LPCM with bale_pcm_* instead of avcodec's pcm_* decoders and hands the rest of the audio
// pipeline frames shaped like FFmpeg's output (interleaved U8/S16/S32/FLT/DBL, the same layout), so the
// resampler, UniformPcm and bale_swr apply unchanged. One packet gives at most one block. The codec
// context stays open: the base class reads its format for the initial media type. Blu-ray/DVD blocks
// carry their own rate and layout; a FORMAT_CHANGED block flows through CreateBufferFromFrame's format
// check, which updates the media type and rebuilds the resampler (as TrueHD's E_LAYOUT). Owns the handle.
class BalePcmAudioSampleProvider : public UncompressedAudioSampleProvider
{
public:
    BalePcmAudioSampleProvider(
        std::shared_ptr<FFmpegReader> reader,
        AVFormatContext* avFormatCtx,
        AVCodecContext* avCodecCtx,
        winrt::FFmpegInteropX::MediaSourceConfig const& config,
        int streamIndex,
        const BalePcmExports& exports,
        void* handle)
        : UncompressedAudioSampleProvider(reader, avFormatCtx, avCodecCtx, config, streamIndex)
        , api(exports)
        , pcmHandle(handle)
    {
    }

    virtual ~BalePcmAudioSampleProvider()
    {
        if (pcmHandle)
        {
            api.destroy(pcmHandle);
            pcmHandle = nullptr;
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
            BalePcmBlock block{};
            int32_t result = BALE_PCM_E_ARG;
            if (avPacket->data && avPacket->size > 0)
                result = api.decode(pcmHandle, avPacket->data, static_cast<size_t>(avPacket->size), &block);
            av_packet_free(&avPacket);

            if (result == BALE_PCM_NO_OUTPUT)
            {
                continue;
            }
            if (result == BALE_PCM_E_DATA || result == BALE_PCM_E_ARG)
            {
                if (dataErrors++ < 5)
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: PCM packet failed to decode (bale_gpu), dropped\n");
                }
                continue;
            }
            if (result == BALE_PCM_E_FORMAT)
            {
                if (formatErrors++ < 5)
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: PCM packet header format not supported (bale_gpu), dropped\n");
                }
                continue;
            }
            if (result == BALE_PCM_FORMAT_CHANGED)
            {
                // Also the first Blu-ray/DVD block. It is consumed like a BLOCK: CreateBufferFromFrame's
                // format check updates the media type and resampler when it differs from the current one.
                av_log(nullptr, AV_LOG_INFO, "Bale audio: PCM format %u ch %u Hz %u bit\n", block.channels, block.sample_rate,
                    block.bits_per_raw_sample);
                result = BALE_PCM_BLOCK;
            }
            if (result != BALE_PCM_BLOCK)
            {
                DebugMessage(L"Failed to get a frame from the decoder\n");
                hr = E_FAIL;
                break;
            }
            int64_t keepOffset = 0;
            int64_t keepCount = 0;
            if (!skip.Trim(block.frames, keepOffset, keepCount))
            {
                continue;
            }
            hr = FillFrame(*avFrame, block, static_cast<int>(keepOffset), static_cast<int>(keepCount), pts);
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
        api.reset(pcmHandle);
        skip.Reset();
    }

private:
    HRESULT FillFrame(AVFrame* frame, const BalePcmBlock& block, int offset, int samples, int64_t packetPts)
    {
        AVSampleFormat format;
        int bytesPerSample;
        switch (block.format)
        {
        case BALE_PCM_FORMAT_U8: format = AV_SAMPLE_FMT_U8; bytesPerSample = 1; break;
        case BALE_PCM_FORMAT_S16: format = AV_SAMPLE_FMT_S16; bytesPerSample = 2; break;
        case BALE_PCM_FORMAT_S32: format = AV_SAMPLE_FMT_S32; bytesPerSample = 4; break;
        case BALE_PCM_FORMAT_FLT: format = AV_SAMPLE_FMT_FLT; bytesPerSample = 4; break;
        case BALE_PCM_FORMAT_DBL: format = AV_SAMPLE_FMT_DBL; bytesPerSample = 8; break;
        default: return E_FAIL;
        }
        int sampleRate = block.sample_rate != 0 ? static_cast<int>(block.sample_rate) : m_pAvCodecCtx->sample_rate;
        if (!block.data || block.channels == 0 || block.channels > 64 || block.frames == 0 || sampleRate <= 0 ||
            static_cast<uint64_t>(block.frames) * block.channels * bytesPerSample != block.bytes)
        {
            return E_FAIL;
        }

        av_frame_unref(frame);
        frame->format = format;
        frame->sample_rate = sampleRate;
        frame->nb_samples = samples;
        if (av_popcount64(block.channel_mask) != static_cast<int>(block.channels) ||
            av_channel_layout_from_mask(&frame->ch_layout, block.channel_mask) < 0)
        {
            av_channel_layout_uninit(&frame->ch_layout);
            av_channel_layout_default(&frame->ch_layout, static_cast<int>(block.channels));
        }
        if (av_frame_get_buffer(frame, 0) < 0)
        {
            return E_OUTOFMEMORY;
        }
        // The one copy: the block is interleaved in FFmpeg's format and valid only until the next call.
        size_t frameBytes = static_cast<size_t>(block.channels) * bytesPerSample;
        memcpy(frame->data[0], static_cast<const uint8_t*>(block.data) + static_cast<size_t>(offset) * frameBytes, static_cast<size_t>(samples) * frameBytes);

        // Each block takes its packet's pts, as FFmpeg's pcm decoders do (one frame per packet, the
        // packet's timestamp), DVD carry included: the carry is under one sample group, so the clock it
        // would correct is off by less than a block and re-anchors on every packet, while a running
        // clock would drift with packet loss and needs its own seek handling. The sample clock fills in
        // only when a packet has no pts.
        AVRational sampleBase{ 1, sampleRate };
        int64_t pts = packetPts != AV_NOPTS_VALUE ? packetPts : nextFramePts;
        // As decode.c: a frame trimmed at its start moves later by the trimmed samples.
        if (offset > 0)
            pts += av_rescale_q(offset, sampleBase, m_pAvStream->time_base);
        frame->pts = pts;
        frame->best_effort_timestamp = pts;
        frame->duration = av_rescale_q(frame->nb_samples, sampleBase, m_pAvStream->time_base);
        nextFramePts = pts + frame->duration;
        return S_OK;
    }

    const BalePcmExports& api;
    void* pcmHandle = nullptr;
    BaleSkipSamples skip;
    int64_t nextFramePts = 0;
    unsigned dataErrors = 0;
    unsigned formatErrors = 0;
};
