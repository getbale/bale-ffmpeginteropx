#pragma once
#include "pch.h"
#include "UncompressedAudioSampleProvider.h"
#include "BaleSkipSamples.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

// Bale's MPEG audio Layer I/II decoder ABI 1 (bale_mpa_*), see bale_mpa.h. Keep it after pch.h.
#include "bale_mpa.h"
static_assert(sizeof(BaleMpaBlock) == sizeof(void*) + 24, "BaleMpaBlock must match ABI 1");

// Finds the MPEG audio Layer I/II frames in a packet (ISO/IEC 11172-3 and 13818-3 headers). Demuxers
// normally deliver one frame per packet, but a packet may hold several frames or trailing bytes, and
// bale_mpa_decode takes exactly one whole frame. Sizes come from the file, so every read is bounded.
struct BaleMpaFrameHeader
{
    uint32_t layer = 0;      // 1 or 2
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    uint32_t size = 0;       // bytes, header included
    bool freeFormat = false; // bitrate index 0: the length is not in the header

    // Parses the 4-byte header at data. False when it is not a valid MPEG-1/2 Layer I/II header
    // (MPEG-2.5, Layer III and reserved values are refused).
    static bool Parse(const uint8_t* data, size_t size, BaleMpaFrameHeader& header)
    {
        header = BaleMpaFrameHeader{};
        if (!data || size < 4)
            return false;
        uint32_t h = (static_cast<uint32_t>(data[0]) << 24) | (static_cast<uint32_t>(data[1]) << 16) |
            (static_cast<uint32_t>(data[2]) << 8) | static_cast<uint32_t>(data[3]);
        if ((h & 0xFFE00000u) != 0xFFE00000u)
            return false;
        uint32_t version = (h >> 19) & 3; // 3 = MPEG-1, 2 = MPEG-2 LSF, 0 = MPEG-2.5, 1 = reserved
        uint32_t layerBits = (h >> 17) & 3; // 3 = Layer I, 2 = Layer II, 1 = Layer III
        uint32_t bitrateIndex = (h >> 12) & 15;
        uint32_t rateIndex = (h >> 10) & 3;
        uint32_t padding = (h >> 9) & 1;
        uint32_t mode = (h >> 6) & 3;
        if ((version != 3 && version != 2) || (layerBits != 3 && layerBits != 2) || bitrateIndex == 15 || rateIndex == 3)
            return false;

        static const uint16_t rates[2][3] = { { 22050, 24000, 16000 }, { 44100, 48000, 32000 } };
        // kbit/s by [lsf][layer - 1][index]; index 0 is free format.
        static const uint16_t bitrates[2][2][15] = {
            { { 0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448 },
              { 0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384 } },
            { { 0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256 },
              { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160 } },
        };
        uint32_t lsf = version == 2 ? 1 : 0;
        header.layer = layerBits == 3 ? 1 : 2;
        header.sampleRate = rates[1 - lsf][rateIndex];
        header.channels = mode == 3 ? 1 : 2;
        if (bitrateIndex == 0)
        {
            header.freeFormat = true;
            return true;
        }
        uint32_t bitrate = static_cast<uint32_t>(bitrates[lsf][header.layer - 1][bitrateIndex]) * 1000;
        if (header.layer == 1)
            header.size = (12 * bitrate / header.sampleRate + padding) * 4;
        else
            header.size = 144 * bitrate / header.sampleRate + padding;
        return header.size >= 4;
    }
};

struct BaleMpaExports
{
    decltype(&bale_mpa_abi_version) abiVersion = nullptr;
    decltype(&bale_mpa_create) create = nullptr;
    decltype(&bale_mpa_decode) decode = nullptr;
    decltype(&bale_mpa_reset) reset = nullptr;
    decltype(&bale_mpa_destroy) destroy = nullptr;
    // Fixed reason string when unavailable (for the open log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleMpaExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for every handle's lifetime.
        static const BaleMpaExports exports = []
        {
            BaleMpaExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_mpa_abi_version"));
            api.create = reinterpret_cast<decltype(api.create)>(GetProcAddress(module, "bale_mpa_create"));
            api.decode = reinterpret_cast<decltype(api.decode)>(GetProcAddress(module, "bale_mpa_decode"));
            api.reset = reinterpret_cast<decltype(api.reset)>(GetProcAddress(module, "bale_mpa_reset"));
            api.destroy = reinterpret_cast<decltype(api.destroy)>(GetProcAddress(module, "bale_mpa_destroy"));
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
                BaleMpaExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }

    // The create layers mask for an FFmpeg codec id; 0 for anything but MP1/MP2.
    static uint32_t LayersFor(AVCodecID codecId)
    {
        if (codecId == AV_CODEC_ID_MP2) return BALE_MPA_LAYER_2;
        if (codecId == AV_CODEC_ID_MP1) return BALE_MPA_LAYER_1;
        return 0;
    }
};

