#!/system/bin/sh
# FZ-M1 boot files on installed systems (fzm1.rc, boot completed). Live sessions (booted from the ISO) do nothing.
# 1. <install partition>/fzm1rec/{vmlinuz,recovery.img} = this build's copies in /system/etc/fzm1rec.
# 2. rEFInd boots from copies on the EFI partition (\EFI\BlissOS\boot\; its ext4 driver was slow), so when that
#    folder exists keep kernel, initrd.img (from SRC=<dir> on the install partition), vmlinuz and recovery.img
#    equal to the originals.
cmdline=$(cat /proc/cmdline)
case "$cmdline" in *BOOT_IMAGE=/android-*) ;; *) exit 0 ;; esac
dev=$(awk '$2 == "/data" {print $1; exit}' /proc/mounts)
[ -b "$dev" ] || exit 0
m=/dev/.fzm1rec; mkdir -p $m
mount -t ext4 -o noatime $dev $m || exit 0

sync_file() {  # src dst
	[ -f "$1" ] || return
	cmp -s "$1" "$2" || { cp "$1" "$2.new" && mv "$2.new" "$2" && log -t fzm1-recovery "updated $2"; }
}
mkdir -p $m/fzm1rec
for f in vmlinuz recovery.img; do sync_file /system/etc/fzm1rec/$f $m/fzm1rec/$f; done

src=$(echo "$cmdline" | tr ' ' '\n' | sed -n 's/^SRC=//p' | head -1)
esp=$(blkid | grep 'LABEL="SYSTEM"' | cut -d: -f1 | head -1)
e=/dev/.fzm1esp; mkdir -p $e
if [ -n "$src" ] && [ -b "$esp" ] && mount -t vfat $esp $e; then
	b=$e/EFI/BlissOS/boot
	if [ -d $b ]; then
		# each system folder can have its own kernel copy (several rEFInd entries, e.g. a test build next
		# to the main one): boot/<SRC>/ when it exists, else the single-system layout boot/kernel
		k=$b; [ -d $b/$src ] && k=$b/$src
		for f in kernel initrd.img; do sync_file $m/$src/$f $k/$f; done
		for f in vmlinuz recovery.img; do sync_file $m/fzm1rec/$f $b/$f; done
	fi
	sync; umount $e
fi
sync; umount $m
