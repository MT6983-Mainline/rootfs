/*
 * matisse_dmail_modem.c
 *
 * 在 /org/dmail 对象上实现 org.dmail.Modem1 与 org.dmail.Data1 系统 D-Bus 接口，
 * 通过 libsystemd sd-bus 桥接底层 ModemManager1 与 NetworkManager，
 * 供 Denial 桌面状态栏与设置「移动网络」页面直接控制 MT6983 基带。
 */

#define _GNU_SOURCE
#include "matisse_dmail_modem.h"

#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DMAIL_MODEM_IFACE "org.dmail.Modem1"
#define DMAIL_DATA_IFACE  "org.dmail.Data1"

#define MM_BUS_NAME       "org.freedesktop.ModemManager1"
#define MM_ROOT_PATH      "/org/freedesktop/ModemManager1"
#define MM_MODEM_IFACE    "org.freedesktop.ModemManager1.Modem"
#define MM_3GPP_IFACE     "org.freedesktop.ModemManager1.Modem.Modem3gpp"
#define MM_SIM_IFACE      "org.freedesktop.ModemManager1.Sim"
#define MM_BEARER_IFACE   "org.freedesktop.ModemManager1.Bearer"
#define MM_SIMPLE_IFACE   "org.freedesktop.ModemManager1.Modem.Simple"

#define NM_BUS_NAME       "org.freedesktop.NetworkManager"
#define NM_ROOT_PATH      "/org/freedesktop/NetworkManager"
#define NM_ACTIVE_IFACE   "org.freedesktop.NetworkManager.Connection.Active"
#define NM_IP4_IFACE      "org.freedesktop.NetworkManager.IP4Config"
#define NM_SETTINGS_PATH  "/org/freedesktop/NetworkManager/Settings"
#define NM_SETTINGS_IFACE "org.freedesktop.NetworkManager.Settings"
#define NM_CONN_IFACE     "org.freedesktop.NetworkManager.Settings.Connection"

#define POLL_INTERVAL_USEC (2ULL * 1000000ULL)
#define POLL_INTERVAL_SLEEP_USEC (60ULL * 1000000ULL)
#define DRM_DSI_ENABLED_PATH "/sys/class/drm/card0-DSI-1/enabled"
#define MAX_DNS            8
#define DATA_STATE_DIR     "/var/lib/matisse-dmail"
#define DATA_ENABLED_FILE  DATA_STATE_DIR "/data_enabled"
#define NETWORK_MODE_FILE  DATA_STATE_DIR "/network_mode"
#define DEFAULT_NET_MODE   "4g-only"

struct modem_state {
    char     modem_path[256];
    char     sim_path[256];
    char     state[32];
    char     technology[16];
    uint8_t  signal;
    char     operator_name[128];
    bool     roaming;
    uint32_t pin_retries;
    uint8_t  sim_slot;
    char     number[64];
    bool     attached;
    char     last_reject_msg[128];
    int64_t  last_reject_ts;
    char     ims[16];
    bool     radio_powered;
    char     network_mode[16];
};

struct data_state {
    bool     enabled;
    char     state[32];
    char     iface[64];
    char     apn[128];
    char     address[64];
    char     dns[MAX_DNS][64];
    size_t   dns_count;
    uint32_t mtu;
    int64_t  since;
    int64_t  retry_at;
    uint32_t drops;
    char     last_fail_msg[128];
    int64_t  last_fail_ts;
    char     active_gsm_path[256];
    char     gsm_conn_path[256];
    char     gsm_conn_uuid[64];
};

struct matisse_modem_ctx {
    sd_bus          *bus;
    sd_event        *event;
    char             obj_path[128];
    sd_bus_slot     *modem_slot;
    sd_bus_slot     *data_slot;
    sd_event_source *poll_timer;

    struct modem_state modem;
    struct data_state  data;
    bool               initialized;
    bool               desired_data_enabled;
    bool               data_pref_loaded;
    bool               radio_enable_attempted;
    bool               desired_netmode_loaded;
    bool               netmode_applied;
    char               desired_network_mode[16];
};

static uint64_t mono_usec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
}

static int64_t wall_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec;
}

static void copy_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0)
        return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dst_sz, "%s", src);
}

static const char *map_tech(uint32_t flags) {
    if (flags & (1u << 15))
        return "5g";
    if (flags & ((1u << 14) | (1u << 16) | (1u << 17)))
        return "4g";
    if (flags & ((1u << 5) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 9) |
                 (1u << 11) | (1u << 12) | (1u << 13)))
        return "3g";
    if (flags & ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 10)))
        return "2g";
    return "none";
}

static const char *map_mm_state(int32_t st, uint32_t failed_reason, bool *radio_powered) {
    switch (st) {
    case -1: /* MM_MODEM_STATE_FAILED */
        if (failed_reason == 2) { /* MM_MODEM_STATE_FAILED_REASON_SIM_MISSING */
            *radio_powered = true;
            return "no-sim";
        }
        *radio_powered = false;
        return "failed";
    case 0: /* UNKNOWN */
    case 1: /* INITIALIZING */
        *radio_powered = false;
        return "starting";
    case 2: /* LOCKED */
        *radio_powered = true;
        return "locked";
    case 3: /* DISABLED */
        *radio_powered = false;
        return "off";
    case 4: /* DISABLING */
    case 5: /* ENABLING */
    case 6: /* ENABLED */
    case 7: /* SEARCHING */
        *radio_powered = true;
        return "searching";
    default:
        if (st >= 8) { /* REGISTERED .. CONNECTED */
            *radio_powered = true;
            return "registered";
        }
        *radio_powered = false;
        return "off";
    }
}

static uint32_t read_iface_mtu(const char *ifname) {
    if (!ifname || !ifname[0])
        return 0;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return 0;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    uint32_t mtu = 0;
    if (ioctl(fd, SIOCGIFMTU, &ifr) == 0 && ifr.ifr_mtu > 0)
        mtu = (uint32_t)ifr.ifr_mtu;
    close(fd);
    return mtu;
}

static int read_variant_u32(sd_bus_message *m, uint32_t *out) {
    int r = sd_bus_message_enter_container(m, 'v', "u");
    if (r < 0) {
        sd_bus_message_skip(m, "v");
        return r;
    }
    r = sd_bus_message_read_basic(m, 'u', out);
    sd_bus_message_exit_container(m);
    return r;
}

static int read_variant_i32(sd_bus_message *m, int32_t *out) {
    int r = sd_bus_message_enter_container(m, 'v', "i");
    if (r < 0) {
        sd_bus_message_skip(m, "v");
        return r;
    }
    r = sd_bus_message_read_basic(m, 'i', out);
    sd_bus_message_exit_container(m);
    return r;
}

static int read_variant_str(sd_bus_message *m, char *buf, size_t sz) {
    const char *s = NULL;
    int r = sd_bus_message_enter_container(m, 'v', "s");
    if (r < 0) {
        sd_bus_message_skip(m, "v");
        return r;
    }
    r = sd_bus_message_read_basic(m, 's', &s);
    if (r >= 0)
        copy_str(buf, sz, s ? s : "");
    sd_bus_message_exit_container(m);
    return r;
}

