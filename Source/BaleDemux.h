#pragma once
#include "pch.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>

extern "C"
{
#include <libavformat/avio.h>
#include <libavutil/crc.h>
#include <libavutil/display.h>
#include <libavutil/hdr_dynamic_metadata.h>
#include <libavutil/intreadwrite.h>
}

// Bale's container demuxer ABI 1 (bale_demux_*), see bale_demux.h. Keep it after pch.h.
#include "bale_demux.h"
static_assert(sizeof(BaleDemuxIo) == BALE_DEMUX_IO_SIZE_1, "BaleDemuxIo must match ABI 1");
static_assert(sizeof(BaleDemuxConfig) == BALE_DEMUX_CONFIG_SIZE_1, "BaleDemuxConfig must match ABI 1");
static_assert(sizeof(BaleDemuxFormat) == BALE_DEMUX_FORMAT_SIZE_1, "BaleDemuxFormat must match ABI 1");
static_assert(sizeof(BaleDemuxTrack) == BALE_DEMUX_TRACK_SIZE_1, "BaleDemuxTrack must match ABI 1");
static_assert(sizeof(BaleDemuxAudioParams) == BALE_DEMUX_AUDIO_PARAMS_SIZE_1, "BaleDemuxAudioParams must match ABI 1");
static_assert(sizeof(BaleDemuxChapter) == BALE_DEMUX_CHAPTER_SIZE_1, "BaleDemuxChapter must match ABI 1");
static_assert(sizeof(BaleDemuxPacket) == BALE_DEMUX_PACKET_SIZE_1, "BaleDemuxPacket must match ABI 1");
static_assert(sizeof(BaleDemuxStats) == BALE_DEMUX_STATS_SIZE_1, "BaleDemuxStats must match ABI 1");
static_assert(offsetof(BaleDemuxTrack, extradata) == 64, "BaleDemuxTrack layout");
static_assert(offsetof(BaleDemuxTrack, attachment_size) == 160, "BaleDemuxTrack layout");

// Shadow mode for bale_demux (MediaSourceConfig.FFmpegOptions bale_demux=1): libavformat demuxes as
// always; right after avformat_find_stream_info, bale_gpu's demuxer is opened on a second view of the
// same seekable stream, its format and track fields are compared with FFmpeg's, and it is closed.
// Nothing FFmpeg uses is touched: the second view has its own read position.
//
// Second view: IStream::Clone of the stream FFmpeg reads (an independent seek pointer); when the
// wrapper does not implement Clone, IRandomAccessStream::CloneStream of the app's stream, wrapped the
// same way. Forward-only (IInputStream) and URI sources are skipped. Only sources whose first 4096
// bytes bale_demux_probe recognises as a format in bale_demux_formats are opened.
//
// Cost: one open per source open. bale_demux reads the headers (one read_chunk, 64 KiB by default) and,
// for the start-time probe of bale_demux_format, up to 8 packets per audio/video track (at most 2000
// packets or max_packet_bytes queued). Those packets are allocated through av_buffer_alloc and freed
// by bale_demux_destroy; nothing is decoded. On a network source the reads are extra range requests.
//
// Log (av_log INFO, numbers only):
//   Bale demux: mismatch stream=%d field=%d ours=%lld ffmpeg=%lld    (stream -1 = format level)
//   Bale demux: mismatch chapter=%d field=%d ours=%lld ffmpeg=%lld
//   Bale demux: stream=%d codec %u not mapped
//   Bale demux: stream=%d expected: MPEG-2 extradata from CodecPrivate
//   Bale demux: open failed (%d)
//   Bale demux: skipped: no second view (hr=0x%08X)    Bale demux: shadow aborted (hr=0x%08X)
//   Bale demux: result=%d streams=%d compared=%d mismatches=%d expected=%d open_ms=%lld read_bytes=%llu
//
// Field ids:
//    1 stream count (nb_streams)    2 start_time (us)    3 duration (us)    4 chapter count
//    5 chapter start (ns)           6 chapter end (ns; ours NOPTS = until the next one, counted expected)
//    7 chapter title (CRC-32 of the UTF-8 bytes, 0 = none or empty; so are 8 and 20 to 22)
//    8 format title (ours none: counted expected)
//   10 kind (codec_type)           11 codec (codec_id)    12 time base num    13 time base den
//   14 extradata size              15 extradata CRC-32    16 start_time      17 duration (stream time base)
//   18 disposition (the bits bale_demux_track states)     19 language (3 bytes packed, 0 = none/und)
//   20 title    21 attachment file name    22 attachment MIME type (21 and 22 on attachment streams only)
//   23 rotation (video only): the clockwise angle the wrapper sets, 0/90/180/270 (or the "rotate" tag's)
//   30 to 46 are in BaleDemuxPackets.h, 60 and up (the built context) in BaleDemuxContext.h
struct BaleDemuxExports
{
    decltype(&bale_demux_abi_version) abiVersion = nullptr;
    decltype(&bale_demux_probe) probe = nullptr;
    decltype(&bale_demux_open) open = nullptr;
    decltype(&bale_demux_format) format = nullptr;
    decltype(&bale_demux_track) track = nullptr;
    decltype(&bale_demux_chapter) chapter = nullptr;
    decltype(&bale_demux_container_video) containerVideo = nullptr;
    decltype(&bale_demux_video_params) videoParams = nullptr;
    decltype(&bale_demux_audio_params) audioParams = nullptr; // later addition to ABI 1: may be missing
    decltype(&bale_demux_set_discard) setDiscard = nullptr;
    decltype(&bale_demux_read_packet) readPacket = nullptr;
    decltype(&bale_demux_seek) seek = nullptr;
    decltype(&bale_demux_read_attachment) readAttachment = nullptr;
    decltype(&bale_demux_reset) reset = nullptr;
    decltype(&bale_demux_stats) stats = nullptr;
    decltype(&bale_demux_destroy) destroy = nullptr;
    // Fixed reason string when unavailable (for the log line); nullptr when usable.
    const char* unavailableReason = "bale_gpu not loaded";

