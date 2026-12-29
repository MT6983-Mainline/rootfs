/*
 * matisse-dmail-locationd.c
 *
 * 为 Redmi K50 Pro (matisse / MT6983) 实现 org.dmail.Location1 系统 D-Bus 服务，
 * 直连只读 Bionic 沙箱内的原厂 mnld (@mtk_hal2mnl / @mtk_mnl2hal)，
 * 供 Denial Settings 定位界面与 Droidloom Android 17 应用使用真机双频 GPS。
 *
 * 特性：
 * - 完全匹配 phonewave dmail 的 org.dmail.Location1 接口（7 属性 + 3 方法）
 * - 按需启停 GPS 硬件（10s 宽限期），无活跃客户端或客户端离开 D-Bus 后自动下电
 * - 同时解析 cmd=101 (GpsLocation_ext)、cmd=108 (GnssSvStatus_ext) 与 cmd=104 (NMEA)
 * - 隐私保护：不在 journald 日志中输出具体经纬度坐标
 * - 运行时状态快照写入 /run/matisse-gnss/status.json
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>
#include <time.h>
#include <unistd.h>
#include "matisse_dmail_modem.h"
#include "matisse_dmail_telephony.h"

#define DMAIL_BUS_NAME   "org.dmail"
#define DMAIL_OBJ_PATH   "/org/dmail"
#define DMAIL_LOC_IFACE  "org.dmail.Location1"

#define HAL2MNL_NAME     "mtk_hal2mnl"
#define MNL2HAL_NAME     "mtk_mnl2hal"

#define WIFI_LOC_FILE    "/var/lib/mtk-gnss/wifi_location"
#define STATUS_JSON_DIR  "/run/matisse-gnss"
#define STATUS_JSON_PATH "/run/matisse-gnss/status.json"

#define GRACE_PERIOD_USEC (10ULL * 1000000ULL)
#define MAX_CLIENTS       64
#define MAX_SATS          128

/* hal2mnl 命令号 */
#define HAL2MNL_GPS_INIT          101
#define HAL2MNL_GPS_START         102
#define HAL2MNL_GPS_STOP          103
#define HAL2MNL_GPS_CLEANUP       104
#define HAL2MNL_GPS_INJECT_TIME   105
#define HAL2MNL_GPS_SET_POS_MODE  108

/* mnl2hal 命令号 */
#define MNL2HAL_LOCATION          101
#define MNL2HAL_GPS_STATUS        102
#define MNL2HAL_GPS_SV            103
#define MNL2HAL_NMEA              104
#define MNL2HAL_GNSS_SV           108
#define MNL2HAL_MNLD_REBOOT       201

/* GpsLocation_ext flags */
#define LOC_HAS_LAT_LONG          0x0001
#define LOC_HAS_ALTITUDE          0x0002
#define LOC_HAS_SPEED             0x0004
#define LOC_HAS_BEARING           0x0008
#define LOC_HAS_H_ACCURACY        0x0010
#define LOC_HAS_V_ACCURACY        0x0020
#define LOC_HAS_SPEED_ACCURACY    0x0040
#define LOC_HAS_BEARING_ACCURACY  0x0080

/* GnssSvInfo_ext flags */
#define SV_HAS_EPHEMERIS          0x01
#define SV_HAS_ALMANAC            0x02
#define SV_USED_IN_FIX            0x04
#define SV_HAS_CARRIER_FREQ       0x08

struct sat_entry {
    char     system[16];
    uint16_t number;
    char     band[16];
    double   frequency;
    double   cn0;
    double   elevation;
    double   azimuth;
    bool     tracked;
    bool     used;
    bool     ephemeris;
    bool     almanac;
};

struct loc_fix {
    bool    valid;
    double  latitude;
    double  longitude;
    double  accuracy;
    double  altitude;
    double  speed;
    double  heading;
    double  vertical_accuracy;
    double  speed_accuracy;
    double  heading_accuracy;
    int64_t time_ms;
};

struct gsv_bucket {
    char             system[16];
    int              total_msgs;
    int              last_msg;
    size_t           count;
    struct sat_entry sats[32];
};

struct app_ctx {
    sd_event        *event;
    sd_bus          *bus;
    sd_bus_slot     *vtable_slot;
    sd_bus_slot     *noc_slot;
    struct matisse_modem_ctx *modem_ctx;
    struct matisse_telephony_ctx *telephony_ctx;
    sd_event_source *mnl_io;
    sd_event_source *grace_timer;
    sd_event_source *sigterm_src;
    sd_event_source *sigint_src;
    sd_event_source *sigusr1_src;

    int  mnl_rx_fd;
    int  mnl_tx_fd;
    bool engine_active;
    bool wifi_location;

    char state[32]; /* "off" | "searching" | "fixed" | "unavailable" */
    struct loc_fix fix;

    struct sat_entry sats[MAX_SATS];
    size_t           sat_count;
    uint32_t         sats_used;
    uint32_t         sats_tracked;
    bool             have_gnss_sv_pkt;
    uint64_t         last_gnss_sv_ns;

    char   clients[MAX_CLIENTS][128];
    size_t client_count;

    /* NMEA GSV 兜底缓存 */
    struct gsv_bucket gsv[6];
    uint32_t nmea_sats_used_gga;
    uint64_t nmea_count;
    uint64_t last_status_write_ns;
};

static uint64_t monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int64_t realtime_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

