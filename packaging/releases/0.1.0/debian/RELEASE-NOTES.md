# VA-API driver on Vulkan Video 0.1.0: Debian and Ubuntu packages

- Version: 0.1.0 (Debian revision 0.1.0-1)
- Source: vk_video_samples commit ea8f77cb903b07cab88f4ef49c61f1c123d9b1f4, with Khronos Vulkan-Headers 1.4.372
- Source package: `vulkan-va-driver`

## Packages

| Target | Directory | Files | libva of the target |
|---|---|---|---|
| Ubuntu 24.04 LTS, amd64 | `ubuntu-24.04-amd64` | `va-driver-vulkan-tools_0.1.0-1_amd64.deb`, `va-driver-vulkan_0.1.0-1_amd64.deb` | 2.20 |
| Ubuntu 24.04 LTS, arm64 | `ubuntu-24.04-arm64` | `va-driver-vulkan-tools_0.1.0-1_arm64.deb`, `va-driver-vulkan_0.1.0-1_arm64.deb` | 2.20 |
| Debian 12 (bookworm), amd64 | `debian-12-amd64` | `va-driver-vulkan-tools_0.1.0-1_amd64.deb`, `va-driver-vulkan_0.1.0-1_amd64.deb` | 2.17 |
| Debian 12 (bookworm), arm64 | `debian-12-arm64` | `va-driver-vulkan-tools_0.1.0-1_arm64.deb`, `va-driver-vulkan_0.1.0-1_arm64.deb` | 2.17 |
| Debian 13 (trixie), amd64 | `debian-13-amd64` | `va-driver-vulkan-tools_0.1.0-1_amd64.deb`, `va-driver-vulkan_0.1.0-1_amd64.deb` | 2.22 |
| Debian 13 (trixie), arm64 | `debian-13-arm64` | `va-driver-vulkan-tools_0.1.0-1_arm64.deb`, `va-driver-vulkan_0.1.0-1_arm64.deb` | 2.22 |

- `va-driver-vulkan` 0.1.0-1: `vulkan_drv_video.so` in libva's driver directory
  (`/usr/lib/x86_64-linux-gnu/dri` on amd64, `/usr/lib/aarch64-linux-gnu/dri` on arm64).
- `va-driver-vulkan-tools` 0.1.0-1: the capture driver `vulkan_capture_drv_video.so`, which
  records what a VA client sends and needs no GPU (`LIBVA_DRIVER_NAME=vulkan_capture`), and the tools
  `vkva-trace-dump`, `vkva-references-replay`, `vkva-packet-trace`, `vkva-encode-replay`,
  `vkva-decode-lists`, `vkva-device-probe` and `vkva-encode-device` in `/usr/bin`, each with a manual
  page.

## What the driver supports

The driver offers each configuration where the GPU's Vulkan driver supports it:

- Decode (`VAEntrypointVLD`): H.264 Constrained Baseline, Main and High; H.265 Main, Main 10 and
  Main 12; VP9 Profile 0 and Profile 2; AV1 Profile 0. Surfaces NV12, P010 and P012.
- Encode (`VAEntrypointEncSlice` and `VAEntrypointEncSliceLP`): H.264 Constrained Baseline, Main and
  High; HEVC Main and Main 10; AV1 Profile 0. CQP, CBR and VBR rate control, packed headers, temporal
  layers where the device has them, ROI and per-block QP where the device takes quantization maps,
  rolling intra refresh where it has intra refresh.
- Video processing (`VAEntrypointVideoProc`): crop, scale and convert between NV12, P010, RGBA, RGBX,
  BGRA and BGRX.
- Surfaces: export as `DRM_PRIME_2` dma-bufs with a DRM format modifier; import of `DRM_PRIME_2`
  dma-bufs and of linear `DRM_PRIME` buffers; `vaGetImage`, `vaPutImage` and `vaDeriveImage`.

## Requirements

