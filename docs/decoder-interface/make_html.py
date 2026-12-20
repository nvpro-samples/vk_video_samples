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
"""Build decoder-interface.html from decoder-interface.md and figures/*.svg.

The page is self-contained: every figure the Markdown references is inlined as SVG. The
converter handles the Markdown this document uses: headings, paragraphs, bullet and numbered
lists (nested by indentation), tables, fenced code blocks, images, links, bold and inline code.
It uses the Python 3 standard library only.

    python3 make_html.py          write decoder-interface.html
    python3 make_html.py --check  exit 1 if decoder-interface.html is not what the sources give
"""

import html
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCE = HERE / "decoder-interface.md"
OUTPUT = HERE / "decoder-interface.html"
FIGURES = HERE / "figures"

CSS = """
:root { --ink: #0b0d12; --muted: #5a6170; --accent: #1240e0; --zone: #eef2ff; --rule: #d5d9e2; }
* { box-sizing: border-box; }
body { margin: 0; background: #ffffff; color: var(--ink);
       font: 16px/1.55 Inter, "Noto Sans", system-ui, -apple-system, "Segoe UI", sans-serif; }
main { max-width: 1040px; margin: 0 auto; padding: 32px 24px 80px; }
h1 { font-size: 30px; line-height: 1.25; margin: 0 0 16px; }
h2 { font-size: 23px; margin: 44px 0 12px; padding-top: 12px; border-top: 1px solid var(--rule); }
h3 { font-size: 18px; margin: 28px 0 8px; }
a { color: var(--accent); }
code { font: 0.88em "JetBrains Mono", "DejaVu Sans Mono", monospace; background: #f3f4f7;
       padding: 1px 4px; border-radius: 4px; }
pre { background: #f3f4f7; padding: 12px 14px; border-radius: 6px; overflow-x: auto; }
pre code { background: none; padding: 0; }
table { border-collapse: collapse; margin: 14px 0 20px; width: 100%; font-size: 14.5px; }
th, td { border: 1px solid var(--rule); padding: 6px 9px; text-align: left; vertical-align: top; }
th { background: var(--zone); }
figure { margin: 22px 0 28px; }
figure svg { display: block; width: 100%; height: auto; border: 1px solid var(--rule); border-radius: 8px; }
figcaption { color: var(--muted); font-size: 14px; margin-top: 6px; }
li { margin: 3px 0; }
li > p { margin: 4px 0; }
"""


def slug(text):
    text = re.sub(r"<[^>]+>", "", text).strip().lower()
    text = re.sub(r"[^\w\- ]", "", text)
    return text.replace(" ", "-")


def inline(text):
    """Inline Markdown: code spans are set aside, then links and bold apply to the escaped text, so
    bold can enclose a code span."""
    codes = []

    def keep(m):
        codes.append("<code>" + html.escape(m.group(1)) + "</code>")
        return f"\x00{len(codes) - 1}\x00"

    s = html.escape(re.sub(r"`([^`]+)`", keep, text), quote=False)
    s = re.sub(r"\[([^\]]+)\]\(([^)\s]+)\)", lambda m: f'<a href="{html.escape(m.group(2))}">{m.group(1)}</a>', s)
    s = re.sub(r"\*\*([^*]+)\*\*", r"<strong>\1</strong>", s)
    return re.sub(r"\x00(\d+)\x00", lambda m: codes[int(m.group(1))], s)


def figure(alt, path, index):
    svg = (HERE / path).read_text(encoding="utf-8")
    svg = re.sub(r"<\?xml[^>]*\?>\s*", "", svg)
    prefix = f"f{index}-"
    ids = re.findall(r'\bid="([^"]+)"', svg)
    for ident in ids:
        svg = svg.replace(f'id="{ident}"', f'id="{prefix}{ident}"').replace(f"url(#{ident})", f"url(#{prefix}{ident})")
    return f'<figure>\n{svg.strip()}\n<figcaption>{inline(alt)}</figcaption>\n</figure>'


