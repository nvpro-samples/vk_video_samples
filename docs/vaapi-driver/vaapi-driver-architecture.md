# VA-API driver architecture

On Linux, [libva] loads `vulkan_drv_video.so` to run [VA-API] requests on [Vulkan Video].
The application chooses the pictures to decode, encode or process. The driver translates those
requests into [packets][Packet] and jobs. The samples’ libraries manage Vulkan [sessions][Session], images and queues.

For an end-to-end example, follow one picture from decode to encode in
[section 2](#2-how-the-parts-fit-together). For installation and client commands, see the
[user guide](../../vk_video_vaapi/README.md). Hover over linked terms or open the
[glossary](glossary.md) for definitions. Paths start at the repository root.

## 1. What the driver offers

| Entry point | Profiles and formats |
|---|---|
| `VAEntrypointVLD` (decode) | H.264 Constrained Baseline, Main, High, High 10 and High 4:2:2. [HEVC] Main, Main 10 and Main 12 and their [4:2:2] and [4:4:4] profiles. VP9 Profile 0 and Profile 2. AV1 Profile 0. Section 5.1 lists the formats. |
| `VAEntrypointEncSlice` (high-quality tuning) and `VAEntrypointEncSliceLP` (low-latency tuning) | H.264 Constrained Baseline, Main, High, High 10, High 4:2:2 and High 4:4:4 Predictive. HEVC Main, Main 10, Main 4:2:2 10, Main 4:4:4 and Main 4:4:4 10. AV1 Profile 0. Section 5.2 lists the input formats. |
| `VAEntrypointVideoProc` (`VAProfileNone`) | Crop, scale and convert between the YUV formats of the decode and encode profiles, and between those and [RGB] (RGBA, RGBX, BGRA or BGRX). Section 11 covers restrictions. |

A VA configuration pairs a codec [profile] with an [entry point]. The table lists candidates.
The driver checks Vulkan capabilities, usable image formats and available translators before
advertising each combination. For example, a GPU can decode HEVC Main 10 without providing an
encode queue or exportable P010 images. Check `vainfo` on the actual [render node].

## 2. How the parts fit together

![The VA core sends a completed picture record to the Vulkan backend. The backend invokes the appropriate translator and runs the resulting packet or processing job on the samples’ libraries.](figures/architecture.svg)

### 2.1 Who does what

The sample player parses a compressed stream with NvVideoParser. A VA application already parses
the stream and decides display order. The VA driver takes its picture parameters, reference lists
and compressed bytes and builds the same kind of decode packet as the sample parser. Both paths
use the same decoder and [DPB] slot mapper. The driver can therefore reuse the decoder without
starting a player, creating a window or parsing the whole stream again.

| Component | Responsibility | What crosses the boundary |
|---|---|---|
| libva and driver entry points | Load the module and initialize one [VA display]. | The file descriptor for the [DRM] node and a table of driver callbacks. |
| Driver core (`vk_video_vaapi/src/core/`) | Validate VA handles, manage objects and collect the buffers for each picture. | A completed picture record goes to the selected backend at `vaEndPicture`. |
| Vulkan backend (`src/vulkan/` under `vk_video_vaapi/`) | Resolve VA handles through the core’s tables, invoke translators, manage images and arrange waits. | Device surface IDs, image views, wait values and completion signals. |
| Translators (`src/decode/`, `src/encode/` and `src/core/VkVaVideoProc.cpp`) | Recover codec state or validate a processing request without submitting GPU work. | One decode packet, encode packet or processing job goes back to the backend or encode session. |

A [surface] names pixel storage. A packet describes what to do with pictures. The translator
identifies references by surface, and the codec context assigns Vulkan slots for those references.
A VA surface ID, a decode device surface ID and a [DPB slot] number have separate lifetimes. A slot
can be reused while the application still holds the decoded picture for display.

### 2.2 What the driver shares with the samples

The backend relies on four parts of the repository. The VA core holds no Vulkan object. The
Vulkan backend also uses two services of the decoder's own classes:
`VkVideoDecoder::GetBitstreamBuffer` for bitstream buffers, and
`VkVideoDecodeDevice::FindSurface` to hold a surface's image while an encode or a copy uses it.

| Library | Role in the driver |
|---|---|
| `VkVideoDecodeDevice` and decode contexts (`vk_video_decoder/include/vkvideo_parser/VkVideoDecodeDevice.h`, `vk_video_decoder/libs/VkVideoDecoder/`) | Surfaces, their access state and timelines, dma-buf export and import, video sessions, decode submission. |
| `VkVideoEncodeContext` (`vk_video_encoder/include/vkvideo_encoder/VkVideoEncodeContext.h`) | Encode sessions, session parameters, DPB images, rate control, bitstream buffers and feedback. |
| Slot mapper (`vvs_dpb_map.h`, library `vkvideo-dpb`) | DPB slot assignment for decode and encode. |
| `VulkanFilterYuvCompute` and `VulkanDeviceContext` (`common/libs/VkCodecUtils/`) | The processing filter, queue families, dispatch, and the driver quirks table. |

The [decoder interface](../decoder-interface/decoder-interface.md) describes the parser and packet
contract. The [window presentation guide](../window-presentation/window-presentation.md) covers
the GLFW presenter used by sample applications. Presentation stays with the VA client. The VA
module links the static decoder and builds the encode context against the same Vulkan utilities.
The sample encoder’s command-line options, input queue and window are outside this path.

For tests, `vulkan_capture_drv_video.so` replaces the Vulkan backend behind the same core. It
reports fixed capabilities and records client requests without accessing a GPU. Section 14
explains what replay can verify.

### 2.3 One picture from decode to encode

Consider a client transcoding 8-bit H.264 to HEVC Main on one VA display. Both configurations
accept NV12 and the driver can allocate a [surface] with both decode output and encode source usage.

![A decoded NV12 image stays on the GPU. The encode waits for the decode signal. The client separately waits for the compressed result and for permission to reuse the input surface.](figures/transcode.svg)

1. The client opens two [contexts][Context] and allocates an NV12 surface. The decode context
   writes the picture and records a completion value on its [timeline semaphore].
2. Once decode submission returns, the client can pass the same surface to `vaBeginPicture` on
   the encode context. The backend schedules the layout transition and the GPU wait. The pixels
   stay in the original image. No download or second upload is required.
3. The encoder reads the picture and keeps its own [reference pictures][Reference picture]. Its completion
   value tells the driver when the input is free of that encode. The client must still respect
   the decoder’s reference list and any other users before overwriting the surface.
4. The client maps the [coded buffer] to read the HEVC bytes. Waiting on the input surface alone
   does not collect those bytes. Unmap the coded buffer after consuming the segment.

This path also works with a [private surface] when both endpoints accept the same image.
Insert a processing operation when the encoder needs a different size or supported pixel
format. A linear [dma-buf] import requires a copy before each GPU read, even on a cache hit.
An external reader of an exported surface also needs a completion rule of its own (section 8).

## 3. Loading and the device

### 3.1 From vaInitialize to a physical device

libva calls `__vaDriverInit_1_0` or `__vaDriverInit_1_<N>`, where N is the VA-API minor version
of the build headers. The version script (`vk_video_vaapi/src/vkva_driver.map`) limits exports to
those entry points to avoid symbol collisions with libraries already in the client process.

libva passes an open DRM file descriptor to the driver. `VkVaDevice::Get` looks up that node
in the process cache. For a new node, the driver takes the following steps.

1. Creates a Vulkan instance and enables the Khronos validation layer if `VULKAN_VA_VALIDATION=1`.
2. Selects the physical device whose `VkPhysicalDeviceDrmPropertiesEXT` names the primary or
   render node. `VULKAN_VA_DEVICE_UUID` overrides this choice by [UUID]. If it selects a different
   GPU, the driver can warn through libva’s info callback. Buffers allocated on the node may
   then fail to import.
3. Requires `VK_KHR_synchronization2`, `VK_KHR_timeline_semaphore`, `VK_KHR_video_queue`,
   `VK_KHR_video_decode_queue`, `VK_KHR_video_maintenance1` and `VK_KHR_video_maintenance2`.
   It checks for `VK_KHR_external_memory_fd`, `VK_EXT_external_memory_dma_buf` and
   `VK_EXT_image_drm_format_modifier` for sharing, and `VK_KHR_external_semaphore_fd` for
   sync files. These four extensions are optional. It enables the codec extensions, the encode extensions
   (queue, H.264, H.265, AV1, quantization map, intra refresh), `VK_EXT_queue_family_foreign`,
   `VK_EXT_physical_device_drm`, `VK_KHR_external_fence_fd`, `VK_KHR_push_descriptor`,
   `VK_KHR_unified_image_layouts` and `VK_EXT_ycbcr_2plane_444_formats` where the device has
   them. 4:4:4 surfaces need the last one.
4. Chooses queue families: a decode family, an encode family where the GPU has one, and a compute
   family. A GPU whose video families have no transfer capability copies on the family
   `VulkanDeviceContext::GetVideoDecodeCopyQueueFamilyIdx()` chooses.
5. Checks each surface format for export, private allocation and import (section 10).
   It probes the decode, encode and processing configurations against the available layouts.
   The results populate the capability table that `vaQueryConfigProfiles` and the other queries report.

`VkVaDevice::Init` fails, and so does `vaInitialize`, when no Vulkan device drives the node, the
device lacks a required extension or queue, or the probe produces no usable configurations.

### 3.2 One device per DRM node, kept for the process

Displays on the same node share a device. The module is linked with `-z nodelete` so the cache
survives `vaTerminate` and libva’s `dlclose`. The next `vaInitialize` reuses the original
selection and validation settings. If the device reports `VK_ERROR_DEVICE_LOST`, GPU work on
displays sharing that device fails. The next initialization replaces the lost device.

`exit()` destroys a logical device that nothing uses: no display, and no surface, context or coded
buffer that a call on another thread holds past `vaTerminate`. A Vulkan driver can have threads that
still work for a device, for example on its shaders. `vkDestroyDevice` ends that work before `exit()`
destroys the static objects such a thread uses.

`vaTerminate` frees what the driver keeps for the display. A thread that waits in `vaSyncSurface` at
that moment returns as usual. Every other call on the display must have returned before it.

`exit()` runs handlers and the destructors of static objects newest first. A Vulkan driver makes
static objects when it creates a device and when it compiles its first pipeline. The VA driver
registers its handler after each of these calls, and again when the last use of the device ends. Only
the first call of the handler destroys devices. The device of a display that is open at that moment
stays as it is, also when a static object of the program closes the display later.

A `VkDevice` belongs to the process that made it. `vaInitialize` in a forked child fails with
`VA_STATUS_ERROR_OPERATION_FAILED` when the parent made one for the node before the fork, and the
child leaves that device alone when it exits. Fork a child that uses VA before the parent's first
surface or context, or let it start a new program with `exec()`.

### 3.3 Why device creation is deferred

Chromium probes VA before its GPU sandbox starts and initializes it again inside the sandbox.
Reusing the instance avoids reopening render nodes and Vulkan manifests. The sandbox also needs
a single-threaded process when it starts, and `vkCreateDevice` can start driver threads.

`vaInitialize` and configuration queries therefore use only the physical device. The first
`vaCreateSurfaces` or `vaCreateContext` creates the logical `VkDevice`. `VaapiInitThreads`
checks thread counts through these stages. A successful capability query does not guarantee
that logical device creation or a later video session allocation will succeed.

`CreateDevice` creates the device with every decode queue of the decode family (section 9), one
encode queue when the GPU has an encode family, and a compute queue. It also creates the copy
timeline and eight command buffers for the copies on the copy family.

## 4. The VA object model

![The VA objects of one display, the backend state each one carries, the process-wide device, and the format of an object id.](figures/object-model.svg)

Each VA display has a table for each object kind. A handle encodes
`kind (4 bits) | generation (8 bits) | slot + 1 (20 bits)`. Lookup checks kind and generation
and returns a reference that keeps the object alive for the call. The generation wraps after
256 removals of the same slot, so discard destroyed IDs. Neither zero nor `VA_INVALID_ID` is
issued as a handle.

| Object | Created by | Holds | Backend state |
|---|---|---|---|
| `VkVaConfig` | `vaCreateConfig` | Profile, entry point, RT format, the attribute values, the capability entry, the shared-surface completion mode. | None. |
| `VkVaContext` | `vaCreateContext` | The configuration, size, render targets, the open picture record and a mutex for it. | `VulkanContext`: a decode context and translator, an encode session and its timeline, or the processing state. |
| `VkVaSurface` | `vaCreateSurfaces` | [RT format], [FourCC], size and usage hint. | `VulkanSurface`: the decode device surface id, the shared flag and dma-buf descriptor, the linear import, the derived host copy, or the RGB image. |
| `VkVaBuffer` | `vaCreateBuffer`, `vaDeriveImage` | Type, element size and count, the driver's copy of the bytes, or the derived image's host copy. | `CodedBuffer` for `VAEncCodedBufferType`: the encode that writes it and its output. |
| `VkVaImage` | `vaCreateImage`, `vaDeriveImage` | The `VAImage` and its buffer. | None. |

Between `vaBeginPicture` and `vaEndPicture`, the core keeps the target ID and a reference
to each submitted buffer in call order. Some buffers contain pointers to client memory.
`vaRenderPicture` copies the [ROI] regions, AV1 segment map and processing pipeline parameters
so subsequent client edits cannot change the pending picture.

At `vaTerminate` the core releases contexts before coded buffers and surfaces. The process keeps
the device until it exits. These scopes explain why destroying a VA object may leave GPU resources alive.

| Scope | What it owns | When it can be released or reused |
|---|---|---|
| Process and DRM node | Physical device selection, capability probes, logical device and queues | Displays on the node share them. A later initialization replaces a lost device. `exit()` destroys a logical device that nothing uses (section 3.2). |
| VA display | Object tables, capture writer, parked streams and caches for linear imports | Closing the last context closes the import caches. A parked stream can survive that context. |
| Codec context | Video session, reference history, slot assignment and jobs | A new session starts new reference state. A VP9 or AV1 stream may continue in another VA context (section 6.3). |
| Surface and queued work | Image, its layout and access history, and references held by pending work | Destroying a handle removes it from lookup. In-flight work can retain the backing resources. |
| Coded buffer | Link to the submitted picture and the collected output segment | Read the segment while mapped. Synchronize or map each result before discarding the buffer (section 7.2). |

## 5. Capabilities and attributes

### 5.1 Decode

For each profile, sampling and bit depth, the driver checks the Vulkan profile, [RT format] and
surface format. It queries decode output (including transfer and sampled usage) separately from
[DPB] usage. Both must support the format. Devices that store references in a separate image can
therefore qualify even when one image cannot serve both purposes.

| VA profile | Vulkan profile | Own RT format | Other RT formats |
|---|---|---|---|
| `VAProfileH264ConstrainedBaseline`, `Main`, `High` | H.264 `profile_idc` 66, 77, 100 | YUV420 | |
| `VAProfileH264High10` | H.264 `profile_idc` 110 | YUV420_10 | YUV420 |
| `VAProfileH264High422` | H.264 `profile_idc` 122 | YUV422_10 | Every lower one |
| `VAProfileHEVCMain` | H.265 Main | YUV420 | |
| `VAProfileHEVCMain10` | H.265 Main 10, and Main for 8-bit pictures | YUV420_10 | YUV420 |
| `VAProfileHEVCMain12` | H.265 format range extensions | YUV420_12 | YUV420, YUV420_10 |
| `VAProfileHEVCMain422_10`, `Main422_12` | H.265 format range extensions | YUV422_10, YUV422_12 | Every lower one |
| `VAProfileHEVCMain444`, `Main444_10`, `Main444_12` | H.265 format range extensions | YUV444, YUV444_10, YUV444_12 | Every lower one |
| `VAProfileVP9Profile0` | VP9 Profile 0 | YUV420 | |
| `VAProfileVP9Profile2` | VP9 Profile 2 | YUV420_10, YUV420_12 | |
| `VAProfileAV1Profile0` | AV1 Main | YUV420, YUV420_10 | |

A lower format has no more chroma samples and no more bits than the profile’s own format. Streams
of these profiles can use any of them. The driver offers such a profile only if the device decodes
the profile’s own format. The configuration then also lists the lower formats that the device
decodes, with the size range common to all of them. The surface must match the stream: an 8-bit
picture in a Main 10 stream needs NV12, even when the profile also allows P010.

**H.264 profiles in libva.** The libva 2.17 headers do not name High 10, High 4:2:2 and High 4:4:4
Predictive. The driver uses their numbers (`src/core/VkVaVideoFormat.h`) and builds with any
supported version.

**Interlaced streams.** Some devices decode H.264 High 10 and High 4:2:2 in progressive sequences
only. VA-API has no attribute for that, so the configuration succeeds. `vaEndPicture` then refuses
each picture of an interlaced sequence with `VA_STATUS_ERROR_UNIMPLEMENTED`.

A decode configuration reports `VAConfigAttribRTFormat`,
`VAConfigAttribDecSliceMode`, `VAConfigAttribDecProcessing` and the maximum picture size.
Section 8.3 describes the optional completion attribute for shared targets.

### 5.2 Encode

The driver checks `VAEntrypointEncSlice` (high quality) and `VAEntrypointEncSliceLP` (low
latency) separately. They can expose different quality levels. For each input format, the
backend checks for an encode queue and tests the chosen image with encode source usage
in addition to its decode and transfer uses. A [private surface] can qualify. Query each
encode profile and entry point even if decode supports the same format. For example, a
device that decodes P010 may offer only NV12 for encoding.

| Encode profile | RT formats of the input |
|---|---|
| H.264 Constrained Baseline, Main or High | YUV420 |
| H.264 High 10 | YUV420_10 |
| H.264 High 4:2:2 | YUV422, YUV422_10 |
| H.264 High 4:4:4 Predictive | YUV444 |
| HEVC Main | YUV420 |
| HEVC Main 10 | YUV420_10 |
| HEVC Main 4:2:2 10 | YUV422, YUV422_10 |
| HEVC Main 4:4:4 | YUV444 |
| HEVC Main 4:4:4 10 | YUV444, YUV444_10 |
| AV1 Profile 0 | YUV420, YUV420_10 |

A profile with two formats is offered when the device encodes either one.

`VkVaEncodeProfileCaps` combines the probes for a configuration. The driver reports supported
rate control, [packed headers], prediction directions, reference and slice limits, quality levels
and codec tools. For H.264 and H.265 it advertises per-layer rate control when both the codec and
rate controller support at least two layers, capped at four. AV1 uses one temporal layer.

There is one exception. On NVIDIA device `10de:2e12` with driver `580.196.07` or `580.196.11`,
HEVC encodes of more than 8 bits per sample produce incorrect pixels. On those builds
`VkVaSupportsEncode` withholds encode for HEVC Main 10, Main 4:2:2 10 and Main 4:4:4 10 and for
H.264 High 10 and High 4:2:2. Decode, AV1 encode and the other encode profiles keep their usual
capability checks.

Quantization delta maps allow [ROI] or per-block [QP] control. [Rolling intra refresh] lets a
decoder recover over multiple pictures. Each option depends on the corresponding capability
across the probes for that configuration. Query the attributes before choosing a mode.

### 5.3 Processing, images and surfaces

**Pixel layouts.** The decoder and the encoder use images of two planes, luma and then interleaved
chroma. For 4:2:0 these are the pixels of [NV12], [P010] and [P012]. Clients use other layouts for
4:2:2 and 4:4:4: packed pixels (such as YUY2, Y210 and Y410) or three planes (such as 422H and 444P).
The [FourCC] of a surface names the layout the client expects. Its memory keeps the two planes, and
`vaGetImage` and `vaPutImage` rearrange the samples on the host (`src/core/VkVaPixelLayout.cpp`).
An image of another sampling, bit depth or color model is converted on the GPU (section 10.5).
The [user guide](../../vk_video_vaapi/README.md) lists the layouts of each sampling and bit depth.

`vaQueryImageFormats` lists every layout of the formats that the configurations use. For 8-bit
4:2:0 that includes [I420] and YV12. It adds the RGB formats where processing is offered. The list
belongs to the device and names no surface format. FFmpeg and mpv read it as the formats that every
surface can be uploaded from and downloaded to, so the driver converts between all of them.

`vaCreateSurfaces` also takes the layout of an image that no surface has, such as I420. The surface
then gets the default layout of that sampling and bit depth (NV12 here), and the copies convert.
FFmpeg’s `hwupload` filter needs this, because it asks for surfaces in the format of its input
frames. The driver refuses such a request with `VA_STATUS_ERROR_INVALID_IMAGE_FORMAT` when the
client brings its own memory.

Video processing ([VPP]) requires a compute queue, push descriptors and storage image support for
the R8, RG8, R16, RG16 and RGBA8 formats. Its configuration lists every YUV format of the decode and
encode configurations for which the device makes an image with storage access to both planes. BGRA
and BGRX need storage support for B8G8R8A8 and reads and writes without a format.

`vaQuerySurfaceAttributes` lists the profile’s pixel formats and size limits. Its memory
types depend on the render target format selected by `vaCreateConfig`. Query each format
separately. `VA` means the driver can allocate the surface. `DRM_PRIME` allows a linear
input to processing or encode. `DRM_PRIME_2` allows image import with a supported layout.
The driver lists the external buffer descriptor only when an import is possible. A surface that the
driver exported can come back with either type for every configuration (section 10.3). RGB
surfaces use driver allocation. Test export separately as described in section 10.

The vendor string includes the module version, device name and Vulkan driver properties. Clients
that switch behaviour on known vendor strings (FFmpeg's driver quirks, for example) apply none to it.

## 6. Decode

![The path of one decoded picture, from vaBeginPicture to the completion rule of vaEndPicture.](figures/decode-flow.svg)

### 6.1 One picture

1. `vaBeginPicture` opens the context's picture record with its target surface.
2. `vaRenderPicture` adds each buffer to the record. The core holds the context's mutex for both calls
   and for `vaEndPicture`, so a context has one picture at a time.
3. `vaEndPicture` writes the picture to the capture when one is open and calls the backend.
4. On the first picture, `StartDecode` creates a decode context or resumes a parked VP9 or AV1
   stream (section 6.3). This happens before translation so the translator sees the stream’s history.
5. The translator builds the decode packet, [Std] parameter sets, reference state and [bitstream].
6. The backend resolves VA IDs to decode device surface IDs and checks the size, sampling and bit depth.
   A missing reference becomes a non-existing entry. AV1 and VP9 reject a missing picture if the
   current frame actually names it. Linear imports cannot serve as decode surfaces. With AV1
   film grain the picture writes two surfaces, and the client may begin it on either one
   (section 6.2).
7. The decoder configures the [session] on first use, a sequence change or a picture that exceeds
   its capacity. It limits slots to the device maximum and the codec’s needs. H.264 uses
   `num_ref_frames + 1`, HEVC uses `STD_VIDEO_H265_MAX_DPB_SIZE`, and VP9 and AV1 use nine.
8. The backend copies the compressed bytes into a decoder bitstream buffer and pads with zeros
   to meet the device’s size alignment.
9. `SubmitPicture` assigns slots, records the commands and submits the decode (section 9).
10. The completion mode of the shared surfaces the picture writes determines whether
    `vaEndPicture` waits (section 8).

### 6.2 What the translators derive

`VK_KHR_video_maintenance2` lets the driver send parameter sets inline with each picture.
The translators use parameter set ID 0 and prepend a three-byte start code to each H.264
and H.265 slice. They reconstruct the following information from headers and previous pictures.

| Codec | What the translator supplies |
|---|---|
| H.264 | Default reference counts, [IDR] fields, field selection, non-existing references, [POCs][POC] after [MMCO] 5 and the long-term reference index from reference marking. |
| H.265 | Short-term reference sets ordered by POC and long-term order inferred from slice headers or, when possible, the initial reference list. |
| VP9 | Raw quantizer, loop filter and segmentation values from the uncompressed frame header. |
| AV1 | Reference order hints and sign bias, maximum frame dimensions, the tile sizes and positions, and distinct reconstruction (`current_frame`) and film-grain display (`current_display_picture`) IDs. |

For AV1 and VP9, the translator uses `refresh_frame_flags = 0xFF` to establish a setup slot.
The slot mapper determines which references survive.

**AV1 film grain.** The decode writes the reconstruction to `current_frame`, which later
pictures reference, and the picture with grain to `current_display_picture`. The client may
begin the picture on either surface. Another target is refused with
`VA_STATUS_ERROR_INVALID_SURFACE`.

**AV1 tiles.** With uniform spacing the translator derives every tile size from the frame
size. With nonuniform spacing VA carries at most 63 sizes for up to 64 columns or rows. The
translator takes every size but the last from VA’s arrays and gives the last tile the
superblocks that remain. It refuses the picture with `VA_STATUS_ERROR_INVALID_PARAMETER` when
a dimension has more than 64 tiles or more tiles than superblocks, when a tile leaves no
superblock for the tiles after it, or when the superres denominator is outside 9 to 16.

**H.264 initial quantizers.** `pic_init_qp_minus26` and `pic_init_qs_minus26` arrive in two forms
when the samples have more than 8 bits. Some clients copy the values of the PPS. FFmpeg adds
`6 * (bit depth - 8)` to both, and `va.h` does not say which is right. A PPS codes
`pic_init_qp_minus26` from `-26 - 6 * (bit depth - 8)` to 25. A value above 25 therefore includes
the offset, and a value below -26 does not. Between these limits the numbers do not tell. The
translator then takes the offset out of both when `pic_init_qs_minus26` is positive
(`SetInitialQps`): encoders code values close to 0 there, which FFmpeg raises by 12 at 10 bits.

The slot mapper (`vvs_dpb_map.h`) assigns the DPB slots from the reference state. The same packet
format is what the samples' own parser produces, so the trace tools compare the two producers line by
line ([section 14](#14-capture-and-replay)).

### 6.3 Streams across contexts

FFmpeg can recreate a VA context when VP9 changes size. The first picture after the change
can still reference earlier frames. A Vulkan session cannot use another session’s DPB, so the
backend retains up to two VP9 or AV1 streams after context destruction. This includes the
translator, decoder, reference history and session. The next context of the same profile adopts
the newest one unless the first picture is a VP9 key frame or a shown AV1 key frame.

The decoder reserves a session extent of at least 4096×2304 for these codecs, bounded by the
device limit and increased for a larger initial stream. A frame exceeding the session requires
reconfiguration. A new session cannot reuse the previous session’s references.

Continuation matches the profile and the first picture, without a stream identifier. Starting
a context releases other parked streams of that profile. An application that interleaves
independent streams restarts each at a key frame.

Some devices keep the references in an image of the decode context instead of the surfaces.
That image has the size of the picture that configured the session, which can be smaller than
the session’s extent. The decoder does not enlarge it for a later, larger frame that still
fits the session.

### 6.4 Errors

`vaSyncSurface` returns `VA_STATUS_ERROR_DECODING_ERROR` when the decode's result-status query reports
an error, or has no result 10 milliseconds after the decode’s completion. `vaQuerySurfaceError` then
reports one entry that covers the whole picture, because Vulkan reports a status per picture, not per
macroblock.

## 7. Encode

![An encode session turns the input picture into a packet and delivers the compressed bytes through a coded buffer.](figures/encode-flow.svg)

### 7.1 The session

When the client specifies a size, `vaCreateContext` reserves an encode session with one
[DPB] slot and one active reference. This lets the client fall back early if the device rejects
the size or has no free session (`VA_STATUS_ERROR_MAX_NUM_EXCEEDED`). The reservation also
exposes quantization map and intra refresh support. The first picture’s parameter sets determine
the final session size and reference capacity.

### 7.2 One picture

1. `vaBeginPicture` selects the input surface. `vaRenderPicture` stores the buffers and copies ROI
   regions and AV1 segment maps. The backend checks that the surface can be an encode input and has
   the sampling and bit depth of the configuration. Another surface is refused with
   `VA_STATUS_ERROR_INVALID_SURFACE`.
2. At `vaEndPicture` the backend gets the input surface's image and its access state. A linear import
   is first copied into the surface's own image (section 10.4).
3. The translator combines [packed headers] with structured VA parameters. It updates the
   reference history using H.264 sliding window and MMCO, HEVC reference picture sets or AV1
   reference frame updates. The packet carries the reconstructed state and final reference lists.
4. The translator maps [CQP], [CBR] or [VBR] rate control, [HRD] settings, temporal layers, ROI,
   per-block QP, rolling intra refresh and AV1 segmentation as applicable. Packet validation
   checks codec and Vulkan constraints. A range error returns `VA_STATUS_ERROR_INVALID_PARAMETER`.
5. The encode context maps the reference state to DPB slots with the slot mapper's encode entry,
   creates session parameters per parameter-set identity and quality level, records the encode with
   its rate-control commands and its feedback query, and submits it on the encode queue. The encode
   waits on the GPU for the input surface's last write and every read since, and signals the context's
   encode timeline. An input image smaller than the picture (the coded size less its right and bottom
   cropping) is refused with `VA_STATUS_ERROR_INVALID_PARAMETER`. The bitstream buffer holds 3.5
   times the raw picture for H.264 and 2.5 times for H.265 and AV1 (`MaxPictureBytes`), because at
   the lowest QPs noise codes into more bytes than the raw picture has. For 3840x2160 in 8-bit 4:2:0
   these are 45 MB and 32 MB. A context has one for each picture in flight, at most eight.
6. The backend records the encode as the surface's last write, so a later decode, upload or
   `vaSyncSurface` of that surface waits for it.
7. `vaSyncBuffer` waits for feedback and returns a status. `vaMapBuffer` also waits if necessary
   and returns one `VACodedBufferSegment`. It contains prefix units, the coded picture, optional
   filler and suffix units. `vaUnmapBuffer` ends access to that segment.

The driver uses `vkGetEncodedVideoSessionParametersKHR` for the implementation’s parameter sets
so the stream reflects any changes the implementation made to the client’s [SPS], [PPS] or
sequence header. An HEVC stream names the profile of the VA configuration, also where the client’s
parameter sets name another one. GStreamer’s `vah265enc`, for example, names Main for 10-bit
samples. A range extensions stream also names its profile in nine flags of the SPS
and the video parameter set, for which the [Std] structures have no members. The encode context sets
the flags of the format where the implementation left all nine 0 (`WithRangeExtensionsFlags`).
FFmpeg’s hardware decoders need them to recognize the profile.

**Input reuse and output collection are separate.** The input timeline tells the driver when the
encoder has stopped reading the image. Feedback also carries the encoded bytes. Reusing a coded
buffer waits for its previous result and drops it. A coded buffer destroyed before its result is
mapped or synchronized leaves that result with the encode context until the context is released.

**H.264 reference lists.** Vulkan takes one pair of reference lists for a picture. With packed
slice headers, the translator builds the pair from the slice header, list modifications
included. Without them it sends the initial reference lists. Every active entry of `RefPicList0` and `RefPicList1`
that a slice’s parameters name must then be the [reference picture] the initial list holds at
that position, in every slice. A picture that asks for another order is refused with
`VA_STATUS_ERROR_INVALID_PARAMETER`.

### 7.3 Device-specific encode limits

The translators keep to what the device reports and the implementation limits in section 13.

- H.265 coding blocks are offered from 16x16 up (`VAConfigAttribEncHEVCBlockSizes`). An SPS with
  block sizes the implementation does not list is coded with listed ones.
- NVIDIA devices code H.264 4:4:4 pictures with CAVLC. The translator clears the client’s
  `entropy_coding_mode_flag` for them (`VkVaH264CodesCabac`), and the stream’s [PPS] says so.
- NVIDIA devices code one interpolation filter for an AV1 block. A sequence header with
  `enable_dual_filter` makes a decoder read two, and Vulkan has no capability for this tool. The
  translator clears the flag on every device, and `VAConfigAttribEncAV1` does not report the tool.
- Pictures with separate color planes are refused.
- The driver omits `VAConfigAttribMaxFrameSize` because the probes cannot guarantee a hard
  per-picture byte limit.
- H.265 scaling lists, PCM, dependent slice segments and weighted prediction are refused and reported
  as unsupported in `VAConfigAttribEncHEVCFeatures`.

## 8. Synchronization and completion

![When vaEndPicture returns for each kind of surface and completion mode, and how the reader waits for the decode.](figures/sync-modes.svg)

### 8.1 Surface access tracking

A [surface] carries its current [image layout], the completion signal for the last write and the
reads since then. A reader waits for the last writer. A writer also waits for outstanding
readers. A layout change counts as a write even if it leaves every pixel unchanged. This is
why the backend records an encode as a write to its input surface.

| Work | Signal | What it orders |
|---|---|---|
| Decode | Decode context timeline | The reconstructed picture and any separate output, plus reads of reference pictures. |
| Encode | Encode context timeline | The input’s transition and use by the encoder. A separate feedback query describes the output bytes. |
| Image transfer | Device copy timeline | Uploads, downloads, derived image copies, linear imports and transfers to or from processing images. |
| Processing | Processing context timeline | Compute work between input and output transfers. The call waits for the result. |

The backend takes a snapshot of the layout and waits, submits work, then records the new access.
Each access to the record is locked, but the three steps are not one atomic operation. A client
that uses one surface from two contexts at the same time orders those uses itself. A queue lock
orders host calls to that queue. The timeline values order work across queues.

### 8.2 When vaEndPicture returns

**Submission and completion are different events.** For an ordinary, unexported decode target,
`vaEndPicture` normally returns after submission. A following encode can wait on the GPU.
Use `vaSyncSurface` to wait on the host and check the status before external access.

A surface becomes shared on import or export. The completion mode in section 8.3 applies to
subsequent decodes into a [shared surface]. If the picture was submitted before the first export,
call `vaSyncSurface` before `vaExportSurfaceHandle`. Exporting a handle does not wait for that
picture. The consumer must also finish using the buffer before the producer overwrites it.

Completion covers every shared surface a picture writes. With AV1 film grain the decode writes
the reconstruction and a separate display surface. If either one is shared, the mode applies to
the picture. One decode signal completes both surfaces, so one wait serves both, and a fence
goes to the dma-buf of each shared one.

A host wait in `vaEndPicture` lasts at most ten seconds, and its result is the status of
`vaEndPicture`: `VA_STATUS_ERROR_TIMEDOUT` after a timeout, `VA_STATUS_ERROR_DECODING_ERROR`
for a decode that reports an error, and `VA_STATUS_ERROR_OPERATION_FAILED` after a device loss.

An encode normally returns after submission. Once eight pictures are in flight, a new
submission can wait for the oldest. Reusing a coded buffer can also wait for its previous
result. `vaSyncBuffer` reports that the result arrived. `vaMapBuffer` also reports the status
of the encode itself (`VA_STATUS_ERROR_ENCODING_ERROR`), so check it after a successful
`vaSyncBuffer` too.

libva documents `vaEndPicture` as non-blocking
([va.h](https://github.com/intel/libva/blob/2.20.0/va/va.h)). Two paths of this driver wait in
that call. A decode into a shared surface waits on the host by default, for readers that do not
synchronize, and video processing waits for its result (section 11).

### 8.3 The private configuration attributes

`vk_video_vaapi/include/va_vulkan.h` defines two experimental [configuration attribute] types. The
high bytes `0x76 0x76` spell `vv` in ASCII. The low bytes distinguish decode and encode. These
numbers go in `VAConfigAttrib.type`. The bits below go in `VAConfigAttrib.value`. The `VAConfigID`
returned by `vaCreateConfig` is a separate handle.

| Type defined in the driver | Where the driver offers it | How Chromium uses it |
|---|---|---|
| `0x76760001` · `VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC` | Decode on `VAEntrypointVLD` | [Patch 0001](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8#file-0001-vaapi-decode-sync-patch-L548) queries the mask when requesting a nondefault mode and passes one supported bit to `vaCreateConfig`. |
| `0x76760002` · `VKVA_CONFIG_ATTRIB_ENCODE_SYNC` | Encode on `VAEntrypointEncSlice` and `VAEntrypointEncSliceLP` | [Patch 0003](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8#file-0003-vaapi-async-encode-patch-L904) queries the mask to decide whether a worker may collect results. Chromium omits this attribute at creation. |

The patches copy the numbers into `VaapiWrapper`. Chromium calls [libva], which dispatches
`vaGetConfigAttributes` to the active driver. Query for the exact [profile] and [entry point].
Check the return status first, then reject `VA_ATTRIB_NOT_SUPPORTED` before testing any bits. On a
failed query or a missing bit, Chromium omits the attribute and keeps its ordinary path.

**C++ clients.** Both numbers lie outside the range of libva’s `VAConfigAttribType` enum. C++ gives
no meaning to converting such a number to the enum or to loading a field that holds it as the
enum, and Clang’s `-fsanitize=enum` stops on either. The driver copies these fields as bytes
and compares them as 32-bit integers (`src/core/VkVaEnumBits.h`). A C++ client does the same: it
writes `VAConfigAttrib::type` with `memcpy` from a `uint32_t` and never reads it back as the enum.

For example, a decode query returning `0x07` offers all three modes. To put the wait on a
worker, pass `0x02` for type `0x76760001`. The driver rejects zero, multiple bits such as `0x07`,
or an unsupported bit with `VA_STATUS_ERROR_INVALID_VALUE`. Omitting the attribute selects
`END_PICTURE` on this driver.

| Mode and bit | When `vaEndPicture` returns for a shared target | Reader’s responsibility |
|---|---|---|
| `END_PICTURE` · `0x01` | After the host waits for the decode. | Read after a successful return. |
| `CLIENT` · `0x02` | After submission. | Wait with `vaSyncSurface` and check its status before reading. A worker can do this. |
| `DMABUF_FENCE` · `0x04` | After attaching a write fence or waiting on the host. | Wait for the dma-buf’s fences implicitly or export them with `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` and wait explicitly. |

With `VKVA_SHARED_SURFACE_SYNC=ON`, a decode profile offers `END_PICTURE` and `CLIENT`
if it can write an imported or exported image. A linear input buffer cannot serve as
a decode target. A profile with only private targets returns `VA_ATTRIB_NOT_SUPPORTED`
and rejects explicit mode requests. The driver adds
`DMABUF_FENCE` if the device can export a binary semaphore as a sync file and the kernel is
Linux 6.0 or newer. For such a decode the backend submits a wait on the decode timeline that
signals a binary semaphore. It exports that signal as a sync file and attaches it as a write
[fence] with `DMA_BUF_IOCTL_IMPORT_SYNC_FILE` to the dma-buf of every shared surface the picture
writes. If it cannot fence every one of them, `vaEndPicture` waits on the host for the decode.

`VULKAN_VA_ASYNC` overrides the modes. `0` forces a host wait on every decode. `1` removes the
host waits: an `END_PICTURE` decode returns after the submit, and a `DMABUF_FENCE` decode whose
fence cannot be attached fails with `VA_STATUS_ERROR_OPERATION_FAILED` instead of waiting.
Leave it unset for normal operation.

### 8.4 Waiting for encode results

For type `0x76760002`, bit `0x01` means `VKVA_ENCODE_SYNC_ANY_THREAD`. A worker may call
`vaSyncSurface` on the input, or `vaSyncBuffer`, `vaMapBuffer` and `vaUnmapBuffer` on the
[coded buffer], outside the application’s VA lock. Keep these objects alive until the
worker finishes. The guarantee covers those calls only. The driver accepts any subset
of the offered bits at creation without changing how it handles the encode.

Feedback collection and submission share the encode context’s mutex. A worker waiting for
feedback can delay the next submission on that context. A `vaSyncBuffer` call can wait for the
lock even with a zero timeout. With a finite timeout, each earlier picture can consume the full
interval.

The build switches `VKVA_SHARED_SURFACE_SYNC` and `VKVA_ENCODE_SYNC` are independent and both
default to `ON`. Turning off the former removes the choice of decode mode. Turning off the latter
hides the encode capability. `vaGetConfigAttributes` reports what is available.
`vaQueryConfigAttributes` reports what the client supplied at creation. For the patched browser, a
successful `client-sync` request appears as `0x02`. The encode attribute stays absent even if its
worker runs.

### 8.5 Chromium and these attributes

Chromium’s zero-copy presentation path requires an exportable decode [surface] and a
compositor that can import its [dma-buf]. A private image cannot supply this handle.
Chromium can reuse the exported image for many pictures. The default `END_PICTURE`
mode waits in `vaEndPicture` so the browser can read each finished picture without
another wait. This behavior requires neither attribute.

The experimental [Chromium patch set](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8) targets
[Chromium main at 41b98ffe](https://chromium.googlesource.com/chromium/src/+/41b98ffe295673b676ccec15e1b36a52aa04c588/). Both media features default to off.
Apply 0001 through 0003 in order. The sandbox patch is independent. The browser checks the
bits the driver reports for the profile and entry point before it selects a mode.

- [Patch 0001](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8#file-0001-vaapi-decode-sync-patch-L556) skips the private query for `end-picture`. For `client-sync`, a worker calls `vaSyncSurface` before Chromium releases the frame to its reader. For `dmabuf-fence`, the [frame converter](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8#file-0001-vaapi-decode-sync-patch-L310) exports the fence from the first dma-buf and passes it to the GPU or waits on the host. It checks the requested mode, even if negotiation fell back to the default. Export failure or a timed-out host wait can let a frame through without a verified dependency. Keep this mode experimental until the reader waits successfully or rejects the frame.
- [Patch 0002](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8#file-0002-vaapi-encode-test-features-patch-L143) passes feature settings to the encode test programs. It adds no driver interface.
- [Patch 0003](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8#file-0003-vaapi-async-encode-patch-L971) probes the encode capability during initialization even when `VaapiEncodeAsyncResults` is off. [The worker path](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8#file-0003-vaapi-async-encode-patch-L287) needs both the feature and the bit. It waits on the input, then maps and unmaps the coded buffer. Otherwise Chromium collects each result after submission. A codec that needs feedback before the next picture still allows only one submitted frame at a time.
- [Patch 0004](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8#file-0004-linux-vaapi-gpu-sandbox-patch-L93) separately changes GPU process permissions. On a Linux VA-API build its gate checks for an active or secondary NVIDIA GPU, accelerated decode or encode enabled, and `VaapiOnNvidiaGPUs`. Neither private attribute controls this policy. See “GPU sandbox” in the [user guide](../../vk_video_vaapi/README.md).

A reader that imports the exported dma-buf through another API, such as [GBM], must accept the
exported [DRM format modifier] for that [FourCC].

## 9. Decode queue load balancing

![Two decode contexts with balancing off, both on queue 0, and with balancing on, each spreading its pictures over both queues and chaining them with a timeline semaphore.](figures/queue-balancing.svg)

The device requests every queue in the selected decode [queue family]. Each decode context
starts at queue 0 and rotates across those queues. Each submission waits on the GPU for the
previous picture in the same context through a [timeline semaphore]. This preserves order.
The VA driver enables the same mechanism as the decoder sample’s `--enableHwLoadBalancing`.

On NVIDIA GPUs each decode queue is one decode engine, and a queue index names the same engine
in every process. Keeping every stream on queue 0 leaves the other engines idle. Rotating the
submissions lets independent streams overlap. It does not remove the dependencies within one
stream. `VULKAN_VA_HW_LOAD_BALANCING=0` selects queue 0 for all pictures. A single-queue device
behaves the same in either mode.

The table shows combined frames per second for two FFmpeg processes on an NVIDIA RTX 5000 Ada
Generation Laptop GPU with two decode queues. The test used `-hwaccel vaapi`, a fixed graphics
clock and 1,080 frames per 2160p stream. Each number is the median of three runs. The numbers
describe this device and workload.

| Stream | Off | On |
|---|---|---|
| H.264, 63 Mbit/s | 166 | 274 |
| H.264, 16 Mbit/s | 196 | 321 |
| HEVC, 33 Mbit/s | 365 | 532 |

One process decodes the three streams at 160 to 161, 192 and 348 frames per second, the same
in both modes. NVDEC through CUDA reaches 313, 367 and 609 frames per second on the same
two-process workload. These numbers describe decode throughput only.

## 10. Surfaces

![YUV allocation, export and import paths. A linear import can reuse both a buffer and an image but still requires a copy.](figures/surface-modes.svg)

| Surface path | Who owns the storage? | Where are pixels copied? |
|---|---|---|
| Driver-allocated YUV | The decode device | The encoder can read the same image if the format and usage match. |
| Exported YUV | The driver allocates it and the reader holds a dma-buf descriptor. | Export shares storage. The reader must respect completion. |
| `DRM_PRIME_2` import | An external producer supplies the image layout. | No copy. The backend imports the image with its modifier and plane layouts, and the first read shows the producer’s picture. |
| Exported surface that comes back | The driver allocated it, and the client passes the dma-buf descriptor back. | No copy. The new surface is the exported image. |
| Linear `DRM_PRIME` import | An external producer supplies the buffer. | The backend copies the buffer into a video image before every GPU read. |
| RGB | The processing backend | Processing uses the RGB image directly. Host access still requires a copy. |

### 10.1 Allocation

The decode device allocates a profile-independent [YUV] image (`VK_KHR_video_maintenance1`).
The client can request it before the stream profile is known. Its usage includes decode output,
sampling and transfers in both directions. The driver adds DPB usage for surface-backed
references and encode source usage for compatible configurations.

- The driver creates the YUV image on demand, at first use or export.
- The extent is the requested size rounded up to 16 and to the device's picture access granularity. A
  client may ask for the visible size (1080 rows) of a stream whose coded size is larger (1088 rows).
- The extent of a 4:2:2 or 4:4:4 surface is also a multiple of `encodeInputPictureGranularity` of every
  encoder that takes its format, for example 32x32. An encoder that reads whole blocks then finds the
  last ones inside the image. A 4:2:0 surface is not rounded to these blocks, because exports, derived
  images and imports share its layout with the client.
- The image is exclusive to the decode family, or concurrent over the decode family, the encode family
  (for encode inputs) and the copy family when that is a separate family. No queue family ownership
  transfer is needed.
- `VkVaDevice::ProbeSurfaces` checks each sampling and bit depth separately. For NV12, P010 and
  P012 it prefers a [DRM format modifier] that supports the image’s usage, including decode output
  and DPB where needed, and allows [dma-buf] export. On NVIDIA it prefers a block height of
  two [GOBs][GOB] (`0x0300000000606011`) to match the reference pictures.
- If no exportable layout qualifies, the driver checks optimal tiling with the same
  usage and no external memory handle. A successful check allows a [private surface].
  Modifier zero means `DRM_FORMAT_MOD_LINEAR`, a real layout distinct from private storage.
- 4:2:2 and 4:4:4 surfaces are always private. Their two planes are not the packed or three-plane
  pixels that other APIs expect behind the surface’s FourCC (section 5.3).
- An explicit `VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT` requires an exportable image.
  A `VASurfaceAttribDRMFormatModifiers` list must contain the selected modifier.
  If either requirement cannot be met, `vaCreateSurfaces` refuses the request.
- The backend allocates RGB surfaces (RGBA, RGBX, BGRA and BGRX) immediately in VA memory.
  They support processing and image copies only.

### 10.2 Export

A [private surface] returns `VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE` on export.
For exportable images, `vaExportSurfaceHandle` supports `VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2`.
The descriptor contains one [dma-buf] object, its size and modifier. Choose exactly one of these flags.

- `VA_EXPORT_SURFACE_COMPOSED_LAYERS` returns one layer with both planes (NV12, P010 or P012).
- `VA_EXPORT_SURFACE_SEPARATE_LAYERS` returns a layer per plane: R8 or R16 for the luma plane, and
  GR88 or GR1616 for the chroma plane, or RG88 or RG1616 for some clients (below).

**The name of the chroma plane.** `drm_fourcc.h` calls a texel with Cb in its low bits and Cr in its
high ones GR88 or GR1616. Some importers look the name up there, such as libplacebo. Clients that draw
with OpenGL pass it on to EGL, whose implementations list the texel under different names
(`eglQueryDmaBufFormatsEXT`): Mesa’s as GR88 and GR1616, NVIDIA’s as RG88 and RG1616. An export does
not say who will import it, so the driver goes by what the process shows
(`src/core/VkVaEglFormats.h`).

| The export | The name |
|---|---|
| On a thread whose current EGL display lists its formats, as in mpv and Kodi | RG88 or RG1616 if the display lists that one and not the one of `drm_fourcc.h`. Otherwise GR88 or GR1616. |
| On any other thread, with NVIDIA’s own Vulkan driver. Firefox exports on a decoder thread and passes the name to EGL later. | RG88 or RG1616 |
| The same in a process that has the shared library of libplacebo loaded, such as FFmpeg with its `libplacebo` filter | GR88 or GR1616 |
| On any other thread, with any other Vulkan driver | GR88 or GR1616 |

The driver loads neither library itself. A program that links libplacebo statically and exports without
a current EGL display gets RG88 or RG1616 from NVIDIA’s driver.

Close the returned descriptor after use. From the export on, the surface is shared (section 8.2). With the
shared-surface attribute enabled, the driver keeps a duplicate for attaching write fences. The driver
also remembers the image behind each dma-buf that it exports, for a client that passes the buffer
back (section 10.3).

A Vulkan client that imports the two planes one by one, such as FFmpeg’s `libplacebo` filter and
mpv’s Vulkan renderer, shows wrong chroma on an NVIDIA driver without the fix of
[issue 261](https://github.com/nvpro-samples/vk_video_samples/issues/261). The descriptor is right:
it gives the offset of the chroma plane from the start of the dma-buf.

A modifier must work for both the Vulkan producer and the client that imports it. Check the
exact [FourCC], modifier and usage at the consumer. A Vulkan format query alone does not show
that another API imports the pair.

### 10.3 Import with a DRM format modifier

Import and export have separate capability checks. Use `vaQuerySurfaceAttributes` with the
desired configuration and [RT format] to check which memory types the driver accepts.
An unsupported import fails before the driver takes a file descriptor.

`vaCreateSurfaces` with `VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2` takes an array of
`VADRMPRIMESurfaceDescriptor`, one for each surface of the call
([va_drmcommon.h](https://github.com/intel/libva/blob/2.20.0/va/va_drmcommon.h)). Each surface
imports the dma-buf of its own descriptor, with its modifier and plane layouts, through
`VkVideoDecodeDevice::ImportSurface`. The client retains its file descriptors.

The driver checks each descriptor (`VkVaDescribeImport` in `src/core/VkVaDmaBuf.cpp`). A
descriptor it does not take fails the call with `VA_STATUS_ERROR_INVALID_PARAMETER`, and the
surfaces the call already made are destroyed. A descriptor has:

- the surface’s FourCC and at least the requested size, in an even width and height if another
  exporter made the buffer;
- one dma-buf with a valid file descriptor, as one object or as an object for each plane with the
  same modifier;
- one layer with both planes (NV12, P010 or P012), or two layers of one plane each (R8 and
  GR88 or RG88, or R16 and GR1616 or RG1616). These are the two arrangements
  `vaExportSurfaceHandle` writes;
- for every plane, a nonzero pitch and an offset inside the size that the descriptor gives for the
  dma-buf. A size of zero means that the client does not know it, and is not checked.

This shared surface can be an encode input only if the device imports that modifier with
encode usage.

**The first read shows the producer’s picture.** A new Vulkan image starts in the undefined
[image layout], and a transition from that layout may discard what the memory holds. The
backend instead takes the image from its exporter (`AcquireImportedImage`). It records a queue
family ownership transfer from the foreign queue family, or the external one without
`VK_EXT_queue_family_foreign`, that keeps the image in the general layout. Every later
transition starts from that state, keeps the picture and waits for the transfer on the GPU.

The driver does not wait for the implicit [fences][Fence] of an imported dma-buf. The producer
finishes its write before a VA call reads the surface.

FFmpeg’s DRM-to-VA mapping can take this path for an input with a known modifier.

**An exported surface can come back.** The driver remembers the dma-bufs that it exported on a render
node in this process (`VkVaExports`), by the `st_dev`, `st_ino` and `st_size` of each buffer. It
remembers the latest export of every surface, and the exported buffer under every imported surface, for
as long as the surface exists. Of the buffers without a surface it remembers the latest 1,024, because
nothing tells the driver when a client closes its last descriptor. Before Linux 5.3 all dma-bufs share
one inode, and the driver remembers none.

A surface that a client creates over a remembered buffer is the exported image: the driver imports it
with the size, modifier and plane layouts of the export. The client can describe the buffer with
`DRM_PRIME_2`, or with the `DRM_PRIME` descriptor of section 10.4, which has no field for the
modifier. The new surface can be a decode or processing target. The FourCC, offsets and pitches must
be those of the export, and so must the modifier if the descriptor names one. Otherwise the call fails
with `VA_STATUS_ERROR_INVALID_PARAMETER`.

Chromium depends on this. When an H.264 stream changes its profile and keeps its size, Chromium
creates a new configuration and context, keeps its frames, and imports the dma-buf of each frame as a
surface of the new configuration. It uses `DRM_PRIME` with a driver that it does not know.

### 10.4 Linear import

The linear import path needs a [dma-buf] that Vulkan can import as a transfer source
buffer, with the pixels of NV12, P010 or P012. It can feed encode or [VPP] even when the device
cannot export a video image.
`VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME` with `VASurfaceAttribExternalBuffers` describes a buffer with
no modifier. The driver takes the buffer as linear, unless it exported the buffer itself
(section 10.3). Chromium sends this descriptor to a driver it does not know, for example for the
input frames of its VA encoder. NVIDIA's linear images take no video usage, so the driver uses a separate image.

- The buffer is imported as a Vulkan buffer. Both planes must lie inside it, in rows of whole texels,
  at offsets that are multiples of 4. A tiled descriptor is refused.
- Before every GPU read (an encode, a processing input, `vaGetImage`), the buffer is copied into the
  surface's own video image on the copy family. The rows and columns beyond the picture are filled
  from its last row and column, because an encoder reads whole blocks.
- The producer writes the linear buffer and finishes before the driver reads it. The driver does
  not wait for the dma-buf’s implicit fences. The surface can feed an encode, processing or
  `vaGetImage`. Decode, processing output, export, `vaPutImage` and `vaDeriveImage` are
  unavailable for this import.

A client such as Chromium's VA encoder imports a buffer as a new surface for every frame and destroys
the surface after the encode, while its producer cycles through a set of buffers. Two caches keep the
cost down (`vk_video_vaapi/src/core/VkVaLruCache.h`).

- **The import cache** (`VULKAN_VA_IMPORT_CACHE`, 8 entries by default) keeps a destroyed import's
  buffer and imported memory, keyed by the dma-buf's identity (the `st_dev` and `st_ino` of its inode)
  and the layout the client describes. The next import of the same buffer in the same layout takes
  them back with no memory import. An entry keeps its dma-buf alive.
- **The image pool** (`VULKAN_VA_IMAGE_POOL`, 4 entries by default) keeps a destroyed import's own
  video image, keyed by format, extent, usage, export handle types, modifier and sharing.
  This separates a private image from an exportable image with a linear modifier. The next
  linear import of that shape takes it, whichever buffer it imports. The decode device keeps the image's access state, so
  the next surface waits on the GPU for the work of the one before.

Both caches evict the least recently used entries. Each holds up to 256 entries and accepts
`0` to disable caching. Closing the last context on the display releases the cached resources.
The driver still copies the contents of the linear buffer before every GPU read.

**What the caches save.** Measured on an NVIDIA RTX 5000 Ada Generation Laptop GPU with
Chromium’s `video_encode_accelerator_perf_tests`, H.264 at 1080p. The test rotates through 60
buffers. They miss the default import cache, and 299 of 300 frames reuse an image from the
pool. The mean `vaDestroySurfaces` time falls from 361 to 187 microseconds and `vaEndPicture`
from 519 to 188 microseconds. With an import cache large enough for the rotation, an import
that hits takes 2.5 microseconds.

Throughput depends on how much work the client overlaps. With four encodes outstanding and
the results collected on a worker thread, H.264 goes from 437.6 to 437.9 frames per second and
AV1 from 287.9 to 327.0. These are medians of three interleaved runs with the caches off and
on.

### 10.5 Host access with vaGetImage, vaPutImage and vaDeriveImage

`vaGetImage` and `vaPutImage` copy between the surface and the image's buffer through a host-visible
staging buffer on the copy family. Readbacks prefer host-cached memory. The backend keeps up to eight
staging buffers of each direction between copies. `vaPutImage` does not scale. The image can have any
format that `vaQueryImageFormats` lists.

| Image | What the calls do |
|---|---|
| The surface's sampling and bit depth, in any layout | The host rearranges the samples (section 5.3). Their values stay. |
| RGB, with an RGB surface | The host exchanges red and blue where the two formats differ. |
| Any other format | The filter of section 11 converts on the GPU (`ConvertImage`). Between RGB and YUV it uses the [BT.601] matrix and limited-range YUV. Without a processing configuration that lists both formats, the call returns `VA_STATUS_ERROR_INVALID_IMAGE_FORMAT`. |

A YUV rectangle must start on a whole chroma sample of the surface and of the image: on even
coordinates for 4:2:0 and in an even column for 4:2:2. A YUV image goes into an RGB surface at (0, 0)
only. Elsewhere the call returns `VA_STATUS_ERROR_UNIMPLEMENTED`.

A readback waits on the host. An upload completes on the GPU. For a shared surface, `vaPutImage` waits
before returning. A conversion waits on the host in both directions. It uses up to two images of the
surface's size, which the backend keeps until the display's last context is destroyed.

An upload, a conversion or a processing output that reaches the surface's right or bottom edge also fills
the padding beyond that edge, up to the end of the picture's last block. The padding repeats the
picture's last column and row. An encoder reads it with the picture's last blocks.

For a driver-allocated 4:2:0 surface, `vaDeriveImage` exposes a host copy with two planes and
256-byte aligned rows. A map compares the surface’s content version with the copy’s version
and downloads newer pixels. Unmap compares the bytes with a snapshot and uploads changed data.
A repeated upload and encode loop can therefore avoid reading the surface back.

`vaCreateImage` gives a 4:2:0 image with two planes the same pitches and offsets as a derived image
of that size (`LayoutImage`). GStreamer 1.22.2 maps derived images and reads them with the layout of a
created one.

Imported, 4:2:2, 4:4:4 and RGB surfaces cannot be derived. Use `vaCreateImage` and `vaGetImage` for readback.
Use `vaPutImage` for uploads only where the surface accepts writes. `VULKAN_VA_DERIVE=0` makes
`vaDeriveImage` return `VA_STATUS_ERROR_OPERATION_FAILED` to exercise the fallback.

A decode, a processing output, `vaPutImage` and a derived image’s own write-back advance the
surface’s content version, so the next map of a derived image downloads the new picture. The
driver does not see a write another API makes through an exported dma-buf. After such a write,
read the surface with `vaGetImage` and a separately created image.

`vaGetImage` and `vaPutImage` refuse a derived image as their image argument
(`VA_STATUS_ERROR_INVALID_IMAGE`), for any surface.

## 11. Video processing

The client supplies one `VAProcPipelineParameterBuffer`. It identifies the input surface,
source and output rectangles, color standards and ranges. The output rectangle must start at
(0, 0). Another origin is refused with `VA_STATUS_ERROR_INVALID_PARAMETER`. The backend runs
`VulkanFilterYuvCompute` on the compute queue and waits before returning from `vaEndPicture`.
The filter uses `FLAG_INPUT_SCALE` to crop and scale the source and to change its chroma sampling.
It places each chroma sample at the center of the luma samples it covers, in the input and the output.
A change of bit depth keeps what the sample values mean. Limited-range codes scale by a power of two:
luma 235 at 8 bits is 940 at 10 bits. In full range, the largest code of one depth becomes the largest
code of the other: 255 is 1023. The output has the code nearest to the exact result. The GPU rounds
8-bit samples itself. It can take the next code when the exact result is almost halfway between two.

A player that cannot show a 4:2:2 or 4:4:4 surface converts it here, and may learn that a format is
refused only when the first picture arrives. The configuration therefore takes every YUV format that a
decode can produce.

The filter needs storage images. A YUV input is copied to an intermediate image, and a YUV
result is copied back on the copy queue. RGB surfaces already support storage access. This
means a YUV-to-YUV job waits on the CPU three times under the processing lock. It waits
for the full input copy even for a crop, then for compute, then for the output copy. Other
processing jobs and image conversions (section 10.5) on this display must wait their turn.

The driver does not fill the background. It does not read `output_background_color`, and the
pixels of the output surface outside the output rectangle are not written. Use an output rectangle
that covers the surface when the rest of the surface matters. Beyond the surface’s right and bottom
edges, an output that reaches them fills the padding (section 10.5). An odd width is rounded
up to an even one in 4:2:0 and 4:2:2, and an odd height in 4:2:0, because neighboring luma samples
share a chroma sample there.

`vaQueryVideoProcPipelineCaps` points the color standard lists at the driver’s own arrays,
whatever the caller put there, and leaves the pixel format members as the caller set them.
`vaQuerySurfaceAttributes` lists the formats.

| Request | Processing rules |
|---|---|
| YUV to YUV | Any two formats the configuration lists. Start the source rectangle on a chroma sample: an even column for 4:2:0 and 4:2:2, and an even row for 4:2:0. Keep the same matrix and range. |
| YUV to RGB or RGB to YUV | [BT.601], [BT.709] or BT.2020. RGB is full range. YUV defaults to limited range. |
| Unspecified matrix | A YUV copy inherits the matrix from the other side when available. Otherwise the default is BT.601. |
| Unsupported | RGB to RGB, filters, rotation, mirroring, blending, fields, references and additional outputs. `vaQueryVideoProcFilters` returns an empty list. |

## 12. Threading

The core locks each display’s object tables for lookup. Each context has a separate mutex for
`vaBeginPicture`, `vaRenderPicture` and `vaEndPicture`. Different contexts can prepare pictures
in parallel. The lock covers each call, so the application must keep a picture’s calls together.

| Shared resource | Serialization |
|---|---|
| Queue | Submit calls on a given Vulkan queue are serialized. GPU ordering between queues uses explicit waits. |
| Copies and dma-buf fences | Copies share one lock and fence operations share another. Processing and RGB copies run one at a time. |
| Encode | Each coded buffer has its own lock. The encode context coordinates feedback and submission (section 8.4). |
| Import cache and image pool | Each has its own lock. Evicted resources are released after unlocking. |

**Client coordination.** The client orders conflicting uses of one surface across contexts
(section 8.1). It also keeps `vaDestroySurfaces` apart from a `vaEndPicture` that runs in
another thread on the same display. Destruction removes the surface from the reference history
of every context, and the driver does not hold a translating context’s lock for it.

## 13. GPU and vendor support

The driver probes capabilities before applying implementation-specific limits. The table lists
the behaviors the code accounts for. Check the installed driver and device before applying an
entry to another GPU or driver version.

Mesa’s ANV driver enables its video queues with the `ANV_DEBUG` options `video-decode` and
`video-encode` (Mesa 25.2). See the [user guide](../../vk_video_vaapi/README.md) for a
process-local setup and capability check.

| Implementation | Observable behavior | What the code does |
|---|---|---|
| NVIDIA | Each decode queue is one decode engine, and a queue index names the same engine in every process. | Decode contexts spread their pictures over every decode queue (section 9). |
| NVIDIA | Linear images take no video usage. | A linear import is copied into an optimal image before each GPU read (section 10.4). |
| NVIDIA | Video images without a modifier use the block-linear layout with a block height of two GOBs; references must share the target's layout. | That modifier is preferred for every surface (section 10.1). |
| NVIDIA | The GL and Vulkan drivers do not wait for a dma-buf's implicit fences. | `END_PICTURE` is the default completion of shared surfaces (section 8.3). |
| NVIDIA | `vkCreateDevice` starts driver threads. | The `VkDevice` is created at the first surface or context (section 3.3). |
| NVIDIA | An encode session past the device's limit is refused with `VK_ERROR_TOO_MANY_OBJECTS`. | `vaCreateContext` returns `VA_STATUS_ERROR_MAX_NUM_EXCEEDED`. |
| NVIDIA | H.264 4:4:4 pictures are coded with CAVLC. | The encode translator clears `entropy_coding_mode_flag` for them (section 7.3). |
| NVIDIA | AV1 blocks are coded with one interpolation filter, also when the sequence header sets `enable_dual_filter`. | The encode translator clears that flag (section 7.3). |
| Mesa ANV and RADV | The video queue families have no transfer capability. | Copies run on the family `VulkanDeviceContext` chooses, and surfaces are shared with it. |
| Mesa ANV | A VP9 decode writes per-session state on the host while it is recorded (versions before 26.3.0). | A VP9 decode is recorded after the previous decode of the session completes (`VulkanVideoDriverQuirks::vp9DecodeRecordAfterPreviousDecode`). |
| Mesa ANV | H.265 decode sessions created at the picture size can hang the GPU on some streams. | H.265 sessions are created at the largest coded extent of the profile (`h265DecodeSessionAtMaxCodedExtent`). |
| Mesa ANV | H.265 encodes of several slice segments per picture can hang the GPU. | One slice segment per picture (`VkVaH265MaxSliceSegments`). |
| Mesa ANV | H.264 encode is reported for 10-bit samples, which the encoder does not code (versions before 25.3.0). | H.264 High 10 encode is not offered there (`VkVaEncodeProbeHolds`). |
| Mesa ANV | An AV1 intra-only frame's reference names are read even though they are unused. | Every name of an intra-only frame points at a reference frame that holds a picture. |
| Mesa RADV | The encoder replaces the H.265 coding and transform block sizes with its own and codes deeper transform trees than the SPS says. | The SPS gets the depth those block sizes allow (`VkVaH265MinTransformDepth`); the stream carries the implementation's parameter sets. |
| Mesa RADV | Encode DPB images cannot be read back. | The encode DPB is created without transfer source usage (`encodeDpbNotReadable`). |

The quirks keyed by Vulkan driver id and version are in
`common/libs/VkCodecUtils/VulkanVideoDriverQuirks.h`. The encode limits keyed by driver id and
version are in `vk_video_vaapi/src/encode/VkVaEncodeCaps.cpp`.
`vk_video_vaapi/tests/caps/devices/` holds recorded probes of two GPUs and the VA capabilities each
must produce.

## 14. Capture and replay

Set `VULKAN_VA_CAPTURE_DIR` to an existing writable directory. The core writes one
`vkva-<pid>-<n>.vkvatrace` per display. It records configurations, surface and context
descriptions, picture parameters and buffers, and coded-buffer allocation metadata. Captures
can contain compressed input and client data. Treat them like the original media.

The capture backend additionally records plane hashes for `vaPutImage` uploads. These identify
frames in the original source file. The trace contains neither a copy of the raw frames nor the
resulting encoded stream. A live Vulkan trace lacks those upload records.

| Question | Tool or test | What it can establish |
|---|---|---|
| What did the client submit? | `vkva-trace-dump` | The sequence of VA objects and picture buffers in one trace. |
| Did the two decode paths agree? | `vkva-references-replay`, `vkva-packet-trace <capture> --translate` and the parser’s packet trace | Compare references, slot assignments or translated picture fields without a GPU. |
| Did the encode translator preserve the requested syntax? | `vkva-encode-replay` and `vkva-decode-lists` | Inspect headers, packet state and lists without encoding pixels. |
| Does encoded output decode correctly? | `vkva-encode-device`, the original source and an independent decoder | Re-encode uploaded frames on a GPU and examine the resulting stream. |
| Do external consumers see the finished picture? | GPU tests and `vkva-implicit-sync-probe` | Exercise real transfers, shared-buffer waits and readers on the target stack. |

Device-free tests exercise the core, probes, translators and cache policy. They cannot verify
an actual image layout, queue dependency or driver’s behavior. See the [user guide](../../vk_video_vaapi/README.md)
for capture, replay and test commands.

## 15. Limitations

- There is no VP8, MPEG-2, VC-1 or JPEG, no VP9 encode, and no 4:2:2 or 4:4:4 for VP9 and AV1. There
  is no 12-bit encode, no 4:0:0 encode, and no HEVC profile with 16-bit samples.
- 4:2:2 and 4:4:4 surfaces are private. They cannot be exported, imported or derived (sections 5.3
  and 10.1). Video processing converts them to a format that can (section 11).
- A device can refuse interlaced H.264 High 10 and High 4:2:2 streams (section 5.1).
- H.264 High 4:4:4 Predictive is encode only. VA-API’s picture parameters cannot signal its lossless
  macroblocks (`qpprime_y_zero_transform_bypass_flag`), and its scaling matrices have no 8x8 lists
  for Cb and Cr. A decode could return wrong pixels without an error.
- HEVC decode refuses separate color planes, extended precision processing and aligned CABAC bypass
  with `VA_STATUS_ERROR_UNIMPLEMENTED`, and different luma and chroma bit depths with
  `VA_STATUS_ERROR_INVALID_PARAMETER`.
- AV1 decode refuses monochrome and large-scale tiles with `VA_STATUS_ERROR_UNIMPLEMENTED`.
- H.264 slice groups (arbitrary slice order and flexible macroblock ordering) are refused with
  `VA_STATUS_ERROR_UNIMPLEMENTED`.
- Surfaces are exported only as `DRM_PRIME_2` with one object. Each `DRM_PRIME_2` import takes
  the planes of one dma-buf (section 10.3).
- A buffer that another process exported counts as linear if it comes in with `DRM_PRIME`, whose
  descriptor has no field for the modifier. Use `DRM_PRIME_2` for it (sections 10.3 and 10.4).
- The driver does not wait for the implicit fences of an imported dma-buf. The producer finishes
  its write before a VA call reads the surface (sections 10.3 and 10.4).
- A derived image does not show a write another API makes through an exported dma-buf.
  `vaGetImage` and `vaPutImage` refuse a derived image (section 10.5).
- A decode error covers the whole picture in `vaQuerySurfaceError`.
- `vaPutSurface`, subpictures, `vaLockSurface`, `vaAcquireBufferHandle`, multi-frame contexts,
  `vaCopy`, `vaQueryProcessingRate` and `vaCreateBuffer2` return `VA_STATUS_ERROR_UNIMPLEMENTED`.
- The only display attribute is `VADisplayPCIID`, the PCI vendor and device ids of the GPU. No display
  attribute can be set.
- Video processing has no filters, rotation, mirroring, blending or deinterlacing. The output
  rectangle starts at (0, 0), and the driver does not fill the background outside it.
  `vaQueryVideoProcPipelineCaps` returns the driver’s own color standard arrays (section 11).
- Encode does not report `VAConfigAttribMaxFrameSize`, interlaced encode, H.265 scaling lists, PCM,
  dependent slice segments or weighted prediction, or AV1 dual interpolation filters.
- An H.264 encode without packed slice headers takes only the initial reference lists
  (section 7.2).
- A coded buffer destroyed before its result is collected leaves the result with the encode
  context. `vaSyncBuffer` and `vaMapBuffer` of one encode context share a lock with its
  submissions (sections 7.2 and 8.4).
- A VP9 or AV1 stream continues in a new context by profile and first picture, without a stream
  identifier. A context’s reference image keeps the size of the picture that configured the
  session (section 6.3).
- The client orders the uses of one surface from several contexts, and keeps
  `vaDestroySurfaces` apart from a `vaEndPicture` in another thread (sections 8.1 and 12).
- A VA client that reads a shared surface's dma-buf with no synchronization needs `END_PICTURE`
  completion, which costs the decoding thread a wait per picture.

## 16. Configuration reference

| Variable | Effect |
|---|---|
| `VULKAN_VA_LOG` | `error` (default), `warning`, `info` or `debug`. Messages go to libva's callbacks. |
| `VULKAN_VA_CAPTURE_DIR` | Writes one capture per display into an existing writable directory. |
| `VULKAN_VA_DEVICE_UUID` | The Vulkan device to use, as a dashed UUID. |
| `VULKAN_VA_VALIDATION` | `1` enables the Khronos validation layer. |
| `VULKAN_VA_ASYNC` | Unset uses each configuration’s mode. `0` forces a host wait on every decode. `1` removes the host waits, and a fence that cannot be attached then fails `vaEndPicture` (section 8.3). |
| `VULKAN_VA_HW_LOAD_BALANCING` | Default round robin. `0` puts every decode context on queue 0. |
| `VULKAN_VA_IMPORT_CACHE` | Import cache entries (default 8, range 0 to 256). |
| `VULKAN_VA_IMAGE_POOL` | Image pool entries (default 4, range 0 to 256). |
| `VULKAN_VA_DERIVE` | `0` refuses `vaDeriveImage`. |

| CMake option | Default | Effect |
|---|---|---|
| `BUILD_VAAPI_DRIVER` | `OFF` | Builds `vk_video_vaapi/` on Linux and defines `VA_API_SUPPORT=1` for the whole build. |
| `BUILD_DECODER` | `ON` | Provides the static decoder required by the Vulkan driver. |
| `BUILD_TESTS` | `ON` | Provides the capture driver, tools and tests. |
| `BUILD_FUZZERS` | `OFF` | Adds the encoder fuzz targets with a suitable Clang build. |
| `VAAPI_INCLUDE_DIR` | empty | The directory that holds `va/va.h`; auto-detection checks pkg-config and the system include path. |
| `VKVA_SHARED_SURFACE_SYNC` | `ON` | The shared-surface completion attribute. |
| `VKVA_ENCODE_SYNC` | `ON` | The encode-sync attribute. |
| `VKVA_EXPERIMENTAL_OPAQUE_FD` | `OFF` | An experiment: `vaExportSurfaceHandle` can hand a surface’s image to a Vulkan client on the same device and driver (`include/va_vulkan_opaque_fd.h`). |
| `VKVA_TEST_RENDER_NODE` | `auto` | The render node of the rolling intra refresh test. `auto` takes the first one that encodes with it. |
| `VKVA_DRIVER_ONLY` | `OFF` | Builds the driver, its tools and its tests only. Distribution packages use it. |
| `VKVA_DRIVER_INSTALL_DIR`, `VKVA_TOOLS_INSTALL_DIR` | libva’s `driverdir`, `<bindir>` | Where `cmake --install` puts the drivers and the tools. |

<!-- Glossary links generated by make_html.py -->

[4:2:2]: glossary.md#422 "Two neighboring brightness samples in a row share one pair of color samples."
[4:4:4]: glossary.md#444 "Every brightness sample has its own pair of color samples."
[Bitstream]: glossary.md#bitstream "The compressed bytes for a video sequence. Decoding consumes them and encoding produces them."
[BT.601]: glossary.md#bt601 "An ITU video standard associated with standard definition. Its matrix for converting between RGB and luma and chroma differs from BT.709."
[BT.709]: glossary.md#bt709 "An ITU video standard for high definition. Its matrix gives a different weight to each RGB channel than BT.601."
[CBR]: glossary.md#cbr "Constant bit rate. The encoder aims to spend bits at a steady rate over time."
[Coded buffer]: glossary.md#coded-buffer "The VA buffer that receives compressed output. Map it to read the encoded bytes."
[Configuration attribute]: glossary.md#configuration-attribute "A VA type and value pair. A driver can report a set of capabilities on query and accept a specific choice when the client creates a configuration."
[Context]: glossary.md#context "The VA object that keeps the state of one decode, encode or processing pipeline across pictures."
[CQP]: glossary.md#cqp "Constant quantization parameter. The client chooses quantization settings and the resulting bit rate varies."
[dma-buf]: glossary.md#dma-buf "A Linux buffer shared by file descriptor. Different drivers can access the same memory if they agree on layout and synchronization."
[DPB]: glossary.md#dpb "Decoded picture buffer. The codec keeps reconstructed pictures here so later pictures can refer to them."
[DPB slot]: glossary.md#dpb-slot "A numbered place in a video session for a reference picture. A slot can be reassigned independently of the picture’s VA handle."
[DRM]: glossary.md#drm "Direct Rendering Manager. The Linux graphics subsystem that exposes GPU device nodes and buffer sharing."
[DRM format modifier]: glossary.md#drm-format-modifier "A number describing how pixels are laid out in memory, such as a particular tiling or compression scheme."
[Entry point]: glossary.md#entry-point "The operation a VA configuration performs with its profile: decoding, encoding or video processing."
[Fence]: glossary.md#fence "A signal that GPU work has finished. An external reader must wait for the signal before using the result."
[FourCC]: glossary.md#fourcc "A four-character code that identifies a pixel format, such as NV12. The modifier describes its memory layout."
[GBM]: glossary.md#gbm "Generic Buffer Management. A Linux interface used to allocate or import images for display and rendering."
[GOB]: glossary.md#gob "Group of bytes. The unit NVIDIA's block-linear layout arranges pixels in. A block is a power-of-two number of GOBs high."
[HEVC]: glossary.md#hevc "High Efficiency Video Coding, also called H.265."
[HRD]: glossary.md#hrd "Hypothetical reference decoder. Its buffer model describes how quickly coded data arrives and is consumed."
[I420]: glossary.md#i420 "An 8-bit 4:2:0 format with three planes, one each for Y, U and V. NV12 interleaves the two chroma planes."
[IDR]: glossary.md#idr "Instantaneous decoding refresh. This picture starts a new reference history for H.264 or H.265."
[Image layout]: glossary.md#image-layout "The state of a Vulkan image that says which kind of access it is ready for, such as decode output or encode input. A transition changes it and must be ordered with other accesses. A transition from the undefined layout may discard the contents."
[libva]: glossary.md#libva "The Linux library that exposes VA-API to applications and loads the selected driver."
[MMCO]: glossary.md#mmco "Memory management control operation. An H.264 command that updates which pictures the decoder keeps as references."
[NV12]: glossary.md#nv12 "An 8-bit 4:2:0 format with a plane of brightness samples followed by a plane of interleaved U and V samples."
[P010]: glossary.md#p010 "A 10-bit 4:2:0 format with the same plane order as NV12. Each sample occupies the upper ten bits of a 16-bit word."
[P012]: glossary.md#p012 "A 12-bit 4:2:0 format with the same plane order as NV12. Each sample occupies the upper twelve bits of a 16-bit word."
[Packed headers]: glossary.md#packed-headers "Codec headers supplied by the VA client as bitstream bytes alongside the structured encode parameters."
[Packet]: glossary.md#packet "The description of one picture for the codec library. It carries codec parameters, references and information about the bitstream."
[POC]: glossary.md#poc "Picture order count. A value that determines display order, which can differ from decoding order."
[PPS]: glossary.md#pps "Picture parameter set. H.264 and H.265 settings shared by the slices of a picture."
[Private surface]: glossary.md#private-surface "A GPU image the driver allocates for VA operations without an external memory handle. VA clients can use it on the device or copy pixels to and from host memory. It cannot be exported as a dma-buf."
[Profile]: glossary.md#profile "A named set of coding tools and limits within a codec, such as HEVC Main 10."
[QP]: glossary.md#qp "Quantization parameter. Higher values generally reduce both the number of bits and the amount of detail retained."
[Queue family]: glossary.md#queue-family "A group of Vulkan queues with the same capabilities, such as decoding video or copying images."
[Reference picture]: glossary.md#reference-picture "A reconstructed picture the codec keeps to predict parts of later pictures."
[Render node]: glossary.md#render-node "A Linux device file such as /dev/dri/renderD128 that lets an application submit work to a GPU."
[RGB]: glossary.md#rgb "A representation of color using red, green and blue components. RGBA adds alpha and RGBX reserves the last component."
[ROI]: glossary.md#roi "Region of interest. The client can request different quantization in a selected rectangle of the picture."
[Rolling intra refresh]: glossary.md#rolling-intra-refresh "The encoder codes a different region of each picture without reference to earlier pictures. After one cycle the whole frame is refreshed, and a decoder recovers without a key frame."
[RT format]: glossary.md#rt-format "Render target format. A VA category describing sampling and bit depth, distinct from the precise pixel layout."
[Session]: glossary.md#session "A Vulkan object holding the codec state and limits for a sequence, including its maximum dimensions and reference slots."
[Shared surface]: glossary.md#shared-surface "A surface imported from or exported to a dma-buf. External access requires agreement about when each reader and writer finishes."
[SPS]: glossary.md#sps "Sequence parameter set. H.264 and H.265 settings that apply across pictures, such as dimensions and coding tools."
[Std]: glossary.md#std "The Vulkan Video standard codec structures used to pass codec-specific parameters to the driver."
[Surface]: glossary.md#surface "A VA handle for one uncompressed picture. The underlying pixels may be in driver memory or in an imported buffer."
[Timeline semaphore]: glossary.md#timeline-semaphore "A Vulkan synchronization object with an increasing counter. A queue can wait for a specific value without blocking the CPU."
[UUID]: glossary.md#uuid "Universally unique identifier. Here it selects a physical Vulkan device independently of its Linux device number."
[VA display]: glossary.md#va-display "The libva connection through which a client creates configurations, contexts, surfaces and buffers. It can operate without a window."
[VA-API]: glossary.md#va-api "Video Acceleration API. Applications use it to request hardware video decoding, encoding and processing."
[VBR]: glossary.md#vbr "Variable bit rate. The encoder can spend more bits on complex pictures while targeting an average rate."
[VPP]: glossary.md#vpp "Video post-processing. This driver uses a compute shader to crop, scale or convert a picture."
[Vulkan Video]: glossary.md#vulkan-video "The Vulkan extensions for submitting video decode and encode work to GPU queues."
[YUV]: glossary.md#yuv "Here this means digital Y′CbCr video, with one luma component and two color-difference components."
