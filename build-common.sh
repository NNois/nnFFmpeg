#!/usr/bin/env bash
# Sourced by the platform builds. Keep this compatible with Bash 3.2 on macOS.
# The caller supplies the prefix, C++ runtime, Basis Universal and SDK paths.
BROADCAST_COMMON_FLAGS=(
    --enable-gpl --enable-version3 --enable-nonfree --disable-debug
    --enable-shared --disable-static
    --enable-zlib --enable-libsnappy
    --enable-libx264 --enable-libx265 --enable-libvpx
    --enable-libaom --enable-libsvtav1 --enable-libdav1d
    --enable-libvorbis --enable-libopus --enable-libmp3lame --enable-libfdk-aac
    --enable-libzimg --enable-libwebp --enable-libopencolorio
    --enable-libfreetype --enable-libharfbuzz --enable-libfribidi
    --enable-libfontconfig --enable-libass
    --enable-libsrt --enable-openssl
)
BROADCAST_COMMON_FEATURES=(
    FFMPEG FFPROBE HAP_ENCODER HAP_DECODER
    KTX2_ENCODER KTX2_DECODER IMAGE_KTX2_PIPE_DEMUXER
    LIBX265_ENCODER HEVC_DECODER LIBWEBP_ENCODER
    LIBVPX_VP8_ENCODER LIBVPX_VP8_DECODER LIBVPX_VP9_ENCODER LIBVPX_VP9_DECODER
    DRAWTEXT_FILTER ASS_FILTER SUBTITLES_FILTER OCIO_FILTER
)

check_broadcast_features() {
    local feature
    for feature in "${BROADCAST_COMMON_FEATURES[@]}" "$@"; do
        if ! grep -q "^CONFIG_$feature=yes$" ffbuild/config.mak; then
            echo "ERROR: CONFIG_$feature was disabled by configure." >&2
            return 1
        fi
    done
    echo "Enabled: ${BROADCAST_COMMON_FEATURES[*]} $*"
}