    bool Available() const { return unavailableReason == nullptr; }

    static const BaleDemuxExports& Get()
    {
        // One load attempt per process; a usable module stays loaded for every handle's lifetime.
        static const BaleDemuxExports exports = []
        {
            BaleDemuxExports api;
            auto module = LoadPackagedLibrary(L"bale_gpu.dll", 0);
            if (!module) return api;
            api.abiVersion = reinterpret_cast<decltype(api.abiVersion)>(GetProcAddress(module, "bale_demux_abi_version"));
            api.probe = reinterpret_cast<decltype(api.probe)>(GetProcAddress(module, "bale_demux_probe"));
            api.open = reinterpret_cast<decltype(api.open)>(GetProcAddress(module, "bale_demux_open"));
            api.format = reinterpret_cast<decltype(api.format)>(GetProcAddress(module, "bale_demux_format"));
            api.track = reinterpret_cast<decltype(api.track)>(GetProcAddress(module, "bale_demux_track"));
            api.chapter = reinterpret_cast<decltype(api.chapter)>(GetProcAddress(module, "bale_demux_chapter"));
            api.containerVideo = reinterpret_cast<decltype(api.containerVideo)>(GetProcAddress(module, "bale_demux_container_video"));
            api.videoParams = reinterpret_cast<decltype(api.videoParams)>(GetProcAddress(module, "bale_demux_video_params"));
            api.audioParams = reinterpret_cast<decltype(api.audioParams)>(GetProcAddress(module, "bale_demux_audio_params"));
            api.setDiscard = reinterpret_cast<decltype(api.setDiscard)>(GetProcAddress(module, "bale_demux_set_discard"));
            api.readPacket = reinterpret_cast<decltype(api.readPacket)>(GetProcAddress(module, "bale_demux_read_packet"));
            api.seek = reinterpret_cast<decltype(api.seek)>(GetProcAddress(module, "bale_demux_seek"));
            api.readAttachment = reinterpret_cast<decltype(api.readAttachment)>(GetProcAddress(module, "bale_demux_read_attachment"));
            api.reset = reinterpret_cast<decltype(api.reset)>(GetProcAddress(module, "bale_demux_reset"));
            api.stats = reinterpret_cast<decltype(api.stats)>(GetProcAddress(module, "bale_demux_stats"));
            api.destroy = reinterpret_cast<decltype(api.destroy)>(GetProcAddress(module, "bale_demux_destroy"));
            const char* reason = nullptr;
            if (!api.abiVersion || !api.probe || !api.open || !api.format || !api.track || !api.chapter ||
                !api.containerVideo || !api.videoParams || !api.setDiscard || !api.readPacket || !api.seek ||
                !api.readAttachment || !api.reset || !api.stats || !api.destroy)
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
                BaleDemuxExports none;
                none.unavailableReason = reason;
                return none;
            }
            api.unavailableReason = nullptr;
            return api;
        }();
        return exports;
    }
};

