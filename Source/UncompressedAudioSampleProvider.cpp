//*****************************************************************************
//
//	Copyright 2015 Microsoft Corporation
//
//	Licensed under the Apache License, Version 2.0 (the "License");
//	you may not use this file except in compliance with the License.
//	You may obtain a copy of the License at
//
//	http ://www.apache.org/licenses/LICENSE-2.0
//
//	Unless required by applicable law or agreed to in writing, software
//	distributed under the License is distributed on an "AS IS" BASIS,
//	WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
//	See the License for the specific language governing permissions and
//	limitations under the License.
//
//*****************************************************************************

#include "pch.h"

#include <mfapi.h>

#include "UncompressedAudioSampleProvider.h"
#include "NativeBufferFactory.h"
#include "AudioFilterFactory.h"
#include "AvCodecContextHelpers.h"
#include "BaleSwr.h"
#include "BaleAudioTap.h"
#include "BaleDolbyLevel.h"

extern "C"
{
#include <libswresample/swresample.h>
}

namespace
{
    // Bale (UniformPcm): FFmpeg labels the surround pair of several 5.1 sources "back" (BL/BR, mask
    // 0x3F), as the Vorbis/Opus order calls it "rear". A 5.1 mix's surrounds are the ITU pair at
    // 100-120 degrees, which in a 7.1 room are the side speakers (Dolby's 7.1 guide: side 90-110, back
    // 135-150), and Windows has treated the 0x3F mask as side speakers since XP SP2. Mapped literally
    // onto 7.1, those surrounds would play from behind with the side pair silent, so a layout whose
    // only surround pair is BL/BR is relabelled SL/SR before the remap. Only layouts without FLC, FRC
    // or BC qualify: the bits between BR and SL, so the native channel order is unchanged. Layouts
    // that already carry a side pair (6.1, 7.1) are left as they are.
    void RelabelBackSurroundsAsSide(AVChannelLayout& layout)
    {
        constexpr uint64_t back = AV_CH_BACK_LEFT | AV_CH_BACK_RIGHT;
        constexpr uint64_t side = AV_CH_SIDE_LEFT | AV_CH_SIDE_RIGHT;
        constexpr uint64_t between = AV_CH_FRONT_LEFT_OF_CENTER | AV_CH_FRONT_RIGHT_OF_CENTER | AV_CH_BACK_CENTER;
        if (layout.order != AV_CHANNEL_ORDER_NATIVE)
        {
            return;
        }
        auto mask = layout.u.mask;
        if ((mask & back) == back && !(mask & side) && !(mask & between))
        {
            layout.u.mask = (mask & ~back) | side;
        }
    }
}

UncompressedAudioSampleProvider::UncompressedAudioSampleProvider(
    std::shared_ptr<FFmpegReader> reader,
    AVFormatContext* avFormatCtx,
    AVCodecContext* avCodecCtx,
    winrt::FFmpegInteropX::MediaSourceConfig const& config,
    int streamIndex)
    : UncompressedSampleProvider(reader, avFormatCtx, avCodecCtx, config, streamIndex, HardwareDecoderStatus::Unknown)
    , m_pSwrCtx(nullptr)
{
}

winrt::Windows::Media::Core::IMediaStreamDescriptor UncompressedAudioSampleProvider::CreateStreamDescriptor()
{
    frameProvider = std::shared_ptr<UncompressedFrameProvider>(new UncompressedFrameProvider(m_pAvFormatCtx, m_pAvCodecCtx, std::shared_ptr<AudioFilterFactory>(new AudioFilterFactory(m_pAvCodecCtx))));
    needsUpdateResampler = true;
    auto encodingProperties = winrt::Windows::Media::MediaProperties::AudioEncodingProperties();

    auto format = m_pAvCodecCtx->sample_fmt != AV_SAMPLE_FMT_NONE ? m_pAvCodecCtx->sample_fmt : AV_SAMPLE_FMT_S16;
    auto sampleRate = m_pAvCodecCtx->sample_rate;

    auto channelLayout = m_pAvCodecCtx->ch_layout;
    if (m_pAvCodecCtx->profile == AV_PROFILE_AAC_HE_V2 && channelLayout.nb_channels == 1)
    {
        channelLayout.nb_channels = 2;
        channelLayout.order = AV_CHANNEL_ORDER_NATIVE;
        channelLayout.u.mask = AV_CH_LAYOUT_STEREO;
    }

    SetMediaEncodingProperties(format, channelLayout, sampleRate, encodingProperties);

    return winrt::Windows::Media::Core::AudioStreamDescriptor(encodingProperties);
}

