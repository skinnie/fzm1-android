#!/usr/bin/env python3
"""cpio-replace.py IN.gz OUT.gz NAME NEWFILE: copy a gzip'd newc cpio archive, replacing the content of
member NAME with NEWFILE. Every other member (device nodes, owners, modes) is copied unchanged, so no
root is needed to edit an initramfs-style image such as the Bliss installer's install.img."""
import gzip, sys
src, dst, name, newfile = sys.argv[1:5]
data = gzip.open(src).read()
new = open(newfile, "rb").read()
out = bytearray()
pos, done = 0, False
pad = lambda n: (4 - n % 4) % 4
while pos + 110 <= len(data):  # Bliss's install.img has no TRAILER!!! entry: stop at the end
    hdr = data[pos:pos + 110]
    assert hdr[:6] in (b"070701", b"070702"), "not newc"
    f = [int(hdr[6 + 8 * i:14 + 8 * i], 16) for i in range(13)]
    namesize, filesize = f[11], f[6]
    nstart = pos + 110
    nm = data[nstart:nstart + namesize - 1].decode()
    dstart = nstart + namesize + pad(110 + namesize)
    body = data[dstart:dstart + filesize]
    nxt = dstart + filesize + pad(filesize)
    if nm == name:
        f[6] = len(new)
        hdr = hdr[:6] + b"".join(b"%08X" % v for v in f[:13]) + hdr[6 + 8 * 13:110]
        body, done = new, True
    out += hdr + data[nstart:dstart] + body + b"\0" * pad(len(body))
    pos = nxt
    count = locals().get("count", 0) + 1
    if nm == "TRAILER!!!":
        break
assert done, f"{name} not found"
with gzip.open(dst, "wb", compresslevel=9) as g:
    g.write(out)
print(f"replaced {name}: {len(new)} bytes")