class Converter:
    def __init__(self):
        self.figures = 0

    def blocks(self, lines):
        out = []
        i = 0
        while i < len(lines):
            line = lines[i]
            if not line.strip():
                i += 1
                continue
            if line.startswith("```"):
                j = i + 1
                while j < len(lines) and not lines[j].startswith("```"):
                    j += 1
                code = "\n".join(lines[i + 1:j])
                out.append(f"<pre><code>{html.escape(code)}</code></pre>")
                i = j + 1
                continue
            m = re.match(r"(#{1,6}) (.*)", line)
            if m:
                level = len(m.group(1))
                text = inline(m.group(2))
                out.append(f'<h{level} id="{slug(m.group(2))}">{text}</h{level}>')
                i += 1
                continue
            m = re.match(r"!\[([^\]]*)\]\(([^)]+)\)\s*$", line)
            if m:
                self.figures += 1
                out.append(figure(m.group(1), m.group(2), self.figures))
                i += 1
                continue
            if line.startswith("|"):
                j = i
                while j < len(lines) and lines[j].startswith("|"):
                    j += 1
                out.append(self.table(lines[i:j]))
                i = j
                continue
            if re.match(r"(- |\d+\. )", line):
                j = i + 1
                while j < len(lines):
                    nxt = lines[j]
                    if re.match(r"(- |\d+\. )", nxt) or (nxt.startswith(" ") and nxt.strip()):
                        j += 1
                    elif not nxt.strip() and j + 1 < len(lines) and lines[j + 1].startswith(" "):
                        j += 1
                    else:
                        break
                out.append(self.list(lines[i:j]))
                i = j
                continue
            j = i
            para = []
            while (j < len(lines) and lines[j].strip() and not lines[j].startswith(("#", "|", "```", "![")) and
                   not re.match(r"(- |\d+\. )", lines[j])):
                para.append(lines[j].strip())
                j += 1
            out.append("<p>" + inline(" ".join(para)) + "</p>")
            i = j
        return "\n".join(out)

    def list(self, lines):
        ordered = bool(re.match(r"\d+\. ", lines[0]))
        items = []
        for line in lines:
            m = re.match(r"(- |\d+\. )(.*)", line)
            if m:
                items.append([m.group(2)])
            else:
                items[-1].append(line[2:] if line.startswith("  ") else line.strip())
        tag = "ol" if ordered else "ul"
        rendered = []
        for item in items:
            # The item's first paragraph stays inline; nested lists and later paragraphs are blocks.
            first = [item[0]]
            k = 1
            while k < len(item) and item[k].strip() and not re.match(r"\s*(- |\d+\. )", item[k]):
                first.append(item[k].strip())
                k += 1
            body = inline(" ".join(first))
            rest = item[k:]
            if any(r.strip() for r in rest):
                body += "\n" + self.blocks([r[1:] if r.startswith(" ") and not r.startswith("  ") else r for r in rest])
            rendered.append(f"<li>{body}</li>")
        return f"<{tag}>\n" + "\n".join(rendered) + f"\n</{tag}>"

    def table(self, rows):
        def cells(row):
            row = row.strip().strip("|")
            return [c.strip() for c in re.split(r"(?<!\\)\|", row)]

        head = cells(rows[0])
        aligns = []
        for spec in cells(rows[1]):
            aligns.append("right" if spec.endswith(":") and not spec.startswith(":") else "")
        out = ["<table>", "<thead><tr>" + "".join(f"<th>{inline(c)}</th>" for c in head) + "</tr></thead>", "<tbody>"]
        for row in rows[2:]:
            tds = []
            for n, c in enumerate(cells(row)):
                style = f' style="text-align:{aligns[n]}"' if n < len(aligns) and aligns[n] else ""
                tds.append(f"<td{style}>{inline(c)}</td>")
            out.append("<tr>" + "".join(tds) + "</tr>")
        out.append("</tbody>\n</table>")
        return "\n".join(out)


def build():
    text = SOURCE.read_text(encoding="utf-8")
    lines = text.splitlines()
    title = re.sub(r"^# ", "", lines[0]) if lines and lines[0].startswith("# ") else "Decoder interface"
    body = Converter().blocks(lines)
    return ("<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
            "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">\n"
            f"<title>{html.escape(title)}</title>\n<style>{CSS}</style>\n</head>\n<body>\n<main>\n"
            "<!-- Generated by make_html.py from decoder-interface.md and figures/*.svg. Edit those, not this file. -->\n"
            f"{body}\n</main>\n</body>\n</html>\n")


def main(argv):
    page = build()
    if argv[:1] == ["--check"]:
        current = OUTPUT.read_text(encoding="utf-8") if OUTPUT.exists() else ""
        if current != page:
            print(f"{OUTPUT.name} is out of date: run make_html.py", file=sys.stderr)
            return 1
        return 0
    if argv:
        print(__doc__, file=sys.stderr)
        return 2
    OUTPUT.write_text(page, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
