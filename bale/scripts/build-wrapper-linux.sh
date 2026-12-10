#!/usr/bin/env bash
# Local Linux build of FFmpegInteropX.dll (Release_UWP, x64) with clang-cl and lld-link.
#
# A compile check for development, not a release path: GitHub Actions (bale-wrapper.yml, MSVC)
# stays the only source of published wrapper packages. The script compiles the same Source/*.cpp
# files the vcxproj compiles, with the vcxproj's settings translated to clang-cl, and links the DLL.
# It never edits the vcxproj, the IDL, packages.config or anything outside its own output folder.
#
# Usage: bale/scripts/build-wrapper-linux.sh [--compile-only] [--clean] [-- <ninja args>]
#   --compile-only  compile every source but skip resources and link
#   --clean         delete the output folder before building
#   ninja args      e.g. `-- Source/FFmpegMediaSource.obj` to compile one file (paths are relative
#                   to the output folder; see build.ninja there)
#
# Environment (see "Local Linux build" in bale/README.md):
#   BWL_TOOLS        downloads, cppwinrt build and extracted packages, reused between builds
#                    (default: ${XDG_CACHE_HOME:-$HOME/.cache}/bale-wrapper-linux; put it on a big disk)
#   BWL_OUT          build output (default: $BWL_TOOLS/out)
#   BWL_XWIN_SYSROOT xwin sysroot with Windows SDK 10.0.26100 and CRT headers/libs
#                    (default: $UWPLB_XWIN_SYSROOT from uwp-linux-build's config)
#   BWL_IMAGE        podman image with clang-cl, lld-link and llvm-rc
#                    (default: $UWPLB_XWIN_IMAGE, else localhost/uwplb-xwin:latest)
#   BWL_JOBS         parallel compiles (default: 4)
#   BWL_MEM          memory declared to the launcher and set as the container's memory limit
#                    (default: 512M per job plus 1G; a clean -j4 build peaked at about 0.7G)
#   BWL_LAUNCHER     command prefix for the container run; {mem} becomes BWL_MEM
#                    (default: "heavy-run --mem {mem} --" when heavy-run is on PATH, else none)
#   BWL_DEBUG_INFO   1 adds CodeView debug info (/Z7) and a PDB (default: 0)
#   BWL_LTO          1 compiles with ThinLTO, like /GL of the MSVC Release build (default: 0)
set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$script_dir/../.." && pwd)

compile_only=0
clean=0
ninja_args=()
while (($#)); do
    case $1 in
        --compile-only) compile_only=1 ;;
        --clean) clean=1 ;;
        --) shift; ninja_args=("$@"); break ;;
        -h|--help) sed -n '2,32p' "${BASH_SOURCE[0]}"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
    shift
done

die() { echo "build-wrapper-linux: $*" >&2; exit 1; }
log() { echo "build-wrapper-linux: $*" >&2; }

# --- Pins --------------------------------------------------------------------------------------
# C++/WinRT: the version packages.config pins, built from source for Linux.
cppwinrt_version=2.0.230524.4
cppwinrt_commit=0e740b1bae4578ce0c5b2ff9b7778fee167160e7
# microsoft/winmd headers at the commit cppwinrt's CMakeLists.txt pins.
winmd_commit=0f1eae3bfa63fa2ba3c2912cbfe72a01db94cc5a
# Windows SDK 10.0.26100 metadata (per-contract winmds, as in the SDK's References folder).
contracts_version=10.0.26100.1
contracts_sha256=933d0aee3bf2ec5ad04d2e19d27609a95eecec4d3ff0f50b222e2e3931819ef9
# Store (app container) CRT import libraries: link against *_APP.dll like the MSVC UWP build.
# xwin ships only the desktop CRT libs. 14.44 matches the CRT headers of the VS 17 xwin sysroot.
store_crt_id=Microsoft.VC.14.44.17.14.CRT.x64.Store.base
store_crt_url=https://download.visualstudio.microsoft.com/download/pr/67cf767c-5e71-47c2-a54a-cd5631e28942/9135b03c0df53c7a0aa9bef7230a1c2ff4263a0ee7baa7e419d034f484f6bb56/Microsoft.VC.14.44.17.14.CRT.x64.Store.base.vsix
store_crt_sha256=9135b03c0df53c7a0aa9bef7230a1c2ff4263a0ee7baa7e419d034f484f6bb56
ninja_version=1.12.1
ninja_sha256=6f98805688d19672bd699fbbfa2c2cf0fc054ac3df1f0e6a47664d963d530255