class BaleDemux
{
public:
    // Owns the bale_demux handle and the stream it reads (the shadow's second view; the source's own for
    // bale_demux=2). Not movable: the handle's BaleDemuxIo points at it.
    struct Session
    {
        winrt::com_ptr<IStream> view;
        void* handle = nullptr;
        uint32_t format = BALE_DEMUX_FORMAT_NONE; // the BALE_DEMUX_FORMAT_* bit the handle was opened with
        std::atomic<bool> aborted{ false };       // BaleDemuxIo.aborted; set by the owner to end a blocked read
        AVIOInterruptCB interrupt{};              // optional; nonzero aborts too

        Session() = default;
        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;

        ~Session()
        {
            if (handle) BaleDemuxExports::Get().destroy(handle);
        }
    };

    // Where opening ended. The numbers are logged by bale_demux=2 (BaleDemuxReader.h).
    enum OpenStep
    {
        Opened = 0,
        Unavailable = 1, // bale_gpu or its exports are missing
        NoInput = 2,     // no seekable stream (code 0), or its first bytes cannot be read (BALE_DEMUX_E_IO)
        NotProbed = 3,   // not one of the formats (code: bale_demux_probe's result)
        OpenFailed = 4,  // bale_demux_open failed (code: BALE_DEMUX_E_*)
        BuildFailed = 5, // BaleDemuxContext::Build failed (code: AVERROR; it logged the reason)
        Exception = 6,   // code: HRESULT
    };

    struct OpenResult
    {
        std::unique_ptr<Session> session; // null unless step is Opened
        OpenStep step = Opened;
        int code = 0;
        long long openMs = 0; // bale_demux_open alone
    };

    // Probes `view` and opens bale_demux on it, for the BALE_DEMUX_FORMAT_* bits in `formats`, with the
    // BALE_DEMUX_CFG_* `configFlags` (0 = the defaults). Logs nothing.
    static OpenResult OpenSession(winrt::com_ptr<IStream> const& view, int formats, AVIOInterruptCB const& interrupt = {},
        uint32_t configFlags = 0)
    {
        OpenResult opened;
        auto fail = [&opened](OpenStep step, int code)
        {
            opened.step = step;
            opened.code = code;
            return std::move(opened);
        };
        auto& api = BaleDemuxExports::Get();
        if (!api.Available()) return fail(Unavailable, 0);
        if (!view) return fail(NoInput, 0);
        auto session = std::make_unique<Session>();
        session->view = view;
        session->interrupt = interrupt;

        STATSTG status{};
        uint64_t totalSize = BALE_DEMUX_UNKNOWN_SIZE;
        if (SUCCEEDED(view->Stat(&status, STATFLAG_NONAME))) totalSize = status.cbSize.QuadPart;

        uint8_t head[4096];
        int64_t headSize = ReadAt(session.get(), 0, head, sizeof(head));
        if (headSize <= 0) return fail(NoInput, BALE_DEMUX_E_IO);
        uint32_t probed = api.probe(head, static_cast<uint64_t>(headSize), totalSize);
        session->format = probed & static_cast<uint32_t>(formats);
        if (session->format == BALE_DEMUX_FORMAT_NONE) return fail(NotProbed, static_cast<int>(probed));

        BaleDemuxIo io{};
        io.struct_size = sizeof(BaleDemuxIo);
        io.flags = BALE_DEMUX_IO_SEEKABLE;
        io.size = totalSize;
        io.opaque = session.get();
        io.read_at = ReadAt;
        io.aborted = IoAborted;
        BaleDemuxAlloc alloc{};
        alloc.alloc = Alloc;
        alloc.release = Release;

        auto start = std::chrono::steady_clock::now();
        BaleDemuxConfig config{};
        config.struct_size = sizeof(BaleDemuxConfig);
        config.flags = configFlags;
        int32_t result = api.open(&io, &alloc, configFlags ? &config : nullptr, session->format, &session->handle);
        opened.openMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        if (result < 0 || !session->handle)
        {
            session->handle = nullptr;
            return fail(OpenFailed, result);
        }
        opened.session = std::move(session);
        return opened;
    }

