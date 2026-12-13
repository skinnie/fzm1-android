// fzm1camshim: LD_PRELOAD for Android's external camera provider on the FZ-M1.
// The stock external (USB) camera HAL reports every camera as FRONT (Bliss build) and leaves out lens
// and sensor size keys that many camera apps require (FV-5 crashes on the missing focal lengths).
// This shim interposes libcamera_metadata while the HAL builds the static characteristics:
//  - every metadata buffer gets spare room for a few more entries,
//  - when android.lens.facing is written, the value is set from the device being initialised
//    (/dev/video10 = rear = BACK, /dev/video11 = front = FRONT), and the missing keys are added.
// 8 MP photos (rear): see "8 MP photos" below (libjpeg hooks + fzm1camd still capture).
// Autofocus (rear, done by fzm1camd): the rear camera gets a focus range and one AF region; an AF trigger
// in a request is passed to fzm1camd through /data/fzm1cam/af ("1 x y", tap point 0..1), and the HAL's
// immediate FOCUSED_LOCKED is reported as ACTIVE_SCAN while /data/fzm1cam/afstate says "S" (sweeping).
// Torch (rear flash LED): the rear camera reports a flash unit, requests with FLASH_MODE_TORCH switch the LED,
// and opening the rear camera ends torch mode like a real HAL. Android's Flashlight tile goes through
// setTorchMode, which fzm1torch.cpp provides; the LED itself is switched by init through sys.fzm1.torch.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
typedef struct camera_metadata camera_metadata_t;
#include <android/log.h>
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "fzm1camshim", __VA_ARGS__)
size_t get_camera_metadata_entry_count(const camera_metadata_t *);
size_t get_camera_metadata_entry_capacity(const camera_metadata_t *);
size_t get_camera_metadata_data_count(const camera_metadata_t *);
size_t get_camera_metadata_data_capacity(const camera_metadata_t *);


#define TAG_LENS_FACING 0x80005
#define TAG_LENS_INFO_APERTURES 0x90000
#define TAG_LENS_INFO_FILTER_DENSITIES 0x90001
#define TAG_LENS_INFO_FOCAL_LENGTHS 0x90002
#define TAG_LENS_INFO_HYPERFOCAL 0x90004
#define TAG_LENS_INFO_MIN_FOCUS 0x90005
#define TAG_SENSOR_INFO_PHYSICAL_SIZE 0xf0005
#define TAG_SCALER_CROP_REGION 0xd0000
#define TAG_SCALER_MAX_DIGITAL_ZOOM 0xd0004
#define TAG_CONTROL_ZOOM_RATIO 0x1002f
#define TAG_CONTROL_ZOOM_RATIO_RANGE 0x1002e
#define TAG_CONTROL_AF_REGIONS 0x10008
#define TAG_CONTROL_AF_TRIGGER 0x10009
#define TAG_CONTROL_MAX_REGIONS 0x1001c
#define TAG_CONTROL_AF_STATE 0x10020
#define TAG_SENSOR_INFO_ACTIVE_ARRAY 0xf0000
#define AF_FILE "/data/fzm1cam/af"
#define AF_STATE_FILE "/data/fzm1cam/afstate"
#define AF_STATE_ACTIVE_SCAN 3
#define AF_STATE_FOCUSED_LOCKED 4
#define AF_TIMEOUT_MS 4000  // never report "scanning" for longer than this after a trigger
#define MAX_ZOOM 4.0f
#define ZOOM_FILE "/data/fzm1cam/zoom"
#define FACING_FRONT 0
#define FACING_BACK 1
#define TAG_FLASH_MODE 0x40002
#define TAG_FLASH_INFO_AVAILABLE 0x50000
#define FLASH_MODE_TORCH 2
#define REAR_VIDEO 10

void fzm1_torch_led(int on);  // fzm1torch.cpp
int fzm1_torch_led_on(void);

