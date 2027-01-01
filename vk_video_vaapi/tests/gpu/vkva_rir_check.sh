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
#
# vkva_rir_check.sh --encoder <vkva-rir-encode> --source <yuv420p | testsrc> --size WxH --out <dir>
#     [--device <render node> | auto] [--frames N] [--rows R] [--codecs "h264 h265"] [--encoder-args "<more vkva-rir-encode options>"] [--min-source-db D]
#
# --source testsrc: FFmpeg's testsrc2 at the size, N frames, written to <dir>/testsrc.yuv.
# --device auto, the default: the first render node whose driver encodes with rolling intra refresh. A node where that
# encode fails is taken too, so that the run reports the failure.
#
# Rolling intra refresh by rows through a VA driver (LIBVA_DRIVER_NAME, LIBVA_DRIVERS_PATH), checked by what it is
# for: a decoder that joins a stream without its IDR picture recovers once a cycle has refreshed every row.
#
# For each codec, vkva-rir-encode codes the source twice with RIR (and twice without, the control): once as it is,
# once with a flat gray first picture. The spliced stream takes the parameter sets and the gray IDR picture of the
# second and the P pictures of the first, so a decoder's first reference differs from the encoder's. FFmpeg's
# software decoder decodes the plain and the spliced streams; the luma PSNR of the spliced decode against the plain
# one, per picture, measures the drift. With refresh the pictures after one cycle (ceil(rows / R)) recover; without
# it the drift stays. Passes when the decodes have no errors and, after the cycle, the refreshed stream's mean PSNR is
# at least 3 dB above the control's, and every plain decode matches the source: its mean luma PSNR against the source
# frames it coded is at least D dB (default 30). The drift measure compares two decodes of one encoder's output, so a
# stream whose syntax a decoder reads differently from the encoder (both decodes equally wrong) passes it; the source
# check catches that. Exit 0 passes, 1 fails, 77 skips (no FFmpeg, or the encoder skips).
set -u
ENC=""; DEV=auto; SRC=""; SIZE=""; OUT=""; FRAMES=40; ROWS=2; CODECS="h264 h265"; ENC_ARGS=""; MIN_SOURCE_DB=30
while [ $# -gt 0 ]; do
    case $1 in
        --encoder) ENC=$2; shift 2 ;;
        --device) DEV=$2; shift 2 ;;
        --source) SRC=$2; shift 2 ;;
        --size) SIZE=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        --frames) FRAMES=$2; shift 2 ;;
        --min-source-db) MIN_SOURCE_DB=$2; shift 2 ;;
        --rows) ROWS=$2; shift 2 ;;
        --codecs) CODECS=$2; shift 2 ;;
        --encoder-args) ENC_ARGS=$2; shift 2 ;;
        *) echo "unknown option $1"; exit 1 ;;
    esac
done
[ -n "$ENC" ] && [ -n "$DEV" ] && [ -n "$SRC" ] && [ -n "$SIZE" ] && [ -n "$OUT" ] || { echo "missing options"; exit 1; }
FFMPEG=${FFMPEG:-ffmpeg}
command -v "$FFMPEG" > /dev/null || { echo "SKIP: no FFmpeg"; exit 77; }
mkdir -p "$OUT"
W=${SIZE%x*}; H=${SIZE#*x}
if [ "$SRC" = testsrc ]; then
    SRC=$OUT/testsrc.yuv
    "$FFMPEG" -hide_banner -nostdin -v error -f lavfi -i testsrc2=size=${SIZE}:rate=30 -frames:v "$FRAMES" \
        -pix_fmt yuv420p -f rawvideo -y "$SRC" || { echo "SKIP: FFmpeg cannot make testsrc2"; exit 77; }
fi
CYCLE=$(( (H / 16 + ROWS - 1) / ROWS ))

if [ "$DEV" = auto ]; then
    for candidate in /dev/dri/renderD*; do
        for codec in $CODECS; do
            "$ENC" --codec $codec --device "$candidate" --source "$SRC" --size "$SIZE" --frames 2 --rows "$ROWS" $ENC_ARGS \
                --out "$OUT/probe.$codec" > "$OUT/probe.log" 2>&1
            if [ $? != 77 ]; then DEV=$candidate; break 2; fi
        done
    done
    [ "$DEV" = auto ] && { echo "SKIP: no render node encodes with rolling intra refresh"; exit 77; }
    echo "node $DEV"
fi

# splice.py <plain> <gray> <out> <codec>: the gray stream up to its first non-IDR VCL NAL unit, then the plain stream
# from its first one.
SPLICE_PY=$(cat <<'PY'
import sys
plain, gray, out, codec = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
def first_p(data):
    i = 0
    while True:
        i = data.find(b"\x00\x00\x01", i)
        if i < 0 or i + 3 >= len(data):
            return -1
        start = i - 1 if (i > 0 and data[i - 1] == 0) else i
        h = data[i + 3]
        t = (h & 0x1f) if codec == "h264" else ((h >> 1) & 0x3f)
        if (codec == "h264" and t == 1) or (codec == "h265" and t <= 9):
            return start
        i += 3
a = open(plain, "rb").read(); b = open(gray, "rb").read()
pa, pb = first_p(a), first_p(b)
if pa < 0 or pb < 0:
    sys.exit("no P picture")
open(out, "wb").write(b[:pb] + a[pa:])
PY
)
# drift.py <reference yuv> <decoded yuv> <w> <h> <cycle>: per-picture luma PSNR; the mean after the cycle.
DRIFT_PY=$(cat <<'PY'
import sys
import numpy as np
r, d, w, h, cycle = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5])
fs = w * h * 3 // 2
x = np.fromfile(r, np.uint8); y = np.fromfile(d, np.uint8)
n = min(len(x), len(y)) // fs
p = []
for i in range(n):
    m = ((x[i * fs:i * fs + w * h].astype(np.float64) - y[i * fs:i * fs + w * h]) ** 2).mean()
    p.append(100.0 if m == 0 else 10 * np.log10(255 * 255 / m))
