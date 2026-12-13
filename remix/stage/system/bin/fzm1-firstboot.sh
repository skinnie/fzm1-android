#!/system/bin/sh
# FZ-M1 first boot (fzm1.rc, boot completed; runs once, flag /data/fzm1cam/firstboot.done):
#  - installs the extra apps from /system/etc/fzm1-apps as normal apps (they update through F-Droid)
#  - plain tablet UI: no Smart Dock / Taskbar / Game Space, three-button navigation
#  - animations off, persistent logcat off
#  - wallpapers (/system/media/fzm1-wallpapers) copied to Pictures/FZ-M1 Wallpapers
F=/data/fzm1cam/firstboot.done
[ -f $F ] && exit 0
sleep 20  # let the setup wizard and package manager settle
for a in /system/etc/fzm1-apps/*.apk; do
	[ -f "$a" ] || continue  # public build: no extra apps
	pm install -r "$a" > /dev/null 2>&1 && log -t fzm1-firstboot "installed ${a##*/}" || log -t fzm1-firstboot "FAILED ${a##*/}"
done
for p in cu.axel.smartdock com.farmerbb.taskbar com.farmerbb.taskbar.support io.chaldeaprjkt.gamespace; do
	pm disable-user --user 0 $p > /dev/null 2>&1
done
cmd overlay enable-exclusive --category com.android.internal.systemui.navbar.threebutton
settings put secure one_handed_mode_enabled 0
for s in window_animation_scale transition_animation_scale animator_duration_scale; do settings put global $s 0; done
setprop persist.logd.logpersistd ""
setprop logd.logpersistd.enable false
# wallpapers: into the user's Pictures once the storage is up (after the setup wizard unlocks it)
for i in $(seq 1 60); do [ -d /storage/emulated/0/Pictures ] && break; sleep 5; done
if [ -d /storage/emulated/0/Pictures ]; then
	mkdir -p "/storage/emulated/0/Pictures/FZ-M1 Wallpapers"
	cp /system/media/fzm1-wallpapers/* "/storage/emulated/0/Pictures/FZ-M1 Wallpapers/"
	am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d "file:///storage/emulated/0/Pictures/FZ-M1%20Wallpapers" > /dev/null 2>&1
fi
touch $F
log -t fzm1-firstboot "done"
