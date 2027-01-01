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

# vkva_ffmpeg_encode.sh --drivers <dir> [--node <render node>] [--out <dir>]
#
# Codes 24 frames of FFmpeg's testsrc2 with its VA encoders (h264_vaapi, hevc_vaapi and av1_vaapi) through
# vulkan_drv_video.so, one case per encoder and input layout: 4:2:0, 4:2:2 and 4:4:4 at 8 and 10 bits. testsrc2 draws
# in the samples' own format, with every chroma sample and all bits. No size is a multiple of a macroblock, so an
# H.264 or H.265 stream needs its cropping. The larger H.265 size is no multiple of 32 after that either: an engine may
# read its input in blocks of 32x32 samples, past the last macroblock. FFmpeg's software decoder decodes each stream. A
# case passes when every frame comes back in the input's size, chroma subsampling and bit depth, with an average PSNR of
# at least 35 dB against the input.
#
# The last cases code four frames of noise at the lowest quantizer, 1080 rows high, and need 45 dB. Noise takes more bytes
# than the raw picture (the line has both), which the driver's bitstream buffer must hold. An encoder that keeps its
# pictures below the raw size does not test that, and the case is skipped.
#
# A case is also skipped when the driver or this FFmpeg does not have its layout or its profile, or this FFmpeg does not
# write the layout. FFmpeg's h264_vaapi codes 4:2:0 alone.
#
# Environment: FFMPEG and FFPROBE (default: from PATH), VULKAN_VA_DEVICE_UUID to name the GPU. The run opens the
# GPU.
#
# Exit status: 0 when every case passes, 1 when one fails, 77 (skipped) when there is no FFmpeg with VA-API, no
# render node the driver takes, or every case is skipped.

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
FFPROBE=${FFPROBE:-$(command -v ffprobe)}
if [ -z "$DRIVERS" ] || [ ! -f "$DRIVERS/vulkan_drv_video.so" ]; then
    echo "usage: $0 --drivers <dir holding vulkan_drv_video.so> [--node <render node>] [--out <dir>]"
    exit 2
fi
if [ -z "$FFMPEG" ] || [ -z "$FFPROBE" ] || ! "$FFMPEG" -hide_banner -hwaccels 2>/dev/null | grep -qx vaapi; then
    echo "SKIP: no FFmpeg with the VA-API hwaccel (set FFMPEG and FFPROBE)"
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
# it writes with an O: FFmpeg 5 only reads Y210.
"$FFMPEG" -hide_banner -nostdin -v debug -init_hw_device vaapi=va:"$NODE" -f lavfi -i nullsrc=s=64x64 -frames:v 1 -f null - \
    > "$OUT/formats.log" 2>&1
pixfmts=$("$FFMPEG" -hide_banner -pix_fmts 2>/dev/null)
encoders=$("$FFMPEG" -hide_banner -encoders 2>/dev/null)
decoders=$("$FFMPEG" -hide_banner -decoders 2>/dev/null)

