#!/bin/bash
# Copyright 2026 NVIDIA Corporation.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#    http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# vkva_gst_decode.sh --drivers <dir> [--out <dir>] [--samples <dir>] [--formats] [<stream>...]
#
# A stream named by a relative path is found under the samples directory: --samples, or the
# VVS_DECODE_SAMPLES_ROOT the decode CTests use (tests/resources). --formats adds a stream of each format the
# samples do not have (vkva_format_streams.sh). The device and GStreamer need not take each of them: one whose
# profile the decoder does not list is skipped. So is a stream whose frames this FFmpeg does not read or write:
# FFmpeg 5 has no P012, Y212, XV30 and XV36.
#
# Decodes each stream through vulkan_drv_video.so with GStreamer's own VA decoders (the "va" plugin of
# gst-plugins-bad: vah264dec, vah265dec, vavp9dec, vaav1dec), and with FFmpeg's software decoder, and
# compares the two frame by frame. GStreamer is a VA client of its own: its parsers, DPB and surface
# pools, and its readback with vaGetImage. A stream passes when both give the same number of frames
# and every frame is equal.
#
# GStreamer writes system-memory NV12 (P010, P012) frames to a file; videoconvert is not used, because
# it dithers when it repacks 10-bit samples. Its rows are padded to 4 bytes and an odd height to an
# even one, so each frame is packed as FFmpeg packs it before it is hashed, using the size of the
# frame FFmpeg decoded (showinfo). FFmpeg's reference keeps each frame's own size (-noautoscale).
# 4:2:2 and 4:4:4 frames are packed pixels (YUY2, Y210, Y212_LE, VUYA, Y410, Y412_LE), in rows without
# padding at the even widths 4:2:2 has. FFmpeg splits them into planes to hash them, which leaves out the
# fourth component of a 4:4:4 pixel; such a stream has one size. GStreamer 1.22 takes the first 8-bit 4:4:4
# layout the driver lists, which is the three planes of Y444, with rows padded as NV12's are.
#
# Environment: FFMPEG and FFPROBE (default: from PATH), GST_LAUNCH and GST_INSPECT (default: gst-launch-1.0 and
# gst-inspect-1.0 from PATH), VULKAN_VA_DEVICE_UUID to name the GPU. The run opens the GPU.
#
# Exit status: 0 when every stream passes, 1 when one fails, 77 (skipped) when GStreamer, its va
# plugin, FFmpeg, python3 or every stream is missing, the plugin offers no decoder of the driver, or every
# stream is skipped.

set -u
DRIVERS=""
OUT=""
SAMPLES=${VVS_DECODE_SAMPLES_ROOT:-}
FORMATS=0
STREAMS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --drivers) DRIVERS=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        --samples) SAMPLES=$2; shift 2 ;;
        --formats) FORMATS=1; shift ;;
        *) STREAMS+=("$1"); shift ;;
    esac
done
FFMPEG=${FFMPEG:-$(command -v ffmpeg)}
FFPROBE=${FFPROBE:-$(command -v ffprobe)}
GST_LAUNCH=${GST_LAUNCH:-$(command -v gst-launch-1.0)}
GST_INSPECT=${GST_INSPECT:-$(command -v gst-inspect-1.0)}
if [ -z "$DRIVERS" ] || [ ! -f "$DRIVERS/vulkan_drv_video.so" ]; then
    echo "usage: $0 --drivers <dir holding vulkan_drv_video.so> [--out <dir>] <stream>..."
    exit 2
fi
if [ -z "$FFMPEG" ] || [ -z "$FFPROBE" ] || [ -z "$GST_LAUNCH" ] || [ -z "$GST_INSPECT" ] || ! command -v python3 > /dev/null; then
    echo "SKIP: needs FFmpeg, ffprobe, gst-launch-1.0, gst-inspect-1.0 and python3"
    exit 77