static int last_video = -1;  // N of the last /dev/videoN opened by this process
static int active_w[2], active_h[2];  // sensor.info.activeArraySize per camera (0 rear, 1 front)
static volatile int rear_fd = -1;  // the HAL's open /dev/video10 (camera session, or briefly its first probe)
static volatile int req_torch;  // the LED is on because a capture request asked for FLASH_MODE_TORCH

static long num(const char *s) {
    long v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

static void note_path(const char *p) {
    if (p && !strncmp(p, "/dev/video", 10)) last_video = (int)num(p + 10);
}

// The HAL opens the rear camera only to probe it once and for camera sessions: a session ends torch mode
// (cameraserver shows the torch as unavailable while the camera is in use, and off afterwards).
static void note_open(const char *p, int fd) {
    if (fd < 0 || !p || strncmp(p, "/dev/video", 10) || num(p + 10) != REAR_VIDEO) return;
    rear_fd = fd;
    if (fzm1_torch_led_on()) fzm1_torch_led(0);
}

static void note_close(int fd) {
    if (fd < 0 || fd != rear_fd) return;
    rear_fd = -1;
    if (req_torch) req_torch = 0, fzm1_torch_led(0);
}

int open(const char *path, int flags, ...) {
    static int (*real)(const char *, int, ...);
    if (!real) real = dlsym(RTLD_NEXT, "open");
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list a;
        va_start(a, flags);
        mode = va_arg(a, int);
        va_end(a);
    }
    note_path(path);
    int fd = real(path, flags, mode);
    note_open(path, fd);
    return fd;
}

int __open_2(const char *path, int flags) {
    static int (*real)(const char *, int);
    if (!real) real = dlsym(RTLD_NEXT, "__open_2");
    note_path(path);
    int fd = real(path, flags);
    note_open(path, fd);
    return fd;
}

int close(int fd) {
    static int (*real)(int);
    if (!real) real = dlsym(RTLD_NEXT, "close");
    note_close(fd);
    return real(fd);
}

// android::base::unique_fd (the HAL's camera descriptors) closes through fdsan, not close()
int android_fdsan_close_with_tag(int fd, uint64_t tag) {
    static int (*real)(int, uint64_t);
    if (!real) real = dlsym(RTLD_NEXT, "android_fdsan_close_with_tag");
    note_close(fd);
    return real(fd, tag);
}

camera_metadata_t *allocate_camera_metadata(size_t entry_capacity, size_t data_capacity) {
    static camera_metadata_t *(*real)(size_t, size_t);
    if (!real) real = dlsym(RTLD_NEXT, "allocate_camera_metadata");
    return real(entry_capacity + 32, data_capacity + 512);
}

// Extra keys for the camera whose characteristics are being built. They are added as soon as the
// buffer has room (the HAL grows its buffers in small steps, so often not at the facing write).
static struct { uint32_t tag; float v[2]; int n; } extra[6];
static int n_extra, done_mask;

static void queue_extras(int rear) {
    // OV8865 (rear): 3264x2448 x 1.4 um; OV2740 (front): 1932x1092 x 1.4 um. Fixed-focus modules.
    n_extra = 0, done_mask = 0;
#define X(t, a, b, c) extra[n_extra].tag = t, extra[n_extra].v[0] = a, extra[n_extra].v[1] = b, extra[n_extra++].n = c
    X(TAG_LENS_INFO_APERTURES, rear ? 2.4f : 2.2f, 0, 1);
    X(TAG_LENS_INFO_FILTER_DENSITIES, 0, 0, 1);
    X(TAG_LENS_INFO_FOCAL_LENGTHS, rear ? 3.37f : 2.1f, 0, 1);
    // rear: AD5823 lens motor, focus from about 10 cm (10 diopters); front: fixed focus
    X(TAG_LENS_INFO_HYPERFOCAL, rear ? 0.5f : 0, 0, 1);
    X(TAG_LENS_INFO_MIN_FOCUS, rear ? 10.0f : 0, 0, 1);
    X(TAG_SENSOR_INFO_PHYSICAL_SIZE, rear ? 4.57f : 2.70f, rear ? 3.43f : 1.53f, 2);
#undef X
}

