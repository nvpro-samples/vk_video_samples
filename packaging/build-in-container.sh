#!/usr/bin/env bash
# Copyright 2026 NVIDIA Corporation.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#    http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Builds the .deb or .rpm packages of the VA-API driver from this source tree in a container
# (packaging/README.md).
#
#   packaging/build-in-container.sh [options] <image> <output directory>
#
#   <image>             debian:12, debian:13, ubuntu:24.04, fedora:42, almalinux:9, ... (Debian and
#                       Ubuntu images build .deb packages; Fedora, AlmaLinux and Rocky Linux images
#                       .rpm packages, the last two with EPEL and CRB enabled)
#   <output directory>  absolute path; receives sources/, build-<image>-<arch>-<time>/ and the logs
#
#   --arch A            amd64 (the default) or arm64: the architecture of the image and the packages.
#                       arm64 on an x86-64 machine runs under qemu-user (binfmt_misc), and is slow
#   --jobs N            parallel compile jobs (default: the number of processors)
#   --check             after the build: install the packages in a fresh container, list them, check
#                       the driver's dynamic section, run lintian or rpmlint, and load the driver with
#                       vainfo (no GPU: the driver prints why it cannot initialize)
#   --vulkan-headers F  the Vulkan-Headers release tarball; downloaded when not given
#   --keep-image        keep the image with the build dependencies
#   --no-dep-versions   install the build dependencies without their version constraints and build
#                       with dpkg-buildpackage -d, to see the configure step's own message on a
#                       distribution whose packages are too old (Ubuntu 22.04's libva)
#
# Network access is needed for the image with the build dependencies only: the package build and the
# checks run with --network none.

set -euo pipefail

usage() {
    sed -n '/^#   packaging/,/^# checks run/p' "$0" | sed 's/^# \{0,1\}//'
    exit 2
}

CHECK=0
ARCH=amd64
JOBS="$(nproc)"
KEEP_IMAGE=0
NO_DEP_VERSIONS=0
VULKAN_HEADERS_TARBALL=""
while [[ $# -gt 0 && "$1" == --* ]]; do
    case "$1" in
        --check) CHECK=1 ;;
        --arch) ARCH="$2"; shift ;;
        --jobs) JOBS="$2"; shift ;;
        --keep-image) KEEP_IMAGE=1 ;;
        --no-dep-versions) NO_DEP_VERSIONS=1 ;;
        --vulkan-headers) VULKAN_HEADERS_TARBALL="$2"; shift ;;
        *) usage ;;
    esac
    shift