static void make_abs_addr(struct sockaddr_un *addr, const char *name) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    addr->sun_path[0] = '\0';
    size_t len = strlen(name);
    if (len > sizeof(addr->sun_path) - 2)
        len = sizeof(addr->sun_path) - 2;
    memcpy(addr->sun_path + 1, name, len);
}

static bool load_wifi_location(void) {
    FILE *fp = fopen(WIFI_LOC_FILE, "r");
    char buf[16];
    if (!fp)
        return false;
    if (!fgets(buf, sizeof(buf), fp)) {
        fclose(fp);
        return false;
    }
    fclose(fp);
    return (buf[0] == '1' || buf[0] == 't' || buf[0] == 'T' || buf[0] == 'y' || buf[0] == 'Y');
}

static int save_wifi_location(bool enabled) {
    char tmp_path[128];
    mkdir("/var/lib/mtk-gnss", 0755);
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", WIFI_LOC_FILE);
    FILE *fp = fopen(tmp_path, "w");
    if (!fp)
        return -errno;
    fprintf(fp, "%s\n", enabled ? "1" : "0");
    if (fflush(fp) != 0 || fclose(fp) != 0) {
        unlink(tmp_path);
        return -EIO;
    }
    chmod(tmp_path, 0644);
    if (rename(tmp_path, WIFI_LOC_FILE) != 0) {
        int err = -errno;
        unlink(tmp_path);
        return err;
    }
    return 0;
}

static void write_status_json(struct app_ctx *ctx, bool force) {
    uint64_t now = monotonic_ns();
    if (!force && (now - ctx->last_status_write_ns) < 1000000000ULL)
        return;
    ctx->last_status_write_ns = now;

    mkdir(STATUS_JSON_DIR, 0755);
    const char *tmp = STATUS_JSON_PATH ".tmp";
    FILE *fp = fopen(tmp, "w");
    if (!fp)
        return;
    fprintf(fp,
            "{\n"
            "  \"state\": \"%s\",\n"
            "  \"engine_active\": %s,\n"
            "  \"clients\": %zu,\n"
            "  \"satellites_tracked\": %u,\n"
            "  \"satellites_used\": %u,\n"
            "  \"fix_valid\": %s,\n"
            "  \"accuracy_m\": %.2f,\n"
            "  \"wifi_location\": %s,\n"
            "  \"nmea_count\": %llu,\n"
            "  \"updated_ms\": %lld\n"
            "}\n",
            ctx->state,
            ctx->engine_active ? "true" : "false",
            ctx->client_count,
            ctx->sats_tracked,
            ctx->sats_used,
            ctx->fix.valid ? "true" : "false",
            (ctx->fix.valid && isfinite(ctx->fix.accuracy)) ? ctx->fix.accuracy : -1.0,
            ctx->wifi_location ? "true" : "false",
            (unsigned long long)ctx->nmea_count,
            (long long)realtime_ms());
    fclose(fp);
    chmod(tmp, 0644);
    rename(tmp, STATUS_JSON_PATH);
}

static void emit_props(struct app_ctx *ctx, const char *const *names) {
    if (!ctx->bus)
        return;
    sd_bus_emit_properties_changed_strv(
        ctx->bus, DMAIL_OBJ_PATH, DMAIL_LOC_IFACE, (char **)names);
}

static void emit_single_prop(struct app_ctx *ctx, const char *name) {
    const char *names[] = { name, NULL };
    emit_props(ctx, names);
}

static void set_state(struct app_ctx *ctx, const char *new_state) {
    if (strcmp(ctx->state, new_state) == 0)
        return;
    snprintf(ctx->state, sizeof(ctx->state), "%s", new_state);
    fprintf(stderr, "matisse-dmail-locationd: state -> %s (clients=%zu tracked=%u used=%u)\n",
            ctx->state, ctx->client_count, ctx->sats_tracked, ctx->sats_used);
    fflush(stderr);
    emit_single_prop(ctx, "State");
    write_status_json(ctx, true);
}

static int send_hal2mnl(struct app_ctx *ctx, const void *buf, size_t len) {
    struct sockaddr_un dst;
    make_abs_addr(&dst, HAL2MNL_NAME);
    ssize_t r = sendto(ctx->mnl_tx_fd, buf, len, 0,
                       (struct sockaddr *)&dst, sizeof(dst));
    if (r < 0)
        return -errno;
    return 0;
}

