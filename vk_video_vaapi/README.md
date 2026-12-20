# vk_video_vaapi: a VA-API driver on Vulkan Video

`vulkan_drv_video.so` is a VA-API driver (libva driver name `vulkan`) built on the samples' Vulkan
Video libraries. libva loads it; it builds against the libva headers and does not link libva.

| Part | Where | What it does |
|---|---|---|
| Driver core | `src/core/` | Every VA entry point libva requires, the object tables (configs, contexts, surfaces, buffers, images) and the picture records between `vaBeginPicture` and `vaEndPicture`. Device work goes to a backend (`VkVaBackend.h`). |
| Capture format | `src/trace/` | The record of what a VA client sends: configurations, surfaces, contexts and every picture's buffers, byte for byte (`VkVaTrace.h`). |
| Vulkan backend | `src/vulkan/` | `vulkan_drv_video.so`: the device of the display's DRM node, created once per process (`VkVaDevice.h`); the VA configurations from its Vulkan queries (`VkVaCapabilityModel.h`); VA surfaces as surfaces of the decoder's decode device, exportable as dma-bufs; each VA decode context a decode context of the decoder library (`VkVaVulkanBackend.cpp`). |
| Translators | `src/decode/` | Per context, a VA picture as a decode packet (`VkVaDecode.h`): the Std parameter sets and picture information (inline), the bytes the decode reads and the sequence's format, for H.264, H.265, AV1 and VP9. VP9's raw quantizer, loop filter and segmentation values come from the frame's uncompressed header, which VA sends with the slice data. |
| Reference state | `src/decode/` | Per context and codec, a picture's VA reference lists as the decode packet's reference entries (`VvsDpbMapEntry`: a surface or none, flags, frame_idx and POCs), its RefPicSet lists or reference names, and its setup reference information and coded size (`VkVaReferences.h`). H.264, H.265, AV1 and VP9. The slot mapper (`vvs_dpb_map.h`) assigns the slots. |
| Capture driver | `tests/capture/` | `vulkan_capture_drv_video.so`: the core with a fixed capability table and no device. It decodes and encodes nothing and records VA clients for the device-free tests. |
| Encode | `src/encode/`, `tests/encode/` | The encode configurations a device's Vulkan encode probes give (`VkVaEncodeCaps.h`): RT formats, picture sizes and the encode attributes of each VA (profile, entry point). |

## Building

```bash
cmake -B build -DBUILD_VAAPI_DRIVER=ON -DBUILD_DECODER=ON [-DVAAPI_INCLUDE_DIR=<directory holding va/va.h>]
ninja -C build vulkan_drv_video vulkan_capture_drv_video vkva-trace-dump vkva-trace-test vkva-references-test vkva-references-replay
```

`vulkan_drv_video.so` links the decoder library statically and needs `BUILD_DECODER`; without it
only the capture driver is built. It is linked `-z nodelete`: libva closes the driver at
`vaTerminate`, and the device stays for the next `vaInitialize` of the process.

`BUILD_VAAPI_DRIVER` (off by default, Linux only) is the one switch for VA-API code: it adds this
directory and defines `VA_API_SUPPORT=1` for the whole build. Every source and header here, and any
VA-API code in the shared libraries, is under `#if VA_API_SUPPORT`, so a build without the option
compiles none of it.

Without `VAAPI_INCLUDE_DIR` the headers come from pkg-config's `libva`. The drivers land in
`build/vk_video_vaapi/drivers/`. Only `__vaDriverInit_1_0` and `__vaDriverInit_1_<N>` are exported
(`src/vkva_driver.map`), N being the VA-API minor of the headers: libva opens drivers `RTLD_GLOBAL`,
so any other exported symbol could interpose on the application's.

## Environment