after = p[cycle + 1:] if n > cycle + 1 else []
print(f"{n} {np.mean(after) if after else 0:.2f} " + ",".join(f"{v:.1f}" for v in p))
PY
)

# source.py <source yuv> <decoded yuv> <w> <h>: mean luma PSNR of the decoded pictures against the source's, the
# source read from its start again where the encoder rewound it.
SOURCE_PY=$(cat <<'PY'
import sys
import numpy as np
s, d, w, h = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
fs = w * h * 3 // 2
x = np.fromfile(s, np.uint8); y = np.fromfile(d, np.uint8)
ns, nd = len(x) // fs, len(y) // fs
p = []
for i in range(nd):
    a = x[(i % ns) * fs:(i % ns) * fs + w * h].astype(np.float64)
    m = ((a - y[i * fs:i * fs + w * h]) ** 2).mean()
    p.append(100.0 if m == 0 else 10 * np.log10(255 * 255 / m))
print(f"{np.mean(p) if p else 0:.2f}")
PY
)

status=0
passed=0
for codec in $CODECS; do
    ext=$codec; [ "$codec" = h265 ] && ext=hevc
    declare -A mean
    for mode in rir norir; do
        flag=""; [ $mode = norir ] && flag="--no-rir"
        base=$OUT/$codec-$mode
        "$ENC" --codec $codec --device "$DEV" --source "$SRC" --size "$SIZE" --frames "$FRAMES" --rows "$ROWS" $flag $ENC_ARGS \
            --out $base.plain.$ext > $base.plain.log 2>&1
        rc=$?
        if [ $rc = 77 ]; then echo "$codec $mode: SKIP ($(grep -m1 SKIP $base.plain.log))"; mean[$mode]=skip; continue; fi
        "$ENC" --codec $codec --device "$DEV" --source "$SRC" --size "$SIZE" --frames "$FRAMES" --rows "$ROWS" $flag $ENC_ARGS \
            --gray-first --out $base.gray.$ext > $base.gray.log 2>&1
        rc2=$?
        if [ $rc != 0 ] || [ $rc2 != 0 ]; then echo "$codec $mode: FAIL encode rc=$rc/$rc2"; status=1; mean[$mode]=fail; continue; fi
        python3 -c "$SPLICE_PY" $base.plain.$ext $base.gray.$ext $base.spliced.$ext $codec || { status=1; mean[$mode]=fail; continue; }
        e1=$("$FFMPEG" -hide_banner -nostdin -v error -i $base.plain.$ext -f rawvideo -pix_fmt yuv420p -y $base.plain.yuv 2>&1 | grep -c .)
        e2=$("$FFMPEG" -hide_banner -nostdin -v error -i $base.spliced.$ext -f rawvideo -pix_fmt yuv420p -y $base.spliced.yuv 2>&1 | grep -c .)
        read -r n m per <<< "$(python3 -c "$DRIFT_PY" $base.plain.yuv $base.spliced.yuv $W $H $CYCLE)"
        sp=$(python3 -c "$SOURCE_PY" "$SRC" $base.plain.yuv $W $H)
        echo "$codec $mode: frames=$n decode_errors=$e1/$e2 source_psnr=$sp cycle=$CYCLE mean_after_cycle=$m per_picture=$per"
        if [ "$e1" != 0 ] || [ "$n" != "$FRAMES" ]; then status=1; fi
        if ! python3 -c "import sys; sys.exit(0 if float('$sp') >= float('$MIN_SOURCE_DB') else 1)"; then
            echo "$codec $mode: FAIL the plain decode is $sp dB from the source (at least $MIN_SOURCE_DB)"; status=1; mean[$mode]=fail
        fi
        mean[$mode]=$m
    done
    if [ "${mean[rir]}" = skip ]; then
        :
    elif [ "${mean[rir]}" != fail ] && [ "${mean[norir]}" != fail ] && [ "${mean[norir]}" != skip ]; then
        if python3 -c "import sys; sys.exit(0 if float('${mean[rir]}') >= float('${mean[norir]}') + 3 else 1)"; then
            echo "$codec: PASS (refresh ${mean[rir]} dB after the cycle, control ${mean[norir]} dB)"
            passed=1
        else
            echo "$codec: FAIL (refresh ${mean[rir]} dB after the cycle, control ${mean[norir]} dB)"; status=1
        fi
    fi
    unset mean
done
[ $status = 0 ] && [ $passed = 0 ] && status=77
exit $status
