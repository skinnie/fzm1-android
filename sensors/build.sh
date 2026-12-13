#!/bin/bash
# Build sensors.iio.so (Intel IIO sensors HAL, Bliss q10.0 source in src/) for x86_64 Android with the NDK.
# Only change from Bliss: MAX_DEVICES 9 -> 32 and MAX_SENSORS 12 -> 32 in src/common.h, so the FZ-M1's
# magnetometer (iio:device12/13) and inclinometer are seen. inc/ = AOSP libhardware headers + small shims;
# the -include flags stand in for headers the AOSP build environment pulled in implicitly.
NDK=${NDK:?set NDK to an Android NDK 27.1 folder}
CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/x86_64-linux-android31-clang
cd "$(dirname "$0")" || exit 1
SRC="entry.c enumeration.c control.c description.c utils.c transform.c compass-calibration.c matrix-ops.c
     gyro-calibration.c filtering.c discovery.c accel-calibration.c"
$CC -O2 -fPIC -shared -fvisibility=hidden -DLOG_TAG=\"Sensors\" -Wno-missing-field-initializers \
	-include limits.h -include unistd.h -include time.h \
	-Iinc -Iinc/hardware -Isrc $(for f in $SRC; do echo src/$f; done) \
	-o sensors.iio.so -llog -lm -ldl -Wl,--gc-sections -Wl,-soname,sensors.iio.so
