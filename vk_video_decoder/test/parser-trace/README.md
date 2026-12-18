# Parser trace test, adapter slot trace and parser fuzzing

`vk-video-parser-trace` runs NvVideoParser over an H.264, H.265, AV1 or VP9 stream with no Vulkan
device, and writes a canonical text trace of every callback the parser makes:
- sequence info and parameter sets;
- every picture, with its Std picture information, its DPB and reference information, and a CRC32
  of its bytes;
- the display order.

The CTests `ParserTraceAv1`, `ParserTraceH264`, `ParserTraceH265` and `ParserTraceVp9` (label
`device-free`) run `scripts/parser_trace_suite.py` over `suites/<codec>.json`, with these checks:

- **Golden:** a committed stream's trace equals `golden/<stream>.trace`. Any change in what the
  parser hands a decoder fails until the golden is re-recorded with that change explained.
- **md5:** a stream outside the tree, from the decode samples or a conformance corpus, is held to
  the md5 of its trace in `golden/md5/<set>.md5`, so its traces need not be committed. A stream a
  list names but the root does not hold is reported and does not fail.
- **Model:** a model reads the stream's syntax elements from ffmpeg's `trace_headers` dump and
  compares the trace with what the specification makes of them. `scripts/av1_reference_model.py`
  replays the AV1 reference state (5.9.2, 5.9.14, 7.8, 7.20, 7.21); `scripts/h264_header_model.py`,
  `h265_header_model.py` and `vp9_header_model.py` check every parameter set field, the POC and
  the reference picture sets of H.264 and H.265, and the VP9 frame header with the state VP9
  carries between frames ([The H.264, H.265 and VP9 models](#the-h264-h265-and-vp9-models)).
  Mismatches are grouped in categories. Each stream lists the categories of its known defects in
  `known`, and the suite's `defects` table names them. A category that appears unlisted fails; a
  listed one that no longer appears fails too. A fix therefore removes its category from `known`,
  and a golden diff shows exactly the fields it changed.

`vk-video-parser-crafted` runs the parser over streams built in code, each reaching one parser
path, and checks what the parser hands its client. Its cases run as `ParserCrafted.<case>` (label
`device-free`, a 10 s timeout); see [Crafted cases](#crafted-cases).

`vk-video-adapter-trace` runs the packet parser (`VkVideoPacketParser.h`, the parser library's
client of the decode context) over the same streams with a recording decoder, and writes the DPB slots, Std reference information and begin-coding list of every
decode; `scripts/slot_oracle.py` checks them against the DPB slot rules of the Vulkan
specification. The CTests `AdapterTraceAv1`, `AdapterTraceH264`, `AdapterTraceH265` and
`AdapterTraceVp9` (label `device-free`) run the suites in adapter mode; see
[The adapter slot trace](#the-adapter-slot-trace). `AdapterTracePictureHold` runs
`vk-video-adapter-trace --hold-check 2000`: the picture pool alone, four pictures, the first held
while 2000 others are reserved, decoded and freed, as a long-term reference holds its picture; no
reservation may fail.

`vk-video-adapter-trace --packet-trace T --packet-record R` also writes the packet trace, what the
parser hands the decode context (`../../libs/VkVideoPacket/README.md`), and the packet record, which
`vk-video-packet-dump` turns back into the same trace. The CTests `PacketTraceAv1`,
`PacketTraceH264`, `PacketTraceH265` and `PacketTraceVp9` (label `device-free`) run the suites in
packet mode: each trace equals the entry's `packet_golden`, or its md5 the set's `packet_md5` list,
and the trace of the record equals the trace.

`scripts/packet_equivalence.py A B` compares the packet traces two producers wrote for one stream,
such as the parser's and the VA translator's: the pictures, their setup, their reference state and
their reference names, paired by POC so a picture one producer skips does not shift the rest. POCs
are compared relative to the picture's own, and the reference state of an AV1 or VP9 picture that
names no reference is left out; the script's help says why. `--pairs LIST` runs a list of streams.
The CTest `PacketEquivalence` (label `device-free`, `scripts/packet_equivalence_test.py`) checks
the script on rewritten goldens.

`fuzz_parser_h264`, `fuzz_parser_h265`, `fuzz_parser_av1` and `fuzz_parser_vp9` are libFuzzer
targets for the parser, and `vk-video-parser-fuzz-replay` runs the same target over inputs from
files. The CTests `ParserFuzzReplayAv1`, `ParserFuzzReplayH264`, `ParserFuzzReplayH265` and
`ParserFuzzReplayVp9` (label `device-free`) replay the committed streams cut into packets every way
the target cuts them, and the inputs that found defects; see [Fuzzing](#fuzzing).

Nothing is decoded. A green run says what the parser hands a client, not that a driver decodes it
correctly.

## Files

| File | What it is |
|---|---|
| `src/ParserTrace.cpp` | the parser trace tool |
| `src/AdapterTrace.cpp` | the slot trace tool: the player, with the recording decoder and the picture pool in place of `VkVideoDecoder` and `VulkanVideoFrameBuffer` |
| `src/StreamInput.h`, `src/StreamInput.cpp` | the stream readers both trace tools use: IVF, AV1 low-overhead OBU and Annex B |
| `src/TraceClient.h`, `src/TraceClient.cpp` | what the tools share: the recording client with its picture pool, the host-memory bitstream buffer, the trace lines, the parser setup and the packet feeds |
| `src/PacketDump.cpp` | the packet trace of a packet record |
| `src/ParserCrafted.cpp` | the crafted-case tool: the stream builders and the cases |
| `src/ParserFuzz.cpp` | the parser fuzz target, and without libFuzzer the replay tool |
| `src/BitWriter.h` | the bit writer the builders use: `u(n)`, `ue(v)`, `se(v)`, `uvlc()`, trailing bits, Annex B NAL units with emulation prevention, AV1 OBUs |
| `scripts/av1_reference_model.py` | the AV1 model and the comparison |
| `scripts/h264_header_model.py`, `h265_header_model.py`, `vp9_header_model.py` | the H.264, H.265 and VP9 models |
| `scripts/header_dump.py` | what those three share: ffmpeg's dump, its compact form, the trace reader and the report |
| `scripts/header_check.py` | checks one H.264, H.265 or VP9 trace against its stream: `--codec c --trace t --stream s` (or `--headers h`) |
| `scripts/slot_oracle.py` | the DPB slot oracle of the adapter trace: `--trace t [-v]` |
| `scripts/parser_trace_suite.py` | the suite runner CTest calls, in parser or adapter mode |
| `suites/<codec>.json` | the streams of each codec, their goldens, md5 lists, header dumps and known categories, and the defects table |
| `streams/` | twenty committed streams of 1.5 to 15 KB |
| `streams/*.headers.txt` | the committed streams' compact header dumps, with the syntax elements the models read, so the model check needs no ffmpeg |
| `golden/*.trace` | the committed streams' recorded parser traces |
| `golden/adapter/*.trace` | the committed streams' recorded adapter traces |
| `scripts/packet_equivalence.py`, `scripts/packet_equivalence_test.py` | the comparison of two producers' packet traces, and its test |
| `golden/packet/*.trace` | the committed streams' recorded packet traces |
| `golden/md5/*.md5` | the trace md5 of every stream of an outside set, one `<md5>  <path>` line each; `adapter-*.md5` for the adapter traces, `packet-*.md5` for the packet traces |
| `fuzz/regressions/<codec>/` | fuzz inputs that found a defect, each added with the defect's fix |

The parser is linked from its static archive, so the tool needs no Vulkan loader and no device.

## Running

```bash
ctest -R ParserTrace --output-on-failure                 # from the build directory
python3 scripts/parser_trace_suite.py --tool <build>/bin/vk-video-parser-trace --suite suites/h265.json -v
<build>/bin/vk-video-parser-trace --codec h264 --format bytestream -i stream.h264 -o stream.trace
<build>/bin/vk-video-parser-trace --codec av1 --format ivf -i stream.ivf -o stream.trace
python3 scripts/av1_reference_model.py --trace stream.trace --headers stream.headers.txt -v
python3 scripts/header_check.py --codec h265 --trace stream.trace --stream stream.h265 -v
```

How the tool gives each format to the parser:

| `--format` | Codecs | Packets |
|---|---|---|
| `bytestream` | H.264, H.265 | An Annex B byte stream, given as the decoder sample gives an elementary stream: the rest of the stream on each call, with partial parsing, advancing by the bytes the parser consumed |
| `ivf` | AV1, VP9 | One packet per IVF frame |
| `obu` | AV1 | The low-overhead OBU format, one packet per temporal unit |
| `annexb` | AV1 | AV1 Annex B, one packet per temporal unit |

Environment variables add streams that are not in the repository. Each set runs only when its
variable is set:
- `VVS_DECODE_SAMPLES_ROOT`: the Khronos framework's `tests/resources` directory. Every sample of
  `tests/decode_samples.json` found there joins its codec's suite, checked by md5.
- `VVS_ITU_H264_ROOT`: the ITU-T H.264.1 conformance streams, laid out as
  `AVCv1/streams/<name>/<stream>` and `FRExt/streams/<name>/<stream>`, with `MR4/MR4_TANDBERG_C.264`.
  Checked by md5.
- `VVS_AV1_SEGMENTATION_STREAMS`: a directory holding three 60-frame 1920x1080 AV1 streams
  (`suites/av1.json` gives the paths). They are checked like the committed ones, with the header
  dump made by ffmpeg at run time.
  - `rav1e/basketball_1080p_rav1e_60f.ivf`: BasketballDrive, rav1e `-speed 8 -qp 100`.
  - `basketball_1080p_aq1_60f.ivf`: BasketballDrive, libaom `-cpu-used 4 -aq-mode 1 -lag-in-frames 19 -b:v 3M`.
  - `cyclic/still_noise_1080p_cyclic_60f.ivf`: one BasketballDrive frame with temporal noise,
    libaom `-usage realtime -cpu-used 8 -aq-mode 3 -lag-in-frames 0 -g 60 -b:v 2M`.
- `VVS_ARGON_AV1_ROOT`: the `argon_coveragetool_av1_base_and_extended_profiles_v2.1` directory of
  AOM's Argon conformance streams
  (`https://aom-cwg-av1-argon-streams-public.s3.us-east-1.amazonaws.com/argon_coveragetool_av1_base_and_extended_profiles_v2.1.1.zip`).
  Its four Profile 0 sets are reported category by category and never fail the run.

## The trace

One line per callback, as `tag key=value ...`. Arrays print as `[a,b]`, and flag sets as
`name|name`, or `-` when no flag is set. Lines that start with two spaces belong to the line
above them.

| Tag | Content |
|---|---|
| `trace` | the tool's settings |
| `pkt` | a packet handed to `ParseByteStream`: one temporal unit or IVF frame, before the callbacks it causes; for a byte stream, after the callbacks of the call, its offset and the bytes the parser consumed |
| `vps`, `sps`, `pps` | `UpdatePictureParameters`, with every field of the Std parameter set; under them `ptl`, `dpbm`, `scaling` (a CRC32 of the lists), `strps`, `ltrps`, `vui`, `hrd`, `hrd-nal`, `hrd-vcl` and `palette`. The AV1 sequence header prints as `sps` with `color` and `timing` |
| `seq` | `BeginSequence` |
| `pic` | `DecodePicture`: `VkParserPictureData` and the CRC32 of the picture's bytes |
| `h264`, `dpb` | `VkParserH264PictureData` and its non-empty DPB entries, with the picture index each holds |
| `hevc`, `rps`, `mv-hevc` | `VkParserHevcPictureData`: the picture, its reference picture sets with the picture index of each reference, and the MV-HEVC fields of a layered picture |
| `av1`, `std`, `tiles`, `quant`, `seg`, `lf`, `cdef`, `lr`, `gm`, `fg` | `VkParserAv1PictureData` |
| `setup`, `slot` | AV1: `setupSlotInfo`, the picture's own reference information, and `dpbSlotInfos[i]` for the eight reference buffers, with the picture index each holds |
| `vp9`, `std`, `color`, `lf`, `seg` | `VkParserVp9PictureData` |
| `disp` | `DisplayPicture` |
| `pic-failed` | the decode `--fail-decode N` fails: the client answers picture N's `DecodePicture` with false, as a decoder that cannot decode it does |
| `unhandled` | `UnhandledNALU`, with the size and CRC32 of the data |
| `eos` | the end of the stream, with the picture and display counts |

Pictures come from a fixed pool, lowest free index first, so the indices depend only on the
parser's reference counting. A suite entry's `parser_args` passes `--fail-decode` to the tool: the
AV1 and VP9 entries named `...-decode-1-failed` check that a picture whose decode failed is no
reference, and that the frames that name it are dropped up to the next key frame.

## The AV1 model

`av1_reference_model.py` reads the syntax elements from ffmpeg's `trace_headers` dump of the IVF
file the tool writes with `--write-ivf`. That IVF holds exactly the temporal units the parser was
given; ffmpeg's own OBU and Annex B demuxers drop temporal units of some streams, and `-copyinkf`
keeps the packets before the first one ffmpeg flags as a key frame. `--save-headers` writes the
compact dump the committed streams carry.

| Categories | Compared |
|---|---|
| `hdr-*` | `frame_type`, `OrderHint`, `primary_ref_frame`, `refresh_frame_flags`, `ref_frame_idx` (including frame_refs_short_signaling, 7.8), `OrderHints`, `error_resilient_mode`, `disable_cdf_update`, `disable_frame_end_update_cdf` |
| `hdr-quant`, `hdr-loop-filter`, `hdr-tx-mode`, `hdr-mode-flags`, `hdr-film-grain` | syntax read after the segmentation parameters, against ffmpeg's reading of it: `base_q_idx` and the `DeltaQ` values, `loop_filter_level`, `TxMode`, `reference_select`, `skip_mode_present`, `reduced_tx_set`, `allow_warped_motion` (with `is_motion_mode_switchable` and `allow_high_precision_mv` for inter frames), and `apply_grain`, `grain_seed` and `point_y_value`. A misread earlier in the header that shifts the bits shows here |
| `hdr-lr` | lr_params(): `UsesLr`, `usesChromaLr` and `FrameRestorationType` (of each coded plane, or of all three for a header that codes none, which restores no plane) and, when a plane uses loop restoration, `LoopRestorationSize` of the three planes as Vulkan takes it, log2 of the unit size in samples minus 5 |
| `hdr-frame-size` | `UpscaledWidth`, `FrameWidth` and `FrameHeight`, from frame_size(), superres_params() and frame_size_with_refs(), which takes a size from a reference |
| `tile-*` | `TileCols`, `TileRows` and `tileCount`; `width_in_sbs_minus_1` and `height_in_sbs_minus_1`; `MiColStarts` and `MiRowStarts` in mode info units, as Vulkan's `pMiColStarts` and `pMiRowStarts` take them; `context_update_tile_id` and `tile_size_bytes_minus_1`; and that every tile offset and size lies inside the picture's data, after the tile before it |
| `seg-*` | the segmentation flags, and the effective `FeatureEnabled` and `FeatureData` after load_previous() and segmentation_params() |
| `setup-*` | the picture's own `StdVideoDecodeAV1ReferenceInfo` |
| `ref-*` | the `StdVideoDecodeAV1ReferenceInfo` of every buffer the picture references, which Vulkan defines as the information of the frame stored there |
| `seq-timing` | the Std sequence header's `timing_info_present_flag`, of every sequence header the trace reports, when the stream's sequence headers agree on it |
| `picture-count` | a picture present in the trace or in the model but not in both, per packet |

Not compared, because the specification leaves them undefined: `RefFrameSignBias` of intra frames,
element 0 of `SavedOrderHints`, and the segmentation update flags of a frame without segmentation.
Buffers whose content the headers do not determine, after an error-resilient `ref_order_hint`
mismatch, are skipped. Scalable streams are not compared: the parser decodes one operating point
and the dump holds them all.

## The H.264, H.265 and VP9 models

Each model reads the dump of the same file the tool reads (ffmpeg `-f h264`, `-f hevc` or `-f ivf`),
leaving out the parameter sets ffmpeg prints from a raw stream's extradata, and aligns its pictures
with the trace's: H.264 by `frame_num` and picture structure, H.265 by POC LSB, VP9 by frame type,
`intra_only`, `refresh_frame_flags` and `base_q_idx`, so that a wrong value shows in its category
rather than as misalignment. Parameter sets are matched in order, one trace line per parameter set
NAL unit. Std fields hold syntax element values; a field whose element is not coded holds 0 unless
the specification infers another value.

| Model | Categories |
|---|---|
| H.264 | `sps`, `pps` (fields, the Std level enum for `level_idc`), `sps-flags`, `pps-flags`, `sps-constraint-flags`; `hdr-poc` (`CurrFieldOrderCnt`, POC types 0, 1 and 2 of 8.2.1, with memory management control operation 5); `hdr-slice` (`frame_num`, `field_pic_flag`, `bottom_field_flag`, the PPS id); `hdr-flags` (`ref_pic_flag`, `intra_pic_flag`) |
| H.265 | `vps`, `sps`, `pps` and their `-flags`; `ptl`, `ptl-level`, `ptl-flags`; `vps-dpbm`, `sps-dpbm`; `sps-strps` (each SPS short-term reference picture set, inter-predicted ones by their inter syntax); `sps-ltrps`; `sps-vui` and `sps-hrd` (the coded fields); `hdr-poc` (8.3.1); `hdr-flags`; `hdr-rps-bits` (`NumBitsForShortTermRPSInSlice`, `NumDeltaPocsOfRefRpsIdx`); `rps-counts` and `rps-pocs` (the lists of 8.3.2, with the POC of each reference they name, 7.4.8 inter prediction included) |
| VP9 | `hdr` (the Std picture information and flags; `UsePrevFrameMvs` as ffmpeg's `use_last_frame_mvs`); `hdr-intra` (an intra frame's inter-frame fields, which are 0); `hdr-size`; `color`; `lf` and `lf-update`; `seg` |

Every model also has `picture-count` (a picture in the trace or the model but not both) and, for
H.264 and H.265, `params-count`. The models leave out what the parser does not decode: H.264
redundant slices, auxiliary pictures and pictures whose PPS uses slice groups (FMO), H.265 RASL
pictures of a CRA that starts the stream or follows an end of sequence, and VP9 frames shown with
`show_existing_frame`. The rest of `VkParserH264PictureData`'s slice and PPS copies are not filled
by the parser and are not compared.

The suite runs the models on the committed streams; the streams of an md5 set are held to their
trace md5 only. To run a model over an outside set, trace each stream with `vk-video-parser-trace`
and check the trace with `header_check.py --stream`, which needs ffmpeg.

## The adapter slot trace

```bash
<build>/bin/vk-video-adapter-trace --codec h264 --format bytestream -i stream.h264 -o stream.trace
python3 scripts/slot_oracle.py --trace stream.trace -v
python3 scripts/parser_trace_suite.py --mode adapter --tool <build>/bin/vk-video-adapter-trace --suite suites/h264.json
```

The tool links the parser's static archive, which holds the packet parser, and stands in for the
rest of the decoder sample where it reaches the parser:

- it creates the packet parser as `VulkanVideoProcessor` does, takes its items as
  `VulkanVideoProcessor::HandleItem` does, and gives it a stream the same way: an
  elementary stream with partial parsing, advancing by the bytes consumed, a demuxed stream one
  packet per call with no flags, then an empty end-of-stream packet;
- the picture pool is `VulkanVideoFrameBuffer`'s: as many pictures as `VkVideoDecoder` asks for
  (the parser's minimum plus 8, at most 32), a new picture taking the free one decoded longest ago,
  as `ReservePictureBuffer` does, and no picture before the first sequence. The consumer takes a
  displayed picture at once;
- `Configure` keeps the session or creates a new one as `VkVideoDecoder` does
  (`VulkanVideoSession::IsCompatible`); a new session starts with every DPB slot inactive. With
  `--refuse-chroma 400|420|422|444` it refuses every sequence of that chroma format before it
  allocates a picture, as `VkVideoDecoder` refuses a profile the device does not decode;
- the recording decoder takes the parser's decode packets as `VkVideoDecoder::SubmitPicture`
  does, and binds each one's slots with the same `BoundSlots` (`VkVideoDecodePacket.h`); the
  begin-coding list is its list: the reference slots, then the setup picture with slot index -1,
  unless a reference already binds it.

| Line | What it records |
|---|---|
| `adapter-trace` | the tool's settings |
| `seq`, `session` | `Configure`: the format, the number of pictures, and whether the session is kept or new, with its `maxDpbSlots` |
| `pic` | a decode: the picture, its setup slot and its reference count |
| `h264`, `h265`, `av1`, `vp9` | the picture information that decides reference picture setup (`is_reference`, `IsReference`, `refresh_frame_flags`) and the codec's slot arrays: `RefPicSetStCurrBefore`, `RefPicSetStCurrAfter`, `RefPicSetLtCurr`, `referenceNameSlotIndices` |
| `setup`, `ref` | `pSetupReferenceSlot` and each element of `pReferenceSlots`: the slot, the picture its resource belongs to (`res`), and the Std reference information; VP9 the coded extent |
| `begin` | each element of the begin-coding list, `role=setup` for the setup picture's entry |
| `disp`, `pkt`, `eos`, `reserve-failed` | display, the packets, the end of the stream, a picture the pool could not give |
| `seq-refused` | a sequence `Configure` refused (`--refuse-chroma`) |
| `disp-undecoded` | a displayed picture that no decode wrote since the pool gave it out |

The oracle replays the DPB slot states of the specification (videocoding.adoc "DPB Slot States",
and each codec's reference picture setup rule) over the trace. A slot is activated by a decode
whose setup the codec requests and invalidated by one whose setup it does not; an H.264 field sets
up or invalidates its own parity. It checks VUID-07238, 07239, 07265 and 04856 (begin-coding);
07264, 07151, 07149, 07176 to 07178, 07261 to 07263, 07266 to 07268, 08376, 07170 and 07256 (the
decode); 09262 and 09263 (AV1); 10809 and 10810 (VP9); the H.265 reference picture set lists; and
that each reference's Std information is the one its picture was set up with. The categories are in
`slot_oracle.py`. Each suite's `adapter_defects` table names the defect behind each category:

| Category | Defect | Where |
|---|---|---|
| `nonexisting` | a non-existing reference takes another reference's picture and a slot no decode set up | H.264 with `frame_num` gaps or dropped pictures |
| `reserve-failed` | the AV1 parser decodes frames of a sequence it has not reported with `BeginSequence` | scalable AV1 |

An md5 set's `adapter_known` lists the categories its streams show together. The Argon AV1 sets
are reported per category, as in parser mode.

In a Debug build the VP9 4:2:2 sample stops at an assert, and its md5 entry fails: its chroma
format `VulkanVP9Decoder::ParseUncompressedHeader` takes for 4:0:0. In a Release build the
VP9 4:2:2 sample reaches the adapter as 4:0:0, so its trace asks for a monochrome profile.

## Crafted cases

```bash
<build>/bin/vk-video-parser-crafted --list
<build>/bin/vk-video-parser-crafted --case H265CraftedStream --trace case.trace --write case.h265
ffmpeg -i case.h265 -c copy -bsf:v trace_headers -f null -     # how another parser reads the stream
```

A case builds its stream (an H.264 or H.265 byte stream, or AV1 or VP9 packets), runs the parser
over it with the recording client, and checks lines and fields of the trace. It exits 0 when every
check holds. `--trace` writes the trace and `--write` the stream, H.264 and H.265 as a byte stream
and AV1 and VP9 as IVF, so ffmpeg's `trace_headers` can confirm the stream says what the case
means.

The builders write well-formed syntax with defaults: an H.264 Baseline SPS, PPS and IDR slice for a
64x64 picture; an H.265 Main VPS, SPS, PPS and IDR slice for a 64x64 picture with 16x16 coding tree
blocks and one short-term reference picture set; an AV1 temporal delimiter and sequence header with
timing info; a 64x64 VP9 key frame. Slice data, compressed headers and tiles are filler, which the
parser does not read. The `...Crafted...` cases prove each builder: the parser takes the stream and
reports the fields as written.

A case for a parser defect builds the malformed or edge-case stream that reaches the defect, and lands
with its fix. To add one, add it to `Cases()` in `src/ParserCrafted.cpp` and its name to
`PARSER_CRAFTED_CASES` in `CMakeLists.txt`; `ParserCraftedCases` fails while the two lists differ.

## Fuzzing

`src/ParserFuzz.cpp` gives NvVideoParser an input the fuzzer chooses, through the recording client,
so the parser makes every call it makes for a decoder. An input is a mode byte, a 32-bit
little-endian seed and the payload:

| Mode byte | How the payload reaches the parser |
|---|---|
| `& 3` is 0 | a byte stream, as `--format bytestream` gives it: the rest of it on each call, with partial parsing |
| `& 3` is 1 | chunks of 1 to 4096 bytes, one call each; the seed draws the sizes |
| `& 3` is 2 or 3 | packets, each a 32-bit little-endian size and its bytes; a size past the end takes the rest |
| `& 4` | each packet ends a picture (`bEOP`) |
| `& 8` | each packet carries a timestamp |

An end-of-stream packet follows. The source builds two ways:

- `vk-video-parser-fuzz-replay`, with any compiler, runs inputs from files and directories, and the
  seed inputs it derives from the first 16 KiB of each stream (whole packets of a container): a
  byte stream whole and in chunks of three seeds, with and without `bEOP`; a container's packets,
  with each flag. `--write-seeds <dir>` writes the seed inputs, a fuzzer's starting corpus. Every
  committed stream but the 16500 pictures of `h264-x264-poc-past-32767-64x64.h264` fits whole. The `ParserFuzzReplay<codec>` CTests (60 s timeout) run it
  over the committed streams and `fuzz/regressions/<codec>/`. A pass is a run that neither crashes
  nor hangs, and in a sanitizer build one the sanitizers report nothing in.
- `fuzz_parser_<codec>`, the libFuzzer targets, with clang and `-DBUILD_FUZZERS=ON`.

```bash
CC=clang CXX=clang++ cmake -B build-fuzz -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_FUZZERS=ON \
    -DBUILD_DECODER=OFF -DBUILD_ENCODER=OFF -DBUILD_DEMOS=OFF \
    -DCMAKE_C_FLAGS="-fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer -g" \
    -DCMAKE_CXX_FLAGS="-fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer -g" \
    -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-fuzz --target fuzz_parser_h265 vk-video-parser-fuzz-replay
build-fuzz/bin/vk-video-parser-fuzz-replay --codec h265 --format bytestream $(printf -- '-i %s ' streams/h265-*.h265) \
    --write-seeds seeds
mkdir -p corpus findings
build-fuzz/bin/fuzz_parser_h265 -fork=4 -ignore_crashes=1 -max_total_time=3600 -max_len=100000 -timeout=10 \
    -artifact_prefix=findings/ corpus seeds
build-fuzz/bin/vk-video-parser-fuzz-replay --codec h265 findings/crash-<sha1>    # one finding again
```

- A build with assertions stops at the parser's asserts on bitstream content, so the fuzzer
  reaches nothing past them; `RelWithDebInfo` has none.
- UBSan reports do not stop such a build; `UBSAN_OPTIONS=halt_on_error=1` makes each one a finding.
- The clang 15 ASan runtime faults at process start, at random, where the kernel randomizes mmap
  with 32 bits (`vm.mmap_rnd_bits` 32, the Ubuntu 24.04 kernel's default). Run the fuzzer under
  `setarch $(uname -m) -R`, which turns address randomization off for it and the processes it
  forks.

An input that finds a defect lands with the defect's fix in `fuzz/regressions/<codec>/`, where the
replay test keeps it, named for the defect and what the input does (`pps-scaling-list-8x8-segv`).
It is minimized (`-minimize_crash=1 -runs=10000`) on the parser just before the fix. The minimizer
keeps any crash, so where an earlier defect is still open it can turn the input into one for that
defect: the AV1 inputs that found an inter frame naming an empty reference buffer, minimized while
frames before a sequence header were still parsed, became frame headers with
no sequence header. Replay the minimized input on the parser before the fix and check it fails the
way the original did. An input that other fixes now stop before it reaches its defect does not
land; the defect's crafted case tests it.

The CI sanitizer job builds the tree in Debug with `-fsanitize=address,undefined
-fno-sanitize-recover=all` and runs the `device-free` tests with `scripts/run_ctest_sanitizers.sh`,
so any sanitizer report fails its test. The script lists the tests that a known defect fails, each
with the defect: those must go on failing, and each fix removes its entry.

## Recording

```bash
python3 scripts/parser_trace_suite.py --tool <build>/bin/vk-video-parser-trace --suite suites/<codec>.json --mint
```

`--mint` writes the goldens, the md5 lists of the sets whose roots are set, and the header dumps of
the committed streams (this needs ffmpeg), from the current parser, and prints each stream's
categories. With `--mode adapter` it writes the adapter goldens and md5 lists, and prints the slot
oracle's categories. A golden records today's parser, defects included. A change that alters a
golden or an md5 explains each changed field in its commit, and updates `known` to match.

## The committed streams

Encoded with ffmpeg 6.1.1, x264 core 164, x265 3.5, libvpx 1.14.0, rav1e 0.7.1 and libaom 3.8.2 from
`testsrc2=size=64x64:rate=30`, or the size the table gives:

| Stream | Encoder settings | Reaches |
|---|---|---|
| `h264-x264-high-bpyramid-64x64.h264` | `-frames:v 24 -c:v libx264 -preset medium -profile:v high -x264-params threads=1:scenecut=0:b-adapt=0:bframes=3:b-pyramid=normal:ref=4:keyint=12` | B pyramid with memory management control operations, POC type 0, CABAC |
| `h264-x264-baseline-64x64.h264` | `-frames:v 16 -c:v libx264 -preset medium -profile:v baseline -x264-params threads=1:scenecut=0:ref=3:keyint=8` | POC type 2, CAVLC, sliding-window references |
| `h264-x264-mbaff-64x64.h264` | `-frames:v 12 -c:v libx264 -preset medium -x264-params threads=1:scenecut=0:interlaced=1:tff=1:bframes=2:ref=3:keyint=12` | MBAFF frames (`frame_mbs_only_flag` 0) |
| `h264-x264-cqm-weightp-slices-64x64.h264` | `-frames:v 12 -c:v libx264 -preset medium -x264-params threads=1:scenecut=0:cqm=jvt:weightp=2:slices=4:bframes=2:keyint=12` | PPS scaling lists, weighted prediction, four slices per picture |
| `h264-level21-then-level2-352x288.h264` | `color=c=gray:size=352x288:rate=15`, `-frames:v 6 -c:v libx264 -preset ultrafast -level 2.1 -x264-params keyint=6:scenecut=0:ref=1:bframes=0:threads=1`, then the same with `-level 2`, joined | a second sequence of the same size whose DPB is smaller, which the first sequence's session can decode |
| `h264-x264-poc-past-32767-64x64.h264` | `color=c=gray:size=64x64:rate=30`, `-frames:v 16500 -c:v libx264 -preset ultrafast -tune zerolatency -x264-params keyint=infinite:min-keyint=infinite:scenecut=0:bframes=2:b-adapt=0:direct=temporal:weightb=1:ref=2:threads=1:sliced-threads=0`; adapter mode only | picture order counts past 32767 in one coded video sequence, with B frames, temporal direct and weighted B prediction |
| `h265-x265-bpyramid-cra-64x64.h265` | `-frames:v 24 -c:v libx265 -x265-params pools=1:frame-threads=1:scenecut=0:bframes=3:b-pyramid=1:ref=4:keyint=12:open-gop=1` | an open GOP: CRA with RASL pictures, B pyramid |
| `h265-x265-idr-64x64.h265` | `-frames:v 16 -c:v libx265 -x265-params pools=1:frame-threads=1:scenecut=0:bframes=0:ref=3:keyint=8:open-gop=0` | IDR pictures in a closed GOP |
| `h265-x265-main10-64x64.h265` | `-frames:v 12 -pix_fmt yuv420p10le -c:v libx265 -x265-params pools=1:frame-threads=1:scenecut=0:bframes=2:keyint=12` | Main 10 |
| `h265-x265-hrd-scaling-slices-sublayers-64x64.h265` | `-frames:v 16 -c:v libx265 -x265-params pools=1:frame-threads=1:scenecut=0:ctu=16:hrd=1:vbv-maxrate=300:vbv-bufsize=300:scaling-list=default:slices=2:temporal-layers=1:bframes=3:keyint=16` | HRD parameters in the VPS and the SPS VUI, two temporal sub-layers, default scaling lists, two slices per picture |
| `h265-crafted-long-term-missing.h265` | `vk-video-parser-crafted --case H265LongTermMissingKeepsPosition --write <file>`; adapter mode only | a P picture whose two long-term reference pictures are one the DPB does not hold, then the IDR picture |
| `vp9-libvpx-altref-64x64.ivf` | `testsrc2=size=64x64:rate=30:duration=0.8`, two passes of `-c:v libvpx-vp9 -deadline good -cpu-used 4 -threads 1 -row-mt 0 -auto-alt-ref 1 -lag-in-frames 16 -arnr-maxframes 7 -g 24 -b:v 200k` | hidden alternate reference frames in superframes |
| `vp9-libvpx-profile2-10bit-64x64.ivf` | `-frames:v 12 -pix_fmt yuv420p10le -c:v libvpx-vp9 -deadline good -cpu-used 4 -threads 1 -row-mt 0 -profile:v 2 -g 12 -b:v 200k` | profile 2, 10-bit |
| `vp9-libvpx-tiles-cyclic-aq-512x64.ivf` | 512x64, `-frames:v 12 -c:v libvpx-vp9 -deadline good -cpu-used 4 -threads 1 -row-mt 0 -tile-columns 1 -aq-mode 3 -lag-in-frames 0 -g 12 -b:v 300k` | two tile columns, segmentation from cyclic refresh |
| `av1-rav1e-segmentation-64x64.ivf` | `-frames:v 12 -c:v librav1e -speed 8 -qp 100 -g 12` | per-segment quantizer deltas inherited by later frames, references with segmentation |
| `av1-libaom-no-order-hint-64x64.ivf` | `-frames:v 12 -c:v libaom-av1 -cpu-used 8 -lag-in-frames 0 -g 12 -aom-params enable-order-hint=0` | reference sign bias with order hints off |
| `av1-libaom-altref-aq-64x64.ivf` | `-frames:v 17 -c:v libaom-av1 -cpu-used 6 -lag-in-frames 16 -auto-alt-ref 1 -arnr-strength 5 -arnr-max-frames 7 -aq-mode 1 -g 17` | hidden alternate reference frames, show_existing_frame, references with segmentation |
| `av1-libaom-key-frames-64x64.ivf` | `-frames:v 12 -c:v libaom-av1 -cpu-used 8 -lag-in-frames 0 -g 4 -keyint_min 4` | shown key frames after inter frames, which reset `OrderHints` |
| `av1-libaom-still-after-inter-64x64.ivf` | `-frames:v 4 -c:v libaom-av1 -cpu-used 8 -lag-in-frames 0`, followed by `-frames:v 1 -c:v libaom-av1 -cpu-used 8 -still-picture 1`, joined with `-f concat -i <list> -c copy` | a reduced still picture header after frames with order hints |
| `av1-libaom-forward-key-frames-64x64.ivf` | `-frames:v 40 -c:v libaom-av1 -cpu-used 8 -lag-in-frames 19 -auto-alt-ref 1 -g 40 -aom-params fwd-kf-dist=12` | hidden forward key frames that refresh some buffers, shown later with show_existing_frame, and inter frames that reference the pictures they keep |
| `av1-libaom-timing-info-64x64.ivf` | `-frames:v 6 -c:v libaom-av1 -cpu-used 8 -g 30 -aom-params timing-info=constant` | timing information in the sequence header (`timing_info_present_flag`) |
| `av1-libaom-sequence-only-unit-64x64.ivf` | `-frames:v 3 -pix_fmt yuv420p -c:v libaom-av1 -cpu-used 8 -lag-in-frames 0 -g 3`, the same with `-pix_fmt gray`, joined with a temporal unit between them that holds only a temporal delimiter and the gray clip's sequence header | a new sequence that arrives in a temporal unit that decodes no frame, the next unit repeating it |
| `av1-libaom-mono-420-mono-64x64.ivf` | `-frames:v 3 -pix_fmt gray -c:v libaom-av1 -cpu-used 8 -lag-in-frames 0 -g 3`, the same with `-pix_fmt yuv420p`, and `-frames:v 17 -pix_fmt gray -c:v libaom-av1 -cpu-used 8 -lag-in-frames 16 -auto-alt-ref 1 -g 17`, joined with `-f concat -i <list> -c copy` | a monochrome sequence, a 4:2:0 one of the same size and a monochrome one with hidden frames and show_existing_frame; in adapter mode also with the monochrome sequences refused |
| `av1-libaom-film-grain-64x64.ivf` | `-frames:v 17 -c:v libaom-av1 -cpu-used 6 -lag-in-frames 16 -auto-alt-ref 1 -g 17 -denoise-noise-level 25` | film grain on every shown frame, and one frame with show_frame and showable_frame 0, which codes no film grain parameters |
| `av1-libaom-64-tile-rows-64x4096.ivf` | 64x4096 from `testsrc2` blurred with `gblur=sigma=20`, `-frames:v 2 -c:v libaom-av1 -cpu-used 8 -crf 63 -lag-in-frames 0 -tile-rows 6 -aom-params sb-size=64` | 64 tile rows of one superblock |
| `av1-libaom-128-tiles-1024x512.ivf` | 1024x512 from `testsrc2` blurred with `gblur=sigma=20`, `-frames:v 2 -c:v libaom-av1 -cpu-used 8 -crf 63 -lag-in-frames 0 -tile-columns 4 -tile-rows 3 -aom-params sb-size=64` | 16 by 8 tiles, 128 in all |
| `av1-libaom-still-picture-1080p.ivf` | 1920x1080, `-frames:v 1 -c:v libaom-av1 -cpu-used 8 -crf 63 -still-picture 1` | a reduced still picture header with `seq_level_idx` 8, level 4.0 |