static int start_mnld_session(struct app_ctx *ctx) {
    int32_t init_cmd[2] = { 1, HAL2MNL_GPS_INIT };
    int32_t mode_cmd[8] = { 1, HAL2MNL_GPS_SET_POS_MODE, 0, 0, 1000, 0, 0, 0 };
    int32_t start_cmd[2] = { 1, HAL2MNL_GPS_START };
    int r;

    r = send_hal2mnl(ctx, init_cmd, sizeof(init_cmd));
    if (r < 0) {
        fprintf(stderr, "matisse-dmail-locationd: send init failed: %s\n", strerror(-r));
        return r;
    }
    send_hal2mnl(ctx, mode_cmd, sizeof(mode_cmd));

    /* 按原厂 gps.default.so 反汇编格式注入 UTC 时间：ver(4)+cmd(4)+time_ms(8)+time_ref_ms(8)+unc_ms(4)=28B */
    int64_t now_ms = realtime_ms();
    if (now_ms > 1700000000000LL) {
        uint8_t time_pkt[28];
        int32_t ver = 1;
        int32_t cmd = HAL2MNL_GPS_INJECT_TIME;
        int64_t ref_ms = (int64_t)(monotonic_ns() / 1000000ULL);
        int32_t unc_ms = 5000;
        memcpy(time_pkt + 0,  &ver,    4);
        memcpy(time_pkt + 4,  &cmd,    4);
        memcpy(time_pkt + 8,  &now_ms, 8);
        memcpy(time_pkt + 16, &ref_ms, 8);
        memcpy(time_pkt + 24, &unc_ms, 4);
        if (send_hal2mnl(ctx, time_pkt, sizeof(time_pkt)) == 0) {
            fprintf(stderr, "matisse-dmail-locationd: injected UTC time_ms=%lld\n", (long long)now_ms);
        }
    }

    r = send_hal2mnl(ctx, start_cmd, sizeof(start_cmd));
    if (r < 0) {
        fprintf(stderr, "matisse-dmail-locationd: send start failed: %s\n", strerror(-r));
        return r;
    }
    ctx->engine_active = true;
    ctx->have_gnss_sv_pkt = false;
    fprintf(stderr, "matisse-dmail-locationd: GNSS session started\n");
    fflush(stderr);
    set_state(ctx, "searching");
    return 0;
}

static void reset_location_data(struct app_ctx *ctx) {
    bool had_fix = ctx->fix.valid;
    bool had_sats = (ctx->sat_count > 0);
    bool had_used = (ctx->sats_used > 0);
    bool had_tracked = (ctx->sats_tracked > 0);

    memset(&ctx->fix, 0, sizeof(ctx->fix));
    ctx->sat_count = 0;
    ctx->sats_used = 0;
    ctx->sats_tracked = 0;
    ctx->have_gnss_sv_pkt = false;
    ctx->nmea_sats_used_gga = 0;
    memset(ctx->gsv, 0, sizeof(ctx->gsv));

    if (had_fix) {
        const char *pnames[] = { "Accuracies", "Position", NULL };
        emit_props(ctx, pnames);
    }
    if (had_sats)
        emit_single_prop(ctx, "Satellites");
    if (had_used)
        emit_single_prop(ctx, "SatellitesUsed");
    if (had_tracked)
        emit_single_prop(ctx, "SatellitesTracked");
}

static void stop_mnld_session(struct app_ctx *ctx) {
    int32_t stop_cmd[2] = { 1, HAL2MNL_GPS_STOP };
    int32_t clean_cmd[2] = { 1, HAL2MNL_GPS_CLEANUP };

    if (ctx->engine_active) {
        send_hal2mnl(ctx, stop_cmd, sizeof(stop_cmd));
        send_hal2mnl(ctx, clean_cmd, sizeof(clean_cmd));
        ctx->engine_active = false;
        fprintf(stderr, "matisse-dmail-locationd: GNSS session stopped\n");
        fflush(stderr);
    }
    reset_location_data(ctx);
    set_state(ctx, "off");
}

static void cancel_grace_timer(struct app_ctx *ctx) {
    if (ctx->grace_timer) {
        sd_event_source_set_enabled(ctx->grace_timer, SD_EVENT_OFF);
        ctx->grace_timer = sd_event_source_unref(ctx->grace_timer);
    }
}

static int on_grace_timer(sd_event_source *s, uint64_t usec, void *userdata) {
    struct app_ctx *ctx = userdata;
    (void)s;
    (void)usec;
    cancel_grace_timer(ctx);
    if (ctx->client_count == 0)
        stop_mnld_session(ctx);
    return 0;
}

static void schedule_grace_stop(struct app_ctx *ctx) {
    uint64_t now = 0;
    cancel_grace_timer(ctx);
    if (sd_event_now(ctx->event, CLOCK_MONOTONIC, &now) < 0)
        return;
    sd_event_add_time(ctx->event, &ctx->grace_timer, CLOCK_MONOTONIC,
                      now + GRACE_PERIOD_USEC, 250000ULL,
                      on_grace_timer, ctx);
}

static ssize_t find_client(struct app_ctx *ctx, const char *sender) {
    for (size_t i = 0; i < ctx->client_count; i++) {
        if (strcmp(ctx->clients[i], sender) == 0)
            return (ssize_t)i;
    }
    return -1;
}

static void remove_client(struct app_ctx *ctx, const char *sender) {
    ssize_t idx = find_client(ctx, sender);
    if (idx < 0)
        return;
    for (size_t i = (size_t)idx; i + 1 < ctx->client_count; i++)
        memcpy(ctx->clients[i], ctx->clients[i + 1], sizeof(ctx->clients[i]));
    ctx->client_count--;
    fprintf(stderr, "matisse-dmail-locationd: client left (%s), remaining=%zu\n",
            sender, ctx->client_count);
    fflush(stderr);
    if (ctx->client_count == 0 && ctx->engine_active)
        schedule_grace_stop(ctx);
    write_status_json(ctx, true);
}

static const char *constellation_name(uint8_t c) {
    switch (c) {
    case 1: return "gps";
    case 2: return "sbas";
    case 3: return "glonass";
    case 4: return "qzss";
    case 5: return "beidou";
    case 6: return "galileo";
    case 7: return "navic";
    default: return "";
    }
}

