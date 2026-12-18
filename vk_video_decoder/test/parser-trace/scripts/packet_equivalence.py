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

"""Compares the packet traces two producers wrote for one stream.

Usage: packet_equivalence.py A B [--tags pic,setup,ref,names] [--ignore tag.key,...] [--absolute-poc] [--show N] [-q]
       packet_equivalence.py --pairs LIST [--tags ...] [--ignore ...] [--absolute-poc] [--show N]

A and B are packet traces (vkvideo_packet/PacketTrace.h): one from the parser's adapter
(vk-video-adapter-trace --packet-trace, or the decoder sample's --packetTrace), one from another
producer of the same stream, such as the VA translator (vkva-packet-trace over a VA capture). The
pictures are paired in decode order, by their setup POC and frame_num relative to the first picture's,
so a picture one producer skips (a RASL picture after a CRA, a picture its client drops) shows as
"only-a" or "only-b" and the pictures after it still pair. For each pair the lines of the compared
tags must be equal:

  pic     the target and the output, named by decode order
  setup   the picture's own reference information and coded size
  ref     the reference state, in the trace's canonical order
  names   the H.265 RefPicSet lists, or the AV1 and VP9 reference names, as picture names

Other tags hold what only one producer has or what may differ by design: "picture" (the parser's
field and display flags), "book" (timestamps and counters, which VA has none of), "params", "info",
the codec line and "bits" (not yet built by the VA translator), "result", "seq", "configure", "disp".
--tags adds them to the comparison. --ignore drops single keys, such as ref.frameIdx.

H.264 and H.265 POCs are compared relative to the picture's own POC, as the decoding process uses
them only as differences: FFmpeg's VA path starts H.264 POCs at 65536, the parser at 0. The POC of a
field a line does not describe, the other field of a field picture's setup or of a one-field
reference, is not compared. --absolute-poc compares every POC as written.

The reference state of an AV1 or VP9 picture that names no reference, a key frame or an intra-only
frame, is not compared: the picture reads none of it, one producer lists the frames held before
the picture refreshes them and the other none, and what the state keeps for later pictures shows
in their own reference states, which are compared. --intra-refs compares it too.

Prints the number of pictures, the equal ones, the categories of difference (tag.key, tag.count for
a different number of lines, only-a and only-b for unpaired pictures) with the first picture of A
that shows each, and the first N differing pictures in full. Exits 0 when every picture is paired
and equal, 1 otherwise, 2 for an unreadable trace.

--pairs LIST reads "name A B" lines and reports per pair and in total.
"""

import argparse
import difflib
import re
import sys
from collections import OrderedDict

DEFAULT_TAGS = ["pic", "setup", "ref", "names"]


def read_trace(path):
    """Returns the pictures of a trace: [[(tag, text), ...], ...]; a picture starts at its pic line."""
    pictures = []
    with open(path) as trace:
        first = trace.readline()
        if not first.startswith("packet-trace "):
            raise ValueError(f"{path} is not a packet trace")
        for line in trace:
            line = line.rstrip("\n")
            if line.startswith("pic "):
                pictures.append([("pic", line[4:])])
            elif line.startswith("  ") and pictures:
                tag, _, text = line.strip().partition(" ")
                pictures[-1].append((tag, text))
    return pictures


def tokens(text, tag, ignore):
    """The key=value tokens of a line, without the ignored keys, as an ordered dict."""
    result = OrderedDict()
    for token in text.split(" "):
        key, _, value = token.partition("=")
        if f"{tag}.{key}" not in ignore:
            result[key] = value
    return result


def field_mask(flags):
    """Which of an H.264 [top, bottom] POC pair a line's flags make meaningful."""
    names = flags.split("|")
    top, bottom = "top" in names, "bottom" in names
    if top == bottom:
        return (True, True)
    return (top, bottom)


