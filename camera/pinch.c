// pinch: inject a two-finger pinch on the FZ-M1 touchscreen (MT protocol B), for testing zoom.
//   pinch /dev/input/eventN  cx cy  r0 r1  [steps]     (screen pixels, 1280x800; r0 < r1 = zoom in)
//   pinch /dev/input/eventN  x y                        one-finger tap (e.g. tap to focus)
#include <fcntl.h>
#include <linux/input.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static int fd;
static void ev(int t, int c, int v) {
    struct input_event e;
    memset(&e, 0, sizeof e);
    e.type = t, e.code = c, e.value = v;
    if (write(fd, &e, sizeof e) < 0) {}
}
static void finger(int slot, int id, int x, int y) {
    ev(EV_ABS, ABS_MT_SLOT, slot);
    ev(EV_ABS, ABS_MT_TRACKING_ID, id);
    if (id >= 0) { ev(EV_ABS, ABS_MT_POSITION_X, x * 12); ev(EV_ABS, ABS_MT_POSITION_Y, y * 108 / 10); }
}
int main(int argc, char **argv) {
    if (argc < 4) return 1;
    fd = open(argv[1], O_WRONLY);
    if (fd < 0) return 2;
    if (argc < 6) {  // tap
        finger(0, 100, atoi(argv[2]), atoi(argv[3]));
        ev(EV_KEY, BTN_TOUCH, 1);
        ev(EV_SYN, SYN_REPORT, 0);
        usleep(80000);
        finger(0, -1, 0, 0);
        ev(EV_KEY, BTN_TOUCH, 0);
        ev(EV_SYN, SYN_REPORT, 0);
        return 0;
    }
    int cx = atoi(argv[2]), cy = atoi(argv[3]), r0 = atoi(argv[4]), r1 = atoi(argv[5]);
    int steps = argc > 6 ? atoi(argv[6]) : 20;
    for (int i = 0; i <= steps; i++) {
        int r = r0 + (r1 - r0) * i / steps;
        finger(0, 100, cx - r, cy);
        finger(1, 101, cx + r, cy);
        if (i == 0) { ev(EV_KEY, BTN_TOUCH, 1); }
        ev(EV_SYN, SYN_REPORT, 0);
        usleep(16000);
    }
    finger(0, -1, 0, 0);
    finger(1, -1, 0, 0);
    ev(EV_KEY, BTN_TOUCH, 0);
    ev(EV_SYN, SYN_REPORT, 0);
    return 0;
}