void UncompressedAudioSampleProvider::SetMediaEncodingProperties(AVSampleFormat format,
    const AVChannelLayout& channelLayout,
    int sampleRate,
    winrt::Windows::Media::MediaProperties::AudioEncodingProperties& encodingProperties)
{
    inSampleFormat = format;
    inSampleRate = outSampleRate = sampleRate;

    outSampleFormat = av_get_packed_sample_fmt(inSampleFormat);

    // replace unsupported formats with closest format
    if (outSampleFormat == AV_SAMPLE_FMT_DBL)
        outSampleFormat = AV_SAMPLE_FMT_FLT;
    if (outSampleFormat == AV_SAMPLE_FMT_S64)
        outSampleFormat = AV_SAMPLE_FMT_S32;

    av_channel_layout_copy(&inChannelLayout, &channelLayout);
    av_channel_layout_copy(&outChannelLayout, &channelLayout);

    if (outChannelLayout.order != AV_CHANNEL_ORDER_NATIVE)
    {
        // try retype layout, otherwise init from default mask
        if (av_channel_layout_retype(&outChannelLayout, AV_CHANNEL_ORDER_NATIVE, AV_CHANNEL_LAYOUT_RETYPE_FLAG_CANONICAL) < 0)
        {
            av_channel_layout_uninit(&outChannelLayout);
            av_channel_layout_from_mask(&outChannelLayout,
                AvCodecContextHelpers::GetDefaultChannelLayout(channelLayout.nb_channels));
        }
    }
    else if (!outChannelLayout.u.mask)
    {
        // init from default mask
        av_channel_layout_uninit(&outChannelLayout);
        av_channel_layout_from_mask(&outChannelLayout,
            AvCodecContextHelpers::GetDefaultChannelLayout(channelLayout.nb_channels));
    }

    auto nativeLayout = outChannelLayout.u.mask;
    if (m_config.Audio().DownmixAudioStreamsToStereo() && nativeLayout != AV_CH_LAYOUT_STEREO)
    {
        // use existing downmix channels, if available, otherwise perform manual downmix using resampler
        outChannelLayout.order = AV_CHANNEL_ORDER_NATIVE;
        if (nativeLayout & AV_CH_LAYOUT_STEREO_DOWNMIX)
        {
            outChannelLayout.u.mask = AV_CH_LAYOUT_STEREO_DOWNMIX;
            outChannelLayout.nb_channels = 2;
        }
        else if (outChannelLayout.nb_channels > 1)
        {
            outChannelLayout.u.mask = AV_CH_LAYOUT_STEREO;
            outChannelLayout.nb_channels = 2;
        }
        else
        {
            outChannelLayout.u.mask = AV_CH_LAYOUT_MONO;
            outChannelLayout.nb_channels = 1;
        }
    }
    else if (nativeLayout > 0x000FFFFF)
    {
        // strip off advanced channels not supported by Windows APIs.
        nativeLayout &= 0x000FFFFF;
        if (!nativeLayout)
        {
            outChannelLayout.u.mask = AvCodecContextHelpers::GetDefaultChannelLayout(channelLayout.nb_channels);
        }
        else
        {
            outChannelLayout.u.mask = nativeLayout;
            outChannelLayout.nb_channels = std::_Popcount(nativeLayout);
        }
    }

    if (UniformPcm > 0 && !m_config.Audio().DownmixAudioStreamsToStereo())
    {
        // Bale: one media type for every decoded track (float32, 48 kHz, 7.1). The resampler maps the
        // track's channels onto 7.1 and leaves the others silent, and resamples other rates.
        outSampleFormat = AV_SAMPLE_FMT_FLT;
        outSampleRate = 48000;
        av_channel_layout_uninit(&outChannelLayout);
        av_channel_layout_from_mask(&outChannelLayout, AV_CH_LAYOUT_7POINT1);
        nativeLayout = AV_CH_LAYOUT_7POINT1;
    }

    bytesPerSample = av_get_bytes_per_sample(outSampleFormat);
    int bitsPerSample = bytesPerSample * 8;
    UINT32 reportedChannelLayout =
        nativeLayout == AV_CH_LAYOUT_STEREO_DOWNMIX
        ? AV_CH_LAYOUT_STEREO
        : (UINT32)nativeLayout;

    // set encoding properties
    encodingProperties.Subtype(outSampleFormat == AV_SAMPLE_FMT_FLT ? MediaEncodingSubtypes::Float() : MediaEncodingSubtypes::Pcm());
    encodingProperties.Properties().Insert(MF_MT_AUDIO_CHANNEL_MASK, winrt::box_value(reportedChannelLayout));

    encodingProperties.BitsPerSample(bitsPerSample);
    encodingProperties.SampleRate(outSampleRate);
    encodingProperties.ChannelCount(outChannelLayout.nb_channels);
    encodingProperties.Bitrate(bitsPerSample * outSampleRate * outChannelLayout.nb_channels);
}

