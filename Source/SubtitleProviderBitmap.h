#pragma once

#include "SubtitleProvider.h"
#include "BaleSubtitleSink.h"
#include "BaleSubDvd.h"
#include "BaleSubDvb.h"
#include "BaleSubPgs.h"
#include "BaleSubPackets.h"
#include <winrt/FFmpegInteropX.h>

using namespace winrt::Windows::Graphics::Imaging;
using namespace winrt::Windows::Media::Core;

class SubtitleProviderBitmap : public SubtitleProvider
{

public:
    SubtitleProviderBitmap(std::shared_ptr<FFmpegReader> reader,
        AVFormatContext* avFormatCtx,
        AVCodecContext* avCodecCtx,
        MediaSourceConfig const& config,
        int index,
        uint64_t sinkToken = 0,
        int subDvdDecoder = 0,
        int subDvbDecoder = 0,
        int subPgsDecoder = 0,
        int subPackets = 0)
        : SubtitleProvider(reader, avFormatCtx, avCodecCtx, config, index, TimedMetadataKind::ImageSubtitle),
        baleSinkToken(sinkToken)
    {
        // Bale: in sink mode, PGS, DVD and DVB packets may go to the app undecoded (bale_sub_packets_* ABI 1);
        // its decoder does the timing. No decoder of bale_gpu or FFmpeg runs for the stream then.
        uint32_t packetsCodec = avCodecCtx ? BaleSubPacketsExports::CodecFor(avCodecCtx->codec_id) : 0;
        if (baleSinkToken && subPackets > 0 && packetsCodec)
        {
            const auto& api = BaleSubPacketsExports::Get();
            if (api.Available())
            {
                subPacketsCodec = packetsCodec;
                av_log(nullptr, AV_LOG_INFO, "Bale subtitles: stream %d packets go to bale_gpu undecoded (codec %u)\n", index, packetsCodec);
                return;
            }
            av_log(nullptr, AV_LOG_WARNING, "Bale subtitles: stream %d bale_gpu packet route unavailable (%s), decoded here\n", index,
                api.unavailableReason);
        }

        // Bale: in sink mode, DVD subtitles may be decoded by bale_gpu (bale_sub_dvd_* ABI 1) instead of
        // avcodec. The codec context stays open: its width/height still size the canvas fallback and
        // the ImageCue path never runs in sink mode.
        if (baleSinkToken && subDvdDecoder > 0 && avCodecCtx && avCodecCtx->codec_id == AV_CODEC_ID_DVD_SUBTITLE)
        {
            const auto& api = BaleSubDvdExports::Get();
            const char* reason = api.unavailableReason;
            if (api.Available())
            {
                auto extradataSize = avCodecCtx->extradata && avCodecCtx->extradata_size > 0 ? static_cast<size_t>(avCodecCtx->extradata_size) : 0;
                subDvdHandle = api.create(extradataSize ? avCodecCtx->extradata : nullptr, extradataSize, avCodecCtx->width, avCodecCtx->height);
                if (!subDvdHandle)
                {
                    reason = "create failed";
                }
            }
            if (subDvdHandle)
            {
                av_log(nullptr, AV_LOG_INFO, "Bale subtitles: DVD stream %d decoded by bale_gpu\n", index);
            }
            else
            {
                av_log(nullptr, AV_LOG_WARNING, "Bale subtitles: DVD stream %d bale_gpu decoder unavailable (%s), FFmpeg decodes\n", index, reason);
            }
        }

        // Bale: the same for DVB subtitles (bale_sub_dvb_* ABI 1). The handle reads the composition and
        // ancillary page ids from the extradata; its canvas comes from the display definition, else 720x576.
        if (baleSinkToken && subDvbDecoder > 0 && avCodecCtx && avCodecCtx->codec_id == AV_CODEC_ID_DVB_SUBTITLE)
        {
            const auto& api = BaleSubDvbExports::Get();
            const char* reason = api.unavailableReason;
            if (api.Available())
            {
                auto extradataSize = avCodecCtx->extradata && avCodecCtx->extradata_size > 0 ? static_cast<size_t>(avCodecCtx->extradata_size) : 0;
                subDvbHandle = api.create(extradataSize ? avCodecCtx->extradata : nullptr, extradataSize);
                if (!subDvbHandle)
                {
                    reason = "create failed";
                }
            }
            if (subDvbHandle)
            {
                av_log(nullptr, AV_LOG_INFO, "Bale subtitles: DVB stream %d decoded by bale_gpu\n", index);
            }
            else
            {
                av_log(nullptr, AV_LOG_WARNING, "Bale subtitles: DVB stream %d bale_gpu decoder unavailable (%s), FFmpeg decodes\n", index, reason);
            }
        }

        // Bale: the same for PGS subtitles (bale_sub_pgs_* ABI 1). PGS has no setup bytes; the canvas comes
        // from each display set's composition.
        if (baleSinkToken && subPgsDecoder > 0 && avCodecCtx && avCodecCtx->codec_id == AV_CODEC_ID_HDMV_PGS_SUBTITLE)
        {
            const auto& api = BaleSubPgsExports::Get();
            const char* reason = api.unavailableReason;
            if (api.Available())
            {
                subPgsHandle = api.create();
                if (!subPgsHandle)
                {
                    reason = "create failed";
                }
            }
            if (subPgsHandle)
            {
                av_log(nullptr, AV_LOG_INFO, "Bale subtitles: PGS stream %d decoded by bale_gpu\n", index);
            }
            else
            {
                av_log(nullptr, AV_LOG_WARNING, "Bale subtitles: PGS stream %d bale_gpu decoder unavailable (%s), FFmpeg decodes\n", index, reason);
            }
        }
    }

