#!/bin/sh
# Build libfzm1-ril.so (AOSP 12 reference-ril + Sierra EM7305 changes) with the NDK, linked against the
# tablet's own libril/librilutils/libcutils (devlibs/, pulled from /vendor/lib64 and /system/lib64).
B=${NDK:?set NDK to an Android NDK 27.1 folder}/toolchains/llvm/prebuilt/linux-x86_64/bin
cd "$(dirname "$0")" || exit 1
$B/x86_64-linux-android31-clang -shared -fPIC -O2 -DNDEBUG -D_GNU_SOURCE -DRIL_SHLIB -Wall -Wno-unused-variable \
	-Wno-unused-function -Wno-unused-parameter -Ishim -I../aosp-ril/include \
	-o libfzm1-ril.so reference-ril.c atchannel.c misc.c at_tok.c \
	-Ldevlibs -lril -lrilutils -lcutils -llog -Wl,--no-undefined -Wl,-soname,libfzm1-ril.so
