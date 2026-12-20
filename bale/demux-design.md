# `bale_demux=2`: playing from Bale's Rust demuxer

Status: implemented, opt-in; not run on the console yet (step 5 below). Logs and limits are in
[README.md](README.md), "Playing (bale_demux=2)", next to the shadow modes it builds on. MKV packets and seeks match FFmpeg's
in the shadow run of Bale 5c2ecc92 (17 MKV files, 0 mismatches).

## Scope

- **Matroska/WebM only** (`bale_demux_formats=1`). MPEG-TS stays on libavformat until MKV has shipped.
- Only the seekable `IRandomAccessStream` path. URI and forward-only sources, the frame grabber and external
  subtitle files stay on libavformat.
- libavcodec still decodes. Only libavformat's open, read and seek are replaced.
- No change in the WinRT API, and unset (or 0) stays upstream behaviour.

## Shape

`AVFormatContext` and `AVStream` stay the wrapper's data model: every sample provider takes them, and
rewriting those would touch most upstream files. Two new headers:

- **`BaleDemuxContext.h`** builds an `AVFormatContext` from an open bale_demux handle. `bale_demux=1` builds the
  same context next to libavformat's and compares the two, so the code that will play is what the shadow tests.
- **`BaleDemuxReader.h`** is the packet source: `Read(context, packet)`, `Seek(context, stream, min, ts, max, flags)`.

`FFmpegReader` gets an optional `PacketReader`, the interface `BaleDemuxReader` implements. Its one `av_read_frame` and four seek calls go through
three private functions that use it when set, else libavformat. Nothing else in the reader changes.

### Open

In the seekable path, after `ParseOptions` and before `avformat_open_input`:

1. Probe the first 4096 bytes and open bale_demux on the primary `IStream` (no second view).
2. Build the context.
3. If any step fails, destroy the handle, seek the `IStream` to 0 and continue with `avformat_open_input` as
   today. One fixed log line with a step number and the result code.

`InitFFmpegContext` then skips `avformat_find_stream_info`. The fallback is decided before any provider or
`MediaStreamSource` exists; after that there is no switch back, and a read error ends the stream as it does now.

### The context

Built with `avformat_alloc_context` and `avformat_new_stream`, freed with `avformat_free_context`. It must not
reach `avformat_close_input`, which would close a demuxer that was never opened; `Close` picks by a flag.