// Decodes an MPEG audio Layer I/II stream with bale_mpa_* instead of avcodec and hands the rest of the
// audio pipeline frames shaped like FFmpeg's decoder output (the codec context's sample format: FLTP
// from mp2float/mp1float, S16/S16P from the fixed-point decoders, FLT copied as is; mono or stereo), so
// the resampler, UniformPcm and bale_swr apply unchanged. A packet holding several frames is split
// with the frame header and decoded one frame per call; the first frame takes the packet's pts, the
// rest follow on the sample clock (Layer I/II has no decoder delay). Start and end padding from
// AV_PKT_DATA_SKIP_SAMPLES side data (Matroska CodecDelay, MP4 edit lists) are trimmed as libavcodec
// does, over the packet's frames as a whole: the start skip carries across frames, end padding
// applies to the packet's last frame. Owns the handle; Flush resets the
// filterbank and drops a partly consumed packet.
class BaleMpaAudioSampleProvider : public UncompressedAudioSampleProvider
{
public:
    BaleMpaAudioSampleProvider(
        std::shared_ptr<FFmpegReader> reader,
        AVFormatContext* avFormatCtx,
        AVCodecContext* avCodecCtx,
        winrt::FFmpegInteropX::MediaSourceConfig const& config,
        int streamIndex,
        const BaleMpaExports& exports,
        void* handle)
        : UncompressedAudioSampleProvider(reader, avFormatCtx, avCodecCtx, config, streamIndex)
        , api(exports)
        , mpaHandle(handle)
    {
        // Match the format FFmpeg's decoder set at open; anything else falls back to mp2float's.
        auto fmt = avCodecCtx->sample_fmt;
        if (fmt == AV_SAMPLE_FMT_FLT || fmt == AV_SAMPLE_FMT_FLTP || fmt == AV_SAMPLE_FMT_S16 || fmt == AV_SAMPLE_FMT_S16P)
            outputFormat = fmt;
        else
            outputFormat = AV_SAMPLE_FMT_FLTP;
    }

    virtual ~BaleMpaAudioSampleProvider()
    {
        av_packet_free(&pendingPacket);
        if (mpaHandle)
        {
            api.destroy(mpaHandle);
            mpaHandle = nullptr;
        }
    }

    HRESULT GetFrameFromFFmpegDecoder(AVFrame** avFrame, int64_t& framePts, int64_t& frameDuration, int64_t& firstPacketPos) override
    {
        HRESULT hr = S_OK;
        while (SUCCEEDED(hr))
        {
            if (!pendingPacket)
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
                pendingPacket = avPacket;
                pendingOffset = 0;
                pendingPts = pts;
            }

            const uint8_t* frameData = nullptr;
            size_t frameSize = 0;
            if (!NextFrame(frameData, frameSize))
            {
                av_packet_free(&pendingPacket);
                continue;
            }

            BaleMpaBlock block{};
            auto result = api.decode(mpaHandle, frameData, frameSize, &block);

            if (result == BALE_MPA_E_DATA || result == BALE_MPA_E_ARG)
            {
                SkipPendingPts();
                if (dataErrors++ < 5)
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: MPEG audio frame failed to decode (bale_gpu), continuing\n");
                }
                continue;
            }
            if (result == BALE_MPA_E_FORMAT)
            {
                // The output format is fixed at create; a frame with another rate, channel count or layer
                // is dropped rather than switching the media type mid-stream.
                if (formatErrors++ < 5)
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: MPEG audio frame format differs from the stream (bale_gpu), dropped\n");
                }
                SkipPendingPts();
                continue;
            }
            if (result != BALE_MPA_BLOCK)
            {
                DebugMessage(L"Failed to get a frame from the decoder\n");
                hr = E_FAIL;
                break;
            }

            int64_t keepOffset = 0;
            int64_t keepCount = 0;
            if (!skip.Trim(block.samples, keepOffset, keepCount, !HasNextFrame()))
            {
                // A frame trimmed whole still takes its place on the timeline, as a dropped one does.
                SkipPendingPts();
                continue;
            }

            int64_t packetPts = pendingPts;
            pendingPts = AV_NOPTS_VALUE; // later frames of the packet follow on the sample clock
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
        av_packet_free(&pendingPacket);
        pendingOffset = 0;
        api.reset(mpaHandle);
        skip.Reset();
    }

