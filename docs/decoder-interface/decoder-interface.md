# The decoder interface: parser, decode packet and decode context

This document describes how the decoder of the Vulkan Video Samples is split into a bitstream
parser and a Vulkan decoder, and the interface between them. It covers the components, the data
that crosses the interface, how pictures and DPB slots are managed, how work is synchronized, the
tools and tests, and what a Vulkan implementation and a producer must provide for the design to
work.

The interface is shaped like the decode calls of VA-API. A producer hands the decoder one
self-contained **decode packet** per picture. The packet names its pictures by 32-bit surface ids
and carries no DPB slot and no Vulkan handle. The decoder assigns the slots, binds the images,
records the decode and submits it.

Every statement here is about the source tree as it is. File paths are relative to the repository
root.

## Contents

1. [Why the parser and the decoder are split](#why-the-parser-and-the-decoder-are-split)
2. [Components](#components)
3. [The two producers](#the-two-producers)
4. [The decode device and the decode context](#the-decode-device-and-the-decode-context)
5. [The decode packet](#the-decode-packet)
6. [Surfaces and surface modes](#surfaces-and-surface-modes)
7. [DPB slots](#dpb-slots)
8. [Sessions and sequence changes](#sessions-and-sequence-changes)
9. [Parameter sets and bitstream](#parameter-sets-and-bitstream)
10. [Synchronization and completion](#synchronization-and-completion)
11. [Threading](#threading)
12. [Tools and tests](#tools-and-tests)
13. [Requirements on the decoder](#requirements-on-the-decoder)
14. [Glossary](#glossary)

## Why the parser and the decoder are split

A Vulkan Video decode needs three things that a Vulkan driver does not do: parsing the stream,
running the codec's reference marking process (the DPB process), and deciding the output order.
VA-API draws the same line. A VA-API application, such as FFmpeg or a browser, parses the stream
and manages its references. The VA-API driver decodes one picture into one surface.

The samples follow that line:

- **The parser is the application.** NvVideoParser parses the stream, runs the DPB process of each
  codec (the H.264 sliding window and memory management, the H.265 reference picture set, the AV1
  and VP9 frame refresh), and decides which pictures are shown and when.
- **The decode context is the driver.** It owns the video session, the DPB slot assignment, the
  command recording, the submission and the synchronization.
- **The decode packet is the VA picture, in Vulkan terms.** A VA-API driver receives VA structures.
  The decode context receives the Vulkan Video Std structures, so a producer needs no knowledge of
  the decoder's internal state.

Because the line follows VA-API, the same decode context serves two kinds of producer: the
in-tree parser, and an external producer that already has complete pictures, such as a VA-API
driver built on the samples. Both build the same packet. A decode can be recorded at the packet
level, replayed without a parser, and compared between producers.

![The two stacks. NvVideoParser takes the place of a VA-API application, and the decode context takes the place of a VA-API driver.](figures/stacks.svg)

## Components

| Component | Location | Role |
|---|---|---|
| NvVideoParser | `vk_video_decoder/libs/NvVideoParser/` | Codec parsers for H.264, H.265, AV1 and VP9. `src/VulkanPacketParser.cpp` is the packet parser: the parser's client that turns its output into items and decode packets. |
| Packet parser interface | `vk_video_decoder/include/vkvideo_parser/VkVideoPacketParser.h` | `IPacketParser`, `IParserItemHandler`, `ParserItem`, `CreateVulkanVideoPacketParser`. |
| Decode packet and context | `vk_video_decoder/include/vkvideo_parser/VkVideoDecodePacket.h` | `DecodePacket`, `SubmitResult`, `IDecodeContext`, and `BoundSlots`, which turns a packet into Vulkan slot structures. |
| Decode device | `vk_video_decoder/include/vkvideo_parser/VkVideoDecodeDevice.h` | `IDecodeDevice`: surfaces, their status, waits and access state, and `CreateContext`. `DecodeFormat` and `ConfigureResult`. |
| VkVideoDecoder | `vk_video_decoder/libs/VkVideoDecoder/` | The decode context implementation (`VkVideoDecoder.cpp`), the device's surface table (`VkVideoDecodeDevice.cpp`), the job pool of a context without a frame buffer (`VkVideoDecodeJobPool.h`), the per-surface access record (`VkVideoSurfaceAccess.h`) and the decode status (`VkVideoDecodeStatus.h`). |
| VkVideoDpb | `common/libs/VkVideoDpb/` | The C99 DPB library. Its slot mapper, `include/vkvideo_dpb/vvs_dpb_map.h`, assigns decode DPB slots. Its planners (`vvs_dpb.h`) serve the encoder; `README.md` documents them. |
| VkVideoPacket | `vk_video_decoder/libs/VkVideoPacket/` | Packet trace, record and replay (`README.md`). |
| The player | `common/libs/VkCodecUtils/VulkanVideoProcessor.cpp` | The sample's `IParserItemHandler`: it feeds the stream to the packet parser, configures the decoder, submits pictures and queues them for display. |
| Frame buffer | `vk_video_decoder/libs/VulkanVideoFrameBuffer/` | The picture pool and display queue of the frame-buffer surface mode. |

The decode context implementation, `VkVideoDecoder`, implements `IDecodeContext`. A context is
created in one of two ways:

- `VkVideoDecoder::Create` with a `VulkanVideoFrameBuffer`. The player uses this path. With
  `SetSurfaceMode` it decodes into the surfaces of a decode device instead of the frame buffer's
  images.
- `IDecodeDevice::CreateContext`. The context has no frame buffer. Its own job pool holds each
  decode's command buffer, fence and query.

![The object model. The device owns the surfaces; a context owns its session, its slot mapper and its jobs; a packet names surfaces by id.](figures/object-model.svg)

## The two producers

### The in-tree parser

The packet parser (`VkVideoPacketParser.h`) wraps NvVideoParser. Bytes go in through
`IPacketParser::Parse`. Items come out, one at a time and in stream order, through the player's
`IParserItemHandler::HandleItem`. The call is synchronous. The answer to a `Sequence` item decides
what the parser does with the pictures that follow, so the parser waits for it.

| Item | Contents | What the player does |
|---|---|---|
| `Sequence` | `DecodeFormat`: codec, profile, chroma, bit depth, extents, picture count and DPB slots the stream needs | `IDecodeContext::Configure`; answers with the number of pictures it keeps, or refuses the sequence |
| `ParameterSet` | a new parameter set, or one that replaces another with the same id, and the object the player keeps for it | registers the set with the decoder (`VkVideoDecoder::UpdatePictureParameters`) |
| `Picture` | a `DecodePacket` whose surfaces are pictures of the player's pool | `IDecodeContext::SubmitPicture` |
| `Output` | a picture to show, in display order, and its timestamp | queues the picture for display |

The handler also gives the parser its pictures (`AcquirePicture`) and bitstream buffers
(`AcquireBitstreamBuffer`). The parser holds a reference on each picture while the decode context
keeps it in a DPB slot. It releases the reference when `SubmitResult::releasedSurfaces` names the
picture. An AV1 picture that applies film grain names a second picture of the pool as its output.

![The player drives the packet parser and the decode context.](figures/parser-sequence.svg)

### An external VA-style producer

A producer that has complete pictures does not use the parser. It calls the decode device and the
decode context directly. The table and the diagram show a producer that configures the decode
context when it creates it.

The [Vulkan VA-API driver](../vaapi-driver/vaapi-driver-architecture.md) defers these calls. It
collects the VA buffers, creates or resumes the decode context at the context's first
`vaEndPicture`, translates the picture, configures the session when the sequence changes and
submits the picture. It creates a driver-allocated YUV image at the surface's first use. A
`DRM_PRIME_2` descriptor is imported as an image (`IDecodeDevice::ImportSurface`). A linear
`DRM_PRIME` import is a buffer the driver copies into an image of its own.

| VA-API call | Decode interface |
|---|---|
| `vaCreateSurfaces` | `IDecodeDevice::CreateSurfaces` |
| `vaCreateSurfaces` with a DRM PRIME descriptor | `IDecodeDevice::ImportSurface` |
| `vaCreateContext` | `IDecodeDevice::CreateContext`, then `IDecodeContext::Configure` |
| `vaBeginPicture`, `vaRenderPicture` | fill a `DecodePacket` |
| `vaEndPicture` | `IDecodeContext::SubmitPicture` |
| `vaSyncSurface` | `IDecodeDevice::WaitSurface` |
| `vaQuerySurfaceStatus` | `IDecodeDevice::QuerySurface` |
| `vaExportSurfaceHandle` | `IDecodeDevice::ExportSurface` |
| `vaDestroySurfaces` | `IDecodeDevice::DestroySurface` |
| `vaDestroyContext` | release the context |

VA-API has no sequence event. The example producer calls `Configure` when it creates the context,
and again with `DecodeFormat::sequenceUpdate` set when the format or the picture size changes.
The player's `--contextConfigureAsVa N` option configures a context this way: with `N` DPB slots
(0 when the producer does not know), no largest coded extent, and, for VP9 and AV1, a sequence
update before each picture whose size differs from the last one configured
(`VulkanVideoProcessor::ConfigureContext` and `SubmitContextPicture`).

![Example of an eager VA-style producer. The Vulkan VA-API driver defers decode configuration until it has picture parameters.](figures/va-sequence.svg)

## The decode device and the decode context

### IDecodeDevice

`IDecodeDevice::Create` takes a `VulkanDeviceContext` with a decode queue. The device owns the
surface table.

| Call | What it does |
|---|---|
| `GetCapabilities(profile)` | coded extents, picture access granularity, DPB slots, active references, capability flags and formats of a profile |
| `GetSurfaceUsage(format, profiles)` | the image usage the device gives its surfaces (see [Surfaces](#surfaces-and-surface-modes)) |
| `CreateSurfaces(info, count, ids)` | allocates surfaces; profile-independent when `pProfiles` is null |
| `ImportSurface(info, id)` | a surface backed by a dma-buf with a DRM format modifier, an OPAQUE_FD, or an existing image layer |
| `DestroySurface(id)` | frees the id at once; the image lives until its last job and DPB slot are done |
| `ExportSurface(id, export)` | exports an exportable surface as a dma-buf or an OPAQUE_FD, with its modifier and plane layouts |
| `WaitSurface(id, timeout)` | waits for the surface's last write and every read since, and returns the result of its last decode |
| `QuerySurface(id, status)` | the state of the last decode, without waiting |
| `CreateTimeline(timeline)` | a timeline semaphore for another user of surfaces |
| `GetSurfaceAccess`, `SetSurfaceAccess` | another user's read or write of a surface (see [Synchronization](#synchronization-and-completion)) |
| `CreateContext(info, context)` | a decode context with no frame buffer |

Surface ids are unique on the device and never reused while their surface exists. `NoSurface`
(`0xFFFFFFFF`) is never an id.

### IDecodeContext

| Call | What it does |
|---|---|
| `Configure(format, result)` | starts or changes a sequence; recreates the session when the current one is not compatible with the format |
| `SubmitPicture(packet, result)` | maps the packet's references to DPB slots, records the decode and submits it on the caller's thread |
| `ReleaseSurface(id)` | a context with implicit surfaces: accepts the release of a picture id it maps |
| `Flush()` | waits for this context's submitted decodes, and no other context's |

`SubmitResult` reports:

- `target` and `output`: the surfaces written, in device ids for a context with implicit surfaces;
- `completeTimelineValue`: the value of the context's timeline that the picture's last stage
  signals;
- `slotsMapped`, `targetInSlot`, `releasedSurfaces`: what the slot mapper did. The slot changes are
  reported once the mapper has run, even when the decode fails after it.

`ConfigureResult` reports the number of pictures the context holds for the format, whether the
session was recreated, and the session's `maxCodedExtent` and `maxDpbSlots`.

`SubmitPicture` checks a packet before it records anything. A packet that references a picture no
DPB slot of the current session holds, that names an unknown surface, or that the slot mapper
refuses, returns an error and records nothing.

## The decode packet

`DecodePacket` (`VkVideoDecodePacket.h`) holds everything the decode of one picture needs, and
nothing the decode context decides itself.

| Section | Type | Contents |
|---|---|---|
| Picture | `PacketPicture` | `target` (the setup picture, and the output when DPB and output coincide); `output` (the AV1 film-grain output, `NoSurface` otherwise); display size; field flags; decode order; timestamp |
| Parameter sets | `PacketParameterSets` | the VPS, SPS and PPS (or AV1 sequence header) as `StdVideoPictureParametersSet` objects; `inlineParameterSets` when the codec picture information chains them (`VK_KHR_video_maintenance2`) |
| Codec picture information | `pCodecPictureInfo` | `VkVideoDecode{H264,H265,AV1,VP9}PictureInfoKHR` with its Std picture information, slice or tile offsets, and the codec sub-structures |
| Setup | `PacketSetup` | the Std reference information of the picture's setup slot; for VP9 and AV1 the picture's own coded extent |
| Reference state | `references[16]`, `referenceCount` | every picture that is still a reference before this picture is decoded, as `VvsDpbMapEntry` |
| Names | `PacketNames` | H.265 `RefPicSetStCurrBefore`, `StCurrAfter`, `LtCurr`; AV1 and VP9 reference names; all as indices into the reference state |
| Bitstream | `PacketBitstream` | a `VulkanBitstreamBuffer`, offset, size, first slice index and slice count |

The packet holds no DPB slot index, no `VkVideoPictureResourceInfoKHR`, no image view and no
barrier. These depend on the context's surfaces and its DPB layout, which a producer does not
know. The decode context copies the codec picture information and writes the slots into its copy:
H.264 `complementary_field_pair`, the H.265 `RefPicSet` lists, and the AV1 and VP9
`referenceNameSlotIndices`.

![The decode packet, its sections, and what the decode context writes into its copy.](figures/packet.svg)

### The reference state

The reference state lists every picture that is still a reference before the current picture,
not only the references the current picture uses. This is how VA-API lists references
(`ReferenceFrames`, `ref_frame_map`). A picture that the state stops listing loses its DPB slot.

Each entry (`VvsDpbMapEntry` in `vvs_dpb_map.h`) has:

- `surface`, or `NoSurface` for an H.264 `frame_num` gap frame, a missing H.265 reference, or an
  empty AV1 or VP9 reference frame;
- `flags`: `LONG_TERM`, `NON_EXISTING` (an H.264 gap frame), `TOP_FIELD` and `BOTTOM_FIELD` (the
  H.264 fields that are references; neither means both), `INHERIT` (AV1: use the reference
  information saved when the surface was decoded);
- `frameIdx`: H.264 `FrameNum` of a short-term reference, `LongTermFrameIdx` of a long-term one;
- `picOrderCnt`: H.264 top and bottom field order counts, or H.265 `PicOrderCntVal`;
- `pAV1ReferenceInfo`: the AV1 reference information, unless `INHERIT` is set;
- `codedExtent`: the AV1 or VP9 coded size of the picture; zero for the size its setup had.

The packet parser builds the state from the parser's DPB (`VulkanPacketParser.cpp`):

- **H.264**: every frame or field pair the DPB marks as a reference, in DPB order. A gap frame has
  no picture.
- **H.265**: the pictures of the parser's reference picture set, with the three lists as indices.
  A list position with no picture is "no reference picture" (H.265 8.3.2).
- **AV1**: the pictures of the eight reference frames, each with the reference information the
  parser saved for its buffer, and the seven names. A key frame's buffers stay references, because
  a hidden key frame can refresh only some of them (AV1 7.20).
- **VP9**: the pictures of the eight reference frames and the three names.

## Surfaces and surface modes

A packet names surfaces. Where the decoded pictures live depends on the context's surface mode
(`VkVideoDecoder::SurfaceMode`). The decoder sample selects it with `--decodeSurfaces`
(`common/libs/VkCodecUtils/DecoderConfig.h`).

| Mode | Option | Packets name | Pictures are written to |
|---|---|---|---|
| `FrameBuffer` | (default) | frame buffer indices | the frame buffer's images |
| `Implicit` | `implicit` | the producer's picture ids | device surfaces the decoder creates, each at its picture's size; each picture is then copied into the frame buffer for display |
| `Explicit` | `explicit` | the producer's picture ids | surfaces made with `CreateSurfaces` at the sequence's largest size, profile-independent where the device has `VK_KHR_video_maintenance1`; then copied into the frame buffer |
| `Imported` | `imported` | the producer's picture ids | surfaces created exportable, exported, imported again with `ImportSurface`, then copied into the frame buffer |
| `Context` | `context` | the producer's picture ids, mapped to implicit surfaces | the surfaces, with no copy; the player's display queue shows them (with `--noPresent` only) |
| `Context` | `context-explicit` | device surface ids the player creates | the player's surfaces, with no copy, as a VA-API client has them |

In the surface modes other than `Context` with explicit surfaces, the decode context keeps a map
from the producer's picture ids to device surface ids (`TranslatePacketSurfaces`). A producer id
that comes back for a larger picture gets a new surface; the old one is destroyed and freed after
its last use. In `Context` mode without implicit surfaces, the packet names device surfaces
directly, and an unknown id is an error.

### Surface usage and the context DPB

`GetSurfaceUsage` gives every surface `VIDEO_DECODE_DST` and transfer usage in both directions. It
adds `VIDEO_DECODE_DPB` only when a profile that decodes into the format reports both:

- `VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR`, and
- `VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR`.

When a surface has DPB usage, the surface itself is the setup picture and a reference picture:
the DPB and the output coincide, and no copy is made.

Otherwise the context keeps its DPB in its own array image, one layer per DPB slot (the **context
DPB**, `CreateContextDpb`). The decode writes the setup picture into the slot's layer and the
output into the target surface. The context DPB is used when the device lacks separate reference
images (`VUID-VkVideoBeginCodingInfoKHR-flags-07244`), when it lacks coincide output, or when
`--contextDpb` asks for it. With a context DPB, the references are the DPB's own layers, so the
reference surfaces are neither waited on nor recorded.

A surface's queue families are the decode family plus `SurfaceCreateInfo::pQueueFamilyIndices`.
With two or more distinct families the image is `VK_SHARING_MODE_CONCURRENT`. Otherwise it is
exclusive to the decode family, and a user on another family transfers ownership. The
`--surfaceSharing` option shares surfaces across every family that decodes, encodes, computes or
transfers.

### Import and export

- **dma-buf**: a surface created with `exportHandleTypes` containing
  `VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT` uses a DRM format modifier. This needs
  `VK_EXT_external_memory_dma_buf` and `VK_EXT_image_drm_format_modifier`.
- **OPAQUE_FD**: a video image with a DRM format modifier must use a format the device lists for
  the profile with modifier tiling (`VUID-VkImageCreateInfo-pNext-06811`). Where the device lists
  none, the `Imported` mode exports and imports surfaces as OPAQUE_FD in optimal tiling instead.
  `--importDmaBuf` forces dma-buf.
- **Image**: `SurfaceImportInfo::Source::Image` wraps a layer of an image the caller created.
- File-descriptor import and export are POSIX only. On Windows only an image is imported.

### Film grain

An AV1 picture that applies film grain writes two pictures: the target, which is the reference
picture without grain, and the output, which has grain. The packet names the output in
`PacketPicture::output`. In the modes that map producer ids to surfaces, a film-grain packet
without an output gets a surface the decoder keeps for that target. In `Context` mode with explicit surfaces, a film-grain packet
without an output is an error.

## DPB slots

DPB management has three layers:

1. **The producer decides the references.** It runs the codec's DPB process and lists, for every
   picture, which pictures are still references.
2. **The slot mapper assigns slots.** It sees only surface ids and flags. It never runs a sliding
   window or a reference picture set process.
3. **The decode context binds.** It turns slots into picture resources (a surface, or a layer of
   the context DPB), the begin-coding list and the barriers.

### The slot mapper

The slot mapper (`common/libs/VkVideoDpb/include/vkvideo_dpb/vvs_dpb_map.h`,
`src/vvs_dpb_map.c`) is C99. It makes no Vulkan call and allocates once, at creation. The decode
context creates it per codec with `VVS_DPB_MAX_SLOTS` (17) slots, and configures it per sequence
with the slot count in effect.

For each packet, `vvsDpbMapDecodePicture`:

1. **Releases** every slot whose picture the reference state does not list. An H.265 target
   keeps the slot it already holds, and so does the second field of an H.264 field pair.
2. **Gives the target its setup slot**: the slot it holds, or the lowest free one. Every picture
   gets a setup slot, whether or not it is a reference. The setup slot is -1 only when no slot is
   free.
3. **Resolves each entry** to a slot. A picture the mapper holds keeps its slot. Entries without a
   decoded picture follow the per-codec rules below.
4. **Writes** the references with their Std reference information, the codec's slot arrays, and,
   for H.264, `complementary_field_pair`.

`BoundSlots` (`VkVideoDecodePacket.h`) then builds the Vulkan structures. The begin-coding list is
the reference slots, then the setup picture with slot index -1, because the decode activates the
setup slot (`VUID-vkCmdBeginVideoCodingKHR-slotIndex-07239`). A setup picture that a reference
already binds, the second field of a pair, is not added again
(`VUID-VkVideoBeginCodingInfoKHR-slotIndex-07238`).

The rules of `vvs_dpb.h` hold: a call that fails changes nothing, and the same inputs give the
same slots.

![Slot assignment over an H.264 stream with two reference frames, in decode order.](figures/slot-timeline.svg)

### Reference cases

| Case | In the packet | What the mapper does |
|---|---|---|
| H.264 second field | the target is the surface of the opposite-parity field decoded just before it, with the same `frame_num` | keeps the slot; sets `complementary_field_pair`; the slot is bound once |
| H.264 `frame_num` gap | an entry with no surface, the `NON_EXISTING` flag, a surface the mapper never decoded, or a second entry on one surface | the next free slot index, bound to the picture of the decoded reference nearest in order count; with no decoded reference, the picture has no references |
| H.265 missing reference | an entry with no decoded picture, such as a RASL picture's reference after a seek | not bound; `STD_VIDEO_H265_NO_REFERENCE_PICTURE` at its list positions |
| AV1 or VP9 name without a picture | a reference name that selects a surface the mapper never decoded | refused with `VK_ERROR_FORMAT_NOT_SUPPORTED`: these codecs need real reference state |
| AV1 or VP9 listed but not named | an entry no reference name selects | stays in its slot; not a reference of this picture |
| AV1 `INHERIT` | an entry with the `INHERIT` flag | the reference information saved at the surface's own decode |
| AV1 film grain | `output` differs from `target` | `target` is the setup picture; `output` is the decode output |
| A surface destroyed while in a slot | none | the slot is released at the next packet that does not list it; the image lives until its last use |

The `slot_oracle.py` checker of the slot trace (see [Tools and tests](#tools-and-tests)) reports
the H.264 gap binding in its `nonexisting` category: the gap frame's slot is one that no decode
set up, and its resource is another reference's picture.

![Reference cases the mapper decides from the packet alone.](figures/reference-cases.svg)

### AV1 and VP9 refresh_frame_flags

The slot mapper does not read `refresh_frame_flags`. Which slots stay is decided by the reference
state. Vulkan uses the field for reference picture setup: when it is not zero, the setup slot is
activated; when it is zero, the slot's picture reference is invalidated
(`chapters/video/av1_decode.adoc` "decode-av1-ref-pic-setup" and `vp9_decode.adoc`
"decode-vp9-ref-pic-setup" in the Vulkan specification). A producer therefore puts the stream's
real value in the Std picture information. A producer that does not have the value, as a VA-API
client does not, uses a non-zero value such as `0xFF`, because zero invalidates the slot.

## Sessions and sequence changes

### Session size per codec

`VkVideoDecoder::GetSessionSize` sizes each session by codec. A Vulkan session starts with every
DPB slot inactive, and a picture references only slots set up in its own session. A session
recreated at a larger size therefore loses every reference.

| | H.264 | H.265 | AV1, VP9 |
|---|---|---|---|
| When the picture size changes | only with a new SPS at an IDR, which empties the DPB | only with a new SPS at an IRAP that starts a coded video sequence | at any frame; references of the old size stay in use |
| Session `maxCodedExtent` | the stream's size, rounded up to whole macroblocks (16) | the stream's size, rounded up to 64 | the larger of the stream's size and 4096x2304 in each dimension |
| Session `maxDpbSlots` | `DecodeFormat::dpbSlotCount` (the SPS's `max_num_ref_frames` + 1), or 17 when it is zero | `STD_VIDEO_H265_MAX_DPB_SIZE` (16): session memory does not depend on the count | 8 references + 1 |

Every value is capped at the device's capabilities for the profile. A field-coded H.264 session
takes every active reference the device allows, because a reference to both fields of a frame
counts twice (`VUID-vkCmdDecodeVideoKHR-activeReferencePictureCount-07150`).

`vk-video-session-memory` (`vk_video_decoder/test/session-memory/`) measures the memory a session
asks for, by codec, profile, picture size and slot count.

### What Configure does

`Configure` converts the `DecodeFormat` and starts the sequence (`StartVideoSequence`):

1. It refuses a sequence the device does not decode: an unsupported codec or profile, a bit depth
   with no Vulkan flag (9 or 11 bits), a picture larger than `maxCodedExtent`
   (`VUID-VkVideoSessionCreateInfoKHR-maxCodedExtent-04851`) or smaller than `minCodedExtent`
   (`VUID-vkCmdDecodeVideoKHR-pDecodeInfo-07145`).
2. It keeps the session when `VulkanVideoSession::IsCompatible` accepts the new format, profile,
   extent, slot count and flags. Otherwise it creates a new session and makes a new session
   parameters object from the latest parameter set of each id.
3. It configures the slot mapper. A sequence update (`sequenceUpdate`) on a kept session keeps the
   pictures the slots hold. A new sequence, or a recreated session, starts with every slot free.

Before a sequence that follows another, the context waits for its own decodes only (`WaitOwnWork`).
A context on a frame buffer also waits for the decode queue and the device, because the player's
display reads the frame buffer's images on other queues.

### References across a recreated session

When a session is recreated, the pictures its slots held cannot be referenced again until they are
decoded again. The context remembers them (`m_staleReferences`), reports them in
`SubmitResult::releasedSurfaces` with the next picture, and refuses a packet that references one
(`ReferencesStalePicture`) with `VK_ERROR_FORMAT_NOT_SUPPORTED`. The references checked are the
H.265 `RefPicSet` lists, the AV1 and VP9 names, and every H.264 reference of a picture that is
neither an IDR nor intra. A key frame or an IDR starts cleanly. The player's
`--contextForceRecreateAt N` option forces such a recreation and counts the refused pictures.

### One decode context per stream

For VP9 and AV1 the session and the slot mapper belong to the decode context, while the surfaces
belong to the device. A VP9 or AV1 inter frame can reference pictures of another size, so a
producer keeps one decode context for the whole stream. A VA-style producer whose client destroys
and recreates its VA context at a frame-size change keeps the decode context alive across that
re-creation, and hands it the pictures of the new VA context. This tree has no such producer; the
interface supports it because a context outlives any surface mapping the producer makes.

## Parameter sets and bitstream

### Parameter sets

Parameter sets travel as `StdVideoPictureParametersSet` objects
(`vk_video_decoder/include/vkvideo_parser/StdVideoPictureParametersSet.h`). The context gives them
to Vulkan in one of two ways:

- **Inline**, with `VK_KHR_video_maintenance2`: the codec picture information chains them, and
  `PacketParameterSets::inlineParameterSets` is set. The session is created with
  `VK_VIDEO_SESSION_CREATE_INLINE_SESSION_PARAMETERS_BIT_KHR` when the device was created with
  the extension and its feature (`VUID-VkVideoSessionCreateInfoKHR-flags-10398`). The decoder
  sample enables this with `--inlineSessionParameters`.
- **Session parameters objects**: each set is registered with `VkVideoDecoder::UpdatePictureParameters`,
  which stores the session parameters object in the set as its client object. `SubmitPicture`
  begins coding with the object that holds the packet's SPS (AV1) or PPS (H.264, H.265). An
  object made for an earlier session is replaced by the current one
  (`VUID-VkVideoBeginCodingInfoKHR-videoSessionParameters-04857`).

`IDecodeContext` has no parameter set call. A producer outside the parser either uses inline
parameter sets or registers its sets through `VkVideoDecoder::UpdatePictureParameters`, as the
player does for the `ParameterSet` item. VP9 has no parameter sets.

### Bitstream

| Codec | Layout |
|---|---|
| H.264, H.265 | each slice NAL unit behind a 3-byte start code `00 00 01`; the slice offsets in the codec picture information point at the start codes |
| AV1 | tile offsets and sizes relative to the bitstream range; no start codes |
| VP9 | the uncompressed header, the compressed header and the tiles, with their offsets |

Rules the decode context applies (`SubmitPicture`):

- The bitstream buffer is a `VulkanBitstreamBuffer` with `VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR`,
  created with the profile's `minBitstreamBufferOffsetAlignment` and
  `minBitstreamBufferSizeAlignment`. The parser gets it from `VkVideoDecoder::GetBitstreamBuffer`
  through `AcquireBitstreamBuffer`.
- For H.264, H.265 and AV1 the bytes start at offset 0 of the buffer; the context uses offset 0.
  For VP9 the offset is a multiple of `minBitstreamBufferOffsetAlignment`.
- The range is rounded up to `minBitstreamBufferSizeAlignment`. The bytes after the picture up to
  that size are zero, so the range holds no start code of another picture.
- The host writes the bytes before `SubmitPicture`. The decode makes the host writes visible with
  a buffer barrier from `VK_PIPELINE_STAGE_2_HOST_BIT`.

## Synchronization and completion

### Timelines

Each decode context signals one timeline semaphore: the job pool's (`DecodeTimeline`) for a
context made with `CreateContext`, or the frame buffer's for a context on a frame buffer. Each
submit signals a higher value and returns it in `SubmitResult::completeTimelineValue`. Another
user of surfaces, such as an encode, a copy or an upload, gets its own timeline from
`IDecodeDevice::CreateTimeline`.

Timelines are reference counted (`SurfaceTimeline`). A surface whose last access a timeline
signals holds that timeline. A waiter therefore never waits on a destroyed semaphore, even after
the context or user that made it is gone.

### The surface access record

Each surface has a lock and an access record (`SurfaceAccessRecord` in `VkVideoSurfaceAccess.h`):

- its image layout;
- its last write: a timeline, a value, and the status of its last decode;
- the reads since that write: one entry per timeline, at its highest value.

A **read** leaves the contents and the layout as they are. A **write** changes either; a layout
transition counts as a write.

- A read waits for the last write only. Reads on different timelines run at the same time.
- A write waits for the last write and every read since. It then replaces the last write and
  clears the reads.
- All these waits are GPU semaphore waits. They never block the caller.

The decode's own accesses:

- The target and the film-grain output are writes.
- A reference already in the DPB layout is a read.
- A reference the decode moves to the DPB layout is a write that keeps the surface's decode status.
- With a context DPB, the references are the DPB's layers, and the reference surfaces are not
  touched.
- Waits on the context's own timeline are skipped: submission order on its queue covers them. A
  memory barrier orders the earlier decodes' accesses before this one.

### Other users of a surface

A user that is not a decode context:

1. calls `GetSurfaceAccess(id, kind)`, which returns the image, the view, the layer, the layout and
   the `waits` for that kind of access;
2. makes its submit wait on every entry of `waits`;
3. records its barrier from the given layout, and signals its own timeline;
4. calls `SetSurfaceAccess(id, kind, layout, timeline, value)`.

A write records the layout it leaves. A read must name the surface's current layout, or it is
refused. The decode status of the surface stays the status of its last decode. The user keeps its
own accesses of a surface in order with the decodes that write or read it. The player's
`--surfaceAccessReader` option runs such a user on another thread: it reads each decoded picture
on a compute queue and writes every second one back.

![Synchronization between a decode context, another user, the host and a reader.](figures/sync.svg)

### Host waits and status

- `WaitSurface` waits on the host for the last write and every read, with a timeout. It takes the
  waits under the surface's lock and waits without it, so a decode of the surface on another
  thread is not held up.
- `QuerySurface` reports `busy` while any access runs.
- Each decode records a result-status query: inline with `VK_KHR_video_maintenance1`
  (`VK_VIDEO_SESSION_CREATE_INLINE_QUERIES_BIT_KHR`), or in a query pool otherwise. The status is
  taken from the query once the decode is complete, and kept with the surfaces the decode wrote
  (`DecodeJobStatus` in `VkVideoDecodeStatus.h`). The context takes it before it reuses the query
  slot.
- The semaphore a decode signals covers all commands of its submission, because no pipeline stage
  stands for the end of a query. A query that still has no result after the signal is read again for
  up to 10 milliseconds (`kMaxStatusDelay`).
- Any status other than `VK_QUERY_RESULT_STATUS_COMPLETE_KHR` is a decode error:
  `DecodeStatusResult` maps it to `VK_ERROR_INVALID_VIDEO_STD_PARAMETERS_KHR`. This includes
  `VK_QUERY_RESULT_STATUS_NOT_READY_KHR` after that delay, and any positive status an implementation
  defines.
- The second field of a frame keeps the first field's error.
- A device without result-status queries records none; its complete decodes report success.

### Completion and lifetime

- A context waits for its own work only: `Flush`, `WaitOwnWork` at a sequence change, and its
  destruction. It never calls `vkDeviceWaitIdle`, so other contexts on the device keep running.
- A job holds the bitstream buffer, the parameter sets and the session parameters object it reads
  until its fence signals.
- A context holds a surface while a job or a DPB slot uses it. `DestroySurface` frees the id at
  once, and the image goes with its last holder.

### Copies on another queue family

When the decode queue family has no transfer support, the copies of decoded pictures run on the
decode copy family (`VulkanDeviceContext::GetVideoDecodeCopyQueueFamilyIdx`): a transfer-only
family first, then compute, then graphics. The decode signals a semaphore that the copy waits
for, and the copy signals the frame-complete fence and timeline. Images that both families use
are concurrent over the two families.

## Threading

- **No threads in the interface.** `SubmitPicture` records and submits on the calling thread. The
  player may run the parser on any thread; that is the player's choice.
- **One context, one thread at a time.** `VkVideoDecoder` takes no lock of its own. A producer
  calls one context from one thread at a time.
- **Several contexts share a device.** The surface table has a mutex. Each surface's access record
  has its own lock. Each `VkQueue` has a mutex (`VulkanDeviceContext::MtQueueMutex`) that every
  submit, present and queue wait takes (`MultiThreadedQueueSubmit`).
- **Blocking waits hold no lock.** `WaitSurface` copies the waits under the surface's lock and
  waits without it.
- **Other users on other threads.** `GetSurfaceAccess` and `SetSurfaceAccess` may be called from
  any thread.

The player's `--contextStressTest N` option creates, configures, reconfigures and destroys a second
context N times while another thread submits transfer work on the same decode queue.
`--contextDestroyCheck` destroys a context and then waits for and queries its surfaces from another
thread.

## Tools and tests

### Packet trace, record and replay

`vk_video_decoder/libs/VkVideoPacket/` (see its `README.md`):

- **Packet trace** (`PacketTrace.h`): canonical text of every packet, sequence, `Configure` call,
  parameter set, displayed and released picture. Pictures are named `P<n>` by decode order, so the
  trace holds no address, surface id or slot.
- **Packet record** (`PacketRecord.h`): a file of the same calls with deep copies of the Std
  structures (`PacketBlob.h`), the parameter sets and the bytes. A record replays with the build
  that recorded it.
- **Replay**: a packet parser that hands the player the items of a record, with no bitstream
  parsing. A regression can then be placed in the producer or in the decoder.
- Structures are written as canonical copies (`PacketStdCanonical.h`, generated by
  `scripts/generate_std_canonical.py`), so padding and unused bits never reach a trace.

The decoder sample takes `--packetTrace`, `--packetRecord` and `--packetReplay`.
`vk-video-packet-dump` turns a record back into a trace.

### Device-free CTests

| CTest | Where | What it checks |
|---|---|---|
| `ParserTrace{Av1,H264,H265,Vp9}` | `vk_video_decoder/test/parser-trace/` | the parser's callbacks against goldens, md5 lists and specification models |
| `AdapterTrace{Av1,H264,H265,Vp9}` | same | the DPB slots, Std reference information and begin-coding list of every decode, from the packet parser through `BoundSlots`, checked by `scripts/slot_oracle.py` against the DPB slot rules of the Vulkan specification |
| `PacketTrace{Av1,H264,H265,Vp9}` | same | the packet trace against its golden or md5, and the trace rebuilt from the record against the trace |
| `PacketEquivalence` | same | `scripts/packet_equivalence.py`, which compares two producers' packet traces of one stream |
| `AdapterTracePictureHold` | same | a picture held while 2000 others are reserved, decoded and freed |
| `VkVideoDpbMap` | `common/libs/VkVideoDpb/tests/vvs_dpb_map_test.c` | the slot mapper's rules and errors |
| `DecodeSurfaceStatus` | `vk_video_decoder/test/decoder-interface/` | the `VkResult` of each result status, and a job status that is kept, arrives late or never arrives |
| `DecodeSurfaceAccess` | same | the access record: a read waits for the last write, a write for that and every read |
| `vk-video-dec-header-alone-*` | same | `VkVideoDecodePacket.h` and `VkVideoDecodeDevice.h` each compile alone |
| `DecoderLinearOutputPath` | `vk_video_decoder/test/linear-output-path/` | the choice of the linear output path (`VkVideoDecoderLinearOutputPath.h`) |

`vkvideo-dpb-map-replay` runs the slot mapper over a recorded H.264 or H.265 reference state, and
`tests/vvs_dpb_map_compare.py` compares its slots with the slot trace of the parser's path.

### Tools that need a device

- `vk-video-session-memory` creates a session per profile at a list of sizes and at the device's
  largest, with the slot counts the decoder uses, and prints the memory it asks for. It binds
  nothing and decodes nothing.
- `vk-video-dec-test` runs every surface mode (`--decodeSurfaces`), the context DPB
  (`--contextDpb`), the distinct output path (`--preferDistinctOutput`), the surface status
  report (`--decodeSurfaceStatus`), the surface memory report (`--surfaceMemoryReport`), and the
  context options above. Per-frame CRCs compare a mode with the frame-buffer mode.

### The linear output path

Writing pictures to a file needs them linear. `VkVideoDecoderChooseLinearOutputPath` chooses:

1. the compute filter, when it is enabled;
2. a linear decode output, when the device lists linear tiling for the output format in distinct
   mode;
3. a transfer copy on the decode queue, when the decode family has transfer;
4. the compute filter writing a linear image, when the decode family has no transfer and the
   compute queue and both format queries allow it, but not in a surface mode, whose pictures reach
   the frame buffer with a copy that the filter does not wait for;
5. otherwise a transfer copy on the decode copy family.

## Requirements on the decoder

This section lists what a Vulkan implementation and a producer must provide, read from the code
and its checks.

### Device and queues

- **Extensions** (`VulkanDeviceContext::InitVulkanDecoderDevice`): `VK_KHR_video_queue`,
  `VK_KHR_video_decode_queue`, `VK_KHR_synchronization2`, `VK_KHR_timeline_semaphore`, and the
  decode extension of each codec (`VK_KHR_video_decode_h264`, `_h265`, `_av1`, `_vp9`). On Linux
  also `VK_KHR_external_memory_fd` and `VK_KHR_external_fence_fd`.
- **Features**: `timelineSemaphore` and `synchronization2`. Every context signals a timeline, and
  every submit uses `vkQueueSubmit2`. VP9 needs `videoDecodeVP9`.
- **A video decode queue family.** `CreateContext` fails without a decode queue.
- **Transfer.** A decode family with `VK_QUEUE_TRANSFER_BIT` (or graphics or compute) records its
  copies in the decode command buffer. A decode family without transfer is supported: the copies
  run on the decode copy family, ordered by semaphores, and images that both use are concurrent.
  Writing the surfaces of a context to a file needs one of the two (`InitializeContextMode`
  refuses otherwise).
- **Compute** is optional. It is needed for the post-process filter and for the linear output path
  without transfer.

### Optional extensions the design uses

- **`VK_KHR_video_maintenance1`** (`videoMaintenance1`):
  - inline result-status queries (`VK_VIDEO_SESSION_CREATE_INLINE_QUERIES_BIT_KHR`);
  - profile-independent surfaces (`VK_IMAGE_CREATE_VIDEO_PROFILE_INDEPENDENT_BIT_KHR`), which a
    VA-style producer creates before it knows the profile;
  - without it, the context uses a query pool, and `Explicit` surfaces carry the profile.
- **`VK_KHR_video_maintenance2`** (`videoMaintenance2`): inline parameter sets.
- **`VK_EXT_external_memory_dma_buf`** and **`VK_EXT_image_drm_format_modifier`**: dma-buf import
  and export with a modifier. Without modifier tiling for the video format, OPAQUE_FD is used.

### Capabilities

- **Coded extents.** The session's `maxCodedExtent` is capped at the profile's. A picture outside
  `[minCodedExtent, maxCodedExtent]` is refused at `Configure`.
- **Picture access granularity.** Surfaces and DPB images are aligned to it, and to whole chroma
  samples for 4:2:0 and 4:2:2 (`VUID-VkImageCreateInfo-format-04712`, `-04713`).
- **DPB slots and active references.** The session takes at most the profile's `maxDpbSlots` and
  `maxActiveReferencePictures`. The slot mapper supports up to 17 slots and 16 references.
- **DPB and output.** The decoder takes `DPB_AND_OUTPUT_COINCIDE` when the device reports it, and
  `DPB_AND_OUTPUT_DISTINCT` otherwise or with `--preferDistinctOutput`. In the surface modes,
  distinct output uses the context DPB.
- **Separate reference images.** Without `VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR`,
  every DPB picture of a session is a layer of one image, and the surface modes use the context
  DPB with a copy into each surface.
- **Formats.** `vkGetPhysicalDeviceVideoFormatPropertiesKHR` must list the DPB and output formats
  for the usage the surfaces are created with. A device without coincide output may list nothing
  for decode output and DPB usage together; surfaces then take no DPB usage.
- **Result-status queries** are optional. Without them, completed decodes report success.

### Image usage

- Every surface: `VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR`, `TRANSFER_SRC` and `TRANSFER_DST`,
  plus the consumer usage the producer asks for.
- `VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR` only when a profile decoding into the format has both
  separate reference images and coincide output (`GetSurfaceUsage`). A surface without DPB usage
  is never a DPB slot; `SubmitPicture` refuses a packet that would need one.
- A producer that allocates memory for surfaces itself, for example with a DRM format modifier,
  asks with the usage `GetSurfaceUsage` returns.

### Known implementation differences

`VulkanVideoDriverQuirks` (`common/libs/VkCodecUtils/VulkanVideoDriverQuirks.h`) records driver
behaviour the decoder works around, selected by `VkPhysicalDeviceDriverProperties::driverID`:

- `vp9DecodeRecordAfterPreviousDecode`: a VP9 decode is recorded only after the previous decode of
  the session has completed.
- `h265DecodeSessionAtMaxCodedExtent`: H.265 sessions are created at the profile's largest coded
  extent.

### What a producer must provide

- **The whole reference state for every picture**, by surface id, with the flags and Std values of
  `VvsDpbMapEntry`. A picture the state stops listing loses its slot.
- **Reference names as entry indices**: the H.265 `RefPicSet` lists, the AV1 and VP9 names.
- **Std picture information** with the codec's own values. For AV1 and VP9, a non-zero
  `refresh_frame_flags` whenever the picture is to be set up as a reference.
- **The setup reference information** (`PacketSetup`), and for AV1 and VP9 each picture's coded
  extent.
- **Parameter sets**, inline or registered with the decoder (see
  [Parameter sets](#parameter-sets)).
- **The bitstream** in a host-written buffer with decode source usage, laid out as above, at
  offset 0 except for VP9, zero-padded to the size alignment.
- **A `Configure` call** before the first picture and at every format change, with
  `sequenceUpdate` for a change within a stream. `dpbSlotCount` is the H.264 SPS's
  `max_num_ref_frames` + 1, or zero when the producer does not know.
- **An output surface** for each AV1 picture that applies film grain, in a context with explicit
  surfaces.
- **One decode context per stream** for VP9 and AV1, so that inter frames can reference pictures
  of another size.
- **Waits before reading a surface**: `WaitSurface` on the host, or the waits of
  `GetSurfaceAccess` on the GPU, followed by `SetSurfaceAccess`.
- **Calls into one context from one thread at a time.**

## Glossary

| Term | Meaning |
|---|---|
| VA-API | The Linux per-picture video acceleration interface. The application parses and manages references; the driver decodes one picture into one surface. |
| producer | Whatever builds decode packets: the packet parser, or an external VA-style producer. |
| decode packet | Everything the decode of one picture needs, with references named by surface id and no DPB slots. |
| decode context | The object that owns a video session, its slot mapper, its timeline and its jobs. |
| decode device | The object that owns the surfaces and creates decode contexts. |
| surface | A picture of the decode device, named by a 32-bit id. |
| reference state | Every picture still kept as a reference before the current picture is decoded. |
| slot mapper | The VkVideoDpb component that maps surface ids to Vulkan DPB slots. |
| DPB slot | An index into the session's decoded picture buffer, bound to a picture resource. |
| setup slot | The DPB slot the decoded picture is written into as a reference. |
| context DPB | One array image, a layer per DPB slot, that a context keeps its DPB in when surfaces cannot be DPB pictures. |
| coincide | The DPB picture and the output picture are the same image. |
| gap frame | A frame the H.264 decoding process infers for a gap in `frame_num`; it has no decoded picture. |
| film grain | AV1 synthesized grain applied to the output; the reference picture stays without it. |
| timeline semaphore | A Vulkan semaphore with a 64-bit counter; each job signals a larger value. |
