# Phasing FFmpeg out of Bale playback: what is left and what it would take

Research 2026-12-09; owner decisions 2026-12-10 (section 6). Living plan: update it as steps land. Wrapper = `bale-ffmpeginteropx` (paths relative to
`Source/`). App = `bale-for-silo`.

Legend: **[V]** verified in code, docs or on crates.io/GitHub today. **[A]** assumption or
estimate, not checked.

---

## 0. Headline

**Goal (owner, 2026-12-10): no FFmpeg at all**, for full control and tighter integration. A small
remnant is acceptable only if it proves unavoidable, and then as a deliberate choice. The
"probably stays" items below are therefore the last and hardest steps, not permanent exceptions.

- After the audio work, FFmpeg in Bale is mainly **the demuxer (libavformat)** plus **video decode
  via FFmpeg's d3d11va hwaccel and libdav1d**, with smaller users: DVD/DVB bitmap subtitle
  decoders, swscale for software video, and avutil plumbing everywhere.
- **Text subtitles no longer touch FFmpeg in Bale** [V]: they are fetched sidecars drawn by
  bale_gpu (libass for ASS). PGS is already decoded in Rust on HLS/progressive (and, since 0.1.555,
  direct MKV PGS too) [V]. Only DVD (VobSub) and DVB bitmaps still go through
  `avcodec_decode_subtitle2` [V].
- **avfilter is not used by Bale** [V]: the filter code is upstream's, reached only when
  `FFmpegVideoFilters`/`FFmpegAudioFilters` are set, and Bale never sets them.
- The **demuxer is the big item** (L–XL). Rust Matroska and MP4 demuxers exist with acceptable
  licences, but none covers everything Bale's routes need (MKV, MP4, fMP4 forward-only, MPEG-TS
  for HLS, AVI, plus the long tail of MOV/TS/OGG/FLV/ASF/VOB). A realistic goal is "Rust demux for
  MKV/WebM and MP4/fMP4, FFmpeg for the long tail", not zero FFmpeg.
- **Video decode via FFmpeg d3d11va probably stays** (or moves to Media Foundation, not Rust):
  writing a DXVA/D3D11 video decoder front end for H.264/HEVC/VP9/VC-1/MPEG-2 is a large,
  risky project with no Rust crate to lean on.

---

## 1. Inventory of libav* use in the wrapper

Total wrapper source ~21.8k lines (tokei) [V]. Call counts below are from `rg` over `Source/` [V].

### 1.1 libavformat (demux, IO, seeking, stream info) — **used, central**

| What | Where [V] | Purpose in Bale |
|---|---|---|
| Custom IO over a WinRT `IRandomAccessStream` | `FFmpegMediaSource.cpp:163` (`CreateStreamOverRandomAccessStream`), `:182` `avio_alloc_context(... FileStreamRead, FileStreamSeek)`, `:225` `avformat_open_input` | Direct play (`original_http`): Bale passes a seekable stream backed by its Rust range reader (`bale-core` `range_stream.rs`, `winrt_stream.rs`). `PlayerPage.Media.cs:480` `CreateFromStreamAsync` [V]. |
| Custom IO over a forward-only `IInputStream` | `FFmpegMediaSource.cpp:272` (`InputStreamRead`, no seek callback), `:315` | Progressive fMP4 remux and HLS: Bale's Rust HLS/progressive readers feed bytes (`PlayerPage.Media.cs:479` `CreateFromInputStreamAsync`) [V]. Every seek re-mounts ("reanchor") [V, docs/player-plan.md:110]. |
| URI open (FFmpeg's own HTTP) | `FFmpegMediaSource.cpp:373` | **Not used in production**; only a debug playtest calls `CreateFromUriAsync`; a test asserts the player doesn't [V, `tests/Bale.Core.Tests/DebugFfmpegPlaybackTests.cs:131`]. So FFmpeg's network stack is already out of the playback path. (`rw_timeout` is still set in `Services/FfmpegSource.cs:94` but is a URL-protocol option [A: inert with custom IO].) |
| Probe | `avformat_find_stream_info` `:584`, `av_find_best_stream` (`:630` etc.) | Codec parameters, durations, default stream choice. Startup cost. |
| Read | `FFmpegReader.cpp:539` `av_read_frame`, dispatch `:584` `QueuePacket` | Single demux thread feeding per-stream `StreamBuffer` queues; decode-ahead workers serialize on it (`FFmpegReader.h:63`). |
| Seek | `FFmpegReader.cpp:162` `av_seek_frame`, `:234`/`:279` `avformat_seek_file`, `:317` (`AVSEEK_FLAG_ANY` retry) | Normal and fast seek (normal seek is the default; console A/B in docs/player-plan.md:252–268). |
| Metadata | `ChapterInfo.cpp`, `AttachedFile*.cpp` (attachments via `codecpar->extradata`), `MediaMetadata.h`, `av_dict_get` | Chapters/attachments are exposed through the public API; Bale's chapter jumps use `PlayingChapters()` (`PlayerPage.Present.cs:414`) [A: sourced from Silo metadata, not the wrapper — check before removing]. |

Containers that reach FFmpeg's demuxer in Bale [V, docs/player-plan.md:103–111, 245–284,
decoder-policy.md:165–178]: **MKV/WebM** (always), **MP4** (all originals since 2026-11-16),
**fMP4** (progressive remux, HLS segments), **MPEG-TS** (HLS segments; Silo can serve TS or fMP4),
**AVI**, and the long tail MOV/M4V/TS/M2TS/MTS/3GP/MPEG/VOB/OGG/FLV/ASF.

