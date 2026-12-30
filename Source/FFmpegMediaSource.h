#pragma once
#include "FFmpegMediaSource.g.h"
#include "pch.h"
#include <thread>
#include <condition_variable>
#include <chrono>
#include "MediaSampleProvider.h"
#include "SubtitleProvider.h"
#include "AttachedFileHelper.h"
#include "MediaSourceConfig.h"
#include "CodecChecker.h"
#include "MediaMetadata.h"
#include "text_encoding_detect.h"
#include "GpuDecoderImagePool.h"

class BaleDemuxPackets;
class BaleDemuxReader;
class PacketSourceReader;

namespace winrt::FFmpegInteropX::implementation
{
    using namespace winrt::Windows::Foundation;
    using namespace winrt::Windows::Foundation::Collections;
    using namespace winrt::Windows::Media::Core;
    using namespace winrt::Windows::Media::Playback;
    using namespace winrt::Windows::Storage::Streams;

#ifdef Win32
    using namespace winrt::Microsoft::UI::Dispatching;
#else
    using namespace winrt::Windows::System;
#endif

    using namespace TextEncoding;

    struct FFmpegMediaSource : FFmpegMediaSourceT<FFmpegMediaSource>
    {
        virtual ~FFmpegMediaSource();

#ifdef Win32
        ///<summary>Creates a FFmpegMediaSource from a stream.</summary>
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromStreamAsync(IRandomAccessStream stream, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId)
        {
            return CreateFromStreamInternalAsync(stream, config, windowId);
        }

        ///<summary>Creates a FFmpegMediaSource from a input stream.</summary>
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromInputStreamAsync(IInputStream stream, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId)
        {
            return CreateFromInputStreamInternalAsync(stream, config, windowId);
        }

        ///<summary>Creates a FFmpegMediaSource from a Uri.</summary>
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromUriAsync(hstring uri, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId)
        {
            return CreateFromUriInternalAsync(uri, config, windowId);
        }

        ///<summary>Creates a FFmpegMediaSource from a file.</summary>
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromFileAsync(hstring fileName, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId)
        {
            return CreateFromUriInternalAsync(fileName, config, windowId);
        }
#endif


        ///<summary>Creates a FFmpegMediaSource from a stream.</summary>
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromStreamAsync(IRandomAccessStream stream, FFmpegInteropX::MediaSourceConfig config)
        {
            return CreateFromStreamInternalAsync(stream, config, 0);
        }

        ///<summary>Creates a FFmpegMediaSource from a stream.</summary>
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromStreamAsync(IRandomAccessStream stream)
        {
            return CreateFromStreamInternalAsync(stream, FFmpegInteropX::MediaSourceConfig(), 0);
        }

        ///<summary>Creates a FFmpegMediaSource from a input stream.</summary>
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromInputStreamAsync(IInputStream stream, FFmpegInteropX::MediaSourceConfig config)
        {
            return CreateFromInputStreamInternalAsync(stream, config, 0);
        }

        ///<summary>Creates a FFmpegMediaSource from a input stream.</summary>
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromInputStreamAsync(IInputStream stream)
        {
            return CreateFromInputStreamInternalAsync(stream, FFmpegInteropX::MediaSourceConfig(), 0);
        }

        ///<summary>Creates a FFmpegMediaSource from a Uri.</summary>
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromUriAsync(hstring uri, FFmpegInteropX::MediaSourceConfig config)
        {
            return CreateFromUriInternalAsync(uri, config, 0);
        }

        ///<summary>Creates a FFmpegMediaSource from a Uri.</summary>
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromUriAsync(hstring uri)
        {
            return CreateFromUriInternalAsync(uri, FFmpegInteropX::MediaSourceConfig(), 0);
        }

#ifndef UWP
        ///<summary>Creates a FFmpegMediaSource from a file.</summary>
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromFileAsync(hstring fileName, FFmpegInteropX::MediaSourceConfig config)
        {
            return CreateFromUriInternalAsync(fileName, config, 0);
        }

        ///<summary>Creates a FFmpegMediaSource from a file.</summary>
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromFileAsync(hstring fileName)
        {
            return CreateFromUriInternalAsync(fileName, FFmpegInteropX::MediaSourceConfig(), 0);
        }
#endif

        ///<summary>Sets the subtitle delay for all subtitle streams. Use negative values to speed them up, positive values to delay them.</summary>
        void SetSubtitleDelay(TimeSpan const& delay);

        ///<summary>Sets FFmpeg audio filters. This replaces any filters which were already set.</summary>
        void SetFFmpegAudioFilters(hstring const& audioFilters);

        ///<summary>Sets FFmpeg audio filters for audio stream specified by audioStreamIndex. This replaces any filters which were already set.</summary>
        void SetFFmpegAudioFilters(hstring const& audioFilters, winrt::FFmpegInteropX::AudioStreamInfo const& audioStream);

        ///<summary>Sets FFmpeg video filters. This replaces any filters which were already set.</summary>
        ///<remarks>Using FFmpeg video filters will degrade playback performance, since they run on the CPU and not on the GPU.</remarks>
        void SetFFmpegVideoFilters(hstring const& videoFilters);