static int read_variant_objpath(sd_bus_message *m, char *buf, size_t sz) {
    const char *s = NULL;
    int r = sd_bus_message_enter_container(m, 'v', "o");
    if (r < 0) {
        sd_bus_message_skip(m, "v");
        return r;
    }
    r = sd_bus_message_read_basic(m, 'o', &s);
    if (r >= 0)
        copy_str(buf, sz, s ? s : "");
    sd_bus_message_exit_container(m);
    return r;
}

/* 查询 ModemManager 全部托管对象，填充 modem 状态 */
static void poll_modem_manager(struct matisse_modem_ctx *ctx, struct modem_state *ms,
                               int32_t *mm_state_out, char *bearer_path_out, size_t bearer_sz) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int32_t mm_st = 0;
    uint32_t failed_reason = 0;
    uint32_t access_tech = 0;
    uint32_t reg_state = 0;
    uint32_t packet_svc = 0;
    uint32_t primary_slot = 1;
    uint32_t unlock_req = 0;
    uint32_t pin_retries = 0;
    bool found = false;

    copy_str(ms->state, sizeof(ms->state), "off");
    copy_str(ms->technology, sizeof(ms->technology), "none");
    ms->signal = 0;
    copy_str(ms->network_mode, sizeof(ms->network_mode), DEFAULT_NET_MODE);
    ms->operator_name[0] = '\0';
    ms->roaming = false;
    ms->pin_retries = 0;
    ms->sim_slot = 1;
    ms->number[0] = '\0';
    ms->attached = false;
    ms->ims[0] = '\0';
    ms->radio_powered = false;
    ms->modem_path[0] = '\0';
    ms->sim_path[0] = '\0';
    if (bearer_path_out && bearer_sz > 0)
        bearer_path_out[0] = '\0';

    int r = sd_bus_call_method(ctx->bus, MM_BUS_NAME, MM_ROOT_PATH,
                               "org.freedesktop.DBus.ObjectManager",
                               "GetManagedObjects", &err, &reply, "");
    if (r < 0) {
        sd_bus_error_free(&err);
        if (mm_state_out)
            *mm_state_out = 0;
        return;
    }

    r = sd_bus_message_enter_container(reply, 'a', "{oa{sa{sv}}}");
    if (r < 0)
        goto done;

    while (!found && sd_bus_message_enter_container(reply, 'e', "oa{sa{sv}}") > 0) {
        const char *obj_path = NULL;
        if (sd_bus_message_read_basic(reply, 'o', &obj_path) < 0) {
            sd_bus_message_exit_container(reply);
            break;
        }
        if (sd_bus_message_enter_container(reply, 'a', "{sa{sv}}") < 0) {
            sd_bus_message_exit_container(reply);
            break;
        }
        bool is_modem = false;
        while (sd_bus_message_enter_container(reply, 'e', "sa{sv}") > 0) {
            const char *iface = NULL;
            if (sd_bus_message_read_basic(reply, 's', &iface) < 0) {
                sd_bus_message_exit_container(reply);
                break;
            }
            if (strcmp(iface, MM_MODEM_IFACE) == 0) {
                is_modem = true;
                copy_str(ms->modem_path, sizeof(ms->modem_path), obj_path);
                if (sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
                    while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
                        const char *prop = NULL;
                        if (sd_bus_message_read_basic(reply, 's', &prop) < 0) {
                            sd_bus_message_exit_container(reply);
                            break;
                        }
                        if (strcmp(prop, "State") == 0) {
                            read_variant_i32(reply, &mm_st);
                        } else if (strcmp(prop, "StateFailedReason") == 0) {
                            read_variant_u32(reply, &failed_reason);
                        } else if (strcmp(prop, "AccessTechnologies") == 0) {
                            read_variant_u32(reply, &access_tech);
                        } else if (strcmp(prop, "PrimarySimSlot") == 0) {
                            read_variant_u32(reply, &primary_slot);
                        } else if (strcmp(prop, "UnlockRequired") == 0) {
                            read_variant_u32(reply, &unlock_req);
                        } else if (strcmp(prop, "Sim") == 0) {
                            read_variant_objpath(reply, ms->sim_path, sizeof(ms->sim_path));
                        } else if (strcmp(prop, "SignalQuality") == 0) {
                            if (sd_bus_message_enter_container(reply, 'v', "(ub)") >= 0) {
                                uint32_t pct = 0;
                                int recent = 0;
                                if (sd_bus_message_read(reply, "(ub)", &pct, &recent) >= 0)
                                    ms->signal = pct > 100 ? 100 : (uint8_t)pct;
                                sd_bus_message_exit_container(reply);
                            } else {
                                sd_bus_message_skip(reply, "v");
                            }
                        } else if (strcmp(prop, "CurrentModes") == 0) {
                            if (sd_bus_message_enter_container(reply, 'v', "(uu)") >= 0) {
                                uint32_t allowed = 0, preferred = 0;
                                if (sd_bus_message_read(reply, "(uu)", &allowed, &preferred) >= 0) {
                                    /* MM_MODEM_MODE: 2G=2, 3G=4, 4G=8, 5G=16 */
                                    const char *mode = "5g-auto";
                                    if (allowed == 16)
                                        mode = "5g-only";
                                    else if (allowed == 8)
                                        mode = "4g-only";
                                    else if (allowed & 16)
                                        mode = "5g-auto";
                                    else
                                        mode = "4g-auto";
                                    copy_str(ms->network_mode, sizeof(ms->network_mode), mode);
                                }
                                sd_bus_message_exit_container(reply);
                            } else {
                                sd_bus_message_skip(reply, "v");
                            }
                        } else if (strcmp(prop, "OwnNumbers") == 0) {
                            if (sd_bus_message_enter_container(reply, 'v', "as") >= 0) {
                                if (sd_bus_message_enter_container(reply, 'a', "s") >= 0) {
                                    const char *num = NULL;
                                    if (sd_bus_message_read_basic(reply, 's', &num) > 0 && num)
                                        copy_str(ms->number, sizeof(ms->number), num);
                                    while (sd_bus_message_read_basic(reply, 's', &num) > 0) {}
                                    sd_bus_message_exit_container(reply);
                                }
                                sd_bus_message_exit_container(reply);
                            } else {
                                sd_bus_message_skip(reply, "v");
                            }
                        } else if (strcmp(prop, "UnlockRetries") == 0) {
                            if (sd_bus_message_enter_container(reply, 'v', "a{uu}") >= 0) {
                                if (sd_bus_message_enter_container(reply, 'a', "{uu}") >= 0) {
                                    uint32_t k = 0, v = 0;
                                    while (sd_bus_message_read(reply, "{uu}", &k, &v) > 0) {
                                        if (k == 2)
                                            pin_retries = v;
                                    }
                                    sd_bus_message_exit_container(reply);
                                }
                                sd_bus_message_exit_container(reply);
                            } else {
                                sd_bus_message_skip(reply, "v");
                            }
                        } else if (strcmp(prop, "Bearers") == 0 && bearer_path_out && bearer_sz > 0) {
                            if (sd_bus_message_enter_container(reply, 'v', "ao") >= 0) {
                                if (sd_bus_message_enter_container(reply, 'a', "o") >= 0) {
                                    const char *bp = NULL;
                                    if (sd_bus_message_read_basic(reply, 'o', &bp) > 0 && bp)
                                        copy_str(bearer_path_out, bearer_sz, bp);
                                    while (sd_bus_message_read_basic(reply, 'o', &bp) > 0) {}
                                    sd_bus_message_exit_container(reply);
                                }
                                sd_bus_message_exit_container(reply);
                            } else {
                                sd_bus_message_skip(reply, "v");
                            }
                        } else {
                            sd_bus_message_skip(reply, "v");
                        }
                        sd_bus_message_exit_container(reply);
                    }
                    sd_bus_message_exit_container(reply);
                }
            } else if (strcmp(iface, MM_3GPP_IFACE) == 0) {
                if (sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
                    while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
                        const char *prop = NULL;
                        if (sd_bus_message_read_basic(reply, 's', &prop) < 0) {
                            sd_bus_message_exit_container(reply);
                            break;
                        }
                        if (strcmp(prop, "OperatorName") == 0)
                            read_variant_str(reply, ms->operator_name, sizeof(ms->operator_name));
                        else if (strcmp(prop, "RegistrationState") == 0)
                            read_variant_u32(reply, &reg_state);
                        else if (strcmp(prop, "PacketServiceState") == 0)
                            read_variant_u32(reply, &packet_svc);
                        else
                            sd_bus_message_skip(reply, "v");
                        sd_bus_message_exit_container(reply);
                    }
                    sd_bus_message_exit_container(reply);
                }
            } else {
                sd_bus_message_skip(reply, "a{sv}");
            }
            sd_bus_message_exit_container(reply);
        }
        if (is_modem)
            found = true;
        sd_bus_message_exit_container(reply);
        sd_bus_message_exit_container(reply);
    }

    sd_bus_message_exit_container(reply);

    if (found) {
        bool rp = false;
        copy_str(ms->state, sizeof(ms->state), map_mm_state(mm_st, failed_reason, &rp));
        ms->radio_powered = rp;
        copy_str(ms->technology, sizeof(ms->technology), map_tech(access_tech));
        ms->roaming = (reg_state == 5);
        ms->attached = (packet_svc == 2 || mm_st == 11);
        ms->sim_slot = (primary_slot == 2) ? 2 : 1;
        ms->pin_retries = (unlock_req == 2) ? pin_retries : 0;
        if (mm_st == -1 && failed_reason == 2)
            copy_str(ms->last_reject_msg, sizeof(ms->last_reject_msg), "sim-missing");
        else
            ms->last_reject_msg[0] = '\0';
    }
    if (mm_state_out)
        *mm_state_out = mm_st;

