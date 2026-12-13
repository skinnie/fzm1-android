// gps.qmi.so: legacy Android GPS HAL (hardware/gps.h) for the Panasonic FZ-M1's Sierra EM7305, on top of the
// qmigps daemon. qmigps (root) owns the modem and serves NMEA on the abstract unix socket @qmigps; this HAL
// (loaded by android.hardware.gnss@1.0-service as user gps) sends "START"/"STOP" when Android starts/stops
// location, so the modem's GPS only runs while an app wants a position, and turns each second's NMEA into one
// complete location (GGA position + altitude, RMC speed/bearing/date) plus the GPS/GLONASS/SBAS satellites.
// Assistance: Android's network time (inject_time), Wi-Fi/cell location (inject_location) and XTRA file
// (GpsXtraInterface, downloaded by Android from LONGTERM_PSDS_SERVER_* in gps_debug.conf) go to qmigps,
// which feeds the modem; when the modem asks for XTRA data or the time, qmigps sends "#XTRA_REQ" /
// "#TIME_REQ" and this HAL asks Android for them.
// Selected with ro.hardware.gps=qmi (set by the fzm1-gps KernelSU module).
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <android/log.h>
#include <hardware/gps.h>

#define TAG "gps_qmi"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)

#define SOCKET_NAME "qmigps"
#define UERE_M 4.0f  // user equivalent range error: horizontal accuracy (68%) ~ HDOP x UERE

static GpsCallbacks *cbs;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int sock = -1;        // connection to qmigps, guarded by lock
static int started;          // Android wants positions, guarded by lock
static int quit;
static pthread_t worker_thread;
static GpsXtraCallbacks *xtra_cbs;
// Last assistance from Android, re-sent whenever we (re)connect to qmigps. Guarded by lock.
static struct { int have; GpsUtcTime utc; int64_t boot; int unc; } last_time;
static struct { int have; double lat, lon; float acc; GpsUtcTime utc; } last_pos;

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int64_t boot_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_BOOTTIME, &t);  // = SystemClock.elapsedRealtime()
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

// Write all of buf to qmigps; called with lock held. Drops the connection on failure.
static int send_locked(const void *buf, size_t len) {
    const char *p = buf;
    while (sock >= 0 && len) {
        ssize_t w = write(sock, p, len);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            LOGW("write to qmigps: %s", strerror(errno));
            return -1;
        }
        p += w;
        len -= w;
    }
    return sock >= 0 ? 0 : -1;
}

static void sendf_locked(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void sendf_locked(const char *fmt, ...) {
    char b[160];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0 && n < (int)sizeof b) send_locked(b, n);
}

static void send_time_locked(void) {
    if (!last_time.have) return;
    int64_t age = boot_ms() - last_time.boot;
    sendf_locked("TIME %lld %d\n", (long long)(last_time.utc + age), last_time.unc);
}

static void send_pos_locked(void) {
    if (last_pos.have)
        sendf_locked("POS %.7f %.7f %.1f %lld\n", last_pos.lat, last_pos.lon, last_pos.acc, (long long)last_pos.utc);
}

// Tell qmigps what Android wants; called with lock held.
static void send_state_locked(void) {
    sendf_locked("%s\n", started ? "START" : "STOP");
}

/* ---- NMEA ---- */

#define MAXF 24

// Split a checksum-verified sentence into fields (in place). Returns the field count, 0 if invalid.
static int split(char *s, char **f) {
    if (s[0] != '$') return 0;
    char *star = strrchr(s, '*');
    if (!star || strlen(star) < 3) return 0;
    unsigned sum = 0;
    for (char *p = s + 1; p < star; p++) sum ^= (unsigned char)*p;
    if (sum != strtoul(star + 1, NULL, 16)) return 0;
    *star = 0;
    int n = 0;
    for (char *p = s + 1; n < MAXF;) {
        f[n++] = p;
        char *c = strchr(p, ',');
        if (!c) break;
        *c = 0;
        p = c + 1;
    }
    return n;
}

// ddmm.mmmm + hemisphere -> degrees
static double coord(const char *v, const char *hemi) {
    if (!*v) return NAN;
    double x = atof(v);
    int deg = (int)(x / 100);
    double d = deg + (x - deg * 100) / 60.0;
    return (*hemi == 'S' || *hemi == 'W') ? -d : d;
}

