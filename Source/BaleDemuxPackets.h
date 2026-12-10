#pragma once
#include "pch.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

extern "C"
{
#include <libavutil/intreadwrite.h>
}

#include "BaleDemux.h"

// Packet-level shadow for bale_demux (FFmpegOptions bale_demux=1 with bale_demux_packets > 0): libavformat
// demuxes and plays as always. The handle of the open-time shadow (BaleDemux.h, kept when its comparison
// ended with result 0) reads the same input on its own thread, and its packets are compared with the
// packets FFmpegReader got from av_read_frame, per stream in order: the k-th FFmpeg packet of stream s
// against the k-th bale_demux packet of stream s.
//
// Reader side (FFmpegReader, under demuxMutex; cheap, never blocks on the comparator):
//   - OnPacket: while a window is open, an av_packet_ref of the packet (refcounted, no payload copy) goes
//     into a bounded queue (512 packets or 32 MiB of referenced payload). When the queue is full the packet
//     is not queued and the window closes (dropped = the packets it would still have compared); comparing
//     resumes at the next demuxer seek. The reader is never stalled and memory never grows past the bound.
//   - OnSeek: after each successful av_seek_frame/avformat_seek_file a seek marker with the same arguments
//     opens a new window of bale_demux_seek_packets packets. Buffered seeks (no demuxer seek) push nothing.
//   - Discard mirror: each marker carries the AVStream.discard state (AVDISCARD_ALL or not) of every stream;
//     while a window is open a change of that state pushes a discard marker.
// Comparator side (one std::thread, below normal priority; the only user of the bale_demux handle; never
// touches the AVFormatContext): pulls bale_demux packets, CRCs and frees them at once, and compares
// pts, dts, duration, size, flags, payload CRC-32, skip samples and side data with FFmpeg's packet.
//
// Bounds per window: bale_demux_packets (open) or bale_demux_seek_packets (after a seek) FFmpeg packets,
// 64 MiB of FFmpeg payload and 64 MiB of bale_demux payload, 4096 bale_demux packets read ahead of their
// FFmpeg partner (fields only, payload already freed). Console limits it is sized for: 3328 MiB per app,
// shared by CPU and GPU (at most 32 MiB of extra references, one bale_demux packet of payload at a time),
// and the reader thread's input-idle state, where CPU copies are 3.6-4x slower (no payload copy on it).
// The CRC-32 of both payloads runs on the comparator thread.
//
// Log (av_log INFO, numbers only):
//   Bale demux: packet mismatch window=%d stream=%d index=%lld field=%d ours=%lld ffmpeg=%lld
//       (first mismatch per stream and field per window, at most MaxLoggedMismatches lines per window;
//       all are counted in mismatches=)
//   Bale demux: packets window=%d open|seek compared=%d mismatches=%d dropped=%d read_bytes=%llu ms=%lld
//   Bale demux: packets window=%d read error (%d)       Bale demux: packets window=%d limit reached (%d)
//
// Field ids (window 0 is the open window; index counts the stream's FFmpeg packets in the window):
//   30 pts   31 dts (Matroska video: only when ours has one, VFW)   32 duration   33 size
//   34 key flag   35 corrupt flag   36 discard flag   37 payload CRC-32   38 skip samples start
//   39 skip samples end   40 seek result (ours = BALE_DEMUX_E_*, ffmpeg 0; the window closes)
//   41 landing pts and 42 landing key flag (first packet of each stream after a seek)
//   43 stream order (bale_demux has no packet of the stream left: ours -1 at its EOF, ffmpeg = stream)
//   44 side data present: bit 0 NEW_EXTRADATA, 1 DYNAMIC_HDR10_PLUS, 2 MATROSKA_BLOCKADDITIONAL (ours as
//   BaleDemux::AddPacketSideData attaches it; other types ignored)   45 total size of those entries
//   46 CRC-32 over their bytes in bit order (0 = none)
class BaleDemuxPackets
{
public:
    // Packet refs only (FFmpeg's buffers are shared, not copied); bytes stay capped below. 4096 holds an
    // open window of small packets (TrueHD: ~1200 per second) while the comparator reads its own copy.
    static constexpr size_t MaxQueuedPackets = 4096;
    static constexpr size_t MaxQueuedBytes = 32u << 20;
    static constexpr uint64_t MaxWindowBytes = 64ull << 20;
    static constexpr size_t MaxQueuedMarkers = 64;
    static constexpr size_t MaxPendingOurs = 4096;
    static constexpr int MaxDataErrors = 16;
    static constexpr int MaxLoggedMismatches = 32;

