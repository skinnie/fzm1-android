// fzm1rec: helper for the FZ-M1 recovery (static, runs without Android).
//
//   fzm1rec key [timeout_s]        wait for a button and print UP, DOWN, SELECT, BACK or TIMEOUT.
//                                  volume up / arrow up -> UP, volume down / arrow down -> DOWN,
//                                  Enter / A button (KEY_LEFTMETA) / toggle (KEY_F14) / any other key -> SELECT, power / Esc -> BACK.
//                                  The raw code goes to stderr ("key 115") so unknown buttons can be found.
//   fzm1rec labels-save DIR        print the SELinux label of every file under DIR (paths relative to DIR)
//                                  as "label<TAB>path" lines; paths with a tab or newline are skipped.
//   fzm1rec labels-apply DIR FILE  set the labels from such a list (FILE "-" = stdin). Prints a count.
//   fzm1rec uuid DEV               print the UUID of an ext4 filesystem (busybox has no blkid)
//   fzm1rec sparse-save FILE       write FILE's data extents to stdout ("FZSPARSE1 size" header, then
//                                  "offset length" + bytes per extent, "end"); KernelSU's modules.img is a
//                                  1 TB sparse file with ~20 MB of data, which tar would read in full
//   fzm1rec sparse-restore FILE    recreate FILE (sparse) from such a stream on stdin
//
// Build: gcc -static -O2 -o fzm1rec fzm1rec.c   (runs on the recovery kernel and on Android alike)
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#define XATTR "security.selinux"

static int key(int timeout_s) {
    struct pollfd pf[32];
    int n = 0;
    DIR *d = opendir("/dev/input");
    if (!d) { perror("/dev/input"); return 1; }
    struct dirent *e;
    while ((e = readdir(d)) && n < 32) {
        if (strncmp(e->d_name, "event", 5)) continue;
        char p[300];
        snprintf(p, sizeof(p), "/dev/input/%s", e->d_name);
        int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        // drop anything queued before we were called (e.g. the release of the previous press)
        struct input_event ev;
        while (read(fd, &ev, sizeof(ev)) == sizeof(ev)) {}
        pf[n].fd = fd, pf[n].events = POLLIN, n++;
    }
    closedir(d);
    if (!n) { fprintf(stderr, "no input devices\n"); return 1; }
    time_t end = timeout_s > 0 ? time(NULL) + timeout_s : 0;
    for (;;) {
        int ms = -1;
        if (end) {
            long left = end - time(NULL);
            if (left <= 0) { puts("TIMEOUT"); return 0; }
            ms = left * 1000;
        }
        if (poll(pf, n, ms) <= 0) continue;
        for (int i = 0; i < n; i++) {
            if (!(pf[i].revents & POLLIN)) continue;
            struct input_event ev;
            while (read(pf[i].fd, &ev, sizeof(ev)) == sizeof(ev)) {
                if (ev.type != EV_KEY || ev.value == 0) continue;  // presses and auto-repeat only
                fprintf(stderr, "key %d\n", ev.code);
                const char *r;
                switch (ev.code) {
                case KEY_VOLUMEUP: case KEY_UP: case KEY_PAGEUP: r = "UP"; break;
                case KEY_VOLUMEDOWN: case KEY_DOWN: case KEY_PAGEDOWN: r = "DOWN"; break;
                case KEY_POWER: case KEY_ESC: case KEY_BACKSPACE: r = "BACK"; break;
                // FZ-M1: the A button sends KEY_LEFTMETA (125, the Windows key) and the rotation-lock
                // toggle KEY_F14 (184): both select (default branch)
                case KEY_LEFTMETA: case KEY_RIGHTMETA: r = "SELECT"; break;
                // modifier keys some keyboards send with others: ignore
                case KEY_LEFTCTRL: case KEY_RIGHTCTRL:
                case KEY_LEFTALT: case KEY_RIGHTALT: case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT:
                    continue;
                default: r = "SELECT";
                }
                puts(r);
                return 0;
            }
        }
    }
}

static FILE *out;
static size_t baselen;
static long count, missing;

static int save_one(const char *path, const struct stat *st, int flag, struct FTW *f) {
    (void)st, (void)flag, (void)f;
    char ctx[256];
    ssize_t l = lgetxattr(path, XATTR, ctx, sizeof(ctx) - 1);
    if (l <= 0) { missing++; return 0; }
    ctx[l] = 0;
    if (l && ctx[l - 1] == 0) l--;
    const char *rel = path + baselen;
    if (*rel == '/') rel++;
    if (!*rel) rel = ".";
    if (strpbrk(rel, "\t\n")) return 0;
    fprintf(out, "%s\t%s\n", ctx, rel);
    count++;
    return 0;
}

