#pragma once
#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

extern "C"
{
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/buffer.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
}

#include "PacketReader.h"
#include "PacketSourceContext.h"
#include "huitzil_packet_source.h"

static_assert(HUITZIL_PKS_KEY == AV_PKT_FLAG_KEY && HUITZIL_PKS_CORRUPT == AV_PKT_FLAG_CORRUPT, "huitzil_pks_packet.flags must be AV_PKT_FLAG_* values");
static_assert(AV_INPUT_BUFFER_PADDING_SIZE <= 64, "a packet source pads its payloads with 64 bytes");

// Plays from a packet source the app supplies (huitzil_packet_source.h: a function table and an object) in place of
// libavformat, with the context PacketSourceContext.h builds.
//
// Ownership: Open takes a reference of its own, Close gives it back. Packets outlive both: their buffers need only
// the table, which stays valid as long as the source's library is loaded.
//
// Cost (console limits: 3328 MiB per app, 4 shared cores, RAM copies 3.6-4x slower while idle): no thread and no
// payload copy. The source's buffer becomes AVPacket.buf. How much it queues ahead is the app's choice.
//
// Threads: Open on the open thread, then Read and Seek under FFmpegReader's demuxMutex. Interrupt, Cancel and Close
// may come from any thread. Read and Seek hold callMutex, for as long as the source blocks. handleMutex keeps the
// source alive for Interrupt and Cancel and is never held over a blocking call, so those two return at once.
//
// Log (av_log INFO, numbers only):
//   Packet source: opened container=%d streams=%d landed_us=%lld zero_us=%lld duration_us=%lld
//   Packet source: open failed step=%d stream=%d (%d)    (PacketSourceContext::FailStep, then its code)
//   Packet source: closed packets=%lld errors=%lld seeks=%lld seek_errors=%lld
class PacketSourceReader : public PacketReader
{
public:
    // Opens `source` and builds the context to play from: 0, or a negative AVERROR with `reader` and *context null
    // and the source's references as before. Waits for the source to open if the app hasn't. *context is for
    // avformat_free_context, after Close.
    static int Open(const huitzil_pks_api* api, huitzil_pks_source* source, PacketSourceContext::VideoParams videoParams,
        std::shared_ptr<PacketSourceReader>& reader, AVFormatContext** context) noexcept
    {
        reader = nullptr;
        *context = nullptr;
        PacketSourceContext::Failure failure;
        int result = AVERROR(ENOMEM);
        try
        {
            result = OpenImpl(api, source, videoParams, reader, context, failure);
        }
        catch (...)
        {
            // Out of memory, before there is a context.
        }
        if (result < 0)
        {
            av_log(nullptr, AV_LOG_INFO, "Packet source: open failed step=%d stream=%d (%d)\n", failure.step, failure.stream, failure.code);
        }
        return result;
    }

    // An address as the options carry it: 1 to 20 decimal digits, not zero.
    static bool ParseAddress(std::string const& text, uintptr_t& address)
    {
        if (text.empty() || text.size() > 20) return false;
        uint64_t value = 0;
        for (char c : text)
        {
            if (c < '0' || c > '9') return false;
            uint64_t digit = static_cast<uint64_t>(c - '0');
            if (value > (UINT64_MAX - digit) / 10) return false;
            value = value * 10 + digit;
        }
        if (value == 0 || value > UINTPTR_MAX) return false;
        address = static_cast<uintptr_t>(value);
        return true;
    }

    ~PacketSourceReader() override
    {
        Close();
    }

    int Read(AVFormatContext* context, AVPacket* packet) override
    {
        std::lock_guard lock(callMutex);
        if (!handle) return AVERROR_EXIT;
        huitzil_pks_packet source{};
        source.struct_size = sizeof(huitzil_pks_packet);
        int32_t result = api->read(handle, &source);
        int error = result == HUITZIL_PKS_OK ? FillPacket(context, source, packet) : PacketSourceContext::ErrorFor(result);
        if (error < 0)
        {
            av_packet_unref(packet);
            if (error != AVERROR_EOF && error != AVERROR_EXIT && error != Interrupted) errors++;
            return error;
        }
        packets++;
        return 0;
    }