    // Starts the comparator on `session` (from BaleDemux::Shadow) with an open window of `openPackets`.
    // Returns nullptr when nothing is started. Call on the thread that set up the reader, before the first
    // av_read_frame after avformat_find_stream_info. Never throws.
    static std::shared_ptr<BaleDemuxPackets> Start(std::unique_ptr<BaleDemux::Session> session,
        const AVFormatContext* formatCtx, int openPackets, int seekPackets) noexcept
    {
        try
        {
            if (!session || !session->handle || openPackets <= 0) return nullptr;
            auto& api = BaleDemuxExports::Get();
            BaleDemuxFormat format{};
            format.struct_size = sizeof(BaleDemuxFormat);
            if (api.format(session->handle, &format) < 0) return nullptr;
            std::shared_ptr<BaleDemuxPackets> self(new BaleDemuxPackets(std::move(session), seekPackets));
            self->tracks = (std::min)(format.nb_tracks, formatCtx->nb_streams);
            self->matroskaVideo.assign(self->tracks, 0);
            for (unsigned i = 0; i < self->tracks; i++)
            {
                BaleDemuxTrack track{};
                track.struct_size = sizeof(BaleDemuxTrack);
                if (api.track(self->session->handle, i, &track) >= 0 && track.kind == BALE_DEMUX_KIND_VIDEO &&
                    self->session->format == BALE_DEMUX_FORMAT_MATROSKA)
                {
                    self->matroskaVideo[i] = 1;
                }
            }
            self->applied.assign(self->tracks, 0);
            self->pending.resize(self->tracks);
            self->streams.resize(self->tracks);
            {
                std::lock_guard lock(self->queueMutex);
                self->PushWindow(formatCtx, Kind::Open, -1, 0, 0, 0, 0, openPackets);
            }
            self->thread = std::thread([raw = self.get()] { raw->Run(); });
            return self;
        }
        catch (...)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale demux: packets not started (hr=0x%08X)\n", static_cast<unsigned>(winrt::to_hresult()));
            return nullptr;
        }
    }

    ~BaleDemuxPackets()
    {
        Stop();
    }

    // Ends a blocked bale_demux read (io.aborted), joins the comparator and frees the queue. Call after the
    // reader's tap pointer is cleared; idempotent.
    void Stop() noexcept
    {
        {
            std::lock_guard lock(queueMutex);
            stopping = true;
            tapActive.store(false, std::memory_order_relaxed);
            tapOpen = false;
        }
        session->aborted.store(true, std::memory_order_relaxed);
        queueReady.notify_all();
        if (thread.joinable() && thread.get_id() != std::this_thread::get_id()) thread.join();
        std::lock_guard lock(queueMutex);
        for (auto& entry : queue) av_packet_free(&entry.packet);
        queue.clear();
        queuedPackets = 0;
        queuedBytes = 0;
        queuedMarkers = 0;
    }

    // Reader thread, under FFmpegReader's demuxMutex, after a successful av_read_frame.
    void OnPacket(const AVFormatContext* formatCtx, const AVPacket* packet) noexcept
    {
        if (!tapActive.load(std::memory_order_relaxed)) return;
        std::unique_lock lock(queueMutex);
        if (!tapOpen) return;
        ReadMask(formatCtx, scratchMask);
        if (scratchMask != lastMask)
        {
            lastMask = scratchMask;
            Entry entry;
            entry.kind = Kind::Discard;
            entry.window = tapWindow;
            entry.discard = lastMask;
            if (!PushMarker(std::move(entry))) return;
        }
        if (packet->stream_index < 0 || static_cast<unsigned>(packet->stream_index) >= tracks) return;
        size_t size = packet->size > 0 ? static_cast<size_t>(packet->size) : 0;
        AVPacket* copy = nullptr;
        if (queuedPackets < MaxQueuedPackets && queuedBytes + size <= MaxQueuedBytes)
        {
            copy = av_packet_alloc();
            if (copy && av_packet_ref(copy, packet) < 0) av_packet_free(&copy);
        }
        if (!copy)
        {
            CloseTap(tapRemaining);
            lock.unlock();
            queueReady.notify_one();
            return;
        }
        Entry entry;
        entry.kind = Kind::Packet;
        entry.window = tapWindow;
        entry.packet = copy;
        queue.push_back(std::move(entry));
        queuedPackets++;
        queuedBytes += size;
        tapRemaining--;
        tapBytes += size;
        if (tapRemaining <= 0 || tapBytes >= MaxWindowBytes) CloseTap(0);
        lock.unlock();
        queueReady.notify_one();
    }

    // Reader thread, under demuxMutex, after a successful demuxer seek, with avformat_seek_file's arguments.
    void OnSeek(const AVFormatContext* formatCtx, int stream, int64_t minTs, int64_t ts, int64_t maxTs, int flags) noexcept
    {
        {
            std::lock_guard lock(queueMutex);
            if (stopping) return;
            PushWindow(formatCtx, Kind::Seek, stream, minTs, ts, maxTs,
                (flags & AVSEEK_FLAG_ANY) ? BALE_DEMUX_SEEK_ANY : 0u, seekPackets);
        }
        queueReady.notify_one();
    }

    // av_seek_frame's target as avformat_seek_file arguments (as libavformat maps it).
    static void OnSeekFrame(BaleDemuxPackets* tap, const AVFormatContext* formatCtx, int stream, int64_t ts, int flags) noexcept
    {
        if (!tap) return;
        if (flags & AVSEEK_FLAG_BACKWARD) tap->OnSeek(formatCtx, stream, INT64_MIN, ts, ts, flags);
        else tap->OnSeek(formatCtx, stream, ts, ts, INT64_MAX, flags);
    }

