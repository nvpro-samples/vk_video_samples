# VA-API on Vulkan Video

Use FFmpeg or Chromium on Linux with the samples’ [VA-API] driver. [libva] loads
`vulkan_drv_video.so` under the name `vulkan`. The driver sends decode and encode work through
[Vulkan Video] and uses compute shaders for video processing.

Start with the requirements below, then [build the module](#building) and
[check the selected GPU](#checking-with-vainfo). For ownership, queue scheduling and a
decode-to-encode walkthrough, see the [architecture guide](../docs/vaapi-driver/vaapi-driver-architecture.md).
Hover over a linked term or open the [glossary](../docs/vaapi-driver/glossary.md).

## What the driver supports

A [profile] selects the codec features. An [entry point] selects the operation. The driver offers
the combinations your device supports, and `vainfo` lists them.

| Operation | Profiles and formats |
|---|---|
| Decode (`VAEntrypointVLD`) | H.264 Constrained Baseline, Main, High, High 10 and High 4:2:2. [HEVC] Main, Main 10, Main 12, Main 4:2:2 10, Main 4:2:2 12, Main 4:4:4, Main 4:4:4 10 and Main 4:4:4 12. VP9 profiles 0 and 2. AV1 profile 0. |
| Encode (`VAEntrypointEncSlice` or `VAEntrypointEncSliceLP`) | H.264 Constrained Baseline, Main, High, High 10, High 4:2:2 and High 4:4:4 Predictive. HEVC Main, Main 10, Main 4:2:2 10, Main 4:4:4 and Main 4:4:4 10. AV1 profile 0 with 8 or 10 bits. |
| Video processing ([VPP], `VAEntrypointVideoProc`) | Crop, scale and convert between all [YUV] formats of the decode and encode profiles above, and between those and the [RGB] formats RGBA, RGBX, BGRA and BGRX. RGB-to-RGB conversion, rotation, blending and deinterlacing are unavailable. |
| Sharing, where supported | Export a [surface] as a [dma-buf] with a [DRM format modifier]. Import one dma-buf with `DRM_PRIME_2` or a linear input with `DRM_PRIME`. An exported surface can come back with either. |

### Surface formats

A [surface] has one of these [FourCC] codes. The first in each cell is the default.

| Sampling | 8 bits | 10 bits | 12 bits |
|---|---|---|---|
| [4:2:0] | [NV12] | [P010] | [P012] |
| [4:2:2] | YUY2, UYVY, 422H, YV16, P208 | Y210, P210 | Y212 |
| [4:4:4] | 444P, XYUV, AYUV | Y410 | Y412 |

`vaGetImage` and `vaPutImage` convert between a surface and every layout in the same cell without
changing a sample. NV12 surfaces also take I420 and YV12 images. Where the device offers [VPP], any
surface takes an image of any format that `vaQueryImageFormats` lists, and the GPU converts it. A
client that asks `vaCreateSurfaces` for I420 or YV12 gets an NV12 surface. A profile can cover
several cells. HEVC Main 4:4:4 10, for example, takes
4:2:0, 4:2:2 and 4:4:4 streams of 8 and 10 bits where the device decodes them.

**GPU video can work without buffer sharing.** For each 4:2:0 format, the driver prefers an
exportable image. If no modifier supports export for that use, the driver automatically
chooses a [private surface] when the GPU supports one. No environment variable is needed.
4:2:2 and 4:4:4 surfaces are always private. [VPP] converts them to NV12 or P010 for a display or an encoder.
Decode stays on the GPU. Upload, download, [VPP] and encode remain available for the
formats and operations the driver reports. [Chromium’s zero-copy playback](#using-it-with-chromium)
still needs sharing.

Depending on the configuration, encode options include [CQP], [CBR] and [VBR] rate control,
[packed headers], [ROI] and per-block [QP] maps, and [rolling intra refresh]. H.264 and H.265
can advertise per-layer rate control for two to four temporal layers. AV1 uses one.

## Requirements

- Linux with access to the [DRM] [render node] of the target GPU, usually `/dev/dri/renderD128`.
- A Vulkan driver with `VK_KHR_video_queue`, `VK_KHR_video_decode_queue`, `VK_KHR_video_maintenance1`,
  `VK_KHR_video_maintenance2`, `VK_KHR_synchronization2`, `VK_KHR_timeline_semaphore` and
  the codec extensions for the requested profiles. The driver needs queues for decode, compute
  and copies. Encode also needs an encode queue and a compatible input surface.
  `VK_EXT_physical_device_drm` lets the driver match the GPU to the DRM node that libva opens.
  Without it, set `VULKAN_VA_DEVICE_UUID`. Inspect the selected GPU with `vulkaninfo`.
- libva 2.17 (VA-API 1.17) or newer, headers and runtime. Ubuntu 24.04 ships libva 2.20. With older
  headers (Ubuntu 22.04 has libva 2.14) the configure step prints a warning, skips the driver and builds
  the rest. Three H.264 profiles are newer than 2.17: High 10 (36) came with libva 2.18, High 4:2:2 (40)
  with 2.23 and High 4:4:4 Predictive (41) after 2.24. The driver offers them by number with every
  libva. A client built with older headers lacks their names, and an older libva makes `vainfo` print
  them as `<unknown profile>`.

Sharing has additional requirements. Importing a linear [dma-buf] needs
`VK_KHR_external_memory_fd` and `VK_EXT_external_memory_dma_buf`. Importing or exporting
an image with a modifier also needs `VK_EXT_image_drm_format_modifier` and a compatible
layout. The [dma-buf fence mode](#choosing-a-mode-for-shared-decode-targets) uses
`VK_KHR_external_semaphore_fd`.

On Ubuntu, install these packages in addition to the dependencies in [BUILD.md](../BUILD.md).

```bash
sudo apt-get install pkg-config libva-dev vainfo
# Optional: what the GPU tests and the tools use
sudo apt-get install ffmpeg gstreamer1.0-plugins-bad gstreamer1.0-tools libgbm-dev libegl-dev \
    vulkan-validationlayers python3-numpy
```

| Package | Used for |
|---|---|
| `python3-numpy` | The rolling intra refresh test compares decoded frames with NumPy. |
| `libva-dev` | The VA-API headers the driver builds against (`va/va.h`), and `libva` and `libva-drm` for the test clients. |
| `vainfo` | Listing the configurations the driver offers. |
| `ffmpeg` | The FFmpeg decode, upload and encode tests and examples. |
| `gstreamer1.0-plugins-bad`, `gstreamer1.0-tools` | GStreamer's `va` plugin and `gst-launch-1.0`, for the GStreamer tests. |
| `libgbm-dev` | The linear import test (`vkva-linear-import`). |
| `libegl-dev` | The EGL export test (`vkva-egl-export`) and the implicit-sync probe (`vkva-implicit-sync-probe`). |
| `vulkan-validationlayers` | `VULKAN_VA_VALIDATION=1`. |

## Building

Run the examples from the repository root with the Linux build dependencies in [BUILD.md](../BUILD.md).
Check the configure output for the VA-API header version. A successful samples build alone
does not mean that CMake found suitable libva headers.

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_VAAPI_DRIVER=ON
ninja -C build vulkan_drv_video
# With the tests and tools (BUILD_TESTS is on by default):
ninja -C build
```

| CMake option | Default | Effect |
|---|---|---|
| `BUILD_VAAPI_DRIVER` | `OFF` | Builds `vk_video_vaapi/` (Linux only) and defines `VA_API_SUPPORT=1` for the whole build. |
| `BUILD_DECODER` | `ON` | The driver links the decoder statically. With the decoder off, only the test build provides the capture module. |
| `BUILD_TESTS` | `ON` | The capture driver, the tools and the CTests. |
| `VAAPI_INCLUDE_DIR` | empty | Directory containing `va/va.h`. Leave it empty to use pkg-config or the compiler’s default include path. |
| `VKVA_SHARED_SURFACE_SYNC` | `ON` | Builds in `VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC` (below). Disabling it preserves the default shared-target wait unless `VULKAN_VA_ASYNC` overrides it. |
| `VKVA_ENCODE_SYNC` | `ON` | Builds in `VKVA_CONFIG_ATTRIB_ENCODE_SYNC` (below). |
| `VKVA_EXPERIMENTAL_OPAQUE_FD` | `OFF` | An experiment: `vaExportSurfaceHandle` can hand a surface’s image to a Vulkan client on the same device and driver (`include/va_vulkan_opaque_fd.h`). |
| `VKVA_TEST_RENDER_NODE` | `auto` | Render node for the rolling intra refresh test. `auto` takes the first one that encodes with it. |
| `VKVA_DRIVER_ONLY` | `OFF` | Builds the driver, the libraries it links, the capture driver, the tools and the tests here, and nothing else: no demos, no sample tests, no encoder library, no FFmpeg, no GLFW. Installs into the prefix it is given, and stops at configure when the libva headers are missing or older than 2.17. Distribution packages use it. |
| `VKVA_DRIVER_INSTALL_DIR` | libva's `driverdir` under the prefix, else `<libdir>/dri` | Where `cmake --install` puts the drivers. |
| `VKVA_TOOLS_INSTALL_DIR` | `<bindir>` | Where `cmake --install` puts the tools. |
| `BUILD_FUZZERS` | `OFF` | With clang and `-fsanitize=fuzzer-no-link`: the libFuzzer targets `fuzz_vaapi_encode_<codec>`. |

The loadable modules are in `build/vk_video_vaapi/drivers/` and test tools are in `build/bin/`.
The Vulkan module uses the libva headers and exports the initialization callbacks that libva
loads. It links the decoder statically and builds its own encode context. Building only the
`vulkan_drv_video` target skips the capture driver and tools.

For a build without the sample windows or tests, add `-DBUILD_DEMOS=OFF -DBUILD_TESTS=OFF` to
the configure command. This skips the GLFW dependency. Keep the decoder enabled even for encode.

## Installing and selecting the driver

libva loads `<name>_drv_video.so` from its driver directory. The name comes from
`LIBVA_DRIVER_NAME`; without it, libva derives the name from the kernel driver of the DRM node (for
example `nvidia` for `nvidia-drm`), which is not this driver. The directory comes from
`LIBVA_DRIVERS_PATH` (a colon-separated list); without it, libva uses the directory it was built with.

Use the module directly from the build tree.

```bash
export LIBVA_DRIVER_NAME=vulkan
export LIBVA_DRIVERS_PATH="$PWD/build/vk_video_vaapi/drivers"
```

For a system installation, copy the module into libva's driver directory.

```bash
driverdir=$(pkg-config --variable=driverdir libva)
test -d "$driverdir" && sudo install -m 644 build/vk_video_vaapi/drivers/vulkan_drv_video.so "$driverdir/"
unset LIBVA_DRIVERS_PATH
export LIBVA_DRIVER_NAME=vulkan
```

`cmake --install` installs the driver as the component `driver`, and the capture driver and the tools
as `tools`, under `CMAKE_INSTALL_PREFIX`: into libva's driver directory when it lies under the prefix,
as it does for `/usr`, otherwise into `<libdir>/dri`. This tree's default prefix is
`build/install/<build type>`; a driver-only build (`VKVA_DRIVER_ONLY`) takes the prefix it is given.

On Ubuntu the driver directory is typically `/usr/lib/x86_64-linux-gnu/dri` on x86-64 or
`/usr/lib/aarch64-linux-gnu/dri` on Arm64. Keep `LIBVA_DRIVER_NAME=vulkan` set.
On a machine with several GPUs, the client chooses the render node. The driver uses the Vulkan
device behind that node, or the one `VULKAN_VA_DEVICE_UUID` names.

## Packages

[packaging/README.md](../packaging/README.md) builds Debian and Ubuntu packages (`va-driver-vulkan`,
`va-driver-vulkan-tools`) and Fedora and Enterprise Linux packages (`vulkan-va-driver`,
`vulkan-va-driver-tools`) from a checkout, in a container or on the build machine. They install the
driver into libva's driver directory as `vulkan_drv_video.so`. It is still selected with
`LIBVA_DRIVER_NAME=vulkan`.

## Checking with vainfo

After selecting the driver, choose the node that belongs to your GPU. Use that same node in
the examples below. Setting `VULKAN_VA_DEVICE_UUID` to another GPU can break buffer sharing.

```bash
ls /dev/dri/renderD*
node=/dev/dri/renderD128
vainfo --display drm --device "$node"
```

Look for `Vulkan Video VA-API driver 0.1.0 for` followed by your GPU and Vulkan driver.
For example, `VAProfileH264High` with `VAEntrypointVLD` means the driver can decode that
profile. To encode it, look for `VAEntrypointEncSlice` or `VAEntrypointEncSliceLP` as well.
Check each operation separately. For example, Main 10 decode does not guarantee Main 10
encode. A profile in `vainfo` also does not establish that another application can import
the picture. See [sharing and completion](#sharing-and-completion) for the checks.
If the driver is absent, check the module and its dependencies in [troubleshooting](#troubleshooting).

On NVIDIA device `10de:2e12` with driver `580.196.07` or `580.196.11`, HEVC encodes of more
than 8 bits per sample produce incorrect pictures. There the VA driver withholds encode for HEVC
Main 10, Main 4:2:2 10 and Main 4:4:4 10 and for H.264 High 10 and High 4:2:2. Decode, AV1 encode
and the other encode profiles remain available when the device supports them.

### What a successful probe means

A codec profile, an exportable surface and a completion mode answer different questions.
An FFmpeg client can decode a picture and download it to host memory even when Chromium
cannot import the same picture for display. Test the path your client actually uses.

If you installed the tools package, run the probe on the same node as `vainfo`.

```bash
probe_dir=$(mktemp -d) || exit 1
vkva-device-probe "$node" "$probe_dir/device" "$probe_dir/caps" &&
    grep -E '^(surface-modifier|surfaces-encode-input) ' "$probe_dir/device"
```

- If initialization fails, check the Vulkan extensions of the **selected physical device**.
  Another GPU or software renderer in the same `vulkaninfo` listing may support
  `VK_EXT_external_memory_dma_buf` while the selected GPU lacks it. On some NVIDIA Linux
  installations, disabling DRM modesetting removes this capability. A modesetting change
  can interrupt the desktop. Check the distribution’s configuration before changing it.
- In this probe, a zero `surface-modifier` means the driver found no compatible layout for
  exporting its NV12 images. They are [private surfaces][Private surface], and a linear buffer
  imported from another client can still work.
  Check `vaExportSurfaceHandle` with the requested format and layer layout before relying on
  shared decode. A successful sync query cannot guarantee a successful export.
- With `surfaces-encode-input 0`, this driver omits the VA encode entry points.
  The presence of a Vulkan encode queue alone does not establish VA encode support.

### Intel video queues on Mesa

Mesa’s ANV driver enables its video queues with the `ANV_DEBUG` options `video-decode` and
`video-encode` (Mesa 25.2). In a new shell, select the driver as above, then run these
commands with the path to your installed Intel manifest.

```bash
export VK_DRIVER_FILES=/usr/share/vulkan/icd.d/intel_icd.json
export ANV_DEBUG=video-decode,video-encode
vulkaninfo | grep -E 'deviceName|driverInfo|VK_KHR_video_(queue|decode_queue|encode_queue|maintenance2)'
vainfo --display drm --device "$node"
```

Keep these settings local to that shell. Check which extensions and profiles appear
on your Mesa version. Section 13 of the architecture guide lists the Mesa behaviors the
driver accounts for.

## Using it with FFmpeg

These examples work with [private surfaces][Private surface] when the requested operations
are available. Decode on the GPU and download NV12 frames.

```bash
ffmpeg -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
       -i input.mkv -vf hwdownload,format=nv12 -f rawvideo output.yuv
```

For other streams, replace `nv12` with the format of the stream’s sampling and bit depth. The
12-bit formats and `xv30le` need FFmpeg 6.0 or newer.

| Stream | 8 bits | 10 bits | 12 bits |
|---|---|---|---|
| 4:2:0 | `nv12` | `p010le` | `p012le` |
| 4:2:2 | `yuyv422` | `y210le` | `y212le` |
| 4:4:4 | `yuv444p` | `xv30le` | `xv36le` |

Compare decoded pixels with FFmpeg’s software output. The test script selects the download
format, disables cropping on both paths and compares per-frame checksums. Pass an absolute
input path and use an elementary video stream or a video-only file.

```bash
vk_video_vaapi/tests/gpu/vkva_ffmpeg_decode.sh --drivers "$PWD/build/vk_video_vaapi/drivers" \
    --node "$node" "$PWD/input.h264"
```

Encode raw 8-bit input to HEVC or transcode an existing video to AV1. Check that your
FFmpeg build includes the requested VA encoder.

```bash
ffmpeg -vaapi_device "$node" -f rawvideo -pix_fmt yuv420p -s 1920x1080 -r 30 -i input.yuv \
       -vf format=nv12,hwupload -c:v hevc_vaapi -rc_mode CQP -qp 26 -bf 2 output.h265
ffmpeg -vaapi_device "$node" -i input.mkv \
       -vf format=nv12,hwupload -c:v av1_vaapi -rc_mode VBR -b:v 4M output.ivf
```

The format before `hwupload` selects the sampling and bit depth of the encode. This command
encodes HEVC Main 4:4:4 10 on a device that offers it.

```bash
ffmpeg -vaapi_device "$node" -f rawvideo -pix_fmt yuv444p10le -s 1920x1080 -r 30 -i input444.yuv \
       -vf format=xv30le,hwupload -c:v hevc_vaapi -rc_mode CQP -qp 26 output444.h265
```

`-low_power 1` selects the low-latency entry point. For a compatible 8-bit stream, pass
the decoded NV12 surfaces directly to the encoder. This avoids a round trip through host memory.

```bash
ffmpeg -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
       -i input.mkv -map 0:v:0 -c:v h264_vaapi -qp 26 output.h264
```

To scale an 8-bit picture on the GPU before encoding, add
`-vf scale_vaapi=w=1280:h=720:format=nv12` before `-c:v`. This requires the processing entry point.
The same filter turns a 4:2:2 or 4:4:4 picture into NV12 or P010.
For custom VA clients, start the output rectangle at (0, 0) and a YUV crop on a chroma sample: an even
column for 4:2:0 and 4:2:2, and an even row for 4:2:0.
YUV-to-YUV processing preserves the color matrix and range.

### Client behavior

- For a frame already in DRM memory, `hwmap` can request a `DRM_PRIME_2` import. The import
  shares the producer’s memory, and its first read shows the producer’s picture. The driver
  does not wait for the dma-buf’s fences: the producer finishes its write before FFmpeg reads
  the surface.
- `derive_device=vulkan` in FFmpeg 7.0 and newer takes the Vulkan device with the PCI device id of the
  VA display’s GPU. On a machine with two different GPUs, the frames therefore stay on the one that
  decoded them.
- A Vulkan client that imports the two planes of a surface one by one, such as FFmpeg’s
  `libplacebo` filter and mpv’s Vulkan renderer, shows wrong chroma on an NVIDIA driver without the
  fix of [issue 261](https://github.com/nvpro-samples/vk_video_samples/issues/261). With such a
  driver, copy the frame through host memory: `hwdownload` in FFmpeg, `--hwdec=vaapi-copy` in mpv.
- FFmpeg up to version 9.1 reads past the edge of the Vulkan image when `hwdownload` directly follows
  `hwmap=derive_device=vulkan` and the picture is smaller than its coded size, as in 1080p H.264 with
  1088 coded rows. An NVIDIA driver can then report `VK_ERROR_DEVICE_LOST`. Leave out the `hwmap`:
  `hwdownload` also takes the VA frame.
- FFmpeg’s `libplacebo` filter shows 12-bit surfaces (P012) in wrong colors with libplacebo before
  7.387. Convert them first: `scale_vaapi=format=p010,libplacebo=...`.
- FFmpeg decodes H.264 Baseline and Extended streams through VA only with
  `-hwaccel_flags +allow_profile_mismatch`.
- FFmpeg 6.1 and newer decode H.264 High 10 through VA when built with libva 2.18 or newer. Up to
  version 9.1, FFmpeg does not use VA for H.264 High 4:2:2 and High 4:4:4 Predictive.
- FFmpeg applies its VA driver quirks by vendor string, and applies none to this driver.
- FFmpeg uploads with `vaDeriveImage` where the driver offers it, and otherwise with `vaCreateImage`
  and `vaPutImage`.

## Using it with Chromium

Chromium’s zero-copy playback path exports each decoded image as a [dma-buf] for the
compositor. The browser must be able to import that image and wait for it to be ready.
A [private surface] can pass the FFmpeg checks above and still be unavailable for this
presentation path. Changing the completion mode cannot make a private image exportable.

Set the same libva environment in the process that launches Chromium. Start a separate
instance to avoid handing the request to an existing browser. Use the same render
node that worked with `vainfo`. Feature names and codec support
depend on the Chromium build. This example uses the GL compositor and enables VA acceleration on NVIDIA.

```bash
profile_dir=$(mktemp -d) || exit 1
chromium --user-data-dir="$profile_dir" --render-node-override="$node" \
    --use-gl=angle --use-angle=gl \
    --enable-features=AcceleratedVideoEncoder,AcceleratedVideoDecodeLinuxGL,VaapiOnNvidiaGPUs
```

- With a Vulkan compositor (`--use-angle=vulkan`), some builds also require `VaapiIgnoreDriverChecks`.
- The VA module and the Vulkan graphics driver are separate. Check which libraries
  the GPU process loaded. For sharing failures, record the exported [FourCC] and
  [DRM format modifier] and check whether [GBM] can import that pair.
- On a machine with several GPUs, verify that the browser uses the expected render node.
- H.264 and H.265 playback requires a build with the corresponding codecs. For encoding, check
  for H.264 or AV1 in both the browser and the driver.
- Check `chrome://gpu` for available acceleration and `chrome://media-internals` for the decoder
  used during playback. Consult the `docs/gpu/vaapi.md` shipped with your Chromium release.

### Optional Chromium features

Chromium reads a decoded surface’s dma-buf after `vaEndPicture` with no further
synchronization. The driver’s default for shared surfaces, `END_PICTURE`, waits for the decode
in `vaEndPicture`, so an unmodified Chromium reads finished pictures.

The following features are experimental. They default to off in the
[Chromium patches](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8).
Append a value to the comma-separated `--enable-features` list above. Leave
`VULKAN_VA_ASYNC` unset. Start with the default and change one feature at a time.

| Feature value | Driver query and expected behavior |
|---|---|
| `VaapiDecodeSharedSurfaceSync:mode/end-picture` | No private query. This driver waits in `vaEndPicture` for shared targets. |
| `VaapiDecodeSharedSurfaceSync:mode/client-sync` | [Patch 0001](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8#file-0001-vaapi-decode-sync-patch-L548) requests bit `0x02` of type `0x76760001` if offered. A worker waits with `vaSyncSurface` while the decoder submits more pictures. |
| `VaapiDecodeSharedSurfaceSync:mode/dmabuf-fence` | The same patch requests bit `0x04` if offered. The reader must wait for the [fence]. The prototype can forward a frame after an export failure or timeout. |
| `VaapiEncodeAsyncResults` | [Patch 0003](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8#file-0003-vaapi-async-encode-patch-L904) queries type `0x76760002` even when the feature is off. With the feature on and bit `0x01` present, a worker collects results outside Chromium’s VA lock. |

`include/va_vulkan.h` defines these private [configuration attribute] types. Chromium copies the numbers.
They lie outside the range of libva’s `VAConfigAttribType` enum, so a C++ client handles them as
integers. Sections 8.3–8.5 of the [architecture guide](../docs/vaapi-driver/vaapi-driver-architecture.md)
trace the calls and show how. Neither extension is needed for default playback.

### GPU sandbox

Keep the GPU sandbox enabled. Chromium probes VA before the sandbox starts and can open
another [VA display] afterward. The driver delays Vulkan device creation until the first
surface or context because device creation can start new threads. `VaapiInitThreads` checks
that initialization and capability queries start no threads.

When the probe succeeds but playback fails, check which operation failed first.

#### Opening the display

In the [issue 262 reproduction](https://github.com/nvpro-samples/vk_video_samples/issues/262#issuecomment-8232053489),
Chromium used [DRM] even under Wayland. A media thread got `EACCES` checking
`/sys/dev/char/<major>:<minor>/device/drm`. [libva’s DRM check](https://github.com/intel/libva/blob/2.17.0/va/drm/va_drm.c#L95-L104)
failed before `vaInitialize`. The [broker change](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8#file-0004-linux-vaapi-gpu-sandbox-patch-L58)
in patch 0004 covers more than that lookup. It adds read access to `/etc/libva.conf` and calls
a [helper](https://chromium.googlesource.com/chromium/src/+/41b98ffe295673b676ccec15e1b36a52aa04c588/content/common/gpu_pre_sandbox_hook_linux.cc#227)
that grants read-write access to multiple device nodes and recursive read access to their sysfs trees.

#### Locking in the graphics driver

Some builds use `PTHREAD_PRIO_INHERIT` mutexes. Under contention, [priority inheritance]
can require a kernel [futex] operation. Patch 0004 also
[widens the GPU process’s seccomp policy](https://gist.github.com/zlatinski/16807a8869194999010530dceefd4876/646988e70b6d6b4e67c3559ac71467927b96f1a8#file-0004-linux-vaapi-gpu-sandbox-patch-L156)
to allow `FUTEX_LOCK_PI`, `FUTEX_LOCK_PI2`, `FUTEX_TRYLOCK_PI` and `FUTEX_UNLOCK_PI`, including
shared variants. These affect the whole GPU process. A graphics driver that falls back to
another lock when the kernel refuses them works with the broker change alone. Review the broker
change separately. A display lookup failure alone gives no reason to widen the futex policy.

#### Compiling a shader

With a cold shader cache, a graphics driver’s shader compiler can make a call the [seccomp] policy
refuses, such as `getrusage`, after the display opened. Capture the first failing call and
compare cold and warm runs.

## Using it with GStreamer

GStreamer's `va` plugin has decoders (`vah264dec`, `vah265dec`, `vavp9dec`, `vaav1dec`) and encoders
(`vah264enc`, `vah265enc` and, from release 1.24, `vaav1enc`). It takes only drivers on its
allow list unless `GST_VA_ALL_DRIVERS=1` is set. GStreamer caches its plugin registry, so a changed
driver environment needs a fresh registry. Set `GST_REGISTRY` to a new filename.

```bash
export LIBVA_DRIVER_NAME=vulkan LIBVA_DRIVERS_PATH=$PWD/build/vk_video_vaapi/drivers GST_VA_ALL_DRIVERS=1
export GST_REGISTRY="$(mktemp -d)/registry.bin"
gst-inspect-1.0 va
gst-launch-1.0 filesrc location=input.h264 ! h264parse ! vah264dec ! video/x-raw,format=NV12 \
    ! filesink location=output.yuv
gst-launch-1.0 videotestsrc num-buffers=300 ! video/x-raw,format=P010_10LE,width=1920,height=1080 \
    ! vah265enc ! h265parse ! filesink location=output.h265
```

The tree tests the decoders (`VaapiGstDecode`, `VaapiGstFormats`) and the encoders (`VaapiGstEncode`).

## Environment

Set these before launching the application. The process reuses the Vulkan device associated
with a DRM node, so start a new process after changing device or validation settings.

| Variable | Default | Effect |
|---|---|---|
| `VULKAN_VA_LOG` | `error` | Select `warning`, `info` or `debug` for more detail through libva’s callbacks. |
| `VULKAN_VA_CAPTURE_DIR` | Unset | Write `vkva-<pid>-<n>.vkvatrace` per display in an existing writable directory. |
| `VULKAN_VA_DEVICE_UUID` | Match the DRM node | Select a physical device by its dashed [UUID]. |
| `VULKAN_VA_VALIDATION` | Off | `1` enables the Khronos validation layer. |
| `VULKAN_VA_ASYNC` | Use the surface policy below | `0` forces a host wait for every decode. `1` removes the host waits, and a `DMABUF_FENCE` decode whose fence cannot be attached then fails. Leave unset for normal use. |
| `VULKAN_VA_HW_LOAD_BALANCING` | On | Each decode [context] rotates across decode queues in its [queue family]. A [timeline semaphore] keeps each stream in order. `0` selects queue 0. |
| `VULKAN_VA_IMPORT_CACHE` | 8 | Retain imported linear buffers by dma-buf identity and layout. Set 0 to disable, up to 256 entries. |
| `VULKAN_VA_IMAGE_POOL` | 4 | Reuse images for linear imports of the same shape. Set 0 to disable, up to 256 entries. |
| `VULKAN_VA_DERIVE` | On | `0` makes `vaDeriveImage` fail so clients can fall back to explicit image copies. |

Both caches close when the display’s last context is destroyed. A hit avoids importing memory or
allocating an image. The driver still copies the contents before each GPU read.

## Sharing and completion

The [RT format] identifies the sampling and bit depth. The [FourCC] identifies the pixel layout.
The [DRM format modifier] describes how that layout is stored in memory. Check all three when
matching a producer to a consumer.

### Choosing a surface

For work that stays in VA, let `vaCreateSurfaces` allocate the image. Use the default memory
type or specify `VA_SURFACE_ATTRIB_MEM_TYPE_VA`. The driver chooses the layout for each format,
so NV12 and P010 can have different sharing and encode capabilities.

| What the client needs | What to request |
|---|---|
| GPU decode, processing or encode within VA | An ordinary VA surface. The decoder and encoder can use the same private image when it supports both operations. Use `vaPutImage` and `vaGetImage` for host transfers. |
| A picture to share with another API | Set `VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT` in `VASurfaceAttribUsageHint`. If you supply `VASurfaceAttribDRMFormatModifiers`, the list for each surface must include the driver’s chosen modifier. |
| An existing image with a known layout | Request `DRM_PRIME_2` and supply a valid descriptor for each image. The client retains ownership of the file descriptors. |
| A surface exported earlier, for a new configuration | Pass its dma-buf back with `DRM_PRIME_2`, or with `DRM_PRIME` and the offsets and pitches of the export. The new surface is the exported image and can be a decode or processing target. The driver knows the buffers it exported on this render node in this process, and of those that no surface uses, the latest 1,024. |
| A linear buffer as input to encode or [VPP] | Request `DRM_PRIME`. The driver copies the buffer into a video image before each GPU read. This import can work even when exporting a video image is unavailable. |

Use `vaQuerySurfaceAttributes` on the selected configuration to check the memory types
allowed for allocation and import. A linear input is read-only, so look for `DRM_PRIME`
on the encode or processing configuration. Decode needs a writable target.
`DRM_PRIME` has no field for a modifier, so the driver takes a buffer from another process as linear.
Use `DRM_PRIME_2` for a buffer with another layout.

Test export separately. The driver rejects unsupported imports, invalid descriptors,
an export hint it cannot honor or a modifier list that excludes its chosen layout.
It never substitutes a private allocation for an explicit sharing request.
Calling `vaExportSurfaceHandle` on a [private surface] returns
`VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE`.

Before the first export, `vaEndPicture` normally returns after submitting the decode.
A following VA operation can wait on the GPU. To export an already submitted picture,
call `vaSyncSurface` and check the status before `vaExportSurfaceHandle`. A successful
export turns the target into a [shared surface] for later pictures. Close the returned
file descriptor after use.

### Choosing a mode for shared decode targets

The driver offers these modes only for decode profiles that can write an imported or
exported image. Support for linear input alone does not enable them.
For clients testing the private interface in section 8.3 of the [architecture guide](../docs/vaapi-driver/vaapi-driver-architecture.md),
query `VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC` (`0x76760001`) with `vaGetConfigAttributes`.
If the query fails or reports `VA_ATTRIB_NOT_SUPPORTED`, omit the attribute. Otherwise pass one supported
`VKVA_SHARED_SURFACE_SYNC_*` bit at `vaCreateConfig`, or omit it for the default.

| Mode | What the driver does | What the reader must do |
|---|---|---|
| `END_PICTURE` (default) | Waits on the host in `vaEndPicture`. | Use this mode for readers that do not wait on implicit fences. |
| `CLIENT` | Returns after submission. | Call `vaSyncSurface` before reading. A worker thread may do this. |
| `DMABUF_FENCE` | Attaches the decode completion as a write [fence]. If it cannot attach the fence, `vaEndPicture` waits on the host instead. | Wait on the dma-buf fences implicitly or export the sync file and wait explicitly. |

The last mode requires sync-file export from binary semaphores and Linux 6.0 or newer.

A host wait in `vaEndPicture` lasts at most ten seconds, and `vaEndPicture` returns its result:
`VA_STATUS_ERROR_TIMEDOUT` after a timeout, or `VA_STATUS_ERROR_DECODING_ERROR` for a decode
that reports an error.

With AV1 film grain a picture writes the reconstruction (`current_frame`) and a separate
display surface (`current_display_picture`). Begin the picture on either one. The mode covers
both surfaces: one wait completes both, and each shared one gets the fence.

### Collecting encode output

A successful query of the private type `VKVA_CONFIG_ATTRIB_ENCODE_SYNC` (`0x76760002`)
can report `VKVA_ENCODE_SYNC_ANY_THREAD` (`0x01`). Check for `VA_ATTRIB_NOT_SUPPORTED` first.
This lets a worker wait on the input surface or synchronize, map and unmap the [coded buffer].
Feedback collection can still delay another submission on the same context. Synchronizing the
input alone leaves output uncollected. Call `vaSyncBuffer` or `vaMapBuffer` on each result
before discarding the buffer. Only mapping returns the compressed bytes.

### Reusing pictures

Match the surface’s sampling, bit depth and allocated extent to the picture, including after a size change.
A mismatched decode can return `VA_STATUS_ERROR_INVALID_PARAMETER`. A size outside the device’s
range returns `VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED`. VP9 and AV1 contexts can resume the
most recently parked stream of that profile. A new [session] cannot reference the previous
session’s [DPB]. Restart independent streams at a key frame.

A derived image shows the surface’s current picture after a decode, an upload or a processing
output. It does not show a write another API makes through an exported dma-buf. Read that
with `vaGetImage` and a separately created image. Linear imports are read-only inputs for
encode, processing or `vaGetImage`.

### Limits for VA clients

- 4:2:2 and 4:4:4 surfaces cannot be exported or imported. Convert them to NV12 or P010 with [VPP] to
  share the picture. `vaDeriveImage` fails on them, so use `vaCreateImage` with `vaGetImage` or
  `vaPutImage`.
- A device can decode H.264 High 10 and High 4:2:2 in progressive sequences only. VA-API has no
  attribute that says so. The driver then accepts the configuration and refuses each picture of an
  interlaced sequence at `vaEndPicture` with `VA_STATUS_ERROR_UNIMPLEMENTED`.
- An HEVC decode refuses separate color planes, extended precision processing and aligned CABAC
  bypass with `VA_STATUS_ERROR_UNIMPLEMENTED`. A picture whose luma and chroma bit depths differ is
  refused with `VA_STATUS_ERROR_INVALID_PARAMETER`.
- On NVIDIA devices, an H.264 High 4:4:4 Predictive encode uses CAVLC even if the client asks for
  CABAC. There is no encode of 12-bit or monochrome pictures.
- There is no decode of H.264 High 4:4:4 Predictive. VA-API cannot signal its lossless macroblocks or
  its 8x8 scaling lists for Cb and Cr.
- A `DRM_PRIME_2` import takes one dma-buf per [surface], as one object or as an object for each
  plane. A call that creates several surfaces passes one descriptor for each.
- The driver does not wait for the implicit fences of an imported dma-buf. The producer
  finishes its write before a VA call reads the surface.
- `vaGetImage` and `vaPutImage` refuse a derived image. Pass an image from `vaCreateImage`.
- For [VPP], the output rectangle starts at (0, 0). The driver does not fill the background:
  it does not read `output_background_color`, and pixels outside the output rectangle are not
  written. An odd width or height is rounded up to whole chroma samples.
  `vaQueryVideoProcPipelineCaps` returns the driver’s own color standard arrays and leaves the
  pixel format members as the caller set them.
- An H.264 encode without packed slice headers takes the initial reference lists. A slice
  whose `RefPicList0` or `RefPicList1` names another order is refused with
  `VA_STATUS_ERROR_INVALID_PARAMETER`. Send packed slice headers to modify the lists.
- An AV1 decode refuses a tile layout that does not fit the frame and a superres denominator
  outside 9 to 16, with `VA_STATUS_ERROR_INVALID_PARAMETER`.
- Check the status of `vaMapBuffer` even after `vaSyncBuffer` succeeds. Only mapping reports
  a failed encode. A `vaSyncBuffer` with a zero timeout can still wait for a submission on the
  same context.

## Measuring performance

Compare the same input on the same GPU after warming up the surface pool. Measure completed
frames per second and the time from submission to a usable picture. A fast `vaEndPicture` can
leave work pending. Drain the last pictures before stopping the timer.

| Workload | What to compare |
|---|---|
| Decode | Run one stream and then two independent streams with `VULKAN_VA_HW_LOAD_BALANCING` set to `0` and `1`. Count completed frames across both streams. |
| Transcode | Start with compatible surfaces passed directly to the encoder. Then add `scale_vaapi`. YUV processing adds two GPU copies and three host waits per picture. |
| External input | Compare a modifier import with a linear import. The linear path copies the pixels on every read, even on a cache hit. |
| Readback | Measure `vaGetImage` separately. Even a read-only derived image incurs a full host snapshot and comparison on map and unmap. |

Check decoded pixels against a software decode. For an encode, decode the output, record
[PSNR] against the input at the same resolution, and check the bitrate. The
[architecture guide](../docs/vaapi-driver/vaapi-driver-architecture.md) gives measured decode
and encode results in sections 9 and 10.4.

## Troubleshooting

| Symptom | What to check |
|---|---|
| Driver file found but cannot be loaded | Run `ldd build/vk_video_vaapi/drivers/vulkan_drv_video.so`. Check for missing libraries, including the shader compiler if it was linked dynamically. |
| `vaInitialize failed` | Check the render node, its permissions and the required Vulkan extensions. If device matching fails without `VK_EXT_physical_device_drm`, set `VULKAN_VA_DEVICE_UUID`. If the probe finds no profiles, inspect `vulkaninfo` and the formats the driver reports. |
| libva loads another driver | `LIBVA_DRIVER_NAME=vulkan` is not set, or `LIBVA_DRIVERS_PATH` does not hold `vulkan_drv_video.so`. libva prints the file it tries to open (`libva info: Trying to open ...`) unless `LIBVA_MESSAGING_LEVEL` is below 2. |
| `vkCreateDevice failed` on the first surface | The driver creates the Vulkan device on demand and prints this message once on stderr. Run with `VULKAN_VA_VALIDATION=1`. |
| Decode or encode errors | `VULKAN_VA_LOG=info` (or `debug`) logs each refused picture and why, and the encode translator's notes. `VULKAN_VA_VALIDATION=1` enables the Khronos validation layer. |
| FFmpeg decodes but `vaExportSurfaceHandle` returns `VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE` | Check that the request uses `DRM_PRIME_2` and the device supports export for this format and usage. A private image can still be read through VA. |
| Wrong or torn frames in a client that reads dma-bufs | Keep the default `END_PICTURE` completion, or try `VULKAN_VA_ASYNC=0`, which requests a host wait for every decode. |
| `vaEndPicture` returns `VA_STATUS_ERROR_TIMEDOUT` | A decode into a shared surface did not complete within ten seconds. Check the GPU and run with `VULKAN_VA_LOG=info`. |
| `vaCreateSurfaces` with `DRM_PRIME_2` returns `VA_STATUS_ERROR_INVALID_PARAMETER` | A descriptor of the call is not one the driver takes: one dma-buf, the surface’s FourCC, one layer with both planes or two layers of one plane each. A buffer that the driver exported must come back with the offsets and pitches of the export (section 10.3 of the architecture guide). |
| `vaEndPicture` returns `VA_STATUS_ERROR_INVALID_SURFACE`, and the log says that the surface is an imported linear buffer | The decode target came in with `DRM_PRIME`, and the driver does not know its buffer as one of its own exports. Another process or GPU exported it, or the driver has forgotten the export (section 10.3 of the architecture guide). Import the buffer with `DRM_PRIME_2` and its modifier. |
| `vaExportSurfaceHandle` reports `VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE` | Verify the chosen modifier and export path in [the device probe](#what-a-successful-probe-means). Check each required format. Changing the wait mode cannot create an exportable layout. |
| GStreamer lists no `va` elements | Set `GST_VA_ALL_DRIVERS=1` and use a fresh `GST_REGISTRY`. |
| Chromium does not use the driver | Check `chrome://gpu`, `chrome://media-internals`, the features above and `--render-node-override`. Verify codec support and the compositor’s ability to import the exported layout. [GPU sandbox](#gpu-sandbox) tells display, lock and compiler failures apart. |
| Reproducing a client's problem without it | Set `VULKAN_VA_CAPTURE_DIR` to record the client’s requests, then replay them with the tools below. libva's own `LIBVA_TRACE=<file>` traces the calls. |

## Capturing a VA client

With tests enabled, `vulkan_capture_drv_video.so` records client requests using fixed
capabilities. It performs no GPU work. The application still needs an accessible render node
to initialize libva. Use a new directory for each capture and protect it like the original
media. The trace can include compressed input and application parameters.

```bash
capture_dir=$(mktemp -d)
LIBVA_DRIVER_NAME=vulkan_capture LIBVA_DRIVERS_PATH="$PWD/build/vk_video_vaapi/drivers" \
VULKAN_VA_CAPTURE_DIR="$capture_dir" \
ffmpeg -hwaccel vaapi -hwaccel_device "$node" -hwaccel_output_format vaapi \
       -i stream.264 -f null -
for trace in "$capture_dir"/*.vkvatrace; do
    build/bin/vkva-trace-dump "$trace"
done
```

To record a live run, use `LIBVA_DRIVER_NAME=vulkan`. The Vulkan backend executes the work.
Only the capture backend adds upload hashes for encode replay.

Chromium’s `decode_test` provides another packet producer. It accepts Annex B H.264 and H.265
and IVF VP9 and AV1. Omit `--md5` because the capture driver produces no pixels.

```bash
LIBVA_DRIVER_NAME=vulkan_capture LIBVA_DRIVERS_PATH="$PWD/build/vk_video_vaapi/drivers" \
VULKAN_VA_CAPTURE_DIR="$capture_dir" decode_test --video=stream.264 --codec=H264
```

## Capturing an encoding client

The capture driver advertises encode capabilities from the recorded RTX 5080 probes. Mapping
a coded buffer returns the client’s packed headers. The driver rejects `vaDeriveImage` so
FFmpeg uses `vaPutImage`. Each upload record contains plane hashes for matching frames in the
original file. Keep the exact input alongside the trace.

```bash
encode_dir=$(mktemp -d)
LIBVA_DRIVER_NAME=vulkan_capture LIBVA_DRIVERS_PATH="$PWD/build/vk_video_vaapi/drivers" \
VULKAN_VA_CAPTURE_DIR="$encode_dir" \
ffmpeg -vaapi_device "$node" -f rawvideo -pix_fmt yuv420p -s 352x288 -i input.yuv \
       -vf format=nv12,hwupload -c:v h264_vaapi -bf 2 -f null -
ls "$encode_dir"/*.vkvatrace
```

## Replaying a capture

Choose one file for the operation being replayed. Replace the example filename with the
actual path. The first two commands after the assignment run without a GPU. The last command
encodes the original input on a GPU and needs the capture backend’s upload records.

```bash
trace=/path/to/encode.vkvatrace
build/bin/vkva-trace-dump "$trace"
build/bin/vkva-encode-replay "$trace" --trace encode.txt --header-stream headers.h264
build/bin/vkva-encode-device "$trace" --source input.yuv --size 352x288 --out replay.h264
```

For a decode trace, inspect reference slots and generate the same [packet] format as
`vk-video-adapter-trace --packet-trace`. Omit `--translate` for reference state only. Use
`packet_equivalence.py` to compare traces from the parser and the VA producer.

```bash
trace=/path/to/decode.vkvatrace
build/bin/vkva-references-replay "$trace"
build/bin/vkva-packet-trace "$trace" --translate -o packet.trace
```

### Reading reference traces

The reference replay names surfaces `S0`, `S1` and so on in order of first use as a target.
Its continuation markers describe the history reconstructed by the tool. The live driver
uses the profile and first picture to decide whether to resume a VP9 or AV1 context.

The H.264 builder derives the following information.

- a reference with no decoded picture, in every form clients send (`VkVaReferences.h`): the
  `VA_PICTURE_H264_NON_EXISTING` flag, `VA_INVALID_SURFACE`, a surface the context never decoded, and
  an entry on a decoded surface that does not describe the picture it holds (FFmpeg 7.1 and later
  list frame_num gap frames on the surface of the reference before the gap);
- the [POCs][POC] of a picture that carried [MMCO] 5, reset as 8.2.1 requires, when the client lists it with
  frame_idx 0 and its POCs from before the reset, as FFmpeg does;
- which fields of a reference are referenced (the slot mapper turns that and its field history into
  the Std field flags);
- the LongTermFrameIdx of a long-term reference, from the `dec_ref_pic_marking()` that assigned it
  (an [IDR] picture's `long_term_reference_flag`, MMCO 6 for the picture itself, MMCO 3 for a
  short-term one it names by picNum). `va.h` does not define `frame_idx`: FFmpeg sends the index
  there and Chromium the picture's frame_num; in the field streams MR6_BT_B and MR8_BT_B, FFmpeg
  6.1 sends the field's LongTermPicNum. The builder keeps the index with the surface's record; the
  client's `frame_idx` counts only for a picture whose marking it never read, which the replay
  notes.

The H.265 builder orders RefPicSetStCurrBefore and StCurrAfter by POC. RefPicSetLtCurr follows the
slice header's long-term entries, which VA does not list: the builder reads them from a slice's
header, with the [SPS] and [PPS] values VA's picture parameters carry (`st_rps_bits` skips a short-term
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

VA carries no AV1 or VP9 `refresh_frame_flags`, which the [Std] picture information has. A VP9
picture's slice data starts with its uncompressed header, which holds them; an AV1 picture's slice
data holds only its tile groups. The translator sends 0xFF for every picture because each picture has a
setup slot, and a zero would invalidate it (`av1_decode.adoc` and `vp9_decode.adoc`, reference
picture setup). The slot mapper determines which slots stay.

## Tests

Build the tools and tests with `ninja -C build`. The commands below select only VA-API tests.
Drop `-R '^Vaapi'` to run the repository’s other tests with the same label.

```bash
ctest --test-dir build -R '^Vaapi' -L device-free --no-tests=error --output-on-failure
export VVS_DECODE_SAMPLES_ROOT="$PWD/tests/resources"
ctest --test-dir build -R '^Vaapi' -L gpu --no-tests=error --output-on-failure
```

Point `VVS_DECODE_SAMPLES_ROOT` at a sample directory containing `video/avc`, `video/hevc`,
`video/av1` and `video/vp9`. The GPU tests can skip with exit code 77 if a required program,
input or usable render node is missing. Check the skipped list before interpreting the result.
Run with `VULKAN_VA_DERIVE=0` to exercise explicit image copies during the upload test.

To check the private path without sample files, run the following test after selecting
the driver. The test requires a device with private surfaces only and an NV12 or P010
decode profile. It returns 77 if the device supports dma-buf import or export.

```bash
ctest --test-dir build -R '^VaapiPrivateSurfaces$' --no-tests=error --output-on-failure
# To select a specific render node instead
build/bin/vkva-private-surfaces "$node"
```

| CTest | Label | What it proves |
|---|---|---|
| `VaapiTraceFormat` | device-free | Every record kind survives a write and a read unchanged; a truncated file and a damaged record are errors, never data. |
| `VaapiEncodeCaps` | device-free | The encode attributes from the recorded RTX 5080's probes (rate control, packed headers, references, slices, quality levels, HEVC features and block sizes, AV1 tools and tile limits), and the narrower entries of devices without AV1, B pictures, bidirectional compound prediction, a 10-bit input format or rate control. |
| `VaapiReferences` | device-free | The builders on VA parameters the test writes: the H.264 gap forms, field pairs, MMCO5, long-term and single-field references, and LongTermFrameIdx from written slice headers (MMCO 6, MMCO 3 across a frame_num wrap and from a second field, an IDR's long-term flag, a header with list modification and weight tables, an unread marking); the H.265 lists and LtCurr from a slice header (MSB cycles, a slice-coded short-term set, an emulation prevention byte, an SPS candidate), from RefPicList0, and unknown; the AV1 entries, names, saved order hints and sign bias across an order hint wrap, intra frames and a bad index; the AV1 tile sizes of nonuniform layouts (the last tile takes the remaining superblocks, 64 columns or rows, a superres frame) and the refusal of a last tile with no superblock and of a superres denominator out of range; the VP9 entries and names. |
| `VaapiCapabilities` | device-free | Compares recorded GPU probes in `tests/caps/devices/` with expected VA capabilities. Checks profile, bit depth and size limits, malformed probe data, private and import-only images, linear inputs, explicit modifier lists and encode restrictions. |
| `VaapiImportCache` | device-free | The import cache and the image pool of destroyed linear imports (`src/core/VkVaLruCache.h`): an equal key takes an entry back once; an import key that differs in any one field (the dma-buf's device or inode, its size, either plane's offset or pitch, the fourcc, the VA size) misses, and so does an image key that differs in any one field (format, extent, usage, export handle types, modifier, sharing); the least recently parked entry goes first; Chromium's rotations of 5 and 60 buffers (60 buffers miss an import cache of 8 and hit the image pool); a closed cache keeps nothing; parks and takes from 8 threads free every entry once. |
| `VaapiDmaBufImports` | device-free | The image that a descriptor of a dma-buf stands for (`src/core/VkVaDmaBuf.h`): the layer and object arrangements of `DRM_PRIME_2`, and the refusal of each malformed one. A buffer that the driver exported is the exported image under either kind of descriptor, and is refused if the descriptor is at odds with the export. Every file descriptor of a buffer finds its export. An export is remembered while the exported surface or an import of it exists, whatever else is exported, and so are the latest 1,024 that have neither. |
| `VaapiCoreRoi` | device-free | The core's snapshot of a ROI misc parameter at `vaRenderPicture`, through the capture driver: the client's buffer unchanged, each picture's regions in its record, the refusals at render. |
| `VaapiCoreAttributes` | device-free | The core's attribute lists with enum fields no enumerator names: unsupported, refused or ignored, and read as their 32 bits; the private attributes with their build options on and off; the display attributes of a GPU with and without a PCI id. |
| `VaapiPixelLayouts` | device-free | The layouts of surfaces and images (`src/core/VkVaPixelLayout.h`): each layout's samples lie where `va.h` says, rows survive a copy into an image and back, a copy stays inside the image, and a rectangle outside it is refused. RGB rows keep or exchange red and blue. |
| `VaapiEglFormats` | device-free | The DRM format that names an exported chroma plane (`src/core/VkVaEglFormats.h`), with stand-ins for `libEGL.so.1` and libplacebo: without EGL, without a current display, with displays that list RG88 and RG1616, GR88 and GR1616, both or neither, and with libplacebo in the process. Each case runs for a GPU whose own EGL lists RG88 and RG1616 and for another. |
| `VaapiVideoProcCore` | device-free | Video processing through the capture driver: the processing configuration, surfaces, queries and pipeline caps, the pipeline buffer snapshot, and the job or refusal of each kind of picture. |
| `VaapiEncodeH264`, `VaapiEncodeH265`, `VaapiEncodeAV1` | device-free | Each encode translator on VA parameters and packed headers the test writes. H.264 without packed slice headers: a slice whose active references differ from the initial lists is refused. AV1: a sequence header that turns dual interpolation filters on. |
| `VaapiEncodeFuzzReplayH264`, `...H265`, `...AV1` | device-free | Each codec's fuzz seeds and regressions (`tests/encode/fuzz/`), each with 64 mutated copies, through the translator and the range check of every accepted packet. |
| `VaapiFfmpegDecode` | gpu | FFmpeg's VA decode through `vulkan_drv_video.so` equals its software decode frame by frame on samples of the four codecs (`tests/gpu/vkva_ffmpeg_decode.sh`, the samples from `VVS_DECODE_SAMPLES_ROOT`). Every frame comes from the driver: the frames stay on the GPU until `hwdownload`. |
| `VaapiGstDecode` | gpu | Compares GStreamer's VA decoders with FFmpeg's software decode frame by frame on the same samples (`tests/gpu/vkva_gst_decode.sh`). |
| `VaapiFfmpegFormats`, `VaapiGstFormats` | gpu | The same two comparisons on streams the test codes with libx264 and libx265 (`tests/gpu/vkva_format_streams.sh`): 10-bit H.264, and HEVC in 12-bit 4:2:0 and in 4:2:2 and 4:4:4 at 8, 10 and 12 bits. A format that the device, the client or FFmpeg’s encoders do not have is skipped with a message. |
| `VaapiFfmpegEncode` | gpu | FFmpeg’s VA encoders in every 8-bit and 10-bit layout of 4:2:0, 4:2:2 and 4:4:4 (`tests/gpu/vkva_ffmpeg_encode.sh`). One H.265 picture size ends inside a 32x32 block. FFmpeg’s software decoder reads each stream back in the input’s size and format, with at least 35 dB PSNR. Three more cases code noise at the lowest quantizer: pictures of more bytes than the raw picture, with at least 45 dB. Layouts and profiles that the device or FFmpeg does not have are skipped with a message. |
| `VaapiGstEncode` | gpu | GStreamer’s VA encoders in every 8-bit and 10-bit format of 4:2:0, 4:2:2 and 4:4:4 that they take (`tests/gpu/vkva_gst_encode.sh`). Each stream passes the checks of `VaapiFfmpegEncode` and names the profile of its samples. |
| `VaapiFfmpegUpload` | gpu | FFmpeg’s `hwupload` and `hwdownload` of NV12 and P010 frames and of every 12-bit, 4:2:2 and 4:4:4 format that both the driver and FFmpeg have, at sizes with and without the rows the driver adds to a surface. |
| `VaapiFfmpegProcess` | gpu | FFmpeg’s `scale_vaapi` in every surface layout that the driver and FFmpeg have (`tests/gpu/vkva_ffmpeg_process.sh`): from and to NV12 or P010 with scaling, with a crop, and from and to RGB. It also downloads each layout into an image of another sampling or bit depth. The results match swscale’s conversion of the same frames with at least 50 dB PSNR in each plane. A device without video processing is skipped. |
| `VaapiVideoProcRegions` | gpu | The rectangles of video processing in every RT format, sample by sample (`tests/gpu/vkva_proc_regions.cpp`): an output rectangle of odd size leaves the rest of the surface unchanged, a source rectangle starts at the right sample, and one that starts between chroma samples is refused. Every converted sample must be the code nearest to the exact result. An 8-bit one, which the GPU rounds itself, may miss it by 1/16 of a code. `vaPutImage` and `vaGetImage` are checked the same way between a surface and an image of every other format the driver lists. The padding beyond the surface’s size repeats the picture’s last column and row. |
| `VaapiPrivateSurfaces` | gpu | Checks VA-only memory and the absence of shared decode modes. Compares samples after upload, download and image derivation for each supported format (NV12 or P010). Checks refusal of exports, explicit sharing requests and imports without closing the caller’s file descriptors (`tests/gpu/vkva_private_surfaces.cpp`). |
| `VaapiLinearImport` | gpu | Reads a linear NV12 input from GBM after each write, checks the caches and compares a derived processing output with a readback. Where NV12 export works, checks a `DRM_PRIME_2` batch, rejects a malformed descriptor and verifies the first read after import (`tests/gpu/vkva_linear_import.cpp`). |
| `VaapiReimport` | gpu | Exported surfaces that come back, as Chromium brings them back when an H.264 stream changes its profile and keeps its size (`tests/gpu/vkva_reimport.cpp`). Pictures are decoded into surfaces of the Main profile and exported. Four of the buffers are imported for the High profile, each in another way, with `DRM_PRIME` or one of the forms of `DRM_PRIME_2`, cleared by video processing and decoded into. Every sample is compared, also through a second import of the same buffer after 1,500 exports of another surface. The buffer of a surface that still exists is imported for the first time after them. Descriptors at odds with the export are refused. |
| `VaapiEglExport` | gpu | Exports an NV12, a P010 and a P012 surface with a layer for each plane, on a thread with a current EGL display and on one without. Imports each plane into the EGL of the same GPU under the DRM format the export names, and compares every sample that a shader reads (`tests/gpu/vkva_egl_export.cpp`). |
| `VaapiSharedSurfaceSync` | gpu | Shared decode profiles offer `END_PICTURE` and `CLIENT`. Each profile accepts its reported modes and rejects unsupported modes and pairs. If no profile supports sharing, the test checks rejection and returns 77 (`tests/gpu/vkva_shared_sync.cpp`). |
| `VaapiRollingIntraRefresh` | gpu | Rolling intra refresh by rows, H.264 and H.265, checked by recovery: a decoder that joins without the IDR picture recovers once a cycle has refreshed every row, against a control without refresh. |
| `VaapiInitThreads` | gpu | `vaInitialize` and the configuration queries start no thread; the first surface creates the `VkDevice`. No thread of the Vulkan driver is left when the process exits. The display reports the PCI id of the render node’s device. |
| `VaapiExitLateClose`, `VaapiExitOpenDisplay`, `VaapiForkedChild` | gpu | The same program closes its display in an exit handler, which leaves no thread either, ends with the display open, and forks a child, whose `vaInitialize` is refused. |
| `VaapiExitDuringUpload` | gpu | The same program closes its display while the GPU still copies a derived image into a surface. No thread is left either. |

### Tools built with the tests

| Tool | What it does |
|---|---|
| `vkva-device-probe <render node> [probe-file capabilities-file]` | The probe and the VA capabilities of the GPU behind a render node: what `tests/caps/devices/` records. Opens the GPU. |
| `vk_video_vaapi/tests/gpu/vkva_ffmpeg_decode.sh --drivers <dir> [--node <render node>] [--formats] [<stream>...]` | The FFmpeg decode comparison on any streams, such as the conformance sets. |
| `vkva-layers-encode` | A VA encode client with temporal layers, per-layer rate control and packed headers, for any VA driver. |
| `vkva-implicit-sync-probe [--vendor 0xVVVV] [--device 0xDDDD] [--modifier 0xMMMM] [--ms N]` | Whether readers of a dma-buf on the GPU wait for a write fence attached to it (`DMA_BUF_IOCTL_IMPORT_SYNC_FILE`): `poll`, a second `VkDevice`, EGL/GLES with the EGLImage imported before and after the attach; and the explicit paths, `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` into a Vulkan semaphore and `EGL_ANDROID_native_fence_sync`. Built where EGL and the Vulkan loader are installed. |
| `vkva-trace-dump`, `vkva-references-replay`, `vkva-packet-trace`, `vkva-encode-replay`, `vkva-decode-lists` | Device-free readers of captures (above). |
| `vkva-encode-device` | Encodes an encode capture on a GPU and writes the stream. |

<!-- Glossary links generated by make_html.py -->

[4:2:0]: ../docs/vaapi-driver/glossary.md#420 "Four brightness samples share one pair of color samples in each two-by-two block of pixels."
[4:2:2]: ../docs/vaapi-driver/glossary.md#422 "Two neighboring brightness samples in a row share one pair of color samples."
[4:4:4]: ../docs/vaapi-driver/glossary.md#444 "Every brightness sample has its own pair of color samples."
[CBR]: ../docs/vaapi-driver/glossary.md#cbr "Constant bit rate. The encoder aims to spend bits at a steady rate over time."
[Coded buffer]: ../docs/vaapi-driver/glossary.md#coded-buffer "The VA buffer that receives compressed output. Map it to read the encoded bytes."
[Configuration attribute]: ../docs/vaapi-driver/glossary.md#configuration-attribute "A VA type and value pair. A driver can report a set of capabilities on query and accept a specific choice when the client creates a configuration."
[Context]: ../docs/vaapi-driver/glossary.md#context "The VA object that keeps the state of one decode, encode or processing pipeline across pictures."
[CQP]: ../docs/vaapi-driver/glossary.md#cqp "Constant quantization parameter. The client chooses quantization settings and the resulting bit rate varies."
[dma-buf]: ../docs/vaapi-driver/glossary.md#dma-buf "A Linux buffer shared by file descriptor. Different drivers can access the same memory if they agree on layout and synchronization."
[DPB]: ../docs/vaapi-driver/glossary.md#dpb "Decoded picture buffer. The codec keeps reconstructed pictures here so later pictures can refer to them."
[DRM]: ../docs/vaapi-driver/glossary.md#drm "Direct Rendering Manager. The Linux graphics subsystem that exposes GPU device nodes and buffer sharing."
[DRM format modifier]: ../docs/vaapi-driver/glossary.md#drm-format-modifier "A number describing how pixels are laid out in memory, such as a particular tiling or compression scheme."
[Entry point]: ../docs/vaapi-driver/glossary.md#entry-point "The operation a VA configuration performs with its profile: decoding, encoding or video processing."
[Fence]: ../docs/vaapi-driver/glossary.md#fence "A signal that GPU work has finished. An external reader must wait for the signal before using the result."
[FourCC]: ../docs/vaapi-driver/glossary.md#fourcc "A four-character code that identifies a pixel format, such as NV12. The modifier describes its memory layout."
[Futex]: ../docs/vaapi-driver/glossary.md#futex "A Linux mechanism that lets threads wait or wake through the kernel when a user-space lock needs help. The priority inheritance operations handle locks with priority-aware scheduling."
[GBM]: ../docs/vaapi-driver/glossary.md#gbm "Generic Buffer Management. A Linux interface used to allocate or import images for display and rendering."
[HEVC]: ../docs/vaapi-driver/glossary.md#hevc "High Efficiency Video Coding, also called H.265."
[IDR]: ../docs/vaapi-driver/glossary.md#idr "Instantaneous decoding refresh. This picture starts a new reference history for H.264 or H.265."
[libva]: ../docs/vaapi-driver/glossary.md#libva "The Linux library that exposes VA-API to applications and loads the selected driver."
[MMCO]: ../docs/vaapi-driver/glossary.md#mmco "Memory management control operation. An H.264 command that updates which pictures the decoder keeps as references."
[NV12]: ../docs/vaapi-driver/glossary.md#nv12 "An 8-bit 4:2:0 format with a plane of brightness samples followed by a plane of interleaved U and V samples."
[P010]: ../docs/vaapi-driver/glossary.md#p010 "A 10-bit 4:2:0 format with the same plane order as NV12. Each sample occupies the upper ten bits of a 16-bit word."
[P012]: ../docs/vaapi-driver/glossary.md#p012 "A 12-bit 4:2:0 format with the same plane order as NV12. Each sample occupies the upper twelve bits of a 16-bit word."
[Packed headers]: ../docs/vaapi-driver/glossary.md#packed-headers "Codec headers supplied by the VA client as bitstream bytes alongside the structured encode parameters."
[Packet]: ../docs/vaapi-driver/glossary.md#packet "The description of one picture for the codec library. It carries codec parameters, references and information about the bitstream."
[POC]: ../docs/vaapi-driver/glossary.md#poc "Picture order count. A value that determines display order, which can differ from decoding order."
[PPS]: ../docs/vaapi-driver/glossary.md#pps "Picture parameter set. H.264 and H.265 settings shared by the slices of a picture."
[Priority inheritance]: ../docs/vaapi-driver/glossary.md#priority-inheritance "When a higher-priority thread waits for a mutex, the system can temporarily raise the priority of the thread holding it so it can finish and release the lock."
[Private surface]: ../docs/vaapi-driver/glossary.md#private-surface "A GPU image the driver allocates for VA operations without an external memory handle. VA clients can use it on the device or copy pixels to and from host memory. It cannot be exported as a dma-buf."
[Profile]: ../docs/vaapi-driver/glossary.md#profile "A named set of coding tools and limits within a codec, such as HEVC Main 10."
[PSNR]: ../docs/vaapi-driver/glossary.md#psnr "Peak signal-to-noise ratio. A measure of pixel similarity in decibels. Higher values mean less squared error against the chosen reference."
[QP]: ../docs/vaapi-driver/glossary.md#qp "Quantization parameter. Higher values generally reduce both the number of bits and the amount of detail retained."
[Queue family]: ../docs/vaapi-driver/glossary.md#queue-family "A group of Vulkan queues with the same capabilities, such as decoding video or copying images."
[Render node]: ../docs/vaapi-driver/glossary.md#render-node "A Linux device file such as /dev/dri/renderD128 that lets an application submit work to a GPU."
[RGB]: ../docs/vaapi-driver/glossary.md#rgb "A representation of color using red, green and blue components. RGBA adds alpha and RGBX reserves the last component."
[ROI]: ../docs/vaapi-driver/glossary.md#roi "Region of interest. The client can request different quantization in a selected rectangle of the picture."
[Rolling intra refresh]: ../docs/vaapi-driver/glossary.md#rolling-intra-refresh "The encoder codes a different region of each picture without reference to earlier pictures. After one cycle the whole frame is refreshed, and a decoder recovers without a key frame."
[RT format]: ../docs/vaapi-driver/glossary.md#rt-format "Render target format. A VA category describing sampling and bit depth, distinct from the precise pixel layout."
[Seccomp]: ../docs/vaapi-driver/glossary.md#seccomp "A Linux facility for filtering system calls. Chromium uses it to restrict the operations available to a sandboxed process."
[Session]: ../docs/vaapi-driver/glossary.md#session "A Vulkan object holding the codec state and limits for a sequence, including its maximum dimensions and reference slots."
[Shared surface]: ../docs/vaapi-driver/glossary.md#shared-surface "A surface imported from or exported to a dma-buf. External access requires agreement about when each reader and writer finishes."
[SPS]: ../docs/vaapi-driver/glossary.md#sps "Sequence parameter set. H.264 and H.265 settings that apply across pictures, such as dimensions and coding tools."
[Std]: ../docs/vaapi-driver/glossary.md#std "The Vulkan Video standard codec structures used to pass codec-specific parameters to the driver."
[Surface]: ../docs/vaapi-driver/glossary.md#surface "A VA handle for one uncompressed picture. The underlying pixels may be in driver memory or in an imported buffer."
[Timeline semaphore]: ../docs/vaapi-driver/glossary.md#timeline-semaphore "A Vulkan synchronization object with an increasing counter. A queue can wait for a specific value without blocking the CPU."
[UUID]: ../docs/vaapi-driver/glossary.md#uuid "Universally unique identifier. Here it selects a physical Vulkan device independently of its Linux device number."
[VA display]: ../docs/vaapi-driver/glossary.md#va-display "The libva connection through which a client creates configurations, contexts, surfaces and buffers. It can operate without a window."
[VA-API]: ../docs/vaapi-driver/glossary.md#va-api "Video Acceleration API. Applications use it to request hardware video decoding, encoding and processing."
[VBR]: ../docs/vaapi-driver/glossary.md#vbr "Variable bit rate. The encoder can spend more bits on complex pictures while targeting an average rate."
[VPP]: ../docs/vaapi-driver/glossary.md#vpp "Video post-processing. This driver uses a compute shader to crop, scale or convert a picture."
[Vulkan Video]: ../docs/vaapi-driver/glossary.md#vulkan-video "The Vulkan extensions for submitting video decode and encode work to GPU queues."
[YUV]: ../docs/vaapi-driver/glossary.md#yuv "Here this means digital Y′CbCr video, with one luma component and two color-difference components."
