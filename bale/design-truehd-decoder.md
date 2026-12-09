# TrueHD without FFmpeg: the Rust `truehd` crate (trial)

Owner decision 2026-12-09: try the Rust `truehd` crate ([truehdd/truehdd](https://github.com/truehdd/truehdd),
Apache-2.0) as an alternative TrueHD decoder, as a first step away from FFmpeg. It decodes to PCM (and,
later, possibly Atmos objects for object-based audio). It does not replace TrueHD bitstreaming or Atmos
passthrough.

## Linux A/B against FFmpeg (2026-12-09)

`truehdd` 0.7.1 / `truehd` 0.8.1 (latest release; includes the merged speed work truehdd#42 and #44) against
FFmpeg's `truehd` decoder, comparing every sample of every channel (24-bit output).

| Stream | Presentation | Result |
|---|---|---|
| Synthetic 5.1, 48 kHz (Bale fixture `truehd-48k-5.1.thd`) | 5.1 | 6/6 channels bit-exact |
| Synthetic 5.1 timing fixture (`truehd-timing-synthetic.thd`) | 5.1 | 6/6 bit-exact (the crate warns about FIFO/latency limits, output unchanged) |
| Film A, Atmos 7.1, 48 kHz 24-bit, 60 s from mid-film | 7.1 (presentation 2) | 8/8 bit-exact, 2 879 840 frames |
| Film B, Atmos 7.1, 48 kHz 24-bit, 60 s from mid-film | 7.1 (presentation 2) | 8/8 bit-exact, 2 877 320 frames (crate warns about a DRC start-up gain, output unchanged) |

Both films decoded from a mid-stream start, as after a seek. Channel order differs from FFmpeg's and is
a fixed mapping: the crate emits L, R, C, LFE, Ls, Rs, Lb, Rb; FFmpeg's 7.1 is FL, FR, FC, LFE, BL, BR,
SL, SR, so the crate's Ls/Rs are FFmpeg's SL/SR and its Lb/Rb FFmpeg's BL/BR.

Speed, film B (60 s, peak 7.3 Mbit/s), one thread, Intel i7-10610U, `hyperfine` 8 runs, including
writing the output file:

| Decoder | Wall time | × real time | Peak memory |
|---|---|---|---|
| `truehdd`, 7.1 presentation | 1.47 s ± 0.06 | ~41× | 6.4 MiB |
| FFmpeg `truehd`, `-threads 1` | 1.34 s ± 0.13 | ~45× | 77.8 MiB (whole program) |
| `truehdd`, Atmos object presentation (12 elements) | 2.59 s ± 0.06 | ~23× | 7.3 MiB |

So the 7.1 decode costs about 2.5% of one core here, close to FFmpeg. Against the console's limits
(4 shared cores, CPU ~20-25% slower when idle) that is a few percent of one core; to be measured on
the console. Not tested yet: TrueHD without Atmos, 5.1 film tracks and 96 kHz (none in the library so
far), and the decoder on Windows/the console.

## Console (2026-12-09)

Decode benchmark app (Rust UWP, `truehd` 0.8.1, Bale's FFmpeg 9.1, one thread each, 3 runs, median):

| Track | `truehd` crate | FFmpeg |
|---|---|---|
| Film A, Atmos 7.1 | 37x real time, 26.6 ms CPU per audio s | 90x, 11.2 ms |
| Film B, Atmos 7.1 | 34x, 29.2 ms | 69x, 14.3 ms |

Per-channel hashes equal FFmpeg's and the Linux run's, on both films and the 5.1 fixture. The crate
costs about 3% of one console core for 7.1, FFmpeg about 1.3%; neither adds measurable app memory.
Still unmerged speed work: open PRs truehdd#49 (fewer copies and waits) and #50 (AVX2/AVX-512 filters and matrices; the console CPU has AVX2), and 17 commits on the branch LibTrueHD pins.

### Unmerged speed PRs on the console (2026-12-09)

The release against truehdd PR #49 (fewer copies and waits) and PR #50 (#49 plus AVX2/AVX-512 kernels
chosen at run time), same films, all builds linked in one app. Every build gave the same per-channel
hashes as the release (and as FFmpeg for 7.1), for the 7.1 and the Atmos object presentation.

| | 0.8.1 | PR #49 | PR #50 | FFmpeg |
|---|---|---|---|---|
| 7.1, film A / B (x real time) | 37 / 30 | 94 / 75 | 110 / 87 | 72 / 69 |
| 7.1, CPU ms per audio s | 27 / 34 | 10 / 13 | 9 / 12 | 14 / 15 |
| Atmos objects, CPU ms per audio s (12 / 16 elements) | 52 / 67 | 21 / 28 | 17 / 20 | - |

With PR #50 the crate is faster than FFmpeg: about 1% of one console core for 7.1 and 2% for the
object presentation. Until #49/#50 are merged, the integration would pin PR #50's git revision
(`pcrlnd/truehdd` `3e853b1`); it adds `unsafe` intrinsics in `decode.rs`, selected at run time.

## Integration (owner go-ahead 2026-12-09)

- **ABI:** `Source/bale_truehd.h`, `bale_truehd_*` ABI 1 in Bale's `bale_gpu.dll`, built on the `truehd`
  crate pinned to truehdd PR #50 (`pcrlnd/truehdd` `3e853b1`) until it is released. Channel-based
  presentations only (up to 7.1); the Atmos object presentation is left out until the owner decides on
  object-based audio.
- **Output:** interleaved S32 (24 significant bits), in FFmpeg/WAVE channel order with a channel mask.
  It is FFmpeg's truehd output, so the fork's existing resampler and the uniform PCM type
  (`bale_pcm_uniform_type`) apply unchanged.
- **Timing:** one pushed packet, then pull until NEED_INPUT. Blocks carry `skipped_units` (access units
  consumed without output, e.g. before the first major sync after a seek), so the fork places each
  block on the packet's timeline exactly.
- **Fork side:** opt-in `bale_truehd_decoder` (0..1, unset = FFmpeg). A TrueHD stream then gets an
  audio provider that feeds packets to `bale_truehd_*` instead of avcodec and hands the rest of the
  pipeline FFmpeg-shaped frames. When the exports are missing or `create` fails, it logs one line and
  FFmpeg decodes as before.

## Console result (2026-12-09)

Bale 0.2.9016.0 with bale.108, bale_gpu's `bale_truehd` ABI 1 (Bale a25bd930: bit-exact against FFmpeg on
both sample films in its host test) and `bale_pcm_uniform_type=1`, both Atmos films: the "decoded by
bale_gpu" line, start, seeks, AC-3 to and from TrueHD (Media Foundation switch) and TrueHD to and from
DTS and FLAC (feed switch) all worked with no stalls, and the first audio sample after each start matched
the video position. Whole-process CPU 0.145 cores with bale_gpu decoding against 0.189 with FFmpeg (one
reading each). Not yet checked: lip sync by ear, TrueHD without Atmos and 96 kHz.

