#include "pch.h"
#include "FFmpegMediaSource.h"
#include "LanguageTagConverter.h"
#include "winrt/impl/Windows.Storage.Streams.0.h"
#include "FFmpegMediaSource.g.cpp"
#include "D3D11VideoSampleProvider.h"
#include "H264AVCSampleProvider.h"
#include "UncompressedAudioSampleProvider.h"
#include "UncompressedVideoSampleProvider.h"
#include "HEVCSampleProvider.h"
#include "NALPacketSampleProvider.h"
#include "CodecChecker.h"
#include "MediaSampleProvider.h"
#include "SubtitleProviderSsaAss.h"
#include "SubtitleProviderBitmap.h"
#include "FFmpegReader.h"
#include "PlatformInfo.h"
#include "BaleThreadBoost.h"
#include "Eac3Joc.h"
#include "BaleToneMap.h"
#include "BaleTrueHd.h"
#include "BaleAlac.h"
#include "BaleMpa.h"
#include "BaleCodecPar.h"
#include "BaleDemux.h"
#include "BaleDemuxContext.h"
#include "BaleDemuxPackets.h"
#include "BaleDemuxReader.h"
#include "PacketSourceReader.h"
#include "BaleStackTrace.h"
#include "BalePcm.h"
#include "BaleFlac.h"
#include "BaleOpus.h"
#include "BaleVorbis.h"
#include "BaleAudioTap.h"
#include "GpuDecoderSampleProvider.h"
#include "BaleRav1g.h"
#include "D3D11DecoderPoolSize.h"
#include "D3D12VideoDecodeProbe.h"
// Bale: Media Foundation error codes for video streams Bale refuses at open.
#include <mferror.h>
#include <atomic>
#include <chrono>
#include <thread>

#ifdef Win32
#include <winrt/Microsoft.Graphics.Display.h>
#endif

void free_buffer(void* lpVoid);

// Bale: thread-attach hook for BaleThreadBoost (no other DllMain exists in this module).
extern "C" BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID)
{
    if (reason == DLL_THREAD_ATTACH)
    {
        BaleThreadBoost::OnThreadAttach();
    }
    return TRUE;
}

namespace winrt::FFmpegInteropX::implementation
{
    using namespace Windows::Foundation;
    using namespace Windows::Storage::Streams;
    using namespace Windows::Media::Playback;

    // Static functions passed to FFmpeg
    static int FileStreamRead(void* ptr, uint8_t* buf, int bufSize);
    static int InputStreamRead(void* ptr, uint8_t* buf, int bufSize);
    static int64_t FileStreamSeek(void* ptr, int64_t pos, int whence);
    static int IsShuttingDown(void* ptr);

    // Flag for ffmpeg global setup
    static bool isRegistered = false;
    std::mutex isRegisteredMutex;

    FFmpegMediaSource::FFmpegMediaSource(winrt::com_ptr<MediaSourceConfig> const& interopConfig,
         uint64_t windowId, bool useHdr)
        : config(interopConfig)
        , isFirstSeek(true)
        , windowId(windowId)
        , useHdr(useHdr)
    {
        avDict = NULL;
        avHardwareContext = NULL;
        avHardwareContextDefault = NULL;
        device = NULL;
        deviceContext = NULL;
        deviceHandle = NULL;
        deviceManager = NULL;

        if (!isRegistered)
        {
            std::lock_guard lock(isRegisteredMutex);
            if (!isRegistered)
            {
                LanguageTagConverter::Initialize();
                isRegistered = true;
            }
        }
        audioStrInfos = winrt::single_threaded_observable_vector<winrt::FFmpegInteropX::AudioStreamInfo>();
        subtitleStrInfos = winrt::single_threaded_observable_vector<winrt::FFmpegInteropX::SubtitleStreamInfo>();
        videoStrInfos = winrt::single_threaded_observable_vector<winrt::FFmpegInteropX::VideoStreamInfo>();
        if (!config->IsExternalSubtitleParser && !config->IsFrameGrabber)
        {
            metadata = std::shared_ptr<MediaMetadata>(new MediaMetadata());
        }
    }

    FFmpegMediaSource::~FFmpegMediaSource()
    {
        Close();
    }

    winrt::com_ptr<FFmpegMediaSource> FFmpegMediaSource::CreateFromStream(
        IRandomAccessStream const& stream,
        winrt::com_ptr<MediaSourceConfig> const& config,
        uint64_t windowId,
        bool useHdr)
    {
        auto interopMSS = winrt::make_self<FFmpegMediaSource>(config, windowId, useHdr);
        auto hr = interopMSS->CreateMediaStreamSource(stream);
        if (!SUCCEEDED(hr))
        {
            throw_hresult(hr);
        }
        return interopMSS;
    }

    winrt::com_ptr<FFmpegMediaSource> FFmpegMediaSource::CreateFromInputStream(
        IInputStream const& stream,
        winrt::com_ptr<MediaSourceConfig> const& config,
        uint64_t windowId,
        bool useHdr)
    {
        auto interopMSS = winrt::make_self<FFmpegMediaSource>(config, windowId, useHdr);
        auto hr = interopMSS->CreateMediaStreamSource(stream);
        if (!SUCCEEDED(hr))
        {
            throw_hresult(hr);
        }
        return interopMSS;
    }

    winrt::com_ptr<FFmpegMediaSource> FFmpegMediaSource::CreateFromUri(
        hstring const& uri,
        winrt::com_ptr<MediaSourceConfig> const& config,
        uint64_t windowId,
        bool useHdr)
    {
        auto interopMSS = winrt::make_self<FFmpegMediaSource>(config, windowId, useHdr);
        auto hr = interopMSS->CreateMediaStreamSource(uri);
        if (!SUCCEEDED(hr))
        {
            throw_hresult(hr);
        }
        return interopMSS;
    }

