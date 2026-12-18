#!/usr/bin/env python3
"""Round-trip checks for the Broadcast Edition shared build, without external media."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


BIN = Path(sys.argv[1] if len(sys.argv) > 1 else "build/bin").resolve()
SIZE = 64
PIXELS = SIZE * SIZE
# Alpha deliberately differs from luma: a single-depth x265 can encode Y as A.
ALPHA = bytes((0, 64, 128, 255)[x // 16] for x in range(SIZE)) * SIZE
RGBA = b"".join(bytes((50, 180, 90, a)) for a in ALPHA)


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def run(tool, *args, data=None, cwd=None):
    cmd = [BIN / (tool + (".exe" if sys.platform == "win32" else "")), "-v", "error", *args]
    return subprocess.run(cmd, input=data, cwd=cwd, stdout=subprocess.PIPE,
                          check=True, timeout=60).stdout


def encode(path, *args, fmt="rgba", data=RGBA):
    run("ffmpeg", "-f", "rawvideo", "-pixel_format", fmt,
        "-video_size", f"{SIZE}x{SIZE}", "-i", "pipe:0",
        "-frames:v", "1", *args, path, data=data)


def decode(path, *opts, fmt="rgba", vf="null"):
    return run("ffmpeg", *opts, "-i", path, "-vf", vf, "-frames:v", "1",
               "-pix_fmt", fmt, "-threads", "1", "-f", "rawvideo", "pipe:1")


def probe(path):
    out = run("ffprobe", "-select_streams", "v:0", "-show_streams", "-of", "json", path)
    return json.loads(out)["streams"][0]


def check_alpha(plane, name, tolerance=2):
    check(len(plane) == PIXELS, f"{name}: wrong plane size {len(plane)}")
    error = max(abs(a - b) for a, b in zip(plane, ALPHA))
    check(error <= tolerance, f"{name}: max alpha error {error}")


def test_hap(folder):
    for fmt, tag in [("hap", "Hap1"), ("hap_alpha", "Hap5"), ("hap_q", "HapY"),
                     ("hap_m", "HapM"), ("hap_a", "HapA"), ("hap_r", "Hap7"),
                     ("hap_h", "HapH")]:
        path = folder / (fmt + ".mov")
        options = ["-c:v", "hap", "-format", fmt, "-chunks", "4"]
        if fmt == "hap_h":
            # Planar G,B,R values. The R channel must survive above 1.0.
            hdr = b"".join(struct.pack("<f", v) * PIXELS for v in (0.25, 0.5, 4.0))
            encode(path, *options, "-bc6_quality", "2", fmt="gbrpf32le", data=hdr)
            rgb = decode(path, fmt="rgbf16le")
            check(len(rgb) == PIXELS * 6 and 3.8 < struct.unpack_from("<e", rgb)[0] < 4.2,
                  "HapH: clipped or incorrect HDR")
        elif fmt == "hap_a":
            encode(path, *options, fmt="gray", data=ALPHA)
            check_alpha(decode(path, fmt="gray"), tag)
            rgba_path = folder / "hap_a_rgba.mov"
            encode(rgba_path, *options)
            check_alpha(decode(rgba_path, fmt="gray"), tag + " RGBA")
        else:
            encode(path, *options)
            rgba = decode(path)
            check(len(rgba) == 4 * PIXELS, tag + ": wrong frame size")
            if fmt in ("hap_alpha", "hap_m", "hap_r"):
                check_alpha(rgba[3::4], tag)
            if fmt in ("hap_q", "hap_m"):
                check(max(abs(a - b) for a, b in zip(rgba[:3], RGBA[:3])) < 10,
                      tag + ": bad YCoCg transform")
        check(probe(path)["codec_tag_string"] == tag, tag + ": incorrect MOV tag")
        print("OK", tag)


def test_ktx2(folder):
    path = folder / "test.ktx2"
    encode(path, "-vf", "setsar=5/3", "-mip_sharpen", "5", "-update", "1")
    raw = path.read_bytes()
    check(raw[:12] == b"\xabKTX 20\xbb\r\n\x1a\n", "KTX2 signature")
    check(struct.unpack_from("<II", raw, 40) == (7, 2), "KTX2 mip count / Zstandard")
    check(probe(path)["display_aspect_ratio"] == "5:3", "KTX2 display aspect")
    check_alpha(decode(path)[3::4], "KTX2")
    # Detection by signature also has to work with no file extension.
    check("ktx2_pipe" in run("ffprobe", "-show_entries", "format=format_name",
                            "-i", "pipe:0", data=raw).decode(), "KTX2 pipe probe")
    check(len(decode(path, "-mip_level", "3")) == 8 * 8 * 4, "KTX2 mip 3")
    opaque = folder / "opaque.ktx2"
    encode(opaque, "-zstd_level", "0", "-update", "1", data=bytes((17, 44, 99, 255)) * PIXELS)
    check(decode(opaque)[3::4] == b"\xff" * PIXELS, "KTX2 opaque alpha")
    print("OK KTX2, BC7, mip 3, zstd, DAR, alpha")


def test_alpha(folder):
    for codec, ext, opts in [
        ("libx265", ".mov", ["-tag:v", "hvc1", "-preset", "ultrafast",
                             "-x265-params", "log-level=error:pools=2"]),
        ("libvpx", ".webm", ["-auto-alt-ref", "0"]),
        ("libvpx-vp9", ".webm", ["-lossless", "1"]),
        ("libwebp", ".webp", ["-lossless", "1"]),
    ]:
        path = folder / (codec + ext)
        # No forced alpha format: exercise automatic selection of both the
        # encoder pixel format and the alpha-capable decoder.
        encode(path, "-c:v", codec, *opts)
        check_alpha(decode(path, fmt="gray", vf="alphaextract"), codec, 6)
        print("OK", codec, "alpha")


def test_hevc10(folder):
    # ffprobe reports the base layer. Check the actual decoded 10-bit plane.
    path = folder / "alpha10.mov"
    plane = [a * 4 for a in ALPHA]
    samples = struct.pack("<H", 400) * PIXELS + struct.pack("<H", 512) * (PIXELS // 2)
    samples += struct.pack(f"<{PIXELS}H", *plane)
    encode(path, "-c:v", "libx265", "-preset", "ultrafast", "-tag:v", "hvc1",
           "-x265-params", "log-level=error:pools=2", fmt="yuva420p10le", data=samples)
    check(probe(path)["pix_fmt"] in ("yuv420p10le", "yuva420p10le"), "HEVC depth")
    result = struct.unpack(f"<{PIXELS}H", decode(path, fmt="gray10le", vf="alphaextract"))
    error = max(abs(a - b) for a, b in zip(result, plane))
    check(error <= 24, f"HEVC 10-bit: max alpha error {error}")
    print("OK libx265 10-bit alpha")


def test_filters(folder):
    # Relative paths avoid escaping Windows drive letters in filtergraphs.
    def frame(vf, data):
        return run("ffmpeg", "-f", "rawvideo", "-pixel_format", "rgba",
                   "-video_size", f"{SIZE}x{SIZE}", "-i", "pipe:0",
                   "-vf", vf, "-frames:v", "1", "-threads", "1",
                   "-pix_fmt", "rgba", "-f", "rawvideo", "pipe:1", data=data, cwd=folder)

    black = bytes((0, 0, 0, 255)) * PIXELS
    (folder / "test.srt").write_text("1\n00:00:00,000 --> 00:00:02,000\nHD\n", encoding="utf-8")
    run("ffmpeg", "-i", "test.srt", "test.ass", cwd=folder)
    for vf in ("subtitles=test.srt", "ass=test.ass"):
        image = frame(vf, black)
        check(len(image) == len(black) and max(image[0::4]) > 50, vf + ": no visible text")
        print("OK", vf)
    # A two-point RGB inversion checks the actual transformation and preserves A.
    (folder / "invert.cube").write_text("LUT_1D_SIZE 2\n1 1 1\n0 0 0\n", encoding="ascii")
    result = frame("ocio=filetransform=invert.cube:format=rgba", RGBA)
    expected = b"".join(bytes((205, 75, 165, a)) for a in ALPHA)
    check(len(result) == len(expected) and max(abs(x - y) for x, y in zip(expected, result)) <= 1,
          "OCIO: incorrect colour or alpha")
    print("OK OpenColorIO RGBA")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="ff-broadcast-") as tmp:
        for test in (test_hap, test_ktx2, test_alpha, test_hevc10, test_filters):
            test(Path(tmp))
