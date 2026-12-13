#!/usr/bin/env python3
"""menu.py ANDROID_CFG: print the FZ-M1 version of the ISO's /efi/boot/android.cfg (GRUB menu)."""
import os, sys
s = open(sys.argv[1]).read()
BUILD = os.environ.get("FZM1_BUILD", "?")


def rep(old, new):
    global s
    assert s.count(old) == 1, old
    s = s.replace(old, new)


# kernel command line for the FZ-M1 6.18 kernel (TEST:) (see fzm1-camera/ROM.md "Kernel command line"):
#  simpledrm off (else hwcomposer takes card1 -> black screen), ISP firmware location, crash logs in EFI
rep("linux $kd/kernel root=/dev/ram0 $src $@",
    "linux $kd/kernel root=/dev/ram0 $src $fzm1args $@")
rep('set title="BlissOS-16.9.7 2024-10-11 $1"', f'set title="FZ-M1 Bliss 16.9.7 build {BUILD} $1"')
rep("export android bootefi grub kdir live src",
    "set fzm1args=\"initcall_blacklist=simpledrm_platform_driver_init firmware_class.path=/system/vendor/firmware "
    "efi_pstore.pstore_disable=0 panic=10 androidboot.selinux=permissive\"\n"
    "export android bootefi grub kdir live src fzm1args")
rep("#WINDOWS_BIOS_ENTRY",
    "#WINDOWS_BIOS_ENTRY\n"
    "# fallback: Bliss's own 6.1 kernel (no cameras), kept in /stock\n"
    "add_boot_entry \"/stock\" \"FZ-M1 Bliss 16.9.7 build " + BUILD + " $live - stock kernel 6.1 (no cameras)\" SRC=/ quiet FFMPEG_CODEC=1 FFMPEG_PREFER_C2=1")
# FZ-M1: one live entry (with the FFMPEG codecs, Bliss's own default) instead of four; PC-Mode is for desktops
rep("""add_entry "$live" quiet
add_entry "$live (Default) w/ FFMPEG" quiet FFMPEG_CODEC=1 FFMPEG_PREFER_C2=1
add_entry "$live PC-Mode (Default)" quiet PC_MODE=1
add_entry "$live PC-Mode (Default) w/ FFMPEG" quiet PC_MODE=1 FFMPEG_CODEC=1 FFMPEG_PREFER_C2=1
""", """add_entry "$live" quiet FFMPEG_CODEC=1 FFMPEG_PREFER_C2=1
""")
# FZ-M1: no VM / debugging submenus (useless on the tablet, they only lengthen volume-key navigation)
import re
s = re.sub(r'submenu "VM Options -> ".*?\n}\n\n', '', s, flags=re.S)
s = re.sub(r'submenu "Debugging -> ".*?\n}\n\n', '', s, flags=re.S)
assert "VM Options" not in s and "Debugging ->" not in s
# FZ-M1 Recovery (fzm1-camera/recovery): backup/restore FZM1-ROM packages, volume keys + A/toggle
rep("""if [ -s ($android)$kdir/install.img ]; then
	add_entry "Installation" INSTALL=1
fi
""", """if [ -s ($android)$kdir/install.img ]; then
	add_entry "Installation" INSTALL=1
fi
menuentry "FZ-M1 Recovery (backup / restore) - build {BUILD}" --class recovery {
	search --no-floppy --set root -f /fzm1rec/recovery.img
	linux /kernel rdinit=/init console=tty0 fbcon=font:TER16x32 consoleblank=0 loglevel=3 panic=0
	initrd /fzm1rec/recovery.img
}
""")
# Installation: own entry WITHOUT the simpledrm blacklist - the text installer runs before Android and
# needs the firmware framebuffer console (simpledrm); with it blacklisted the screen stays black. The
# installed system gets the full FZ-M1 options from the menu template (install-menu.py), not from here.
rep("""if [ -s ($android)$kdir/install.img ]; then
	add_entry "Installation" INSTALL=1
fi""", """if [ -s ($android)$kdir/install.img ]; then
	menuentry "FZ-M1 Bliss 16.9.7 build {BUILD} Installation" --class android-x86 {
		set root=$android
		linux $kdir/kernel root=/dev/ram0 $src firmware_class.path=/system/vendor/firmware panic=10 INSTALL=1
		initrd $kdir/initrd.img
	}
fi""")
# FZ-M1 (user's wish, 2026-11-08): Installation is the first entry (default), then Live, stock, Recovery
m = re.search(r'if \[ -s \(\$android\)\$kdir/install.img \]; then\n\tmenuentry "FZ-M1 Bliss 16.9.7 build \{BUILD\} Installation".*?\n\t}\nfi\n', s, flags=re.S)
assert m, "installation block"
blk = m.group(0)
s = s.replace(blk, "")
rep("# Create main menu\n", "# Create main menu\n" + blk)
s = s.replace("{BUILD}", BUILD)
print(s, end="")