    HRESULT FFmpegMediaSource::CreateMediaStreamSource(IRandomAccessStream const& stream)
    {
        HRESULT hr = S_OK;
        if (!stream)
        {
            hr = E_INVALIDARG;
        }

        if (SUCCEEDED(hr))
        {
            // Convert asynchronous IRandomAccessStream to synchronous IStream. This API requires shcore.h and shcore.lib
            //
            //
            hr = CreateStreamOverRandomAccessStream(reinterpret_cast<::IUnknown*>(winrt::get_abi(stream)), IID_PPV_ARGS(&fileStreamData));
            baleDemuxSource = stream;

        }

        unsigned char* fileStreamBuffer = NULL;
        if (SUCCEEDED(hr))
        {
            // Setup FFmpeg custom IO to access file as stream. This is necessary when accessing any file outside of app installation directory and appdata folder.
            // Credit to Philipp Sch http://www.codeproject.com/Tips/489450/Creating-Custom-FFmpeg-IO-Context
            fileStreamBuffer = (unsigned char*)av_malloc(config->General().FileStreamReadSize());
            if (fileStreamBuffer == nullptr)
            {
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            avIOCtx = avio_alloc_context(fileStreamBuffer, config->General().FileStreamReadSize(), 0, (void*)winrt::get_abi(this), FileStreamRead, 0, FileStreamSeek);
            if (avIOCtx == nullptr)
            {
                av_free(fileStreamBuffer);
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            avFormatCtx = avformat_alloc_context();
            if (avFormatCtx == nullptr)
            {
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            // Populate AVDictionary avDict based on PropertySet ffmpegOptions. List of options can be found in https://www.ffmpeg.org/ffmpeg-protocols.html
            hr = ParseOptions(config->FFmpegOptions());
        }


        if (SUCCEEDED(hr))
        {
            // Populate AVDictionary avDict based on additional ffmpegOptions. List of options can be found in https://www.ffmpeg.org/ffmpeg-protocols.html
            hr = ParseOptions(config->AdditionalFFmpegSubtitleOptions);
        }

        if (SUCCEEDED(hr))
        {
            // Register callback for fast dispose
            avFormatCtx->interrupt_callback.callback = IsShuttingDown;
            avFormatCtx->interrupt_callback.opaque = this;
        }

        // Bale: a packet source the app supplies, in place of libavformat and of the stream.
        if (SUCCEEDED(hr) && UsePacketSource())
        {
            hr = OpenPacketSource();
        }
        // Bale: bale_gpu's container demuxer in place of libavformat's.
        else if (SUCCEEDED(hr) && baleDemux == 2 && !config->IsFrameGrabber && !config->IsExternalSubtitleParser)
        {
            hr = OpenBaleDemux();
        }

        if (SUCCEEDED(hr) && !baleDemuxReader && !packetSourceReader)
        {
            avFormatCtx->pb = avIOCtx;
            avFormatCtx->flags |= AVFMT_FLAG_CUSTOM_IO;
            // Open media file using custom IO setup above instead of using file name. Opening a file using file name will invoke fopen C API call that only have
            // access within the app installation directory and appdata folder. Custom IO allows access to file selected using FilePicker dialog.
            if (avformat_open_input(&avFormatCtx, "", NULL, &avDict) < 0)
            {
                hr = E_FAIL; // Error opening file
            }

            // avDict is not NULL only when there is an issue with the given ffmpegOptions such as invalid key, value type etc. Iterate through it to see which one is causing the issue.
            if (avDict != nullptr)
            {
                DebugMessage(L"Invalid FFmpeg option(s)");
                av_dict_free(&avDict);

                avDict = nullptr;
            }
        }

        if (SUCCEEDED(hr))
        {
            hr = InitFFmpegContext();
        }

        return hr;
    }

    HRESULT FFmpegMediaSource::CreateMediaStreamSource(IInputStream const& stream)
    {
        HRESULT hr = S_OK;
        if (!stream)
        {
            hr = E_INVALIDARG;
        }

        inputStream = stream;

        unsigned char* fileStreamBuffer = NULL;
        if (SUCCEEDED(hr))
        {
            // Setup FFmpeg custom IO to access file as stream. This is necessary when accessing any file outside of app installation directory and appdata folder.
            // Credit to Philipp Sch http://www.codeproject.com/Tips/489450/Creating-Custom-FFmpeg-IO-Context
            fileStreamBuffer = (unsigned char*)av_malloc(config->General().FileStreamReadSize());
            if (fileStreamBuffer == nullptr)
            {
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            avIOCtx = avio_alloc_context(fileStreamBuffer, config->General().FileStreamReadSize(), 0, (void*)winrt::get_abi(this), InputStreamRead, 0, 0);
            if (avIOCtx == nullptr)
            {
                av_free(fileStreamBuffer);
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            avFormatCtx = avformat_alloc_context();
            if (avFormatCtx == nullptr)
            {
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            // Populate AVDictionary avDict based on PropertySet ffmpegOptions. List of options can be found in https://www.ffmpeg.org/ffmpeg-protocols.html
            hr = ParseOptions(config->FFmpegOptions());
        }


        if (SUCCEEDED(hr))
        {
            // Populate AVDictionary avDict based on additional ffmpegOptions. List of options can be found in https://www.ffmpeg.org/ffmpeg-protocols.html
            hr = ParseOptions(config->AdditionalFFmpegSubtitleOptions);
        }

        if (SUCCEEDED(hr))
        {
            // Register callback for fast dispose
            avFormatCtx->interrupt_callback.callback = IsShuttingDown;
            avFormatCtx->interrupt_callback.opaque = this;
        }

        // Bale: a packet source stands in for a seekable stream.
        if (SUCCEEDED(hr) && UsePacketSource())
        {
            hr = E_INVALIDARG;
        }

        if (SUCCEEDED(hr))
        {
            avFormatCtx->pb = avIOCtx;
            avFormatCtx->flags |= AVFMT_FLAG_CUSTOM_IO;
            // Open media file using custom IO setup above instead of using file name. Opening a file using file name will invoke fopen C API call that only have
            // access within the app installation directory and appdata folder. Custom IO allows access to file selected using FilePicker dialog.
            if (avformat_open_input(&avFormatCtx, "", NULL, &avDict) < 0)
            {
                hr = E_FAIL; // Error opening file
            }

            // avDict is not NULL only when there is an issue with the given ffmpegOptions such as invalid key, value type etc. Iterate through it to see which one is causing the issue.
            if (avDict != nullptr)
            {
                DebugMessage(L"Invalid FFmpeg option(s)");
                av_dict_free(&avDict);

                avDict = nullptr;
            }
        }

        if (SUCCEEDED(hr))
        {
            hr = InitFFmpegContext();
        }

        return hr;
    }

    HRESULT FFmpegMediaSource::CreateMediaStreamSource(hstring const& uri)
    {
        HRESULT hr = S_OK;
        if (uri.empty())
        {
            hr = E_INVALIDARG;
        }

        if (SUCCEEDED(hr))
        {
            avFormatCtx = avformat_alloc_context();
            if (avFormatCtx == nullptr)
            {
                hr = E_OUTOFMEMORY;
            }
        }

        if (SUCCEEDED(hr))
        {
            // Populate AVDictionary avDict based on PropertySet ffmpegOptions. List of options can be found in https://www.ffmpeg.org/ffmpeg-protocols.html
            hr = ParseOptions(config->FFmpegOptions());
        }

        if (SUCCEEDED(hr))
        {
            // Register callback for fast dispose
            avFormatCtx->interrupt_callback.callback = IsShuttingDown;
            avFormatCtx->interrupt_callback.opaque = this;
        }

        // Bale: a packet source stands in for a stream, not for a URI.
        if (SUCCEEDED(hr) && UsePacketSource())
        {
            hr = E_INVALIDARG;
        }

        if (SUCCEEDED(hr))
        {
            auto charStr = StringUtils::PlatformStringToUtf8String(uri);

            // Open media in the given URI using the specified options
            if (avformat_open_input(&avFormatCtx, charStr.c_str(), NULL, &avDict) < 0)
            {
                hr = E_FAIL; // Error opening file
            }

            // avDict is not NULL only when there is an issue with the given ffmpegOptions such as invalid key, value type etc. Iterate through it to see which one is causing the issue.
            if (avDict != nullptr)
            {
                DebugMessage(L"Invalid FFmpeg option(s)");
                av_dict_free(&avDict);
                avDict = nullptr;
            }
        }

        if (SUCCEEDED(hr))
        {
            hr = InitFFmpegContext();
        }

        return hr;
    }

    void FFmpegMediaSource::OnPresentationModeChanged(MediaPlaybackTimedMetadataTrackList const& sender, TimedMetadataPresentationModeChangedEventArgs const& args)
    {
        UNREFERENCED_PARAMETER(sender);
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        int index = 0;
        for (auto& stream : subtitleStreamProviders)
        {
            if (stream->SubtitleTrack == args.Track())
            {
                auto mode = args.NewPresentationMode();
                if (mode == TimedMetadataTrackPresentationMode::Disabled || mode == TimedMetadataTrackPresentationMode::Hidden)
                {
                    stream->DisableStream();
                }
                else
                {
                    stream->EnableStream();
                }
            }
            index++;
        }
    }

    void FFmpegMediaSource::OnAudioTracksChanged(MediaPlaybackItem const& sender, IVectorChangedEventArgs const& args)
    {
        UNREFERENCED_PARAMETER(args);
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        if (sender.AudioTracks().Size() == AudioStreams().Size())
        {
            for (unsigned int i = 0; i < AudioStreams().Size(); i++)
            {
                auto track = sender.AudioTracks().GetAt(i);
                auto info = AudioStreams().GetAt(i);
                if (!info.Name().empty())
                {
                    track.Label(info.Name());
                }
                else if (!info.Language().empty())
                {
                    track.Label(info.Language());
                }
            }
        }
    }

    void FFmpegMediaSource::InitializePlaybackItem(MediaPlaybackItem const& playbackItem)
    {
        audioTracksChangedToken = playbackItem.AudioTracksChanged({ get_weak(), &FFmpegInteropX::implementation::FFmpegMediaSource::OnAudioTracksChanged });
        subtitlePresentationModeChangedToken = playbackItem.TimedMetadataTracks().PresentationModeChanged({ get_weak(), &FFmpegInteropX::implementation::FFmpegMediaSource::OnPresentationModeChanged });

        if (config->Subtitles().AutoSelectForcedSubtitles())
        {
            int index = 0;
            for (auto stream : subtitleStreamInfos)
            {
                if (stream.IsForced())
                {
                    playbackItem.TimedMetadataTracks().SetPresentationMode(index, TimedMetadataTrackPresentationMode::PlatformPresented);
                    break;
                }

                index++;
            }
        }

        for (auto& stream : subtitleStreamProviders)
        {
            stream->PlaybackItemWeak = playbackItem;
        }

        playbackItemWeak = playbackItem;
    }

    IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> FFmpegMediaSource::CreateFromStreamInternalAsync(
        IRandomAccessStream stream, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId)
    {
        winrt::apartment_context caller; // Capture calling context.
        auto configImpl = config.as<winrt::FFmpegInteropX::implementation::MediaSourceConfig>();
        bool useHdr = false;
        CheckUseHdr(configImpl, IsOnUIThread(), useHdr, windowId);
        co_await winrt::resume_background();
        auto result = CreateFromStream(stream, configImpl, windowId, useHdr);
        co_await caller;
        co_return result.as<FFmpegInteropX::FFmpegMediaSource>();
    }

    IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> FFmpegMediaSource::CreateFromInputStreamInternalAsync(
        IInputStream stream, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId)
    {
        winrt::apartment_context caller; // Capture calling context.
        auto configImpl = config.as<winrt::FFmpegInteropX::implementation::MediaSourceConfig>();
        bool useHdr = false;
        CheckUseHdr(configImpl, IsOnUIThread(), useHdr, windowId);
        co_await winrt::resume_background();
        auto result = CreateFromInputStream(stream, configImpl, windowId, useHdr);
        co_await caller;
        co_return result.as<FFmpegInteropX::FFmpegMediaSource>();
    }

    IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> FFmpegMediaSource::CreateFromUriInternalAsync(
        hstring uri, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId)
    {
        winrt::apartment_context caller; // Capture calling context.
        auto configImpl = config.as<winrt::FFmpegInteropX::implementation::MediaSourceConfig>();
        bool useHdr = false;
        CheckUseHdr(configImpl, IsOnUIThread(), useHdr, windowId);
        co_await winrt::resume_background();
        auto result = CreateFromUri(uri, configImpl, windowId, useHdr);
        co_await caller;
        co_return result.as<FFmpegInteropX::FFmpegMediaSource>();
    }

    bool FFmpegMediaSource::IsOnUIThread()
    {
#ifdef Win32
        if (PlatformInfo::IsWinUI())
        {
            return DispatcherQueue::GetForCurrentThread() != nullptr;
        }
        return winrt::Windows::System::DispatcherQueue::GetForCurrentThread() != nullptr;
#else
        return DispatcherQueue::GetForCurrentThread() != nullptr;
#endif
    }

    static int is_hwaccel_pix_fmt(enum AVPixelFormat pix_fmt)
    {
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(pix_fmt);
        return desc->flags & AV_PIX_FMT_FLAG_HWACCEL;
    }

    static AVPixelFormat get_format(struct AVCodecContext* s, const enum AVPixelFormat* fmt)
    {
        AVPixelFormat result_sw = (AVPixelFormat)-1;
        AVPixelFormat result_hw = (AVPixelFormat)-1;
        AVPixelFormat format;
        int index = 0;
        do
        {
            format = fmt[index++];

            //		
            if (format != -1)
            {
                if (s->hw_device_ctx && format == AV_PIX_FMT_D3D11)
                {
                    // we only support D3D11 HW format (not D3D11_VLD)
                    result_hw = format;
                }
                else if (result_sw == -1 && !is_hwaccel_pix_fmt(format))
                {
                    // take first non hw accelerated format
                    result_sw = format;
                }
                else if (format == AV_PIX_FMT_NV12 && result_sw != AV_PIX_FMT_YUVA420P)
                {
                    // switch SW format to NV12 if available, unless this is an alpha channel file
                    result_sw = format;
                }
            }
        } while (format != -1);


        if (result_hw != -1)
        {
            return result_hw;
        }
        else
        {
            return result_sw;
        }
    }

    // Bale: opens fileStreamData with bale_demux and replaces avFormatCtx by a context built from it. When that
    // fails, the stream is back at its start for libavformat; an error is returned only if it cannot go back.
    HRESULT FFmpegMediaSource::OpenBaleDemux()
    {
        AVFormatContext* context = nullptr;
        baleDemuxReader = BaleDemuxReader::Open(fileStreamData, baleDemuxFormats,
            config->Subtitles().UseEmbeddedSubtitleFonts(), avFormatCtx->interrupt_callback, &context);
        if (!baleDemuxReader)
        {
            return fileStreamData->Seek(LARGE_INTEGER{}, STREAM_SEEK_SET, nullptr);
        }
        avformat_free_context(avFormatCtx);
        avFormatCtx = context;
        av_dict_free(&avDict); // libavformat's options
        return S_OK;
    }

    bool FFmpegMediaSource::UsePacketSource() const
    {
        return (packetSourceApi != 0 || packetSource != 0) && !config->IsFrameGrabber && !config->IsExternalSubtitleParser;
    }

    // Bale: replaces avFormatCtx by a context built from the app's packet source. There is no fallback: without it
    // there is nothing to play.
    HRESULT FFmpegMediaSource::OpenPacketSource()
    {
        if (packetSourceApi == 0 || packetSource == 0) return E_INVALIDARG;
        avformat_free_context(avFormatCtx);
        avFormatCtx = nullptr;
        av_dict_free(&avDict); // libavformat's options
        int result = PacketSourceReader::Open(reinterpret_cast<const huitzil_pks_api*>(packetSourceApi),
            reinterpret_cast<huitzil_pks_source*>(packetSource), BaleCodecParExports::Get().video, packetSourceReader, &avFormatCtx);
        if (result >= 0) return S_OK;
        if (result == AVERROR(EINVAL)) return E_INVALIDARG;
        if (result == AVERROR(ENOMEM)) return E_OUTOFMEMORY;
        return result == AVERROR_EXIT ? E_ABORT : E_FAIL;
    }

    HRESULT FFmpegMediaSource::InitFFmpegContext()
    {
        HRESULT hr = S_OK;

        if (SUCCEEDED(hr) && !baleDemuxReader && !packetSourceReader)
        {
            if (avformat_find_stream_info(avFormatCtx, NULL) < 0)
            {
                hr = E_FAIL; // Error finding info
            }
        }

        // Bale: shadow comparison of bale_gpu's container demuxer; libavformat keeps demuxing.
        std::unique_ptr<BaleDemux::Session> baleDemuxSession;
        if (SUCCEEDED(hr) && baleDemux == 1 && !packetSourceReader)
        {
            BaleDemux::Shadow(avFormatCtx, fileStreamData.get(), baleDemuxSource, baleDemuxFormats,
                baleDemuxPackets > 0 ? &baleDemuxSession : nullptr, config->Subtitles().UseEmbeddedSubtitleFonts());
        }

        if (SUCCEEDED(hr))
        {
            m_pReader = std::shared_ptr<FFmpegReader>(new FFmpegReader(avFormatCtx, &sampleProviders, config.as<FFmpegInteropX::MediaSourceConfig>()));
            if (m_pReader == nullptr)
            {
                hr = E_OUTOFMEMORY;
            }
            else if (packetSourceReader)
            {
                m_pReader->SetPacketReader(packetSourceReader);
            }
            else if (baleDemuxReader)
            {
                m_pReader->SetPacketReader(baleDemuxReader);
            }
            else if (baleDemuxSession)
            {
                // Before the first av_read_frame: both demuxers start at the first packet.
                baleDemuxPacketShadow = BaleDemuxPackets::Start(std::move(baleDemuxSession), avFormatCtx,
                    baleDemuxPackets, baleDemuxSeekPackets);
                if (baleDemuxPacketShadow) m_pReader->SetBaleDemuxTap(baleDemuxPacketShadow);
            }
        }

        // do not use start time for pure subtitle files
        if (config->IsExternalSubtitleParser && avFormatCtx->nb_streams == 1)
        {
            avFormatCtx->start_time = AV_NOPTS_VALUE;
        }

        const AVCodec* avVideoCodec;
        auto videoStreamIndex = av_find_best_stream(avFormatCtx, AVMEDIA_TYPE_VIDEO, -1, -1, &avVideoCodec, 0);
        auto audioStreamIndex = av_find_best_stream(avFormatCtx, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
        // Bale: open with the app's chosen audio track when it names an audio stream, so no track
        // switch is needed right after open; otherwise FFmpeg's best stream. bale_audio_ordinal counts
        // the audio streams in demux order (every AVMEDIA_TYPE_AUDIO stream, also one that turns out
        // not to open).
        int baleChosenAudio = -1;
        if (baleAudioOrdinal >= 0)
        {
            int ordinal = 0;
            for (int index = 0; index < static_cast<int>(avFormatCtx->nb_streams); index++)
            {
                if (avFormatCtx->streams[index]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
                if (ordinal++ == baleAudioOrdinal)
                {
                    baleChosenAudio = index;
                    break;
                }
            }
            av_log(nullptr, AV_LOG_INFO, "Bale audio: open with audio ordinal %d %s stream %d (best stream %d)\n", baleAudioOrdinal,
                baleChosenAudio >= 0 ? "as the default track:" : "ignored, out of range; audio streams:",
                baleChosenAudio >= 0 ? baleChosenAudio : ordinal, audioStreamIndex);
        }
        if (baleChosenAudio >= 0) audioStreamIndex = baleChosenAudio;
        auto subtitleStreamIndex = av_find_best_stream(avFormatCtx, AVMEDIA_TYPE_SUBTITLE, -1, -1, NULL, 0);

        attachedFileHelper = shared_ptr<AttachedFileHelper>(new AttachedFileHelper(config.as<winrt::FFmpegInteropX::MediaSourceConfig>()));

        // first parse attached files, so they are available for subtitle streams during initialize
        if (config->Subtitles().UseEmbeddedSubtitleFonts())
        {
            for (unsigned int index = 0; index < avFormatCtx->nb_streams; index++)
            {
                auto avStream = avFormatCtx->streams[index];
                if (avStream->codecpar->codec_type == AVMEDIA_TYPE_ATTACHMENT)
                {
                    auto fileName = av_dict_get(avStream->metadata, "filename", NULL, 0);
                    auto mimetype = av_dict_get(avStream->metadata, "mimetype", NULL, 0);
                    if (fileName && avStream->codecpar->extradata && avStream->codecpar->extradata_size > 0)
                    {
                        auto name = StringUtils::Utf8ToPlatformString(fileName->value);
                        auto mime = mimetype ? StringUtils::Utf8ToPlatformString(mimetype->value) : L"";

                        auto file = std::shared_ptr<AttachedFile>(new AttachedFile(name, mime, avStream));
                        attachedFileHelper->AddAttachedFile(file);
                    }
                }
            }
        }

        // Bale: before the loop sets every stream to discard, which some demuxers apply to the packets they read.
        if (baleSystemDecoderDolby == 2 && m_pReader && !config->IsFrameGrabber && !config->IsExternalSubtitleParser)
        {
            DecideSystemDolby();
        }

        bool videoRefused = false;
        for (int index = 0; index < (int)avFormatCtx->nb_streams; index++)
        {
            auto avStream = avFormatCtx->streams[index];
            avStream->discard = AVDISCARD_ALL; // all streams are disabled until we enable them

            std::shared_ptr<MediaSampleProvider> stream = nullptr;

            if (avStream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && !config->IsFrameGrabber && !config->IsExternalSubtitleParser)
            {
                stream = CreateAudioStream(avStream, index);
                if (stream)
                {
                    if (index == audioStreamIndex)
                    {
                        stream->AudioInfo().as<implementation::AudioStreamInfo>()->SetDefault();
                        currentAudioStream = stream;
                        audioStrInfos.InsertAt(0, stream->AudioInfo());
                        audioStreams.insert(audioStreams.begin(), stream);
                    }
                    else
                    {
                        audioStrInfos.Append(stream->AudioInfo());
                        audioStreams.push_back(stream);
                    }
                }
            }
            else if (avStream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && avStream->disposition == AV_DISPOSITION_ATTACHED_PIC && !thumbnailData && !config->IsExternalSubtitleParser)
            {
                thumbnailData = ExtractThumbnail(avStream);
            }
            else if (avStream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !config->IsExternalSubtitleParser)
            {
                // Bale: shadow comparison of bale_gpu's video parameter parser; changes nothing.
                if (baleCodecPar == 1) BaleCodecPar::Shadow(avFormatCtx, avStream, index);
                stream = CreateVideoStream(avStream, index);
                // Bale: a refused default video stream fails the open, so the app replans.
                if (!stream && baleVideoRefused)
                {
                    videoRefused = true;
                    if (index == videoStreamIndex) hr = MF_E_UNSUPPORTED_FORMAT;
                }
                if (stream)
                {
                    // Bale: in-band captions of every video stream (each route) go to the app's caption
                    // decoder bound to bale_cc_sink (BaleCaptionSink.h); only the playing stream reads packets.
                    if (baleCcSink > 0 && !config->IsFrameGrabber)
                    {
                        stream->CaptionTap.Enable(static_cast<uint64_t>(baleCcSink), avStream->codecpar);
                    }
                    if (index == videoStreamIndex)
                    {
                        stream->VideoInfo().as<implementation::VideoStreamInfo>()->isDefault = true;
                        currentVideoStream = stream;
                        videoStreams.insert(videoStreams.begin(), stream);
                        videoStrInfos.InsertAt(0, stream->VideoInfo());
                    }
                    else
                    {
                        videoStreams.push_back(stream);
                        videoStrInfos.Append(stream->VideoInfo());
                    }
                }
            }
            else if (avStream->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE)
            {
                stream = CreateSubtitleSampleProvider(avStream, index);
                if (stream)
                {
                    if (index == subtitleStreamIndex)
                    {
                        stream->SubtitleInfo().as<implementation::SubtitleStreamInfo>()->SetDefault();
                        subtitleStrInfos.InsertAt(0, stream->SubtitleInfo());
                        subtitleStreamProviders.insert(subtitleStreamProviders.begin(), (std::reinterpret_pointer_cast<SubtitleProvider>(stream)));
                    }
                    else
                    {
                        subtitleStrInfos.Append(stream->SubtitleInfo());
                        subtitleStreamProviders.push_back((std::reinterpret_pointer_cast<SubtitleProvider>(stream)));
                    }

                    // enable all subtitle streams for external subtitle parsing
                    if (config->IsExternalSubtitleParser)
                    {
                        (std::reinterpret_pointer_cast<SubtitleProvider>(stream))->EnableStream();
                    }
                }
            }

            sampleProviders.push_back(stream);
        }

        if (baleChosenAudio >= 0 && !currentAudioStream)
        {
            // The chosen stream could not be opened (no decoder): it is not in the track list.
            av_log(nullptr, AV_LOG_WARNING, "Bale audio: chosen stream %d did not open; the first audio track plays\n", baleChosenAudio);
        }
        if (!currentAudioStream && audioStreams.size() > 0)
        {
            currentAudioStream = audioStreams[0];
        }
        if (!currentVideoStream && videoStreams.size() > 0)
        {
            currentVideoStream = videoStreams[0];
        }
        // Bale: never open audio-only because every video stream was refused.
        if (videoRefused && videoStreams.empty() && SUCCEEDED(hr))
        {
            hr = MF_E_UNSUPPORTED_FORMAT;
        }

        if (currentVideoStream)
        {
            currentVideoStream->EnableStream();
            currentVideoStreamInfo = currentVideoStream->VideoInfo();
        }

        if (currentAudioStream)
        {
            currentAudioStream->EnableStream();
            currentAudioStreamInfo = currentAudioStream->AudioInfo();
        }

        // Bale: inactive audio tracks keep their newest packets for an in-place track switch.
        if (baleAudioSwitchInPlace > 0 && !config->IsFrameGrabber && currentAudioStream)
        {
            int shadows = 0;
            for (auto& stream : audioStreams)
            {
                if (stream != currentAudioStream)
                {
                    stream->SetShadow(true);
                    shadows++;
                }
            }
            av_log(nullptr, AV_LOG_INFO, "Bale switch: in-place audio switching on (%d inactive audio tracks buffered, 15 s)\n", shadows);
        }

        audioStreamInfos = audioStrInfos.GetView();
        subtitleStreamInfos = subtitleStrInfos.GetView();
        videoStreamInfos = videoStrInfos.GetView();



        if (currentVideoStream)
        {
            auto videoDescriptor = (currentVideoStream->StreamDescriptor().as<VideoStreamDescriptor>());
            auto encodingProperties = videoDescriptor.EncodingProperties();
            auto pixelAspect = (double)encodingProperties.PixelAspectRatio().Numerator() / encodingProperties.PixelAspectRatio().Denominator();
            auto videoAspect = ((double)encodingProperties.Width() / encodingProperties.Height()) / pixelAspect;
            for (auto& stream : subtitleStreamProviders)
            {
                stream->NotifyVideoFrameSize(encodingProperties.Width(), encodingProperties.Height(), videoAspect);
            }
        }

        if (SUCCEEDED(hr))
        {
            // Convert media duration from AV_TIME_BASE to TimeSpan unit
            mediaDuration = TimeSpan(LONGLONG(avFormatCtx->duration * 10000000 / double(AV_TIME_BASE)));

            auto title = av_dict_get(avFormatCtx->metadata, "title", NULL, 0);
            auto titleStr = title ? StringUtils::Utf8ToPlatformString(title->value) : L"";
            auto codecStr = StringUtils::Utf8ToPlatformString(avFormatCtx->iformat->name);
            formatInfo = winrt::FFmpegInteropX::FormatInfo(titleStr, codecStr, mediaDuration, avFormatCtx->bit_rate);

            auto chapters = winrt::single_threaded_observable_vector<winrt::FFmpegInteropX::ChapterInfo>();
            if (avFormatCtx->chapters && avFormatCtx->nb_chapters > 1)
            {
                for (size_t i = 0; i < avFormatCtx->nb_chapters; i++)
                {
                    auto chapter = avFormatCtx->chapters[i];
                    auto entry = av_dict_get(chapter->metadata, "title", NULL, AV_DICT_IGNORE_SUFFIX);
                    if (entry)
                    {
                        auto chapterTitle = StringUtils::Utf8ToPlatformString(entry->value);
                        TimeSpan start{ (long long)((chapter->start / (double)chapter->time_base.den) * chapter->time_base.num * 10000000) };
                        TimeSpan duration{ (long long)(((chapter->end - chapter->start) / (double)chapter->time_base.den) * chapter->time_base.num * 10000000) };

                        // compensate for start time offset
                        if (avFormatCtx->start_time != AV_NOPTS_VALUE)
                        {
                            start = TimeSpan(start.count() - (avFormatCtx->start_time * 10));
                        }

                        // cut off negative start times
                        if (start.count() < 0)
                        {
                            duration = TimeSpan(duration.count() + start.count());
                            start = TimeSpan(0);
                        }

                        if (duration.count() > 0)
                        {
                            auto chapInfo = winrt::FFmpegInteropX::ChapterInfo(chapterTitle, start, duration);
                            chapters.Append(chapInfo);
                        }
                    }
                }
            }
            chapterInfos = chapters.GetView();
        }

        if (!config->Video().FFmpegVideoFilters().empty())
        {
            SetFFmpegVideoFilters(config->Video().FFmpegVideoFilters());
        }

        if (!config->Audio().FFmpegAudioFilters().empty())
        {
            SetFFmpegAudioFilters(config->Audio().FFmpegAudioFilters());
        }

        return hr;
    }

    MediaStreamSource FFmpegMediaSource::CreateMediaStreamSource()
    {
        MediaStreamSource mss = nullptr;

        if (currentVideoStream && currentAudioStream)
        {
            mss = MediaStreamSource(currentVideoStream->StreamDescriptor(), currentAudioStream->StreamDescriptor());
        }
        else if (currentAudioStream)
        {
            mss = MediaStreamSource(currentAudioStream->StreamDescriptor());
        }
        else if (currentVideoStream)
        {
            mss = MediaStreamSource(currentVideoStream->StreamDescriptor());
        }
        else if (subtitleStreamProviders.size() == 0 || !config->IsExternalSubtitleParser)
        {
            //only fail if there are no media streams (audio, video, or subtitle)
            throw_hresult(E_FAIL);
        }

        for (auto& stream : audioStreams)
        {
            if (stream != currentAudioStream)
            {
                mss.AddStreamDescriptor(stream->StreamDescriptor());
            }
        }

        for (auto& stream : videoStreams)
        {
            if (stream != currentVideoStream)
            {
                mss.AddStreamDescriptor(stream->StreamDescriptor());
            }
        }

        mss.BufferTime(TimeSpan{ 0 });

        //support playback rate
        auto maxSupportedPlaybackRate = config->General().MaxSupportedPlaybackRate();
        if (maxSupportedPlaybackRate > 1.0)
        {
            mss.MaxSupportedPlaybackRate(winrt::box_value(maxSupportedPlaybackRate).as<Windows::Foundation::IReference<double>>());
        }

        if (mediaDuration.count() > 0)
        {
            mss.Duration(mediaDuration);
            mss.CanSeek(true);
        }

        mssWeak = mss;

        // using strong reference here would create circle references, since we store MSS and MediaPlaybackItem here.
        startingRequestedToken = mss.Starting({ get_weak(), &FFmpegMediaSource::OnStarting });
        sampleRequestedToken = mss.SampleRequested({ get_weak(), &FFmpegMediaSource::OnSampleRequested });
        switchStreamRequestedToken = mss.SwitchStreamsRequested({ get_weak(), &FFmpegMediaSource::OnSwitchStreamsRequested });
        if (baleDebugStartStack > 0)
        {
            pausedToken = mss.Paused({ get_weak(), &FFmpegMediaSource::OnPaused });
        }




        return mss;
    }


    std::shared_ptr<SubtitleProvider> FFmpegMediaSource::CreateSubtitleSampleProvider(AVStream* avStream, int index)
    {
        HRESULT hr = S_OK;
        std::shared_ptr<SubtitleProvider> avSubsStream = nullptr;
        auto avSubsCodec = avcodec_find_decoder(avStream->codecpar->codec_id);
        if (avSubsCodec)
        {
            // allocate a new decoding context
            auto avSubsCodecCtx = avcodec_alloc_context3(avSubsCodec);
            if (!avSubsCodecCtx)
            {
                DebugMessage(L"Could not allocate a decoding context\n");
                hr = E_OUTOFMEMORY;
            }

            // Apply subtitle characte encoding for external subs
            if (config->IsExternalSubtitleParser)
            {
                auto subtitleEncoding = config->Subtitles().ExternalSubtitleEncoding();
                if (!subtitleEncoding && (streamEncoding == TextEncodingDetect::ANSI || streamEncoding == TextEncodingDetect::ASCII))
                {
                    subtitleEncoding = config->Subtitles().ExternalSubtitleAnsiEncoding();
                }

                auto useUtf8 =
                    (!subtitleEncoding && (streamEncoding == TextEncodingDetect::UTF8_BOM || streamEncoding == TextEncodingDetect::UTF8_NOBOM)) ||
                    (subtitleEncoding && subtitleEncoding.WindowsCodePage() == 65001);
                if (useUtf8)
                {
                    // special case for utf8
                    if (av_opt_set(avSubsCodecCtx, "sub_charenc", "utf8", AV_OPT_SEARCH_CHILDREN) < 0)
                    {
                        DebugMessage(L"Could not set sub_charenc on subtitle provider\n");
                    }
                    if (av_opt_set_int(avSubsCodecCtx, "sub_charenc_mode", FF_SUB_CHARENC_MODE_IGNORE, AV_OPT_SEARCH_CHILDREN) < 0)
                    {
                        DebugMessage(L"Could not set sub_charenc_mode on subtitle provider\n");
                    }
                }
                else if (subtitleEncoding)
                {
                    // other encodings need conversion
                    hstring key = subtitleEncoding.Name();
                    std::string keyA = StringUtils::PlatformStringToUtf8String(key);
                    const char* keyChar = keyA.c_str();

                    if (av_opt_set(avSubsCodecCtx, "sub_charenc", keyChar, AV_OPT_SEARCH_CHILDREN) < 0)
                    {
                        DebugMessage(L"Could not set sub_charenc on subtitle provider\n");
                    }
                    if (av_opt_set_int(avSubsCodecCtx, "sub_charenc_mode", FF_SUB_CHARENC_MODE_AUTOMATIC, AV_OPT_SEARCH_CHILDREN) < 0)
                    {
                        DebugMessage(L"Could not set sub_charenc_mode on subtitle provider\n");
                    }
                }
                else
                {
                    // no encoding detected or set: leave ffmpeg default behavior.
                }
            }

            if (SUCCEEDED(hr))
            {
                // initialize the stream parameters with demuxer information
                if (avcodec_parameters_to_context(avSubsCodecCtx, avStream->codecpar) < 0)
                {
                    hr = E_FAIL;
                }

                if (SUCCEEDED(hr))
                {
                    if (avcodec_open2(avSubsCodecCtx, avSubsCodec, NULL) < 0)
                    {
                        hr = E_FAIL;
                    }
                    else
                    {
                        if ((avSubsCodecCtx->codec_descriptor->props & AV_CODEC_PROP_TEXT_SUB) == AV_CODEC_PROP_TEXT_SUB)
                        {
                            avSubsStream = std::shared_ptr<SubtitleProvider>(new SubtitleProviderSsaAss(m_pReader, avFormatCtx, avSubsCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, attachedFileHelper));
                        }
                        else if ((avSubsCodecCtx->codec_descriptor->props & AV_CODEC_PROP_BITMAP_SUB) == AV_CODEC_PROP_BITMAP_SUB)
                        {
                            // Bale: the chosen bitmap stream feeds bale_gpu's subtitle overlay instead of ImageCues.
                            uint64_t sinkToken = 0;
                            if (baleSubtitleSink > 0 && index == baleSubtitleStream && !config->IsExternalSubtitleParser)
                            {
                                if (BaleSubtitleSinkExports::Get().Available())
                                {
                                    sinkToken = (uint64_t)baleSubtitleSink;
                                    av_log(nullptr, AV_LOG_INFO, "Bale subtitle sink: stream %d (%s)\n", index, avSubsCodec->name);
                                }
                                else
                                {
                                    av_log(nullptr, AV_LOG_WARNING, "Bale subtitle sink: bale_gpu.dll has no bitmap ABI 1; stream %d stays a cue track.\n", index);
                                }
                            }
                            avSubsStream = std::shared_ptr<SubtitleProvider>(new SubtitleProviderBitmap(m_pReader, avFormatCtx, avSubsCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, sinkToken, baleSubPackets));
                        }
                        else
                        {
                            hr = E_FAIL;
                        }
                    }
                }
            }

            if (SUCCEEDED(hr))
            {
                avSubsStream->SetStreamDelay(config->Subtitles().DefaultSubtitleDelay());
                hr = avSubsStream->Initialize();
            }

            if (FAILED(hr))
            {
                avSubsStream = nullptr;
            }

            // free codec context if failed
            if (!avSubsStream && avSubsCodecCtx)
            {
                avcodec_free_context(&avSubsCodecCtx);
            }
        }
        else
        {
            DebugMessage(L"Could not find decoder\n");
        }

        return avSubsStream;
    }


    std::shared_ptr<MediaSampleProvider> FFmpegMediaSource::CreateAudioStream(AVStream* avStream, int index)
    {
        HRESULT hr = S_OK;
        std::shared_ptr<MediaSampleProvider> audioStream = nullptr;
        auto avAudioCodec = avcodec_find_decoder(avStream->codecpar->codec_id);
        if (avAudioCodec)
        {
            // allocate a new decoding context
            auto avAudioCodecCtx = avcodec_alloc_context3(avAudioCodec);
            if (!avAudioCodecCtx)
            {
                DebugMessage(L"Could not allocate a decoding context\n");
                hr = E_OUTOFMEMORY;
            }

            if (SUCCEEDED(hr))
            {
                // initialize the stream parameters with demuxer information
                if (avcodec_parameters_to_context(avAudioCodecCtx, avStream->codecpar) < 0)
                {
                    hr = E_FAIL;
                }

                if (SUCCEEDED(hr))
                {
                    if (avAudioCodecCtx->sample_fmt == AV_SAMPLE_FMT_S16P)
                    {
                        avAudioCodecCtx->request_sample_fmt = AV_SAMPLE_FMT_S16;
                    }
                    else if (avAudioCodecCtx->sample_fmt == AV_SAMPLE_FMT_S32P)
                    {
                        avAudioCodecCtx->request_sample_fmt = AV_SAMPLE_FMT_S32;
                    }
                    else if (avAudioCodecCtx->sample_fmt == AV_SAMPLE_FMT_FLTP)
                    {
                        avAudioCodecCtx->request_sample_fmt = AV_SAMPLE_FMT_FLT;
                    }

                    // enable multi threading
                    unsigned threads = std::thread::hardware_concurrency();
                    if (threads > 0)
                    {
                        avAudioCodecCtx->thread_count = config->Audio().MaxDecoderThreads() == 0 ? threads : min((int)threads, config->Audio().MaxDecoderThreads());
                        avAudioCodecCtx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
                    }

                    if (avcodec_open2(avAudioCodecCtx, avAudioCodec, NULL) < 0)
                    {
                        hr = E_FAIL;
                    }
                    else if (avAudioCodecCtx->sample_fmt == AV_SAMPLE_FMT_NONE)
                    {
                        hr = E_FAIL;
                    }
                    else
                    {
                        // Detect audio format and create audio stream descriptor accordingly
                        audioStream = CreateAudioSampleProvider(avStream, avAudioCodecCtx, index);
                    }
                }
            }

            // free codec context if failed
            if (!audioStream && avAudioCodecCtx)
            {
                avcodec_free_context(&avAudioCodecCtx);
            }
        }
        else
        {
            DebugMessage(L"Could not find decoder\n");
        }

        return audioStream;
    }


    std::shared_ptr<MediaSampleProvider> FFmpegMediaSource::CreateVideoStream(AVStream* avStream, int index)
    {
        HRESULT hr = S_OK;
        std::shared_ptr<MediaSampleProvider> result = nullptr;

        int filmGrainMode = 0;
        baleVideoRefused = false;
        // Bale: opt-in GPU AV1 decoding. bale_d3d11_upload and bale_film_grain_mode do not apply to it
        // (the decoder applies film grain); when it cannot take the stream, the paths below do, with
        // those keys.
        if (baleAv1Decoder > 0 && avStream->codecpar->codec_id == AV_CODEC_ID_AV1 && !config->IsFrameGrabber)
        {
            result = CreateGpuDecoderStream(avStream, index);
            if (result)
            {
                return result;
            }
            if (baleAv1FallbackMaxHeight > 0 && avStream->codecpar->height > baleAv1FallbackMaxHeight)
            {
                av_log(nullptr, AV_LOG_WARNING, "Bale AV1: refusing video stream (GPU decoder declined, height %d above the fallback limit %d).\n",
                    avStream->codecpar->height, baleAv1FallbackMaxHeight);
                baleVideoRefused = true;
                return nullptr;
            }
        }
        // Find the video stream and its decoder
        auto avVideoCodec = avcodec_find_decoder(avStream->codecpar->codec_id);

        if (avVideoCodec)
        {
            auto tryAv1hw = avVideoCodec->id == AVCodecID::AV_CODEC_ID_AV1 && std::string(avVideoCodec->name) != "av1" && config->Video().VideoDecoderMode() == VideoDecoderMode::Automatic;
            auto libdav1d = tryAv1hw ? avVideoCodec : NULL;
            if (tryAv1hw)
            {
                avVideoCodec = avcodec_find_decoder_by_name("av1");
                if (!avVideoCodec)
                {
                    avVideoCodec = libdav1d;
                }
            }

            // allocate a new decoding context
            auto avVideoCodecCtx = avcodec_alloc_context3(avVideoCodec);
            if (!avVideoCodecCtx)
            {
                DebugMessage(L"Could not allocate a decoding context\n");
                hr = E_OUTOFMEMORY;
            }

            // create and assign HW device context, if supported and requested
            if (SUCCEEDED(hr) && config->Video().VideoDecoderMode() == VideoDecoderMode::Automatic)
            {
                int i = 0;
                while (SUCCEEDED(hr))
                {
                    auto hwConfig = avcodec_get_hw_config(avVideoCodec, i++);
                    if (hwConfig)
                    {
                        if (hwConfig->pix_fmt == AV_PIX_FMT_D3D11 && hwConfig->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)
                        {
                            AVBufferRef* hwContext = NULL;
                            if (!avHardwareContext)
                            {
                                avHardwareContext = av_hwdevice_ctx_alloc(AVHWDeviceType::AV_HWDEVICE_TYPE_D3D11VA);
                            }

                            if (!avHardwareContext)
                            {
                                hr = E_FAIL;
                            }

                            if (avVideoCodecCtx->codec_id == AV_CODEC_ID_VC1 || avVideoCodecCtx->codec_id == AV_CODEC_ID_WMV3)
                            {
                                // workaround for VC1 and WMV3: use default device context, later replace with actual MSS device context
                                if (!avHardwareContextDefault)
                                {
                                    if (SUCCEEDED(hr))
                                    {
                                        hr = av_hwdevice_ctx_create(&avHardwareContextDefault, AVHWDeviceType::AV_HWDEVICE_TYPE_D3D11VA, NULL, NULL, 0);
                                    }

                                    if (SUCCEEDED(hr))
                                    {
                                        hr = av_hwdevice_ctx_init(avHardwareContextDefault);
                                    }

                                    if (FAILED(hr) && avHardwareContextDefault)
                                    {
                                        av_buffer_unref(&avHardwareContextDefault);
                                    }
                                }

                                if (SUCCEEDED(hr))
                                {
                                    hwContext = avHardwareContextDefault;
                                }
                            }
                            else
                            {
                                if (SUCCEEDED(hr))
                                {
                                    hwContext = avHardwareContext;
                                }
                            }

                            if (hwContext)
                            {
                                avVideoCodecCtx->hw_device_ctx = av_buffer_ref(hwContext);
                            }
                            else
                            {
                                hr = E_OUTOFMEMORY;
                            }
                            break;
                        }
                    }
                    else
                    {
                        break;
                    }
                }
            }

            if (SUCCEEDED(hr))
            {
                // Bale: the d3d11va frame pool sized from the stream (D3D11DecoderPoolSize.h), opt-in.
                avVideoCodecCtx->get_format = baleD3d11vaPoolFromStream > 0 ? &D3D11DecoderPoolSize::GetFormat : &get_format;

                // initialize the stream parameters with demuxer information
                hr = avcodec_parameters_to_context(avVideoCodecCtx, avStream->codecpar);
            }

            // Bale: diagnostic only; the stream keeps its d3d11va decoder.
            if (SUCCEEDED(hr) && baleD3d12vaProbe > 0 && avVideoCodecCtx->hw_device_ctx && !config->IsFrameGrabber)
            {
                D3D12VideoDecodeProbe::Run(avVideoCodec, avStream->codecpar, avStream->avg_frame_rate);
            }

            if (SUCCEEDED(hr))
            {
                // enable multi threading only for SW decoders
                if (!avVideoCodecCtx->hw_device_ctx)
                {
                    unsigned threads = std::thread::hardware_concurrency();
                    avVideoCodecCtx->thread_count = config->Video().MaxDecoderThreads() == 0 ? threads : min((int)threads, config->Video().MaxDecoderThreads());
                    avVideoCodecCtx->thread_type = config->IsFrameGrabber ? FF_THREAD_SLICE : FF_THREAD_FRAME | FF_THREAD_SLICE;
                }

                // Bale: optional dav1d frame delay (decoder default is about sqrt(threads)).
                AVDictionary* codecOptions = NULL;
                if (baleDav1dMaxFrameDelay > 0 && std::string(avVideoCodec->name) == "libdav1d")
                {
                    av_dict_set_int(&codecOptions, "max_frame_delay", baleDav1dMaxFrameDelay, 0);
                }
                // Bale: select before open, since libdav1d reads apply_grain at initialization.
                bool dav1d = std::string(avVideoCodec->name) == "libdav1d";
                bool hardware = avVideoCodecCtx->hw_device_ctx != nullptr;
                auto outputFormat = UncompressedVideoSampleProvider::SelectOutputPixelFormat(avVideoCodecCtx->pix_fmt,
                    (avVideoCodec->capabilities & AV_CODEC_CAP_DR1) && !hardware,
                    config.as<winrt::FFmpegInteropX::MediaSourceConfig>());
                // Mode 3: GPU grain on the staged D3D11 upload. Modes 1 and 2 keep dav1d's grain.
                bool stagedGrainRoute = baleFilmGrainMode == 3 && baleDav1dExportFilmGrain == 0 &&
                    dav1d && !hardware && !config->IsFrameGrabber;
                filmGrainMode = stagedGrainRoute
                    ? BaleFilmGrain::SelectD3D11Mode(avVideoCodecCtx->pix_fmt, outputFormat)
                    : BaleFilmGrain::SelectMode(baleFilmGrainMode, baleDav1dExportFilmGrain > 0, dav1d, hardware);
                // Export-only is independent and always wins. Otherwise keep dav1d grain unless
                // Rust's loader and both input/output formats have passed the pre-open checks.
                if (SUCCEEDED(hr) && dav1d && (baleDav1dExportFilmGrain > 0 || filmGrainMode > 0))
                {
                    avVideoCodecCtx->export_side_data |= AV_CODEC_EXPORT_DATA_FILM_GRAIN;
                }
                if (SUCCEEDED(hr))
                {
                    // Bale: dav1d spawns its workers inside avcodec_open2.
                    BaleThreadBoost::Window boost(std::string(avVideoCodec->name) == "libdav1d" ? baleDecodeThreadPriority : 0);
                    hr = avcodec_open2(avVideoCodecCtx, avVideoCodec, &codecOptions);
                }
                av_dict_free(&codecOptions);
            }

            if (SUCCEEDED(hr))
            {
                // Detect video format and create video stream descriptor accordingly
                result = CreateVideoSampleProvider(avStream, avVideoCodecCtx, index, filmGrainMode);
            }

            // free codec context if failed
            if (!result && avVideoCodecCtx)
            {
                avcodec_free_context(&avVideoCodecCtx);
            }
        }

        return result;
    }



    // Bale: an AV1 stream on GpuDecoderSampleProvider with rav1g, or null (logged as a fallback to
    // dav1d) when rav1g cannot take it. The codec context is only a description: no FFmpeg decoder
    // is opened.
    std::shared_ptr<MediaSampleProvider> FFmpegMediaSource::CreateGpuDecoderStream(AVStream* avStream, int index)
    {
        int bitDepth = 0;
        auto rav1gDecoder = BaleRav1gDecoder::TryOpen(avStream->codecpar, bitDepth);
        if (rav1gDecoder)
        {
            rav1gDecoder->parseFrames = static_cast<uint32_t>(baleRav1gParse);
            rav1gDecoder->flushOnSeek = baleRav1gFlush != 0;
            if (baleRav1gPerf > 0) rav1gDecoder->EnablePerfStatistics(baleRav1gPerf >= 2);
        }
        // Owned by the provider below; kept for the device creation once the display pass is decided.
        auto rav1g = rav1gDecoder.get();
        std::unique_ptr<GpuVideoDecoder> gpuDecoder = std::move(rav1gDecoder);
        if (!gpuDecoder)
        {
            return nullptr;
        }

        auto avCodecCtx = avcodec_alloc_context3(avcodec_find_decoder(avStream->codecpar->codec_id));
        if (!avCodecCtx || avcodec_parameters_to_context(avCodecCtx, avStream->codecpar) < 0)
        {
            avcodec_free_context(&avCodecCtx);
            BaleRav1gDecoder::Fallback("codec context", E_OUTOFMEMORY);
            return nullptr;
        }

        // The stage (tone map/downscale) as on the D3D11 path: HDR with bale_tonemap, SDR larger than
        // the target size. Its eligibility needs the decoder's depth, which the container may omit.
        std::unique_ptr<VideoFrameProcessor> processor;
        auto parameters = avcodec_parameters_alloc();
        if (parameters && avcodec_parameters_copy(parameters, avStream->codecpar) >= 0)
        {
            parameters->format = bitDepth > 8 ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
            int curve = baleToneMap;
            bool larger = baleToneMapOutputWidth > 0 && baleToneMapOutputHeight > 0 &&
                (parameters->width > baleToneMapOutputWidth || parameters->height > baleToneMapOutputHeight);
            if (curve == 0 && larger && !BaleToneMap::IsSupportedSource(parameters))
            {
                // SDR larger than the display is downscaled by the stage, which applies no curve to it.
                curve = 1;
            }
            processor = BaleToneMap::Create(curve, parameters, baleToneMapOutputWidth, baleToneMapOutputHeight, baleToneMapWhiteNits);
        }
        avcodec_parameters_free(&parameters);

        auto provider = std::make_shared<GpuDecoderSampleProvider>(m_pReader, avFormatCtx, avCodecCtx,
            config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, useHdr, std::move(gpuDecoder), bitDepth,
            std::move(processor), baleToneMapOutputWidth, baleToneMapOutputHeight, baleToneMapOutputDepth);
        if (baleGpuOutputImages > 0) provider->SetOutputImages(static_cast<uint32_t>(baleGpuOutputImages));
        if (baleGpuDecodeInflight > 0) provider->SetDecodeInflight(static_cast<uint32_t>(baleGpuDecodeInflight));
        if (baleGpuOutputTextures > 0) provider->SetOutputTextureLimit(static_cast<uint32_t>(baleGpuOutputTextures));
        if (baleDecodeThreadPriority > 0) provider->SetFeederThreadPriority(BaleThreadBoost::ToWin32(baleDecodeThreadPriority));
        if (baleRav1gPerf >= 2) provider->SetPerFrameLog(true);
        // Bale: rav1g's display pass (interface version 2) does the stage's work for BT.2390 (curve 1);
        // Hable (2) keeps the stage.
        bool displayPass = baleRav1gDisplay > 0 && baleToneMap != 2 &&
            provider->UseDecoderDisplay(baleToneMapWhiteNits > 0 ? static_cast<float>((std::max)(80, (std::min)(baleToneMapWhiteNits, 400))) : 100.0f,
                baleRav1gDisplayFixedPeak > 0, baleRav1gDisplayBilinearChroma > 0);
        if (displayPass)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale rav1g: display pass requested\n");
        }
        // The process device: the prewarmed one, or created now with this stream's pipeline states
        // (rav1g interface version 4). Without one the stream falls back to dav1d.
        if (!rav1g->EnsureDevice(rav1g->PrepareBits(displayPass, static_cast<int>(avStream->codecpar->color_trc))))
        {
            return nullptr;
        }
        auto hr = provider->Initialize();
        if (FAILED(hr))
        {
            BaleRav1gDecoder::Fallback("stream descriptor", hr);
            return nullptr;
        }
        gpuDecoderPools.push_back(provider->OutputPool());
        return provider;
    }

    void FFmpegMediaSource::CancelGpuDecoderWaits()
    {
        for (auto& pool : gpuDecoderPools)
        {
            pool->RequestCancel();
        }
    }

    // Called with `mutex` held, from AheadPause/AheadResume: GPU decoder streams read packets on their
    // own feeder threads, which pause whenever the decode-ahead worker does.
    void FFmpegMediaSource::PauseGpuDecoderFeeders(bool pause)
    {
        for (auto& stream : videoStreams)
        {
            if (auto gpuStream = std::dynamic_pointer_cast<GpuDecoderSampleProvider>(stream))
            {
                if (pause)
                {
                    gpuStream->PauseFeeder();
                }
                else
                {
                    gpuStream->ResumeFeeder();
                }
            }
        }
    }

    void FFmpegMediaSource::StopGpuDecoderFeeders()
    {
        for (auto& stream : videoStreams)
        {
            if (auto gpuStream = std::dynamic_pointer_cast<GpuDecoderSampleProvider>(stream)) gpuStream->StopFeeder();
        }
    }

    bool FFmpegMediaSource::HasGpuDecoderStream()
    {
        for (auto& stream : videoStreams)
        {
            if (std::dynamic_pointer_cast<GpuDecoderSampleProvider>(stream)) return true;
        }
        return false;
    }

    void FFmpegMediaSource::InitializeGpuDecoderDevice(MediaStreamSource const& sender)
    {
        HRESULT hr = S_OK;
        com_ptr<ID3D11Device> rendererDevice;
        com_ptr<ID3D11DeviceContext> rendererContext;
        com_ptr<ID3D11VideoDevice> videoDevice;
        try
        {
            winrt::check_hresult(DirectXInteropHelper::GetDeviceManagerFromStreamSource(sender, gpuDecoderDeviceManager));
            if (!gpuDecoderDeviceManager) winrt::throw_hresult(E_NOINTERFACE);
            winrt::check_hresult(DirectXInteropHelper::GetDeviceFromStreamSource(gpuDecoderDeviceManager,
                rendererDevice, rendererContext, videoDevice, &gpuDecoderDeviceHandle));
        }
        catch (...)
        {
            hr = winrt::to_hresult();
        }

        for (auto& stream : videoStreams)
        {
            auto gpuStream = std::dynamic_pointer_cast<GpuDecoderSampleProvider>(stream);
            if (!gpuStream) continue;
            if (FAILED(hr))
            {
                gpuStream->DeviceLost(hr);
            }
            else
            {
                gpuStream->SetRendererDevice(rendererDevice, rendererContext);
            }
        }
        if (FAILED(hr))
        {
            av_log(nullptr, AV_LOG_WARNING, "Bale video: GPU decoder device unavailable (hr=0x%08X)\n", static_cast<unsigned>(hr));
            CloseGpuDecoderDevice();
        }
    }

    void FFmpegMediaSource::CloseGpuDecoderDevice()
    {
        if (gpuDecoderDeviceHandle && gpuDecoderDeviceManager)
        {
            gpuDecoderDeviceManager->CloseDeviceHandle(gpuDecoderDeviceHandle);
        }
        gpuDecoderDeviceHandle = nullptr;
        gpuDecoderDeviceManager = nullptr;
    }

    void FFmpegMediaSource::SetSubtitleDelay(TimeSpan const& delay)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        try
        {
            for (auto& subtitleStream : subtitleStreamProviders)
            {
                subtitleStream->SetStreamDelay(delay);
            }
        }
        catch (...)
        {
        }
    }

    void FFmpegMediaSource::SetFFmpegAudioFilters(hstring const& audioFilters)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            OutputDebugString(L"\n SetFFmpegAudioFilters failed");
            return;
        }
        for (auto audioStream : audioStreams)
        {
            audioStream->SetFFmpegFilters(audioFilters);
        }
    }

    void FFmpegMediaSource::SetFFmpegAudioFilters(hstring const& audioFilters, winrt::FFmpegInteropX::AudioStreamInfo const& audioStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        for (auto internalAudioStream : audioStreams)
        {
            if (internalAudioStream->AudioInfo() == audioStream)
            {
                internalAudioStream->SetFFmpegFilters(audioFilters);
                break;
            }
        }
    }

    void FFmpegMediaSource::SetFFmpegVideoFilters(hstring const& videoFilters)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        AheadPauseScope aheadPause(this, false);

        for (auto videoStream : videoStreams)
        {
            videoStream->SetFFmpegFilters(videoFilters);
        }
    }

    void FFmpegMediaSource::SetFFmpegVideoFilters(hstring const& videoFilters, winrt::FFmpegInteropX::VideoStreamInfo const& videoStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        AheadPauseScope aheadPause(this, false);

        for (auto internalvideoStream : videoStreams)
        {
            if (internalvideoStream->VideoInfo() == videoStream)
            {
                internalvideoStream->SetFFmpegFilters(videoFilters);
                break;
            }
        }
    }

    void FFmpegMediaSource::ClearFFmpegAudioFilters()
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        for (auto audioStream : audioStreams)
        {
            audioStream->ClearFFmpegFilters();
        }
    }

    void FFmpegMediaSource::ClearFFmpegAudioFilters(winrt::FFmpegInteropX::AudioStreamInfo const& audioStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        for (auto internaAudioStream : audioStreams)
        {
            if (internaAudioStream->AudioInfo() == audioStream)
            {
                internaAudioStream->ClearFFmpegFilters();
                break;
            }
        }
    }

    void FFmpegMediaSource::ClearFFmpegVideoFilters()
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        AheadPauseScope aheadPause(this, false);
        for (auto videoStream : videoStreams)
        {
            videoStream->ClearFFmpegFilters();
        }
    }

    void FFmpegMediaSource::ClearFFmpegVideoFilters(winrt::FFmpegInteropX::VideoStreamInfo const& videoStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        AheadPauseScope aheadPause(this, false);

        for (auto internaVideoStream : videoStreams)
        {
            if (internaVideoStream->VideoInfo() == videoStream)
            {
                internaVideoStream->ClearFFmpegFilters();
                break;
            }
        }
    }

    hstring FFmpegMediaSource::GetFFmpegAudioFilters(winrt::FFmpegInteropX::AudioStreamInfo const& audioStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return hstring{};
        }

        for (int i = 0; i < audioStreams.size(); i++)
        {
            if (audioStreams.at(i)->AudioInfo() == audioStream)
            {
                return audioStreams.at(i)->GetFFmpegFilters();
            }
        }
        return hstring{};
    }