    virtual ~SubtitleProviderBitmap()
    {
        if (subDvdHandle)
        {
            BaleSubDvdExports::Get().destroy(subDvdHandle);
            subDvdHandle = nullptr;
        }
        if (subDvbHandle)
        {
            BaleSubDvbExports::Get().destroy(subDvbHandle);
            subDvbHandle = nullptr;
        }
        if (subPgsHandle)
        {
            BaleSubPgsExports::Get().destroy(subPgsHandle);
            subPgsHandle = nullptr;
        }
    }

    // Bale: a sink stream decodes every packet and hands the rects to bale_gpu's overlay instead of
    // creating ImageCues. Subtitle streams are never discarded, so this runs whatever the
    // TimedMetadataTrack presentation mode is; the overlay owns timing (clears end the previous event).
    virtual void QueuePacket(AVPacket* packet) override
    {
        if (!baleSinkToken)
        {
            SubtitleProvider::QueuePacket(packet);
            return;
        }
        try
        {
            PushToBaleSink(packet);
        }
        catch (...)
        {
        }
        av_packet_free(&packet);
    }

    virtual HRESULT Initialize() override
    {
        auto hr = SubtitleProvider::Initialize();

        if (SUCCEEDED(hr))
        {
            SubtitleTrack.CueEntered(weak_handler(this, &SubtitleProviderBitmap::OnCueEntered));
            SubtitleTrack.CueExited(weak_handler(this, &SubtitleProviderBitmap::OnCueExited));
        }

        return S_OK;
    }

    virtual void NotifyVideoFrameSize(int width, int height, double aspectRatio) override
    {
        videoWidth = width;
        videoHeight = height;
        if (isnormal(aspectRatio) && aspectRatio > 0)
        {
            videoAspectRatio = aspectRatio;
        }
        else
        {
            videoAspectRatio = (double)width / height;
        }
    }