        ///<summary>Sets FFmpeg video filters for the video stream specified by videoStreamIndex. This replaces any filters which were already set.</summary>
        ///<remarks>Using FFmpeg video filters will degrade playback performance, since they run on the CPU and not on the GPU.</remarks>
        void SetFFmpegVideoFilters(hstring const& videoFilters, winrt::FFmpegInteropX::VideoStreamInfo const& videoStream);

        ///<summary>Disables audio filters.</summary>
        void ClearFFmpegAudioFilters();

        ///<summary>Disables audio filters for the specified audio stream.</summary>
        void ClearFFmpegAudioFilters(winrt::FFmpegInteropX::AudioStreamInfo const& audioStream);

        ///<summary>Clears video filters.</summary>
        void ClearFFmpegVideoFilters();

        ///<summary>Disables audio filters for the specified video stream.</summary>
        void ClearFFmpegVideoFilters(winrt::FFmpegInteropX::VideoStreamInfo const& videoStream);

        ///<summary>Gets audio filters for the specified audio stream.</summary>
        hstring GetFFmpegAudioFilters(winrt::FFmpegInteropX::AudioStreamInfo const& audioStream);

        ///<summary>Gets video filters for the specified video stream.</summary>
        hstring GetFFmpegVideoFilters(winrt::FFmpegInteropX::VideoStreamInfo const& videoStream);

        ///<summary>Sends a command to audio filters on all audio streams.</summary>
        FFmpegInteropX::FilterCommandResult SendFFmpegAudioFilterCommand(winrt::hstring target, winrt::hstring command, winrt::hstring arguments);

        ///<summary>Sends a command to audio filters on the specified audio stream.</summary>
        FFmpegInteropX::FilterCommandResult SendFFmpegAudioFilterCommand(winrt::hstring target, winrt::hstring command, winrt::hstring arguments, winrt::FFmpegInteropX::AudioStreamInfo const& audioStream);

        ///<summary>Sends a command to video filters on all video streams.</summary>
        FFmpegInteropX::FilterCommandResult SendFFmpegVideoFilterCommand(winrt::hstring target, winrt::hstring command, winrt::hstring arguments);

        ///<summary>Sends a command to video filters on the specified video stream.</summary>
        FFmpegInteropX::FilterCommandResult SendFFmpegVideoFilterCommand(winrt::hstring target, winrt::hstring command, winrt::hstring arguments, winrt::FFmpegInteropX::VideoStreamInfo const& videoStream);


        ///<summary>Extracts an embedded thumbnail, if one is available (see HasThumbnail).</summary>
        FFmpegInteropX::MediaThumbnailData ExtractThumbnail();

        ///<summary>Gets the MediaStreamSource. Using the MediaStreamSource will prevent subtitles from working. Please use CreateMediaPlaybackItem instead.</summary>
        MediaStreamSource GetMediaStreamSource();

        ///<summary>Creates a MediaPlaybackItem for playback.</summary>
        MediaPlaybackItem CreateMediaPlaybackItem();

        ///<summary>Creates a MediaPlaybackItem for playback which starts at the specified stream offset.</summary>
        MediaPlaybackItem CreateMediaPlaybackItem(TimeSpan const& startTime);

        ///<summary>Creates a MediaPlaybackItem for playback which starts at the specified stream offset and ends after the specified duration.</summary>
        MediaPlaybackItem CreateMediaPlaybackItem(TimeSpan const& startTime, TimeSpan const& durationLimit);

        ///<summary>Creates a MediaPlaybackItem, assigns it to MediaPlayer.Source and waits for MediaOpened or MediaFailed (throws in that case).</summary>
        ///<remarks>This will also automatically cleanup resources, if MediaPlayer switches to a different file, or it's Source property is assigned null.</remarks>
        IAsyncAction OpenWithMediaPlayerAsync(MediaPlayer mediaPlayer);

        ///<summary>Adds an external subtitle from a stream.</summary>
        ///<param name="stream">The subtitle stream.</param>
        ///<param name="streamName">The name to use for the subtitle.</param>
        IAsyncOperation<IVectorView<FFmpegInteropX::SubtitleStreamInfo>> AddExternalSubtitleAsync(IRandomAccessStream stream, hstring streamName);

        ///<summary>Adds an external subtitle from a stream.</summary>
        ///<param name="stream">The subtitle stream.</param>
        IAsyncOperation<IVectorView<FFmpegInteropX::SubtitleStreamInfo>> AddExternalSubtitleAsync(IRandomAccessStream stream);

        ///<summary>Starts filling the read-ahead buffer, if enabled in the configuration.</summary>
        ///<remarks>Let the stream buffer fill before starting playback.</remarks>
        void StartBuffering();

        ///<summary>Gets the configuration that has been passed when creating the MSS instance.</summary>
        FFmpegInteropX::MediaSourceConfig Configuration();

        ///<summary>Gets the metadata tags available in the file.</summary>
        IMapView<hstring, IVectorView<hstring>> MetadataTags();