private:
    // The next whole frame of the pending packet. Bytes before a valid header are skipped; a frame
    // that runs past the packet's end goes to the decoder as it is (E_DATA drops it). False when
    // the packet has no frame left.
    bool NextFrame(const uint8_t*& frameData, size_t& frameSize)
    {
        if (!pendingPacket || !pendingPacket->data || pendingPacket->size <= 0)
            return false;
        const uint8_t* data = pendingPacket->data;
        size_t size = static_cast<size_t>(pendingPacket->size);
        while (pendingOffset + 4 <= size)
        {
            BaleMpaFrameHeader header;
            if (!BaleMpaFrameHeader::Parse(data + pendingOffset, size - pendingOffset, header))
            {
                pendingOffset++;
                continue;
            }
            if (header.freeFormat)
            {
                if (freeFormatWarnings++ < 5)
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: free-format MPEG audio frame not supported (bale_gpu), dropped\n");
                }
                return false;
            }
            frameSamples = header.layer == 1 ? 384 : 1152;
            frameData = data + pendingOffset;
            frameSize = std::min<size_t>(header.size, size - pendingOffset);
            pendingOffset += frameSize;
            return true;
        }
        return false;
    }

    // Whether the pending packet holds another frame header after the current position.
    bool HasNextFrame() const
    {
        if (!pendingPacket || !pendingPacket->data || pendingPacket->size <= 0)
            return false;
        const uint8_t* data = pendingPacket->data;
        size_t size = static_cast<size_t>(pendingPacket->size);
        for (size_t offset = pendingOffset; offset + 4 <= size; offset++)
        {
            BaleMpaFrameHeader header;
            if (BaleMpaFrameHeader::Parse(data + offset, size - offset, header))
                return true;
        }
        return false;
    }

    // A dropped frame before the packet's first decoded one moves the packet's pts past it, so the
    // next decoded frame keeps its place on the timeline instead of the clock from before (a seek).
    void SkipPendingPts()
    {
        if (pendingPts != AV_NOPTS_VALUE && m_pAvCodecCtx->sample_rate > 0)
        {
            pendingPts += av_rescale_q(frameSamples, AVRational{ 1, m_pAvCodecCtx->sample_rate }, m_pAvStream->time_base);
        }
    }

    HRESULT FillFrame(AVFrame* frame, const BaleMpaBlock& block, int offset, int samples, int64_t packetPts)
    {
        int channels = static_cast<int>(block.channels);
        if (!block.pcm || (channels != 1 && channels != 2) || block.samples == 0 || block.samples > BALE_MPA_MAX_SAMPLES ||
            offset < 0 || samples <= 0 || static_cast<uint32_t>(offset + samples) > block.samples ||
            block.sample_rate == 0)
        {
            return E_FAIL;
        }
        if (m_pAvCodecCtx->ch_layout.nb_channels != channels || m_pAvCodecCtx->sample_rate != static_cast<int>(block.sample_rate))
        {
            return E_FAIL;
        }
        av_frame_unref(frame);
        frame->format = outputFormat;
        frame->sample_rate = static_cast<int>(block.sample_rate);
        frame->nb_samples = samples;
        // As FFmpeg's mpegaudio decoder: mono or stereo.
        av_channel_layout_default(&frame->ch_layout, channels);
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
                dst[i] = ToS16(src[i]);
        }
        else if (outputFormat == AV_SAMPLE_FMT_S16P)
        {
            for (int c = 0; c < channels; c++)
            {
                auto dst = reinterpret_cast<int16_t*>(frame->extended_data[c]);
                for (int i = 0; i < samples; i++)
                    dst[i] = ToS16(src[static_cast<size_t>(i) * channels + c]);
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

        AVRational sampleBase{ 1, static_cast<int>(block.sample_rate) };
        int64_t pts = packetPts != AV_NOPTS_VALUE ? packetPts : nextFramePts;
        // As decode.c: a frame trimmed at its start moves later by the trimmed samples.
        if (offset > 0)
            pts += av_rescale_q(offset, sampleBase, m_pAvStream->time_base);
        frame->pts = pts;
        frame->best_effort_timestamp = pts;
        frame->duration = av_rescale_q(samples, sampleBase, m_pAvStream->time_base);
        nextFramePts = pts + frame->duration;
        return S_OK;
    }

    static int16_t ToS16(float v)
    {
        long s = lrintf(v * 32768.0f);
        return static_cast<int16_t>(std::clamp(s, -32768L, 32767L));
    }

    const BaleMpaExports& api;
    void* mpaHandle = nullptr;
    AVSampleFormat outputFormat = AV_SAMPLE_FMT_FLTP;
    AVPacket* pendingPacket = nullptr;
    size_t pendingOffset = 0;
    int64_t pendingPts = AV_NOPTS_VALUE;
    BaleSkipSamples skip;
    int64_t nextFramePts = 0;
    int frameSamples = 1152;
    unsigned dataErrors = 0;
    unsigned formatErrors = 0;
    unsigned freeFormatWarnings = 0;
};
