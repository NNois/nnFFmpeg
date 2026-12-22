#!/bin/bash
# Copy FFmpeg executables with required DLLs to make them portable
# FFmpeg 9.1 - Broadcast Edition - Made with ❤️ by Alternative Developpement 2026

set -e

FFMPEG_PREFIX="${FFMPEG_PREFIX:-./build}"
FFMPEG_BIN="$FFMPEG_PREFIX/bin"
ISPCTEXCOMP_ROOT="${ISPCTEXCOMP_ROOT:-$PWD/thirdparty/ISPCTextureCompressor}"

# Set by report_dest when a bundle still depends on MINGW64; checked on exit.
BUNDLE_INCOMPLETE=0

# Explicit destination as $1 = copy there directly (no prompts). Without
# argument, each KNOWN destination is offered with a y/N prompt below.
DEST_DIR="${1:-}"
NNTOOLS_DIR="${NNTOOLS_DIR:-/c/AD/nnTools/tools/ffmpeg}"
FLOCON_DIR="${FLOCON_DIR:-/c/AD/AdFlocon/libs/ffmpeg/win64}"

# mpv ships in the same bundle. It is deliberately copied by this script and
# not by one of its own: mpv links against the FFmpeg DLLs sitting next to it,
# so its dependencies can only be resolved correctly from the destination
# directory, once those DLLs are in place.
MPV_SRC="${MPV_SRC:-/c/ff/mpv}"
# Recreate mpv alongside its matching FFmpeg ABI on every full build.
MPV_BUILD_DIR="${MPV_BUILD_DIR:-$PWD/build/mpv}"
MPV_INSTALL_DIR="${MPV_INSTALL_DIR:-$MPV_BUILD_DIR/install}"
MPV_EXE="$MPV_BUILD_DIR/mpv.exe"
MPV_COM="$MPV_BUILD_DIR/mpv.com"

if [ -n "$DEST_DIR" ] && [ ! -d "$DEST_DIR" ]; then
    echo "Error: Destination directory does not exist: $DEST_DIR"
    exit 1
fi
if [ ! -d "$FFMPEG_BIN" ]; then
    echo "Error: FFmpeg install bin not found: $FFMPEG_BIN"
    exit 1
fi

echo "=========================================="
echo "FFmpeg 9.1 - Broadcast Edition - Made with ❤️ by Alternative Developpement 2026"
echo "Copying with DLLs"
echo "=========================================="
echo ""

# Build mpv BEFORE copying, so a fresh mpv.exe lands in the same pass.
if [ -z "$DEST_DIR" ] && [ -f "$MPV_SRC/build-mpv.sh" ]; then
    echo "=========================================="
    echo "mpv : $MPV_SRC"
    echo "=========================================="
    read -p "Rebuild mpv against this FFmpeg first? (y/N): " -n 1 -r
    echo
    if [[ $REPLY =~ ^[Yy]$ ]]; then
        echo ""
        FFMPEG_SRC="$PWD" FFMPEG_PREFIX="$(realpath "$FFMPEG_PREFIX")" \
            MPV_BUILD_DIR="$MPV_BUILD_DIR" "$MPV_SRC/build-mpv.sh" "$MPV_SRC"
        echo ""
    fi
fi

if [ -f "$MPV_EXE" ]; then
    # An explicitly supplied mpv must import the same libavcodec major.
    avcodec_dll=$(objdump -p "$MPV_EXE" | awk '/DLL Name: avcodec-[0-9]+\.dll/ { print $3 }')
    if [ -z "$avcodec_dll" ] || [ ! -f "$FFMPEG_BIN/$avcodec_dll" ]; then
        echo "ERROR: mpv needs ${avcodec_dll:-an unknown libavcodec}. Rebuild it against $FFMPEG_BIN."
        exit 1
    fi
    echo "mpv found, will be bundled: $MPV_EXE"
    echo "  built $(date -r "$MPV_EXE" '+%Y-%m-%d %H:%M')"
else
    echo "mpv not built — bundling FFmpeg only."
    echo "  Run this script without arguments to rebuild mpv against this FFmpeg."
fi
echo ""