    hstring FFmpegMediaSource::GetFFmpegVideoFilters(winrt::FFmpegInteropX::VideoStreamInfo const& videoStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return hstring{};
        }
        for (int i = 0; i < videoStreams.size(); i++)
        {
            if (videoStreams.at(i)->VideoInfo() == videoStream)
            {
                return videoStreams.at(i)->GetFFmpegFilters();
            }
        }

        return hstring{};
    }

    ///<summary>Sends a command to audio filters on all enabled audio streams.</summary>
    ///<returns>The result from the filter command. If multiple audio streams are enabled, the result from the first stream that returns a non-error result will be returned.</returns>
    FFmpegInteropX::FilterCommandResult FFmpegMediaSource::SendFFmpegAudioFilterCommand(winrt::hstring target, winrt::hstring command, winrt::hstring arguments)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return FFmpegInteropX::FilterCommandResult(false, L"Closed");
        }
        bool hasResult = false;
        auto result = FFmpegInteropX::FilterCommandResult(false, audioStreams.size() > 0 ? L"No enabled streams" : L"No streams");
        for (int i = 0; i < audioStreams.size(); i++)
        {
            if (audioStreams.at(i)->IsEnabled())
            {
                auto res = audioStreams.at(i)->SendFFmpegFilterCommand(target, command, arguments);
                if (!hasResult || (res.Succeeded() && !result.Succeeded()))
                {
                    result = res;
                    hasResult = true;
                }
            }
        }
        return result;
    }

    ///<summary>Sends a command to audio filters on the specified audio stream.</summary>
    ///<returns>The result from the filter command.</returns>
    FFmpegInteropX::FilterCommandResult FFmpegMediaSource::SendFFmpegAudioFilterCommand(winrt::hstring target, winrt::hstring command, winrt::hstring arguments, winrt::FFmpegInteropX::AudioStreamInfo const& audioStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return FFmpegInteropX::FilterCommandResult(false, L"Closed");
        }
        for (int i = 0; i < audioStreams.size(); i++)
        {
            if (audioStreams.at(i)->AudioInfo() == audioStream)
            {
                if (audioStreams.at(i)->IsEnabled())
                {
                    return audioStreams.at(i)->SendFFmpegFilterCommand(target, command, arguments);
                }
                else
                {
                    return FFmpegInteropX::FilterCommandResult(false, L"Stream disabled");
                }
            }
        }
        return FFmpegInteropX::FilterCommandResult(false, L"Stream not found");
    }

    ///<summary>Sends a command to video filters on all enabled video streams.</summary>
    ///<returns>The result from the filter command. If multiple video streams are enabled, the result from the first stream that returns a non-error result will be returned.</returns>
    FFmpegInteropX::FilterCommandResult FFmpegMediaSource::SendFFmpegVideoFilterCommand(winrt::hstring target, winrt::hstring command, winrt::hstring arguments)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return FFmpegInteropX::FilterCommandResult(false, L"Closed");
        }
        AheadPauseScope aheadPause(this, false);
        bool hasResult = false;
        auto result = FFmpegInteropX::FilterCommandResult(false, videoStreams.size() > 0 ? L"No enabled streams" : L"No streams");
        for (int i = 0; i < videoStreams.size(); i++)
        {
            if (videoStreams.at(i)->IsEnabled())
            {
                auto res = videoStreams.at(i)->SendFFmpegFilterCommand(target, command, arguments);
                if (!hasResult || (res.Succeeded() && !result.Succeeded()))
                {
                    result = res;
                    hasResult = true;
                }
            }
        }
        return result;
    }

    ///<summary>Sends a command to video filters on the specified video stream.</summary>
    ///<returns>The result from the filter command.</returns>
    FFmpegInteropX::FilterCommandResult FFmpegMediaSource::SendFFmpegVideoFilterCommand(winrt::hstring target, winrt::hstring command, winrt::hstring arguments, winrt::FFmpegInteropX::VideoStreamInfo const& videoStream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return FFmpegInteropX::FilterCommandResult(false, L"Closed");
        }
        AheadPauseScope aheadPause(this, false);
        for (int i = 0; i < videoStreams.size(); i++)
        {
            if (videoStreams.at(i)->VideoInfo() == videoStream)
            {
                if (videoStreams.at(i)->IsEnabled())
                {
                    return videoStreams.at(i)->SendFFmpegFilterCommand(target, command, arguments);
                }
                else
                {
                    return FFmpegInteropX::FilterCommandResult(false, L"Stream disabled");
                }
            }
        }
        return FFmpegInteropX::FilterCommandResult(false, L"Stream not found");
    }


    FFmpegInteropX::MediaThumbnailData FFmpegMediaSource::ExtractThumbnail()
    {
        std::lock_guard lock(mutex);
        return thumbnailData;
    }

    FFmpegInteropX::MediaThumbnailData FFmpegMediaSource::ExtractThumbnail(AVStream* imageStream)
    {
        if (isClosed || !imageStream->attached_pic.data || !imageStream->attached_pic.buf || !imageStream->attached_pic.size)
        {
            return nullptr;
        }

        hstring extension = L".jpg";
        switch (imageStream->codecpar->codec_id)
        {
        case AV_CODEC_ID_MJPEG:
        case AV_CODEC_ID_MJPEGB:
        case AV_CODEC_ID_JPEG2000:
        case AV_CODEC_ID_JPEGLS: extension = L".jpg"; break;
        case AV_CODEC_ID_PNG: extension = L".png"; break;
        case AV_CODEC_ID_BMP: extension = L".bmp"; break;
        }

        auto bufferRef = av_buffer_ref(imageStream->attached_pic.buf);
        if (bufferRef)
        {
            auto buffer = NativeBuffer::NativeBufferFactory::CreateNativeBuffer(bufferRef->data, (UINT32)imageStream->attached_pic.size, free_buffer, bufferRef);
            return MediaThumbnailData(buffer, extension);
        }

        return nullptr;
    }

    Windows::Media::Core::MediaStreamSource FFmpegMediaSource::GetMediaStreamSource()
    {
        std::lock_guard lock(mutex);
        if (this->config->IsFrameGrabber) throw_hresult(E_UNEXPECTED);
        return mssWeak.get();
    }

    MediaSource FFmpegMediaSource::CreateMediaSource()
    {
        for (auto& stream : sampleProviders)
        {
            if (stream)
            {
                stream->NotifyCreateSource();
            }
        }

        if (this->config->IsFrameGrabber) throw_hresult(E_UNEXPECTED);

        auto mss = CreateMediaStreamSource();

        MediaSource source = MediaSource::CreateFromMediaStreamSource(mss);
        for (auto& stream : subtitleStreamProviders)
        {
            source.ExternalTimedMetadataTracks().Append(stream->SubtitleTrack);
        }
        for (auto subtitleInfo : SubtitleStreams())
        {
            if (subtitleInfo.IsExternal()) {
                source.ExternalTimedMetadataTracks().Append(subtitleInfo.SubtitleTrack());
            }
        }

        if (chapterInfos.Size() > 0)
        {
            auto track = TimedMetadataTrack(L"Chapters", L"", TimedMetadataKind::Chapter);
            for (auto chapter : chapterInfos)
            {
                auto cue = ChapterCue();
                cue.Title(chapter.Title());
                cue.StartTime(chapter.StartTime());
                cue.Duration(chapter.Duration());
                track.AddCue(cue);
            }
            source.ExternalTimedMetadataTracks().Append(track);
        }

        return source;
    }

    MediaPlaybackItem FFmpegMediaSource::CreateMediaPlaybackItem()
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            throw_hresult(RO_E_CLOSED);
        }

        if (this->config->IsFrameGrabber || playbackItemWeak.get() != nullptr) throw_hresult(E_UNEXPECTED);
        auto playbackItem = MediaPlaybackItem(CreateMediaSource());
        InitializePlaybackItem(playbackItem);
        return playbackItem;
    }

    MediaPlaybackItem FFmpegMediaSource::CreateMediaPlaybackItem(TimeSpan const& startTime)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            throw_hresult(RO_E_CLOSED);
        }

        if (this->config->IsFrameGrabber || playbackItemWeak.get() != nullptr) throw_hresult(E_UNEXPECTED);
        auto playbackItem = MediaPlaybackItem(CreateMediaSource(), startTime);
        InitializePlaybackItem(playbackItem);
        return playbackItem;
    }

    MediaPlaybackItem FFmpegMediaSource::CreateMediaPlaybackItem(TimeSpan const& startTime, TimeSpan const& durationLimit)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            throw_hresult(RO_E_CLOSED);
        }

        if (this->config->IsFrameGrabber || playbackItemWeak.get() != nullptr) throw_hresult(E_UNEXPECTED);
        auto playbackItem = MediaPlaybackItem(CreateMediaSource(), startTime, durationLimit);
        InitializePlaybackItem(playbackItem);
        return playbackItem;
    }

    IAsyncAction FFmpegMediaSource::OpenWithMediaPlayerAsync(MediaPlayer mediaPlayer)
    {
        auto playbackItem = playbackItemWeak.get();
        if (!playbackItem)
        {
            playbackItem = CreateMediaPlaybackItem();
        }

        // Does not seem to work on Windows 10?!
        //auto mediaSource = playbackItem.Source();
        //if (!mediaSource.IsOpen())
        //{
        //    co_await mediaSource.OpenAsync();
        //}

        task_completion_event<bool> tce;

        auto openedToken = mediaPlayer.MediaOpened([tce](MediaPlayer const&, IInspectable const&) { tce.set(true); });
        auto failedToken = mediaPlayer.MediaFailed([tce](MediaPlayer const&, MediaPlayerFailedEventArgs const&) { tce.set(false); });

        mediaPlayer.Source(playbackItem);
        auto currentPlaybackItemWeak = this->playbackItemWeak;

        auto result = co_await task<bool>(tce);

        mediaPlayer.MediaOpened(openedToken);
        mediaPlayer.MediaFailed(failedToken);

        auto source = mediaPlayer.Source();
        if (!result || source != playbackItem)
        {
            // we were disposed already
            playbackItem.Source().Close();
        }
        else
        {
            // register for soruce changed event
            auto tokenPtr = new event_token[1]();
            tokenPtr[0] = mediaPlayer.SourceChanged([tokenPtr, currentPlaybackItemWeak](MediaPlayer const& mediaPlayer, IInspectable const&)
                {
                    auto playbackItem = currentPlaybackItemWeak.get();
                    if (!playbackItem)
                    {
                        // we were disposed already
                        mediaPlayer.SourceChanged(tokenPtr[0]);
                        delete[] tokenPtr;
                    }
                    else
                    {
                        auto source = mediaPlayer.Source();
                        if (source != playbackItem)
                        {
                            // source has changed. close now.
                            playbackItem.Source().Close();
                            mediaPlayer.SourceChanged(tokenPtr[0]);
                            delete[] tokenPtr;
                        }
                    }
                });
        }
    }

    IAsyncOperation<winrt::FFmpegInteropX::FFmpegMediaSource> FFmpegMediaSource::ReadExternalSubtitleStreamAsync(IRandomAccessStream stream,
        hstring streamName,
        winrt::FFmpegInteropX::MediaSourceConfig const& config,
        VideoStreamDescriptor videoDescriptor,
        uint64_t windowId,
        bool useHdr)
    {
        winrt::apartment_context caller; // Capture calling context.
        co_await winrt::resume_background();

        auto cancellation = co_await get_cancellation_token();
        auto subConfig(winrt::make_self<MediaSourceConfig>());
        subConfig->IsExternalSubtitleParser = true;
        subConfig->Subtitles().DefaultStreamName(streamName);
        subConfig->Subtitles().DefaultSubtitleDelay(config.Subtitles().DefaultSubtitleDelay());
        subConfig->Subtitles().ExternalSubtitleEncoding(config.Subtitles().ExternalSubtitleEncoding());
        subConfig->Subtitles().ExternalSubtitleAnsiEncoding(config.Subtitles().ExternalSubtitleAnsiEncoding());
        subConfig->Subtitles().OverrideSubtitleStyles(config.Subtitles().OverrideSubtitleStyles());
        subConfig->Subtitles().SubtitleRegion(config.Subtitles().SubtitleRegion());
        subConfig->Subtitles().SubtitleStyle(config.Subtitles().SubtitleStyle());
        subConfig->Subtitles().AutoSelectForcedSubtitles(false);
        subConfig->Subtitles().MinimumSubtitleDuration(config.Subtitles().MinimumSubtitleDuration());
        subConfig->Subtitles().AdditionalSubtitleDuration(config.Subtitles().AdditionalSubtitleDuration());
        subConfig->Subtitles().PreventModifiedSubtitleDurationOverlap(config.Subtitles().PreventModifiedSubtitleDurationOverlap());

        if (videoDescriptor)
        {
            subConfig->AdditionalFFmpegSubtitleOptions = PropertySet();

            subConfig->AdditionalFFmpegSubtitleOptions.Insert(L"subfps",
                winrt::box_value(winrt::to_hstring(videoDescriptor.EncodingProperties().FrameRate().Numerator()) + L"/" + winrt::to_hstring(videoDescriptor.EncodingProperties().FrameRate().Denominator())));
        }
        auto externalSubsParser = FFmpegMediaSource::CreateFromStream(stream, subConfig, windowId, useHdr);

        if (externalSubsParser->SubtitleStreams().Size() > 0)
        {
            if (videoDescriptor)
            {
                auto encodingProperties = videoDescriptor.EncodingProperties();
                auto pixelAspect = (double)encodingProperties.PixelAspectRatio().Numerator() / encodingProperties.PixelAspectRatio().Denominator();
                auto videoAspect = ((double)encodingProperties.Width() / encodingProperties.Height()) / pixelAspect;
                for (auto& subtitleStream : externalSubsParser->subtitleStreamProviders)
                {
                    subtitleStream->NotifyVideoFrameSize(encodingProperties.Width(), encodingProperties.Height(), videoAspect);
                }
            }

            int readResult = 0;
            while ((readResult = externalSubsParser->m_pReader->ReadPacket()) >= 0)
            {
                //Concurrency::interruption_point();
                if (cancellation()) co_return nullptr;
            }
        }

        co_await caller;
        co_return externalSubsParser.as<winrt::FFmpegInteropX::FFmpegMediaSource>();
    }

    IAsyncOperation<Collections::IVectorView<FFmpegInteropX::SubtitleStreamInfo>> FFmpegMediaSource::AddExternalSubtitleAsync(IRandomAccessStream stream, hstring streamName)
    {
        auto strong = get_strong();

        winrt::apartment_context caller; // Capture calling context.
        co_await winrt::resume_background();
        auto videoDescriptor = currentVideoStream ? (currentVideoStream->StreamDescriptor()).as<VideoStreamDescriptor>() : nullptr;

        auto externalSubsParser = (co_await ReadExternalSubtitleStreamAsync(stream, streamName, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), videoDescriptor, windowId, useHdr)).as<winrt::FFmpegInteropX::implementation::FFmpegMediaSource>();

        Collections::IVectorView<FFmpegInteropX::SubtitleStreamInfo> result;
        {
            std::lock_guard lock(mutex);
            if (isClosed)
            {
                throw_hresult(RO_E_CLOSED);
            }
            if (config->Subtitles().DefaultSubtitleDelay().count() != externalSubsParser->config->Subtitles().DefaultSubtitleDelay().count())
            {
                //this should never happen?
                externalSubsParser->SetSubtitleDelay(config->Subtitles().DefaultSubtitleDelay());
            }

            int subtitleTracksCount = 0;

            for (auto& externalSubtitle : externalSubsParser->subtitleStreamProviders)
            {
                if (externalSubtitle->SubtitleTrack.Cues().Size() > 0)
                {
                    // detach stream
                    externalSubtitle->Detach();

                    // find and add stream info

                    subtitleStrInfos.Append(externalSubtitle->SubtitleInfo());
                    // add stream
                    if (!isClosed)
                    {
                        subtitleStreamProviders.push_back(externalSubtitle);
                    }
                    if (auto playbackItem = playbackItemWeak.get())
                    {
                        playbackItem.Source().ExternalTimedMetadataTracks().Append(externalSubtitle->SubtitleTrack);
                    }
                    subtitleTracksCount++;
                }
            }

            if (subtitleTracksCount == 0)
            {
                throw_hresult(E_INVALIDARG);
            }

            subtitleStreamInfos = subtitleStrInfos.GetView();
            result = externalSubsParser->SubtitleStreams();
        }

        co_await caller;
        co_return result;
    }

    IAsyncOperation<Collections::IVectorView<FFmpegInteropX::SubtitleStreamInfo>> FFmpegMediaSource::AddExternalSubtitleAsync(IRandomAccessStream stream)
    {
        return AddExternalSubtitleAsync(stream, config->Subtitles().DefaultExternalSubtitleStreamName());
    }

    void FFmpegMediaSource::StartBuffering()
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        m_pReader->Start();
    }

    FFmpegInteropX::MediaSourceConfig FFmpegMediaSource::Configuration()
    {
        return config.as<winrt::FFmpegInteropX::MediaSourceConfig>();
    }

    Collections::IMapView<hstring, Collections::IVectorView<hstring>> FFmpegMediaSource::MetadataTags()
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return metadata->MetadataTags();
        }

        metadata->LoadMetadataTags(avFormatCtx);
        return metadata->MetadataTags();
    }

    TimeSpan FFmpegMediaSource::Duration()
    {
        return mediaDuration;
    }

    FFmpegInteropX::VideoStreamInfo FFmpegMediaSource::CurrentVideoStream()
    {
        std::lock_guard lock(mutex);
        return currentVideoStreamInfo;
    }

    FFmpegInteropX::AudioStreamInfo FFmpegMediaSource::CurrentAudioStream()
    {
        std::lock_guard lock(mutex);
        return currentAudioStreamInfo;
    }

    Collections::IVectorView<FFmpegInteropX::VideoStreamInfo> FFmpegMediaSource::VideoStreams()
    {
        return videoStreamInfos;
    }

    Collections::IVectorView<FFmpegInteropX::AudioStreamInfo> FFmpegMediaSource::AudioStreams()
    {
        return audioStreamInfos;
    }

    Collections::IVectorView<FFmpegInteropX::SubtitleStreamInfo> FFmpegMediaSource::SubtitleStreams()
    {
        return subtitleStreamInfos;
    }

    Collections::IVectorView<FFmpegInteropX::ChapterInfo> FFmpegMediaSource::ChapterInfos()
    {
        return chapterInfos;
    }

    FFmpegInteropX::FormatInfo FFmpegMediaSource::FormatInfo()
    {
        return formatInfo;
    }

    bool FFmpegMediaSource::HasThumbnail()
    {
        return thumbnailData != nullptr;
    }

    MediaPlaybackItem FFmpegMediaSource::PlaybackItem()
    {
        return playbackItemWeak.get();
    }

    void FFmpegMediaSource::SetStreamDelay(FFmpegInteropX::IStreamInfo const& stream, TimeSpan const& delay)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        AheadPauseScope aheadPause(this, false);
        for (auto provider : sampleProviders)
        {
            if (provider->StreamInfo() == stream)
            {
                provider->SetStreamDelay(delay);
                return;
            }
        }
    }

    TimeSpan FFmpegMediaSource::GetStreamDelay(FFmpegInteropX::IStreamInfo const& stream)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return TimeSpan{ 0L };
        }
        for (auto provider : sampleProviders)
        {
            if (provider->StreamInfo() == stream)
            {
                return provider->GetStreamDelay();
            }
        }

        return TimeSpan{ 0L };
    }

    MediaPlaybackSession FFmpegMediaSource::PlaybackSession()
    {
        return sessionWeak.get();
    }

    void FFmpegMediaSource::PlaybackSession(MediaPlaybackSession const& value)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        if (auto strong = sessionWeak.get())
        {
            strong.PositionChanged(sessionPositionEvent);
        }
        sessionWeak = value;
        if (value)
        {
            sessionPositionEvent = value.PositionChanged({ get_weak(), &FFmpegInteropX::implementation::FFmpegMediaSource::OnPositionChanged });
        }
    }

    void FFmpegMediaSource::Close()
    {
        Close(false);
    }

    void FFmpegMediaSource::Close(bool onMediaSourceClosed)
    {
        isShuttingDown = true;
        // Bale: a GPU decoder waiting for an output image may hold `mutex` on the sample thread. So may a read of a
        // packet source that waits for data.
        CancelGpuDecoderWaits();
        if (packetSourceReader) packetSourceReader->Cancel();
        std::lock_guard lock(mutex);


        if (onMediaSourceClosed)
        {
            if (config->General().KeepMetadataOnMediaSourceClosed())
            {
                // Save metadata before closing
                if (avFormatCtx)
                {
                    metadata->LoadMetadataTags(avFormatCtx);
                }
            }
            else
            {
                metadata->Clear();
                thumbnailData = nullptr;
            }
        }

        if (auto mss = mssWeak.get())
        {
            mss.Starting(startingRequestedToken);
            mss.SampleRequested(sampleRequestedToken);
            mss.SwitchStreamsRequested(switchStreamRequestedToken);
            mss.Closed(closeToken);
            if (pausedToken) mss.Paused(pausedToken);
            mssWeak = nullptr;
        }

        if (auto playbackItem = playbackItemWeak.get())
        {
            playbackItem.AudioTracksChanged(audioTracksChangedToken);
            playbackItem.TimedMetadataTracks().PresentationModeChanged(subtitlePresentationModeChangedToken);
            playbackItemWeak = nullptr;
        }

        PlaybackSession(nullptr);

        // Bale: the decode-ahead worker and the GPU decoder feeders use the streams and reader cleared
        // below.
        AheadShutdown();
        StopGpuDecoderFeeders();

        // Clear our data
        currentAudioStream = nullptr;
        currentVideoStream = nullptr;

        if (m_pReader != nullptr)
        {
            m_pReader->Stop();
            // Bale: detach the packet shadow under the reader's lock before it stops (below).
            m_pReader->SetBaleDemuxTap(nullptr);
        }
        if (baleDemuxPacketShadow)
        {
            // Bale: ends a blocked read on its second view and joins its thread; it holds no FFmpeg state.
            baleDemuxPacketShadow->Stop();
            baleDemuxPacketShadow = nullptr;
        }
        if (m_pReader != nullptr)
        {
            m_pReader->Flush();
            m_pReader = nullptr;
        }

        subtitleStreamProviders.clear();
        sampleProviders.clear();
        audioStreams.clear();
        videoStreams.clear();

        if (baleDemuxReader)
        {
            // Bale: reads look at the context's streams, so end them (and the handle) before it is freed. A context
            // built for bale_demux has no demuxer: avformat_close_input would close one that was never opened.
            baleDemuxReader->Close();
            baleDemuxReader = nullptr;
            BaleDemuxContext::Free(&avFormatCtx);
        }
        if (packetSourceReader)
        {
            // Bale: as above. The pointer stays, because another Close may be reading it.
            packetSourceReader->Close();
            BaleDemuxContext::Free(&avFormatCtx);
        }

        if (avFormatCtx)
        {
            avformat_close_input(&avFormatCtx);
        }

        if (avIOCtx)
        {
            avIOCtx->opaque = NULL;
            avio_closep(&avIOCtx);
        }

        if (avDict)
        {
            av_dict_free(&avDict);
        }

        if (avHardwareContext)
        {
            av_buffer_unref(&avHardwareContext);
        }
        if (avHardwareContextDefault)
        {
            av_buffer_unref(&avHardwareContextDefault);
        }

        if (deviceHandle && deviceManager)
        {
            deviceManager->CloseDeviceHandle(deviceHandle);
        }
        if (!isClosed) av_log(nullptr, AV_LOG_INFO, "Bale source: closed\n");

        device = nullptr;
        deviceContext = nullptr;
        deviceManager = nullptr;
        CloseUploadDevice();
        CloseGpuDecoderDevice();

        isClosed = true;
    }


    // Bale (bale_system_decoder_dolby): whether this file's AC-3/E-AC-3 streams go undecoded to the system decoder.
    // 1 = always; 2 = only when any audio stream of the file is E-AC-3 JOC (Atmos), whose object metadata FFmpeg's
    // decoder would drop (DecideSystemDolby). Each stream's AudioStreamInfo.DecoderEngine tells the app which way it
    // went.
    bool FFmpegMediaSource::UseSystemDolbyDecoder() const
    {
        if (baleSystemDecoderDolby != 2) return baleSystemDecoderDolby == 1;
        return baleSystemDolbyForFile != 0;
    }

    // Bale (bale_system_decoder_dolby=2): decides once per file, before any stream is set up, so switching between
    // its Dolby streams never changes decoder. An E-AC-3 stream is JOC when the demuxer's profile says so or its
    // first access unit's bitstream does (Eac3Joc.h); the second covers the routes without profiles (bale_demux,
    // packet source). The packets read for it are kept for playback. A stream whose bitstream can't be read in
    // time counts as JOC, so a file in doubt keeps its objects. Sized for the console: the first audio packets
    // usually come within the first video packets; 64 MiB bounds a slow interleave (~2% of the 3328 MiB app
    // budget, packets that playback reads next anyway).
    void FFmpegMediaSource::DecideSystemDolby()
    {
        struct Eac3Stream
        {
            bool profileJoc = false;
            int bitstreamJoc = Eac3Joc::Unknown;
            int complexity = 0;
            int packets = 0;
        };
        std::map<int, Eac3Stream> eac3;
        int dolby = 0;
        for (unsigned i = 0; i < avFormatCtx->nb_streams; i++)
        {
            auto par = avFormatCtx->streams[i]->codecpar;
            if (par->codec_type != AVMEDIA_TYPE_AUDIO || (par->codec_id != AV_CODEC_ID_AC3 && par->codec_id != AV_CODEC_ID_EAC3)) continue;
            dolby++;
            if (par->codec_id != AV_CODEC_ID_EAC3) continue;
            auto& stream = eac3[static_cast<int>(i)];
#ifdef AV_PROFILE_EAC3_DDP_ATMOS
            stream.profileJoc = par->profile == AV_PROFILE_EAC3_DDP_ATMOS;
#endif
        }
        constexpr int maxPacketsPerStream = 16;
        int read = 0;
        if (!eac3.empty())
        {
            read = m_pReader->PeekPackets([&](const AVPacket* packet)
                {
                    auto found = eac3.find(packet->stream_index);
                    if (found != eac3.end() && found->second.bitstreamJoc == Eac3Joc::Unknown && found->second.packets < maxPacketsPerStream)
                    {
                        found->second.packets++;
                        found->second.bitstreamJoc = Eac3Joc::Detect(packet->data, packet->size, found->second.complexity);
                    }
                    for (auto& [index, stream] : eac3)
                    {
                        if (stream.bitstreamJoc == Eac3Joc::Unknown && stream.packets < maxPacketsPerStream) return false;
                    }
                    return true;
                }, 4096, 64LL * 1024 * 1024);
        }
        int joc = 0;
        int unknown = 0;
        for (auto& [index, stream] : eac3)
        {
            if (stream.profileJoc || stream.bitstreamJoc == 1) joc++;
            else if (stream.bitstreamJoc == Eac3Joc::Unknown) unknown++;
            if (stream.bitstreamJoc != Eac3Joc::Unknown && stream.profileJoc != (stream.bitstreamJoc == 1))
            {
                av_log(nullptr, AV_LOG_WARNING, "Bale audio: Dolby stream %d JOC disagrees: profile %d, bitstream %d\n",
                    index, stream.profileJoc ? 1 : 0, stream.bitstreamJoc);
            }
            av_log(nullptr, AV_LOG_INFO, "Bale audio: Dolby stream %d E-AC-3 JOC: profile %d, bitstream %d (objects %d, %d packet(s))\n",
                index, stream.profileJoc ? 1 : 0, stream.bitstreamJoc, stream.complexity, stream.packets);
        }
        baleSystemDolbyForFile = joc > 0 || unknown > 0 ? 1 : 0;
        av_log(nullptr, AV_LOG_INFO, "Bale audio: %d Dolby stream(s), %d E-AC-3 JOC, %d unknown (peek %d): decoded by %s\n",
            dolby, joc, unknown, read, baleSystemDolbyForFile ? "the system decoder" : "FFmpeg");
    }

    std::shared_ptr<MediaSampleProvider> FFmpegMediaSource::CreateAudioSampleProvider(AVStream* avStream, AVCodecContext* avAudioCodecCtx, int index)
    {
        UNREFERENCED_PARAMETER(avStream);
        std::shared_ptr<MediaSampleProvider> audioSampleProvider = nullptr;
        if (avAudioCodecCtx->codec_id == AV_CODEC_ID_AAC && config->Audio().SystemDecoderAAC())
        {
            AudioEncodingProperties encodingProperties;
            if (avAudioCodecCtx->extradata_size == 0)
            {
                encodingProperties = AudioEncodingProperties::CreateAacAdts(avAudioCodecCtx->sample_rate, avAudioCodecCtx->ch_layout.nb_channels, (unsigned int)avAudioCodecCtx->bit_rate);
            }
            else
            {
                encodingProperties = AudioEncodingProperties::CreateAac(avAudioCodecCtx->profile == AV_PROFILE_AAC_HE || avAudioCodecCtx->profile == AV_PROFILE_AAC_HE_V2 ? avAudioCodecCtx->sample_rate / 2 : avAudioCodecCtx->sample_rate, avAudioCodecCtx->ch_layout.nb_channels, (unsigned int)avAudioCodecCtx->bit_rate);
            }
            audioSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, encodingProperties, HardwareDecoderStatus::Unknown));
        }
        else if (avAudioCodecCtx->codec_id == AV_CODEC_ID_MP3 && config->Audio().SystemDecoderMP3())
        {
            AudioEncodingProperties encodingProperties = AudioEncodingProperties::CreateMp3(avAudioCodecCtx->sample_rate, avAudioCodecCtx->ch_layout.nb_channels, (unsigned int)avAudioCodecCtx->bit_rate);
            audioSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, encodingProperties, HardwareDecoderStatus::Unknown));
        }
        else if ((avAudioCodecCtx->codec_id == AV_CODEC_ID_AC3 || avAudioCodecCtx->codec_id == AV_CODEC_ID_EAC3) && UseSystemDolbyDecoder())
        {
            // Bale: hand the Dolby bitstream to the system decoder untouched, like SystemDecoderAAC.
            // FFmpeg's decoder would output PCM and drop the E-AC-3 JOC (Atmos) object metadata.
            AudioEncodingProperties encodingProperties;
            unsigned channels = avAudioCodecCtx->ch_layout.nb_channels;
#ifdef AV_PROFILE_EAC3_DDP_ATMOS
            bool joc = avAudioCodecCtx->codec_id == AV_CODEC_ID_EAC3 && avAudioCodecCtx->profile == AV_PROFILE_EAC3_DDP_ATMOS;
#else
            bool joc = false;
#endif
            // An E-AC-3 JOC (Atmos) track keeps its own channel count: the system decoder's spatial
            // object output is negotiated from the input type, so a raised count could cost Atmos.
            if (baleDolbyUniformType >= 2 && !joc)
            {
                for (unsigned i = 0; i < avFormatCtx->nb_streams; i++)
                {
                    auto par = avFormatCtx->streams[i]->codecpar;
                    if ((par->codec_id == AV_CODEC_ID_AC3 || par->codec_id == AV_CODEC_ID_EAC3) &&
                        par->ch_layout.nb_channels > static_cast<int>(channels))
                    {
                        channels = par->ch_layout.nb_channels;
                    }
                }
            }
            bool eac3 = avAudioCodecCtx->codec_id == AV_CODEC_ID_EAC3 || baleDolbyUniformType == 1 || baleDolbyUniformType == 2;
            if (baleDolbyUniformType == 3)
            {
                // E-AC-3 only when the file has an E-AC-3 stream: Media Foundation starts a stream declared
                // E-AC-3 about a second later than one declared AC-3 (it tries a spatial renderer first).
                for (unsigned i = 0; i < avFormatCtx->nb_streams && !eac3; i++)
                {
                    eac3 = avFormatCtx->streams[i]->codecpar->codec_id == AV_CODEC_ID_EAC3;
                }
            }
            encodingProperties.Subtype(eac3 ? MediaEncodingSubtypes::Eac3() : MediaEncodingSubtypes::Ac3());
            encodingProperties.SampleRate(avAudioCodecCtx->sample_rate);
            encodingProperties.ChannelCount(channels);
            if (baleDolbyUniformType > 0)
            {
                av_log(nullptr, AV_LOG_INFO, "Bale audio: Dolby stream %d declared as %s %u ch (own: %s %d ch%s)\n", index,
                    eac3 ? "E-AC-3" : "AC-3", channels, avAudioCodecCtx->codec_id == AV_CODEC_ID_EAC3 ? "E-AC-3" : "AC-3",
                    avAudioCodecCtx->ch_layout.nb_channels, joc ? " JOC, own count kept" : "");
            }
            if (avAudioCodecCtx->bit_rate > 0)
            {
                encodingProperties.Bitrate((unsigned int)avAudioCodecCtx->bit_rate);
            }
            audioSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, encodingProperties, HardwareDecoderStatus::Unknown));
        }
        else
        {
            UncompressedAudioSampleProvider* uncompressed = nullptr;
            if (baleTrueHdDecoder > 0 && avAudioCodecCtx->codec_id == AV_CODEC_ID_TRUEHD)
            {
                // Bale: decode TrueHD in bale_gpu (bale_truehd_* ABI 1); FFmpeg decodes when it can't.
                auto& trueHd = BaleTrueHdExports::Get();
                uint32_t maxChannels = config->Audio().DownmixAudioStreamsToStereo() ? 2 : 8;
                void* handle = trueHd.Available() ? trueHd.create(maxChannels) : nullptr;
                if (handle)
                {
                    uncompressed = new BaleTrueHdAudioSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, trueHd, handle);
                    av_log(nullptr, AV_LOG_INFO, "Bale audio: TrueHD stream %d decoded by bale_gpu (max %u ch)\n", index, maxChannels);
                }
                else
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: TrueHD stream %d: bale_gpu decoder unavailable (%s), FFmpeg decodes\n", index,
                        trueHd.Available() ? "create failed" : trueHd.unavailableReason);
                }
            }
            if (baleFlacDecoder > 0 && avAudioCodecCtx->codec_id == AV_CODEC_ID_FLAC)
            {
                // Bale: decode FLAC in bale_gpu (bale_flac_* ABI 1); FFmpeg decodes when it can't.
                auto& flac = BaleFlacExports::Get();
                int channels = avAudioCodecCtx->ch_layout.nb_channels;
                int bps = avAudioCodecCtx->bits_per_raw_sample > 0 ? avAudioCodecCtx->bits_per_raw_sample
                    : avFormatCtx->streams[index]->codecpar->bits_per_raw_sample;
                void* handle = flac.Available() && channels > 0 && bps > 0
                    ? flac.create(static_cast<uint32_t>(channels), static_cast<uint32_t>(bps)) : nullptr;
                if (handle)
                {
                    uncompressed = new BaleFlacAudioSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, flac, handle, static_cast<uint32_t>(bps));
                    av_log(nullptr, AV_LOG_INFO, "Bale audio: FLAC stream %d decoded by bale_gpu (%d ch %d bit)\n", index, channels, bps);
                }
                else
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: FLAC stream %d: bale_gpu decoder unavailable (%s), FFmpeg decodes\n", index,
                        flac.Available() ? "create failed" : flac.unavailableReason);
                }
            }
            if (baleOpusDecoder > 0 && avAudioCodecCtx->codec_id == AV_CODEC_ID_OPUS)
            {
                // Bale: decode Opus in bale_gpu (bale_opus_* ABI 1); FFmpeg decodes when it can't.
                auto& opus = BaleOpusExports::Get();
                BaleOpusHead head{};
                bool hasHead = BaleOpusExports::ParseHead(avAudioCodecCtx->extradata, avAudioCodecCtx->extradata_size, head);
                void* handle = opus.Available() && hasHead ? opus.create(&head) : nullptr;
                if (handle)
                {
                    uncompressed = new BaleOpusAudioSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, opus, handle);
                    av_log(nullptr, AV_LOG_INFO, "Bale audio: Opus stream %d decoded by bale_gpu (%d ch, family %d)\n", index,
                        static_cast<int>(head.channels), static_cast<int>(head.mapping_family));
                }
                else
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: Opus stream %d: bale_gpu decoder unavailable (%s), FFmpeg decodes\n", index,
                        !opus.Available() ? opus.unavailableReason : (!hasHead ? "no OpusHead" : "create failed"));
                }
            }
            if (baleVorbisDecoder > 0 && avAudioCodecCtx->codec_id == AV_CODEC_ID_VORBIS)
            {
                // Bale: decode Vorbis in bale_gpu (bale_vorbis_* ABI 1); FFmpeg decodes when it can't.
                auto& vorbis = BaleVorbisExports::Get();
                const uint8_t* ident = nullptr;
                const uint8_t* setup = nullptr;
                size_t identSize = 0;
                size_t setupSize = 0;
                bool hasHeaders = BaleVorbisExports::SplitHeaders(avAudioCodecCtx->extradata, avAudioCodecCtx->extradata_size,
                    ident, identSize, setup, setupSize);
                void* handle = vorbis.Available() && hasHeaders ? vorbis.create(ident, identSize, setup, setupSize) : nullptr;
                if (handle)
                {
                    uncompressed = new BaleVorbisAudioSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, vorbis, handle);
                    av_log(nullptr, AV_LOG_INFO, "Bale audio: Vorbis stream %d decoded by bale_gpu (%d ch %d Hz)\n", index,
                        avAudioCodecCtx->ch_layout.nb_channels, avAudioCodecCtx->sample_rate);
                }
                else
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: Vorbis stream %d: bale_gpu decoder unavailable (%s), FFmpeg decodes\n", index,
                        !vorbis.Available() ? vorbis.unavailableReason : (!hasHeaders ? "extradata" : "create failed"));
                }
            }
            if (baleAlacDecoder > 0 && avAudioCodecCtx->codec_id == AV_CODEC_ID_ALAC)
            {
                // Bale: decode ALAC in bale_gpu (bale_alac_* ABI 1); FFmpeg decodes when it can't.
                auto& alac = BaleAlacExports::Get();
                const uint8_t* alacConfig = nullptr;
                bool hasConfig = BaleAlacExports::FindConfig(avAudioCodecCtx->extradata, avAudioCodecCtx->extradata_size, alacConfig);
                void* handle = alac.Available() && hasConfig ? alac.create(alacConfig, BALE_ALAC_CONFIG_SIZE) : nullptr;
                if (handle)
                {
                    uncompressed = new BaleAlacAudioSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, alac, handle);
                    av_log(nullptr, AV_LOG_INFO, "Bale audio: ALAC stream %d decoded by bale_gpu (%d ch %d bit %d Hz)\n", index,
                        avAudioCodecCtx->ch_layout.nb_channels, static_cast<int>(alacConfig[5]), avAudioCodecCtx->sample_rate);
                }
                else
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: ALAC stream %d: bale_gpu decoder unavailable (%s), FFmpeg decodes\n", index,
                        !alac.Available() ? alac.unavailableReason : (!hasConfig ? "extradata" : "create failed"));
                }
            }
            if (baleMp2Decoder > 0 && BaleMpaExports::LayersFor(avAudioCodecCtx->codec_id) != 0)
            {
                // Bale: decode MPEG audio Layer I/II in bale_gpu (bale_mpa_* ABI 1); FFmpeg decodes when it can't.
                auto& mpa = BaleMpaExports::Get();
                int channels = avAudioCodecCtx->ch_layout.nb_channels;
                int rate = avAudioCodecCtx->sample_rate;
                uint32_t layers = BaleMpaExports::LayersFor(avAudioCodecCtx->codec_id);
                void* handle = mpa.Available() && channels > 0 && rate > 0
                    ? mpa.create(static_cast<uint32_t>(channels), static_cast<uint32_t>(rate), layers) : nullptr;
                if (handle)
                {
                    uncompressed = new BaleMpaAudioSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, mpa, handle);
                    av_log(nullptr, AV_LOG_INFO, "Bale audio: MPEG audio Layer %d stream %d decoded by bale_gpu (%d ch %d Hz)\n",
                        layers == BALE_MPA_LAYER_1 ? 1 : 2, index, channels, rate);
                }
                else
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: MPEG audio stream %d: bale_gpu decoder unavailable (%s), FFmpeg decodes\n", index,
                        mpa.Available() ? "create failed" : mpa.unavailableReason);
                }
            }
            if (balePcmDecoder > 0 && BalePcmExports::CodecFor(avAudioCodecCtx->codec_id) != 0)
            {
                // Bale: unpack PCM/LPCM in bale_gpu (bale_pcm_* ABI 1); FFmpeg decodes when it can't.
                auto& pcm = BalePcmExports::Get();
                const char* reason = nullptr;
                void* handle = pcm.Open(avAudioCodecCtx, reason);
                if (handle)
                {
                    uncompressed = new BalePcmAudioSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, pcm, handle);
                    av_log(nullptr, AV_LOG_INFO, "Bale audio: PCM stream %d decoded by bale_gpu (codec %u, %d ch %d Hz)\n", index,
                        BalePcmExports::CodecFor(avAudioCodecCtx->codec_id), avAudioCodecCtx->ch_layout.nb_channels, avAudioCodecCtx->sample_rate);
                }
                else
                {
                    av_log(nullptr, AV_LOG_WARNING, "Bale audio: PCM stream %d: bale_gpu decoder unavailable (%s), FFmpeg decodes\n", index, reason);
                }
            }
            if (!uncompressed)
            {
                uncompressed = new UncompressedAudioSampleProvider(m_pReader, avFormatCtx, avAudioCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index);
            }
            uncompressed->UniformPcm = balePcmUniformType;
            uncompressed->DolbyLevelMatch = baleDolbyLevelMatch > 0 &&
                (avAudioCodecCtx->codec_id == AV_CODEC_ID_AC3 || avAudioCodecCtx->codec_id == AV_CODEC_ID_EAC3) ? 1 : 0;
            uncompressed->UseBaleSwr = baleSwr;
            if (balePcmUniformType > 0)
            {
                av_log(nullptr, AV_LOG_INFO, "Bale audio: decoded stream %d output as float 48000 Hz 8 ch (own: %d Hz %d ch)\n", index,
                    avAudioCodecCtx->sample_rate, avAudioCodecCtx->ch_layout.nb_channels);
            }
            audioSampleProvider = std::shared_ptr<MediaSampleProvider>(uncompressed);
        }

        auto hr = audioSampleProvider->Initialize();
        if (FAILED(hr))
        {
            audioSampleProvider = nullptr;
        }

        return audioSampleProvider;
    }

    bool FFmpegMediaSource::CheckUseHardwareAcceleration(AVCodecContext* avCodecCtx, HardwareAccelerationStatus const& status, HardwareDecoderStatus& hardwareDecoderStatus, int maxProfile, int maxLevel)
    {
        UNREFERENCED_PARAMETER(maxProfile);
        bool result = false;
        if (!config->IsFrameGrabber)
        {
#pragma warning (disable: 4973)

            if (config->Video().VideoDecoderMode() == VideoDecoderMode::AutomaticSystemDecoder)
            {
                result = CodecChecker::CheckUseHardwareAcceleration(status,
                    avCodecCtx->codec_id, avCodecCtx->profile, avCodecCtx->width, avCodecCtx->height);

                // check level, if restricted
                if (result && maxLevel >= 0)
                {
                    result = avCodecCtx->level <= maxLevel;
                }

                hardwareDecoderStatus = result ? HardwareDecoderStatus::Available : HardwareDecoderStatus::NotAvailable;
            }
            else if (config->Video().VideoDecoderMode() == VideoDecoderMode::ForceSystemDecoder)
            {
                result = true;
            }
            else
            {
                result = false;
            }
#pragma warning (default: 4973)

        }

        return result;
    }

    void FFmpegMediaSource::CheckUseHdr(winrt::com_ptr<MediaSourceConfig> const& config, bool checkDisplayInformation, bool& useHdr, uint64_t& windowId)
    {
        switch (config->Video().HdrSupport())
        {
        case HdrSupport::Enabled:
            useHdr = true;
            break;
        case HdrSupport::Automatic:

            if (checkDisplayInformation)
            {
                try
                {
#ifdef Win32
                    if (PlatformInfo::IsWinUI())
                    {
                        useHdr = Win32CheckHdr(windowId);
                    }
                    else
                    {
                        useHdr = UwpCheckUseHdr(windowId);
                    }
#else // UWP
                    useHdr = UwpCheckUseHdr(windowId);
#endif // Win32
                }
                catch (...)
                {
                }
            }
            break;
        default:
            break;
        }
    }

