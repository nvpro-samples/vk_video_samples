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
"""Compares the slots of two producers of one stream's reference state.

    vvs_dpb_map_compare.py --adapter-trace <vk-video-adapter-trace output>
                           (--replay <vkvideo-dpb-map-replay output> | --slots-trace <slot trace>)

--slots-trace takes another producer's slot trace in the adapter trace's syntax: per picture
"pic index=<n> context=<c> target=S<k>", its h264 or h265 line, "setup slot=<s>" and
"ref slot=<s> res=S<k>|- ... flags=<...>".

Both runs give each picture its setup slot and each reference a slot. The two producers number their
pictures differently, so a picture is named by the decode that set it up: D<n> for the n-th decode,
kept by the second field of an H.264 pair. Per picture the comparison takes the setup slot, the
H.264 complementary_field_pair, every reference as (slot, picture name, gap frame and its frame_num),
and the H.265 RefPicSet lists. It prints the pictures that differ and a summary line:

    same <n> of <total>, first difference at decode <i>

Exit status: 0 every picture the same, 1 a difference, 2 an input it cannot read.
"""
import argparse
import re
import sys

FIELD = re.compile(r"(\w+)=(\[[^\]]*\]|\S+)")


def fields(line):
    return dict(FIELD.findall(line))


def adapter_pictures(path):
    pictures, pic = [], {}
    for line in open(path, encoding="utf-8", errors="replace"):
        if line.startswith("pic "):
            f = fields(line)
            pic = {"target": f["idx"], "setup": f["setup"], "pair": "0", "refs": [], "lists": None}
            pictures.append(pic)
        elif line.startswith("pic-refused"):
            pictures.append({"refused": True})
            pic = {}
        elif pic and line.startswith("  h264 "):
            flags = fields(line).get("flags", "")
            pic["pair"] = "1" if "second" in flags.split("|") else "0"
        elif pic and line.startswith("  h265 "):
            f = fields(line)
            pic["lists"] = (f.get("before"), f.get("after"), f.get("lt"))
        elif pic and line.startswith("  ref "):
            f = fields(line)
            gap = "nonexisting" in f.get("flags", "").split("|")
            pic["refs"].append((f["slot"], f["res"], gap, f.get("frame_num")))
        elif not line.startswith("  "):
            pic = {}
    return pictures


def replay_pictures(path):
    pictures, pic = [], {}
    for line in open(path, encoding="utf-8", errors="replace"):
        if line.startswith("pic "):
            f = fields(line)
            if "refused" in f:
                pictures.append({"refused": True})
                pic = {}
                continue
            pic = {"target": f["target"], "setup": f["setup"], "pair": f["pair"], "refs": [], "lists": None}
            pictures.append(pic)
        elif pic and line.startswith("  ref "):
            f = fields(line)
            pic["refs"].append((f["slot"], f["res"], f["gap"] == "1", f.get("frame_num")))
        elif pic and line.startswith("  lists "):
            f = fields(line)
            pic["lists"] = (f["before"], f["after"], f["lt"])
    return pictures


def slots_trace_pictures(path):
    pictures, pic = [], {}
    for line in open(path, encoding="utf-8", errors="replace"):
        if line.startswith("pic "):
            pic = {"target": fields(line)["target"], "setup": "-1", "pair": "0", "refs": [], "lists": None}
            pictures.append(pic)
        elif pic and line.startswith("  h264 "):
            pic["pair"] = "1" if "second" in fields(line).get("flags", "").split("|") else "0"
        elif pic and line.startswith("  h265 "):
            f = fields(line)
            pic["lists"] = (f.get("before"), f.get("after"), f.get("lt"))
        elif pic and line.startswith("  setup "):
            pic["setup"] = fields(line)["slot"]
        elif pic and line.startswith("  ref "):
            f = fields(line)
            gap = "nonexisting" in f.get("flags", "").split("|")
            pic["refs"].append((f["slot"], f["res"], gap, f.get("frame_num")))
    return pictures


def named(pictures):
    """Each picture as a comparable record, its surfaces named by the decode that set them up."""
    names, out = {}, []
    for n, pic in enumerate(pictures):
        if pic.get("refused"):
            out.append(("refused",))
            continue
        if pic["pair"] != "1" or pic["target"] not in names:
            names[pic["target"]] = f"D{n}"
        refs = tuple(sorted((slot, names.get(res, "?" + res), gap, frame_num if gap else None)
                            for slot, res, gap, frame_num in pic["refs"]))
        out.append((pic["setup"], pic["pair"], refs, pic["lists"]))
    return out


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--adapter-trace", required=True)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--replay")
    source.add_argument("--slots-trace")
    parser.add_argument("--show", type=int, default=3, help="differences to print")
    args = parser.parse_args(argv)
    try:
        a = named(adapter_pictures(args.adapter_trace))
        b = named(replay_pictures(args.replay) if args.replay else slots_trace_pictures(args.slots_trace))
    except (OSError, KeyError) as e:
        print(f"cannot read: {e}", file=sys.stderr)
        return 2
    same, first, shown = 0, None, 0
    for i in range(max(len(a), len(b))):
        x = a[i] if i < len(a) else None
        y = b[i] if i < len(b) else None
        if x == y:
            same += 1
            continue
        if first is None:
            first = i
        if shown < args.show:
            print(f"decode {i}:\n  adapter {x}\n  replay  {y}")
            shown += 1
    total = max(len(a), len(b))
    print(f"same {same} of {total}" + (f", first difference at decode {first}" if first is not None else ""))
    return 0 if first is None else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