static const char *band_from_freq(const char *sys, double hz) {
    if (!isfinite(hz) || hz <= 0.0)
        return "";
    double mhz = hz / 1e6;
    if (fabs(mhz - 1575.42) < 10.0) {
        if (strcmp(sys, "galileo") == 0) return "E1";
        if (strcmp(sys, "beidou") == 0) return "B1C";
        return "L1 C/A";
    }
    if (fabs(mhz - 1176.45) < 15.0) {
        if (strcmp(sys, "galileo") == 0) return "E5a";
        if (strcmp(sys, "beidou") == 0) return "B2a";
        return "L5";
    }
    if (fabs(mhz - 1207.14) < 10.0) {
        if (strcmp(sys, "galileo") == 0) return "E5b";
        if (strcmp(sys, "beidou") == 0) return "B2b";
        return "E5b";
    }
    if (fabs(mhz - 1561.098) < 5.0)
        return "B1I";
    if (fabs(mhz - 1268.52) < 5.0)
        return "B3I";
    if (mhz >= 1597.0 && mhz <= 1606.5)
        return "G1";
    if (mhz >= 1242.0 && mhz <= 1250.0)
        return "G2";
    if (fabs(mhz - 1227.60) < 10.0)
        return "L2C";
    return "";
}

static void handle_location_pkt(struct app_ctx *ctx, const uint8_t *buf, size_t len) {
    /* header: ver(4) + cmd(4) + bin_len(4) + GpsLocation_ext(88) */
    if (len < 12 + 80)
        return;
    uint32_t blen = 0;
    memcpy(&blen, buf + 8, 4);
    if (blen < 80 || 12 + blen > len)
        return;

    const uint8_t *p = buf + 12;
    uint16_t flags = 0;
    double lat = 0.0, lon = 0.0, alt = 0.0;
    float speed = 0.0f, bearing = 0.0f, legacy_acc = 0.0f;
    float h_acc = 0.0f, v_acc = 0.0f, s_acc = 0.0f, b_acc = 0.0f;
    int64_t ts_ms = 0;

    memcpy(&flags, p + 8, 2);
    memcpy(&lat, p + 16, 8);
    memcpy(&lon, p + 24, 8);
    memcpy(&alt, p + 32, 8);
    memcpy(&speed, p + 40, 4);
    memcpy(&bearing, p + 44, 4);
    memcpy(&legacy_acc, p + 48, 4);
    memcpy(&ts_ms, p + 56, 8);
    memcpy(&h_acc, p + 64, 4);
    memcpy(&v_acc, p + 68, 4);
    memcpy(&s_acc, p + 72, 4);
    memcpy(&b_acc, p + 76, 4);

    if (!(flags & LOC_HAS_LAT_LONG))
        return;
    if (!isfinite(lat) || !isfinite(lon) || fabs(lat) > 90.0 || fabs(lon) > 180.0)
        return;

    ctx->fix.valid = true;
    ctx->fix.latitude = lat;
    ctx->fix.longitude = lon;
    if ((flags & LOC_HAS_H_ACCURACY) && isfinite(h_acc) && h_acc > 0.0f)
        ctx->fix.accuracy = h_acc;
    else if (isfinite(legacy_acc) && legacy_acc > 0.0f)
        ctx->fix.accuracy = legacy_acc;
    else
        ctx->fix.accuracy = NAN;

    ctx->fix.altitude = (flags & LOC_HAS_ALTITUDE) ? alt : NAN;
    ctx->fix.speed = (flags & LOC_HAS_SPEED) ? (double)speed : NAN;
    ctx->fix.heading = (flags & LOC_HAS_BEARING) ? (double)bearing : NAN;
    ctx->fix.vertical_accuracy = (flags & LOC_HAS_V_ACCURACY) ? (double)v_acc : NAN;
    ctx->fix.speed_accuracy = (flags & LOC_HAS_SPEED_ACCURACY) ? (double)s_acc : NAN;
    ctx->fix.heading_accuracy = (flags & LOC_HAS_BEARING_ACCURACY) ? (double)b_acc : NAN;
    ctx->fix.time_ms = (ts_ms > 0) ? ts_ms : realtime_ms();

    /* 按上游约定：先发 Accuracies 再发 Position */
    const char *pnames[] = { "Accuracies", "Position", NULL };
    emit_props(ctx, pnames);
    if (ctx->engine_active)
        set_state(ctx, "fixed");
    write_status_json(ctx, false);
}