#ifdef Win32

    bool FFmpegMediaSource::Win32CheckHdr(uint64_t& windowId)
    {
        if (windowId)
        {
            Microsoft::UI::WindowId id{ windowId };
            auto displayInfo = Microsoft::Graphics::Display::DisplayInformation::CreateForWindowId(id);
            if (displayInfo)
            {
                auto colorInfo = displayInfo.GetAdvancedColorInfo();
                if (colorInfo.CurrentAdvancedColorKind() == Microsoft::Graphics::Display::DisplayAdvancedColorKind::HighDynamicRange)
                {
                    return true;
                }
            }
        }

        return false;
    }

#endif //Win32


    bool FFmpegMediaSource::UwpCheckUseHdr(uint64_t& windowId)
    {
        UNREFERENCED_PARAMETER(windowId);

        if (PlatformInfo::IsXbox())
        {
            // HdmiDisplayInformation is xbox only, DisplayInformation is non-xbox only, each being null in the other case
            auto hdmiDisplayInfo = Windows::Graphics::Display::Core::HdmiDisplayInformation::GetForCurrentView();
            if (hdmiDisplayInfo)
            {
                auto currentDisplayMode = hdmiDisplayInfo.GetCurrentDisplayMode();
                if (currentDisplayMode && currentDisplayMode.ColorSpace() == Windows::Graphics::Display::Core::HdmiDisplayColorSpace::BT2020)
                {
                    return true;
                }
            }
        }
        else
        {
            auto displayInfo = Windows::Graphics::Display::DisplayInformation::GetForCurrentView();
            if (displayInfo)
            {
                auto colorInfo = displayInfo.GetAdvancedColorInfo();
                if (colorInfo.CurrentAdvancedColorKind() == Windows::Graphics::Display::AdvancedColorKind::HighDynamicRange)
                {
                    return true;
                }
            }
        }

        return false;
    }

    std::shared_ptr<MediaSampleProvider> FFmpegMediaSource::CreateVideoSampleProvider(AVStream* avStream, AVCodecContext* avVideoCodecCtx, int index, int filmGrainMode)
    {
        std::shared_ptr<MediaSampleProvider> videoSampleProvider = nullptr;
        winrt::FFmpegInteropX::HardwareDecoderStatus hardwareDecoderStatus = HardwareDecoderStatus::Unknown;
        bool softwareStaged = false;

#pragma warning (disable: 4973)

        if (config->Video().VideoDecoderMode() == VideoDecoderMode::AutomaticSystemDecoder)
        {
            CodecChecker::Initialize();
        }

        if (avVideoCodecCtx->codec_id == AV_CODEC_ID_H264 &&
            (CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationH264(), hardwareDecoderStatus, config->Video().SystemDecoderH264MaxProfile(), config->Video().SystemDecoderH264MaxLevel())))
        {
            auto videoProperties = VideoEncodingProperties::CreateH264();
            SetBaleDecoderProperties(videoProperties);

            // Check for H264 bitstream flavor. H.264 AVC extradata starts with 1 while non AVC one starts with 0
            if (avVideoCodecCtx->extradata != nullptr && avVideoCodecCtx->extradata_size > 0 && avVideoCodecCtx->extradata[0] == 1)
            {
                videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new H264AVCSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
            }
            else
            {
                videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new NALPacketSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
            }
        }
        else if (avVideoCodecCtx->codec_id == AV_CODEC_ID_HEVC &&
            CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationHEVC(), hardwareDecoderStatus, config->Video().SystemDecoderHEVCMaxProfile(), config->Video().SystemDecoderHEVCMaxLevel()))
        {
            auto videoProperties = VideoEncodingProperties::CreateHevc();
            SetBaleDecoderProperties(videoProperties);
            // Check for HEVC bitstream flavor.
            if (avVideoCodecCtx->extradata != nullptr && avVideoCodecCtx->extradata_size > 22 &&
                (avVideoCodecCtx->extradata[0] || avVideoCodecCtx->extradata[1] || avVideoCodecCtx->extradata[2] > 1))
            {
                videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new HEVCSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
            }
            else
            {
                videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new NALPacketSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
            }
        }
        else if (avVideoCodecCtx->codec_id == AV_CODEC_ID_WMV3 &&
            CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationWMV3(), hardwareDecoderStatus, -1, -1) &&
            avVideoCodecCtx->extradata_size > 0)
        {
            auto videoProperties = VideoEncodingProperties();
            SetBaleDecoderProperties(videoProperties);
            videoProperties.Subtype(MediaEncodingSubtypes::Wmv3());

            auto extradata = array_view(avVideoCodecCtx->extradata, avVideoCodecCtx->extradata_size);
            videoProperties.SetFormatUserData(extradata);
            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
        }
        else if (avVideoCodecCtx->codec_id == AV_CODEC_ID_VC1 &&
            CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationVC1(), hardwareDecoderStatus, -1, -1) &&
            avVideoCodecCtx->extradata_size > 0)
        {
            auto videoProperties = VideoEncodingProperties();
            SetBaleDecoderProperties(videoProperties);
            videoProperties.Subtype(MediaEncodingSubtypes::Wvc1());

            auto extradata = array_view(avVideoCodecCtx->extradata, avVideoCodecCtx->extradata_size);
            videoProperties.SetFormatUserData(extradata);
            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
        }
        else if (avVideoCodecCtx->codec_id == AV_CODEC_ID_MPEG2VIDEO &&
            CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationMPEG2(), hardwareDecoderStatus, -1, -1))
        {
            auto videoProperties = VideoEncodingProperties();
            SetBaleDecoderProperties(videoProperties);
            videoProperties.Subtype(MediaEncodingSubtypes::Mpeg2());

            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
        }
        else if (avVideoCodecCtx->codec_id == AV_CODEC_ID_VP9 &&
            CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationVP9(), hardwareDecoderStatus, -1, -1))
        {
            auto videoProperties = VideoEncodingProperties();
            SetBaleDecoderProperties(videoProperties);
            videoProperties.Subtype(MediaEncodingSubtypes::Vp9());

            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
        }
        else if (avVideoCodecCtx->codec_id == AV_CODEC_ID_VP8 &&
            CheckUseHardwareAcceleration(avVideoCodecCtx, CodecChecker::HardwareAccelerationVP8(), hardwareDecoderStatus, -1, -1))

        {
            auto videoProperties = VideoEncodingProperties();
            SetBaleDecoderProperties(videoProperties);
            videoProperties.Subtype(Windows::Media::Core::CodecSubtypes::VideoFormatVP80());

            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(new CompressedSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, videoProperties, hardwareDecoderStatus));
        }
        else if (avVideoCodecCtx->hw_device_ctx)
        {
            hardwareDecoderStatus = HardwareDecoderStatus::Available;
            auto processor = BaleToneMap::Create(baleToneMap, avStream->codecpar, baleToneMapOutputWidth, baleToneMapOutputHeight, baleToneMapWhiteNits);
            auto d3d11Provider = new D3D11VideoSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, hardwareDecoderStatus, useHdr, std::move(processor), baleToneMapOutputWidth, baleToneMapOutputHeight, baleToneMapOutputDepth);
            d3d11Provider->PoolFromStream = baleD3d11vaPoolFromStream > 0;
            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(d3d11Provider);
        }
        else
        {
            if (config->Video().VideoDecoderMode() == VideoDecoderMode::AutomaticSystemDecoder)
            {
                hardwareDecoderStatus = HardwareDecoderStatus::NotAvailable;
            }
            auto uncompressed = new UncompressedVideoSampleProvider(m_pReader, avFormatCtx, avVideoCodecCtx, config.as<winrt::FFmpegInteropX::MediaSourceConfig>(), index, hardwareDecoderStatus, useHdr);
            // Bale: the pre-open grain decision (CreateVideoStream).
            uncompressed->FilmGrain.mode = filmGrainMode;
            uncompressed->StagedGrain = filmGrainMode == 3 ? 1 : 0;
            // Bale: the stage for software frames too (tone map, downscale to the target size, dither), as
            // for d3d11va: bale_tonemap, or an SDR source larger than the target. Its input is NV12/P010.
            if (!config->IsFrameGrabber)
            {
                auto parameters = avcodec_parameters_alloc();
                if (parameters && avcodec_parameters_copy(parameters, avStream->codecpar) >= 0)
                {
                    auto description = av_pix_fmt_desc_get(avVideoCodecCtx->pix_fmt);
                    int depth = description && description->nb_components > 0 ? description->comp[0].depth : 8;
                    parameters->format = depth > 8 ? AV_PIX_FMT_YUV420P10LE : AV_PIX_FMT_YUV420P;
                    int curve = baleToneMap;
                    bool larger = baleToneMapOutputWidth > 0 && baleToneMapOutputHeight > 0 &&
                        (parameters->width > baleToneMapOutputWidth || parameters->height > baleToneMapOutputHeight);
                    if (curve == 0 && larger && !BaleToneMap::IsSupportedSource(parameters)) curve = 1;
                    if (curve > 0)
                    {
                        auto processor = BaleToneMap::Create(curve, parameters, baleToneMapOutputWidth, baleToneMapOutputHeight, baleToneMapWhiteNits);
                        softwareStaged = uncompressed->SetSoftwareStage(std::move(processor), baleToneMapOutputWidth, baleToneMapOutputHeight,
                            baleToneMapOutputDepth);
                    }
                }
                avcodec_parameters_free(&parameters);
            }
            videoSampleProvider = std::shared_ptr<MediaSampleProvider>(uncompressed);
        }