| What the wrapper reads | Source |
|---|---|
| `iformat` (dereferenced for `FormatInfo`) | `av_find_input_format("matroska")`, set before the streams |
| `url` | `""`. **Must be non-null**: `FFmpegReader` reads it as "URI source", today always true, which turns off SeekFast's retry and clean-audio re-seek |
| `pb` | null; the reader's EOF check already allows that |
| `start_time`, `duration`, `bit_rate`, `title` | `bale_demux_format` |
| `chapters` | `bale_demux_chapter`, allocated by hand (libavformat's helper is private); an open end is the next start or the duration |
| stream time base, start, duration, disposition, language, title | `bale_demux_track` |
| video `codecpar`, frame rate, SAR, HDR and Dolby Vision side data | `bale_demux_container_video` + `bale_demux_video_params` |
| rotation | display-matrix side data |
| audio `codecpar` | the track's container values, overwritten by what `bale_demux_audio_params` marks valid (question 1) |
| audio `codecpar->format` | derived here from codec, profile and bit depth; see below |
| `extradata` | copied, with `AV_INPUT_BUFFER_PADDING_SIZE` zero bytes after it |
| attachments | `bale_demux_read_attachment` into `extradata`, only with `UseEmbeddedSubtitleFonts` |
| cover art | not read: `attached_pic` stays empty and the thumbnail is null. Bale doesn't use it |
| format tags other than the title | none; `MetadataTags` holds only the title. Bale doesn't call it |

Everything the handle owns (extradata, strings, the Dolby Vision record) is copied: `avformat_free_context`
frees what it finds.

**Sample format.** The wrapper reads it before the decoder has seen a packet: `CreateAudioStream` picks
`request_sample_fmt` from it, and drops the track if it is still `NONE` after `avcodec_open2`. Decoders that set
it only on their first frame would lose their track, so the builder fills it and the shadow compares it.

**When the build fails**, and the file falls back:

- an audio or video codec we can't map (cover art excluded);
- VC-1 or WMV3 video, until its packets match FFmpeg's;
- an audio track with no sample rate or channel count from either source;
- an AAC track where `bale_demux_audio_params` leaves the sample rate unsettled (implicit SBR). FFmpeg learns
  it by decoding, and guessing wrong breaks the declared type. Rare, so falling back beats decoding here;
- a Matroska AAC track without a config: FFmpeg makes one up, the wrapper would take the track for ADTS.

A track with no packet in the probe window keeps its container values, as with FFmpeg, and fails nothing.

### Reading

- `bale_demux` allocates payloads with `av_buffer_alloc`, so `AVPacket.buf` takes the buffer without a copy.
- Before each read, `AVStream.discard` is compared with the last mask and changes go to
  `bale_demux_set_discard`, as the packet shadow does. The providers keep setting `discard` directly.
- Side data: skip samples, plus the mapping shared with the packet shadow (fields 44-46).
- Errors: EOF → `AVERROR_EOF`, `E_DATA`/`E_LIMIT` → `AVERROR_INVALIDDATA`, `E_IO` → `AVERROR(EIO)`, `E_NOMEM` →
  `AVERROR(ENOMEM)`, `E_ABORTED` → `AVERROR_EXIT`. `SkipErrors` applies to bad data as today;
  `EIO` ends reading, as `pb->eof_reached` does with libavformat.

### Seeking

`avformat_seek_file(min, ts, max, flags)` maps straight to `bale_demux_seek`; `av_seek_frame` becomes
`(INT64_MIN, ts, ts)` with BACKWARD. A forward seek with no keyframe at or after `min` fails, like FFmpeg.
`BALE_DEMUX_E_SEEK` (-7) from a seekable source is that plain failure, not a reason to reopen. The handle then
reads on where it was (FFmpeg has already moved), and `FFmpegReader` doesn't flush on a failed seek, so playback
continues.

### Threads, abort and close

- The handle is used only on the open thread, then under `demuxMutex`.
- `BaleDemuxIo.aborted` returns the source's `isShuttingDown`, which is what `interrupt_callback` does today. A
  read already in progress has to return first, also as today.
- `Close`: reader `Stop` and `Flush`, reader and providers released, handle destroyed, context freed, `IStream`
  released. The handle goes before the context because reads look at `AVStream.discard`; destroying it waits for
  a running read, and any read after it fails.

## Console limits it is sized for

- **Memory** (3328 MiB): no AVIO buffer, one 64 KiB header buffer, the Cues index, and the probe window
  (bounded at 5 MB of packets). Packets keep the existing read-ahead limits.
- **CPU and RAM copies** (3.6-4x slower when idle): one copy per payload byte, and none for large payloads.
- **Reads**: no second view, unlike the shadow modes, so no extra range requests.

## Before `=2` is coded: open questions

1. **Audio parameters.** Done: `bale_demux_audio_params` (additive, ABI stays 1; missing export =
   fall back) gives codec, profile, sample rate, channels, channel mask, bit depths, bit rate and frame size with
   a `valid` mask, aiming at FFmpeg 9.1's `codecpar` after `find_stream_info`. The builder uses it from bale.134 on;
   its shadow run is next.
2. **Video parameters from the demuxer.** The codecpar shadow feeds the parser FFmpeg's own container values,
   so `bale_demux_video_params` itself is not yet compared.
3. **Default tracks.** `av_find_best_stream` ranks by disposition, then internal probe counters that a built
   context doesn't have, then bit rate. It may choose another default track; compare its three results.
4. **VFW dts.** The packet shadow skips dts for Matroska video, but for VFW it is the only timestamp. Compare
   dts whenever bale_demux gives one.

## Order of work

1. Packet side data, titles, attachments and rotation in the shadow (in progress).
2. `BaleDemuxContext.h`, compared in `bale_demux=1` (answers 2 and 3); audio parameters once Bale has them.
3. Shadow run over Bale's file spread: 0 unexplained mismatches.
4. `BaleDemuxReader.h` and the open path: `bale_demux=2`.
5. Console A/B against libavformat: open time, memory, seeks, audio switches, ASS with fonts, chapters, a
   truncated file, closing during a slow read.
6. Bale turns it on for MKV; TS follows the same steps.