    // The source lands on the last keyframe at or before the target, whatever min and flags ask for: it has no way
    // to state them. So a forward fast seek may land before min, which FFmpegReader accepts for a context with a url.
    // After HUITZIL_PKS_E_NOT_LISTED it plays on where it was; its other errors stay until a seek succeeds.
    int Seek(AVFormatContext* context, int stream, int64_t, int64_t ts, int64_t max, int) override
    {
        std::lock_guard lock(callMutex);
        if (!handle) return AVERROR_EXIT;
        if (stream < 0 || static_cast<unsigned>(stream) >= context->nb_streams) return AVERROR(EINVAL);
        seeks++;
        // Rounded up: below the exact time of a keyframe, the source would land on the one before it.
        int64_t target = av_rescale_q_rnd((std::min)(ts, max), context->streams[stream]->time_base, AVRational{ 1, AV_TIME_BASE }, AV_ROUND_UP);
        int64_t landed = 0;
        int32_t result = api->seek(handle, target, 0, &landed);
        if (result == HUITZIL_PKS_OK) return 0;
        seekErrors++;
        return PacketSourceContext::ErrorFor(result);
    }

    // The source has its own retries, and its errors stay until a seek: asking again would not help.
    bool EndsReading(int error) const override
    {
        return error == AVERROR(EIO) || error == AVERROR_EXIT || error == AVERROR(ENOMEM);
    }

    void Interrupt(bool on) override
    {
        std::lock_guard lock(handleMutex);
        if (handle) api->interrupt_read(handle, on ? 1 : 0);
    }

    // Ends a blocked Read or Seek, and every later one, with AVERROR_EXIT. Doesn't wait for it.
    void Cancel() noexcept
    {
        std::lock_guard lock(handleMutex);
        if (handle) api->cancel(handle);
    }

    // Cancels, then releases the source after a running Read or Seek has returned. Idempotent. Afterwards no call
    // touches the context.
    void Close() noexcept
    {
        Cancel();
        std::lock_guard callLock(callMutex);
        std::lock_guard handleLock(handleMutex);
        if (!handle) return;
        api->release(handle);
        handle = nullptr;
        if (opened)
        {
            av_log(nullptr, AV_LOG_INFO, "Packet source: closed packets=%lld errors=%lld seeks=%lld seek_errors=%lld\n",
                packets, errors, seeks, seekErrors);
        }
    }

private:
    // What an AVBufferRef needs to give its payload back. It must not refer to the reader or the source.
    struct PacketOwner
    {
        void (*freePacket)(void* token);
        void* token;
    };

    PacketSourceReader(const huitzil_pks_api* api, huitzil_pks_source* source)
        : api(api), handle(source)
    {
        api->retain(source);
    }

    static int OpenImpl(const huitzil_pks_api* api, huitzil_pks_source* source, PacketSourceContext::VideoParams videoParams,
        std::shared_ptr<PacketSourceReader>& reader, AVFormatContext** context, PacketSourceContext::Failure& failure)
    {
        if (!source || !IsUsable(api))
        {
            failure.step = PacketSourceContext::Api;
            return AVERROR(EINVAL);
        }
        std::shared_ptr<PacketSourceReader> self(new PacketSourceReader(api, source));
        huitzil_pks_info info{};
        info.struct_size = sizeof(huitzil_pks_info);
        int32_t opened = api->wait_open(source, &info);
        if (opened != HUITZIL_PKS_OK)
        {
            failure.step = PacketSourceContext::WaitOpen;
            failure.code = opened;
            return PacketSourceContext::ErrorFor(opened);
        }
        int result = PacketSourceContext::Build(api, source, info, videoParams, context, failure);
        if (result < 0) return result;
        self->opened = true;
        av_log(nullptr, AV_LOG_INFO, "Packet source: opened container=%d streams=%d landed_us=%lld zero_us=%lld duration_us=%lld\n",
            static_cast<int>(info.container), static_cast<int>((*context)->nb_streams), static_cast<long long>(info.landed_us),
            static_cast<long long>(info.zero_us), static_cast<long long>(info.duration_us));
        reader = std::move(self);
        return 0;
    }

