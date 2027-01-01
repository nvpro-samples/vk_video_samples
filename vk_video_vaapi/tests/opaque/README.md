# Read a VA image from a second Vulkan device

This opt-in Linux experiment tests whether two Vulkan logical devices on the same GPU can
share NV12 and P010 images when there is no exportable DRM modifier. The second device
imports the original allocation and returns it to the VA driver. Both devices run in the
same process. The test copies pixels to the host to check the result.

The build option defaults to off. An enabled build also requires a per-process opt-in.
Ordinary `DRM_PRIME_2` export still fails on private surfaces. A device with a suitable
DMA-BUF modifier continues to use it. The test reader is built separately from the driver
and has no install rule. No compositor or browser needs to load it during ordinary use.

## Build and run

Start in the repository root with the [VA driver prerequisites](../../README.md).
Install the Vulkan loader development library and libva development headers. Keep the
experiment in a separate build directory.

```bash
cmake -S . -B build-opaque -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_VAAPI_DRIVER=ON -DVKVA_DRIVER_ONLY=ON \
  -DVKVA_EXPERIMENTAL_OPAQUE_FD=ON
cmake --build build-opaque --parallel \
  --target vulkan_drv_video vkva-opaque-roundtrip
```

Choose a render node on a device with private NV12 and P010 images and Vulkan 1.3.
The producer and reader must support opaque FD memory import and export for the image’s
exact usage, as well as opaque FD timeline semaphores. The reader needs a transfer-capable
queue that can access the image. Use a subshell to scope the settings.

```bash
(
  node=/dev/dri/renderD128
  export LIBVA_DRIVER_NAME=vulkan
  export LIBVA_DRIVERS_PATH="$PWD/build-opaque/vk_video_vaapi/drivers"
  export LD_LIBRARY_PATH="$PWD/build-opaque/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
  unset VULKAN_VA_OPAQUE_FD
  build-opaque/bin/vkva-opaque-roundtrip "$node" --expect-disabled &&
  VULKAN_VA_OPAQUE_FD=1 build-opaque/bin/vkva-opaque-roundtrip "$node"
)
```

The first run expects the private export request to fail. The second run uploads two
different pictures to the same VA surface for each format. It checks every active sample
on the second device and again through VA after the return. The 354 × 290 surface tests
the difference between a surface’s dimensions and its padded allocation.

## Ownership and synchronization

Only use the [experimental header](../../include/va_vulkan_opaque_fd.h) with matching
versions of this driver and reader. The private value `0x7676f001` identifies this
experiment in `vaExportSurfaceHandle`. It is outside the standard libva interface.
Never pass the memory FD to a DMA-BUF API. An FD by itself does not describe an image.

1. Finish the picture with `vaSyncSurface`. Initialize `VkvaOpaqueFrame.size` to
   `sizeof(VkvaOpaqueFrame)`. Request `VKVA_MEM_TYPE_OPAQUE_FD_V1` with
   `VA_EXPORT_SURFACE_READ_ONLY`. Export creates one memory FD and one fresh timeline FD.
2. The VA driver transitions the image to `GENERAL`, releases it to
   `VK_QUEUE_FAMILY_EXTERNAL` and signals value 1. It retains the VA image and semaphore.
3. The reader checks the device and driver UUIDs, recreates the same optimally tiled image
   and imports the allocation using the producer’s exact memory type and allocation size.
   It imports duplicates of the two FDs. The caller still owns both original FDs.
4. The reader waits for 1 on the GPU, acquires the image, reads the two planes, releases
   it back to `EXTERNAL` in `GENERAL` and signals 2. Close both original descriptors.
5. Call `vaSyncSurface` on the same VA surface before its next use. The driver checks value
   2 before submitting the GPU wait, reacquires the image, restores the previous layout
   and records completion on the VA copy timeline.

Use a single serialized client. Keep the surface alive. Exclude concurrent VA calls, mapped
derived images and decoder reference use for the duration of the handoff. The driver refuses
a second export and reports the surface busy during a handoff. A zero-time poll before the
reader returns the image times out. An unresponsive reader has a ten-second return deadline
per wait in this test path. The timeout passed to `vaSyncSurface2` limits the wait for
the reader. Once the reader signals 2, the driver waits for its own reacquisition to
finish before it releases the semaphore. That step can exceed the requested timeout.
If import or return fails, close the FDs and abort the test without reusing the surface.

## Using the optional Chromium test

A separate patch to Chromium’s `//media/gpu/vaapi:decode_test` accepts a GN argument
`vaapi_opaque_fd_test_root` that names the absolute path to `vk_video_vaapi`. Set it only
in a dedicated test output directory. The tool loads the reader only when given the
absolute path to `libvkva-opaque-reader.so` with `--opaque-fd-reader`.

```bash
LIBVA_DRIVER_NAME=vulkan \
LIBVA_DRIVERS_PATH="$PWD/build-opaque/vk_video_vaapi/drivers" \
VULKAN_VA_OPAQUE_FD=1 \
  "$CHROMIUM_OUT/decode_test" --codec=VP9 --video="$CLIP" --frames=12 \
    --opaque-fd-reader="$PWD/build-opaque/lib/libvkva-opaque-reader.so"
```

The patched tool compares imported pixels with a VA readback after each handoff. Avoid
the tool’s existing `--md5` option for P010 because that path requests packed 8-bit I420.
Use `--fetch=get --out-prefix=...` for an additional visual comparison. HEVC Main 10
requires the independent test wrapper correction if it always requests an 8-bit target.

This reader creates a Vulkan instance and logical device per frame, waits on the host and
performs readback. It tests interoperability and ownership. A playback implementation would
need a persistent consumer, a bounded image pool, compositor synchronization, and explicit
handling of reference pictures and abandoned clients. The experiment makes no change to
Chromium’s production decoder, display code or sandbox policy.
