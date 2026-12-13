// qmigps: GPS from a Qualcomm/Sierra modem over QMI PDS (for modems without the LOC service, e.g. the
// FZ-M1's EM7305), as NMEA, plus assistance data (XTRA, time, rough position) for fast fixes.
// Run on the tablet as root:
//   qmigps [-d /dev/cdc-wdm0] [-u usbdir] [-t seconds] [-a xtra-cache] [-p link | -l name] [-s GPGGA,...]
//     -t N    run N seconds (default 60); -t 0 = daemon: run until killed and re-attach after modem resets
//     -u dir  the modem's /sys/bus/usb/devices/<port>: switch it to USB configuration 1 (QMI) when needed
//     -a file where to keep the last XTRA file (re-injected when the modem asks again, e.g. after a reboot)
//     -p link NMEA into a new pseudo-terminal, `link` (e.g. /dev/ttyGNSS0) -> its slave, for a serial-NMEA
//             GPS HAL; only the classic sentences in -s pass. GPS tracks all the time.
//     -l name server for the gps.qmi HAL on the abstract unix socket `name` (see "Socket protocol").
//   Without -p/-l: NMEA on stdout, tracking all the time.
//   Control client: qmigps -C name [-n] [-x xtra.bin] [-t seconds] [command ...]
//     sends the commands (and the XTRA file) to a running daemon and prints its "#" replies (-n: NMEA too).
//
// Socket protocol (lines; up to 4 clients: root, system or gps only):
//   START / STOP        this client wants the GPS on / off (on while any client wants it)
//   TIME <utc_ms> <unc_ms>              current UTC time (e.g. from NTP) -> PDS Inject Absolute Time
//   POS <lat> <lon> <acc_m> <utc_ms>    rough position (Wi-Fi / cell)    -> PDS Inject Position Data
//   XTRA <bytes>\n<bytes of xtra.bin>   XTRA file                        -> PDS Inject XTRA Data, cached
//   INFO                                XTRA validity and engine state, as a "#INFO ..." reply
// The daemon sends every NMEA sentence, plus "#XTRA_REQ <url> ..." when the modem wants new XTRA data,
// "#TIME_REQ" when it wants the time, and "#OK ..." / "#ERR ..." replies to commands.
// Talks only to the PDS service through its own client ID; releases it on exit.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define SVC_PDS 0x06
#define XTRA_CHUNK 1536                 // per Inject XTRA Data message (as in Bjørn Mork's qmi.pl)
#define XTRA_MAX (64 * 1024 - 1)        // the total length field is 16 bits
#define XTRA_FRESH_S (12 * 3600)        // younger cache: inject it instead of asking Android for a new one
#define XTRA_USABLE_S (6 * 24 * 3600)   // older cache: useless (XTRA predicts about 7 days)

static int fd = -1;
static uint8_t cid;
static uint16_t txn = 1;
static int out_fd = -1;                  // stdout or pty master
static int listen_fd = -1;
static int always_track;                 // pty / stdout modes
static const char *xtra_cache;
static volatile sig_atomic_t stop;

#define MAXC 4
static struct client {
    int fd;
    int uid;
    int want;                            // wants the GPS on
    char line[256];
    int ll;
    uint8_t *bin;                        // XTRA upload in progress
    int bin_len, bin_got;
} cl[MAXC];

// Assistance state, kept across modem sessions.
static struct { int have; int64_t utc_ms, boot_ms; int unc_ms; } tref;                  // last TIME
static struct { int have; double lat, lon; float acc; int64_t utc_ms; } pref;          // last POS
static int xtra_requested, time_requested;                                              // set by indications
static char xtra_urls[512];

static void on_signal(int s) { (void)s; stop = 1; }

static void put16(uint8_t *p, uint16_t v) { p[0] = v & 0xff; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = v >> (8 * i); }
static void put64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = v >> (8 * i); }
static uint16_t get16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return get16(p) | (uint32_t)get16(p + 2) << 16; }

