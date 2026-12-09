# Custom IMFMediaSource: experiment and handoff record

Branch `test/custom-media-source` (parked test branch, not merged to `main`, never published).
This file is the single handoff record: a successor reads it and `git log`, then continues
from "Next".

## Goal

Find out whether a custom `IMFMediaSource`, handed to Bale's `IMFMediaEngine` in place of
FFmpegInteropX's `MediaStreamSource`, removes the two audio-switch problems of the current path
(see `design-seamless-audio-switch.md`):

- **The pause:** a switch between audio tracks of different decoded formats (E-AC-3 to AC-3, 5.1
  to 7.1) through `ApplyStreamSelections` restarts MF's pipeline, about 1 s of pause.
- **The loop:** rarely, after such a switch, MF re-sends Starting at the same position every
  ~100 ms forever.

The open question this test answers: does the console's `IMFMediaEngine` take an in-band audio
format change (`MEStreamFormatChanged` on the existing audio stream) without a restart?

## Design (as built)

### Files

- `Source/BaleMfSource.h`: header-only (the vcxproj is frozen). `BaleMf::Source`
  (`IMFMediaSource`) and `BaleMf::Stream` (`IMFMediaStream`), adapted from Chromium
  `media/renderers/win/media_foundation_source_wrapper.*` and `media_foundation_stream_wrapper.*`
  (BSD-3, header kept, NOTICE entry). Plain COM, one recursive lock shared by the source and its
  streams, MF event queues, sample delivery as work items on the MF multithreaded queue. It
  knows nothing of FFmpeg.
- `BaleMf::SampleSource`: the only interface between the MF objects and the demuxer, with plain C
  types plus MF COM types, the shape of a later C ABI for a Rust port in Bale:
  `StreamCount`, `Kind(stream)`, `GetMediaType(stream)`, `Duration`, `Seek(position, &actual)`,
  `NextSample(stream, &sample, &feed)` (S_FALSE = end), `SwitchAudio(ordinal, &newType, &feed)`,
  `Close`. "Sample released" needs no call: the IMFSample owns its buffer.
- `Source/FFmpegMediaSource.cpp/.h`: `FFmpegMfSampleSource` (the adapter, holds a reference to the
  FFmpegMediaSource), `FFmpegMediaSource::Mf*` members, and the two C exports. Nothing runs unless
  `bale_mf_source_create` is called.
- `CompressedSampleProvider`: records `LastSampleKeyFrame` (packet key flag) for clean points.
  No other change to any sample provider; the MediaStreamSource path is unchanged.

### C exports

