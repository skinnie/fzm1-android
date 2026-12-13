#!/system/bin/sh
# FZ-M1 GPS (fzm1.rc, post-fs-data, before the GNSS HAL). The GPS is inside the Sierra EM7305 modem
# (USB 1199:9041). qmigps owns the modem over QMI (switches it to USB configuration 1 - Android picks 2,
# MBIM only - and re-attaches after modem resets) and serves NMEA on @qmigps to the GPS HAL gps.qmi.so
# (ro.hardware.gps=qmi). XTRA/time/position assistance comes from Android through the HAL; the last XTRA
# file the modem accepted is kept in /data/vendor/fzm1-gps/xtra.bin. Log: /data/vendor/fzm1-gps/qmigps.log.
D=/data/vendor/fzm1-gps
USB=/sys/bus/usb/devices/1-4.3
for i in 1 2 3 4 5 6 7 8 9 10; do
	for d in /sys/bus/usb/devices/*; do
		[ "$(cat $d/idVendor 2>/dev/null):$(cat $d/idProduct 2>/dev/null)" = "1199:9041" ] && USB=$d && break 2
	done
	sleep 1
done
[ -f $D/qmigps.log ] && mv -f $D/qmigps.log $D/qmigps.log.1
exec /system/bin/qmigps -t 0 -l qmigps -u $USB -a $D/xtra.bin > /dev/null 2> $D/qmigps.log
