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

# vkva_gst_decode.sh --drivers <dir> [--out <dir>] [--samples <dir>] <stream>...
#
# A stream named by a relative path is found under the samples directory: --samples, or the
# VVS_DECODE_SAMPLES_ROOT the decode CTests use (tests/resources).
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
#
# Environment: FFMPEG and FFPROBE (default: from PATH), GST_LAUNCH and GST_INSPECT (default: gst-launch-1.0 and
# gst-inspect-1.0 from PATH), VULKAN_VA_DEVICE_UUID to name the GPU. The run opens the GPU: on a
# shared machine, hold its GPU lock.
#
# Exit status: 0 when every stream passes, 1 when one fails, 77 (skipped) when GStreamer, its va
# plugin, FFmpeg, python3 or every stream is missing, or the plugin offers no decoder of the driver.

set -u
DRIVERS=""
OUT=""
SAMPLES=${VVS_DECODE_SAMPLES_ROOT:-}
STREAMS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --drivers) DRIVERS=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        --samples) SAMPLES=$2; shift 2 ;;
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
if [ ${#present[@]} -eq 0 ]; then
    echo "SKIP: none of the streams exists"
    exit 77
fi
OUT=${OUT:-$(mktemp -d)}
mkdir -p "$OUT"
# The va plugin takes only drivers on its allow list unless GST_VA_ALL_DRIVERS is set. A registry of
# the run's own keeps the user's registry cache out of it.
export LIBVA_DRIVER_NAME=vulkan LIBVA_DRIVERS_PATH=$DRIVERS GST_VA_ALL_DRIVERS=1 GST_REGISTRY=$OUT/registry.bin
decoders=$("$GST_INSPECT" va 2>/dev/null | grep -oE 'va(render[A-Za-z0-9]+)?(h264|h265|vp9|av1)dec' | sort -u | tr '\n' ' ')
if [ -z "$decoders" ]; then
    echo "SKIP: GStreamer's va plugin offers no decoder through vulkan_drv_video.so"
    exit 77
fi
echo "decoders $decoders; FFmpeg $("$FFMPEG" -hide_banner -version | head -1 | cut -d' ' -f3); output $OUT"

failures=0
for s in "${present[@]}"; do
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
    case "$probe" in
        *p10*) vaformat=P010_10LE; ffformat=p010le ;;
        *p12*) vaformat=P012_LE; ffformat=p012le ;;
        *) vaformat=NV12; ffformat=nv12 ;;
    esac
    case "$codec" in
        h264) decoder=vah264dec ;;
        hevc) decoder=vah265dec ;;
        vp9) decoder=vavp9dec; [ "${source[0]}" = ivfparse ] && source+=(! vp9parse) ;;
        av1) decoder=vaav1dec; [ "${source[0]}" = ivfparse ] && source+=(! av1parse) ;;
        *) echo "FAIL $n: codec ${codec:-unknown}"; failures=$((failures + 1)); continue ;;
    esac
    "$FFMPEG" -hide_banner -nostdin -y -v info "${format[@]}" -i "$s" -noautoscale -fps_mode passthrough \
        -vf showinfo -pix_fmt $ffformat -f framemd5 "$OUT/$n.sw.md5" > "$OUT/$n.sw.log" 2>&1
    grep -o 'Parsed_showinfo.* s:[0-9]*x[0-9]*' "$OUT/$n.sw.log" | grep -o 's:[0-9]*x[0-9]*' | cut -c3- > "$OUT/$n.sizes"
    "$GST_LAUNCH" -q filesrc location="$s" ! "${source[@]}" ! $decoder ! video/x-raw,format=$vaformat ! \
        filesink location="$OUT/$n.raw" > "$OUT/$n.gst.log" 2>&1
    status=$?
    python3 -I - "$OUT/$n.raw" $ffformat "$OUT/$n.sizes" > "$OUT/$n.gst.md5" 2>> "$OUT/$n.gst.log" <<'PYTHON'
import hashlib
import sys

raw_path, fmt, sizes_path = sys.argv[1], sys.argv[2], sys.argv[3]
sample = 1 if fmt == "nv12" else 2
with open(raw_path, "rb") as raw:
    for line in open(sizes_path):
        if not line.strip():
            continue
        width, height = (int(v) for v in line.split("x"))
        stride = (width * sample + 3) // 4 * 4
        rows = (height + 1) // 2 * 2
        frame = raw.read(stride * rows * 3 // 2)
        if len(frame) < stride * rows * 3 // 2:
            break
        packed = bytearray()
        for row in range(height):
            packed += frame[row * stride:row * stride + width * sample]
        for row in range((height + 1) // 2):
            start = stride * rows + row * stride
            packed += frame[start:start + 2 * ((width + 1) // 2) * sample]
        print(hashlib.md5(bytes(packed)).hexdigest())
PYTHON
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
    fi
    printf "%s %-44s status=%-3s frames=%-5s gst_frames=%-5s equal=%s\n" $verdict "$n" $status "$frames" "$gstFrames" "$equal"
done
echo "$((${#present[@]} - failures)) of ${#present[@]} streams equal"
[ $failures -eq 0 ]
