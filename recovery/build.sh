#!/bin/sh
# Build recovery.img (gzip cpio) for the FZ-M1 Recovery: busybox (host static), fzm1rec, the button modules
# of the 6.18.21-fzm1cam+ kernel and /init. Uses the kernel tree's gen_init_cpio (no root needed for /dev nodes).
set -e
cd "$(dirname "$0")"
K=../kernel
M=../deploy/stage/lib/modules/6.18.21-fzm1cam+
gcc -static -O2 -Wall -o fzm1rec fzm1rec.c
[ -x gen_init_cpio ] || gcc -O2 -o gen_init_cpio $K/usr/gen_init_cpio.c
L=cpio.list
{
	echo "dir /dev 0755 0 0"; echo "nod /dev/console 0600 0 0 c 5 1"; echo "nod /dev/null 0666 0 0 c 1 3"
	for d in /bin /proc /sys /tmp /mnt /lib /lib/modules; do echo "dir $d 0755 0 0"; done
	echo "file /bin/busybox $(command -v busybox) 0755 0 0"
	echo "file /bin/fzm1rec $PWD/fzm1rec 0755 0 0"
	echo "file /init $PWD/init 0755 0 0"
	echo "file /fzm1rec-grub.cfg $PWD/grub-entry.cfg 0644 0 0"
	for m in platform/x86/wmi acpi/video input/sparse-keymap platform/x86/intel/intel-hid \
		platform/x86/intel/intel-vbtn platform/x86/panasonic-laptop input/keyboard/gpio_keys input/misc/soc_button_array; do
		echo "file /lib/modules/${m##*/}.ko $PWD/$M/kernel/drivers/$m.ko 0644 0 0"
	done
} > $L
./gen_init_cpio $L | gzip -9n > recovery.img
ls -l recovery.img
