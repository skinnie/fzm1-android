#!/usr/bin/env python3
"""install-menu.py TEMPLATE: print the FZ-M1 version of the installer's GRUB menu template
(install.img grub2/efi/boot/android.cfg, which becomes <install partition>/boot/grub/android.cfg).
The installer fills in CMDLINE from the command line it was booted with, so our kernel options
(from the ISO menu) carry over by themselves. Here: one live entry, no VM/debug submenus, the FZ-M1
Recovery entry (files put in place by fzm1-recovery.sh) and the build number in the titles."""
import os, re, sys
s = open(sys.argv[1]).read()
BUILD = os.environ.get("FZM1_BUILD", "?")


def rep(old, new):
    global s
    assert s.count(old) == 1, old
    s = s.replace(old, new)


rep('set title="OS_TITLE VER $1"', 'set title="FZ-M1 Bliss 16.9.7 build ' + BUILD + ' $1"')
rep("""add_entry "$live" quiet
add_entry "$live (Default) w/ FFMPEG" quiet FFMPEG_CODEC=1 FFMPEG_PREFER_C2=1
add_entry "$live PC-Mode (Default)" quiet PC_MODE=1
add_entry "$live PC-Mode (Default) w/ FFMPEG" quiet PC_MODE=1 FFMPEG_CODEC=1 FFMPEG_PREFER_C2=1
""", """add_entry "" quiet FFMPEG_CODEC=1 FFMPEG_PREFER_C2=1
""")
rep("""if [ -s ($android)$kdir/install.img ]; then
	add_entry "Installation" INSTALL=1
fi
""", """if [ -s ($android)$kdir/install.img ]; then
	add_entry "Installation" INSTALL=1
fi
""" + open(os.path.join(os.path.dirname(sys.argv[0]), "../fzm1-camera/recovery/grub-entry.cfg")).read())
# FZ-M1 kernel options (same as the ISO's $fzm1args): CMDLINE is the installer's own command line, which
# has no simpledrm blacklist (the installer needs that framebuffer), so add them here explicitly
rep("linux $kd/kernel CMDLINE $src $@", "linux $kd/kernel CMDLINE $src $fzm1args $@")
rep("export android bootefi grub kdir live src",
    'set fzm1args="initcall_blacklist=simpledrm_platform_driver_init firmware_class.path=/system/vendor/firmware '
    'efi_pstore.pstore_disable=0 panic=10 androidboot.selinux=permissive"\nexport android bootefi grub kdir live src fzm1args')
s = re.sub(r'submenu "VM Options -> ".*?\n}\n\n?', '', s, flags=re.S)
s = re.sub(r'submenu "Debugging -> ".*?\n}\n\n?', '', s, flags=re.S)
assert "VM Options" not in s and "Debugging ->" not in s
print(s, end="")