static int64_t clock_ms(clockid_t c) {
    struct timespec t;
    clock_gettime(c, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void logf_(const char *fmt, ...) {
    char ts[32];
    time_t now = time(NULL);
    strftime(ts, sizeof ts, "%m-%d %H:%M:%S", localtime(&now));
    fprintf(stderr, "%s qmigps: ", ts);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

// Find a TLV in a message body; returns its value pointer and sets *len, or NULL.
static const uint8_t *tlv_find(const uint8_t *tlvs, int n, uint8_t type, uint16_t *len) {
    for (int i = 0; i + 3 <= n;) {
        uint16_t l = get16(tlvs + i + 1);
        if (i + 3 + l > n) break;
        if (tlvs[i] == type) { *len = l; return tlvs + i + 3; }
        i += 3 + l;
    }
    return NULL;
}

// Append a TLV at p; returns the bytes written.
static int tlv_put(uint8_t *p, uint8_t type, const void *v, uint16_t len) {
    p[0] = type;
    put16(p + 1, len);
    memcpy(p + 3, v, len);
    return 3 + len;
}

// Returns the message length, -2 on timeout, -1 if the device failed (e.g. modem re-enumerated).
static int read_msg(uint8_t *b, int cap, int ms) {
    struct pollfd p = {fd, POLLIN, 0};
    int r = poll(&p, 1, ms);
    if (r == 0 || (r < 0 && errno == EINTR)) return -2;
    if (r < 0) return -1;
    int n = read(fd, b, cap);
    return n > 0 ? n : -1;
}

// CTL request/response (service 0, client 0, 1-byte txid).
static int ctl(uint16_t msg, const uint8_t *tlv, uint16_t tlvlen, uint8_t *resp, int cap) {
    static uint8_t ctl_txid = 0x40;
    uint8_t b[64];
    uint16_t qlen = 5 + 6 + tlvlen;
    uint8_t tx = ++ctl_txid;
    b[0] = 0x01; put16(b + 1, qlen); b[3] = 0; b[4] = 0; b[5] = 0;
    b[6] = 0; b[7] = tx; put16(b + 8, msg); put16(b + 10, tlvlen);
    memcpy(b + 12, tlv, tlvlen);
    if (write(fd, b, 1 + qlen) != 1 + qlen) return -1;
    for (int tries = 0; tries < 50; tries++) {
        int n = read_msg(resp, cap, 3000);
        if (n < 0) return -1;
        if (n >= 12 && resp[4] == 0 && resp[6] == 0x01 && resp[7] == tx) return n;
    }
    return -1;
}

static void handle_indication(const uint8_t *b, int n);

// Service request/response (2-byte txid). PDS indications arriving meanwhile are handled, not dropped.
static int svc_req(uint8_t svc, uint8_t client, uint16_t msg, const uint8_t *tlv, uint16_t tlvlen, uint8_t *resp, int cap);
static int pds(uint16_t msg, const uint8_t *tlv, uint16_t tlvlen, uint8_t *resp, int cap) {
    return svc_req(SVC_PDS, cid, msg, tlv, tlvlen, resp, cap);
}
static int svc_req(uint8_t svc, uint8_t client, uint16_t msg, const uint8_t *tlv, uint16_t tlvlen, uint8_t *resp, int cap) {
    uint8_t b[13 + 8 + XTRA_CHUNK];
    if (tlvlen > sizeof b - 13) return -1;
    uint16_t qlen = 5 + 7 + tlvlen;
    uint16_t tx = ++txn;
    b[0] = 0x01; put16(b + 1, qlen); b[3] = 0; b[4] = svc; b[5] = client;
    b[6] = 0; put16(b + 7, tx); put16(b + 9, msg); put16(b + 11, tlvlen);
    memcpy(b + 13, tlv, tlvlen);
    if (write(fd, b, 1 + qlen) != 1 + qlen) return -1;
    for (int tries = 0; tries < 100; tries++) {
        int n = read_msg(resp, cap, 5000);
        if (n < 0) return -1;
        if (n >= 13 && resp[4] == SVC_PDS && resp[5] == cid && (resp[6] & 0x04)) { handle_indication(resp, n); continue; }
        if (n >= 13 && resp[4] == svc && resp[5] == client && !(resp[6] & 0x04) && get16(resp + 7) == tx) return n;
    }
    return -1;
}

// Returns the QMI error code of a service response (0 = success), or -1 if malformed.
static int result_of(const uint8_t *resp, int n, int hdr) {
    uint16_t l;
    const uint8_t *v = tlv_find(resp + hdr, n - hdr, 0x02, &l);
    if (!v || l < 4) return -1;
    return get16(v) ? get16(v + 2) : 0;
}

// Logs the outcome. Returns 0 on success, the QMI error code, or -1 if there was no reply.
static int check(const char *what, int n, const uint8_t *resp, int hdr) {
    int e = n < 0 ? -1 : result_of(resp, n, hdr);
    if (n < 0) logf_("%s: no reply", what);
    else if (e) logf_("%s: QMI error 0x%x", what, e);
    else logf_("%s: ok", what);
    return n < 0 ? -1 : e;
}

/* ---- clients ---- */

// In pty mode only the classic GPS sentences pass: the old serial HAL turns the modem's $GNGNS/$GNGSA/
// $GLGSV/$PQXFI into bogus 0,0 location reports.
static int classic_only;

static const char *keep = "GPGGA,GPRMC,GPGSA,GPGSV,GPVTG";  // -s overrides

static int wanted(const uint8_t *s, int len) {
    if (!classic_only) return 1;
    if (len < 6 || s[0] != '$') return 0;
    for (const char *k = keep; *k;) {
        const char *e = strchr(k, ',');
        size_t kl = e ? (size_t)(e - k) : strlen(k);
        if (kl == 5 && !memcmp(s + 1, k, 5)) return 1;
        if (!e) break;
        k = e + 1;
    }
    return 0;
}

static void drop_client(struct client *c, const char *why) {
    if (c->fd < 0) return;
    close(c->fd);
    free(c->bin);
    memset(c, 0, sizeof *c);
    c->fd = -1;
    logf_("client gone (%s)", why);
}

// Write one whole line (sentence + CRLF) or nothing. A full buffer (nobody reading) drops the sentence.
static int write_line(int f, const uint8_t *s, int len) {
    char line[600];
    int n = len;
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == 0)) n--;
    if (n <= 0 || n + 2 > (int)sizeof line) return 0;
    memcpy(line, s, n);
    line[n++] = '\r';
    line[n++] = '\n';
    return write(f, line, n) < 0 && errno != EAGAIN ? -1 : 0;
}

static void to_client(struct client *c, const char *s) {
    if (c->fd >= 0 && write_line(c->fd, (const uint8_t *)s, strlen(s)) < 0) drop_client(c, "write failed");
}

static void reply(struct client *c, const char *fmt, ...) {
    char b[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (c) to_client(c, b);
}

static void broadcast(const char *s) {
    for (int i = 0; i < MAXC; i++) to_client(&cl[i], s);
}

static void emit(const uint8_t *s, int len) {
    if (len <= 0) return;
    if (out_fd >= 0 && wanted(s, len)) write_line(out_fd, s, len);
    for (int i = 0; i < MAXC; i++)
        if (cl[i].fd >= 0 && write_line(cl[i].fd, s, len) < 0) drop_client(&cl[i], "write failed");
}

static int want_tracking(void) {
    if (always_track) return 1;
    for (int i = 0; i < MAXC; i++)
        if (cl[i].fd >= 0 && cl[i].want) return 1;
    return 0;
}

/* ---- indications ---- */

// XTRA request: u32/u16 max file size, u8 URL count, then (u8 length, URL) records.
static void on_xtra_request(const uint8_t *v, int l, int ext) {
    int hl = ext ? 5 : 3;
    if (l < hl) return;
    uint32_t max = ext ? get32(v) : get16(v);
    int num = v[hl - 1], o = hl, w = 0;
    xtra_urls[0] = 0;
    for (int i = 0; i < num && o < l; i++) {
        int ul = v[o];
        if (o + 1 + ul > l) break;
        w += snprintf(xtra_urls + w, sizeof xtra_urls - w, "%s%.*s", w ? " " : "", ul, v + o + 1);
        if (w >= (int)sizeof xtra_urls) { w = sizeof xtra_urls - 1; break; }
        o += 1 + ul;
    }
    static time_t last_log;
    if (time(NULL) - last_log >= 600) {  // the modem repeats the request every ~2 s until it gets data
        logf_("modem asks for XTRA data (max %u bytes): %s", max, xtra_urls);
        last_log = time(NULL);
    }
    xtra_requested = 1;
}

static void handle_indication(const uint8_t *b, int n) {
    uint16_t msg = get16(b + 9), tlvlen = get16(b + 11), l;
    const uint8_t *t = b + 13;
    if (13 + tlvlen > n) return;
    if (msg != 0x0001) return;  // only Event Reports matter (0x0020 / 0x0060 are state notices)
    const uint8_t *v = tlv_find(t, tlvlen, 0x10, &l);  // NMEA position
    if (v) emit(v, l);
    v = tlv_find(t, tlvlen, 0x11, &l);  // extended NMEA: mode u8, length u16, sentence
    if (v && l >= 3) {
        uint16_t sl = get16(v + 1);
        if (3 + sl <= l) emit(v + 3, sl);
    }
    if ((v = tlv_find(t, tlvlen, 0x26, &l))) on_xtra_request(v, l, 1);       // extended XTRA request
    else if ((v = tlv_find(t, tlvlen, 0x14, &l))) on_xtra_request(v, l, 0);  // XTRA request
    if (tlv_find(t, tlvlen, 0x15, &l)) {                                      // time injection request
        logf_("modem asks for the time");
        time_requested = 1;
    }
}

/* ---- assistance injection ---- */

static int inject_time(void) {
    if (!tref.have) return 1;
    int64_t age = clock_ms(CLOCK_BOOTTIME) - tref.boot_ms;
    if (age < 0 || age > 24 * 3600 * 1000LL) return 1;  // too old to trust the drift
    uint8_t v[14], t[3 + 14], r[1024];
    put64(v, tref.utc_ms + age);
    put32(v + 8, tref.unc_ms + age / 20000 + 20);  // + 50 ppm of clock drift + write latency
    v[12] = 0x01;  // UTC (ms since 1970, no leap seconds)
    v[13] = 0x00;  // don't force: the engine keeps a better time it may already have
    int tl = tlv_put(t, 0x01, v, sizeof v);
    return check("inject time", pds(0x003D, t, tl, r, sizeof r), r, 13);
}

static int inject_pos(void) {
    if (!pref.have) return 1;
    if (clock_ms(CLOCK_REALTIME) - pref.utc_ms > 2 * 3600 * 1000LL) return 1;
    uint8_t t[64], r[1024], u8;
    int tl = 0;
    uint64_t ts = pref.utc_ms;
    float acc = pref.acc < 25 ? 25 : pref.acc;  // never claim better than this; a wrong tight fix hurts
    tl += tlv_put(t + tl, 0x10, &ts, 8);         // timestamp (UTC, little-endian on x86)
    tl += tlv_put(t + tl, 0x11, &pref.lat, 8);   // latitude, double
    tl += tlv_put(t + tl, 0x12, &pref.lon, 8);   // longitude, double
    tl += tlv_put(t + tl, 0x15, &acc, 4);        // horizontal uncertainty, float metres
    u8 = 68;                                     // Android accuracy = 68% radius
    tl += tlv_put(t + tl, 0x17, &u8, 1);
    u8 = 0x07;                                   // source: other (Android's network/fused location)
    tl += tlv_put(t + tl, 0x19, &u8, 1);
    return check("inject position", pds(0x0038, t, tl, r, sizeof r), r, 13);
}

// Inject an XTRA file in 1536-byte pieces numbered from 0.
static int inject_xtra(const uint8_t *d, int len) {
    if (len <= 0 || len > XTRA_MAX) { logf_("XTRA: bad size %d", len); return -2; }
    uint8_t t[3 + 5 + XTRA_CHUNK], r[1024];
    int seq = 0;
    for (int off = 0; off < len; off += XTRA_CHUNK, seq++) {
        int n = len - off < XTRA_CHUNK ? len - off : XTRA_CHUNK;
        t[0] = 0x01;
        put16(t + 1, 5 + n);
        t[3] = seq;
        put16(t + 4, len);
        put16(t + 6, n);
        memcpy(t + 8, d + off, n);
        int rn = pds(0x0037, t, 8 + n, r, sizeof r);
        int e = rn < 0 ? -1 : result_of(r, rn, 13);
        if (e) {
            logf_("inject XTRA: piece %d failed (%s 0x%x)", seq, rn < 0 ? "no reply" : "QMI error", e);
            return e;
        }
    }
    logf_("inject XTRA: %d bytes in %d pieces ok", len, seq);
    return 0;
}

// XTRA files: <cache> = the last file the modem accepted; <cache>.pending = a new file waiting for the
// modem's next request (it only accepts XTRA within seconds of asking for it).
static uint8_t *read_file(const char *path, int *len, time_t *mtime) {
    int f = open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0) return NULL;
    struct stat st;
    uint8_t *d = NULL;
    if (!fstat(f, &st) && st.st_size > 0 && st.st_size <= XTRA_MAX && (d = malloc(st.st_size)) &&
        read(f, d, st.st_size) == st.st_size) {
        *len = st.st_size;
        *mtime = st.st_mtime;
    } else {
        free(d);
        d = NULL;
    }
    close(f);
    return d;
}

static void write_file(const char *path, const uint8_t *d, int len) {
    char tmp[300];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int f = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (f < 0) return;
    int ok = write(f, d, len) == len;
    close(f);
    if (!ok || rename(tmp, path)) unlink(tmp);
}

static const char *pending_path(void) {
    static char p[300];
    snprintf(p, sizeof p, "%s.pending", xtra_cache);
    return p;
}

static time_t xtra_asked;   // last "#XTRA_REQ" to the clients
static time_t cache_failed; // mtime of a cache file the modem refused (don't retry it)

// The modem asked for XTRA: try the pending file, then the cache; ask the clients (Android) for a new
// file when neither worked or the cache is getting old. At most every 20 s; asks at most every 10 min.
static void serve_xtra_request(void) {
    static time_t last;
    time_t now = time(NULL);
    if (now - last < 20) return;
    last = now;
    int len = 0, ok = 0;
    time_t mt = 0;
    long age = -1;
    uint8_t *d;
    if (xtra_cache && (d = read_file(pending_path(), &len, &mt))) {
        if (!inject_xtra(d, len)) {
            rename(pending_path(), xtra_cache);
            ok = 1;
            age = (long)(now - mt);
            cache_failed = 0;
        } else {
            unlink(pending_path());
            logf_("modem refused the new XTRA file; dropped it");
        }
        free(d);
    }
    if (!ok && xtra_cache && (d = read_file(xtra_cache, &len, &mt))) {
        age = (long)(now - mt);
        if (age < XTRA_USABLE_S && mt != cache_failed) {
            if (!inject_xtra(d, len)) ok = 1;
            else cache_failed = mt;
        }
        free(d);
    }
    if ((!ok || age >= XTRA_FRESH_S) && now - xtra_asked >= 600) {
        char b[600];
        snprintf(b, sizeof b, "#XTRA_REQ %s", xtra_urls);
        broadcast(b);
        xtra_asked = now;
        logf_("asked the clients for a new XTRA file (%s, cache age %ld s)", ok ? "refresh" : "none usable", age);
    }
}

// INFO: XTRA validity (Get XTRA Parameters) and the engine's own view (Get GPS State Info).
static void info(struct client *c) {
    uint8_t r[1024];
    uint16_t l;
    char b[400];
    int w = snprintf(b, sizeof b, "#INFO");
    int n = pds(0x002B, NULL, 0, r, sizeof r);
    if (n > 13 && !result_of(r, n, 13)) {
        const uint8_t *v = tlv_find(r + 13, n - 13, 0x10, &l);
        if (v && l >= 3) w += snprintf(b + w, sizeof b - w, " xtra_auto=%u/%uh", v[0], get16(v + 1));
        v = tlv_find(r + 13, n - 13, 0x13, &l);
        if (v && l >= 6)
            w += snprintf(b + w, sizeof b - w, " xtra_valid=week%u+%umin/%uh", get16(v), get16(v + 2), get16(v + 4));
    } else {
        w += snprintf(b + w, sizeof b - w, " xtra_params=err");
    }
    n = pds(0x0044, NULL, 0, r, sizeof r);
    const uint8_t *v = n > 13 && !result_of(r, n, 13) ? tlv_find(r + 13, n - 13, 0x10, &l) : NULL;
    if (v && l >= 98) {
        float tunc;
        memcpy(&tunc, v + 39, 4);
        w += snprintf(b + w, sizeof b - w, " engine=%u gps_week=%u tow_ms=%u time_unc=%.0fms xtra=week%u+%umin/%uh",
                      v[0], get16(v + 37), get32(v + 33), tunc, get16(v + 92), get16(v + 94), get16(v + 96));
    } else if (v) {
        w += snprintf(b + w, sizeof b - w, " gps_state_len=%u", l);
    } else {
        w += snprintf(b + w, sizeof b - w, " gps_state=err");
    }
    logf_("%s", b + 1);
    reply(c, "%s", b);
}

/* ---- client commands ---- */

static void command(struct client *c, char *s) {
    if (!strcmp(s, "START")) { c->want = 1; return; }
    if (!strcmp(s, "STOP")) { c->want = 0; return; }
    if (!strncmp(s, "TIME ", 5)) {
        long long ms;
        int unc;
        if (sscanf(s + 5, "%lld %d", &ms, &unc) != 2 || ms < 1600000000000LL) { reply(c, "#ERR TIME: %s", s); return; }
        tref.have = 1;
        tref.utc_ms = ms;
        tref.unc_ms = unc < 0 ? 0 : unc;
        tref.boot_ms = clock_ms(CLOCK_BOOTTIME);
        logf_("got time %lld (+-%d ms)", ms, unc);
        reply(c, cid && !inject_time() ? "#OK TIME" : "#ERR TIME inject");
        return;
    }
    if (!strncmp(s, "POS ", 4)) {
        double lat, lon;
        float acc;
        long long ms;
        if (sscanf(s + 4, "%lf %lf %f %lld", &lat, &lon, &acc, &ms) != 4 || lat < -90 || lat > 90 || lon < -180 ||
            lon > 180 || !(acc > 0)) {
            reply(c, "#ERR POS");
            return;
        }
        pref.have = 1;
        pref.lat = lat;
        pref.lon = lon;
        pref.acc = acc;
        pref.utc_ms = ms;
        logf_("got position %.5f %.5f +-%.0f m", lat, lon, acc);
        reply(c, cid && !inject_pos() ? "#OK POS" : "#ERR POS inject");
        return;
    }
    if (!strncmp(s, "XTRA ", 5)) {
        int n = atoi(s + 5);
        if (n <= 0 || n > XTRA_MAX || !(c->bin = malloc(n))) { reply(c, "#ERR XTRA size"); return; }
        c->bin_len = n;
        c->bin_got = 0;
        return;
    }
    if (!strcmp(s, "INFO")) {
        if (cid) info(c);
        else reply(c, "#ERR no modem");
        return;
    }
    if ((!strncmp(s, "RAW ", 4) || !strncmp(s, "SVC ", 4)) && c->uid == 0) {
        // RAW <msg hex> [TLV bytes hex] (PDS) / SVC <service hex> <msg hex> [TLV bytes hex]: for exploring
        uint8_t t[256], r[2048];
        char *p = s + 4, *e;
        unsigned svc = SVC_PDS, client = cid;
        if (s[0] == 'S') {
            svc = strtoul(p, &e, 16);
            p = e;
            uint8_t alloc[4] = {0x01, 0x01, 0x00, svc};
            int n = ctl(0x0022, alloc, sizeof alloc, r, sizeof r);
            uint16_t l;
            const uint8_t *v = n > 12 && !result_of(r, n, 12) ? tlv_find(r + 12, n - 12, 0x01, &l) : NULL;
            if (!v || l < 2) { reply(c, "#ERR no client for service 0x%x", svc); return; }
            client = v[1];
        }
        unsigned msg = strtoul(p, &e, 16);
        int tl = 0;
        for (p = e; tl < (int)sizeof t;) {
            while (*p == ' ') p++;
            if (!p[0] || !p[1]) break;
            unsigned x;
            if (sscanf(p, "%2x", &x) != 1) break;
            t[tl++] = x;
            p += 2;
        }
        int n = client ? svc_req(svc, client, msg, t, tl, r, sizeof r) : -1;
        if (svc != SVC_PDS) {
            uint8_t rel[5] = {0x01, 0x02, 0x00, svc, client}, rr[512];
            ctl(0x0023, rel, sizeof rel, rr, sizeof rr);
        }
        char b[600];
        int w = snprintf(b, sizeof b, "#RAW %04x ->", msg);
        for (int i = 13; i < n && w < (int)sizeof b - 3; i++) w += snprintf(b + w, sizeof b - w, " %02x", r[i]);
        reply(c, "%s", n < 0 ? "#ERR RAW no reply" : b);
        return;
    }
    if (!strcmp(s, "MODEMRESET") && c->uid == 0) {  // DMS Set Operating Mode: offline, then reset
        uint8_t alloc[4] = {0x01, 0x01, 0x00, 0x02}, r[512];
        int n = ctl(0x0022, alloc, sizeof alloc, r, sizeof r);
        uint16_t l;
        const uint8_t *v = n > 12 && !result_of(r, n, 12) ? tlv_find(r + 12, n - 12, 0x01, &l) : NULL;
        if (!v || l < 2) { reply(c, "#ERR no DMS client"); return; }
        uint8_t dcid = v[1], m[4] = {0x01, 0x01, 0x00, 0x02};
        int e1 = check("modem offline", svc_req(0x02, dcid, 0x002E, m, 4, r, sizeof r), r, 13);
        m[3] = 0x04;
        int e2 = check("modem reset", svc_req(0x02, dcid, 0x002E, m, 4, r, sizeof r), r, 13);
        reply(c, "#MODEMRESET offline=%d reset=%d", e1, e2);
        return;  // the modem drops off USB; the session ends with a read error and the daemon re-attaches
    }
    reply(c, "#ERR unknown command: %s", s);
}

static void xtra_received(struct client *c) {
    logf_("got XTRA file, %d bytes", c->bin_len);
    int e = cid ? inject_xtra(c->bin, c->bin_len) : -1;
    if (xtra_cache) {
        write_file(e ? pending_path() : xtra_cache, c->bin, c->bin_len);
        if (e) logf_("kept it for the modem's next request");
        else cache_failed = 0;
    }
    reply(c, e ? "#OK XTRA pending" : "#OK XTRA injected");
    free(c->bin);
    c->bin = NULL;
    c->bin_len = c->bin_got = 0;
}

static void read_client(struct client *c) {
    uint8_t b[4096];
    int n = read(c->fd, b, sizeof b);
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) { drop_client(c, "closed"); return; }
    for (int i = 0; i < n && c->fd >= 0;) {
        if (c->bin) {
            int k = n - i < c->bin_len - c->bin_got ? n - i : c->bin_len - c->bin_got;
            memcpy(c->bin + c->bin_got, b + i, k);
            c->bin_got += k;
            i += k;
            if (c->bin_got == c->bin_len) xtra_received(c);
            continue;
        }
        char ch = b[i++];
        if (ch == '\n' || ch == '\r') {
            c->line[c->ll] = 0;
            if (c->ll) command(c, c->line);
            c->ll = 0;
        } else if (c->ll < (int)sizeof c->line - 1) {
            c->line[c->ll++] = ch;
        }
    }
}