- libva 2.17 or newer (`libva2`, and a VA client such as FFmpeg, GStreamer, Chromium or `vainfo`).
- A Vulkan driver with `VK_KHR_video_queue`, `VK_KHR_video_decode_queue`, `VK_KHR_video_maintenance1`,
  `VK_KHR_video_maintenance2`, `VK_KHR_synchronization2`, `VK_KHR_timeline_semaphore`,
  `VK_EXT_image_drm_format_modifier`, `VK_EXT_external_memory_dma_buf`, `VK_KHR_external_memory_fd` and
  `VK_KHR_external_semaphore_fd`, and the codec extensions of the profiles to offer. The device must
  decode into images with a DRM format modifier that exports as a dma-buf. With
  `VK_EXT_physical_device_drm` the driver finds the GPU of the DRM node libva opens; without it, set
  `VULKAN_VA_DEVICE_UUID`. Check with `vulkaninfo | grep -E 'VK_KHR_video|drm'`.
- The dependencies `va-driver-vulkan` declares:
  - Ubuntu 24.04 LTS, amd64: `libvulkan1, libc6 (>= 2.38), libgcc-s1 (>= 3.4), libstdc++6 (>= 13.1)`
  - Ubuntu 24.04 LTS, arm64: `libvulkan1, libc6 (>= 2.38), libgcc-s1 (>= 3.3.1), libstdc++6 (>= 13.1)`
  - Debian 12 (bookworm), amd64: `libvulkan1, libc6 (>= 2.34), libgcc-s1 (>= 3.4), libstdc++6 (>= 11)`
  - Debian 12 (bookworm), arm64: `libvulkan1, libc6 (>= 2.34), libgcc-s1 (>= 3.0), libstdc++6 (>= 11)`
  - Debian 13 (trixie), amd64: `libvulkan1, libc6 (>= 2.38), libgcc-s1 (>= 3.4), libstdc++6 (>= 14)`
  - Debian 13 (trixie), arm64: `libvulkan1, libc6 (>= 2.38), libgcc-s1 (>= 3.0), libstdc++6 (>= 14)`
  - Suggested: `mesa-vulkan-drivers | vulkan-icd` (a Vulkan driver; install the one for the GPU).

## Installing and selecting the driver

```bash
sudo apt install ./va-driver-vulkan_0.1.0-1_<arch>.deb      # and, for the tools, ./va-driver-vulkan-tools_0.1.0-1_<arch>.deb
LIBVA_DRIVER_NAME=vulkan vainfo --display drm --device /dev/dri/renderD128
```

`LIBVA_DRIVER_NAME=vulkan` selects the driver for any VA client. The driver version line names the
Vulkan device: `Vulkan Video VA-API driver 0.1.0 for <device> (<Vulkan driver>)`.

## Known limitations

- Ubuntu 22.04 is not supported: its libva is 2.14. The build refuses it (`libva-dev (>= 2.17)`), and
  the configure step stops with `the libva headers ... are VA-API 1.14; it needs 1.17 (libva 2.17) or
  newer`.
- The driver is not selected automatically: libva picks a driver by the kernel driver's name
  (`nvidia`, `iHD`, `radeonsi`, ...), so set `LIBVA_DRIVER_NAME=vulkan`.
- Decode and encode are 4:2:0 only. There is no VP8, MPEG-2, VC-1 or JPEG, and no VP9 encode.
- H.264 slice groups (arbitrary slice order and flexible macroblock ordering) are refused.
- Surfaces are exported only as `DRM_PRIME_2` with one object; `DRM_PRIME_2` imports take one object.
- `vaPutSurface`, subpictures, `vaLockSurface`, `vaAcquireBufferHandle`, multi-frame contexts, `vaCopy`,
  `vaQueryProcessingRate` and `vaCreateBuffer2` return `VA_STATUS_ERROR_UNIMPLEMENTED`.
- Video processing has no filters, rotation, blending or deinterlacing.
- Encode does not report `VAConfigAttribMaxFrameSize`, interlaced encode, H.265 scaling lists, PCM,
  dependent slice segments or weighted prediction.
- A client that reads a shared surface's dma-buf with no synchronization needs the default
  `END_PICTURE` completion, which costs the decoding thread a wait per picture.
- The packages are built for amd64 (x86_64) and arm64 (aarch64).

## How the packages were checked

Each target was built from the source tree in a container of that distribution with no network
access, with `dpkg-buildpackage`, and then, in a fresh container:

- the device-free tests ran in the build (`ctest -L device-free`, 17 tests, all passed);
- both packages installed, and `vulkan_drv_video.so` and `vulkan_capture_drv_video.so` were found in
  libva's driver directory (`pkg-config --variable=driverdir libva`);
