# Panasonic Toughpad FZ-M1 under Linux and Android: hardware notes

These notes cover what was found while bringing Android (Bliss OS 15/16, then an Android 14 build) up on a
Panasonic FZ-M1 (model FZM1V-2, BIOS V2.50L18). Most of it applies to any Linux on this tablet, and some to
other Cherry Trail devices. Each section says what the problem was, what fixes it, and where the fix lives
in this repository.

## The device at a glance

| Part | Chip / ACPI ID | Linux driver | Status |
|------|----------------|--------------|--------|
| SoC | Intel Atom x5-Z8550 (Cherry Trail), GPU 0x22b0 (Gen8) | i915, Mesa **crocus** | works |
| Screen | 1280x800 | i915 | works (linear scanout needed, see Graphics) |
| Touch | Sharp SHRP0001, HID 04DD:991B (I2C HID), 15360x8640 | hid-multitouch | works; panel modes via our daemon |
| Rear camera | OmniVision OV8865 (OVTI8865) + AD5823 focus motor | atomisp + ov8865 + our patches | works, 8 MP stills, autofocus |
| Front camera | OmniVision OV2740 (OVTI2740) | atomisp + ov2740 + our patches | works, 2 MP |
| Rear flash | TI LM3554 (INTCF1C, I2C 0x53) | our `leds-lm3554` | works (torch) |
| PMIC | Crystal Cove+ (CHT CRC), alone on I2C7 (808622C1 UID 7) | intel_pmic_chtcrc + our patches | works |
| Modem | Sierra Wireless EM7305 (USB 1199:9041), LTE + GNSS | qcserial / qmi_wwan | LTE data and GPS work |
| Wi-Fi / Bluetooth | (stock Bliss support) | | works |
| Audio | Realtek RT5645, card `chtrt5645` | snd-soc-sst-cht-bsw-rt5645 | works (UCM HiFi, see Audio) |
| Sensor hub | ISH-style USB hub 8087:0AC2/0AC3 (enumerates twice) | hid-sensor-hub, IIO | works with our sensors HAL |
| Tablet buttons | MAT0035 (`\_SB.TBTN`) | our `fzm1_buttons` | works |
| Battery | ACPI battery + Smart Battery data in EC RAM, pack FZ-VZSU95 | battery + our `fzm1_battery` | temperature, cycles, health |
| eMMC / SD | SDHCI 80860F14:00 (eMMC), 80860F14:02 (microSD) | sdhci-acpi | works (see Storage) |

## Boot

- 64-bit UEFI. Secure Boot must be off for the remix's boot loader.
- The tablet has no keyboard, and GRUB has no touch support. The remix uses **rEFInd**, which can be driven
  with the volume keys and the power button.
- The eMMC is `mmcblk0` or `mmcblk1` depending on the boot and kernel. Never hard-code it: find partitions
  by label or UUID.
- Kernel command line used:
  - `initcall_blacklist=simpledrm_platform_driver_init`: otherwise the hardware composer opens the wrong DRM card
    and the screen stays black (a ROM can instead build simpledrm as a module).
  - `firmware_class.path=/system/vendor/firmware`: where Bliss keeps the atomisp ISP firmware.
  - `atomisp.enable_vcm=1`: autofocus (our AD5823 driver).

## Graphics

- Mesa 26 drives Cherry Trail (device 0x22b0) with **crocus**, not iris. If crocus isn't built, EGL
  quietly falls back to llvmpipe: a slow interface, SystemUI not responding at boot and a hot CPU.
  (`android14/patches/device/...`: "build crocus too")
- **Striped screen:** the hardware composer adds framebuffers without modifiers, so an X-tiled buffer was shown as
  linear. minigbm must allocate linear scanout buffers on Gen8 and older.
  (`android14/patches/external/minigbm`)
- VA-API video decode through `crocus_drv_video` works but caused glitches in some players. The Android 14 build
  sets `media.sf.hwaccel` off by default.

## Cameras

Both cameras sit behind Intel's **atomisp** ISP, which mainline Linux still treats as staging.

- **Kernel patches** (`kernel/patches/`, the same ones in `android14/patches/kernel/x86/zenith`):
  - ipu-bridge/atomisp: sensor IDs and links for OVTI8865 (rear) and OVTI2740 (front);
  - an **AD5823** focus-motor (VCM) driver, used when `atomisp.enable_vcm=1`;
  - **Crystal Cove+ camera power rails** (X285/V18X). Cherry Trail uses a different register map from Bay Trail;
  - atomisp must not restore stale MSI registers, otherwise there are no interrupts and no frames;
  - rear bring-up aids (PMC clock kept on, gmin override, link frequency);
  - ov8865 finer analogue gain steps (less flicker in auto-exposure);
  - `allow_raw`: raw Bayer through S_FMT (off by default).