Can Bale avoid it? Windows has MP4 and MKV sources, but they were measured worse or broken on the
console: the MKV source over-reads ~2.2x and stalls on sparse subtitle tracks; the MP4 source
seeks 4.5–10 s off; WebM never leaves Paused; MP4 FLAC/Opus unmapped [V, docs/player-plan.md:36–40,
245–268]. So Media Foundation is **not** a replacement; a Rust demuxer is the only path off FFmpeg.

### 1.2 libavcodec

**Video** [V]
- **FFmpeg d3d11va hwaccel** (`D3D11VideoSampleProvider`, created at `FFmpegMediaSource.cpp:2792`;
  device at `:1225` `av_hwdevice_ctx_create(D3D11VA)`; pool sizing `D3D11DecoderPoolSize.h`;
  D3D12 probe `D3D12VideoDecodeProbe.h`). Used for H.264/HEVC "auto" and HDR into Bale's tone
  map (e.g. HEVC Main10 7.1 MKV ran on "FFmpeg D3D11 video", docs/player-plan.md:578).
- **System (Media Foundation) decoders** via compressed passthrough: `H264AVCSampleProvider`,
  `HEVCSampleProvider`, `NALPacketSampleProvider`, `CompressedSampleProvider`; media types from
  `codecpar` (`FFmpegMediaSource.cpp:2704–2790`: H.264, HEVC, WMV3, VC-1, MPEG-2, VP9, VP8). Here
  avcodec is **not** decoding; only codec parameters/extradata are read.
- **AV1**: rav1g GPU decoder (`GpuDecoderSampleProvider`, `CreateGpuDecoderStream`
  `FFmpegMediaSource.cpp:1346–1394`, `BaleRav1g.h`); fallback libdav1d (`D3D11VideoSampleProvider.h:55`)
  and FFmpeg's av1 hwaccel (`FFmpegMediaSource.cpp:1177–1181`).
- **Software decoders** (`UncompressedVideoSampleProvider`, `:2802`): MPEG-4 Part 2, VP8,
  MPEG-1, MS-MPEG4, WMV1–3, H.263, Theora, MJPEG, ProRes, DNxHD… (docs/player-plan.md:103).
- `av_hwframe_transfer_data` (`UncompressedFrameProvider.h:163`) for hw→sw copies.

**Audio** [V] — after the Rust work, FFmpeg still decodes **DTS/DTS-HD, MP2 and LPCM**
(docs/player-plan.md:106 fallback list), and stays the fallback when a Rust export is missing
(`FFmpegMediaSource.h:416`). AAC/MP3/AC-3/E-AC-3 go to MF (`FFmpegMediaSource.cpp:2379–2430`).