    virtual IMediaCue CreateCue(AVPacket* packet, TimeSpan* position, TimeSpan* duration) override
    {
        AVSubtitle* subtitle = (AVSubtitle*)av_mallocz(sizeof(AVSubtitle));
        if (!subtitle)
        {
            return nullptr;
        }

        int gotSubtitle = 0;
        auto result = avcodec_decode_subtitle2(m_pAvCodecCtx, subtitle, &gotSubtitle, packet);
        if (result > 0 && gotSubtitle)
        {
            if (subtitle->start_display_time > 0)
            {
                *position = TimeSpan{ position->count() + (long long)10000 * subtitle->start_display_time };
            }
            *duration = TimeSpan{ (long long)10000 * subtitle->end_display_time };

            if (subtitle->num_rects <= 0)
            {
                // return empty cue to force clear previous
                return nullptr;
            }
            else
            {
                int width, height, offsetX, offsetY;
                TimedTextSize cueSize;
                TimedTextPoint cuePosition;
                if (subtitle->num_rects > 0 && CheckSize(subtitle, width, height, offsetX, offsetY, cueSize, cuePosition))
                {
                    auto id = winrt::to_hstring(nextId++);
                    map[id] = subtitle;

                    ImageCue cue;
                    cue.Id(id);
                    return cue;
                }
                else
                {
                    avsubtitle_free(subtitle);
                    av_freep(subtitle);
                    if (subtitle->num_rects > 0)
                    {
                        OutputDebugString(L"Error: Invalid subtitle size received.");
                    }
                }
            }
        }
        else if (result <= 0)
        {
            avsubtitle_free(subtitle);
            av_freep(subtitle);
            OutputDebugString(L"Failed to decode subtitle.");
        }
        return nullptr;
    }

public:

    void Flush(bool flushBuffers) override
    {
        SubtitleProvider::Flush(flushBuffers);

        if (subDvdHandle)
        {
            // Drops a partly assembled SPU; runs on every flush and seek.
            BaleSubDvdExports::Get().reset(subDvdHandle);
        }

        if (subDvbHandle)
        {
            // Drops page, region, CLUT and display-definition state; runs on every flush and seek.
            BaleSubDvbExports::Get().reset(subDvbHandle);
        }

        if (subPgsHandle)
        {
            // Drops the epoch's objects, palettes, windows and a partly joined display set; every flush and seek.
            BaleSubPgsExports::Get().reset(subPgsHandle);
            pgsCompositionPts = AV_NOPTS_VALUE;
        }

        if (baleSinkToken && flushBuffers)
        {
            BaleSubtitleSinkExports::Get().flush(baleSinkToken);
        }

        if (!m_config.as<implementation::MediaSourceConfig>()->IsExternalSubtitleParser && flushBuffers)
        {
            for (const auto& entry : map)
            {
                auto subtitle = entry.second;
                avsubtitle_free(subtitle);
                av_freep(subtitle);
            }
            map.clear();
        }
    }

private:

