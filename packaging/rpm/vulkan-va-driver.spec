# The Khronos Vulkan-Headers release the packages build against: the Debian packaging and
# packaging/build-in-container.sh read it here. The driver-only build takes it through
# FETCHCONTENT_SOURCE_DIR_VULKAN-HEADERS, not the developer build's pin in
# cmake/FindVulkanAndDependencies.cmake.
%global vulkan_headers_version 1.4.372

Name:           vulkan-va-driver
Version:        0.1.0
Release:        1%{?dist}
Summary:        VA-API driver on Vulkan Video

License:        Apache-2.0 AND MIT AND BSD-3-Clause AND (Apache-2.0 OR MIT)
URL:            https://github.com/nvpro-samples/vk_video_samples
# A source tree of vk_video_samples, as packaging/README.md writes it: the driver has no release
# tarball of its own.
Source0:        %{name}-%{version}.tar.xz
Source1:        https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v%{vulkan_headers_version}.tar.gz#/vulkan-headers-%{vulkan_headers_version}.tar.gz

# The driver uses the Vulkan Video extensions of the GPU's Vulkan driver, on Linux.
ExclusiveOS:    linux

BuildRequires:  cmake >= 3.20
BuildRequires:  gcc-c++
BuildRequires:  glslang-devel
BuildRequires:  libva-devel >= 2.17
BuildRequires:  pkgconfig
BuildRequires:  python3
BuildRequires:  spirv-tools-devel
BuildRequires:  vulkan-loader-devel

# The driver loads the Vulkan loader with dlopen, which the automatic dependencies do not see.
Requires:       vulkan-loader%{?_isa}
Supplements:    libva%{?_isa}

%description
A VA-API driver that decodes, encodes and converts video through the Khronos
Vulkan Video extensions of the GPU's Vulkan driver. VA clients such as FFmpeg,
GStreamer and Chromium use it with LIBVA_DRIVER_NAME=vulkan.

Decode: H.264 (8 and 10 bit) in 4:2:0 and 4:2:2, H.265 (8, 10 and 12 bit) in
4:2:0, 4:2:2 and 4:4:4, VP9 and AV1. Encode: H.264 and H.265 (8 and 10 bit) in
4:2:0, 4:2:2 and 4:4:4, and AV1. Video processing: crop, scale and format
conversion. Each where the Vulkan driver supports it.

%package        tools
Summary:        VA-API driver on Vulkan Video - capture driver and tools
Recommends:     %{name}%{?_isa} = %{version}-%{release}

%description    tools
Debugging aids for the VA-API driver on Vulkan Video: the capture driver, which
records what a VA client sends (LIBVA_DRIVER_NAME=vulkan_capture) and needs no
GPU; commands that read and replay such captures with no GPU; a probe that
prints the VA capabilities of a GPU; and a command that encodes a capture on a
GPU. Each command has a manual page.

%prep
%autosetup -n %{name}-%{version}
mkdir vulkan-headers
tar -xzf %{SOURCE1} --strip-components=1 -C vulkan-headers

%build
# The distribution's flags, and __FILE__ (assertions, log messages) relative to the source tree, so
# that the binaries do not name the directory they were built in. -fmacro-prefix-map leaves the
# debug information to rpm's debugedit, which moves its paths to /usr/src/debug.
export CFLAGS="%{optflags} -fmacro-prefix-map=$PWD=."
export CXXFLAGS="%{optflags} -fmacro-prefix-map=$PWD=."
# The driver-only build (VKVA_DRIVER_ONLY) with nothing downloaded: the Vulkan headers from Source1,
# glslang from glslang-devel, linked statically through its CMake package.
%cmake \
    -DBUILD_VAAPI_DRIVER=ON \
    -DVKVA_DRIVER_ONLY=ON \
    -DVK_VIDEO_SAMPLES_GLSLANG_STATIC=ON \
    -DFETCHCONTENT_FULLY_DISCONNECTED=ON \
    -DFETCHCONTENT_SOURCE_DIR_VULKAN-HEADERS=$PWD/vulkan-headers
%cmake_build

%install
# Only the driver and tools components: the tree's other install rules (the parser and decoder
# libraries) are not part of these packages.
DESTDIR=%{buildroot} cmake --install %{__cmake_builddir} --component driver
DESTDIR=%{buildroot} cmake --install %{__cmake_builddir} --component tools
install -d %{buildroot}%{_mandir}/man1
install -p -m 644 packaging/man/*.1 %{buildroot}%{_mandir}/man1/

%check
# The tests that need no GPU. ctest itself: the %%ctest macro of RHEL 9 takes no ctest options.
ctest --test-dir %{__cmake_builddir} --output-on-failure -L device-free

%files
%license LICENSE
%doc vk_video_vaapi/README.md
%{_libdir}/dri/vulkan_drv_video.so

%files tools
%license LICENSE
%doc packaging/README.md
%{_libdir}/dri/vulkan_capture_drv_video.so
%{_bindir}/vkva-*
%{_mandir}/man1/vkva-*.1*

%changelog
* Sun Dec 20 2026 NVPRO Samples Maintainers <maintainer@example.invalid> - 0.1.0-1
- Initial packaging of the VA-API driver on Vulkan Video.
