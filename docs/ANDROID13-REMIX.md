# Android 13 remix (Bliss OS 16.9.7)

The first version of this work: an ISO remix of the official Bliss OS 16.9.7 FOSS image, with the FZ-M1 parts added. The Android 14 build (see BUILD-ANDROID14.md) supersedes it, but the remix is kept because it needs no Android source tree.

## What works on top of Bliss OS

| Part | How |
|------|-----|
| Rear camera, 8 MP photos; front camera 2 MP | Kernel 6.18 with atomisp/OV8865/OV2740/AD5823 patches, a camera service (`fzm1camd`) feeding Android's external camera HAL, a HAL shim for 8 MP stills |
| GPS (inside the Sierra EM7305 modem) | `qmigps` (QMI) + GPS HAL `gps.qmi.so`, with XTRA/time assistance; fix in seconds |
| Mobile network (EM7305) | RIL based on the AOSP reference RIL. Tested with a modem simulator only. Real-SIM LTE data (over QMI) came later, in the Android 14 build |
| Compass and inclinometer | Bliss's IIO sensors HAL with larger device limits |
| Front camera off no longer kills the rear | ACPI DSDT override (`acpi/`) |
| Stays connected with the screen off | Bliss's forced suspend disabled; Wi-Fi watchdog |
| Storage | The eMMC is no longer treated as an SD card (Bliss mounted the Windows partition and froze) |
| FZ-M1 Recovery | Small backup/restore tool in the boot menu |

## Install

Write `FZM1-Remix-16.9.7-build<N>.iso` to a USB stick (dd or Rufus in DD mode), boot it from the
FZ-M1's boot menu and pick "Installation". **Installing on a tablet without an earlier Bliss install is
not tested yet.** Back up first.

## Build

Needs Linux, the official `Bliss-v16.9.7-x86_64-OFFICIAL-foss-20241011.iso`, Android NDK 27.1, xorriso,
e2fsprogs (debugfs) and erofs-utils 1.7.

1. **Kernel:** [kernel-zenith](https://github.com/android-generic/kernel-zenith) at commit
   `23388552970f` + `kernel/patches/*.patch` (`git am`), config `kernel/config-6.18-fzm1cam`.
2. **Programs:** `camera/build.sh`, `gps/qmi/build.sh`, `gps/hal/build.sh`, `ril/src/build.sh`,
   `sensors/build.sh`, `recovery/build.sh` (`NDK=` and, for the camera, `KERNEL=` set). Copy the
   results into `remix/stage/` at the paths listed in `remix/rules.txt`.
3. **ISO:** `FLAVOR=public remix/build.sh` (see the top of the script for its input folders).