HRESULT UncompressedAudioSampleProvider::CheckFormatChanged(AVSampleFormat format, const AVChannelLayout& channelLayout, int sampleRate)
{
    HRESULT hr = S_OK;

    bool hasFormatChanged = format != inSampleFormat || av_channel_layout_compare(&inChannelLayout, &channelLayout) || sampleRate != inSampleRate;
    if (hasFormatChanged)
    {
        OutputDebugStringW(L"Audio Format changed!\r\n");

        auto streamDescriptor = AudioDescriptor();
        if (streamDescriptor)
        {
            OutputDebugStringW(L"Trying dynamic format change.\r\n");
            auto encProp = streamDescriptor.EncodingProperties();
            SetMediaEncodingProperties(format, channelLayout, sampleRate, encProp);
        }

        // Not all sample formats are directly supported by MF!
        // So after a format change, we must always check,
        // if the resampler needs update
        needsUpdateResampler = true;
    }

    return hr;
}

HRESULT UncompressedAudioSampleProvider::UpdateResampler()
{
    HRESULT hr = S_OK;

    // Bale (bale_swr): a new format starts a new context. Output it still held is dropped (at most
    // ~40 ms at a format change) and the next frame re-anchors the clock.
    DestroyBaleSwr();

    // The layout the remap reads the input as; it differs from inChannelLayout only in its labels.
    AVChannelLayout remapInLayout{};
    av_channel_layout_copy(&remapInLayout, &inChannelLayout);
    if (remapInLayout.order == AV_CHANNEL_ORDER_UNSPEC && remapInLayout.nb_channels > 0)
    {
        // A count without positions (e.g. Matroska PCM): read it as the default layout the output side
        // uses (GetDefaultChannelLayout: 5.1 with side surrounds for 6), not swresample's own default
        // for the count, which for 6 channels is 5.1 with back surrounds.
        int channels = remapInLayout.nb_channels;
        av_channel_layout_uninit(&remapInLayout);
        av_channel_layout_from_mask(&remapInLayout, AvCodecContextHelpers::GetDefaultChannelLayout(channels));
        if (remapInLayout.nb_channels != channels)
        {
            av_channel_layout_uninit(&remapInLayout);
            av_channel_layout_copy(&remapInLayout, &inChannelLayout);
        }
    }
    if (UniformPcm > 0 && !m_config.Audio().DownmixAudioStreamsToStereo())
    {
        RelabelBackSurroundsAsSide(remapInLayout);
    }

    useResampler = av_channel_layout_compare(&remapInLayout, &outChannelLayout) || inSampleRate != outSampleRate || inSampleFormat != outSampleFormat;
    if (useResampler && UseBaleSwr > 0)
    {
        auto& api = BaleSwrExports::Get();
        BaleSwrParams params{};
        const char* reason = api.unavailableReason;
        int32_t result = BALE_SWR_E_UNSUPPORTED;
        if (api.Available())
        {
            if (BaleSwrExports::FillParams(inSampleFormat, remapInLayout, inSampleRate, outSampleFormat, outChannelLayout, outSampleRate, params))
            {
                result = api.create(&params, &baleSwrCtx);
                if (result != BALE_SWR_OK)
                {
                    baleSwrCtx = nullptr;
                }
            }
        }
        if (baleSwrCtx)
        {
            if (!baleSwrLogged)
            {
                baleSwrLogged = true;
                av_log(nullptr, AV_LOG_INFO, "Bale audio: bale_swr converts (%d ch %d Hz -> %d ch %d Hz)\n",
                    inChannelLayout.nb_channels, inSampleRate, outChannelLayout.nb_channels, outSampleRate);
            }
            OutputDebugStringW(L"Using bale_swr audio converter.\r\n");
            av_channel_layout_uninit(&remapInLayout);
            needsUpdateResampler = false;
            return S_OK;
        }
        if (!baleSwrLogged)
        {
            baleSwrLogged = true;
            if (reason)
            {
                av_log(nullptr, AV_LOG_WARNING, "Bale audio: bale_swr unavailable (%s), swresample converts\n", reason);
            }
            else
            {
                av_log(nullptr, AV_LOG_WARNING, "Bale audio: bale_swr unavailable (create failed %d), swresample converts\n", result);
            }
        }
    }

    if (useResampler)
    {
        OutputDebugStringW(L"Using audio resampler.\r\n");

        // Set up resampler to convert to output format and channel layout.
        hr = swr_alloc_set_opts2(
            &m_pSwrCtx,
            &outChannelLayout,
            outSampleFormat,
            outSampleRate,
            &remapInLayout,
            inSampleFormat,
            inSampleRate,
            0,
            NULL);

        if (!m_pSwrCtx)
        {
            hr = E_OUTOFMEMORY;
        }

        if (SUCCEEDED(hr))
        {
            if (swr_init(m_pSwrCtx) < 0)
            {
                hr = E_FAIL;
                useResampler = false;
            }
        }
    }
    else
    {
        OutputDebugStringW(L"Not using audio resampler.\r\n");
    }

    av_channel_layout_uninit(&remapInLayout);

    // force update next time if there was an error
    needsUpdateResampler = FAILED(hr);

    return hr;
}

