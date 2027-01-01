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

# vkva_ffmpeg_process.sh --drivers <dir> [--node <render node>] [--out <dir>]
#
# Video processing (VAEntrypointVideoProc) of every surface layout that both the driver and this FFmpeg have: FFmpeg's
# scale_vaapi, and its download into another format, through vulkan_drv_video.so against swscale's conversion of the
# same frames. For each layout:
#   into    NV12, or P010 for more than 8 bits, into the layout at a larger size
#   out     the layout into NV12 at its own size
#   crop    a rectangle of the layout into P010 at another size. It starts in an odd column and row where the layout has
#           chroma samples there.
#   fromrgb RGBA into the layout
#   torgb   the layout into RGBA
#   image   vaGetImage of the layout into an image of another subsampling or bit depth: NV12, or P010 for an NV12 surface
# The frames are testsrc2's, drawn in the samples' own format and blurred: swscale and the driver weight neighbouring
# samples differently when they scale down, which shows at sharp edges alone. A conversion passes when each plane of its
# 4 frames has a PSNR of at least 50 dB. Chroma from the wrong plane, or one row or column away, lies below, and so do
# 8-bit samples that are one code off. vkva_proc_regions.cpp checks exact sample values.
#
# A layout is skipped when the driver does not have it, when this FFmpeg does not read and write it, or when the
# processing configuration does not list it: a device may decode into images its compute shaders cannot write. Every
# other refusal is a failure.
#
# Environment: FFMPEG (default: from PATH), VULKAN_VA_DEVICE_UUID to name the GPU. The run opens the GPU.
#
# Exit status: 0 when every conversion passes, 1 when one fails, 77 (skipped) when there is no FFmpeg with VA-API and
# scale_vaapi, no render node the driver takes, or the device has no video processing.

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
if [ -z "$FFMPEG" ] || ! "$FFMPEG" -hide_banner -filters 2>/dev/null | grep -q ' scale_vaapi '; then
    echo "SKIP: no FFmpeg with scale_vaapi (set FFMPEG)"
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

# FFmpeg names the image formats it shares with a driver in its debug output. Its list of pixel formats marks the ones
# it reads and writes with IO: FFmpeg 5 only reads Y210.
"$FFMPEG" -hide_banner -nostdin -v debug -init_hw_device vaapi=va:"$NODE" -f lavfi -i nullsrc=s=64x64 -frames:v 1 -f null - \
    > "$OUT/formats.log" 2>&1
pixfmts=$("$FFMPEG" -hide_banner -pix_fmts 2>/dev/null)

# A device without video processing has no configuration for it: vaCreateConfig does not support the profile (12) or
# the entry point (13).
"$FFMPEG" -hide_banner -nostdin -v error -init_hw_device vaapi=va:"$NODE" -filter_hw_device va -f lavfi \
    -i nullsrc=s=64x64 -frames:v 1 -vf "format=nv12,hwupload,scale_vaapi=format=nv12" -f null - > "$OUT/processing.log" 2>&1
if grep -qE 'Failed to create processing pipeline config: 1[23] ' "$OUT/processing.log"; then
    echo "SKIP: the device has no video processing"
    exit 77
fi