private:
    enum class Kind : uint8_t { Packet, Open, Seek, Discard, Closed };

    struct Entry
    {
        Kind kind = Kind::Packet;
        int window = 0;
        AVPacket* packet = nullptr;
        int stream = -1;
        int64_t minTs = 0;
        int64_t ts = 0;
        int64_t maxTs = 0;
        uint32_t flags = 0;
        int packets = 0;            // Open/Seek: the window's FFmpeg packet budget
        int dropped = 0;            // Closed: packets of the window not queued (queue full)
        std::vector<uint8_t> discard; // Open/Seek/Discard: 1 = AVDISCARD_ALL, per stream
    };

    struct SideData
    {
        uint32_t mask = 0; // field 44
        uint64_t size = 0; // field 45
        long long crc = 0; // field 46
    };

    struct Ours
    {
        int64_t pts;
        int64_t dts;
        int64_t duration;
        uint64_t size;
        uint32_t flags;
        uint32_t skipStart;
        uint32_t skipEnd;
        long long crc;
        SideData side;
    };

    struct StreamState
    {
        long long index = 0;     // FFmpeg packets of the stream seen in the window
        uint32_t logged = 0;     // fields whose first mismatch was logged (bit = field - 30)
        bool landing = false;    // next packet is the first after a seek
        bool align = false;      // stream just enabled: pair by pts first
    };

    BaleDemuxPackets(std::unique_ptr<BaleDemux::Session> owned, int seekPackets)
        : session(std::move(owned)), seekPackets(seekPackets)
    {
    }

    void ReadMask(const AVFormatContext* formatCtx, std::vector<uint8_t>& mask) const
    {
        unsigned count = (std::min)(tracks, formatCtx->nb_streams);
        mask.assign(tracks, 0);
        for (unsigned i = 0; i < count; i++)
        {
            mask[i] = formatCtx->streams[i]->discard >= AVDISCARD_ALL ? 1 : 0;
        }
    }

    // Under queueMutex.
    bool PushMarker(Entry&& entry)
    {
        if (queuedMarkers >= MaxQueuedMarkers)
        {
            // Markers outpace the comparator (e.g. many seeks while it reads): drop what is queued; the
            // next window starts clean.
            for (auto& queued : queue) av_packet_free(&queued.packet);
            queue.clear();
            queuedPackets = 0;
            queuedBytes = 0;
            queuedMarkers = 0;
            if (entry.kind == Kind::Discard || entry.kind == Kind::Closed)
            {
                tapOpen = false;
                tapActive.store(false, std::memory_order_relaxed);
                return false;
            }
        }
        queue.push_back(std::move(entry));
        queuedMarkers++;
        return true;
    }

    // Under queueMutex.
    void PushWindow(const AVFormatContext* formatCtx, Kind kind, int stream, int64_t minTs, int64_t ts, int64_t maxTs, uint32_t flags, int packets)
    {
        Entry entry;
        entry.kind = kind;
        entry.window = ++tapWindow;
        entry.stream = stream;
        entry.minTs = minTs;
        entry.ts = ts;
        entry.maxTs = maxTs;
        entry.flags = flags;
        entry.packets = packets;
        ReadMask(formatCtx, entry.discard);
        lastMask = entry.discard;
        PushMarker(std::move(entry));
        tapOpen = packets > 0;
        tapActive.store(tapOpen, std::memory_order_relaxed);
        tapRemaining = packets;
        tapBytes = 0;
    }

    // Under queueMutex.
    void CloseTap(int dropped)
    {
        Entry entry;
        entry.kind = Kind::Closed;
        entry.window = tapWindow;
        entry.dropped = dropped;
        tapOpen = false;
        tapActive.store(false, std::memory_order_relaxed);
        PushMarker(std::move(entry));
    }

    // Comparator thread.
    void Run() noexcept
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        try
        {
            while (true)
            {
                Entry entry;
                {
                    std::unique_lock lock(queueMutex);
                    queueReady.wait(lock, [this] { return stopping || !queue.empty(); });
                    if (stopping) break;
                    entry = std::move(queue.front());
                    queue.pop_front();
                    if (entry.kind == Kind::Packet)
                    {
                        queuedPackets--;
                        queuedBytes -= entry.packet->size > 0 ? static_cast<size_t>(entry.packet->size) : 0;
                    }
                    else
                    {
                        queuedMarkers--;
                    }
                }
                Process(entry);
                av_packet_free(&entry.packet);
                if (aborted) break;
            }
        }
        catch (...)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale demux: packets aborted (hr=0x%08X)\n", static_cast<unsigned>(winrt::to_hresult()));
        }
        Finish();
    }

    void Process(Entry& entry)
    {
        switch (entry.kind)
        {
        case Kind::Open:
        case Kind::Seek:
            Finish();
            BeginWindow(entry);
            break;
        case Kind::Discard:
            if (entry.window == window) ApplyDiscard(entry.discard, true);
            break;
        case Kind::Closed:
            if (entry.window == window && inWindow)
            {
                dropped = entry.dropped;
                Finish();
            }
            break;
        case Kind::Packet:
            if (entry.window == window && inWindow) Compare(entry.packet);
            break;
        }
    }

    void ApplyDiscard(const std::vector<uint8_t>& mask, bool alignEnabled)
    {
        auto& api = BaleDemuxExports::Get();
        for (unsigned i = 0; i < tracks && i < mask.size(); i++)
        {
            if (mask[i] == applied[i]) continue;
            api.setDiscard(session->handle, i, mask[i]);
            applied[i] = mask[i];
            pendingCount -= pending[i].size();
            pending[i].clear();
            // A stream enabled mid-window starts where each demuxer happens to read next; pair by pts.
            streams[i].align = alignEnabled && mask[i] == 0;
        }
    }

    void BeginWindow(const Entry& entry)
    {
        auto& api = BaleDemuxExports::Get();
        window = entry.window;
        seekWindow = entry.kind == Kind::Seek;
        compared = 0;
        mismatches = 0;
        loggedMismatches = 0;
        dropped = 0;
        dataErrors = 0;
        oursBytes = 0;
        oursEof = false;
        for (auto& queue : pending) queue.clear();
        pendingCount = 0;
        for (auto& stream : streams) stream = StreamState{};
        if (entry.packets <= 0)
        {
            // No window: the handle is repositioned at the next seek marker that opens one.
            inWindow = false;
            return;
        }
        ApplyDiscard(entry.discard, false);
        start = std::chrono::steady_clock::now();
        startBytes = ReadBytes();
        inWindow = true;
        if (entry.kind == Kind::Seek)
        {
            int32_t result = api.seek(session->handle, entry.stream, entry.minTs, entry.ts, entry.maxTs, entry.flags);
            if (result == BALE_DEMUX_E_ABORTED)
            {
                aborted = true;
                return;
            }
            if (result < 0)
            {
                Mismatch(entry.stream, 40, result, 0);
                Close();
                return;
            }
            for (auto& stream : streams) stream.landing = true;
        }
    }

    // Ends the comparator's window early (error, limit, EOF) and stops the tap for it.
    void Close()
    {
        Finish();
        std::lock_guard lock(queueMutex);
        if (tapWindow == window && tapOpen)
        {
            tapOpen = false;
            tapActive.store(false, std::memory_order_relaxed);
        }
    }

    void Finish()
    {
        if (!inWindow) return;
        inWindow = false;
        long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        av_log(nullptr, AV_LOG_INFO, "Bale demux: packets window=%d %s compared=%d mismatches=%d dropped=%d read_bytes=%llu ms=%lld\n",
            window - 1, seekWindow ? "seek" : "open", compared, mismatches, dropped,
            static_cast<unsigned long long>(ReadBytes() - startBytes), ms);
        for (auto& queue : pending) queue.clear();
        pendingCount = 0;
    }

    uint64_t ReadBytes()
    {
        BaleDemuxStats stats{};
        stats.struct_size = sizeof(BaleDemuxStats);
        if (BaleDemuxExports::Get().stats(session->handle, &stats) < 0) return 0;
        return stats.read_bytes;
    }

    void Mismatch(int stream, int field, long long ours, long long ffmpeg)
    {
        mismatches++;
        long long index = 0;
        if (stream >= 0 && static_cast<unsigned>(stream) < tracks)
        {
            auto& state = streams[stream];
            uint32_t bit = field >= 30 && field < 62 ? 1u << (field - 30) : 0u;
            if (state.logged & bit) return;
            state.logged |= bit;
            index = state.index;
        }
        if (loggedMismatches >= MaxLoggedMismatches) return;
        loggedMismatches++;
        av_log(nullptr, AV_LOG_INFO, "Bale demux: packet mismatch window=%d stream=%d index=%lld field=%d ours=%lld ffmpeg=%lld\n",
            window - 1, stream, index, field, ours, ffmpeg);
    }

    void Check(int stream, int field, long long ours, long long ffmpeg)
    {
        if (ours != ffmpeg) Mismatch(stream, field, ours, ffmpeg);
    }

    static SideData ReadSideData(const AVPacket* packet)
    {
        static constexpr AVPacketSideDataType types[] =
        {
            AV_PKT_DATA_NEW_EXTRADATA,
            AV_PKT_DATA_DYNAMIC_HDR10_PLUS,
            AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL,
        };
        SideData side;
        uint32_t crc = UINT32_MAX;
        for (unsigned i = 0; i < std::size(types); i++)
        {
            size_t size = 0;
            const uint8_t* data = av_packet_get_side_data(packet, types[i], &size);
            if (!data) continue;
            side.mask |= 1u << i;
            side.size += size;
            crc = av_crc(av_crc_get_table(AV_CRC_32_IEEE_LE), crc, data, size);
        }
        side.crc = crc ^ UINT32_MAX;
        return side;
    }

    // Call before the next bale_demux call (the packet's side pointers belong to the handle). Copies only the
    // side data, when there is any. An error leaves out what could not be attached, and shows as a mismatch.
    static SideData ReadSideData(const BaleDemuxPacket& packet)
    {
        if (packet.new_extradata_size == 0 && packet.block_additional_size == 0) return SideData{};
        AVPacket* carrier = av_packet_alloc();
        if (!carrier) return SideData{};
        BaleDemux::AddPacketSideData(carrier, packet);
        SideData side = ReadSideData(carrier);
        av_packet_free(&carrier);
        return side;
    }

    // Reads the next bale_demux packet into `pending`. False when the window ended (EOF, error, limit).
    bool ReadOurs()
    {
        auto& api = BaleDemuxExports::Get();
        if (pendingCount >= MaxPendingOurs || oursBytes >= MaxWindowBytes)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale demux: packets window=%d limit reached (%d)\n", window - 1,
                pendingCount >= MaxPendingOurs ? 1 : 2);
            Close();
            return false;
        }
        BaleDemuxPacket packet{};
        packet.struct_size = sizeof(BaleDemuxPacket);
        int32_t result = api.readPacket(session->handle, &packet);
        if (result == BALE_DEMUX_EOF)
        {
            oursEof = true;
            return true;
        }
        if (result == BALE_DEMUX_E_ABORTED)
        {
            aborted = true;
            inWindow = false;
            return false;
        }
        if (result == BALE_DEMUX_E_DATA && ++dataErrors <= MaxDataErrors)
        {
            return true; // the next call resyncs
        }
        if (result < 0)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale demux: packets window=%d read error (%d)\n", window - 1, result);
            Close();
            return false;
        }
        Ours ours{ packet.pts, packet.dts, packet.duration, packet.size, packet.flags, packet.skip_samples,
            packet.discard_padding, BaleDemux::Crc(packet.data, packet.size), ReadSideData(packet) };
        if (packet.buffer) BaleDemux::Release(nullptr, packet.buffer);
        oursBytes += packet.size;
        if (packet.track < tracks && !applied[packet.track])
        {
            pending[packet.track].push_back(ours);
            pendingCount++;
        }
        return true;
    }

    void Compare(const AVPacket* theirs)
    {
        int s = theirs->stream_index;
        if (s < 0 || static_cast<unsigned>(s) >= tracks || applied[s]) return;
        auto& state = streams[s];
        auto& queue = pending[s];
        Ours ours{};
        while (true)
        {
            if (!inWindow) return;
            if (!queue.empty())
            {
                const Ours& front = queue.front();
                if (state.align && front.pts != BALE_DEMUX_NOPTS && theirs->pts != AV_NOPTS_VALUE)
                {
                    if (theirs->pts < front.pts) return; // FFmpeg read this one before ours enabled the stream
                    if (front.pts < theirs->pts)
                    {
                        queue.pop_front();
                        pendingCount--;
                        continue;
                    }
                }
                state.align = false;
                ours = front;
                queue.pop_front();
                pendingCount--;
                break;
            }
            if (oursEof)
            {
                Mismatch(s, 43, -1, s);
                Close();
                return;
            }
            if (!ReadOurs()) return;
        }

        compared++;
        size_t size = theirs->size > 0 ? static_cast<size_t>(theirs->size) : 0;
        Check(s, 30, ours.pts, theirs->pts);
        // Matroska video has a dts only where the container states one (VFW: its only timestamp).
        if (!matroskaVideo[s] || ours.dts != BALE_DEMUX_NOPTS) Check(s, 31, ours.dts, theirs->dts);
        Check(s, 32, ours.duration, theirs->duration);
        Check(s, 33, static_cast<long long>(ours.size), static_cast<long long>(size));
        Check(s, 34, (ours.flags & BALE_DEMUX_PKT_KEY) ? 1 : 0, (theirs->flags & AV_PKT_FLAG_KEY) ? 1 : 0);
        Check(s, 35, (ours.flags & BALE_DEMUX_PKT_CORRUPT) ? 1 : 0, (theirs->flags & AV_PKT_FLAG_CORRUPT) ? 1 : 0);
        Check(s, 36, (ours.flags & BALE_DEMUX_PKT_DISCARD) ? 1 : 0, (theirs->flags & AV_PKT_FLAG_DISCARD) ? 1 : 0);
        Check(s, 37, ours.crc, BaleDemux::Crc(theirs->data, size));
        long long skipStart = 0;
        long long skipEnd = 0;
        size_t sideSize = 0;
        const uint8_t* side = av_packet_get_side_data(theirs, AV_PKT_DATA_SKIP_SAMPLES, &sideSize);
        if (side && sideSize >= 8)
        {
            skipStart = AV_RL32(side);
            skipEnd = AV_RL32(side + 4);
        }
        Check(s, 38, ours.skipStart, skipStart);
        Check(s, 39, ours.skipEnd, skipEnd);
        SideData theirSide = ReadSideData(theirs);
        Check(s, 44, ours.side.mask, theirSide.mask);
        Check(s, 45, static_cast<long long>(ours.side.size), static_cast<long long>(theirSide.size));
        Check(s, 46, ours.side.crc, theirSide.crc);
        if (state.landing)
        {
            state.landing = false;
            Check(s, 41, ours.pts, theirs->pts);
            Check(s, 42, (ours.flags & BALE_DEMUX_PKT_KEY) ? 1 : 0, (theirs->flags & AV_PKT_FLAG_KEY) ? 1 : 0);
        }
        state.index++;
    }

    std::unique_ptr<BaleDemux::Session> session;
    const int seekPackets;
    unsigned tracks = 0;
    std::vector<uint8_t> matroskaVideo;
    std::thread thread;

    // Shared, under queueMutex.
    std::mutex queueMutex;
    std::condition_variable queueReady;
    std::deque<Entry> queue;
    size_t queuedPackets = 0;
    size_t queuedBytes = 0;
    size_t queuedMarkers = 0;
    bool stopping = false;
    // Reader side (under queueMutex; tapActive mirrors tapOpen for the lock-free check).
    std::atomic<bool> tapActive{ false };
    bool tapOpen = false;
    int tapWindow = 0;
    int tapRemaining = 0;
    uint64_t tapBytes = 0;
    std::vector<uint8_t> lastMask;
    std::vector<uint8_t> scratchMask; // reader thread only (under demuxMutex)

    // Comparator thread only.
    bool aborted = false;
    bool inWindow = false;
    bool seekWindow = false;
    int window = 0;
    int compared = 0;
    int mismatches = 0;
    int loggedMismatches = 0;
    int dropped = 0;
    int dataErrors = 0;
    bool oursEof = false;
    uint64_t oursBytes = 0;
    uint64_t startBytes = 0;
    std::chrono::steady_clock::time_point start{};
    std::vector<uint8_t> applied;
    std::vector<std::deque<Ours>> pending;
    size_t pendingCount = 0;
    std::vector<StreamState> streams;
};