/* ---------- autofocus ---------- */

static long trigger_ms = -1000000;  // when the last AF trigger was passed on

static long mono_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static void write_small(const char *path, const char *b, int n) {
    static int (*ropen)(const char *, int, ...);
    if (!ropen) ropen = dlsym(RTLD_NEXT, "open");
    int fd = ropen(path, O_WRONLY | O_TRUNC | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) return;
    if (write(fd, b, n) < 0) {}
    close(fd);
}

// The HAL says FOCUSED_LOCKED as soon as it sees a trigger; keep saying ACTIVE_SCAN while fzm1camd sweeps.
static uint8_t af_state_fix(uint8_t st) {
    if (st != AF_STATE_FOCUSED_LOCKED || mono_ms() - trigger_ms > AF_TIMEOUT_MS) return st;
    static int (*ropen)(const char *, int, ...);
    if (!ropen) ropen = dlsym(RTLD_NEXT, "open");
    char c = 'L';
    int fd = ropen(AF_STATE_FILE, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) { if (read(fd, &c, 1) != 1) c = 'L'; close(fd); }
    return c == 'S' ? AF_STATE_ACTIVE_SCAN : st;
}

static void add_pending(camera_metadata_t *dst, int (*real)(camera_metadata_t *, uint32_t, const void *, size_t)) {
    for (int i = 0; i < n_extra; i++) {
        if (done_mask & (1 << i)) continue;
        if (get_camera_metadata_entry_count(dst) + 1 >= get_camera_metadata_entry_capacity(dst)) return;
        if (get_camera_metadata_data_count(dst) + 16 >= get_camera_metadata_data_capacity(dst)) return;
        if (!real(dst, extra[i].tag, extra[i].v, extra[i].n)) {
            done_mask |= 1 << i;
            LOGI("added key 0x%x", extra[i].tag);
        }
    }
}

int add_camera_metadata_entry(camera_metadata_t *dst, uint32_t tag, const void *data, size_t count) {
    static int (*real)(camera_metadata_t *, uint32_t, const void *, size_t);
    if (!real) real = dlsym(RTLD_NEXT, "add_camera_metadata_entry");
    int r;
    if (tag == TAG_LENS_FACING && count == 1) {
        int rear = last_video == 10;
        uint8_t facing = rear ? FACING_BACK : FACING_FRONT;
        r = real(dst, tag, &facing, 1);
        LOGI("video%d: facing %d", last_video, facing);
        queue_extras(rear);
    } else if (tag == TAG_CONTROL_MAX_REGIONS && count == 3 && last_video == 10) {
        int32_t mr[3];
        memcpy(mr, data, sizeof mr);
        mr[2] = 1;  // one AF region (tap to focus)
        r = real(dst, tag, mr, 3);
    } else if (tag == TAG_SENSOR_INFO_ACTIVE_ARRAY && count == 4 && (last_video == 10 || last_video == 11)) {
        const int32_t *a = data;
        active_w[last_video - 10] = a[2], active_h[last_video - 10] = a[3];
        r = real(dst, tag, data, count);
    } else if (tag == TAG_CONTROL_AF_STATE && count == 1) {
        uint8_t st = af_state_fix(*(const uint8_t *)data);
        r = real(dst, tag, &st, 1);
    } else if (tag == TAG_CONTROL_ZOOM_RATIO_RANGE && count == 2) {
        float zr[2] = {1.0f, MAX_ZOOM};
        r = real(dst, tag, zr, 2);
    } else if (tag == TAG_SCALER_MAX_DIGITAL_ZOOM && count == 1) {
        float z = MAX_ZOOM;  // fzm1camd zooms by centre crop; the framework maps zoomRatio to cropRegion
        r = real(dst, tag, &z, 1);
    } else if (tag == TAG_FLASH_INFO_AVAILABLE && count == 1 && last_video == REAR_VIDEO) {
        uint8_t yes = 1;  // the rear flash LED (torch only; no photo flash)
        r = real(dst, tag, &yes, 1);
    } else {
        r = real(dst, tag, data, count);
    }
    if (n_extra && done_mask != (1 << n_extra) - 1) add_pending(dst, real);
    return r;
}