for tool in git curl jq unzip sha256sum iconv podman g++; do
    command -v "$tool" >/dev/null || die "$tool is required"
done

# Native FFmpeg and the original 2.1.0 package (for its winmd) come from the fork's own pins.
native_json=$repo/bale/ffmpeg-native.json
wrapper_json=$repo/bale/ffmpeginteropx-wrapper.json
native_version=$(jq -er .version "$native_json")
native_tag=$(jq -er .release_tag "$native_json")
native_sha256=$(jq -er .sha256 "$native_json")
orig_id=$(jq -er .original_package_id "$wrapper_json")
orig_version=$(jq -er .original_package_version "$wrapper_json")
orig_sha256=$(jq -er .original_package_sha256 "$wrapper_json")
library_version=$(jq -er .library_version "$wrapper_json")
windows_sdk=$(jq -er .windows_sdk "$wrapper_json")
[[ $windows_sdk == 10.0.26100.0 ]] || die "wrapper pin moved to SDK $windows_sdk; update contracts_version"

tools=${BWL_TOOLS:-${XDG_CACHE_HOME:-$HOME/.cache}/bale-wrapper-linux}
out=${BWL_OUT:-$tools/out}
sysroot=${BWL_XWIN_SYSROOT:-${UWPLB_XWIN_SYSROOT:-}}
image=${BWL_IMAGE:-${UWPLB_XWIN_IMAGE:-localhost/uwplb-xwin:latest}}
jobs=${BWL_JOBS:-4}
mem=${BWL_MEM:-$((jobs * 512 + 1024))M}
[[ -n $sysroot ]] || die "set BWL_XWIN_SYSROOT (or UWPLB_XWIN_SYSROOT) to an xwin sysroot"
[[ -d $sysroot/crt/include && -d $sysroot/sdk/include/um ]] || die "not an xwin sysroot: $sysroot"
[[ $jobs =~ ^[1-9][0-9]*$ ]] || die "BWL_JOBS must be a positive number"