static struct {
    char time[16];
    int quality;
    double lat, lon, alt;
    float hdop;
    int have;
} gga;

static struct {
    char time[16];
    int valid, has_speed, has_bearing;
    float speed, bearing;
    GpsUtcTime ts;
    int have;
} rmc;

// UTC ms from RMC date (ddmmyy) and time (hhmmss.ss). Old receivers can be 1024 weeks behind (GPS week
// rollover); bring such dates forward to the present.
static GpsUtcTime utc_ms(const char *date, const char *tod) {
    if (strlen(date) < 6 || strlen(tod) < 6) return 0;
    struct tm t = {0};
    t.tm_mday = (date[0] - '0') * 10 + date[1] - '0';
    t.tm_mon = (date[2] - '0') * 10 + date[3] - '0' - 1;
    t.tm_year = 100 + (date[4] - '0') * 10 + date[5] - '0';
    t.tm_hour = (tod[0] - '0') * 10 + tod[1] - '0';
    t.tm_min = (tod[2] - '0') * 10 + tod[3] - '0';
    t.tm_sec = (tod[4] - '0') * 10 + tod[5] - '0';
    double frac = tod[6] == '.' ? atof(tod + 6) : 0;
    int64_t ms = (int64_t)timegm(&t) * 1000 + (int64_t)(frac * 1000);
    const int64_t week1024 = 1024LL * 7 * 86400 * 1000;
    int64_t now = now_ms();
    if (now > 1700000000000LL)  // system clock is set (after 2023)
        while (ms < now - 30LL * 86400 * 1000) ms += week1024;
    return ms;
}

static void report_location(void) {
    if (!gga.have || !rmc.have || strcmp(gga.time, rmc.time)) return;
    gga.have = rmc.have = 0;
    if (gga.quality <= 0 || !rmc.valid || isnan(gga.lat) || isnan(gga.lon)) return;
    GpsLocation l = {.size = sizeof l};
    l.flags = GPS_LOCATION_HAS_LAT_LONG;
    l.latitude = gga.lat;
    l.longitude = gga.lon;
    if (!isnan(gga.alt)) { l.altitude = gga.alt; l.flags |= GPS_LOCATION_HAS_ALTITUDE; }
    if (rmc.has_speed) { l.speed = rmc.speed; l.flags |= GPS_LOCATION_HAS_SPEED; }
    if (rmc.has_bearing) { l.bearing = rmc.bearing; l.flags |= GPS_LOCATION_HAS_BEARING; }
    if (gga.hdop > 0) {
        l.accuracy = gga.hdop * UERE_M;
        if (l.accuracy < 2.0f) l.accuracy = 2.0f;
        l.flags |= GPS_LOCATION_HAS_ACCURACY;
    }
    l.timestamp = rmc.ts ? rmc.ts : now_ms();
    cbs->location_cb(&l);
}

/* satellites: one list per talker being filled (GSV parts), one committed */
#define MAXSV 32
struct sv { int16_t svid; GnssConstellationType cons; float cn0, el, az; };
static struct svlist { struct sv sv[MAXSV]; int n; } gsv_fill[2], gsv_done[2];  // 0 = GP, 1 = GL
static int used_gps[MAXSV], n_used_gps, used_glo[MAXSV], n_used_glo;            // NMEA PRNs in the fix

// NMEA PRN -> Android svid and constellation
static void map_prn(int prn, int16_t *svid, GnssConstellationType *c) {
    if (prn >= 1 && prn <= 32) { *svid = prn; *c = GNSS_CONSTELLATION_GPS; }
    else if (prn >= 33 && prn <= 64) { *svid = prn + 87; *c = GNSS_CONSTELLATION_SBAS; }
    else if (prn >= 65 && prn <= 96) { *svid = prn - 64; *c = GNSS_CONSTELLATION_GLONASS; }
    else { *svid = prn; *c = GNSS_CONSTELLATION_UNKNOWN; }
}

static int is_used(int16_t svid, GnssConstellationType c) {
    if (c == GNSS_CONSTELLATION_GLONASS) {
        for (int i = 0; i < n_used_glo; i++) if (used_glo[i] - 64 == svid) return 1;
        return 0;
    }
    for (int i = 0; i < n_used_gps; i++) {
        int16_t s; GnssConstellationType k;
        map_prn(used_gps[i], &s, &k);
        if (s == svid && k == c) return 1;
    }
    return 0;
}

