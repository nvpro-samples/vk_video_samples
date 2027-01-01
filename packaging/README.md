# Packages of the VA-API driver

`packaging/` builds distribution packages of `vulkan_drv_video.so`, the VA-API driver on Vulkan Video
([vk_video_vaapi/README.md](../vk_video_vaapi/README.md)), from a source checkout of this repository:

| Directory | Packages |
|---|---|
| `debian/` | Debian and Ubuntu: `va-driver-vulkan` (the driver) and `va-driver-vulkan-tools` (the capture driver and the tools), from the source package `vulkan-va-driver`. |
| `rpm/vulkan-va-driver.spec` | Fedora and Enterprise Linux 9 and 10 (AlmaLinux, Rocky Linux, RHEL with EPEL and CRB): `vulkan-va-driver` and `vulkan-va-driver-tools`. |
| `build-in-container.sh` | Builds either set in a container, offline once the build dependencies are installed. |
| `releases/<version>/` | Released packages per target, with their checksums and release notes. The source tarballs leave this directory out. |

The version is the driver's, `VKVA_VERSION_STRING` in `vk_video_vaapi/src/core/VkVaDriver.h` (0.1.0).

## What is installed where

| File | Package | Directory |
|---|---|---|
| `vulkan_drv_video.so` | `va-driver-vulkan`, `vulkan-va-driver` | libva's driver directory, `pkg-config --variable=driverdir libva`: `/usr/lib/<multiarch triplet>/dri` on Debian and Ubuntu, `/usr/lib64/dri` on Fedora and Enterprise Linux |
| `vulkan_capture_drv_video.so` | `-tools` | the same directory |
| `vkva-device-probe`, `vkva-encode-device`, `vkva-trace-dump`, `vkva-references-replay`, `vkva-packet-trace`, `vkva-encode-replay`, `vkva-decode-lists` | `-tools` | `/usr/bin`, with a man page each (`packaging/man/`) |

The driver links glslang and SPIRV-Tools statically, and libstdc++ and libc dynamically. It loads the
Vulkan loader (`libvulkan.so.1`) with `dlopen`, so the packages depend on it explicitly
(`libvulkan1`, `vulkan-loader`), and it never links libva: libva loads it. It needs a Vulkan driver
with the Khronos video extensions at run time (the Requirements of `vk_video_vaapi/README.md`). The
installed files carry no RPATH or RUNPATH.

## Selecting the driver

libva chooses a driver by the kernel driver of the DRM device unless `LIBVA_DRIVER_NAME` names one.
On NVIDIA GPUs that name is `nvidia`, which is `nvidia_drv_video.so` (the nvidia-vaapi-driver
package), so this driver is selected explicitly:

```bash
LIBVA_DRIVER_NAME=vulkan vainfo --display drm --device /dev/dri/renderD128
```

The packages ship only `vulkan_drv_video.so` and `vulkan_capture_drv_video.so`, names that libva derives
from no kernel driver, so they install beside nvidia-vaapi-driver, Mesa's and Intel's VA drivers without
a file conflict and change no client's default driver. `LIBVA_DRIVER_NAME=vulkan_capture` selects the capture driver of the tools
package, which needs no GPU.

## The build

Both packagings configure the driver-only build:

```bash
cmake -DBUILD_VAAPI_DRIVER=ON -DVKVA_DRIVER_ONLY=ON -DVK_VIDEO_SAMPLES_GLSLANG_STATIC=ON \
      -DFETCHCONTENT_FULLY_DISCONNECTED=ON \
      -DFETCHCONTENT_SOURCE_DIR_VULKAN-HEADERS=<unpacked Vulkan-Headers release> ...
```

| Option | Default | Effect |
|---|---|---|
| `VKVA_DRIVER_ONLY` | `OFF` | With `BUILD_VAAPI_DRIVER`: builds the driver, the libraries it links, the capture driver, the tools and the tests of `vk_video_vaapi/`, nothing else (no demos, no sample tests, no encoder library, no FFmpeg, no GLFW); installs into `CMAKE_INSTALL_PREFIX`; and stops at configure when the driver cannot build, for example with libva headers older than 2.17. |
| `VKVA_DRIVER_INSTALL_DIR` | libva's `driverdir` when it is under the prefix, else `<libdir>/dri` | Where the drivers install. |
| `VKVA_TOOLS_INSTALL_DIR` | `<bindir>` | Where the tools install. |
| `FETCHCONTENT_FULLY_DISCONNECTED` | `OFF` | `ON` (debhelper sets it): nothing is downloaded. A dependency that would be fetched stops the configure with a message naming the `FETCHCONTENT_SOURCE_DIR_<NAME>` to set, or the package to install. |
| `FETCHCONTENT_SOURCE_DIR_VULKAN-HEADERS` | empty | An unpacked Vulkan-Headers release: the packages take the one `vulkan_headers_version` names in `rpm/vulkan-va-driver.spec` (1.4.372), which a developer build's pin (`GIT_TAG` in `cmake/FindVulkanAndDependencies.cmake`) does not change. The distributions' Vulkan headers are older than the driver's code needs. |
| `VK_VIDEO_SAMPLES_GLSLANG_STATIC` | `OFF` | `ON`: glslang through its CMake package, with its static archives and SPIRV-Tools. |

