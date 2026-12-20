#pragma once
#include "pch.h"
#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

extern "C"
{
#include <libavutil/intreadwrite.h>
}

#include "BaleDemux.h"
#include "BaleDemuxContext.h"
#include "PacketReader.h"

static_assert(BALE_DEMUX_PKT_KEY == AV_PKT_FLAG_KEY && BALE_DEMUX_PKT_CORRUPT == AV_PKT_FLAG_CORRUPT &&
    BALE_DEMUX_PKT_DISCARD == AV_PKT_FLAG_DISCARD, "BaleDemuxPacket.flags must be AV_PKT_FLAG_* values");

// The packet source of bale_demux=2 (bale/demux-design.md): opens bale_demux on the stream, then reads and
// seeks for FFmpegReader, with the context BaleDemuxContext.h builds in place of libavformat's.
//
// Cost (console limits: 3328 MiB per app, RAM copies 3.6-4x slower while idle): no thread, no second view of the
// stream, no payload copy. A payload is read into the AVBufferRef that becomes AVPacket.buf.
//
// Threads: Open on the open thread, then Read and Seek under FFmpegReader's demuxMutex. Close may come from any
// thread: it waits for a running call, and the calls after it fail without touching the context.
//
// Log (av_log INFO, numbers only):
//   Bale demux: playing streams=%d open_ms=%lld build_ms=%lld read_bytes=%llu
//   Bale demux: fallback step=%d (%d)    (BaleDemux::OpenStep, then its code; libavformat opens the stream)
//   Bale demux: closed packets=%lld errors=%lld seeks=%lld seek_errors=%lld resyncs=%u read_bytes=%llu
class BaleDemuxReader : public PacketReader
{
public:
    // Opens `stream` and builds the context to play from. On success *context is for BaleDemuxContext::Free;
    // on any failure returns nullptr with *context null, and the stream's position is undefined. Never throws.
    // `interrupt` is polled during reads, from here until Close.
    static std::shared_ptr<BaleDemuxReader> Open(winrt::com_ptr<IStream> const& stream, int formats,
        bool readAttachments, AVIOInterruptCB const& interrupt, AVFormatContext** context) noexcept
    {
        *context = nullptr;
        try
        {
            auto opened = BaleDemux::OpenSession(stream, formats, interrupt);
            if (!opened.session)
            {
                LogFallback(opened.step, opened.code);
                return nullptr;
            }
            auto start = std::chrono::steady_clock::now();
            int result = BaleDemuxContext::Build(opened.session->handle, readAttachments, context);
            long long buildMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
            if (result < 0)
            {
                LogFallback(BaleDemux::BuildFailed, result);
                return nullptr;
            }
            std::vector<uint8_t> discard((*context)->nb_streams, 0);
            std::shared_ptr<BaleDemuxReader> self(new BaleDemuxReader(std::move(opened.session), std::move(discard)));
            av_log(nullptr, AV_LOG_INFO, "Bale demux: playing streams=%d open_ms=%lld build_ms=%lld read_bytes=%llu\n",
                static_cast<int>((*context)->nb_streams), opened.openMs, buildMs,
                static_cast<unsigned long long>(self->Stats().read_bytes));
            return self;
        }
        catch (...)
        {
            // Only the HRESULT is logged: exception text may carry paths or URLs.
            LogFallback(BaleDemux::Exception, static_cast<int>(winrt::to_hresult()));
        }
        BaleDemuxContext::Free(context);
        return nullptr;
    }

    ~BaleDemuxReader() override
    {
        Close();
    }

    int Read(AVFormatContext* context, AVPacket* packet) override
    {
        std::lock_guard lock(mutex);
        if (!session) return AVERROR_EXIT;
        SyncDiscard(context);
        BaleDemuxPacket source{};
        source.struct_size = sizeof(BaleDemuxPacket);
        int32_t result = BaleDemuxExports::Get().readPacket(session->handle, &source);
        if (result == BALE_DEMUX_EOF) return AVERROR_EOF;
        int error = result < 0 ? BaleDemuxContext::ErrorFor(result) : FillPacket(context, source, packet);
        if (error < 0)
        {
            av_packet_unref(packet);
            errors++;
            return error;
        }
        packets++;
        return 0;
    }

    int Seek(AVFormatContext* context, int stream, int64_t min, int64_t ts, int64_t max, int flags) override
    {
        std::lock_guard lock(mutex);
        if (!session) return AVERROR_EXIT;
        // Also here: bale_demux can't seek by a track it was told to discard.
        SyncDiscard(context);
        seeks++;
        int32_t result = BaleDemuxExports::Get().seek(session->handle, stream, min, ts, max,
            (flags & AVSEEK_FLAG_ANY) ? BALE_DEMUX_SEEK_ANY : 0u);
        if (result >= 0) return 0;
        seekErrors++;
        return BaleDemuxContext::ErrorFor(result);
    }

