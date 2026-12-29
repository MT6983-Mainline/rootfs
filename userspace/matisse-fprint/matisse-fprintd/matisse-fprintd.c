// SPDX-License-Identifier: GPL-2.0-only
/*
 * matisse-fprintd: 面向 Redmi K50 Pro (matisse / MT6983) 的轻量原生
 * net.reactivated.Fprint D-Bus 守护进程。
 *
 * 直接基于 libsystemd (sd-bus) + pthread 实现标准 fprintd 协议，
 * 通过 Unix Socket (/run/fpc1540ta.sock) 与 FPC1540/1542 用户态 Trustlet
 * 宿主 (ta_host) 交互，完整支持 Denial 设置录入、Denial 锁屏解锁与
 * Droidloom 指纹认证。
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>
#include <unistd.h>

#define FPRINT_SERVICE      "net.reactivated.Fprint"
#define FPRINT_MANAGER_PATH "/net/reactivated/Fprint/Manager"
#define FPRINT_MANAGER_IF   "net.reactivated.Fprint.Manager"
#define FPRINT_DEVICE_PATH  "/net/reactivated/Fprint/Device/0"
#define FPRINT_DEVICE_IF    "net.reactivated.Fprint.Device"

#define ERR_CLAIM_DEVICE    "net.reactivated.Fprint.Error.ClaimDevice"
#define ERR_ALREADY_IN_USE  "net.reactivated.Fprint.Error.AlreadyInUse"
#define ERR_INTERNAL        "net.reactivated.Fprint.Error.Internal"
#define ERR_PERMISSION      "net.reactivated.Fprint.Error.PermissionDenied"
#define ERR_NO_ENROLLED     "net.reactivated.Fprint.Error.NoEnrolledPrints"
#define ERR_NO_ACTION       "net.reactivated.Fprint.Error.NoActionInProgress"
#define ERR_INVALID_FINGER  "net.reactivated.Fprint.Error.InvalidFingername"

#define TA_SOCK_PATH        "/run/fpc1540ta.sock"
#define STORAGE_DIR         "/var/lib/fpc1540ta"
#define INDEX_PATH          "/var/lib/fpc1540ta/fprintd-index.tsv"
#define NUM_ENROLL_STAGES   20
#define MAX_PRINTS          64
#define MAX_EVENTS          32

typedef struct {
    char user[64];
    char finger[64];
    uint32_t gid;
} print_entry_t;

typedef enum {
    OP_NONE = 0,
    OP_ENROLL,
    OP_VERIFY,
} op_kind_t;

typedef enum {
    EVT_ENROLL_STATUS = 1,
    EVT_VERIFY_STATUS,
    EVT_PROPS_CHANGED,
    EVT_OP_DONE,
} evt_kind_t;

typedef struct {
    evt_kind_t kind;
    char result[64];
    bool done;
    bool finger_needed;
    bool finger_present;
} bus_evt_t;

static struct {
    sd_bus *bus;
    sd_event *event;
    int evt_fd;
    volatile sig_atomic_t quit;

    /* 仅主线程访问的 claim 状态 */
    bool claimed;
    char claim_owner[128];
    char claim_user[64];

    /* 当前指纹设备属性 */
    bool finger_present;
    bool finger_needed;

    /* 线程同步与异步操作状态 */
    pthread_mutex_t mu;
    bool worker_active;
    pthread_t worker;
    op_kind_t op_kind;
    char op_user[64];
    char op_finger[64];
    uint32_t op_gids[MAX_PRINTS];
    int op_ngids;
    volatile int cancel_flag;
    int active_ta_fd;

    /* 索引保护 */
    print_entry_t prints[MAX_PRINTS];
    int nprints;

    /* worker -> 主线程事件队列 */
    bus_evt_t evts[MAX_EVENTS];
    int evt_head;
    int evt_tail;
    int evt_count;
} g;

static const char *VALID_FINGERS[] = {
    "left-thumb", "left-index-finger", "left-middle-finger",
    "left-ring-finger", "left-little-finger",
    "right-thumb", "right-index-finger", "right-middle-finger",
    "right-ring-finger", "right-little-finger",
    NULL
};

static bool is_valid_finger(const char *f) {
    if (!f || !*f) return false;
    for (int i = 0; VALID_FINGERS[i]; i++) {
        if (strcmp(f, VALID_FINGERS[i]) == 0)
            return true;
    }
    return false;
}

static void push_evt(evt_kind_t kind, const char *result, bool done,
                     bool finger_needed, bool finger_present) {
    pthread_mutex_lock(&g.mu);
    if (g.evt_count < MAX_EVENTS) {
        bus_evt_t *e = &g.evts[g.evt_tail];
        e->kind = kind;
        memset(e->result, 0, sizeof(e->result));
        if (result)
            strncpy(e->result, result, sizeof(e->result) - 1);
        e->done = done;
        e->finger_needed = finger_needed;
        e->finger_present = finger_present;
        g.evt_tail = (g.evt_tail + 1) % MAX_EVENTS;
        g.evt_count++;
    }
    pthread_mutex_unlock(&g.mu);
    uint64_t one = 1;
    ssize_t _w = write(g.evt_fd, &one, sizeof(one));
    (void)_w;
}

/* ---------- 持久化索引读写（调用方持锁或启动阶段调用） ---------- */

static void ensure_storage_dir(void) {
    mkdir(STORAGE_DIR, 0700);
}

static void load_index_locked(void) {
    g.nprints = 0;
    FILE *f = fopen(INDEX_PATH, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f) && g.nprints < MAX_PRINTS) {
        char u[64] = {0}, fn[64] = {0};
        unsigned gid = 0;
        if (sscanf(line, "%63[^\t]\t%63[^\t]\t%u", u, fn, &gid) == 3 && gid > 0) {
            char setpath[256];
            snprintf(setpath, sizeof(setpath), "%s/set-%u.bin", STORAGE_DIR, gid);
            if (access(setpath, F_OK) == 0) {
                print_entry_t *pe = &g.prints[g.nprints++];
                strncpy(pe->user, u, sizeof(pe->user) - 1);
                strncpy(pe->finger, fn, sizeof(pe->finger) - 1);
                pe->gid = gid;
            }
        }
    }
    fclose(f);
}

