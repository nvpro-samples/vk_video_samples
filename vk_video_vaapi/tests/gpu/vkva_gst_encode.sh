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

# vkva_gst_encode.sh --drivers <dir> [--out <dir>]
#
# Codes 24 frames of FFmpeg's testsrc2 through vulkan_drv_video.so with GStreamer's own VA encoders (the "va" plugin
# of gst-plugins-bad: vah264enc, vah265enc, vaav1enc), one case per encoder and input format: 4:2:0, 4:2:2 and 4:4:4 at
# 8 and 10 bits. GStreamer is a VA client of its own: it packs its own parameter sets, builds its own reference lists and
# uploads its frames with vaPutImage or through a derived image. No size is a multiple of a macroblock, so an H.264 or
# H.265 stream needs its cropping. FFmpeg's software decoder decodes each stream. A case passes when every frame comes back
# in the input's size, chroma subsampling and bit depth, with an average PSNR of at least 35 dB against the input, and the
# stream names the profile of its samples. GStreamer's own parameter sets name Main for 10-bit H.265.
#
# A case is skipped when GStreamer does not have the encoder, the encoder does not list the input format, or this FFmpeg
# does not write the format or has no software decoder. GStreamer's vah264enc codes 4:2:0 at 8 bits alone.
#
# Environment: FFMPEG and FFPROBE (default: from PATH), GST_LAUNCH and GST_INSPECT (default: gst-launch-1.0 and
# gst-inspect-1.0 from PATH), VULKAN_VA_DEVICE_UUID to name the GPU. The run opens the GPU.
#
# Exit status: 0 when every case passes, 1 when one fails, 77 (skipped) when GStreamer, its va plugin or FFmpeg is
# missing, the plugin offers no encoder of the driver, or every case is skipped.

set -u
DRIVERS=""
OUT=""
while [ $# -gt 0 ]; do
    case "$1" in
        --drivers) DRIVERS=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        *) echo "unknown argument $1"; exit 2 ;;
    esac
done
FFMPEG=${FFMPEG:-$(command -v ffmpeg)}
FFPROBE=${FFPROBE:-$(command -v ffprobe)}
GST_LAUNCH=${GST_LAUNCH:-$(command -v gst-launch-1.0)}
GST_INSPECT=${GST_INSPECT:-$(command -v gst-inspect-1.0)}
if [ -z "$DRIVERS" ] || [ ! -f "$DRIVERS/vulkan_drv_video.so" ]; then
    echo "usage: $0 --drivers <dir holding vulkan_drv_video.so> [--out <dir>]"
    exit 2
fi
if [ -z "$FFMPEG" ] || [ -z "$FFPROBE" ] || [ -z "$GST_LAUNCH" ] || [ -z "$GST_INSPECT" ]; then
    echo "SKIP: needs FFmpeg, ffprobe, gst-launch-1.0 and gst-inspect-1.0"
    exit 77
fi
OUT=${OUT:-$(mktemp -d)}
mkdir -p "$OUT"
# The va plugin takes only drivers on its allow list unless GST_VA_ALL_DRIVERS is set. A registry of
# the run's own, made anew, keeps every registry cache out of it: a registry holds the encoders the plugin
# found when it was written.
export LIBVA_DRIVER_NAME=vulkan LIBVA_DRIVERS_PATH=$DRIVERS GST_VA_ALL_DRIVERS=1 GST_REGISTRY=$OUT/registry.bin
rm -f "$GST_REGISTRY"
encoders=$("$GST_INSPECT" va 2>/dev/null | grep -oE 'va(render[A-Za-z0-9]+)?(h264|h265|av1)enc' | sort -u | tr '\n' ' ')
if [ -z "$encoders" ]; then
    echo "SKIP: GStreamer's va plugin offers no encoder through vulkan_drv_video.so"
    exit 77
fi
echo "encoders $encoders; $("$GST_LAUNCH" --version | head -1); FFmpeg $("$FFMPEG" -hide_banner -version |
    head -1 | cut -d' ' -f3); output $OUT"
decoders=$("$FFMPEG" -hide_banner -decoders 2>/dev/null)
pixfmts=$("$FFMPEG" -hide_banner -pix_fmts 2>/dev/null)

