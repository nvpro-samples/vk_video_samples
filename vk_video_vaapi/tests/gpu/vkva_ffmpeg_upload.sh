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

# vkva_ffmpeg_upload.sh --drivers <dir> [--node <render node>] [--out <dir>]
#
# Uploads FFmpeg's testsrc2 frames into VA surfaces of vulkan_drv_video.so (hwupload: vaPutImage) and
# reads them back (hwdownload: vaGetImage), and compares each frame with the same frame in system
# memory. Sizes with and without the rows and columns the driver adds to a surface (its image is a
# multiple of 16: 1920x1080, 1918x1078, 352x288, 176x144), in NV12 and P010. A frame that comes back
# changed means an upload or a readback moved or lost samples. A size passes when its 10 frames are
# equal in both formats.
#
# Environment: FFMPEG (default: from PATH), VULKAN_VA_DEVICE_UUID to name the GPU. The run opens the
# GPU: on a shared machine, hold its GPU lock.
#
# Exit status: 0 when every size passes, 1 when one fails, 77 (skipped) when there is no FFmpeg with
# VA-API or no render node the driver takes.

set -u
DRIVERS=""
NODE=""
OUT=""
while [ $# -gt 0 ]; do
    case "$1" in
        --drivers) DRIVERS=$2; shift 2 ;;
        --node) NODE=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        *) echo "unknown argument $1"; exit 2 ;;
    esac
done
FFMPEG=${FFMPEG:-$(command -v ffmpeg)}
if [ -z "$DRIVERS" ] || [ ! -f "$DRIVERS/vulkan_drv_video.so" ]; then
    echo "usage: $0 --drivers <dir holding vulkan_drv_video.so> [--node <render node>] [--out <dir>]"
    exit 2
fi
if [ -z "$FFMPEG" ] || ! "$FFMPEG" -hide_banner -hwaccels 2>/dev/null | grep -qx vaapi; then
    echo "SKIP: no FFmpeg with the VA-API hwaccel (set FFMPEG)"
    exit 77
fi
export LIBVA_DRIVER_NAME=vulkan LIBVA_DRIVERS_PATH=$DRIVERS
OUT=${OUT:-$(mktemp -d)}
mkdir -p "$OUT"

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

failures=0
for size in 1920x1080 1918x1078 352x288 176x144; do
    for format in nv12 p010le; do
        name=$size-$format
        "$FFMPEG" -hide_banner -nostdin -y -v error -f lavfi -i testsrc2=size=$size:rate=25 -frames:v 10 -vf format=$format \
            -f framemd5 "$OUT/$name.sw.md5" > "$OUT/$name.sw.log" 2>&1
        "$FFMPEG" -hide_banner -nostdin -y -v error -init_hw_device vaapi=va:"$NODE" -filter_hw_device va -f lavfi \
            -i testsrc2=size=$size:rate=25 -frames:v 10 -vf "format=$format,hwupload,hwdownload,format=$format" \
            -f framemd5 "$OUT/$name.va.md5" > "$OUT/$name.va.log" 2>&1
        status=$?
        sw=$(grep -v '^#' "$OUT/$name.sw.md5" 2>/dev/null | awk -F', *' '{print $NF}')
        va=$(grep -v '^#' "$OUT/$name.va.md5" 2>/dev/null | awk -F', *' '{print $NF}')
        frames=$(echo "$sw" | grep -c .)
        equal=$(paste -d' ' <(echo "$va") <(echo "$sw") | awk '$1 == $2 && $1 != "" {c++} END {print c+0}')
        verdict=PASS
        if [ $status -ne 0 ] || [ "$frames" -eq 0 ] || [ "$equal" -ne "$frames" ]; then
            verdict=FAIL
            failures=$((failures + 1))
        fi
        printf "%s %-20s status=%-3s frames=%-3s equal=%s\n" $verdict "$name" $status "$frames" "$equal"
    done
done
echo "$((8 - failures)) of 8 round trips equal"
[ $failures -eq 0 ]