    // AVCodecID for a BaleDemuxTrack.codec value; AV_CODEC_ID_NONE when not mapped.
    static AVCodecID CodecIdFor(uint32_t codec)
    {
        switch (codec)
        {
        case BALE_CODEC_H264: return AV_CODEC_ID_H264;
        case BALE_CODEC_HEVC: return AV_CODEC_ID_HEVC;
        case BALE_CODEC_AV1: return AV_CODEC_ID_AV1;
        case BALE_CODEC_VP9: return AV_CODEC_ID_VP9;
        case BALE_CODEC_VP8: return AV_CODEC_ID_VP8;
        case BALE_CODEC_MPEG2: return AV_CODEC_ID_MPEG2VIDEO;
        case BALE_CODEC_VC1: return AV_CODEC_ID_VC1;
        case BALE_CODEC_WMV3: return AV_CODEC_ID_WMV3;
        case BALE_CODEC_MPEG4: return AV_CODEC_ID_MPEG4;
        case BALE_DEMUX_CODEC_AAC: return AV_CODEC_ID_AAC;
        case BALE_DEMUX_CODEC_AC3: return AV_CODEC_ID_AC3;
        case BALE_DEMUX_CODEC_EAC3: return AV_CODEC_ID_EAC3;
        case BALE_DEMUX_CODEC_DTS: return AV_CODEC_ID_DTS;
        case BALE_DEMUX_CODEC_TRUEHD: return AV_CODEC_ID_TRUEHD;
        case BALE_DEMUX_CODEC_MP3: return AV_CODEC_ID_MP3;
        case BALE_DEMUX_CODEC_MP2: return AV_CODEC_ID_MP2;
        case BALE_DEMUX_CODEC_MP1: return AV_CODEC_ID_MP1;
        case BALE_DEMUX_CODEC_OPUS: return AV_CODEC_ID_OPUS;
        case BALE_DEMUX_CODEC_VORBIS: return AV_CODEC_ID_VORBIS;
        case BALE_DEMUX_CODEC_FLAC: return AV_CODEC_ID_FLAC;
        case BALE_DEMUX_CODEC_ALAC: return AV_CODEC_ID_ALAC;
        case BALE_DEMUX_CODEC_PCM_S16LE: return AV_CODEC_ID_PCM_S16LE;
        case BALE_DEMUX_CODEC_PCM_S16BE: return AV_CODEC_ID_PCM_S16BE;
        case BALE_DEMUX_CODEC_PCM_S24LE: return AV_CODEC_ID_PCM_S24LE;
        case BALE_DEMUX_CODEC_PCM_S24BE: return AV_CODEC_ID_PCM_S24BE;
        case BALE_DEMUX_CODEC_PCM_S32LE: return AV_CODEC_ID_PCM_S32LE;
        case BALE_DEMUX_CODEC_PCM_S32BE: return AV_CODEC_ID_PCM_S32BE;
        case BALE_DEMUX_CODEC_PCM_F32LE: return AV_CODEC_ID_PCM_F32LE;
        case BALE_DEMUX_CODEC_PCM_F64LE: return AV_CODEC_ID_PCM_F64LE;
        case BALE_DEMUX_CODEC_PCM_U8: return AV_CODEC_ID_PCM_U8;
        case BALE_DEMUX_CODEC_SUBRIP: return AV_CODEC_ID_SUBRIP;
        case BALE_DEMUX_CODEC_ASS: return AV_CODEC_ID_ASS;
        case BALE_DEMUX_CODEC_WEBVTT: return AV_CODEC_ID_WEBVTT;
        case BALE_DEMUX_CODEC_DVD_SUBTITLE: return AV_CODEC_ID_DVD_SUBTITLE;
        case BALE_DEMUX_CODEC_DVB_SUBTITLE: return AV_CODEC_ID_DVB_SUBTITLE;
        case BALE_DEMUX_CODEC_HDMV_PGS: return AV_CODEC_ID_HDMV_PGS_SUBTITLE;
        case BALE_DEMUX_CODEC_MOV_TEXT: return AV_CODEC_ID_MOV_TEXT;
        case BALE_DEMUX_CODEC_MJPEG: return AV_CODEC_ID_MJPEG;
        case BALE_DEMUX_CODEC_PNG: return AV_CODEC_ID_PNG;
        case BALE_DEMUX_CODEC_DVB_TELETEXT: return AV_CODEC_ID_DVB_TELETEXT;
        case BALE_DEMUX_CODEC_BIN_DATA: return AV_CODEC_ID_BIN_DATA;
        default: return AV_CODEC_ID_NONE;
        }
    }

