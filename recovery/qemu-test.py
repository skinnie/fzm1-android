#!/usr/bin/env python3
"""qemu-test.py: run the FZ-M1 Recovery in QEMU against fake disks and drive the menus with key presses.

  qemu-test.py QEMU_BIN KERNEL RECOVERY_IMG DISK_IMG SD_IMG WORKDIR

Script: back up the "internal" disk (system + data) to the SD image, then do a full restore of that
backup, then power off. Screen text comes over the serial console; keys go in through the QEMU monitor
(sendkey), which the guest sees as an AT keyboard (up/down = move, ret = select)."""
import os, re, socket, subprocess, sys, time

qemu, kernel, initrd, disk, sd, work = sys.argv[1:7]
serial = os.path.join(work, "serial.log")
mon = os.path.join(work, "mon.sock")
for f in (serial, mon):
    if os.path.exists(f):
        os.unlink(f)
env = dict(os.environ)
p = subprocess.Popen([qemu, "-m", "768", "-smp", "2", "-display", "none", "-no-reboot", "-nic", "none",
                      "-kernel", kernel, "-initrd", initrd,
                      "-append", "rdinit=/init console=ttyS0 panic=-1 loglevel=3",
                      "-drive", f"file={disk},format=raw,if=virtio",
                      "-drive", f"file={sd},format=raw,if=virtio",
                      "-serial", f"file:{serial}", "-monitor", "tcp:127.0.0.1:45454,server,nowait"], env=env)
ms = None
for _ in range(100):
    try:
        ms = socket.create_connection(("127.0.0.1", 45454))
        break
    except OSError:
        time.sleep(0.2)


def screen():
    try:
        t = open(serial, errors="replace").read()
    except FileNotFoundError:
        return ""
    return re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", t)


def wait(text, timeout=600, after=0):
    t0 = time.time()
    while time.time() - t0 < timeout:
        s = screen()
        if text in s[after:]:
            return len(s)
        if p.poll() is not None:
            break
        time.sleep(1)
    print(screen()[-3000:])
    raise SystemExit(f"timeout waiting for {text!r}")


def key(k, n=1):
    for _ in range(n):
        ms.send(f"sendkey {k}\n".encode())
        time.sleep(1.2)


def step(text, keys, pos):
    pos = wait(text, after=pos)
    print(f"[{time.strftime('%T')}] saw {text!r}, keys {keys}")
    time.sleep(1)
    for k in keys:
        key(k)
    return pos


pos = 0
pos = step("Main menu", ["down", "ret"], pos)                 # Back up this system
pos = step("Save the backup to", ["ret"], pos)                # first disk = SD
pos = step("What to save", ["down", "ret"], pos)              # System + apps and data
pos = step("A = start", ["ret"], pos)
pos = step("Press any button", ["ret"], pos)                  # backup done
pos = step("Main menu", ["ret"], pos)                         # Restore a ROM package
pos = step("Choose a package", ["ret"], pos)                  # first package
pos = step("what to do?", ["down", "ret"], pos)               # Full restore
pos = step("A = start", ["ret"], pos)
pos = step("Press any button", ["ret"], pos)                  # restore done
pos = step("Main menu", ["down", "down", "down", "down", "ret"], pos)  # Power off
p.wait(timeout=120)
print(screen()[-6000:])