static int save_index_locked(void) {
    ensure_storage_dir();
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp", INDEX_PATH);
    FILE *f = fopen(tmp, "w");
    if (!f) return -errno;
    fchmod(fileno(f), 0600);
    for (int i = 0; i < g.nprints; i++) {
        fprintf(f, "%s\t%s\t%u\n", g.prints[i].user, g.prints[i].finger, g.prints[i].gid);
    }
    fflush(f);
    fsync(fileno(f));
    fclose(f);
    if (rename(tmp, INDEX_PATH) < 0)
        return -errno;
    return 0;
}

static uint32_t next_gid_locked(void) {
    uint32_t max_g = 0;
    for (int i = 0; i < g.nprints; i++) {
        if (g.prints[i].gid > max_g)
            max_g = g.prints[i].gid;
    }
    /* 同时避开磁盘上遗留的 set-*.bin */
    for (uint32_t cand = max_g + 1; cand < 10000; cand++) {
        char path[256];
        snprintf(path, sizeof(path), "%s/set-%u.bin", STORAGE_DIR, cand);
        if (access(path, F_OK) != 0)
            return cand;
    }
    return max_g + 1;
}

/* ---------- ta_host Unix Socket 通信 ---------- */

static int ta_connect(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -errno;
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, TA_SOCK_PATH, sizeof(sa.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        int e = -errno;
        close(fd);
        return e;
    }
    return fd;
}

static int ta_send_line(int fd, const char *line) {
    size_t len = strlen(line);
    char buf[512];
    if (len + 2 > sizeof(buf)) return -EINVAL;
    memcpy(buf, line, len);
    buf[len] = '\n';
    size_t off = 0, total = len + 1;
    while (off < total) {
        ssize_t n = write(fd, buf + off, total - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        off += (size_t)n;
    }
    return 0;
}

static int ta_read_line(int fd, char *out, size_t out_sz, int timeout_ms) {
    size_t pos = 0;
    while (pos + 1 < out_sz) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0)
            return pr == 0 ? -ETIMEDOUT : (errno == EINTR ? 0 : -errno);
        char ch;
        ssize_t n = read(fd, &ch, 1);
        if (n <= 0)
            return n == 0 ? -ECONNRESET : -errno;
        if (ch == '\n') {
            out[pos] = '\0';
            return (int)pos;
        }
        if (ch != '\r')
            out[pos++] = ch;
    }
    out[pos] = '\0';
    return (int)pos;
}

static int ta_cmd(int fd, const char *cmd, char *reply, size_t rsz, int timeout_ms) {
    if (reply && rsz > 0) reply[0] = '\0';
    int r = ta_send_line(fd, cmd);
    if (r < 0) return r;
    for (;;) {
        r = ta_read_line(fd, reply, rsz, timeout_ms);
        if (r == 0) continue;
        return r;
    }
}

static void ta_delete_gid(uint32_t gid) {
    char path[256];
    snprintf(path, sizeof(path), "%s/set-%u.bin", STORAGE_DIR, gid);
    int fd = ta_connect();
    if (fd >= 0) {
        char buf[256];
        if (ta_cmd(fd, "open", buf, sizeof(buf), 15000) >= 0) {
            char cmd[320];
            snprintf(cmd, sizeof(cmd), "use_set %u %s", gid, path);
            if (ta_cmd(fd, cmd, buf, sizeof(buf), 15000) >= 0 &&
                ta_send_line(fd, "get_ids") == 0) {
                uint32_t ids[16];
                int nid = 0;
                while (ta_read_line(fd, buf, sizeof(buf), 5000) >= 0) {
                    if (strcmp(buf, "end") == 0) break;
                    unsigned id = 0;
                    if (sscanf(buf, "id %u", &id) == 1 && nid < 16)
                        ids[nid++] = id;
                }
                for (int i = 0; i < nid; i++) {
                    snprintf(cmd, sizeof(cmd), "delete %u", ids[i]);
                    ta_cmd(fd, cmd, buf, sizeof(buf), 5000);
                }
            }
        }
        ta_send_line(fd, "quit");
        close(fd);
    }
    unlink(path);
}

/* ---------- 后台指纹操作线程 ---------- */

