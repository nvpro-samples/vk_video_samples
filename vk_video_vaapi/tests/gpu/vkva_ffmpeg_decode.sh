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

# vkva_ffmpeg_decode.sh --drivers <dir> [--node <render node>] [--out <dir>] [--samples <dir>] [--formats] [<stream>...]
#
# A stream named by a relative path is found under the samples directory: --samples, or the
# VVS_DECODE_SAMPLES_ROOT the decode CTests use (tests/resources). --formats adds a stream of each format the
# samples do not have (vkva_format_streams.sh). The device and FFmpeg need not take each of them: one whose
# profile either does not have is skipped. So is a stream whose downloaded layout this FFmpeg does not read:
# FFmpeg 5 has no P012, Y212, XV30 and XV36.
#
# Decodes each stream through vulkan_drv_video.so with FFmpeg's VA-API hwaccel and with FFmpeg's
# software decoder, and compares the two frame by frame (framemd5). A stream passes when both give
# the same number of frames and every frame is equal.
#
# The VA run keeps its frames on the GPU (-hwaccel_output_format vaapi) and downloads them with
# hwdownload, so a picture the driver refuses fails the run: FFmpeg cannot fall back to its
# software decoder. 4:2:2 and 4:4:4 frames are downloaded in a layout of VA-API (YUY2, Y210, Y212, 444P, and
# Y410 and Y412, FFmpeg's xv30 and xv36) and compared as planes. Both runs skip cropping (-apply_cropping 0):
# the VA frames are not cropped. AV1 names FFmpeg's native decoder, the one with the VA hwaccel.
#
# Environment: FFMPEG and FFPROBE (default: from PATH). The run opens the GPU.
#
# Exit status: 0 when every stream passes, 1 when one fails, 77 (skipped) when there is no FFmpeg
# with VA-API, no stream, no render node the driver takes, or every stream is skipped.

set -u
DRIVERS=""
NODE=""
OUT=""
SAMPLES=${VVS_DECODE_SAMPLES_ROOT:-}
FORMATS=0
STREAMS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --drivers) DRIVERS=$2; shift 2 ;;
        --node) NODE=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        --samples) SAMPLES=$2; shift 2 ;;
        --formats) FORMATS=1; shift ;;
        *) STREAMS+=("$1"); shift ;;
    esac
done
FFMPEG=${FFMPEG:-$(command -v ffmpeg)}
FFPROBE=${FFPROBE:-$(command -v ffprobe)}
if [ -z "$DRIVERS" ] || [ ! -f "$DRIVERS/vulkan_drv_video.so" ]; then
    echo "usage: $0 --drivers <dir holding vulkan_drv_video.so> [--node <render node>] [--out <dir>] <stream>..."
    exit 2
fi
if [ -z "$FFMPEG" ] || [ -z "$FFPROBE" ] || ! "$FFMPEG" -hide_banner -hwaccels 2>/dev/null | grep -qx vaapi; then
    echo "SKIP: no FFmpeg with the VA-API hwaccel (set FFMPEG and FFPROBE)"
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
export LIBVA_DRIVER_NAME=vulkan LIBVA_DRIVERS_PATH=$DRIVERS

# The render node: the one given, or the first the driver takes.
if [ -z "$NODE" ]; then
    for candidate in /dev/dri/renderD*; do
        if "$FFMPEG" -hide_banner -v error -init_hw_device vaapi=va:"$candidate" -f lavfi -i nullsrc=s=64x64 -frames:v 1 -f null - \
            > /dev/null 2>&1; then
            NODE=$candidate
            break
        fi
    done
fi
if [ -z "$NODE" ]; then
    echo "SKIP: vulkan_drv_video.so takes no render node of this machine"
    exit 77
fi
echo "node $NODE, FFmpeg $("$FFMPEG" -hide_banner -version | head -1 | cut -d' ' -f3), output $OUT"
pixfmts=$("$FFMPEG" -hide_banner -pix_fmts 2>/dev/null)

