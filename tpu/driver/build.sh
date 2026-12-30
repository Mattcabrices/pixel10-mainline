#!/bin/sh
# Build iif.ko and buenos.ko: build.sh KERNEL_PIXEL KERNEL_SOURCE KERNEL_OUTPUT NEW_FOLDER   (absolute paths)
# KERNEL_PIXEL is a checkout of GrapheneOS/kernel_pixel at 403e5e7e8c50cd38dea34329548f319c3dd7060e.
# Kernel: the patches in patches/kernel, then tpu/kernel, with CONFIG_DMABUF_DEBUG off.
set -e
[ $# = 4 ] || { sed -n 2,4p "$0"; exit 1; }
[ ! -e "$4" ] || { echo "$4 already exists"; exit 1; }
here=$(cd "$(dirname "$0")" && pwd); g=$1/private/google-modules
mkdir -p "$4"
cp -r "$g/edgetpu/buenos/drivers/edgetpu" "$4/edgetpu"
cp -r "$g/iif" "$4/iif"
cp -r "$here/compat" "$here/Kbuild" "$here/config.fixed.h" "$here/goog-mba-cpm-iface.h" "$4/"
for p in "$here"/000*.patch; do patch -d "$4" -p1 -F0 < "$p"; done
make -C "$2" O="$3" M="$4" ARCH=arm64 LLVM=1 ${LOCALVERSION:+LOCALVERSION="$LOCALVERSION"} -j"${JOBS:-8}" modules