    // A failed read of the stream ends reading, as libavformat's pb->eof_reached does: the stream has its own
    // retries, and each one here could wait for all of them with demuxMutex held.
    bool EndsReading(int error) const override
    {
        return error == AVERROR(EIO);
    }

    // Destroys the handle and releases the stream, after a running Read or Seek has returned. Idempotent.
    void Close() noexcept
    {
        std::lock_guard lock(mutex);
        if (!session) return;
        BaleDemuxStats stats = Stats();
        av_log(nullptr, AV_LOG_INFO, "Bale demux: closed packets=%lld errors=%lld seeks=%lld seek_errors=%lld resyncs=%u read_bytes=%llu\n",
            packets, errors, seeks, seekErrors, stats.resyncs, static_cast<unsigned long long>(stats.read_bytes));
        session = nullptr;
    }

private:
    BaleDemuxReader(std::unique_ptr<BaleDemux::Session> session, std::vector<uint8_t> discard)
        : session(std::move(session)), discard(std::move(discard))
    {
    }

    static void LogFallback(BaleDemux::OpenStep step, int code)
    {
        av_log(nullptr, AV_LOG_INFO, "Bale demux: fallback step=%d (%d)\n", static_cast<int>(step), code);
    }

    BaleDemuxStats Stats() const
    {
        BaleDemuxStats stats{};
        stats.struct_size = sizeof(BaleDemuxStats);
        if (BaleDemuxExports::Get().stats(session->handle, &stats) < 0) stats = BaleDemuxStats{};
        return stats;
    }

    // Hands the changes the sample providers made to AVStream.discard to bale_demux.
    void SyncDiscard(const AVFormatContext* context)
    {
        auto count = (std::min)(static_cast<unsigned>(discard.size()), context->nb_streams);
        for (unsigned i = 0; i < count; i++)
        {
            uint8_t value = context->streams[i]->discard >= AVDISCARD_ALL ? 1 : 0;
            if (value != discard[i] && BaleDemuxExports::Get().setDiscard(session->handle, i, value) >= 0) discard[i] = value;
        }
    }

    // The packet takes over the payload first, so unreferencing it frees everything after an error.
    static int FillPacket(const AVFormatContext* context, const BaleDemuxPacket& source, AVPacket* packet)
    {
        packet->buf = static_cast<AVBufferRef*>(source.buffer); // BaleDemux::Alloc's token
        if (source.track >= context->nb_streams || source.size > INT_MAX || (source.size > 0 && !(source.buffer && source.data)))
        {
            return AVERROR_INVALIDDATA;
        }
        if (!packet->buf)
        {
            // An empty packet still needs data, or the decoder takes it for the end of the stream.
            packet->buf = av_buffer_allocz(AV_INPUT_BUFFER_PADDING_SIZE);
            if (!packet->buf) return AVERROR(ENOMEM);
        }
        packet->data = source.data ? source.data : packet->buf->data;
        packet->size = static_cast<int>(source.size);
        packet->stream_index = static_cast<int>(source.track);
        packet->pts = source.pts;
        packet->dts = source.dts;
        packet->duration = source.duration;
        packet->pos = source.pos;
        packet->flags = static_cast<int>(source.flags & (BALE_DEMUX_PKT_KEY | BALE_DEMUX_PKT_CORRUPT | BALE_DEMUX_PKT_DISCARD));
        packet->time_base = context->streams[source.track]->time_base;

        if (source.skip_samples != 0 || source.discard_padding != 0)
        {
            uint8_t* skip = av_packet_new_side_data(packet, AV_PKT_DATA_SKIP_SAMPLES, 10);
            if (!skip) return AVERROR(ENOMEM);
            AV_WL32(skip, source.skip_samples);
            AV_WL32(skip + 4, source.discard_padding);
            AV_WL16(skip + 8, 0); // the reasons, unknown
        }
        // FFmpeg drops a packet whose HDR10+ doesn't parse. Its picture is fine, so it plays without the metadata.
        int result = BaleDemux::AddPacketSideData(packet, source);
        return result == AVERROR(ENOMEM) ? result : 0;
    }

    std::mutex mutex;
    std::unique_ptr<BaleDemux::Session> session; // null once closed
    std::vector<uint8_t> discard;                // per stream, what bale_demux was told (1 = discard)
    long long packets = 0;
    long long errors = 0;
    long long seeks = 0;
    long long seekErrors = 0;
};