/* ---------- zoom: per-request crop region -> /data/fzm1cam/zoom (read by fzm1camd) ---------- */

typedef struct {
    size_t index;
    uint32_t tag;
    uint8_t type;
    size_t count;
    union { const uint8_t *u8; const int32_t *i32; const float *f; const void *p; } data;
} ro_entry_t;
int find_camera_metadata_ro_entry(const camera_metadata_t *src, uint32_t tag, ro_entry_t *entry);

static float last_zoom = -1.0f;  // force the first write (file may hold an old value)

static void write_zoom(float z) {
    static int (*ropen)(const char *, int, ...);
    if (!ropen) ropen = dlsym(RTLD_NEXT, "open");
    if (z < 1.0f) z = 1.0f;
    if (z > MAX_ZOOM) z = MAX_ZOOM;
    if (z > last_zoom - 0.01f && z < last_zoom + 0.01f) return;
    LOGI("zoom %.2f", z);
    last_zoom = z;
    int fd = ropen(ZOOM_FILE, O_WRONLY | O_TRUNC | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) return;
    char b[16];
    int n = 0, i = (int)(z * 100 + 0.5f);
    b[n++] = '0' + i / 100 % 10, b[n++] = '.', b[n++] = '0' + i / 10 % 10, b[n++] = '0' + i % 10, b[n++] = '\n';
    if (write(fd, b, n) < 0) {}
    close(fd);
}

// Request settings: the HAL stores each request's settings with clone/append; look for the crop.
static void check_af(const camera_metadata_t *m) {
    ro_entry_t e;
    if (find_camera_metadata_ro_entry(m, TAG_CONTROL_AF_TRIGGER, &e) || e.count != 1 || e.data.u8[0] != 1) return;
    long t = mono_ms();
    if (t - trigger_ms < 300) return;  // the same request's settings are copied more than once
    trigger_ms = t;
    // tap point: centre of the first AF region (xmin, ymin, xmax, ymax, weight) in active array pixels
    float x = 0.5f, y = 0.5f;
    int cam = last_video == 11 ? 1 : 0;
    if (!find_camera_metadata_ro_entry(m, TAG_CONTROL_AF_REGIONS, &e) && e.count >= 5 && e.data.i32[4] > 0 &&
        active_w[cam] > 0 && active_h[cam] > 0) {
        x = (e.data.i32[0] + e.data.i32[2]) * 0.5f / active_w[cam];
        y = (e.data.i32[1] + e.data.i32[3]) * 0.5f / active_h[cam];
    }
    write_small(AF_STATE_FILE, "S\n", 2);  // scanning from now on, until fzm1camd says it locked
    char b[32];
    int n = 0, xi = (int)(x * 1000), yi = (int)(y * 1000);
    if (xi < 0) xi = 0;
    if (xi > 1000) xi = 1000;
    if (yi < 0) yi = 0;
    if (yi > 1000) yi = 1000;
    b[n++] = '1', b[n++] = ' ';
    b[n++] = '0' + xi / 1000, b[n++] = '0' + xi / 100 % 10, b[n++] = '0' + xi / 10 % 10, b[n++] = '0' + xi % 10, b[n++] = ' ';
    b[n++] = '0' + yi / 1000, b[n++] = '0' + yi / 100 % 10, b[n++] = '0' + yi / 10 % 10, b[n++] = '0' + yi % 10, b[n++] = '\n';
    write_small(AF_FILE, b, n);
    LOGI("AF trigger at %.2f %.2f", x, y);
}

// Torch from a camera app (FLASH_MODE_TORCH in its requests) while the rear camera is open.
// When the app changes the mode, requests still in flight carry the old one, and the HAL's threads see old
// and new interleaved for a moment: a change is applied only once it has held for TORCH_SETTLE_MS (repeating
// requests keep coming), so the LED does not flicker, and init never gets on/off faster than it can follow
// (server19's fzm1.rc switches on in the background, so a quick on-off-on-off ended with the LED lit).
#define TORCH_SETTLE_MS 200
static volatile int want_torch = -1;  // requested mode waiting to settle (-1: none)
static volatile long want_since;