# FFmpeg's own shared libraries, produced by the build.
copy_own_dlls() {
    local dest="$1"

    shopt -s nullglob
    local dlls=("$FFMPEG_BIN"/*.dll)
    shopt -u nullglob

    if [ ${#dlls[@]} -eq 0 ]; then
        echo "Warning: no DLL in $FFMPEG_BIN (shared build expected)."
        return
    fi
    for dll in "${dlls[@]}"; do
        cp -v "$dll" "$dest/"
    done
}

# Third-party runtime dependencies pulled out of MINGW64.
#
# These MUST be bundled, not left to the PATH. Without them the executables
# only run where MSYS2 happens to be installed, and they silently bind to
# whatever version the PATH offers first — which is how a stale libx265.dll
# elsewhere on the PATH produced "entry point x265_api_get_216 not found".
#
# ldd runs from inside $dest so the FFmpeg DLLs copied just above resolve from
# the application directory; everything else resolves from MINGW64. Each pass
# can expose dependencies of the DLLs added by the previous one, so repeat
# until nothing new is copied.
#
# PATH is forced to /mingw64/bin first: ldd follows the PATH, and another
# bundle earlier on it (tools/ffmpeg of nnTools, AdFlocon...) would otherwise
# shadow MINGW64 and be dropped by the grep. A DLL already in $dest is
# REPLACED when it differs from MINGW64: the bundle must match the library
# FFmpeg was just built against (libvpx 1.15 vs 1.17 = "ABI version mismatch").
copy_mingw_deps() {
    local dest="$1"
    local pass=0 added=1 dll required target

    while [ "$added" -ne 0 ] && [ "$pass" -lt 10 ]; do
        added=0
        pass=$((pass + 1))
        required=$(cd "$dest" && PATH="/mingw64/bin:$PATH" ldd ./*.exe ./*.dll 2>/dev/null \
                   | grep -i mingw64 | awk '{print $3}' | sort -u) || true
        for dll in $required; do
            [ -f "$dll" ] || continue
            target="$dest/$(basename "$dll")"
            if [ ! -f "$target" ]; then
                cp -v "$dll" "$target"
                added=$((added + 1))
            elif ! cmp -s "$dll" "$target"; then
                echo "updating stale $(basename "$dll")"
                cp -v "$dll" "$target"
                added=$((added + 1))
            fi
        done
    done

    if [ "$pass" -ge 10 ]; then
        echo "Warning: dependency scan did not settle after $pass passes."
    fi
}

# Fail loudly rather than shipping a bundle that only runs on this machine.
verify_bundle() {
    local dest="$1"
    local missing=""
    local dll

    for dll in $(cd "$dest" && PATH="/mingw64/bin:$PATH" ldd ./*.exe ./*.dll 2>/dev/null \
                 | grep -i mingw64 | awk '{print $3}' | sort -u); do
        [ -f "$dest/$(basename "$dll")" ] || missing="$missing $(basename "$dll")"
    done

    if [ -n "$missing" ]; then
        echo "✗ INCOMPLETE bundle in $dest, still resolved from MINGW64:"
        echo "   $missing"
        return 1
    fi
    echo "✓ Self-contained: no remaining MINGW64 dependency."
}

# The whole portable bundle (executables + DLLs + extras) into ONE directory.
copy_bundle() {
    local dest="$1"

    echo "Copying executables to $dest..."
    cp -v "$FFMPEG_BIN/ffmpeg.exe" "$dest/"
    cp -v "$FFMPEG_BIN/ffplay.exe" "$dest/"
    cp -v "$FFMPEG_BIN/ffprobe.exe" "$dest/"

    # mpv goes in before the dependency scan below, so its own libraries
    # (libass, libplacebo, lua51...) are picked up in the same pass.
    if [ -f "$MPV_EXE" ]; then
        cp -v "$MPV_EXE" "$dest/"
        if [ -f "$MPV_COM" ]; then
            cp -v "$MPV_COM" "$dest/"
        fi
    fi

    echo ""
    echo "Copying FFmpeg DLLs..."
    copy_own_dlls "$dest"

    echo ""
    # sdl2-compat can open SDL3 dynamically. Older, native SDL2 needs no SDL3.
    if [ ! -f "$dest/SDL2.dll" ]; then
        cp -v /mingw64/bin/SDL2.dll "$dest/"
    fi
    if grep -aiq 'SDL3[.]dll' "$dest/SDL2.dll" && [ ! -f "$FFMPEG_BIN/SDL3.dll" ]; then
        cp -v /mingw64/bin/SDL3.dll "$dest/"
    fi

    echo "Copying third-party DLLs from MINGW64..."
    copy_mingw_deps "$dest"

    # Copy ISPCTextureCompressor runtime assets if present.
    if [ -f "$FFMPEG_BIN/ispc_texcomp.dll" ]; then
        cp -v "$FFMPEG_BIN/ispc_texcomp.dll" "$dest/"
    elif [ -f "$ISPCTEXCOMP_ROOT/lib/ispc_texcomp.dll" ]; then
        cp -v "$ISPCTEXCOMP_ROOT/lib/ispc_texcomp.dll" "$dest/"
    fi

    # Super-resolution shaders (libplacebo custom_shader_path), runtime assets.
    # rtxvsr.dll / nvngx_vsr.dll live in $FFMPEG_BIN and are already covered
    # by copy_own_dlls above.
    if [ -d "$FFMPEG_BIN/shaders" ]; then
        rm -rf "$dest/shaders"
        cp -r "$FFMPEG_BIN/shaders" "$dest/"
        echo "Copied shaders/ ($(find "$dest/shaders" -type f | wc -l) files)"
    fi
}

report_dest() {
    local dest="$1"
    echo ""
    echo "✓ Copied to: $dest ($(ls "$dest"/*.dll 2>/dev/null | wc -l) DLLs)"
    ls -lh "$dest"/{ffmpeg.exe,ffplay.exe,ffprobe.exe,mpv.exe,mpv.com,*.dll} 2>/dev/null | awk '{print "  " $9 " (" $5 ")"}'
    echo ""
}

# Flocon builds native code against the exact FFmpeg installation we ship.
# Check both import formats before touching its runtime directory.
FFMPEG_LIBS=(avcodec avdevice avfilter avformat avutil swresample swscale)
check_flocon_sdk() {
    local lib headers major dll archive
    for lib in "${FFMPEG_LIBS[@]}"; do
        headers="$FFMPEG_PREFIX/include/lib$lib"
        if [ ! -s "$headers/$lib.h" ] || [ ! -s "$headers/version.h" ]; then
            echo "Missing FFmpeg headers in $headers" >&2
            return 1
        fi
        # libavutil defines its major in version.h, the others in version_major.h.
        major=$(awk -v key="LIB${lib^^}_VERSION_MAJOR" '$2 == key { print $3; exit }' "$headers"/version*.h)
        dll="$lib-$major.dll"
        if [[ ! "$major" =~ ^[0-9]+$ ]] || [ ! -s "$FFMPEG_BIN/$dll" ]; then
            echo "No shared DLL matching $headers in $FFMPEG_BIN" >&2
            return 1
        fi
        for archive in "$FFMPEG_BIN/$lib.lib" "$FFMPEG_PREFIX/lib/lib$lib.dll.a"; do
            if [ ! -s "$archive" ] || [ "$(dlltool -I "$archive")" != "$dll" ]; then
                echo "Missing or incompatible import library $archive (expected $dll)" >&2
                return 1
            fi
        done
    done
}

copy_flocon_sdk() {
    local ff="$1/ffmpeg/win64" mpv="$1/mpv/win64" lib
    mkdir -p "$ff/bin" "$ff/lib"
    for lib in "${FFMPEG_LIBS[@]}"; do
        mkdir -p "$ff/include/lib$lib"
        cp "$FFMPEG_PREFIX/include/lib$lib/"*.h "$ff/include/lib$lib/"
        cp "$FFMPEG_BIN/$lib.lib" "$ff/bin/"
        cp "$FFMPEG_PREFIX/lib/lib$lib.dll.a" "$ff/lib/"
    done
    echo "Copied FFmpeg SDK to $ff"

    # AdPlayer will use libmpv later. Keep its runtime DLL out of this delivery.
    if [ -s "$MPV_INSTALL_DIR/include/mpv/client.h" ] && [ -s "$MPV_INSTALL_DIR/lib/libmpv.dll.a" ]; then
        mkdir -p "$mpv/include/mpv" "$mpv/lib"
        cp "$MPV_INSTALL_DIR/include/mpv/"*.h "$mpv/include/mpv/"
        cp "$MPV_INSTALL_DIR/lib/libmpv.dll.a" "$mpv/lib/"
        echo "Copied mpv SDK to $mpv"
    else
        echo "Skipping optional mpv SDK (not installed in $MPV_INSTALL_DIR)."
    fi
}

deliver_bundle() {
    local dest="$1" runtime thirdparty=""
    if [[ "$dest" -ef "$FLOCON_DIR" ]]; then
        runtime=$(realpath "$dest")
        # Never walk up from an arbitrary FLOCON_DIR override.
        if [[ "${runtime,,}" == */libs/ffmpeg/win64 ]]; then
            thirdparty="${runtime%/*/*/*}/thirdparty"
            check_flocon_sdk
        else
            echo "Skipping SDK export outside the Flocon libs/ffmpeg/win64 layout."
        fi
    fi
    copy_bundle "$dest"
    report_dest "$dest"
    if ! verify_bundle "$dest"; then
        BUNDLE_INCOMPLETE=1
    elif [ -n "$thirdparty" ]; then
        copy_flocon_sdk "$thirdparty"
    fi
    echo ""
}