static void report_svs(void) {
    if (cbs->size >= offsetof(GpsCallbacks, gnss_sv_status_cb) + sizeof(cbs->gnss_sv_status_cb) &&
        cbs->gnss_sv_status_cb) {
        GnssSvStatus st = {.size = sizeof st};
        for (int k = 0; k < 2; k++)
            for (int i = 0; i < gsv_done[k].n && st.num_svs < GNSS_MAX_SVS; i++) {
                struct sv *s = &gsv_done[k].sv[i];
                GnssSvInfo *o = &st.gnss_sv_list[st.num_svs++];
                o->size = sizeof *o;
                o->svid = s->svid;
                o->constellation = s->cons;
                o->c_n0_dbhz = s->cn0;
                o->elevation = s->el;
                o->azimuth = s->az;
                o->flags = is_used(s->svid, s->cons) ? GNSS_SV_FLAGS_USED_IN_FIX : GNSS_SV_FLAGS_NONE;
            }
        cbs->gnss_sv_status_cb(&st);
    }
}

static void on_gsv(char **f, int n, int k) {
    if (n < 4) return;
    int total = atoi(f[1]), num = atoi(f[2]);
    struct svlist *l = &gsv_fill[k];
    if (num == 1) l->n = 0;
    for (int i = 4; i < n && l->n < MAXSV; i += 4) {  // per satellite: PRN, elevation, azimuth, C/N0
        if (!*f[i]) continue;
        struct sv *s = &l->sv[l->n];
        map_prn(atoi(f[i]), &s->svid, &s->cons);
        s->el = i + 1 < n && *f[i + 1] ? atof(f[i + 1]) : 0;
        s->az = i + 2 < n && *f[i + 2] ? atof(f[i + 2]) : 0;
        s->cn0 = i + 3 < n && *f[i + 3] ? atof(f[i + 3]) : 0;
        l->n++;
    }
    if (num == total) gsv_done[k] = *l;
}

static void on_gsa(char **f, int n) {
    if (n < 15) return;
    if (f[2][0] == '1') { n_used_gps = n_used_glo = 0; return; }  // no fix
    int prns[12], np = 0, glo = 0;
    for (int i = 3; i < 15; i++)
        if (*f[i]) { prns[np] = atoi(f[i]); glo |= prns[np] >= 65 && prns[np] <= 96; np++; }
    if (!np) return;  // GNGSA for a system with nothing in use: keep the other list
    if (glo) { memcpy(used_glo, prns, np * sizeof *prns); n_used_glo = np; }
    else { memcpy(used_gps, prns, np * sizeof *prns); n_used_gps = np; }
}

static void on_sentence(char *line) {
    size_t len = strlen(line);
    if (cbs->nmea_cb) cbs->nmea_cb(now_ms(), line, (int)len);
    char *f[MAXF];
    int n = split(line, f);
    if (n < 1 || strlen(f[0]) != 5) return;
    const char *talker = f[0], *type = f[0] + 2;
    if (!strcmp(type, "GGA") && n >= 12) {
        snprintf(gga.time, sizeof gga.time, "%s", f[1]);
        gga.lat = coord(f[2], f[3]);
        gga.lon = coord(f[4], f[5]);
        gga.quality = atoi(f[6]);
        gga.hdop = *f[8] ? atof(f[8]) : 0;
        // Android wants height above the WGS84 ellipsoid: GGA gives mean sea level + geoid separation.
        gga.alt = *f[9] ? atof(f[9]) + (*f[11] ? atof(f[11]) : 0) : NAN;
        gga.have = 1;
        report_svs();
        report_location();
    } else if (!strcmp(type, "RMC") && n >= 10) {
        snprintf(rmc.time, sizeof rmc.time, "%s", f[1]);
        rmc.valid = f[2][0] == 'A';
        rmc.has_speed = *f[7] != 0;
        rmc.speed = atof(f[7]) * 0.514444f;  // knots -> m/s
        rmc.has_bearing = *f[8] != 0;
        rmc.bearing = atof(f[8]);
        rmc.ts = utc_ms(f[9], f[1]);
        rmc.have = 1;
        report_location();
    } else if (!strcmp(type, "GSV")) {
        if (!strncmp(talker, "GP", 2)) on_gsv(f, n, 0);
        else if (!strncmp(talker, "GL", 2)) on_gsv(f, n, 1);
    } else if (!strcmp(type, "GSA")) {
        on_gsa(f, n);
    }
}

