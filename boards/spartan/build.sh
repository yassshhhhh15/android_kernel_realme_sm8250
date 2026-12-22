#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build the Image for 21623 and 21733 with the camera and video modules inside.
# They are loaded once /data is mounted (CONFIG_MODULE_LATE_RAMDISK), so nothing
# has to be stored on the phone.
set -euo pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
export OPLUS_TARGET=spartan BUILD_MODE=${BUILD_MODE:-fast}
export KERNEL_OUT=${KERNEL_OUT:-$ROOT/out/spartan}
STAGE=$KERNEL_OUT/late_modules
mkdir -p "$STAGE"
cd "$ROOT"

cat > "$STAGE/initramfs.list" <<EOF
dir /dev 0755 0 0
nod /dev/console 0600 0 0 c 5 1
EOF
echo "CONFIG_INITRAMFS_SOURCE=\"$STAGE/initramfs.list\"" > "$STAGE/initramfs.fragment"
export EXTRA_FRAGMENT=$STAGE/initramfs.fragment

./build.sh core --single-dtb
KDIR=$KERNEL_OUT MODULES_OUT=$KERNEL_OUT/dlkm ./build.sh modules

# The modules need the kernel above, so link the Image again with them inside.
: > "$STAGE/modules.list"
{
	echo "dir /late_modules 0755 0 0"
	echo "file /late_modules/modules.list $STAGE/modules.list 0644 0 0"
	for m in msm-vidc camera; do
		llvm-strip --strip-debug -o "$STAGE/$m.ko" "$KERNEL_OUT/dlkm/spartan/$m.ko"
		echo "$m.ko" >> "$STAGE/modules.list"
		echo "file /late_modules/$m.ko $STAGE/$m.ko 0644 0 0"
	done
} >> "$STAGE/initramfs.list"
make O="$KERNEL_OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 -j"$(nproc)" Image
ls -lh "$STAGE"/*.ko "$KERNEL_OUT/arch/arm64/boot/Image"