def relative_pocs(picture):
    """The picture with its setup and reference POCs made relative to its own POC, and the POC of a
    field the line does not describe (the other field of an H.264 field picture or reference) shown
    as "*": the decoding process reads neither."""
    own = None
    for tag, text in picture:
        if tag == "setup":
            fields = tokens(text, tag, set())
            if "poc" in fields:
                values = [int(v) for v in fields["poc"].strip("[]").split(",")]
                mask = field_mask(fields.get("flags", "-")) if len(values) == 2 else (True,)
                used = [v for v, m in zip(values, mask) if m]
                own = min(used)
    if own is None:
        return picture
    result = []
    for tag, text in picture:
        if tag in ("setup", "ref"):
            fields = tokens(text, tag, set())
            mask = field_mask(fields.get("flags", "-"))
            out = []
            for token in text.split(" "):
                key, _, value = token.partition("=")
                if key == "poc":
                    numbers = [int(v) - own for v in value.strip("[]").split(",")]
                    if value.startswith("["):
                        shown = [str(n) if m else "*" for n, m in zip(numbers, mask)]
                        token = f"poc=[{','.join(shown)}]"
                    else:
                        token = f"poc={numbers[0]}"
                out.append(token)
            text = " ".join(out)
        result.append((tag, text))
    return result


def names_no_reference(picture):
    """True for an AV1 or VP9 picture whose reference names are all empty."""
    for tag, text in picture:
        if tag == "names":
            refs = tokens(text, tag, set()).get("refs")
            return refs is not None and all(name == "-" for name in refs.strip("[]").split(","))
    return False


def compare_picture(a, b, tags, ignore, intra_refs=False):
    ignore = ignore | {"pic.index"}
    if not intra_refs and names_no_reference(a) and names_no_reference(b):
        tags = [tag for tag in tags if tag != "ref"]
    """Returns the categories in which two pictures differ."""
    categories = []
    for tag in tags:
        lines_a = [tokens(text, tag, ignore) for t, text in a if t == tag]
        lines_b = [tokens(text, tag, ignore) for t, text in b if t == tag]
        if len(lines_a) != len(lines_b):
            categories.append(f"{tag}.count")
            continue
        for line_a, line_b in zip(lines_a, lines_b):
            for key in OrderedDict.fromkeys(list(line_a) + list(line_b)):
                if line_a.get(key) != line_b.get(key):
                    category = f"{tag}.{key}"
                    if category not in categories:
                        categories.append(category)
    return categories


def format_picture(picture, tags):
    return [f"    {tag} {text}" for tag, text in picture if tag in tags]


def pairing_keys(pictures):
    """A key per picture for pairing: its setup POCs and frame_num, POCs relative to the first
    picture's own POC."""
    keys = []
    base = None
    for picture in pictures:
        setup = OrderedDict()
        for tag, text in picture:
            if tag == "setup":
                setup = tokens(text, tag, set())
        pocs = [int(v) for v in setup.get("poc", "0").strip("[]").split(",")]
        mask = field_mask(setup.get("flags", "-")) if len(pocs) == 2 else (True,)
        own = min(v for v, m in zip(pocs, mask) if m)
        if base is None:
            base = own
        keys.append((own - base, mask, setup.get("frame_num"), setup.get("order_hint")))
    return keys


PICTURE_NAME = re.compile(r"\bP[0-9]+\b")


def rename_pictures(picture, names):
    """The picture with B's picture names replaced by the names of the pictures of A they pair with."""
    def rename(match):
        return names.get(match.group(0), "B:" + match.group(0))
    return [(tag, PICTURE_NAME.sub(rename, text)) for tag, text in picture]


def written_names(picture):
    """The names of the pictures a packet writes: its target, and its output when it has one."""
    for tag, text in picture:
        if tag == "pic":
            fields = tokens(text, tag, set())
            return fields.get("target"), fields.get("output", "-")
    return None, "-"


def pair_pictures(a, b):
    """Returns ([(index_a, index_b)], only_a, only_b): the pictures paired by their keys."""
    matcher = difflib.SequenceMatcher(None, pairing_keys(a), pairing_keys(b), autojunk=False)
    pairs = []
    for block in matcher.get_matching_blocks():
        pairs.extend((block.a + i, block.b + i) for i in range(block.size))
    paired_a = {i for i, _ in pairs}
    paired_b = {j for _, j in pairs}
    only_a = [i for i in range(len(a)) if i not in paired_a]
    only_b = [j for j in range(len(b)) if j not in paired_b]
    return pairs, only_a, only_b


