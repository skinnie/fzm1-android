// Host test: feed a captured NMEA file through gps_qmi.c's parser with fake callbacks.
#include "../gps_qmi.c"
#include <stdio.h>
static int nloc, nsv;
static void loc(GpsLocation *l) {
    if (nloc++ < 3 || nloc % 20 == 0)
        printf("LOC flags=%#x lat=%.6f lon=%.6f alt=%.1f spd=%.2f brg=%.1f acc=%.1f ts=%lld\n", l->flags,
               l->latitude, l->longitude, l->altitude, l->speed, l->bearing, l->accuracy, (long long)l->timestamp);
}
static void svs(GnssSvStatus *s) {
    if (nsv++ == 58) {
        printf("SV count=%d\n", s->num_svs);
        for (int i = 0; i < s->num_svs; i++)
            printf("  svid=%d cons=%d cn0=%.0f el=%.0f az=%.0f used=%d\n", s->gnss_sv_list[i].svid,
                   s->gnss_sv_list[i].constellation, s->gnss_sv_list[i].c_n0_dbhz, s->gnss_sv_list[i].elevation,
                   s->gnss_sv_list[i].azimuth, s->gnss_sv_list[i].flags & GNSS_SV_FLAGS_USED_IN_FIX);
    }
}
static GpsCallbacks fake = {.size = sizeof(GpsCallbacks), .location_cb = loc, .gnss_sv_status_cb = svs};
int main(int argc, char **argv) {
    cbs = &fake;
    FILE *f = fopen(argv[1], "r");
    char line[512];
    while (fgets(line, sizeof line, f)) { line[strcspn(line, "\r\n")] = 0; if (*line) on_sentence(line); }
    printf("locations=%d sv_reports=%d\n", nloc, nsv);
    return 0;
}
