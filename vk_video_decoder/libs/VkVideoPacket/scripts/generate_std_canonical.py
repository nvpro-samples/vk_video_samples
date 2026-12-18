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

"""Writes PacketStdCanonical.h: a canonical copy of every decode Std structure.

Usage: generate_std_canonical.py <vk_video include directory> <output header>

The headers are the build's Vulkan-Headers (<build>/_deps/vulkan-headers-src/include/vk_video); the
output is include/vkvideo_packet/PacketStdCanonical.h.

Canonicalize(s, &c) zeroes c and copies the named members of s only, so the copy holds
no padding, no unused flag bits and no reserved field of the producer's: two producers, or two builds
of one, that give the same values give the same bytes. Pointers are copied as they are; the blob
records them. Each structure gets a static_assert on its size in a 64-bit build, so headers with a new
member fail to build until this header is written again. The sizes are those of a 64-bit compile:
structures that hold a pointer are smaller in a 32-bit build, and the 64-bit builds alone catch a header
change.
"""

import re
import subprocess
import sys

HEADERS = ["vulkan_video_codec_h264std.h", "vulkan_video_codec_h264std_decode.h",
           "vulkan_video_codec_h265std.h", "vulkan_video_codec_h265std_decode.h",
           "vulkan_video_codec_av1std.h", "vulkan_video_codec_av1std_decode.h",
           "vulkan_video_codec_vp9std.h", "vulkan_video_codec_vp9std_decode.h"]

STRUCT = re.compile(r"typedef struct (\w+) \{(.*?)\} \1;", re.S)
MEMBER = re.compile(r"^\s*(const\s+)?([\w]+)\s*(\*)?\s+(\w+)\s*((?:\[[^\]]+\])*)\s*(:\s*\d+)?\s*;\s*$")


def parse(directory):
    parse.struct_names = set()
    for header in HEADERS:
        parse.struct_names.update(name for name, _ in STRUCT.findall(open(f"{directory}/{header}").read()))
    structs = {}
    for header in HEADERS:
        text = open(f"{directory}/{header}").read()
        for name, body in STRUCT.findall(text):
            members = []
            for line in body.splitlines():
                if not line.strip():
                    continue
                m = MEMBER.match(line)
                if not m:
                    sys.exit(f"{header}: {name}: cannot read the member line '{line.strip()}'")
                dims = m.group(5)
                if dims and m.group(2) in parse.struct_names and dims.count("[") > 1:
                    sys.exit(f"{header}: {name}.{m.group(4)}: an array of structures of more than one dimension")
                members.append({"type": m.group(2), "pointer": bool(m.group(3)), "name": m.group(4),
                                "array": dims, "bits": bool(m.group(6))})
            structs[name] = members
    return structs


def sizes(directory, names):
    """The size of each structure in a 64-bit build, from the compiler."""
    source = "#include <cstdio>\n#include <vulkan/vulkan.h>\nint main() {\n"
    for name in names:
        source += f'    printf("{name} %zu\\n", sizeof({name}));\n'
    source += "}\n"
    with open(sys.argv[2] + ".sizes.cpp", "w") as f:
        f.write(source)
    include = directory.rsplit("/vk_video", 1)[0]
    exe = sys.argv[2] + ".sizes"
    subprocess.run(["c++", "-m64", "-I", include, sys.argv[2] + ".sizes.cpp", "-o", exe], check=True)
    out = subprocess.run([exe], check=True, capture_output=True, text=True).stdout
    subprocess.run(["rm", "-f", exe, sys.argv[2] + ".sizes.cpp"], check=True)
    return dict(line.split() for line in out.splitlines())


def main():
    directory, output = sys.argv[1], sys.argv[2]
    structs = parse(directory)
    size = sizes(directory, list(structs))
    lines = []
    for name, members in structs.items():
        lines.append(f"static_assert(sizeof(void*) != 8 || sizeof({name}) == {size[name]}, \"{name} changed: run {__file__.rsplit('/', 1)[-1]} again\");")
        lines.append(f"inline void Canonicalize(const {name}& s, {name}* c) {{")
        lines.append("    memset(c, 0, sizeof(*c));")
        for m in members:
            n = m["name"]
            if n.startswith("reserved"):
                continue
            if m["array"]:
                if m["type"] in structs:
                    lines.append(f"    for (size_t i = 0; i < sizeof(c->{n}) / sizeof(c->{n}[0]); i++) {{")
                    lines.append(f"        Canonicalize(s.{n}[i], &c->{n}[i]);")
                    lines.append("    }")
                else:
                    lines.append(f"    memcpy(c->{n}, s.{n}, sizeof(c->{n}));")
            elif m["type"] in structs and not m["pointer"]:
                lines.append(f"    Canonicalize(s.{n}, &c->{n});")
            else:
                lines.append(f"    c->{n} = s.{n};")
        lines.append("}")
        lines.append("")
    body = "\n".join(lines)
    with open(output, "w") as out:
        out.write(f"""/*
 * Copyright 2026 NVIDIA Corporation.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// Written by scripts/generate_std_canonical.py from the Vulkan Video Std headers: do not edit.
//
// Canonicalize(s, &c) zeroes c and copies the named members of s only: the copy holds no padding,
// no unused flag bits and no reserved field. Pointers are copied as they are. The size checks hold in
// 64-bit builds only: a structure that holds a pointer is smaller in a 32-bit build.

#ifndef VKVIDEO_PACKET_STD_CANONICAL_H_
#define VKVIDEO_PACKET_STD_CANONICAL_H_

#include <cstddef>
#include <cstring>

#include "vulkan/vulkan.h"

namespace vk {{
namespace video {{
namespace packet {{

// Values that are not structures are copied as they are.
template <typename T>
inline void Canonicalize(const T& s, T* c) {{
    *c = s;
}}

{body}
}}  // namespace packet
}}  // namespace video
}}  // namespace vk

#endif  // VKVIDEO_PACKET_STD_CANONICAL_H_
""")
    # The repository's .clang-format, as for every new source file.
    subprocess.run(["clang-format", "-i", "--style=file", output], check=True)


if __name__ == "__main__":
    main()
