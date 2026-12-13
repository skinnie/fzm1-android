#!/system/bin/sh
# FZ-M1 cameras (fzm1.rc, at boot completed; 6.18 "fzm1cam" kernel only, the stock kernel has no atomisp).
# atomisp /dev/video0 -> fzm1camd -> v4l2loopback /dev/video10 (rear) + /dev/video11 (front) -> Android's
# external camera provider, restarted with libfzm1camshim.so (rear = BACK, lens/sensor keys, zoom).
case "$(uname -r)" in *fzm1cam*) ;; *) exit 0 ;; esac
REAR=1600x1200:1280x960:1280x720:1024x768:800x600:640x480:640x360:352x288:320x240:176x144
FRONT=1920x1080:1280x720:960x540:640x480:640x360:352x288:320x240:176x144
grep -q '^v4l2loopback ' /proc/modules ||
	insmod /system/lib/modules/$(uname -r)/kernel/drivers/media/v4l2-core/v4l2loopback.ko devices=2 \
		video_nr=10,11 card_label=FZ-M1_Rear,FZ-M1_Front exclusive_caps=0,0 max_buffers=16 \
		sizes=$REAR,$FRONT || exit 1
for i in 1 2 3 4 5; do [ -c /dev/video11 ] && break; sleep 1; done
echo 1.00 > /data/fzm1cam/zoom; chmod 666 /data/fzm1cam/zoom
start fzm1camd
sleep 1
stop vendor.camera-provider-2-5-ext
start fzm1camprov