static void *worker_thread(void *arg) {
    (void)arg;
    op_kind_t op;
    char user[64], finger[64];
    uint32_t gids[MAX_PRINTS];
    int ngids = 0;

    pthread_mutex_lock(&g.mu);
    op = g.op_kind;
    strncpy(user, g.op_user, sizeof(user) - 1);
    user[sizeof(user) - 1] = '\0';
    strncpy(finger, g.op_finger, sizeof(finger) - 1);
    finger[sizeof(finger) - 1] = '\0';
    ngids = g.op_ngids;
    memcpy(gids, g.op_gids, sizeof(gids));
    g.cancel_flag = 0;
    pthread_mutex_unlock(&g.mu);

    int fd = ta_connect();
    if (fd < 0) {
        fprintf(stderr, "[matisse-fprintd] 连接 %s 失败: %s\n", TA_SOCK_PATH, strerror(-fd));
        if (op == OP_ENROLL)
            push_evt(EVT_ENROLL_STATUS, "enroll-unknown-error", true, false, false);
        else
            push_evt(EVT_VERIFY_STATUS, "verify-unknown-error", true, false, false);
        goto done;
    }

    pthread_mutex_lock(&g.mu);
    g.active_ta_fd = fd;
    bool cancelled = g.cancel_flag != 0;
    pthread_mutex_unlock(&g.mu);

    if (cancelled) {
        close(fd);
        goto done;
    }

    char line[512];
    if (op != OP_ENROLL) {
        if (ta_cmd(fd, "open", line, sizeof(line), 20000) < 0 ||
            strstr(line, "sensor=0") == NULL) {
            fprintf(stderr, "[matisse-fprintd] ta open 失败: %s\n", line);
            push_evt(EVT_VERIFY_STATUS, "verify-unknown-error", true, false, false);
            close(fd);
            goto done;
        }
    }

    if (op == OP_ENROLL) {
        pthread_mutex_lock(&g.mu);
        uint32_t gid = next_gid_locked();
        pthread_mutex_unlock(&g.mu);

        char cmd[320], setpath[256];
        snprintf(setpath, sizeof(setpath), "%s/set-%u.bin", STORAGE_DIR, gid);
        snprintf(cmd, sizeof(cmd), "new_set %u", gid);
        if (ta_cmd(fd, cmd, line, sizeof(line), 20000) < 0 || strncmp(line, "ret=0", 5) != 0) {
            fprintf(stderr, "[matisse-fprintd] new_set 失败: %s\n", line);
            push_evt(EVT_ENROLL_STATUS, "enroll-unknown-error", true, false, false);
            close(fd);
            goto done;
        }
        if (ta_send_line(fd, "enroll_run") < 0) {
            push_evt(EVT_ENROLL_STATUS, "enroll-unknown-error", true, false, false);
            close(fd);
            goto done;
        }

        long status = -1;
        int got_result = 0;
        int emitted = 0;
        while (!g.cancel_flag) {
            int r = ta_read_line(fd, line, sizeof(line), 180000);
            if (r < 0) break;
            if (r == 0) continue;
            int st = 0;
            unsigned pct = 0, rem = 0, rst = 0;
            long rcode = 0;
            if (sscanf(line, "stage %d %u %u", &st, &pct, &rem) >= 1) {
                if (emitted < NUM_ENROLL_STAGES - 1) {
                    emitted++;
                    push_evt(EVT_ENROLL_STATUS, "enroll-stage-passed", false, true, true);
                } else {
                    push_evt(EVT_ENROLL_STATUS, "enroll-retry-scan", false, true, true);
                }
            } else if (sscanf(line, "retry %ld %u", &rcode, &rst) == 2) {
                push_evt(EVT_ENROLL_STATUS, "enroll-retry-scan", false, true, true);
            } else if (strcmp(line, "lift") == 0) {
                push_evt(EVT_PROPS_CHANGED, NULL, false, true, false);
            } else if (sscanf(line, "result %ld", &status) == 1) {
                got_result = 1;
                break;
            }
        }

        if (g.cancel_flag) {
            close(fd);
            goto done;
        }

        if (got_result && status == 0) {
            snprintf(cmd, sizeof(cmd), "save_set %s", setpath);
            ta_cmd(fd, cmd, line, sizeof(line), 20000);
            close(fd);

            pthread_mutex_lock(&g.mu);
            /* 若该用户已存在同名手指则先覆盖记录并删除旧文件 */
            for (int i = 0; i < g.nprints; i++) {
                if (strcmp(g.prints[i].user, user) == 0 &&
                    strcmp(g.prints[i].finger, finger) == 0) {
                    char oldp[256];
                    snprintf(oldp, sizeof(oldp), "%s/set-%u.bin", STORAGE_DIR, g.prints[i].gid);
                    unlink(oldp);
                    g.prints[i].gid = gid;
                    gid = 0;
                    break;
                }
            }
            if (gid != 0 && g.nprints < MAX_PRINTS) {
                print_entry_t *pe = &g.prints[g.nprints++];
                strncpy(pe->user, user, sizeof(pe->user) - 1);
                strncpy(pe->finger, finger, sizeof(pe->finger) - 1);
                pe->gid = gid;
            }
            save_index_locked();
            pthread_mutex_unlock(&g.mu);

            push_evt(EVT_ENROLL_STATUS, "enroll-completed", true, false, false);
        } else {
            unlink(setpath);
            close(fd);
            push_evt(EVT_ENROLL_STATUS, "enroll-failed", true, false, false);
        }
    } else if (op == OP_VERIFY) {
        char cmd[512];
        if (ngids == 1) {
            char setpath[256];
            snprintf(setpath, sizeof(setpath), "%s/set-%u.bin", STORAGE_DIR, gids[0]);
            snprintf(cmd, sizeof(cmd), "use_set %u %s", gids[0], setpath);
            if (ta_cmd(fd, cmd, line, sizeof(line), 20000) < 0 ||
                ta_send_line(fd, "identify_run") < 0) {
                push_evt(EVT_VERIFY_STATUS, "verify-unknown-error", true, false, false);
                close(fd);
                goto done;
            }
        } else {
            int pos = snprintf(cmd, sizeof(cmd), "identify_sets %s", STORAGE_DIR);
            for (int i = 0; i < ngids && pos + 16 < (int)sizeof(cmd); i++) {
                pos += snprintf(cmd + pos, sizeof(cmd) - pos, " %u", gids[i]);
            }
            if (ta_send_line(fd, cmd) < 0) {
                push_evt(EVT_VERIFY_STATUS, "verify-unknown-error", true, false, false);
                close(fd);
                goto done;
            }
        }

        long status = -1;
        unsigned matched = 0, id_or_gid = 0, score = 0;
        int got_result = 0;
        while (!g.cancel_flag) {
            int r = ta_read_line(fd, line, sizeof(line), 120000);
            if (r < 0) break;
            if (r == 0) continue;
            if (sscanf(line, "result %ld %u %u %u", &status, &matched, &id_or_gid, &score) == 4) {
                got_result = 1;
                break;
            }
        }
        close(fd);

        if (g.cancel_flag)
            goto done;

        if (!got_result) {
            push_evt(EVT_VERIFY_STATUS, "verify-unknown-error", true, false, false);
        } else if (matched) {
            fprintf(stderr, "[matisse-fprintd] verify MATCH user=%s id/gid=%u score=%u\n",
                    user, id_or_gid, score);
            push_evt(EVT_VERIFY_STATUS, "verify-match", true, false, false);
        } else {
            fprintf(stderr, "[matisse-fprintd] verify NO-MATCH user=%s status=%ld\n",
                    user, status);
            push_evt(EVT_VERIFY_STATUS, "verify-no-match", true, false, false);
        }
    }

done:
    pthread_mutex_lock(&g.mu);
    g.active_ta_fd = -1;
    g.op_kind = OP_NONE;
    pthread_mutex_unlock(&g.mu);
    push_evt(EVT_OP_DONE, NULL, true, false, false);
    return NULL;
}