static void check_flash(const camera_metadata_t *m) {
    ro_entry_t e;
    if (rear_fd < 0 || last_video != REAR_VIDEO) return;
    if (find_camera_metadata_ro_entry(m, TAG_FLASH_MODE, &e) || e.count != 1) return;
    int torch = e.data.u8[0] == FLASH_MODE_TORCH;
    if (torch == req_torch) {
        want_torch = -1;
        return;
    }
    long t = mono_ms();
    if (want_torch != torch) {
        want_torch = torch, want_since = t;
        return;
    }
    if (t - want_since < TORCH_SETTLE_MS) return;
    want_torch = -1;
    req_torch = torch;
    LOGI("request torch %s", torch ? "on" : "off");
    fzm1_torch_led(torch);
}

static void check_settings(const camera_metadata_t *m) {
    if (!m) return;
    check_af(m);
    check_flash(m);
    ro_entry_t e;
    float z = 0;
    if (!find_camera_metadata_ro_entry(m, TAG_CONTROL_ZOOM_RATIO, &e) && e.count == 1 && e.data.f[0] > 1.0f)
        z = e.data.f[0];
    if (!find_camera_metadata_ro_entry(m, TAG_SCALER_CROP_REGION, &e) && e.count == 4 && e.data.i32[2] > 0) {
        // crop is centred by the framework: full width = 2 * left + width
        float full = 2.0f * e.data.i32[0] + e.data.i32[2];
        float cz = full / e.data.i32[2];
        if (cz > z) z = cz;
    } else if (z == 0) {
        return;  // not a request (static characteristics etc.)
    }
    write_zoom(z < 1.0f ? 1.0f : z);
}

camera_metadata_t *clone_camera_metadata(const camera_metadata_t *src) {
    static camera_metadata_t *(*real)(const camera_metadata_t *);
    if (!real) real = dlsym(RTLD_NEXT, "clone_camera_metadata");
    check_settings(src);
    return real(src);
}

int append_camera_metadata(camera_metadata_t *dst, const camera_metadata_t *src) {
    static int (*real)(camera_metadata_t *, const camera_metadata_t *);
    if (!real) real = dlsym(RTLD_NEXT, "append_camera_metadata");
    check_settings(src);
    return real(dst, src);
}

// The HAL sets some keys twice (helper update() of an existing entry): apply the zoom overrides there too.
int update_camera_metadata_entry(camera_metadata_t *dst, size_t index, const void *data, size_t data_count,
                                 void *updated_entry) {
    static int (*real)(camera_metadata_t *, size_t, const void *, size_t, void *);
    static int (*get)(camera_metadata_t *, size_t, ro_entry_t *);
    if (!real) real = dlsym(RTLD_NEXT, "update_camera_metadata_entry");
    if (!get) get = dlsym(RTLD_NEXT, "get_camera_metadata_ro_entry");
    ro_entry_t e;
    if (get && !get(dst, index, &e)) {
        if (e.tag == TAG_CONTROL_ZOOM_RATIO_RANGE && data_count == 2) {
            float zr[2] = {1.0f, MAX_ZOOM};
            return real(dst, index, zr, 2, updated_entry);
        }
        if (e.tag == TAG_SCALER_MAX_DIGITAL_ZOOM && data_count == 1) {
            float z = MAX_ZOOM;
            return real(dst, index, &z, 1, updated_entry);
        }
        if (e.tag == TAG_CONTROL_AF_STATE && data_count == 1) {
            uint8_t st = af_state_fix(*(const uint8_t *)data);
            return real(dst, index, &st, 1, updated_entry);
        }
        if (e.tag == TAG_CONTROL_MAX_REGIONS && data_count == 3 && last_video == 10) {
            int32_t mr[3];
            memcpy(mr, data, sizeof mr);
            mr[2] = 1;
            return real(dst, index, mr, 3, updated_entry);
        }
        if (e.tag == TAG_FLASH_INFO_AVAILABLE && data_count == 1 && last_video == REAR_VIDEO) {
            uint8_t yes = 1;
            return real(dst, index, &yes, 1, updated_entry);
        }
    }
    return real(dst, index, data, data_count, updated_entry);
}

