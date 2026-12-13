// fzm1camd: FZ-M1 camera bridge.
// atomisp (/dev/video0, NV12) -> auto exposure / white balance -> MJPEG -> v4l2loopback devices,
// Colour is done by the ISP: black level, Bayer white balance gains and the colour matrix from the
// Windows driver's tuning (colour_tables.h), blended along the sensor's light-source locus.
// Lens shading correction (dark, tinted corners) from the same tuning (shading_tables.h), blended
// along the same locus and sent to the ISP when the light source moves; -L turns it off.
// Rear autofocus (AD5823 lens motor, needs atomisp.enable_vcm=1): contrast detection on a centre
// window, coarse sweep + fine sweep, then locked until the scene changes; -F turns it off.
// /data/fzm1cam/af: "1 [x y]" focuses now (on the point x, y = 0..1000 of the frame, from the camera shim's
// AF trigger), "code N" fixes the lens at N (0..1023; "code 0" = auto again). /data/fzm1cam/afstate says
// "S" while a sweep runs and "L" once locked; the shim reports that to apps as the AF state.
// which Android's external (USB) camera HAL then offers to every app as a normal camera.
//
// The patched v4l2loopback (module param sizes=) lists MJPEG sizes to the HAL; the app's choice
// becomes the device format. When a reader starts streaming (client-usage event) the daemon reads
// that format, starts the ISP for that sensor and produces frames of exactly that size.
// When the reader stops, the daemon closes its handle so the next reader can pick another size.
//
//   fzm1camd [-v] [-q quality] [-R] [-L] [-F]
// Zoom: echo 2.0 > /data/fzm1cam/zoom (1.0..4.0, read about twice a second, centre crop + upscale).
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "jpeglib.h"

// atomisp private ioctls (kernel drivers/staging/media/atomisp/include/linux/atomisp.h)
typedef __u8 u8;
typedef __u16 u16;
typedef __u32 u32;
typedef __s32 s32;
typedef __u64 u64;
#define __user
#include <linux/atomisp.h>
#include "colour_tables.h"
#include "shading_tables.h"
#define ISP_BLACK_LEVEL 1024  // u0.16; measured: neutral shadows on the OV8865 (the tuning says ~64 DN)

#define LB_EVENT_CLIENT_USAGE (V4L2_EVENT_PRIVATE_START + 0x08E00000 + 1)
#define ISP_DEV "/dev/video0"
#define ZOOM_FILE "/data/fzm1cam/zoom"
#define MAX_W 1920
#define MAX_H 1200

struct cam {
    const char *name, *lb_dev, *subdev;  // subdev: sensor name; node numbers change between boots
    int input;          // atomisp input index
    int rot180;         // sensor mounted upside down (front OV2740)
    int mirror;         // left-right mirrored readout (rear OV8865 under the mainline driver): flip each row
    int req_w, req_h;   // size requested from the ISP (it always returns the sensor mode)
    int exp_max, gain_min, gain_max, gain_step, dgain_max;  // sensor control ranges
    int lines_10ms;     // exposure lines per 10 ms (half a 50 Hz mains period)
    // runtime
    int lb, sd, users, out_w, out_h;
    long since;         // when users became > 0 (ms), newest wins
    int exp, gain, dgain;
    const struct colour_point *col;  // light-source locus, coolest first
    int ncol;
    float t;            // position on the locus (0 = col[0] .. ncol-1), drives ISP gains + matrix
    float tint_r, tint_b;  // small log-gain correction off the locus (module-to-module spread), +-8%
    float awb_r, awb_b;  // ISP white balance gains now in use (green = 1)
    float sgain;        // software gain once exposure and analogue gain are at their limits
    const struct shading_set *sh;  // lens shading gains per light source (same order as col)
    float sh_t;         // locus position of the shading table the ISP has (< 0: none yet)
    const char *vcm;    // lens motor subdev name prefix (NULL: fixed focus)
    int vfd;            // its /dev/v4l-subdevN (focus control), -1 if absent
};

static struct cam cams[2] = {
    {.name = "rear", .lb_dev = "/dev/video10", .subdev = "ov8865", .input = 1,
     .req_w = 1632, .req_h = 1224, .mirror = 1,
     .exp_max = 1238, .gain_min = 128, .gain_max = 2048, .gain_step = 1, .dgain_max = 0, .lines_10ms = 374,
     .col = colour_rear, .ncol = 4, .sh = &shading_rear, .vcm = "ad5823"},
    {.name = "front", .lb_dev = "/dev/video11", .subdev = "ov2740", .input = 0,
     .req_w = 1920, .req_h = 1080, .rot180 = 1,
     .exp_max = 2178, .gain_min = 128, .gain_max = 1983, .gain_step = 1, .dgain_max = 0, .lines_10ms = 656,  // DG ctrl rejects writes
     .col = colour_front, .ncol = 4, .sh = &shading_front},
};

static int verbose, quality = 85, no_lsc, no_af;
static int still_mode;  // the ISP runs the full 3264x2448 sensor mode (8 MP still), not the binned one
static int keep_af;     // isp_start: keep the lens where it is (back from a still), no new sweep
static volatile sig_atomic_t quit;

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static void logf_(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "fzm1camd: ");
    vfprintf(stderr, fmt, a);
    fputc('\n', stderr);
    va_end(a);
}
#define LOG(...) logf_(__VA_ARGS__)
#define DBG(...) do { if (verbose) logf_(__VA_ARGS__); } while (0)

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do r = ioctl(fd, req, arg); while (r < 0 && errno == EINTR);
    return r;
}

static void set_ctrl(int fd, uint32_t id, int v) {
    struct v4l2_control c = {.id = id, .value = v};
    if (fd >= 0 && xioctl(fd, VIDIOC_S_CTRL, &c)) DBG("S_CTRL 0x%x=%d: %s", id, v, strerror(errno));
}

/* ---------- JPEG ---------- */

static struct jpeg_compress_struct jc;
static struct jpeg_error_mgr jerr;
static unsigned char *jbuf;
static unsigned long jbuf_size;

// Encode planar 4:2:0 (Y w*h, U and V (w/2)*(h/2)) to jbuf; returns size.
static unsigned long encode(uint8_t *y, uint8_t *u, uint8_t *v, int w, int h) {
    unsigned long size = jbuf_size;
    unsigned char *buf = jbuf;
    jpeg_mem_dest(&jc, &buf, &size);
    jc.image_width = w;
    jc.image_height = h;
    jc.input_components = 3;
    jc.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&jc);
    jpeg_set_quality(&jc, quality, TRUE);
    jc.raw_data_in = TRUE;
    jc.dct_method = JDCT_IFAST;  // the HAL decodes every frame again; CPU matters more than the last bit
    jc.comp_info[0].h_samp_factor = 2, jc.comp_info[0].v_samp_factor = 2;
    jc.comp_info[1].h_samp_factor = 1, jc.comp_info[1].v_samp_factor = 1;
    jc.comp_info[2].h_samp_factor = 1, jc.comp_info[2].v_samp_factor = 1;
    jpeg_start_compress(&jc, TRUE);
    JSAMPROW yr[16], ur[8], vr[8];
    JSAMPARRAY planes[3] = {yr, ur, vr};
    while (jc.next_scanline < jc.image_height) {
        int l = jc.next_scanline;
        for (int i = 0; i < 16; i++) yr[i] = y + (size_t)(l + i < h ? l + i : h - 1) * w;
        for (int i = 0; i < 8; i++) {
            int r = l / 2 + i < h / 2 ? l / 2 + i : h / 2 - 1;
            ur[i] = u + (size_t)r * (w / 2);
            vr[i] = v + (size_t)r * (w / 2);
        }
        jpeg_write_raw_data(&jc, planes, 16);
    }
    jpeg_finish_compress(&jc);
    if (buf != jbuf) {  // libjpeg grew the buffer
        free(jbuf);
        jbuf = buf;
    }
    jbuf_size = size > jbuf_size ? size : jbuf_size;
    return size;
}