passes=0
failures=0
# swscale's filter. Without accurate_rnd swscale has shortcuts that repeat chroma samples (planar 4:2:0 and 4:2:2 to
# planar RGB).
software="flags=bilinear+accurate_rnd"
# convert <name> <planes drawn> <input layout> <VA filters> <output layout> <output planes> <software filters>: one
# conversion on the GPU and the same one in swscale. Without VA filters the download converts. Returns 77 when the
# first conversion into a layout finds that the processing configuration does not list it.
convert() {
    local name=$1 drawn=$2 input=$3 va=$4 output=$5 planes=$6 reference=$7 status psnr verdict
    "$FFMPEG" -hide_banner -nostdin -v info -init_hw_device vaapi=va:"$NODE" -filter_hw_device va -f lavfi \
        -i "testsrc2=size=352x288:rate=25,format=$drawn,gblur=sigma=3" -frames:v 4 -lavfi \
        "format=$input,split[a][b];[a]hwupload,${va:+$va,}hwdownload,format=$output,format=$planes[c];[b]$reference,format=$planes[d];[c][d]psnr" \
        -f null - > "$OUT/$name.log" 2>&1
    status=$?
    if [ $status -ne 0 ] && [ "$name" = "$output-into" ] &&
        grep -q "Hardware does not support output format $output\." "$OUT/$name.log"; then
        return 77
    fi
    psnr=$(grep -oE 'PSNR .*' "$OUT/$name.log" | tail -1 | sed -E 's/ average:.*//; s/PSNR //')
    verdict=PASS
    if [ $status -ne 0 ] || ! awk -v planes="$psnr" 'BEGIN {
            n = split(planes, plane, " ")
            for (i = 1; i <= n; i++) {
                split(plane[i], value, ":")
                if ((value[2] != "inf") && (value[2] + 0 < 50)) exit 1
            }
            exit n < 3
        }'; then
        verdict=FAIL
        failures=$((failures + 1))
    else
        passes=$((passes + 1))
    fi
    printf "%s %-16s status=%-3s %s\n" $verdict "$name" $status "${psnr:-no picture}"
}

# The layouts, each with the planes of its samples and the first column and row of the crop.
while read -r layout planes x y; do
    case "$layout" in
        nv12|p010le) ;;
        *)
            if ! grep -q "Format 0x[0-9a-f]* -> $layout\.$" "$OUT/formats.log" || ! grep -q "^IO... $layout " <<< "$pixfmts"; then
                echo "SKIP $layout: the driver or this FFmpeg does not have the layout"
                continue
            fi
            ;;
    esac
    case "$planes" in
        *10le|*12le) source=p010le; drawn=yuv420p10le ;;
        *) source=nv12; drawn=yuv420p ;;
    esac
    size="w=480:h=400"
    if ! convert "$layout-into" $drawn $source "scale_vaapi=$size:format=$layout" "$layout" "$planes" \
        "scale=$size:$software"; then
        echo "SKIP $layout: the processing configuration does not list the layout"
        continue
    fi
    convert "$layout-out" "$planes" "$layout" "scale_vaapi=format=nv12" nv12 yuv420p "scale=$software"
    crop="crop=w=300:h=200:x=$x:y=$y:exact=1"
    convert "$layout-crop" "$planes" "$layout" "$crop,scale_vaapi=w=360:h=240:format=p010" p010le yuv420p10le \
        "$crop,scale=w=360:h=240:$software"
    convert "$layout-fromrgb" yuv444p rgba "scale_vaapi=format=$layout:out_range=tv" "$layout" "$planes" "scale=$software"
    convert "$layout-torgb" "$planes" "$layout" "scale_vaapi=format=rgba" rgba gbrp "scale=$software"
    if [ "$layout" = nv12 ]; then
        convert "$layout-image" "$planes" "$layout" "" p010le yuv420p10le "scale=$software"
    else
        convert "$layout-image" "$planes" "$layout" "" nv12 yuv420p "scale=$software"
    fi
done <<'LAYOUTS'
nv12 yuv420p 32 16
p010le yuv420p10le 32 16
p012le yuv420p12le 32 16
yuyv422 yuv422p 32 17
uyvy422 yuv422p 32 17
yuv422p yuv422p 32 17
y210le yuv422p10le 32 17
y212le yuv422p12le 32 17
yuv444p yuv444p 31 17
vuyx yuv444p 31 17
xv30le yuv444p10le 31 17
xv36le yuv444p12le 31 17
LAYOUTS
echo "$passes of $((passes + failures)) conversions right"
[ $((passes + failures)) -eq 0 ] && exit 77
[ $failures -eq 0 ]