if [[ -n ${BWL_LAUNCHER+x} ]]; then
    launcher=${BWL_LAUNCHER//\{mem\}/$mem}
elif command -v heavy-run >/dev/null; then
    launcher="heavy-run --mem $mem --"
else
    launcher=""
fi

mkdir -p "$tools/downloads"

# fetch <url> <sha256> <file name>: download into the cache once and verify the hash every time.
fetch() {
    local url=$1 sha=$2 dest=$tools/downloads/$3
    if [[ ! -f $dest ]]; then
        log "downloading $3"
        curl -fsSL --retry 3 -o "$dest.part" "$url"
        mv "$dest.part" "$dest"
    fi
    local actual
    actual=$(sha256sum "$dest" | cut -d' ' -f1)
    [[ $actual == "$sha" ]] || die "$3: SHA256 $actual, expected $sha"
    printf '%s\n' "$dest"
}

# extract <archive> <dir>: unzip once; a .done marker records a complete extraction.
extract() {
    local archive=$1 dir=$2
    [[ -f $dir/.done ]] && return 0
    rm -rf "$dir"
    mkdir -p "$dir"
    unzip -q -o "$archive" -d "$dir"
    touch "$dir/.done"
}

# --- cppwinrt for Linux ------------------------------------------------------------------------
cppwinrt_dir=$tools/cppwinrt-$cppwinrt_version
cppwinrt=$cppwinrt_dir/bin/cppwinrt
if [[ ! -x $cppwinrt ]]; then
    log "building cppwinrt $cppwinrt_version for Linux"
    rm -rf "$cppwinrt_dir"
    mkdir -p "$cppwinrt_dir/bin"
    git -c advice.detachedHead=false clone -q --depth 1 -b "$cppwinrt_version" https://github.com/microsoft/cppwinrt "$cppwinrt_dir/src"
    [[ $(git -C "$cppwinrt_dir/src" rev-parse HEAD) == "$cppwinrt_commit" ]] || die "cppwinrt tag moved"
    git init -q "$cppwinrt_dir/winmd"
    git -C "$cppwinrt_dir/winmd" fetch -q --depth 1 https://github.com/microsoft/winmd "$winmd_commit"
    git -C "$cppwinrt_dir/winmd" checkout -q FETCH_HEAD
    # Same two steps as its CMakeLists.txt: the prebuild tool embeds strings/*.h into strings.cpp.
    # shellcheck disable=SC2086 # launcher is a command prefix
    $launcher g++ -std=c++17 -O2 -I"$cppwinrt_dir/src/cppwinrt" -DCPPWINRT_VERSION_STRING="\"$cppwinrt_version\"" -o "$cppwinrt_dir/bin/cppwinrt-prebuild" \
        "$cppwinrt_dir/src/prebuild/main.cpp"
    "$cppwinrt_dir/bin/cppwinrt-prebuild" "$cppwinrt_dir/src/strings" "$cppwinrt_dir/bin"
    # shellcheck disable=SC2086
    $launcher g++ -std=c++17 -O2 -I"$cppwinrt_dir/bin" -I"$cppwinrt_dir/src/cppwinrt" -I"$cppwinrt_dir/winmd/src" \
        -DCPPWINRT_VERSION_STRING="\"$cppwinrt_version\"" -o "$cppwinrt.part" \
        "$cppwinrt_dir/src/cppwinrt/main.cpp" "$cppwinrt_dir/bin/strings.cpp" -lpthread
    mv "$cppwinrt.part" "$cppwinrt"
fi

# --- Pinned inputs -----------------------------------------------------------------------------
native_nupkg=$(fetch "https://github.com/getbale/bale-for-silo/releases/download/$native_tag/FFmpegInteropX.UWP.FFmpeg.$native_version.nupkg" \
    "$native_sha256" "FFmpegInteropX.UWP.FFmpeg.$native_version.nupkg")
orig_lower=$(tr '[:upper:]' '[:lower:]' <<<"$orig_id")
orig_nupkg=$(fetch "https://api.nuget.org/v3-flatcontainer/$orig_lower/$orig_version/$orig_lower.$orig_version.nupkg" \
    "$orig_sha256" "$orig_id.$orig_version.nupkg")
contracts_nupkg=$(fetch "https://api.nuget.org/v3-flatcontainer/microsoft.windows.sdk.contracts/$contracts_version/microsoft.windows.sdk.contracts.$contracts_version.nupkg" \
    "$contracts_sha256" "Microsoft.Windows.SDK.Contracts.$contracts_version.nupkg")
store_vsix=$(fetch "$store_crt_url" "$store_crt_sha256" "$store_crt_id.vsix")

native_dir=$tools/ffmpeg-native-$native_version
orig_dir=$tools/$orig_id.$orig_version
contracts_dir=$tools/sdk-contracts-$contracts_version
store_dir=$tools/$store_crt_id
extract "$native_nupkg" "$native_dir"
extract "$orig_nupkg" "$orig_dir"
extract "$contracts_nupkg" "$contracts_dir"
extract "$store_vsix" "$store_dir"

if [[ -n ${BWL_NINJA:-} ]]; then
    ninja=$BWL_NINJA
else
    ninja_zip=$(fetch "https://github.com/ninja-build/ninja/releases/download/v$ninja_version/ninja-linux.zip" \
        "$ninja_sha256" "ninja-$ninja_version-linux.zip")
    extract "$ninja_zip" "$tools/ninja-$ninja_version"
    ninja=$tools/ninja-$ninja_version/ninja
fi

winmd=$orig_dir/lib/uap10/FFmpegInteropX.winmd
sdk_winmds=$contracts_dir/ref/netstandard2.0
store_lib=$(find "$store_dir" -type d -path '*/lib/x64/store' | head -n 1)
[[ -f $winmd ]] || die "original package has no winmd"
[[ -n $store_lib && -f $store_lib/msvcrt.lib ]] || die "store CRT libs not found"
native_include=$native_dir/include
native_lib=$native_dir/runtimes/win-x64/native

# --- Output folder and projection ------------------------------------------------------------
((clean)) && rm -rf "$out"
mkdir -p "$out"
gen=$out/gen
# The component winmd is the original 2.1.0 one: the IDL is frozen, and CI checks that its own
# MIDL output has the same public types. Regenerate only when an input changes.
stamp="cppwinrt=$cppwinrt_version contracts=$contracts_version winmd=$orig_sha256"
if [[ ! -f $gen/.stamp || $(<"$gen/.stamp") != "$stamp" ]]; then
    log "generating the C++/WinRT projection"
    rm -rf "$gen"
    mkdir -p "$gen"
    # Platform projection, then the component (CppWinRT.targets: -overwrite -name $(RootNamespace)
    # -pch pch.h -prefix -comp sources -opt; CppWinRTOptimized=true in the vcxproj).
    "$cppwinrt" -in "$sdk_winmds" -out "$gen" >/dev/null
    "$cppwinrt" -overwrite -name FFmpegInteropX -pch pch.h -prefix -comp "$gen/sources" -opt \
        -in "$winmd" -ref "$sdk_winmds" -out "$gen" >/dev/null
    printf '%s' "$stamp" >"$gen/.stamp"
fi

# Small shims for differences between this toolchain and MSVC on Windows; each is written only
# when its content changes, so ninja doesn't rebuild everything.
shim=$out/shim
mkdir -p "$shim"
put() { local f=$shim/$1; cat >"$f.new"; cmp -s "$f.new" "$f" 2>/dev/null || mv "$f.new" "$f"; rm -f "$f.new"; }
# winres.h belongs to ATL/MFC, which xwin doesn't ship; the rc file only needs winresrc.h from it.
put winres.h <<'EOF_H'
#pragma once
#include <winresrc.h>
#ifndef IDC_STATIC
#define IDC_STATIC (-1)
#endif
EOF_H
# The STL's <cstdlib> names getenv and system, which the UCRT declares only for desktop apps.
# MSVC accepts that for WINAPI_FAMILY_APP; clang-cl doesn't, so declare them as the UCRT would.
put msvc-compat.h <<'EOF_H'
#pragma once
#include <corecrt.h>
#ifndef _CRT_USE_WINAPI_FAMILY_DESKTOP_APP
extern "C" {
_DCRTIMP char* __cdecl getenv(char const* _VarName);
_DCRTIMP int __cdecl system(char const* _Command);
}
#endif
EOF_H

src=$repo/Source
includes=(/I"$gen" /I"$src" /I"$native_include")
sysdirs=("$sysroot/crt/include" "$sysroot/sdk/include/ucrt" "$sysroot/sdk/include/um"
    "$sysroot/sdk/include/shared" "$sysroot/sdk/include/winrt")

# Windows file systems ignore case; Linux doesn't. Link each #include whose spelling differs only
# in case from an existing header (e.g. "AVCodecContextHelpers.h", <Mfapi.h>) into the shim dir.
mkdir -p "$shim/case"
find "$shim/case" -mindepth 1 -delete
search=("$src" "$gen" "$native_include" "${sysdirs[@]}")
while IFS= read -r name; do
    found=0
    for dir in "${search[@]}"; do [[ -e $dir/$name ]] && { found=1; break; }; done
    ((found)) && continue
    for dir in "${search[@]}"; do
        sub=$(dirname "$name")
        [[ -d $dir/$sub ]] || continue
        match=$(find "$dir/$sub" -maxdepth 1 -type f -iname "$(basename "$name")" -print -quit)
        if [[ -n $match ]]; then
            mkdir -p "$shim/case/$sub"
            ln -s "$match" "$shim/case/$name"
            break
        fi
    done
done < <(grep -hoE '^[[:space:]]*#[[:space:]]*include[[:space:]]*["<][^">]+[">]' "$src"/*.cpp "$src"/*.h |
    sed -E 's/.*["<]([^">]+)[">]/\1/' | sort -u)

# --- Sources from the vcxproj ----------------------------------------------------------------
mapfile -t sources < <(grep -oE '<ClCompile Include="[^"$]+\.cpp"' "$src/FFmpegInteropX.vcxproj" |
    sed -E 's/.*Include="([^"]+)"/\1/')
((${#sources[@]} > 0)) || die "no ClCompile items found in the vcxproj"
# shellcheck disable=SC2016 # a literal MSBuild property
grep -q 'ClCompile Include="$(GeneratedFilesDir)module.g.cpp"' "$src/FFmpegInteropX.vcxproj" ||
    die "vcxproj no longer compiles module.g.cpp; update this script"

# --- Flags (Release_UWP x64 of FFmpegInteropX.vcxproj and its imports) ------------------------
# Defines: the vcxproj (_WINRT_DLL, NDEBUG, UWP), the app-container toolset props
# (WINAPI_FAMILY_APP, __WRL_NO_DEFAULT_LIB__), DynamicLibrary (_WINDLL), CharacterSet Unicode.
defines=(/D_WINRT_DLL /DNDEBUG /DUWP /DWINAPI_FAMILY=WINAPI_FAMILY_APP /D__WRL_NO_DEFAULT_LIB__
    /D_WINDLL /D_UNICODE /DUNICODE)
# As in the CI build's compiler command line (recorded in its PDB), minus /Zi, /GL and /MP.
cflags=(/nologo /c --target=x86_64-pc-windows-msvc -fms-compatibility-version=19.44
    /W4 /O2 /Oi /Oy- /Gy /GS /EHsc /MD /std:c++20 /Zc:wchar_t /Zc:forScope /Zc:inline
    /fp:precise /bigobj
    # MSVC inlines 16-byte compare-exchange on x64 (C++/WinRT's weak-ref counts use it); clang
    # needs cmpxchg16b enabled or it calls a libatomic helper that Windows doesn't have.
    -mcx16
    # The case-alias links below are deliberate; don't warn about each of them.
    -Wno-nonportable-include-path)
[[ ${BWL_DEBUG_INFO:-0} == 1 ]] && cflags+=(/Z7)
# clang-cl accepts /GL but ignores it; ThinLTO is its equivalent of MSVC's /GL + /LTCG.
[[ ${BWL_LTO:-0} == 1 ]] && cflags+=(-flto=thin)
includes+=(/I"$shim/case" /FI"$shim/msvc-compat.h")
sysincludes=()
for dir in "${sysdirs[@]}"; do sysincludes+=(/imsvc"$dir"); done

# AdditionalDependencies (vcxproj, CppWinRT.targets, FFmpeg targets). App-container links take
# WindowsApp.lib instead of kernel32/ole32 and the store CRT before the desktop one.
libs=(avcodec.lib avdevice.lib avfilter.lib avformat.lib avutil.lib swresample.lib swscale.lib
    shcore.lib runtimeobject.lib mfuuid.lib dxguid.lib WindowsApp.lib)
ldflags=(/nologo /DLL /MACHINE:X64 /SUBSYSTEM:CONSOLE /APPCONTAINER /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA
    /OPT:REF /OPT:ICF /DEF:"$out/patched/FFmpegInteropX.def" /NODEFAULTLIB:kernel32.lib /NODEFAULTLIB:ole32.lib
    /LIBPATH:"$store_lib" /LIBPATH:"$sysroot/crt/lib/x86_64" /LIBPATH:"$sysroot/sdk/lib/um/x86_64"
    /LIBPATH:"$sysroot/sdk/lib/ucrt/x86_64" /LIBPATH:"$native_lib")
if [[ ${BWL_DEBUG_INFO:-0} == 1 ]]; then ldflags+=(/DEBUG /PDB:FFmpegInteropX.pdb); fi
rcflags=(/nologo /C 65001 /I"$src" /I"$shim" /I"$sysroot/sdk/include/um" /I"$sysroot/sdk/include/shared"
    /I"$sysroot/crt/include" /I"$sysroot/sdk/include/ucrt"
    /DLIB_VERSION_NUM="${library_version//./,}" /DLIB_VERSION_STR="\"$library_version\"")

# ninja escaping: '$' -> '$$', and ' ' / ':' in paths must be escaped in build edges.
q() { local a out_s=""; for a in "$@"; do out_s+=" $(printf '%q' "$a" | sed 's/\$/$$/g')"; done; printf '%s' "${out_s# }"; }
p() { printf '%s' "$1" | sed -e 's/\$/$$/g' -e 's/ /$ /g' -e 's/:/$:/g'; }

# MSVC-only constructs in upstream sources that clang-cl rejects. Such a file is compiled from a
# patched copy in the output folder (with Source/ still first on the include path); the checkout
# is never changed. Each entry: file name and a sed script.
declare -A clang_fixes=(
    # "unsigned char(0xFF)": a functional cast with a two-word type name.
    [text_encoding_detect.cpp]='s/unsigned char(\(0x[0-9A-Fa-f]*\))/static_cast<unsigned char>(\1)/g'
)
mkdir -p "$out/patched"
source_path() {
    local s=$1
    if [[ -n ${clang_fixes[$s]:-} ]]; then
        sed "${clang_fixes[$s]}" "$src/$s" >"$out/patched/$s.new"
        cmp -s "$out/patched/$s.new" "$src/$s" && die "clang fix for $s no longer applies; remove it"
        cmp -s "$out/patched/$s.new" "$out/patched/$s" 2>/dev/null || mv "$out/patched/$s.new" "$out/patched/$s"
        rm -f "$out/patched/$s.new"
        printf '%s' "$out/patched/$s"
    else
        printf '%s' "$src/$s"
    fi
}

# The rc file is UTF-16 with a BOM, which llvm-rc's preprocessor doesn't read: use a UTF-8 copy.
rc_utf8=$out/patched/FFmpegInteropX.rc
iconv -f UTF-16 -t UTF-8 "$src/FFmpegInteropX.rc" | sed 's/\r$//' >"$rc_utf8.new"
cmp -s "$rc_utf8.new" "$rc_utf8" 2>/dev/null || mv "$rc_utf8.new" "$rc_utf8"
rm -f "$rc_utf8.new"

# The .def file starts with a UTF-8 BOM, which lld-link reads as part of "EXPORTS".
def_file=$out/patched/FFmpegInteropX.def
sed '1s/^\xEF\xBB\xBF//' "$src/FFmpegInteropX.def" >"$def_file.new"
cmp -s "$def_file.new" "$def_file" 2>/dev/null || mv "$def_file.new" "$def_file"
rm -f "$def_file.new"

pch=Source/pch.pch
{
    echo "# Generated by bale/scripts/build-wrapper-linux.sh; do not edit."
    echo "ninja_required_version = 1.10"
    echo "msvc_deps_prefix = Note: including file:"
    echo "cflags = $(q "${cflags[@]}" "${defines[@]}" "${includes[@]}" "${sysincludes[@]}")"
    echo "rule cxx_pch"
    echo "  command = clang-cl \$cflags /showIncludes /Yc\"pch.h\" /Fp\$pchout /Fo\$objout \$in"
    echo "  deps = msvc"
    echo "  description = PCH \$in"
    echo "rule cxx"
    echo "  command = clang-cl \$cflags /showIncludes /Yu\"pch.h\" /Fp$(p "$pch") /Fo\$out \$in"
    echo "  deps = msvc"
    echo "  description = CXX \$in"
    echo "rule rc"
    echo "  command = llvm-rc $(q "${rcflags[@]}") /FO \$out \$in"
    echo "  description = RC \$in"
    echo "rule link"
    echo "  command = lld-link $(q "${ldflags[@]}") /OUT:\$out \$in $(q "${libs[@]}")"
    echo "  description = LINK \$out"
    objs=()
    for s in "${sources[@]}"; do
        obj=Source/${s%.cpp}.obj
        if [[ $s == pch.cpp ]]; then
            echo "build $obj $pch: cxx_pch $(p "$src/$s")"
            echo "  pchout = $(p "$pch")"
            echo "  objout = $obj"
        else
            echo "build $obj: cxx $(p "$(source_path "$s")") || $pch"
        fi
        objs+=("$obj")
    done
    echo "build gen/module.g.obj: cxx $(p "$gen/module.g.cpp") || $pch"
    objs+=(gen/module.g.obj)
    echo "build compile: phony ${objs[*]}"
    echo "build FFmpegInteropX.res: rc $(p "$rc_utf8")"
    echo "build FFmpegInteropX.dll: link ${objs[*]} FFmpegInteropX.res | $(p "$def_file")"
    if ((compile_only)); then echo "default compile"; else echo "default FFmpegInteropX.dll"; fi
} >"$out/build.ninja.new"
cmp -s "$out/build.ninja.new" "$out/build.ninja" 2>/dev/null || mv "$out/build.ninja.new" "$out/build.ninja"
rm -f "$out/build.ninja.new"

# --- Build in the toolchain container ---------------------------------------------------------
# Every path is mounted at the same place, so the ninja file and its deps log work on both sides.
mounts=()
for dir in "$repo" "$tools" "$sysroot" "$(dirname "$ninja")"; do mounts+=(-v "$dir:$dir:ro"); done
mounts+=(-v "$out:$out")
log "building in $image ($jobs jobs${launcher:+, via ${launcher%% *}})"
# shellcheck disable=SC2086 # launcher is a command prefix and splits on purpose
# Rootless podman runs the container outside the launcher's cgroup, so the launcher only queues
# the job; --memory makes the declared size the container's own limit.
$launcher podman run --rm --network=none --userns=keep-id --memory "$mem" "${mounts[@]}" -w "$out" "$image" \
    "$ninja" -j "$jobs" "${ninja_args[@]}"
if ((!compile_only)) && [[ ${#ninja_args[@]} -eq 0 ]]; then
    log "built $out/FFmpegInteropX.dll"
fi
