// qmiprobe: ask a QMI modem (cdc-wdm) which services it supports (CTL Get Version Info).
// Build: see build.sh. Run on the tablet as root: qmiprobe [/dev/cdc-wdm0]
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int fd;

static void hexdump(const char *tag, const uint8_t *b, int n) {
    printf("%s", tag);
    for (int i = 0; i < n; i++) printf(" %02x", b[i]);
    printf("\n");
}

// Send a CTL request (service 0, client 0) with optional TLV payload.
static int ctl_send(uint8_t txid, uint16_t msg, const uint8_t *tlv, uint16_t tlvlen) {
    uint8_t b[256];
    uint16_t qlen = 5 + 6 + tlvlen;  // QMUX header after the I/F byte + CTL header + TLVs
    b[0] = 0x01;
    b[1] = qlen & 0xff; b[2] = qlen >> 8;
    b[3] = 0x00; b[4] = 0x00; b[5] = 0x00;  // flags, service CTL, client 0
    b[6] = 0x00; b[7] = txid;
    b[8] = msg & 0xff; b[9] = msg >> 8;
    b[10] = tlvlen & 0xff; b[11] = tlvlen >> 8;
    if (tlvlen) memcpy(b + 12, tlv, tlvlen);
    return write(fd, b, 1 + qlen) == 1 + qlen ? 0 : -1;
}

// Wait for a CTL response with the given txid; returns length or -1.
static int ctl_wait(uint8_t txid, uint8_t *out, int cap, int ms) {
    for (;;) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, ms) <= 0) return -1;
        int n = read(fd, out, cap);
        if (n <= 0) return -1;
        if (n >= 12 && out[4] == 0x00 && out[7] == txid) return n;
        hexdump("other:", out, n < 40 ? n : 40);
    }
}

static const char *svc_name(int s) {
    switch (s) {
    case 0: return "CTL"; case 1: return "WDS"; case 2: return "DMS"; case 3: return "NAS";
    case 4: return "QOS"; case 5: return "WMS"; case 6: return "PDS"; case 7: return "AUTH";
    case 0x0b: return "UIM"; case 0x0c: return "PBM"; case 0x10: return "LOC"; case 0x1a: return "WDA";
    case 0x22: return "COEX"; case 0xe1: return "RMS"; case 0xe2: return "OMA";
    default: return "?";
    }
}

int main(int argc, char **argv) {
    const char *dev = argc > 1 ? argv[1] : "/dev/cdc-wdm0";
    fd = open(dev, O_RDWR | O_NOCTTY);
    if (fd < 0) { perror(dev); return 1; }
    uint8_t r[4096];

    // Sync clears stale client IDs; ignore whether it answers.
    ctl_send(1, 0x0027, NULL, 0);
    int n = ctl_wait(1, r, sizeof r, 2000);
    printf("sync: %s\n", n > 0 ? "ok" : "no reply");

    ctl_send(2, 0x0021, NULL, 0);
    n = ctl_wait(2, r, sizeof r, 3000);
    if (n < 0) { printf("version info: no reply\n"); return 2; }
    // TLVs start at offset 12
    for (int i = 12; i + 3 <= n;) {
        uint8_t t = r[i];
        uint16_t l = r[i + 1] | r[i + 2] << 8;
        const uint8_t *v = r + i + 3;
        if (t == 0x02 && l >= 4) printf("result: %u error: %u\n", v[0] | v[1] << 8, v[2] | v[3] << 8);
        if (t == 0x01 && l >= 1) {
            for (int k = 0; k < v[0] && 1 + k * 5 + 5 <= l; k++) {
                const uint8_t *e = v + 1 + k * 5;
                printf("service 0x%02x %-5s v%u.%u\n", e[0], svc_name(e[0]), e[1] | e[2] << 8, e[3] | e[4] << 8);
            }
        }
        i += 3 + l;
    }
    return 0;
}