UncompressedAudioSampleProvider::~UncompressedAudioSampleProvider()
{
    // Free 
    swr_free(&m_pSwrCtx);
    DestroyBaleSwr();
}

void UncompressedAudioSampleProvider::DestroyBaleSwr()
{
    if (baleSwrCtx)
    {
        BaleSwrExports::Get().destroy(baleSwrCtx);
        baleSwrCtx = nullptr;
    }
    baleSwrAnchored = false;
    baleSwrEmittedFrames = 0;
}

// Bale (bale_dolby_level_match): the level options from the first independent syncframe, before the decoder
// sees it. Decided once per stream.
void UncompressedAudioSampleProvider::BeforeSendPacket(const AVPacket* packet)
{
    if (!DolbyLevelMatch || dolbyLevelPackets < 0 || !packet || !packet->data) return;
    BaleDolbyLevel::Bsi bsi;
    if (BaleDolbyLevel::ParseFirstIndependent(packet->data, static_cast<size_t>(packet->size), bsi))
    {
        BaleDolbyLevel::Apply(m_pAvCodecCtx, bsi, m_streamIndex);
        dolbyLevelPackets = -1;
    }
    else if (++dolbyLevelPackets >= BaleDolbyLevel::MaxPackets)
    {
        av_log(nullptr, AV_LOG_INFO, "Bale audio: Dolby stream %d level match not applied (no syncframe in %d packets)\n",
            m_streamIndex, BaleDolbyLevel::MaxPackets);
        dolbyLevelPackets = -1;
    }
}