    void PushToBaleSink(AVPacket* packet)
    {
        if (subPacketsCodec)
        {
            PushPacketToBaleSink(packet);
            return;
        }

        // Before the pts check: a PGS segment without a time still belongs to its display set.
        if (subPgsHandle)
        {
            PushPgsToBaleSink(packet);
            return;
        }

        if (packet->pts == AV_NOPTS_VALUE)
        {
            return;
        }

        if (subDvdHandle)
        {
            PushDvdToBaleSink(packet);
            return;
        }

        if (subDvbHandle)
        {
            PushDvbToBaleSink(packet);
            return;
        }

        AVSubtitle subtitle{};
        int gotSubtitle = 0;
        if (avcodec_decode_subtitle2(m_pAvCodecCtx, &subtitle, &gotSubtitle, packet) < 0 || !gotSubtitle)
        {
            avsubtitle_free(&subtitle);
            return;
        }

        constexpr unsigned int MaxRects = 64;
        BaleSubBitmapRect rects[MaxRects];
        int32_t count = 0;
        for (unsigned int i = 0; i < subtitle.num_rects && count < (int32_t)MaxRects; i++)
        {
            auto rect = subtitle.rects[i];
            if (!rect || rect->type != SUBTITLE_BITMAP || rect->w <= 0 || rect->h <= 0 ||
                !rect->data[0] || !rect->data[1] || rect->nb_colors <= 0 || rect->linesize[0] < rect->w)
            {
                continue;
            }
            rects[count++] = BaleSubBitmapRect{ rect->x, rect->y, rect->w, rect->h, rect->linesize[0],
                rect->nb_colors > 256 ? 256 : rect->nb_colors, rect->data[0], reinterpret_cast<const uint32_t*>(rect->data[1]) };
        }

        // Display times are relative to the packet pts. PGS sends UINT32_MAX (shown until the next
        // display set, which may be a clear); DVB sends its page timeout; 0 falls back to the packet.
        auto positionMs = ConvertPosition(packet->pts).count() / 10000;
        BaleSubBitmapEvent event{};
        event.start_ms = positionMs + subtitle.start_display_time;
        if (subtitle.end_display_time != UINT32_MAX && subtitle.end_display_time > subtitle.start_display_time)
        {
            event.end_ms = positionMs + subtitle.end_display_time;
        }
        else if (subtitle.end_display_time == 0 && packet->duration > 0)
        {
            event.end_ms = event.start_ms + ConvertDuration(packet->duration).count() / 10000;
        }
        else
        {
            event.end_ms = -1;
        }
        event.canvas_w = m_pAvCodecCtx->width;
        event.canvas_h = m_pAvCodecCtx->height;
        event.video_w = videoWidth;
        event.video_h = videoHeight;
        event.rects = count > 0 ? rects : nullptr;
        event.count = count;

        // Copies synchronously; a negative result only means the overlay is gone or not bound yet.
        BaleSubtitleSinkExports::Get().push(baleSinkToken, &event);
        avsubtitle_free(&subtitle);
    }

    // Same timing and push as the avcodec path above; only the decode step differs. The rects belong to
    // the handle until the next decode, reset or destroy, and push copies synchronously.
    void PushDvdToBaleSink(AVPacket* packet)
    {
        const auto& api = BaleSubDvdExports::Get();
        BaleSubDvdEvent dvd{};
        auto result = api.decode(subDvdHandle, packet->data, packet->data ? static_cast<size_t>(packet->size) : 0, &dvd);
        if (result != BALE_SUB_DVD_EVENT)
        {
            if (result < 0 && subDvdErrors++ < 5)
            {
                av_log(nullptr, AV_LOG_WARNING, "Bale subtitles: DVD packet dropped by bale_gpu (%d)\n", result);
            }
            return;
        }

        // end_ms == 0 means no stop command: the packet duration applies, as for avcodec's 0.
        auto positionMs = ConvertPosition(packet->pts).count() / 10000;
        BaleSubBitmapEvent event{};
        event.start_ms = positionMs + dvd.start_ms;
        if (dvd.end_ms != UINT32_MAX && dvd.end_ms > dvd.start_ms)
        {
            event.end_ms = positionMs + dvd.end_ms;
        }
        else if (dvd.end_ms == 0 && packet->duration > 0)
        {
            event.end_ms = event.start_ms + ConvertDuration(packet->duration).count() / 10000;
        }
        else
        {
            event.end_ms = -1;
        }
        event.canvas_w = dvd.canvas_w;
        event.canvas_h = dvd.canvas_h;
        event.video_w = videoWidth;
        event.video_h = videoHeight;
        event.rects = dvd.count > 0 ? dvd.rects : nullptr;
        event.count = dvd.rects ? dvd.count : 0;

        BaleSubtitleSinkExports::Get().push(baleSinkToken, &event);
    }