**Subtitles** [V] — `avcodec_decode_subtitle2` in `SubtitleProviderBitmap.h:81,163` for the
direct-MKV bitmap sink (`FFmpegMediaSource.cpp:1018–1034`): DVD (dvdsub) and DVB (dvbsub); PGS on
this path was replaced by `.sup` windows in 0.1.555 [V, player-plan.md:111]. Text decoders
(`SubtitleProviderSsaAss`) exist but Bale doesn't use them (sidecars) [V, decoder-policy.md:190].

**Closed captions** [V] — the packet tap `BaleCaptionSink.h` hands raw packets to bale_gpu
`subs::cc`; no avcodec decoding involved.

### 1.3 libswscale — used for software video only
`ThreadedScaler.h` (`sws_scale_frame`, slice threads) and `UncompressedVideoSampleProvider` [V].
Converts software-decoded frames (4:2:2/4:4:4 → 4:2:0, >8-bit → P010). Not on the hw/rav1g paths.
Avoidable only together with the software decoders, or by a GPU compute converter in bale_gpu
(fits the "GPU compute for per-frame work" rule) [A: S–M].

### 1.4 libswresample — now optional
`swr_*` in the uncompressed audio path; replaced by `bale_swr` (rubato) when `bale_swr=1` [V,
`BaleSwr.h`, `PlayerPage.Media.cs:471`]. Can drop once the FFmpeg-decoded audio left (DTS/MP2/LPCM)
also goes through `bale_swr` [A: already does when the key is set].

### 1.5 libavfilter — not used by Bale
`AudioFilter.h:115`, `VideoFilter.h:68`, `avfilter_graph_*` [V]: reached only through
`SetFFmpegAudioFilters/SetFFmpegVideoFilters` (`FFmpegMediaSource.cpp:859–864, 1540–1590`) when the
config strings are set. Bale sets neither [V, no hit in `src/`]. **Can be dropped first**, but the
upstream API that exposes it is frozen, so "drop" means: build native FFmpeg without avfilter is
not possible while the wrapper links it [A]; practically, it costs nothing at runtime today.

### 1.6 libavutil — pervasive plumbing
`av_log` (142 call sites), `AVPacket`/`AVFrame`/`AVBufferRef`/pools, `av_rescale_q`/`av_q2d`,
channel layouts, `av_dict_*`, `av_opt_*`, pixel-format descriptors, side data
(`av_frame_get_side_data`, `av_packet_side_data_get` for mastering display/CLL,
`VideoFrameProcessor.h:41–81`) [V]. It goes away only when both demux and decode leave; it is the
glue type system of the whole wrapper (AVPacket appears in 22 files) [V].

### 1.7 Parsers and bitstream filters
No direct `av_parser_*` or `av_bsf_*` calls [V]. AVCC→Annex B and NAL handling are hand-written
(`H264AVCSampleProvider.cpp`, `HEVCSampleProvider.cpp`, `NALPacketSampleProvider.cpp`,
`D3D11DecoderPoolSize.h:138–180`) [V]. Parsers are used **implicitly** by libavformat (MPEG-TS,
raw/elementary streams, `find_stream_info` to fill width/height/profile) [A, standard FFmpeg
behaviour]. A replacement demuxer must take that over (see §4).

---

## 2. Subtitles

### 2.1 How they flow today [V]
| Format | Route in Bale | FFmpeg involved? |
|---|---|---|
| SubRip, WebVTT | Server sidecar → bale_gpu overlay with profile style (subtitle ABI 4) | No |
| ASS/SSA | Server sidecar → libass in bale_gpu (`native/bale-gpu/src/ass.rs`, built by `scripts/build-libass-native.ps1`) | No |
| PGS on HLS/progressive | Lossless `.sup` windows → Rust PGS decoder (`bale-gpu/src/subs/pgs.rs`) | No |
| PGS on direct MKV | `.sup` windows since 0.1.555 | No (demuxer path no longer used for PGS) |
| DVD (VobSub), DVB | Direct MKV: wrapper `SubtitleProviderBitmap` decodes with avcodec, pushes PAL8 rects to `bale_sub_bitmap_push` (`BaleSubtitleSink.h`) | **Yes** (decoder and demuxer) |
| CEA-608 | Packet tap → bale_gpu `subs::cc` | Demuxer only |
| ImageCue / TimedText (upstream) | Not used by Bale ("never by FFmpegInteropX cues") | — |