static void cancel_and_join_worker(void) {
    pthread_t th;
    bool need_join = false;

    pthread_mutex_lock(&g.mu);
    if (g.worker_active) {
        g.cancel_flag = 1;
        if (g.active_ta_fd >= 0)
            shutdown(g.active_ta_fd, SHUT_RDWR);
        th = g.worker;
        need_join = true;
    }
    pthread_mutex_unlock(&g.mu);

    if (need_join) {
        pthread_join(th, NULL);
        pthread_mutex_lock(&g.mu);
        g.worker_active = false;
        g.op_kind = OP_NONE;
        pthread_mutex_unlock(&g.mu);
    }
}

static void set_finger_props(bool needed, bool present) {
    if (g.finger_needed == needed && g.finger_present == present)
        return;
    g.finger_needed = needed;
    g.finger_present = present;
    sd_bus_message *sig = NULL;
    if (sd_bus_message_new_signal(g.bus, &sig, FPRINT_DEVICE_PATH,
                                  "org.freedesktop.DBus.Properties", "PropertiesChanged") >= 0) {
        if (sd_bus_message_append(sig, "s", FPRINT_DEVICE_IF) >= 0 &&
            sd_bus_message_open_container(sig, 'a', "{sv}") >= 0 &&
            sd_bus_message_append(sig, "{sv}", "finger-needed", "b", g.finger_needed ? 1 : 0) >= 0 &&
            sd_bus_message_append(sig, "{sv}", "finger-present", "b", g.finger_present ? 1 : 0) >= 0 &&
            sd_bus_message_close_container(sig) >= 0 &&
            sd_bus_message_open_container(sig, 'a', "s") >= 0 &&
            sd_bus_message_close_container(sig) >= 0) {
            sd_bus_send(g.bus, sig, NULL);
        }
        sd_bus_message_unref(sig);
    }
}

static int on_evt_fd(sd_event_source *s, int fd, uint32_t revents, void *userdata) {
    (void)s; (void)revents; (void)userdata;
    uint64_t val = 0;
    ssize_t _r = read(fd, &val, sizeof(val));
    (void)_r;

    for (;;) {
        bus_evt_t ev;
        pthread_mutex_lock(&g.mu);
        if (g.evt_count == 0) {
            pthread_mutex_unlock(&g.mu);
            break;
        }
        ev = g.evts[g.evt_head];
        g.evt_head = (g.evt_head + 1) % MAX_EVENTS;
        g.evt_count--;
        pthread_mutex_unlock(&g.mu);

        if (ev.kind == EVT_ENROLL_STATUS) {
            set_finger_props(ev.finger_needed, ev.finger_present);
            sd_bus_emit_signal(g.bus, FPRINT_DEVICE_PATH, FPRINT_DEVICE_IF,
                               "EnrollStatus", "sb", ev.result, ev.done ? 1 : 0);
        } else if (ev.kind == EVT_VERIFY_STATUS) {
            set_finger_props(ev.finger_needed, ev.finger_present);
            sd_bus_emit_signal(g.bus, FPRINT_DEVICE_PATH, FPRINT_DEVICE_IF,
                               "VerifyStatus", "sb", ev.result, ev.done ? 1 : 0);
        } else if (ev.kind == EVT_PROPS_CHANGED) {
            set_finger_props(ev.finger_needed, ev.finger_present);
        } else if (ev.kind == EVT_OP_DONE) {
            pthread_t th;
            bool need_join = false;
            pthread_mutex_lock(&g.mu);
            if (g.worker_active) {
                th = g.worker;
                g.worker_active = false;
                need_join = true;
            }
            pthread_mutex_unlock(&g.mu);
            if (need_join)
                pthread_join(th, NULL);
            set_finger_props(false, false);
        }
    }
    return 0;
}

/* ---------- 用户名解析 ---------- */

static int resolve_caller_user(sd_bus_message *m, const char *requested, char *out, size_t out_sz) {
    if (requested && *requested) {
        strncpy(out, requested, out_sz - 1);
        out[out_sz - 1] = '\0';
        return 0;
    }
    sd_bus_creds *creds = NULL;
    int r = sd_bus_query_sender_creds(m, SD_BUS_CREDS_EUID | SD_BUS_CREDS_AUGMENT, &creds);
    if (r < 0) return r;
    uid_t euid = 0;
    r = sd_bus_creds_get_euid(creds, &euid);
    sd_bus_creds_unref(creds);
    if (r < 0) return r;
    struct passwd *pw = getpwuid(euid);
    if (!pw || !pw->pw_name) return -ENOENT;
    strncpy(out, pw->pw_name, out_sz - 1);
    out[out_sz - 1] = '\0';
    return 0;
}

static int check_claim_owner(sd_bus_message *m, sd_bus_error *err) {
    const char *sender = sd_bus_message_get_sender(m);
    if (!g.claimed || !sender || strcmp(g.claim_owner, sender) != 0)
        return sd_bus_error_set_const(err, ERR_CLAIM_DEVICE, "Device was not claimed before use");
    return 0;
}

/* ---------- D-Bus 方法实现 ---------- */