- **ACPI fix (`acpi/`):** in the stock DSDT, powering the front camera down also cuts a rail the rear camera
  needs. The override sets RCFG from Zero to One. It's loaded as a DSDT override cpio prepended to the initrd.
- **Userspace chain:** atomisp `/dev/video0` (NV12) → `camera/fzm1camd.c` → patched v4l2loopback
  (`/dev/video10` rear, `/dev/video11` front, MJPEG) → Android's external camera HAL.
  - fzm1camd does auto-exposure (50 Hz anti-banding), grey-world white balance, a tone curve, zoom, rotation of
    the front image and autofocus by contrast (through the AD5823).
  - Colour comes from the Windows driver's calibration: black level, white-balance gains, colour matrix and lens
    shading tables (`camera/colour_tables.h`, `camera/shading_tables.h`).
  - **8 MP photos:** the preview stays at 2 MP. For a photo, the camera shim asks fzm1camd for a full-resolution
    still (ISP still-capture mode) and swaps it into the HAL's JPEG, keeping the EXIF data. The ov8865 only writes a
    new mode on runtime resume, so fzm1camd waits for it to power down between modes.
  - `camera/shim/`: a 32-bit LD_PRELOAD shim for the camera provider: rear camera reported as BACK, lens and
    sensor keys (some apps crashed without them), 4x zoom, the 8 MP swap and the torch.
- fzm1camd backs off (0.5 s doubling to 8 s) when an app keeps re-requesting a stream that fails to start.

## Rear flash (LM3554)

There was no driver. `leds-lm3554` registers `white:flash` (LED flash class) with the Windows driver's limits
(torch up to 108 mA, flash up to 960 mA). Power goes through the ACPI `_PS0`/`_PS3` methods. Android's
Flashlight tile drives it through init.

## GPS (inside the EM7305 modem)

- The GNSS receiver is in the Sierra EM7305. The ACPI GPS devices in the DSDT are dead leftovers.
- One-time modem settings (stored in the modem): `GPSENABLE=1` and the XTRA method enabled (PDS 0x51).
- `gps/qmi/qmigps.c` switches the modem to USB configuration 1, talks QMI PDS, and feeds NMEA, XTRA data,
  time and position to `gps/hal/gps_qmi.c` (a legacy GPS HAL, `ro.hardware.gps=qmi`).
- With XTRA and network time, a fix takes about 4 seconds.
- The modem only accepts XTRA data right after it asks for it.
- **Trap:** never send `AT!GPSXTRASTATUS?`. It wedges the AT port until a full power-off.

## Mobile network (EM7305)

- Android 14 refuses HIDL IRadio older than 1.4. The Android 14 build uses the Cuttlefish libril (AIDL radio HALs)
  with `libfzm1-ril`, a reference-ril copy with EM7305 support (`android14/patches/device/...`, `fzm1/ril`).
  `ril/` holds the older Android 13 version.
- LTE data: `AT!SCACT` answers OK but carries no traffic, so data is started over **QMI WDS**
  (`sierra-qmidata`), with the session's real address, gateway and DNS. Tested on a real SIM (MEO, Portugal):
  data on/off works.
- EM7305 quirks handled:
  - `+CGREG` has no access technology on LTE, so use `+CEREG`;
  - `+CGACT` stays 1 on LTE after `AT!SCACT=0`;
  - the LTE bearer shows up in `+CLCC` and must not be reported as a call;
  - a truncated `AT+CSCB` resets the modem;
  - `AT+CICCID` may be missing, so the ICCID is read from EF_ICCID (`AT+CRSM`). Without an ICCID, Android 14 shows no
    subscription;
  - the SIM PIN is changed with `AT+CPWD`.
- `panasonic-laptop` gains `wwan_reset`, which power-cycles the modem through EC RAM 0xA8 (like Panasonic's
  Windows helper). The modem is gone for about 20 s; the GPS daemon re-attaches by itself.

## Sensors

- Bliss's IIO sensors HAL scans only 9 devices and 12 sensors; the FZ-M1 has 14 IIO devices. Rebuilt with room for
  32/32 (`sensors/`, `android14/patches/hardware/intel/libsensors`).
- The sensor hub enumerates twice (8087:0AC2 and 0AC3). `ro.vendor.iio.skip_parent` makes the HAL skip the
  duplicate.
- On newer kernels the hub appears after Bliss's `init.sh` has already picked the keyboard sensor HAL, so the
  ROM sets `ro.hardware.sensors=iio` directly.

## Battery and embedded controller

- The ACPI battery reports no temperature. The BIOS keeps the pack's Smart Battery data in EC RAM:
  - temperature at word 0x3E (0.1 K);
  - cycle count at 0x3C;
  - manufacture date at 0x28 (Smart Battery format);
  - last-full and design capacity at 0x1A/0x12.
