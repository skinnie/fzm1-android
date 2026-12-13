#!/bin/sh
# build.sh: build the FZ-M1 remix of Bliss OS 16.9.7 (no root needed).
#   base ISO   ../Roms/Bliss-v16.9.7-x86_64-OFFICIAL-foss-20241011.iso
#   base image ../bliss16-analysis/sys/system.img (the ext4 inside the ISO's system.efs)
# Steps: copy + enlarge system.img, apply stage/ with debugfs (gen-debugfs.py + rules.txt), check it,
# pack system.efs (EROFS lz4hc), make the ISO's kernel/initrd/menu, rebuild the ISO with xorriso replaying
# the original BIOS+UEFI hybrid boot setup. Output: work/FZM1-Bliss-16.9.7-build<N>.iso
# FLAVOR=public (for other FZ-M1 owners): no adb key, no adb over Wi-Fi, no extra apps, named
# "FZ-M1 Remix" (not an official Bliss build); output work/FZM1-Remix-16.9.7-build<N>.iso.
# FLAVOR=personal: also ships whatever the builder adds to stage/ (stage/adb_keys, adb on port 5555, extra apps).
set -e
cd "$(dirname "$0")"
R=$PWD
# inputs (override with env vars): B = unpacked Bliss ISO + tools, ISO = the official FOSS ISO, F = camera/kernel
B=${B:-$R/../bliss16-analysis}
ISO=${ISO:-$R/../Roms/Bliss-v16.9.7-x86_64-OFFICIAL-foss-20241011.iso}
F=${F:-$R/../fzm1-camera}
W=$R/work
E=$B/tools/root/usr/bin
export LD_LIBRARY_PATH=$B/tools/root/usr/lib/x86_64-linux-gnu
SIZE=${SIZE:-5632M}
FLAVOR=${FLAVOR:-public}
case $FLAVOR in personal|public) ;; *) echo "FLAVOR must be personal or public"; exit 1 ;; esac
mkdir -p $W

# build number: shown in the boot menu titles and as ro.fzm1.build (getprop) in Android
N=$(( $(cat build.no 2>/dev/null || echo 0) + 1 )); echo $N > build.no
export FZM1_BUILD=$N
echo "== build $N ($FLAVOR)"
debugfs -R "cat /system/build.prop" $B/sys/system.img 2>/dev/null > stage/system/build.prop
sed -i 's/^ro.adb.secure=0$/ro.adb.secure=1/' stage/system/build.prop
printf '\n# FZ-M1 remix (fzm1-remix/build.sh)\nro.fzm1.build=%s\nro.fzm1.date=%s\nro.fzm1.flavor=%s\n' $N "$(date +%Y-%m-%d)" $FLAVOR >> stage/system/build.prop
# public: not an official Bliss build
[ $FLAVOR = public ] && sed -i 's/^ro.bliss.build.status=OFFICIAL$/ro.bliss.build.status=FZM1-REMIX/' stage/system/build.prop

# staging tree: public = stage/ without the personal items (hard-link copy, stage/ itself is not changed)
S=stage
if [ $FLAVOR = public ]; then
	S=$W/stage-public
	rm -rf $S && cp -al stage $S
	rm -rf $S/adb_keys $S/system/etc/init/fzm1-adb.rc $S/system/etc/fzm1-apps
	for f in adb_keys system/etc/init/fzm1-adb.rc system/etc/fzm1-apps; do [ ! -e $S/$f ] || { echo "public: $f still there"; exit 1; }; done
fi

echo "== system.img"
rm -f $W/system.img
cp --sparse=always $B/sys/system.img $W/system.img
e2fsck -fy $W/system.img > $W/e2fsck0.log 2>&1 || [ $? -le 1 ]
resize2fs $W/system.img $SIZE > $W/resize.log 2>&1
python3 gen-debugfs.py $S rules.txt $W/labels > $W/apply.debugfs
debugfs -w -f $W/apply.debugfs $W/system.img > $W/debugfs.log 2>&1
grep -E "^debugfs:|: " $W/debugfs.log | grep -vE "^debugfs: (rm|mkdir|write|sif|ea_set|symlink) |File not found by ext2_lookup" | head -20 || true
e2fsck -fn $W/system.img > $W/e2fsck1.log 2>&1 && echo "fsck clean" || { tail -20 $W/e2fsck1.log; exit 1; }

echo "== system.efs"
rm -rf $W/efs $W/system.efs
mkdir $W/efs
ln $W/system.img $W/efs/system.img
cp $B/sys/system_image_info.txt $W/efs/ 2>/dev/null || true
$E/mkfs.erofs -zlz4hc $W/system.efs $W/efs > $W/mkfs.erofs.log 2>&1
ls -l $W/system.efs
# NOISO=1: stop here and keep work/system.efs (enough to install next to an existing system, see ROM.md)
[ -n "$NOISO" ] && { echo "NOISO: kept $W/system.efs, no ISO"; exit 0; }

echo "== kernel, initrd, menu"
rm -rf $W/iso && mkdir -p $W/iso/stock $W/iso/efi/boot
cp $F/deploy/kernel $W/iso/kernel
# initrd: the ACPI DSDT override (RCFG fix, front camera off must not kill the rear) + Bliss's own initrd
cat $F/acpi/dsdt-override.cpio $B/iso/initrd.img > $W/iso/initrd.img
cp $B/iso/kernel $W/iso/stock/kernel
cp $B/iso/initrd.img $W/iso/stock/initrd.img
python3 menu.py $B/iso/efi/boot/android.cfg > $W/iso/efi/boot/android.cfg
[ $FLAVOR = public ] && sed -i "s/FZ-M1 Bliss 16.9.7/FZ-M1 Remix 16.9.7/g" $W/iso/efi/boot/android.cfg
# installer: its GRUB menu template (becomes the installed system's menu) gets the same FZ-M1 changes
rm -rf $W/inst && mkdir -p $W/inst && (cd $W/inst && zcat $B/iso/install.img | cpio -i --to-stdout grub2/efi/boot/android.cfg 2>/dev/null > android.cfg.orig || true)  # no TRAILER: cpio exits 2
python3 install-menu.py $W/inst/android.cfg.orig > $W/inst/android.cfg
[ $FLAVOR = public ] && sed -i "s/FZ-M1 Bliss 16.9.7/FZ-M1 Remix 16.9.7/g" $W/inst/android.cfg
python3 cpio-replace.py $B/iso/install.img $W/iso/install.img grub2/efi/boot/android.cfg $W/inst/android.cfg
[ -d iso-files ] && cp -a iso-files/. $W/iso/

echo "== ISO"
OUT=$W/FZM1-Bliss-16.9.7-build$N.iso
[ $FLAVOR = public ] && OUT=$W/FZM1-Remix-16.9.7-build$N.iso
rm -f $OUT
xorriso -indev $ISO -outdev $OUT -boot_image any replay \
	-map $W/system.efs /system.efs -map $W/iso/kernel /kernel -map $W/iso/initrd.img /initrd.img \
	-map $W/iso/stock /stock -map $W/iso/efi/boot/android.cfg /efi/boot/android.cfg -map $W/iso/install.img /install.img \
	$(cd $W/iso && for d in *; do case $d in kernel|initrd.img|stock|efi|install.img) ;; *) echo "-map $W/iso/$d /$d" ;; esac; done) \
	> $W/xorriso.log 2>&1 || { tail -20 $W/xorriso.log; exit 1; }
ls -l $OUT
rm -rf $W/efs $W/system.efs  # keep the disk free; system.img stays for the next build
md5sum $OUT > $OUT.md5