static int mgr_get_devices(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata; (void)err;
    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "o");
    if (r < 0) return r;
    r = sd_bus_message_append(reply, "o", FPRINT_DEVICE_PATH);
    if (r < 0) return r;
    r = sd_bus_message_close_container(reply);
    if (r < 0) return r;
    return sd_bus_send(NULL, reply, NULL);
}

static int mgr_get_default_device(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata; (void)err;
    return sd_bus_reply_method_return(m, "o", FPRINT_DEVICE_PATH);
}

static int dev_list_enrolled(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata;
    const char *req_user = NULL;
    int r = sd_bus_message_read(m, "s", &req_user);
    if (r < 0) return r;

    char user[64];
    r = resolve_caller_user(m, req_user, user, sizeof(user));
    if (r < 0)
        return sd_bus_error_set_const(err, ERR_INTERNAL, "Failed to resolve username");

    pthread_mutex_lock(&g.mu);
    load_index_locked();
    const char *list[MAX_PRINTS];
    int count = 0;
    for (int i = 0; i < g.nprints; i++) {
        if (strcmp(g.prints[i].user, user) == 0)
            list[count++] = g.prints[i].finger;
    }
    if (count == 0) {
        pthread_mutex_unlock(&g.mu);
        return sd_bus_error_set_const(err, ERR_NO_ENROLLED, "No enrolled prints for user");
    }

    sd_bus_message *reply = NULL;
    r = sd_bus_message_new_method_return(m, &reply);
    if (r >= 0) r = sd_bus_message_open_container(reply, 'a', "s");
    for (int i = 0; r >= 0 && i < count; i++)
        r = sd_bus_message_append(reply, "s", list[i]);
    if (r >= 0) r = sd_bus_message_close_container(reply);
    pthread_mutex_unlock(&g.mu);
    if (r < 0) return r;
    return sd_bus_send(NULL, reply, NULL);
}

static void delete_user_prints(const char *user) {
    uint32_t del_gids[MAX_PRINTS];
    int ndel = 0;

    pthread_mutex_lock(&g.mu);
    int w = 0;
    for (int i = 0; i < g.nprints; i++) {
        if (strcmp(g.prints[i].user, user) == 0) {
            del_gids[ndel++] = g.prints[i].gid;
        } else {
            g.prints[w++] = g.prints[i];
        }
    }
    g.nprints = w;
    save_index_locked();
    pthread_mutex_unlock(&g.mu);

    for (int i = 0; i < ndel; i++)
        ta_delete_gid(del_gids[i]);
}

static int dev_delete_enrolled_fingers(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata;
    const char *req_user = NULL;
    int r = sd_bus_message_read(m, "s", &req_user);
    if (r < 0) return r;
    char user[64];
    if (resolve_caller_user(m, req_user, user, sizeof(user)) < 0)
        return sd_bus_error_set_const(err, ERR_INTERNAL, "Failed to resolve username");
    cancel_and_join_worker();
    delete_user_prints(user);
    return sd_bus_reply_method_return(m, "");
}

static int dev_delete_enrolled_fingers2(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata;
    int r = check_claim_owner(m, err);
    if (r < 0) return r;
    cancel_and_join_worker();
    delete_user_prints(g.claim_user);
    return sd_bus_reply_method_return(m, "");
}

static int dev_delete_enrolled_finger(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata;
    int r = check_claim_owner(m, err);
    if (r < 0) return r;
    const char *finger = NULL;
    r = sd_bus_message_read(m, "s", &finger);
    if (r < 0) return r;
    if (!is_valid_finger(finger))
        return sd_bus_error_set_const(err, ERR_INVALID_FINGER, "Invalid finger name");

    cancel_and_join_worker();
    uint32_t del_gid = 0;
    pthread_mutex_lock(&g.mu);
    int w = 0;
    for (int i = 0; i < g.nprints; i++) {
        if (strcmp(g.prints[i].user, g.claim_user) == 0 &&
            strcmp(g.prints[i].finger, finger) == 0) {
            del_gid = g.prints[i].gid;
        } else {
            g.prints[w++] = g.prints[i];
        }
    }
    g.nprints = w;
    save_index_locked();
    pthread_mutex_unlock(&g.mu);

    if (del_gid == 0)
        return sd_bus_error_set_const(err, ERR_NO_ENROLLED, "Finger not enrolled");
    ta_delete_gid(del_gid);
    return sd_bus_reply_method_return(m, "");
}

static int dev_claim(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata;
    const char *req_user = NULL;
    int r = sd_bus_message_read(m, "s", &req_user);
    if (r < 0) return r;
    const char *sender = sd_bus_message_get_sender(m);
    if (!sender)
        return sd_bus_error_set_const(err, ERR_INTERNAL, "Missing sender");

    if (g.claimed && strcmp(g.claim_owner, sender) != 0)
        return sd_bus_error_set_const(err, ERR_ALREADY_IN_USE, "Device is already claimed");

    char user[64];
    if (resolve_caller_user(m, req_user, user, sizeof(user)) < 0)
        return sd_bus_error_set_const(err, ERR_INTERNAL, "Failed to resolve username");

    g.claimed = true;
    strncpy(g.claim_owner, sender, sizeof(g.claim_owner) - 1);
    g.claim_owner[sizeof(g.claim_owner) - 1] = '\0';
    strncpy(g.claim_user, user, sizeof(g.claim_user) - 1);
    g.claim_user[sizeof(g.claim_user) - 1] = '\0';
    return sd_bus_reply_method_return(m, "");
}

static void release_internal(void) {
    cancel_and_join_worker();
    set_finger_props(false, false);
    g.claimed = false;
    g.claim_owner[0] = '\0';
    g.claim_user[0] = '\0';
}

static int dev_release(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata;
    int r = check_claim_owner(m, err);
    if (r < 0) return r;
    release_internal();
    return sd_bus_reply_method_return(m, "");
}