    // Attaches the side data of a bale_demux packet to `target`, as FFmpeg's demuxer would: new extradata as
    // AV_PKT_DATA_NEW_EXTRADATA, and Matroska BlockAdditional by its BlockAddID (FFmpeg 9.1 behaviour):
    //   - 4 (ITU-T T.35): HDR10+ (country 0xB5, provider 0x003C, provider-oriented code 1, application 4)
    //     becomes AV_PKT_DATA_DYNAMIC_HDR10_PLUS, an AVDynamicHDRPlus. Other T.35 payloads add nothing
    //     (FFmpeg also knows SMPTE 2094-50 and LCEVC, which the wrapper does not read).
    //   - any other: AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL, the ID as 8 bytes big-endian, then the bytes.
    // FFmpeg looks the ID up in the track's BlockAdditionMappings first (not in WebM): the mapping's type
    // replaces it, and an ID other than 1 without a mapping is skipped. ABI 1 has neither the mappings nor
    // the DocType, so block_add_id is used as it is. SKIP_SAMPLES is not attached here.
    // Returns 0, or a negative AVERROR: out of memory, or an HDR10+ payload FFmpeg cannot parse (FFmpeg's
    // demuxer drops such a packet). What was attached before the error stays on the packet.
    static int AddPacketSideData(AVPacket* target, const BaleDemuxPacket& packet)
    {
        if (packet.new_extradata && packet.new_extradata_size > 0)
        {
            if (packet.new_extradata_size > static_cast<uint64_t>(INT_MAX)) return AVERROR(EINVAL);
            auto size = static_cast<size_t>(packet.new_extradata_size);
            uint8_t* data = av_packet_new_side_data(target, AV_PKT_DATA_NEW_EXTRADATA, size);
            if (!data) return AVERROR(ENOMEM);
            memcpy(data, packet.new_extradata, size);
        }

        if (!packet.block_additional || packet.block_additional_size == 0) return 0;
        if (packet.block_additional_size > static_cast<uint64_t>(INT_MAX)) return AVERROR(EINVAL);
        const uint8_t* block = packet.block_additional;
        auto size = static_cast<size_t>(packet.block_additional_size);

        constexpr uint64_t blockAddIdT35 = 4;
        if (packet.block_add_id != blockAddIdT35)
        {
            uint8_t* data = av_packet_new_side_data(target, AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL, size + 8);
            if (!data) return AVERROR(ENOMEM);
            AV_WB64(data, packet.block_add_id);
            memcpy(data + 8, block, size);
            return 0;
        }

        static constexpr uint8_t hdr10PlusHeader[] = { 0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04 };
        if (size < sizeof(hdr10PlusHeader) || memcmp(block, hdr10PlusHeader, sizeof(hdr10PlusHeader)) != 0) return 0;
        size_t hdrSize = 0;
        AVDynamicHDRPlus* hdr = av_dynamic_hdr_plus_alloc(&hdrSize);
        if (!hdr) return AVERROR(ENOMEM);
        int result = av_dynamic_hdr_plus_from_t35(hdr, block + sizeof(hdr10PlusHeader), size - sizeof(hdr10PlusHeader));
        if (result >= 0)
        {
            result = av_packet_add_side_data(target, AV_PKT_DATA_DYNAMIC_HDR10_PLUS, reinterpret_cast<uint8_t*>(hdr), hdrSize);
        }
        if (result < 0)
        {
            av_free(hdr);
            return result;
        }
        return 0;
    }

    // Opens bale_demux on a second view of `primary` (the IStream FFmpeg reads), compares and closes it.
    // `source` is the app's stream, used only when primary cannot be cloned. Never throws; changes nothing
    // FFmpeg uses. With `keep`, a session whose comparison ran to the end (result 0) is handed over instead
    // of closed, its read position still at the first packet (BaleDemuxPackets.h compares packets with it).
    // readAttachments: the built context's attachments are read and compared too.
    static void Shadow(const AVFormatContext* formatCtx, IStream* primary,
        winrt::Windows::Storage::Streams::IRandomAccessStream const& source, int formats,
        std::unique_ptr<Session>* keep = nullptr, bool readAttachments = false) noexcept
    {
        try
        {
            auto session = ShadowImpl(formatCtx, primary, source, formats, readAttachments);
            if (keep) *keep = std::move(session);
        }
        catch (winrt::hresult_error const& error)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale demux: shadow aborted (hr=0x%08X)\n", static_cast<unsigned>(error.code().value));
        }
        catch (std::bad_alloc const&)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale demux: shadow aborted (out of memory)\n");
        }
        catch (...)
        {
            // Exception text is never logged (it may carry paths or URLs); the HRESULT form above covers WinRT.
            av_log(nullptr, AV_LOG_INFO, "Bale demux: shadow aborted (hr=0x%08X)\n", static_cast<unsigned>(winrt::to_hresult()));
        }
    }

