# VA-API driver on Vulkan Video 0.1.0: Fedora and Enterprise Linux packages

- Version: 0.1.0 (release 1)
- Source: vk_video_samples commit ea8f77cb903b07cab88f4ef49c61f1c123d9b1f4, with Khronos Vulkan-Headers 1.4.372
- Spec: `packaging/rpm/vulkan-va-driver.spec`

## Packages

| Target | Directory | Files | libva of the target |
|---|---|---|---|
| Fedora 42, x86_64 | `fedora-42-x86_64` | `vulkan-va-driver-0.1.0-1.fc42.x86_64.rpm`, `vulkan-va-driver-tools-0.1.0-1.fc42.x86_64.rpm` | 2.22 |
| Fedora 42, aarch64 | `fedora-42-aarch64` | `vulkan-va-driver-0.1.0-1.fc42.aarch64.rpm`, `vulkan-va-driver-tools-0.1.0-1.fc42.aarch64.rpm` | 2.22 |
| Enterprise Linux 9 (RHEL 9, AlmaLinux 9, Rocky Linux 9) with EPEL and CRB, x86_64 | `el9-x86_64` | `vulkan-va-driver-0.1.0-1.el9.x86_64.rpm`, `vulkan-va-driver-tools-0.1.0-1.el9.x86_64.rpm` | 2.22 |
| Enterprise Linux 9 (RHEL 9, AlmaLinux 9, Rocky Linux 9) with EPEL and CRB, aarch64 | `el9-aarch64` | `vulkan-va-driver-0.1.0-1.el9.aarch64.rpm`, `vulkan-va-driver-tools-0.1.0-1.el9.aarch64.rpm` | 2.22 |
| Enterprise Linux 10 (RHEL 10, AlmaLinux 10, Rocky Linux 10) with EPEL and CRB, x86_64 | `el10-x86_64` | `vulkan-va-driver-0.1.0-1.el10.x86_64.rpm`, `vulkan-va-driver-tools-0.1.0-1.el10.x86_64.rpm` | 2.22 |
| Enterprise Linux 10 (RHEL 10, AlmaLinux 10, Rocky Linux 10) with EPEL and CRB, aarch64 | `el10-aarch64` | `vulkan-va-driver-0.1.0-1.el10.aarch64.rpm`, `vulkan-va-driver-tools-0.1.0-1.el10.aarch64.rpm` | 2.22 |

- `vulkan-va-driver` 0.1.0-1: `vulkan_drv_video.so` in libva's driver directory (`/usr/lib64/dri`).
- `vulkan-va-driver-tools` 0.1.0-1: the capture driver `vulkan_capture_drv_video.so`, which records
  what a VA client sends and needs no GPU (`LIBVA_DRIVER_NAME=vulkan_capture`), and the tools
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

- libva 2.17 or newer (`libva`, and a VA client such as FFmpeg, GStreamer, Chromium or `vainfo`).
- A Vulkan driver with `VK_KHR_video_queue`, `VK_KHR_video_decode_queue`, `VK_KHR_video_maintenance1`,
  `VK_KHR_video_maintenance2`, `VK_KHR_synchronization2`, `VK_KHR_timeline_semaphore`,
  `VK_EXT_image_drm_format_modifier`, `VK_EXT_external_memory_dma_buf`, `VK_KHR_external_memory_fd` and
  `VK_KHR_external_semaphore_fd`, and the codec extensions of the profiles to offer. The device must
  decode into images with a DRM format modifier that exports as a dma-buf. With
  `VK_EXT_physical_device_drm` the driver finds the GPU of the DRM node libva opens; without it, set
  `VULKAN_VA_DEVICE_UUID`. Check with `vulkaninfo | grep -E 'VK_KHR_video|drm'`.
- The dependencies `vulkan-va-driver` declares: `vulkan-loader`, `libstdc++`, `glibc`, and SPIRV-Tools
  (`libSPIRV-Tools.so`, `libSPIRV-Tools-opt.so`, from `spirv-tools-libs`), which these distributions
  ship as shared libraries. On Enterprise Linux, `spirv-tools-libs` is in CRB: enable CRB (and EPEL for
  `libva-utils`) before installing.

## Installing and selecting the driver

```bash
sudo dnf install ./vulkan-va-driver-0.1.0-1.<dist>.<arch>.rpm    # and, for the tools, ./vulkan-va-driver-tools-0.1.0-1.<dist>.<arch>.rpm
LIBVA_DRIVER_NAME=vulkan vainfo --display drm --device /dev/dri/renderD128
```

