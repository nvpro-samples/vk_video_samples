# Decoder interface documentation

How the samples' decoder is split into a bitstream parser and a Vulkan decoder, and the
VA-API-shaped interface between them.

| File | Content |
|---|---|
| [decoder-interface.md](decoder-interface.md) | The document: components, producers, the decode packet, surfaces, DPB slots, sessions, synchronization, threading, tools and tests, and the requirements on a Vulkan implementation and a producer |
| [decoder-interface.html](decoder-interface.html) | The same document as one self-contained page, with the figures inlined |
| [figures/](figures/) | The figures, as SVG |
| [make_html.py](make_html.py) | Builds the HTML page from the Markdown and the figures (Python 3, standard library only) |

## Figures

| Figure | Shows |
|---|---|
| [stacks.svg](figures/stacks.svg) | The VA-API stack and the samples' stack side by side |
| [object-model.svg](figures/object-model.svg) | The decode device, its surfaces, decode contexts, packets and other users |
| [parser-sequence.svg](figures/parser-sequence.svg) | The calls between the player, the packet parser, the decode context and the device |
| [va-sequence.svg](figures/va-sequence.svg) | VA-API calls mapped to the decode interface |
| [packet.svg](figures/packet.svg) | The sections of a decode packet and what the context adds |
| [slot-timeline.svg](figures/slot-timeline.svg) | DPB slot assignment over a short H.264 stream |
| [reference-cases.svg](figures/reference-cases.svg) | Reference cases the slot mapper decides from the packet |
| [sync.svg](figures/sync.svg) | Reads, writes and waits on one surface |

## Rebuilding the page

Edit `decoder-interface.md` or a figure, then run:

```bash
python3 docs/decoder-interface/make_html.py           # writes decoder-interface.html
python3 docs/decoder-interface/make_html.py --check   # exits 1 when the page is out of date
```

## Related documentation

- [vk_video_decoder/libs/VkVideoPacket/README.md](../../vk_video_decoder/libs/VkVideoPacket/README.md):
  packet trace, record and replay.
- [common/libs/VkVideoDpb/README.md](../../common/libs/VkVideoDpb/README.md): the DPB library.
- [vk_video_decoder/test/parser-trace/README.md](../../vk_video_decoder/test/parser-trace/README.md):
  the parser trace, the slot trace and their checks.
