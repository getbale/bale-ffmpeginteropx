#pragma once
#include "pch.h"
#include "UncompressedAudioSampleProvider.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

// Bale's Vorbis decoder ABI 1 (bale_vorbis_*), see bale_vorbis.h. Keep it after pch.h.
#include "bale_vorbis.h"
static_assert(sizeof(BaleVorbisBlock) == 40, "BaleVorbisBlock must match ABI 1");

struct BaleVorbisExports
{
    decltype(&bale_vorbis_abi_version) abiVersion = nullptr;
    decltype(&bale_vorbis_create) create = nullptr;
    decltype(&bale_vorbis_decode) decode = nullptr;
    decltype(&bale_vorbis_reset) reset = nullptr;
    decltype(&bale_vorbis_destroy) destroy = nullptr;
    // Fixed reason string when unavailable (for the open log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleVorbisExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for every handle's lifetime.
        static const BaleVorbisExports exports = []
        {
            BaleVorbisExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_vorbis_abi_version"));
            api.create = reinterpret_cast<decltype(api.create)>(GetProcAddress(module, "bale_vorbis_create"));
            api.decode = reinterpret_cast<decltype(api.decode)>(GetProcAddress(module, "bale_vorbis_decode"));
            api.reset = reinterpret_cast<decltype(api.reset)>(GetProcAddress(module, "bale_vorbis_reset"));
            api.destroy = reinterpret_cast<decltype(api.destroy)>(GetProcAddress(module, "bale_vorbis_destroy"));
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
                BaleVorbisExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }

    // Splits the codec extradata into the three Vorbis header packets, as FFmpeg's
    // avpriv_split_xiph_headers accepts them: Xiph lacing (byte 0 == 2, two laced sizes, the third
    // header takes the rest) or three 16-bit big-endian length-prefixed headers (first two bytes 0x00
    // 0x1E). Never reads past size. False when the sizes don't add up, the identification header doesn't
    // start with 0x01 "vorbis", the setup header doesn't start with 0x05 "vorbis", or either exceeds
    // BALE_VORBIS_MAX_HEADER_SIZE; the caller then keeps FFmpeg's decoder. The comment header is skipped.
    static bool SplitHeaders(const uint8_t* data, int size,
        const uint8_t*& ident, size_t& identSize, const uint8_t*& setup, size_t& setupSize)
    {
        ident = setup = nullptr;
        identSize = setupSize = 0;
        if (!data || size < 3)
            return false;
        const size_t total = static_cast<size_t>(size);
        const uint8_t* headers[3] = {};
        size_t sizes[3] = {};
        if (data[0] == 0x00 && data[1] == 0x1E)
        {
            size_t pos = 0;
            for (int i = 0; i < 3; i++)
            {
                if (total - pos < 2)
                    return false;
                size_t len = (static_cast<size_t>(data[pos]) << 8) | data[pos + 1];
                pos += 2;
                if (len > total - pos)
                    return false;
                headers[i] = data + pos;
                sizes[i] = len;
                pos += len;
            }
        }
        else if (data[0] == 2)
        {
            size_t pos = 1;
            for (int i = 0; i < 2; i++)
            {
                size_t len = 0;
                while (pos < total && data[pos] == 0xFF)
                {
                    len += 0xFF;
                    pos++;
                    if (len > total)
                        return false;
                }
                if (pos >= total)
                    return false;
                len += data[pos++];
                sizes[i] = len;
            }
            if (sizes[0] > total - pos || sizes[1] > total - pos - sizes[0])
                return false;
            headers[0] = data + pos;
            headers[1] = headers[0] + sizes[0];
            headers[2] = headers[1] + sizes[1];
            sizes[2] = total - pos - sizes[0] - sizes[1];
        }
        else
        {
            return false;
        }
        if (sizes[0] < 7 || headers[0][0] != 0x01 || memcmp(headers[0] + 1, "vorbis", 6) != 0)
            return false;
        if (sizes[2] < 7 || headers[2][0] != 0x05 || memcmp(headers[2] + 1, "vorbis", 6) != 0)
            return false;
        if (sizes[0] > BALE_VORBIS_MAX_HEADER_SIZE || sizes[2] > BALE_VORBIS_MAX_HEADER_SIZE)
            return false;
        ident = headers[0];
        identSize = sizes[0];
        setup = headers[2];
        setupSize = sizes[2];
        return true;
    }
};

// Decodes a Vorbis stream with bale_vorbis_* instead of avcodec and hands the rest of the audio pipeline
// frames shaped like FFmpeg's decoder output (the codec context's sample format: FLTP from FFmpeg's
// vorbis decoder, FLT copied as is), so the resampler, UniformPcm and bale_swr apply unchanged.
// bale_vorbis splits samples across packets differently from FFmpeg (never in total), so frames are
// stamped from a running sample clock, not from each packet's pts. Owns the handle; Flush resets
// decoder state and the clock.
class BaleVorbisAudioSampleProvider : public UncompressedAudioSampleProvider
{
public:
    BaleVorbisAudioSampleProvider(
        std::shared_ptr<FFmpegReader> reader,
        AVFormatContext* avFormatCtx,
        AVCodecContext* avCodecCtx,
        winrt::FFmpegInteropX::MediaSourceConfig const& config,
        int streamIndex,
        const BaleVorbisExports& exports,
        void* handle)
        : UncompressedAudioSampleProvider(reader, avFormatCtx, avCodecCtx, config, streamIndex)
        , api(exports)
        , vorbisHandle(handle)
    {
        outputFormat = avCodecCtx->sample_fmt == AV_SAMPLE_FMT_FLT ? AV_SAMPLE_FMT_FLT : AV_SAMPLE_FMT_FLTP;
    }

