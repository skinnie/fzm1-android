#!/bin/bash
# Build the QMI tools as static x86_64 Android binaries with the NDK on the project drive.
NDK=${NDK:?set NDK to an Android NDK 27.1 folder}
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/x86_64-linux-android31-clang
cd "$(dirname "$0")" || exit 1
for src in "${@:-*.c}"; do
	for f in $src; do $CC -O2 -Wall -static -o "${f%.c}" "$f" || exit 1; done
done