/* ---------- encoder thread ---------- */

static uint8_t *py, *pu, *pv;  // planar output frame being converted (points into bufs[cur])
static uint8_t *bufs[2][3];   // two planar frames: convert one while the other is encoded
static int cur;


static pthread_mutex_t enc_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t enc_cv = PTHREAD_COND_INITIALIZER;
static int enc_busy, enc_buf, enc_w, enc_h, enc_fd;
static unsigned long enc_last_size;
static long enc_ms_total;

static void *encoder(void *arg) {
    (void)arg;
    pthread_mutex_lock(&enc_mx);
    for (;;) {
        while (!enc_busy) pthread_cond_wait(&enc_cv, &enc_mx);
        int b = enc_buf, w = enc_w, h = enc_h, fd = enc_fd;
        pthread_mutex_unlock(&enc_mx);
        long t0 = now_ms();
        unsigned long sz = encode(bufs[b][0], bufs[b][1], bufs[b][2], w, h);
        if (sz > (unsigned long)w * h) DBG("frame of %lu bytes exceeds the loopback buffer, dropped", sz);
        else if (write(fd, jbuf, sz) < 0 && errno != EAGAIN) DBG("write: %s", strerror(errno));
        pthread_mutex_lock(&enc_mx);
        enc_last_size = sz;
        enc_ms_total += now_ms() - t0;
        enc_busy = 0;
        pthread_cond_broadcast(&enc_cv);
    }
    return NULL;
}

static void enc_wait_idle(void) {
    pthread_mutex_lock(&enc_mx);
    while (enc_busy) pthread_cond_wait(&enc_cv, &enc_mx);
    pthread_mutex_unlock(&enc_mx);
}

// hand the frame just converted (bufs[cur]) to the encoder; convert the next one into the other buffer
static void enc_submit(int fd, int w, int h) {
    pthread_mutex_lock(&enc_mx);
    while (enc_busy) pthread_cond_wait(&enc_cv, &enc_mx);
    enc_buf = cur, enc_w = w, enc_h = h, enc_fd = fd, enc_busy = 1;
    pthread_cond_broadcast(&enc_cv);
    pthread_mutex_unlock(&enc_mx);
    cur ^= 1;
    py = bufs[cur][0], pu = bufs[cur][1], pv = bufs[cur][2];
}

/* ---------- loopback side ---------- */


// Open the loopback handle without claiming any format: the reader chooses it.
static int lb_open(struct cam *c) {
    c->lb = open(c->lb_dev, O_RDWR | O_NONBLOCK);
    if (c->lb < 0) { LOG("%s: %s", c->lb_dev, strerror(errno)); return -1; }
    struct v4l2_event_subscription s = {.type = LB_EVENT_CLIENT_USAGE, .flags = V4L2_EVENT_SUB_FL_SEND_INITIAL};
    if (xioctl(c->lb, VIDIOC_SUBSCRIBE_EVENT, &s)) LOG("%s SUBSCRIBE_EVENT: %s", c->lb_dev, strerror(errno));
    c->users = 0;
    return 0;
}

// The reader is streaming: adopt its format as our output format. Returns 0 on success.
static int lb_claim(struct cam *c) {
    struct v4l2_format f = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT};
    if (xioctl(c->lb, VIDIOC_G_FMT, &f)) { LOG("%s G_FMT: %s", c->name, strerror(errno)); return -1; }
    if (f.fmt.pix.pixelformat != V4L2_PIX_FMT_MJPEG || f.fmt.pix.width > MAX_W || f.fmt.pix.height > MAX_H ||
        (f.fmt.pix.width & 1) || (f.fmt.pix.height & 1)) {
        LOG("%s: reader wants unsupported format %.4s %ux%u", c->name, (char *)&f.fmt.pix.pixelformat,
            f.fmt.pix.width, f.fmt.pix.height);
        return -1;
    }
    if (xioctl(c->lb, VIDIOC_S_FMT, &f)) { LOG("%s S_FMT: %s", c->name, strerror(errno)); return -1; }
    c->out_w = f.fmt.pix.width, c->out_h = f.fmt.pix.height;
    return 0;
}

static void lb_release(struct cam *c) {
    close(c->lb);
    lb_open(c);
}

static void lb_events(struct cam *c) {
    struct v4l2_event ev;
    while (!xioctl(c->lb, VIDIOC_DQEVENT, &ev)) {
        if (ev.type != LB_EVENT_CLIENT_USAGE) continue;
        int users = *(uint32_t *)&ev.u;
        if (users && !c->users) c->since = now_ms();
        if (users != c->users) LOG("%s: %s", c->name, users ? "app started reading" : "app stopped");
        c->users = users;
    }
}

/* ---------- ISP side ---------- */

static int isp = -1, isp_w, isp_h, isp_stride, nbuf;
static void *bmem[8];
static size_t blen[8];
static struct cam *live;

static void af_reset(struct cam *c);

static void isp_stop(void) {
    if (isp < 0) return;
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    xioctl(isp, VIDIOC_STREAMOFF, &t);
    for (int i = 0; i < nbuf; i++) munmap(bmem[i], blen[i]);
    close(isp);
    isp = -1;
    LOG("%s: ISP stopped", live ? live->name : "?");
    live = NULL;
}

static void write_file(const char *p, const char *s) {
    int fd = open(p, O_WRONLY);
    if (fd >= 0) { if (write(fd, s, strlen(s)) < 0) {} close(fd); }
}

static void apply_exposure(struct cam *c) {
    set_ctrl(c->sd, V4L2_CID_EXPOSURE, c->exp);
    set_ctrl(c->sd, V4L2_CID_ANALOGUE_GAIN, c->gain);
    if (c->dgain_max) set_ctrl(c->sd, V4L2_CID_DIGITAL_GAIN, c->dgain);
}

// /dev/v4l-subdevN whose sysfs name starts with the sensor name ("ov8865 6-0036")
static int open_subdev(const char *sensor) {
    for (int n = 0; n < 16; n++) {
        char p[64], name[64] = "";
        snprintf(p, sizeof p, "/sys/class/video4linux/v4l-subdev%d/name", n);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        if (!fgets(name, sizeof name, f)) name[0] = 0;
        fclose(f);
        if (strncmp(name, sensor, strlen(sensor))) continue;
        snprintf(p, sizeof p, "/dev/v4l-subdev%d", n);
        int fd = open(p, O_RDWR);
        LOG("%s: controls on %s", sensor, p);
        return fd;
    }
    LOG("%s: sensor subdev not found", sensor);
    return -1;
}

// atomisp input index whose name starts with the sensor name (fallback: the configured index)
static int find_input(int fd, const char *sensor, int dflt) {
    for (struct v4l2_input in = {0}; !xioctl(fd, VIDIOC_ENUMINPUT, &in); in.index++)
        if (!strncmp((char *)in.name, sensor, strlen(sensor))) return in.index;
    return dflt;
}

/* ---------- ISP colour ---------- */

// Gains and matrix at locus position t: linear blend between neighbouring light sources
// (gains in log space).
static void locus_at(const struct cam *c, float t, float *wr, float *wb, float *m) {
    if (t < 0) t = 0;
    if (t > c->ncol - 1) t = c->ncol - 1;
    int i = (int)t;
    if (i >= c->ncol - 1) i = c->ncol - 2;
    float f = t - i;
    const struct colour_point *a = &c->col[i], *b = &c->col[i + 1];
    *wr = __builtin_expf((1 - f) * __builtin_logf(a->wb_r) + f * __builtin_logf(b->wb_r));
    *wb = __builtin_expf((1 - f) * __builtin_logf(a->wb_b) + f * __builtin_logf(b->wb_b));
    if (m) for (int k = 0; k < 9; k++) m[k] = (1 - f) * a->y2r[k] + f * b->y2r[k];
}