        ///<summary>Gets the duration of the stream. Returns zero, if this is streaming media.</summary>
        TimeSpan Duration();

        ///<summary>Gets the current video stream information.</summary>
        FFmpegInteropX::VideoStreamInfo CurrentVideoStream();

        ///<summary>Gets the current audio stream information.</summary>
        FFmpegInteropX::AudioStreamInfo CurrentAudioStream();

        ///<summary>Gets video stream information</summary>
        IVectorView<FFmpegInteropX::VideoStreamInfo> VideoStreams();

        ///<summary>Gets audio stream information.</summary>
        IVectorView<FFmpegInteropX::AudioStreamInfo> AudioStreams();

        ///<summary>Gets subtitle stream information.</summary>
        IVectorView<FFmpegInteropX::SubtitleStreamInfo> SubtitleStreams();

        ///<summary>Gets chapter information.</summary>
        IVectorView<FFmpegInteropX::ChapterInfo> ChapterInfos();

        ///<summary>Gets format information.</summary>
        FFmpegInteropX::FormatInfo FormatInfo();

        ///<summary>Gets a boolean indication if a thumbnail is embedded in the file.</summary>
        bool HasThumbnail();

        ///<summary>Gets the MediaPlaybackItem that was created before by using CreateMediaPlaybackItem.</summary>
        MediaPlaybackItem PlaybackItem();

        ///<summary>Gets or sets the MediaPlaybackSession associated with this FFmpeg source. Used when FastSeek is enabled.</summary>
        ///<remarks>After playback has started, please assign MediaPlayer.PlaybackSession to this .</remarks>
        MediaPlaybackSession PlaybackSession();
        void PlaybackSession(MediaPlaybackSession const& value);

        ///<summary>Sets a presentation timestamp delay for the given stream. Audio, video and subtitle synchronisation can be achieved this way. A positive value will cause samples (or subtitles) to be rendered at a later time. A negative value will make rendering come sooner</summary>
        void SetStreamDelay(winrt::FFmpegInteropX::IStreamInfo const& stream, winrt::Windows::Foundation::TimeSpan const& delay);

        ///<summary>Gets the presentation timestamp delay for the given stream. </summary>
        winrt::Windows::Foundation::TimeSpan GetStreamDelay(winrt::FFmpegInteropX::IStreamInfo const& stream);

        void Close();

        FFmpegMediaSource(winrt::com_ptr<MediaSourceConfig> const& interopConfig, uint64_t windowId, bool useHdr);

    private:

        HRESULT CreateMediaStreamSource(IRandomAccessStream const& stream);
        HRESULT CreateMediaStreamSource(IInputStream const& stream);
        HRESULT CreateMediaStreamSource(hstring const& uri);
        HRESULT InitFFmpegContext();
        HRESULT OpenBaleDemux();
        bool UsePacketSource() const;
        HRESULT OpenPacketSource();
        bool UseSystemDolbyDecoder() const;
        void DecideSystemDolby();
        MediaStreamSource CreateMediaStreamSource();
        MediaSource CreateMediaSource();
        std::shared_ptr<MediaSampleProvider> CreateAudioStream(AVStream* avStream, int index);
        std::shared_ptr<MediaSampleProvider> CreateVideoStream(AVStream* avStream, int index);
        std::shared_ptr<SubtitleProvider> CreateSubtitleSampleProvider(AVStream* avStream, int index);
        std::shared_ptr<MediaSampleProvider> CreateAudioSampleProvider(AVStream* avStream, AVCodecContext* avCodecCtx, int index);
        std::shared_ptr<MediaSampleProvider> CreateVideoSampleProvider(AVStream* avStream, AVCodecContext* avCodecCtx, int index, int filmGrainMode);
        HRESULT ParseOptions(PropertySet const& ffmpegOptions);
        void MediaStreamSourceClosed(MediaStreamSource const& sender, MediaStreamSourceClosedEventArgs const& args);
        void OnStarting(MediaStreamSource const& sender, MediaStreamSourceStartingEventArgs const& args);
        void OnSampleRequested(MediaStreamSource const& sender, MediaStreamSourceSampleRequestedEventArgs const& args);
        void CheckVideoDeviceChanged(MediaStreamSource const& mss);
        void OnSwitchStreamsRequested(MediaStreamSource  const& sender, MediaStreamSourceSwitchStreamsRequestedEventArgs  const& args);
        void OnPaused(MediaStreamSource const& sender, IInspectable const& args);
        void BaleTraceSample(bool audio, MediaStreamSample const& sample);
        void OnAudioTracksChanged(MediaPlaybackItem  const& sender, IVectorChangedEventArgs  const& args);
        void OnPresentationModeChanged(MediaPlaybackTimedMetadataTrackList  const& sender, TimedMetadataPresentationModeChangedEventArgs  const& args);
        void InitializePlaybackItem(MediaPlaybackItem  const& playbackitem);
        bool CheckUseHardwareAcceleration(AVCodecContext* avCodecCtx, HardwareAccelerationStatus const& status, HardwareDecoderStatus& hardwareDecoderStatus, int maxProfile, int maxLevel);
        static void CheckUseHdr(winrt::com_ptr<MediaSourceConfig> const& config, bool checkDisplayInformation, bool& useHdr, uint64_t& windowId);
#ifdef Win32
        static bool Win32CheckHdr(uint64_t& windowId);
#endif
        static bool UwpCheckUseHdr(uint64_t& windowId);
        void CheckExtendDuration(MediaStreamSample sample);
        MediaThumbnailData ExtractThumbnail(AVStream* avStream);