void UncompressedAudioSampleProvider::Flush(bool flushBuffers)
{
    UncompressedSampleProvider::Flush(flushBuffers);

    // Bale (bale_swr): a seek or switch drops the held output; the next frame re-anchors the clock.
    if (baleSwrCtx)
    {
        BaleSwrExports::Get().reset(baleSwrCtx);
    }
    baleSwrAnchored = false;
    baleSwrEmittedFrames = 0;
    baleSwrDrained = false;
}

HRESULT UncompressedAudioSampleProvider::CreateNextSampleBuffer(IBuffer* pBuffer, int64_t& samplePts, int64_t& sampleDuration, IDirect3DSurface* surface)
{
    if (baleSwrDrained)
    {
        // Bale (bale_swr): the tail went out after the end of stream; stay at the end until a flush.
        return S_FALSE;
    }

    HRESULT hr = UncompressedSampleProvider::CreateNextSampleBuffer(pBuffer, samplePts, sampleDuration, surface);
    if (hr == S_FALSE && baleSwrCtx)
    {
        // Bale (bale_swr): end of stream; hand out the output it still holds as one last sample.
        baleSwrDrained = true;
        if (CreateBufferFromBaleSwrTail(pBuffer, samplePts, sampleDuration) == S_OK)
        {
            hr = S_OK;
        }
    }
    return hr;
}

HRESULT UncompressedAudioSampleProvider::CreateBufferFromBaleSwr(IBuffer* pBuffer, AVFrame* avFrame, int64_t& framePts, int64_t& frameDuration)
{
    auto& api = BaleSwrExports::Get();
    auto timeBase = m_pAvStream->time_base;

    if (!baleSwrAnchored)
    {
        // The first frame after create/reset is output frame 0. Keep upstream's gapless start-offset
        // compensation: it moves a first frame stamped 0 to start_time when its decoded duration
        // matches (compared at the input rate, since the output is held back here).
        int64_t anchor = avFrame->best_effort_timestamp != AV_NOPTS_VALUE ? avFrame->best_effort_timestamp : framePts;
        auto inputDuration = (long long)avFrame->nb_samples * timeBase.den / ((long long)inSampleRate * timeBase.num);
        if (anchor == 0 && m_startOffset > 0 && inputDuration != frameDuration && (m_pAvStream->start_time + inputDuration) == frameDuration)
        {
            anchor = m_pAvStream->start_time;
        }
        baleSwrAnchorPts = anchor;
        baleSwrEmittedFrames = 0;
        baleSwrAnchored = true;
    }

    uint32_t capacity = api.outFramesMax(baleSwrCtx, static_cast<uint32_t>(avFrame->nb_samples));
    if (capacity == 0)
    {
        capacity = 1;
    }
    uint8_t** resampledData = nullptr;
    int aBufferSize = av_samples_alloc_array_and_samples(&resampledData, NULL, outChannelLayout.nb_channels, static_cast<int>(capacity), outSampleFormat, 0);
    if (aBufferSize < 0)
    {
        return E_OUTOFMEMORY;
    }

    uint32_t written = 0;
    auto result = api.convert(baleSwrCtx, (const uint8_t* const*)avFrame->extended_data, static_cast<uint32_t>(avFrame->nb_samples),
        resampledData[0], capacity, &written);
    if (result != BALE_SWR_OK)
    {
        free_resample_buffer(resampledData);
        return E_FAIL;
    }
    if (written == 0)
    {
        // The converter is filling (it holds up to ~40 ms): no sample for this frame, decode the next.
        free_resample_buffer(resampledData);
        return BaleFrameDropped;
    }

    auto size = min(static_cast<unsigned int>(aBufferSize), (unsigned int)(written * outChannelLayout.nb_channels * bytesPerSample));
    *pBuffer = NativeBuffer::NativeBufferFactory::CreateNativeBuffer(resampledData[0], size, free_resample_buffer, resampledData);

    AVRational outRate{ 1, outSampleRate };
    auto start = av_rescale_q(baleSwrEmittedFrames, outRate, timeBase);
    baleSwrEmittedFrames += written;
    auto end = av_rescale_q(baleSwrEmittedFrames, outRate, timeBase);
    framePts = baleSwrAnchorPts + start;
    frameDuration = (std::max)(end - start, (int64_t)1);
    return S_OK;
}