# Prompted copy towards one known destination (skipped if absent/declined).
offer_copy() {
    local dest="$1"
    local label="$2"
    if [ ! -d "$dest" ]; then
        echo "($label absent — ignoré : $dest)"
        return
    fi
    echo "=========================================="
    echo "$label : $dest"
    echo "=========================================="
    read -p "Copy into $label? (y/N): " -n 1 -r
    echo
    if [[ $REPLY =~ ^[Yy]$ ]]; then
        deliver_bundle "$dest"
    else
        echo "Skipping $label (later: $0 \"$dest\")."
        echo ""
    fi
}

if [ -n "$DEST_DIR" ]; then
    # Explicit destination: direct copy, no questions asked.
    deliver_bundle "$DEST_DIR"
else
    # AD tools (shared CLI toolbox) then AdFlocon libs/ffmpeg/ (the runtime the
    # app and its NSIS installer embed — mpv.exe there is built separately).
    offer_copy "$NNTOOLS_DIR" "AD tools (nnTools)"
    offer_copy "$FLOCON_DIR" "AdFlocon libs/ffmpeg"
fi

echo "You can now use these executables from PowerShell or CMD."
echo ""

if [ "$BUNDLE_INCOMPLETE" -ne 0 ]; then
    echo ""
    echo "✗ At least one destination is still missing DLLs (listed above)."
    echo "  Those executables will bind to whatever the PATH provides, which"
    echo "  is how a stale libx265.dll breaks them after an x265 version bump."
    exit 1
fi