done:
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
}

/* 读取/保存移动数据期望开关（与射频电源 WwanEnabled 解耦） */
static bool load_data_enabled(bool *found_out) {
    if (found_out)
        *found_out = false;
    FILE *fp = fopen(DATA_ENABLED_FILE, "r");
    if (!fp)
        return false;
    char buf[16] = {0};
    bool val = false;
    if (fgets(buf, sizeof(buf), fp)) {
        if (found_out)
            *found_out = true;
        val = (buf[0] == '1' || buf[0] == 'y' || buf[0] == 't');
    }
    fclose(fp);
    return val;
}

static void save_data_enabled(bool enabled) {
    mkdir(DATA_STATE_DIR, 0755);
    FILE *fp = fopen(DATA_ENABLED_FILE, "w");
    if (!fp)
        return;
    fputs(enabled ? "1\n" : "0\n", fp);
    fclose(fp);
}

static bool map_mode_to_mm(const char *mode, uint32_t *allowed, uint32_t *preferred) {
    if (!mode || !allowed || !preferred)
        return false;
    if (strcmp(mode, "5g-auto") == 0) {
        *allowed = 30; /* 2g|3g|4g|5g */
        *preferred = 16; /* 5g */
        return true;
    } else if (strcmp(mode, "5g-only") == 0) {
        *allowed = 16; /* 5g */
        *preferred = 0;
        return true;
    } else if (strcmp(mode, "4g-only") == 0) {
        *allowed = 8; /* 4g */
        *preferred = 0;
        return true;
    } else if (strcmp(mode, "4g-auto") == 0) {
        *allowed = 14; /* 2g|3g|4g */
        *preferred = 8; /* 4g */
        return true;
    }
    return false;
}

static void load_network_mode(char *buf, size_t sz) {
    uint32_t allowed = 0, preferred = 0;
    char tmp[32] = {0};
    FILE *fp = fopen(NETWORK_MODE_FILE, "r");
    if (fp) {
        if (fgets(tmp, sizeof(tmp), fp)) {
            size_t n = strlen(tmp);
            while (n > 0 && (tmp[n - 1] == '\n' || tmp[n - 1] == '\r' ||
                             tmp[n - 1] == ' ' || tmp[n - 1] == '\t')) {
                tmp[--n] = '\0';
            }
            if (map_mode_to_mm(tmp, &allowed, &preferred)) {
                fclose(fp);
                copy_str(buf, sz, tmp);
                return;
            }
        }
        fclose(fp);
    }
    copy_str(buf, sz, DEFAULT_NET_MODE);
}

static void save_network_mode(const char *mode) {
    uint32_t allowed = 0, preferred = 0;
    if (!map_mode_to_mm(mode, &allowed, &preferred))
        return;
    mkdir(DATA_STATE_DIR, 0755);
    FILE *fp = fopen(NETWORK_MODE_FILE, "w");
    if (!fp)
        return;
    fprintf(fp, "%s\n", mode);
    fclose(fp);
}

/* 使用 fork+execv 安全调用 nmcli 更新 gsm 连接的 autoconnect 属性 */
static void set_gsm_autoconnect(const char *uuid, bool on) {
    if (!uuid || !uuid[0])
        return;
    pid_t pid = fork();
    if (pid == 0) {
        char *const argv[] = {
            "/usr/bin/nmcli", "connection", "modify",
            (char *)uuid, "connection.autoconnect",
            on ? "yes" : "no", NULL
        };
        execv("/usr/bin/nmcli", argv);
        _exit(127);
    }
    if (pid > 0) {
        int status = 0;
        waitpid(pid, &status, 0);
    }
}