/* ---- setup ---- */

// Create a pseudo-terminal for the NMEA output and point `link` at its slave side.
static int open_pty(const char *link) {
    int m = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (m < 0 || grantpt(m) || unlockpt(m)) { perror("pty"); return -1; }
    const char *slave = ptsname(m);
    int s = open(slave, O_RDWR | O_NOCTTY);  // raw slave: no echo back into our master, no line editing
    if (s >= 0) {
        struct termios t;
        tcgetattr(s, &t);
        cfmakeraw(&t);
        tcsetattr(s, TCSANOW, &t);
        close(s);
    }
    chmod(slave, 0660);
    chown(slave, 0, 1001);  // group radio, like /dev/ttyUSB*; the GNSS HAL runs with group radio
    unlink(link);
    if (symlink(slave, link)) { perror(link); return -1; }
    logf_("NMEA on %s -> %s", link, slave);
    return m;
}

static socklen_t abstract_addr(struct sockaddr_un *a, const char *name) {
    memset(a, 0, sizeof *a);
    a->sun_family = AF_UNIX;
    size_t nl = strlen(name);
    if (nl + 1 >= sizeof a->sun_path) return 0;
    memcpy(a->sun_path + 1, name, nl);  // abstract namespace: sun_path[0] = 0
    return offsetof(struct sockaddr_un, sun_path) + 1 + nl;
}