- `readelf -d`: no RPATH or RUNPATH; the driver needs only libc, libm, libstdc++ and libgcc_s, and loads
  the Vulkan loader at run time; only `__vaDriverInit_1_0` and `__vaDriverInit_1_<N>` are exported;
- `strings` on the driver, the capture driver and the tools: no path of the build machine; source
  file names appear relative to the source tree;
- lintian: no errors; the one warning is `initial-upload-closes-no-bugs`, as these packages are not
  uploaded to the Debian archive;
- `LIBVA_DRIVER_NAME=vulkan vainfo`: libva loads the driver, which reports that the container has no
  Vulkan device; `LIBVA_DRIVER_NAME=vulkan_capture vainfo` lists the capture driver's configurations.

The arm64 (aarch64) packages were built and checked the same way, in arm64 containers that ran
under qemu-user emulation on an x86-64 machine. The containers have no GPU: decode and encode on a
GPU are not part of these checks.

The Ubuntu 24.04 arm64 packages were also installed on an NVIDIA Jetson AGX Thor developer kit (Ubuntu 24.04, libva 2.20): vainfo lists H.264 and HEVC decode and encode, HEVC Main 10 and Main 12 decode, AV1 decode and video processing; FFmpeg decodes of seven H.264, HEVC and AV1 streams (8-bit, 10-bit and film grain) equal FFmpeg's software decode frame by frame; H.264 and HEVC encodes of 60 frames of 1280x720 at QP 24 give 49.4 dB and 49.2 dB against the source. apt installs no Vulkan driver package with them.

## SHA256

| File | Bytes | SHA256 |
|---|---|---|
| `ubuntu-24.04-amd64/va-driver-vulkan-tools_0.1.0-1_amd64.deb` | 3070056 | `0d0ec7a35cdb27dec5ced379bb668ff8d02c13c6c7f11c15130782425028cd8c` |
| `ubuntu-24.04-amd64/va-driver-vulkan_0.1.0-1_amd64.deb` | 2750794 | `dd6ecf7f0f8a02226e8dbe3e0ec59dde63e85f5ccb291b95e5386a84033e8093` |
| `ubuntu-24.04-arm64/va-driver-vulkan-tools_0.1.0-1_arm64.deb` | 2957450 | `8cf771988e07feb3d3c1675da59f0855e6370bfdd28a3bc205c657893ef2f381` |
| `ubuntu-24.04-arm64/va-driver-vulkan_0.1.0-1_arm64.deb` | 2659304 | `2bb7dade35e2e4d151a4b154243a931917d660f7a98803d38cdfcad24aa4ddba` |
| `debian-12-amd64/va-driver-vulkan-tools_0.1.0-1_amd64.deb` | 2780420 | `2610603b802d15e0719c59646dc58996e148fce0f716f6bee2d4eda11e2237e5` |
| `debian-12-amd64/va-driver-vulkan_0.1.0-1_amd64.deb` | 2512712 | `f4f3b4ae1f65877cdaaafd1e8533b5ee9339836af091c79b2119fa5fc995c389` |
| `debian-12-arm64/va-driver-vulkan-tools_0.1.0-1_arm64.deb` | 2469256 | `62847a90c6528c7d61f512a962790daf98d100b0410c25e7b30bde0e872f5d68` |
| `debian-12-arm64/va-driver-vulkan_0.1.0-1_arm64.deb` | 2232940 | `5f4358a0fcdfbfef4ae6245f3076de14879726c8b15d47310db9657467f22bd2` |
| `debian-13-amd64/va-driver-vulkan-tools_0.1.0-1_amd64.deb` | 3220504 | `7dfc06ba354a2beb6baacfcda233ae360995f7186b2319891274bcc617c71f68` |
| `debian-13-amd64/va-driver-vulkan_0.1.0-1_amd64.deb` | 2739168 | `f321f641ac3ee7a8cd729591119ded797a7cb1fd6a24e288ce232b27c7b70723` |
| `debian-13-arm64/va-driver-vulkan-tools_0.1.0-1_arm64.deb` | 2807852 | `103647fcb27b6c15e467e4c1ccd3421d76cb38f7067063ad751ccb99fbe865df` |
| `debian-13-arm64/va-driver-vulkan_0.1.0-1_arm64.deb` | 2435884 | `713e619187642b36d154f7740ee444d1caccae7b1d5d677c385c01f95f773c39` |
