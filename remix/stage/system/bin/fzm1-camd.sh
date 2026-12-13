#!/system/bin/sh
# fzm1camd service wrapper (fzm1.rc): log in /data/fzm1cam/camd.log (previous run: camd.log.0)
L=/data/fzm1cam/camd.log
[ -f $L ] && mv $L $L.0
# -R: front image not turned 180 deg (upright under Bliss 16's camera HAL, tested 2026-11-07 build 5)
exec nice -n 10 /system/bin/fzm1camd -v -R > $L 2>&1