static int open_server(const char *name) {
    struct sockaddr_un a;
    socklen_t al = abstract_addr(&a, name);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (!al || s < 0 || bind(s, (struct sockaddr *)&a, al) || listen(s, 4)) {
        perror("qmigps: socket");
        return -1;
    }
    logf_("listening on @%s", name);
    return s;
}

// Only root, system and the gps user (the GNSS HAL) may drive the GPS.
static void accept_client(void) {
    int c = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (c < 0) return;
    struct ucred cr;
    socklen_t crl = sizeof cr;
    if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &crl) || (cr.uid != 0 && cr.uid != 1000 && cr.uid != 1021)) {
        logf_("refused client uid %d", (int)cr.uid);
        close(c);
        return;
    }
    for (int i = 0; i < MAXC; i++)
        if (cl[i].fd < 0) {
            cl[i].fd = c;
            cl[i].uid = cr.uid;
            logf_("client uid %d connected (slot %d)", (int)cr.uid, i);
            return;
        }
    logf_("refused client uid %d: too many clients", (int)cr.uid);
    close(c);
}

static void release_cid(void) {
    if (!cid) return;
    uint8_t tlv[5] = {0x01, 0x02, 0x00, SVC_PDS, cid}, r[512];
    ctl(0x0023, tlv, sizeof tlv, r, sizeof r);
    cid = 0;
}