/* ---------- 8 MP photos (rear) ---------- */
// The HAL makes a photo by JPEG-encoding the current preview frame (at most 1920x1200) with libjpeg.
// When that is a big JPEG (the app's photo size, not the thumbnail), ask fzm1camd for a full-resolution
// shot of the same view (/data/fzm1cam/stillreq "<token> <w> <h> <buffer bytes>"), and when it reports
// "<token> ok" in stilldone, put still.jpg into the HAL's output buffer instead: the HAL's EXIF block
// (date, orientation, thumbnail) is kept, its image size fields corrected. If no shot comes (front
// camera, error, timeout) the HAL's own JPEG stays. "0" in /data/fzm1cam/still8mp turns this off.
#include <stdlib.h>
#include <sys/stat.h>
#define STILL_REQ "/data/fzm1cam/stillreq"
#define STILL_DONE "/data/fzm1cam/stilldone"
#define STILL_JPEG "/data/fzm1cam/still.jpg"
#define STILL_SWITCH "/data/fzm1cam/still8mp"
#define STILL_MIN_PIXELS 1900000  // 1600x1200 and up
#define STILL_WAIT_MS 6000

// The leading fields of libjpeg's structs (unchanged across libjpeg/libjpeg-turbo versions).
struct jdest {
    uint8_t *next_output_byte;
    size_t free_in_buffer;
    void (*init_destination)(void *);
    int (*empty_output_buffer)(void *);
    void (*term_destination)(void *);
};
struct jcinfo {
    void *err, *mem, *progress, *client_data;
    int is_decompressor, global_state;
    struct jdest *dest;
    unsigned image_width, image_height;
};

static struct {
    void *ci;  // the main JPEG being encoded (NULL: none)
    uint8_t *start;
    size_t cap;
    uint8_t *exif;
    size_t exif_n;
    long token;
    void (*term)(void *);
} sj;

static int (*real_open_fn(void))(const char *, int, ...) {
    static int (*ropen)(const char *, int, ...);
    if (!ropen) ropen = dlsym(RTLD_NEXT, "open");
    return ropen;
}

