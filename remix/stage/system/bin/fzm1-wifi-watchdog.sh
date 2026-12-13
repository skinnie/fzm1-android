#!/system/bin/sh
# FZ-M1 Wi-Fi watchdog (fzm1.rc). Seen on Bliss 15: the kernel dropped the Wi-Fi link but Android stayed
# "connected" for 18 minutes. Every 30 s ping the Wi-Fi default gateway; after 3 misses in a row (only for a
# gateway that answered before), Wi-Fi off/on.
while [ "$(getprop sys.boot_completed)" != "1" ]; do sleep 5; done
fails=0
known=""
while true; do
	sleep 30
	gw=$(ip route show table all 2>/dev/null | awk '/^default via [0-9.]+ dev wlan0/ {print $3; exit}')
	[ -n "$gw" ] || { fails=0; continue; }
	if ping -c 1 -W 3 "$gw" >/dev/null 2>&1; then
		known=$gw
		fails=0
		continue
	fi
	[ "$gw" = "$known" ] || continue
	fails=$((fails + 1))
	[ $fails -ge 3 ] || continue
	log -t wifi_watchdog "gateway $gw silent for ~90 s: restarting Wi-Fi"
	timeout 30 cmd wifi set-wifi-enabled disabled
	sleep 5
	timeout 30 cmd wifi set-wifi-enabled enabled
	fails=0
	sleep 90
done