/* 查找已保存的 gsm 连接路径与 UUID */
static void find_gsm_connection(sd_bus *bus, char *out, size_t out_sz,
                                char *uuid_out, size_t uuid_sz) {
    out[0] = '\0';
    if (uuid_out && uuid_sz > 0)
        uuid_out[0] = '\0';
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    if (sd_bus_call_method(bus, NM_BUS_NAME, NM_SETTINGS_PATH,
                           NM_SETTINGS_IFACE, "ListConnections", &err, &reply, "") < 0) {
        sd_bus_error_free(&err);
        return;
    }
    if (sd_bus_message_enter_container(reply, 'a', "o") >= 0) {
        const char *cpath = NULL;
        while (!out[0] && sd_bus_message_read_basic(reply, 'o', &cpath) > 0) {
            sd_bus_error cerr = SD_BUS_ERROR_NULL;
            sd_bus_message *creply = NULL;
            if (sd_bus_call_method(bus, NM_BUS_NAME, cpath, NM_CONN_IFACE,
                                   "GetSettings", &cerr, &creply, "") >= 0) {
                bool is_gsm = false;
                char cand_uuid[64] = {0};
                if (sd_bus_message_enter_container(creply, 'a', "{sa{sv}}") >= 0) {
                    while (sd_bus_message_enter_container(creply, 'e', "sa{sv}") > 0) {
                        const char *sec = NULL;
                        if (sd_bus_message_read_basic(creply, 's', &sec) < 0) {
                            sd_bus_message_exit_container(creply);
                            break;
                        }
                        if (strcmp(sec, "gsm") == 0) {
                            is_gsm = true;
                            sd_bus_message_skip(creply, "a{sv}");
                        } else if (strcmp(sec, "connection") == 0) {
                            if (sd_bus_message_enter_container(creply, 'a', "{sv}") >= 0) {
                                while (sd_bus_message_enter_container(creply, 'e', "sv") > 0) {
                                    const char *k = NULL;
                                    sd_bus_message_read_basic(creply, 's', &k);
                                    if (k && strcmp(k, "uuid") == 0)
                                        read_variant_str(creply, cand_uuid, sizeof(cand_uuid));
                                    else
                                        sd_bus_message_skip(creply, "v");
                                    sd_bus_message_exit_container(creply);
                                }
                                sd_bus_message_exit_container(creply);
                            }
                        } else {
                            sd_bus_message_skip(creply, "a{sv}");
                        }
                        sd_bus_message_exit_container(creply);
                    }
                    sd_bus_message_exit_container(creply);
                }
                if (is_gsm) {
                    copy_str(out, out_sz, cpath);
                    if (uuid_out && uuid_sz > 0)
                        copy_str(uuid_out, uuid_sz, cand_uuid);
                }
                sd_bus_message_unref(creply);
            }
            sd_bus_error_free(&cerr);
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
}

/* 查询 NetworkManager WWAN 与数据连接信息 */
static void poll_network_manager(struct matisse_modem_ctx *ctx, struct data_state *ds,
                                 int32_t mm_state, const char *bearer_path) {
    sd_bus_error err = SD_BUS_ERROR_NULL;

    memset(ds, 0, sizeof(*ds));
    ds->drops = ctx->data.drops;
    ds->since = ctx->data.since;
    ds->last_fail_ts = ctx->data.last_fail_ts;
    copy_str(ds->last_fail_msg, sizeof(ds->last_fail_msg), ctx->data.last_fail_msg);

    find_gsm_connection(ctx->bus, ds->gsm_conn_path, sizeof(ds->gsm_conn_path),
                        ds->gsm_conn_uuid, sizeof(ds->gsm_conn_uuid));

    if (mm_state == 11)
        copy_str(ds->state, sizeof(ds->state), "connected");
    else if (mm_state == 10)
        copy_str(ds->state, sizeof(ds->state), "connecting");
    else
        copy_str(ds->state, sizeof(ds->state), "off");

    sd_bus_message *reply = NULL;
    if (sd_bus_get_property(ctx->bus, NM_BUS_NAME, NM_ROOT_PATH, NM_BUS_NAME,
                            "ActiveConnections", &err, &reply, "ao") >= 0) {
        if (sd_bus_message_enter_container(reply, 'a', "o") >= 0) {
            const char *apath = NULL;
            while (sd_bus_message_read_basic(reply, 'o', &apath) > 0) {
                sd_bus_error aerr = SD_BUS_ERROR_NULL;
                char *ctype = NULL;
                if (sd_bus_get_property_string(ctx->bus, NM_BUS_NAME, apath,
                                               NM_ACTIVE_IFACE, "Type", &aerr, &ctype) >= 0 &&
                    ctype && strcmp(ctype, "gsm") == 0) {
                    copy_str(ds->active_gsm_path, sizeof(ds->active_gsm_path), apath);
                    uint32_t astate = 0;
                    sd_bus_error serr = SD_BUS_ERROR_NULL;
                    if (sd_bus_get_property_trivial(ctx->bus, NM_BUS_NAME, apath,
                                                    NM_ACTIVE_IFACE, "State", &serr, 'u', &astate) >= 0) {
                        if (astate == 2)
                            copy_str(ds->state, sizeof(ds->state), "connected");
                        else if (astate == 1)
                            copy_str(ds->state, sizeof(ds->state), "connecting");
                    }
                    sd_bus_error_free(&serr);

                    sd_bus_message *ip_ref = NULL;
                    if (sd_bus_get_property(ctx->bus, NM_BUS_NAME, apath,
                                            NM_ACTIVE_IFACE, "Ip4Config", &serr, &ip_ref, "o") >= 0) {
                        const char *ip4_path = NULL;
                        if (sd_bus_message_read_basic(ip_ref, 'o', &ip4_path) > 0 &&
                            ip4_path && strcmp(ip4_path, "/") != 0) {
                            sd_bus_error ierr = SD_BUS_ERROR_NULL;
                            sd_bus_message *am = NULL;
                            if (sd_bus_get_property(ctx->bus, NM_BUS_NAME, ip4_path,
                                                    NM_IP4_IFACE, "AddressData", &ierr, &am, "aa{sv}") >= 0) {
                                if (sd_bus_message_enter_container(am, 'a', "a{sv}") >= 0 &&
                                    sd_bus_message_enter_container(am, 'a', "{sv}") >= 0) {
                                    char addr_s[48] = {0};
                                    uint32_t pfx = 0;
                                    while (sd_bus_message_enter_container(am, 'e', "sv") > 0) {
                                        const char *k = NULL;
                                        sd_bus_message_read_basic(am, 's', &k);
                                        if (k && strcmp(k, "address") == 0)
                                            read_variant_str(am, addr_s, sizeof(addr_s));
                                        else if (k && strcmp(k, "prefix") == 0)
                                            read_variant_u32(am, &pfx);
                                        else
                                            sd_bus_message_skip(am, "v");
                                        sd_bus_message_exit_container(am);
                                    }
                                    if (addr_s[0])
                                        snprintf(ds->address, sizeof(ds->address), "%s/%u", addr_s, pfx);
                                }
                                sd_bus_message_unref(am);
                            }
                            sd_bus_error_free(&ierr);

                            sd_bus_message *dm = NULL;
                            if (sd_bus_get_property(ctx->bus, NM_BUS_NAME, ip4_path,
                                                    NM_IP4_IFACE, "NameserverData", &ierr, &dm, "aa{sv}") >= 0) {
                                if (sd_bus_message_enter_container(dm, 'a', "a{sv}") >= 0) {
                                    while (ds->dns_count < MAX_DNS &&
                                           sd_bus_message_enter_container(dm, 'a', "{sv}") > 0) {
                                        while (sd_bus_message_enter_container(dm, 'e', "sv") > 0) {
                                            const char *k = NULL;
                                            sd_bus_message_read_basic(dm, 's', &k);
                                            if (k && strcmp(k, "address") == 0 && ds->dns_count < MAX_DNS) {
                                                if (read_variant_str(dm, ds->dns[ds->dns_count],
                                                                     sizeof(ds->dns[0])) >= 0 &&
                                                    ds->dns[ds->dns_count][0])
                                                    ds->dns_count++;
                                            } else {
                                                sd_bus_message_skip(dm, "v");
                                            }
                                            sd_bus_message_exit_container(dm);
                                        }
                                        sd_bus_message_exit_container(dm);
                                    }
                                    sd_bus_message_exit_container(dm);
                                }
                                sd_bus_message_unref(dm);
                            }
                            sd_bus_error_free(&ierr);
                        }
                        sd_bus_message_unref(ip_ref);
                    }
                    sd_bus_error_free(&serr);
                }
                free(ctype);
                sd_bus_error_free(&aerr);
            }
            sd_bus_message_exit_container(reply);
        }
        sd_bus_message_unref(reply);
    }
    sd_bus_error_free(&err);

    if (bearer_path && bearer_path[0] && strcmp(bearer_path, "/") != 0) {
        char *ifname = NULL;
        if (sd_bus_get_property_string(ctx->bus, MM_BUS_NAME, bearer_path,
                                       MM_BEARER_IFACE, "Interface", &err, &ifname) >= 0 && ifname) {
            copy_str(ds->iface, sizeof(ds->iface), ifname);
            ds->mtu = read_iface_mtu(ifname);
        }
        free(ifname);
        sd_bus_error_free(&err);

        sd_bus_message *bm = NULL;
        if (sd_bus_get_property(ctx->bus, MM_BUS_NAME, bearer_path,
                                MM_BEARER_IFACE, "Properties", &err, &bm, "a{sv}") >= 0) {
            if (sd_bus_message_enter_container(bm, 'a', "{sv}") >= 0) {
                while (sd_bus_message_enter_container(bm, 'e', "sv") > 0) {
                    const char *k = NULL;
                    sd_bus_message_read_basic(bm, 's', &k);
                    if (k && strcmp(k, "apn") == 0)
                        read_variant_str(bm, ds->apn, sizeof(ds->apn));
                    else
                        sd_bus_message_skip(bm, "v");
                    sd_bus_message_exit_container(bm);
                }
                sd_bus_message_exit_container(bm);
            }
            sd_bus_message_unref(bm);
        }
        sd_bus_error_free(&err);
    }

    bool has_active_gsm = (ds->active_gsm_path[0] != '\0');
    if (!ctx->data_pref_loaded) {
        bool found_pref = false;
        bool saved = load_data_enabled(&found_pref);
        ctx->desired_data_enabled = found_pref ? saved : (has_active_gsm || mm_state == 11);
        ctx->data_pref_loaded = true;
    }
    ds->enabled = has_active_gsm || ctx->desired_data_enabled;
    if (!has_active_gsm && !ctx->desired_data_enabled)
        copy_str(ds->state, sizeof(ds->state), "off");
    else if (!has_active_gsm && ctx->desired_data_enabled)
        copy_str(ds->state, sizeof(ds->state), (mm_state == 10) ? "connecting" : "off");

    bool was_conn = (strcmp(ctx->data.state, "connected") == 0);
    bool is_conn = (strcmp(ds->state, "connected") == 0);
    if (is_conn && !was_conn)
        ds->since = wall_sec();
    else if (!is_conn) {
        ds->since = 0;
        if (was_conn)
            ds->drops++;
    }
}

static void refresh_all(struct matisse_modem_ctx *ctx) {
    struct modem_state nm_modem;
    struct data_state nm_data;
    int32_t mm_state = 0;
    char bearer_path[256] = {0};

    memset(&nm_modem, 0, sizeof(nm_modem));
    poll_modem_manager(ctx, &nm_modem, &mm_state, bearer_path, sizeof(bearer_path));
    poll_network_manager(ctx, &nm_data, mm_state, bearer_path);

    bool modem_changed = !ctx->initialized || memcmp(&ctx->modem, &nm_modem, sizeof(nm_modem)) != 0;
    bool data_changed = !ctx->initialized || memcmp(&ctx->data, &nm_data, sizeof(nm_data)) != 0;

    ctx->modem = nm_modem;
    ctx->data = nm_data;
    ctx->initialized = true;

    /* 若有有效 SIM 卡但基带处于 disabled (3)，先同步 GSM autoconnect 防偷跑流量，再自动拉起射频一次 */
    if (mm_state == 3 && ctx->modem.modem_path[0] &&
        ctx->modem.sim_path[0] && strcmp(ctx->modem.sim_path, "/") != 0 &&
        !ctx->radio_enable_attempted) {
        ctx->radio_enable_attempted = true;
        if (ctx->data.gsm_conn_uuid[0])
            set_gsm_autoconnect(ctx->data.gsm_conn_uuid, ctx->desired_data_enabled);
        sd_bus_error rerr = SD_BUS_ERROR_NULL;
        sd_bus_set_property(ctx->bus, NM_BUS_NAME, NM_ROOT_PATH, NM_BUS_NAME,
                            "WwanEnabled", &rerr, "b", 1);
        sd_bus_error_free(&rerr);
        sd_bus_call_method(ctx->bus, MM_BUS_NAME, ctx->modem.modem_path,
                           MM_MODEM_IFACE, "Enable", &rerr, NULL, "b", 1);
        sd_bus_error_free(&rerr);
        fprintf(stderr, "matisse-dmail-modem: auto-enabled radio for registered standby (data=%d)\n",
                (int)ctx->desired_data_enabled);
    } else if (mm_state >= 8) {
        ctx->radio_enable_attempted = false;
    }

    /* 持久化并自动应用期望网络模式（默认 4g-only） */
    if (!ctx->desired_netmode_loaded) {
        load_network_mode(ctx->desired_network_mode, sizeof(ctx->desired_network_mode));
        ctx->desired_netmode_loaded = true;
    }
    if (!ctx->modem.modem_path[0] || mm_state <= 3) {
        ctx->netmode_applied = false;
    } else if (mm_state >= 6 && !ctx->netmode_applied) {
        if (strcmp(ctx->modem.network_mode, ctx->desired_network_mode) != 0) {
            uint32_t allowed = 0, preferred = 0;
            if (map_mode_to_mm(ctx->desired_network_mode, &allowed, &preferred)) {
                sd_bus_error merr = SD_BUS_ERROR_NULL;
                int mr = sd_bus_call_method(ctx->bus, MM_BUS_NAME, ctx->modem.modem_path,
                                            MM_MODEM_IFACE, "SetCurrentModes", &merr, NULL,
                                            "(uu)", allowed, preferred);
                if (mr < 0) {
                    fprintf(stderr, "matisse-dmail-modem: auto-apply network mode %s failed (state=%d): %s\n",
                            ctx->desired_network_mode, mm_state,
                            merr.message ? merr.message : strerror(-mr));
                } else {
                    fprintf(stderr, "matisse-dmail-modem: auto-applied network mode -> %s (allowed=%u preferred=%u, state=%d)\n",
                            ctx->desired_network_mode, allowed, preferred, mm_state);
                }
                sd_bus_error_free(&merr);
            }
        }
        ctx->netmode_applied = true;
    }

    if (modem_changed) {
        static const char *const modem_props[] = {
            "State", "Technology", "Signal", "Operator", "Roaming",
            "PinRetries", "SimSlot", "Number", "Attached", "LastReject",
            "Ims", "RadioPowered", "NetworkMode", NULL
        };
        sd_bus_emit_properties_changed_strv(ctx->bus, ctx->obj_path,
                                            DMAIL_MODEM_IFACE, (char **)modem_props);
    }
    if (data_changed) {
        static const char *const data_props[] = {
            "Enabled", "State", "Interface", "Apn", "Address",
            "Dns", "Mtu", "Since", "RetryAt", "Drops", "LastFailure", NULL
        };
        sd_bus_emit_properties_changed_strv(ctx->bus, ctx->obj_path,
                                            DMAIL_DATA_IFACE, (char **)data_props);
    }
}

static bool is_screen_off(void) {
    char buf[32] = {0};
    FILE *fp = fopen(DRM_DSI_ENABLED_PATH, "r");
    if (!fp)
        return false;
    bool off = (fgets(buf, sizeof(buf), fp) != NULL) &&
               (strncmp(buf, "disabled", 8) == 0);
    fclose(fp);
    return off;
}

static int on_poll_timer(sd_event_source *s, uint64_t usec, void *userdata) {
    struct matisse_modem_ctx *ctx = userdata;
    uint64_t interval;
    (void)usec;
    refresh_all(ctx);
    interval = is_screen_off() ? POLL_INTERVAL_SLEEP_USEC : POLL_INTERVAL_USEC;
    sd_event_source_set_time(s, mono_usec() + interval);
    sd_event_source_set_enabled(s, SD_EVENT_ONESHOT);
    return 0;
}

void matisse_dmail_modem_wake_refresh(struct matisse_modem_ctx *ctx) {
    if (!ctx)
        return;
    refresh_all(ctx);
    if (ctx->poll_timer) {
        sd_event_source_set_time(ctx->poll_timer, mono_usec() + POLL_INTERVAL_USEC);
        sd_event_source_set_enabled(ctx->poll_timer, SD_EVENT_ONESHOT);
    }
}

/* ---- org.dmail.Modem1 属性 ---- */
static int m_get_state(sd_bus *b, const char *p, const char *i, const char *pr,
                       sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "s", ((struct matisse_modem_ctx *)ud)->modem.state);
}
static int m_get_tech(sd_bus *b, const char *p, const char *i, const char *pr,
                      sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "s", ((struct matisse_modem_ctx *)ud)->modem.technology);
}
static int m_get_signal(sd_bus *b, const char *p, const char *i, const char *pr,
                        sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "y", ((struct matisse_modem_ctx *)ud)->modem.signal);
}
static int m_get_operator(sd_bus *b, const char *p, const char *i, const char *pr,
                          sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "s", ((struct matisse_modem_ctx *)ud)->modem.operator_name);
}
static int m_get_roaming(sd_bus *b, const char *p, const char *i, const char *pr,
                         sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "b", (int)((struct matisse_modem_ctx *)ud)->modem.roaming);
}
static int m_get_pin_retries(sd_bus *b, const char *p, const char *i, const char *pr,
                             sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "u", ((struct matisse_modem_ctx *)ud)->modem.pin_retries);
}
static int m_get_sim_slot(sd_bus *b, const char *p, const char *i, const char *pr,
                          sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "y", ((struct matisse_modem_ctx *)ud)->modem.sim_slot);
}
static int m_get_number(sd_bus *b, const char *p, const char *i, const char *pr,
                        sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "s", ((struct matisse_modem_ctx *)ud)->modem.number);
}
static int m_get_attached(sd_bus *b, const char *p, const char *i, const char *pr,
                          sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "b", (int)((struct matisse_modem_ctx *)ud)->modem.attached);
}
static int m_get_last_reject(sd_bus *b, const char *p, const char *i, const char *pr,
                             sd_bus_message *reply, void *ud, sd_bus_error *e) {
    struct matisse_modem_ctx *ctx = ud;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "(sx)", ctx->modem.last_reject_msg,
                                 ctx->modem.last_reject_ts);
}
static int m_get_ims(sd_bus *b, const char *p, const char *i, const char *pr,
                     sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "s", ((struct matisse_modem_ctx *)ud)->modem.ims);
}
static int m_get_radio_powered(sd_bus *b, const char *p, const char *i, const char *pr,
                               sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "b", (int)((struct matisse_modem_ctx *)ud)->modem.radio_powered);
}