static int dev_enroll_start(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata;
    int r = check_claim_owner(m, err);
    if (r < 0) return r;
    const char *finger = NULL;
    r = sd_bus_message_read(m, "s", &finger);
    if (r < 0) return r;
    if (!is_valid_finger(finger))
        return sd_bus_error_set_const(err, ERR_INVALID_FINGER, "Invalid finger name");

    cancel_and_join_worker();
    pthread_mutex_lock(&g.mu);
    g.op_kind = OP_ENROLL;
    strncpy(g.op_user, g.claim_user, sizeof(g.op_user) - 1);
    strncpy(g.op_finger, finger, sizeof(g.op_finger) - 1);
    g.op_ngids = 0;
    g.cancel_flag = 0;
    if (pthread_create(&g.worker, NULL, worker_thread, NULL) == 0) {
        g.worker_active = true;
    } else {
        g.op_kind = OP_NONE;
        pthread_mutex_unlock(&g.mu);
        return sd_bus_error_set_const(err, ERR_INTERNAL, "Failed to start enroll worker");
    }
    pthread_mutex_unlock(&g.mu);

    set_finger_props(true, false);
    return sd_bus_reply_method_return(m, "");
}

static int dev_enroll_stop(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata;
    int r = check_claim_owner(m, err);
    if (r < 0) return r;
    cancel_and_join_worker();
    set_finger_props(false, false);
    return sd_bus_reply_method_return(m, "");
}

static int dev_verify_start(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata;
    int r = check_claim_owner(m, err);
    if (r < 0) return r;
    const char *finger = NULL;
    r = sd_bus_message_read(m, "s", &finger);
    if (r < 0) return r;

    bool any = (!finger || !*finger || strcmp(finger, "any") == 0);
    if (!any && !is_valid_finger(finger))
        return sd_bus_error_set_const(err, ERR_INVALID_FINGER, "Invalid finger name");

    cancel_and_join_worker();
    pthread_mutex_lock(&g.mu);
    load_index_locked();
    int ng = 0;
    uint32_t gids[MAX_PRINTS];
    for (int i = 0; i < g.nprints; i++) {
        if (strcmp(g.prints[i].user, g.claim_user) == 0 &&
            (any || strcmp(g.prints[i].finger, finger) == 0)) {
            gids[ng++] = g.prints[i].gid;
        }
    }
    if (ng == 0) {
        pthread_mutex_unlock(&g.mu);
        return sd_bus_error_set_const(err, ERR_NO_ENROLLED, "No enrolled prints for user");
    }

    g.op_kind = OP_VERIFY;
    strncpy(g.op_user, g.claim_user, sizeof(g.op_user) - 1);
    strncpy(g.op_finger, finger ? finger : "any", sizeof(g.op_finger) - 1);
    g.op_ngids = ng;
    memcpy(g.op_gids, gids, (size_t)ng * sizeof(uint32_t));
    g.cancel_flag = 0;
    if (pthread_create(&g.worker, NULL, worker_thread, NULL) == 0) {
        g.worker_active = true;
    } else {
        g.op_kind = OP_NONE;
        pthread_mutex_unlock(&g.mu);
        return sd_bus_error_set_const(err, ERR_INTERNAL, "Failed to start verify worker");
    }
    pthread_mutex_unlock(&g.mu);

    set_finger_props(true, false);
    return sd_bus_reply_method_return(m, "");
}

static int dev_verify_stop(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata;
    int r = check_claim_owner(m, err);
    if (r < 0) return r;
    cancel_and_join_worker();
    set_finger_props(false, false);
    return sd_bus_reply_method_return(m, "");
}

/* ---------- 属性读取 ---------- */

__attribute__((unused)) static int prop_get_name(sd_bus *b, const char *p, const char *i, const char *prop,
                         sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)b; (void)p; (void)i; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", "FPC1540/1542 Side Fingerprint Sensor");
}

__attribute__((unused)) static int prop_get_stages(sd_bus *b, const char *p, const char *i, const char *prop,
                           sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)b; (void)p; (void)i; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "i", NUM_ENROLL_STAGES);
}

__attribute__((unused)) static int prop_get_scan_type(sd_bus *b, const char *p, const char *i, const char *prop,
                              sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)b; (void)p; (void)i; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "s", "press");
}

__attribute__((unused)) static int prop_get_finger_present(sd_bus *b, const char *p, const char *i, const char *prop,
                                   sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)b; (void)p; (void)i; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "b", g.finger_present ? 1 : 0);
}

__attribute__((unused)) static int prop_get_finger_needed(sd_bus *b, const char *p, const char *i, const char *prop,
                                  sd_bus_message *reply, void *userdata, sd_bus_error *err) {
    (void)b; (void)p; (void)i; (void)prop; (void)userdata; (void)err;
    return sd_bus_message_append(reply, "b", g.finger_needed ? 1 : 0);
}

static const char *MANAGER_XML =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">"
    "<node>"
    "  <interface name=\"org.freedesktop.DBus.Introspectable\">"
    "    <method name=\"Introspect\"><arg type=\"s\" name=\"xml_data\" direction=\"out\"/></method>"
    "  </interface>"
    "  <interface name=\"net.reactivated.Fprint.Manager\">"
    "    <method name=\"GetDevices\"><arg type=\"ao\" name=\"devices\" direction=\"out\"/></method>"
    "    <method name=\"GetDefaultDevice\"><arg type=\"o\" name=\"device\" direction=\"out\"/></method>"
    "  </interface>"
    "</node>";