#pragma warning (default: 4973)

        if (baleToneMap > 0 && videoSampleProvider->Decoder() != DecoderEngine::FFmpegD3D11HardwareDecoder && !softwareStaged)
        {
            BaleToneMap::LogIneligible();
        }
        std::shared_ptr<CompressedSampleProvider> compressed;
        if (baleCompressedColorInfo > 0)
        {
            compressed = std::dynamic_pointer_cast<CompressedSampleProvider>(videoSampleProvider);
            if (compressed)
            {
                compressed->EnableColorAttributes(useHdr);
            }
        }
        auto hr = videoSampleProvider->Initialize();

        if (FAILED(hr))
        {
            videoSampleProvider = nullptr;
        }
        else if (compressed)
        {
            // av_log, like the other Bale lines: the app captures only FFmpeg log lines starting with "Bale ".
            av_log(nullptr, AV_LOG_INFO, "Bale compressed colour info: transfer=%d primaries=%d matrix=%d range=%d hdr=%d\n",
                static_cast<int>(avStream->codecpar->color_trc), static_cast<int>(avStream->codecpar->color_primaries),
                static_cast<int>(avStream->codecpar->color_space), static_cast<int>(avStream->codecpar->color_range), useHdr ? 1 : 0);
        }

        return videoSampleProvider;
    }

    // Bale: only compressed/system-decoder providers call this; FFmpeg-decoded surfaces stay unchanged.
    void FFmpegMediaSource::SetBaleDecoderProperties(VideoEncodingProperties const& videoProperties)
    {
        // GUIDs from Windows SDK mfapi.h (local constants avoid its WINVER declaration guards):
        // https://github.com/microsoft/win32metadata/blob/main/generation/WinSDK/RecompiledIdlHeaders/um/mfapi.h
        // MF_MT_DECODER_USE_MAX_RESOLUTION {UINT32 (BOOL)}
        constexpr winrt::guid decoderUseMaxResolution{ 0x4c547c24, 0xaf9a, 0x4f38, { 0x96, 0xad, 0x97, 0x87, 0x73, 0xcf, 0x53, 0xe7 } };
        // MF_MT_DECODER_MAX_DPB_COUNT {UINT32}
        constexpr winrt::guid decoderMaxDpbCount{ 0x67be144c, 0x88b7, 0x4ca9, { 0x96, 0x28, 0xc8, 0x08, 0xd5, 0x26, 0x22, 0x17 } };
        if (baleDecoderUseMaxResolution > 0)
        {
            videoProperties.Properties().Insert(decoderUseMaxResolution, PropertyValue::CreateUInt32(1));
        }
        if (baleDecoderMaxDpbCount > 0)
        {
            videoProperties.Properties().Insert(decoderMaxDpbCount, PropertyValue::CreateUInt32(static_cast<uint32_t>(baleDecoderMaxDpbCount)));
        }
    }

    HRESULT FFmpegMediaSource::ParseOptions(PropertySet const& ffmpegOptions)
    {
        HRESULT hr = S_OK;

        // Convert FFmpeg options given in PropertySet to AVDictionary. List of options can be found in https://www.ffmpeg.org/ffmpeg-protocols.html
        if (ffmpegOptions != nullptr)
        {
            auto options = ffmpegOptions.First();

            while (options.HasCurrent())
            {
                auto key = StringUtils::PlatformStringToUtf8String(options.Current().Key());
                hstring value = StringUtils::ToString(options.Current().Value());
                if (TryParseBaleOption(key, value, hr))
                {
                    if (FAILED(hr))
                    {
                        break;
                    }
                }
                else if (!value.empty())
                {
                    // Add key and value pair entry
                    auto valCstr = StringUtils::PlatformStringToUtf8String(value);
                    if (av_dict_set(&avDict, key.c_str(), valCstr.c_str(), 0) < 0)
                    {
                        hr = E_INVALIDARG;
                        break;
                    }
                }
                options.MoveNext();
            }
        }

        return hr;
    }

    // Bale: "bale_" keys tune this fork and are never handed to FFmpeg as format options.
    // Returns false for any other key. Out-of-range or non-numeric values fail with E_INVALIDARG.
    bool FFmpegMediaSource::TryParseBaleOption(std::string const& key, hstring const& value, HRESULT& hr)
    {
        if (key.rfind("bale_", 0) != 0)
        {
            return false;
        }

        // Addresses, which don't fit the numbers below.
        if (key == "bale_packet_source_api" || key == "bale_packet_source")
        {
            auto& address = key == "bale_packet_source" ? packetSource : packetSourceApi;
            if (!PacketSourceReader::ParseAddress(StringUtils::PlatformStringToUtf8String(value), address)) hr = E_INVALIDARG;
            return true;
        }

        int* target = nullptr;
        int minimum = 0;
        int maximum = 0;
        int retired = 0;
        if (key == "bale_decode_ahead_frames") { target = &baleDecodeAheadFrames; minimum = 0; maximum = 64; }
        else if (key == "bale_dav1d_max_frame_delay") { target = &baleDav1dMaxFrameDelay; minimum = 0; maximum = 64; }
        else if (key == "bale_dav1d_export_film_grain") { target = &baleDav1dExportFilmGrain; minimum = 0; maximum = 1; }
        else if (key == "bale_film_grain_mode") { target = &baleFilmGrainMode; minimum = 0; maximum = 3; }
        // 6 (the zero-copy pool variant) was retired in bale.102: still accepted, read as 0 below.
        else if (key == "bale_d3d11_upload") { target = &baleD3d11Upload; minimum = 0; maximum = 6; }
        else if (key == "bale_tonemap") { target = &baleToneMap; minimum = 0; maximum = 2; }
        // Retired debug keys: still accepted (old ranges) so older apps that send them keep working,
        // but ignored.
        else if (key == "bale_tonemap_output") { target = &retired; minimum = 0; maximum = 15; }
        else if (key == "bale_tonemap_format") { target = &retired; minimum = 0; maximum = 3; }
        else if (key == "bale_tonemap_output_width") { target = &baleToneMapOutputWidth; minimum = 0; maximum = 8192; }
        else if (key == "bale_tonemap_output_height") { target = &baleToneMapOutputHeight; minimum = 0; maximum = 8192; }
        else if (key == "bale_tonemap_white_nits") { target = &baleToneMapWhiteNits; minimum = 0; maximum = 400; }
        else if (key == "bale_tonemap_output_depth") { target = &baleToneMapOutputDepth; minimum = 0; maximum = 10; }
        // Retired (bale.102): the dav1d zero-copy route (needed native patch p1); accepted and ignored.
        else if (key == "bale_zero_copy") { target = &retired; minimum = 0; maximum = 1; }
        else if (key == "bale_decode_thread_priority") { target = &baleDecodeThreadPriority; minimum = 0; maximum = 2; }
        else if (key == "bale_decoder_use_max_resolution") { target = &baleDecoderUseMaxResolution; minimum = 0; maximum = 1; }
        else if (key == "bale_decoder_max_dpb_count") { target = &baleDecoderMaxDpbCount; minimum = 0; maximum = 16; }
        else if (key == "bale_compressed_color_info") { target = &baleCompressedColorInfo; minimum = 0; maximum = 1; }
        else if (key == "bale_rav1g_parse") { target = &baleRav1gParse; minimum = 0; maximum = 8; }
        else if (key == "bale_rav1g_flush") { target = &baleRav1gFlush; minimum = 0; maximum = 1; }
        // Retired A/B (bale.89): the rav1g decoder size rounded up to 128; accepted and ignored.
        else if (key == "bale_rav1g_round_size") { target = &retired; minimum = 0; maximum = 1; }
        else if (key == "bale_rav1g_display") { target = &baleRav1gDisplay; minimum = 0; maximum = 1; }
        else if (key == "bale_rav1g_display_fixed_peak") { target = &baleRav1gDisplayFixedPeak; minimum = 0; maximum = 1; }
        else if (key == "bale_rav1g_display_bilinear_chroma") { target = &baleRav1gDisplayBilinearChroma; minimum = 0; maximum = 1; }
        else if (key == "bale_rav1g_perf") { target = &baleRav1gPerf; minimum = 0; maximum = 2; }
        else if (key == "bale_gpu_decode_inflight") { target = &baleGpuDecodeInflight; minimum = 1; maximum = 8; }
        else if (key == "bale_gpu_output_images") { target = &baleGpuOutputImages; minimum = 0; maximum = 16; }
        else if (key == "bale_gpu_output_textures") { target = &baleGpuOutputTextures; minimum = 0; maximum = 64; }
        else if (key == "bale_fast_seek_without_session") { target = &baleFastSeekWithoutSession; minimum = 0; maximum = 1; }
        else if (key == "bale_debug_start_stack") { target = &baleDebugStartStack; minimum = 0; maximum = 64; }
        else if (key == "bale_system_decoder_dolby") { target = &baleSystemDecoderDolby; minimum = 0; maximum = 2; }
        else if (key == "bale_dolby_level_match") { target = &baleDolbyLevelMatch; minimum = 0; maximum = 1; }
        else if (key == "bale_start_ms") { target = &baleStartMs; minimum = 0; maximum = 999999999; }
        else if (key == "bale_start_from_ms") { target = &baleStartFromMs; minimum = 0; maximum = 999999999; }
        else if (key == "bale_start_to_ms") { target = &baleStartToMs; minimum = 0; maximum = 999999999; }
        else if (key == "bale_start_mode") { target = &baleStartMode; minimum = 0; maximum = 1; }
        else if (key == "bale_start_repeat_guard") { target = &retired; minimum = 0; maximum = 1; }
        else if (key == "bale_dolby_uniform_type") { target = &baleDolbyUniformType; minimum = 0; maximum = 3; }
        else if (key == "bale_pcm_uniform_type") { target = &balePcmUniformType; minimum = 0; maximum = 1; }
        else if (key == "bale_truehd_decoder") { target = &baleTrueHdDecoder; minimum = 0; maximum = 1; }
        else if (key == "bale_flac_decoder") { target = &baleFlacDecoder; minimum = 0; maximum = 1; }
        else if (key == "bale_opus_decoder") { target = &baleOpusDecoder; minimum = 0; maximum = 1; }
        else if (key == "bale_vorbis_decoder") { target = &baleVorbisDecoder; minimum = 0; maximum = 1; }
        else if (key == "bale_alac_decoder") { target = &baleAlacDecoder; minimum = 0; maximum = 1; }
        else if (key == "bale_mp2_decoder") { target = &baleMp2Decoder; minimum = 0; maximum = 1; }
        else if (key == "bale_pcm_decoder") { target = &balePcmDecoder; minimum = 0; maximum = 1; }
        else if (key == "bale_sub_dvd_decoder") { target = &retired; minimum = 0; maximum = 1; }
        else if (key == "bale_sub_dvb_decoder") { target = &retired; minimum = 0; maximum = 1; }
        else if (key == "bale_sub_pgs_decoder") { target = &retired; minimum = 0; maximum = 1; }
        else if (key == "bale_sub_packets") { target = &baleSubPackets; minimum = 0; maximum = 1; }
        else if (key == "bale_codecpar") { target = &baleCodecPar; minimum = 0; maximum = 1; }
        else if (key == "bale_demux") { target = &baleDemux; minimum = 0; maximum = 2; }
        else if (key == "bale_demux_formats") { target = &baleDemuxFormats; minimum = 1; maximum = 15; }
        else if (key == "bale_demux_packets") { target = &baleDemuxPackets; minimum = 0; maximum = 100000; }
        else if (key == "bale_demux_seek_packets") { target = &baleDemuxSeekPackets; minimum = 0; maximum = 10000; }
        else if (key == "bale_swr") { target = &baleSwr; minimum = 0; maximum = 1; }
        else if (key == "bale_subtitle_stream") { target = &baleSubtitleStream; minimum = 0; maximum = 65535; }
        // Retired (bale.93): the audio track by AVStream index; bale_audio_ordinal replaced it.
        else if (key == "bale_audio_stream") { target = &retired; minimum = 0; maximum = 65535; }
        else if (key == "bale_audio_ordinal") { target = &baleAudioOrdinal; minimum = 0; maximum = 65535; }
        // Retired experiment (bale.95): report the keyframe as the actual start; accepted and ignored.
        else if (key == "bale_seek_actual_start") { target = &retired; minimum = 0; maximum = 1; }
        else if (key == "bale_audio_switch_in_place") { target = &baleAudioSwitchInPlace; minimum = 0; maximum = 1; }
        else if (key == "bale_subtitle_sink") { target = &baleSubtitleSink; minimum = 1; maximum = 999999999; }
        else if (key == "bale_cc_sink") { target = &baleCcSink; minimum = 1; maximum = 999999999; }
        else if (key == "bale_av1_decoder") { target = &baleAv1Decoder; minimum = 0; maximum = 1; }
        else if (key == "bale_d3d11va_pool_from_stream") { target = &baleD3d11vaPoolFromStream; minimum = 0; maximum = 1; }
        else if (key == "bale_d3d12va_probe") { target = &baleD3d12vaProbe; minimum = 0; maximum = 1; }
        // Retired experiment (bale.63-75): shader-readable decoder pools; accepted and ignored.
        else if (key == "bale_d3d11va_shader_resource") { target = &retired; minimum = 0; maximum = 1; }
        else if (key == "bale_av1_fallback_max_height") { target = &baleAv1FallbackMaxHeight; minimum = 0; maximum = 8192; }
        else
        {
            hr = E_INVALIDARG;
            return true;
        }

        auto text = StringUtils::PlatformStringToUtf8String(value);
        if (text.empty() || text.size() > 9)
        {
            hr = E_INVALIDARG;
            return true;
        }
        int parsed = 0;
        for (auto c : text)
        {
            if (c < '0' || c > '9')
            {
                hr = E_INVALIDARG;
                return true;
            }
            parsed = parsed * 10 + (c - '0');
        }
        if (parsed < minimum || parsed > maximum)
        {
            hr = E_INVALIDARG;
            return true;
        }

        *target = parsed;
        if (target == &baleD3d11Upload && parsed == 6)
        {
            baleD3d11Upload = 0;
            av_log(nullptr, AV_LOG_INFO, "Bale option bale_d3d11_upload=6 retired; ignored\n");
        }
        if (target == &retired)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale option %s retired; ignored\n", key.c_str());
        }
        return true;
    }

    bool FFmpegMediaSource::UseDecodeAhead()
    {
        // GPU decoder streams too: their feeder thread keeps the decoder busy, and the worker turns
        // decoded frames into finished samples (fence wait, copy or processing) ahead of MF's
        // requests, so the request thread, which holds `mutex`, seldom waits for the GPU.
        return baleDecodeAheadFrames > 0 && currentVideoStream &&
            (currentVideoStream->Decoder() == DecoderEngine::FFmpegSoftwareDecoder ||
                std::dynamic_pointer_cast<GpuDecoderSampleProvider>(currentVideoStream)) &&
            !config->IsFrameGrabber;
    }

    void FFmpegMediaSource::AheadLoop()
    {
        if (baleDecodeThreadPriority > 0)
        {
            SetThreadPriority(GetCurrentThread(), BaleThreadBoost::ToWin32(baleDecodeThreadPriority));
        }
        bool apartment = false;
        try
        {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            apartment = true;
        }
        catch (...)
        {
        }
        {
            std::unique_lock lock(aheadMutex);
            while (true)
            {
                auto idleStart = BaleUploadTiming::Now();
                aheadCv.wait(lock, [this]
                    {
                        return aheadStop || (aheadPauses == 0 && aheadStream && !aheadEnd && (int)aheadQueue.size() < baleDecodeAheadFrames);
                    });
                aheadIdleTicks += BaleUploadTiming::Now() - idleStart;
                if (aheadStop)
                {
                    break;
                }

                auto stream = aheadStream;
                auto generation = aheadGeneration;
                aheadBusy = true;
                lock.unlock();

                MediaStreamSample sample{ nullptr };
                auto workStart = BaleUploadTiming::Now();
                try
                {
                    sample = stream->GetNextSample();
                }
                catch (...)
                {
                    sample = nullptr;
                }
                auto work = BaleUploadTiming::Now() - workStart;

                lock.lock();
                aheadBusy = false;
                aheadWorkTicks += work;
                if (work > aheadWorkPeak) aheadWorkPeak = work;
                if (++aheadTimedSamples == 240)
                {
                    // Starved = the MF request thread found the queue empty and waited for the worker.
                    av_log(nullptr, AV_LOG_INFO,
                        "Bale decode-ahead timing: samples=%u queued=%zu work avg/max ms=%.2f/%.1f idle avg ms=%.2f starved=%u total/max ms=%.1f/%.1f.\n",
                        aheadTimedSamples, aheadQueue.size(), BaleUploadTiming::Ms(aheadWorkTicks) / aheadTimedSamples,
                        BaleUploadTiming::Ms(aheadWorkPeak), BaleUploadTiming::Ms(aheadIdleTicks) / aheadTimedSamples,
                        aheadStarvedCount, BaleUploadTiming::Ms(aheadStarvedTicks), BaleUploadTiming::Ms(aheadStarvedPeak));
                    aheadWorkTicks = aheadWorkPeak = aheadIdleTicks = aheadStarvedTicks = aheadStarvedPeak = 0;
                    aheadTimedSamples = aheadStarvedCount = 0;
                }
                if (generation == aheadGeneration && stream == aheadStream)
                {
                    if (sample)
                    {
                        aheadQueue.push_back(sample);
                    }
                    else
                    {
                        aheadEnd = true;
                    }
                }
                aheadCv.notify_all();
            }
        }
        if (apartment)
        {
            winrt::uninit_apartment();
        }
    }

    // Called with `mutex` held. Stops the worker between samples; clear also drops decoded samples
    // (their decoder state is about to be discarded by a seek, flush or stream switch).
    void FFmpegMediaSource::AheadPause(bool clear)
    {
        std::unique_lock lock(aheadMutex);
        aheadPauses++;
        if (clear)
        {
            aheadGeneration++;
            aheadQueue.clear();
            aheadEnd = false;
        }
        aheadCv.wait(lock, [this] { return !aheadBusy; });
        lock.unlock();
        // After the worker: a sample request it is in may wait for a frame the feeder still decodes.
        PauseGpuDecoderFeeders(true);
    }

    // Called with `mutex` held and the worker paused. A cancel ended the worker's sample request, which
    // marked the stream's end; the stream goes on, so the mark goes and the queued samples stay.
    void FFmpegMediaSource::AheadDropEndMark()
    {
        std::lock_guard lock(aheadMutex);
        aheadEnd = false;
        aheadCv.notify_all();
    }

    void FFmpegMediaSource::AheadResume()
    {
        PauseGpuDecoderFeeders(false);
        std::lock_guard lock(aheadMutex);
        aheadPauses--;
        aheadCv.notify_all();
    }

    void FFmpegMediaSource::AheadShutdown()
    {
        {
            std::lock_guard lock(aheadMutex);
            aheadStop = true;
            aheadCv.notify_all();
        }
        if (aheadThread.joinable())
        {
            aheadThread.join();
        }
        std::lock_guard lock(aheadMutex);
        aheadQueue.clear();
        aheadStream = nullptr;
        aheadEnd = false;
        aheadGeneration++;
    }

    // Bale: while a video sample request waits for a frame, a GPU decoder stream doesn't wait for the
    // player to return a texture (GpuDecoderSampleProvider::SetSampleRequestWaiting).
    struct GpuRequestWaitScope
    {
        std::shared_ptr<GpuDecoderSampleProvider> stream;
        explicit GpuRequestWaitScope(std::shared_ptr<MediaSampleProvider> const& provider)
            : stream(std::dynamic_pointer_cast<GpuDecoderSampleProvider>(provider))
        {
            if (stream) stream->SetSampleRequestWaiting(true);
        }
        ~GpuRequestWaitScope()
        {
            if (stream) stream->SetSampleRequestWaiting(false);
        }
        GpuRequestWaitScope(const GpuRequestWaitScope&) = delete;
        GpuRequestWaitScope& operator=(const GpuRequestWaitScope&) = delete;
    };

    // Called with `mutex` held, from OnSampleRequested for the current FFmpeg software video stream.
    MediaStreamSample FFmpegMediaSource::TakeAheadSample()
    {
        std::unique_lock lock(aheadMutex);
        if (aheadStop)
        {
            return nullptr;
        }
        if (aheadStream != currentVideoStream)
        {
            aheadGeneration++;
            aheadQueue.clear();
            aheadEnd = false;
            aheadCv.wait(lock, [this] { return !aheadBusy; });
            aheadStream = currentVideoStream;
        }
        if (!aheadThread.joinable())
        {
            aheadThread = std::thread([this] { AheadLoop(); });
        }
        aheadCv.notify_all();
        if (aheadQueue.empty() && !aheadEnd)
        {
            auto starvedStart = BaleUploadTiming::Now();
            GpuRequestWaitScope requestWaiting(aheadStream);
            aheadCv.wait(lock, [this] { return !aheadQueue.empty() || aheadEnd || aheadStop; });
            auto starved = BaleUploadTiming::Now() - starvedStart;
            aheadStarvedCount++;
            aheadStarvedTicks += starved;
            if (starved > aheadStarvedPeak) aheadStarvedPeak = starved;
        }
        aheadCv.wait(lock, [this] { return !aheadQueue.empty() || aheadEnd || aheadStop; });
        if (aheadQueue.empty())
        {
            return nullptr;
        }
        auto sample = aheadQueue.front();
        aheadQueue.pop_front();
        aheadCv.notify_all();
        return sample;
    }

    void FFmpegMediaSource::MediaStreamSourceClosed(MediaStreamSource const&, MediaStreamSourceClosedEventArgs const&)
    {
        Close(true);
    }

    void FFmpegMediaSource::CloseUploadDevice()
    {
        if (uploadDeviceHandle && uploadDeviceManager)
        {
            auto hr = uploadDeviceManager->CloseDeviceHandle(uploadDeviceHandle);
            if (FAILED(hr)) av_log(nullptr, AV_LOG_WARNING, "Bale D3D11 upload CloseDeviceHandle failed (hr=0x%08X).\n", static_cast<unsigned>(hr));
        }
        uploadDeviceHandle = nullptr;
        uploadDeviceManager = nullptr;
    }

    void FFmpegMediaSource::DisableUploadStreams(HRESULT hr)
    {
        for (auto& stream : videoStreams)
        {
            if (stream->Decoder() == DecoderEngine::FFmpegSoftwareDecoder)
            {
                auto uncompressed = std::dynamic_pointer_cast<UncompressedVideoSampleProvider>(stream);
                if (uncompressed) uncompressed->DisableUpload(hr);
            }
        }
    }

    bool FFmpegMediaSource::HasStagedGrainStream()
    {
        for (auto& stream : videoStreams)
        {
            if (stream->Decoder() == DecoderEngine::FFmpegSoftwareDecoder)
            {
                auto uncompressed = std::dynamic_pointer_cast<UncompressedVideoSampleProvider>(stream);
                if (uncompressed && (uncompressed->StagedGrain > 0 || uncompressed->HasSoftwareStage())) return true;
            }
        }
        return false;
    }

    // Called with `mutex` held. Raises the current video stream's latched fatal failure once.
    // Returns true when that stream has failed; the caller then delivers no sample.
    bool FFmpegMediaSource::RaiseBaleFatal(MediaStreamSource const& sender)
    {
        if (baleFatalRaised) return true;
        if (!currentVideoStream) return false;
        HRESULT hr = currentVideoStream->FatalError();
        if (SUCCEEDED(hr)) return false;

        baleFatalRaised = true;
        av_log(nullptr, AV_LOG_ERROR, "Bale video: stream failed (hr=0x%08X); raising MediaStreamSource error.\n", static_cast<unsigned>(hr));
        try
        {
            sender.NotifyError(hr == E_INVALIDARG
                ? MediaStreamSourceErrorStatus::UnsupportedMediaFormat
                : MediaStreamSourceErrorStatus::DecodeError);
        }
        catch (...)
        {
            av_log(nullptr, AV_LOG_WARNING, "Bale video: NotifyError failed (hr=0x%08X).\n", static_cast<unsigned>(winrt::to_hresult()));
        }
        return true;
    }

    void FFmpegMediaSource::InitializeUploadDevice(MediaStreamSource const& sender)
    {
        HRESULT hr = S_OK;
        com_ptr<ID3D11Device> uploadDevice;
        com_ptr<ID3D11DeviceContext> uploadContext;
        com_ptr<ID3D11VideoDevice> videoDevice;
        try
        {
            winrt::check_hresult(DirectXInteropHelper::GetDeviceManagerFromStreamSource(sender, uploadDeviceManager));
            if (!uploadDeviceManager) winrt::throw_hresult(E_NOINTERFACE);
            winrt::check_hresult(DirectXInteropHelper::GetDeviceFromStreamSource(uploadDeviceManager,
                uploadDevice, uploadContext, videoDevice, &uploadDeviceHandle));
        }
        catch (...)
        {
            hr = winrt::to_hresult();
        }

        if (FAILED(hr))
        {
            av_log(nullptr, AV_LOG_WARNING, "Bale D3D11 upload acquire device failed (hr=0x%08X).\n", static_cast<unsigned>(hr));
            DisableUploadStreams(hr);
            // OpenDeviceHandle can succeed even if GetVideoService fails; always close that handle.
            CloseUploadDevice();
            return;
        }

        bool active = false;
        for (auto& stream : videoStreams)
        {
            if (stream->Decoder() == DecoderEngine::FFmpegSoftwareDecoder)
            {
                auto uncompressed = std::dynamic_pointer_cast<UncompressedVideoSampleProvider>(stream);
                if (uncompressed && uncompressed->SetUploadDevice(uploadDevice, uploadContext, baleD3d11Upload) == S_OK) active = true;
            }
        }
        if (!active) CloseUploadDevice();
    }

    void FFmpegMediaSource::OnStarting(MediaStreamSource const& sender, MediaStreamSourceStartingEventArgs const& args)
    {
        // Bale: a GPU decoder waiting for an output image (e.g. while paused) may hold `mutex` on the
        // sample thread; end that wait first. The streams resume below.
        CancelGpuDecoderWaits();
        if (baleDebugStartStack > 0)
        {
            // Bale diagnostics: which Media Foundation component drives this Start (e.g. a restart loop),
            // then the first sample requests that follow it.
            baleTraceActive = baleDebugStartsLogged < baleDebugStartStack;
            if (baleTraceActive) BaleStackTrace::Log("starting", ++baleDebugStartsLogged);
            baleTraceAudio = 0;
            baleTraceVideo = 0;
        }
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }
        MediaStreamSourceStartingRequest request = args.Request();
        AheadPauseScope aheadPause(this, false);

        try
        {
            if (isFirstSeek && avHardwareContext)
            {
                HRESULT hr = DirectXInteropHelper::GetDeviceManagerFromStreamSource(sender, deviceManager);
                if (SUCCEEDED(hr))
                    hr = D3D11VideoSampleProvider::InitializeHardwareDeviceContext(sender, avHardwareContext, device, deviceContext, deviceManager, &deviceHandle);

                if (SUCCEEDED(hr))
                {
                    // assign device and context
                    for (auto& stream : videoStreams)
                    {
                        // set device pointers to stream
                        hr = stream->SetHardwareDevice(device, deviceContext, avHardwareContext);

                        if (!SUCCEEDED(hr))
                        {
                            break;
                        }
                    }
                }
                else
                {
                    // unref all hw device contexts
                    for (auto& stream : videoStreams)
                    {
                        stream->FreeHardwareDevice();
                    }
                    av_buffer_unref(&avHardwareContext);
                    device = nullptr;
                    deviceContext = nullptr;
                }
            }

            // Bale: staged grain and software stage streams need their upload device (and grain handle)
            // before any decode, including when another stream opened a hardware context. They need
            // no bale_d3d11_upload.
            if (isFirstSeek && !config->IsFrameGrabber && HasStagedGrainStream())
            {
                InitializeUploadDevice(sender);
            }

            // Bale: GPU decoder streams need the renderer's device before their first decode.
            if (isFirstSeek && !config->IsFrameGrabber && HasGpuDecoderStream())
            {
                InitializeGpuDecoderDevice(sender);
            }

            if (UseStartWindow(request))
            {
                // Bale: the film opens at the keyframe in the app's window, or exactly at its place.
                baleStartDone = true;
                if (currentVideoStream && !currentVideoStream->IsEnabled()) currentVideoStream->EnableStream();
                if (currentAudioStream && !currentAudioStream->IsEnabled()) currentAudioStream->EnableStream();
                // Mode 1: the place is the position the app set (the same one, as a rule).
                TimeSpan place = baleStartMode == 1 ? request.StartPosition().Value() : TimeSpan{ static_cast<int64_t>(baleStartMs) * 10000 };
                TimeSpan actualPosition = place;
                auto hr = SeekStartWindow(place, actualPosition);
                if (currentAudioStream)
                {
                    BaleAudioTapExports::Event(BALE_AUDIO_TAP_EVENT_DISCONTINUITY, actualPosition.count(), currentAudioStream->StreamIndex());
                }
                if (SUCCEEDED(hr))
                {
                    request.SetActualStartPosition(actualPosition);
                }
            }
            // Perform seek operation when MediaStreamSource received seek event from MediaElement
            else if (request.StartPosition() && request.StartPosition().Value().count() <= mediaDuration.count() && (!isFirstSeek || request.StartPosition().Value().count() > 0))
            {
                if (currentVideoStream && !currentVideoStream->IsEnabled())
                {
                    currentVideoStream->EnableStream();
                }

                if (currentAudioStream && !currentAudioStream->IsEnabled())
                {
                    currentAudioStream->EnableStream();
                }

                TimeSpan actualPosition = request.StartPosition().Value();
                auto hr = Seek(request.StartPosition().Value(), actualPosition, true);
                if (currentAudioStream)
                {
                    // Bale (audio tap): one discontinuity per seek, at the requested position.
                    BaleAudioTapExports::Event(BALE_AUDIO_TAP_EVENT_DISCONTINUITY, request.StartPosition().Value().count(), currentAudioStream->StreamIndex());
                }
                if (SUCCEEDED(hr))
                {
                    request.SetActualStartPosition(actualPosition);
                }
            }
        }
        catch (...)
        {
            DebugMessage(L"Exception in OnStarting()!");
        }

        // Bale: end the cancel; a stream whose sample request it ended drops the worker's end mark.
        bool cancelledRequest = false;
        for (auto& stream : videoStreams)
        {
            if (auto gpuStream = std::dynamic_pointer_cast<GpuDecoderSampleProvider>(stream))
            {
                cancelledRequest = gpuStream->ResumeAfterCancel() || cancelledRequest;
            }
        }
        if (cancelledRequest)
        {
            // Only the end mark goes: a seek above has cleared the queue already, and without one the
            // queued samples are the stream's next pictures.
            AheadDropEndMark();
        }

        isFirstSeek = false;
        isFirstSeekAfterStreamSwitch = false;
    }

    void FFmpegMediaSource::OnSampleRequested(winrt::Windows::Media::Core::MediaStreamSource const& sender, winrt::Windows::Media::Core::MediaStreamSourceSampleRequestedEventArgs const& args)
    {
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        try
        {
            // Bale: after a fatal video failure the source is in error; decode and deliver nothing.
            if (RaiseBaleFatal(sender))
            {
                return;
            }
            if (config->General().ReadAheadBufferEnabled())
            {
                m_pReader->Start();
            }
            if (currentAudioStream && IsAudioOutput(args.Request().StreamDescriptor()))
            {
                auto sample = currentAudioStream->GetNextSample();
                CheckExtendDuration(sample);
                if (baleSwitchAudioPending) BaleLogFirstSampleAfterSwitch(true, sample);
                BaleCountStartSample(true, sample);
                if (baleTraceActive) BaleTraceSample(true, sample);
                args.Request().Sample(sample);
            }
            else if (currentVideoStream && args.Request().StreamDescriptor() == currentVideoStream->StreamDescriptor())
            {
                CheckVideoDeviceChanged(sender);
                if (RaiseBaleFatal(sender))
                {
                    return;
                }
                MediaStreamSample sample{ nullptr };
                if (UseDecodeAhead())
                {
                    sample = TakeAheadSample();
                }
                else
                {
                    GpuRequestWaitScope requestWaiting(currentVideoStream);
                    sample = currentVideoStream->GetNextSample();
                }
                if (RaiseBaleFatal(sender))
                {
                    return;
                }
                CheckExtendDuration(sample);
                if (baleSwitchVideoPending) BaleLogFirstSampleAfterSwitch(false, sample);
                BaleCountStartSample(false, sample);
                if (baleTraceActive) BaleTraceSample(false, sample);
                args.Request().Sample(sample);
                // Count actual MSS handoffs, not samples merely prepared by decode-ahead.
                if (baleD3d11Upload > 0 && uploadSamplesIssued < 3 && sample)
                {
                    try
                    {
                        if (auto surface = sample.Direct3D11Surface())
                        {
                            auto desc = surface.Description();
                            av_log(nullptr, AV_LOG_INFO, "Bale D3D11 upload sample issued index=%u position_ms=%lld texture=%dx%d.\n",
                                ++uploadSamplesIssued, static_cast<long long>(sample.Timestamp().count() / 10000), desc.Width, desc.Height);
                        }
                    }
                    catch (...)
                    {
                        av_log(nullptr, AV_LOG_WARNING, "Bale D3D11 upload sample diagnostics failed (hr=0x%08X).\n", static_cast<unsigned>(winrt::to_hresult()));
                    }
                }
            }
            else
            {
                // Bale diagnostics: a request for a stream that is not the current output ends that
                // stream (null sample). Which kind it was, and whether it is one of our audio streams.
                if (baleNotCurrentRequests < 5)
                {
                    baleNotCurrentRequests++;
                    auto descriptor = args.Request().StreamDescriptor();
                    int audioIndex = -1;
                    for (auto& stream : audioStreams)
                    {
                        if (stream->StreamDescriptor() == descriptor) audioIndex = stream->StreamIndex();
                    }
                    av_log(nullptr, AV_LOG_INFO, "Bale trace: request for a stream that is not current (null returned): audio=%d stream=%d feed=%d start=%d\n",
                        descriptor.try_as<AudioStreamDescriptor>() ? 1 : 0, audioIndex, audioOutputDescriptor ? 1 : 0, baleDebugStartsLogged);
                }
                args.Request().Sample(nullptr);
            }
        }
        catch (...)
        {
            if (baleD3d11Upload > 0) av_log(nullptr, AV_LOG_WARNING, "Bale D3D11 upload OnSampleRequested failed (hr=0x%08X).\n", static_cast<unsigned>(winrt::to_hresult()));
            DebugMessage(L"Exception in OnSampleRequested()!");
        }
    }

    // Bale diagnostics: when the first audio and video sample after a stream switch were handed to
    // Media Foundation, and at which position (ms).
    void FFmpegMediaSource::BaleLogFirstSampleAfterSwitch(bool audio, MediaStreamSample const& sample)
    {
        (audio ? baleSwitchAudioPending : baleSwitchVideoPending) = false;
        av_log(nullptr, AV_LOG_INFO, "Bale switch: first %s sample after the switch: ms=%.1f position=%lld\n", audio ? "audio" : "video",
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - baleSwitchStart).count(),
            sample ? static_cast<long long>(sample.Timestamp().count() / 10000) : -1LL);
    }

    void FFmpegMediaSource::CheckExtendDuration(MediaStreamSample sample)
    {
        if (sample && config->General().AutoExtendDuration())
        {
            auto sampleEnd = sample.Timestamp() + sample.Duration();
            if (TimeSpan::zero() < mediaDuration && (mediaDuration < sampleEnd ||
                (lastDurationExtension && (mediaDuration - sampleEnd).count() < 5000000)))
            {
                auto extension = min(lastDurationExtension + 1, 5);

                mediaDuration += TimeSpan{ extension * 10000000 };
                if (auto mss = mssWeak.get())
                {
                    mss.Duration(mediaDuration);
                }

                lastDurationExtension = extension;
            }
        }
    }

    void FFmpegMediaSource::CheckVideoDeviceChanged(MediaStreamSource const& mss)
    {
        if (gpuDecoderDeviceManager)
        {
            auto gpuHr = gpuDecoderDeviceManager->TestDevice(gpuDecoderDeviceHandle);
            if (FAILED(gpuHr))
            {
                // The decoder's images live on the lost device: the stream fails (no recreate).
                CancelGpuDecoderWaits();
                AheadPauseScope aheadPause(this, true);
                for (auto& stream : videoStreams)
                {
                    if (auto gpuStream = std::dynamic_pointer_cast<GpuDecoderSampleProvider>(stream)) gpuStream->DeviceLost(gpuHr);
                }
                CloseGpuDecoderDevice();
            }
        }
        if (uploadDeviceManager)
        {
            auto uploadHr = uploadDeviceManager->TestDevice(uploadDeviceHandle);
            if (FAILED(uploadHr))
            {
                // Do not deliver queued textures from a removed/reset device. No upload retries.
                AheadPauseScope aheadPause(this, true);
                DisableUploadStreams(uploadHr);
                CloseUploadDevice();
            }
        }

        bool hasDeviceChanged = false;
        HRESULT hr = S_OK;
        if (deviceManager)
        {
            hr = deviceManager->TestDevice(deviceHandle);
            hasDeviceChanged = hr == MF_E_DXGI_NEW_VIDEO_DEVICE;
        }

        if (hasDeviceChanged && avHardwareContext)
        {
            hr = S_OK;
            av_buffer_unref(&avHardwareContext);
            device = nullptr;
            deviceContext = nullptr;

            if (deviceHandle && deviceManager)
                deviceManager->CloseDeviceHandle(deviceHandle);

            avHardwareContext = av_hwdevice_ctx_alloc(AVHWDeviceType::AV_HWDEVICE_TYPE_D3D11VA);

            if (!avHardwareContext)
            {
                hr = E_OUTOFMEMORY;
            }

            if (SUCCEEDED(hr))
            {
                hr = D3D11VideoSampleProvider::InitializeHardwareDeviceContext(mss, avHardwareContext, device, deviceContext, deviceManager, &deviceHandle);
            }

            if (SUCCEEDED(hr))
            {
                // assign device and context
                for (auto& stream : videoStreams)
                {
                    // set device pointers to stream
                    hr = stream->SetHardwareDevice(device, deviceContext, avHardwareContext);

                    if (!SUCCEEDED(hr))
                    {
                        break;
                    }
                }
            }

            if (SUCCEEDED(hr))
            {
                // We assume can seek if duration > 0.
                if (mediaDuration.count() > 0)
                {
                    // seek to last keyframe position
                    TimeSpan lastVideoTimestamp = currentVideoStream->LastSampleTimestamp;
                    TimeSpan actualPosition;
                    Seek(lastVideoTimestamp, actualPosition, false);

                    // decode video until we are at target position
                    while (true)
                    {
                        auto sample = currentVideoStream->GetNextSample();
                        if (!sample || sample.Timestamp() >= lastVideoTimestamp)
                        {
                            break;
                        }
                    }

                    // decode audio until we are at target position
                    if (currentAudioStream)
                    {
                        TimeSpan lastAudioTimestamp = currentAudioStream->LastSampleTimestamp;
                        while (true)
                        {
                            auto sample = currentAudioStream->GetNextSample();
                            if (!sample || sample.Timestamp() >= lastAudioTimestamp)
                            {
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    void FFmpegMediaSource::OnSwitchStreamsRequested(MediaStreamSource const& sender, MediaStreamSourceSwitchStreamsRequestedEventArgs const& args)
    {
        if (baleDebugStartStack > 0)
        {
            BaleStackTrace::Log("switch", baleDebugStartsLogged);
        }
        UNREFERENCED_PARAMETER(sender);
        std::lock_guard lock(mutex);
        if (isClosed)
        {
            return;
        }

        AheadPauseScope aheadPause(this, true);
        baleSwitchStart = std::chrono::steady_clock::now();

        try
        {
            bool audioSwitch = currentAudioStream && IsAudioOutput(args.Request().OldStreamDescriptor());
            int64_t tapSwitchAt = audioSwitch && currentAudioStream->LastSampleTimestamp.count() > 0 ? currentAudioStream->LastSampleTimestamp.count() : BALE_AUDIO_TAP_PTS_NONE;
            m_pReader->Stop();
            m_pReader->Flush();

            if (currentAudioStream && IsAudioOutput(args.Request().OldStreamDescriptor()))
            {
                // A Media Foundation switch ends a wrapper-side feed swap.
                audioOutputDescriptor = nullptr;
                currentAudioStream->DisableStream();
                // The old track stays available for a later feed switch.
                if (baleAudioSwitchInPlace > 0) currentAudioStream->SetShadow(true);
                currentAudioStream = nullptr;
                currentAudioStreamInfo = nullptr;
            }
            if (currentVideoStream && args.Request().OldStreamDescriptor() == currentVideoStream->StreamDescriptor())
            {
                currentVideoStream->DisableStream();
                currentVideoStream = nullptr;
                currentAudioStreamInfo = nullptr;
            }

            for (auto& stream : audioStreams)
            {
                if (stream->StreamDescriptor() == args.Request().NewStreamDescriptor())
                {
                    currentAudioStream = stream;
                    currentAudioStream->EnableStream();
                }
            }
            for (auto& stream : videoStreams)
            {
                if (stream->StreamDescriptor() == args.Request().NewStreamDescriptor())
                {
                    currentVideoStream = stream;
                    currentVideoStream->EnableStream();

                    currentVideoStreamInfo = currentVideoStream->VideoInfo();
                }
            }

            if (audioSwitch && currentAudioStream)
            {
                // Bale (audio tap): the position the new track starts from is not known yet; the old
                // track's last sample handed over is the closest (none when no sample was).
                BaleAudioTapExports::Event(BALE_AUDIO_TAP_EVENT_SWITCH, tapSwitchAt, currentAudioStream->StreamIndex());
            }
            isFirstSeekAfterStreamSwitch = config->General().FastSeekSmartStreamSwitching();
            baleSwitchAudioPending = true;
            baleSwitchVideoPending = true;
            av_log(nullptr, AV_LOG_INFO, "Bale switch: %s stream switched; reader stopped and every stream flushed (ms=%.1f, next seek %s)\n",
                audioSwitch ? "audio" : "video",
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - baleSwitchStart).count(),
                isFirstSeekAfterStreamSwitch ? "normal" : "as requested");
        }
        catch (...)
        {
            DebugMessage(L"Exception in OnSwitchStreamsRequested()!");
        }
    }

    HRESULT FFmpegMediaSource::Seek(const TimeSpan& position, TimeSpan& actualPosition, bool allowFastSeek)
    {
        DebugMessage(L"Seek\n");

        auto diffCurrent = position - currentPosition;
        auto diffLast = position - lastPosition;
        // Bale: without a MediaPlaybackSession, currentPosition/lastPosition never update, so the
        // stream-switch heuristic is skipped and fast seeks are backward-only (bale_fast_seek_without_session).
        bool hasSession = PlaybackSession() != nullptr;
        bool isSeekBeforeStreamSwitch = hasSession && allowFastSeek && config->General().FastSeekSmartStreamSwitching() && !isFirstSeekAfterStreamSwitch && diffCurrent.count() > 0 && diffCurrent.count() < 5000000 && diffLast.count() > 0 && diffLast.count() < 10000000;
        // Bale diagnostics: how each Starting position is handled (positions in ms).
        auto logSeek = [&](const char* decision, double ms)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale seek: position=%lld current=%lld last=%lld after_switch=%d decision=%s ms=%.1f\n",
                static_cast<long long>(position.count() / 10000), static_cast<long long>(currentPosition.count() / 10000),
                static_cast<long long>(lastPosition.count() / 10000), isFirstSeekAfterStreamSwitch ? 1 : 0, decision, ms);
        };
        if (isSeekBeforeStreamSwitch)
        {
            logSeek("skipped (before a stream switch)", 0.0);
            return S_OK;
        }
        else if (position == currentPosition && position == lastPosition && position == lastSeek && !isFirstSeekAfterStreamSwitch && position.count() > 0)
        {
            DebugMessage(L"Skipping double seek request.\n");
            logSeek("skipped (double)", 0.0);
            return S_OK;
        }
        else
        {
            return SeekReader(position, actualPosition, allowFastSeek);
        }
    }

    // Bale diagnostics: count the samples handed to Media Foundation since the last Starting, so a
    // Starting Media Foundation repeats shows how far each stream got before it.
    // Bale diagnostics (bale_debug_start_stack): the first sample requests after a logged Starting,
    // with the caller's stack for the first of each kind.
    void FFmpegMediaSource::BaleTraceSample(bool audio, MediaStreamSample const& sample)
    {
        int& count = audio ? baleTraceAudio : baleTraceVideo;
        if (count >= 3)
        {
            return;
        }
        if (count == 0)
        {
            BaleStackTrace::Log(audio ? "audio request" : "video request", baleDebugStartsLogged);
        }
        count++;
        if (!sample)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale trace: start=%d %s sample %d null\n", baleDebugStartsLogged, audio ? "audio" : "video", count);
            return;
        }
        av_log(nullptr, AV_LOG_INFO, "Bale trace: start=%d %s sample %d ts=%.1f dur=%.1f disc=%d key=%d\n", baleDebugStartsLogged,
            audio ? "audio" : "video", count, sample.Timestamp().count() / 10000.0, sample.Duration().count() / 10000.0,
            sample.Discontinuous() ? 1 : 0, sample.KeyFrame() ? 1 : 0);
    }

    // Bale diagnostics (bale_debug_start_stack): Media Foundation paused the source.
    void FFmpegMediaSource::OnPaused(MediaStreamSource const&, IInspectable const&)
    {
        if (baleDebugStartStack > 0)
        {
            BaleStackTrace::Log("paused", baleDebugStartsLogged);
        }
    }

    void FFmpegMediaSource::BaleCountStartSample(bool audio, const MediaStreamSample& sample)
    {
        if (!sample)
        {
            startNullSamples++;
        }
        else if (audio)
        {
            startAudioSamples++;
            startLastAudio = sample.Timestamp();
        }
        else
        {
            startVideoSamples++;
            startLastVideo = sample.Timestamp();
        }
    }

    // The reader seek of Seek (fast or normal), with its diagnostics.
    HRESULT FFmpegMediaSource::SeekReader(const TimeSpan& position, TimeSpan& actualPosition, bool allowFastSeek)
    {
        bool hasSession = PlaybackSession() != nullptr;
        bool sessionlessFastSeek = !hasSession && baleFastSeekWithoutSession > 0;
        bool fastSeek = allowFastSeek && config->General().FastSeek() && currentVideoStream && (hasSession || sessionlessFastSeek) && !isFirstSeekAfterStreamSwitch;
        lastSeek = position;
        // Bale: decoded-ahead samples predate the seek. Callers hold `mutex`; pause clears the queue
        // and waits for the worker to finish its current sample.
        AheadPauseScope aheadPause(this, true);
        auto seekStart = std::chrono::steady_clock::now();
        auto hr = m_pReader->Seek(position, actualPosition, lastPosition, fastSeek, currentVideoStream, currentAudioStream, fastSeek && sessionlessFastSeek);
        av_log(nullptr, AV_LOG_INFO, "Bale seek: position=%lld after_switch=%d decision=%s ms=%.1f actual start=%lld (hr=0x%08X) since last start: video=%d to %lld audio=%d to %lld null=%d\n",
            static_cast<long long>(position.count() / 10000), isFirstSeekAfterStreamSwitch ? 1 : 0,
            fastSeek ? "fast seek" : "normal seek",
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - seekStart).count(),
            static_cast<long long>(actualPosition.count() / 10000), static_cast<unsigned>(hr),
            startVideoSamples, static_cast<long long>(startLastVideo.count() / 10000),
            startAudioSamples, static_cast<long long>(startLastAudio.count() / 10000), startNullSamples);
        startVideoSamples = startAudioSamples = startNullSamples = 0;
        startLastVideo = startLastAudio = TimeSpan{ -1 };
        if (fastSeek && sessionlessFastSeek && SUCCEEDED(hr))
        {
            av_log(nullptr, AV_LOG_INFO, "Bale seek: sessionless fast seek target=%lld landed=%lld ms\n",
                static_cast<long long>(position.count() / 10000), static_cast<long long>(actualPosition.count() / 10000));
        }
        return hr;
    }

    // Bale (bale_start_ms): whether this Starting opens the film at its place. Once per source; mode 0 on the
    // first Starting (Media Foundation's own, at 0 or without a position), mode 1 on the first one with a position
    // > 0. Not for a place after the end.
    bool FFmpegMediaSource::UseStartWindow(MediaStreamSourceStartingRequest const& request) const
    {
        if (baleStartMs <= 0 || baleStartDone || config->IsFrameGrabber) return false;
        if (baleStartMode == 0)
        {
            return isFirstSeek && (mediaDuration.count() <= 0 || TimeSpan{ static_cast<int64_t>(baleStartMs) * 10000 } <= mediaDuration);
        }
        return request.StartPosition() && request.StartPosition().Value().count() > 0 && request.StartPosition().Value() <= mediaDuration;
    }

    // Bale (bale_start_ms): one fast seek backward-only from the window's end (FFmpegReader::SeekFast, on the video
    // stream). A keyframe at or after the window's start: the film starts there (actualPosition = it, or the end of
    // the first clean audio sample, as any fast seek). One before it: no keyframe lies in the window, and this one
    // is also the one before the place, so the reader stands where a normal seek to the place puts it: the start is
    // the place, and Media Foundation decodes up to it. Without video (every audio packet starts cleanly): a normal
    // seek to the place.
    // Why (Bale, console, H.264 1080p from a far server, 5 resumed starts each): 1.5 s from the jump to PLAYING
    // landing exactly, 0.15 s landing on a keyframe.
    HRESULT FFmpegMediaSource::SeekStartWindow(TimeSpan place, TimeSpan& actualPosition)
    {
        auto start = std::chrono::steady_clock::now();
        int64_t placeMs = place.count() / 10000;
        int64_t fromMs = baleStartFromMs > 0 ? baleStartFromMs : placeMs;
        int64_t toMs = baleStartToMs > 0 ? baleStartToMs : placeMs;
        bool window = fromMs <= placeMs && placeMs <= toMs;
        if (!window) fromMs = toMs = placeMs;
        const char* result = "exact";
        TimeSpan landed{ -1 };
        HRESULT hr = S_OK;
        if (!currentVideoStream)
        {
            result = "exact (no video)";
            hr = SeekReader(place, actualPosition, false);
        }
        else
        {
            lastSeek = place;
            AheadPauseScope aheadPause(this, true);
            TimeSpan to{ toMs * 10000 };
            hr = m_pReader->Seek(to, landed, lastPosition, true, currentVideoStream, currentAudioStream, true);
            // A reader that couldn't seek fast (an earlier read error) seeks normally to the window's end and
            // reports no landing: then it may stand after the place.
            if (SUCCEEDED(hr) && landed.count() < 0) hr = E_FAIL;
            if (SUCCEEDED(hr) && landed >= TimeSpan{ fromMs * 10000 })
            {
                actualPosition = landed;
                result = "keyframe";
            }
            else if (SUCCEEDED(hr))
            {
                actualPosition = place;
            }
            else
            {
                // The reader's state after a failed seek is unknown: a normal seek to the place.
                result = "exact (no keyframe seek)";
                hr = SeekReader(place, actualPosition, false);
            }
        }
        av_log(nullptr, AV_LOG_INFO, "Bale start: place=%lld window=%lld..%lld%s landed=%lld start=%lld %s on %s Starting ms=%.1f (hr=0x%08X)\n",
            static_cast<long long>(placeMs), static_cast<long long>(fromMs), static_cast<long long>(toMs), window ? "" : " (ignored: place outside)",
            static_cast<long long>(landed.count() >= 0 ? landed.count() / 10000 : -1), static_cast<long long>(actualPosition.count() / 10000),
            result, baleStartMode == 0 ? "the first" : "the first positioned",
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(), static_cast<unsigned>(hr));
        return hr;
    }

    void FFmpegMediaSource::OnPositionChanged(MediaPlaybackSession const& sender, IInspectable const& args)
    {
        UNREFERENCED_PARAMETER(sender);
        UNREFERENCED_PARAMETER(args);
        std::lock_guard lock(mutex);
        if (isClosed || isShuttingDown)
        {
            return;
        }

        try
        {
            lastPosition = currentPosition;
            currentPosition = sender.Position();
        }
        catch (...)
        {
            // The session may already be torn down (e.g. the player was disposed); never throw out of
            // a Media Foundation event handler.
        }
    }

    // Static functions passed to FFmpeg
    static int FileStreamRead(void* ptr, uint8_t* buf, int bufSize)
    {
        FFmpegMediaSource* mss = reinterpret_cast<FFmpegMediaSource*>(ptr);
        ULONG bytesRead = 0;
        HRESULT hr = mss->fileStreamData->Read(buf, bufSize, &bytesRead);

        if (FAILED(hr))
        {
            return -1;
        }

        // If we succeed but don't have any bytes, assume end of file
        if (bytesRead == 0)
        {
            return AVERROR_EOF;  // Let FFmpeg know that we have reached eof
        }

        // Check encoding in case of external subtitle parser
        if (!mss->streamEncodingChecked && mss->config->IsExternalSubtitleParser && !mss->config->Subtitles().ExternalSubtitleEncoding())
        {
            // Make sure we have at least 4 bytes for BOM check
            bool isEof = false;
            while (bytesRead < (ULONG)min(bufSize, 4) && !isEof)
            {
                ULONG read = 0;
                hr = mss->fileStreamData->Read(buf + bytesRead, bufSize - bytesRead, &read);
                if (FAILED(hr))
                {
                    return -1;
                }
                else if (read == 0)
                {
                    isEof = true;
                }

                bytesRead += read;
            }

            // first check BOM
            auto encoding = TextEncodingDetect::CheckBOM(buf, bytesRead);
            if (encoding == TextEncodingDetect::None)
            {
                // if no BOM is present, make sure we read the first chunk for full probing
                while (bytesRead < (ULONG)bufSize && !isEof)
                {
                    ULONG read = 0;
                    hr = mss->fileStreamData->Read(buf + bytesRead, bufSize - bytesRead, &read);
                    if (FAILED(hr))
                    {
                        return -1;
                    }
                    else if (read == 0)
                    {
                        isEof = true;
                    }

                    bytesRead += read;
                }

                TextEncodingDetect detect;
                encoding = detect.DetectEncoding(buf, bytesRead);
            }

            mss->streamEncoding = encoding;
            mss->streamEncodingChecked = true;
        }

        return bytesRead;
    }

    // Static function to seek in file stream. Credit to Philipp Sch http://www.codeproject.com/Tips/489450/Creating-Custom-FFmpeg-IO-Context
    static int64_t FileStreamSeek(void* ptr, int64_t pos, int whence)
    {
        FFmpegMediaSource* mss = reinterpret_cast<FFmpegMediaSource*>(ptr);
        if (whence == AVSEEK_SIZE)
        {
            // get stream size
            STATSTG status;
            if (FAILED(mss->fileStreamData->Stat(&status, STATFLAG_NONAME)))
            {
                return -1;
            }
            return status.cbSize.QuadPart;
        }
        else
        {
            LARGE_INTEGER in;
            in.QuadPart = pos;
            ULARGE_INTEGER out = { 0 };

            if (FAILED(mss->fileStreamData->Seek(in, whence, &out)))
            {
                return -1;
            }

            return out.QuadPart; // Return the new position:
        }
    }


    // Static functions passed to FFmpeg
    static int InputStreamRead(void* ptr, uint8_t* buf, int bufSize)
    {
        FFmpegMediaSource* mss = reinterpret_cast<FFmpegMediaSource*>(ptr);
        ULONG bytesRead = 0;
        auto buffer = NativeBuffer::NativeBufferFactory::CreateNativeBuffer(buf, bufSize);
        auto readFunction = mss->inputStream.ReadAsync(buffer, bufSize, InputStreamOptions::None);
        auto resultBuffer = readFunction.get();

        // The buffer returned by ReadAsync may not be the same as the one we passed in. In that case, we need to copy the data to our original buffer.
        if (resultBuffer != buffer)
        {
            auto resultData = resultBuffer.data();
            auto resultSize = resultBuffer.Length();
            if (resultSize > (ULONG)bufSize)
            {
                return -1;
            }
            memcpy(buf, resultData, resultSize);
        }
        bytesRead = resultBuffer.Length();

        // If we succeed but don't have any bytes, assume end of file
        if (bytesRead == 0)
        {
            return AVERROR_EOF;  // Let FFmpeg know that we have reached eof
        }

        // Check encoding in case of external subtitle parser
        if (!mss->streamEncodingChecked && mss->config->IsExternalSubtitleParser && !mss->config->Subtitles().ExternalSubtitleEncoding())
        {
            // first check BOM
            auto encoding = TextEncodingDetect::CheckBOM(buf, bytesRead);
            if (encoding == TextEncodingDetect::None)
            {
                TextEncodingDetect detect;
                encoding = detect.DetectEncoding(buf, bytesRead);
            }

            mss->streamEncoding = encoding;
            mss->streamEncodingChecked = true;
        }

        return bytesRead;
    }


    static int IsShuttingDown(void* ptr)
    {
        FFmpegMediaSource* mss = reinterpret_cast<FFmpegMediaSource*>(ptr);
        if (mss->isShuttingDown)
        {
            return 1;
        }
        return 0;
    }
}

// Bale: plain C exports (no WinRT API change) so the app can create rav1g's process-wide device and
// compile its pipeline states before the first AV1 stream opens. They return at once and start the
// device once per process, whichever comes first: 0 = started now, 1 = already started earlier, -1 =
// no thread could start (or, for _prepare, a bit that is not RAV1G_PREPARE_*). The adapter is rav1g's
// choice (the first hardware adapter, the only one on Xbox); a stream whose MF device is on another
// adapter fails as before.
//
// bale_rav1g_prewarm: every pipeline state (RAV1G_PREPARE_ALL), for when the title is not known.
// bale_rav1g_prewarm_prepare: rav1g's RAV1G_PREPARE_ONLY with the RAV1G_PREPARE_* bits of the title
// (passed through unchanged): its bit depth, the display pass of its transfer when the pass will run
// (none on an HDR display), film grain and super-resolution when its sequence header has them. A
// stream that needs more compiles the rest at its decoder creation.
static int BaleRav1gPrewarm(uint32_t prepare)
{
    static std::atomic<bool> started{ false };
    if (started.exchange(true)) return 1;
    try
    {
        std::thread([prepare]
        {
            auto start = std::chrono::steady_clock::now();
            av_log(nullptr, AV_LOG_INFO, "Bale rav1g: prewarm started (prepare=0x%X)\n", prepare);
            const auto& device = BaleRav1gDevice::Get(6, prepare);
            auto elapsed = [start]
            {
                return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
            };
            auto ms = elapsed();
            if (SUCCEEDED(device.status))
            {
                // Device creation returns while the prepared pipeline states still compile; ready is
                // when they all exist (rav1g_device_wait_pipelines; the first decoder creation would
                // wait too). A stream that opened first decides the device: its prepare is logged.
                const auto& api = BaleRav1gExports::Get();
                auto deviceMs = ms;
                int pipelines = api.deviceWaitPipelines ? static_cast<int>(api.deviceWaitPipelines(device.device)) : -1;
                ms = elapsed();
                av_log(nullptr, AV_LOG_INFO, "Bale rav1g: prewarm ready ms=%lld (device ms=%lld pipelines=%d prepare=0x%X)\n", ms,
                    deviceMs, pipelines, device.prepare);
            }
            else
            {
                av_log(nullptr, AV_LOG_WARNING, "Bale rav1g: prewarm failed (status=0x%08X) ms=%lld\n",
                    static_cast<unsigned>(device.status), static_cast<long long>(ms));
            }
        }).detach();
    }
    catch (...)
    {
        started = false;
        return -1;
    }
    return 0;
}

namespace winrt::FFmpegInteropX::implementation
{
    bool FFmpegMediaSource::IsAudioOutput(IMediaStreamDescriptor const& descriptor)
    {
        if (audioOutputDescriptor) return descriptor == audioOutputDescriptor;
        return currentAudioStream && descriptor == currentAudioStream->StreamDescriptor();
    }

    int FFmpegMediaSource::SwitchAudioFeed(int ordinal)
    {
        std::lock_guard lock(mutex);
        if (isClosed || !currentAudioStream || !avFormatCtx) return -1;
        if (baleAudioSwitchInPlace <= 0)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale switch: audio feed switch needs bale_audio_switch_in_place=1\n");
            return 1;
        }
        // The ordinal counts every audio stream in container order, as bale_audio_ordinal.
        int index = -1;
        for (int i = 0, n = 0; i < static_cast<int>(avFormatCtx->nb_streams); i++)
        {
            if (avFormatCtx->streams[i]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
            if (n++ == ordinal)
            {
                index = i;
                break;
            }
        }
        std::shared_ptr<MediaSampleProvider> next;
        for (auto& stream : audioStreams)
        {
            if (stream->StreamIndex() == index) next = stream;
        }
        if (!next)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale switch: audio feed switch: no opened audio track for ordinal %d\n", ordinal);
            return 1;
        }
        if (next == currentAudioStream) return 0;

        // Media Foundation keeps its decoder only for the same format: compare what each track
        // delivers (subtype, sample rate, channels, bits).
        try
        {
            auto from = currentAudioStream->StreamDescriptor().as<AudioStreamDescriptor>().EncodingProperties();
            auto to = next->StreamDescriptor().as<AudioStreamDescriptor>().EncodingProperties();
            if (from.Subtype() != to.Subtype() || from.SampleRate() != to.SampleRate() || from.ChannelCount() != to.ChannelCount() ||
                from.BitsPerSample() != to.BitsPerSample())
            {
                av_log(nullptr, AV_LOG_INFO, "Bale switch: audio feed switch to ordinal %d not possible: formats differ (%s %u Hz %u ch %u bit -> %s %u Hz %u ch %u bit)\n",
                    ordinal, winrt::to_string(from.Subtype()).c_str(), from.SampleRate(), from.ChannelCount(), from.BitsPerSample(),
                    winrt::to_string(to.Subtype()).c_str(), to.SampleRate(), to.ChannelCount(), to.BitsPerSample());
                return 1;
            }
        }
        catch (...)
        {
            return -1;
        }

        auto start = std::chrono::steady_clock::now();
        m_pReader->Stop();
        auto previous = currentAudioStream;
        if (!audioOutputDescriptor) audioOutputDescriptor = previous->StreamDescriptor();
        // Continue right after the last sample handed over: drop the new track's packets up to it.
        auto continueAt = previous->LastSampleTimestamp;
        previous->Flush(false);
        previous->DisableStream();
        previous->SetShadow(true);
        next->Flush(false);
        // The new track's buffer can end before continueAt: the reader runs ahead of the old track
        // only, and a track with long packets (FLAC frames of 4096 samples or more) can be handed
        // over further than the others were read. Read on until a packet starts after continueAt,
        // or the new track would start behind the old one.
        size_t dropped = 0;
        size_t reads = 0;
        while (true)
        {
            if (next->packetBuffer->IsEmpty())
            {
                if (!next->packetBuffer->ReadUntilNotEmpty(m_pReader)) break;
                reads++;
            }
            auto packet = next->packetBuffer->PeekPacket();
            auto pts = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
            if (pts == AV_NOPTS_VALUE || next->ConvertPosition(pts) > continueAt) break;
            next->packetBuffer->DropPackets(1);
            dropped++;
        }
        auto buffered = next->packetBuffer->PacketCount();
        next->EnableStream();
        currentAudioStream = next;
        currentAudioStreamInfo = next->AudioInfo();
        BaleAudioTapExports::Event(BALE_AUDIO_TAP_EVENT_SWITCH, continueAt.count(), index);
        av_log(nullptr, AV_LOG_INFO, "Bale switch: audio feed switched to ordinal %d (stream %d) after %lld, no Media Foundation switch (buffered packets=%zu, dropped=%zu, reads=%zu, ms=%.1f)\n",
            ordinal, index, static_cast<long long>(continueAt.count() / 10000), buffered, dropped, reads,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
        return 0;
    }
}

// Bale: plain C export (no WinRT API change). Switches the audio track without a Media Foundation
// stream switch: the selected audio stream is fed from the audio track with this ordinal (0-based,
// every audio stream in container order), continuing after the last sample handed over. Only for a
// track with the same format (subtype, sample rate, channels, bits) and with
// bale_audio_switch_in_place=1 (inactive tracks buffered). 0 = switched, 1 = not possible (switch
// tracks through Media Foundation instead), -1 = error. source: the FFmpegMediaSource's default
// interface (IInspectable*).
extern "C" __declspec(dllexport) int bale_audio_switch_feed(void* source, int ordinal)
{
    if (!source || ordinal < 0) return -1;
    try
    {
        winrt::FFmpegInteropX::FFmpegMediaSource media{ nullptr };
        winrt::copy_from_abi(media, source);
        return winrt::get_self<winrt::FFmpegInteropX::implementation::FFmpegMediaSource>(media)->SwitchAudioFeed(ordinal);
    }
    catch (...)
    {
        return -1;
    }
}

extern "C" __declspec(dllexport) int bale_rav1g_prewarm(void)
{
    return BaleRav1gPrewarm(RAV1G_PREPARE_ALL);
}

extern "C" __declspec(dllexport) int bale_rav1g_prewarm_prepare(uint32_t prepare)
{
    if (prepare & ~BaleRav1gDevice::PrepareBits) return -1;
    // Without RAV1G_PREPARE_ONLY rav1g prepares every state anyway.
    return BaleRav1gPrewarm(prepare);
}