static void handle_gnss_sv_pkt(struct app_ctx *ctx, const uint8_t *buf, size_t len) {
    /* header: ver(4) + cmd(4) + bin_len(4) + GnssSvStatus_ext(19312) */
    if (len < 12 + 16)
        return;
    uint32_t blen = 0;
    memcpy(&blen, buf + 8, 4);
    if (blen < 16 || 12 + blen > len)
        return;

    const uint8_t *p = buf + 12;
    int32_t num_svs = 0;
    memcpy(&num_svs, p + 8, 4);
    if (num_svs < 0)
        return;

    size_t max_in_pkt = (blen - 16) / 48;
    if ((size_t)num_svs > max_in_pkt)
        num_svs = (int32_t)max_in_pkt;

    uint32_t tracked = 0;
    uint32_t used = 0;
    size_t out = 0;

    for (int32_t i = 0; i < num_svs && out < MAX_SATS; i++) {
        const uint8_t *e = p + 16 + (size_t)i * 48;
        int16_t svid = 0;
        uint8_t c_type = 0, flags = 0;
        float cn0 = 0.0f, elev = 0.0f, azim = 0.0f, freq = 0.0f;

        memcpy(&svid, e + 8, 2);
        memcpy(&c_type, e + 10, 1);
        memcpy(&cn0, e + 12, 4);
        memcpy(&elev, e + 16, 4);
        memcpy(&azim, e + 20, 4);
        memcpy(&flags, e + 24, 1);
        memcpy(&freq, e + 32, 4);

        const char *sys = constellation_name(c_type);
        if (!sys[0] || svid <= 0)
            continue;

        struct sat_entry *s = &ctx->sats[out++];
        memset(s, 0, sizeof(*s));
        snprintf(s->system, sizeof(s->system), "%s", sys);
        s->number = (uint16_t)svid;
        if ((flags & SV_HAS_CARRIER_FREQ) && isfinite(freq) && freq > 0.0f) {
            s->frequency = (double)freq;
            snprintf(s->band, sizeof(s->band), "%s", band_from_freq(sys, s->frequency));
        } else {
            s->frequency = NAN;
            s->band[0] = '\0';
        }
        s->cn0 = (isfinite(cn0) && cn0 > 0.0f) ? (double)cn0 : NAN;
        s->elevation = isfinite(elev) ? (double)elev : NAN;
        s->azimuth = isfinite(azim) ? (double)azim : NAN;
        s->tracked = (isfinite(cn0) && cn0 > 0.0f);
        s->used = ((flags & SV_USED_IN_FIX) != 0);
        s->ephemeris = ((flags & SV_HAS_EPHEMERIS) != 0);
        s->almanac = ((flags & SV_HAS_ALMANAC) != 0);

        if (s->tracked) tracked++;
        if (s->used) used++;
    }

    ctx->sat_count = out;
    ctx->sats_tracked = tracked;
    ctx->sats_used = used;
    ctx->have_gnss_sv_pkt = true;
    ctx->last_gnss_sv_ns = monotonic_ns();

    const char *pnames[] = { "Satellites", "SatellitesTracked", "SatellitesUsed", NULL };
    emit_props(ctx, pnames);
    write_status_json(ctx, false);
}

static int gsv_bucket_index(const char *talker, const char **sys_out) {
    if (strncmp(talker, "GP", 2) == 0) { *sys_out = "gps";     return 0; }
    if (strncmp(talker, "GL", 2) == 0) { *sys_out = "glonass"; return 1; }
    if (strncmp(talker, "GA", 2) == 0) { *sys_out = "galileo"; return 2; }
    if (strncmp(talker, "GB", 2) == 0 || strncmp(talker, "BD", 2) == 0) { *sys_out = "beidou"; return 3; }
    if (strncmp(talker, "GQ", 2) == 0 || strncmp(talker, "QZ", 2) == 0) { *sys_out = "qzss";   return 4; }
    if (strncmp(talker, "GI", 2) == 0) { *sys_out = "navic";   return 5; }
    return -1;
}

static void rebuild_sats_from_nmea(struct app_ctx *ctx) {
    if (ctx->have_gnss_sv_pkt && (monotonic_ns() - ctx->last_gnss_sv_ns) < 5000000000ULL)
        return;

    size_t out = 0;
    uint32_t tracked = 0;
    for (int b = 0; b < 6; b++) {
        for (size_t i = 0; i < ctx->gsv[b].count && out < MAX_SATS; i++) {
            struct sat_entry *s = &ctx->sats[out++];
            *s = ctx->gsv[b].sats[i];
            if (s->tracked)
                tracked++;
        }
    }

    uint32_t used = ctx->nmea_sats_used_gga;
    bool changed = (out != ctx->sat_count || tracked != ctx->sats_tracked || used != ctx->sats_used);
    ctx->sat_count = out;
    ctx->sats_tracked = tracked;
    ctx->sats_used = used;
    if (changed) {
        const char *pnames[] = { "Satellites", "SatellitesTracked", "SatellitesUsed", NULL };
        emit_props(ctx, pnames);
    }
}

static int split_nmea_fields(char *line, char **fields, int max_fields) {
    char *star = strchr(line, '*');
    if (star) *star = '\0';
    int n = 0;
    char *p = line;
    while (n < max_fields) {
        fields[n++] = p;
        char *comma = strchr(p, ',');
        if (!comma) break;
        *comma = '\0';
        p = comma + 1;
    }
    return n;
}