static int set_tracking(int on) {
    uint8_t v[4] = {0x01, 0x01, 0x00, on ? 0x01 : 0x00}, r[4096];
    int n;
    if (on) {
        n = pds(0x0021, v, sizeof v, r, sizeof r);
        check("gps service on", n, r, 13);
        n = pds(0x0031, v, sizeof v, r, sizeof r);
        return check("auto tracking on", n, r, 13);
    }
    n = pds(0x0031, v, sizeof v, r, sizeof r);
    check("auto tracking off", n, r, 13);
    n = pds(0x0021, v, sizeof v, r, sizeof r);
    return check("gps service off", n, r, 13);
}

// Event report: NMEA (0x10), extended NMEA (0x11), time injection requests (0x14) and extended XTRA
// requests (0x23). Older firmware may lack some: fall back step by step.
static void set_event_report(void) {
    uint8_t r[1024];
    uint8_t ev[16] = {0x10, 1, 0, 1, 0x11, 1, 0, 1, 0x14, 1, 0, 1, 0x23, 1, 0, 1};
    if (!check("set event report (NMEA + XTRA/time requests)", pds(0x0001, ev, 16, r, sizeof r), r, 13)) return;
    uint8_t ev2[12] = {0x10, 1, 0, 1, 0x11, 1, 0, 1, 0x13, 1, 0, 1};
    if (!check("set event report (NMEA + basic XTRA requests)", pds(0x0001, ev2, 12, r, sizeof r), r, 13)) return;
    if (check("set event report (NMEA)", pds(0x0001, ev, 8, r, sizeof r), r, 13) > 0)
        check("set event report (NMEA only)", pds(0x0001, ev, 4, r, sizeof r), r, 13);
}