| Variable | Effect |
|---|---|
| `VULKAN_VA_LOG` | `error` (default), `warning`, `info` or `debug`. Messages go to libva's callbacks, never to stdout. |
| `VULKAN_VA_CAPTURE_DIR` | Writes one capture per display into this directory: `vkva-<pid>-<n>.vkvatrace`. |
| `VULKAN_VA_ASYNC` | Unset: a decode into a shared surface (imported from a dma-buf, or exported with `vaExportSurfaceHandle`) completes as its configuration chooses (below; by default before `vaEndPicture` returns); a decode into any other surface returns after its submit, and the client's `vaSyncSurface`, `vaGetImage` or encode waits for it. `0`: every decode completes before `vaEndPicture` returns. `1`: none does. |
| `VULKAN_VA_IMPORT_CACHE` | The entries of the import cache, 8 by default, at most 256; `0` turns it off. A client such as Chromium's VA encoder imports its input frame's linear dma-buf (`DRM_PRIME`, `VASurfaceAttribExternalBuffers`) as a new surface every frame and destroys it after the encode: the cache keeps a destroyed surface's buffer and imported memory, keyed by the dma-buf's identity (its inode) and layout, and the next import of the same buffer takes them back with no memory import. Its entries keep their dma-bufs alive. |
| `VULKAN_VA_IMAGE_POOL` | The entries of the image pool, 4 by default, at most 256; `0` turns it off. The pool keeps a destroyed linear import's own image (the optimal image the driver copies the buffer into, since NVIDIA's linear images take no video usage), keyed by its format, extent, usage and sharing, and the next linear import of that shape takes it, whichever buffer it imports, with no image allocation. The content is still copied from the buffer before every GPU read. Both caches are open only while the display has a context. |
| `VULKAN_VA_HW_LOAD_BALANCING` | Unset or `1`: the device has every decode queue of its decode family, and each decode context submits its pictures round robin over them, each picture waiting on the GPU for the previous one through a timeline semaphore (as the decoder sample's `--enableHwLoadBalancing`). On NVIDIA GPUs each decode queue is one decode engine, and a queue index names the same engine in every process, so contexts that all used the first queue would share one engine; spread, two 2160p streams in two processes decode 1.46 to 1.66 times as fast together on an RTX 5000 Ada Laptop GPU (two engines). One stream gains nothing: each picture waits for the one before. `0`: every context submits to the first queue. |
| `VULKAN_VA_DEVICE_UUID` | The Vulkan device to use, as a dashed UUID, whatever DRM node libva opened. |
| `VULKAN_VA_VALIDATION` | `1`: enables the Khronos validation layer. |

## Completion of a decode into a shared surface

`include/va_vulkan.h` is for clients that know the driver. A surface is shared when its dma-buf may be read with
no VA call in between: imported (`DRM_PRIME`, `DRM_PRIME_2`) or exported (`vaExportSurfaceHandle`). The
private configuration attribute `VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC` says how a decode into one completes:

| Mode | `vaEndPicture` | The reader |
|---|---|---|
| `END_PICTURE` (the default) | waits for the decode | reads at once: needed by clients that read the dma-buf with no other synchronization (Chromium), since NVIDIA's GL and Vulkan drivers do not wait for a dma-buf's implicit fences |
| `CLIENT` | returns after the submit | calls `vaSyncSurface` first, on a thread of its own if it wants the decoding thread free |
| `DMABUF_FENCE` | returns after the submit, having added the decode's completion to the dma-buf as its write fence (`DMA_BUF_IOCTL_IMPORT_SYNC_FILE`) | waits for the dma-buf's fences, implicitly or by exporting them (`DMA_BUF_IOCTL_EXPORT_SYNC_FILE`) and waiting on the GPU |

`vaGetConfigAttributes` of a decode entry point reports the supported modes as a bit field: always `END_PICTURE` and
`CLIENT`, and `DMABUF_FENCE` where the device exports sync files from binary semaphores and the kernel (Linux 6.0)
imports them into dma-bufs. `vaCreateConfig` takes one of them; another driver refuses the attribute, so a client
queries first. A fence the driver cannot add makes that decode complete before `vaEndPicture` returns.

The CMake option `VKVA_SHARED_SURFACE_SYNC` (on by default) builds the attribute in. With it off the driver neither
reports nor takes the attribute, and every decode into a shared surface completes before `vaEndPicture` returns.

## Decoding with the driver

```bash
LIBVA_DRIVER_NAME=vulkan LIBVA_DRIVERS_PATH=build/vk_video_vaapi/drivers \
ffmpeg -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 -hwaccel_output_format vaapi -i <stream> \
    -vf hwdownload,format=nv12 -f framemd5 -
```

The driver takes the render node of a GPU whose Vulkan driver decodes video with
`VK_KHR_video_maintenance1` and `VK_KHR_video_maintenance2`, DRM format modifiers and dma-buf
export. It offers H.264 Constrained Baseline, Main and High; H.265 Main, Main 10 and Main 12; VP9
profiles 0 and 2; AV1 profile 0; each where the device decodes it (`vkva-device-probe` lists them).
A VP9 or AV1 stream continues across a destroyed and recreated VA context, as FFmpeg does at a VP9
size change: the next context of the profile adopts the decode context unless its first picture is
a key frame. An AV1 or VP9 frame of another size continues the configured decode context: the
session takes the device's largest size, and each picture brings its own.

A picture is refused, not decoded, when a surface it writes or reads has another bit depth or a
surface it writes is smaller than the picture (`VA_STATUS_ERROR_INVALID_PARAMETER`, as Intel's and
Mesa's drivers answer), or when it is outside the sizes the device decodes
(`VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED`). FFmpeg keeps its surfaces when an AV1 sequence
header raises the frame size, Chromium's decode_test configures H.265 Main 10 with 8-bit surfaces,
and a VP9 stream can scale its frames below the device's minimum.

## Capturing a VA client

```bash
LIBVA_DRIVER_NAME=vulkan_capture LIBVA_DRIVERS_PATH=build/vk_video_vaapi/drivers \
VULKAN_VA_CAPTURE_DIR=/path/to/captures \
ffmpeg -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 -hwaccel_output_format vaapi \
       -i stream.264 -f null -
build/bin/vkva-trace-dump /path/to/captures/vkva-*.vkvatrace
```

No GPU is used. libva opens the render node only to hand the driver its file descriptor, which the
capture driver ignores. Its vendor string is one FFmpeg applies no driver quirks to, so a capture
holds what FFmpeg sends the Vulkan driver. FFmpeg decodes H.264 Baseline and Extended streams through
VA only with `-hwaccel_flags +allow_profile_mismatch`.

Chromium's `decode_test` (`//media/gpu/vaapi:decode_test`) is a second client, with its own parsers
and DPB, and the habits of Chromium's VA code: no `vaSyncSurface`, a new surface for every picture,
H.264 and H.265 surfaces at the visible size. It reads Annex B H.264 and H.265 and IVF VP9 and AV1,
and without `--md5` it reads no pixels:

```bash
LIBVA_DRIVER_NAME=vulkan_capture LIBVA_DRIVERS_PATH=build/vk_video_vaapi/drivers \
VULKAN_VA_CAPTURE_DIR=/path/to/captures decode_test --video=stream.264 --codec=H264
```

## Capturing an encoding client

The capture driver offers the encode configurations of a recorded RTX 5080
(`tests/encode/VkVaRecordedProbes.h`) through `VkVaEncodeProfileCaps`, the mapping the device driver uses:
H.264 Constrained Baseline, Main and High, HEVC Main and Main10, AV1 Profile 0, each with
`VAEntrypointEncSlice` (high-quality tuning) and `VAEntrypointEncSliceLP` (low latency). It encodes
nothing: a coded buffer maps to one segment holding the packed headers of the last picture that named it,
and a picture written with `vaPutImage` is recorded as an `Upload` record, the hash of its planes, by which
a replay finds the input picture in the source file. FFmpeg uploads through `vaCreateImage` and
`vaPutImage`, because `vaDeriveImage` fails:

```bash
LIBVA_DRIVER_NAME=vulkan_capture LIBVA_DRIVERS_PATH=build/vk_video_vaapi/drivers \
VULKAN_VA_CAPTURE_DIR=/path/to/captures \
ffmpeg -vaapi_device /dev/dri/renderD128 -f rawvideo -pix_fmt yuv420p -s 352x288 -i input.yuv \
       -vf format=nv12,hwupload -c:v h264_vaapi -bf 2 -f null -
```

## Replaying a capture

`vkva-references-replay <capture>` replays a capture through the reference-state builders and the
slot mapper, the decode context's path short of Vulkan, and writes each picture's slots and Std
reference information with the syntax of `vk-video-adapter-trace`, so the two traces of one stream
compare field by field. Surfaces are named `S0`, `S1`, ... in the order they first appear as a
target.

`vkva-packet-trace <capture> -o <trace>` writes the same pictures as decode packets, in the packet
trace format (`vkvideo_packet/PacketTrace.h`) that `vk-video-adapter-trace --packet-trace` writes
for the parser's packets, so the two producers' packets of one stream compare line by line
(`packet_equivalence.py`). The packets carry the reference state; their picture information,
parameter sets and bytes show `-`.

A new context of a codec continues the decode of the last context of that codec the client
destroyed: its slots, the pictures they hold and the builder's records (`context index=<n>
continues=<m>`). FFmpeg recreates its VA context at every VP9 size change, and the first picture of
the new context references pictures decoded in the old one. A Vulkan session cannot reference
another session's DPB pictures, so the driver keeps one session, created for the largest size,
across the contexts of one stream.

What the H.264 builder derives:
- a reference with no decoded picture, in every form clients send (`VkVaReferences.h`): the
  `VA_PICTURE_H264_NON_EXISTING` flag, `VA_INVALID_SURFACE`, a surface the context never decoded, and
  an entry on a decoded surface that does not describe the picture it holds (FFmpeg 7.1 and later
  list frame_num gap frames on the surface of the reference before the gap);
- the POCs of a picture that carried MMCO5, reset as 8.2.1 requires, when the client lists it with
  frame_idx 0 and its POCs from before the reset, as FFmpeg does;
- which fields of a reference are referenced (the slot mapper turns that and its field history into
  the Std field flags);
- the LongTermFrameIdx of a long-term reference, from the `dec_ref_pic_marking()` that assigned it
  (an IDR picture's `long_term_reference_flag`, MMCO 6 for the picture itself, MMCO 3 for a
  short-term one it names by picNum). `va.h` does not define `frame_idx`: FFmpeg sends the index
  there and Chromium the picture's frame_num; in the field streams MR6_BT_B and MR8_BT_B, FFmpeg
  6.1 sends the field's LongTermPicNum. The builder keeps the index with the surface's record; the
  client's `frame_idx` counts only for a picture whose marking it never read, which the replay
  notes.

The H.265 builder orders RefPicSetStCurrBefore and StCurrAfter by POC. RefPicSetLtCurr follows the
slice header's long-term entries, which VA does not list: the builder reads them from a slice's
header, with the SPS and PPS values VA's picture parameters carry (`st_rps_bits` skips a short-term
set the slice codes). An entry that names an SPS candidate has its POC in the SPS, which VA does not
send; the builder places its picture when it is the only one the slice's own entries leave. When the
header does not settle the order, a P or B slice's initial RefPicList0 does, if the slice does not
modify its lists; otherwise the order is noted as unknown.

The AV1 and VP9 builders list the eight reference frames (`ref_frame_map`, `reference_frames`), as
VA sends them before the picture refreshes them, as entries 0 to 7, and name the references by their
index. An AV1 reference keeps the reference information its own decode set up; the picture's own
gets the order hints of the references it names and their sign bias (AV1 5.9.2). An intra frame
names no reference and saves zero order hints, which the decoding process never reads. VA's AV1
target is `current_frame`, the picture before film grain, which later pictures reference; film grain
goes to `current_display_picture`.

VA carries no AV1 or VP9 `refresh_frame_flags`, which the Std picture information has. A VP9
picture's slice data starts with its uncompressed header, which holds them; an AV1 picture's slice
data holds only its tile groups. The translator sends 0xFF for every picture: every picture has a
setup slot, and a zero would invalidate it (`av1_decode.adoc` and `vp9_decode.adoc`, reference
picture setup). The slot mapper, not these flags, decides which slots stay.

## Tests

| CTest | Label | What it proves |
|---|---|---|
| `VaapiTraceFormat` | device-free | Every record kind survives a write and a read unchanged; a truncated file and a damaged record are errors, never data. |
| `VaapiEncodeCaps` | device-free | The encode attributes from the recorded RTX 5080's probes (rate control, packed headers, references, slices, quality levels, HEVC features and block sizes, AV1 tools and tile limits), and the narrower entries of devices without AV1, B pictures, bidirectional compound prediction, a 10-bit input format or rate control. |
| `VaapiReferences` | device-free | The builders on VA parameters the test writes: the H.264 gap forms, field pairs, MMCO5, long-term and single-field references, and LongTermFrameIdx from written slice headers (MMCO 6, MMCO 3 across a frame_num wrap and from a second field, an IDR's long-term flag, a header with list modification and weight tables, an unread marking); the H.265 lists and LtCurr from a slice header (MSB cycles, a slice-coded short-term set, an emulation prevention byte, an SPS candidate), from RefPicList0, and unknown; the AV1 entries, names, saved order hints and sign bias across an order hint wrap, intra frames and a bad index; the VP9 entries and names. |
| `VaapiCapabilities` | device-free | The VA configurations of each recorded GPU probe in `tests/caps/devices/` equal its golden capabilities, and the probe text reads back to itself; constructed probes: a device that decodes nothing offers nothing, an unlisted surface format is not offered, Main 10's 8-bit RT format needs 8-bit decode, a profile's size limits hold for every bit depth, a profile without a translator is not offered, damaged text is refused. |
| `VaapiImportCache` | device-free | The import cache and the image pool of destroyed linear imports (`src/core/VkVaLruCache.h`): an equal key takes an entry back once; an import key that differs in any one field (the dma-buf's device or inode, its size, either plane's offset or pitch, the fourcc, the VA size) misses, and so does an image key that differs in any one field (format, extent, usage, modifier, sharing); the least recently parked entry goes first; Chromium's rotations of 5 and 60 buffers (60 buffers miss an import cache of 8 and hit the image pool); a closed cache keeps nothing; parks and takes from 8 threads free every entry once. |
| `VaapiFfmpegDecode` | gpu | FFmpeg's VA decode through `vulkan_drv_video.so` equals its software decode frame by frame on samples of the four codecs (`tests/gpu/vkva_ffmpeg_decode.sh`, the samples from `VVS_DECODE_SAMPLES_ROOT`). Every frame comes from the driver: the frames stay on the GPU until `hwdownload`. Skipped without an FFmpeg with VA-API or a render node the driver takes. Run it under the machine's GPU lock. |
| (none: run by hand on a GPU) `vkva-device-probe <render node> [probe file] [capabilities file]` | gpu | The probe and the VA capabilities of the GPU behind a render node: what `tests/caps/devices/` records. |
| (none: run by hand on a GPU) `tests/gpu/vkva_ffmpeg_decode.sh --drivers <dir> [--node <render node>] <stream>...` | gpu | The same comparison on any streams: the conformance sets. |
| (none: run by hand on a GPU) `vkva-implicit-sync-probe [--vendor 0xVVVV] [--device 0xDDDD] [--modifier 0xMMMM] [--ms N]` | gpu | Whether readers of a dma-buf on the GPU (the first of the vendor, or the one with the `--device` ID) wait for a write fence attached to it (`DMA_BUF_IOCTL_IMPORT_SYNC_FILE`, the implicit fence the driver attaches for clients that skip `vaSyncSurface`): `poll`, a second `VkDevice`, EGL/GLES with the EGLImage imported before and after the attach; and the explicit paths, `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` into a Vulkan semaphore and `EGL_ANDROID_native_fence_sync`. The cases without a fence are the controls. Built where EGL and the Vulkan loader are installed. |
