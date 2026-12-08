# Seamless audio track switch: design and outcome (2026-12-08)

Goal: switching the audio track during direct play continues video without a visible pause, and
never loops. Owner's request before Bale's first release.

**Outcome (bale.100, Bale's release default since 0.2.1021):** with `bale_audio_switch_in_place=1`,
inactive audio tracks keep 15 s of packets. `bale_audio_switch_feed` switches between tracks with
the same decoded format inside the wrapper, without a Media Foundation switch, and is seamless.
A switch between different formats is declined (return 1). The app then switches through Media
Foundation, which runs as upstream: one restart of about 1 s, no loop. Bale's own record is
`docs/playback/audio-switch.md`.

## What we knew at the start

- **Bale's engine path:** IMFMediaEngine plays the fork's MediaStreamSource. Bale hands its
  `IMFMediaSource` (via `MF_MEDIASOURCE_SERVICE`) to the engine through an
  `IMFMediaEngineExtension`. A track switch is `SetStreamSelection` plus `ApplyStreamSelections`.
- **Sequence** (bale.92, Bale 0.2.1011): Starting(P), SwitchStreamsRequested, Starting(P), and on
  the engine path sometimes a further Starting about 1.1 s later. Every Starting carries a position,
  so it is a seek. The engine path has no `MediaPlaybackSession`, so upstream's session-based
  guards never apply.
- **MF contract:** a seek flushes the pipeline downstream of the source (decoders, renderers)
  whatever the source does. Every first sample must be at or after `SetActualStartPosition`.

## Experiments

| Release | Tried | Console result |
|---|---|---|
| bale.93/94 | Open with the chosen track (`bale_audio_stream` by index, then `bale_audio_ordinal`) | No switch right after open. The ordinal stays; the index key is retired. |
| bale.95 | `bale_seek_actual_start`: report the keyframe as the actual start after a normal seek | MF re-requested the start at the first audio sample's time and looped more. Retired. |
| bale.96 | Guess the Starting before a switch from its position and defer its seek | MF requested a sample before the switch, so the deferred seek ran (Bale 0.2.1014). Removed. |
| bale.97 | The app announces the switch (`bale_audio_switch_next`); the Startings around it are answered without a reader seek; inactive tracks keep 15 s of packets | Paused longer than upstream (~2 s, 6 Startings) and on some switches looped: a normal seek to the same actual start every ~180 ms for over 50 s (Bale 0.2.1015, again on a second film with bale.99). Removed after bale.100. |
| bale.98 | Diagnostics: every sample hand-off after each Starting | The source hands over audio and video within milliseconds of every Starting, with no nulls, on both paths. **The pause is Media Foundation's own restart after `ApplyStreamSelections`**, which no handling of the Startings removes. Logging removed. |
| bale.99 | Feed switch (`bale_audio_switch_feed`): MF keeps its audio stream and decoder; the wrapper feeds it from another track of the same format, right after the last sample handed over | Seamless both ways, no buffering (Bale 0.2.1019, two E-AC-3 5.1 tracks). |
| bale.100 | A declined feed switch goes through MF as plain upstream; the old track stays buffered | Mixed formats converge with at most ~1 s of buffering and no loop; a feed switch after two MF switches uses the kept buffer (Bale 0.2.1020). |

Verified formats (Bale 0.2.1020-0.2.1021): the feed switch between E-AC-3 5.1 tracks and between DTS
5.1 tracks (decoded to float). Declined and switched through MF, each converging: E-AC-3 to AC-3, 5.1
to 7.1, DTS 7.1 (PCM16) to TrueHD 7.1 (PCM32), FLAC.

## Still open

- A listening check for gaps or clicks at a feed switch, and an Atmos title with two E-AC-3 tracks.
- Removing the ~1 s restart for a switch between different formats. Options, in order:
  - **Video replay buffer.** Keep what was handed to MF since the last keyframe and hand it again from
    P after the restart. For compressed video (the system decoder) that is the GOP's packets, a few
    MB; MF's decoder discards frames before P. For FFmpeg-decoded video (d3d11va, rav1g, software) it
    is references to the surfaces MF has not presented yet, capped by a memory budget (4K P010
    ~12 MB a frame). A replayed sample takes a new reference.
  - **Custom IMFMediaSource**, exposed as a C export so the WinRT API stays frozen. It gets the same
    Start calls, and the pipeline still flushes on them. It gives finer control (`MEStreamTick`,
    per-stream events), not a way to avoid the restart.

## Sizing (console limits)

- Audio shadow buffers: ~1 MB per E-AC-3 track for 15 s, a few MB for TrueHD, against the
  3328 MiB app budget. The feed switch itself copies nothing and takes about 1 ms under the
  source lock (Bale calls it off the UI thread).
- A compressed GOP replay would be a few MB, CPU only. A decoded-surface replay would sit in GPU
  memory (DXGI budget ~2.8 GB), capped, holding references and copying nothing (GPU copies are
  2.4x slower when the console is idle).
