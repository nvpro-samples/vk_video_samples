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
# multiple of 16: 1920x1080, 1918x1078, 352x288, 351x287, 176x144), in NV12 and P010, and in every 12-bit,
# 4:2:2 and 4:4:4 format that the driver has and this FFmpeg reads and writes; a SKIP line names each other one.
# testsrc2 draws in the samples' own format, with every chroma sample and all bits, and rounds an odd size down to
# whole chroma samples. The frames are compared as planes, without the unused component of a packed pixel. A frame
# that comes back changed means an upload or a readback moved or lost samples. A round trip passes when its 10
# frames are equal.
#
# Environment: FFMPEG (default: from PATH), VULKAN_VA_DEVICE_UUID to name the GPU. The run opens the
# GPU.
#
# Exit status: 0 when every round trip passes, 1 when one fails, 77 (skipped) when there is no FFmpeg with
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

# The formats, each with the planar format its frames are compared in. FFmpeg names the image formats it shares
# with a driver in its debug output. Its list of pixel formats marks the ones it reads and writes with IO: FFmpeg 5
# only reads Y210.
"$FFMPEG" -hide_banner -nostdin -v debug -init_hw_device vaapi=va:"$NODE" -f lavfi -i nullsrc=s=64x64 -frames:v 1 -f null - \
    > "$OUT/formats.log" 2>&1
pixfmts=$("$FFMPEG" -hide_banner -pix_fmts 2>/dev/null)
formats=(nv12:nv12 p010le:p010le)
for pair in p012le:p012le yuyv422:yuv422p uyvy422:yuv422p yuv422p:yuv422p y210le:yuv422p10le y212le:yuv422p12le \
    yuv444p:yuv444p vuyx:yuv444p xv30le:yuv444p10le xv36le:yuv444p12le; do
    if grep -q "Format 0x[0-9a-f]* -> ${pair%:*}\.$" "$OUT/formats.log" && grep -q "^IO... ${pair%:*} " <<< "$pixfmts"; then
        formats+=("$pair")
    else
        echo "SKIP ${pair%:*}: the driver or this FFmpeg does not have the layout"
    fi
done

failures=0
trips=0
for size in 1920x1080 1918x1078 352x288 351x287 176x144; do
    for pair in "${formats[@]}"; do
        format=${pair%:*}
        planes=${pair#*:}
        # NV12, P010 and P012 are compared as they are, and drawn as planes.
        case "$planes" in
            nv12) source=yuv420p ;;
            p010le) source=yuv420p10le ;;
            p012le) source=yuv420p12le ;;
            *) source=$planes ;;
        esac
        name=$size-$format
        trips=$((trips + 1))
        "$FFMPEG" -hide_banner -nostdin -y -v error -f lavfi -i "testsrc2=size=$size:rate=25,format=$source" -frames:v 10 \
            -vf "format=$format,format=$planes" -f framemd5 "$OUT/$name.sw.md5" > "$OUT/$name.sw.log" 2>&1
        "$FFMPEG" -hide_banner -nostdin -y -v error -init_hw_device vaapi=va:"$NODE" -filter_hw_device va -f lavfi \
            -i "testsrc2=size=$size:rate=25,format=$source" -frames:v 10 \
            -vf "format=$format,hwupload,hwdownload,format=$format,format=$planes" \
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
echo "$((trips - failures)) of $trips round trips equal"
[ $failures -eq 0 ]
