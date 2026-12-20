# Window presentation

How the decoder demos show decoded pictures and how the encoder demo shows its input pictures,
through GLFW on Windows and on Linux (X11 and Wayland).

| File | Contents |
|---|---|
| [window-presentation.md](window-presentation.md) | The document: components, presenter interface, start-up order, present loop, decode and encode use, build options, command-line options, headless runs, troubleshooting |
| [window-presentation.html](window-presentation.html) | The same document as one self-contained page with the figures inlined |
| [figures/](figures/) | The figures as SVG: `platforms.svg`, `init-order.svg`, `present-loop.svg`, `decode-encode.svg`, `cmake.svg` |
| [make_html.py](make_html.py) | Builds the HTML page from the Markdown and the figures (Python 3 standard library only) |

After editing the Markdown or a figure, rebuild the page:

```bash
python3 docs/window-presentation/make_html.py
python3 docs/window-presentation/make_html.py --check   # exits 1 if the page is out of date
```

For general build instructions see [BUILD.md](../../BUILD.md).