    static bool IsUsable(const huitzil_pks_api* api)
    {
        return api && api->struct_size >= offsetof(huitzil_pks_api, window) && api->version == 2 && api->wait_open && api->track && api->read &&
            api->seek && api->interrupt_read && api->cancel && api->retain && api->release && api->free_packet;
    }

    int FillPacket(const AVFormatContext* context, const huitzil_pks_packet& source, AVPacket* packet) const
    {
        int error = TakePayload(source, packet);
        if (error < 0) return error;
        if (source.track >= context->nb_streams) return AVERROR_INVALIDDATA;
        packet->stream_index = static_cast<int>(source.track);
        packet->time_base = context->streams[source.track]->time_base;
        packet->pts = source.pts;
        packet->dts = source.dts;
        packet->duration = source.duration == INT64_MIN ? 0 : source.duration;
        packet->pos = -1;
        packet->flags = static_cast<int>(source.flags & (HUITZIL_PKS_KEY | HUITZIL_PKS_CORRUPT));

        // Lead-in and end padding (encoder delay, Opus pre-skip, edit lists): libavcodec and the wrapper's own
        // decoders trim them from this side data.
        if (source.trim_start != 0 || source.trim_end != 0)
        {
            uint8_t* skip = av_packet_new_side_data(packet, AV_PKT_DATA_SKIP_SAMPLES, 10);
            if (!skip) return AVERROR(ENOMEM);
            AV_WL32(skip, source.trim_start);
            AV_WL32(skip + 4, source.trim_end);
            AV_WL16(skip + 8, 0); // the reasons, unknown
        }

        if (source.new_extradata_size == 0) return 0;
        if (!source.new_extradata || source.new_extradata_size > MaxSize) return AVERROR_INVALIDDATA;
        // Copied: it is only borrowed until the next call. Parameter sets, so it is small.
        size_t size = static_cast<size_t>(source.new_extradata_size);
        uint8_t* extradata = av_packet_new_side_data(packet, AV_PKT_DATA_NEW_EXTRADATA, size);
        if (!extradata) return AVERROR(ENOMEM);
        memcpy(extradata, source.new_extradata, size);
        return 0;
    }

    // After success the packet owns the payload, so unreferencing it frees the token. After an error the token has
    // been freed here.
    int TakePayload(const huitzil_pks_packet& source, AVPacket* packet) const
    {
        if (source.size == 0 || source.size > MaxSize || !source.data || !source.token)
        {
            if (source.token) api->free_packet(source.token);
            if (source.size != 0) return AVERROR_INVALIDDATA;
            // An empty packet still needs data, or the decoder takes it for the end of the stream.
            packet->buf = av_buffer_allocz(AV_INPUT_BUFFER_PADDING_SIZE);
            if (!packet->buf) return AVERROR(ENOMEM);
            packet->data = packet->buf->data;
            packet->size = 0;
            return 0;
        }
        auto owner = static_cast<PacketOwner*>(av_malloc(sizeof(PacketOwner)));
        if (owner)
        {
            *owner = { api->free_packet, source.token };
            packet->buf = av_buffer_create(source.data, static_cast<size_t>(source.size) + Padding, FreePayload, owner, 0);
        }
        if (!packet->buf)
        {
            av_free(owner);
            api->free_packet(source.token);
            return AVERROR(ENOMEM);
        }
        packet->data = source.data;
        packet->size = static_cast<int>(source.size);
        return 0;
    }

    static void FreePayload(void* opaque, uint8_t*)
    {
        auto owner = static_cast<PacketOwner*>(opaque);
        owner->freePacket(owner->token);
        av_free(owner);
    }

    static constexpr size_t Padding = 64; // zero bytes the source keeps after each payload
    static constexpr uint64_t MaxSize = INT_MAX - Padding;

    const huitzil_pks_api* const api;
    std::mutex callMutex;          // before handleMutex
    std::mutex handleMutex;
    huitzil_pks_source* handle;            // written under both, null once closed
    bool opened = false;           // written before the reader is shared
    long long packets = 0;         // the counters: under callMutex
    long long errors = 0;
    long long seeks = 0;
    long long seekErrors = 0;
};