    // Same timing and push as the avcodec path, which for DVB gets start 0 and end page_time_out * 1000
    // from FFmpeg's dvbsub: end 0 (no time-out) takes the packet duration, else the event stays until the
    // next one. An event with no rects is pushed as a clear, as the avcodec path pushes an empty subtitle.
    void PushDvbToBaleSink(AVPacket* packet)
    {
        const auto& api = BaleSubDvbExports::Get();
        BaleSubDvbEvent dvb{};
        auto result = api.decode(subDvbHandle, packet->data, packet->data ? static_cast<size_t>(packet->size) : 0, &dvb);
        if (result != BALE_SUB_DVB_EVENT)
        {
            if (result < 0 && subDvbErrors++ < 5)
            {
                av_log(nullptr, AV_LOG_WARNING, "Bale subtitles: DVB packet dropped by bale_gpu (%d)\n", result);
            }
            return;
        }

        auto positionMs = ConvertPosition(packet->pts).count() / 10000;
        BaleSubBitmapEvent event{};
        event.start_ms = positionMs + dvb.start_ms;
        if (dvb.end_ms != UINT32_MAX && dvb.end_ms > dvb.start_ms)
        {
            event.end_ms = positionMs + dvb.end_ms;
        }
        else if (dvb.end_ms == 0 && packet->duration > 0)
        {
            event.end_ms = event.start_ms + ConvertDuration(packet->duration).count() / 10000;
        }
        else
        {
            event.end_ms = -1;
        }
        event.canvas_w = dvb.canvas_w;
        event.canvas_h = dvb.canvas_h;
        event.video_w = videoWidth;
        event.video_h = videoHeight;
        event.rects = dvb.count > 0 ? dvb.rects : nullptr;
        event.count = dvb.rects ? dvb.count : 0;

        BaleSubtitleSinkExports::Get().push(baleSinkToken, &event);
    }

    // Hands the packet over as it is, with its time on the media timeline; the app copies it at once.
    void PushPacketToBaleSink(AVPacket* packet)
    {
        BaleSubPacket out{};
        out.struct_size = sizeof(BaleSubPacket);
        out.codec = subPacketsCodec;
        out.data = packet->data;
        out.size = packet->data && packet->size > 0 ? static_cast<size_t>(packet->size) : 0;
        bool setup = m_pAvCodecCtx->extradata && m_pAvCodecCtx->extradata_size > 0;
        out.extradata = setup ? m_pAvCodecCtx->extradata : nullptr;
        out.extradata_size = setup ? static_cast<size_t>(m_pAvCodecCtx->extradata_size) : 0;
        out.pts_us = packet->pts != AV_NOPTS_VALUE ? ConvertPosition(packet->pts).count() / 10 : INT64_MIN;
        out.duration_us = packet->duration > 0 ? ConvertDuration(packet->duration).count() / 10 : 0;
        out.video_w = videoWidth;
        out.video_h = videoHeight;
        auto result = BaleSubPacketsExports::Get().push(baleSinkToken, &out);
        if (result < 0 && subPacketErrors++ < 5)
        {
            av_log(nullptr, AV_LOG_WARNING, "Bale subtitles: packet not taken by bale_gpu (0x%08X)\n", static_cast<unsigned>(result));
        }
    }

    // The event starts at the display time of its set, the pts of the packet that began with the presentation
    // composition segment (0x16), and stays until the next event, which may be a clear (no rects). In Matroska one
    // packet holds the whole set; in MPEG-TS each segment is a packet, and the END segment's time may lie before
    // the composition's. Without a composition time the packet's own counts; without either nothing is pushed.
    // Forced flags are not used: like pgssub's default, every object is shown.
    void PushPgsToBaleSink(AVPacket* packet)
    {
        if (packet->data && packet->size > 0 && packet->data[0] == 0x16) pgsCompositionPts = packet->pts;
        const auto& api = BaleSubPgsExports::Get();
        BaleSubPgsEvent pgs{};
        auto result = api.decode(subPgsHandle, packet->data, packet->data ? static_cast<size_t>(packet->size) : 0, &pgs);
        if (result != BALE_SUB_PGS_EVENT)
        {
            if (result < 0 && subPgsErrors++ < 5)
            {
                av_log(nullptr, AV_LOG_WARNING, "Bale subtitles: PGS packet dropped by bale_gpu (%d)\n", result);
            }
            return;
        }

        int64_t pts = pgsCompositionPts != AV_NOPTS_VALUE ? pgsCompositionPts : packet->pts;
        pgsCompositionPts = AV_NOPTS_VALUE;
        if (pts == AV_NOPTS_VALUE) return;
        BaleSubBitmapEvent event{};
        event.start_ms = ConvertPosition(pts).count() / 10000;
        event.end_ms = -1;
        event.canvas_w = pgs.canvas_w;
        event.canvas_h = pgs.canvas_h;
        event.video_w = videoWidth;
        event.video_h = videoHeight;
        event.rects = pgs.count > 0 ? pgs.rects : nullptr;
        event.count = pgs.rects ? pgs.count : 0;

        BaleSubtitleSinkExports::Get().push(baleSinkToken, &event);
    }

