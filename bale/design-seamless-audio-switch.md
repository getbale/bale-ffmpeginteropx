# Seamless audio track switch: design (2026-12-08)

Goal: switching the audio track during direct play continues video without a visible pause, and
never loops. Owner's request; worth an experiment before Bale's first release.

## What we know

- **Bale's engine path** (`native/bale-gpu/src/engine.rs`, `engine_session.rs`): IMFMediaEngine plays
  the fork's MediaStreamSource. Bale hands its `IMFMediaSource` (via `MF_MEDIASOURCE_SERVICE`) to the
  engine through an `IMFMediaEngineExtension`. A track switch is `SetStreamSelection` plus
  `ApplyStreamSelections`. Any COM object exposing `IMFMediaSource` would work in the same slot.
- **Sequence** (bale.92 log, Bale 0.2.1011): Starting(P), SwitchStreamsRequested, Starting(P), and on
  the engine path sometimes a further Starting about 1.1 s later. Every Starting carries an explicit
  position, so it is a seek (`IMFMediaSource::Start` with a position). The engine path has no
  `MediaPlaybackSession`, so upstream's session-based guards never apply.
- **Re-requests** (bale.95, Bale 0.2.1013): when the first video sample is a keyframe before the
  audio's first sample, Media Foundation asks for the start again at the first audio sample's time.
  Reporting the keyframe as the actual start made it loop.
- **MF contract** (Bale research note, 2026-12-08): a seek flushes the pipeline downstream of the
  source (decoders, renderers) whatever the source does. `IMFMediaSource::Start` docs: start at the
  keyframe before the target; "the pipeline will discard any decoded samples that are too early".
  MediaStreamSource docs: every first sample must be at or after `SetActualStartPosition`.

## Consequence

A custom `IMFMediaSource` (microsoft/media-foundation `MediaEngineCustomSourceXamlSample`) would get
the same Start(P) calls, and the pipeline would still flush on them. It gives finer control over
events (`MEStreamSeeked`, `MEStreamTick`, `MEUpdatedStream`), not a way to avoid the restart. So the
work is to re-deliver video from P fast after the restart, without a demuxer seek, inside the
current path. A custom source is the fallback only if MediaStreamSource itself turns out to impose
something we can't meet.

## bale.98 finding (2026-12-08)

The source hands over audio and video within milliseconds of every Starting, without nulls, in
both the upstream and the in-place path; the 1.3-2 s stall is Media Foundation's restart itself.
So the fix is to avoid the Media Foundation switch: for a track of the same format the wrapper
feeds the selected audio stream from the other track (`bale_audio_switch_feed`, bale.99), and only
a format change goes through Media Foundation. Stages 2-3 below matter only for that case.

Console result (Bale 0.2.1019, two E-AC-3 5.1 tracks, 2026-12-08): both directions mid-play
stayed `playing` with no buffering. Still open: a listening check for gaps or clicks, an Atmos
title, and switches between different formats.

## Stages

1. **bale.96/97, in-place switch (shipped, opt-in `bale_audio_switch_in_place`).** bale.96 guessed
   the pre-switch Starting from its position and deferred its seek; MF requested a sample first, so
   the seek ran and the test failed (Bale 0.2.1014). bale.97: the app announces the switch with the
   C export `bale_audio_switch_next`. No reader stop,
   flush or seek. Inactive audio tracks keep 15 s of packets. Startings around the switch are
   answered without a seek. Console test pending. It shows whether MF flushes the video it had
   queued: a freeze until video's next sample time means it does.
2. **Video replay buffer (next, if stage 1 shows the flush).** Keep what was already handed to MF so
   it can be handed again from P after the restart.
   - **System-decoder route** (compressed video, Bale's direct play): keep the compressed packets
     delivered since the last keyframe (a GOP, a few MB). After an in-place Starting(P), re-deliver
     from the keyframe at or before P, then continue with the next unread packet. MF's hardware
     decoder decodes the GOP faster than real time and discards frames before P (documented
     pipeline behaviour). The actual start stays P, and audio starts at P from its buffer.
   - **FFmpeg-decoded routes** (d3d11va, rav1g, software): keep references to the last delivered
     output surfaces that MF has not yet presented (bounded by MSS BufferTime: about 0.5–1 s; 1080p
     P010 about 3 MB a frame, 4K about 12 MB, so cap at a memory budget and fall back to the
     stage 1 behaviour above it). Re-deliver those with timestamps at or after P. The texture and
     image pools already hold a sample until MF processes it, so a replayed sample must take a new
     reference, never re-use a released one.
   - Either way, if MF re-requests at the first audio sample's time, answer in place again (stage 1
     already allows up to three).
3. **Custom IMFMediaSource (only if stage 2 can't meet MSS's rules).** Exposed as a plain C export
   (like `bale_rav1g_prewarm`) returning an `IMFMediaSource` for an open FFmpegMediaSource, so the
   frozen WinRT API stays untouched. Bale passes it to its engine extension instead of the MSS. It
   lets the source answer Start with exact per-stream events and send `MEStreamTick` over a gap.

## Sizing (console limits)

- Audio shadow buffers: ~1 MB per EAC3 track for 15 s, a few MB for TrueHD. App limit 3328 MiB.
- Compressed GOP replay: a few MB, CPU only.
- Decoded-surface replay: GPU memory (DXGI budget ~2.8 GB), capped; 4K is the costly case.
- Re-decoding a GOP on a switch is a burst for the hardware decoder, not a steady load. GPU copies
  are 2.4x slower when idle, so the decoded-surface replay holds references and copies nothing.

## Measure before claiming seamless

On the console, for each route, from a mid-play switch:
- the time from the switch to the first new-track audio;
- any video freeze (frame delivery log);
- the number of Startings.
Also check a switch at open (with and without `bale_audio_ordinal`).
