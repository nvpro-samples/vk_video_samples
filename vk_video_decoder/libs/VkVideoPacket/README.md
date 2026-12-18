# vkvideo-packet: the decode packet's trace, record and replay

The decode context takes one `DecodePacket` per picture (`VkVideoDecodePacket.h`). This library
shows, keeps and replays what a producer hands it, so that a decode can be compared between
producers, and a regression placed in the producer or in the decoder.

| Part | Header | What it does |
|---|---|---|
| Packet trace | `PacketTrace.h` | Canonical text of every packet, sequence, Configure call, parameter set, displayed and released picture. Pictures are named `P<n>` by decode order, references are sorted, and the RefPicSet lists and reference names are printed as picture names, so the trace holds no address, surface id or slot. |
| Packet record | `PacketRecord.h` | A file of the same calls with everything a decode needs: the Std structures (deep copies, `PacketBlob.h`), the parameter sets, the bytes, and the bytes each `Parse` call consumed. |
| Recorder | `PacketRecord.h` | Wraps the packet parser and its item handler (`VkVideoPacketParser.h`) and writes the trace, the record or both while passing every item through. |
| Replay | `PacketRecord.h` | A packet parser that hands the player the items of a record, with no bitstream parsing. |

The recorded structures are laid out as the build that recorded them lays them out: a record
replays with the same build.

Every structure goes into the trace and the record as a canonical copy (`PacketStdCanonical.h`,
written by `scripts/generate_std_canonical.py` from the Std headers): member by member into zeroed
bytes, so the producer's padding, unused flag bits and reserved fields reach neither. The trace of
a stream is therefore the same in Release and Debug builds, with the decoder built or not; a CRC
that changes between builds is a value that changed.

## Using it

```bash
# The decoder sample: decode and record, then decode the record.
vk-video-dec-test -i stream.264 --packetRecord stream.vvspkt --packetTrace stream.packets -o direct.yuv
vk-video-dec-test -i stream.264 --packetReplay stream.vvspkt -o replay.yuv     # same pictures

# Device-free: the packet parser over a stream, and the trace of a record.
vk-video-adapter-trace --codec h264 --format bytestream -i stream.264 -o /dev/null \
    --packet-trace stream.packets --packet-record stream.vvspkt
vk-video-packet-dump stream.vvspkt -o rebuilt.packets                       # equals stream.packets

# Two producers of one stream: their pictures, setups, reference states and names must be equal.
python3 vk_video_decoder/test/parser-trace/scripts/packet_equivalence.py parser.packets va.packets
```

The replay still reads the input stream: each recorded `Parse` call stands for one call of
the player, which keeps its demuxing loop. It holds each recorded picture in a picture of the player's
pool until no later record names it and no DPB slot holds it.

## Tests

| CTest | Label | What it proves |
|---|---|---|
| `PacketTrace{Av1,H264,H265,Vp9}` | device-free | The packet trace of every suite stream equals its golden (`test/parser-trace/golden/packet/`) or its md5 (`golden/md5/packet-*.md5`), and the trace rebuilt from the record equals it. |

The packet suites pass with the same goldens in four builds: Release and Debug, each with
`BUILD_DECODER` on and off (`BUILD_ENCODER` off with it). Run them after a change to the copies:

```bash
for b in rel rel-nodec dbg dbg-nodec; do   # -DCMAKE_BUILD_TYPE=Release|Debug [-DBUILD_DECODER=OFF -DBUILD_ENCODER=OFF]
    for c in h264 h265 av1 vp9; do
        python3 vk_video_decoder/test/parser-trace/scripts/parser_trace_suite.py --mode packet \
            --tool $b/bin/vk-video-adapter-trace --dump $b/bin/vk-video-packet-dump \
            --suite vk_video_decoder/test/parser-trace/suites/$c.json
    done
done
```