HRESULT UncompressedAudioSampleProvider::CreateBufferFromBaleSwrTail(IBuffer* pBuffer, int64_t& framePts, int64_t& frameDuration)
{
    auto& api = BaleSwrExports::Get();
    if (!baleSwrAnchored)
    {
        return S_FALSE;
    }
    auto buffered = api.bufferedOutFrames(baleSwrCtx);
    if (buffered == 0 || buffered > INT_MAX)
    {
        return S_FALSE;
    }

    uint8_t** resampledData = nullptr;
    int aBufferSize = av_samples_alloc_array_and_samples(&resampledData, NULL, outChannelLayout.nb_channels, static_cast<int>(buffered), outSampleFormat, 0);
    if (aBufferSize < 0)
    {
        return E_OUTOFMEMORY;
    }

    uint32_t capacity = static_cast<uint32_t>(buffered);
    uint32_t total = 0;
    auto frameBytes = outChannelLayout.nb_channels * bytesPerSample;
    while (total < capacity)
    {
        uint32_t written = 0;
        if (api.flush(baleSwrCtx, resampledData[0] + (size_t)total * frameBytes, capacity - total, &written) != BALE_SWR_OK || written == 0)
        {
            break;
        }
        total += written;
    }
    if (total == 0)
    {
        free_resample_buffer(resampledData);
        return S_FALSE;
    }

    *pBuffer = NativeBuffer::NativeBufferFactory::CreateNativeBuffer(resampledData[0], total * frameBytes, free_resample_buffer, resampledData);

    auto timeBase = m_pAvStream->time_base;
    AVRational outRate{ 1, outSampleRate };
    auto start = av_rescale_q(baleSwrEmittedFrames, outRate, timeBase);
    baleSwrEmittedFrames += total;
    auto end = av_rescale_q(baleSwrEmittedFrames, outRate, timeBase);
    framePts = baleSwrAnchorPts + start;
    frameDuration = (std::max)(end - start, (int64_t)1);
    return S_OK;
}

