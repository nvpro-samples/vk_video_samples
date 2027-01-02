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

# vkva_format_streams.sh: sourced by vkva_ffmpeg_decode.sh and vkva_gst_decode.sh for their --formats option.
#
# make_format_streams <dir>: codes 24 frames of testsrc2 with B pictures in each format that VA clients decode
# and the samples do not have: 10-bit H.264, and H.265 in 12-bit 4:2:0 and in 4:2:2 and 4:4:4 at 8, 10 and 12
# bits. testsrc2 draws in the format itself, with every chroma sample and all bits. $FFMPEG codes the frames with
# libx264 and libx265. Sets FORMAT_STREAMS to the paths, and prints a SKIP line for a format this FFmpeg's
# encoders do not code.
make_format_streams() {
    local dir=$1 name encoder format coded options
    FORMAT_STREAMS=()
    mkdir -p "$dir"
    while read -r name encoder format; do
        options=(-crf 24 -bf 2 -g 12)
        [ "$encoder" = libx265 ] && options=(-crf 24 -x265-params bframes=2:keyint=12:log-level=error)
        "$FFMPEG" -hide_banner -nostdin -y -v error -f lavfi -i "testsrc2=size=352x288:rate=25,format=$format" \
            -frames:v 24 -pix_fmt "$format" -c:v "$encoder" "${options[@]}" "$dir/$name" > "$dir/$name.log" 2>&1
        coded=$("$FFPROBE" -v error -select_streams v:0 -show_entries stream=pix_fmt -of csv=p=0 "$dir/$name" 2>&1 | head -1)
        if [ "$coded" = "$format" ]; then
            FORMAT_STREAMS+=("$dir/$name")
        else
            echo "SKIP $name: this FFmpeg's $encoder does not code $format"
        fi
    done <<'STREAMS'
h264-420-10.h264 libx264 yuv420p10le
h265-420-12.h265 libx265 yuv420p12le
h265-422-8.h265 libx265 yuv422p
h265-422-10.h265 libx265 yuv422p10le
h265-422-12.h265 libx265 yuv422p12le
h265-444-8.h265 libx265 yuv444p
h265-444-10.h265 libx265 yuv444p10le
h265-444-12.h265 libx265 yuv444p12le
STREAMS
}