        void Close(bool onMediaSourceClosed);
        static bool IsOnUIThread();

    public://internal:
        static IAsyncOperation<winrt::FFmpegInteropX::FFmpegMediaSource> ReadExternalSubtitleStreamAsync(IRandomAccessStream stream, hstring streamName, winrt::FFmpegInteropX::MediaSourceConfig const& config, VideoStreamDescriptor videoDescriptor, uint64_t windowId, bool useHdr);
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromStreamInternalAsync(IRandomAccessStream stream, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId);
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromInputStreamInternalAsync(IInputStream stream, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId);
        static IAsyncOperation<FFmpegInteropX::FFmpegMediaSource> CreateFromUriInternalAsync(hstring uri, FFmpegInteropX::MediaSourceConfig config, uint64_t windowId);
        static winrt::com_ptr<FFmpegMediaSource> CreateFromStream(IRandomAccessStream const& stream, winrt::com_ptr<MediaSourceConfig> const& config, uint64_t windowId, bool useHdr);
        static winrt::com_ptr<FFmpegMediaSource> CreateFromInputStream(IInputStream const& stream, winrt::com_ptr<MediaSourceConfig> const& config, uint64_t windowId, bool useHdr);
        static winrt::com_ptr<FFmpegMediaSource> CreateFromUri(hstring  const& uri, winrt::com_ptr<MediaSourceConfig>  const& config, uint64_t windowId, bool useHdr);
        HRESULT Seek(TimeSpan const& position, TimeSpan& actualPosition, bool allowFastSeek);

        std::shared_ptr<MediaSampleProvider> VideoSampleProvider()
        {
            return currentVideoStream;
        }

        std::shared_ptr<FFmpegReader> m_pReader;
        AVDictionary* avDict = nullptr;
        AVIOContext* avIOCtx = nullptr;
        AVFormatContext* avFormatCtx = nullptr;
        winrt::com_ptr<IStream> fileStreamData = { nullptr };
        // Bale: the app's seekable stream, kept for bale_demux shadow mode's second view (BaleDemux.h).
        IRandomAccessStream baleDemuxSource = { nullptr };
        IInputStream inputStream = { nullptr };
        TextEncodingDetect::Encoding streamEncoding = TextEncodingDetect::None;
        bool streamEncodingChecked = false;
        winrt::com_ptr<MediaSourceConfig> config = { nullptr };
        bool isShuttingDown = false;

        std::vector<std::shared_ptr<SubtitleProvider>> subtitleStreamProviders;

    private:

        winrt::weak_ref<MediaStreamSource> mssWeak = { nullptr };
        winrt::event_token startingRequestedToken{};
        winrt::event_token sampleRequestedToken{};
        winrt::event_token switchStreamRequestedToken{};
        winrt::event_token closeToken{};
        winrt::event_token pausedToken{};

        winrt::weak_ref<MediaPlaybackItem> playbackItemWeak = { nullptr };
        IVector<FFmpegInteropX::AudioStreamInfo> audioStrInfos = { nullptr };
        IVector<FFmpegInteropX::SubtitleStreamInfo> subtitleStrInfos = { nullptr };
        IVector<FFmpegInteropX::VideoStreamInfo> videoStrInfos = { nullptr };

        std::vector<std::shared_ptr<MediaSampleProvider>> sampleProviders;
        std::vector<std::shared_ptr<MediaSampleProvider>> audioStreams;
        std::vector<std::shared_ptr<MediaSampleProvider>> videoStreams;

        std::shared_ptr<MediaSampleProvider> currentVideoStream = { nullptr };
        std::shared_ptr<MediaSampleProvider> currentAudioStream = { nullptr };
        FFmpegInteropX::AudioStreamInfo currentAudioStreamInfo = { nullptr };
        FFmpegInteropX::VideoStreamInfo currentVideoStreamInfo = { nullptr };
        int thumbnailStreamIndex = 0;

        winrt::event_token audioTracksChangedToken{};
        winrt::event_token subtitlePresentationModeChangedToken{};

        IVectorView<FFmpegInteropX::VideoStreamInfo> videoStreamInfos = { nullptr };
        IVectorView<FFmpegInteropX::AudioStreamInfo> audioStreamInfos = { nullptr };
        IVectorView<FFmpegInteropX::SubtitleStreamInfo> subtitleStreamInfos = { nullptr };
        IVectorView<FFmpegInteropX::ChapterInfo> chapterInfos = { nullptr };
        FFmpegInteropX::FormatInfo formatInfo = { nullptr };