static int m_get_network_mode(sd_bus *b, const char *p, const char *i, const char *pr,
                              sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "s", ((struct matisse_modem_ctx *)ud)->modem.network_mode);
}

static int m_set_network_mode(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_modem_ctx *ctx = ud;
    const char *mode = NULL;
    int r = sd_bus_message_read_basic(m, 's', &mode);
    if (r < 0 || !mode)
        return sd_bus_error_setf(err, SD_BUS_ERROR_INVALID_ARGS, "invalid network mode");

    if (!ctx->modem.modem_path[0])
        return sd_bus_error_setf(err, SD_BUS_ERROR_FAILED, "modem not available");

    uint32_t allowed = 0, preferred = 0;
    if (!map_mode_to_mm(mode, &allowed, &preferred)) {
        return sd_bus_error_setf(err, SD_BUS_ERROR_INVALID_ARGS,
                                 "unsupported mode '%s' (expect 5g-auto|5g-only|4g-only|4g-auto)", mode);
    }

    sd_bus_error call_err = SD_BUS_ERROR_NULL;
    r = sd_bus_call_method(ctx->bus, MM_BUS_NAME, ctx->modem.modem_path,
                           MM_MODEM_IFACE, "SetCurrentModes", &call_err, NULL,
                           "(uu)", allowed, preferred);
    if (r < 0) {
        int ret = sd_bus_error_setf(err, SD_BUS_ERROR_FAILED,
                                    "SetCurrentModes(%u,%u) failed: %s",
                                    allowed, preferred,
                                    call_err.message ? call_err.message : strerror(-r));
        sd_bus_error_free(&call_err);
        return ret;
    }
    sd_bus_error_free(&call_err);
    save_network_mode(mode);
    copy_str(ctx->desired_network_mode, sizeof(ctx->desired_network_mode), mode);
    ctx->desired_netmode_loaded = true;
    ctx->netmode_applied = true;
    fprintf(stderr, "matisse-dmail-modem: switched network mode -> %s (allowed=%u preferred=%u)\n",
            mode, allowed, preferred);
    refresh_all(ctx);
    return sd_bus_reply_method_return(m, "");
}

