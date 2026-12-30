# Bale wrapper build

[`.github/workflows/bale-wrapper.yml`](../.github/workflows/bale-wrapper.yml) builds
`FFmpegInteropX.UWP.Lib` directly from this fork's checked-out commit. No wrapper
patch series is applied. Pushes to `main` and pull requests run only the fast pin,
PowerShell syntax, fixture and source-guard checks on Linux; manual runs also build
and repack the native UWP x64 wrapper on Windows.

The build verifies and repacks the original nuget.org 2.1.0 package. It retains the
winmd, managed projection, XML, targets and x86/ARM64 payloads byte-for-byte. Only
the x64 DLL is replaced, with its PDB, `SOURCES.txt` and the fork's `NOTICE` (package root, since
bale.91; Bale ships it with its licences) added, package version and
content types updated, and the invalidated signature removed. The built and
original winmd public type-name sets must match; this is not a full ABI/member
comparison. Artifacts include the package and SHA256, provenance, comparison
result, build log and corresponding source archive.

## Native FFmpeg

Since bale.82 the wrapper links Bale's native FFmpeg 9.1 (`bale/ffmpeg-native.json`: package
`9.1.0-bale.dav1d.1.5.5`, tag `native-ffmpeg-9.1-dav1d-1.5.5`; NuGet writes 9.1 as 9.1.0, the tag
keeps FFmpeg's name, and the pin check accepts both). It has no FFmpeg patches: Bale's dav1d
user-picture-buffer patch (`p1`, 8.1.2) existed only for the zero-copy route, which Bale no longer
uses. On stock FFmpeg dav1d never asks for the caller's buffers, so from bale.82 a stream with
`bale_zero_copy=1` failed its first frame (`ZeroCopyMissed`) and the app fell back; the route was
retired in bale.102 (see "Retired debug options"). The
build script finds the `avcodec-N.dll` (63 for FFmpeg 9) instead of naming the major. dav1d is 1.5.5:
1.5.4's MSVC atomics shim no longer builds with current MSVC (C7780). FFmpeg 9 removed no API this
fork uses; gains: HEVC tile-parallel software decoding, HEVC hardening, a d3d11va data-race fix, and
autodetected d3d12va hwaccels (see "D3D12 video decode probe").

Since bale.91 the pin is patch set `p2` (`9.1.0-bale.dav1d.1.5.5.p2`, tag
`native-ffmpeg-9.1-dav1d-1.5.5-p2`, Bale `scripts/ffmpeg-native-patches/0002-libavutil-heap-byte-count.patch`):
libavutil exports `uint64_t av_bale_heap_bytes(void)`, the bytes the `av_malloc` family currently
holds (one relaxed atomic add/subtract per allocation and free, sized with `_aligned_msize`), for
Bale's debug memory split. The wrapper doesn't call it; Bale resolves it from `avutil-61.dll`.
Allocation behaviour is unchanged.
Console (Bale fa9cb09, as Bale reported, 2026-12-01): 2.8 MiB of FFmpeg heap during a 1080p
system-decoder play, 67.6 MiB during a 4K Dolby Vision play through d3d11va.

## Local Linux build (compile check)

`bale/scripts/build-wrapper-linux.sh` compiles every `Source/*.cpp` the vcxproj compiles for
Release_UWP x64 with clang-cl and links `FFmpegInteropX.dll` with lld-link, on Linux, with no
Windows, Visual Studio or Wine. It is for checking C++ changes in seconds before a push; GitHub
Actions (`bale-wrapper.yml`, MSVC) stays the only source of published packages, and a Linux DLL is
never shipped or tested on the console in place of a CI build.

```sh
export BWL_TOOLS=/path/on/a/big/disk/bale-wrapper-linux   # tools and pinned inputs, kept
export BWL_OUT=/path/on/a/big/disk/wrapper-linux-out      # build output, disposable
export BWL_XWIN_SYSROOT=/path/to/xwin                     # Windows SDK 10.0.26100 + CRT
export BWL_IMAGE=localhost/uwplb-xwin:latest              # clang-cl, lld-link, llvm-rc
bale/scripts/build-wrapper-linux.sh                       # build (incremental)
bale/scripts/build-wrapper-linux.sh --compile-only        # compile only, no rc/link
bale/scripts/build-wrapper-linux.sh -- Source/VideoFrame.obj   # one file (ninja target)
```