static int labels_save(const char *dir) {
    out = stdout;
    baselen = strlen(dir);
    if (nftw(dir, save_one, 64, FTW_PHYS) < 0) { perror(dir); return 1; }
    fprintf(stderr, "fzm1rec: %ld labels saved, %ld files without a label\n", count, missing);
    return 0;
}

static int labels_apply(const char *dir, const char *file) {
    FILE *in = strcmp(file, "-") ? fopen(file, "r") : stdin;
    if (!in) { perror(file); return 1; }
    char *line = NULL, path[8192];
    size_t cap = 0;
    long ok = 0, bad = 0;
    while (getline(&line, &cap, in) > 0) {
        char *tab = strchr(line, '\t'), *nl = strchr(line, '\n');
        if (!tab) continue;
        *tab = 0;
        if (nl) *nl = 0;
        snprintf(path, sizeof(path), "%s/%s", dir, tab + 1);
        if (lsetxattr(path, XATTR, line, strlen(line) + 1, 0) == 0) ok++;
        else bad++;
    }
    printf("fzm1rec: %ld labels set, %ld failed\n", ok, bad);
    return 0;
}

static int uuid(const char *dev) {
    unsigned char sb[1024];
    int fd = open(dev, O_RDONLY);
    if (fd < 0 || pread(fd, sb, sizeof(sb), 1024) != sizeof(sb)) { perror(dev); return 1; }
    close(fd);
    if (sb[0x38] != 0x53 || sb[0x39] != 0xEF) { fprintf(stderr, "%s: not ext2/3/4\n", dev); return 1; }
    const unsigned char *u = sb + 0x68;
    printf("%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x\n", u[0], u[1], u[2], u[3], u[4],
           u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
    return 0;
}

static int sparse_save(const char *path) {
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) { perror(path); return 1; }
    printf("FZSPARSE1 %lld\n", (long long)st.st_size);
    static char buf[1 << 20];
    off_t pos = 0;
    for (;;) {
        off_t d = lseek(fd, pos, SEEK_DATA);
        if (d < 0) break;  // ENXIO: no more data
        off_t h = lseek(fd, d, SEEK_HOLE);
        if (h < 0) h = st.st_size;
        printf("%lld %lld\n", (long long)d, (long long)(h - d));
        for (off_t o = d; o < h;) {
            size_t n = h - o > (off_t)sizeof(buf) ? sizeof(buf) : (size_t)(h - o);
            ssize_t r = pread(fd, buf, n, o);
            if (r <= 0) { perror("read"); return 1; }
            fwrite(buf, 1, r, stdout);
            o += r;
        }
        pos = h;
    }
    printf("end\n");
    return fflush(stdout) ? 1 : 0;
}

static int sparse_restore(const char *path) {
    long long size, off, len;
    if (scanf("FZSPARSE1 %lld\n", &size) != 1) { fprintf(stderr, "not a FZSPARSE1 stream\n"); return 1; }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0 || ftruncate(fd, size)) { perror(path); return 1; }
    static char buf[1 << 20];
    while (scanf("%lld %lld", &off, &len) == 2) {
        if (getchar() != '\n') { fprintf(stderr, "bad stream\n"); return 1; }
        while (len > 0) {
            size_t n = len > (long long)sizeof(buf) ? sizeof(buf) : (size_t)len;
            if (fread(buf, 1, n, stdin) != n) { fprintf(stderr, "short stream\n"); return 1; }
            if (pwrite(fd, buf, n, off) != (ssize_t)n) { perror("write"); return 1; }
            off += n, len -= n;
        }
    }
    return close(fd) ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "sparse-save")) return sparse_save(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "sparse-restore")) return sparse_restore(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "uuid")) return uuid(argv[2]);
    if (argc >= 2 && !strcmp(argv[1], "key")) return key(argc > 2 ? atoi(argv[2]) : 0);
    if (argc == 3 && !strcmp(argv[1], "labels-save")) return labels_save(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "labels-apply")) return labels_apply(argv[2], argv[3]);
    fprintf(stderr, "usage: fzm1rec key [timeout_s] | labels-save DIR | labels-apply DIR FILE | uuid DEV | sparse-save FILE | sparse-restore FILE\n");
    return 2;
}
