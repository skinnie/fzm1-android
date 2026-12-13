#!/system/bin/sh
# FZ-M1 speed tweaks (fzm1.rc, on boot):
#  - zram swap: 1.5 GB compressed in RAM (lz4 if its module loads, else zstd, built in); the tablet has
#    3.9 GB and no swap, Bliss's own zram setting did not create any (seen 2026-11-07)
#  - TCP BBR congestion control (module), better throughput on flaky Wi-Fi/LTE than westwood
#  - memory: page-cluster 0 (zram), MGLRU min_ttl 1 s; eMMC: dirty 16/64 MB, no add_random/iostats
M=/system/lib/modules/$(uname -r)
if [ -z "$(sed 1d /proc/swaps)" ] && [ -e /sys/block/zram0 ]; then
	Z=/sys/block/zram0
	for k in kernel/lib/lz4/lz4_compress.ko kernel/crypto/lz4.ko; do [ -f $M/$k ] && insmod $M/$k 2>/dev/null; done
	echo lz4 > $Z/comp_algorithm 2>/dev/null || echo zstd > $Z/comp_algorithm 2>/dev/null
	echo 1536M > $Z/disksize && mkswap /dev/block/zram0 > /dev/null && swapon -p 32767 /dev/block/zram0
	echo 100 > /proc/sys/vm/swappiness
	log -t fzm1-tweaks "zram on: algorithm $(cat $Z/comp_algorithm), $(cat $Z/disksize) bytes"
fi
# memory: zram needs no swap read-ahead; MGLRU keeps the working set at least 1 s (anti-thrashing)
echo 0 > /proc/sys/vm/page-cluster
echo 1000 > /sys/kernel/mm/lru_gen/min_ttl_ms 2>/dev/null
# transparent huge pages only where apps ask (madvise): "always" wastes RAM and causes compaction stalls
echo madvise > /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null
# eMMC: small write-back batches (big bursts on slow eMMC stall the UI), no per-request extras
echo 16777216 > /proc/sys/vm/dirty_background_bytes
echo 67108864 > /proc/sys/vm/dirty_bytes
for q in /sys/block/mmcblk*/queue; do
	echo 0 > $q/add_random 2>/dev/null
	echo 0 > $q/iostats 2>/dev/null
done
[ -f $M/kernel/net/ipv4/tcp_bbr.ko ] && insmod $M/kernel/net/ipv4/tcp_bbr.ko 2>/dev/null
grep -qw bbr /proc/sys/net/ipv4/tcp_available_congestion_control && echo bbr > /proc/sys/net/ipv4/tcp_congestion_control
exit 0