static void parse_nmea_sentence(struct app_ctx *ctx, const char *raw) {
    char line[256];
    char *fields[32];
    if (!raw || raw[0] != '$')
        return;
    snprintf(line, sizeof(line), "%s", raw);
    size_t l = strlen(line);
    while (l > 0 && (line[l - 1] == '\r' || line[l - 1] == '\n' || line[l - 1] == ' '))
        line[--l] = '\0';

    int nf = split_nmea_fields(line, fields, 32);
    if (nf < 4 || strlen(fields[0]) < 6)
        return;

    const char *talker = fields[0] + 1;
    const char *type = fields[0] + 3;

    if (strcmp(type, "GGA") == 0 && nf >= 8) {
        int fix_q = atoi(fields[6]);
        int used = atoi(fields[7]);
        ctx->nmea_sats_used_gga = (fix_q > 0 && used >= 0) ? (uint32_t)used : 0;
        rebuild_sats_from_nmea(ctx);
    } else if (strcmp(type, "GSV") == 0 && nf >= 4) {
        const char *sys = NULL;
        int bi = gsv_bucket_index(talker, &sys);
        if (bi < 0)
            return;
        int total_msgs = atoi(fields[1]);
        int msg_num = atoi(fields[2]);
        if (msg_num == 1) {
            memset(&ctx->gsv[bi], 0, sizeof(ctx->gsv[bi]));
            snprintf(ctx->gsv[bi].system, sizeof(ctx->gsv[bi].system), "%s", sys);
            ctx->gsv[bi].total_msgs = total_msgs;
        }
        for (int i = 4; i + 3 < nf && ctx->gsv[bi].count < 32; i += 4) {
            if (!fields[i][0])
                continue;
            struct sat_entry *s = &ctx->gsv[bi].sats[ctx->gsv[bi].count++];
            memset(s, 0, sizeof(*s));
            snprintf(s->system, sizeof(s->system), "%s", sys);
            s->number = (uint16_t)atoi(fields[i]);
            s->elevation = fields[i + 1][0] ? strtod(fields[i + 1], NULL) : NAN;
            s->azimuth = fields[i + 2][0] ? strtod(fields[i + 2], NULL) : NAN;
            if (fields[i + 3][0]) {
                double snr = strtod(fields[i + 3], NULL);
                s->cn0 = (snr > 0.0) ? snr : NAN;
                s->tracked = (snr > 0.0);
            } else {
                s->cn0 = NAN;
                s->tracked = false;
            }
            s->frequency = NAN;
        }
        ctx->gsv[bi].last_msg = msg_num;
        if (msg_num == total_msgs)
            rebuild_sats_from_nmea(ctx);
    }
}

static void handle_nmea_pkt(struct app_ctx *ctx, const uint8_t *buf, size_t len) {
    /* [0:4]=ver, [4:8]=cmd, [8:16]=int64 ts_ms, [16]=uint8 has_str, [17:21]=uint32 str_len, [21:]=str */
    if (len < 22 || buf[16] == 0)
        return;
    uint32_t slen = 0;
    memcpy(&slen, buf + 17, 4);
    if (slen == 0 || 21 + slen > len)
        return;
    char tmp[512];
    size_t copy = slen < sizeof(tmp) - 1 ? slen : sizeof(tmp) - 1;
    memcpy(tmp, buf + 21, copy);
    tmp[copy] = '\0';
    ctx->nmea_count++;
    parse_nmea_sentence(ctx, tmp);
    write_status_json(ctx, false);
}

static int on_mnl2hal_readable(sd_event_source *s, int fd, uint32_t revents, void *userdata) {
    struct app_ctx *ctx = userdata;
    static uint8_t buf[65536];
    (void)s;
    (void)revents;

    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            if (errno == EINTR)
                continue;
            break;
        }
        if (n < 8)
            continue;
        int32_t ver = 0, cmd = 0;
        memcpy(&ver, buf, 4);
        memcpy(&cmd, buf + 4, 4);
        (void)ver;

        switch (cmd) {
        case MNL2HAL_LOCATION:
            handle_location_pkt(ctx, buf, (size_t)n);
            break;
        case MNL2HAL_GPS_STATUS:
            if (n >= 16) {
                uint32_t st = 0;
                memcpy(&st, buf + 12, 4);
                fprintf(stderr, "matisse-dmail-locationd: mnl status=%u\n", st);
                fflush(stderr);
            }
            break;
        case MNL2HAL_GNSS_SV:
            handle_gnss_sv_pkt(ctx, buf, (size_t)n);
            break;
        case MNL2HAL_NMEA:
            handle_nmea_pkt(ctx, buf, (size_t)n);
            break;
        case MNL2HAL_MNLD_REBOOT:
            fprintf(stderr, "matisse-dmail-locationd: mnld reboot notice (clients=%zu)\n",
                    ctx->client_count);
            fflush(stderr);
            if (ctx->client_count > 0)
                start_mnld_session(ctx);
            break;
        default:
            break;
        }
    }
    return 0;
}

/* ==================== D-Bus 属性读取与方法 ==================== */

static int prop_get_state(sd_bus *bus, const char *path, const char *iface,
                          const char *prop, sd_bus_message *reply,
                          void *userdata, sd_bus_error *err) {
    struct app_ctx *ctx = userdata;
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    return sd_bus_message_append(reply, "s", ctx->state);
}

static int prop_get_position(sd_bus *bus, const char *path, const char *iface,
                             const char *prop, sd_bus_message *reply,
                             void *userdata, sd_bus_error *err) {
    struct app_ctx *ctx = userdata;
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    if (!ctx->fix.valid) {
        return sd_bus_message_append(reply, "(ddddddx)",
                                     NAN, NAN, NAN, NAN, NAN, NAN, (int64_t)0);
    }
    return sd_bus_message_append(reply, "(ddddddx)",
                                 ctx->fix.latitude,
                                 ctx->fix.longitude,
                                 ctx->fix.accuracy,
                                 ctx->fix.altitude,
                                 ctx->fix.speed,
                                 ctx->fix.heading,
                                 ctx->fix.time_ms);
}

static int prop_get_accuracies(sd_bus *bus, const char *path, const char *iface,
                               const char *prop, sd_bus_message *reply,
                               void *userdata, sd_bus_error *err) {
    struct app_ctx *ctx = userdata;
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    if (!ctx->fix.valid)
        return sd_bus_message_append(reply, "(ddd)", NAN, NAN, NAN);
    return sd_bus_message_append(reply, "(ddd)",
                                 ctx->fix.vertical_accuracy,
                                 ctx->fix.speed_accuracy,
                                 ctx->fix.heading_accuracy);
}