done
[[ $# -eq 2 ]] || usage
IMAGE="$1"
OUT="$2"
[[ "$OUT" == /* ]] || { echo "the output directory must be an absolute path" >&2; exit 2; }

SRC="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NAME=vulkan-va-driver
VERSION="$(sed -n 's/^#define VKVA_VERSION_STRING "\(.*\)"/\1/p' "$SRC/vk_video_vaapi/src/core/VkVaDriver.h")"
VH_VERSION="$(sed -n 's/^%global vulkan_headers_version \([0-9.]*\)$/\1/p' "$SRC/packaging/rpm/$NAME.spec")"
[[ -n "$VERSION" && -n "$VH_VERSION" ]] || { echo "cannot read the driver or Vulkan-Headers version" >&2; exit 1; }

case "$IMAGE" in
    debian:*|ubuntu:*) FAMILY=deb ;;
    fedora:*) FAMILY=rpm; EL=0 ;;
    almalinux:*|rockylinux:*|rockylinux/rockylinux:*) FAMILY=rpm; EL=1 ;;
    *) echo "unknown image family: $IMAGE (debian, ubuntu, fedora, almalinux or rockylinux)" >&2; exit 2 ;;
esac
case "$ARCH" in
    amd64|arm64) PLATFORM="linux/$ARCH" ;;
    *) echo "unknown architecture: $ARCH (amd64 or arm64)" >&2; exit 2 ;;
esac
TAG="$(echo "$IMAGE" | tr ':/' '--')"
DEPS_IMAGE="vkva-pkg-deps:$TAG-$ARCH"
STAMP="$(date +%Y%m%d-%H%M%S)"
BUILD="$OUT/build-$TAG-$ARCH-$STAMP"

# The base image of the architecture, under a tag of its own: Docker's image store keeps one platform
# per tag, so a pull of the other platform of $IMAGE would change what $IMAGE names.
BASE_IMAGE="vkva-base:$TAG-$ARCH"
if ! docker image inspect "$BASE_IMAGE" > /dev/null 2>&1; then
    docker pull -q --platform "$PLATFORM" "$IMAGE" > /dev/null
    docker tag "$IMAGE" "$BASE_IMAGE"
fi
[[ "$(docker image inspect --format '{{.Architecture}}' "$BASE_IMAGE")" == "$ARCH" ]] ||
    { echo "$BASE_IMAGE is not $ARCH" >&2; exit 1; }

mkdir -p "$OUT/sources" "$BUILD"

# The sources: the tracked and untracked (not ignored) files of the checkout, dated at its last
# commit, without the released packages (packaging/releases/), and the Vulkan headers.
MTIME="$(git -C "$SRC" log -1 --format=%ct)"
ORIG="$OUT/sources/${NAME}_${VERSION}.orig.tar.xz"
VH_ORIG="$OUT/sources/${NAME}_${VERSION}.orig-vulkan-headers.tar.gz"
git -C "$SRC" ls-files -co --exclude-standard -z -- . ':!packaging/releases' |
    tar -C "$SRC" --sort=name --owner=0 --group=0 --numeric-owner --mtime=@"$MTIME" \
        --transform "s,^,${NAME}-${VERSION}/," --null -T - -cJf "$ORIG.$$.tmp"
# Each run writes its own temporary file and renames it into place, so that runs in parallel (one per
# image and architecture) never read a tarball another run is writing.
mv "$ORIG.$$.tmp" "$ORIG"
if [[ -n "$VULKAN_HEADERS_TARBALL" ]]; then
    cp "$VULKAN_HEADERS_TARBALL" "$VH_ORIG.$$.tmp"
    mv "$VH_ORIG.$$.tmp" "$VH_ORIG"
elif [[ ! -f "$VH_ORIG" ]]; then
    curl -fsSL -o "$VH_ORIG.$$.tmp" "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v${VH_VERSION}.tar.gz"
    mv "$VH_ORIG.$$.tmp" "$VH_ORIG"
fi
[[ "$(tar -tzf "$VH_ORIG" | sed -n 1p)" == "Vulkan-Headers-${VH_VERSION}/" ]] ||
    { echo "$VH_ORIG is not Vulkan-Headers ${VH_VERSION}" >&2; exit 1; }

# The image with the build dependencies, from debian/control or the spec, and the check tools.
CTX="$BUILD/context"
mkdir -p "$CTX"
if [[ $FAMILY == deb ]]; then
    mkdir -p "$CTX/src/debian"
    if [[ $NO_DEP_VERSIONS == 1 ]]; then
        sed 's/ *([<>=]* *[0-9][^)]*)//g' "$SRC/packaging/debian/control" > "$CTX/src/debian/control"
    else
        cp "$SRC/packaging/debian/control" "$CTX/src/debian/control"
    fi
    cat > "$CTX/Dockerfile" <<EOF
FROM $BASE_IMAGE
ENV DEBIAN_FRONTEND=noninteractive
COPY src /src
RUN apt-get update && \\
    apt-get install -y --no-install-recommends build-essential dpkg-dev lintian vainfo xz-utils && \\
    apt-get build-dep -y /src && \\
    rm -rf /var/lib/apt/lists/*
EOF
else
    cp "$SRC/packaging/rpm/$NAME.spec" "$CTX/$NAME.spec"
    # Enterprise Linux has glslang-devel and spirv-tools-devel in CRB, rpmlint and libva-utils in
    # EPEL; where an EPEL release has no libva-utils, the checks load the driver without vainfo.
    REPOS=""
    if [[ $EL == 1 ]]; then
        REPOS="dnf -y install epel-release dnf-plugins-core && dnf config-manager --set-enabled crb &&"
    fi
    cat > "$CTX/Dockerfile" <<EOF
FROM $BASE_IMAGE
COPY $NAME.spec /src/$NAME.spec
RUN $REPOS dnf -y install rpm-build rpmlint binutils xz python3 'dnf-command(builddep)' && \\
    (dnf -y install libva-utils || echo 'no libva-utils: no vainfo') && \\
    dnf -y builddep /src/$NAME.spec && \\
    dnf clean all
EOF
fi
echo "== dependencies image $DEPS_IMAGE"
docker build --platform "$PLATFORM" -t "$DEPS_IMAGE" "$CTX" > "$BUILD/deps.log" 2>&1 ||
    { tail -20 "$BUILD/deps.log"; echo "installing the build dependencies failed: $BUILD/deps.log" >&2; exit 1; }

cleanup() {
    if [[ $KEEP_IMAGE == 0 ]]; then
        docker rmi "$DEPS_IMAGE" > /dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

# The package build, offline, as the calling user. The containers see the output directory as /out,
# so that no path of this machine reaches the build.
C_BUILD="/out/${BUILD#"$OUT"/}"
C_ORIG="/out/${ORIG#"$OUT"/}"
C_VH_ORIG="/out/${VH_ORIG#"$OUT"/}"
RUN=(docker run --rm --platform "$PLATFORM" --network none -e HOME=/tmp -v "$OUT:/out")
echo "== build in $BUILD"
if [[ $FAMILY == deb ]]; then
    DPKG_FLAGS="-us -uc -j$JOBS"
    [[ $NO_DEP_VERSIONS == 1 ]] && DPKG_FLAGS="$DPKG_FLAGS -d"
    "${RUN[@]}" --user "$(id -u):$(id -g)" "$DEPS_IMAGE" bash -euxc "
        cd '$C_BUILD'
        cp '$C_ORIG' '$C_VH_ORIG' .
        tar -xJf $(basename "$ORIG")
        mkdir $NAME-$VERSION/vulkan-headers
        tar -xzf $(basename "$C_VH_ORIG") --strip-components=1 -C $NAME-$VERSION/vulkan-headers
        cp -a $NAME-$VERSION/packaging/debian $NAME-$VERSION/debian
        cd $NAME-$VERSION
        dpkg-buildpackage $DPKG_FLAGS
    " > "$BUILD/build.log" 2>&1 || { tail -30 "$BUILD/build.log"; echo "the build failed: $BUILD/build.log" >&2; exit 1; }
else
    "${RUN[@]}" --user "$(id -u):$(id -g)" "$DEPS_IMAGE" bash -euxc "
        mkdir -p '$C_BUILD/rpmbuild/SOURCES' '$C_BUILD/rpmbuild/SPECS'
        cp '$C_ORIG' '$C_BUILD/rpmbuild/SOURCES/$NAME-$VERSION.tar.xz'
        cp '$C_VH_ORIG' '$C_BUILD/rpmbuild/SOURCES/vulkan-headers-$VH_VERSION.tar.gz'
        tar -xJOf '$C_ORIG' $NAME-$VERSION/packaging/rpm/$NAME.spec > '$C_BUILD/rpmbuild/SPECS/$NAME.spec'
        rpmbuild --define '_topdir $C_BUILD/rpmbuild' --define '_smp_ncpus_max $JOBS' -ba '$C_BUILD/rpmbuild/SPECS/$NAME.spec'
    " > "$BUILD/build.log" 2>&1 || { tail -30 "$BUILD/build.log"; echo "the build failed: $BUILD/build.log" >&2; exit 1; }
fi
echo "== packages"
if [[ $FAMILY == deb ]]; then
    ls -l "$BUILD"/*.deb
else
    ls -l "$BUILD"/rpmbuild/RPMS/*/*.rpm "$BUILD"/rpmbuild/SRPMS/*.rpm
fi

[[ $CHECK == 1 ]] || exit 0

# The checks, offline, as root in a fresh container: install, list, dynamic section, lint, vainfo.
# vainfo needs a DRM device, and the container has none: libva accepts /dev/null as one when sysfs
# has /sys/dev/char/1:3/device/drm (a directory mounted over the container's /sys/dev/char) and
# /dev/dri/renderD3 exists. It then loads the driver, which finds no Vulkan device and says so.
echo "== checks"
mkdir -p "$BUILD/fake-sysfs/1:3/device/drm"
# Without vainfo, the same through libva's API: vaGetDisplayDRM, vaInitialize, the vendor string.
cat > "$BUILD/context/va_load.py" <<'EOF'
import ctypes, os, sys
va = ctypes.CDLL("libva.so.2")
va_drm = ctypes.CDLL("libva-drm.so.2")
va_drm.vaGetDisplayDRM.restype = ctypes.c_void_p
va_drm.vaGetDisplayDRM.argtypes = [ctypes.c_int]
va.vaInitialize.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int)]
va.vaQueryVendorString.restype = ctypes.c_char_p
va.vaQueryVendorString.argtypes = [ctypes.c_void_p]
va.vaErrorStr.restype = ctypes.c_char_p
va.vaTerminate.argtypes = [ctypes.c_void_p]
display = va_drm.vaGetDisplayDRM(os.open(sys.argv[1], os.O_RDWR))
if not display:
    sys.exit("vaGetDisplayDRM failed")
major, minor = ctypes.c_int(), ctypes.c_int()
status = va.vaInitialize(display, ctypes.byref(major), ctypes.byref(minor))
if status != 0:
    sys.exit("vaInitialize failed: " + va.vaErrorStr(status).decode())
print("VA-API %d.%d, driver version: %s" % (major.value, minor.value, va.vaQueryVendorString(display).decode()))
va.vaTerminate(display)
EOF
if [[ $FAMILY == deb ]]; then
    CHECKS="
        dpkg -i $C_BUILD/va-driver-vulkan_*.deb $C_BUILD/va-driver-vulkan-tools_*.deb
        DRIVERDIR=\$(pkg-config --variable=driverdir libva)
        echo \"libva driverdir: \$DRIVERDIR\"
        dpkg -L va-driver-vulkan va-driver-vulkan-tools | sort
        test -f \$DRIVERDIR/vulkan_drv_video.so
        test -f \$DRIVERDIR/vulkan_capture_drv_video.so
        dpkg-deb -I $C_BUILD/va-driver-vulkan_*.deb | sed -n '/Package:/,\$p'
        lintian --version
        lintian -I --pedantic $C_BUILD/*.changes || true
    "
else
    CHECKS="
        rpm -ivh $C_BUILD/rpmbuild/RPMS/*/$NAME-$VERSION-*.rpm $C_BUILD/rpmbuild/RPMS/*/$NAME-tools-$VERSION-*.rpm
        DRIVERDIR=\$(pkg-config --variable=driverdir libva)
        echo \"libva driverdir: \$DRIVERDIR\"
        rpm -ql $NAME $NAME-tools
        test -f \$DRIVERDIR/vulkan_drv_video.so
        test -f \$DRIVERDIR/vulkan_capture_drv_video.so
        rpm -qi $NAME; rpm -q --requires --provides $NAME
        rpmlint --version
        rpmlint $C_BUILD/rpmbuild/SPECS/$NAME.spec $C_BUILD/rpmbuild/RPMS/*/*.rpm $C_BUILD/rpmbuild/SRPMS/*.rpm || true
    "
fi
"${RUN[@]}" -v "$BUILD/fake-sysfs:/sys/dev/char:ro" "$DEPS_IMAGE" bash -euc "
    $CHECKS
    for f in \$DRIVERDIR/vulkan_drv_video.so \$DRIVERDIR/vulkan_capture_drv_video.so; do
        echo \"== readelf -d \$f\"
        readelf -d \$f | grep -E 'NEEDED|RPATH|RUNPATH|FLAGS' || true
        if readelf -d \$f | grep -qE 'RPATH|RUNPATH'; then echo 'FAIL: RPATH or RUNPATH present'; exit 1; fi
        echo \"exported: \$(nm -D --defined-only \$f | awk '{print \$3}' | tr '\n' ' ')\"
    done
    # No GPU here: libva opens the driver with /dev/null as its DRM file descriptor, and the driver
    # reports why it cannot initialize. The capture driver needs no GPU and lists its configurations.
    mkdir -p /dev/dri
    ln -s /dev/null /dev/dri/renderD3
    if command -v vainfo > /dev/null; then
        LOAD='vainfo --display drm --device /dev/null'
    else
        LOAD='python3 -I $C_BUILD/context/va_load.py /dev/null'
    fi
    echo \"== LIBVA_DRIVER_NAME=vulkan \$LOAD\"
    LIBVA_DRIVER_NAME=vulkan \$LOAD 2>&1 || true
    echo \"== LIBVA_DRIVER_NAME=vulkan_capture \$LOAD\"
    LIBVA_DRIVER_NAME=vulkan_capture \$LOAD 2>&1 | sed -n 1,12p || true
" > "$BUILD/check.log" 2>&1 || { tail -30 "$BUILD/check.log"; echo "the checks failed: $BUILD/check.log" >&2; exit 1; }
echo "checks: $BUILD/check.log"