/* ---- worker: connection to qmigps ---- */

// Messages from qmigps (not NMEA). Runs on the worker thread, which Android created (create_thread_cb),
// so calling back into the framework from here is allowed.
static void on_daemon(const char *line) {
    if (!strncmp(line, "#XTRA_REQ", 9)) {
        LOGI("modem wants XTRA data%s", xtra_cbs && xtra_cbs->download_request_cb ? ", asking Android" : " (no XTRA callbacks)");
        if (xtra_cbs && xtra_cbs->download_request_cb) xtra_cbs->download_request_cb();
    } else if (!strncmp(line, "#TIME_REQ", 9)) {
        LOGI("modem wants the time, asking Android");
        if (cbs && cbs->request_utc_time_cb) cbs->request_utc_time_cb();
    } else {
        LOGI("qmigps: %s", line + 1);
    }
}

static int connect_qmigps(void) {
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    size_t nl = strlen(SOCKET_NAME);
    memcpy(a.sun_path + 1, SOCKET_NAME, nl);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -1;
    if (connect(s, (struct sockaddr *)&a, offsetof(struct sockaddr_un, sun_path) + 1 + nl)) {
        close(s);
        return -1;
    }
    return s;
}

static void worker(void *arg) {
    (void)arg;
    char buf[4096];
    size_t have = 0;
    int warned = 0;
    while (!quit) {
        pthread_mutex_lock(&lock);
        int s = sock;
        pthread_mutex_unlock(&lock);
        if (s < 0) {
            s = connect_qmigps();
            if (s < 0) {
                if (!warned++) LOGW("qmigps not reachable on @%s, retrying", SOCKET_NAME);
                sleep(2);
                continue;
            }
            LOGI("connected to qmigps");
            warned = 0;
            have = 0;
            pthread_mutex_lock(&lock);
            sock = s;
            send_time_locked();
            send_pos_locked();
            send_state_locked();
            pthread_mutex_unlock(&lock);
        }
        struct pollfd p = {s, POLLIN, 0};
        if (poll(&p, 1, 1000) <= 0) continue;
        ssize_t n = read(s, buf + have, sizeof buf - 1 - have);
        if (n <= 0) {
            LOGW("qmigps closed the connection");
            pthread_mutex_lock(&lock);
            close(sock);
            sock = -1;
            pthread_mutex_unlock(&lock);
            continue;
        }
        have += n;
        buf[have] = 0;
        char *line = buf, *nl;
        while ((nl = strpbrk(line, "\r\n"))) {
            *nl = 0;
            if (*line == '#') on_daemon(line);
            else if (*line) on_sentence(line);
            line = nl + 1;
        }
        have = strlen(line);
        memmove(buf, line, have);
        if (have >= sizeof buf - 1) have = 0;  // garbage without line ends
    }
}

/* ---- GpsInterface ---- */

static int gps_init(GpsCallbacks *callbacks) {
    cbs = callbacks;
    if (cbs->set_capabilities_cb) cbs->set_capabilities_cb(GPS_CAPABILITY_SCHEDULING | GPS_CAPABILITY_ON_DEMAND_TIME);
    if (cbs->size >= offsetof(GpsCallbacks, set_system_info_cb) + sizeof(cbs->set_system_info_cb) &&
        cbs->set_system_info_cb) {
        GnssSystemInfo info = {.size = sizeof info, .year_of_hw = 2014};
        cbs->set_system_info_cb(&info);
    }
    if (!worker_thread) {
        quit = 0;
        worker_thread = cbs->create_thread_cb("gps_qmi", worker, NULL);
    }
    LOGI("init");
    return 0;
}

static void set_started(int on) {
    pthread_mutex_lock(&lock);
    started = on;
    send_state_locked();
    pthread_mutex_unlock(&lock);
    if (cbs && cbs->status_cb) {
        GpsStatus st = {.size = sizeof st, .status = on ? GPS_STATUS_SESSION_BEGIN : GPS_STATUS_SESSION_END};
        cbs->status_cb(&st);
    }
    LOGI("%s", on ? "start" : "stop");
}

static int gps_start(void) { set_started(1); return 0; }
static int gps_stop(void) { set_started(0); return 0; }