The install rules put the driver in the component `driver` and the capture driver and tools in
`tools`; the packages install those two components only, and the tools' man pages from `man/`:

```bash
DESTDIR=<root> cmake --install <build dir> --component driver
DESTDIR=<root> cmake --install <build dir> --component tools
```

The package builds run the tests that need no GPU, `ctest -L device-free`.

## Building in a container

`build-in-container.sh` needs Docker. It writes the source tarball from the checkout (the tracked and
untracked, not ignored, files), downloads the Vulkan-Headers release unless `--vulkan-headers` gives
it, installs the build dependencies of `debian/control` or the spec into an image, and builds as the
calling user with `--network none`:

```bash
packaging/build-in-container.sh --check ubuntu:24.04 /path/to/out
packaging/build-in-container.sh --check debian:12 /path/to/out
packaging/build-in-container.sh --check debian:13 /path/to/out
packaging/build-in-container.sh --check fedora:42 /path/to/out
```

Debian, Ubuntu and Fedora images build from their own repositories; AlmaLinux and Rocky Linux images
enable EPEL and CRB first (glslang-devel and spirv-tools-devel are in CRB).

```bash
packaging/build-in-container.sh --check almalinux:9 /path/to/out
packaging/build-in-container.sh --check almalinux:10 /path/to/out
```

The packages land in `/path/to/out/build-<image>-<time>/` (for RPMs, under `rpmbuild/RPMS/`), with
`build.log`. `--check` installs them in a fresh container and writes `check.log`: the file list, the
driver's dynamic section and exported symbols, lintian or rpmlint, and `vainfo` with each driver (where
the distribution has no vainfo, as EPEL 10, a short Python client makes the same libva calls). The
container has no GPU: the device driver loads and reports that it finds no Vulkan device, and the
capture driver lists its configurations. The image with the build dependencies is removed afterwards
unless `--keep-image` is given.

| Distribution | libva | Result |
|---|---|---|
| Ubuntu 24.04, Debian 12, Debian 13 | 2.20, 2.17, 2.22 | builds |
| Fedora 42, AlmaLinux 9, AlmaLinux 10 | 2.22 | builds |
| Ubuntu 22.04 | 2.14 | refused: `libva-dev (>= 2.17)` cannot be installed; with `--no-dep-versions` the configure stops with `VA-API driver: the libva headers in /usr/include are VA-API 1.14; it needs 1.17 (libva 2.17) or newer.` |

## Building without a container

Debian and Ubuntu, from the top of a checkout, with the build dependencies of `debian/control`
installed (`sudo apt-get build-dep ./` after the copy):

```bash
version=0.1.0
vh=1.4.372      # vulkan_headers_version in packaging/rpm/vulkan-va-driver.spec
git archive --prefix=vulkan-va-driver-$version/ HEAD -- . ":!packaging/releases" | xz > ../vulkan-va-driver_$version.orig.tar.xz
curl -L -o ../vulkan-va-driver_$version.orig-vulkan-headers.tar.gz \
     https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v$vh.tar.gz
cd ..
tar -xJf vulkan-va-driver_$version.orig.tar.xz
mkdir vulkan-va-driver-$version/vulkan-headers
tar -xzf vulkan-va-driver_$version.orig-vulkan-headers.tar.gz --strip-components=1 \
    -C vulkan-va-driver-$version/vulkan-headers
cp -a vulkan-va-driver-$version/packaging/debian vulkan-va-driver-$version/debian
cd vulkan-va-driver-$version && dpkg-buildpackage -us -uc
```

The source format is 3.0 (quilt) with a second upstream tarball, the component `vulkan-headers`, which
`dpkg-source` unpacks into `vulkan-headers/`. `debian/` stays in `packaging/` so that the tree carries
no top-level `debian/` directory; the copy above, or a symbolic link, puts it in place.

Fedora and Enterprise Linux, with `rpm-build` and the spec's build dependencies (`sudo dnf builddep
packaging/rpm/vulkan-va-driver.spec`; on Enterprise Linux enable EPEL and CRB first):

```bash
version=0.1.0
vh=1.4.372
mkdir -p ~/rpmbuild/SOURCES
git archive --prefix=vulkan-va-driver-$version/ HEAD -- . ":!packaging/releases" | xz > ~/rpmbuild/SOURCES/vulkan-va-driver-$version.tar.xz
curl -L -o ~/rpmbuild/SOURCES/vulkan-headers-$vh.tar.gz \
     https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v$vh.tar.gz
rpmbuild -ba packaging/rpm/vulkan-va-driver.spec
```

## Licenses

The sources are Apache-2.0, with files under MIT and BSD-3-Clause, and the Vulkan headers under
Apache-2.0 or MIT: `debian/copyright` lists each, and the spec's `License` tag sums them up.