On Enterprise Linux 9 and 10: `sudo dnf install epel-release && sudo dnf config-manager --set-enabled crb`
first. `LIBVA_DRIVER_NAME=vulkan` selects the driver for any VA client. The driver version line names
the Vulkan device: `Vulkan Video VA-API driver 0.1.0 for <device> (<Vulkan driver>)`.

## Known limitations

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
access, with `rpmbuild`, and then, in a fresh container:

- the device-free tests ran in `%check` (`ctest -L device-free`, 17 tests, all passed);
- both packages installed, and `vulkan_drv_video.so` and `vulkan_capture_drv_video.so` were found in
  libva's driver directory (`pkg-config --variable=driverdir libva`);
- `readelf -d`: no RPATH or RUNPATH; the driver needs libc, libm, libstdc++, libgcc_s and SPIRV-Tools,
  and loads the Vulkan loader at run time; only `__vaDriverInit_1_0` and `__vaDriverInit_1_<N>` are
  exported;
- `strings` on the driver, the capture driver and the tools: no path of the build machine; source
  file names appear relative to the source tree;
- rpmlint: no errors. The warnings are `invalid-url` for the source tarball, which is made from the
  source tree; on Fedora 42, `specfile-warning` for the container's missing `en_US.UTF-8` locale; on
  Enterprise Linux 9, rpmlint 1.11 also does not know SPDX license names and cannot check URLs
  without network access;
- `LIBVA_DRIVER_NAME=vulkan vainfo` (on Enterprise Linux 10, whose EPEL has no `vainfo`, a short client
  making the same libva calls): libva loads the driver, which reports that the container has no Vulkan
  device; with `LIBVA_DRIVER_NAME=vulkan_capture` the capture driver initializes.

The arm64 (aarch64) packages were built and checked the same way, in arm64 containers that ran
under qemu-user emulation on an x86-64 machine. The containers have no GPU: decode and encode on a
GPU are not part of these checks.

## SHA256

| File | Bytes | SHA256 |
|---|---|---|
| `fedora-42-x86_64/vulkan-va-driver-0.1.0-1.fc42.x86_64.rpm` | 1603702 | `89cd2df41d0745366ab7d86a65c5b1a8ae29fadfe5466b555537bcbd925cbbde` |
| `fedora-42-x86_64/vulkan-va-driver-tools-0.1.0-1.fc42.x86_64.rpm` | 1954333 | `4680503772d5475c98635e0a7d5b2ccb512cd90dad658b074c406b393ab545bb` |
| `fedora-42-aarch64/vulkan-va-driver-0.1.0-1.fc42.aarch64.rpm` | 1489960 | `b6684a2c2c09c2830bd18d7a8dccc2f8d111347476f4c22cfdfde06c3baaf2ce` |
| `fedora-42-aarch64/vulkan-va-driver-tools-0.1.0-1.fc42.aarch64.rpm` | 1817112 | `1f159e24b1eecaac61f6bf48113d4f49c80672ab39ac22943728ea5bd7d861b8` |
| `el9-x86_64/vulkan-va-driver-0.1.0-1.el9.x86_64.rpm` | 1547767 | `1f3d879030ca1f77e254c65fc175e889416ae219588f38cc1338d1f257a0093c` |
| `el9-x86_64/vulkan-va-driver-tools-0.1.0-1.el9.x86_64.rpm` | 1860689 | `e9091bea120c5f4d3f622c1d511bc3d1297e597c623e7efcb9b5a56db20408c8` |
| `el9-aarch64/vulkan-va-driver-0.1.0-1.el9.aarch64.rpm` | 1511405 | `e7599fafb31625d8c7730fc6a226672afa4aa44db04af88e6594b162b94987ca` |
| `el9-aarch64/vulkan-va-driver-tools-0.1.0-1.el9.aarch64.rpm` | 1808897 | `c4080674129cdd6c80508ef73d40835a324bbf93da2411cd7170ea6df84b3a8c` |
| `el10-x86_64/vulkan-va-driver-0.1.0-1.el10.x86_64.rpm` | 1635710 | `cffcd318255559d382e2560816e56dcded55d21ecd1e235ad1aa510172ca0237` |
| `el10-x86_64/vulkan-va-driver-tools-0.1.0-1.el10.x86_64.rpm` | 1987850 | `8cc53864d818e7d58cfd2c4b93d713299558bd5a787cb9c6e0d3c2598c1812d3` |
| `el10-aarch64/vulkan-va-driver-0.1.0-1.el10.aarch64.rpm` | 1556976 | `082c16bc734d50810bc1d462d7b1a00986013148a55b13068281ee2822ce3af4` |
| `el10-aarch64/vulkan-va-driver-tools-0.1.0-1.el10.aarch64.rpm` | 1887292 | `069c1752ba218d075c0f57534e86384a428dd7820cfab36824e002b8aec2830e` |