    virtual ~BaleVorbisAudioSampleProvider()
    {
        if (vorbisHandle)
        {
            api.destroy(vorbisHandle);
            vorbisHandle = nullptr;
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

            BaleVorbisBlock block{};
            auto result = api.decode(vorbisHandle, avPacket->data, static_cast<size_t>(avPacket->size), &block);
            av_packet_free(&avPacket);

            if (result == BALE_VORBIS_E_DATA)
            {
                if (dataErrors++ < 5)
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: Vorbis packet failed to decode (bale_gpu), continuing\n");
                }
                continue;
            }
            if (result != BALE_VORBIS_BLOCK)
            {
                DebugMessage(L"Failed to get a frame from the decoder\n");
                hr = E_FAIL;
                break;
            }

            int64_t samples = block.samples;
            if (samples <= 0)
            {
                // The first packet after create/reset primes the overlap window; nothing to emit.
                // FFmpeg's decoder outputs primed_samples for it and drops them, and a start skip in
                // the side data (e.g. Matroska's from libvorbis' 128-sample initial padding) covers
                // those first, so only the rest trims real samples.
                pendingSkip = std::max<int64_t>(0, pendingSkip - static_cast<int64_t>(block.primed_samples));
                continue;
            }
            if (block.sample_rate == 0 || static_cast<int>(block.sample_rate) != m_pAvCodecCtx->sample_rate)
            {
                hr = E_FAIL;
                break;
            }

            // Clock: anchored on the pts of the first packet after create/flush that yields samples,
            // which is the pts FFmpeg's decoder gives its first frame (decode.c stamps a frame with its
            // packet's pts; the priming packet before it yields nothing). From there the clock counts
            // every decoded sample: emitted ones and start-skipped ones, since decode.c moves a trimmed
            // frame later by the skipped samples. So after a seek the first emitted sample lands where
            // FFmpeg's would, and later frames don't inherit FFmpeg's per-packet split.
            if (!anchored)
            {
                anchorPts = pts != AV_NOPTS_VALUE ? pts : nextFramePts;
                clockSamples = 0;
                clockRate = static_cast<int>(block.sample_rate);
                anchored = true;
            }

            int64_t skipStart = 0;
            if (pendingSkip > 0)
            {
                if (pendingSkip >= samples)
                {
                    pendingSkip -= samples;
                    clockSamples += samples;
                    continue;
                }
                skipStart = pendingSkip;
                pendingSkip = 0;
            }
            // bale_vorbis may return the last packet's samples split differently from FFmpeg (e.g. 128
            // where FFmpeg gives 576), so padding larger than this block trims all of it rather than
            // none.
            int64_t skipEnd = std::min<int64_t>(discardPadding, samples - skipStart);
            clockSamples += skipStart;
            int64_t outSamples = samples - skipStart - skipEnd;
            if (outSamples <= 0)
            {
                // End padding is the stream's tail; it never moves the clock.
                continue;
            }

            hr = FillFrame(*avFrame, block, static_cast<int>(skipStart), static_cast<int>(outSamples));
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
        api.reset(vorbisHandle);
        pendingSkip = 0;
        anchored = false;
        clockSamples = 0;
    }

private:
    static uint32_t ReadLe32(const uint8_t* p)
    {
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
            (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
    }

    HRESULT FillFrame(AVFrame* frame, const BaleVorbisBlock& block, int offset, int samples)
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
        frame->sample_rate = static_cast<int>(block.sample_rate);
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
        if (outputFormat == AV_SAMPLE_FMT_FLT)
        {
            memcpy(frame->data[0], src, static_cast<size_t>(samples) * channels * sizeof(float));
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

        AVRational sampleBase{ 1, clockRate };
        int64_t pts = anchorPts + av_rescale_q(clockSamples, sampleBase, m_pAvStream->time_base);
        clockSamples += samples;
        int64_t end = anchorPts + av_rescale_q(clockSamples, sampleBase, m_pAvStream->time_base);
        frame->pts = pts;
        frame->best_effort_timestamp = pts;
        frame->duration = end - pts;
        nextFramePts = end;
        return S_OK;
    }

    const BaleVorbisExports& api;
    void* vorbisHandle = nullptr;
    AVSampleFormat outputFormat = AV_SAMPLE_FMT_FLTP;
    int64_t pendingSkip = 0;
    bool anchored = false;
    int64_t anchorPts = 0;
    int64_t clockSamples = 0;
    int clockRate = 48000;
    int64_t nextFramePts = 0;
    unsigned dataErrors = 0;
};