static void gps_cleanup(void) {
    set_started(0);
    // The worker stays: the GNSS service may init again; it owns the reconnect loop.
}

// time = UTC (ms) from NTP at elapsedRealtime() == ref, +-unc ms.
static int gps_inject_time(GpsUtcTime t, int64_t ref, int unc) {
    pthread_mutex_lock(&lock);
    last_time.have = 1;
    last_time.utc = t;
    last_time.boot = ref;
    last_time.unc = unc;
    send_time_locked();
    pthread_mutex_unlock(&lock);
    LOGI("inject time %lld (+-%d ms)", (long long)t, unc);
    return 0;
}

// Android's best non-GPS location (Wi-Fi / cell / fused), accuracy in metres.
static int gps_inject_location(double lat, double lon, float acc) {
    pthread_mutex_lock(&lock);
    last_pos.have = 1;
    last_pos.lat = lat;
    last_pos.lon = lon;
    last_pos.acc = acc;
    last_pos.utc = now_ms();
    send_pos_locked();
    pthread_mutex_unlock(&lock);
    LOGI("inject location (accuracy %.0f m)", acc);
    return 0;
}

/* ---- XTRA (Android's "PSDS") ---- */

static int xtra_init(GpsXtraCallbacks *callbacks) {
    xtra_cbs = callbacks;
    return 0;
}

static int xtra_inject(char *data, int length) {
    if (!data || length <= 0 || length > 65535) {
        LOGW("XTRA file of %d bytes refused", length);
        return -1;
    }
    pthread_mutex_lock(&lock);
    char hdr[32];
    int hl = snprintf(hdr, sizeof hdr, "XTRA %d\n", length);
    int r = sock < 0 ? -1 : send_locked(hdr, hl);
    if (!r) r = send_locked(data, length);
    pthread_mutex_unlock(&lock);
    LOGI("XTRA file, %d bytes: %s", length, r ? "qmigps not reachable" : "sent to qmigps");
    return r;
}

static const GpsXtraInterface xtra_interface = {
    .size = sizeof(GpsXtraInterface),
    .init = xtra_init,
    .inject_xtra_data = xtra_inject,
};
static void gps_delete_aiding_data(GpsAidingData f) { (void)f; }
static int gps_set_position_mode(GpsPositionMode mode, GpsPositionRecurrence rec, uint32_t interval,
                                 uint32_t acc, uint32_t time) {
    (void)mode; (void)rec; (void)acc; (void)time;
    LOGI("position mode: interval %u ms (modem reports at 1 s)", interval);
    return 0;
}
static const void *gps_get_extension(const char *name) {
    if (name && !strcmp(name, GPS_XTRA_INTERFACE)) return &xtra_interface;
    return NULL;
}

static const GpsInterface gps_interface = {
    .size = sizeof(GpsInterface),
    .init = gps_init,
    .start = gps_start,
    .stop = gps_stop,
    .cleanup = gps_cleanup,
    .inject_time = gps_inject_time,
    .inject_location = gps_inject_location,
    .delete_aiding_data = gps_delete_aiding_data,
    .set_position_mode = gps_set_position_mode,
    .get_extension = gps_get_extension,
};

/* ---- hw module ---- */

static const GpsInterface *get_gps_interface(struct gps_device_t *dev) { (void)dev; return &gps_interface; }

static int close_gps(struct hw_device_t *dev) { free(dev); return 0; }

static int open_gps(const struct hw_module_t *module, const char *id, struct hw_device_t **device) {
    (void)id;
    struct gps_device_t *dev = calloc(1, sizeof *dev);
    if (!dev) return -ENOMEM;
    dev->common.tag = HARDWARE_DEVICE_TAG;
    dev->common.version = 0;
    dev->common.module = (struct hw_module_t *)module;
    dev->common.close = close_gps;
    dev->get_gps_interface = get_gps_interface;
    *device = &dev->common;
    return 0;
}

static struct hw_module_methods_t gps_module_methods = {.open = open_gps};

__attribute__((visibility("default"))) struct hw_module_t HAL_MODULE_INFO_SYM = {
    .tag = HARDWARE_MODULE_TAG,
    .version_major = 1,
    .version_minor = 0,
    .id = GPS_HARDWARE_MODULE_ID,
    .name = "QMI PDS GPS (Sierra EM7305, via qmigps)",
    .author = "André + Claude",
    .methods = &gps_module_methods,
};