/* ---- org.dmail.Modem1 方法 ---- */
static int m_unlock_pin(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_modem_ctx *ctx = ud;
    const char *pin = NULL;
    int r = sd_bus_message_read(m, "s", &pin);
    if (r < 0 || !pin || !pin[0])
        return sd_bus_error_set(err, "org.dmail.Error.InvalidArgs", "PIN is empty");
    if (!ctx->modem.sim_path[0] || strcmp(ctx->modem.sim_path, "/") == 0)
        return sd_bus_error_set(err, "org.dmail.Error.Failed", "no SIM present");

    sd_bus_error call_err = SD_BUS_ERROR_NULL;
    r = sd_bus_call_method(ctx->bus, MM_BUS_NAME, ctx->modem.sim_path,
                           MM_SIM_IFACE, "SendPin", &call_err, NULL, "s", pin);
    if (r < 0) {
        const char *msg = call_err.message ? call_err.message : strerror(-r);
        int is_wrong = call_err.name && strstr(call_err.name, "IncorrectPassword");
        sd_bus_error_set(err, is_wrong ? "org.dmail.Error.WrongPin" : "org.dmail.Error.Failed", msg);
        sd_bus_error_free(&call_err);
        refresh_all(ctx);
        return -EINVAL;
    }
    sd_bus_error_free(&call_err);
    refresh_all(ctx);
    return sd_bus_reply_method_return(m, "");
}

