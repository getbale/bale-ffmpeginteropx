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
#include "UncompressedSampleProvider.h"
#include "BaleD3D11Upload.h"
#include "VideoColorAttributes.h"
#include "ThreadedScaler.h"
#include <atomic>
using namespace winrt::Windows::Media::Core;


class UncompressedVideoSampleProvider : public UncompressedSampleProvider
{
public:
    virtual ~UncompressedVideoSampleProvider();
    virtual void Flush(bool flushBuffers) override
    {
        hasFirstInterlacedFrame = false;
        UncompressedSampleProvider::Flush(flushBuffers);
        uploadSample = nullptr;
        if (upload) upload->Flush();
    }

    UncompressedVideoSampleProvider(
        std::shared_ptr<FFmpegReader> reader,
        AVFormatContext* avFormatCtx,
        AVCodecContext* avCodecCtx,
        MediaSourceConfig const& config,
        int streamIndex,
        HardwareDecoderStatus hardwareDecoderStatus,
        bool applyHdrColorInfo);
    winrt::Windows::Media::Core::IMediaStreamDescriptor CreateStreamDescriptor() override;
    virtual HRESULT CreateBufferFromFrame(winrt::Windows::Storage::Streams::IBuffer* pBuffer, winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface* surface, AVFrame* avFrame, int64_t& framePts, int64_t& frameDuration) override;
    HRESULT CreateNextSampleBuffer(IBuffer* buffer, int64_t& pts, int64_t& duration, IDirect3DSurface* surface) override
    {
        // Bale: a failed staged stream decodes nothing more (no sample, no retries).
        auto fatalHr = FatalError();
        if (FAILED(fatalHr)) return fatalHr;
        auto hr = UncompressedSampleProvider::CreateNextSampleBuffer(buffer, pts, duration, surface);
        // End-of-stream releases grain resources without dropping MF's outstanding samples.
        if (hr != S_OK && upload) upload->EndGrain();
        return hr;
    }
    virtual HRESULT SetSampleProperties(winrt::Windows::Media::Core::MediaStreamSample  const& sample) override;
    void ReadFrameProperties(AVFrame* avFrame, int64_t& framePts);
    void CheckFrameSize(AVFrame* avFrame);
    AVPixelFormat GetOutputPixelFormat() { return m_OutputPixelFormat; }
    // Shared with the pre-open grain decision; no duplicate output-format policy.
    static AVPixelFormat SelectOutputPixelFormat(AVPixelFormat input, bool direct, MediaSourceConfig const& config);
    static bool ConversionNeedsTenBitOutput(AVPixelFormat input);
    HRESULT FatalError() const override { return fatal.load(); }
    BaleFilmGrain FilmGrain;
    int TargetWidth = 0;
    int TargetHeight = 0;
    // Bale: 1 = GPU film grain on the staged D3D11 upload (FilmGrain.mode 3, decided before the
    // decoder opened; dav1d exports the grain). The CPU converts each frame into a STAGING texture and
    // the D3D11 grain pass draws it into the MF texture; no D3D12. Failures after the
    // open fail the stream (FatalError), since dav1d cannot apply the grain itself any more.
    int StagedGrain = 0;
    // Bale: runs a processing stage (tone map, downscale, dither) on the software frames, as the D3D11
    // provider does on hardware frames. Before the stream descriptor is created: swscale converts each
    // frame into a STAGING texture of the stage's input format (NV12 for 8-bit when the stage reads it,
    // else P010), and the stage writes the processed output on the upload device. The stage's
    // failures fail the stream (FatalError), never an unprocessed frame. False (no stage) when the
    // stage can't take the stream. outputDepth: as D3D11VideoSampleProvider's.
    bool SetSoftwareStage(std::unique_ptr<VideoFrameProcessor> processor, int targetWidth, int targetHeight, int outputDepth);
    bool HasSoftwareStage() const { return softwareStage != nullptr; }
    BYTE* TargetBuffer = NULL;

    // Bale: independent of SetHardwareDevice/AVHWDeviceContext; never changes the decoder engine.
    // S_FALSE for a stream with neither staged grain nor a software stage (no uploader); failures latch
    // FatalError.
    HRESULT SetUploadDevice(winrt::com_ptr<ID3D11Device> newDevice, winrt::com_ptr<ID3D11DeviceContext> newContext, int variant);
    void DisableUpload(HRESULT hr);
    MediaStreamSample CreateSurfaceSample(IDirect3DSurface const& surface, TimeSpan position) override
    {
        if (uploadSample)
        {
            auto sample = uploadSample;
            uploadSample = nullptr;
            return sample;
        }
        return MediaSampleProvider::CreateSurfaceSample(surface, position);
    }

    virtual void NotifyCreateSource() override
    {
        if (VideoInfo().FramesPerSecondOverride() > 0 && VideoInfo().FramesPerSecond() > 0)
        {
            timeBaseFactor *= VideoInfo().FramesPerSecond() / VideoInfo().FramesPerSecondOverride();
        }

        UncompressedSampleProvider::NotifyCreateSource();
    }