private:
    friend class BaleDemuxContext;
    friend class BaleDemuxPackets;

    // Builds the context bale_demux=2 is to play from and compares it with formatCtx. Defined in
    // BaleDemuxContext.h, which the file that calls Shadow must include.
    static void ShadowContext(void* handle, const AVFormatContext* formatCtx, bool readAttachments);

    static int64_t ReadAt(void* opaque, uint64_t offset, uint8_t* buf, uint64_t size)
    {
        auto view = static_cast<Session*>(opaque)->view.get();
        if (offset > static_cast<uint64_t>(LLONG_MAX)) return 0;
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        if (FAILED(view->Seek(position, STREAM_SEEK_SET, nullptr))) return -1;
        uint64_t total = 0;
        while (total < size)
        {
            ULONG request = static_cast<ULONG>((std::min)(size - total, static_cast<uint64_t>(1u << 30)));
            ULONG read = 0;
            HRESULT hr = view->Read(buf + total, request, &read);
            if (FAILED(hr)) return -1; // fewer bytes than asked for would mean the end of the source
            total += read;
            if (read == 0) break; // end of the source (S_FALSE)
        }
        return static_cast<int64_t>(total);
    }

    static int32_t IoAborted(void* opaque)
    {
        auto session = static_cast<Session*>(opaque);
        if (session->aborted.load(std::memory_order_relaxed)) return 1;
        return session->interrupt.callback && session->interrupt.callback(session->interrupt.opaque) ? 1 : 0;
    }

    static uint8_t* Alloc(void*, uint64_t size, void** token)
    {
        if (size > static_cast<uint64_t>(INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE)) return nullptr;
        AVBufferRef* buffer = av_buffer_alloc(static_cast<size_t>(size) + AV_INPUT_BUFFER_PADDING_SIZE);
        if (!buffer) return nullptr;
        *token = buffer;
        return buffer->data;
    }

    static void Release(void*, void* token)
    {
        AVBufferRef* buffer = static_cast<AVBufferRef*>(token);
        av_buffer_unref(&buffer);
    }

    static winrt::com_ptr<IStream> SecondView(IStream* primary, winrt::Windows::Storage::Streams::IRandomAccessStream const& source)
    {
        winrt::com_ptr<IStream> view;
        if (primary && SUCCEEDED(primary->Clone(view.put())) && view) return view;
        view = nullptr;
        if (!source) return view;
        winrt::Windows::Storage::Streams::IRandomAccessStream clone{ nullptr };
        try
        {
            clone = source.CloneStream();
        }
        catch (winrt::hresult_error const& error)
        {
            // An app stream without a second view (e.g. E_NOTIMPL) is a skip, not a failure.
            av_log(nullptr, AV_LOG_INFO, "Bale demux: skipped: no second view (hr=0x%08X)\n", static_cast<unsigned>(error.code().value));
            return view;
        }
        if (!clone)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale demux: skipped: no second view (null clone)\n");
            return view;
        }
        HRESULT hr = CreateStreamOverRandomAccessStream(reinterpret_cast<::IUnknown*>(winrt::get_abi(clone)), IID_PPV_ARGS(view.put()));
        if (FAILED(hr))
        {
            view = nullptr;
            av_log(nullptr, AV_LOG_INFO, "Bale demux: skipped: no second view (hr=0x%08X)\n", static_cast<unsigned>(hr));
        }
        return view;
    }

    struct Comparison
    {
        int compared = 0;
        int mismatches = 0;
        int expected = 0;

        void Check(int stream, int field, long long ours, long long ffmpeg, bool expectedDifference = false)
        {
            compared++;
            if (ours == ffmpeg) return;
            if (expectedDifference)
            {
                expected++;
                return;
            }
            mismatches++;
            av_log(nullptr, AV_LOG_INFO, "Bale demux: mismatch stream=%d field=%d ours=%lld ffmpeg=%lld\n", stream, field, ours, ffmpeg);
        }

        void CheckChapter(int chapter, int field, long long ours, long long ffmpeg, bool expectedDifference = false)
        {
            compared++;
            if (ours == ffmpeg) return;
            if (expectedDifference)
            {
                expected++;
                return;
            }
            mismatches++;
            av_log(nullptr, AV_LOG_INFO, "Bale demux: mismatch chapter=%d field=%d ours=%lld ffmpeg=%lld\n", chapter, field, ours, ffmpeg);
        }
    };

    // Returns the session when every call succeeded (result 0), else nullptr.
    static std::unique_ptr<Session> ShadowImpl(const AVFormatContext* formatCtx, IStream* primary,
        winrt::Windows::Storage::Streams::IRandomAccessStream const& source, int formats, bool readAttachments)
    {
        auto& api = BaleDemuxExports::Get();
        if (!api.Available())
        {
            av_log(nullptr, AV_LOG_INFO, "Bale demux: unavailable (%s)\n", api.unavailableReason);
            return nullptr;
        }
        if (!primary)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale demux: skipped: not seekable\n");
            return nullptr;
        }
        auto view = SecondView(primary, source);
        if (!view)
        {
            return nullptr; // SecondView logged why
        }
        // The comparison reads FFmpeg's whole probe window, so the values that need it (a PGS track's picture size)
        // compare too; playback doesn't (BaleDemuxReader).
        auto opened = OpenSession(view, formats, {}, BALE_DEMUX_CFG_WHOLE_PROBE);
        if (opened.step == NotProbed)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale demux: not probed as a supported format (%u)\n", static_cast<unsigned>(opened.code));
            return nullptr;
        }
        if (!opened.session)
        {
            av_log(nullptr, AV_LOG_INFO, "Bale demux: open failed (%d)\n", opened.code);
            return nullptr;
        }
        auto session = std::move(opened.session);

        Comparison c;
        BaleDemuxFormat format{};
        format.struct_size = sizeof(BaleDemuxFormat);
        int32_t result = api.format(session->handle, &format);
        int streams = 0;
        if (result >= 0)
        {
            streams = static_cast<int>(format.nb_tracks);
            CompareFormat(api, session->handle, formatCtx, format, c);
            unsigned count = (std::min)(format.nb_tracks, formatCtx->nb_streams);
            for (unsigned i = 0; i < count && result >= 0; i++)
            {
                BaleDemuxTrack track{};
                track.struct_size = sizeof(BaleDemuxTrack);
                result = api.track(session->handle, i, &track);
                if (result >= 0) CompareTrack(static_cast<int>(i), track, formatCtx->streams[i], c);
            }
        }

        BaleDemuxStats stats{};
        stats.struct_size = sizeof(BaleDemuxStats);
        if (api.stats(session->handle, &stats) < 0) stats.read_bytes = 0;
        av_log(nullptr, AV_LOG_INFO, "Bale demux: result=%d streams=%d compared=%d mismatches=%d expected=%d open_ms=%lld read_bytes=%llu\n",
            result, streams, c.compared, c.mismatches, c.expected, opened.openMs, static_cast<unsigned long long>(stats.read_bytes));
        if (result != BALE_DEMUX_OK) return nullptr;
        ShadowContext(session->handle, formatCtx, readAttachments);
        return session;
    }

    static void CompareFormat(const BaleDemuxExports& api, void* handle, const AVFormatContext* formatCtx, const BaleDemuxFormat& format, Comparison& c)
    {
        c.Check(-1, 1, format.nb_tracks, formatCtx->nb_streams);
        c.Check(-1, 2, format.start_time, formatCtx->start_time);
        c.Check(-1, 3, format.duration, formatCtx->duration);
        c.Check(-1, 4, format.nb_chapters, formatCtx->nb_chapters);
        // FFmpeg also takes a title from the file's Tags, which bale_demux does not read.
        c.Check(-1, 8, TextCrc(format.title), TagCrc(formatCtx->metadata, "title"), !format.title);
        unsigned count = (std::min)(format.nb_chapters, formatCtx->nb_chapters);
        const AVRational ns = { 1, 1000000000 };
        for (unsigned i = 0; i < count; i++)
        {
            BaleDemuxChapter chapter{};
            chapter.struct_size = sizeof(BaleDemuxChapter);
            if (api.chapter(handle, i, &chapter) < 0) break;
            const AVChapter* theirs = formatCtx->chapters[i];
            long long start = theirs->start == AV_NOPTS_VALUE ? AV_NOPTS_VALUE : av_rescale_q(theirs->start, theirs->time_base, ns);
            long long end = theirs->end == AV_NOPTS_VALUE ? AV_NOPTS_VALUE : av_rescale_q(theirs->end, theirs->time_base, ns);
            c.CheckChapter(static_cast<int>(i), 5, chapter.start_ns, start);
            // FFmpeg fills an open end from the next chapter or the duration; ours leaves it NOPTS.
            c.CheckChapter(static_cast<int>(i), 6, chapter.end_ns, end, chapter.end_ns == BALE_DEMUX_NOPTS);
            c.CheckChapter(static_cast<int>(i), 7, TextCrc(chapter.title), TagCrc(theirs->metadata, "title", AV_DICT_IGNORE_SUFFIX));
        }
    }

    static long long Crc(const uint8_t* data, uint64_t size)
    {
        if (!data || size == 0) return 0;
        return av_crc(av_crc_get_table(AV_CRC_32_IEEE_LE), UINT32_MAX, data, static_cast<size_t>(size)) ^ UINT32_MAX;
    }

    static long long TextCrc(const char* text)
    {
        return text ? Crc(reinterpret_cast<const uint8_t*>(text), strlen(text)) : 0;
    }

    static long long TagCrc(const AVDictionary* metadata, const char* key, int flags = 0)
    {
        const AVDictionaryEntry* entry = av_dict_get(metadata, key, nullptr, flags);
        return TextCrc(entry ? entry->value : nullptr);
    }

    // The angle MediaSampleProvider::SetCommonVideoEncodingProperties sets (MF_MT_VIDEO_ROTATION) for a display matrix
    // rotation: inverted, and only quarter turns.
    static int WrapperRotation(double rotation)
    {
        if (rotation == 90) return 270;
        if (rotation == -90) return 90;
        if (rotation == 180 || rotation == -180) return 180;
        return 0;
    }

    // As MediaSampleProvider::SetCommonVideoEncodingProperties: the "rotate" tag, else the display matrix.
    static int WrapperRotation(const AVStream* stream)
    {
        const AVDictionaryEntry* tag = av_dict_get(stream->metadata, "rotate", nullptr, 0);
        if (tag) return atoi(tag->value);
        auto matrix = av_packet_side_data_get(stream->codecpar->coded_side_data, stream->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
        if (!matrix || matrix->size < 9 * sizeof(int32_t)) return 0;
        return WrapperRotation(av_display_rotation_get(reinterpret_cast<const int32_t*>(matrix->data)));
    }

    static long long Language(const char* text)
    {
        if (!text || !text[0] || strcmp(text, "und") == 0) return 0;
        long long packed = 0;
        for (int i = 0; i < 3 && text[i]; i++) packed = (packed << 8) | static_cast<uint8_t>(text[i]);
        return packed;
    }

    static void CompareTrack(int index, const BaleDemuxTrack& track, const AVStream* stream, Comparison& c)
    {
        const AVCodecParameters* par = stream->codecpar;
        long long kind = track.kind == BALE_DEMUX_KIND_ATTACHMENT ? AVMEDIA_TYPE_ATTACHMENT : static_cast<long long>(track.kind);
        c.Check(index, 10, kind, par->codec_type);

        // Attachments (fonts and other files) are matched by kind; FFmpeg names them by MIME type.
        if (track.codec != BALE_DEMUX_CODEC_ATTACHMENT)
        {
            AVCodecID codecId = CodecIdFor(track.codec);
            if (codecId == AV_CODEC_ID_NONE)
                av_log(nullptr, AV_LOG_INFO, "Bale demux: stream=%d codec %u not mapped\n", index, track.codec);
            else
                c.Check(index, 11, codecId, par->codec_id);
        }

        c.Check(index, 12, track.time_base_num, stream->time_base.num);
        c.Check(index, 13, track.time_base_den, stream->time_base.den);

        uint64_t theirSize = par->extradata_size > 0 ? static_cast<uint64_t>(par->extradata_size) : 0;
        if (par->codec_id == AV_CODEC_ID_MPEG2VIDEO && theirSize == 0 && track.extradata_size > 0)
        {
            // MPEG-2 in Matroska: ours passes CodecPrivate on, FFmpeg's demuxer drops it.
            c.expected++;
            av_log(nullptr, AV_LOG_INFO, "Bale demux: stream=%d expected: MPEG-2 extradata from CodecPrivate\n", index);
        }
        else
        {
            c.Check(index, 14, static_cast<long long>(track.extradata_size), static_cast<long long>(theirSize));
            c.Check(index, 15, Crc(track.extradata, track.extradata_size), Crc(par->extradata, theirSize));
        }

        c.Check(index, 16, track.start_time, stream->start_time);
        c.Check(index, 17, track.duration, stream->duration);
        const uint32_t covered = AV_DISPOSITION_DEFAULT | AV_DISPOSITION_ORIGINAL | AV_DISPOSITION_COMMENT |
            AV_DISPOSITION_FORCED | AV_DISPOSITION_HEARING_IMPAIRED | AV_DISPOSITION_VISUAL_IMPAIRED | AV_DISPOSITION_CLEAN_EFFECTS |
            AV_DISPOSITION_ATTACHED_PIC;
        c.Check(index, 18, track.disposition & covered, static_cast<uint32_t>(stream->disposition) & covered);
        const AVDictionaryEntry* language = av_dict_get(stream->metadata, "language", nullptr, 0);
        c.Check(index, 19, Language(track.language), Language(language ? language->value : nullptr));

        c.Check(index, 20, TextCrc(track.title), TagCrc(stream->metadata, "title"));
        if (par->codec_type == AVMEDIA_TYPE_ATTACHMENT)
        {
            c.Check(index, 21, TextCrc(track.file_name), TagCrc(stream->metadata, "filename"));
            c.Check(index, 22, TextCrc(track.mime_type), TagCrc(stream->metadata, "mimetype"));
        }
        if (par->codec_type == AVMEDIA_TYPE_VIDEO)
        {
            c.Check(index, 23, WrapperRotation(static_cast<double>(track.rotation)), WrapperRotation(stream));
        }
    }
};