def compare(path_a, path_b, tags, ignore, show, quiet, absolute_poc=False, intra_refs=False):
    """Compares two traces. Returns (pictures, equal, {category: (count, first)}, ok)."""
    a, b = read_trace(path_a), read_trace(path_b)
    pairs, only_a, only_b = pair_pictures(a, b)
    # Each producer names its pictures by its own decode order: B's names become those of A.
    names = {}
    for index_a, index_b in pairs:
        for name_a, name_b in zip(written_names(a[index_a]), written_names(b[index_b])):
            if name_a and name_b and name_a != "-" and name_b != "-":
                names.setdefault(name_b, name_a)
    b = [rename_pictures(p, names) for p in b]
    if not absolute_poc:
        a, b = [relative_pocs(p) for p in a], [relative_pocs(p) for p in b]
    found = OrderedDict()
    equal = 0
    shown = 0
    for index_a, index_b in pairs:
        index = index_a
        pa, pb = a[index_a], b[index_b]
        categories = compare_picture(pa, pb, tags, ignore, intra_refs)
        if not categories:
            equal += 1
            continue
        for category in categories:
            count, first = found.get(category, (0, index))
            found[category] = (count + 1, first)
        if shown < show and not quiet:
            shown += 1
            print(f"  picture {index}: {', '.join(categories)}")
            print("   A:")
            print("\n".join(format_picture(pa, tags)))
            print("   B:")
            print("\n".join(format_picture(pb, tags)))
    if only_a:
        found["only-a"] = (len(only_a), only_a[0])
    if only_b:
        found["only-b"] = (len(only_b), only_b[0])
    ok = (equal == len(pairs)) and not only_a and not only_b
    return max(len(a), len(b)), equal, found, ok


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("a", nargs="?")
    parser.add_argument("b", nargs="?")
    parser.add_argument("--pairs", help="a file of 'name A B' lines")
    parser.add_argument("--tags", default=",".join(DEFAULT_TAGS))
    parser.add_argument("--ignore", default="", help="tag.key,... to leave out")
    parser.add_argument("--show", type=int, default=3, help="differing pictures to print per pair")
    parser.add_argument("--absolute-poc", action="store_true", help="compare POCs as written")
    parser.add_argument("--intra-refs", action="store_true",
                        help="compare the reference state of AV1 and VP9 pictures that name no reference")
    parser.add_argument("-q", "--quiet", action="store_true")
    args = parser.parse_args()
    tags = [t for t in args.tags.split(",") if t]
    ignore = {k for k in args.ignore.split(",") if k}

    pairs = []
    if args.pairs:
        with open(args.pairs) as listing:
            for line in listing:
                fields = line.split()
                if len(fields) == 3:
                    pairs.append(tuple(fields))
    elif args.a and args.b:
        pairs.append(("trace", args.a, args.b))
    else:
        parser.error("give two traces or --pairs")

    totals = OrderedDict()
    equal_pairs = 0
    unreadable = 0
    for name, path_a, path_b in pairs:
        try:
            pictures, equal, found, ok = compare(path_a, path_b, tags, ignore, args.show,
                                                 args.quiet or len(pairs) > 1, args.absolute_poc, args.intra_refs)
        except (OSError, ValueError) as error:
            print(f"ERROR {name}: {error}")
            unreadable += 1
            continue
        equal_pairs += ok
        summary = ", ".join(f"{c} {n} first {f}" for c, (n, f) in found.items())
        verdict = "EQUAL" if ok else "DIFF "
        print(f"{verdict} {name}: {equal} of {pictures} pictures equal{'; ' + summary if summary else ''}")
        for category, (count, _) in found.items():
            streams, total = totals.get(category, (0, 0))
            totals[category] = (streams + 1, total + count)
    if len(pairs) > 1:
        print(f"{equal_pairs} of {len(pairs)} streams equal, {unreadable} unreadable")
        for category, (streams, total) in sorted(totals.items()):
            print(f"  {category:24s} streams {streams:5d} pictures {total:7d}")
    if unreadable:
        return 2
    return 0 if equal_pairs == len(pairs) else 1


if __name__ == "__main__":
    sys.exit(main())