        std::shared_ptr<AttachedFileHelper> attachedFileHelper = { nullptr };

        std::shared_ptr<MediaMetadata> metadata = { nullptr };
        MediaThumbnailData thumbnailData = nullptr;

        std::recursive_mutex mutex;

        // Bale tuning, read from FFmpegOptions keys starting with "bale_" (never passed to FFmpeg).
        int baleDecodeAheadFrames = 0;
        int baleDav1dMaxFrameDelay = 0;
        int baleDav1dExportFilmGrain = 0;
        int baleFilmGrainMode = 0;
        // 0 = off; 1-5 = upload diagnostics on (the staged upload itself needs no key). 6, the
        // zero-copy pool variant, was retired in bale.102 and reads as 0.
        int baleD3d11Upload = 0;
        // Opt-in D3D11 10-bit PQ -> NV12 BT.709: 0 = off, 1 = BT.2390, 2 = Hable.
        int baleToneMap = 0;
        // Bale: target size of the processed output (0 = source size); fit inside, aspect kept.
        int baleToneMapOutputWidth = 0;
        int baleToneMapOutputHeight = 0;
        // Bale: 8 = the stage writes dithered NV12 when it can (an 8-bit display); 0 or 10 = P010 as before.
        int baleToneMapOutputDepth = 0;
        // Bale: the SDR white (nits) the tone map maps to, for the stage and rav1g's display pass (0 or unset =
        // 100; 1-79 act as 80; at most 400).
        int baleToneMapWhiteNits = 0;
        int baleDecodeThreadPriority = 0;
        int baleDecoderUseMaxResolution = 0;
        int baleDecoderMaxDpbCount = 0;
        // 1 = propagate container colour/static HDR attributes to system video decoders.
        int baleCompressedColorInfo = 0;
        // Bale: rav1g frames in parse and parse threads (0 = rav1g's defaults).
        int baleRav1gParse = 0;
        // Bale: 1 (default) = rav1g_decoder_flush on a seek after the drain; 0 = the drain only (A/B).
        int baleRav1gFlush = 1;
        // Bale: 1 = rav1g's per-frame timing on the delivery line (diagnostic; process-wide callback).
        int baleRav1gPerf = 0;
        // Bale: 1 = rav1g writes the tone-mapped, display-size image itself (its display pass) where the
        // stage would run; 0 = the stage (BaleToneMap) as before.
        int baleRav1gDisplay = 0;
        // Bale debug A/B for rav1g's display pass (process-wide in rav1g): 1 = the configured source peak
        // instead of the metadata's; 1 = bilinear chroma. Unset = rav1g's defaults.
        int baleRav1gDisplayFixedPeak = 0;
        int baleRav1gDisplayBilinearChroma = 0;
        // Bale: access units a GPU decoder stream keeps in flight (0 = the provider's default, 3).
        int baleGpuDecodeInflight = 0;
        // Bale: most player-side textures a GPU decoder stream keeps (0 = no limit; below 4 acts as 4).
        int baleGpuOutputTextures = 0;
        // Bale: output images per GPU decoder stream (0 = the provider's 10; 1-3 act as 4; at most 16).
        int baleGpuOutputImages = 0;
        // Bale: fast seek without a MediaPlaybackSession (e.g. IMFMediaEngine), backward-only.
        int baleFastSeekWithoutSession = 0;
        // Bale diagnostics: log the caller's stack (module+offset) for the first N Starting events and
        // every stream switch (0 = off, at most 64).
        int baleDebugStartStack = 0;
        int baleDebugStartsLogged = 0;
        // Bale diagnostics: sample requests traced since the last logged Starting (first 3 per kind),
        // and requests for a stream that is not the current output (null returned).
        bool baleTraceActive = false;
        int baleTraceAudio = 0;
        int baleTraceVideo = 0;
        int baleNotCurrentRequests = 0;
        // Bale diagnostics: samples handed to Media Foundation since the last Starting, per stream.
        int startVideoSamples = 0;
        int startAudioSamples = 0;
        int startNullSamples = 0;
        TimeSpan startLastVideo{ -1 };
        TimeSpan startLastAudio{ -1 };
        // 1 = AC-3/E-AC-3 packets go undecoded to the system Dolby decoder (keeps E-AC-3 JOC/Atmos).
        // 2 = as 1 when any audio stream of the file is E-AC-3 JOC (Atmos), else as 0 (decided per file).
        int baleSystemDecoderDolby = 0;
        // bale_system_decoder_dolby=2's decision for this file (DecideSystemDolby): 0 = FFmpeg, else the system
        // decoder (-1 = not decided, which keeps the objects).
        int baleSystemDolbyForFile = -1;
        // 1 = AC-3/E-AC-3 decoded by FFmpeg gets the system decoder's loudness (BaleDolbyLevel.h). 0 = FFmpeg's.
        int baleDolbyLevelMatch = 0;
        // Bale: where the film opens (OnStarting, SeekStartWindow). bale_start_ms = the place (0 = from the
        // beginning, as upstream); bale_start_from_ms <= place <= bale_start_to_ms = a window of keyframes that
        // will do instead (unset: the place itself). bale_start_mode 0 = on the first Starting, 1 = on the first
        // Starting with a position > 0 (the app sets it).
        int baleStartMs = 0;
        int baleStartFromMs = 0;
        int baleStartToMs = 0;
        int baleStartMode = 0;
        bool baleStartDone = false;
        // Bale (with bale_system_decoder_dolby): declare every AC-3/E-AC-3 track with one media type, so
        // bale_audio_switch_feed can switch between them without a Media Foundation switch (the E-AC-3
        // decoder also decodes AC-3). 1 = subtype E-AC-3 for AC-3 tracks too; 2 = also the largest
        // channel count of the file's Dolby tracks, except for E-AC-3 JOC (Atmos) tracks, which keep
        // their own. 3 = as 2, but subtype E-AC-3 only when the file has an E-AC-3 stream (else AC-3 for
        // all). 0 = each track's own type.
        int baleDolbyUniformType = 0;
        // Bale: 1 = every decoded audio track is output as float32, 48 kHz, 7.1, so the feed switch
        // covers switches between decoded tracks (DTS, TrueHD, FLAC, PCM). 0 = the codec's format.
        int balePcmUniformType = 0;
        // Bale: 1 = decode Dolby TrueHD with bale_gpu's bale_truehd_* (ABI 1) instead of FFmpeg's truehd
        // decoder; FFmpeg decodes when the exports are missing or create fails. 0 = FFmpeg.
        int baleTrueHdDecoder = 0;
        // Bale: 1 = decode FLAC with bale_gpu's bale_flac_* (ABI 1) instead of FFmpeg's flac decoder;
        // FFmpeg decodes when the exports are missing or create fails. 0 = FFmpeg.
        int baleFlacDecoder = 0;
        // Bale: 1 = decode Opus with bale_gpu's bale_opus_* (ABI 1) instead of FFmpeg's opus/libopus
        // decoder; FFmpeg decodes when the exports are missing, the OpusHead is missing or create fails. 0 = FFmpeg.
        int baleOpusDecoder = 0;
        // Bale: 1 = decode Vorbis with bale_gpu's bale_vorbis_* (ABI 1) instead of FFmpeg's vorbis decoder;
        // FFmpeg decodes when the exports are missing, the extradata doesn't split or create fails. 0 = FFmpeg.
        int baleVorbisDecoder = 0;
        // Bale: 1 = decode ALAC with bale_gpu's bale_alac_* (ABI 1) instead of FFmpeg's alac decoder;
        // FFmpeg decodes when the exports are missing, no ALACSpecificConfig is found or create fails. 0 = FFmpeg.
        int baleAlacDecoder = 0;
        // Bale: 1 = decode MPEG audio Layer I/II with bale_gpu's bale_mpa_* (ABI 1) instead of FFmpeg's mp1/mp2
        // decoders; FFmpeg decodes when the exports are missing or create fails. 0 = FFmpeg.
        int baleMp2Decoder = 0;
        // Bale: 1 = decode PCM/LPCM (container pcm_*, pcm_bluray, pcm_dvd) with bale_gpu's bale_pcm_* (ABI 1)
        // instead of FFmpeg's pcm_* decoders; FFmpeg decodes when the exports are missing or create fails. 0 = FFmpeg.
        int balePcmDecoder = 0;
        // Bale: 1 = decode DVD subtitles (sink mode only) with bale_gpu's bale_sub_dvd_* (ABI 1) instead of
        // FFmpeg's dvdsub decoder; FFmpeg decodes when the exports are missing or create fails. 0 = FFmpeg.
        int baleSubDvdDecoder = 0;
        // Bale: 1 = decode DVB subtitles (sink mode only) with bale_gpu's bale_sub_dvb_* (ABI 1) instead of
        // FFmpeg's dvbsub decoder; FFmpeg decodes when the exports are missing or create fails. 0 = FFmpeg.
        int baleSubDvbDecoder = 0;
        // Bale: 1 = decode PGS subtitles (sink mode only) with bale_gpu's bale_sub_pgs_* (ABI 1) instead of
        // FFmpeg's pgssub decoder; FFmpeg decodes when the exports are missing or create fails. 0 = FFmpeg.
        int baleSubPgsDecoder = 0;
        // Bale: 1 = hand PGS, DVD and DVB packets of sink streams to bale_gpu undecoded (bale_sub_packets_* ABI 1);
        // the app's decoder times the events. Before the three decoder keys; unavailable = they apply. 0 = off.
        int baleSubPackets = 0;
        // Bale: 1 = shadow mode for bale_gpu's video parameter parser (bale_codecpar_* ABI 1, BaleCodecPar.h):
        // at open each video stream is parsed again and compared with FFmpeg's values, mismatches logged;
        // FFmpeg's values stay in use. 0 = upstream (nothing called). 2 is reserved ("use ours").
        int baleCodecPar = 0;
        // Bale: 1 = shadow mode for bale_gpu's container demuxer (bale_demux_* ABI 1, BaleDemux.h): after
        // avformat_find_stream_info it is opened on a second view of a seekable stream, its format and
        // track fields compared with FFmpeg's, mismatches logged, and closed. 0 = upstream (nothing called).
        // 2 = open, read and seek through it instead of libavformat, on a seekable stream (BaleDemuxReader.h);
        // libavformat opens the stream when that fails.
        int baleDemux = 0;
        // Bale: BALE_DEMUX_FORMAT_* bits bale_demux may handle (1 Matroska/WebM, 2 MP4, 4 fMP4 stream, 8 MPEG-TS).
        int baleDemuxFormats = 1;
        // Bale (with bale_demux=1): FFmpeg packets compared with bale_demux's after open (0 = no packet
        // comparison, nothing started) and after each demuxer seek (BaleDemuxPackets.h).
        int baleDemuxPackets = 0;
        int baleDemuxSeekPackets = 200;
        std::shared_ptr<BaleDemuxPackets> baleDemuxPacketShadow;
        // Bale (with bale_demux=2): set while avFormatCtx is the one BaleDemuxContext.h built, without a demuxer:
        // it must not reach avformat_find_stream_info or avformat_close_input.
        std::shared_ptr<BaleDemuxReader> baleDemuxReader;
        // Bale (bale_packet_source_api, bale_packet_source): addresses of a huitzil_pks_api and a huitzil_pks_source the app keeps
        // valid until the create call returns (huitzil_packet_source.h); both or neither (0). It is read instead of the
        // app's stream and of bale_demux. Never log them.
        uintptr_t packetSourceApi = 0;
        uintptr_t packetSource = 0;
        // Set while avFormatCtx is the one PacketSourceContext.h built, without a demuxer, as with baleDemuxReader.
        // Set at open and never reset: Close cancels it before it takes `mutex`, which a sample thread may hold in
        // a blocked read.
        std::shared_ptr<PacketSourceReader> packetSourceReader;
        int baleSwr = 0;
        // Bitmap subtitle stream (AVStream index) whose decoded rects go to bale_gpu's overlay
        // bound to bale_subtitle_sink (a token); -1/0 = none, the upstream ImageCue path.
        int baleSubtitleStream = -1;
        // Bale: the audio track to open as the default instead of FFmpeg's best stream, so the app
        // need not switch tracks right after open: the N-th audio stream in demux order (0-based,
        // counting every AVMEDIA_TYPE_AUDIO stream, decodable or not). -1 = FFmpeg's choice.
        int baleAudioOrdinal = -1;
        // Bale: 1 = inactive audio tracks keep their newest packets (15 s) for bale_audio_switch_feed;
        // a Media Foundation track switch runs as upstream (reader flush and a normal seek), keeping
        // the old track buffered. 0 = upstream.
        int baleAudioSwitchInPlace = 0;
        // Bale (bale_audio_switch_feed): the audio stream Media Foundation selected, when the track
        // feeding it was swapped inside the wrapper; null while they are the same.
        IMediaStreamDescriptor audioOutputDescriptor{ nullptr };
        bool IsAudioOutput(IMediaStreamDescriptor const& descriptor);
    public:
        // Bale (bale_audio_switch_feed): feed the selected audio stream from the audio track with this
        // ordinal. 0 = switched, 1 = not possible without a Media Foundation switch, -1 = error.
        int SwitchAudioFeed(int ordinal);
    private:
        HRESULT SeekReader(const TimeSpan& position, TimeSpan& actualPosition, bool allowFastSeek);
        bool UseStartWindow(MediaStreamSourceStartingRequest const& request) const;
        HRESULT SeekStartWindow(TimeSpan place, TimeSpan& actualPosition);
        int baleSubtitleSink = 0;
        // Bale: token of the app's in-band caption decoder (bale_gpu bale_cc_*, BaleCaptionSink.h);
        // video packets of H.264, HEVC and MPEG-2 streams are handed to it. 0 = off.
        int baleCcSink = 0;
        bool TryParseBaleOption(std::string const& key, hstring const& value, HRESULT& hr);
        void SetBaleDecoderProperties(Windows::Media::MediaProperties::VideoEncodingProperties const& videoProperties);