### 2.2 Crate survey (crates.io API, 2026-12-09) [V unless marked]
| Crate | Version / updated | Licence | Notes |
|---|---|---|---|
| srtlib | 0.2.0 / 2024-08 | MIT OR Apache-2.0 | SubRip parse/write; small, quiet. |
| aspasia | 0.2.1 / 2024-06 | 0BSD | SRT, ASS/SSA, WebVTT, MicroDVD parse/convert. |
| rsubs-lib | 0.4.0 / 2026-10 | MIT | SRT/VTT/SSA parse+convert; active. |
| ass_parser | 0.2.3 / 2025-04 | MIT OR Apache-2.0 | ASS parse only; small. |
| webvtt-parser | 1.4.4 / 2026-12 | MIT | Part of fframes; active. |
| subparse | 0.7.0 / 2021 | **MPL-2.0** | Out. |
| ssa | 0.1.2 / 2019 | **GPL-3.0** | Out. |
| vobsub | 0.2.3 / 2017 | CC0-1.0 | VobSub (.idx/.sub) decoder from `emk/subtitles-rs`; unmaintained. MKV VobSub is the same SPU packets [A]. |
| subtile | 0.4.1 / 2026-01 | **LGPL-3.0+** | PGS+VobSub; LGPL Rust is statically linked → out. |
| dvb-subtitle | 0.11.0 / 2026-12 | MIT OR Apache-2.0 | Very new (651 downloads); maturity unknown [A]. |

Parsing text subtitles is **not needed** in Bale: they already bypass FFmpeg, and Bale's own
Rust/C# code handles sidecars [V]. ASS rendering stays libass (ISC, already linked) — no Rust
renderer of comparable fidelity exists [A].