    void OnCueEntered(TimedMetadataTrack sender, MediaCueEventArgs args)
    {
        UNREFERENCED_PARAMETER(sender);
        std::lock_guard lock(mutex);
        try
        {
            auto cue = args.Cue().try_as<ImageCue>();
            if (cue && !cue.Id().empty())
            {
                auto image = cue.SoftwareBitmap();
                if (!image || image == GetDummyBitmap())
                {
                    auto subtitle = map.find(cue.Id());
                    if (subtitle != map.end())
                    {
                        CreateSubtitleImage(cue, subtitle->second);
                    }
                }
            }
        }
        catch (...)
        {
            OutputDebugString(L"Failed to render image cue.");
        }
    }

    void OnCueExited(TimedMetadataTrack sender, MediaCueEventArgs args)
    {
        UNREFERENCED_PARAMETER(sender);
        std::lock_guard lock(mutex);
        try
        {
            auto cue = args.Cue().try_as<ImageCue>();
            if (cue && !cue.Id().empty() && cue.SoftwareBitmap())
            {
                cue.SoftwareBitmap(GetDummyBitmap());
            }
        }
        catch (...)
        {
            OutputDebugString(L"Failed to clear image cue.");
        }
    }

    void CreateSubtitleImage(ImageCue cue, AVSubtitle* subtitle)
    {
        int width, height, offsetX, offsetY;
        TimedTextSize cueSize;
        TimedTextPoint cuePosition;
        if (subtitle->num_rects > 0 && CheckSize(subtitle, width, height, offsetX, offsetY, cueSize, cuePosition))
        {
            auto bitmap = SoftwareBitmap(BitmapPixelFormat::Bgra8, width, height, BitmapAlphaMode::Straight);
            {
                auto buffer = bitmap.LockBuffer(BitmapBufferAccessMode::Write);
                auto reference = buffer.CreateReference();
                BYTE* pixels = reference.data();

                auto plane = buffer.GetPlaneDescription(0);

                for (unsigned int i = 0; i < subtitle->num_rects; i++)
                {
                    auto rect = subtitle->rects[i];

                    for (int y = 0; y < rect->h; y++)
                    {
                        for (int x = 0; x < rect->w; x++)
                        {
                            auto inPointer = rect->data[0] + y * rect->linesize[0] + x;
                            auto color = inPointer[0];
                            if (color < rect->nb_colors)
                            {
                                auto rgba = ((uint32_t*)rect->data[1])[color];
                                auto outPointer = pixels + plane.StartIndex + plane.Stride * ((y + rect->y) - offsetY) + 4 * ((x + rect->x) - offsetX);
                                ((uint32_t*)outPointer)[0] = rgba;
                            }
                            else
                            {
                                OutputDebugString(L"Error: Illegal subtitle color.");
                            }
                        }
                    }
                }
            }

            auto converted = SoftwareBitmap::Convert(bitmap, BitmapPixelFormat::Bgra8, BitmapAlphaMode::Premultiplied);
            cue.SoftwareBitmap(converted);
            cue.Position(cuePosition);
            cue.Extent(cueSize);
        }
        else if (subtitle->num_rects > 0)
        {
            OutputDebugString(L"Error: Invalid subtitle size received.");
        }
    }

    SoftwareBitmap GetDummyBitmap()
    {
        if (!dummyBitmap)
        {
            dummyBitmap = SoftwareBitmap(BitmapPixelFormat::Bgra8, 16, 16, BitmapAlphaMode::Premultiplied);
        }

        return dummyBitmap;
    }