        // Bale decode-ahead: a worker decodes FFmpeg software video samples ahead of the
        // MediaStreamSource requests, so conversion and decode bursts overlap with playback.
        // The worker never takes `mutex`; every path that changes decoder or reader state pauses it.
        std::thread aheadThread;
        std::mutex aheadMutex;
        std::condition_variable aheadCv;
        std::deque<MediaStreamSample> aheadQueue;
        std::shared_ptr<MediaSampleProvider> aheadStream;
        uint64_t aheadGeneration = 0;
        int aheadPauses = 0;
        bool aheadBusy = false;
        bool aheadEnd = false;
        bool aheadStop = false;
        // Bale debug: QPC ticks summed per 240 produced samples, guarded by aheadMutex.
        int64_t aheadWorkTicks = 0, aheadWorkPeak = 0, aheadIdleTicks = 0, aheadStarvedTicks = 0, aheadStarvedPeak = 0;
        unsigned aheadTimedSamples = 0, aheadStarvedCount = 0;
        void AheadLoop();
        void AheadPause(bool clear);
        void AheadResume();
        void AheadShutdown();
        bool UseDecodeAhead();
        MediaStreamSample TakeAheadSample();
        struct AheadPauseScope
        {
            FFmpegMediaSource* owner;
            AheadPauseScope(FFmpegMediaSource* owner, bool clear) : owner(owner) { owner->AheadPause(clear); }
            ~AheadPauseScope() { owner->AheadResume(); }
        };