- `int bale_mf_source_create(void* source, void** mfSource)`. `source` = the FFmpegMediaSource's
  default interface (`IInspectable*`), as `bale_audio_switch_feed`. 0 = `*mfSource` is an AddRef'd
  `IMFMediaSource*`; 1 = routes not supported (fall back to today's path); -1 = error.
- `int bale_mf_source_switch_audio(void* mfSource, int ordinal)`. `mfSource` = the pointer the
  create returned. Ordinal as `bale_audio_switch_feed` (every audio stream in container order).
  0 = switched, 1 = not possible, -1 = error.

### Supported routes (else create returns 1)

- Video: the current video stream decodes with `SystemDecoder` and is H.264 or HEVC (the
  compressed and NAL sample providers, with their bitstream conversion).
- Audio: the current audio stream is AC-3 or E-AC-3 passthrough to the system decoder
  (`bale_system_decoder_dolby=1`).
- No enabled subtitle stream. Decoded audio, d3d11va, rav1g and software video return 1.

### Samples and media types

- **Media types:** `MFCreateMediaTypeFromProperties` on the same WinRT `*EncodingProperties` the
  providers give the MediaStreamSource. It converts subtype, sizes, frame rate and every attribute
  in `Properties()` (sequence header, HDR attributes) the same way MediaStreamSource does
  internally, so the two paths get the same types without duplicating the providers' code.
- **Samples:** `MediaSampleProvider::GetNextSample()` as today (bitstream conversion included),
  then one copy of the compressed packet into an `MFCreateMemoryBuffer` IMFSample with time,
  duration, `MFSampleExtension_CleanPoint` (packet key flag) and `MFSampleExtension_Discontinuity`.
  That is the single allowed copy (a few KB-MB per packet, CPU, once). A zero-copy
  `IMFMediaBuffer` over the `NativeBuffer` is possible later if the copy shows in profiles.
- **Queues:** MF keeps only a few `RequestSample` tokens per stream; the source buffers nothing
  itself. The FFmpeg packet queues stay as they are. No thread per sample: one work item per
  stream at a time, which pumps while tokens are queued.

### Source behaviour (adapted from Chromium)

- Presentation descriptor: stream 0 video, stream 1 audio, both selected, `MF_PD_DURATION`.
- `Start`: from Initialized/Stopped, `MENewStream` (first time) or `MEUpdatedStream`, then
  `MESourceStarted` and `MEStreamStarted`. From Started/Paused with a position: a seek,
  `MESourceSeeked` and `MEStreamSeeked`. `VT_EMPTY` continues at the current position without a
  reader seek. The event value (the actual start) is the requested position, as Chromium; the
  video samples from the keyframe before it are decoded and not shown. The keyframe time is
  logged only.
- Before a reader seek every stream's generation is bumped, so a sample being fetched across the
  seek is dropped and the first one after it is kept.
- **MEStreamTick** (Chromium's fix for MF not cancelling an earlier pending seek): at a seek, a
  stream that still has requests outstanding and delivered nothing since its previous start
  queues `MEStreamTick` at that previous start first.
- **Restart-loop guard:** a third and later Start at the same position within 2 s is answered
  with the events but without a reader seek (logged "repeat suppressed"). Risk: video after the
  flush continues without a keyframe until the next one. This is a last resort; the source
  already removes the suspected cause (first sample before the reported actual start), because
  the actual start is always the requested position.
- `Pause` (from Started only), `Stop`, `Shutdown` (shuts down event queues, closes the feed and
  drops the FFmpegMediaSource reference). End of stream per stream, `MEEndOfPresentation` once all
  selected streams ended.

### Audio switch experiment

`bale_mf_source_switch_audio(mfSource, ordinal)` needs `bale_audio_switch_in_place=1` (the
inactive tracks keep 15 s of packets; without it the new track has nothing buffered at the
current position and the call returns 1).

- Target not an AC-3/E-AC-3 passthrough track: 1.
- Same format (subtype, rate, channels, bits): the feed switch of `SwitchAudioFeed`, from right
  after the last sample handed out. Nothing changes on the MF side.
- Different format: the same feed switch, then the new track's media type is set on the audio
  stream's type handler and `MEStreamFormatChanged` (value: the new `IMFMediaType`) is queued
  right before the first sample of the new track. This is the documented way for a media
  source to change a stream's format mid-stream: the stream descriptor's current type changes and
  the stream raises `MEStreamFormatChanged` before the first sample in it. A sample of the old
  track still being fetched at the switch is dropped (feed serial); expect up to one audio frame
  (~32 ms) of gap.
- Logged: the switch result and its time under the lock, "queued MEStreamFormatChanged before
  position=", and "first MEMediaSample after the audio switch ... ms=". If MF restarts anyway, the
  log shows new Start/Seek requests right after.

### Logging

Prefix `Bale MF source:`, fixed strings, numbers and HRESULTs: every Start/Pause/Stop/Shutdown
request with its position, the reader seek with requested and keyframe positions, every queued
event with its HRESULT, the first sample after each start and after a switch, the switch result.

## Status

- Done:
  - Keyframe flag, `BaleMfSource.h` + NOTICE, adapter + exports + this record (commits up to
    `59646ac`); log argument fix `cd3b234`.
  - bale.9003 console test (Bale test build 0.2.9003.1, one HEVC 1080p title with E-AC-3 7.1,
    E-AC-3 5.1 x2 and AC-3 5.1): play, 3 seeks, pause/resume and end of stream fine, 0 stalls.
    Same-format switch seamless. E-AC-3 5.1 to AC-3 5.1 in band seamless (3 of 3, first sample
    48-119 ms). AC-3 to E-AC-3 (1 of 1) and every channel-count change (3 of 3): Media
    Foundation stopped and restarted on its own 0.7-1.3 s after `MEStreamFormatChanged`, 1.5-2.5 s
    of buffering. Conclusion: an in-band change works only when the running decoder fits the new
    type (the E-AC-3 decoder decodes AC-3).
  - bale.9004 (this merge of main): two experiments from that result.
    1. Dolby superset type: `bale_dolby_uniform_type=2` (main, bale.103) declares every AC-3/E-AC-3
       track as E-AC-3 with the title's largest Dolby channel count. The descriptor types then
       match, so `bale_mf_source_switch_audio` (and the plain feed switch) switches packets with
       no `MEStreamFormatChanged`; the first new sample is marked discontinuous.
    2. Decoded audio (rollout step 2): `bale_pcm_uniform_type=1` (main) outputs every decoded track
       as float32, 48 kHz, 7.1; with it this source accepts decoded audio tracks
       (`MfAudioRouteSupported`), every PCM sample a clean point. Decoded to decoded is then a feed
       switch; Dolby to decoded still sends `MEStreamFormatChanged` (expected to restart).
- In progress: nothing.
- Next: Bale runs the matrix on bale.9004 (same title with the Dolby key; a DTS/TrueHD title with
  the PCM key). Then decide the next route (d3d11va video) or close the experiment.

## Open questions

- Does the console's `IMFMediaEngine` accept `MEStreamFormatChanged` on audio from a custom
  source (E-AC-3 to AC-3, 5.1 to 7.1), or does it error, restart or ignore it?
- Does the media engine need a different signal, e.g. a new type only on the sample
  (`MFSampleExtension_...`) or `MEStreamFormatChanged` with the descriptor type unchanged? Try
  the variants only if the first fails.
- Restart-loop guard: is the "no reader seek" answer acceptable for video, or should a repeat be
  answered with a seek every time but rate-limited? Only matters if the loop still occurs with
  this source.
- `MFCreateMediaTypeFromProperties` for HEVC/H.264 from the NAL providers: assumed to give the
  same type MediaStreamSource builds; the console run confirms.
- The FFmpegMediaSource's own MediaStreamSource still exists (unused) while the custom source
  plays; harmless, but Bale must keep the FFmpegMediaSource alive and close it after the engine.

## Last CI dry run

- bale.9004 published from `7492b93`, run 48206229140: success. Next test package: 9005. Earlier: 9003 published from
  `ddf711c` (run 48201035032), 9002 dry run 48200282958 on `cd3b234`, 9001 dry run 48199731128.

## Console test plan

### Integration in Bale (call sequence)

1. Open the FFmpegMediaSource as today (with `bale_system_decoder_dolby=1` and
   `bale_audio_switch_in_place=1`).
2. When the debug switch is on: call `bale_mf_source_create(ffmpegMediaSource, &mfSource)`.
   - 0: hand `mfSource` to the `IMFMediaEngineExtension` instead of the MediaStreamSource's
     `MF_MEDIASOURCE_SERVICE` source; keep the FFmpegMediaSource alive.
   - 1 or -1: today's path, unchanged.
3. On an audio track switch with the custom source: `bale_mf_source_switch_audio(mfSource,
   ordinal)`. 0 = done (no `SetStreamSelection`/`ApplyStreamSelections`); 1 or -1 = log and keep
   the current track (the custom source has one audio stream; MF stream switching is not
   supported on it).
4. At the end: the engine shuts the source down; then Release `mfSource` and close the
   FFmpegMediaSource.

Proposed debug switch: `custom_media_source` (debug server setting, default off), logged once per
open with the create result.

### Test

One HEVC + E-AC-3 title with an AC-3 track, a second E-AC-3 track of the same layout, and a 7.1
track (or several titles covering those), each step on the custom source and on today's path:

1. Play 60 s from the start: first frame time, A/V sync, no errors.
2. Seek forward and back (3 times each): time to resume, no loop, `MEStreamTick` lines if any.
3. Pause 10 s and resume (including idle after 10 s).
4. Same-format switch (E-AC-3 to E-AC-3): no pause expected.
5. E-AC-3 to AC-3 switch: does the engine take `MEStreamFormatChanged`? Measure audio gap
   ("first MEMediaSample after the audio switch ms=" plus listening) and whether any
   Start/Seek follows.
6. 5.1 to 7.1 switch: as 5.
7. Play to the end: `MEEndOfStream` on both streams and `MEEndOfPresentation`.

Collect the `Bale MF source:` log lines for each step and compare pause lengths with the
current path's `Bale switch:` lines.