fi
present=()
for s in "${STREAMS[@]}"; do
    case "$s" in /*) ;; *) s=$SAMPLES/$s ;; esac
    [ -f "$s" ] && present+=("$s")
done
OUT=${OUT:-$(mktemp -d)}
mkdir -p "$OUT"
FORMAT_STREAMS=()
if [ $FORMATS -eq 1 ]; then
    . "$(dirname "$0")/vkva_format_streams.sh"
    make_format_streams "$OUT/streams"
fi
if [ $((${#present[@]} + ${#FORMAT_STREAMS[@]})) -eq 0 ]; then
    echo "SKIP: none of the streams exists"
    exit 77
fi
# The va plugin takes only drivers on its allow list unless GST_VA_ALL_DRIVERS is set. A registry of
# the run's own, made anew, keeps every registry cache out of it: a registry holds the decoders the plugin
# found when it was written.
export LIBVA_DRIVER_NAME=vulkan LIBVA_DRIVERS_PATH=$DRIVERS GST_VA_ALL_DRIVERS=1 GST_REGISTRY=$OUT/registry.bin
rm -f "$GST_REGISTRY"
decoders=$("$GST_INSPECT" va 2>/dev/null | grep -oE 'va(render[A-Za-z0-9]+)?(h264|h265|vp9|av1)dec' | sort -u | tr '\n' ' ')
if [ -z "$decoders" ]; then
    echo "SKIP: GStreamer's va plugin offers no decoder through vulkan_drv_video.so"
    exit 77
fi
echo "decoders $decoders; FFmpeg $("$FFMPEG" -hide_banner -version | head -1 | cut -d' ' -f3); output $OUT"
pixfmts=$("$FFMPEG" -hide_banner -pix_fmts 2>/dev/null)

failures=0
passes=0
for s in "${present[@]}" "${FORMAT_STREAMS[@]}"; do
    n=$(basename "$s")
    format=()
    case "$s" in
        *.264|*.h264|*.jsv|*.jvt|*.26l|*.avc) format=(-f h264); source=(video/x-h264,stream-format=byte-stream ! h264parse) ;;
        *.265|*.h265|*.bit|*.bin|*.hevc) format=(-f hevc); source=(video/x-h265,stream-format=byte-stream ! h265parse) ;;
        *.ivf) source=(ivfparse) ;;
        *) source=(parsebin) ;;
    esac
    probe=$("$FFPROBE" -v error "${format[@]}" -select_streams v:0 -show_entries stream=codec_name,pix_fmt -of csv=p=0 "$s" | head -1)
    codec=${probe%%,*}
    packed=""
    case "$probe" in
        *422p10*) vaformat=Y210; packed=y210le; ffformat=yuv422p10le ;;
        *422p12*) vaformat=Y212_LE; packed=y212le; ffformat=yuv422p12le ;;
        *422p*) vaformat=YUY2; packed=yuyv422; ffformat=yuv422p ;;
        *444p10*) vaformat=Y410; packed=xv30le; ffformat=yuv444p10le ;;
        *444p12*) vaformat=Y412_LE; packed=xv36le; ffformat=yuv444p12le ;;
        *444p*) vaformat="{VUYA,Y444}"; packed=vuya; ffformat=yuv444p ;;
        *p10*) vaformat=P010_10LE; ffformat=p010le ;;
        *p12*) vaformat=P012_LE; ffformat=p012le ;;
        *) vaformat=NV12; ffformat=nv12 ;;
    esac
    # FFmpeg 5 does not have VUYA: the frames come as the three planes of Y444.
    if [ "$packed" = vuya ] && ! grep -q "^I.... vuya " <<< "$pixfmts"; then
        vaformat=Y444
        packed=""
    fi
    if ! grep -q "^.O... $ffformat " <<< "$pixfmts" || ! grep -q "^I.... ${packed:-$ffformat} " <<< "$pixfmts"; then
        echo "SKIP $n: this FFmpeg does not read and write ${packed:-$ffformat}"
        continue
    fi
    case "$codec" in
        h264) decoder=vah264dec ;;
        hevc) decoder=vah265dec ;;
        vp9) decoder=vavp9dec; [ "${source[0]}" = ivfparse ] && source+=(! vp9parse) ;;
        av1) decoder=vaav1dec; [ "${source[0]}" = ivfparse ] && source+=(! av1parse) ;;
        *) echo "FAIL $n: codec ${codec:-unknown}"; failures=$((failures + 1)); continue ;;
    esac
    if [[ " ${FORMAT_STREAMS[*]} " == *" $s "* ]]; then
        # The profile the parser names, and the ones in the decoder's sink caps.
        profile=$("$GST_LAUNCH" -v filesrc location="$s" ! "${source[@]}" ! fakesink 2> /dev/null |
            grep -oE 'profile=\(string\)[a-z0-9-]+' | tail -1 | sed 's/.*)//')
        if ! "$GST_INSPECT" $decoder 2> /dev/null | sed -n '/SINK template/,/SRC template/p' |
            grep -E '^ *profile:' | grep -qE "[^a-z0-9-]${profile:-none}([^a-z0-9-]|\$)"; then
            echo "SKIP $n: $decoder does not have profile ${profile:-of this stream}"
            continue
        fi
    fi
    "$FFMPEG" -hide_banner -nostdin -y -v info "${format[@]}" -i "$s" -noautoscale -fps_mode passthrough \
        -vf showinfo -pix_fmt $ffformat -f framemd5 "$OUT/$n.sw.md5" > "$OUT/$n.sw.log" 2>&1
    grep -o 'Parsed_showinfo.* s:[0-9]*x[0-9]*' "$OUT/$n.sw.log" | grep -o 's:[0-9]*x[0-9]*' | cut -c3- > "$OUT/$n.sizes"
    "$GST_LAUNCH" -v filesrc location="$s" ! "${source[@]}" ! $decoder ! "video/x-raw,format=$vaformat" ! \
        filesink location="$OUT/$n.raw" > "$OUT/$n.gst.log" 2>&1
    status=$?
    grep -qE 'GstCapsFilter.*src: caps = video/x-raw.*format=\(string\)Y444,' "$OUT/$n.gst.log" && packed=""
    if [ -n "$packed" ]; then
        "$FFMPEG" -hide_banner -nostdin -v error -f rawvideo -pix_fmt $packed -video_size "$(head -1 "$OUT/$n.sizes")" \
            -i "$OUT/$n.raw" -pix_fmt $ffformat -f framemd5 - 2>> "$OUT/$n.gst.log" | grep -v '^#' | awk -F', *' '{print $NF}' \
            > "$OUT/$n.gst.md5"
    else
        python3 -I - "$OUT/$n.raw" $ffformat "$OUT/$n.sizes" > "$OUT/$n.gst.md5" 2>> "$OUT/$n.gst.log" <<'PYTHON'
import hashlib
import sys

raw_path, fmt, sizes_path = sys.argv[1], sys.argv[2], sys.argv[3]
sample = 2 if fmt in ("p010le", "p012le") else 1
with open(raw_path, "rb") as raw:
    for line in open(sizes_path):
        if not line.strip():
            continue
        width, height = (int(v) for v in line.split("x"))
        stride = (width * sample + 3) // 4 * 4
        # Each plane: the bytes of a row and the rows of the picture, and the rows GStreamer stores.
        if fmt == "yuv444p":
            planes = [(width, height, height)] * 3
        else:
            chroma_rows = (height + 1) // 2
            planes = [(width * sample, height, 2 * chroma_rows), ((width + 1) // 2 * 2 * sample, chroma_rows, chroma_rows)]
        packed = bytearray()
        for row_bytes, rows, stored in planes:
            plane = raw.read(stride * stored)
            if len(plane) < stride * stored:
                sys.exit()
            for row in range(rows):
                packed += plane[row * stride:row * stride + row_bytes]
        print(hashlib.md5(bytes(packed)).hexdigest())
PYTHON
    fi
    rm -f "$OUT/$n.raw"
    sw=$(grep -v '^#' "$OUT/$n.sw.md5" 2>/dev/null | awk -F', *' '{print $NF}')
    gst=$(cat "$OUT/$n.gst.md5")
    frames=$(echo "$sw" | grep -c .)
    gstFrames=$(echo "$gst" | grep -c .)
    equal=$(paste -d' ' <(echo "$gst") <(echo "$sw") | awk '$1 == $2 && $1 != "" {c++} END {print c+0}')
    verdict=PASS
    if [ $status -ne 0 ] || [ "$frames" -eq 0 ] || [ "$gstFrames" -ne "$frames" ] || [ "$equal" -ne "$frames" ]; then
        verdict=FAIL
        failures=$((failures + 1))
    else
        passes=$((passes + 1))
    fi
    printf "%s %-44s status=%-3s frames=%-5s gst_frames=%-5s equal=%s\n" $verdict "$n" $status "$frames" "$gstFrames" "$equal"
done
echo "$passes of $((passes + failures)) streams equal"
[ $((passes + failures)) -eq 0 ] && exit 77
[ $failures -eq 0 ]