        winrt::weak_ref<MediaPlaybackSession> sessionWeak = { nullptr };
        winrt::event_token sessionPositionEvent{};

        TimeSpan mediaDuration{};

        AVBufferRef* avHardwareContext = nullptr;
        AVBufferRef* avHardwareContextDefault = nullptr;
        com_ptr<ID3D11Device> device;
        com_ptr<ID3D11DeviceContext> deviceContext;
        HANDLE deviceHandle = nullptr;
        com_ptr<IMFDXGIDeviceManager> deviceManager;

        // Bale: upload-only manager/handle, never an FFmpeg hardware device context.
        com_ptr<IMFDXGIDeviceManager> uploadDeviceManager;
        HANDLE uploadDeviceHandle = nullptr;
        unsigned uploadSamplesIssued = 0; // Under mutex; first three texture samples per source only.
        void InitializeUploadDevice(MediaStreamSource const& sender);
        void DisableUploadStreams(HRESULT hr);
        void CloseUploadDevice();
        // Bale: true once the current video stream's latched failure was raised (NotifyError).
        bool baleFatalRaised = false; // Under mutex.
        // Bale: set by CreateVideoStream when it refused the stream (a GPU decoder
        // fallback above bale_av1_fallback_max_height); a refused default stream fails the open.
        bool baleVideoRefused = false;
        bool RaiseBaleFatal(MediaStreamSource const& sender);
        bool HasStagedGrainStream();