passes=0
failures=0
# Codec, input layout, the planar format of its samples, size, picture (testsrc2, or noise in yuv420p).
while read -r codec layout planes size picture; do
    name=$codec-$layout-$size
    [ "$picture" = noise ] && name=$name-noise
    if ! grep -q " ${codec}_vaapi " <<< "$encoders"; then
        echo "SKIP $name: this FFmpeg has no ${codec}_vaapi"
        continue
    fi
    # FFmpeg's own av1 decoder needs a hardware one behind it.
    if [ "$codec" = av1 ] && ! grep -qE ' (libdav1d|libaom-av1|libgav1) ' <<< "$decoders"; then
        echo "SKIP $name: this FFmpeg has no software AV1 decoder to check the encode with"
        continue
    fi
    case "$layout" in
        nv12|p010le) ;;
        *)
            if ! grep -q "Format 0x[0-9a-f]* -> $layout\.$" "$OUT/formats.log" || ! grep -q "^.O... $layout " <<< "$pixfmts"; then
                echo "SKIP $name: the driver or this FFmpeg does not have the layout"
                continue
            fi
            ;;
    esac
    frames=24
    source=(-f lavfi -i "testsrc2=size=$size:rate=25,format=$planes")
    quality=24
    floor=35
    raw=$((${size%x*} * ${size#*x} * 3 / 2))
    if [ "$picture" = noise ]; then
        frames=4
        head -c $((raw * frames)) /dev/urandom > "$OUT/$name.yuv"
        source=(-f rawvideo -pixel_format "$planes" -video_size "$size" -framerate 25 -i "$OUT/$name.yuv")
        quality=1
        floor=45
    fi
    # FFmpeg's AV1 quantizer is a base_q_idx.
    container=$codec
    quantizer=(-qp $quality)
    if [ "$codec" = av1 ]; then
        container=ivf
        [ "$picture" = noise ] || quality=80
        quantizer=(-global_quality $quality)
    fi
    stream=$OUT/$name.$container
    "$FFMPEG" -hide_banner -nostdin -y -v verbose -init_hw_device vaapi=va:"$NODE" -filter_hw_device va "${source[@]}" \
        -frames:v $frames -vf "format=$layout,hwupload" -c:v "${codec}_vaapi" -rc_mode CQP "${quantizer[@]}" -bf 2 -g 12 \
        -f "$container" "$stream" > "$OUT/$name.log" 2>&1
    status=$?
    if [ $status -ne 0 ] &&
        grep -qE 'No usable encoding (profile|entrypoint) found|Surface RT format .* not supported' "$OUT/$name.log"; then
        echo "SKIP $name: the driver or this FFmpeg does not have the profile"
        rm -f "$OUT/$name.yuv"
        continue
    fi
    coded=$("$FFPROBE" -v error -count_frames -select_streams v:0 -show_entries stream=width,height,pix_fmt,nb_read_frames \
        -of csv=p=0 "$stream" 2> /dev/null | head -1)
    psnr=$("$FFMPEG" -hide_banner -nostdin -v info -i "$stream" "${source[@]}" -lavfi \
        "[0:v]setpts=N/25/TB[a];[1:v]trim=end_frame=$frames,setpts=N/25/TB[b];[a][b]psnr" -f null - 2>&1 |
        grep -oE 'average:[0-9.a-z]+' | cut -d: -f2)
    sizes=""
    if [ "$picture" = noise ]; then
        rm -f "$OUT/$name.yuv"
        largest=$("$FFPROBE" -v error -select_streams v:0 -show_entries packet=size -of csv=p=0 "$stream" 2> /dev/null |
            tr -d ',' | sort -n | tail -1)
        sizes=" largest picture ${largest:-0} bytes, raw $raw"
    fi
    verdict=PASS
    if [ $status -ne 0 ] || [ "$coded" != "${size%x*},${size#*x},$planes,$frames" ] ||
        ! awk -v p="${psnr:-0}" -v floor=$floor 'BEGIN { exit !((p == "inf") || (p + 0 >= floor)) }'; then
        verdict=FAIL
        failures=$((failures + 1))
    elif [ "$picture" = noise ] && [ "${largest:-0}" -le $raw ]; then
        verdict=SKIP
    else
        passes=$((passes + 1))
    fi
    printf "%s %-20s status=%-3s coded=%-28s psnr=%s%s\n" $verdict "$name" $status "$coded" "${psnr:-none}" "$sizes"
done <<'CASES'
h264 nv12 yuv420p 350x286 testsrc2
h264 p010le yuv420p10le 350x286 testsrc2
h264 yuyv422 yuv422p 350x287 testsrc2
h264 y210le yuv422p10le 350x287 testsrc2
h264 yuv444p yuv444p 351x287 testsrc2
hevc nv12 yuv420p 350x286 testsrc2
hevc p010le yuv420p10le 350x286 testsrc2
hevc yuyv422 yuv422p 350x287 testsrc2
hevc y210le yuv422p10le 350x287 testsrc2
hevc yuv444p yuv444p 351x287 testsrc2
hevc xv30le yuv444p10le 351x287 testsrc2
hevc xv30le yuv444p10le 641x361 testsrc2
av1 nv12 yuv420p 350x286 testsrc2
av1 p010le yuv420p10le 350x286 testsrc2
h264 nv12 yuv420p 1920x1080 noise
hevc nv12 yuv420p 1920x1080 noise
av1 nv12 yuv420p 1920x1080 noise
CASES
echo "$passes of $((passes + failures)) encodes right"
[ $((passes + failures)) -eq 0 ] && exit 77
[ $failures -eq 0 ]
