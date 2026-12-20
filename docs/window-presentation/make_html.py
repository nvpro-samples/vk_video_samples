#!/usr/bin/env python3
# Copyright 2026 NVIDIA Corporation.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Builds window-presentation.html from window-presentation.md and figures/*.svg.

The page is self-contained: the figures are inlined, there are no scripts and no external files.
It converts the Markdown subset the document uses: headings, paragraphs, nested bullet and
numbered lists, fenced code, tables, images, links, inline code and bold text.

Usage: python3 make_html.py [--check]
  --check  exit 1 if window-presentation.html differs from what this script would write.
Python 3 standard library only.
"""

import html
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "window-presentation.md"
OUTPUT = HERE / "window-presentation.html"

STYLE = """
body { margin: 0; background: #ffffff; color: #1f2937;
       font: 15px/1.55 "DejaVu Sans", Verdana, Arial, sans-serif; }
main { max-width: 980px; margin: 0 auto; padding: 24px 28px 64px; }
h1 { font-size: 28px; margin: 8px 0 16px; }
h2 { font-size: 21px; margin: 36px 0 10px; padding-top: 8px; border-top: 1px solid #e5e7eb; }
h3 { font-size: 17px; margin: 24px 0 8px; }
a { color: #1d4ed8; }
code { font-family: "DejaVu Sans Mono", Consolas, monospace; font-size: 13px;
       background: #f3f4f6; padding: 1px 4px; border-radius: 3px; }
pre { background: #f3f4f6; padding: 12px 14px; border-radius: 6px; overflow-x: auto; }
pre code { background: none; padding: 0; }
table { border-collapse: collapse; margin: 10px 0 16px; width: 100%; }
th, td { border: 1px solid #d1d5db; padding: 6px 9px; text-align: left; vertical-align: top; }
th { background: #eef2ff; }
figure { margin: 16px 0 20px; }
figure svg { display: block; max-width: 100%; height: auto; border: 1px solid #e5e7eb; border-radius: 6px; }
figcaption { font-size: 13px; color: #4b5563; margin-top: 6px; }
li { margin: 3px 0; }
"""


def slug(text):
    text = re.sub(r"<[^>]+>", "", text).lower()
    text = re.sub(r"[^a-z0-9 _-]", "", text)
    return text.replace(" ", "-")


def inline(text):
    """Escapes text and converts inline code, bold and links."""
    parts = re.split(r"(`[^`]*`)", text)
    out = []
    for part in parts:
        if part.startswith("`") and part.endswith("`") and len(part) >= 2:
            out.append("<code>" + html.escape(part[1:-1]) + "</code>")
            continue
        s = html.escape(part, quote=False)
        s = re.sub(r"\*\*(.+?)\*\*", r"<strong>\1</strong>", s)
        s = re.sub(r"\[([^\]]+)\]\(([^)\s]+)\)",
                   lambda m: '<a href="' + html.escape(link_target(m.group(2))) + '">' + m.group(1) + "</a>", s)
        out.append(s)
    return "".join(out)


def link_target(target):
    # Links inside this page stay anchors; links to other files keep their relative paths.
    return target


def figure(alt, src):
    path = (HERE / src).resolve()
    svg = path.read_text(encoding="utf-8")
    svg = re.sub(r"<\?xml[^>]*\?>\s*", "", svg)
    # Each figure gets its own marker ids, so the ids stay unique in the page.
    prefix = path.stem + "-"
    svg = re.sub(r'id="([^"]+)"', lambda m: 'id="' + prefix + m.group(1) + '"', svg)
    svg = re.sub(r"url\(#([^)]+)\)", lambda m: "url(#" + prefix + m.group(1) + ")", svg)
    return "<figure>\n" + svg.strip() + "\n<figcaption>" + inline(alt) + "</figcaption>\n</figure>"


def parse_list(lines, start):
    """Parses a list beginning at lines[start]; returns (html, next index)."""
    first = lines[start]
    indent = len(first) - len(first.lstrip())
    ordered = re.match(r"\s*\d+\.\s", first) is not None
    item_re = re.compile(r"^ {%d}(\d+\.|-)\s+(.*)$" % indent)
    items = []
    i = start
    while i < len(lines):
        m = item_re.match(lines[i])
        if not m:
            break
        text = [m.group(2)]
        children = []
        i += 1
        while i < len(lines) and lines[i].strip():
            line = lines[i]
            lead = len(line) - len(line.lstrip())
            if lead <= indent:
                break
            if re.match(r"\s*(\d+\.|-)\s", line):
                child, i = parse_list(lines, i)
                children.append(child)
                continue
            text.append(line.strip())
            i += 1
        items.append("<li>" + inline(" ".join(text)) + "".join(children) + "</li>")
        # A blank line inside a list ends it unless the next item follows.
        if i < len(lines) and not lines[i].strip() and i + 1 < len(lines) and item_re.match(lines[i + 1]):
            i += 1
    tag = "ol" if ordered else "ul"
    return "<%s>\n%s\n</%s>" % (tag, "\n".join(items), tag), i


def parse_table(lines, start):
    def cells(row):
        row = row.strip().strip("|")
        return [c.strip() for c in re.split(r"(?<!\\)\|", row)]

    head = cells(lines[start])
    i = start + 2
    rows = []
    while i < len(lines) and lines[i].lstrip().startswith("|"):
        rows.append(cells(lines[i]))
        i += 1
    out = ["<table>", "<thead><tr>" + "".join("<th>" + inline(c) + "</th>" for c in head) + "</tr></thead>", "<tbody>"]
    for r in rows:
        out.append("<tr>" + "".join("<td>" + inline(c) + "</td>" for c in r) + "</tr>")
    out.append("</tbody></table>")
    return "\n".join(out), i


def convert(md):
    lines = md.splitlines()
    out = []
    title = "Window presentation"
    i = 0
    while i < len(lines):
        line = lines[i]
        if not line.strip():
            i += 1
            continue
        if line.startswith("```"):
            lang = line[3:].strip()
            body = []
            i += 1
            while i < len(lines) and not lines[i].startswith("```"):
                body.append(lines[i])
                i += 1
            i += 1
            cls = ' class="language-%s"' % lang if lang else ""
            out.append("<pre><code%s>%s</code></pre>" % (cls, html.escape("\n".join(body))))
            continue
        m = re.match(r"^(#{1,3})\s+(.*)$", line)
        if m:
            level, text = len(m.group(1)), m.group(2)
            if level == 1:
                title = text
            out.append('<h%d id="%s">%s</h%d>' % (level, slug(inline(text)), inline(text), level))
            i += 1
            continue
        m = re.match(r"^!\[([^\]]*)\]\(([^)]+\.svg)\)\s*$", line)
        if m:
            out.append(figure(m.group(1), m.group(2)))
            i += 1
            continue
        if line.lstrip().startswith("|") and i + 1 < len(lines) and re.match(r"^\s*\|[\s:|-]+\|\s*$", lines[i + 1]):
            block, i = parse_table(lines, i)
            out.append(block)
            continue
        if re.match(r"^\s*(\d+\.|-)\s", line):
            block, i = parse_list(lines, i)
            out.append(block)
            continue
        para = []
        while i < len(lines) and lines[i].strip() and not re.match(r"^(#|```|\s*\||\s*(\d+\.|-)\s|!\[)", lines[i]):
            para.append(lines[i].strip())
            i += 1
        out.append("<p>" + inline(" ".join(para)) + "</p>")
    return title, "\n".join(out)


def build():
    title, body = convert(SOURCE.read_text(encoding="utf-8"))
    return ("<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
            "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
            "<title>" + html.escape(title) + "</title>\n<style>" + STYLE + "</style>\n</head>\n<body>\n<main>\n"
            "<!-- Generated by make_html.py from window-presentation.md and figures/*.svg. Edit those, not this file. -->\n"
            + body + "\n</main>\n</body>\n</html>\n")


def main(argv):
    page = build()
    if "--check" in argv:
        current = OUTPUT.read_text(encoding="utf-8") if OUTPUT.exists() else ""
        if current != page:
            print(OUTPUT.name + " is out of date: run make_html.py")
            return 1
        return 0
    OUTPUT.write_text(page, encoding="utf-8")
    print("wrote " + str(OUTPUT))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