        // Bale: 1 = AV1 decodes on the GPU with rav1g (GpuDecoderSampleProvider); 0 = the FFmpeg paths.
        // Falls back to them at open when rav1g cannot take the stream.
        int baleAv1Decoder = 0;
        // Bale: with the GPU AV1 decoder requested, the tallest source the software fallback may take
        // when that decoder declines at open; a taller one is refused, so the app replans (0 = no limit).
        int baleAv1FallbackMaxHeight = 0;
        // Bale: 1 = size the d3d11va decoder pool from the stream's SPS (HEVC); 0 = FFmpeg's pool.
        int baleD3d11vaPoolFromStream = 0;
        // Bale: 1 = log whether the GPU would decode each hardware-decoded video stream through D3D12
        // video (D3D12VideoDecodeProbe.h); diagnostic only, decoding is unchanged. 0 = off.
        int baleD3d12vaProbe = 0;
        std::shared_ptr<MediaSampleProvider> CreateGpuDecoderStream(AVStream* avStream, int index);
        // Image pools of the GPU decoder streams, filled at open and never changed afterwards: a
        // Starting or Close request cancels their waits before it takes `mutex` (a decoder waiting for
        // an image may hold it on the sample thread).
        std::vector<std::shared_ptr<GpuDecoderImagePool>> gpuDecoderPools;
        void CancelGpuDecoderWaits();
        void PauseGpuDecoderFeeders(bool pause);
        void StopGpuDecoderFeeders();
        // Renderer device handle for the GPU decoder streams (not an FFmpeg hardware device).
        com_ptr<IMFDXGIDeviceManager> gpuDecoderDeviceManager;
        HANDLE gpuDecoderDeviceHandle = nullptr;
        void InitializeGpuDecoderDevice(MediaStreamSource const& sender);
        void CloseGpuDecoderDevice();
        bool HasGpuDecoderStream();

        uint64_t windowId;
        bool useHdr;

        bool isFirstSeek;
        bool isFirstSeekAfterStreamSwitch = false;
        // Bale diagnostics: a stream switch and the first audio/video sample handed over after it.
        std::chrono::steady_clock::time_point baleSwitchStart{};
        bool baleSwitchAudioPending = false;
        bool baleSwitchVideoPending = false;
        void BaleLogFirstSampleAfterSwitch(bool audio, MediaStreamSample const& sample);
        void BaleCountStartSample(bool audio, MediaStreamSample const& sample);

        int lastDurationExtension = 0;

        bool isClosed = false;

        TimeSpan currentPosition{ 0 };
        TimeSpan lastPosition{ 0 };
        TimeSpan lastSeek{ 0 };

        void OnPositionChanged(MediaPlaybackSession const& sender, IInspectable const& args);
    };
}
namespace winrt::FFmpegInteropX::factory_implementation
{
    struct FFmpegMediaSource : FFmpegMediaSourceT<FFmpegMediaSource, implementation::FFmpegMediaSource>
    {
    };
}