static const char *DEVICE_XML =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\" "
    "\"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">"
    "<node>"
    "  <interface name=\"org.freedesktop.DBus.Introspectable\">"
    "    <method name=\"Introspect\"><arg type=\"s\" name=\"xml_data\" direction=\"out\"/></method>"
    "  </interface>"
    "  <interface name=\"org.freedesktop.DBus.Properties\">"
    "    <method name=\"Get\"><arg type=\"s\" name=\"interface\" direction=\"in\"/><arg type=\"s\" name=\"propname\" direction=\"in\"/><arg type=\"v\" name=\"value\" direction=\"out\"/></method>"
    "    <method name=\"GetAll\"><arg type=\"s\" name=\"interface\" direction=\"in\"/><arg type=\"a{sv}\" name=\"props\" direction=\"out\"/></method>"
    "    <signal name=\"PropertiesChanged\"><arg type=\"s\" name=\"interface\"/><arg type=\"a{sv}\" name=\"changed\"/><arg type=\"as\" name=\"invalidated\"/></signal>"
    "  </interface>"
    "  <interface name=\"net.reactivated.Fprint.Device\">"
    "    <method name=\"ListEnrolledFingers\"><arg type=\"s\" name=\"username\" direction=\"in\"/><arg type=\"as\" name=\"enrolled_fingers\" direction=\"out\"/></method>"
    "    <method name=\"DeleteEnrolledFingers\"><arg type=\"s\" name=\"username\" direction=\"in\"/></method>"
    "    <method name=\"DeleteEnrolledFingers2\"/>"
    "    <method name=\"DeleteEnrolledFinger\"><arg type=\"s\" name=\"finger_name\" direction=\"in\"/></method>"
    "    <method name=\"Claim\"><arg type=\"s\" name=\"username\" direction=\"in\"/></method>"
    "    <method name=\"Release\"/>"
    "    <method name=\"EnrollStart\"><arg type=\"s\" name=\"finger_name\" direction=\"in\"/></method>"
    "    <method name=\"EnrollStop\"/>"
    "    <method name=\"VerifyStart\"><arg type=\"s\" name=\"finger_name\" direction=\"in\"/></method>"
    "    <method name=\"VerifyStop\"/>"
    "    <signal name=\"EnrollStatus\"><arg type=\"s\" name=\"result\"/><arg type=\"b\" name=\"done\"/></signal>"
    "    <signal name=\"VerifyStatus\"><arg type=\"s\" name=\"result\"/><arg type=\"b\" name=\"done\"/></signal>"
    "    <property name=\"name\" type=\"s\" access=\"read\"/>"
    "    <property name=\"num-enroll-stages\" type=\"i\" access=\"read\"/>"
    "    <property name=\"scan-type\" type=\"s\" access=\"read\"/>"
    "    <property name=\"finger-present\" type=\"b\" access=\"read\"/>"
    "    <property name=\"finger-needed\" type=\"b\" access=\"read\"/>"
    "  </interface>"
    "</node>";

static int append_device_prop(sd_bus_message *reply, const char *prop) {
    if (strcmp(prop, "name") == 0)
        return sd_bus_message_append(reply, "v", "s", "FPC1540/1542 Side Fingerprint Sensor");
    if (strcmp(prop, "num-enroll-stages") == 0)
        return sd_bus_message_append(reply, "v", "i", NUM_ENROLL_STAGES);
    if (strcmp(prop, "scan-type") == 0)
        return sd_bus_message_append(reply, "v", "s", "press");
    if (strcmp(prop, "finger-present") == 0)
        return sd_bus_message_append(reply, "v", "b", g.finger_present ? 1 : 0);
    if (strcmp(prop, "finger-needed") == 0)
        return sd_bus_message_append(reply, "v", "b", g.finger_needed ? 1 : 0);
    return -ENOENT;
}

static int manager_handler(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    const char *iface = sd_bus_message_get_interface(m);
    const char *member = sd_bus_message_get_member(m);
    if (iface && strcmp(iface, "org.freedesktop.DBus.Introspectable") == 0 &&
        member && strcmp(member, "Introspect") == 0)
        return sd_bus_reply_method_return(m, "s", MANAGER_XML);
    if (iface && strcmp(iface, FPRINT_MANAGER_IF) == 0 && member) {
        if (strcmp(member, "GetDevices") == 0)
            return mgr_get_devices(m, userdata, err);
        if (strcmp(member, "GetDefaultDevice") == 0)
            return mgr_get_default_device(m, userdata, err);
    }
    return 0;
}

static int device_handler(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    const char *iface = sd_bus_message_get_interface(m);
    const char *member = sd_bus_message_get_member(m);
    if (!member) return 0;

    if (iface && strcmp(iface, "org.freedesktop.DBus.Introspectable") == 0 &&
        strcmp(member, "Introspect") == 0)
        return sd_bus_reply_method_return(m, "s", DEVICE_XML);

    if (iface && strcmp(iface, "org.freedesktop.DBus.Properties") == 0) {
        if (strcmp(member, "Get") == 0) {
            const char *pi = NULL, *pn = NULL;
            int r = sd_bus_message_read(m, "ss", &pi, &pn);
            if (r < 0) return r;
            if (!pi || strcmp(pi, FPRINT_DEVICE_IF) != 0)
                return sd_bus_error_set_const(err, SD_BUS_ERROR_UNKNOWN_INTERFACE, "Unknown interface");
            sd_bus_message *reply = NULL;
            r = sd_bus_message_new_method_return(m, &reply);
            if (r < 0) return r;
            r = append_device_prop(reply, pn);
            if (r == -ENOENT) {
                sd_bus_message_unref(reply);
                return sd_bus_error_set_const(err, SD_BUS_ERROR_UNKNOWN_PROPERTY, "Unknown property");
            }
            if (r < 0) { sd_bus_message_unref(reply); return r; }
            return sd_bus_send(NULL, reply, NULL);
        }
        if (strcmp(member, "GetAll") == 0) {
            const char *pi = NULL;
            int r = sd_bus_message_read(m, "s", &pi);
            if (r < 0) return r;
            sd_bus_message *reply = NULL;
            r = sd_bus_message_new_method_return(m, &reply);
            if (r < 0) return r;
            r = sd_bus_message_open_container(reply, 'a', "{sv}");
            if (r >= 0) {
                const char *props[] = { "name", "num-enroll-stages", "scan-type", "finger-present", "finger-needed", NULL };
                for (int i = 0; r >= 0 && props[i]; i++) {
                    r = sd_bus_message_open_container(reply, 'e', "sv");
                    if (r >= 0) r = sd_bus_message_append(reply, "s", props[i]);
                    if (r >= 0) r = append_device_prop(reply, props[i]);
                    if (r >= 0) r = sd_bus_message_close_container(reply);
                }
            }
            if (r >= 0) r = sd_bus_message_close_container(reply);
            if (r < 0) { sd_bus_message_unref(reply); return r; }
            return sd_bus_send(NULL, reply, NULL);
        }
        return sd_bus_error_set_const(err, SD_BUS_ERROR_PROPERTY_READ_ONLY, "Properties are read-only");
    }

    if (iface && strcmp(iface, FPRINT_DEVICE_IF) == 0) {
        if (strcmp(member, "ListEnrolledFingers") == 0) return dev_list_enrolled(m, userdata, err);
        if (strcmp(member, "DeleteEnrolledFingers") == 0) return dev_delete_enrolled_fingers(m, userdata, err);
        if (strcmp(member, "DeleteEnrolledFingers2") == 0) return dev_delete_enrolled_fingers2(m, userdata, err);
        if (strcmp(member, "DeleteEnrolledFinger") == 0) return dev_delete_enrolled_finger(m, userdata, err);
        if (strcmp(member, "Claim") == 0) return dev_claim(m, userdata, err);
        if (strcmp(member, "Release") == 0) return dev_release(m, userdata, err);
        if (strcmp(member, "EnrollStart") == 0) return dev_enroll_start(m, userdata, err);
        if (strcmp(member, "EnrollStop") == 0) return dev_enroll_stop(m, userdata, err);
        if (strcmp(member, "VerifyStart") == 0) return dev_verify_start(m, userdata, err);
        if (strcmp(member, "VerifyStop") == 0) return dev_verify_stop(m, userdata, err);
    }
    return 0;
}