static int m_set_sim_slot(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_modem_ctx *ctx = ud;
    uint8_t slot = 0;
    int r = sd_bus_message_read(m, "y", &slot);
    if (r < 0 || (slot != 1 && slot != 2))
        return sd_bus_error_set(err, "org.dmail.Error.InvalidArgs", "SIM slot must be 1 or 2");
    if (!ctx->modem.modem_path[0])
        return sd_bus_error_set(err, "org.dmail.Error.Failed", "no modem found");

    sd_bus_error call_err = SD_BUS_ERROR_NULL;
    r = sd_bus_call_method(ctx->bus, MM_BUS_NAME, ctx->modem.modem_path,
                           MM_MODEM_IFACE, "SetPrimarySimSlot", &call_err, NULL, "u", (uint32_t)slot);
    if (r < 0) {
        sd_bus_error_set(err, "org.dmail.Error.Failed",
                         call_err.message ? call_err.message : strerror(-r));
        sd_bus_error_free(&call_err);
        return -EINVAL;
    }
    sd_bus_error_free(&call_err);
    refresh_all(ctx);
    return sd_bus_reply_method_return(m, "");
}

static int m_restart_radio(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_modem_ctx *ctx = ud;
    if (!ctx->modem.modem_path[0])
        return sd_bus_error_set(err, "org.dmail.Error.Failed", "no modem found");

    sd_bus_error call_err = SD_BUS_ERROR_NULL;
    sd_bus_call_method(ctx->bus, MM_BUS_NAME, ctx->modem.modem_path,
                       MM_MODEM_IFACE, "Enable", &call_err, NULL, "b", 0);
    sd_bus_error_free(&call_err);

    int r = sd_bus_call_method(ctx->bus, MM_BUS_NAME, ctx->modem.modem_path,
                               MM_MODEM_IFACE, "Enable", &call_err, NULL, "b", 1);
    if (r < 0) {
        sd_bus_error_set(err, "org.dmail.Error.Failed",
                         call_err.message ? call_err.message : strerror(-r));
        sd_bus_error_free(&call_err);
        refresh_all(ctx);
        return -EINVAL;
    }
    sd_bus_error_free(&call_err);
    refresh_all(ctx);
    return sd_bus_reply_method_return(m, "");
}

static int m_restart(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_modem_ctx *ctx = ud;
    sd_bus_error call_err = SD_BUS_ERROR_NULL;
    (void)err;
    sd_bus_call_method(ctx->bus, MM_BUS_NAME, MM_ROOT_PATH,
                       MM_BUS_NAME, "ScanDevices", &call_err, NULL, "");
    sd_bus_error_free(&call_err);
    refresh_all(ctx);
    return sd_bus_reply_method_return(m, "");
}

/* ---- org.dmail.Data1 属性 ---- */
static int d_get_enabled(sd_bus *b, const char *p, const char *i, const char *pr,
                         sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "b", (int)((struct matisse_modem_ctx *)ud)->data.enabled);
}
static int d_get_state(sd_bus *b, const char *p, const char *i, const char *pr,
                       sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "s", ((struct matisse_modem_ctx *)ud)->data.state);
}
static int d_get_iface(sd_bus *b, const char *p, const char *i, const char *pr,
                       sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "s", ((struct matisse_modem_ctx *)ud)->data.iface);
}
static int d_get_apn(sd_bus *b, const char *p, const char *i, const char *pr,
                     sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "s", ((struct matisse_modem_ctx *)ud)->data.apn);
}
static int d_get_addr(sd_bus *b, const char *p, const char *i, const char *pr,
                      sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "s", ((struct matisse_modem_ctx *)ud)->data.address);
}
static int d_get_dns(sd_bus *b, const char *p, const char *i, const char *pr,
                     sd_bus_message *reply, void *ud, sd_bus_error *e) {
    struct matisse_modem_ctx *ctx = ud;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    int r = sd_bus_message_open_container(reply, 'a', "s");
    if (r < 0)
        return r;
    for (size_t k = 0; k < ctx->data.dns_count; k++) {
        r = sd_bus_message_append_basic(reply, 's', ctx->data.dns[k]);
        if (r < 0)
            return r;
    }
    return sd_bus_message_close_container(reply);
}
static int d_get_mtu(sd_bus *b, const char *p, const char *i, const char *pr,
                     sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "u", ((struct matisse_modem_ctx *)ud)->data.mtu);
}
static int d_get_since(sd_bus *b, const char *p, const char *i, const char *pr,
                       sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "x", ((struct matisse_modem_ctx *)ud)->data.since);
}
static int d_get_retry_at(sd_bus *b, const char *p, const char *i, const char *pr,
                          sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "x", ((struct matisse_modem_ctx *)ud)->data.retry_at);
}
static int d_get_drops(sd_bus *b, const char *p, const char *i, const char *pr,
                       sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "u", ((struct matisse_modem_ctx *)ud)->data.drops);
}
static int d_get_last_fail(sd_bus *b, const char *p, const char *i, const char *pr,
                           sd_bus_message *reply, void *ud, sd_bus_error *e) {
    struct matisse_modem_ctx *ctx = ud;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "(sx)", ctx->data.last_fail_msg,
                                 ctx->data.last_fail_ts);
}