- `fzm1_battery` exposes these through the ACPI battery (temperature, cycle count, manufacture date, state of
  health, and health derived from temperature). All reads only.
- `panasonic-laptop`: on the FZ-M1, SINF[0x0A] is the firmware's high-temperature charge limit (0x81 limited,
  0x01 normal), not an eco mode. It's exposed read-only as `charge_limited`.

## Tablet buttons

The EC raises queries `_Q97/_Q98/_Q9B/_Q9C`. The BIOS queues codes in `\_SB.TBTN` (MAT0035) and expects a driver
to read them from `HINF`. `fzm1_buttons` does that: 0x36/0x37 = button 1 down/up (KEY_PROG1), 0x38/0x39 =
button 2 down/up (KEY_PROG2). The volume keys are separate. The Android 14 build maps them to MACRO_1/2;
the "A" button toggles Do Not Disturb.

## Touch panel modes (Touch / Glove / Water / Pen)

The Sharp controller keeps whatever mode Windows last gave it, across reboots. A tablet left in Water mode
stays in Water mode under Linux. `fzm1-touchmode` (in the Android 14 device tree) re-implements Panasonic's
`tpcapi.dll` protocol over hidraw:

- host → device: HID output report 0x06 (64 bytes), with commands tunnelled as `06 00 <n+3> 08 <cmd> 00 <len16> <data>`;
- device → host: HID input report 0x05, `05 01 <n+3> <cmd> <status> <len16> <data>`;
- cmd 0x05 get mode, cmd 0x04 set mode (0 finger, 1 pen+finger, 2 pen, 10 water); 0x02/0x03 system state.

Android keeps the choice in `persist.sys.fzm1.touchmode` and has a Quick Settings tile for it.

## Thermal and the PMIC I2C bus

- Crystal Cove+ has no ACPI thermal opregion handler, so the DPTF skin sensor read -273 °C. The patch adds a
  read-only handler with the register map from the Windows PMIC driver.
- ACPI polls those sensors every 5 s. When the PMIC's I2C bus hung, every poll hit a full timeout (thousands
  per boot), so reads are now cached for 10 s, with a 60 s back-off after an error.
- The PMIC sometimes stops answering (seen after 6.5 minutes and after 35 hours): cameras lose their power rails and
  thermal reads fail until a reboot. `i2c-designware` now recovers the bus itself, driving the controller's
  own pads as GPIOs for up to 9 clock pulses and a STOP. It also runs the bus at 400 kHz with a 300 ns hold
  instead of the 1 MHz / 45 ns from the ACPI tables. Tested by forcing the hang: the bus came back without a reboot.
- thermald config built from the Windows DPTF policy; thermal HAL skin zone = STR1, CPU from coretemp.

## Power and suspend

- Bliss forces s2idle at every screen-off and ignores wake locks, and Wi-Fi drops in s2idle on this tablet.
  The ROMs keep the FZ-M1 awake with the screen off (`sleep.state=none`, set before the first screen-off; Bliss's
  `init.sh` must list the FZM1 product or it blanks the setting).
- Kernel 6.6 and newer answer a oneway binder call to a frozen app with `BR_TRANSACTION_PENDING_FROZEN`, which
  libbinder before Android 14 doesn't know. system_server then logs "Unknown error" and can crash. Our
  binder patch makes that reply opt-in (`binder.report_pending_frozen`).
- lmkd could spin at 100% CPU forever after closing the same socket twice (epoll_wait with maxevents ≤ 0).
  Fixed in `android14/patches/system/memory/lmkd`.

## Storage

- Bliss's fstab rule `/devices/*/80860F*:*/mmc_*` (voldmanaged=sdcard1) matches every Bay Trail / Cherry Trail
  SDHCI controller, including the eMMC (80860F14:00). vold mounted the Windows partition through ntfs-3g and the
  media scanner crawled it (load around 32, apps not responding). The fix narrows the rule to the microSD
  controller, 80860F14:02.
- vold: superfloppy FAT disks (no partition table, e.g. some navigation devices) are mounted whole when the MBR
  gives no usable partition.

## Audio

- Card `chtrt5645`. The UCM HiFi profile is applied at every boot, with the Speaker enabled last.
- The audio HAL opened the output with PCM_NORESTART and looped in underruns (the speaker only rattled until
  audioserver restarted). Fixed in `android14/patches/hardware/libaudio`.

## Windows driver knowledge

Several fixes came from Panasonic's and Intel's Windows drivers and utilities: register maps, limits and
protocols. Those files aren't redistributable and aren't in this repository; only what was learned from them is.
Panasonic's utilities on the recovery image are WIMBoot stubs. The real files are in
`C:\Recovery\Customizations\Apps.ppkg`, a WIM archive that 7-Zip can extract.