static void isp_colour(struct cam *c) {
    float m[9];
    locus_at(c, c->t, &c->awb_r, &c->awb_b, m);
    c->awb_r *= __builtin_expf(c->tint_r), c->awb_b *= __builtin_expf(c->tint_b);
    struct atomisp_wb_config wb = {.integer_bits = 2, .gr = 16384, .gb = 16384,
                                   .r = (unsigned)(c->awb_r * 16384), .b = (unsigned)(c->awb_b * 16384)};
    struct atomisp_ob_config ob = {.mode = 1, .level_gr = ISP_BLACK_LEVEL, .level_r = ISP_BLACK_LEVEL,
                                   .level_b = ISP_BLACK_LEVEL, .level_gb = ISP_BLACK_LEVEL};
    struct atomisp_cc_config cc = {.fraction_bits = 11};  // s2.11: coefficients up to +-4
    for (int k = 0; k < 9; k++) {
        int v = (int)__builtin_lroundf(m[k] * 2048);
        cc.matrix[k] = v > 8191 ? 8191 : v < -8192 ? -8192 : v;
    }
    struct atomisp_parameters p = {.wb_config = &wb, .ob_config = &ob, .yuv2rgb_cc_config = &cc};
    // Lens shading: blend the two nearest light sources' gain tables; resend only when the locus
    // position moved by 0.1 or more (the table is ~38 KB and changes slowly with the light).
    static unsigned short sh_buf[4][SHADING_MAX_POINTS];
    struct atomisp_shading_table st = {.enable = !no_lsc};
    float t = c->t;
    if (c->sh && (c->sh_t < 0 || __builtin_fabsf(t - c->sh_t) >= 0.1f)) {
        const struct shading_set *s = c->sh;
        if (t < 0) t = 0;
        if (t > c->ncol - 1) t = c->ncol - 1;
        int i = (int)t;
        if (i >= c->ncol - 1) i = c->ncol - 2;
        float f = t - i;
        unsigned n = s->w * s->h;
        for (int pl = 0; pl < 4; pl++)
            for (unsigned k = 0; k < n; k++)
                sh_buf[pl][k] = (unsigned short)((1 - f) * s->gain[i][pl][k] + f * s->gain[i + 1][pl][k] + 0.5f);
        // the same grid spans the full-resolution mode (cells twice as large)
        st.sensor_width = s->sensor_w << still_mode, st.sensor_height = s->sensor_h << still_mode;
        st.width = s->w, st.height = s->h;
        st.fraction_bits = SHADING_FRACTION_BITS;
        for (int pl = 0; pl < 4; pl++) st.data[pl] = sh_buf[pl];
        p.shading_table = &st;
        c->sh_t = c->t;
        DBG("%s: lens shading table at locus %.2f%s", c->name, c->t, no_lsc ? " (off)" : "");
    }
    if (ioctl(isp, ATOMISP_IOC_S_PARAMETERS, &p)) LOG("%s: ISP colour: %s", c->name, strerror(errno));
}

static int start_fails;  // consecutive failed stream starts (back-off)

static int isp_start(struct cam *c) {
    // The ISP needs large contiguous buffers; free and compact memory first.
    write_file("/proc/sys/vm/drop_caches", "3");
    write_file("/proc/sys/vm/compact_memory", "1");
    isp = open(ISP_DEV, O_RDWR);
    if (isp < 0) { LOG("%s: %s", ISP_DEV, strerror(errno)); return -1; }
    int in = c->input = find_input(isp, c->subdev, c->input);
    struct v4l2_format f = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    f.fmt.pix.width = c->req_w;
    f.fmt.pix.height = c->req_h;
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_NV12;
    f.fmt.pix.field = V4L2_FIELD_NONE;
    struct v4l2_requestbuffers rb = {.count = 4, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    if (xioctl(isp, VIDIOC_S_INPUT, &in) || xioctl(isp, VIDIOC_S_FMT, &f) || xioctl(isp, VIDIOC_REQBUFS, &rb)) {
        LOG("%s: ISP setup: %s", c->name, strerror(errno));
        close(isp);
        isp = -1;
        return -1;
    }
    isp_w = f.fmt.pix.width, isp_h = f.fmt.pix.height, isp_stride = f.fmt.pix.bytesperline;
    nbuf = rb.count < 8 ? rb.count : 8;
    live = c;
    for (int i = 0; i < nbuf; i++) {
        struct v4l2_buffer b = {.index = i, .type = rb.type, .memory = V4L2_MEMORY_MMAP};
        xioctl(isp, VIDIOC_QUERYBUF, &b);
        blen[i] = b.length;
        bmem[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, isp, b.m.offset);
        if (bmem[i] == MAP_FAILED) { nbuf = i; isp_stop(); return -1; }
        xioctl(isp, VIDIOC_QBUF, &b);
    }
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(isp, VIDIOC_STREAMON, &t)) { LOG("%s: STREAMON: %s", c->name, strerror(errno)); isp_stop(); return -1; }
    if (c->sd < 0) c->sd = open_subdev(c->subdev);
    apply_exposure(c);
    if (c->vcm && c->vfd < 0 && !no_af) c->vfd = open_subdev(c->vcm);
    af_reset(c);
    c->sh_t = -1;  // new stream: send the shading table again
    isp_colour(c);
    LOG("%s: ISP streaming %dx%d (stride %d) -> %dx%d MJPEG", c->name, isp_w, isp_h, isp_stride, c->out_w, c->out_h);
    return 0;
}

/* ---------- image processing ---------- */

static float zoom = 1.0f;
static long zoom_checked;

static void read_zoom(void) {
    long t = now_ms();
    if (t - zoom_checked < 100) return;
    zoom_checked = t;
    FILE *f = fopen(ZOOM_FILE, "r");
    float z = 1.0f;
    if (f) { if (fscanf(f, "%f", &z) != 1) z = 1.0f; fclose(f); }
    if (z < 1.0f) z = 1.0f;
    if (z > 4.0f) z = 4.0f;
    if (z != zoom) LOG("zoom %.2f", z);
    zoom = z;
}

// Gentle tone curve and software gain on luma. ccf[] = matching chroma factor per input luma (x256):
// the software gain, faded out towards sensor clipping (clipped highlights must stay white).
static uint8_t ylut[256];
static int ccf[256];
static float lut_gain = -1;
static void make_lut(float gain) {
    if (gain == lut_gain) return;
    lut_gain = gain;
    for (int i = 0; i < 256; i++) {
        float x = (i - 16) * gain / 239.0f;  // video range black level 16
        if (x < 0) x = 0;
        if (x > 1) x = 1;
        float a = __builtin_powf(x, 0.92f);  // slight lift, then a mild S-curve (the ISP applies gamma)
        float g = a + 0.2f * (a - 0.5f) * (1.0f - __builtin_fabsf(2.0f * a - 1.0f));
        int v = 16 + (int)(g * 219.0f + 0.5f);
        ylut[i] = v > 255 ? 255 : v;
        float cg = gain > 2.0f ? 2.0f : gain;
        if (i > 225) cg *= i >= 250 ? 0.0f : (250 - i) / 25.0f;
        ccf[i] = (int)(cg * 256);
    }
}

static int awb_samples, awb_total;

static void reverse_bytes(uint8_t *p, int n) {
    for (int i = 0, j = n - 1; i < j; i++, j--) { uint8_t t = p[i]; p[i] = p[j]; p[j] = t; }
}