// One session on an open modem: PDS client and NMEA reports, then follow the clients until stopped.
// Returns 0 when stopped (signal / -t elapsed), 2 if setup failed, 3 if the modem went away.
static int session(const char *dev, int seconds) {
    uint8_t r[4096];
    uint8_t alloc[4] = {0x01, 0x01, 0x00, SVC_PDS};
    int n = ctl(0x0022, alloc, sizeof alloc, r, sizeof r);
    if (check("allocate PDS client", n, r, 12)) return 2;
    uint16_t l;
    const uint8_t *v = tlv_find(r + 12, n - 12, 0x01, &l);
    if (!v || l < 2) { logf_("no client id in reply"); return 2; }
    cid = v[1];
    logf_("PDS client %u", cid);

    set_event_report();

    // XTRA must be enabled as a position method, or the modem never asks for (or accepts) XTRA data.
    // The setting is stored in the modem; it may only take effect after a modem restart.
    n = pds(0x0050, NULL, 0, r, sizeof r);
    if (n > 13 && !result_of(r, n, 13)) {
        const uint8_t *xt = tlv_find(r + 13, n - 13, 0x10, &l), *xd = tlv_find(r + 13, n - 13, 0x11, &l);
        if ((xt && !xt[0]) || (xd && !xd[0])) {
            uint8_t on[8] = {0x10, 1, 0, 1, 0x11, 1, 0, 1};
            check("enable XTRA time + data (may need a modem restart)", pds(0x0051, on, sizeof on, r, sizeof r), r, 13);
        }
    }

    // Default tracking session: standalone, 255 s fix timeout, 1 s interval, 50 m accuracy.
    // (0x17 "already set" is harmless: the modem keeps it from the previous run.)
    uint8_t ts[3 + 10] = {0x01, 10, 0, 0x00, 255};
    put32(ts + 5, 1);
    put32(ts + 9, 50);
    n = pds(0x002A, ts, sizeof ts, r, sizeof r);
    check("set default tracking session", n, r, 13);

    int tracking = -1;  // unknown: the modem may still track from an earlier run, so always sync once
    time_t end = seconds > 0 ? time(NULL) + seconds : 0;
    while (!stop && (!end || time(NULL) < end)) {
        int want = want_tracking();
        if (want != tracking) {
            if (want) {  // give the engine what we know before it starts searching
                inject_time();
                inject_pos();
            }
            tracking = want;
            if (set_tracking(tracking) < 0) { cid = 0; return 3; }
        }
        if (xtra_requested) {
            xtra_requested = 0;
            serve_xtra_request();
        }
        if (time_requested) {
            time_requested = 0;
            if (inject_time()) broadcast("#TIME_REQ");
        }
        struct pollfd p[2 + MAXC] = {{fd, POLLIN, 0}, {listen_fd, POLLIN, 0}};
        for (int i = 0; i < MAXC; i++) p[2 + i] = (struct pollfd){cl[i].fd, POLLIN, 0};
        if (poll(p, 2 + MAXC, 1000) < 0 && errno != EINTR) break;
        if (p[0].revents) {
            n = read(fd, r, sizeof r);
            if (n <= 0) { logf_("%s: read failed, modem gone?", dev); cid = 0; return 3; }
            if (n >= 13 && r[4] == SVC_PDS && r[5] == cid && (r[6] & 0x04)) handle_indication(r, n);
        }
        if (p[1].revents) accept_client();
        for (int i = 0; i < MAXC; i++)
            if (p[2 + i].revents && cl[i].fd >= 0) read_client(&cl[i]);
    }

    if (tracking) set_tracking(0);
    release_cid();
    return 0;
}