# Whether a VA run's log says that the stream never reached the driver: the driver does not offer its profile, FFmpeg
# maps the profile to none, or this FFmpeg has no VA-API decode of the format and hands hwdownload software frames.
not_offered() {
    grep -qE 'No support for codec|not supported for hardware decode' "$1" && return 0
    grep -q 'Impossible to convert between the formats' "$1" && ! grep -q 'Failed setup for format vaapi' "$1"
}

failures=0
passes=0
for s in "${present[@]}" "${FORMAT_STREAMS[@]}"; do
    n=$(basename "$s")
    n=${n%.*}
    format=()
    case "$s" in
        *.264|*.h264|*.jsv|*.jvt|*.26l|*.avc) format=(-f h264) ;;
        *.265|*.h265|*.bit|*.bin|*.hevc) format=(-f hevc) ;;
    esac
    probe=$("$FFPROBE" -v error "${format[@]}" -select_streams v:0 -show_entries stream=codec_name,pix_fmt -of csv=p=0 "$s" | head -1)
    case "$probe" in
        *422p10*) out=yuv422p10le; download=y210le ;;
        *422p12*) out=yuv422p12le; download=y212le ;;
        *422p*) out=yuv422p; download=yuyv422 ;;
        *444p10*) out=yuv444p10le; download=xv30le ;;
        *444p12*) out=yuv444p12le; download=xv36le ;;
        *444p*) out=yuv444p; download=yuv444p ;;
        *p10*) out=yuv420p10le; download=p010le ;;
        *p12*) out=yuv420p12le; download=p012le ;;
        *) out=yuv420p; download=nv12 ;;
    esac
    if ! grep -q "^I.... $download " <<< "$pixfmts"; then
        echo "SKIP $n: this FFmpeg does not read $download"
        continue
    fi
    decoder=()
    case "$probe" in av1,*) decoder=(-c:v av1) ;; esac
    "$FFMPEG" -hide_banner -nostdin -y -v verbose -init_hw_device vaapi=va:"$NODE" -hwaccel vaapi -hwaccel_device va \
        -hwaccel_output_format vaapi -apply_cropping 0 "${format[@]}" "${decoder[@]}" -i "$s" -vf hwdownload,format=$download \
        -pix_fmt $out -f framemd5 "$OUT/$n.va.md5" > "$OUT/$n.va.log" 2>&1
    status=$?
    if [ $status -ne 0 ] && [[ " ${FORMAT_STREAMS[*]} " == *" $s "* ]] && not_offered "$OUT/$n.va.log"; then
        echo "SKIP $n: the device or this FFmpeg does not have its profile"
        continue
    fi
    "$FFMPEG" -hide_banner -nostdin -y -v error -apply_cropping 0 "${format[@]}" -i "$s" -pix_fmt $out -f framemd5 "$OUT/$n.sw.md5" \
        > "$OUT/$n.sw.log" 2>&1
    va=$(grep -v '^#' "$OUT/$n.va.md5" 2>/dev/null | awk -F, '{print $6}')
    sw=$(grep -v '^#' "$OUT/$n.sw.md5" 2>/dev/null | awk -F, '{print $6}')
    frames=$(echo "$sw" | grep -c .)
    vaFrames=$(echo "$va" | grep -c .)
    equal=$(paste -d' ' <(echo "$va") <(echo "$sw") | awk '$1 == $2 && $1 != "" {c++} END {print c+0}')
    verdict=PASS
    if [ $status -ne 0 ] || [ "$frames" -eq 0 ] || [ "$vaFrames" -ne "$frames" ] || [ "$equal" -ne "$frames" ]; then
        verdict=FAIL
        failures=$((failures + 1))
    else
        passes=$((passes + 1))
    fi
    printf "%s %-44s status=%-3s frames=%-5s va_frames=%-5s equal=%s\n" $verdict "$n" $status "$frames" "$vaFrames" "$equal"
done
echo "$passes of $((passes + failures)) streams equal"
[ $((passes + failures)) -eq 0 ] && exit 77
[ $failures -eq 0 ]