static int read_small(const char *path, char *b, int n) {
    int fd = real_open_fn()(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int r = read(fd, b, n - 1);
    close(fd);
    b[r > 0 ? r : 0] = 0;
    return r;
}

static int still_enabled(void) {
    char b[4];
    return !(read_small(STILL_SWITCH, b, sizeof b) > 0 && b[0] == '0');
}

static void put_dec(char *b, int *n, unsigned long v) {
    char t[24];
    int k = 0;
    do t[k++] = '0' + v % 10, v /= 10; while (v);
    while (k) b[(*n)++] = t[--k];
}

// The output buffer as the HAL's init_destination sets it up (jpeg_start_compress already writes the
// SOI marker into it, so it has to be taken here, not after jpeg_start_compress).
static void (*sj_init)(void *);
static void still_init(void *ci) {
    struct jcinfo *c = ci;
    sj_init(ci);
    sj.start = c->dest->next_output_byte, sj.cap = c->dest->free_in_buffer;
}

void jpeg_start_compress(void *ci, int write_all_tables) {
    static void (*real)(void *, int);
    if (!real) real = dlsym(RTLD_NEXT, "jpeg_start_compress");
    struct jcinfo *c = ci;
    if (sj.ci == ci) sj.ci = NULL;
    if ((unsigned long)c->image_width * c->image_height < STILL_MIN_PIXELS || !c->dest || !c->dest->init_destination ||
        !still_enabled()) {
        real(ci, write_all_tables);
        return;
    }
    sj.start = NULL;
    sj_init = c->dest->init_destination;
    c->dest->init_destination = still_init;
    real(ci, write_all_tables);
    c->dest->init_destination = sj_init;
    if (!sj.start) return;
    sj.ci = ci;
    free(sj.exif), sj.exif = NULL, sj.exif_n = 0;
    sj.token = mono_ms();
    char b[80];
    int n = 0;
    put_dec(b, &n, sj.token), b[n++] = ' ';
    put_dec(b, &n, c->image_width), b[n++] = ' ';
    put_dec(b, &n, c->image_height), b[n++] = ' ';
    put_dec(b, &n, sj.cap), b[n++] = '\n';
    write_small(STILL_REQ, b, n);
    LOGI("photo %ux%u: asked fzm1camd for a full-resolution shot (buffer %zu KB)", c->image_width, c->image_height,
         sj.cap / 1024);
}

void jpeg_write_marker(void *ci, int marker, const uint8_t *data, unsigned len) {
    static void (*real)(void *, int, const uint8_t *, unsigned);
    if (!real) real = dlsym(RTLD_NEXT, "jpeg_write_marker");
    if (ci == sj.ci && marker == 0xE1 && len >= 14 && !sj.exif && (sj.exif = malloc(len))) {
        memcpy(sj.exif, data, len);
        sj.exif_n = len;
    }
    real(ci, marker, data, len);
}

// EXIF: set the image width/height tags (IFD0 and the Exif IFD) to the real photo size.
static uint32_t ex_rd(const uint8_t *p, int n, int le) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) v |= (uint32_t)p[le ? i : n - 1 - i] << (8 * i);
    return v;
}
static void ex_wr(uint8_t *p, int n, int le, uint32_t v) {
    for (int i = 0; i < n; i++) p[le ? i : n - 1 - i] = (uint8_t)(v >> (8 * i));
}
static void exif_ifd(uint8_t *t, size_t tn, int le, uint32_t off, unsigned w, unsigned h, int depth) {
    if (depth > 2 || off + 2 > tn) return;
    unsigned cnt = ex_rd(t + off, 2, le);
    for (unsigned i = 0; i < cnt; i++) {
        size_t e = off + 2 + 12 * (size_t)i;
        if (e + 12 > tn) return;
        unsigned tag = ex_rd(t + e, 2, le), type = ex_rd(t + e + 2, 2, le);
        uint32_t v;
        if (tag == 0x0100 || tag == 0xA002) v = w;
        else if (tag == 0x0101 || tag == 0xA003) v = h;
        else {
            if (tag == 0x8769) exif_ifd(t, tn, le, ex_rd(t + e + 8, 4, le), w, h, depth + 1);
            continue;
        }
        if (type == 3) ex_wr(t + e + 8, 2, le, v);
        else if (type == 4) ex_wr(t + e + 8, 4, le, v);
    }
}
static void exif_set_size(uint8_t *e, size_t n, unsigned w, unsigned h) {
    if (n < 14 || memcmp(e, "Exif\0\0", 6)) return;
    uint8_t *t = e + 6;
    int le = t[0] == 'I';
    exif_ifd(t, n - 6, le, ex_rd(t + 4, 4, le), w, h, 0);
}