static int prop_get_satellites(sd_bus *bus, const char *path, const char *iface,
                               const char *prop, sd_bus_message *reply,
                               void *userdata, sd_bus_error *err) {
    struct app_ctx *ctx = userdata;
    int r;
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;

    r = sd_bus_message_open_container(reply, 'a', "(sqsddddbbbb)");
    if (r < 0)
        return r;
    for (size_t i = 0; i < ctx->sat_count; i++) {
        const struct sat_entry *s = &ctx->sats[i];
        r = sd_bus_message_append(reply, "(sqsddddbbbb)",
                                  s->system,
                                  s->number,
                                  s->band,
                                  s->frequency,
                                  s->cn0,
                                  s->elevation,
                                  s->azimuth,
                                  (int)s->tracked,
                                  (int)s->used,
                                  (int)s->ephemeris,
                                  (int)s->almanac);
        if (r < 0)
            return r;
    }
    return sd_bus_message_close_container(reply);
}

static int prop_get_sats_used(sd_bus *bus, const char *path, const char *iface,
                              const char *prop, sd_bus_message *reply,
                              void *userdata, sd_bus_error *err) {
    struct app_ctx *ctx = userdata;
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    return sd_bus_message_append(reply, "u", ctx->sats_used);
}

static int prop_get_sats_tracked(sd_bus *bus, const char *path, const char *iface,
                                 const char *prop, sd_bus_message *reply,
                                 void *userdata, sd_bus_error *err) {
    struct app_ctx *ctx = userdata;
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    return sd_bus_message_append(reply, "u", ctx->sats_tracked);
}

static int prop_get_wifi_location(sd_bus *bus, const char *path, const char *iface,
                                  const char *prop, sd_bus_message *reply,
                                  void *userdata, sd_bus_error *err) {
    struct app_ctx *ctx = userdata;
    (void)bus; (void)path; (void)iface; (void)prop; (void)err;
    return sd_bus_message_append(reply, "b", (int)ctx->wifi_location);
}

static int method_start(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    struct app_ctx *ctx = userdata;
    const char *sender = sd_bus_message_get_sender(m);
    if (!sender || !sender[0])
        return sd_bus_error_set(err, "org.dmail.Error.InvalidArgs", "no sender");

    if (find_client(ctx, sender) < 0) {
        if (ctx->client_count >= MAX_CLIENTS)
            return sd_bus_error_set(err, "org.dmail.Error.Failed", "too many clients");
        snprintf(ctx->clients[ctx->client_count],
                 sizeof(ctx->clients[ctx->client_count]), "%s", sender);
        ctx->client_count++;
    }

    cancel_grace_timer(ctx);
    fprintf(stderr, "matisse-dmail-locationd: Start by %s (clients=%zu)\n",
            sender, ctx->client_count);
    fflush(stderr);

    if (!ctx->engine_active) {
        int r = start_mnld_session(ctx);
        if (r < 0) {
            remove_client(ctx, sender);
            set_state(ctx, "unavailable");
            return sd_bus_error_set(err, "org.dmail.Error.NotReady",
                                    "MT6983 mnld is not reachable");
        }
    }
    write_status_json(ctx, true);
    return sd_bus_reply_method_return(m, "");
}

static int method_stop(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    struct app_ctx *ctx = userdata;
    const char *sender = sd_bus_message_get_sender(m);
    (void)err;
    if (sender && sender[0])
        remove_client(ctx, sender);
    return sd_bus_reply_method_return(m, "");
}

static int method_set_wifi_location(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    struct app_ctx *ctx = userdata;
    int enabled = 0;
    int r = sd_bus_message_read(m, "b", &enabled);
    if (r < 0)
        return r;
    bool b = (enabled != 0);
    r = save_wifi_location(b);
    if (r < 0)
        return sd_bus_error_set_errnof(err, -r, "failed to save wifi_location");
    if (ctx->wifi_location != b) {
        ctx->wifi_location = b;
        emit_single_prop(ctx, "WifiLocation");
    }
    write_status_json(ctx, true);
    return sd_bus_reply_method_return(m, "");
}

static int on_name_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    struct app_ctx *ctx = userdata;
    const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
    (void)err;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0)
        return 0;
    if (name && name[0] == ':' && (!new_owner || new_owner[0] == '\0'))
        remove_client(ctx, name);
    return 0;
}