// The FZ-M1's EM7305 comes up in USB configuration 2 (MBIM only) after every power-up or modem reset;
// QMI on cdc-wdm needs configuration 1. usbdir = the modem's /sys/bus/usb/devices/<port> directory.
static void ensure_config1(const char *usbdir) {
    char path[256], c = 0;
    snprintf(path, sizeof path, "%s/bConfigurationValue", usbdir);
    int f = open(path, O_RDWR);
    if (f < 0) return;
    if (read(f, &c, 1) == 1 && c != '1') {
        lseek(f, 0, SEEK_SET);
        if (write(f, "1", 1) == 1) logf_("%s: switched to USB configuration 1", usbdir);
        close(f);
        sleep(3);  // let qmi_wwan re-create cdc-wdm
        return;
    }
    close(f);
}

/* ---- control client (-C) ---- */

static int control(const char *name, const char *xtra, int seconds, int all, char **cmds, int ncmds) {
    struct sockaddr_un a;
    socklen_t al = abstract_addr(&a, name);
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (!al || s < 0 || connect(s, (struct sockaddr *)&a, al)) { perror("connect"); return 1; }
    for (int i = 0; i < ncmds; i++) {
        dprintf(s, "%s\n", cmds[i]);
    }
    if (xtra) {
        int f = open(xtra, O_RDONLY);
        struct stat st;
        if (f < 0 || fstat(f, &st)) { perror(xtra); return 1; }
        uint8_t *d = malloc(st.st_size);
        if (!d || read(f, d, st.st_size) != st.st_size) { perror(xtra); return 1; }
        close(f);
        dprintf(s, "XTRA %lld\n", (long long)st.st_size);
        for (off_t o = 0; o < st.st_size;) {
            ssize_t w = write(s, d + o, st.st_size - o);
            if (w <= 0) { perror("write"); return 1; }
            o += w;
        }
        free(d);
    }
    // Print the daemon's "#" replies (and with -n the NMEA too) until the time is up.
    char buf[8192];
    int have = 0;
    time_t end = time(NULL) + (seconds > 0 ? seconds : 5);
    while (time(NULL) < end) {
        struct pollfd p = {s, POLLIN, 0};
        if (poll(&p, 1, 500) <= 0) continue;
        int n = read(s, buf + have, sizeof buf - 1 - have);
        if (n <= 0) break;
        have += n;
        buf[have] = 0;
        char *line = buf, *nl;
        while ((nl = strchr(line, '\n'))) {
            *nl = 0;
            if (line[0] == '#' || (all && line[0] == '$')) printf("%s\n", line);
            line = nl + 1;
        }
        have = strlen(line);
        memmove(buf, line, have);
        if (have >= (int)sizeof buf - 1) have = 0;
        fflush(stdout);
    }
    close(s);
    return 0;
}