// still.jpg -> SOI + the HAL's APP1 + still.jpg after its own APPn segments; 0 if anything is off.
static size_t build_photo(uint8_t *out, size_t cap, const uint8_t *j, size_t jn) {
    if (jn < 4 || j[0] != 0xFF || j[1] != 0xD8) return 0;
    size_t p = 2, app0 = 0;
    unsigned w = 0, h = 0;
    // keep the JFIF APP0 first, then the EXIF APP1, like the HAL's own JPEG (libjpeg writes APP0 in
    // jpeg_start_compress, the HAL adds APP1 after it); drop any other APPn
    if (jn > 6 && j[2] == 0xFF && j[3] == 0xE0) app0 = 2 + ((j[4] << 8) | j[5]);
    while (p + 4 <= jn && j[p] == 0xFF && j[p + 1] >= 0xE0 && j[p + 1] <= 0xEF) p += 2 + ((j[p + 2] << 8) | j[p + 3]);
    // image size from the SOF marker, for the EXIF fields
    for (size_t q = p; q + 9 < jn; q++)
        if (j[q] == 0xFF && (j[q + 1] == 0xC0 || j[q + 1] == 0xC1 || j[q + 1] == 0xC2)) {
            h = (j[q + 5] << 8) | j[q + 6], w = (j[q + 7] << 8) | j[q + 8];
            break;
        }
    size_t ex = sj.exif && sj.exif_n + 2 <= 65535 ? sj.exif_n : 0;
    size_t total = 2 + app0 + (ex ? 4 + ex : 0) + (jn - p);
    if (p > jn || 2 + app0 > p || total > cap || !w || !h) return 0;
    out[0] = 0xFF, out[1] = 0xD8;
    size_t o = 2;
    memcpy(out + o, j + 2, app0), o += app0;
    if (ex) {
        exif_set_size(sj.exif, ex, w, h);
        out[o++] = 0xFF, out[o++] = 0xE1, out[o++] = (uint8_t)((ex + 2) >> 8), out[o++] = (uint8_t)(ex + 2);
        memcpy(out + o, sj.exif, ex), o += ex;
    }
    memcpy(out + o, j + p, jn - p);
    LOGI("photo replaced by the %ux%u shot (%zu KB)", w, h, total / 1024);
    return total;
}

static void still_term(void *ci) {
    struct jcinfo *c = ci;
    char b[64];
    long token = 0;
    int ok = 0;
    while (mono_ms() - sj.token < STILL_WAIT_MS) {
        if (read_small(STILL_DONE, b, sizeof b) > 0) {
            token = 0;
            const char *s = b;
            while (*s >= '0' && *s <= '9') token = token * 10 + (*s++ - '0');
            if (token == sj.token) { ok = !strncmp(s, " ok", 3); break; }
        }
        usleep(20000);
    }
    if (token != sj.token) LOGI("photo: no full-resolution shot within %d ms, keeping the preview-size JPEG", STILL_WAIT_MS);
    else if (!ok) LOGI("photo: fzm1camd has no full-resolution shot (front camera?)");
    if (ok) {
        uint8_t *j = NULL;
        size_t jn = 0;
        int fd = real_open_fn()(STILL_JPEG, O_RDONLY | O_CLOEXEC);
        struct stat st;
        if (fd >= 0 && !fstat(fd, &st) && st.st_size > 0 && (j = malloc(st.st_size)) &&
            read(fd, j, st.st_size) == st.st_size)
            jn = st.st_size;
        if (fd >= 0) close(fd);
        uint8_t *out = jn ? malloc(sj.cap) : NULL;
        size_t n = out ? build_photo(out, sj.cap, j, jn) : 0;
        if (n && !access("/data/fzm1cam/still.dump", F_OK)) {  // debug: the HAL's JPEG and ours
            write_small("/data/fzm1cam/hal.jpg", (const char *)sj.start, c->dest->next_output_byte - sj.start);
            write_small("/data/fzm1cam/out.jpg", (const char *)out, n);
        }
        if (n) {
            memcpy(sj.start, out, n);
            c->dest->next_output_byte = sj.start + n;
            c->dest->free_in_buffer = sj.cap - n;
        } else {
            LOGI("photo: could not use still.jpg (%zu bytes, buffer %zu)", jn, sj.cap);
        }
        free(out);
        free(j);
    }
    sj.term(ci);
}

void jpeg_finish_compress(void *ci) {
    static void (*real)(void *);
    if (!real) real = dlsym(RTLD_NEXT, "jpeg_finish_compress");
    struct jcinfo *c = ci;
    if (ci != sj.ci || !c->dest || !c->dest->term_destination) { real(ci); return; }
    sj.term = c->dest->term_destination;
    c->dest->term_destination = still_term;
    real(ci);
    c->dest->term_destination = sj.term;
    sj.ci = NULL;
}