static int on_name_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *err) {
    (void)userdata; (void)err;
    const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0)
        return 0;
    if (g.claimed && old_owner && *old_owner && (!new_owner || !*new_owner) &&
        strcmp(g.claim_owner, old_owner) == 0) {
        fprintf(stderr, "[matisse-fprintd] 客户端 %s 已断开，自动释放设备\n", old_owner);
        release_internal();
    }
    return 0;
}

static int on_signal_exit(sd_event_source *s, const struct signalfd_siginfo *si, void *userdata) {
    (void)s; (void)si; (void)userdata;
    g.quit = 1;
    release_internal();
    sd_event_exit(g.event, 0);
    return 0;
}

int main(void) {
    pthread_mutex_init(&g.mu, NULL);
    g.active_ta_fd = -1;
    ensure_storage_dir();
    pthread_mutex_lock(&g.mu);
    load_index_locked();
    pthread_mutex_unlock(&g.mu);

    g.evt_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (g.evt_fd < 0) {
        perror("eventfd");
        return 1;
    }

    int r = sd_event_default(&g.event);
    if (r < 0) { fprintf(stderr, "[matisse-fprintd] FAIL line %d: %s\n", __LINE__, strerror(-r)); goto fail; }

    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGINT);
    sigaddset(&ss, SIGTERM);
    sigprocmask(SIG_BLOCK, &ss, NULL);
    signal(SIGPIPE, SIG_IGN);
    sd_event_add_signal(g.event, NULL, SIGINT, on_signal_exit, NULL);
    sd_event_add_signal(g.event, NULL, SIGTERM, on_signal_exit, NULL);

    r = sd_bus_open_system(&g.bus);
    if (r < 0) { fprintf(stderr, "[matisse-fprintd] FAIL line %d: %s\n", __LINE__, strerror(-r)); goto fail; }

    r = sd_bus_add_object(g.bus, NULL, FPRINT_MANAGER_PATH, manager_handler, NULL);
    if (r < 0) { fprintf(stderr, "[matisse-fprintd] FAIL line %d: %s\n", __LINE__, strerror(-r)); goto fail; }
    r = sd_bus_add_object(g.bus, NULL, FPRINT_DEVICE_PATH, device_handler, NULL);
    if (r < 0) { fprintf(stderr, "[matisse-fprintd] FAIL line %d: %s\n", __LINE__, strerror(-r)); goto fail; }

    r = sd_bus_match_signal(g.bus, NULL, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                            "org.freedesktop.DBus", "NameOwnerChanged",
                            on_name_owner_changed, NULL);
    if (r < 0) { fprintf(stderr, "[matisse-fprintd] FAIL line %d: %s\n", __LINE__, strerror(-r)); goto fail; }

    r = sd_bus_request_name(g.bus, FPRINT_SERVICE, 0);
    if (r < 0) { fprintf(stderr, "[matisse-fprintd] FAIL line %d: %s\n", __LINE__, strerror(-r)); goto fail; }

    r = sd_bus_attach_event(g.bus, g.event, 0);
    if (r < 0) { fprintf(stderr, "[matisse-fprintd] FAIL line %d: %s\n", __LINE__, strerror(-r)); goto fail; }

    r = sd_event_add_io(g.event, NULL, g.evt_fd, EPOLLIN, on_evt_fd, NULL);
    if (r < 0) { fprintf(stderr, "[matisse-fprintd] FAIL line %d: %s\n", __LINE__, strerror(-r)); goto fail; }

    fprintf(stderr, "[matisse-fprintd] 已启动并注册 %s (已录入 %d 枚指纹)\n",
            FPRINT_SERVICE, g.nprints);
    fflush(stderr);

    r = sd_event_loop(g.event);
fail:
    if (r < 0)
        fprintf(stderr, "[matisse-fprintd] 错误: %s\n", strerror(-r));
    release_internal();
    sd_bus_unref(g.bus);
    sd_event_unref(g.event);
    close(g.evt_fd);
    pthread_mutex_destroy(&g.mu);
    return r < 0 ? 1 : 0;
}