int main(int argc, char **argv) {
    const char *dev = "/dev/cdc-wdm0";
    const char *link = NULL, *usbdir = NULL, *name = NULL, *ctl_name = NULL, *xtra_file = NULL;
    int seconds = 60, seconds_set = 0, all = 0;
    for (int o; (o = getopt(argc, argv, "d:t:p:u:s:l:a:C:x:n")) != -1;) {
        if (o == 'd') dev = optarg;
        else if (o == 't') { seconds = atoi(optarg); seconds_set = 1; }
        else if (o == 'p') link = optarg;
        else if (o == 'u') usbdir = optarg;
        else if (o == 's') keep = optarg;
        else if (o == 'l') name = optarg;
        else if (o == 'a') xtra_cache = optarg;
        else if (o == 'C') ctl_name = optarg;
        else if (o == 'x') xtra_file = optarg;
        else if (o == 'n') all = 1;
        else {
            fprintf(stderr, "usage: %s [-d dev] [-u usbdir] [-t seconds] [-a xtra-cache] [-p link | -l name] [-s GPGGA,...]\n"
                            "       %s -C name [-n] [-x xtra.bin] [-t seconds] [command ...]\n", argv[0], argv[0]);
            return 1;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    if (ctl_name) return control(ctl_name, xtra_file, seconds_set ? seconds : 5, all, argv + optind, argc - optind);

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);
    setvbuf(stderr, NULL, _IOLBF, 0);
    for (int i = 0; i < MAXC; i++) cl[i].fd = -1;
    if (name) {
        if ((listen_fd = open_server(name)) < 0) return 1;
    } else if (link) {
        if ((out_fd = open_pty(link)) < 0) return 1;
        classic_only = 1;
        always_track = 1;
    } else {
        out_fd = STDOUT_FILENO;
        always_track = 1;
    }

    // Daemon (-t 0 with -p or -l): keep the pty / socket and re-attach whenever the modem comes back,
    // e.g. after a modem reset. Otherwise: one session.
    int daemon_mode = (link || name) && seconds == 0, ret = 0;
    do {
        if (usbdir) ensure_config1(usbdir);
        fd = open(dev, O_RDWR | O_NOCTTY);
        if (fd < 0) {
            if (!daemon_mode) { perror(dev); return 1; }
            sleep(5);
            continue;
        }
        ret = session(dev, seconds);
        close(fd);
        fd = -1;
        if (daemon_mode && !stop) sleep(ret == 2 ? 30 : 5);
    } while (daemon_mode && !stop);
    if (link) unlink(link);
    return ret;
}