static inline uint8_t clip(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

// Map the NV12 ISP frame onto the out_w x out_h output: centre crop to the output aspect ratio,
// divided by the zoom factor, scaled with nearest neighbour (exact copy when sizes match).
// Applies the tone curve; measures luma and mid-tone RGB means for AE/AWB.
static double awb_sr, awb_sg, awb_sb;  // mid-tone RGB sums of the last frame (for grey-world AWB)
static void convert(struct cam *c, const uint8_t *nv12, float *ymean) {
    int ow = c->out_w, oh = c->out_h;
    make_lut(c->sgain);
    const uint8_t *uvp = nv12 + (size_t)isp_stride * isp_h;
    // crop window in the ISP frame
    int cw, ch;
    if ((long)isp_w * oh > (long)isp_h * ow) ch = isp_h, cw = (int)((long)isp_h * ow / oh);
    else cw = isp_w, ch = (int)((long)isp_w * oh / ow);
    cw = (int)(cw / zoom) & ~1;
    ch = (int)(ch / zoom) & ~1;
    if (cw < 2) cw = 2;
    if (ch < 2) ch = 2;
    int x0 = ((isp_w - cw) / 2) & ~1, y0 = ((isp_h - ch) / 2) & ~1;
    uint32_t sx = ((uint32_t)cw << 16) / ow, sy = ((uint32_t)ch << 16) / oh;
    int same = cw == ow && ch == oh;
    static int xmap[MAX_W], cmap[MAX_W / 2];
    for (int x = 0; x < ow; x++) xmap[x] = x0 + (int)(((uint32_t)x * sx) >> 16);
    for (int x = 0; x < ow / 2; x++) cmap[x] = (x0 / 2 + (int)(((uint32_t)(2 * x) * sx) >> 17)) * 2;

    uint64_t ys = 0;
    double sr = 0, sg = 0, sb = 0, gr_ = 0, gg_ = 0, gb_ = 0;
    int yn = 0, cn = 0, gn = 0;
    for (int r = 0; r < oh; r++) {
        int srow = same ? y0 + r : y0 + (int)(((uint32_t)r * sy) >> 16);
        const uint8_t *s = nv12 + (size_t)srow * isp_stride;
        uint8_t *d = py + (size_t)(c->rot180 ? oh - 1 - r : r) * ow;
        if (same) {
            s += x0;
            for (int x = 0; x < ow; x++) d[x] = ylut[s[x]];
            if (!(r & 7)) for (int x = 0; x < ow; x += 8) ys += s[x], yn++;
        } else {
            for (int x = 0; x < ow; x++) d[x] = ylut[s[xmap[x]]];
            if (!(r & 7)) for (int x = 0; x < ow; x += 8) ys += s[xmap[x]], yn++;
        }
        if (c->rot180 ^ c->mirror) reverse_bytes(d, ow);
    }
    for (int r = 0; r < oh / 2; r++) {
        int srow = same ? y0 / 2 + r : y0 / 2 + (int)(((uint32_t)(2 * r) * sy) >> 17);
        const uint8_t *s = uvp + (size_t)srow * isp_stride;
        const uint8_t *yrow = nv12 + (size_t)(srow * 2) * isp_stride;
        int dr = c->rot180 ? oh / 2 - 1 - r : r;
        uint8_t *du_ = pu + (size_t)dr * (ow / 2), *dv_ = pv + (size_t)dr * (ow / 2);
        for (int x = 0; x < ow / 2; x++) {
            int o = same ? x0 + 2 * x : cmap[x];
            int yy = yrow[o], uc = s[o] - 128, vc = s[o + 1] - 128;
            if (!(r & 3) && !(x & 3) && yy > 30 && yy < 220) {  // mid-tone RGB for the white balance
                int R = (yy << 8) + 359 * vc, G = (yy << 8) - 88 * uc - 183 * vc, B = (yy << 8) + 454 * uc;
                sr += R, sg += G, sb += B, cn++;
                if (uc > -24 && uc < 24 && vc > -24 && vc < 24) gr_ += R, gg_ += G, gb_ += B, gn++;  // near grey
            }
            int k = ccf[yy];
            du_[x] = clip(128 + ((uc * k) >> 8));
            dv_[x] = clip(128 + ((vc * k) >> 8));
        }
        if (c->rot180 ^ c->mirror) reverse_bytes(du_, ow / 2), reverse_bytes(dv_, ow / 2);
    }
    awb_samples = cn, awb_total = (oh / 8) * (ow / 8);
    *ymean = yn ? (float)ys / yn : 128;
    // prefer the near-grey samples (coloured objects don't bias them) when there are enough
    if (gn * 20 >= awb_total) awb_sr = gr_, awb_sg = gg_, awb_sb = gb_;
    else awb_sr = sr, awb_sg = sg, awb_sb = sb;
}

/* ---------- autofocus (contrast detection) ---------- */

// Lens codes 0..1023 (AD5823). Measured on the FZ-M1 (hal/afprobe): the lens rests on its stop up to
// code ~160 (= infinity), 25 cm is ~280, and by the lens equation (f 3.37 mm, ~2.5 codes/um) 10 cm is
// ~460 and 7 cm ~590. So the sweep covers AF_MIN..AF_MAX only, from far to near, in AF_COARSE_STEP
// steps; it stops early once the sharpness has clearly fallen past a peak, then refines around the best
// code in AF_FINE_STEP steps. One frame after a move still shows the old position, the next is settled
// (afprobe step), hence AF_SETTLE 1.
#define AF_MIN 128
#define AF_MAX 640
#define AF_COARSE_STEP 48
#define AF_FINE_STEP 12
#define AF_SETTLE 1
#define AF_INFINITY 160    // lens off its rest stop: sharp from ~2 m to infinity
#define AF_MIN_DETAIL 1.0f  // best coarse sharpness below this = flat/dark scene (text/objects give 5..100)
#define AF_FILE "/data/fzm1cam/af"
#define AF_STATE_FILE "/data/fzm1cam/afstate"
enum { AF_OFF, AF_COARSE, AF_FINE, AF_LOCKED, AF_WAIT };
static struct {
    int state, pos, settle, best_pos, from, to, step, falling, fixed;
    float best, locked_sharp, locked_y, last;
    float cx, cy;       // centre of the measuring window, 0..1 of the frame (tap point)
    int low_n, steady_n;
    long file_checked;
} af;

static void af_state_file(char st) {
    int fd = open(AF_STATE_FILE, O_WRONLY | O_TRUNC | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) return;
    fchmod(fd, 0666);  // the camera provider (user cameraserver) writes it too
    char b[2] = {st, '\n'};
    if (write(fd, b, 2) < 0) {}
    close(fd);
}

static void af_move(struct cam *c, int pos) {
    if (pos < 0) pos = 0;
    if (pos > 1023) pos = 1023;
    af.pos = pos, af.settle = AF_SETTLE;
    set_ctrl(c->vfd, V4L2_CID_FOCUS_ABSOLUTE, pos);
}

static void af_start(struct cam *c) {
    af.state = AF_COARSE, af.best = -1, af.falling = 0;
    af.from = AF_MIN, af.to = AF_MAX, af.step = AF_COARSE_STEP;
    af_move(c, AF_MIN);
    af_state_file('S');
    DBG("%s AF: sweep at %.2f %.2f", c->name, af.cx, af.cy);
}

static void af_reset(struct cam *c) {
    if (keep_af) return;
    af.state = AF_OFF, af.cx = af.cy = 0.5f;
    af_state_file('L');
    if (c->vfd < 0 || no_af) return;
    if (af.fixed > 0) { af_move(c, af.fixed - 1); return; }
    af_start(c);
    af.settle = 12;  // first sweep only once auto exposure has settled (dark start frames have no edges)
}

// Edge energy in a window at the centre of what the app sees, divided by the squared mean luma so
// exposure changes do not look like focus changes.
static float af_sharpness(const uint8_t *nv12, float *ymean) {
    int ww = (int)(isp_w / 4 / zoom), wh = (int)(isp_h / 4 / zoom);
    if (ww < 32) ww = 32;
    if (wh < 32) wh = 32;
    int x0 = (int)(af.cx * isp_w) - ww / 2, y0 = (int)(af.cy * isp_h) - wh / 2;
    if (x0 < 1) x0 = 1;
    if (y0 < 1) y0 = 1;
    if (x0 + ww > isp_w - 1) x0 = isp_w - 1 - ww;
    if (y0 + wh > isp_h - 1) y0 = isp_h - 1 - wh;
    uint64_t e = 0, ys = 0;
    int n = 0;
    for (int y = y0 + 1; y < y0 + wh - 1; y += 2) {
        const uint8_t *r = nv12 + (size_t)y * isp_stride;
        for (int x = x0 + 1; x < x0 + ww - 1; x++) {
            int dx = r[x + 1] - r[x - 1], dy = r[x + isp_stride] - r[x - isp_stride];
            e += dx * dx + dy * dy;
            ys += r[x], n++;
        }
    }
    float m = n ? (float)ys / n : 1;
    *ymean = m;
    return n ? (float)e / n / (m * m + 25.0f) * 1000.0f : 0;
}

// /data/fzm1cam/af: "1" = focus again now; "code N" = fixed lens position (0 = back to auto).
static void af_check_file(struct cam *c) {
    long t = now_ms();
    if (t - af.file_checked < 100) return;
    af.file_checked = t;
    char b[32] = "";
    int fd = open(AF_FILE, O_RDWR);
    if (fd < 0) return;
    int n = read(fd, b, sizeof b - 1);
    if (n > 0) {
        b[n] = 0;
        if (ftruncate(fd, 0)) {}
        if (!strncmp(b, "code", 4)) {
            int v = atoi(b + 4);
            af.fixed = v > 0 ? v + 1 : 0;
            LOG("%s AF: %s", c->name, af.fixed ? "fixed position" : "auto");
            af_reset(c);
            if (af.fixed) af.state = AF_OFF;
        } else if (b[0] == '1') {
            int x = 500, y = 500;
            sscanf(b + 1, "%d %d", &x, &y);
            if (c->vfd < 0 || no_af || af.fixed) {
                af_state_file('L');  // fixed-focus camera (front) or AF off: nothing to do
            } else {
                af.cx = x < 0 ? 0 : x > 1000 ? 1 : x / 1000.0f;
                if (c->mirror) af.cx = 1 - af.cx;  // the app's x is in the mirrored (output) image
                // the app sees the frame as delivered; the front image is turned, the rear is not
                af.cy = y < 0 ? 0 : y > 1000 ? 1 : y / 1000.0f;
                LOG("%s AF: focus requested at %.2f %.2f", c->name, af.cx, af.cy);
                af_start(c);
            }
        }
    }
    close(fd);
}

static void auto_focus(struct cam *c, const uint8_t *nv12) {
    af_check_file(c);
    if (c->vfd < 0 || no_af) return;
    if (af.state == AF_OFF) return;
    if (af.settle > 0) { af.settle--; return; }
    float ym, s = af_sharpness(nv12, &ym);
    switch (af.state) {
    case AF_COARSE:
    case AF_FINE:
        if (s > af.best) af.best = s, af.best_pos = af.pos, af.falling = 0;
        else if (s < af.best * 0.7f) af.falling++;
        DBG("%s AF: code %d sharpness %.1f", c->name, af.pos, s);
        if (af.pos + af.step <= af.to && !(af.state == AF_COARSE && af.falling >= 2)) {
            af_move(c, af.pos + af.step);
            break;
        }
        if (af.state == AF_COARSE && af.best < AF_MIN_DETAIL) {  // nothing to focus on: park at infinity
            af_move(c, AF_INFINITY);
            af.state = AF_LOCKED, af.locked_sharp = af.best, af.locked_y = ym, af.low_n = 0;
            af_state_file('L');
            LOG("%s AF: no detail (best %.1f), lens at infinity", c->name, af.best);
            break;
        }
        if (af.state == AF_COARSE) {  // refine around the coarse peak
            af.state = AF_FINE, af.falling = 0;
            af.from = af.best_pos - AF_COARSE_STEP + AF_FINE_STEP, af.to = af.best_pos + AF_COARSE_STEP - AF_FINE_STEP;
            if (af.from < AF_MIN) af.from = AF_MIN;
            if (af.to > AF_MAX) af.to = AF_MAX;
            af.step = AF_FINE_STEP;
            af.best = -1;
            af_move(c, af.from);
            break;
        }
        af_move(c, af.best_pos);
        af.state = AF_LOCKED, af.locked_sharp = af.best, af.locked_y = ym, af.low_n = 0;
        af_state_file('L');
        LOG("%s AF: locked at code %d (sharpness %.1f)", c->name, af.best_pos, af.best);
        break;
    case AF_LOCKED:
        // the scene changed: sharpness well below the locked value, or a big brightness change
        if (s < af.locked_sharp * 0.6f || ym > af.locked_y * 1.5f || ym < af.locked_y / 1.5f) af.low_n++;
        else af.low_n = 0;
        if (af.low_n >= 15) af.state = AF_WAIT, af.steady_n = 0, af.last = s;
        break;
    case AF_WAIT:  // wait until the picture is steady (camera no longer moving), then focus again
        if (s > af.last * 0.85f && s < af.last * 1.15f) af.steady_n++;
        else af.steady_n = 0;
        af.last = s;
        if (af.steady_n >= 8) af.cx = af.cy = 0.5f, af_start(c);  // new scene: back to the centre
        break;
    }
}

// Auto exposure. "total" = exposure lines * analogue gain/128 * software gain. Damped steps with a dead
// band (no oscillation), exposure in whole 10 ms steps once >= 10 ms (no 50 Hz mains flicker/banding).
static void auto_exposure(struct cam *c, float ymean, int frame) {
    if (frame % 4) return;  // the sensor applies new values ~2 frames later; measure after that
    const float target = 95.0f;
    if (ymean < 1) ymean = 1;
    float ratio = target / ymean;
    if (ratio > 0.88f && ratio < 1.14f) return;
    // far off: nearly the whole way at once; close: half way (in log terms) so it never oscillates
    ratio = (ratio > 1.6f || ratio < 0.62f) ? __builtin_powf(ratio, 0.85f) : __builtin_sqrtf(ratio);
    if (ratio > 3.0f) ratio = 3.0f;
    if (ratio < 0.33f) ratio = 0.33f;
    double total = (double)c->exp * c->gain / 128.0 * c->sgain * ratio;
    double hw_max = (double)c->exp_max * c->gain_max / 128.0;
    float sg = total > hw_max ? (float)(total / hw_max) : 1.0f;
    if (sg > 4.0f) sg = 4.0f;
    c->sgain = sg < 1.02f ? 1.0f : sg;
    if (total > hw_max) total = hw_max;
    int exp = total > c->exp_max ? c->exp_max : (int)total;
    if (exp >= c->lines_10ms) exp = exp / c->lines_10ms * c->lines_10ms;  // anti-banding (50 Hz)
    if (exp < 2) exp = 2;
    int gain = (int)(total / exp * 128.0);
    if (gain > c->gain_max) gain = c->gain_max;
    if (c->gain_step > 1) gain = (gain + c->gain_step / 2) / c->gain_step * c->gain_step;
    if (gain < c->gain_min) gain = c->gain_min;
    if (exp == c->exp && gain == c->gain) {
        DBG("%s AE: mean %.0f at limit, software gain %.2f", c->name, ymean, c->sgain);
        return;
    }
    c->exp = exp, c->gain = gain;
    apply_exposure(c);
    DBG("%s AE: mean %.0f -> exp %d gain %d sgain %.2f", c->name, ymean, exp, gain, c->sgain);
}

// Grey-world white balance on the ISP output: the residual cast says which way to move the gains;
// the wanted gains are projected onto the sensor's light-source locus (so a scene that is mostly one
// colour shifts the light source estimate, never the tint), smoothed, and sent to the ISP.
static void auto_white(struct cam *c, int frame) {
    if (frame % 4) return;
    if (awb_samples * 5 < awb_total) return;  // under 20% usable mid-tones (dark/blown scene): keep last values
    if (awb_sr <= 0 || awb_sb <= 0 || awb_sg <= 0) return;
    float rr = (float)(awb_sg / awb_sr), rb = (float)(awb_sg / awb_sb);
    if (rr > 0.97f && rr < 1.03f && rb > 0.97f && rb < 1.03f) return;  // close enough: leave the ISP alone
    // Step along the locus: project the wanted log-gain change onto the locus direction at t (a
    // global nearest-point search jumped to the wrong end for strongly coloured scenes).
    float dlr = 0.5f * __builtin_logf(rr), dlb = 0.5f * __builtin_logf(rb);  // cast is after matrix + gamma
    float r0, b0, r1, b1, t0 = c->t - 0.05f, t1 = c->t + 0.05f;
    if (t0 < 0) t0 = 0;
    if (t1 > c->ncol - 1) t1 = c->ncol - 1;
    locus_at(c, t0, &r0, &b0, NULL);
    locus_at(c, t1, &r1, &b1, NULL);
    float tr_ = (__builtin_logf(r1) - __builtin_logf(r0)) / (t1 - t0), tb_ = (__builtin_logf(b1) - __builtin_logf(b0)) / (t1 - t0);
    float dt = (dlr * tr_ + dlb * tb_) / (tr_ * tr_ + tb_ * tb_ + 1e-6f);
    if (dt > 0.5f) dt = 0.5f;
    if (dt < -0.5f) dt = -0.5f;
    float best_t = c->t + dt;
    if (best_t < 0) best_t = 0;
    if (best_t > c->ncol - 1) best_t = c->ncol - 1;
    float nt = c->t + 0.5f * (best_t - c->t);
    // what the locus can't explain goes into the tint, slowly and bounded
    float ntr = c->tint_r + 0.3f * (dlr - dt * tr_), ntb = c->tint_b + 0.3f * (dlb - dt * tb_);
    ntr = ntr > 0.08f ? 0.08f : ntr < -0.08f ? -0.08f : ntr;
    ntb = ntb > 0.08f ? 0.08f : ntb < -0.08f ? -0.08f : ntb;
    if (__builtin_fabsf(nt - c->t) < 0.01f && __builtin_fabsf(ntr - c->tint_r) < 0.004f &&
        __builtin_fabsf(ntb - c->tint_b) < 0.004f) return;
    c->t = nt, c->tint_r = ntr, c->tint_b = ntb;
    isp_colour(c);
    DBG("%s AWB: cast r %.2f b %.2f -> t %.2f (%s..) tint r %+.3f b %+.3f, gains r %.2f b %.2f", c->name, rr, rb,
        c->t, c->col[(int)c->t].light, c->tint_r, c->tint_b, c->awb_r, c->awb_b);
}

/* ---------- 8 MP still (rear) ---------- */

// The camera shim asks for a full-resolution photo when the HAL starts encoding a big JPEG:
//   /data/fzm1cam/stillreq  "<token> <w> <h> <max bytes>"   (aspect ratio of the app's JPEG, its buffer size)
//   /data/fzm1cam/stilldone "<token> ok|none"                 + /data/fzm1cam/still.jpg
// The ISP is switched to still capture (run mode 2, viewfinder post-processing off: with it on only
// one frame arrives), which streams the sensor's full 3264x2448 mode as NV12 3248x2432 (~6 fps).
// Exposure, lens position and colour stay as the preview left them. The app's preview gets the last
// preview frame again meanwhile.
#define STILL_REQ "/data/fzm1cam/stillreq"
#define STILL_DONE "/data/fzm1cam/stilldone"
#define STILL_JPEG "/data/fzm1cam/still.jpg"
#define STILL_W 3248
#define STILL_H 2432
#define STILL_SKIP 3          // frames before the one kept: exposure, colour and lens settle
#define STILL_TIMEOUT_MS 4000
#define CID_RUN_MODE 0x009a0d14  // "Atom ISP" subdev: 1 video, 2 still, 3 preview
#define CID_VFPP 0x009a0d19      // 0 enable, 1 disable scaler, 2 disable low latency
static int ispsd = -1;
static long still_checked;

static void still_done(long token, const char *res) {
    char b[48];
    int n = snprintf(b, sizeof b, "%ld %s\n", token, res);
    int fd = open(STILL_DONE ".tmp", O_WRONLY | O_TRUNC | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0) return;
    fchmod(fd, 0666);
    if (write(fd, b, n) < 0) {}
    close(fd);
    rename(STILL_DONE ".tmp", STILL_DONE);
}

// Crop (aspect ow:oh, zoom) of the full frame -> planar 4:2:0 with the preview's tone curve and
// chroma handling, mirrored like the preview, then JPEG (smaller quality until it fits max_bytes).
static unsigned long still_encode(struct cam *c, const uint8_t *nv12, int ow, int oh, unsigned long max_bytes,
                                  unsigned char **out) {
    int cw, ch;
    if ((long)isp_w * oh > (long)isp_h * ow) ch = isp_h, cw = (int)((long)isp_h * ow / oh);
    else cw = isp_w, ch = (int)((long)isp_w * oh / ow);
    cw = (int)(cw / zoom) & ~15, ch = (int)(ch / zoom) & ~15;
    int x0 = ((isp_w - cw) / 2) & ~1, y0 = ((isp_h - ch) / 2) & ~1;
    uint8_t *y = malloc((size_t)cw * ch), *u = malloc((size_t)cw * ch / 4), *v = malloc((size_t)cw * ch / 4);
    if (!y || !u || !v) { free(y), free(u), free(v); return 0; }
    make_lut(c->sgain);
    const uint8_t *uvp = nv12 + (size_t)isp_stride * isp_h;
    for (int r = 0; r < ch; r++) {
        const uint8_t *s = nv12 + (size_t)(y0 + r) * isp_stride + x0;
        uint8_t *d = y + (size_t)(c->rot180 ? ch - 1 - r : r) * cw;
        for (int x = 0; x < cw; x++) d[x] = ylut[s[x]];
        if (c->rot180 ^ c->mirror) reverse_bytes(d, cw);
    }
    for (int r = 0; r < ch / 2; r++) {
        const uint8_t *s = uvp + (size_t)(y0 / 2 + r) * isp_stride + x0;
        const uint8_t *yrow = nv12 + (size_t)(y0 + 2 * r) * isp_stride + x0;
        int dr = c->rot180 ? ch / 2 - 1 - r : r;
        uint8_t *du_ = u + (size_t)dr * (cw / 2), *dv_ = v + (size_t)dr * (cw / 2);
        for (int x = 0; x < cw / 2; x++) {
            int k = ccf[yrow[2 * x]];
            du_[x] = clip(128 + (((s[2 * x] - 128) * k) >> 8));
            dv_[x] = clip(128 + (((s[2 * x + 1] - 128) * k) >> 8));
        }
        if (c->rot180 ^ c->mirror) reverse_bytes(du_, cw / 2), reverse_bytes(dv_, cw / 2);
    }
    struct jpeg_compress_struct sj;
    struct jpeg_error_mgr se;
    sj.err = jpeg_std_error(&se);
    jpeg_create_compress(&sj);
    unsigned long size = 0;
    for (int q = 93; q >= 60; q -= 8) {
        unsigned char *buf = NULL;
        size = 0;
        jpeg_mem_dest(&sj, &buf, &size);
        sj.image_width = cw, sj.image_height = ch, sj.input_components = 3, sj.in_color_space = JCS_YCbCr;
        jpeg_set_defaults(&sj);
        jpeg_set_quality(&sj, q, TRUE);
        sj.raw_data_in = TRUE;
        sj.dct_method = JDCT_ISLOW;
        sj.comp_info[0].h_samp_factor = 2, sj.comp_info[0].v_samp_factor = 2;
        sj.comp_info[1].h_samp_factor = 1, sj.comp_info[1].v_samp_factor = 1;
        sj.comp_info[2].h_samp_factor = 1, sj.comp_info[2].v_samp_factor = 1;
        jpeg_start_compress(&sj, TRUE);
        JSAMPROW yr[16], ur[8], vr[8];
        JSAMPARRAY planes[3] = {yr, ur, vr};
        while (sj.next_scanline < sj.image_height) {
            int l = sj.next_scanline;
            for (int i = 0; i < 16; i++) yr[i] = y + (size_t)(l + i < ch ? l + i : ch - 1) * cw;
            for (int i = 0; i < 8; i++) {
                int rr = l / 2 + i < ch / 2 ? l / 2 + i : ch / 2 - 1;
                ur[i] = u + (size_t)rr * (cw / 2), vr[i] = v + (size_t)rr * (cw / 2);
            }
            jpeg_write_raw_data(&sj, planes, 16);
        }
        jpeg_finish_compress(&sj);
        LOG("%s still: %dx%d quality %d -> %lu KB", c->name, cw, ch, q, size / 1024);
        if (size + 65536 <= max_bytes) { *out = buf; break; }
        free(buf);
        size = 0;
    }
    jpeg_destroy_compress(&sj);
    free(y), free(u), free(v);
    return size;
}

// Stream the still mode until a settled frame arrives; returns its buffer index (ISP still running), or -1.
static int still_frame(struct cam *c, const uint8_t *keep, unsigned long keep_n) {
    isp = open(ISP_DEV, O_RDWR);
    if (isp < 0) return -1;
    int in = c->input;
    struct v4l2_format f = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    f.fmt.pix.width = STILL_W, f.fmt.pix.height = STILL_H;
    f.fmt.pix.pixelformat = V4L2_PIX_FMT_NV12, f.fmt.pix.field = V4L2_FIELD_NONE;
    struct v4l2_requestbuffers rb = {.count = 3, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    if (xioctl(isp, VIDIOC_S_INPUT, &in) || xioctl(isp, VIDIOC_S_FMT, &f) || f.fmt.pix.width < 3000 ||
        xioctl(isp, VIDIOC_REQBUFS, &rb)) {
        LOG("%s still: ISP setup failed (%ux%u): %s", c->name, f.fmt.pix.width, f.fmt.pix.height, strerror(errno));
        return -1;
    }
    isp_w = f.fmt.pix.width, isp_h = f.fmt.pix.height, isp_stride = f.fmt.pix.bytesperline;
    nbuf = rb.count < 8 ? rb.count : 8;
    live = c;
    DBG("%s still: ISP %dx%d stride %d size %u, %d buffers", c->name, isp_w, isp_h, isp_stride, f.fmt.pix.sizeimage, nbuf);
    for (int i = 0; i < nbuf; i++) {
        struct v4l2_buffer b = {.index = i, .type = rb.type, .memory = V4L2_MEMORY_MMAP};
        xioctl(isp, VIDIOC_QUERYBUF, &b);
        blen[i] = b.length;
        bmem[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, isp, b.m.offset);
        if (bmem[i] == MAP_FAILED) { nbuf = i; return -1; }
        xioctl(isp, VIDIOC_QBUF, &b);
    }
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(isp, VIDIOC_STREAMON, &t)) { LOG("%s still: STREAMON: %s", c->name, strerror(errno)); return -1; }
    if (c->sd < 0) c->sd = open_subdev(c->subdev);
    if (c->vcm && c->vfd < 0 && !no_af) c->vfd = open_subdev(c->vcm);
    apply_exposure(c);
    set_ctrl(c->vfd, V4L2_CID_FOCUS_ABSOLUTE, af.pos);
    c->sh_t = -1;
    isp_colour(c);
    long t0 = now_ms();
    for (int k = 0; now_ms() - t0 < STILL_TIMEOUT_MS;) {
        struct pollfd p = {isp, POLLIN, 0};
        int r = poll(&p, 1, 100);
        if (keep_n && write(c->lb, keep, keep_n) < 0) {}  // keep the app's preview fed
        if (r <= 0) continue;
        struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
        if (xioctl(isp, VIDIOC_DQBUF, &b)) continue;
        DBG("%s still: frame %d buf %d bytesused %u", c->name, k, b.index, b.bytesused);
        if (k++ >= STILL_SKIP) return b.index;
        if (k == 1) set_ctrl(c->vfd, V4L2_CID_FOCUS_ABSOLUTE, af.pos);  // the lens motor powers up with the sensor
        xioctl(isp, VIDIOC_QBUF, &b);
    }
    LOG("%s still: no frame in %d ms", c->name, STILL_TIMEOUT_MS);
    return -1;
}

// The ov8865 driver writes a new sensor mode only when the sensor powers up (runtime resume). After
// STREAMOFF the power-down is asynchronous: restart too soon and the sensor keeps the old mode while
// the ISP expects the new one (a half-size picture in the corner of the 8 MP frame). Wait for it.
static void wait_sensor_off(struct cam *c) {
    // an open lens motor subdev (a child device of the sensor) keeps the sensor powered: close both
    if (c->vfd >= 0) close(c->vfd), c->vfd = -1;
    if (c->sd >= 0) close(c->sd), c->sd = -1;
    const char *p = "/sys/bus/i2c/devices/i2c-OVTI8865:00/power/runtime_status";
    long t0 = now_ms();
    char b[16] = "";
    while (now_ms() - t0 < 1500) {
        int fd = open(p, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return;
        int n = read(fd, b, sizeof b - 1);
        close(fd);
        b[n > 0 ? n : 0] = 0;
        if (!strncmp(b, "suspended", 9)) { DBG("%s: sensor off after %ld ms", c->name, now_ms() - t0); return; }
        usleep(10000);
    }
    LOG("%s: sensor still %s after 1.5 s (mode change may not apply)", c->name, strtok(b, "\n"));
}

static void still_capture(struct cam *c, long token, int ow, int oh, unsigned long max_bytes) {
    long t0 = now_ms();
    enc_wait_idle();
    unsigned long keep_n = enc_last_size <= jbuf_size ? enc_last_size : 0;
    uint8_t *keep = keep_n ? malloc(keep_n) : NULL;
    if (keep) memcpy(keep, jbuf, keep_n);
    else keep_n = 0;
    isp_stop();
    if (ispsd < 0) ispsd = open_subdev("Atom ISP");
    set_ctrl(ispsd, CID_RUN_MODE, 2);
    set_ctrl(ispsd, CID_VFPP, 2);
    write_file("/proc/sys/vm/compact_memory", "1");
    wait_sensor_off(c);
    still_mode = 1;
    int bi = still_frame(c, keep, keep_n);
    unsigned char *jpg = NULL;
    unsigned long n = 0;
    long t1 = now_ms();
    if (bi >= 0 && !access("/data/fzm1cam/still.dump", F_OK)) {  // debug: keep the NV12 frame
        int fd = open("/data/fzm1cam/still.raw", O_WRONLY | O_TRUNC | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0) { if (write(fd, bmem[bi], (size_t)isp_stride * isp_h * 3 / 2) < 0) {} close(fd); }
    }
    if (bi >= 0) n = still_encode(c, bmem[bi], ow, oh, max_bytes, &jpg);
    isp_stop();
    still_mode = 0;
    set_ctrl(ispsd, CID_RUN_MODE, 3);
    set_ctrl(ispsd, CID_VFPP, 0);
    wait_sensor_off(c);
    if (n) {
        int fd = open(STILL_JPEG ".tmp", O_WRONLY | O_TRUNC | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0) fchmod(fd, 0644);  // the camera provider (cameraserver) reads it
        if (fd >= 0 && write(fd, jpg, n) == (ssize_t)n && !close(fd) && !rename(STILL_JPEG ".tmp", STILL_JPEG))
            still_done(token, "ok");
        else
            n = 0;
    }
    if (!n) still_done(token, "none");
    free(jpg);
    long t2 = now_ms();
    // back to the preview, lens and AF state as they were
    keep_af = 1;
    if (isp_start(c)) lb_release(c);
    keep_af = 0;
    free(keep);
    LOG("%s still: %s, capture %ld ms, encode %ld ms, back to preview %ld ms", c->name, n ? "done" : "FAILED",
        t1 - t0, t2 - t1, now_ms() - t2);
}

static void still_check(struct cam *c) {
    long t = now_ms();
    if (t - still_checked < 50) return;
    still_checked = t;
    int fd = open(STILL_REQ, O_RDWR);
    if (fd < 0) return;
    char b[96] = "";
    int n = read(fd, b, sizeof b - 1);
    if (n > 0 && ftruncate(fd, 0)) {}
    close(fd);
    if (n <= 0) return;
    b[n] = 0;
    long token = 0;
    int w = 0, h = 0;
    unsigned long max_bytes = 0;
    if (sscanf(b, "%ld %d %d %lu", &token, &w, &h, &max_bytes) != 4 || w <= 0 || h <= 0) return;
    LOG("%s still: request %ld for %dx%d (max %lu KB)", c->name, token, w, h, max_bytes / 1024);
    if (!c->vcm) { still_done(token, "none"); return; }  // front: a 2 MP sensor, the preview frame is all there is
    still_capture(c, token, w, h, max_bytes);
}

/* ---------- main ---------- */

static void on_sig(int s) { (void)s; quit = 1; }

int main(int argc, char **argv) {
    for (int o; (o = getopt(argc, argv, "vq:RLF")) != -1;) {
        if (o == 'v') verbose = 1;
        else if (o == 'q') quality = atoi(optarg);
        else if (o == 'L') no_lsc = 1;
        else if (o == 'F') no_af = 1;
        else if (o == 'R') cams[1].rot180 = 0;  // front image as the sensor gives it (no 180 deg turn)
        else return 1;
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);
    make_lut(1.0f);
    jc.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&jc);
    size_t maxpix = (size_t)MAX_W * MAX_H;
    for (int i = 0; i < 2; i++) bufs[i][0] = malloc(maxpix), bufs[i][1] = malloc(maxpix / 4), bufs[i][2] = malloc(maxpix / 4);
    py = bufs[0][0], pu = bufs[0][1], pv = bufs[0][2];
    pthread_t enc_th;
    pthread_create(&enc_th, NULL, encoder, NULL);
    jbuf_size = maxpix;
    jbuf = malloc(jbuf_size);
    for (int i = 0; i < 2; i++) {
        struct cam *c = &cams[i];
        c->sd = -1, c->vfd = -1;
        c->exp = c->exp_max / 2, c->gain = c->gain_min * 2, c->dgain = 1024, c->sgain = 1.0f, c->t = 1.0f;  // start at D50
        if (lb_open(c)) return 1;
        LOG("%s: waiting for readers on %s", c->name, c->lb_dev);
    }
    int frame = 0, skip_n = 0;
    long stats_t = now_ms(), enc_ms = 0;
    int stats_n = 0;
    while (!quit) {
        struct pollfd p[3] = {{cams[0].lb, POLLPRI, 0}, {cams[1].lb, POLLPRI, 0}, {isp, POLLIN, 0}};
        int r = poll(p, isp >= 0 ? 3 : 2, isp >= 0 ? 2000 : 5000);
        if (r < 0 && errno != EINTR) { LOG("poll: %s", strerror(errno)); break; }
        for (int i = 0; i < 2; i++) if (p[i].revents & POLLPRI) lb_events(&cams[i]);

        // The newest reader wins (the ISP can stream one sensor at a time).
        struct cam *want = NULL;
        for (int i = 0; i < 2; i++)
            if (cams[i].users && (!want || cams[i].since > want->since)) want = &cams[i];
        if (want != live) {
            struct cam *old = live;
            enc_wait_idle();
            isp_stop();
            if (old) lb_release(old);  // let the next reader choose a new size
            if (want && (lb_claim(want) || isp_start(want))) {
                // The app keeps re-requesting a failed stream: back off (0.5 s doubling to 8 s) so a
                // wedged sensor does not cost a CPU core in drop_caches + ISP setup 4 times a second.
                int ms = 500 << (start_fails < 4 ? start_fails : 4);
                start_fails++;
                LOG("%s: could not start (%d in a row), next try in %d ms", want->name, start_fails, ms);
                lb_release(want);  // users reset; retried when the app re-opens
                usleep(ms * 1000);
            } else if (want) {
                start_fails = 0;
            }
            frame = 0;
            continue;
        }
        if (isp < 0) continue;
        if (r == 0) {  // ISP stalled: restart it
            LOG("%s: no frame for 2 s, restarting ISP", live->name);
            struct cam *c = live;
            enc_wait_idle();
            isp_stop();
            if (isp_start(c)) lb_release(c);
            continue;
        }
        if (!(p[2].revents & POLLIN)) continue;
        struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
        if (xioctl(isp, VIDIOC_DQBUF, &b)) { LOG("DQBUF: %s", strerror(errno)); continue; }
        // v4l2loopback has no flow control: a writer much faster than the HAL laps buffers the HAL is
        // still decoding (torn frames, failed photos). Big sizes: at most 20 fps (every third frame skipped).
        if ((long)live->out_w * live->out_h > 1300000 && ++skip_n % 3 == 0) {
            xioctl(isp, VIDIOC_QBUF, &b);
            continue;
        }
        long t0 = now_ms();
        read_zoom();
        float ym;
        convert(live, bmem[b.index], &ym);
        auto_focus(live, bmem[b.index]);
        xioctl(isp, VIDIOC_QBUF, &b);
        auto_exposure(live, ym, frame);
        auto_white(live, frame + 2);  // interleaved with AE (both every 4 frames)
        enc_ms += now_ms() - t0;  // conversion time (encoding runs in the encoder thread)
        enc_submit(live->lb, live->out_w, live->out_h);
        unsigned long sz = enc_last_size;
        still_check(live);  // 8 MP photo requested by the camera shim (rear only)
        if (!live) continue;  // the preview did not come back after it
        frame++, stats_n++;
        if (verbose && now_ms() - stats_t >= 5000) {
            LOG("%s: %.1f fps, convert %ld ms, encode %ld ms, %dx%d jpeg %lu KB, Y %.0f, light %.2f (%s) wb r %.2f b %.2f, exp %d gain %d",
                live->name, stats_n * 1000.0 / (now_ms() - stats_t), enc_ms / stats_n, enc_ms_total / stats_n, live->out_w, live->out_h,
                sz / 1024, ym, live->t, live->col[(int)live->t].light, live->awb_r, live->awb_b, live->exp, live->gain);
            stats_t = now_ms(), stats_n = 0, enc_ms = 0, enc_ms_total = 0;
        }
    }
    enc_wait_idle();
    isp_stop();
    LOG("exiting");
    return 0;
}
