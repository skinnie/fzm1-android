# Android for the Panasonic Toughpad FZ-M1

Android 14 for the **Panasonic Toughpad FZ-M1** (Intel Cherry Trail), with the hardware support this rugged tablet
needs: both cameras, the rear flash, GPS and LTE through the Sierra EM7305 modem, the sensors, the tablet buttons, the
touch panel modes and the battery details. It is built on [Bliss OS](https://blissos.org) (Bliss Bass, LineageOS 21
for x86).

This is **not an official Bliss OS build** and is not supported by BlissLabs. Thanks to BlissLabs, LineageOS and the
Android-x86 / Android-Generic projects for the base system.

## What works

| Part | Status |
|------|--------|
| Rear camera (8 MP photos, autofocus) and front camera (2 MP) | works |
| Rear flash as a torch | works |
| GPS (in the EM7305 modem), XTRA assisted | works, fix in about 4 s |
| Mobile data (EM7305, LTE) | works, tested on one Portuguese network |
| Compass, accelerometer, light sensor | works |
| Tablet buttons | work (the "A" button toggles Do Not Disturb) |
| Touch panel modes: Touch / Glove / Water / Pen | Quick Settings tile |
| Battery temperature, cycle count, health | shown in Settings |
| Wi-Fi with the screen off | stays connected (the tablet doesn't enter deep sleep) |
| Voice calls and SMS | not tested |
| ARM-only apps | need an ARM translation layer, which is not included |

## What's here

| Folder | What |
|--------|------|
| [`docs/HARDWARE.md`](docs/HARDWARE.md) | **Hardware notes**: every component, what was wrong under Linux and how it's fixed. Useful for any Linux on the FZ-M1 |
| [`docs/BUILD-ANDROID14.md`](docs/BUILD-ANDROID14.md) | How to build the Android 14 ROM |
| `android14/` | Patches for the Android 14 tree (one folder per project), pinned manifest, `apply.sh` |
| `kernel/patches/` | The first kernel patches (cameras, binder); the full set is in `android14/patches/kernel/x86/zenith` |
| `acpi/` | DSDT override so the front camera's power-off doesn't kill the rear camera |
| `camera/` | `fzm1camd` camera service and the camera HAL shim |
| `gps/` | `qmigps` (QMI GPS daemon) and the `gps.qmi.so` GPS HAL |
| `ril/`, `sensors/`, `recovery/`, `remix/` | The Android 13 remix: RIL, sensors HAL, FZ-M1 Recovery, ISO remix scripts ([`docs/ANDROID13-REMIX.md`](docs/ANDROID13-REMIX.md)) |
| [`docs/UPSTREAM.md`](docs/UPSTREAM.md) | Bug reports and fixes that Bliss OS, the Linux kernel and AOSP could take |

## Install

Build the ISO yourself ([`docs/BUILD-ANDROID14.md`](docs/BUILD-ANDROID14.md)), write it to a USB stick (dd, or Rufus
in DD mode), boot it from the FZ-M1's boot menu with Secure Boot off, and pick "Installation". **Back up first.** So far
the ROM has been installed on one tablet that already had Bliss OS; a fresh install next to Windows is not tested yet.

## Licences

- Kernel patches: GPL-2.0 (the Linux kernel's licence).
- Patches to Android projects (`android14/patches/`): the licence of the project they apply to (mostly Apache-2.0).
- `ril/`: Apache-2.0 (AOSP reference RIL). `sensors/`: Apache-2.0 (Intel IIO sensors HAL from Bliss).
- `camera/ext/`: libjpeg-turbo headers and library (IJG/BSD). `ril/src/devlibs/`: AOSP libraries (Apache-2.0),
  for linking only.
- Wallpapers: see `remix/stage/system/media/fzm1-wallpapers/CREDITS.txt`. rEFInd theme: rEFInd-calm (MIT).
- Everything else (camera service and shim, GPS, recovery, scripts, documentation): GPL-3.0, like Bliss OS.
  See `LICENSE`.

The camera colour and lens-shading tables are derived from the tablet's Windows camera calibration. No Panasonic or
Intel driver files are included.
