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
"""A decode context configured with no DPB slot count (DecodeFormat::dpbSlotCount 0, as a VA-API
client gives for H.265, VP9 and AV1) takes the session's slots and maps every picture to the slots
it takes with the stream's count: the adapter traces of a stream with and without --dpb-slots-zero
are equal but for the sequence and session lines, which report the counts."""

import argparse
import subprocess
import sys


def trace(tool, codec, fmt, stream, out, zero):
    args = [tool, "--codec", codec, "--format", fmt, "-i", stream, "-o", out]
    if zero:
        args.append("--dpb-slots-zero")
    result = subprocess.run(args, capture_output=True, text=True, check=False)
    if result.returncode != 0:
        sys.exit(f"{' '.join(args)} failed ({result.returncode}): {result.stderr}")
    with open(out, encoding="utf-8") as f:
        return f.read().splitlines()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tool", required=True)
    parser.add_argument("--codec", required=True)
    parser.add_argument("--format", required=True)
    parser.add_argument("--stream", required=True)
    parser.add_argument("--out", required=True)
    args = parser.parse_args()
    given = trace(args.tool, args.codec, args.format, args.stream, args.out + ".given.trace", False)
    zero = trace(args.tool, args.codec, args.format, args.stream, args.out + ".zero.trace", True)
    def pictures(lines):
        return [line for line in lines if not line.startswith(("seq ", "session "))]
    sessions = [line for line in zero if line.startswith("session ")]
    if not sessions or not pictures(given):
        sys.exit("the stream configured no session or decoded no picture")
    if pictures(given) != pictures(zero):
        for i, (a, b) in enumerate(zip(pictures(given), pictures(zero))):
            if a != b:
                sys.exit(f"line {i} differs:\n  given: {a}\n  zero:  {b}")
        sys.exit("the traces differ in length")
    print(f"{len(pictures(given))} lines equal; zero-count sessions: {sorted(set(sessions))}")


if __name__ == "__main__":
    main()