static const sd_bus_vtable g_location_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("State", "s", prop_get_state, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Position", "(ddddddx)", prop_get_position, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Accuracies", "(ddd)", prop_get_accuracies, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Satellites", "a(sqsddddbbbb)", prop_get_satellites, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("SatellitesUsed", "u", prop_get_sats_used, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("SatellitesTracked", "u", prop_get_sats_tracked, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("WifiLocation", "b", prop_get_wifi_location, 0,
                    SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_METHOD("Start", "", "", method_start, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Stop", "", "", method_stop, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SetWifiLocation", "b", "", method_set_wifi_location,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

static int on_sigusr1(sd_event_source *s, const struct signalfd_siginfo *si, void *userdata) {
    struct app_ctx *ctx = userdata;
    (void)s;
    (void)si;
    matisse_dmail_modem_wake_refresh(ctx->modem_ctx);
    return 0;
}

static int on_signal_exit(sd_event_source *s, const struct signalfd_siginfo *si, void *userdata) {
    struct app_ctx *ctx = userdata;
    (void)s;
    (void)si;
    fprintf(stderr, "matisse-dmail-locationd: shutting down\n");
    if (ctx->engine_active)
        stop_mnld_session(ctx);
    sd_event_exit(ctx->event, 0);
    return 0;
}

int main(void) {
    struct app_ctx ctx;
    struct sockaddr_un rx_addr;
    sigset_t ss;
    int r;

    memset(&ctx, 0, sizeof(ctx));
    ctx.mnl_rx_fd = -1;
    ctx.mnl_tx_fd = -1;
    snprintf(ctx.state, sizeof(ctx.state), "off");
    ctx.wifi_location = load_wifi_location();

    sigemptyset(&ss);
    sigaddset(&ss, SIGTERM);
    sigaddset(&ss, SIGINT);
    sigaddset(&ss, SIGUSR1);
    sigprocmask(SIG_BLOCK, &ss, NULL);

    r = sd_event_default(&ctx.event);
    if (r < 0) {
        fprintf(stderr, "sd_event_default failed: %s\n", strerror(-r));
        goto fail;
    }

    sd_event_add_signal(ctx.event, &ctx.sigterm_src, SIGTERM, on_signal_exit, &ctx);
    sd_event_add_signal(ctx.event, &ctx.sigint_src, SIGINT, on_signal_exit, &ctx);
    sd_event_add_signal(ctx.event, &ctx.sigusr1_src, SIGUSR1, on_sigusr1, &ctx);

    ctx.mnl_rx_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    ctx.mnl_tx_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (ctx.mnl_rx_fd < 0 || ctx.mnl_tx_fd < 0) {
        perror("socket");
        r = -errno;
        goto fail;
    }

    make_abs_addr(&rx_addr, MNL2HAL_NAME);
    if (bind(ctx.mnl_rx_fd, (struct sockaddr *)&rx_addr, sizeof(rx_addr)) < 0) {
        perror("bind @mtk_mnl2hal");
        r = -errno;
        goto fail;
    }

    r = sd_event_add_io(ctx.event, &ctx.mnl_io, ctx.mnl_rx_fd, EPOLLIN,
                        on_mnl2hal_readable, &ctx);
    if (r < 0) {
        fprintf(stderr, "sd_event_add_io failed: %s\n", strerror(-r));
        goto fail;
    }

    r = sd_bus_open_system(&ctx.bus);
    if (r < 0) {
        fprintf(stderr, "sd_bus_open_system failed: %s\n", strerror(-r));
        goto fail;
    }

    r = sd_bus_add_object_vtable(ctx.bus, &ctx.vtable_slot,
                                 DMAIL_OBJ_PATH, DMAIL_LOC_IFACE,
                                 g_location_vtable, &ctx);
    if (r < 0) {
        fprintf(stderr, "sd_bus_add_object_vtable failed: %s\n", strerror(-r));
        goto fail;
    }

    r = sd_bus_match_signal(ctx.bus, &ctx.noc_slot,
                            "org.freedesktop.DBus",
                            "/org/freedesktop/DBus",
                            "org.freedesktop.DBus",
                            "NameOwnerChanged",
                            on_name_owner_changed, &ctx);
    if (r < 0) {
        fprintf(stderr, "sd_bus_match_signal failed: %s\n", strerror(-r));
        goto fail;
    }

    r = sd_bus_request_name(ctx.bus, DMAIL_BUS_NAME, 0);
    if (r < 0) {
        fprintf(stderr, "sd_bus_request_name(%s) failed: %s\n", DMAIL_BUS_NAME, strerror(-r));
        goto fail;
    }

    if (matisse_dmail_modem_init(ctx.bus, ctx.event, DMAIL_OBJ_PATH, &ctx.modem_ctx) < 0)
        fprintf(stderr, "matisse-dmail-locationd: warning: modem/data bridge init failed\n");

    if (matisse_dmail_telephony_init(ctx.bus, ctx.event, DMAIL_OBJ_PATH, &ctx.telephony_ctx) < 0)
        fprintf(stderr, "matisse-dmail-locationd: warning: telephony bridge init failed\n");

    r = sd_bus_attach_event(ctx.bus, ctx.event, 0);
    if (r < 0) {
        fprintf(stderr, "sd_bus_attach_event failed: %s\n", strerror(-r));
        goto fail;
    }

    write_status_json(&ctx, true);
    fprintf(stderr, "matisse-dmail-locationd: serving %s %s %s (wifi_location=%d)\n",
            DMAIL_BUS_NAME, DMAIL_OBJ_PATH, DMAIL_LOC_IFACE, (int)ctx.wifi_location);
    fflush(stderr);

    r = sd_event_loop(ctx.event);

fail:
    cancel_grace_timer(&ctx);
    sd_event_source_unref(ctx.mnl_io);
    sd_event_source_unref(ctx.sigterm_src);
    sd_event_source_unref(ctx.sigint_src);
    sd_event_source_unref(ctx.sigusr1_src);
    sd_bus_slot_unref(ctx.noc_slot);
    matisse_dmail_telephony_destroy(ctx.telephony_ctx);
    matisse_dmail_modem_destroy(ctx.modem_ctx);
    sd_bus_slot_unref(ctx.vtable_slot);
    sd_bus_flush_close_unref(ctx.bus);
    sd_event_unref(ctx.event);
    if (ctx.mnl_rx_fd >= 0) close(ctx.mnl_rx_fd);
    if (ctx.mnl_tx_fd >= 0) close(ctx.mnl_tx_fd);
    return r < 0 ? 1 : 0;
}