    bool CheckSize(AVSubtitle* subtitle, int& width, int& height, int& offsetX, int& offsetY,TimedTextSize& cueSize,TimedTextPoint& cuePosition)
    {
        if (!GetInitialSize())
        {
            return false;
        }

        // get actual extent of subtitle rects
        int minX = subtitleWidth, minY = subtitleHeight, maxW = 0, maxH = 0;
        for (unsigned int i = 0; i < subtitle->num_rects; i++)
        {
            auto rect = subtitle->rects[i];
            minX = min(minX, rect->x);
            minY = min(minY, rect->y);
            maxW = max(maxW, rect->x + rect->w);
            maxH = max(maxH, rect->y + rect->h);
        }

        // sanity check
        if (minX < 0 || minY < 0 || maxW > subtitleWidth || maxH > subtitleHeight)
        {
            return false;
        }

        offsetX = minX;
        offsetY = minY;
        width = maxW - minX;
        height = maxH - minY;

        // try to fit into actual video frame aspect ratio, if aspect of sub is different from video
        int heightOffset = 0;
        int targetHeight = subtitleHeight;
        if (optimalHeight)
        {
            heightOffset = (subtitleHeight - optimalHeight) / 2;
            targetHeight = optimalHeight;

            // if subtitle does not fit into optimal height, fall back to normal height
            if (maxH > optimalHeight + heightOffset || minY < heightOffset)
            {
                optimalHeight = 0;
                heightOffset = 0;
                targetHeight = subtitleHeight;
            }
        }

        cueSize.Unit =TimedTextUnit::Percentage;
        cueSize.Width = (double)width * 100 / subtitleWidth;
        cueSize.Height = (double)height * 100 / targetHeight;

        // for some reason, all bitmap cues are moved down by 5% by uwp. we need to compensate for that.
        cuePosition.Unit =TimedTextUnit::Percentage;
        cuePosition.X = (double)offsetX * 100 / subtitleWidth;
        cuePosition.Y = ((double)(offsetY - heightOffset) * 100 / targetHeight) - 5;

        return true;
    }

    bool GetInitialSize()
    {
        if (!hasSize)
        {
            // initially get size information
            subtitleWidth = m_pAvCodecCtx->width;
            subtitleHeight = m_pAvCodecCtx->height;

            if (subtitleWidth == 0 && subtitleHeight == 0)
            {
                OutputDebugString(L"Warning: No subtitle size received. Assuming equal to video size.\n");
                subtitleWidth = videoWidth;
                subtitleHeight = videoHeight;
            }

            if (subtitleWidth > 0 && subtitleHeight > 0)
            {
                if (subtitleWidth != videoWidth || subtitleHeight != videoHeight || (videoAspectRatio > 0 && videoAspectRatio != 1))
                {
                    auto height = (int)(subtitleWidth / videoAspectRatio);
                    if (height < subtitleHeight)
                    {
                        optimalHeight = height;
                    }
                }

                hasSize = true;
            }
        }
        return hasSize;
    }

private:
    uint64_t baleSinkToken = 0;
    void* subDvdHandle = nullptr;
    unsigned subDvdErrors = 0;
    void* subDvbHandle = nullptr;
    void* subPgsHandle = nullptr;
    unsigned subDvbErrors = 0;
    unsigned subPgsErrors = 0;
    uint32_t subPacketsCodec = 0;  // BaleSubPacketCodec when packets go to the app undecoded
    unsigned subPacketErrors = 0;
    int64_t pgsCompositionPts = AV_NOPTS_VALUE; // of the set being joined
    int videoWidth = 0;
    int videoHeight = 0;
    double videoAspectRatio = 0.0;
    bool hasSize = false;
    int subtitleWidth = 0;
    int subtitleHeight = 0;
    int optimalHeight = 0;
    SoftwareBitmap dummyBitmap = { nullptr };
    std::map<winrt::hstring, AVSubtitle*> map;
    int nextId = 0;
};
