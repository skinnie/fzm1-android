# Fixes worth sending upstream

Bliss OS reports go to GitHub https://github.com/BlissOS/bug_reports (issues), or the dev chat
(Matrix #blissos:matrix.org / Telegram t.me/androidgenericpc). Kernel patch: android-generic/kernel-zenith.
Seen on Bliss OS 16.9.7 FOSS (20241011), Panasonic FZ-M1 (Intel Cherry Trail Z8550).

---

## 1. Internal eMMC is mounted as an SD card (vold mounts Windows, tablet freezes)

**Device:** Panasonic FZ-M1 (Cherry Trail), Bliss OS 16.9.7 FOSS, also seen on 15.9.2.

**What happens:** after setup the tablet becomes very slow (load average around 32, apps stuck, ANRs).
vold mounts the internal Windows partition as a "public" SD card via ntfs-3g (with fsck.ntfs at each
mount) and MediaProvider indexes all of it. It also creates `Android/data/...` on the Windows C: drive.

**Cause:** the voldmanaged rule in `/fstab.bliss_x86_64` and `/vendor/etc/fstab.internal.x86`

    /devices/*/80860F*:*/mmc_*   auto  auto  defaults  voldmanaged=sdcard1:auto,encryptable=userdata

matches every Bay Trail / Cherry Trail SDHCI controller (ACPI HID 80860F14), and that includes the eMMC
controller (`80860F14:00` on this tablet). The microSD slot is `80860F14:02`.

**Our fix:** narrow the rule to the SD slot's controller:

    /devices/*/80860F14:02/mmc_*  auto  auto  defaults  voldmanaged=sdcard1:auto,encryptable=userdata

The instance number of the SD controller may differ between boards, so a general fix might match on the
SD slot's ACPI UID or skip a host whose card is non-removable eMMC. This affects every Bay/Cherry Trail
device with Windows on the eMMC.

---

## 2. Forced suspend at every screen-off ignores wake locks (Wi-Fi and adb drop)

**What happens:** shortly after the screen turns off the tablet enters s2idle, even with a wake lock
held, and the Wi-Fi link drops (adb over Wi-Fi, downloads and music streaming stop). After resume,
Android sometimes still shows Wi-Fi as connected while the link is gone.

**Cause:** Bliss's SystemSuspend change (platform_system_hardware_interfaces, SystemSuspend.cpp):
`enableAutosuspend()` calls `forceSuspend()`, which writes the `sleep.state` value straight to
`/sys/power/state` at screen-off. That bypasses the kernel wake lock and autosuspend path, so wake locks
held by apps or by userspace (`/sys/power/wake_lock`) have no effect. CPUs 1-3 also go offline first.

**Workaround:** `setprop sleep.state none` early in boot (post-fs-data); the write then fails and the
device stays awake. `getSleepState()` caches the property at first use, so it has to be set before the
first screen-off.

**Request:** respect wake locks (or offer an option for normal AOSP autosuspend) on tablets, where
the screen is often off while something is still running.

---

## 3. Kernel >= 6.6 with Android 12/13 userspace: binder "Unknown error" from frozen apps

**What happens:** on kernel 6.18 under Bliss 16 (Android 13), system_server logs binder transactions
failing with UNKNOWN_ERROR, most often from ConnectivityService on a network change. In the worst case
system_server dies.

**Cause:** since Linux 6.6, binder answers a oneway transaction to a frozen process (Android's cached-app
freezer) with `BR_TRANSACTION_PENDING_FROZEN`. libbinder before Android 14 does not know that return
command, so IPCThreadState treats it as an error. A network change makes ConnectivityService send
callbacks to every app, including frozen ones.

**Our patch** (kernel-zenith 6.18, attached as `0009-binder-...patch`): a module parameter
`binder.report_pending_frozen`, off by default, so binder sends `BR_TRANSACTION_COMPLETE` instead. The
transaction is still queued for the frozen process, as before 6.6. Needed for any kernel >= 6.6 under
Android older than 14.

---

## Other fixes in this repository that upstream projects could take

**Bliss OS / Bliss Bass (Android 14 tree)**
- `external/minigbm`: linear scanout buffers on Gen8 and older (striped screen on Cherry Trail).
- `device/generic/x86_64_tablet`: build Mesa crocus for Cherry Trail (Mesa 26 no longer uses iris there).
- `packages/apps/Trebuchet`: replay `setTaskbarEnabled` when SystemUI connects late (empty black bar under the taskbar).
- `system/memory/lmkd`: never spin on `epoll_wait` failures; ignore a second close of the same data connection.
- `hardware/libaudio`: recover from output underruns instead of looping in them.
- `hardware/intel/libsensors`: room for 32 IIO devices; skip duplicate parent devices.
- `system/vold`: mount partitionless FAT disks whose boot code looks like an MBR.
- `external/alsa-utils`: inverted alsa-lib 1.2.15 log API version guards.

**Linux kernel** (patches in `android14/patches/kernel/x86/zenith`; upstream submissions go to the mailing lists)
- linux-media: atomisp/ipu-bridge support for the FZ-M1 cameras, AD5823 VCM driver, ov8865 gain steps.
- ACPI PMIC: Crystal Cove+ camera rails and the read-only DPTF thermal opregion.
- platform/x86: `fzm1_battery`, `fzm1_buttons`, `panasonic-laptop` charge_limited and wwan_reset.
- leds: LM3554 flash driver.
- i2c-designware: bus recovery through the controller's own pads on Cherry Trail.

**AOSP / Cuttlefish**
- The modem-simulator port check in `rild_cuttlefish` compares a uint32 with `>= 0`, so it is always true.
