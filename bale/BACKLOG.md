# Fork backlog

What is open, waiting or parked for this fork, and what was done recently. Keep it current: add an
item when work is proposed, move it when its state changes, and drop "Done" entries once they are
older than a few releases (the commits and `README.md` keep the details). Every design item is sized
against the console limits in `AGENTS.md` ("Design against the console's limits").

Last updated: 2026-12-08 (wrapper 2.1.0-bale.99).

## Open: fork work

| Item | State | Why / sized against |
|---|---|---|
| rav1g route: avoid the per-frame copy of direct output into the player pool | Idea | One full-frame GPU copy per frame (GPU copies are ~2.4x slower in the idle state). The copy exists because handing decoder images to Media Foundation deadlocked the fixed image pool (bale.45), so any change needs a new design for that. |
| Upstream PR #487: the source holds strong references to itself while playing, and handles the stream source's Closed event (issue #486, teardown crashes) | Wait for upstream to merge | Changes when the source is freed. Bale closes it explicitly, so it matters less here; if the source outlived Bale's close, a 4K decoder pool (~190–480 MiB) would stay allocated against the 3328 MiB app limit. Take it with a console open/close loop. |

## Waiting on others

| Item | Waiting for |
|---|---|
| Audio passthrough plumbing (debug): `bale_audio_out=<id>`, `bale_audio_out_stream=<index>`; audio not exposed to MF; the fork decodes the chosen track on its own feeder thread and writes it with pts to bale_gpu's exclusive WASAPI renderer; flush on seek and stream switch | ABI landed (Bale 9e216fe, `bale_audio_out.h` ABI 1): id 1–65535; write(id, data, bytes, pts_100ns) of whole frames returns 0 = full (retry) or 0xFFFFFFFF = closed (stop and fall back); `bale_audio_out_format(id)` gives the format (TV path: PCM 8 ch 48 kHz, s32 container with 24 valid bits, mask 0x63F, FL FR FC LFE BL BR SL SR, the same order as FFmpeg's 7.1). Build only when the owner asks. |
| rav1g untested paths | Console runs: HDR passthrough (needs an HDR display), 8-bit NV12 direct output (shared UAV NV12 not yet confirmed on the console). Film grain and 4K60 40 Mbps passed on 2026-11-26 (README, rav1g section). |
| Seamless audio-track switch in direct play | Same-format switches are seamless since bale.99 (`bale_audio_switch_feed`, Bale's default since 0.2.1021); different formats run the upstream Media Foundation switch (~1 s, no loop) since bale.100. Open: listening check for gaps/clicks, an Atmos title, and removing the ~1 s for different formats (bale/design-seamless-audio-switch.md, "Still open"). The experiments were removed in bale.101. |

## Parked or on hold (owner decisions)

- **HEVC/H.264 passthrough media-type attributes (sequence header, level, interlace, NALU length):** not needed. The first-10-bit-after-boot slowdown no longer reproduces (likely an OS update), and the 8 vs 21 attributes made no difference (Bale `player-plan.md`, 2026-11-23).
- **Upstream pull requests:** not before Bale is stable, and only with the owner's approval.
  Candidates to offer then: the stream-sized d3d11va pool (4K HEVC 478 → 191 MiB), threaded swscale for formats beyond 4:2:0 8-bit (pairs with upstream PR #485), dithered 8-bit output, dav1d GPU film grain, and a generic processed GPU-frame path (upstream issues #465, #467). Upstream issue #460 (2x speed with the system decoder): check against Bale's passthrough route.
- **D3D12 / SM6 tone map:** parked by the owner (2026-11-18).
- **D3D12 video decoding (FFmpeg d3d12va; upstream PR #484):** parked by the owner for a stable release first (2026-11-25). The console supports it (bale.83 probe: HEVC Main10 4K, H.264, VP9 1080p/4K; feature level 11_0 max, tier 2). Branch `test/d3d12-decode` (484ef35, builds in CI, never run on the console) has `bale_d3d12_decode`: an 11_0 device on Media Foundation's adapter, shared-heap frames opened by D3D11, GPU-only fence sync, then the existing d3d11va route. Expected gains are small: the stage already reads d3d11va frames in place, so no copy is saved there; the A/B would compare decode time, CPU and decoder memory. Next step when resumed: rebase, publish a test package with the owner's OK, console A/B with the key off and on. Pure D3D12 would need Bale's own player instead of `MediaPlayer` (Media Foundation takes D3D11 surfaces only).
- **rav1g pipeline cache (ABI 2, `rav1g_device_create_with_cache`):** on hold; creating the device with the cache removed the GPU device on the console.
- **Caller-supplied duration for forward-only inputs (engine player):** idea, never requested.
- **AC-3 audio encoding for optical / older HDMI ARC soundbars (owner: one of the project's last steps, 2026-11-25):** they take only compressed surround (AC-3/DTS), not multichannel PCM. Needs only FFmpeg's AC-3 encoder (`--enable-encoder=ac3`, LGPL; native builds keep `--disable-encoders` today), so a change to Bale's native build flags with the owner's approval, plus an encode step in the audio passthrough feeder. Small binary, little CPU (sized against the 4 shared cores).
- **Interlaced video through the stage (HDR, or larger than the display):** untested. Without the stage, 1080i H.264 and MPEG-2 are deinterlaced by Media Foundation on all three routes (Bale console check, 2026-11-23). The stage reads the woven frame, so combing is possible there. Rare; look at it if it shows up.
- **dav1d zero-copy seek out-of-memory (4K AV1 normal seek exhausts the upload pool):** known, unfixed by choice; Bale uses fast seek for AV1 and the dav1d route no longer uses zero-copy.

## Owner to-dos

- Check whether ~115 MB of FFmpeg PDBs ship in Bale's MSIX.

## Done recently

| Release | What |
|---|---|
| bale.83 | D3D12 probe creates its device at feature level 11_0 and hands it to FFmpeg (bale.82's probe failed at FFmpeg's 12_0 device creation) |
| bale.84 | In-band caption packet tap `bale_cc_sink` (H.264/HEVC/MPEG-2 packets to bale_gpu `bale_cc_push`, flush on every stream flush). Console (Bale 0.1.790/791, as Bale reported): worked on the six cea608 clips (H.264 MP4/MKV/TS), `tap on (codec 1 nal_length_size 4)`, packet and flush counts as expected |
| bale.85 | rav1g prewarm timed until its pipeline states exist (`prewarm ready ms=N (device ms=D pipelines=S)`; bale.84 timed only the device creation); rav1g error kind and detail in the `stream failed` line (rav1g's request); rav1g.h/av1_perf.h synced to v0.8.0-alpha.3 |
| bale.86 | rav1g interface version 4 (v0.9.0-alpha.1, pin together): `rav1g_decoder_flush` after the drain on seeks, `bale_rav1g_prewarm_prepare(prepare)`, `Rav1gSettings::stream` at decoder creation, a first stream without prewarm prepares only its states on 4 threads. Console (Bale 0.2.812): every AV1 resume after the sessionless fast seek failed with CORRUPT_FRAME (dav1d fallback); fixed in bale.90 |
| bale.87 | Diagnostics for the bale.86 resume failure, no decoding change: rav1g's log lines (`Bale rav1g log:`), `flushed (status= ms=)`, the first 3 units after a creation or flush (`unit N since create/flush ... key= sequence= config=`), `bale_rav1g_flush=0` A/B, prepare bits on the `active` line. Console run pending in Bale |
| bale.88 | Diagnostics: size and zlib CRC-32 of the first 20 units fed to rav1g after each create or flush (`unit N size= crc32=`), to check whether the bytes after the resume seek match the file. Findings so far: the flush and the reduced prepare are ruled out (same failure with flush=0 and a full prewarm); rav1g decodes the same window cleanly outside Bale |
| bale.89 | A/B `bale_rav1g_round_size=1` (default 0): rav1g decoder created for the frame size rounded up to 128, as rav1g's console test player does (it decodes the failing window cleanly) |
| bale.90 | Fix for the bale.86–89 AV1 resume failure (fork bug, found by rav1g from bale.88's CRC lines): a cancelled sample request disabled the GPU stream and the reader dropped units 4–12 after the seek. Now the stream stays enabled through a cancel (only the feeder stops); any unit still lost resyncs (drain + flush + key frame); CORRUPT_FRAME resyncs instead of failing (4th in a row fails). `bale_rav1g_round_size` retired. Console (Bale 423621b, as Bale reported, 2026-11-29): the 600 s resume plays on rav1g, units 0-19 contiguous after the seek, no resync, no fallback; seek to first samples 567 ms |
| bale.91 | Native FFmpeg 9.1 patch set p2 (`av_bale_heap_bytes`, FFmpeg heap total for Bale's memory split; owner's request 2026-12-01); fork NOTICE at the nupkg root (Bale takes `$(PkgFFmpegInteropX_UWP_Lib)\NOTICE`); getbale repository paths ; native p2 published (run 46621544303) and pinned in Bale with bale.91 (Bale 4e7efa8, CI green) |
| bale.92 | Diagnostics for the audio-track switch pause (Bale, owner report 2026-12-08): `Bale switch:` (switch, first audio/video sample after it) and `Bale seek:` (decision and time of every Starting position). Console (Bale 0.2.1011): mid-play switch = normal seek back to the key frame (2.35 s of decode) plus a second Starting ~1.1 s later; a switch at position 0 before play loops on Starting at 11 ms (621 times in 45 s) |
| bale.93 | `bale_audio_stream=<AVStream index>`: open with the app's chosen audio track as the default, so no switch at open |
| bale.94 | `bale_audio_ordinal=N`: the same choice by the N-th audio stream in container order (Silo knows only ordinals); a chosen stream that doesn't open falls back to the first opened track with a warning |
| bale.95 | `bale_seek_actual_start=1`: a normal seek reports the real start (earliest next packet) to SetActualStartPosition, as MF requires; suspected cause of the second Starting after a switch and the Starting loop at 0 (Bale research 2026-12-08). Console (Bale 0.2.1013): made it worse (MF re-requests the start at the first audio sample, loops at 0 and mid-play); keep off |
| bale.96 | `bale_audio_switch_in_place=1`: inactive audio tracks keep 15 s of packets; an audio switch swaps providers without a reader stop, flush or seek; the Starting before it is deferred, the ones after it answered in place. Console (Bale 0.2.1014): failed; MF requested a sample before the switch, so the deferred seek ran (keyframe restart, shadow flushed), then Startings looped |
| bale.97 | In-place switch announced by the app: C export `bale_audio_switch_next(void* source)` before ApplyStreamSelections; the position-based deferral is gone. Console (Bale 0.2.1015): announce works, shadow buffer good (469 packets), audio restarts at the position but video 0.44 s later; MF restarts at creeping positions on its own (no app seek), Media Engine buffers and normal seeks repeat every 250 ms; playback resumes after a long stall (the owner saw it end; not permanent) |
| bale.98 | Diagnostics: `Bale starting:` per Starting and the next 40 sample hand-offs (`Bale sample: audio|video|other ts|null`), to find the stream Media Engine waits on. Console (Bale 0.2.1017): no starved stream; samples within ms of every Starting; stall 1.3 s (upstream, 3 Startings) vs 2 s (in-place, 6): it is MF's restart |
| bale.99 | `bale_audio_switch_feed(source, ordinal)`: same-format track switch inside the wrapper, no MF switch (MF keeps its stream and decoder); different formats return 1 and go through MF. Console (Bale 0.2.1019, 2× E-AC-3 5.1, as Bale reported): both directions stayed playing, no buffering in 0.5 s samples; owner listening for gaps; no Atmos title with two E-AC-3 tracks tested yet |
| bale.100 | A Media Foundation audio switch runs as upstream at `bale_audio_switch_in_place=1` (a declined feed: in-place answers sounded worse and looped on an AC-3/E-AC-3 switch); the in-place path is now the experimental `=2`; the decline log shows the subtype. Console (Bale 0.2.1020, 6 mid-play switches): same-format feed switches with no buffering; 4 mixed-format switches (E-AC-3/AC-3, 5.1/7.1) ran upstream and settled with at most ~1 s of buffering, no Starting loop; feed switches after two Media Foundation switches (kept shadow) also ran with no buffering |
| bale.101 | Cleanup of the audio switch experiments: removed the bale.97 in-place Media Foundation switch (`bale_audio_switch_in_place=2`, `bale_audio_switch_next`) and the bale.98 hand-off logging; retired `bale_seek_actual_start` and `bale_audio_stream` (accepted, ignored); design note records the outcome |
| bale.102 | Cleanup: retired the dav1d zero-copy route (`bale_zc_*`, needed native p1, dropped in 9.1). `bale_zero_copy` accepted and ignored, `bale_d3d11_upload=6` reads as 0, `bale_film_grain_mode` 1 and 2 keep dav1d's grain; mode 3 and the staged upload unchanged. Also removed rav1g's per-unit CRC logging. Console (Bale 0.2.x, pin f52defbe): dav1d 1080p AV1 grain mode 3 (960/960 grained), software 4K H.264 through the stage, d3d11va 4K HEVC HDR10 tone map, rav1g 4K AV1 HDR10 (61.5/60 fps): 0 missed frames, 0 stalls. Known rare issue: one declined audio switch looped on Startings once on bale.101 (MF re-sent the same Starting every ~100 ms); not reproduced since, a repeated-Starting guard is the fix if it returns. |
| bale.103 | Opt-in `bale_dolby_uniform_type` (1 = AC-3 declared as E-AC-3, 2 = also the largest Dolby channel count), so the feed switch covers AC-3/E-AC-3 and 5.1/7.1 switches on the MediaStreamSource path. From the custom-source test (bale.9003, branch `test/custom-media-source`): in-band E-AC-3 to AC-3 seamless 3/3; any declared change the running decoder does not fit made MF rebuild the pipeline (1.5-2.5 s). Console with `=2`: all 5 mixed Dolby switches (AC-3/E-AC-3, 5.1/7.1) were feed switches, no buffering, no seek; listening and Atmos not yet checked |
| bale.104 | Opt-in `bale_pcm_uniform_type=1`: every decoded audio track as float32 48 kHz 7.1, so the feed switch covers DTS/TrueHD/FLAC/PCM switches; rate conversion sized correctly (upstream never converted rates). Console (bale.9004 test build): decoded-to-decoded switches seamless on the MSS path; on the custom source also Dolby to decoded (in band), only decoded to Dolby restarts. Listening and 44.1 kHz not yet checked |
| bale.105 | `bale_dolby_uniform_type=2` keeps an E-AC-3 JOC (Atmos) track's own channel count instead of the largest Dolby count. Console: JOC detected on 4 tracks, 11 switches as feed switches |
| bale.106 | Opt-in `bale_start_repeat_guard=1`: the third Starting at the same position within 1 s gets a strict start (video from the next keyframe, audio packets before the position dropped), for the declined-switch Starting loop now seen in 4 of 7 AC-3 to E-AC-3 switches on one MKV. `bale_dolby_uniform_type=1` avoids that switch altogether. Console: did not help; strict starts exactly at the position still looped (~200 in 12 s, until the next switch) |
| bale.107 | Retired `bale_start_repeat_guard` (accepted, ignored). Each reader-seek log line now counts the samples handed over since the previous Starting per stream, to find where the restart loop stalls |
| bale.108 | Opt-in `bale_truehd_decoder=1`: TrueHD decoded by bale_gpu's `bale_truehd_*` ABI 1 (Rust `truehd` crate) instead of FFmpeg, FFmpeg-shaped S32 frames so resampler/uniform PCM/feed switch are unchanged; falls back to FFmpeg when the exports are missing or create fails. Console (Bale 0.2.9016.0, bale_gpu ABI 1): both Atmos films, start, seeks, MF and feed switches OK, 0 stalls; lip sync by ear pending |
| bale.109 | Feed switch reads on when the new track's buffer runs out before the old track's last sample (seen FLAC -> TrueHD: `buffered packets=0`, ~1 s gap); the log line adds `reads=`. Console check pending |
| (bale.60 check) | dav1d D3D11 GPU grain (`bale_film_grain_mode=3`) closed: on the console with Bale 0.1.791 and bale.84, 1080p60 10-bit AV1 grain clips: `mode=gpu-d3d11`, 0 missed frames, Device Portal CPU ≈12–14% steady vs ≈30–53% bursty with dav1d grain; GPU vs CPU grain on the same paused frame RMSE 0.73% (each vs grain off 1.24–1.32%), visually identical |
| (Bale 0.2.805) | rav1g is the default AV1 decoder in release builds too (owner decision 2026-11-26; Bale commit 382d095 passes `bale_av1_decoder=1`); verified on the console (`AV1 open used rav1g`). No fork change. |
| bale.82 | Native FFmpeg 9.1 (dav1d 1.5.5, no patches); upstream crash fixes #488/#489; opt-in `bale_d3d12va_probe`. Console regression passed (Bale 0.1.778: rav1g, HEVC 4K HDR/SDR, H.264, VP9, MPEG-2, 5 software routes, seeks, HLS; 0 missed frames). FFmpeg's pools unchanged (HEVC/H.264 20, VP9 12), so the +3 assumption holds |
| Bale (2026-11-22) | Stage fix in bale_gpu: 4K60 AV1 on rav1g 47.1 → 57.6 fps (missed 21.8% → 4.5%), same as without the stage. Owner approved `bale_d3d11va_pool_from_stream` as the HEVC default (debug builds now, release after a long HEVC play). |
| bale.81 | Threaded swscale (sws_scale_frame, up to 4 threads) for software frames beyond 4:2:0 8-bit |
| bale.80 | Software frames through the stage (tone map, downscale, depth, white) on the staged D3D11 upload; console-verified with bale.81 (4K H.264 → 1080p, 25 opens without the leak, 4:2:2 HDR10 tone map) |
| bale.79 | Decoder pool from in-band parameter sets (MKV with a 23-byte hvcC): 4K HEVC 20 → 9 surfaces; console-verified, plus a 30-min HEVC HDR10 soak. Now Bale's release default (8ed6c50) |
| bale.78 | rav1g interface version 3 (v0.8.0-alpha.1): container HDR peaks to the display pass, peak log, fixed-peak/bilinear-chroma A/B keys; console-verified (452-nit film) |
| bale.77 | `bale_tonemap_white_nits` (SDR white, 80–400) for the stage and rav1g's display pass; console-verified on both routes |
| bale.76 | Retired the direct decoder-frame read experiment (`bale_d3d11va_shader_resource` accepted, ignored) |
| bale.75 | Display pass: keep the stage when the device can't create shader-writable display images (never seen on the console) |
| bale.74 | rav1g interface version 2; opt-in rav1g display pass (`bale_rav1g_display`) in place of the stage on the rav1g route. Console: 4K60 AV1 60 Mbps 0% missed (SDR and HDR10; stage 3.4–4.9% / 12–13%), pass 1.0/1.18 ms, images 47.5 vs 237.3 MiB |
| bale.73 | Per-frame `Bale rav1g frame u= pts= ...` line from av1_perf_frame (rav1g v0.6.0-alpha.3, 632 bytes) |
| bale.72 | `bale_rav1g_perf=2`: per-frame stage line (take, submit, release, gpudone; QPC ms; u and pts) |
| bale.71 | Decoder pool: compare with FFmpeg's real pool (parameters + 3); console-verified for VP9 (12 → 11) and H.264 (1080p 20 → 8); every branch logged with a `Bale ` prefix |
| bale.70 | `bale_gpu_output_images` (4–16) and who holds the images at a full-pool wait; console: the waits are pending D3D11 work, Bale keeps 10 |
| bale.69 | Decoder pool from the stream also for H.264 (SPS/VUI or level) and VP9 (8 + 1 + 2) |
| bale.68 | d3d11va decoder pool sized from the HEVC SPS (opt-in); console: 4K HEVC 20 → 8 surfaces (478 → 191 MiB), no misses or errors |
| bale.67 | rav1g image pool takes an image whose D3D11 readers are done (or creates one) instead of the first free one; logs `image release wait` |
| bale.66 | rav1g delivery line: decode-thread waits (output, slot, fb, image), entropy wall, packet read and decode-call gap, for the 4K60 stalls |
| bale.65 | rav1g headers from v0.6.0-alpha.1 (perf record 624 bytes) |
| bale.64 | Shader-readable decoder pools only when bale_gpu reads them in place (bit 64) |
| bale.63 | Probe for shader-readable decoder pools; passed on the console |
| bale.62 | GPU memory ledger (bale_mem_account, categories 16–22) |
| bale.61 | Dithered 8-bit stage output (`bale_tonemap_output_depth=8`) |
| bale.60 | D3D11 GPU film grain for dav1d without zero-copy (`bale_film_grain_mode=3`) |
| bale.59 | Height limit for the software AV1 fallback (`bale_av1_fallback_max_height`) |
| bale.55–58 | rav1g memory logging, player texture cap, 10 output images, header updates |