/* ---- org.dmail.Data1 方法 ---- */
static int d_set_enabled(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_modem_ctx *ctx = ud;
    int on = 0;
    int r = sd_bus_message_read(m, "b", &on);
    if (r < 0)
        return r;
    (void)err;

    bool enable = (on != 0);
    ctx->desired_data_enabled = enable;
    ctx->data_pref_loaded = true;
    save_data_enabled(enable);

    sd_bus_error call_err = SD_BUS_ERROR_NULL;
    if (!enable) {
        /* 仅断开移动数据连接，严禁关闭 WwanEnabled 以保持基带常驻注册 */
        if (ctx->data.gsm_conn_uuid[0])
            set_gsm_autoconnect(ctx->data.gsm_conn_uuid, false);
        if (ctx->data.active_gsm_path[0]) {
            sd_bus_call_method(ctx->bus, NM_BUS_NAME, NM_ROOT_PATH, NM_BUS_NAME,
                               "DeactivateConnection", &call_err, NULL, "o",
                               ctx->data.active_gsm_path);
            sd_bus_error_free(&call_err);
        }
        if (ctx->modem.modem_path[0]) {
            sd_bus_call_method(ctx->bus, MM_BUS_NAME, ctx->modem.modem_path,
                               MM_SIMPLE_IFACE, "Disconnect", &call_err, NULL, "o", "/");
            sd_bus_error_free(&call_err);
        }
        ctx->data.enabled = false;
        copy_str(ctx->data.state, sizeof(ctx->data.state), "off");
    } else {
        /* 开启移动数据：确保射频在线，恢复 autoconnect 并激活 GSM 连接 */
        sd_bus_set_property(ctx->bus, NM_BUS_NAME, NM_ROOT_PATH, NM_BUS_NAME,
                            "WwanEnabled", &call_err, "b", 1);
        sd_bus_error_free(&call_err);
        if (ctx->modem.modem_path[0] && strcmp(ctx->modem.state, "off") == 0) {
            sd_bus_call_method(ctx->bus, MM_BUS_NAME, ctx->modem.modem_path,
                               MM_MODEM_IFACE, "Enable", &call_err, NULL, "b", 1);
            sd_bus_error_free(&call_err);
        }
        if (ctx->data.gsm_conn_uuid[0])
            set_gsm_autoconnect(ctx->data.gsm_conn_uuid, true);
        if (ctx->data.gsm_conn_path[0] && !ctx->data.active_gsm_path[0]) {
            sd_bus_call_method(ctx->bus, NM_BUS_NAME, NM_ROOT_PATH, NM_BUS_NAME,
                               "ActivateConnection", &call_err, NULL, "ooo",
                               ctx->data.gsm_conn_path, "/", "/");
            sd_bus_error_free(&call_err);
        }
        ctx->data.enabled = true;
    }

    refresh_all(ctx);
    return sd_bus_reply_method_return(m, "");
}

static int d_reconnect(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_modem_ctx *ctx = ud;
    sd_bus_error call_err = SD_BUS_ERROR_NULL;
    if (ctx->data.active_gsm_path[0]) {
        sd_bus_call_method(ctx->bus, NM_BUS_NAME, NM_ROOT_PATH, NM_BUS_NAME,
                           "DeactivateConnection", &call_err, NULL, "o",
                           ctx->data.active_gsm_path);
        sd_bus_error_free(&call_err);
    }
    if (ctx->data.gsm_conn_path[0] && strcmp(ctx->modem.state, "registered") == 0) {
        int r = sd_bus_call_method(ctx->bus, NM_BUS_NAME, NM_ROOT_PATH, NM_BUS_NAME,
                                   "ActivateConnection", &call_err, NULL, "ooo",
                                   ctx->data.gsm_conn_path, "/", "/");
        if (r < 0) {
            sd_bus_error_set(err, "org.dmail.Error.Failed",
                             call_err.message ? call_err.message : strerror(-r));
            sd_bus_error_free(&call_err);
            refresh_all(ctx);
            return -EINVAL;
        }
        sd_bus_error_free(&call_err);
    }
    refresh_all(ctx);
    return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable g_modem_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("State", "s", m_get_state, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Technology", "s", m_get_tech, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Signal", "y", m_get_signal, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Operator", "s", m_get_operator, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Roaming", "b", m_get_roaming, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("PinRetries", "u", m_get_pin_retries, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("SimSlot", "y", m_get_sim_slot, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Number", "s", m_get_number, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Attached", "b", m_get_attached, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("LastReject", "(sx)", m_get_last_reject, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Ims", "s", m_get_ims, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("RadioPowered", "b", m_get_radio_powered, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("NetworkMode", "s", m_get_network_mode, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_METHOD("UnlockPin", "s", "", m_unlock_pin, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SetSimSlot", "y", "", m_set_sim_slot, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RestartRadio", "", "", m_restart_radio, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Restart", "", "", m_restart, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SetNetworkMode", "s", "", m_set_network_mode, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

static const sd_bus_vtable g_data_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Enabled", "b", d_get_enabled, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("State", "s", d_get_state, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Interface", "s", d_get_iface, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Apn", "s", d_get_apn, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Address", "s", d_get_addr, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Dns", "as", d_get_dns, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Mtu", "u", d_get_mtu, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Since", "x", d_get_since, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("RetryAt", "x", d_get_retry_at, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Drops", "u", d_get_drops, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("LastFailure", "(sx)", d_get_last_fail, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_METHOD("SetEnabled", "b", "", d_set_enabled, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Reconnect", "", "", d_reconnect, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

int matisse_dmail_modem_init(sd_bus *bus, sd_event *event,
                             const char *obj_path,
                             struct matisse_modem_ctx **out) {
    struct matisse_modem_ctx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return -ENOMEM;

    ctx->bus = bus;
    ctx->event = event;
    copy_str(ctx->obj_path, sizeof(ctx->obj_path), obj_path);
    copy_str(ctx->modem.state, sizeof(ctx->modem.state), "starting");
    copy_str(ctx->modem.technology, sizeof(ctx->modem.technology), "none");
    ctx->modem.sim_slot = 1;
    copy_str(ctx->data.state, sizeof(ctx->data.state), "off");

    int r = sd_bus_add_object_vtable(bus, &ctx->modem_slot, obj_path,
                                     DMAIL_MODEM_IFACE, g_modem_vtable, ctx);
    if (r < 0)
        goto fail;

    r = sd_bus_add_object_vtable(bus, &ctx->data_slot, obj_path,
                                 DMAIL_DATA_IFACE, g_data_vtable, ctx);
    if (r < 0)
        goto fail;

    refresh_all(ctx);

    r = sd_event_add_time(event, &ctx->poll_timer, CLOCK_MONOTONIC,
                          mono_usec() + POLL_INTERVAL_USEC, 250000ULL,
                          on_poll_timer, ctx);
    if (r < 0)
        goto fail;

    fprintf(stderr, "matisse-dmail-modem: serving %s & %s on %s (state=%s slot=%u data=%s)\n",
            DMAIL_MODEM_IFACE, DMAIL_DATA_IFACE, obj_path,
            ctx->modem.state, ctx->modem.sim_slot, ctx->data.state);
    *out = ctx;
    return 0;

fail:
    matisse_dmail_modem_destroy(ctx);
    return r;
}

void matisse_dmail_modem_destroy(struct matisse_modem_ctx *ctx) {
    if (!ctx)
        return;
    sd_event_source_unref(ctx->poll_timer);
    sd_bus_slot_unref(ctx->modem_slot);
    sd_bus_slot_unref(ctx->data_slot);
    free(ctx);
}
