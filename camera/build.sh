#!/bin/sh
# Build the FZ-M1 camera parts with the Android NDK 27.1:
#   fzm1camd           (x86_64) atomisp ISP -> v4l2loopback MJPEG bridge + 8 MP still capture
#   libfzm1camshim.so  (x86, 32-bit) LD_PRELOAD for the external camera provider (rear = back camera,
#                      lens keys, zoom, 8 MP JPEG swap)
#   pinch              (x86_64) small zoom helper
# ext/ = libjpeg-turbo headers + the tablet's /system/lib64/libjpeg.so to link against.
# Kernel headers: the atomisp UAPI header from the patched kernel tree (KERNEL=<kernel-zenith + ../kernel/patches>).
set -e
cd "$(dirname "$0")"
T=${NDK:?set NDK to an Android NDK 27.1 folder}/toolchains/llvm/prebuilt/linux-x86_64/bin
K=${KERNEL:?set KERNEL to the patched kernel tree}/drivers/staging/media/atomisp/include
$T/x86_64-linux-android31-clang -O2 -Wall -Wextra -o fzm1camd fzm1camd.c -I$K -Iext/inc -Lext -ljpeg -lm
$T/i686-linux-android31-clang -O2 -shared -fPIC -o libfzm1camshim.so shim/fzm1camshim.c -llog -ldl
$T/x86_64-linux-android31-clang -O2 -Wall -o pinch pinch.c -lm
ls -l fzm1camd libfzm1camshim.so pinch