    virtual void InitializeStreamInfo() override
    {
        MediaSampleProvider::InitializeStreamInfo();

        auto videoStreamInfoImpl = videoStreamInfo.as<implementation::VideoStreamInfo>();

        videoStreamInfoImpl->SetHasHdrMetadata(hasHdrMetadata);
        videoStreamInfoImpl->SetIsHdrActive(isHdrActive);
    }

protected:
    // Processed output: the software stage's (SetSoftwareStage) unless a subclass has its own.
    virtual bool HasProcessedOutput() const { return softwareStage != nullptr; }
    virtual AVPixelFormat ProcessedOutputPixelFormat() const { return stageOutputP010 ? AV_PIX_FMT_P010LE : AV_PIX_FMT_NV12; }
    // Processed output size; default: the stage's, else the decoded size (unchanged).
    virtual void ProcessedOutputSize(int& width, int& height) const
    {
        if (!softwareStage) return;
        width = stageOutputWidth;
        height = stageOutputHeight;
    }
    virtual void AddProcessedOutputAttributes(winrt::Windows::Media::MediaProperties::MediaPropertySet const& properties) const
    {
        if (softwareStage) softwareStage->DescribeOutput(properties);
    }
    HRESULT LatchFatalError(HRESULT hr)
    {
        if (SUCCEEDED(hr)) hr = E_UNEXPECTED;
        HRESULT expected = S_OK;
        fatal.compare_exchange_strong(expected, hr);
        return fatal.load();
    }

private:
    std::shared_ptr<BaleD3D11Upload> upload;
    MediaStreamSample uploadSample{ nullptr };
    // First fatal output failure, S_OK until then. Written on the serialized producer or
    // in OnStarting/device checks (decode-ahead paused); read by FFmpegMediaSource.
    std::atomic<HRESULT> fatal{ S_OK };
    HRESULT Fail(HRESULT hr, const char* reason);
    void SelectOutputFormat();
    HRESULT InitializeScalerIfRequired(AVFrame* avFrame);
    HRESULT FillLinesAndBuffer(int* linesize, BYTE** data, AVBufferRef** buffer, int width, int height, bool isSourceBuffer);
    AVBufferRef* AllocateBuffer(int requestedSize, AVBufferPool** bufferPool, int* bufferPoolSize);
    static int get_buffer2(AVCodecContext* avCodecContext, AVFrame* frame, int flags);
    HRESULT StagedGrainFrame(AVFrame* avFrame, IDirect3DSurface* surface, int64_t& framePts);
    HRESULT SoftwareStageFrame(AVFrame* avFrame, IDirect3DSurface* surface, int64_t& framePts);
    std::unique_ptr<VideoFrameProcessor> softwareStage;
    int stageSourceWidth = 0;
    int stageSourceHeight = 0;
    int stageOutputWidth = 0;
    int stageOutputHeight = 0;
    bool stageOutputP010 = false;
    DXGI_FORMAT stageInputFormat = DXGI_FORMAT_UNKNOWN;
    AVPixelFormat stageInputPixelFormat = AV_PIX_FMT_NONE;
    SwsContext* stageScaler = nullptr;
    ThreadedScaler threadedScaler; // conversions beyond a 4:2:0 8-bit interleave (both paths)
    bool stageLogged = false;
    unsigned stageFrames = 0;
    bool stagedGrainLogged = false;
    unsigned stagedGrainFrames = 0;     // Frames out through the staged upload.
    unsigned stagedGrainAppliedFrames = 0; // Of those, with grain applied.

    winrt::hstring outputMediaSubtype{};
    int outputWidth = 0;
    int outputHeight = 0;
    int outputFrameHeight = 0;
    int outputFrameWidth = 0;
    bool outputDirectBuffer = 0;
    bool applyHdrColorInfo = false;

    AVBufferPool* sourceBufferPool = NULL;
    int sourceBufferPoolSize = 0;
    AVBufferPool* targetBufferPool = NULL;
    int targetBufferPoolSize = 0;
    AVPixelFormat m_OutputPixelFormat = AVPixelFormat::AV_PIX_FMT_NONE;
    SwsContext* m_pSwsCtx = NULL;
    bool m_interlaced_frame = 0;
    bool m_top_field_first = 0;
    AVChromaLocation m_chroma_location = AVChromaLocation::AVCHROMA_LOC_UNSPECIFIED;
    bool hasFirstInterlacedFrame = 0;
    winrt::Windows::Foundation::IInspectable maxCLL = { nullptr };
    winrt::Windows::Foundation::IInspectable maxFALL = { nullptr };
    winrt::Windows::Foundation::IInspectable minLuminance = { nullptr };
    winrt::Windows::Foundation::IInspectable maxLuminance = { nullptr };
    winrt::Windows::Foundation::IInspectable customPrimaries = { nullptr };
    bool hasHdrMetadata = false;
    bool isHdrActive = false;
};

