#!/usr/bin/env python3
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

"""Device-free checks of packet_equivalence.py on the committed packet goldens.

Usage: packet_equivalence_test.py GOLDEN_DIR

Each case rewrites a golden as another producer could write the same packets, or with a real
difference, and checks the verdict and the categories.
"""

import os
import re
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import packet_equivalence as eq  # noqa: E402


def write(directory, name, lines):
    path = os.path.join(directory, name)
    with open(path, "w") as out:
        out.write("\n".join(lines) + "\n")
    return path


def shift_pocs(lines, offset):
    """H.264 POCs from a base of offset, as FFmpeg's VA path writes them."""
    def shift(match):
        values = [str(int(v) + offset) for v in match.group(1).split(",")]
        return "poc=[" + ",".join(values) + "]"
    return [re.sub(r"poc=\[([-0-9,]+)\]", shift, line) if line.startswith(("  setup", "  ref")) else line
            for line in lines]


def drop_picture(lines, index):
    """The trace without picture index, the later pictures renamed as their producer numbers them."""
    out = []
    skipping = False
    for line in lines:
        if line.startswith("pic "):
            skipping = line.startswith(f"pic index={index} ")
        if not skipping:
            out.append(line)

    def rename(match):
        number = int(match.group(1))
        return f"P{number - 1 if number > index else number}"
    return [re.sub(r"\bP([0-9]+)\b", rename, line) for line in out]


def main():
    golden = sys.argv[1]
    with open(os.path.join(golden, "h264-x264-high-bpyramid-64x64.trace")) as f:
        h264 = f.read().splitlines()
    with open(os.path.join(golden, "h265-x265-bpyramid-cra-64x64.trace")) as f:
        h265 = f.read().splitlines()
    with open(os.path.join(golden, "av1-libaom-film-grain-64x64.trace")) as f:
        film_grain = f.read().splitlines()
    failures = []

    def check(name, a, b, equal, categories=(), **options):
        with tempfile.TemporaryDirectory() as work:
            path_a, path_b = write(work, "a.trace", a), write(work, "b.trace", b)
            _, _, found, ok = eq.compare(path_a, path_b, eq.DEFAULT_TAGS, set(), 0, True, **options)
        if ok != equal or not set(categories) <= set(found):
            failures.append(f"{name}: equal={ok}, categories {sorted(found)}")
        print(f"{'PASS' if ok == equal and set(categories) <= set(found) else 'FAIL'} {name}")

    check("identical", h264, h264, True)
    check("poc-base", h264, shift_pocs(h264, 65536), True)
    check("poc-base-absolute", h264, shift_pocs(h264, 65536), False, ["setup.poc"], absolute_poc=True)
    check("skipped-picture", h265, drop_picture(h265, 5), False, ["only-a"])
    changed = [line.replace("frameIdx=1 ", "frameIdx=7 ", 1) if line.startswith("  ref") else line for line in h264]
    check("frame-idx", h264, changed, False, ["ref.frameIdx"])
    no_book = [line for line in h264 if not line.startswith(("  book", "  params", "  info", "  h264", "  bits"))]
    check("reference-state-only", h264, no_book, True)
    # Another producer's numbering of the targets and film-grain outputs.
    renumbered = [re.sub(r"\bP([0-9]+)\b", lambda m: f"P{int(m.group(1)) + 100}", line) for line in film_grain]
    check("output-names", film_grain, renumbered, True)
    no_output = [line.replace(line[line.index(" output="):], " output=-") if line.startswith("pic ") else line
                 for line in film_grain]
    check("output-missing", film_grain, no_output, False, ["pic.output"])
    if failures:
        print("\n".join(failures))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
