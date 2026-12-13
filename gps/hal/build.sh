#!/bin/bash
# Build gps.qmi.so (x86_64 Android, legacy GPS HAL) with the NDK on the project drive.
# Headers: aosp-include/ = hardware/libhardware android12-release; stub-include/ = empty system headers.
NDK=${NDK:?set NDK to an Android NDK 27.1 folder}
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/x86_64-linux-android31-clang
cd "$(dirname "$0")" || exit 1
$CC -O2 -Wall -Wextra -fPIC -shared -fvisibility=hidden -Iaosp-include -Iaosp-include/hardware -Istub-include \
	-o gps.qmi.so gps_qmi.c -llog -lm -Wl,-soname,gps.qmi.so