passes=0
failures=0
# GStreamer's encoder and input format, that format's name in rawvideoparse, FFmpeg's name for it, the planar format of
# its samples, the profile the stream names (* for any), size. The widths are multiples of 4, where GStreamer's rows have
# no padding.
while read -r encoder format parse packed planes profile size; do
    name=$encoder-$format
    sink=$("$GST_INSPECT" "$encoder" 2> /dev/null | sed -n '/SINK template/,/SRC template/p')
    if ! grep -qE "[^A-Za-z0-9_]$format([^A-Za-z0-9_]|\$)" <<< "$sink"; then
        echo "SKIP $name: GStreamer's va plugin has no $encoder that takes $format"
        continue
    fi
    if ! grep -q "^.O... $packed " <<< "$pixfmts"; then
        echo "SKIP $name: this FFmpeg does not write $packed"
        continue
    fi
    quality=(rate-control=cqp qpi=24 qpp=24 qpb=24 key-int-max=12 b-frames=2)
    case "$encoder" in
        vah264enc) demuxer=h264; parser=(h264parse ! video/x-h264,stream-format=byte-stream) ;;
        vah265enc) demuxer=hevc; parser=(h265parse ! video/x-h265,stream-format=byte-stream) ;;
        vaav1enc)
            # FFmpeg's own av1 decoder needs a hardware one behind it.
            if ! grep -qE ' (libdav1d|libaom-av1|libgav1) ' <<< "$decoders"; then
                echo "SKIP $name: this FFmpeg has no software AV1 decoder to check the encode with"
                continue
            fi
            quality=(rate-control=cqp qp=80 key-int-max=12)
            demuxer=obu
            parser=(av1parse ! video/x-av1,stream-format=obu-stream,alignment=tu)
            ;;
    esac
    source="testsrc2=size=$size:rate=25,format=$planes"
    stream=$OUT/$name.$demuxer
    rm -f "$stream"
    "$FFMPEG" -hide_banner -nostdin -y -v error -f lavfi -i "$source" -frames:v 24 -pix_fmt "$packed" -f rawvideo \
        "$OUT/$name.raw" > "$OUT/$name.log" 2>&1
    "$GST_LAUNCH" filesrc location="$OUT/$name.raw" ! rawvideoparse format="$parse" width="${size%x*}" height="${size#*x}" \
        framerate=25/1 ! "video/x-raw,format=$format" ! "$encoder" "${quality[@]}" ! "${parser[@]}" ! \
        filesink location="$stream" >> "$OUT/$name.log" 2>&1
    status=$?
    rm -f "$OUT/$name.raw"
    coded=$("$FFPROBE" -v error -f $demuxer -count_frames -select_streams v:0 \
        -show_entries stream=profile,width,height,pix_fmt,nb_read_frames -of csv=p=0 "$stream" 2> /dev/null | head -1)
    psnr=$("$FFMPEG" -hide_banner -nostdin -v info -f $demuxer -i "$stream" -f lavfi -i "$source" -lavfi \
        "[0:v]setpts=N/25/TB[a];[1:v]trim=end_frame=24,setpts=N/25/TB[b];[a][b]psnr" -f null - 2>&1 |
        grep -oE 'average:[0-9.a-z]+' | cut -d: -f2)
    verdict=PASS
    # shellcheck disable=SC2053 # the profile may be a pattern
    if [ $status -ne 0 ] || [[ "$coded" != ${profile//_/ },${size%x*},${size#*x},$planes,24 ]] ||
        ! awk -v p="${psnr:-0}" 'BEGIN { exit !((p == "inf") || (p + 0 >= 35)) }'; then
        verdict=FAIL
        failures=$((failures + 1))
    else
        passes=$((passes + 1))
    fi
    printf "%s %-20s status=%-3s coded=%-34s psnr=%s\n" $verdict "$name" $status "$coded" "${psnr:-none}"
done <<'CASES'
vah264enc NV12 nv12 nv12 yuv420p * 356x286
vah265enc NV12 nv12 nv12 yuv420p Main 356x286
vah265enc P010_10LE p010-10le p010le yuv420p10le Main_10 356x286
vah265enc YUY2 yuy2 yuyv422 yuv422p Rext 356x287
vah265enc Y210 y210 y210le yuv422p10le Rext 356x287
vah265enc Y444 y444 yuv444p yuv444p Rext 356x287
vah265enc VUYA vuya vuya yuv444p Rext 356x287
vah265enc Y410 y410 xv30le yuv444p10le Rext 356x287
vaav1enc NV12 nv12 nv12 yuv420p Main 356x286
vaav1enc P010_10LE p010-10le p010le yuv420p10le Main 356x286
CASES
echo "$passes of $((passes + failures)) encodes right"
[ $((passes + failures)) -eq 0 ] && exit 77
[ $failures -eq 0 ]
