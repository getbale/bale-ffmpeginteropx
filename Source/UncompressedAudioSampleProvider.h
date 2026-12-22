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

#pragma once
#include <winrt/FFmpegInteropX.h>
#include "UncompressedSampleProvider.h"
#include "BaleDolbyLevel.h"
#include <vector>


class UncompressedAudioSampleProvider : public UncompressedSampleProvider
{
public:
    virtual ~UncompressedAudioSampleProvider();

    UncompressedAudioSampleProvider(
        std::shared_ptr<FFmpegReader> reader,
        AVFormatContext* avFormatCtx,
        AVCodecContext* avCodecCtx,
        winrt::FFmpegInteropX::MediaSourceConfig const& config,
        int streamIndex);
    virtual HRESULT CreateBufferFromFrame(IBuffer* pBuffer, IDirect3DSurface* surface, AVFrame* avFrame, int64_t& framePts, int64_t& frameDuration) override;
    virtual HRESULT CreateNextSampleBuffer(IBuffer* pBuffer, int64_t& samplePts, int64_t& sampleDuration, IDirect3DSurface* surface) override;
    virtual void Flush(bool flushBuffers) override;
    // Bale (audio tap): copies the sample handed to Media Foundation to bale_gpu when armed.
    virtual HRESULT SetSampleProperties(winrt::Windows::Media::Core::MediaStreamSample const& sample) override;
    winrt::Windows::Media::Core::IMediaStreamDescriptor CreateStreamDescriptor() override;
    void SetMediaEncodingProperties(AVSampleFormat format, const AVChannelLayout& channelLayout, int sampleRate, winrt::Windows::Media::MediaProperties::AudioEncodingProperties& encodingProperties);
    HRESULT CheckFormatChanged(AVSampleFormat format, const AVChannelLayout& channelLayout, int sampleRate);
    HRESULT UpdateResampler();
    // Bale (bale_pcm_uniform_type): 1 = always output float32, 48 kHz, 7.1 (missing channels silent),
    // so every decoded track has the same media type. Set before Initialize. 0 = the codec's format.
    int UniformPcm = 0;
    // Bale (bale_swr): 1 = convert in bale_gpu (bale_swr_* ABI 1) when it takes the conversion,
    // else swresample. Set before Initialize. 0 = swresample (upstream).
    int UseBaleSwr = 0;
    // Bale (bale_dolby_level_match): 1 = an AC-3/E-AC-3 stream gets the system Dolby decoder's loudness
    // (BaleDolbyLevel.h), following each packet's compre. Set before Initialize. 0 = FFmpeg's defaults.
    int DolbyLevelMatch = 0;
    void BeforeSendPacket(const AVPacket* packet) override;


private:

    static void free_resample_buffer(void* ptr);

    BaleDolbyLevel::Follower dolbyLevel; // bale_dolby_level_match

    SwrContext* m_pSwrCtx = NULL;
    AVSampleFormat inSampleFormat = AVSampleFormat::AV_SAMPLE_FMT_NONE;
    AVSampleFormat outSampleFormat = AVSampleFormat::AV_SAMPLE_FMT_NONE;
    int inSampleRate = 0, outSampleRate = 0;
    AVChannelLayout inChannelLayout{};
    AVChannelLayout outChannelLayout{};
    int bytesPerSample = 0;
    bool needsUpdateResampler = false;
    bool useResampler = false;

    // Bale (bale_swr): the context replaces m_pSwrCtx while set. It can hold output back, so its
    // output is stamped from a running clock: anchor (stream time base) + emitted frames at outSampleRate.
    HRESULT CreateBufferFromBaleSwr(IBuffer* pBuffer, AVFrame* avFrame, int64_t& framePts, int64_t& frameDuration);
    HRESULT CreateBufferFromBaleSwrTail(IBuffer* pBuffer, int64_t& framePts, int64_t& frameDuration);
    void DestroyBaleSwr();
    void* baleSwrCtx = nullptr;
    bool baleSwrAnchored = false;
    bool baleSwrDrained = false;
    bool baleSwrLogged = false;
    int64_t baleSwrAnchorPts = 0;
    int64_t baleSwrEmittedFrames = 0;

    // Bale (audio tap): float copy of the last tapped sample; allocated only while the tap is armed.
    std::vector<float> baleTapScratch;
};