HRESULT UncompressedAudioSampleProvider::CreateBufferFromFrame(IBuffer* pBuffer, IDirect3DSurface* surface, AVFrame* avFrame, int64_t& framePts, int64_t& frameDuration)
{
    UNREFERENCED_PARAMETER(surface);

    HRESULT hr = S_OK;

    hr = CheckFormatChanged((AVSampleFormat)avFrame->format, avFrame->ch_layout, avFrame->sample_rate);

    if (SUCCEEDED(hr) && needsUpdateResampler)
    {
        UpdateResampler();
    }

    if (SUCCEEDED(hr) && baleSwrCtx)
    {
        return CreateBufferFromBaleSwr(pBuffer, avFrame, framePts, frameDuration);
    }

    // Samples this frame outputs: the decoded count, or what a rate change produced.
    int64_t outputSamples = avFrame->nb_samples;
    if (SUCCEEDED(hr))
    {
        if (useResampler)
        {
            // Resample uncompressed frame to output format
            uint8_t** resampledData = nullptr;
            int resampledDataSize = 0;
            unsigned int aBufferSize = 0;
            if (outSampleRate != inSampleRate)
            {
                // Bale (UniformPcm): a rate change outputs a different sample count than it takes in,
                // so size the buffer (in samples) for what the resampler may return.
                int outCapacity = (std::max)(swr_get_out_samples(m_pSwrCtx, avFrame->nb_samples), avFrame->nb_samples);
                aBufferSize = av_samples_alloc_array_and_samples(&resampledData, NULL, outChannelLayout.nb_channels, outCapacity, outSampleFormat, 0);
                resampledDataSize = static_cast<int>(aBufferSize) < 0 ? -1
                    : swr_convert(m_pSwrCtx, resampledData, outCapacity, (const uint8_t**)avFrame->extended_data, avFrame->nb_samples);
                outputSamples = resampledDataSize;
            }
            else
            {
                aBufferSize = av_samples_alloc_array_and_samples(&resampledData, NULL, outChannelLayout.nb_channels, avFrame->nb_samples, outSampleFormat, 0);
                resampledDataSize = swr_convert(m_pSwrCtx, resampledData, aBufferSize, (const uint8_t**)avFrame->extended_data, avFrame->nb_samples);
            }

            if (resampledDataSize < 0)
            {
                hr = E_FAIL;
            }
            else
            {
                auto size = min(aBufferSize, (unsigned int)(resampledDataSize * outChannelLayout.nb_channels * bytesPerSample));
                *pBuffer = NativeBuffer::NativeBufferFactory::CreateNativeBuffer(resampledData[0], size, free_resample_buffer, resampledData);
            }
        }
        else
        {
            // Using direct buffer: just create a buffer reference to hand out to MSS pipeline
            auto bufferRef = av_buffer_ref(avFrame->buf[0]);
            if (bufferRef)
            {
                auto size = min(bufferRef->size, (size_t)avFrame->nb_samples * outChannelLayout.nb_channels * bytesPerSample);
                *pBuffer = NativeBuffer::NativeBufferFactory::CreateNativeBuffer(bufferRef->data, (UINT32)size, free_buffer, bufferRef);
            }
            else
            {
                hr = E_FAIL;
            }
        }
    }

    if (SUCCEEDED(hr))
    {
        // Try to get the best effort timestamp for the frame.
        if (avFrame->best_effort_timestamp != AV_NOPTS_VALUE)
            framePts = avFrame->best_effort_timestamp;

        // always update duration with real decoded sample duration
        auto actualDuration = (long long)outputSamples * m_pAvStream->time_base.den / ((long long)outSampleRate * m_pAvStream->time_base.num);
        if (actualDuration == 0)
        {
            actualDuration = 1;
        }

        if (frameDuration != actualDuration)
        {
            // compensate for start encoder padding (gapless playback)
            if (framePts == 0 && m_startOffset > 0 && (m_pAvStream->start_time + actualDuration) == frameDuration)
            {
                framePts = m_pAvStream->start_time;
            }
            frameDuration = actualDuration;
        }
    }

    return hr;
}

void UncompressedAudioSampleProvider::free_resample_buffer(void* ptr)
{
    uint8_t** resampledData = (uint8_t**)ptr;
    av_freep(&resampledData[0]); // free actual data
    av_free(resampledData);      // free array of pointers
}

HRESULT UncompressedAudioSampleProvider::SetSampleProperties(MediaStreamSample const& sample)
{
    // Bale (audio tap): every PCM sample of this provider reaches Media Foundation through
    // MediaSampleProvider::GetNextSample, which calls this just before returning it. The buffer holds
    // packed outSampleFormat, outChannelLayout, outSampleRate (the stream's media type).
    if (BaleAudioTapExports::Armed())
    {
        auto buffer = sample.Buffer();
        if (buffer)
        {
            uint64_t mask = outChannelLayout.order == AV_CHANNEL_ORDER_NATIVE ? outChannelLayout.u.mask : 0;
            if (mask == AV_CH_LAYOUT_STEREO_DOWNMIX) mask = AV_CH_LAYOUT_STEREO;
            BaleAudioTapExports::WritePcm(buffer.data(), buffer.Length(), outSampleFormat, outChannelLayout.nb_channels,
                outSampleRate, mask, sample.Timestamp().count(), m_streamIndex, baleTapScratch);
        }
    }
    return MediaSampleProvider::SetSampleProperties(sample);
}