### 2.3 Recommendation
1. **DVD (VobSub) bitmaps → Rust** (S). SPU decoding is ~300–500 lines (RLE, 4-colour palette from
   the track's CodecPrivate `.idx` header, control sequences); write it in bale_gpu next to
   `pgs.rs` (or vendor the CC0 `vobsub` crate's decoder). Feed it through the existing
   `bale_sub_bitmap_*` ABI. Still needs the demuxer for the packets.
2. **DVB bitmaps → Rust** (S–M). Region/CLUT/object segments; `dvb-subtitle` is MIT/Apache but too
   new to trust blind — use it as reference or vendor-and-test. DVB in MKV is rare in a home library
   [A]; consider asking Silo to burn in instead (it already requires burn-in on packaged routes).
3. Alternative to both: have Silo extract DVD/DVB to windows the way it does PGS `.sup` (server
   work; then the wrapper subtitle path is dead code for Bale). Owner/server decision.
4. Embedded **ASS fonts** (MKV attachments): Bale uses sidecar ASS, so embedded fonts are
   probably not applied today [A — verify on a fansub MKV]. If wanted, a Rust MKV demuxer gives
   attachments directly (`matroska-demuxer` exposes them [A]).

---

## 3. Demuxer

### 3.1 What Bale needs from it [V unless marked]
- **MKV/WebM** direct play over a seekable range stream, with cue-based seek, lacing (Xiph/EBML/
  fixed — common for audio), CodecPrivate for every codec, colour/HDR elements (`Colour`,
  `MasteringMetadata`), BlockAdditions (Dolby Vision is passed through, not processed),
  chapters, attachments, sparse subtitle tracks without stalls, ContentCompression (header
  stripping) [A: occurs in older MKVs].
- **MP4/MOV** direct play: `moov`-first and `moov`-last, edit lists (priming/start offset; AAC and
  B-frame delay), `ctts`, `dvh1/dvhe` entries, `fLaC`/`Opus`/`alac`/`ipcm` sample entries.
- **fMP4 forward-only**: progressive remux and HLS fMP4 segments, read from an `IInputStream` with
  no seek, every seek remounts.
- **MPEG-TS**: HLS segments when Silo serves TS (Bale never asks for TS on progressive) [V,
  player-plan.md:109]; needs PES reassembly and the H.264/HEVC/AAC/AC-3 parsers to find frame
  boundaries and keyframes.
- **AVI** and the long tail (MOV/M4V/M2TS/MTS/3GP/MPEG-PS/VOB/OGG/FLV/ASF) — direct play only.

### 3.2 Crate survey (2026-12-09)
| Crate | Licence [V] | Updated [V] | Fit |
|---|---|---|---|
| matroska-demuxer 0.8.1 | Zlib OR MIT OR Apache-2.0 | 2026-08 (24★) | Pull demuxer over `Read+Seek`; laced frames, cue-based seek with linear fallback, chapters, ContentEncodings parsed [V in source]. "Only elements supported by both Matroska and WebM" [V README] — may miss some Matroska-only elements [A]. Small user base. Best starting point. |
| matroska 0.30 | MIT/Apache-2.0 | 2026-04 | Metadata reader, not a packet demuxer [A]. |
| webm-iterable 0.7 | MIT | 2026-08 | Low-level EBML tag iterator; you build the demuxer [A]. |
| mkv-element 0.4 | MIT | 2026-03 | Young, element-level [A]. |
| re_mp4 0.6 (Rerun) | MIT | 2026-11, actively used in Rerun's video player | Builds a sample table from `moov` **and all `moof`s** up front (`reader.rs` scans every top-level box) [V]; parses `elst` [V] (whether it applies edit lists to timestamps [A]). Good for seekable MP4 incl. fragmented-on-disk; **not** for forward-only streams. |
| mp4-atom 0.17 (kixelated, MoQ) | MIT OR Apache-2.0 | 2026-11 | Box encode/decode only; designed for fMP4 streaming; a demuxer on top is our code [A]. Good fit for forward-only fMP4. |
| mp4 0.14 (alfg) | MIT | last release 2023-08, repo push 2024-06 | Stale. |
| mp4parse (Mozilla) | **MPL-2.0** [V] | 2023 | Out. |
| symphonia-format-mkv / -isomp4 | **MPL-2.0** [V] | 2026-08 | Out (and audio-oriented). |
| mpeg2ts 0.6 (sile) | MIT | 2026-08 | TS packet/PES reader. |
| mpeg2ts-reader 0.18 (dholroyd) | MIT/Apache-2.0 | 2025-01 | Zero-copy TS/PES demux; mature design. |
| h264-reader 0.10 (dholroyd) | MIT/Apache-2.0 | 2026-12 | H.264 NAL/SPS/SEI parsing (also useful for CC). |
| scuffle-h265 0.2 | MIT OR Apache-2.0 | 2025-05 | HEVC SPS parsing. |
| av-format (rust-av) 0.7 | MIT | 2024-11 | Framework, thin container support [A]. |

No Rust AVI, MPEG-PS, OGG-video, FLV or ASF demuxer of note was found [A: not surveyed in depth].

### 3.3 What replacing avformat means for the wrapper
The wrapper's architecture is "one `AVFormatContext` → `FFmpegReader` → per-stream
`MediaSampleProvider` queues of `AVPacket`" [V]. A Rust demuxer in bale_gpu would slot in as:

- **A C ABI `bale_demux_*`** (open over read/seek callbacks, list tracks with codec parameters,
  next packet {track, pts, dts, duration, keyframe, data, side data}, seek(time, flags),
  chapters/attachments). Behind a `BaleDemux.h` seam, like the audio decoders.
- **Keep `AVPacket` as the internal currency**: wrap each Rust packet in an `AVPacket`
  (`av_packet_from_data` or a ref-counted `AVBufferRef` around Rust memory) and synthesise an
  `AVCodecParameters` per track. Then `FFmpegReader` queues, `StreamBuffer`, shadow buffers for
  in-place audio switching (`MediaSampleProvider.cpp:367–417`), decode-ahead, the caption tap, the
  Rust audio decoders, d3d11va and rav1g all keep working unchanged. This is the key design choice:
  it limits the change to `FFmpegMediaSource.cpp` open/probe (~`:160–650`) and `FFmpegReader.cpp`
  read/seek (`:130–330`, `:527–630`) [V line ranges], with the rest untouched. avutil and avcodec
  stay linked.
- **IO**: already WinRT streams, not FFmpeg HTTP [V]. The Rust demuxer can read from the same
  `IStream`/`IInputStream` via callbacks, or — better — directly from bale-core's Rust range reader
  so bytes never cross into C++ [A: requires bale-core and bale-gpu to share a reader; today they
  are separate DLLs].
- **Seeking**: must reproduce `av_seek_frame(BACKWARD)` semantics (keyframe at or before target)
  that normal/fast seek, the seek watchdog and the console-measured seek accuracy depend on
  (player-plan.md:252–268). MKV via cues; MP4 via `stss`; fMP4 forward-only stays "remount".
- **Codec parameters for MF media types** (`FFmpegMediaSource.cpp:2704–2790`): profile, level,
  width/height, extradata, colour — must come from the container or from our own SPS parsing
  (§4), since there is no `avformat_find_stream_info` any more.
- **Fallback**: open with Rust; on any error or unsupported container, fall back to avformat
  (opt-in key `bale_demuxer=1`, unset = upstream behaviour, per AGENTS.md).

### 3.4 Size and risks [A]
| Piece | Size | Notes |
|---|---|---|
| ABI + C++ seam + AVPacket/codecpar bridging + fallback | M | One-time. |
| MKV/WebM on `matroska-demuxer` (or fork/vendor it) | M–L | Lacing, cues, HDR elements, block additions, codec private per codec, sparse tracks, broken files. Largest real-world payoff (all direct MKV). |
| MP4/MOV seekable on `re_mp4` or own code on `mp4-atom` | L | Edit lists, `moov`-last over HTTP (range reads), all sample entries Bale maps. Windows' MP4 seek trouble shows accuracy matters. |
| fMP4 forward-only (progressive + HLS fMP4) on `mp4-atom` | M | Simplest MP4 case; good first MP4 target. |
| MPEG-TS for HLS | M–L | Needs parsers (§4). Avoidable if Bale asks Silo for fMP4 HLS only [V: Silo supports fMP4 HLS; A: whether it can be forced for every title]. |
| AVI, MPEG-PS/VOB, OGG, FLV, ASF, 3GP… | XL total | **Leave on FFmpeg.** Rare in libraries, low value per format. |

Main risks: (1) seek accuracy and A/V sync regressions, which were hard-won on this demuxer and are
only testable on the console; (2) malformed-file robustness — FFmpeg's demuxers carry 20 years of
quirks; (3) start-time budget (must stay within Bale's start budget; a Rust demuxer could be
faster, since `find_stream_info` probing goes away); (4) memory — must not buffer clusters/
fragments beyond the existing queue limits (3.3 GB app budget, packet queues are sized today by
`StreamBuffer`); (5) two demuxers to maintain during the transition.

---

## 4. Other things FFmpeg provides that Bale relies on

| Item | Today [V] | Without avformat/avcodec |
|---|---|---|
| H.264/HEVC parameters (profile, level, size, bit depth, DPB) | `find_stream_info` + codecpar; NAL walking already hand-written in `D3D11DecoderPoolSize.h` | Parse SPS/VPS ourselves: `h264-reader` (MIT/Apache) and `scuffle-h265` (MIT/Apache) [V licences]. S–M. |
| AVCC→Annex B, NAL handling | Hand-written in the sample providers | No change. |
| AAC ADTS / AudioSpecificConfig | FFmpeg's demuxers/parsers; MF needs `MF_MT_USER_DATA` | Container gives ASC in MKV/MP4; ADTS only in TS. S. |
| Frame boundaries in TS | libavformat's parsers (implicit) | Needed only for a Rust TS demuxer (H.264/HEVC AUD/start codes, AC-3/E-AC-3 sync, AAC ADTS). M. |
| Colour metadata, HDR side data | codecpar colour fields, mastering/CLL side data (`VideoFrameProcessor.h:34–81`, `BaleToneMap.h:86–111`, `GpuDecoderSampleProvider.h:512, 1437`) | MKV `Colour` / MP4 `colr`, `mdcv`, `clli` boxes; else HEVC SEI. Must be bridged into codecpar side data. S–M. |
| Dolby Vision config (`dvcC`/`dvvC`, BlockAdditionMapping) | Used for routing decisions (DV7 / P8 handling, player-plan.md:1248–1276) | Must be parsed by the Rust demuxer. S. |
| Opus/Vorbis/ALAC/FLAC headers | Rust decoders already parse FFmpeg-style extradata (`BaleOpus.h`, `BaleVorbis.h`, `BaleAlac.h`) | Same bytes from MKV CodecPrivate / MP4 boxes. S. |
| Skip samples / priming | `AV_PKT_DATA_SKIP_SAMPLES` consumed by Rust decoders (`bale_opus.h:11`, `bale_vorbis.h:18`) | Demuxer must produce it from MKV CodecDelay/DiscardPadding and MP4 edit lists. S–M (easy to get subtly wrong). |
| Chapters, attachments | `ChapterInfo.cpp`, `AttachedFile*.cpp` | Rust MKV demuxer; Bale's chapter UI likely uses server data [A]. |
| CEA-608 extraction | Packet tap only | Unchanged. |
| Logging | `av_log` callback into Bale's log | Rust side logs through bale_gpu's existing log rules. |

---

## 5. Recommended sequence

| # | Step | Size | Notes |
|---|---|---|---|
| 1 | **Finish audio**: make the Rust decoders and `bale_swr` the default; decide DTS. No Rust DTS decoder exists on crates.io (`dca`, `dts-decoder`, `symphonia-codec-dca` all absent) [V]; DTS core is a real project (L), DTS-HD MA lossless larger (XL). Keep FFmpeg's `dca` (LGPL, dynamic) or let Silo transcode DTS to AC-3/E-AC-3 [A: server option]. MP2/LPCM: LPCM is trivial in Rust (S); MP2 via `minimp3`-style code or keep FFmpeg (S). | S (+DTS L) | Lets swresample go. |
| 2 | **Drop avfilter use** in practice: nothing to do at runtime; note it as dead for Bale. Removing it from the native build would require changing the wrapper's link inputs (frozen project files) — don't. | — | |
| 3 | **DVD/VobSub (and DVB) bitmaps in Rust** behind the existing `bale_sub_bitmap_*` sink, or ask Silo for server-extracted windows. | S–M | Removes avcodec subtitle decoding. Still needs demuxer packets. |
| 4 | **Codec-parameter independence**: Rust SPS/VPS/colour/DV-config parsing in bale_gpu, used first as a cross-check against FFmpeg's codecpar (log mismatches on the console). | S–M | De-risks step 5; no behaviour change. |
| 5 | **Rust demuxer ABI + seam + fallback** (`bale_demuxer`, opt-in), AVPacket/codecpar bridging. | M | |
| 6 | **fMP4 forward-only** (progressive remux + HLS fMP4) on `mp4-atom`. Simplest container, no seek. | M | Ask Silo for fMP4 HLS everywhere so TS is not needed. |
| 7 | **MKV/WebM direct play** on `matroska-demuxer` (vendored, extended as needed). | M–L | Biggest share of real libraries; heavy console seek/sync verification. |
| 8 | **MP4/MOV seekable direct play** (`re_mp4` or own on `mp4-atom`). | L | Edit lists, `moov`-last. |
| 8b | **MPEG-TS/M2TS direct play** (`mpeg2ts-reader` or own): a file type Bale reads itself, not a transport. Silo keeps streaming fMP4 only; `.ts`/`.m2ts` originals (Blu-ray, TV recordings) stop needing the server remux once Bale claims them for direct play after console tests. | M | Optional; after 7 and 8. |
| 9 | Software video `swscale` → GPU compute converter in bale_gpu (optional). | S–M | Only matters for the software-codec long tail. |

**Hardest, last (once thought to stay on FFmpeg for good; the goal is now full removal)**
- **Long-tail demuxers** (AVI, MPEG-PS/VOB, MPEG-TS if Silo still sends it, OGG, FLV, ASF, 3GP,
  M2TS): low value per format, high robustness cost.
- **Video decoding through FFmpeg d3d11va and libdav1d**: replacing it means writing D3D11 video
  decode front ends (slice headers, reference management, DXVA picture parameters) per codec —
  no Rust crate does this. If anything replaces it, it is **Media Foundation's hardware decoder
  MFTs** (already used on the "system decoder" route) driven with D3D11 output, not Rust. rav1g
  already covers AV1. Software codecs (MPEG-4 Part 2, VP8, VC-1 software, ProRes…) have no Rust
  decoders worth adopting [A].
- **DTS/DTS-HD** unless the owner funds a Rust decoder or Silo transcodes.
- **libavutil/libavcodec as linked libraries** as long as any of the above remain; with the
  AVPacket-bridge design they stay the wrapper's internal types regardless.

**Where Windows/Media Foundation does the job instead of Rust**
- AAC, MP3, AC-3, E-AC-3 audio (already) [V].
- H.264/HEVC/VP9/VC-1/MPEG-2/VP8 hardware video decode via MF MFTs (already on the system route) [V].
- **Not** demuxing: Windows' MKV/MP4/WebM sources were measured worse or broken on the console [V].
- Text subtitle rendering: Bale already chose its own overlay over TimedText/ImageCue [V].

---

## 6. Owner decisions (2026-12-10)

1. **Goal**: no FFmpeg at all (section 0).
2. **Transport vs file type**: Silo streams HLS and progressive remux as fMP4 only (already true:
   Bale never asks for MPEG-TS). MPEG-TS/M2TS becomes a direct-play file type demuxed locally
   (step 8b), not a transport.
3. **DVD/DVB**: Rust decoders in bale_gpu behind the `bale_sub_bitmap_*` sink, starting with DVD
   (VobSub); A/B in progress. DVB later.
4. **DTS**: deferred. Console probe (2026-12-10): the Xbox has no Media Foundation DTS decoder; its only DTS MFT is the IEC 61937 converter (passthrough packing, not PCM), and DTS-HD MA files don't open in the system source. Without a receiver, DTS needs our own decoder (or FFmpeg's). Candidate for later, with AetherEngine: the `dca` crate in
   harletty/harletty-bridge (core, XXCH, XLL lossless, DTS:X bed). It self-declares as a port of
   FFmpeg's LGPL decoder, so treat it as LGPL-derived (fits AGPL bale_gpu, not the Apache wrapper);
   never use its DTS:X object renderer (objects are passed through or dropped, never processed).
5. **Licences**: Bale is AGPL-3.0-or-later like Silo; bale-gpu and bale-core say AGPL-3.0-only
   (probably to align). Keep preferring permissive crates so a spin-off stays possible.

6. **Rust first** (owner, 2026-12-10): the aim is near 100% Rust. New replacements go to bale_gpu, even
   small ones (PCM moved from a C++ draft to `bale_pcm` for this reason); the wrapper keeps thin glue.
7. **Demuxer rollout** (research in step 5, 2026-12-10): MKV first, own reader in bale_gpu, then MP4/fMP4
   (base: `shiguredo_mp4`, Apache-2.0). Each container runs in **shadow mode first** (`bale_demux=1`:
   parse alongside libavformat on the console and log differences) before it takes over (`=2`).
   Dolby Vision in MKV (BlockAdditionMapping / dvcC) is read from the start, built from the spec and
   tested with remuxed samples. MPEG-TS/M2TS waited on a count of the library's containers (Bale, read-only
   through Silo, 2026-12-10; one per catalog item, the server's best file, 97,853 items): MKV/WebM 91.6%,
   MP4/M4V/MOV 7.1%, AVI 0.9%, TS/M2TS/MTS 0.3% (303), MPEG-PS 26. So MKV then MP4 cover ~98.7%; TS and AVI
   stay on FFmpeg until the rest is done. Fonts and chapters stay with Silo; FFmpeg's guessed video dts is not needed (the
   wrapper reads dts only when a packet has no pts).

## 7. Original open questions (answered above)
1. DTS: keep FFmpeg, have Silo transcode, or fund a Rust decoder?
2. DVD/DVB: Rust decoders in bale_gpu, or server-extracted windows like PGS?
3. Can Bale require fMP4 for every HLS session (so no Rust TS demuxer is ever needed)?
4. Is the target "FFmpeg off the common path" (MKV+MP4 in Rust, long tail on FFmpeg) or "no FFmpeg
   at all"? The second implies dropping long-tail containers/codecs or transcoding them on Silo.
5. Licence note: bale-gpu and bale-core declare `license = "AGPL-3.0-only"` in their Cargo.toml
   [V], while the wrapper is Apache-2.0. Crate choices above are all permissive, which is fine for
   both; just confirm that is the intended split.
