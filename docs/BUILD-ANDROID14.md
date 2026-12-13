# Building the Android 14 FZ-M1 ROM

The Android 14 build is Bliss Bass (LineageOS 21 for x86) plus the patches in `android14/patches/`. Each folder there
is a project path in the Android tree, and its patches go on in order with `git am`.

## What you need

- Linux x86_64 with about 400 GB free disk. With 16 GB RAM, add swap: Soong's analysis step is killed
  without it.
- `repo`, and the usual AOSP host packages. Some hosts also need `libncurses.so.5` and `libtinfo.so.5` in
  `out/host/linux-x86/lib64`.
- About 2.5 hours for a first build on a 16-core, 64 GB machine; incremental builds take minutes.

## Steps

```sh
mkdir src && cd src
repo init -u https://github.com/Bliss-Bass/lineage_bass_android.git -b lineage-21.0
repo sync -c -j8 -m /path/to/fzm1-android/android14/manifest.xml   # pinned state
(cd bootable/aaropa && bash ./download.sh)        # installer prebuilts
/path/to/fzm1-android/android14/apply.sh "$PWD"   # all FZ-M1 patches
source build/envsetup.sh
lunch lineage_x86_64_tablet-ap2a-userdebug
m iso_img
```

`manifest.xml` pins every project to the exact upstream commit the patches were made against. All 100 patches
were test-applied on that state with `git am --3way`.

## Notes

- **Security updates:** the pinned state is the base the patches were made on. Monthly LineageOS security
  merges aren't part of this repository. Merge them on top if you need a current security patch level.
- **ARM apps:** the build can include an ARM translation layer (`USE_LIBNDK_TRANSLATION_NB`) when
  `vendor/google/emu-x86` provides one. That comes from Google's emulator image and isn't redistributable, so it
  isn't here. Without it, ARM-only apps won't install.
- **Google Play:** `fzm1/gapps.mk` adds a minimal Google Play only when `vendor/gapps` (MindTheGapps) is in the
  tree. Without it, the build has no Google apps.
- **Time zone:** the default time zone is Europe/Lisbon (otherwise Android starts at Pacific/Midway when there is no
  network time zone). Change `persist.sys.timezone` in the device tree if you build for elsewhere.
- **Kernel:** `kernel/x86/zenith` (android-generic kernel-zenith, 6.18) with the FZ-M1 patches, and the
  `fzm1_defconfig` config added by one of them. It includes KernelSU v3.3.1 (a submodule; `apply.sh` fetches
  its full history so the version matches the manager app).