**Prerequisites.** podman, git, curl, jq, unzip, iconv and g++ on the host; an xwin sysroot and a
podman image with clang-cl, lld-link and llvm-rc, as set up for uwp-linux-build (its
`UWPLB_XWIN_SYSROOT` and `UWPLB_XWIN_IMAGE` are used when the `BWL_*` variables aren't set). Tested
with clang 23.1 and an xwin sysroot of SDK 10.0.26100 with CRT 14.44. Other variables:
`BWL_JOBS` (parallel compiles, 4), `BWL_MEM` (container memory limit and `heavy-run` size; 512M per
job plus 1G), `BWL_LAUNCHER` (prefix for the container run, `{mem}` becomes `BWL_MEM`; defaults to
`heavy-run --mem {mem} --` when `heavy-run` exists), `BWL_NINJA` (a host ninja binary; else the
image's own ninja), `BWL_DEBUG_INFO=1` (`/Z7` and a PDB) and `BWL_LTO=1` (ThinLTO). `--clean` deletes
`BWL_OUT` first.

**What it fetches** (once, into `BWL_TOOLS`, each checked by SHA256 or git commit):

- C++/WinRT 2.0.230524.4 (the `packages.config` version) built from source with g++ — cppwinrt
  builds natively on Linux — with microsoft/winmd at the commit its CMakeLists pins.
- Windows SDK 10.0.26100 metadata from `Microsoft.Windows.SDK.Contracts` 10.0.26100.1 (the
  per-contract winmds of the SDK's References folder) for the platform projection.
- The component projection (`module.g.cpp`, `*.g.h`, `*.g.cpp`) from the original 2.1.0 winmd
  (`ffmpeginteropx-wrapper.json` pin): the IDL is frozen, so no MIDL step is needed. The arguments
  are those of `CppWinRT.targets` (`-name FFmpegInteropX -pch pch.h -prefix -opt -overwrite`).
- Native FFmpeg from `ffmpeg-native.json` (the same release and hash as CI).
- The app-container CRT import libraries (`Microsoft.VC.14.44.17.14.CRT.x64.Store.base`, from the
  Visual Studio 17 manifest), so the DLL imports `VCRUNTIME140_APP.dll`/`MSVCP140_APP.dll` like the
  CI build; xwin ships only the desktop ones.

**Flags.** Taken from the CI build's compiler command line (recorded in its PDB) and the vcxproj:
`/W4 /O2 /Oi /Oy- /Gy /GS /EHsc /MD /std:c++20 /bigobj /fp:precise`, `_WINRT_DLL NDEBUG UWP
WINAPI_FAMILY=WINAPI_FAMILY_APP __WRL_NO_DEFAULT_LIB__ _WINDLL _UNICODE UNICODE`, `pch.h` as the
precompiled header; link `/DLL /APPCONTAINER /SUBSYSTEM:CONSOLE /OPT:REF /OPT:ICF` with the `.def`
file, FFmpeg's libs, `shcore runtimeobject mfuuid dxguid WindowsApp`. The source list comes from the
vcxproj's `ClCompile` items at each run.

**Measured** (this machine, clang 23.1, 4 jobs, `hyperfine`): clean build 30.8 s (σ 0.01 s, 2
runs; 20 s of it is `FFmpegMediaSource.cpp`); rebuild after touching one file 1.9 s
(`VideoFrame.cpp`) to 20.2 s (`FFmpegMediaSource.cpp`), 3 runs each; nothing to do 0.9 s. Peak
container memory of a clean build about 0.7 GB.

**Compared with the CI DLL** (bale.129, MSVC 14.52.37025, `/GL`): the same exports
(`DllCanUnloadNow`, `DllGetActivationFactory`, `bale_audio_switch_feed`, `bale_rav1g_prewarm`,
`bale_rav1g_prewarm_prepare`); the same 39 imported DLLs, all of which CI also imports (CI has one
more, `api-ms-win-core-processthreads-l1-1-1.dll`), no clang runtime DLL; AMD64 with the
APPCONTAINER, DYNAMIC_BASE, HIGH_ENTROPY_VA and NX_COMPAT flags. The DLL is 3.2 MB against 2.1 MB
(`.text` 1.5 MB against 0.9 MB; ThinLTO doesn't change that) and has a 9-byte `.tls` section.

**Known differences from the MSVC build**, all inside the output folder; the checkout is never
changed:

- Compiler and STL: clang-cl with the 14.44 CRT/STL headers of the xwin sysroot instead of MSVC
  14.52. The generated code differs; the DLL is a compile and link check, not a release candidate.
- `<cstdlib>` names `getenv` and `system`, which the UCRT declares only for desktop apps. MSVC
  accepts this for `WINAPI_FAMILY_APP`; clang-cl doesn't, so a forced include declares the two as
  the UCRT would.
- Case: Windows ignores the case of `#include` names, Linux doesn't. Includes that differ only in
  case from an existing header (`AVCodecContextHelpers.h`, `<Mfapi.h>`, ...) get a link in the
  output folder.
- `text_encoding_detect.cpp` (upstream) uses `unsigned char(0xFF)`, a functional cast MSVC accepts
  and clang rejects; it is compiled from a copy with `static_cast<unsigned char>(0xFF)`. The script
  stops if the fix no longer applies.
- `FFmpegInteropX.rc` is UTF-16 and the `.def` has a UTF-8 BOM; llvm-rc and lld-link get converted
  copies. `winres.h` (ATL/MFC, not in xwin) is replaced by a two-line header.
- `-mcx16`: MSVC inlines 16-byte compare-exchange on x64 (C++/WinRT's weak references); clang
  otherwise calls a helper that doesn't exist on Windows.
- No `/Zi` PDB by default, no `/GL`, and clang's `/W4` warns about different things than MSVC's.
  At bale.129 it raised (unique sites): 30 `-Wunused-variable` (28 in the generated
  `Windows.Foundation.Collections.h`, 2 in `StringUtils.h`), 19 `-Wnontrivial-memcall` (C++/WinRT
  `base.h`), 9 `-Wsign-compare`, 4 `-Wdelete-non-abstract-non-virtual-dtor` (`AudioFilterFactory`,
  `VideoFilterFactory`), 3 `-Wunused-private-field`, 3 `-Wreorder-ctor`, 3
  `-Wpointer-bool-conversion` (`UncompressedVideoSampleProvider.cpp` tests arrays such as
  `avFrame->data` for null), 2 `-Wswitch`, 3 missing-initializer/braces, 1
  `-Wunused-but-set-variable`, and `-Wmicrosoft-sealed`/`-Wmicrosoft-abstract`.

## Tone map option

`MediaSourceConfig.FFmpegOptions["bale_tonemap"]` accepts decimal strings:
`"0"` = off (default), `"1"` = BT.2390 EETF, `"2"` = Hable. The wrapper consumes
this key; it is never passed to FFmpeg. It applies only when provider selection
chooses `D3D11VideoSampleProvider` and the source is 10-bit with either codecpar
transfer SMPTE 2084 (PQ, tone mapped), or HLG (ARIB STD-B67) or an SDR transfer
(BT.709, SMPTE 170M, BT.2020 10/12-bit) on BT.2020 primaries and the BT.2020
non-constant-luminance matrix (HLG converted to SDR; SDR gets a gamut conversion to
BT.709 only; Windows otherwise shows such video as if
it were BT.709, desaturated). Other providers/formats log one ignored-request
diagnostic and keep upstream behaviour. BT.709 SDR (transfer 1/6/14/15, primaries 1, matrix 1) is
eligible only when `bale_tonemap_output_width/height` asks for a smaller size and
bale_gpu exports `BALE_TONEMAP_SDR709` and `BALE_TONEMAP_OUTPUT_DOWNSCALE`: the stage
then only downscales (no tone curve, no gamut change) and outputs P010. 8-bit sources
are eligible when bale_gpu exports `BALE_TONEMAP_INPUT_NV12` (NV12 decoder slices are
read as 10-bit codes); otherwise 10-bit input is required. Unspecified tags (2) count as BT.709 on this route
(transfer unspecified or 1/6/14/15, primaries and matrix unspecified or 1) for video of
720p and larger, and are sent to bale_gpu as BT.709; other explicit tags (BT.601, a
BT.2020 matrix with BT.709 primaries, mixes) are declined. Unset/zero does not load the tone-map ABI or process frames.

Active output is fixed-size NV12 with BT.709 transfer, primaries and matrix,
limited range (16–235), and no stream/sample HDR mastering or content-light
attributes. The source `HasHdrMetadata` flag is retained; `IsHdrActive` is false.
The shader receives each frame's colour code points, mastering primaries/white
point/luminance (in nits) and content-light metadata. Frame side-data payloads
win over coded stream side data, with size checks before either payload is read.
Both curves use source peak 1000 nits, target white 100 nits, desaturation 0;
these defaults match Silo's `tonemapx bt2390 peak=100` setup.

The optional shader is loaded from the app's packaged `bale_gpu.dll`, tone-map
ABI 1. `Source/bale_tonemap.h` is a verbatim copy of Bale's
`native/bale-gpu/include/bale_tonemap.h` (Bale owns the ABI; copy it again,
unchanged, whenever Bale changes it). `Source/BaleToneMap.h` includes it and
asserts the configuration/frame sizes (40/72 bytes). A self-test mismatch at
create returns `BALE_TONEMAP_E_SELFTEST` (0x8004BA01) and is logged as such. No new native
FFmpeg build is needed. The fork creates an NV12 RTV/SRV output pool; bale_gpu
accepts decoder-bound P010 arrays and copies an input slice internally if needed.

Initialization, including bale_gpu's self-test, waits until the first frame:
MediaStreamSource supplies its renderer device after the stream descriptor is
created. An eligible request always declares SDR, even when ABI loading or
initialization will fail. Missing exports, ABI mismatch, self-test/create/apply
failure, device errors, software fallback, unsupported per-frame colour data,
or a frame-size change latch a fatal error and use the existing one-shot
`MediaStreamSource.NotifyError` path so Bale can replan to server transcode.
No failed or unprocessed frame is delivered as SDR. Fixed `Bale tonemap` logs
report activation once per stream and the first failure with its HRESULT.

The processor runs under FFmpeg's D3D11 device lock followed by the device's
multithread protection; the fork Flushes after processing before releasing
those locks. Pool operations use a separate mutex outside that context lock.
Processed callbacks return the stored texture without reopening a closed MF
surface; weak originating-pool references prevent recycling into a replacement
device pool. Seek flush retains the hardware path's existing return semantics.

Evidence/limits: Xbox Series X P010 HDR10 d3d11va decode was already verified in
real time, but this processing stage, its texture recycling and concurrency are
not console-confirmed. No console testing was performed for these changes.
Runtime shader correctness/performance and compatibility with the final ABI
header still require review and console validation.

### Display-sized output

`bale_tonemap_output_width` / `bale_tonemap_output_height` (decimal, 0 = off) give a
target size for the stage's output. When the visible video is larger and the loaded
bale_gpu exports `BALE_TONEMAP_OUTPUT_DOWNSCALE`, the stage fits the video inside the
target with its aspect kept, at even sizes and at most 4x smaller per axis (e.g.
3840x1600 into 1920x1080 gives 1920x800). bale_gpu then area-downscales in
display-linear light while tone mapping, and the media type reports that size. The
size is fixed when the stream is created. Without the capability the output stays at
the source size, with a warning. Logs: `Bale tonemap downscale WxH -> wxh (target ..)`,
`Bale tonemap active: curve=N wxh from WxH`.

Why: on the Xbox, the presentation path leaks driver state each time Media
Foundation's video processor downscales 4K SDR to a smaller display (the process dies
after ~23 opens, also with Windows' own decoder and no FFmpeg), while 4K HDR
passthrough, 1080p SDR, and 4K SDR converted at native size all survived 40 opens.

### SDR white (brightness)

`bale_tonemap_white_nits` (0–400, default 0 = 100 nits as before; 1–79 act as 80; bale.77) sets the SDR
white the tone map maps to, `BaleToneMapConfig::target_white_nits` for the stage and
`Rav1gDisplay::target_white_nits` for rav1g's display pass, so both give the same picture. The BT.2390
EETF ends at 2.03 times it (203 nits for 100), so a higher value maps more of the source into the
SDR range and makes the tone-mapped picture brighter. Bale exposes it as a setting. The source peak
stays the stage's own choice (Bale picks it per frame from the metadata; rav1g applies the same rule).
Console (Bale 0.1.749, bale.77): `white=200` gave `tone map SDR white=200 nits` both on the HEVC stage
route and on the rav1g display-pass route (`display pass 1920x1080 depth=10`); playback was normal.

### Output depth (dithered 8-bit)

`bale_tonemap_output_depth` (0–10, default 0; bale.61) chooses the stage's output depth:
`8` makes the stage write NV12, ordered-dithered in its own pass, when the loaded bale_gpu exports
`BALE_TONEMAP_OUTPUT_NV12_DITHERED` (32; static 8x8 Bayer, ±1 code, zero mean; `Source/bale_tonemap.h`
copied from Bale 17a07b8). Any other value, or a bale_gpu without the bit, keeps today's choice:
P010 when the stage can write it, else plain NV12. Decided when the stream is created (the
capability needs no device), so the media type is NV12 from the start and keeps the tone-map
mark. It applies wherever the stage runs (D3D11 hardware decode and the rav1g route); the generic
part is `VideoFrameProcessor::DithersOutputFormat` and `SelectOutputFormat`. Log: `Bale tonemap
output format=P010|NV12|NV12 dithered`.

Why: owner's bit-depth rule (2026-11-19), "work at source depth, deliver at display depth". On an
HDMI output below 30 bpp an 8-bit result is shown anyway; dithering it in the stage's pass, from
the stage's full-precision result, avoids the banding of a later plain 10-to-8 step and saves the
P010 bandwidth. Bale sets 8 only for stage mounts on such displays, not for HDR passthrough or AV1.

Console (Series X, 24 bpp SDR display, bale.61, Bale 0.1.700, 2026-11-19): a 4K HDR film tone-mapped
with `8` logged `Bale tonemap output format=NV12 dithered`, an NV12 media type, 24.0 fps and no
dropped frames in three runs; without it, P010 as before. Bale's guard accepted both.

Since bale.147 the stage's output textures also get `D3D11_BIND_UNORDERED_ACCESS` when the loaded
bale_gpu exports `BALE_TONEMAP_OUTPUT_UAV` (128; `Source/bale_tonemap.h` copied from Bale 61a98520): a
compute pass then draws outputs as large as the visible source or half as large (rounded down to
even sizes), 1.5-1.8 instead of 6.0-6.2 ms a 4K HDR frame (Bale, console, 2026-12-24), without the
pixel passes' intermediate (8 bytes a pixel of GPU memory). All three stage output pools ask through
`VideoFrameProcessor::OutputBindFlags`: D3D11 hardware decode and the rav1g route since bale.147, the
software-decoded frames through the stage (`BaleD3D11Upload::CreateProcessedSample`, not its grain and
copy outputs) since bale.148. When such a texture can't be created (`Bale texture pool: output with
bind flags 0x80 refused`, `Bale D3D11 upload: output with bind flags 0x80 refused`), the pool takes
textures without it from then on and the stage uses its pixel passes. The output line adds
`binds=0x80` or `binds=0x0` (`... (software stage)` on the software route). Bit 64
(`INPUT_DECODER_SRV`) is retired in that header and unused here. Console (Bale, bale.147):
hardware-decoded HEVC (4K HDR10 60 fps, HLG, 4K60 SDR, 1080p HDR10, 3840x1606) draws with the compute
pass, no missed frames, pictures as before. The software route is not yet checked on the console.

### Retired debug options

`bale_tonemap_output` (0–15) and `bale_tonemap_format` (0–3) were debug switches used to
find the Xbox presentation leak. They are retired: still accepted with their old ranges
(an unknown `bale_*` key would fail the open, and older Bale builds may still send
them), ignored, and logged once as `Bale option <key> retired; ignored`. The stage now
always outputs P010 when bale_gpu can write it (NV12 only for an older bale_gpu).

The dav1d zero-copy route was retired in bale.102. It decoded libdav1d pictures into bale_gpu
buffers (`bale_zc_*` exports, native patch p1) and wrote them on the GPU into the upload texture;
FFmpeg 9.1 dropped p1 and Bale stopped sending its keys on 2026-11-27. The keys stay accepted with
their old ranges: `bale_zero_copy` (0–1) is ignored and logged as retired; `bale_d3d11_upload=6`
(the shared-UAV pool variant zero-copy used) reads as 0 and is logged as retired, while 1–5 keep
only turning on the upload diagnostics; `bale_film_grain_mode` 1 and 2 (GPU grain on the zero-copy
path) keep dav1d's grain, as they did on any stream that was not zero-copy.

### rav1g delivery diagnostics

Every 240 delivered samples (and at a seek and at stream end) the rav1g route logs
`Bale rav1g: delivery samples=N rate=../s latency avg=.. max=.. ms decode call avg=.. max=.. ms pts step min=.. max=.. ms
backwards=N gaps=N queue max=N`: samples delivered per wall-clock second, decode-to-deliver latency (from feeding a temporal unit to
handing its frame to the player), the timestamp steps between delivered samples (in sample
time, as the player receives them; bale.49 printed stream time-base units by mistake), steps that
went backwards, gaps over 1.5 sample durations, and the deepest ready-frame queue. The first 24
samples after an open or seek are also listed: `first samples pts ms=a,b,c,...`.

Since bale.52 the line goes on with `inflight avg=.. max=N target=N wait avg=.. max=.. ms output
avg=.. max=.. ms pool blocked=N`: temporal units in flight (fed to rav1g and not yet delivered,
counted when a frame is taken for delivery, that frame included) against the feeder's target;
the time the sample thread waited for a decoded frame (0 when one was queued); `OutputFrame` time
(GPU fence wait, copy or stage, release signal and flush); and how often `get_image` had to wait
for a free image in the window. The decode call is timed on the feeder thread. Since bale.66
`decode call ...` is followed by `read avg=.. max=.. ms gap avg=.. max=.. ms`: the packet read
(demux, on the feeder thread) and the time from the end of one decode call to the start of the next
(the read plus any wait for the units in flight to drop below the target; a seek's pause is not
counted). A long gap with a short read means the feeder waited for in-flight units to drain,
while a long read means the input was slow.

Since bale.67 the line also has `image release wait n=N avg=.. max=.. ms`: how often, and how long,
`get_image` waited on the CPU for an image's D3D11 readers (the stage or the player copy) to finish.
On bale.66 rav1g spent 13–19 ms per frame in its output callback on 4K60 AV1 10-bit
(`wait output`, 40/60/100 Mbps; Series X, Bale 0ba928d) with `pool blocked=0`: there was always a
free image, but the pool took the first free one, typically the image the stage had just been given,
and waited for its release fence. Delivery stayed at 44.9–46.4 fps, and more in-flight units
(6) or player textures (32) did not help. The pool now takes a free image whose readers are done,
else creates one while it has room (up to 10, 23.7 MiB each at 4K 10-bit: within the 3328 MiB app
limit), and only then waits, for the image released first. On bale.67 (Bale f71f93a, same clips) that raised delivery to
47.0/50.4/50.2 fps, with the pool full (10 images, peak 4 in use) and `pool blocked=0`, but about 210
of 240 acquires still waited 16–19 ms: every free image still had D3D11 work pending, so the stage's
GPU work runs several frames behind rav1g (GPU ~9.5–10 ms a frame). The remaining limit is GPU time,
not the pool.

Since bale.70: `bale_gpu_output_images` (0–16, default 0 = 10; 1–3 act as 4) sets the output images per
stream (23.7 MiB each at 4K 10-bit: 16 is ~379 MiB, within the 3328 MiB app limit), and the in-flight
target stays below it. The delivery line's `image release wait` part goes on with `full n=N in use
avg=.. free pending avg=.. of C`: of the acquires that found every image either in use or still read
by D3D11 work, how many images were in use (with rav1g, queued for output or being output; Bale's
decode-ahead queue holds player textures, not these images) and how many were free with D3D11 work
still pending, out of C. Mostly "free pending" means the D3D11 side lags (more images let rav1g run
further ahead); mostly "in use" means rav1g and the output queue hold them. Console (Bale 301411f, 4K60 AV1 40 Mbps, 30 s): with 10 images
(decode-ahead 8) 57.1 fps, 114/240 waits at 12.0 ms, at a wait 1.5 in use and 8.5 free pending,
4.8% missed; with 16, 57.6 fps, 96 waits at 9.3 ms, 1.3 in use, 12.4 pending, 4.7% missed (+142 MiB);
decode-ahead 4 instead of 8: 57.8 / 58.0 fps, 4.0 / 4.1% missed. The waits are D3D11 work still
pending, so more images only fill with it; Bale keeps 10. A/B on the 40 Mbps clip (30 s): without the downscale stage (rav1g's 4K
P010 copied straight to the player) delivery was 57.5 fps, `image release wait` 24/240 at ~10 ms,
rav1g's output wait 1.2 ms and 5.0% missed frames; with the stage (4K to 1080p) 47.9 fps, 233/240
at 18.8 ms and 20.6% missed. So bale_gpu's 4K downscale costs ~10 ms of GPU per frame; the fix is in
bale_gpu (Bale).

`bale_gpu_decode_inflight` (1–8, default 4) sets how many temporal units the feeder keeps in
flight; it stays below the stream's output images (8 up to bale.56, where 8 acted as 7).

The output images are created on demand up to 10 per stream (bale.57; 8 before). rav1g holds up to
its pipeline slots + 2 (rav1g main 40e38ec uses 4 slots above 2560x1440, so up to 6); frames in
the ready queue and the one being copied or staged hold the rest, and every image goes back right
after its copy or stage. On 4K with 3 slots, 4 were created and `get_image` never waited (bale.55).
Images not created yet still count against `memory_available` (up to 10 × 23.7 MiB at 4K 10-bit).

`bale_rav1g_perf=2` (bale.72, debug only) adds one line per frame for the stage, host clock in ms
(QPC ticks x 1000 / QPF, the base of rav1g's `complete_ms`): `Bale rav1g stage u=<unit> pts=<100 ns>
mode=stage|display|copy take=.. submit=.. release=.. gpudone=..` (since bale.74 `mode`: the provider's stage, rav1g's display
output copied into the player texture, or direct output copied). `u` is the fork's unit counter (rav1g's `user_data`), `pts`
the sample's timestamp in 100 ns as handed to Media Foundation (Bale keys its renderer log on it); take = the sample thread took the
frame, submit = the stage or copy submitted and flushed, release = the image back in the pool,
gpudone = the image's release fence passed (the D3D11 work on it finished; a thread-pool wait on the
fence). About 60 lines/s at 4K60. Since bale.73 (rav1g v0.6.0-alpha.3 or later) it also logs one line
per rav1g record: `Bale rav1g frame u=<unit> pts=<100 ns, -1 if no longer known> show= sef= intra=
out=<output_path> decode=<cpu FRAME> entropy=<ENTROPY_WALL> waitout=<WAIT_OUTPUT> waitslot=<WAIT_SLOT>
gpu=<gpu_span_ms, -1 without timestamps> gap=<gpu_gap_ms> done=<complete_ms>` (ms; `done` on the same
QPC clock). `u` is av1_perf_frame::user_data, the pts is the fork's for that unit; hidden frames and
show-existing copies have their own records. The callback is process-wide: with several streams on
perf=2 at once, the last one resolves the pts. Use `2` only with a rav1g.dll from v0.6.0-alpha.3 on: an older library's
record ends at 624 bytes, and the frame line reads `user_data` past it (the record carries no size,
so the fork can't tell). `1` reads only fields before 624 and works with either. Console (Bale 1dd031e: bale.73 with rav1g
v0.6.0-alpha.3, 4K60 AV1 60 Mbps, 45 s): 1797 frame and 1797 stage lines, all joinable on pts with
Bale's per-sample `frame:` log.

`bale_rav1g_perf` (0/1, default 0) appends rav1g's own timing run to the delivery line:
` rav1g perf records=N decode thread avg=.. max=.. ms gpu avg=.. max=.. ms shown=N showable=N
sef=N` (rav1g's decode thread from frame setup to submit, `AV1_PERF_CPU_FRAME`; the GPU span of
the frame's command list; records with `show_frame`, `showable_frame` and `is_sef`). Since bale.66 it
ends with ` wait output avg=.. max=.. slot .. fb .. image .. ms entropy wall avg=.. max=.. ms`, the
decode thread's waits per record (`AV1_PERF_CPU_WAIT_OUTPUT`: in the output callback, i.e. a blocked
`get_image`; `WAIT_SLOT`, `WAIT_FB`, `WAIT_IMAGE`) and the tile decode's wall time
(`ENTROPY_WALL`). It installs
the process-wide `rav1g_set_perf_callback` while at least one stream with the key is open (with
several, their frames mix) and removes it when the last one closes; a library without that export
logs `Bale rav1g: perf statistics unavailable` once and the stream plays without it. The record
layout (`Source/av1_perf.h`, rav1g v0.6.0-alpha.1, 624 bytes since bale.65; 616 for v0.4.0-alpha.2
to v0.5.x, bale.58–64; 592 in alpha.1, bale.57 and before) is not covered by rav1g's interface version: copy it again from the rav1g release Bale
ships, and set the key only with a wrapper whose layout matches the shipped `rav1g.dll` (a mismatch
reads the wrong fields). Diagnostic only; production never sets
it.

With the player-side pool (bale.46+), the decoder's fixed pool no longer limits the player's
buffer, so decode-ahead and BufferTime can be set as for dav1d. Mind the memory: each buffered
frame is a player-side texture (1080p P010 ≈ 6 MiB, 4K ≈ 25 MiB).

After each delivery line and at stream end (bale.55) the route also logs where the stream's GPU
memory goes: `Bale rav1g: memory (delivery|destroy) decoder=.. MiB images=N x .. = .. MiB player=N x
.. = .. MiB stream total=.. MiB app=.. MiB`. `decoder` is rav1g's `device_size` (its own buffers,
from `rav1g_decoder_configuration`); `images` the decoder's output images that exist now (the
fixed pool, created on demand); `player` the player-side textures that exist now (bale.56; created so far on bale.55) (direct copies,
or the stage's display-sized output), each the size the player receives; `app` is
`AppMemoryUsage` for the whole process. Not counted: the process-wide rav1g device and its
pipelines (shared by every stream, created by the prewarm) and the stage's internal resources in
`bale_gpu.dll`. Sizes are computed from format and dimensions (NV12 1.5, P010 3 bytes a pixel),
not queried from the driver, so alignment padding is not included.

`bale_gpu_output_textures` (0–64, default 0 = no limit; 1–3 act as 4, bale.56) caps the
player-side textures of a GPU decoder stream. Without it the pool grows to whatever the player and
the decode-ahead queue hold at once: 25 textures with BufferTime 500 ms and 19 with 250 ms on 4K
AV1 → 1080p stage output (bale.55, Series X), 5.9 MiB each. With a limit, a frame that finds all
textures out waits up to 150 ms for the player to return one, then grows the pool anyway and
counts an overrun; textures above the limit are let go when they come back, so the pool shrinks
again after an overrun. The memory line shows `player=` as the textures that exist now and
`(limit=N overruns=N)`. A limit below what the player needs to start (its BufferTime in frames plus
a few for rendering) costs a 150 ms wait per frame while it fills, so keep it above that and check
overruns stay 0.

Console, Series X, 4K AV1 10-bit SDR → 1080p stage, rav1g `slots=3 parse=2 device=501.5 MiB`,
inflight 4 (bale.55/56, 2026-11-18; idle app baseline 228 MiB, 275 MiB after prewarm):

| BufferTime | limit | player textures | stream total | app | fps | start |
|---|---|---|---|---|---|---|
| 500 ms | none | 25 × 5.9 = 148.3 MiB | 744.7 MiB | 1225 MiB | 23.92–24.20 | |
| 250 ms | none | 19 × 5.9 = 112.7 MiB | 709.1 MiB | 1190–1197 MiB | 23.74–24.06 | |
| 500 ms | 16 | 94.9 MiB, 0 overruns | 691.3 MiB | 1179–1205 MiB | 23.69–23.98 | 9.9 s (during prewarm) |
| 250 ms | 12 | 71.2 MiB, 0 overruns | 667.6 MiB | 1157–1182 MiB | 23.92–23.99 | 5.5 s |

No dropped frames in any run. Seeks took 0.8–1.3 s with a limit, and app memory rises about 25 MiB around a seek. Inflight 3 saves one
decoder image (23.7 MiB) at a small cost in steadiness.

`bale_rav1g_parse` (0–8, default 0 = rav1g's choice: 1 frame in parse and 1 parse thread up to
1440p) asks rav1g for N frames in parse and N parse threads. With one frame in parse, rav1g parses
each unit inside the decode call on the feeder thread; the "decode call" timing shows that cost.
rav1g's budget guard may still create fewer.

The feeder's packet reads are interruptible: a disabled stream's packets are dropped by the reader,
so a read for it would otherwise run to the end of the input. The feeder stops a read when it is
paused (seek, Starting, stream switch), stopped, or its stream is disabled (bale.53; on bale.52 a
seek right after another seek could read the rest of the file and stall the seek).

### rav1g prewarm and threading notes

`FFmpegInteropX.dll` exports two plain C functions (no WinRT API change) that create rav1g's
process-wide D3D12 device and start compiling its pipeline states on a background thread with 6
compile threads. Both return at once; the first call of either decides the device: 0 = started,
1 = already started, -1 = could not start a thread (or a bad bit).

- `int bale_rav1g_prewarm(void)`: every state (`RAV1G_PREPARE_ALL`; 96 states, 8.5 s on 4 threads on
  a Series X), for when the title is not known.
- `int bale_rav1g_prewarm_prepare(uint32_t prepare)` (bale.86, rav1g interface version 4): rav1g's
  `RAV1G_PREPARE_*` bits, passed through unchanged: `RAV1G_PREPARE_ONLY` (0x40000000) with the
  title's bit depth (`_BIT_DEPTH_8` 1, `_BIT_DEPTH_10` 2), the display pass of its transfer when the
  pass will run (`_DISPLAY_SDR` 4, `_PQ` 8, `_HLG` 16; none on an HDR display, where it passes
  through), `_FILM_GRAIN` 32 and `_SUPERRES` 64 when its sequence header has them (and
  `_SCALED_REFERENCES` 128). A 10-bit PQ prepare is 56 states in 5.8 s instead of 96 in 7.9 s (rav1g's
  test player, 4 threads). Without `_ONLY` it prepares everything. A stream that needs more compiles
  the rest at its decoder creation, which waits only for those (each decoder passes its key frame
  unit's `Rav1gSettings::stream`).

Logs `Bale rav1g: prewarm started (prepare=0x..)` and `prewarm ready ms=N (device ms=D pipelines=S
prepare=0x..)` (or `prewarm failed (status=..)`): since bale.85, N runs until every prepared state
exists (`rav1g_device_wait_pipelines`), D is the device creation alone and S that call's status (0 =
OK, -1 = the library lacks the export); prepare is the device's (a stream that opened first creates
it with every state). Up to bale.84 the line printed only D (e.g. `ms=24` with rav1g alpha.2), not
the compiles. The adapter is rav1g's choice,
the first hardware adapter (the only one, and Media Foundation's, on Xbox); each stream still
checks it against MF's. Without prewarm, the first stream creates the device when it opens (after
the display pass is decided) with 4 threads and only its own states (bale.86; every state on 2
threads before): `RAV1G_PREPARE_ONLY`, its bit depth, film grain and super-resolution when the
container's sequence header has them, and the display pass of its transfer when the pass was
requested (PQ for transfer 16, HLG for 18, else SDR). Its decoder creation waits for those states
before the first frame anyway (rav1g: ~56 states on 4 threads is ~6 s, 96 on 2 ~15 s). The device
logs `Bale rav1g: device created (threads=N prepare=0x.. ok=N)` once; without it the stream falls
back to dav1d.

`FFmpegMediaSource` members that take the source lock can block while the sample thread waits on
a decoder: `CurrentVideoStream`, `CurrentAudioStream`, `MetadataTags`, `PlaybackItem`,
`GetMediaStreamSource`, `CreateMediaPlaybackItem`, `StartBuffering`, `ExtractThumbnail`, the
filter setters and `Close`. Don't call them on the UI thread during playback.

## Compressed video colour option

`MediaSourceConfig.FFmpegOptions["bale_compressed_color_info"]` accepts decimal
strings: `"0"` = off (default), `"1"` = on. The wrapper consumes the key; it is
never passed to FFmpeg. When enabled, video handed to a Windows system decoder
uses the same codecpar and coded side-data mapping as FFmpeg-decoded video:
primaries, transfer function, YUV matrix, nominal range, MaxCLL/MaxFALL and
mastering display luminance/primaries. HDR primaries, transfer functions and
static metadata follow the same `HdrSupport`/`useHdr` policy as the uncompressed
providers; non-HDR values, matrix and range use the existing mapping regardless
of that policy. Audio is unchanged. Unset/zero leaves compressed media types
unchanged. No new native FFmpeg build is needed.

VP9 needs container colour information because its bitstream does not identify
the PQ transfer function and BT.2020 primaries or carry HDR10 static metadata.
Without these media-type attributes, the system decoder cannot infer that a
VP9 profile 2 stream is HDR10. HEVC also gains the container's static metadata,
in addition to any colour/HDR information carried in-band. The option covers
all compressed video providers, including the H.264/HEVC NAL subclasses.

Debug builds emit one fixed diagnostic per successfully initialized opted-in
system video stream: `Bale compressed colour info: transfer=%d primaries=%d matrix=%d range=%d hdr=%d`.
The colour fields are AV code points; `hdr` is the source's `useHdr` policy flag,
not a claim that HDR metadata was present or that the display activated HDR.

Evidence/limits: the reported Xbox Series X VP9 profile 2 HDR10 media type had
none of these colour/HDR attributes. The available test display is SDR, so the
HDR-TV effect remains unverified. This option stays off by default pending the
owner's HDR-TV test. No console testing was performed for this change. A generic,
default-on form that propagates container colour information while retaining
the HDR policy would be the natural upstream shape, subject to review and testing.

## Fast seek without a playback session

Upstream FastSeek only runs when `FFmpegMediaSource.PlaybackSession` is set to a
`MediaPlayer` session: it uses the session's position to choose the seek direction.
Players without one (e.g. `IMFMediaEngine` in rendering mode, which also ignores
`MF_MEDIA_ENGINE_SEEK_MODE_APPROXIMATE`) therefore always get full seeks, which decode
every frame from the keyframe to the target (for 4K software AV1 that ran the
zero-copy upload out of GPU memory on the console).

`bale_fast_seek_without_session` = `"1"` (default `"0"`) enables FastSeek without a
session, backward-only: buffered and demuxer seeks take the keyframe at or before
the target and report it through the `MediaStreamSource` Starting request
(`SetActualStartPosition`), so the player's clock starts there. Seeks never land
after the target; they land up to one keyframe interval early. The stream-switch
skip heuristic, which needs the session position, is off in this mode. A session,
when set, keeps upstream behaviour. Each such seek logs
`Bale seek: sessionless fast seek target=.. landed=.. ms`.

## Opening a film at its place

`bale_start_ms` (bale.146; 0..999999999, unset or 0 = from the beginning, as upstream) is where the
film opens; `bale_start_from_ms` <= place <= `bale_start_to_ms` is a window of keyframes that will
do instead (unset: the place itself; a window that doesn't hold the place is ignored). The source
makes one fast seek backward-only from the window's end on the video stream
(`FFmpegMediaSource::SeekStartWindow`, the same `SeekFast` as above): a keyframe at or after the
window's start is the start (the keyframe, or the end of the first clean audio sample, as any fast
seek). A keyframe before it means none lies in the window, and it is also the keyframe before the
place: the reader then stands where a normal seek to the place puts it, the start is the place, and
Media Foundation decodes from the keyframe up to it. No second jump. Without video it is a normal
seek to the place. The start goes to Media Foundation with `SetActualStartPosition`.
`bale_start_mode` 0 (default) does it on the first Starting (Media Foundation's own, at 0 or without
a position), so the engine doesn't preroll at 0 first; 1 on the first Starting with a position > 0
(the app sets it as before; the place is that position), for an engine that doesn't take an actual
start far from 0 on its first Starting. Later seeks as before. Log: `Bale start: place=P
window=F..T landed=K start=S keyframe|exact on the first [positioned] Starting ms=..`. Why (Bale,
console, H.264 1080p from a far server, 5 resumed starts each, medians): 1.5 s from the jump to
PLAYING landing exactly, 0.15 s landing on a keyframe (keyframes 0.2-6.9 s before the place). Console
(Bale, bale.146, media engine): mode 0 works; a film resumed at 1210.6 s opened on the keyframe at
1213.4 s (`keyframe on the first Starting`, hr 0), the engine's first position was 1213.41 s, no
extra seek. Mode 1 is not needed (Bale keeps it as a debug path). The engine's clock reads 0 right
after the open and jumps to the reported start with the first picture, so an app that keeps a
mount paused (no picture yet) still has to seek there itself.

## Start stack diagnostics option

`bale_debug_start_stack` = `"N"` (0..64, default `"0"` = off) logs the calling thread's stack for the
first N `MediaStreamSource` Starting events and for every stream switch, as
`Bale stack: starting <n> #<frame> <module>+0x<offset>` (`switch` for a switch). Only a module's file
name is logged, never its path. It shows which Media Foundation component drives a source restart on
the Xbox, where neither symbols nor ETW are available (found while chasing a restart loop after an
audio switch into E-AC-3). Debug only; it costs one stack walk per logged event.

After each logged Starting it also logs the first three audio and video samples handed over
(`Bale trace: start=<n> audio sample <k> ts=<ms> dur=<ms> disc=<0|1> key=<0|1>`, or `null`), with
the caller's stack for the first of each kind (`audio request`, `video request`), and the stack of
every `MediaStreamSource.Paused` event (`paused`). It subscribes to `Paused` only while it is set.

Independent of the key, the first five sample requests for a stream that is not the current output
are logged (`Bale trace: request for a stream that is not current (null returned): ...`): the
wrapper answers them with a null sample, which ends that stream in Media Foundation.

## GPU AV1 decoder option (rav1g)

`MediaSourceConfig.FFmpegOptions["bale_av1_decoder"]` accepts decimal strings: `"0"` =
today's paths (default), `"1"` = decode AV1 with [rav1g](https://github.com/getbale/rav1g)
(AV1 in D3D12 compute shaders) on `GpuDecoderSampleProvider`. The wrapper consumes the key;
it is never passed to FFmpeg. Design and review: [design-rav1g-provider.md](design-rav1g-provider.md).
Frame grabbers never use it. With `"1"`, `bale_d3d11_upload` and `bale_film_grain_mode` do not
apply to the stream (rav1g applies film grain itself).

Code: generic `GpuVideoDecoder.h` (decoder interface), `GpuDecoderImagePool.h` (output
images), `GpuDecoderSampleProvider.h` (the provider); all rav1g glue in `BaleRav1g.h`.
`Source/rav1g.h` is rav1g's `crates/rav1g/include/rav1g.h`, copied verbatim (rav1g
v0.9.0-alpha.1, `b49f151`; interface version 4 since bale.86, version 3 in bale.78–85, version 2 in bale.74–77, version 1 before;
copy it again, unchanged, when rav1g changes it). The loader accepts exactly the header's version, so
bale.86 and later need a rav1g.dll of interface version 4 (v0.9.0-alpha.1 on), bale.78–85 version 3
(v0.8.x), bale.74–77 version 2
(v0.7.x) and wrappers up to bale.73 version 1: a
mismatch logs `Bale rav1g: interface version N, expected M` and the stream falls back to dav1d. Pin
wrapper and DLL together.
`Source/av1_perf.h` is rav1g's `libav1/dx/av1_perf.h` at tag v0.9.0-alpha.3 (`6ab37b0`; the record unchanged since v0.8.0-alpha.1, which later tags only add or remove declarations to, alpha.3 `av1_heap_bytes()`; 640 bytes, with the GPU stage `AV1_PERF_GPU_DISPLAY` and `user_data` at 632, unchanged since v0.7.0-alpha.1; 632 bytes in v0.6.0-alpha.3), copied verbatim
(only for `bale_rav1g_perf`). No new
native FFmpeg build is needed; Bale ships `rav1g.dll` in its package.

**Seeks (bale.86, interface version 4).** A seek or a resume after a cancelled image wait drains
the decoder as before and then calls `rav1g_decoder_flush` (`GpuVideoDecoder::Flush`) with the image
pool refusing waits, before the first unit from the new place: the decoder drops what it still holds
and forgets its reference frames, so it decodes as a decoder started at that key frame. The config
OBUs are not passed again (rav1g keeps the sequence header). Images of dropped frames come back
through `unused`, also on rav1g's completion thread (the pool's Release is thread-safe). A failed
flush logs `Bale rav1g: flush failed (hr=..)`; the next decode then fails the stream.

Diagnostics (bale.87): `Bale rav1g: flushed (status=N ms=X)` after each flush; `bale_rav1g_flush=0`
(A/B, default 1) skips the flush and drains only, as up to bale.85 (`flush skipped`). The first three
units after a creation or flush log `Bale rav1g: unit N since create/flush size=B peek=S key=K
sequence=Q config=C` (rav1g_peek_stream_info of the unit: key frame, own sequence header, and
whether the container's config OBUs go in front). bale.88-101 also logged
the zlib CRC-32 of the first 20 units (`Bale rav1g: unit N size=B crc32=..`), which found the
bale.90 resume bug; removed in bale.102. `bale_rav1g_round_size` (bale.89 only, an A/B that rounded the decoder size up to 128) is retired
in bale.90: accepted and ignored. rav1g's own log lines (`FLUSH`, `SKIPPED`,
`PIPELINE`, `MEMORY`, errors) come through `rav1g_set_log_callback` as `Bale rav1g log: <line>`
(warning level for errors; printable ASCII, 240 characters at most). The `active` line names the
device's prepare bits (`prepare=0x..`), since the device creation and prewarm lines can come
before an app attaches its log capture.

**Lost units and damaged data (bale.90).** A sample request that a cancel ends (a Starting or stop
request while the feeder waits for an image) disables the stream until the next Starting request,
and the reader drops the video packets it reads meanwhile. Up to bale.89 the decoder then went on
with the packets behind the gap unless the image pool had counted a cancel hit: in the 600 s AV1
resume (bale.86–89, rav1g 0.9) nine units after the seek's key frame never reached rav1g, the next
frames decoded against reference slots those units should have refreshed, and the parse failed a
few frames later (`symbol_overread`, CORRUPT_FRAME; rav1g found it from bale.88's CRC lines). Now
a request a cancel ends no longer disables the stream (only the feeder stops until the Starting
request), so its packets keep coming and the decode goes on after the seek without a gap; and
any unit still lost (a packet dropped while disabled, a decode a cancel ended) makes the feeder resync
before its next unit: drain, `rav1g_decoder_flush`, wait for a key frame (`<decoder>: packets dropped
while disabled; resync at the next key frame`, `<decoder>: resync (units lost)`). And a decode that
fails on damaged data (`GpuVideoDecoder::IsStreamDataError`; rav1g: CORRUPT_FRAME) resyncs the same
way instead of failing the stream (`stream data error (hr=.., N in a row) decoder: ..; resync`); the
stream fails only on the fourth in a row with no frame out in between.
Since bale.145, with rav1g 0.9.0-alpha.6 or later (`GpuVideoDecoder::ContinuesAfterStreamDataError`,
read from `rav1g_version`'s text: the interface version did not change), the feeder goes on after
CORRUPT_FRAME without draining, flushing or waiting for a key frame: from that version a frame is
either right or missing, and rav1g's docs say to go on with the next unit. Only the frames that depend
on the damaged one are missing; each such unit no longer counts as in flight. After 60 units in a row
fail with no frame out (the chain is broken up to the next key frame anyway), the feeder resyncs as
before, which counts towards the four. An older `rav1g.dll` keeps the resync at each error; the
resync after a cancel or dropped units is unchanged. Logs: `Bale rav1g: loaded ... (interface 4, goes
on|resync after damage)`, the first error of a run `stream data error (hr=..) decoder: ..; decoding
goes on`, and `damaged units passed over=N` in the provider's `destroyed` line. Why (Bale, console,
alpha.5 and alpha.6, with the resync): a 30 s 1080p60 clip with a key frame every 5.35 s and 5
damaged packets showed 917 of 1,797 frames; each damaged packet froze the picture up to the next key
frame (up to ~4 s there). Console (Bale test package 0.2.9032.311, bale.145, rav1g 0.9.0-alpha.6,
2026-12-23), damaged 1080p60 clips of 1,797 frames, frames shown bale.144 -> bale.145: damaged tiles
917 -> 1,183 (314 units passed over); damaged frames 1,123 -> 1,384 (255); a damaged key frame 1,475
(61; not measured before); three lost packets 1,596 of 1,794 (60 passed over, then the resync waited
for the next key frame; not measured before). All four play to their end with 0 stalls, 0 missed
frames, one or two resyncs, no fallback. Undamaged 4K60 10-bit SDR 40 Mbps and 4K60 HDR10 60 Mbps:
all 1,797 frames, 0 passed over.
Console (bale.90, Bale 423621b, rav1g 0.9.0-alpha.2, 2026-11-29, as Bale reported): the 600 s resume
plays on rav1g; units 0-19 after the seek are contiguous, no resync line, no fallback; 567 ms from
the seek to the first samples (media type set at 396 ms).

**Fallback at open.** `BaleRav1gDecoder::TryOpen` checks: `rav1g.dll` loads
(`LoadPackagedLibrary`, no import library), every export it uses is there,
`rav1g_abi_version()` equals the header's `RAV1G_ABI_VERSION`, the profile is Main (4:2:0 or
monochrome), `rav1g_peek_stream_info` reads the container's sequence header (av1C config
OBUs; without one, the probed pixel format) with depth 8 or 10, and the process device
exists. Any failure logs `Bale rav1g: fallback to dav1d (reason, status=0x..)` and the
stream opens on today's dav1d path with the keys above honoured, unless
`bale_av1_fallback_max_height` (0–8192, default 0 = no limit; bale.59) is set and the
container's height is above it: then the stream is refused (`Bale AV1: refusing video stream
(GPU decoder declined, height N above the fallback limit M)`) and, for the default video stream,
the open fails with `MF_E_UNSUPPORTED_FORMAT`, as the retired zero-copy refusal did, so the app can replan
(Bale: 1080, so a 4K source never lands on the software decoder). A height the container doesn't
give (0) is never refused. The decoder itself is
created on the first temporal unit, after Media Foundation's device is known; a failure
from then on (creation refused, decode or drain status, device removed, fence wait, a
frame the declared type can't carry) latches a fatal stream error, logged once as
`Bale rav1g: stream failed (reason, hr=0x..)` and raised through `NotifyError` (status
`0x80042B2N` = rav1g status N; `E_INVALIDARG` → unsupported media format). Since bale.85 a failed
decode or drain adds ` decoder: <kind>: <detail>`: rav1g's `rav1g_decoder_error` and
`rav1g_decoder_error_detail`, copied right after the failed call (fixed library texts, kept to
printable ASCII and 240 characters; cleared by a successful call).

**Device.** One `Rav1gDevice` per process, created on the first rav1g stream, never reset.
rav1g creates the D3D12 device and queue itself on the first hardware adapter (this DLL has
no `d3d12.lib` import and a UWP app cannot load `d3d12.dll` by name); the stream checks
that Media Foundation's D3D11 device is on the same adapter (LUID) and fails otherwise.
Each decoder's output fence is opened on the D3D11 device (`OpenSharedFence`), again after
a recreate. Settings: `rav1g_settings_default`, the sequence size and depth from
`rav1g_peek_stream_info`, `RAV1G_OUTPUT_SEMI_PLANAR`, `shared_fence`, the output callbacks
and `memory_available` = `AppMemoryUsageLimit − AppMemoryUsage` minus the bytes of output
images not created yet. `low_memory`, slots and threads stay rav1g's (unless
`bale_rav1g_parse`); of the process-global `rav1g_set_*` switches only the perf callback is set,
and only with `bale_rav1g_perf`. The device handle comes from the MSS device manager at the first
Starting request; a lost device fails the stream.

**Flow and threads.** Since bale.52 the provider has its own feeder thread (started at the
first sample request, priority from `bale_decode_thread_priority`): it reads packets
(`GetNextPacket`; `FFmpegReader` serialises reads with the other threads through its demux
lock) and calls `rav1g_decoder_decode` with user data = index into a table of {pts, duration,
generation} while fewer than `bale_gpu_decode_inflight` units are in flight (fed and not yet
delivered). With one frame in parse rav1g parses on that thread, so the next units are parsed
while the GPU decodes earlier ones and the sample thread delivers. rav1g's `frame` callback
(completion thread) only queues the frame. The sample thread (the decode-ahead worker when
`bale_decode_ahead_frames` > 0, as Bale sets for AV1, else the MSS request thread) waits for a
queued frame, has the immediate context wait for its fence (`ID3D11DeviceContext4::Wait`, on
the GPU) under the device's `ID3D10Multithread` protection, then copies it into a player-side
texture or runs the stage. At end of stream the feeder drains rav1g; the sample thread returns
end of stream once the queue is empty. `NEEDS_RECONFIGURE` drains, recreates the decoder and
decodes the unit again (on the feeder). Matroska may leave the sequence header out of blocks:
a decoder created from the container's header gets it in front of its first unit.

Locks: the provider's frame lock guards the frame queue, the timing table and the feeder's
state; it is never held while rav1g is called, and it may be taken before the image pool's lock
(never after). rav1g is never called with the samples lock or the D3D11 multithread lock held.
Order: source lock → decode-ahead lock → frame lock → pool lock. The feeder pauses whenever the
source pauses the decode-ahead worker (after the worker has stopped, since a sample request it
is in may wait for a frame): around seeks, flushes, stream switches, Starting requests and
device checks. A flush, `ResumeAfterCancel` and a stream switch therefore never run beside a
feeder step. Close stops and joins the feeders after the decode-ahead worker and before the
reader stops; the destructor does the same. A disabled stream (end of stream, cancel, switch)
gets no packets, so the feeder idles until it is enabled again.

The decode-ahead worker still wraps this provider when `bale_decode_ahead_frames` > 0: the
feeder supplies the decode parallelism, and the worker turns decoded frames into finished
samples ahead of MF's requests, so the MSS request thread, which holds the source lock (also
for audio requests), seldom waits for the GPU or the fence. Without the key the request thread
waits for frames itself, which also works. Each finished sample holds a player-side texture.

**Images.** 8 per stream, never more: D3D11 textures (`RENDER_TARGET | SHADER_RESOURCE |
UNORDERED_ACCESS`, `MISC_SHARED_NTHANDLE | MISC_SHARED`; without unordered access if the
driver refuses, then rav1g copies) opened in D3D12 once. `get_image` waits for a free
image of the request's size (rounded to even) and format (NV12 for 8-bit, P010 for
10-bit); images of an older size are released as they come back. It returns non-zero only
to cancel (stop, seek) or on failure. Images return on the sample's `Processed` (texture
stored per sample) or, for processed output, right after the stage; the releaser signals a
D3D11 fence that `get_image` waits for before rav1g writes the image again. A flush also
takes back the images of samples MF still holds, as the D3D11 path does.

**Seek, stop.** MSS Starting and Close first cancel waits without taking the source lock:
a `get_image` wait for a free image (since bale.52 the cancel only ends waits; a request that
finds a free image still gets it, so a Starting request no longer fails the unit the feeder is
decoding) and the sample thread's wait for a frame (it checks every 20 ms). Flush (feeder
paused) bumps the generation, drains rav1g (image requests fail meanwhile; drain errors are
part of the seek), returns older frames unsent and skips packets until a key frame; the
decoder is kept. Starting ends the cancel and, if the cancel failed a decode, drains and
waits for a key frame too. Exact (non-fast) seeks deliver frames from the key frame on, as
the other FFmpeg paths do; Bale uses fast seek for AV1.

**Output.** Fixed at stream creation:

| Source | Output | Mark |
|---|---|---|
| SDR, no larger than `bale_tonemap_output_width/height` (or no target) | rav1g's texture: NV12 (8-bit) or P010 (10-bit), visible size rounded to even, source colour attributes | rav1g |
| SDR larger than the target, not BT.2020 (also without `bale_tonemap`) | stage, downscale only, P010 at the display size (as `BaleToneMap::Create` decides) | tone map |
| PQ/HLG/BT.2020 with `bale_tonemap` | stage, tone map (+ downscale), P010 | tone map |
| HDR without `bale_tonemap` | rav1g's P010 with HDR attributes (useHdr policy) and per-sample HDR metadata | rav1g |

The rav1g mark is the media-type attribute `{6d553633-9287-4856-bc9f-0c23af00e184}` =
UINT32 1 (`BaleRav1gDecoder::OutputMark`); stage output carries the tone-map mark. When
the stage declines (no bale_gpu capability, odd size), the stream stays on direct output.
Colour per frame: rav1g's description, the container's where the bitstream has none.

**Logs.** `Bale rav1g: loaded <rav1g_version> (interface 1)`, `Bale rav1g: output WxH
NV12|P010 direct|processed hdr=N`, `Bale rav1g: active WxH bits=N slots=S parse=P threads=T
device=X MiB`, `Bale rav1g: destroyed (frames=.. discarded=.. images created=.. peak in
use=.. blocked=.. output created=..)`, plus the fallback and failure lines above. The
stream reports `DecoderEngine::FFmpegD3D11HardwareDecoder` (no new engine value: the API is
frozen).

Evidence/limits: compiled in CI only; not console-tested. To check on the console: real-time
4K, md5/visual parity with dav1d, pool counters over seeks and stop/start cycles, that
Media Foundation releases enough samples for 8 images (MSS `BufferTime` on this route
should stay below 8 frames), the direct-write path (`OUTPUT ... direct` in rav1g's log) and
both fallbacks.

(That note predates the console runs; Bale's debug builds have used rav1g since.) Console, film
grain and 4K60 (Bale's report, Series X, Bale 0.1.791 / bale.84 / rav1g 0.8.0-alpha.1, 2026-11-26):

- Film grain: on a paused heavy-grain frame (cropped to the picture), rav1g is pixel-identical to
  dav1d with CPU grain and with D3D11 GPU grain (RMSE 0); each differs from grain off by 1.38%.
  rav1g logs no separate grain line.
- 1080p60 10-bit grain clip (SVT-AV1), two runs: 0 missed frames, decode 58.8/60 fps, 0
  discarded, P010 direct output. Device Portal CPU about 5.4% and 4.7% on average, against about
  12–14% (dav1d, D3D11 GPU grain) and 30–53% (dav1d CPU grain); GPU busiest engine 24–35%; rav1g
  device 132.6 MiB.
- 4K60 10-bit at 40 Mbps, output 1080p P010 processed: 0 missed frames, 58.8/60 fps, CPU about
  22%, GPU busiest engine 65–86%, rav1g device 488.5 MiB (slots=4 parse=4 threads=4). Four seeks
  completed (8 frames discarded, starved=48 across them); destroyed cleanly. No fallback, failure,
  device removal, or rav1g warning in the session.

Sized against: the GPU is the limit at 4K60 (65–86% of the busiest engine on a ~1.86 TFLOP/s GPU),
while CPU stays far below the 4 shared cores; the device's 488.5 MiB fits the 3328 MiB per app.

## D3D11 GPU film grain without zero-copy

`bale_film_grain_mode=3` (bale.60) puts AV1 film grain on the GPU for software libdav1d streams,
with Direct3D 11 only: no D3D12, no `bale_d3d11_upload`. Values of the key: 0 = dav1d applies grain
on the CPU (default, upstream); 1 and 2 = dav1d's grain (until bale.102 they were GPU grain on the
retired zero-copy path, and kept dav1d's grain without it); 3 = this path.

Decided before the decoder opens, because dav1d can't start applying grain later. It needs a 4:2:0
8/10-bit input whose output is NV12 (8-bit) or P010 (10-bit), the grain exports of
`bale_gpu.dll`, and a once-per-process probe: a private D3D11 device on the default adapter that
must support NV12/P010 staging textures and pass the grain pass's self-test
(`bale_grain_gpu_create`). Then dav1d exports the grain instead of applying it and the open logs
`Bale film grain: mode=gpu-d3d11`. Anything missing keeps dav1d's own grain for that stream and logs
`Bale film grain: mode=dav1d (reason, hr=0x..)`.

Per frame, swscale converts the picture into a mapped STAGING texture (a ring of three), and
`bale_grain_gpu_apply` draws it with the frame's grain into a pooled render-target texture
(`RENDER_TARGET | SHADER_RESOURCE`, not shared) that goes to Media Foundation; a frame without
grain parameters is copied. The upload device is taken on the first Starting, and
the grain handle is created then, before any decode. From then on a failure (device, staging map,
grain pass) fails the stream (`NotifyError`, the app replans): dav1d no
longer applies the grain itself, so there is no CPU fallback after the open. Logs: `Bale film
grain: D3D11 staged upload active: NV12|P010 WxH`, `... staged frames=N grained=N` every 240 frames,
and the upload timing line with `repack=0` (fill = swscale, gpu = grain or copy).

Measured before this path existed (Series X, 1080p 10-bit AV1 with grain, Bale 0.1.695, 23.97 fps,
no drops): dav1d CPU grain 1.39–1.51 cores, grain off 1.23, D3D12 zero-copy GPU grain 0.95.

Console check (Bale's report, Series X, Bale 0.1.791 / bale.84, 2026-11-26; 1080p60 10-bit AV1
film-grain clips encoded with SVT-AV1, two runs each): `Bale film grain: mode=gpu-d3d11`, 0 missed
frames. Device Portal CPU averaged about 12–14% (steady) with this path against about 30–53%
(bursty) with dav1d's CPU grain. On the same paused frame, GPU and CPU grain differ by RMSE 0.73%,
less than either differs from grain off (1.24–1.32%); visually identical.

## GPU memory ledger

Optional. The wrapper reports its GPU memory to `bale_gpu.dll` when the DLL exports both functions of
ABI 1: `uint32_t bale_mem_abi_version(void)`, which must return 1, and
`void bale_mem_account(uint32_t category, int64_t delta_bytes, int32_t delta_count)`, which must be
thread-safe. As Bale confirmed, bale_gpu's account path is atomics only: no locks and no D3D11 calls.
Bale's `mem` view uses them to show GPU memory per component beside the Xbox graphics total.
Without both exports, or with another version, nothing is reported and nothing else changes. The only log
line is `Bale memory ledger: active` (INFO), once, when the ledger loads. The code is
`Source/BaleMemoryLedger.h`.

Categories (fixed numbers):

- 16 `DecoderFrames`: the d3d11va decoder's texture array, one per decoder pool.
- 17 `ToneMapOutput`: output textures of the tone-map or downscale stage.
- 18 `Dav1dUpload`: the software AV1 upload pool and its STAGING ring.
- 19 `Rav1gOutputImages`: rav1g's output images (its fixed pool).
- 20 `Rav1gPrewarmResident`: the process-wide rav1g device's presence; one count, no bytes, never subtracted.
  The decoders' buffers are not counted here (category 22).
- 21 `OtherTextures`: copy textures of the plain d3d11va path, and output textures of the rav1g path without a stage.
- 22 `Rav1gDecoderBuffers`: the rav1g decoder's own device buffers, `device_size` from its configuration; one
  count per decoder (none when `device_size` is 0). Added when the decoder is created and subtracted when it
  is destroyed, including by the destructor, so a recreate after a reconfigure counts the new size.

Size rule: width x height x bytes per pixel x array slices, with mips ignored (all of these have one). Bytes
per pixel: NV12 1.5, P010 3, R8 1, R8G8 2, R16 2, R16G16B16A16 8, and 4 for every other format (BGRA8, RGBA8
and R10G10B10A2 among them). Driver padding is not counted, so the figure is a little under the driver's
allocation. Category 22 is not a texture: its bytes are rav1g's `device_size`, not this rule.

Ticket: a texture is counted once. The first report attaches a ticket, an `IUnknown` under the private GUID
`BaleMemoryTicketGuid` set with `SetPrivateDataInterface`. The ticket adds its bytes and count when it is made
and subtracts them in its destructor. D3D11 destroys the ticket with the texture, on whichever thread drops the
last reference, so the count falls when the memory goes. Reporting a texture that already has a ticket does
nothing, so callers may report every reuse. If the attach fails, the ticket is released at once, which
subtracts it again. Because `bale_mem_account` can run inside D3D11's release path, it must not call D3D11 or
take a lock that a D3D11 caller can hold.

Evidence/limits: not console-tested. The check for an existing ticket reads the private data's size. If the
console does not report interface data that way, each report replaces the ticket instead: the totals stay
balanced, but each report costs an allocation. To check on the console: the per-category figures return to idle
after stop/start cycles and follow the textures in use. Category 22 falls back to zero when each rav1g stream stops.

## Decoder pool sized from the stream

`bale_d3d11va_pool_from_stream` (0/1, default 0 = FFmpeg's pool; bale.68) sizes the d3d11va
decoder's frame pool from the stream. FFmpeg allocates that pool once, as one texture array that
cannot grow, with 4 surfaces plus 16 for H.264 and HEVC (the most pictures either standard lets a
stream keep): 20 x 23.7 MiB = 478 MiB at 4K 10-bit (ledger 16). An HEVC stream states its decoded
picture buffer in its SPS (`sps_max_dec_pic_buffering_minus1 + 1`, the largest over the
sub-layers); films typically need 5 or 6. With the key, the fork's `get_format`
(`Source/D3D11DecoderPoolSize.h`, generic) reads that from the codec configuration (hvcC or Annex
B), builds the pool itself with `avcodec_get_hw_frames_parameters`, and gives it the buffer plus 3
surfaces (frames FFmpeg holds for output, and the providers' brief use while they copy or process a
frame), never more than FFmpeg's own size. A typical 4K 10-bit film then gets ~9 surfaces
(~213 MiB, ~265 MiB less). Since bale.69 also:
- **H.264:** `max_dec_frame_buffering + 1` from the SPS's VUI bitstream restriction, or without it
  the level's MaxDpbMbs over the picture size (Table A-1, at most 16), never fewer than
  `max_num_ref_frames`; plus 3. Typical 1080p films: 20 → ~8 surfaces (~35 MiB less at 1080p 8-bit).
- **VP9:** its 8 reference slots + the current frame, plus 2 (VP9 never holds frames back for output
  order): 12 → 11, one surface (23.7 MiB at 4K 10-bit) less.
Since bale.79 a stream whose codec configuration has no parameter sets (e.g. a 23-byte hvcC in MKV,
with VPS/SPS/PPS in-band only) is sized from the SPS of its key frames: before each key frame goes to
the decoder the fork walks its NAL units (length-prefixed per hvcC/avcC, or Annex B), and the
get_format that packet triggers uses the result. Bale found this on a library 4K HEVC Main 10 MKV
that kept FFmpeg's 20 surfaces (478 MiB); its in-band SPS gives a buffer of 6, so 9 surfaces. Console (Bale e894ac9, bale.79): that file logged
`9 surfaces 3840x2176 (codec 173, stream buffer 6, FFmpeg's pool 20)`, ledger 9 surfaces / 215.2 MiB,
a seek to 40 min and no missed frames; a 30-minute 4K HEVC HDR10 soak kept 8 surfaces throughout, app
980–1030 MiB, no missed frames or stalls. Bale made the key its release default for hardware HEVC,
H.264 and VP9 (Bale 8ed6c50). This console's H.264 decoder is 1080p only, so 4K H.264 never reaches
d3d11va here. Anything
it still can't read (a parse error, other codecs) keeps FFmpeg's pool. Logs (since bale.71 prefixed `Bale ` and logged for every branch): `Bale D3D11 decoder pool: N
surfaces WxH (codec C, stream buffer B, FFmpeg's pool D)`, or why it kept FFmpeg's pool.

Sized against: the app memory limit (3328 MiB with `hevcPlayback`, 1024 MiB without) and consoles
with less memory than the Series X. Limit: an SPS that arrives later in the stream with a larger
buffer and no format change keeps the smaller pool, and decoding then runs out of surfaces; that's
why it's opt-in. The SPS reader matched FFmpeg's `trace_headers` on x265 test streams (buffer 3 to 7,
with and without temporal sub-layers, hvcC and Annex B) and survives random and truncated input. The
H.264 reader matched it on x264 streams (progressive, interlaced, High 10; buffer 1 to 5; avcC and
Annex B) and on hand-built SPSs without a VUI (level 3.0 interlaced, 4.1 1080p, 5.1 4K), with
scaling lists and with HRD parameters, and survives random and truncated input.

Console (Series X, bale.68, Bale 19e6a77, 2026-11-22; 30 s 4K60 clips, two seeks each, idle state):
4K HEVC HDR10 60 Mbps with the tone map and 4K HEVC SDR 100 Mbps with the downscale each went from
20 surfaces (478 MiB) to 8 (191 MiB), with 0 missed frames, 0 stalls and 0 drops either way; the
ledger matched and there were no decode errors. A VP9 film kept FFmpeg's own VP9 pool of 12 (4 + 8),
as expected since only HEVC is read.

bale.69 and bale.70 never resized VP9: `avcodec_get_hw_frames_parameters` reports 1 work surface plus
the references (9 for VP9, 17 for HEVC and H.264), and FFmpeg's own pool then adds 3 (decode.c, "4 base
work surfaces"). The fork compared its 11 with that 9 and kept FFmpeg's pool, which came out at 12; HEVC
worked only because 8 is below 17. Since bale.71 it compares with FFmpeg's real pool (parameters + 3).
Console (bale.71, Bale b1e4261): a 4K VP9 film logged `Bale D3D11 decoder pool: 11 surfaces 3840x2160
(codec 167, stream buffer 9, FFmpeg's pool 12)`, ledger 11 surfaces (261 MiB), no missed frames. A
1080p H.264 film (forced to d3d11va; by default Bale plays 1080p H.264 with the system decoder) logged
`8 surfaces 1920x1040 (codec 27, stream buffer 5, FFmpeg's pool 20)`, ledger 8 (22.9 MiB instead of
57.1), no missed frames.

## Shader-readable decoder pools (retired experiment)

Retired in bale.76: `bale_d3d11va_shader_resource` is still accepted (0/1) but ignored, and
`Source/BaleD3D11vaShaderResource.h` is gone. The direct read it enabled removed the stage's 23.9 MiB
scratch copy but raised app memory by ~70–90 MiB that nothing reports (likely driver shadow copies of
decoder-layout surfaces), with no change in fps or drops; the owner dropped it (2026-11-23). The
record of what was measured follows.

`bale_d3d11va_shader_resource` (0/1, default 0) asks whether the stage could read d3d11va decoder
frames in place instead of copying them. FFmpeg decodes into one texture array per pool, and
bale_gpu's tone map copies each frame into a scratch texture first, because a shader resource view
of a decoder-bound array is taken to be invalid in D3D11. That copy is one full-frame GPU copy per
frame on the hardware-decode path (about 24 MB at 4K P010, ~0.6 ms at the idle-state GPU copy rate
of ~40 GB/s) plus a ~24 MiB scratch texture. Sized against: the idle state's ~2.4x slower GPU
copies; the GPU's shader cores are otherwise lightly loaded on this path (fixed-function decode).

With `1`, when the hardware device is set up (first Starting, and after a device change) the fork
creates a small two-slice NV12 and P010 array with `DECODER | SHADER_RESOURCE` and the stage's
plane views of slice 1, and logs `Bale d3d11va shader resource probe: NV12 hr=0x.. P010 hr=0x..;
decoder pools get SHADER_RESOURCE|unchanged`. Only if both formats pass does it add
`SHADER_RESOURCE` to the d3d11va device's bind flags, which FFmpeg 8.1 ORs into every decoder pool
made from that device (FFmpeg 9.1 sets the flag on its own, for driver compatibility). bale_gpu
still copies until it accepts decoder-bound sources; the probe answers whether it could, and the
decoder must keep working with the flag.

Console (Series X, bale.63, Bale 0.1.711, 2026-11-21): the probe passed for both formats
(`NV12 hr=0x00000000 P010 hr=0x00000000; decoder pools get SHADER_RESOURCE`), so D3D11 on the Xbox
does create shader views of slices of decoder-bound arrays. A 4K HDR HEVC film on the d3d11va +
tone-map route (dithered NV12, 3840x2160 to 1920x1080) then played 2910 frames at 24.02 fps with
none dropped or corrupted, and 985 more at 23.99 fps after a seek; no errors, no device removal,
memory unchanged (app 1189 MiB; decoder array 20 slices, 478 MiB). Next: bale_gpu reads such
sources directly instead of copying.

Since bale.64 the flag is added only when the loaded bale_gpu exports
`BALE_TONEMAP_INPUT_DECODER_SRV` (64; Bale d68c966, `Source/bale_tonemap.h` copied from it): its
`bale_tonemap_apply` then reads a decoder-array slice in place when the input has `SHADER_RESOURCE`,
and falls back to its copy once if D3D11 refuses the view. Without the bit the key logs `probe:
skipped (bale_gpu reads decoder arrays through a copy)` and changes nothing.

Console A/B (Bale 0.1.712, bale_gpu d68c966 + bale.63, 4K HDR HEVC tone map, two pairs, 45 s in,
2026-11-21): direct reads removed the 23.9 MiB scratch texture, but app memory rose from
1185/1191 to 1255/1247 MiB (memory nobody reports up by ~90 MiB); 24 fps, no drops, seeks fine
either way. The bind flag alone costs nothing (bale.63 with the old, copying bale_gpu: 1189 MiB).
Likely the driver keeps shader-readable copies of decoder surfaces it stores in a decoder-only
layout (~3-4 slices' worth), so the copy may only have moved into the driver. Bale keeps it off by
default until per-stage GPU timing shows a saving.

## rav1g display pass (trial)

`bale_rav1g_display` (0/1, default 0 = the stage, as upstream; Bale sets 1 by default and 0 for the
A/B; bale.74, rav1g interface version 2) lets rav1g write what the
stage would write for an AV1 stream on the rav1g route: the frame fitted into the stage's output size
and tone-mapped (BT.2390, 1000-nit peak, 100-nit white, no desaturation) or gamut-converted to BT.709
SDR, P010 (or NV12, dithered when the stage would dither it), by one compute pass at the end of
rav1g's own command list (`Rav1gSettings::display`). The fork then copies that display-size image
into its player texture instead of running `BaleToneMap::Process`, and the decoder's images are
display-sized (4 x 5.9 MiB at 1080p instead of 4 x 23.7 MiB). It applies only where the stage runs (HDR
on an SDR display, SDR larger than the display) and not for curve 2 (Hable). The container's colour
code points fill what the sequence header leaves unspecified, and its chroma siting what it leaves
unknown. If rav1g can't do the configuration (`RAV1G_STATUS_INCAPABLE`) the decoder is created without
it and the stage processes the frames as before; so it is when the renderer's device can't create the
display-size images with unordered access (checked once before the decoder is created, since bale.75;
logged `display pass not used (no unordered-access images)`); the generic part is
`GpuVideoDecoder::SetDisplayOutput` and `GpuDecodedFrame::displayOutput`. Logs: `Bale rav1g: display
pass requested`, then `display pass WxH depth=D` or `display pass declined (incapable); the stage
processes the frames`. The delivery line's perf part adds `display n= avg= max= ms` (the pass's GPU
time) and the per-frame line `display=`. rav1g measured the pass at 1.0/1.2 ms per 4K frame to 1080p
(SDR/HDR10), 1.1/1.5 to 1440p and 1.5/1.8 at 4K 1:1 on the console, against Bale's stage at up to
~5.6 ms SDR and ~9 ms HDR10. Sized against: GPU time per 4K60 frame (16.7 ms) and the idle state's
slow GPU copies (the fork's copy is of the display-size image only).

Console (Series X, bale.74 with rav1g v0.7.0-alpha.1, Bale 93a7861, 2026-11-23; 4K60 AV1 60 Mbps to a
1080p SDR display): `display pass 1920x1080 depth=10`, no declines. SDR: 0% missed frames with the
display pass against 3.4–4.9% with the stage; HDR10: 0% against 12–13%. The pass took 1.0 ms (SDR) and
1.18 ms (HDR10) of GPU per frame. rav1g's output images: 47.5 MiB (8 at 1080p) against 237.3 MiB at 4K
with the stage.
Design: rav1g `docs/bale-display-pass.md` at v0.7.0-alpha.1.

Since bale.78 (rav1g interface version 3) the fork also passes the container's MaxCLL and mastering
display maximum as `Rav1gDisplay::max_cll_nits` / `mastering_max_nits` (0 unknown; the stream's own
metadata OBUs win), so rav1g tone-maps from the content's peak as Bale's stage does, and logs `Bale
rav1g: display source peak N nits` whenever the peak a frame used changes
(`Rav1gFrame::display_source_peak_nits`). Debug A/B against the stage's `fixedpeak` / `bilinearchroma`:
`bale_rav1g_display_fixed_peak` and `bale_rav1g_display_bilinear_chroma` (0/1, default 0) set rav1g's
process-wide `av1_set_display_fixed_peak` / `av1_set_display_bilinear_chroma` at each decoder
creation (resolved optionally; a library without them ignores the keys). Console (Bale 463cc3e, bale.78 with rav1g
v0.8.0-alpha.1, a 4K AV1 HDR10 film): `display source peak 452 nits` from the container's metadata,
1000 with the fixed-peak switch; display pass 1920x1012 depth=10.

## Software frames through the stage

Since bale.80 software-decoded video (any codec, `UncompressedVideoSampleProvider`) goes through the
same stage as d3d11va frames: `bale_tonemap`, `bale_tonemap_output_width/height` (an SDR source larger
than the target is downscaled without a curve), `bale_tonemap_output_depth` and
`bale_tonemap_white_nits` apply as on the hardware path. It reuses the staged upload of
`bale_film_grain_mode=3`: swscale writes each frame into a mapped STAGING texture (ring of three) of
the stage's input format at the decoded size (NV12 for 8-bit when the stage reads NV12, else P010; so
4:2:2, 4:4:4 and 12-bit sources reach the stage as P010), the upload copies it (or applies the D3D11
grain pass) into a shader-readable texture, and the `VideoFrameProcessor` writes the processed
output, which the stream presents with the fixed BT.709 contract and the tone-map mark, like the D3D11
provider. A device, upload or stage failure fails the stream (`NotifyError`), never an unprocessed
frame; so does a frame whose size differs from the stream's. Not for frame
grabbers. Logs: `Bale software stage: WxH NV12|P010 -> wxh NV12|P010`, `... active`, `... frames=N`
every 240 frames, or `declined` (odd size, or an input the stage can't read). Media Foundation's own
CPU copy of the frame goes away too (swscale writes the GPU staging texture directly).

Why: Bale's software claims (H.264 High10/4:2:2, HEVC RExt, VP9 profiles 1/3 at 1080p; 4K30 H.264
next) must not let Media Foundation scale 4K software frames to a 1080p display (the per-open msvproc
leak) and need the tone map for HDR. Sized against: the ~3-core CPU budget (the frame is touched on
the CPU once, by swscale) and the idle state's GPU copies (one staging-to-texture copy per frame). Not
console-tested yet.

Since bale.81, conversions beyond a 4:2:0 8-bit interleave (4:2:2 and 4:4:4, more than 8 bits, other
formats; in this stage path and in the regular CPU path) use swscale's slice threads
(`Source/ThreadedScaler.h`: `sws_alloc_context`, the `threads` option, up to four, and
`sws_scale_frame` into the caller's planes, the destination taking the source's colour description so
only the format and size change). 8-bit 4:2:0 keeps the single `sws_scale`, a plain interleave. Frame
grabbers keep the old path. Bale measured 4:2:2 10-bit 1080p30 at 1.8–2.1 cores with the single
call; this is for 4K 4:2:2 and 1080p60.

Console (Bale 63349b5, bale.81): the stage ran on 4K H.264 software to 1080p at 1.6/1.9/2.8 cores
(the three bitrates tested), with app memory ~400 MiB lower than with Media Foundation scaling; 25
consecutive 4K opens had no missed frames and no leak; a 4:2:2 HEVC HDR10 software stream was
tone-mapped (P010 to NV12), no missed frames; the hardware and AV1 routes were unchanged. The
threaded swscale left 1080p non-4:2:0 CPU flat to +9% against bale.79 (the threads add work, they
don't remove it; the conversion's wall time per frame is what they shorten, which matters only
where one core can't keep up).

Since bale.140 a seek (`BaleD3D11Upload::Flush`) puts the textures of the samples Media Foundation still
holds back into the upload pool, oldest first (the pool hands out the newest, never shown, first), as the
hardware and GPU decoder providers do; a new output size or format and teardown drop them (`Reset`). Before,
each seek made a new set while MF kept the old one until the source closed: +58 MiB per skip at 4K H.264
to 1080p, 194 -> 2404 MiB after 20 skips at 1080p HEVC 4:2:2 HDR10, then `CreateTexture2D` failed with
E_OUTOFMEMORY. bale.139 capped the free pool at 32, below the 50 textures that HDR clip has in flight,
and still grew ~20 MiB per skip; bale.140 has no cap (a texture is only created when the pool is empty).
Log per seek: `Bale D3D11 upload flush: returned=N pooled=M created=C` (C flat over skips = nothing lost).
Console (Bale 0.2.9032.254, bale.140), 40 skips each: ledger flat at 166 MiB (4K H.264) and 188 MiB
(1080p HEVC HDR10, pooled=50 created=50); 24 skips, 593 screenshots: no mixed or stale picture; 45
openings with 3 skips each: no failure, memory back to the same level after each block of 10.

## D3D12 video decode probe

`bale_d3d12va_probe=1` (default 0) logs, for each hardware-decoded video stream at open, whether the
GPU would decode it through D3D12 video, FFmpeg's `d3d12va` hwaccel (`Source/D3D12VideoDecodeProbe.h`).
Decoding is unchanged: the stream keeps d3d11va. One line:

`Bale d3d12va probe: supported|not supported|no D3D12 profile for this stream (codec C profile P WxH
D-bit): hwaccel=0|1 device=<hr> level=<max feature level> video=<hr> profiles=N check=<hr> flags=F
config=C tier=T ffmpeg=<av error>`

- `hwaccel`: the FFmpeg decoder has a d3d12va hwaccel (native FFmpeg 9.1 builds them for H.264, HEVC,
  VP9, AV1, MPEG-2 and VC-1, autodetected, no configure change).
- `device`: `D3D12CreateDevice` at feature level 11_0 on the default adapter; `level`: the highest
  feature level it reports (0xc000 = 12_0).
- `video`: `ID3D12VideoDevice` query; `profiles`: decode profiles the device reports.
- `check`, `flags`, `config`, `tier`: `D3D12_FEATURE_VIDEO_DECODE_SUPPORT` for the stream's profile,
  NV12/P010 and size (flag 1 = supported).
- `ffmpeg`: `av_hwdevice_ctx_init` of a d3d12va context on that device (0 = FFmpeg accepts it).

The probe creates the device itself: FFmpeg's `av_hwdevice_ctx_create(D3D12VA)` asks for feature
level 12_0 and failed on the console with `AVERROR_UNKNOWN` (bale.82, Bale 0.1.778: HEVC 4K 10-bit,
H.264 1080p and VP9 1080p/4K all `device=-1313558101`), so bale.82's lines only showed that FFmpeg
can't create its own D3D12 device there, not whether the console decodes through D3D12. rav1g creates
its D3D12 device at 11_0 on the console.

The device is created and released inside the probe (one D3D12 device for a few milliseconds per
open; nothing stays allocated). Why: upstream PR #484 adds D3D12 hardware decoding; FFmpeg's D3D12
decoders use one texture per surface instead of a texture array, which could let the stage read
decoder output in place (the array is why the retired direct-read experiment cost ~90 MiB) and size
the pool per surface. Upstream's maintainers don't know whether the Xbox exposes D3D12 video
decoding at all; this answers that before any decode route is written.

Console (bale.83, Bale 0.1.779, Series X): **D3D12 video decoding is available.** HEVC Main10
3840x2160, H.264 High 1920x1080 and VP9 profile 0 at 1920x1080 and 3840x2160 all reported
`supported`: `device=0` (D3D12CreateDevice at 11_0 succeeds), `level=0xB000` (11_0 is the highest
feature level the app partition gets, which is why FFmpeg's 12_0 device creation fails), `video=0`,
`profiles=11`, `flags=0x1`, `config=0x0` (no reference-only allocations or other constraints),
`tier=2`, `ffmpeg=0` (FFmpeg's d3d12va accepts a caller-created device). Playback (d3d11va) was
unaffected: 0 missed frames on all four.

## Audio track at open

`bale_audio_ordinal=<N>` (bale.94; decimal 0..65535, unset = FFmpeg's best audio stream, as
upstream) opens with the N-th audio stream (0-based) as the default track: first in the audio track
list and the one Media Foundation starts with, so the app needn't switch tracks right after open. A
switch at position 0 before playback starts loops on Starting requests (bale.92 diagnostics, Bale
0.2.1011: `Bale seek: position=11 current=0` every ~70 ms, the clock never moves), which this
avoids. The ordinal counts every `AVMEDIA_TYPE_AUDIO` stream in `AVFormatContext` order, also one
the wrapper can't open. Out of range is ignored (`Bale audio: open with audio ordinal N ignored, out
of range; audio streams: M`); otherwise `... as the default track: stream I (best stream B)`. If the
chosen stream can't be opened (no decoder), it isn't in the track list, the first opened audio track
plays as without a choice, and `Bale audio: chosen stream I did not open` is logged. Ordinals in the
track list then shift: count from the container, not from AudioTracks.

## Restart loop after a Media Foundation audio switch

After some Media Foundation audio switches (on one MKV with AC-3 5.1 and E-AC-3 5.1, AC-3 to
E-AC-3 in 4 of 7 tries; E-AC-3 to AC-3 never), Media Foundation keeps re-sending Starting for
seconds: usually twice at one position, then again 25-90 ms further on, so playback creeps forward
between restarts until it recovers (3-4 s) or the next switch. The first samples after a normal
seek come slightly before the reported start (keyframe, overlapping audio frame), but that is not
the cause: bale.106's `bale_start_repeat_guard` answered repeats with a strict start (first video and
audio samples exactly at the start, 2204000 ms) and Media Foundation still re-sent Starting at that
position ~200 times in 12 s, instead of recovering, so the key was retired in bale.107 (accepted
and ignored). Since bale.107 every `Bale seek:` line from a reader seek ends with
`since last start: video=N to T audio=N to T null=N`, the samples handed over since the previous
Starting, to show which stream Media Foundation stops on. First result (bale.107, Bale with the
Media Engine's last 64 events): no engine event during a 20 s loop (only `formatchange` at the
switch), 214 Startings every ~67 ms at one position, and before each one Media Foundation had
taken video and audio up to ~1 s past the start (48 video and 63 E-AC-3 samples, the same every
time). So the pipeline prerolls fully and restarts when it should start the clock: the E-AC-3
decoder or audio renderer is the likely cause, not the source. The console's output was stereo PCM
(shared mix 2 ch 48 kHz float, no exclusive mode), so no HDMI bitstream format changed; that
points at the Dolby decoder MFT failing to restart when its input changes from AC-3 to E-AC-3. For AC-3 and E-AC-3 tracks,
`bale_dolby_uniform_type=1` avoids the Media Foundation switch, and with it this loop.

## Audio track switch

`bale_audio_switch_in_place=1` (decimal 0..1, unset = upstream) keeps every inactive audio track
demuxed with its newest 15 s of packets (`MediaSampleProvider::SetShadow`, trimmed per packet; ~1 MB
per E-AC-3 track, a few MB for TrueHD, against the 3328 MiB app budget; a real seek flushes them like
every other stream). Logs `Bale switch: in-place audio switching on (N inactive audio tracks
buffered, 15 s)`.

`int bale_audio_switch_feed(void* source, int ordinal)` (bale.99; C export, no WinRT API change;
needs the key) then switches the audio track inside the wrapper: Media Foundation keeps its selected
audio stream and decoder, and the wrapper feeds that stream from the audio track with this ordinal
(as `bale_audio_ordinal`), continuing right after the last sample it handed over (the new track's
buffered packets up to that time are dropped; its first sample is marked discontinuous). No
Starting, no seek, no pipeline restart; about 1 ms under the source lock, so call it off the UI
thread. `source` is the FFmpegMediaSource's default interface. Returns 0 = switched, 1 = not
possible, -1 = error. Not possible when the two tracks deliver different formats to Media
Foundation (subtype, sample rate, channels, bits), since its decoder is kept: e.g. two E-AC-3 5.1
language tracks fit (the Dolby passthrough keeps Atmos per frame), E-AC-3 and AC-3 don't. On 1 the
app switches through Media Foundation; with the key that switch runs as upstream (reader stop, flush
of every stream, a normal seek), and the old track stays buffered for a later feed switch. Logs
`Bale switch: audio feed switched to ordinal N (stream I) after T, no Media Foundation switch
(buffered packets=, dropped=, ms=)` or `... not possible: formats differ (subtype Hz ch bit ->
subtype Hz ch bit)`.

Why not handle the Media Foundation switch itself: every Starting around it is a seek, and bale.98's
diagnostics showed the source handing over audio and video within milliseconds of each, with no
nulls, yet the switch paused 1.3 s (upstream) to 2 s. The pause is Media Foundation's own restart
after `ApplyStreamSelections`. The experiments that answered those Startings differently (bale.95
`bale_seek_actual_start`, bale.96's deferred seek, bale.97's announced in-place switch with
`bale_audio_switch_next`) paused longer or looped and were removed in bale.101;
`bale_seek_actual_start` and bale.93's `bale_audio_stream` (track by AVStream index) are still
accepted and ignored. History and the remaining options: `bale/design-seamless-audio-switch.md`.

Console (Bale 0.2.1019-0.2.1021, 2026-12-08): feed switches between two E-AC-3 5.1 tracks and between
two DTS 5.1 tracks stayed `playing` with no buffering in 0.5 s samples, also after two Media
Foundation switches (the kept buffer); `buffered packets` was 0-3 (the reader's read-ahead past the
continue point; the next packets are read on demand). Declined switches (E-AC-3/AC-3, 5.1/7.1, DTS
7.1 PCM16 to TrueHD 7.1 PCM32, FLAC) converged with at most ~1 s of buffering and no Starting loop.
Bale sets the key on every direct-play open by default since 0.2.1021.

### One media type for every Dolby track (experiment)

`bale_dolby_uniform_type` (bale.103; 0..3, unset = each track's own type; needs
`bale_system_decoder_dolby=1`) declares every AC-3/E-AC-3 track to Media Foundation with the same
media type, so `bale_audio_switch_feed` accepts a switch between them (it compares subtype, sample
rate, channels and bits) and the selected stream's decoder keeps running. 1 = AC-3 tracks are
declared as E-AC-3; 2 = also with the largest channel count among the file's Dolby tracks; 3 (bale.141)
= the channel count as 2, but the subtype is E-AC-3 only when the file has an E-AC-3 stream, else AC-3
for every Dolby track. The packets are unchanged. Why 3: Media Foundation reports canplay about
1,077 ms after the open for a track declared E-AC-3 (it first tries a spatial-object renderer) against
about 65 ms for AC-3 (Bale, console), so 2 cost every AC-3-only film a second. Console (Bale
0.2.9032.268, bale.141, 3 is Bale's release value): 5 films mixing AC-3 channel counts (5.1 + 2.0, 2.0 +
1.0) were declared AC-3 at the largest count, canplay 65-120 ms, no stall in 20 repeat opens; the running
decoder follows 2.0 and 5.1 packets on a stream declared AC-3 5.1 (feed switches; a 20 s capture of the
decoded sound shows 5.1 in all six channels, 2.0 in left and right only, no gap at the switch); a film
with an E-AC-3 track is declared E-AC-3 as with 2; switches to and from DTS and TrueHD, and seeks,
unchanged. Logs `Bale audio: Dolby stream N declared as E-AC-3 C ch (own: X C ch)`.

Why: the custom media source test (bale.9003, Bale test build 0.2.9003.1, one HEVC title with
E-AC-3 7.1, E-AC-3 5.1 and AC-3 5.1 tracks) showed Media Foundation taking an in-band switch from
E-AC-3 5.1 to AC-3 5.1 seamlessly (3 of 3), because the running E-AC-3 decoder also decodes AC-3,
while any declared type the running decoder doesn't fit (AC-3 to E-AC-3, any channel-count change)
made Media Foundation rebuild its pipeline itself (1.5-2.5 s). Declaring one type avoids the
declared change altogether. Untested: whether the decoder and the passthrough output follow a
channel-count change inside the bitstream (5.1 packets on a stream declared 7.1), and Atmos.

Console (Bale 0.2.x with bale.103, `dolbytype=2`, 2026-12-09, the same title with E-AC-3 7.1,
E-AC-3 5.1 x2 and AC-3 5.1): all four tracks declared E-AC-3 8 ch; AC-3 5.1 to E-AC-3 5.1,
E-AC-3 to AC-3, AC-3 5.1 to E-AC-3 7.1, 7.1 to 5.1 and 5.1 to 7.1 were all feed switches (~1 ms,
no Media Foundation switch), with no buffering, no engine seek and no Start; open on an AC-3
track declared 8 ch plays, seeks resume in under 1 s, 0 missed frames. Not yet checked:
listening (channel placement, the TV/AVR input indicator) and an Atmos title.
E-AC-3 JOC (Atmos), bale.104 with `=2`: 3 titles, 11 switches (Atmos to Atmos, E-AC-3 JOC 7.1 with
E-AC-3 7.1, AC-3 and E-AC-3 to and from a JOC 5.1 track) were all feed switches with no buffering.
Whether Atmos is still output was not checked (no Atmos-capable output there). Still untested: a
JOC 5.1 track declared 8 ch because the title also has a 7.1 track; Windows' E-AC-3 decoder offers
its spatial-object output for a 5.1 input type, so the declared count could matter.
Since bale.105 an E-AC-3 JOC track (FFmpeg profile `AV_PROFILE_EAC3_DDP_ATMOS`) keeps its own
channel count with `=2` (the subtype is unchanged anyway); a switch between it and a Dolby track of
another channel count then goes through Media Foundation. The open log adds `JOC, own count kept`.

### Dolby decoder per file and FFmpeg's Dolby loudness

`bale_system_decoder_dolby` (0..2, unset = 0 = FFmpeg decodes AC-3/E-AC-3, as upstream): 1 = every
AC-3/E-AC-3 stream goes undecoded to the system decoder; 2 (bale.142) = as 1 when any audio stream
of the file is E-AC-3 JOC (Atmos, FFmpeg profile `AV_PROFILE_EAC3_DDP_ATMOS`), else as 0. The choice
is made once per file, so a film with Atmos and a plain Dolby commentary keeps one decoder and its
feed switches; `bale_dolby_uniform_type` applies only when the file went to the system decoder. Each
stream's `AudioStreamInfo.DecoderEngine` says which way it went (`SystemDecoder` or
`FFmpegSoftwareDecoder`). An E-AC-3 stream counts as JOC when the demuxer's profile says so or its
first access unit's bitstream does (bale.143, `Eac3Joc.h`: `flag_ec3_extension_type_a` in the addbsi
field of any of its substreams, ETSI TS 103 420 clause 8.3; the bit stream information before it from
TS 102 366 Annex E). Before the streams are set up, the wrapper reads packets ahead (`FFmpegReader::
PeekPackets`, kept for playback, dropped by a seek) until each E-AC-3 stream had a readable first
access unit or 16 packets, at most 4096 packets or 64 MiB; a stream still unknown then counts as JOC,
so a file in doubt keeps its objects. This works the same on every route; the profile exists only
with libavformat. Logs per E-AC-3 stream `Bale audio: Dolby stream N E-AC-3 JOC: profile P, bitstream
B (objects C, K packet(s))` (bitstream -1 = unknown), a warning `... JOC disagrees: profile P,
bitstream B` where both are known and differ, and per file `Bale audio: N Dolby stream(s), J E-AC-3
JOC, U unknown (peek R): decoded by ...`. Checked on Linux (`bale/tests/dolby-level/run.sh`): in
E-AC-3 frames the ffmpeg CLI encoded (mono, 2.0 with informational metadata, 5.1 with mixing
metadata, 48/44.1/32 kHz) an addbsi with the flag was inserted at every bit position; FFmpeg's
decoder (black box) reports the Atmos profile at exactly the positions where `Eac3Joc` reads the
flag, and the complexity index reads back only at the real addbsie (bit 53, 72 and 82 for those
layouts). Also: the flag in a dependent substream, AC-3 frames of each size skipped before one, a
cleared flag, cut and invalid input. Console (Bale, bale.143): both sources agree on two Atmos films
(JOC on track 1 in one, track 2 in the other) and on plain films, with `bale_demux` on and off; no
`disagrees` line; openings without Atmos ready in 54-65 ms.

`bale_dolby_level_match=1` (0..1, unset = FFmpeg's decoder defaults) makes FFmpeg's AC-3/E-AC-3
decoder play at the system decoder's loudness. Bale measured (console against FFmpeg, 2026-12) that
the system decoder plays a stream with a compression word (`compre=1`) as FFmpeg does with
`target_level=-20` and `heavy_compr=1`, and one without as with `target_level=-31` (within 0.1 dB at
four dialnorm values, both codecs); -20 without a compression word clips. `BaleDolbyLevel.h` reads
`dialnorm` and `compre` from the first independent syncframe's bit stream information (positions from
ATSC A/52, the AC-3 and Annex E layouts) of every packet and, since bale.144, sets the two decoder
options before the packet is decoded whenever `compre` differs from the last packet's: the system
decoder follows `compre` per syncframe in both directions (Bale, console: an AC-3 2.0 stream spliced
from 3 s sections without and with compr played 0 / 11 / 0 / 11 dB above `target_level=-31`, the
reverse order 11 / 0 / 11 / 0; a film whose first 31 frames, silence, have no compr played 11 dB too
quiet with bale.142/143's choice per stream). A packet with several syncframes follows its first;
after a seek or switch the next packet decides again. `drc_scale` stays at its default. Output stays float
and is not clipped in the wrapper (peaks around 1.03 are possible). Logs `Bale audio: Dolby stream N
level match target_level=T heavy_compr=H (dialnorm -D dB, compr C)`, or `not applied` when no
syncframe was found in the first 16 packets; at close `Bale audio: Dolby stream N level match changed K
time(s)` (no line per change). Checked on Linux (`bale/tests/dolby-level/run.sh`): fields of AC-3 mono, 2.0
and 5.1 and E-AC-3 2.0 and 5.1 frames at known dialnorm, a compression flag set by hand, a dependent
substream before the independent one, rejected input; options set after the decoder opened give the
same output as at open, and -31 lowers a dialnorm -27 stream by 4.0 dB; a spliced AC-3 and E-AC-3
2.0 stream (dialnorm -31, ~1 s sections without and with a compr word, both orders) decoded with
the options changed per packet gives each section the level of the fixed options for its `compre`
(within 0.05 dB, from the next packet on; the two differ by 11.0 dB) and counts 3 changes. Console
(bale.143, choice per stream): within 0.2 dB of the system decoder wherever compr is constant.
Console (bale.144, per packet): within 0.2 dB everywhere, including the film that failed (1 change
counted) and the spliced stream in both orders. Bale (e6c190b2) ships `bale_system_decoder_dolby=2`
and `bale_dolby_level_match=1` as release defaults, and uses 1 when the output accepts a Dolby
bitstream or can't be asked.

### One media type for every decoded track (experiment)

`bale_pcm_uniform_type=1` (0..1, unset = the codec's own format, as upstream; ignored with stereo
downmix) outputs every decoded audio track (DTS, TrueHD, FLAC, PCM, ...) as float32, 48 kHz, 7.1:
the resampler maps the track's channels onto 7.1 (others silent) and converts other rates, so every
decoded track has the same media type and `bale_audio_switch_feed` can switch between them. A switch
between a Dolby passthrough track and a decoded one still changes the type. Rate conversion sizes
its output for the resampler's sample count and derives the duration from it (upstream never
converts the rate). Cost: 8 channels of float at 48 kHz (1.5 MB/s) and a resampler pass per frame
on the CPU, for the one playing track. Logs `Bale audio: decoded stream N output as float 48000 Hz 8
ch (own: R Hz C ch)`.

Console (Bale test build with bale.9004, 2026-12-09, a title with DTS 7.1, TrueHD 7.1, FLAC 2.0
and two AC-3 tracks): FLAC to DTS, DTS to TrueHD and TrueHD to FLAC were all feed switches (format
change=0) with no buffering; Dolby to decoded and back took the Media Foundation switch. With
`bale_dolby_uniform_type=2` too, every switch except Dolby to decoded is seamless on this path.
Not yet checked: listening (upmixed silent channels), a 44.1 kHz track.
Opus (bale.105, a title with four Opus 5.1 tracks): each output as float 48000 Hz 8 ch (own 48000
Hz 6 ch), four Opus to Opus switches were feed switches with no buffering; seek and pause/resume
fine.

## TrueHD decoder in bale_gpu

`bale_truehd_decoder=1` (0..1, unset = FFmpeg's `truehd` decoder, as upstream) decodes Dolby TrueHD
streams with `bale_truehd_*` ABI 1 in Bale's `bale_gpu.dll` (the Rust `truehd` crate, see
[design-truehd-decoder.md](design-truehd-decoder.md)). `BaleTrueHdAudioSampleProvider`
(`Source/BaleTrueHd.h`) pushes each packet, pulls blocks until the decoder needs input and copies
each block once into an S32 `AVFrame` shaped like FFmpeg's truehd output, so the resampler,
`bale_pcm_uniform_type` and the feed switch apply unchanged. `max_channels` is 8, or 2 with stereo
downmix. Timestamps: the first block after a push starts at that packet's pts, advanced by
`skipped_units * samples_per_unit` and the samples already output; the timeline is rebased on a
packet only after a block came out since the last rebase. Seek/flush calls `bale_truehd_reset`.
Decode errors (`E_DATA`) are logged (first 5) and skipped; a layout change goes through the normal
format-change path. `FFmpegAudioFilters` are not applied on this path.

Logs `Bale audio: TrueHD stream N decoded by bale_gpu (max C ch)`, or, when the exports are
missing, the ABI is not 1 or `create` fails, `Bale audio: TrueHD stream N: bale_gpu decoder
unavailable (reason), FFmpeg decodes` and FFmpeg decodes as before. Console (Bale 0.2.9016.0, 2026-12-09): both Atmos
films with `bale_pcm_uniform_type=1`, start, seeks, Media Foundation and feed switches to and from
TrueHD with no stalls, first audio sample at the video position; whole-process CPU 0.145 cores against
0.189 with FFmpeg (one reading each). Lip sync by ear, TrueHD without Atmos and 96 kHz not yet checked.

## FLAC decoder in bale_gpu

`bale_flac_decoder=1` (0..1, unset/0 = FFmpeg's `flac` decoder, as upstream) decodes FLAC streams with
`bale_flac_*` ABI 1 in Bale's `bale_gpu.dll` (the Rust `claxon` crate; contract in `Source/bale_flac.h`).
`BaleFlacAudioSampleProvider` (`Source/BaleFlac.h`) decodes each packet (one FLAC frame) and copies
the block once into an `AVFrame` in the codec context's sample format, as FFmpeg's flac decoder would
output it: S16 for depths up to 16 bit (sample << (16 - bps)), else S32 (sample << (32 - bps)),
interleaved, or planar if the context asks for S16P/S32P. The channel layout is the codec context's
(from STREAMINFO or the channel mask tag) when the count matches, else the default for the count;
FLAC's order for 1-8 channels is FFmpeg's native order. So the resampler, `bale_pcm_uniform_type`
and the feed switch apply unchanged. FLAC has no decoder delay: a frame starts at its packet's pts
(or the previous frame's end without one). `create` gets the channel count and `bits_per_raw_sample`
(4-32; a bale_gpu with stock claxon accepts only 8, 12, 16, 20 and 24, Bale's patched copy all of
them, including frames that leave the depth to STREAMINFO and 32-bit with its 33-bit side channel). Decode errors (`E_DATA`, and `E_FORMAT` after one
log line) are logged (first 5) and the packet is dropped. `FFmpegAudioFilters` are not applied on
this path.

Logs `Bale audio: FLAC stream N decoded by bale_gpu (C ch B bit)`, or, when the exports are missing,
the ABI is not 1 or `create` fails, `Bale audio: FLAC stream N: bale_gpu decoder unavailable
(reason), FFmpeg decodes` and FFmpeg decodes as before. Linux A/B (claxon 0.4.3 fed packet by packet):
bit-exact against FFmpeg on stereo, 5.1 and 7.1, 16 and 24 bit, 44.1/48/96 kHz; 1.3-6.7 ms CPU per
audio second against 1.8-5.8 for the FFmpeg CLI. Console (bale.110): a 24-bit stereo track decoded by bale_gpu; start, seek and FLAC <-> TrueHD feed switches without stalls or missed frames; not yet checked by ear.

## Opus decoder in bale_gpu

`bale_opus_decoder=1` (0..1, unset/0 = FFmpeg's `opus`/`libopus` decoder, as upstream) decodes Opus
streams with `bale_opus_*` ABI 1 in Bale's `bale_gpu.dll` (the Rust `opus-pure` crate; contract in
`Source/bale_opus.h`). The OpusHead (RFC 7845 5.1) is parsed from the codec extradata: channels,
output gain, mapping family and, with a table, stream/coupled counts and the mapping (family 0
without one: 1 stream, channels-1 coupled, mapping 0,1). Missing or malformed extradata keeps FFmpeg.
`BaleOpusAudioSampleProvider` (`Source/BaleOpus.h`) decodes each packet and copies the block once
into an `AVFrame` in the codec context's sample format: FLTP for FFmpeg's `opus` decoder
(deinterleaved), FLT (copied) or S16 (`lrintf(x * 32768)` clamped) for `libopus`; 48 kHz; channel
layout from the block's channel mask (a count that differs from the codec context fails the stream).

Trimming and timing follow libavcodec's `decode.c`: `AV_PKT_DATA_SKIP_SAMPLES` side data (which the
demuxer attaches for pre-skip / codec delay and end padding) sets the pending start skip, which
drops whole blocks and carries into the next, and drops the end padding from that packet's block
when it fits. A frame starts at its packet's pts (the previous frame's end without one) plus the
samples trimmed from its start; its duration is its output samples. Upstream's start-offset
compensation applies as for any decoded stream. Decode errors (`E_DATA`) are logged (first 5) and
the packet dropped. Flush resets the decoder and the pending skip after the base flush (bale_swr
keeps working). `FFmpegAudioFilters` are not applied on this path.

Logs `Bale audio: Opus stream N decoded by bale_gpu (C ch, family F)`, or `Bale audio: Opus stream N:
bale_gpu decoder unavailable (reason), FFmpeg decodes` (exports missing, ABI not 1, `no OpusHead`,
`create failed`) and FFmpeg decodes as before. Linux A/B: opus-pure passes all 24 RFC 8251 test
vectors; SILK bit-exact with libopus, CELT 62-68 dB from libopus (like FFmpeg's own decoder). CPU
per audio second 2.8 / 12.0 / 0.65 / 2.6 ms (stereo CELT, 7.1, mono SILK, stereo hybrid) against
3.6 / 12.9 / 1.7 / 4.2 ms for libopus via the FFmpeg CLI. Console (bale.112): 5.1 family 1 and 2.0 decoded by bale_gpu; seek gives the same audio sample counts as FFmpeg (no pre-skip offset); Opus <-> Opus feed switches without stalls; less process CPU than FFmpeg (0.103 vs 0.130 cores, one reading each); channel order and lip sync not yet checked by ear.

## Vorbis decoder in bale_gpu

`bale_vorbis_decoder=1` (0..1, unset/0 = FFmpeg's `vorbis` decoder, as upstream) decodes Vorbis
streams with `bale_vorbis_*` ABI 1 in Bale's `bale_gpu.dll` (the Rust `lewton` crate; contract in
`Source/bale_vorbis.h`). The codec extradata is split into the three header packets as FFmpeg's
`avpriv_split_xiph_headers` accepts it (Xiph lacing, or three 16-bit big-endian length-prefixed
headers), bounds-checked; the identification and setup headers go to `bale_vorbis_create`, the
comment header is never parsed. Extradata that doesn't split, a header without its `vorbis` magic or
one larger than 1 MiB keeps FFmpeg. `BaleVorbisAudioSampleProvider` (`Source/BaleVorbis.h`) decodes
each packet and copies the block once into an `AVFrame` in the codec context's sample format (FLTP
from FFmpeg's decoder, deinterleaved; FLT copied), with the block's channel mask and rate (a channel
count or rate that differs from the codec context fails the stream).

Timing: lewton splits samples across packets differently from FFmpeg at block-size changes (never in
total), so frames are stamped from a running clock, not from packet pts. The first packet after a
create or flush that yields samples anchors it (its pts, which is the pts FFmpeg gives its first
frame; the priming packet before it yields nothing), and each frame starts at anchor + decoded
samples since then / rate in the stream time base. Start-skipped samples count on the clock (as
`decode.c` moves a trimmed frame later by them), end padding does not. `AV_PKT_DATA_SKIP_SAMPLES`
start skip and end padding are applied as for Opus above. Decode errors (`E_DATA`) are logged (first
5) and the packet dropped. Flush resets the decoder, the clock and the pending skip after the base
flush. `FFmpegAudioFilters` are not applied on this path.

Logs `Bale audio: Vorbis stream N decoded by bale_gpu (C ch R Hz)`, or `Bale audio: Vorbis stream N:
bale_gpu decoder unavailable (reason), FFmpeg decodes` (exports missing, ABI not 1, `extradata`,
`create failed`) and FFmpeg decodes as before. Linux A/B (lewton 0.10.2 with header limits patched;
libvorbis streams, mono to 7.1, 22.05-96 kHz, q0-q10): ~131 dB SNR vs FFmpeg's decoder, same total
sample count; about 3x FFmpeg's decode time, under 1% of a core for 5.1. Console (bale.113/114): libvorbis 5.1 and stereo in Matroska and four WebM files from other encoders decoded by bale_gpu; 0 stalls, 0 missed frames; seek audio counts identical to FFmpeg after the priming fix; channel order not yet checked by ear.

## ALAC decoder in bale_gpu

`bale_alac_decoder=1` (0..1, unset/0 = FFmpeg's `alac` decoder, as upstream) decodes ALAC (Apple
Lossless) streams with `bale_alac_*` ABI 1 in Bale's `bale_gpu.dll` (the Rust `alac` crate, git master;
contract in `Source/bale_alac.h`). The 24-byte ALACSpecificConfig is found in the codec extradata,
bounds-checked, as FFmpeg's decoder accepts it: the 36-byte `alac` atom (config at offset 12), a bare
24-byte config (alone or followed by a `chan` atom), or 28 bytes with a 4-byte version/flags field
first; exactly those 24 bytes go to `bale_alac_create`, which checks the values. Extradata in another
shape, or a config create rejects (frame length over 65536, more than 8 channels, a bit depth other
than 16/20/24/32), keeps FFmpeg. `BaleAlacAudioSampleProvider` (`Source/BaleAlac.h`) decodes each
packet (one ALAC frame, independent, so there is no reset) and copies the block once into an
`AVFrame` in the codec context's sample format, as FFmpeg's decoder outputs it: S16P for 16-bit,
S32P with samples left-justified for 20/24/32-bit (packed S16/S32 handled too), with the block's
channel mask (a channel count or rate that differs from the codec context fails the stream). Frames
take their packet's pts. Decode errors (`E_DATA`) are logged (first 5) and the packet dropped.

Logs `Bale audio: ALAC stream N decoded by bale_gpu (C ch B bit R Hz)`, or `Bale audio: ALAC stream N:
bale_gpu decoder unavailable (reason), FFmpeg decodes` (exports missing, ABI not 1, `extradata`,
`create failed`) and FFmpeg decodes as before. Linux A/B (alac.rs git master): bit-exact with the
source PCM on 54 files (16/20/24/32-bit, mono to 7.1, 44.1-192 kHz, MP4 and Matroska), as FFmpeg's
decoder is; 0 panics over 260k corrupted packets; about 2.7x FFmpeg's decode time, about 1% of a core
for 60 s of 5.1. Console untested.

## MPEG audio Layer I/II decoder in bale_gpu

`bale_mp2_decoder=1` (0..1, unset/0 = FFmpeg's `mp2`/`mp1` decoders, as upstream) decodes MPEG-1/2
audio Layer II (`AV_CODEC_ID_MP2`) and Layer I (`AV_CODEC_ID_MP1`) streams with `bale_mpa_*` ABI 1 in
Bale's `bale_gpu.dll` (the Rust `nanomp3-core` crate; contract in `Source/bale_mpa.h`). The handle is
created from the codec context's channel count (1 or 2), sample rate (16000-48000 Hz, no MPEG-2.5) and
the layer from the codec id; a value create rejects keeps FFmpeg. `BaleMpaAudioSampleProvider`
(`Source/BaleMpa.h`) hands `bale_mpa_decode` exactly one frame at a time: each packet is split with
the frame header (Layer I/II length from bitrate index, rate and padding bit), so a packet with
several frames decodes them in turn, bytes before a valid header and trailing bytes are skipped, and
a frame cut short by the packet's end goes to the decoder as it is (it reports `E_DATA`). Free-format
frames (bitrate index 0) are not supported: the rest of that packet is dropped with a warning (first
5). The block is copied once into an `AVFrame` in the codec context's sample format (FLTP from
`mp2float`, S16/S16P from the fixed-point decoders, FLT as is), mono or stereo as FFmpeg reports it.
The first frame of a packet takes its pts, later ones follow on the sample clock (Layer I/II has no
decoder delay). `E_DATA` is logged (first 5) and the frame dropped. `E_FORMAT` (a frame whose rate,
channel count or layer differs from create) is logged (first 5) and the frame dropped: the output
format stays as opened instead of changing the media type mid-stream, which matches how the other
bale_gpu providers fail closed on a format they did not open with. Flush resets the filterbank and
drops a partly consumed packet.

Logs `Bale audio: MPEG audio Layer L stream N decoded by bale_gpu (C ch R Hz)`, or `Bale audio: MPEG
audio stream N: bale_gpu decoder unavailable (reason), FFmpeg decodes` (exports missing, ABI not 1,
`create failed`) and FFmpeg decodes as before. Linux A/B (nanomp3-core 0.2.0): identical sample counts
to FFmpeg's `mp2float` on 68 Layer II files (mono, stereo, joint stereo, dual channel; 16-48 kHz; raw,
Matroska, MP4, MPEG-TS), 118-124 dB SNR. Frame splitter checked under ASan/UBSan against FFmpeg's
packets on the same 68 files. Layer I was not A/B-tested. Console untested.

## PCM/LPCM decoder in bale_gpu

`bale_pcm_decoder=1` (0..1, unset/0 = FFmpeg's `pcm_*` decoders, as upstream) unpacks PCM with
`bale_pcm_*` ABI 1 in Bale's `bale_gpu.dll` (contract in `Source/bale_pcm.h`): container PCM
(`pcm_u8`, `pcm_s8`, `pcm_s16le/be`, `pcm_s24le/be`, `pcm_s32le/be`, `pcm_f32le/be`, `pcm_f64le/be`),
Blu-ray LPCM (`pcm_bluray`) and DVD-Video LPCM (`pcm_dvd`). Any other codec id keeps FFmpeg. Container
PCM creates the handle from the codec context's channel count (1-32) and its channel mask when the
layout is native order with exactly that many channels (else 0); Blu-ray/DVD create with 0/0, as each
packet's header gives rate and layout. A count or create the decoder rejects keeps FFmpeg.

`BalePcmAudioSampleProvider` (`Source/BalePcm.h`) feeds one packet per call and copies the block once
into an interleaved `AVFrame` in FFmpeg's own sample format for the codec (U8, S16, S32 with 20/24-bit
left-justified, FLT, DBL), the layout from the block's mask (FFmpeg's default for the count when the
mask does not have one bit per channel) and the block's rate (the codec context's for container PCM).
The codec context stays open, so the media type set at open is the one FFmpeg probed; for Blu-ray/DVD
that comes from `avformat_find_stream_info` decoding the first packet, and the first block (always
`FORMAT_CHANGED`) then matches it. `FORMAT_CHANGED` is logged (`Bale audio: PCM format C ch R Hz B bit`)
and the block used as usual: `CreateBufferFromFrame`'s format check updates the media type and rebuilds
the resampler when it differs, as for TrueHD's `E_LAYOUT`. `NO_OUTPUT` reads the next packet; `E_DATA`
and `E_FORMAT` drop the packet with a warning (first 5 each). Every block takes its packet's pts, as
FFmpeg's PCM decoders do (DVD included: the carried bytes are less than one sample group, and anchoring
on each packet avoids drift after loss or a seek); the sample clock is used only for a packet without a
pts. Flush calls `bale_pcm_reset`, which drops the DVD carry.

Logs `Bale audio: PCM stream N decoded by bale_gpu (codec K, C ch R Hz)`, or `Bale audio: PCM stream
N: bale_gpu decoder unavailable (reason), FFmpeg decodes` (exports missing, ABI not 1, channel count,
create failed). Linux A/B of the decoder (in Bale): byte-identical output to FFmpeg on 89 files (WAV,
Matroska, MOV, MP4, M2TS, VOB; 1-8 ch; 32-192 kHz; 16/20/24-bit DVD). Console untested.

## Audio conversion in bale_gpu

`bale_swr=1` (0..1, unset/0 = libswresample, as upstream) converts decoded audio with `bale_swr_*` ABI 1
in Bale's `bale_gpu.dll` (the Rust `rubato` crate; contract in `Source/bale_swr.h`, loader and format
mapping in `Source/BaleSwr.h`) wherever `UncompressedAudioSampleProvider` needs a conversion (sample
format, channel layout or rate; with `bale_pcm_uniform_type=1` every decoded track is converted to
float 48 kHz 7.1). It applies to every decoded audio stream, including the bale_gpu TrueHD and FLAC
decoders. Only native-order layouts of 1-8 channels and U8/S16/S32/FLT/DBL input (planar or not) to
S16/S32/FLT output (FLT when the rate changes) are offered; anything else, missing exports, an ABI other
than 1 or a failed `create` falls back to swresample, logged once per stream as `Bale audio: bale_swr
unavailable (reason), swresample converts`. Success logs `Bale audio: bale_swr converts (C ch R Hz -> C
ch R Hz)`. Without the key nothing changes.

Timing: the converter holds up to ~40 ms of output, so a frame can produce no output; that frame is
dropped without a sample (`BaleFrameDropped`) and the next one is decoded. Output is stamped from a
running clock: the first frame after a create or reset anchors it (its best-effort pts, with upstream's
gapless start-offset correction compared at the input rate), and each sample is anchor + emitted
frames / output rate in the stream time base. A seek or feed switch (`Flush`) resets the converter and
the anchor; a format change destroys the context and re-anchors on the next frame (the held <=40 ms
is dropped). At end of stream the held tail is flushed out as one last sample. The output buffer is
the one allocation per sample the swresample path already makes; the frame is read once.

Linux A/B against swresample's defaults: same rate bit-exact in 94 cases (format conversion, upmix to
7.1, stereo downmix, mono-7.1), except that integer output clips where swresample's s16 remix wraps
around; with a rate change a flatter passband and far lower aliasing (a 25 kHz tone: -162 dB against
-20 dB). CPU about 1-2x swresample, under 1% of a laptop core. Console (bale.111): 44.1 kHz stereo to 48 kHz 7.1 and TrueHD/DTS/FLAC feed switches without stalls; 0.056 vs 0.045 cores with swresample (one reading each); lip sync by ear and 96 kHz sources pending.

## Rust demuxer option (bale_demux)

`bale_demux` (decimal, 0..2, unset/0 = libavformat only, as upstream) selects Bale's Rust container
demuxer, `bale_demux_*` ABI 1 in `bale_gpu.dll` (contract in `Source/bale_demux.h`, copied from Bale;
loader and comparison in `Source/BaleDemux.h`). ABI 1 handles Matroska/WebM.

- `1` = shadow: libavformat demuxes as always. Right after `avformat_find_stream_info` the wrapper opens
  bale_demux on a second view of the same stream, compares the format and track fields, logs, and closes
  it. Playback is unchanged; every failure is logged and ignored.
- `2` = open, read and seek through bale_demux instead of libavformat; a file it can't open falls back to
  libavformat. See "Playing (bale_demux=2)" below.

`bale_demux_formats` (decimal bit mask, 1..15, default 1) lists the `BALE_DEMUX_FORMAT_*` bits to try:
1 Matroska/WebM, 8 MPEG-TS/M2TS (header e16e769e); later 2 MP4, 4 fragmented MP4 over a forward-only
stream. `9` tries both.

Second view: `IStream::Clone` of the stream FFmpeg reads (its own seek pointer, so FFmpeg's position is
never touched); when that fails, `IRandomAccessStream::CloneStream` of the app's stream wrapped with
`CreateStreamOverRandomAccessStream`. An app stream that cannot be cloned (e.g. `E_NOTIMPL`) logs
`Bale demux: skipped: no second view (hr=0x...)`. Any other failure logs `Bale demux: shadow aborted
(hr=0x...)` (never exception text). Forward-only (`IInputStream`) and URI sources log
`Bale demux: skipped: not seekable`. The first 4096 bytes go to `bale_demux_probe`; a result outside
`bale_demux_formats` logs `Bale demux: not probed as a supported format (N)` and stops.

Cost (console limits: 3328 MiB per app, network reads at open): once per open, default config
(64 KiB header buffer). `bale_demux_format`'s start-time probe queues up to 8 packets per audio/video
track (at most 2000 packets or 32 MiB); they are allocated with `av_buffer_alloc` and freed by
`bale_demux_destroy` without being decoded. The second view's reads are extra range requests on a
network source. Opt-in diagnostics only.

Log lines (av_log INFO, numbers only):

    Bale demux: mismatch stream=%d field=%d ours=%lld ffmpeg=%lld    (stream -1 = format level)
    Bale demux: mismatch chapter=%d field=%d ours=%lld ffmpeg=%lld
    Bale demux: stream=%d codec %u not mapped
    Bale demux: stream=%d expected: MPEG-2 extradata from CodecPrivate
    Bale demux: open failed (%d)                  (a BALE_DEMUX_E_* code; not fatal)
    Bale demux: unavailable (reason)              (bale_gpu not loaded / exports missing / ABI version not 1)
    Bale demux: result=%d streams=%d compared=%d mismatches=%d expected=%d open_ms=%lld read_bytes=%llu

Field ids:

| id | field | FFmpeg value |
|---|---|---|
| 1 | stream count | `nb_streams` |
| 2 | start time (us) | `AVFormatContext.start_time` |
| 3 | duration (us) | `AVFormatContext.duration` |
| 4 | chapter count | `nb_chapters` |
| 5 | chapter start (ns) | `AVChapter.start` rescaled |
| 6 | chapter end (ns) | `AVChapter.end` rescaled; ours NOPTS (open end) counts as expected |
| 7 | chapter title, CRC-32 of the UTF-8 bytes (0 = none or empty) | `AVChapter.metadata["title"]`, read with `AV_DICT_IGNORE_SUFFIX` |
| 8 | format title, CRC-32; ours none counts as expected (FFmpeg also reads it from Tags) | `AVFormatContext.metadata["title"]` |
| 10 | kind | `codecpar.codec_type` (attachment = `AVMEDIA_TYPE_ATTACHMENT`) |
| 11 | codec | `codecpar.codec_id` (attachments not compared) |
| 12, 13 | time base num, den | `AVStream.time_base` |
| 14 | extradata size | `codecpar.extradata_size` |
| 15 | extradata CRC-32 (IEEE, 0 = none) | `codecpar.extradata` |
| 16 | start_time (stream time base) | `AVStream.start_time` |
| 17 | duration (stream time base) | `AVStream.duration` |
| 18 | disposition, bits default/original/comment/forced/hearing/visual/clean effects/attached_pic | `AVStream.disposition` |
| 19 | language, 3 bytes packed, 0 = none or `und` | `metadata["language"]` |
| 20 | track title, CRC-32 | `metadata["title"]` |
| 21 | attachment file name, CRC-32 (attachment streams only) | `metadata["filename"]` |
| 22 | attachment MIME type, CRC-32 (attachment streams only) | `metadata["mimetype"]` |
| 23 | rotation (video only): the clockwise angle the wrapper sets, ours from `BaleDemuxTrack.rotation` | the `rotate` tag, else the display matrix (rule of `MediaSampleProvider::SetCommonVideoEncodingProperties`: 90 becomes 270, -90 becomes 90, 180 stays, anything else 0) |

Text fields are compared and logged as CRC-32 only; titles and file names never reach the log.

Expected difference (counted in `expected=`, not a mismatch): an MPEG-2 video track where bale_demux
passes CodecPrivate as extradata and FFmpeg has none (fields 14/15 skipped, one `expected` line).
`codec` 0 (not in ABI 1's lists) or an unmapped value logs `not mapped` instead of a comparison.
Since bale.147 the comparison opens bale_demux with `BALE_DEMUX_CFG_WHOLE_PROBE` (`Source/bale_demux.h`
from Bale 942cc8d1): playback no longer reads on at open (up to 5 MB) until every PGS track has a
packet, so without the flag a PGS track's picture size (fields 110/111) would differ from FFmpeg's,
which reads that far. Playback (`bale_demux=2`) opens without it.

### Built context

After that comparison (`result=0`), `bale_demux=1` also builds the `AVFormatContext` that `bale_demux=2` plays
from ([demux-design.md](demux-design.md)), compares it with libavformat's, and frees it
(`Source/BaleDemuxContext.h`). Nothing plays from it. `ms` is the time to build it; it copies extradata and,
with `UseEmbeddedSubtitleFonts`, the attachments (at most 32 MiB each), and no other payload.
`bale_demux_video_params` may read ahead to a video track's first keyframe.

    Bale demux: context failed stream=%d reason=%d (%d)      (then the AVERROR; bale_demux=2 would fall back)
    Bale demux: context mismatch stream=%d field=%d ours=%lld ffmpeg=%lld
    Bale demux: context result=%d compared=%d mismatches=%d ms=%lld

Reasons: 1 no such input format in FFmpeg, 2 a bale_demux call failed, 3 audio or video codec not mapped,
4 audio without sample rate or channels, 5 video without a size, 6 out of memory, 7 value out of range.

| id | field | FFmpeg value |
|---|---|---|
| 60, 61 | video width, height (cover art is not compared, 60-87) | `codecpar.width`, `height` |
| 62, 63 | profile, level (VP9: unknown, as FFmpeg) | `codecpar.profile`, `level` |
| 64 | pixel format | `codecpar.format` |
| 65, 66 | stream sample aspect ratio num, den (the container's) | `AVStream.sample_aspect_ratio` |
| 67, 68 | codec sample aspect ratio num, den (only where FFmpeg has one) | `codecpar.sample_aspect_ratio` |
| 69, 70 | average frame rate num, den | `AVStream.avg_frame_rate` |
| 71, 72 | codec frame rate num, den (only where FFmpeg has one) | `codecpar.framerate` |
| 73, 74, 75, 76 | colour primaries, transfer, matrix, range | `codecpar.color_*` |
| 77 | chroma location | `codecpar.chroma_location` |
| 78 | field order | `codecpar.field_order` |
| 79 | reorder frames | `codecpar.video_delay` |
| 80 | bits per raw sample (H.264 only) | `codecpar.bits_per_raw_sample` |
| 81, 82 | bit rate, codec tag | `codecpar.bit_rate`, `codec_tag` |
| 83 | side data present: 1 mastering display, 2 content light, 4 Dolby Vision, 8 display matrix | `codecpar.coded_side_data` |
| 84 | mastering display, CRC-32 of the values in 0.00002 and 0.0001 cd/m2 units | same |
| 85, 86, 87 | content light, Dolby Vision configuration, display matrix: CRC-32 | same |
| 90, 91, 92 | sample rate, channels, channel mask (0 = no native layout) | `codecpar.sample_rate`, `ch_layout` |
| 93 | sample format | `codecpar.format` |
| 94, 95 | profile, frame size | `codecpar.profile`, `frame_size` |
| 96, 97 | bits per raw sample, per coded sample | `codecpar.bits_per_*_sample` |
| 98, 99, 100 | initial padding, trailing padding, seek preroll | `codecpar.*` |
| 101, 102 | block align, bit rate | `codecpar.*` |
| 110, 111 | subtitle width, height | `codecpar.width`, `height` |
| 112, 113 | attachment size, CRC-32 (with `UseEmbeddedSubtitleFonts`, at most 32 MiB) | `codecpar.extradata` |
| 120 | overall bit rate | `AVFormatContext.bit_rate` |
| 121, 122, 123 | best video, audio, subtitle stream | `av_find_best_stream` |
| 124 | end (ns) of a chapter whose end field 6 counts as expected; `stream` is the chapter | `AVChapter.end` |

Since bale.134 the audio values come from `bale_demux_audio_params` (Bale c21a491b or later; without that export
the build fails, reason 9), over the container's. VC-1 and WMV3 video fails the build too (reason 10): the
bale.134 run found a key flag and 2 to 3 timestamps per 200 packets that differ from FFmpeg's parser.
AAC whose sample rate only decoding would tell, and Matroska AAC without a config, fail the build
(reason 8). Ours has the container's ratio in 67/68 and 71/72 where the
container states one; FFmpeg has the bitstream's.

Accepted differences, from the bale.133 console run:

- 78 (field order): nothing in the wrapper reads it.
- 65 (stream aspect ratio): 0/1 against 1/1, which the wrapper reads the same.
- 100 (seek preroll): nothing in the wrapper reads it.
- 62, 63, 77 and 79 on MPEG-4 Part 2: `bale_codecpar` doesn't parse it. It is decoded in software, and the
  decoder sets them.

### Packet comparison (bale_demux_packets)

With `bale_demux=1`, `bale_demux_packets` (decimal, 0..100000, default 0 = off) also compares packets
(`Source/BaleDemuxPackets.h`). It starts only when the open-time comparison above ended with `result=0`;
that handle is kept instead of closed, so it starts at the first packet like FFmpeg. libavformat keeps
demuxing and playing; bale_demux reads the same input on its second view on its own thread
(below-normal priority), and its packets are matched per stream in order (the k-th FFmpeg packet of
stream s against the k-th bale_demux packet of stream s).

- `bale_demux_packets`: FFmpeg packets compared after open (window 0).
- `bale_demux_seek_packets` (decimal, 0..10000, default 200): packets compared after each demuxer seek
  (`av_seek_frame`/`avformat_seek_file` in `FFmpegReader`, mapped to bale_demux_seek with the same
  min/ts/max; `AVSEEK_FLAG_ANY` = `BALE_DEMUX_SEEK_ANY`). Buffered seeks inside the packet queues do not
  seek the demuxer and open no window. 0 = no comparison after seeks.
- Each window also stops at 64 MiB of FFmpeg payload, 64 MiB of bale_demux payload, or 4096 bale_demux
  packets waiting for their FFmpeg partner (constants).
- Discard mirror: every window starts with each stream's `AVStream.discard` state (`AVDISCARD_ALL` or
  not) applied with `bale_demux_set_discard`; a change during a window is applied as it is seen. FFmpeg
  packets of a discarded stream are not compared. A stream enabled mid-window is paired by pts first
  (each demuxer starts it at its own read position).

Cost and bounds (console limits: 3328 MiB per app shared by CPU and GPU; the reader runs in the
input-idle state where CPU copies are 3.6-4x slower). The reader thread only takes an `av_packet_ref` of
each packet (no payload copy) into a queue of at most 4096 packets (about 0.4 MiB of packet structs; bale.130 had 512, which TrueHD's
small packets filled in the open window) or 32 MiB of referenced payload. When the
queue is full the packet is not queued and the window closes (`dropped=` counts the packets it would still
have compared) until the next seek: the comparison never stalls playback or grows memory. The comparator
CRCs both payloads and frees each bale_demux packet right away (one payload at a time). Its reads are
extra range requests on a network source. Close sets `BaleDemuxIo.aborted`, joins the thread (after a read
in progress returns) and detaches the tap under the reader's demux lock before the reader stops.

Log lines:

    Bale demux: packet mismatch window=%d stream=%d index=%lld field=%d ours=%lld ffmpeg=%lld
    Bale demux: packets window=%d open|seek compared=%d mismatches=%d dropped=%d read_bytes=%llu ms=%lld
    Bale demux: packets window=%d read error (%d)        (a BALE_DEMUX_E_* code; the window closes)
    Bale demux: packets window=%d limit reached (1|2)    (1 = 4096 waiting packets, 2 = 64 MiB read)

The first mismatch per stream and field in a window is logged (at most 32 lines per window; bale.130
logged only the first per stream); `mismatches=` counts all. A window also ends at the next seek, so an
open window followed by an early seek compares fewer than `bale_demux_packets`. `index` is the
stream's packet number in the window, `read_bytes` what bale_demux read from the source in it.

| id | field | FFmpeg value |
|---|---|---|
| 30 | pts | `AVPacket.pts` |
| 31 | dts (for Matroska video only when bale_demux gives one, i.e. VFW; otherwise NOPTS by design) | `AVPacket.dts` |
| 32 | duration | `AVPacket.duration` |
| 33 | size | `AVPacket.size` |
| 34 | key flag | `AV_PKT_FLAG_KEY` |
| 35 | corrupt flag | `AV_PKT_FLAG_CORRUPT` |
| 36 | discard flag | `AV_PKT_FLAG_DISCARD` |
| 37 | payload CRC-32 (IEEE) | `AVPacket.data` |
| 38 | skip samples at start | `AV_PKT_DATA_SKIP_SAMPLES` bytes 0-3 (0 = none) |
| 39 | skip samples at end (discard padding) | `AV_PKT_DATA_SKIP_SAMPLES` bytes 4-7 |
| 40 | seek result (ours = `BALE_DEMUX_E_*`, ffmpeg 0; the window closes) | the seek succeeded |
| 41 | landing pts (first packet of each stream after a seek) | `AVPacket.pts` |
| 42 | landing key flag | `AV_PKT_FLAG_KEY` |
| 43 | stream order: bale_demux has no packet of the stream left (ours -1 at its EOF; the window closes) | stream index |
| 44 | side data present: 1 new extradata, 2 HDR10+, 4 Matroska BlockAdditional | `AV_PKT_DATA_NEW_EXTRADATA`, `AV_PKT_DATA_DYNAMIC_HDR10_PLUS`, `AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL` |
| 45 | total size of those entries | their sizes |
| 46 | CRC-32 over those entries in that order (0 = none) | their bytes |

Side data mapping (`BaleDemux::AddPacketSideData`, which `bale_demux=2` uses as well). It follows
FFmpeg 9.1's Matroska demuxer as read from its source, not copied:

- New extradata becomes `AV_PKT_DATA_NEW_EXTRADATA` (bale_demux has none before MP4; FFmpeg's Matroska
  demuxer never adds it).
- BlockAddID 4 (ITU-T T.35): a payload starting `B5 00 3C 00 01 04` (US, Samsung, code 1, application 4) is
  HDR10+. The rest goes through `av_dynamic_hdr_plus_from_t35`, and the `AVDynamicHDRPlus` struct becomes
  `AV_PKT_DATA_DYNAMIC_HDR10_PLUS`. Other T.35 payloads add none of the compared types. FFmpeg drops the
  whole packet when an HDR10+ payload does not parse; the comparison keeps ours, so it shows as mismatches.
- Any other ID: `AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL`, the ID as 8 bytes big-endian followed by the bytes.

Known limits against FFmpeg, from what ABI 1 carries: FFmpeg handles every BlockMore (a later one of the
same type replaces the earlier), ours only the first; and outside WebM FFmpeg skips an ID other than 1 that
has no BlockAdditionMapping in the track and replaces a mapped ID with the mapping's type, which ours
cannot see. A difference in field 44 or 46 may be one of these.

### Playing (bale_demux=2)

libavformat neither opens, reads nor seeks the file; libavcodec still decodes
([demux-design.md](demux-design.md), `Source/BaleDemuxReader.h`). It applies to a seekable
`IRandomAccessStream` whose format is in `bale_demux_formats`. URI and forward-only sources, the frame grabber
and external subtitle files stay on libavformat. The shadow keys `bale_demux_packets` and
`bale_demux_seek_packets` are ignored, as are libavformat options.

The fallback is decided at open: the stream goes back to its start and libavformat opens it as without the
key. Later there is no way back; as with libavformat, bad data
counts against `SkipErrors`, and a failed read of the stream ends reading until the next seek.

    Bale demux: playing streams=%d open_ms=%lld build_ms=%lld read_bytes=%llu
    Bale demux: fallback step=%d (%d)
    Bale demux: closed packets=%lld errors=%lld seeks=%lld seek_errors=%lld resyncs=%u read_bytes=%llu

`open_ms` is `bale_demux_open`, `build_ms` the context (the probe window is read there). `errors` counts failed
reads (the end of the file is none), `resyncs` the damaged places bale_demux skipped. Fallback steps, and the code
after them:

| step | meaning | code |
|---|---|---|
| 1 | `bale_gpu.dll` or its bale_demux exports are missing | 0 |
| 2 | no stream (0), or its first 4096 bytes can't be read | 0 or `BALE_DEMUX_E_IO` |
| 3 | not a format in `bale_demux_formats` | `bale_demux_probe`'s result |
| 4 | `bale_demux_open` failed | `BALE_DEMUX_E_*` |
| 5 | building the context failed (a `context failed` line says why) | `AVERROR` |
| 6 | exception | `HRESULT` |

Limits:

- Matroska/WebM, the default of `bale_demux_formats`. The MPEG-TS bit is accepted, but TS isn't validated.
- Cover art isn't read: there is no thumbnail.
- Of the file's tags only the title is read (`FormatInfo`, `MetadataTags`).
- An HDR10+ payload that doesn't parse is left out; FFmpeg drops the packet.

No payload is copied and no thread added. Not run on the console yet.

## Packet source option (bale_packet_source)

The app can hand the wrapper a ready packet source: a C function table and an object behind it, as
`Source/huitzil_packet_source.h` (interface version 2, HuitzilAV) describes: an HLS source, or a file source for MKV
and MP4. The wrapper reads and seeks it instead of libavformat; libavcodec and the
system decoders work as before. `Source/PacketSourceReader.h` is the reader, `Source/PacketSourceContext.h` builds
the `AVFormatContext` the sample providers need.

- `bale_packet_source_api`: the address of the `huitzil_pks_api` table.
- `bale_packet_source`: the address of the `huitzil_pks_source` object.

Both are decimal, 1 to 20 digits, not zero. Only one of them, zero or anything else fails with `E_INVALIDARG`.
Unset = upstream behaviour. The values are never logged.

They apply to a create call with an `IRandomAccessStream`. The stream may be an empty placeholder: it is never read.
`bale_demux` and libavformat options are ignored. With a URI or a forward-only stream the call fails with
`E_INVALIDARG`. The frame grabber and external subtitle files ignore the keys. There is no fallback to libavformat:
when the source can't be used, the create call fails (`E_INVALIDARG`, `E_OUTOFMEMORY`, `E_ABORT` for a cancelled
source, else `E_FAIL`).

Ownership:

- The app calls `wait_open` first; the wrapper calls it again for its result, and would wait if the app hadn't.
- The app keeps its reference until the create call returns. The wrapper takes its own, and gives it back when the
  media source closes or the open fails. The app may drop its own after that.
- Packets can outlive the media source and the object. The library with the table stays loaded until they are freed.

Tracks: one stream per track, in the source's order. A file source lists every track of the file, so the stream
numbers, the audio ordinals (`bale_audio_ordinal`) and the subtitle list are the same as with libavformat.

- Read tracks: at most one video track (H.264 or HEVC, Annex B or length-prefixed; AV1 as OBUs, packaging
  `HUITZIL_PKS_NONE`), any number of audio tracks (AAC,
  AC-3, E-AC-3, DTS, TrueHD, FLAC, Opus, Vorbis, MP3, MP2, ALAC, PCM), subtitle tracks (DVD, DVB, PGS, SRT, ASS,
  WebVTT). At least one video or audio track. Every audio track is read, so switching tracks works as before.
- Tracks listed but not read (`HUITZIL_PKS_NOT_READ`): subtitle tracks stay subtitle streams that get no packets
  (the app reopens to show another one). Audio tracks (sound the source can't describe) stay audio streams without
  a codec: no decoder opens them, and `bale_audio_ordinal` counts them, as it counts a libavformat stream that
  doesn't open. Other kinds become data streams.
- Video needs its parameter sets in the extradata, in the form `packaging` states: `bale_codecpar_video`
  (bale_gpu.dll) derives profile, size and pixel format from them. AV1's extradata is the whole `av1C` record
  as libavformat sets it (marker and version byte 0x81, then the configuration OBUs with the sequence header);
  rav1g, dav1d and the system decoder read it unchanged. AAC needs a config, or ADTS packets and no
  extradata. FLAC, ALAC, Opus and Vorbis need theirs (STREAMINFO, the alac box, OpusHead, the Vorbis headers). PCM
  needs its sample size (8, 16, 24, 32; 32 or 64 for float).
- Channels: the count only; FFmpeg's default layout for it until a decoder states its own.
- Sample size: used for PCM, FLAC, ALAC, TrueHD and DTS only; for lossy sound it is a claim of the file and ignored.
  DTS has no profile here: the source states a size only when the file says lossless (MKV `A_DTS/LOSSLESS`), and
  then the fork declares S16P or S32P as FFmpeg's DTS-HD MA decoder outputs; otherwise float. Most DTS-HD MA files
  in MKV say only `A_DTS` and so play as float, which holds their 24 bits exactly.
- A packet's `trim_start` and `trim_end` become `AV_PKT_DATA_SKIP_SAMPLES`, as libavformat states encoder delay,
  Opus pre-skip and edit lists; libavcodec and the wrapper's own decoders drop those samples.

The player's zero: for a file the film's zero (`zero_us`, its first picture or audible sample, wherever it opened),
so the app opens a film at its place with the start position or `bale_start_*`. For HLS the first keyframe
(`landed_us`), not the start of the earliest track.

Checked on Linux (`bale/tests/packet-source/run.sh`, plain and with the address, undefined behaviour and thread
sanitizers) against FFmpeg itself (libavcodec 63): every sound format above except MP3 (no encoder) is encoded with FFmpeg's
encoder, read through the reader and decoded with FFmpeg's decoder from the stated parameters. The decoder's format
after opening is the format of its frames in every case, and two different trims differ by exactly the samples they
name, also for Opus and Vorbis, where a start trim replaces the lead-in the decoder drops by itself (as libavformat's
side data does). FFmpeg's TrueHD decoder drops the packets before the first major sync, the trims on them too; Bale's
own TrueHD decoder trims itself. A file with five audio tracks, unread subtitle, font and video tracks keeps its
track numbers.

Results of a read:

| result | effect |
|---|---|
| `HUITZIL_PKS_END`, `HUITZIL_PKS_END_EMPTY` | end of the stream |
| `HUITZIL_PKS_E_DATA` | retried, counted against `SkipErrors` |
| `HUITZIL_PKS_E_INTERRUPTED` | nothing: a seek interrupted the read, and the packet comes with the next one |
| any other | ends reading until a seek |

A seek interrupts a read that waits for data. One that fails (`HUITZIL_PKS_E_NOT_LISTED` or another error) keeps the
buffered packets. Closing the media source cancels the source first, so it doesn't wait for a blocked read.

    Packet source: opened container=%d streams=%d landed_us=%lld zero_us=%lld duration_us=%lld
    Packet source: open failed step=%d stream=%d (%d)
    Packet source: closed packets=%lld errors=%lld seeks=%lld seek_errors=%lld

Steps, and the code after them (0 where none is named; stream is -1 outside a track):

| step | meaning | code |
|---|---|---|
| 1 | null, too small or incomplete table, not version 2, or no object (a table without the later `window` function is accepted) | |
| 2 | `wait_open` failed | `HUITZIL_PKS_*` |
| 3 | `track` failed | `HUITZIL_PKS_*` |
| 4 | no read video or audio track, more than 1024 tracks, or a second read video track | number of tracks |
| 5 | unknown kind, codec, packaging or container, time base out of range, or no zero (`zero_us` for a file, `landed_us` for HLS) | |
| 6 | extradata missing or not in the stated form | |
| 7 | no profile, size or pixel format | `bale_codecpar_video`'s result, 0 without bale_gpu.dll |
| 8 | audio without sample rate or channels | |
| 9 | FFmpeg lacks the input format: matroska or mov for a file, both hls and mpegts for HLS (only the name is used) | |
| 10 | out of memory | |

Sized for the console's memory and slow idle RAM copies (3328 MiB per app, copies 3.6-4x slower): no payload copy
and no thread. The source's own queue comes on top of the wrapper's read-ahead.

Limits:

- Audio packets that lie wholly before zero are not heard (AAC on the console: three packets, 64 ms; the first one
  kept starts at +16.5 ms). Sound and picture stay in sync.
- Not tried on the console: MPEG-TS (Annex B, ADTS), and a create call that fails on a real source.
- A seek lands on the last keyframe at or before the target. A range (min, max) can't be stated, so a forward fast
  seek may land before its minimum.

Console (2.1.0-bale.138, Xbox Series X, HLS in fMP4): H.264 + AC-3 and HEVC + AAC 5.1 play; resume, six seeks made
by the app and a 15 s network outage passed without a stall; closing during a blocked read was back in the app in
about 2.6 s, including the test's own status calls.

`bale/tests/packet-source/run.sh` tests the reader and the context on Linux with a scripted source and a real FFmpeg
(`FFMPEG_PREFIX`), also under the address, undefined behaviour and thread sanitizers. These tests don't run in CI,
and they don't cover `FFmpegReader` or the media source.

## DVD subtitle decoder in bale_gpu

`bale_sub_dvd_decoder=1` (0..1, unset/0 = FFmpeg's `dvdsub` decoder, as upstream) decodes DVD
subtitles (VobSub, `AV_CODEC_ID_DVD_SUBTITLE`) with `bale_sub_dvd_*` ABI 1 in Bale's `bale_gpu.dll`
(Bale's own Rust decoder; contract in `Source/bale_sub_dvd.h`, loader in `Source/BaleSubDvd.h`). It
applies only to the stream that feeds Bale's bitmap subtitle sink (`bale_subtitle_sink` with
`bale_subtitle_stream`); the ImageCue path always stays on avcodec. It replaces only the decode step
in `SubtitleProviderBitmap`: the handle is created from the codec extradata (the .idx header) and the
codec context's width/height, each packet goes to `bale_sub_dvd_decode`, and an event is pushed with
the same timing rules as the avcodec path (start = packet pts + start; end = pts + end, or the packet
duration when there is no stop command, else open-ended). The canvas is the decoder's (the header's
`size:` line, else the codec size); rects go to the sink unchanged and are pushed before the next
decode. `E_DATA`/`E_SIZE` packets are dropped (first 5 logged). Every flush and seek calls
`bale_sub_dvd_reset` to drop a partly assembled SPU. The avcodec context stays open. `forced` is not
used (the avcodec path ignores `AV_SUBTITLE_FLAG_FORCED` too).

Logs `Bale subtitles: DVD stream N decoded by bale_gpu`, or `Bale subtitles: DVD stream N bale_gpu
decoder unavailable (reason), FFmpeg decodes` (exports missing, ABI not 1, `create failed`) and
FFmpeg decodes as before. Linux A/B: identical to FFmpeg 7.1 on all 289 packets of 9 fixtures (a real
DVD rip and hand-built SPUs covering forced, delayed, faded, recoloured, partly transparent and empty
subtitles); 0 panics over 500k mutated packets and CodecPrivate strings. Console untested.

## DVB subtitle decoder in bale_gpu

`bale_sub_dvb_decoder=1` (0..1, unset/0 = FFmpeg's `dvbsub` decoder, as upstream) decodes DVB
subtitles (ETSI EN 300 743, `AV_CODEC_ID_DVB_SUBTITLE`) with `bale_sub_dvb_*` ABI 1 in Bale's
`bale_gpu.dll` (Bale's own Rust decoder; contract in `Source/bale_sub_dvb.h`, loader in
`Source/BaleSubDvb.h`). Like the DVD key it applies only to the stream that feeds Bale's bitmap
subtitle sink; the ImageCue path stays on avcodec. The handle is created from the codec extradata
(CodecPrivate: page ids), each packet goes to `bale_sub_dvb_decode`, and an event is pushed with the
avcodec path's timing: start = packet pts (+0); end = pts + page_time_out, or the packet duration when
the time-out is 0, else open-ended. An event with no rects is pushed as a clear, as the avcodec path
pushes FFmpeg's empty subtitle. The canvas is the decoder's (display definition, else 720x576). `NONE`
(state-only packets) pushes nothing; `E_DATA`/`E_SIZE` packets are dropped (first 5 logged), segments
before the bad one stay applied. Every flush and seek calls `bale_sub_dvb_reset`, dropping page,
region, CLUT and display-definition state; after a seek the next full page repaints. There is no forced flag.

Logs `Bale subtitles: DVB stream N decoded by bale_gpu`, or `Bale subtitles: DVB stream N bale_gpu
decoder unavailable (reason), FFmpeg decodes`. Linux A/B against FFmpeg 9.0.2: 640 of 656 packets in
32 fixtures identical (a real broadcast sample and hand-built sets); the other 16 are four deliberate
standard-following differences listed in the header (default CLUT instead of a grey ramp, last
reduced CLUT entry applied, non-modifying-colour pixels keep x advancing, canvas always the display
definition or 720x576). Console untested.

## PGS subtitle decoder in bale_gpu

`bale_sub_pgs_decoder=1` (0..1, unset/0 = FFmpeg's `pgssub` decoder, as upstream) decodes PGS (Blu-ray)
subtitles inside films (`AV_CODEC_ID_HDMV_PGS_SUBTITLE`, Matroska and MPEG-TS segments without the `.sup`
header) with `bale_sub_pgs_*` ABI 1 in Bale's `bale_gpu.dll` (Bale's own Rust decoder; contract in
`Source/bale_sub_pgs.h`, loader in `Source/BaleSubPgs.h`). Like the DVD and DVB keys it applies only to the
stream that feeds Bale's bitmap subtitle sink; the ImageCue path stays on avcodec. Each packet goes to
`bale_sub_pgs_decode` (also segments without a pts); an event starts at the set's display time, the pts of the
packet that began with its presentation composition segment (0x16), else the completing packet's, and stays
open-ended until the next event, which may be a clear (no rects). In Matroska a packet holds the whole set; in
MPEG-TS each segment is a packet and the END segment's time may lie before the composition's (bale.153). The canvas is
the set's composition size. Forced flags are not used: every object is shown, as with pgssub's default. `NONE`
pushes nothing; `E_DATA`/`E_SIZE` sets are dropped (first 5 logged). Every flush and seek calls
`bale_sub_pgs_reset`, dropping the epoch's objects, palettes and windows.

Logs `Bale subtitles: PGS stream N decoded by bale_gpu`, or `Bale subtitles: PGS stream N bale_gpu decoder
unavailable (reason), FFmpeg decodes`. Console untested.

## Undecoded subtitle packets to bale_gpu

`bale_sub_packets=1` (0..1, unset/0 = off) hands every packet of a PGS, DVD or DVB stream that feeds Bale's
bitmap subtitle sink to `bale_sub_packets_push` (ABI 1 in `bale_gpu.dll`, mirrored in `Source/BaleSubPackets.h`)
as it is, also packets without a pts, so the app's decoder (HuitzilAV's subtitle crate) decodes and times them.
No decoder of bale_gpu or FFmpeg runs for such a stream. Each packet carries the stream's setup bytes, its pts and
duration in microseconds on the media timeline (`INT64_MIN` / 0 if unknown) and the video size; a flush still
calls `bale_sub_bitmap_flush`. It takes precedence over `bale_sub_pgs_decoder`, `bale_sub_dvd_decoder` and
`bale_sub_dvb_decoder`, which apply when the exports are missing. Logs `Bale subtitles: stream N packets go to
bale_gpu undecoded (codec C)` or `... packet route unavailable (reason), decoded here`; a refused push logs its
HRESULT (first 5). Console untested.

`bale_codecpar=1` (0..1, unset/0 = upstream: nothing is called; 2 is reserved for "use bale_gpu's
values") is a shadow check of Bale's Rust video parameter parser, `bale_codecpar_video` ABI 1 in
`bale_gpu.dll` (contract in `Source/bale_codecpar.h`, seam in `Source/BaleCodecPar.h`). At open, after
`avformat_find_stream_info`, each video stream (not attached pictures) is parsed once, just before
`CreateVideoStream`, and compared field by field with FFmpeg's codecpar. Nothing changes: FFmpeg's
values, the route and the pool size stay as they are. Inputs: the extradata, and a container
description from the AVStream (codec, size, stream SAR, `avg_frame_rate` except for raw elementary
streams, coded side data mastering display / content light / Dolby Vision configuration, the latter
re-serialised as a dvcC record). Colour, chroma siting and field order are passed as not stated, so the
parser's bitstream values are compared. No keyframe is passed (`first_frame` NULL): the packets
`avformat_find_stream_info` buffered are not reachable through FFmpeg's public API and reading one
would disturb playback, so streams with in-band-only parameter sets (avc3/hev1, Annex B) report
`result=-2` and compare nothing. `bale_codecpar_keyframe` is not used yet.

Log lines (numbers only):

```
Bale codecpar: stream=%d no keyframe passed (first_frame NULL)
Bale codecpar: mismatch stream=%d field=%d ours=%lld ffmpeg=%lld
Bale codecpar: stream=%d result=%d compared=%d mismatches=%d expected=%d us=%lld
Bale codecpar: unavailable (reason)            (once per process: bale_gpu not loaded, exports missing, ABI version not 1)
```

`result` is the call's return (0 OK, -1 E_ARG, -2 E_DATA, -3 E_UNSUPPORTED; nothing is compared below
0), `us` the call time in microseconds. A field is compared only when the parser marks it valid and
FFmpeg states a value.

| id | field | FFmpeg side |
|---|---|---|
| 1 | codec | `codec_id` |
| 2, 3 | profile, level | `profile`, `level` |
| 4, 5 | width, height | `width`, `height` |
| 6, 7 | SAR num, den (reduced) | stream SAR, else codecpar SAR |
| 8, 9 | frame rate num, den (reduced) | `framerate`, else `avg_frame_rate` |
| 10 | bit depth | pix_fmt luma depth, else `bits_per_raw_sample` |
| 11 | chroma format (0 mono, 1 4:2:0, 2 4:2:2, 3 4:4:4) | pix_fmt |
| 12–15 | primaries, transfer, matrix, range | `color_primaries`, `color_trc`, `color_space`, `color_range` |
| 16, 17 | chroma location, field order | `chroma_location`, `field_order` |
| 18 | NAL length size | avcC/hvcC `lengthSizeMinusOne + 1`, 0 = Annex B |
| 19 | DPB size | the wrapper's C++ walker `D3D11DecoderPoolSize::DecodedPictureBuffer` (when it reads one) |
| 20 | reorder frames | `video_delay` |
| 21–31 | has mastering, primaries R x,y G x,y B x,y white x,y (0.00002), max, min (0.0001 cd/m²) | coded side data |
| 32–34 | has CLL, MaxCLL, MaxFALL | coded side data |
| 35–43 | has DV, version major, minor, profile, level, rpu, el, bl, compat id | `AV_PKT_DATA_DOVI_CONF` (only when present) |

Expected differences (FFmpeg conventions; counted in `expected=`, not logged): bit depth when FFmpeg
has no pix_fmt and `bits_per_raw_sample` is 0 (set for H.264 only); VP9 level (FFmpeg -99); frame rate
25/1 of raw elementary streams (FFmpeg's assumption); raw HEVC field order (FFmpeg unknown). FFmpeg
also copies container HDR metadata onto frames; frame-level values are not compared at open. Not
compared: coded size (codecpar has none), the display matrix (no slot in ABI 1; a demuxer field).
Linux A/B of the parser against ffprobe: 56 files, 1135 comparisons, no unexplained difference.
Console untested.

## In-band caption packet tap

`bale_cc_sink=<token>` (decimal, 1..999999999; unset = off) hands every compressed packet of a
H.264, HEVC or MPEG-2 video stream to Bale's caption decoder in `bale_gpu.dll`, which parses A/53
cc_data (SEI) or GA94 user data, reorders by PTS, decodes CEA-608/708 and renders. The fork parses
nothing (`Source/BaleCaptionSink.h`). ABI 1, resolved with `LoadPackagedLibrary`/`GetProcAddress`:

```c
uint32_t bale_cc_abi_version(void);  /* must be 1 */
int32_t  bale_cc_push(uint64_t token, const uint8_t *data, size_t len, int64_t pts_100ns,
                      uint32_t codec, uint32_t nal_length_size);
int32_t  bale_cc_flush(uint64_t token);
```

- `codec`: 1 H.264, 2 HEVC, 3 MPEG-2 (other codecs are not tapped).
- `nal_length_size`: 1, 2 or 4 for length-prefixed H.264/HEVC (from avcC/hvcC, MP4/MKV); 0 for
  Annex B (MPEG-TS, raw) and MPEG-2.
- `pts_100ns`: the packet's PTS on the timeline of the `MediaStreamSample` timestamps (start offset
  and stream delay applied); `INT64_MIN` when the packet has none. Packets arrive in decode order.
- `data` is the demuxed packet, read-only and valid only during the call.
- Where: `MediaSampleProvider::GetNextPacket`, as a provider takes the packet for decoding, so every
  route (system decoder, d3d11va, software, GPU decoder) is covered and a buffered seek hands the
  kept packets again. Called on the sample thread (or a GPU decoder's feeder thread): return quickly,
  never block, never call back into the player.
- `bale_cc_flush` on every flush of the stream: seek, stream switch, close.
- Off: one compare per packet, no copy, no call. A missing export or another ABI version logs
  `Bale captions: sink unavailable; tap off` once. Each tapped stream logs `Bale captions: tap on
  (codec N nal_length_size N)` and, when it closes, `Bale captions: tap closed (packets=N flushes=N)`.
- Frame grabbers are never tapped. A remount is a new media source: pass the key again.
- Console (bale.84, Bale 0.1.790/791, 2026-11-26), as Bale reported it: the tap worked on the six
  cea608 test clips (H.264 in MP4, MKV and TS); it logged `tap on (codec 1 nal_length_size 4)`, and the
  packet and flush counts were as expected.

## Audio tap (debug)

When Bale's `bale_gpu.dll` exports `bale_audio_tap_*` (ABI 1, `Source/bale_audio_tap.h`, copied unchanged from
Bale) and arms point 1 (PRE), every PCM audio sample the wrapper hands to Media Foundation is copied
to bale_gpu: the exact samples and timestamp Media Foundation gets, converted to interleaved float for
the copy only (S16 /32768, S32 /2^31, U8 (x-128)/128, float as is), with channels, rate, channel mask
and the container stream index the samples were decoded from (`Source/BaleAudioTap.h`).

```c
uint32_t bale_audio_tap_abi_version(void);  /* must be 1 */
int32_t  bale_audio_tap_armed(uint32_t point);
int32_t  bale_audio_tap_write(uint32_t point, const float *pcm, uint32_t frames, uint32_t channels,
                              uint32_t sample_rate, uint64_t channel_mask, int64_t pts_100ns,
                              uint32_t stream_index);
int32_t  bale_audio_tap_event(uint32_t point, uint32_t kind, int64_t pts_100ns, uint32_t stream_index);
```

- Where: `UncompressedAudioSampleProvider::SetSampleProperties`, called by
  `MediaSampleProvider::GetNextSample` for every sample it returns, so the FFmpeg and Bale decoders,
  bale_swr, UniformPcm and feed-switched tracks are covered. Compressed (passthrough) audio is not.
- Events: 1 (discontinuity) once per seek in `OnStarting`, at the requested position; 2 (track switch)
  in `SwitchAudioFeed` (continue position, new stream) and on a Media Foundation audio switch (old
  track's last sample time, new stream).
- No key: `bale_audio_tap_armed` is the switch. Off or missing exports: one call per sample, no copy,
  no allocation. Armed: one extra copy per audio sample (debug only). Failed calls log
  `Bale audio tap: bale_gpu rejected a tap call` once per process.
- Carries no media identifiers (no URLs, paths or titles), only PCM, numbers and stream indexes.

## Console evidence (Xbox Series X, app mode, SDR display)

Measured through Bale's debug server; full notes are in Bale's `docs/player-plan.md`.

- d3d11va (`VideoDecoderMode.Automatic`) decodes HEVC Main10 and VP9 profile 2 as P010, including
  4K and Dolby Vision profile 8.1 (RPUs ignored), in real time. The Xbox media pipeline does no
  HDR-to-SDR conversion of tagged P010 on an SDR display, so `bale_tonemap` is needed there.
- `bale_tonemap=1` (BT.2390, 1000-nit peak, 100-nit white) against the Silo server's transcode,
  luma min/p1/p50/p99/max and saturation: 1080p HDR10 HEVC 0/4/62/169/218, 0.62 vs server
  0/4/61/177/223, 0.60 (untone-mapped 0/6/69/128/154, 0.40); 1080p HDR10+ base layer
  0/9/32/147/164, 0.62 vs 0/9/32/149/166, 0.61. Hable (`2`) is darker (max 198). bale_gpu's
  self-test passes on the console. Other sources (e.g. BT.709 SDR) log `request ignored` and play unchanged.
- HLG (frame transfer 18 on BT.2020) through the same stage looks correct on the console (bale.29).
- Bit depth (bale.42, Bale 0.1.659): 10-bit 4:2:2 and 4:2:0 software decode → P010; 8-bit
  4:2:2 and full-range → NV12; the tone-map and SDR downscale routes deliver marked P010
  1920x1080 at 4K sources, accepted by Bale's guard, 0 drops.
- Display-sized output (bale.38–40): 4K HDR tone-mapped and 4K SDR VP9 (unspecified tags)
  downscaled to 1920x1080 by the stage each survived 40 opens, where Media Foundation's own
  4K SDR downscale died at about 23.
- rav1g AV1 (bale.54, rav1g v0.4.0-alpha.1, Bale 0.1.680, 1080p 23.976 10-bit film, 4 units in
  flight): 23.95–23.99 fps, 0 dropped, delivery ~24.1/s; 40 back-to-back seeks in 46 s; 20
  stop/start cycles, every pool released and every D3D11 device destroyed; clean end of stream;
  memory 804 MiB playing, 338 MiB idle, no growth across 21 opens. Units in flight 2/3 gave
  22.6–23.5/24.0–24.3 frames/s. First run (bale.44–45): a null codec descriptor crash and a pool
  deadlock (MF held decoder images), both fixed.
- GPU cost of the stage (slice copy included): about 20 points of 3D-engine use, about 8 ms per
  4K24 frame (HEVC and VP9 alike); CPU unchanged.
- Stream side data (c3a9adb, 2c08f7c): MaxCLL/MaxFALL 4057/321 and mastering 1000/0.0001 nits
  now match Windows' own MKV source (previously garbage, then a truncated minimum).
- Memory: with `hevcPlayback` the app has one 3328 MiB heap that includes GPU memory
  (`GetExtendedMemoryInfo` graphics partition 0/0). 1080p HEVC uses ~0.6–0.7 GiB, 4K VP9 HDR
  1.2–1.3 GiB; no growth over 5-minute runs on either d3d11va build.
- `bale_compressed_color_info=1` (with HDR colour info enabled): 4K HDR10 VP9 reaches the system
  decoder with PQ, BT.2020, MaxCLL and mastering attributes (previously none).
- Not yet verified: the display-matrix rotation fix, and what `bale_compressed_color_info` changes
  on an HDR TV (the test display is SDR).

## Cut a release

Choose a fresh version (the first fork build is `2.1.0-bale.23`):

```sh
gh workflow run bale-wrapper.yml -R getbale/bale-ffmpeginteropx -f version=2.1.0-bale.N -f publish=true
```

Use `-f publish=false` (the default) for a full dry run: it builds and uploads the
same artifacts without creating a tag or release. `publish=true` refuses a tag
already present in either this fork or `getbale/bale-for-silo`, where older wrapper
releases live. Releases are immutable: never replace an asset or reuse a version.
Only the publish job has repository write permission. Publishing here does not
update Bale's consumer version or SHA256 pin.

## Source guard and upstream merges

[`ffmpeginteropx-wrapper.json`](ffmpeginteropx-wrapper.json) pins the original
package, SDK, toolset, library version and last merged `upstream_base`. The base
must be an ancestor of HEAD, and the checkout must be clean (including staged and
untracked files). The diff from that base to HEAD may touch only:

- `.cpp` and `.h` files under `Source/`, including nested directories.
- Fork-owned `bale/**`, `.github/workflows/bale-*.yml`, `AGENTS.md`, `NOTICE` and `README.md`.

IDL, project files, `packages.config`, `Build/` and all other upstream files are
protected. Renames check both the old and new paths. API/ABI changes need a
separate projection/package design, not an exception to the guard.

To merge upstream, fetch `upstream`, merge `upstream/master`, and bump
`upstream_base` in the wrapper pin to that merged upstream commit in the same
push. Review the merge and keep the public WinRT API compatible with the retained
2.1.0 projection. The guard checks the fork's changes relative to the new base;
it does not approve upstream changes on your behalf.

Native FFmpeg is still built and released in
[`getbale/bale-for-silo`](https://github.com/getbale/bale-for-silo).
[`ffmpeg-native.json`](ffmpeg-native.json) retains its native build provenance,
including its independent `upstream_commit`. The wrapper downloads that exact
release package and verifies its SHA256 and embedded dav1d version; it never
builds FFmpeg, restores upstream FFmpeg packages, or checks out `Libs` submodules.
