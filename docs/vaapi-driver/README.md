# VA-API driver documentation

The Linux module `vulkan_drv_video.so` lets VA-API applications use the samples’ Vulkan Video
libraries. Choose a guide by task.

| Task | Markdown | Offline HTML |
|---|---|---|
| Build the driver, choose a GPU, run a client, troubleshoot or replay a capture | [User guide](../../vk_video_vaapi/README.md) | [User guide](vaapi-driver-guide.html) |
| Follow a picture through decode, processing and encode, or check ownership and synchronization | [Architecture](vaapi-driver-architecture.md) | [Architecture](vaapi-driver-architecture.html) |
| Build Debian, Ubuntu, Fedora or Enterprise Linux packages | [Packaging](../../packaging/README.md) | |
| Look up a term | [Glossary](glossary.md) | [Glossary in the architecture guide](vaapi-driver-architecture.html#glossary) |

Open the HTML files in a browser. Each includes its own styles, diagrams where applicable and
glossary. Keep the two files together to follow links between pages. The source and related
documentation links assume the repository layout.

In HTML, hover over a dotted underline or focus it with Tab to see the definition. Escape
dismisses it. Follow the link to read the glossary entry. In Markdown, the same terms use
standard link titles. If the reader hides titles, follow the link to `glossary.md`.

## Editing

Edit the Markdown guides, the [SVG figures](figures/) and the [glossary](glossary.md).
Each glossary entry has a level-three heading and a plain-text definition. On each page use
`[DPB]` for a term or `[surfaces][Surface]` for a different label. Keep new content above the
generated reference definitions at the end of each page.

From the repository root, use Python 3 with the standard library.

```bash
python3 docs/vaapi-driver/make_html.py
python3 docs/vaapi-driver/make_html.py --check
```

The first command refreshes the Markdown link titles and builds both HTML pages. Each SVG
gets a unique prefix for its IDs. The check compares both formats to the sources without
writing files and returns a nonzero exit status if they differ.
