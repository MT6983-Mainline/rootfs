/*
 * matisse_dmail_telephony.c
 *
 * 为 Redmi K50 Pro (matisse / MT6983) 在 org.dmail (/org/dmail) 上实现：
 *   - org.dmail.Messages1（对接 ModemManager Messaging + SQLite 持久化）
 *   - org.dmail.Voice1（对接 ModemManager Voice + SQLite 通话记录）
 *
 * 首次启动时自动只读迁移现有 Spacebar 与 Plasma Dialer 的历史记录到
 * /var/lib/matisse-dmail/telephony.sqlite，不改动原始数据库文件。
 */

#define _GNU_SOURCE
#include "matisse_dmail_telephony.h"

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>
#include <time.h>
#include <sqlite3.h>

#define DMAIL_MSG_IFACE    "org.dmail.Messages1"
#define DMAIL_VOICE_IFACE  "org.dmail.Voice1"

#define MM_BUS_NAME        "org.freedesktop.ModemManager1"
#define MM_ROOT_PATH       "/org/freedesktop/ModemManager1"
#define MM_MODEM_IFACE     "org.freedesktop.ModemManager1.Modem"
#define MM_MESSAGING_IFACE "org.freedesktop.ModemManager1.Modem.Messaging"
#define MM_VOICE_IFACE     "org.freedesktop.ModemManager1.Modem.Voice"
#define MM_SMS_IFACE       "org.freedesktop.ModemManager1.Sms"
#define MM_CALL_IFACE      "org.freedesktop.ModemManager1.Call"

#define DB_DIR             "/var/lib/matisse-dmail"
#define DB_PATH            "/var/lib/matisse-dmail/telephony.sqlite"
#define SPACEBAR_DB        "/home/matisse/.local/share/spacebar/messages.sqlite"
#define DIALER_DB          "/home/matisse/.local/share/plasma-dialer/calls.sqlite"

#define MAX_ACTIVE_CALLS   8
#define MAX_SMS_RETRIES    6

struct active_call {
    bool     used;
    uint8_t  id;
    char     mm_path[128];
    char     number[64];
    char     direction[8];
    char     state[16];
    int64_t  started;
    int64_t  connected;
    bool     logged;
};

struct sms_retry {
    struct matisse_telephony_ctx *ctx;
    char             sms_path[128];
    int              retries_left;
    sd_event_source *timer;
};

struct matisse_telephony_ctx {
    sd_bus      *bus;
    sd_event    *event;
    char         obj_path[128];
    sqlite3     *db;
    bool         delivery_reports;

    sd_bus_slot *msg_vtable_slot;
    sd_bus_slot *voice_vtable_slot;
    sd_bus_slot *sms_added_slot;
    sd_bus_slot *call_added_slot;
    sd_bus_slot *call_deleted_slot;
    sd_bus_slot *call_state_slot;
    sd_event_source *init_scan_timer;

    uint8_t            next_call_id;
    struct active_call calls[MAX_ACTIVE_CALLS];
};

static void copy_str(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    snprintf(dst, dst_sz, "%s", src);
}

/* 规范化电话号码：保留 + 和数字及 *#，去掉空格和连字符 */
static void normalize_peer(const char *in, char *out, size_t out_sz) {
    size_t j = 0;
    if (!in || out_sz == 0) { if (out_sz) out[0] = '\0'; return; }
    for (size_t i = 0; in[i] && j + 1 < out_sz; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == ' ' || c == '\t' || c == '-') continue;
        out[j++] = (char)c;
    }
    out[j] = '\0';
}

static int64_t now_unix(void) {
    return (int64_t)time(NULL);
}

/* ---- SQLite 辅助 ---- */
static bool db_get_setting(sqlite3 *db, const char *key, char *out, size_t out_sz) {
    sqlite3_stmt *st = NULL;
    bool ok = false;
    if (sqlite3_prepare_v2(db, "SELECT val FROM settings WHERE key=?", -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
        const char *v = (const char *)sqlite3_column_text(st, 0);
        if (v) { copy_str(out, out_sz, v); ok = true; }
    }
    sqlite3_finalize(st);
    return ok;
}

static void db_set_setting(sqlite3 *db, const char *key, const char *val) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO settings(key,val) VALUES(?,?)", -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, val, -1, SQLITE_TRANSIENT);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

static bool db_is_blocked(sqlite3 *db, const char *peer) {
    sqlite3_stmt *st = NULL;
    bool blocked = false;
    if (sqlite3_prepare_v2(db, "SELECT blocked FROM conversations WHERE peer=?", -1, &st, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_text(st, 1, peer, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_ROW)
        blocked = sqlite3_column_int(st, 0) != 0;
    sqlite3_finalize(st);
    return blocked;
}

static void db_ensure_conv(sqlite3 *db, const char *peer, int clear_archive) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO conversations(peer,archived,blocked) VALUES(?,0,0)", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, peer, -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    if (clear_archive) {
        if (sqlite3_prepare_v2(db, "UPDATE conversations SET archived=0 WHERE peer=?", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, peer, -1, SQLITE_TRANSIENT);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
    }
}

static uint64_t db_insert_msg(sqlite3 *db, const char *peer, int outgoing,
                              const char *text, int64_t ts, const char *state, int unread) {
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    if (sqlite3_prepare_v2(db,
        "INSERT INTO messages(peer,outgoing,text,ts,state,unread) VALUES(?,?,?,?,?,?)",
        -1, &st, NULL) != SQLITE_OK)
        return 0;
    sqlite3_bind_text(st, 1, peer, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 2, outgoing ? 1 : 0);
    sqlite3_bind_text(st, 3, text ? text : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, ts);
    sqlite3_bind_text(st, 5, state, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 6, unread ? 1 : 0);
    if (sqlite3_step(st) == SQLITE_DONE)
        id = (uint64_t)sqlite3_last_insert_rowid(db);
    sqlite3_finalize(st);
    return id;
}

static void db_update_msg_state(sqlite3 *db, uint64_t id, const char *state) {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "UPDATE messages SET state=? WHERE id=?", -1, &st, NULL) != SQLITE_OK)
        return;
    sqlite3_bind_text(st, 1, state, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)id);
    sqlite3_step(st);
    sqlite3_finalize(st);
}

static uint64_t db_insert_call(sqlite3 *db, const char *number, const char *dir,
                               const char *outcome, int64_t started, int64_t connected, int64_t ended) {
    sqlite3_stmt *st = NULL;
    uint64_t id = 0;
    if (sqlite3_prepare_v2(db,
        "INSERT INTO call_log(number,direction,outcome,started,connected,ended) VALUES(?,?,?,?,?,?)",
        -1, &st, NULL) != SQLITE_OK)
        return 0;
    sqlite3_bind_text(st, 1, number ? number : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, dir, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, outcome, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, started);
    sqlite3_bind_int64(st, 5, connected);
    sqlite3_bind_int64(st, 6, ended);
    if (sqlite3_step(st) == SQLITE_DONE)
        id = (uint64_t)sqlite3_last_insert_rowid(db);
    sqlite3_finalize(st);
    return id;
}

static int64_t parse_iso8601_ts(const char *s);
static void migrate_legacy_dbs(sqlite3 *db) {
    char flag[32] = {0};

    /* 1. 一次性迁移 Spacebar 历史短信 */
    if (!db_get_setting(db, "migrated_spacebar", flag, sizeof(flag))) {
        sqlite3 *old_db = NULL;
        int count = 0;
        if (sqlite3_open_v2(SPACEBAR_DB, &old_db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
            sqlite3_stmt *st = NULL;
            if (sqlite3_prepare_v2(old_db,
                "SELECT phoneNumber, text, time, sentByMe FROM Messages ORDER BY time ASC",
                -1, &st, NULL) == SQLITE_OK) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    const char *raw_num = (const char *)sqlite3_column_text(st, 0);
                    const char *text = (const char *)sqlite3_column_text(st, 1);
                    int64_t t_ms = sqlite3_column_int64(st, 2);
                    int outgoing = sqlite3_column_int(st, 3) != 0;
                    char peer[64];
                    normalize_peer(raw_num, peer, sizeof(peer));
                    if (!peer[0]) continue;
                    int64_t ts = t_ms > 100000000000LL ? t_ms / 1000 : t_ms;
                    db_ensure_conv(db, peer, 0);
                    db_insert_msg(db, peer, outgoing, text ? text : "", ts,
                                  outgoing ? "sent" : "received", 0);
                    count++;
                }
                sqlite3_finalize(st);
            }
            sqlite3_close(old_db);
            fprintf(stderr, "matisse-dmail-telephony: migrated %d SMS from spacebar\n", count);
        }
        db_set_setting(db, "migrated_spacebar", "1");
    }

    /* 2. 一次性迁移 Plasma Dialer 历史通话记录 */
    if (!db_get_setting(db, "migrated_dialer", flag, sizeof(flag))) {
        sqlite3 *old_db = NULL;
        int count = 0;
        if (sqlite3_open_v2(DIALER_DB, &old_db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK) {
            sqlite3_stmt *st = NULL;
            if (sqlite3_prepare_v2(old_db,
                "SELECT communicationWith, direction, state, startedAt, duration FROM History ORDER BY id ASC",
                -1, &st, NULL) == SQLITE_OK) {
                while (sqlite3_step(st) == SQLITE_ROW) {
                    const char *raw_num = (const char *)sqlite3_column_text(st, 0);
                    int dir_i = sqlite3_column_int(st, 1);
                    const char *started_s = (const char *)sqlite3_column_text(st, 3);
                    int64_t dur = sqlite3_column_int64(st, 4);
                    char peer[64];
                    normalize_peer(raw_num, peer, sizeof(peer));
                    int64_t started = 0;
                    if (started_s && started_s[0]) {
                        if (strchr(started_s, '-'))
                            started = parse_iso8601_ts(started_s);
                        else if (isdigit((unsigned char)started_s[0])) {
                            started = atoll(started_s);
                            if (started > 100000000000LL) started /= 1000;
                        }
                    }
                    if (started <= 0) started = now_unix();
                    const char *dir = (dir_i == 1) ? "in" : "out";
                    const char *outcome = dur > 0 ? "answered" : (dir_i == 1 ? "missed" : "unanswered");
                    int64_t conn = dur > 0 ? started : 0;
                    int64_t ended = started + (dur > 0 ? dur : 0);
                    db_insert_call(db, peer, dir, outcome, started, conn, ended);
                    count++;
                }
                sqlite3_finalize(st);
            }
            sqlite3_close(old_db);
            fprintf(stderr, "matisse-dmail-telephony: migrated %d calls from plasma-dialer\n", count);
        }
        db_set_setting(db, "migrated_dialer", "1");
    }
}

static int init_db(struct matisse_telephony_ctx *ctx) {
    mkdir(DB_DIR, 0755);
    if (sqlite3_open(DB_PATH, &ctx->db) != SQLITE_OK) {
        fprintf(stderr, "matisse-dmail-telephony: sqlite3_open(%s) failed: %s\n",
                DB_PATH, sqlite3_errmsg(ctx->db));
        return -EIO;
    }

    const char *schema =
        "CREATE TABLE IF NOT EXISTS messages ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  peer TEXT NOT NULL,"
        "  outgoing INTEGER NOT NULL,"
        "  text TEXT NOT NULL,"
        "  ts INTEGER NOT NULL,"
        "  state TEXT NOT NULL,"
        "  unread INTEGER NOT NULL DEFAULT 0"
        ");"
        "CREATE INDEX IF NOT EXISTS idx_messages_peer_id ON messages(peer, id DESC);"
        "CREATE TABLE IF NOT EXISTS conversations ("
        "  peer TEXT PRIMARY KEY,"
        "  archived INTEGER NOT NULL DEFAULT 0,"
        "  blocked INTEGER NOT NULL DEFAULT 0"
        ");"
        "CREATE TABLE IF NOT EXISTS call_log ("
        "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  number TEXT NOT NULL,"
        "  direction TEXT NOT NULL,"
        "  outcome TEXT NOT NULL,"
        "  started INTEGER NOT NULL,"
        "  connected INTEGER NOT NULL,"
        "  ended INTEGER NOT NULL"
        ");"
        "CREATE TABLE IF NOT EXISTS settings ("
        "  key TEXT PRIMARY KEY,"
        "  val TEXT NOT NULL"
        ");";
    char *errmsg = NULL;
    if (sqlite3_exec(ctx->db, schema, NULL, NULL, &errmsg) != SQLITE_OK) {
        fprintf(stderr, "matisse-dmail-telephony: schema error: %s\n", errmsg ? errmsg : "?");
        sqlite3_free(errmsg);
        return -EIO;
    }

    char dr[16] = {0};
    if (db_get_setting(ctx->db, "delivery_reports", dr, sizeof(dr)))
        ctx->delivery_reports = (strcmp(dr, "1") == 0);
    else
        ctx->delivery_reports = false;

    migrate_legacy_dbs(ctx->db);
    return 0;
}

/* ---- 动态查找 ModemManager 当前 modem 对象路径 ---- */
static bool find_modem_path(sd_bus *bus, char *out, size_t out_sz) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    bool found = false;

    out[0] = '\0';
    int r = sd_bus_call_method(bus, MM_BUS_NAME, MM_ROOT_PATH,
                               "org.freedesktop.DBus.ObjectManager",
                               "GetManagedObjects", &err, &reply, "");
    if (r < 0) {
        sd_bus_error_free(&err);
        return false;
    }

    if (sd_bus_message_enter_container(reply, 'a', "{oa{sa{sv}}}") >= 0) {
        while (sd_bus_message_enter_container(reply, 'e', "oa{sa{sv}}") > 0) {
            const char *path = NULL;
            if (sd_bus_message_read_basic(reply, 'o', &path) > 0 && path) {
                if (sd_bus_message_enter_container(reply, 'a', "{sa{sv}}") >= 0) {
                    while (sd_bus_message_enter_container(reply, 'e', "sa{sv}") > 0) {
                        const char *iface = NULL;
                        if (sd_bus_message_read_basic(reply, 's', &iface) > 0 && iface &&
                            strcmp(iface, MM_MODEM_IFACE) == 0 && !found) {
                            copy_str(out, out_sz, path);
                            found = true;
                        }
                        sd_bus_message_skip(reply, "a{sv}");
                        sd_bus_message_exit_container(reply);
                    }
                    sd_bus_message_exit_container(reply);
                }
            }
            sd_bus_message_exit_container(reply);
        }
        sd_bus_message_exit_container(reply);
    }

    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return found;
}

static void delete_mm_sms(sd_bus *bus, const char *modem_path, const char *sms_path) {
    if (!modem_path || !modem_path[0] || !sms_path || !sms_path[0]) return;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_call_method(bus, MM_BUS_NAME, modem_path, MM_MESSAGING_IFACE,
                       "Delete", &err, NULL, "o", sms_path);
    sd_bus_error_free(&err);
}

static int64_t parse_iso8601_ts(const char *s) {
    if (!s || !s[0]) return now_unix();
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    if (strptime(s, "%Y-%m-%dT%H:%M:%S", &tm) != NULL) {
        time_t t = mktime(&tm);
        if (t > 0) return (int64_t)t;
    }
    return now_unix();
}

/* 读取 MM Sms 对象；返回 1=已入库并删除, 0=仍在接收需重试, -1=忽略或失败 */
static int ingest_mm_sms(struct matisse_telephony_ctx *ctx, const char *sms_path) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    uint32_t state = 0;
    char number[64] = {0};
    char *text = NULL;
    char ts_str[64] = {0};

    int r = sd_bus_call_method(ctx->bus, MM_BUS_NAME, sms_path,
                               "org.freedesktop.DBus.Properties", "GetAll",
                               &err, &reply, "s", MM_SMS_IFACE);
    if (r < 0) {
        sd_bus_error_free(&err);
        return -1;
    }

    if (sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
        while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
            const char *k = NULL;
            if (sd_bus_message_read_basic(reply, 's', &k) > 0 && k) {
                if (strcmp(k, "State") == 0) {
                    if (sd_bus_message_enter_container(reply, 'v', "u") >= 0) {
                        sd_bus_message_read_basic(reply, 'u', &state);
                        sd_bus_message_exit_container(reply);
                    } else sd_bus_message_skip(reply, "v");
                } else if (strcmp(k, "Number") == 0) {
                    if (sd_bus_message_enter_container(reply, 'v', "s") >= 0) {
                        const char *v = NULL;
                        if (sd_bus_message_read_basic(reply, 's', &v) > 0 && v)
                            copy_str(number, sizeof(number), v);
                        sd_bus_message_exit_container(reply);
                    } else sd_bus_message_skip(reply, "v");
                } else if (strcmp(k, "Text") == 0) {
                    if (sd_bus_message_enter_container(reply, 'v', "s") >= 0) {
                        const char *v = NULL;
                        if (sd_bus_message_read_basic(reply, 's', &v) > 0 && v) {
                            free(text);
                            text = strdup(v);
                        }
                        sd_bus_message_exit_container(reply);
                    } else sd_bus_message_skip(reply, "v");
                } else if (strcmp(k, "Timestamp") == 0) {
                    if (sd_bus_message_enter_container(reply, 'v', "s") >= 0) {
                        const char *v = NULL;
                        if (sd_bus_message_read_basic(reply, 's', &v) > 0 && v)
                            copy_str(ts_str, sizeof(ts_str), v);
                        sd_bus_message_exit_container(reply);
                    } else sd_bus_message_skip(reply, "v");
                } else {
                    sd_bus_message_skip(reply, "v");
                }
            }
            sd_bus_message_exit_container(reply);
        }
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);

    /* MM_SMS_STATE: 2=RECEIVING, 3=RECEIVED */
    if (state == 2) {
        free(text);
        return 0;
    }
    if (state != 3) {
        free(text);
        return -1;
    }

    char peer[64];
    normalize_peer(number, peer, sizeof(peer));
    if (!peer[0]) copy_str(peer, sizeof(peer), "Unknown");
    int64_t ts = parse_iso8601_ts(ts_str);
    bool blocked = db_is_blocked(ctx->db, peer);
    db_ensure_conv(ctx->db, peer, blocked ? 0 : 1);
    uint64_t id = db_insert_msg(ctx->db, peer, 0, text ? text : "", ts, "received", blocked ? 0 : 1);
    free(text);

    char modem_path[128];
    if (find_modem_path(ctx->bus, modem_path, sizeof(modem_path)))
        delete_mm_sms(ctx->bus, modem_path, sms_path);

    if (id > 0 && !blocked) {
        sd_bus_emit_signal(ctx->bus, ctx->obj_path, DMAIL_MSG_IFACE,
                           "MessageReceived", "ts", id, peer);
        fprintf(stderr, "matisse-dmail-telephony: received SMS id=%llu from %s\n",
                (unsigned long long)id, peer);
    }
    return 1;
}

static int on_sms_retry_timer(sd_event_source *s, uint64_t usec, void *ud) {
    struct sms_retry *rt = ud;
    (void)s; (void)usec;
    int res = ingest_mm_sms(rt->ctx, rt->sms_path);
    if (res == 0 && --rt->retries_left > 0) {
        uint64_t now = 0;
        sd_event_now(rt->ctx->event, CLOCK_MONOTONIC, &now);
        sd_event_source_set_time(rt->timer, now + 1000000ULL);
        sd_event_source_set_enabled(rt->timer, SD_EVENT_ONESHOT);
        return 0;
    }
    sd_event_source_unref(rt->timer);
    free(rt);
    return 0;
}

static void schedule_sms_retry(struct matisse_telephony_ctx *ctx, const char *sms_path) {
    struct sms_retry *rt = calloc(1, sizeof(*rt));
    if (!rt) return;
    rt->ctx = ctx;
    copy_str(rt->sms_path, sizeof(rt->sms_path), sms_path);
    rt->retries_left = MAX_SMS_RETRIES;
    uint64_t now = 0;
    sd_event_now(ctx->event, CLOCK_MONOTONIC, &now);
    if (sd_event_add_time(ctx->event, &rt->timer, CLOCK_MONOTONIC,
                          now + 1000000ULL, 0, on_sms_retry_timer, rt) < 0) {
        free(rt);
    }
}

static int on_mm_sms_added(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    const char *sms_path = NULL;
    int received = 0;
    (void)err;
    if (sd_bus_message_read(m, "ob", &sms_path, &received) < 0 || !sms_path)
        return 0;
    if (!received) return 0;
    if (ingest_mm_sms(ctx, sms_path) == 0)
        schedule_sms_retry(ctx, sms_path);
    return 0;
}

static void scan_existing_received_sms(struct matisse_telephony_ctx *ctx) {
    char modem_path[128];
    if (!find_modem_path(ctx->bus, modem_path, sizeof(modem_path))) return;

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(ctx->bus, MM_BUS_NAME, modem_path, MM_MESSAGING_IFACE,
                               "List", &err, &reply, "");
    if (r < 0) {
        sd_bus_error_free(&err);
        return;
    }

    char paths[32][128];
    int n = 0;
    if (sd_bus_message_enter_container(reply, 'a', "o") >= 0) {
        const char *p = NULL;
        while (sd_bus_message_read_basic(reply, 'o', &p) > 0 && p && n < 32)
            copy_str(paths[n++], sizeof(paths[0]), p);
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);

    for (int i = 0; i < n; i++) {
        if (ingest_mm_sms(ctx, paths[i]) == 0)
            schedule_sms_retry(ctx, paths[i]);
    }
}

static int on_init_scan_timer(sd_event_source *s, uint64_t usec, void *ud) {
    struct matisse_telephony_ctx *ctx = ud;
    (void)s; (void)usec;
    scan_existing_received_sms(ctx);
    ctx->init_scan_timer = sd_event_source_unref(ctx->init_scan_timer);
    return 0;
}

/* ---- org.dmail.Messages1 方法与属性 ---- */
static int p_delivery_reports(sd_bus *b, const char *p, const char *i, const char *pr,
                              sd_bus_message *reply, void *ud, sd_bus_error *e) {
    struct matisse_telephony_ctx *ctx = ud;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "b", ctx->delivery_reports ? 1 : 0);
}

static int m_set_delivery_reports(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    int enabled = 0;
    (void)err;
    if (sd_bus_message_read(m, "b", &enabled) < 0) return -EINVAL;
    ctx->delivery_reports = enabled != 0;
    db_set_setting(ctx->db, "delivery_reports", ctx->delivery_reports ? "1" : "0");
    sd_bus_emit_properties_changed(ctx->bus, ctx->obj_path, DMAIL_MSG_IFACE,
                                   "DeliveryReports", NULL);
    return sd_bus_reply_method_return(m, "");
}

static int list_conversations_impl(sd_bus_message *m, struct matisse_telephony_ctx *ctx, int archived) {
    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "(ssxbu)");
    if (r < 0) { sd_bus_message_unref(reply); return r; }

    const char *sql =
        "SELECT m.peer, m.text, m.ts, m.outgoing, "
        "       (SELECT COUNT(*) FROM messages u WHERE u.peer=m.peer AND u.unread=1) "
        "FROM messages m "
        "LEFT JOIN conversations c ON c.peer=m.peer "
        "WHERE COALESCE(c.blocked, 0)=0 AND COALESCE(c.archived, 0)=? "
        "  AND m.id=(SELECT MAX(m2.id) FROM messages m2 WHERE m2.peer=m.peer) "
        "ORDER BY m.ts DESC, m.id DESC";
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(ctx->db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int(st, 1, archived ? 1 : 0);
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *peer = (const char *)sqlite3_column_text(st, 0);
            const char *text = (const char *)sqlite3_column_text(st, 1);
            int64_t ts = sqlite3_column_int64(st, 2);
            int outgoing = sqlite3_column_int(st, 3) != 0;
            uint32_t unread = (uint32_t)sqlite3_column_int(st, 4);
            sd_bus_message_append(reply, "(ssxbu)",
                                  peer ? peer : "", text ? text : "", ts, outgoing, unread);
        }
        sqlite3_finalize(st);
    }

    sd_bus_message_close_container(reply);
    r = sd_bus_send(ctx->bus, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int m_list_conversations(sd_bus_message *m, void *ud, sd_bus_error *err) {
    (void)err;
    return list_conversations_impl(m, ud, 0);
}

static int m_list_archived_conversations(sd_bus_message *m, void *ud, sd_bus_error *err) {
    (void)err;
    return list_conversations_impl(m, ud, 1);
}

/* MessageRow: (u64 id, bool outgoing, String text, i64 time, String state) => "(tbsxs)" */
static int m_list_messages(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    const char *raw_peer = NULL;
    int64_t before = 0;
    uint32_t limit = 50;
    (void)err;
    if (sd_bus_message_read(m, "sxu", &raw_peer, &before, &limit) < 0 || !raw_peer)
        return -EINVAL;
    if (limit == 0 || limit > 500) limit = 50;

    char peer[64];
    normalize_peer(raw_peer, peer, sizeof(peer));

    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "(tbsxs)");
    if (r < 0) { sd_bus_message_unref(reply); return r; }

    sqlite3_stmt *st = NULL;
    const char *sql;
    if (before <= 0) {
        sql = "SELECT id, outgoing, text, ts, state FROM messages WHERE peer=? ORDER BY id DESC LIMIT ?";
        if (sqlite3_prepare_v2(ctx->db, sql, -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, peer, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 2, (int)limit);
        }
    } else if (before < 1000000000LL) {
        sql = "SELECT id, outgoing, text, ts, state FROM messages WHERE peer=? AND id<? ORDER BY id DESC LIMIT ?";
        if (sqlite3_prepare_v2(ctx->db, sql, -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, peer, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 2, before);
            sqlite3_bind_int(st, 3, (int)limit);
        }
    } else {
        sql = "SELECT id, outgoing, text, ts, state FROM messages WHERE peer=? AND ts<? ORDER BY id DESC LIMIT ?";
        if (sqlite3_prepare_v2(ctx->db, sql, -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, peer, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 2, before);
            sqlite3_bind_int(st, 3, (int)limit);
        }
    }

    if (st) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            uint64_t id = (uint64_t)sqlite3_column_int64(st, 0);
            int outgoing = sqlite3_column_int(st, 1) != 0;
            const char *text = (const char *)sqlite3_column_text(st, 2);
            int64_t ts = sqlite3_column_int64(st, 3);
            const char *state = (const char *)sqlite3_column_text(st, 4);
            sd_bus_message_append(reply, "(tbsxs)",
                                  id, outgoing, text ? text : "", ts, state ? state : "sent");
        }
        sqlite3_finalize(st);
    }

    sd_bus_message_close_container(reply);
    r = sd_bus_send(ctx->bus, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int m_send(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    const char *raw_peer = NULL, *text = NULL;
    if (sd_bus_message_read(m, "ss", &raw_peer, &text) < 0 || !raw_peer || !text)
        return sd_bus_error_set(err, SD_BUS_ERROR_INVALID_ARGS, "invalid peer or text");

    char peer[64];
    normalize_peer(raw_peer, peer, sizeof(peer));
    if (!peer[0])
        return sd_bus_error_set(err, SD_BUS_ERROR_INVALID_ARGS, "empty number");

    char modem_path[128];
    if (!find_modem_path(ctx->bus, modem_path, sizeof(modem_path)))
        return sd_bus_error_set(err, SD_BUS_ERROR_FAILED, "no modem found");

    int64_t ts = now_unix();
    db_ensure_conv(ctx->db, peer, 1);
    uint64_t id = db_insert_msg(ctx->db, peer, 1, text, ts, "sending", 0);

    sd_bus_error call_err = SD_BUS_ERROR_NULL;
    sd_bus_message *req = NULL, *reply = NULL;
    char sms_path[128] = {0};

    int r = sd_bus_message_new_method_call(ctx->bus, &req, MM_BUS_NAME,
                                           modem_path, MM_MESSAGING_IFACE, "Create");
    if (r >= 0) {
        sd_bus_message_open_container(req, 'a', "{sv}");
        sd_bus_message_append(req, "{sv}", "number", "s", peer);
        sd_bus_message_append(req, "{sv}", "text", "s", text);
        sd_bus_message_append(req, "{sv}", "delivery-report-request", "b", ctx->delivery_reports ? 1 : 0);
        sd_bus_message_close_container(req);
        r = sd_bus_call(ctx->bus, req, 15000000ULL, &call_err, &reply);
        sd_bus_message_unref(req);
    }

    const char *final_state = "failed";
    if (r >= 0 && reply) {
        const char *p = NULL;
        if (sd_bus_message_read_basic(reply, 'o', &p) > 0 && p)
            copy_str(sms_path, sizeof(sms_path), p);
        sd_bus_message_unref(reply);
        reply = NULL;
        sd_bus_error_free(&call_err);

        if (sms_path[0]) {
            r = sd_bus_call_method(ctx->bus, MM_BUS_NAME, sms_path, MM_SMS_IFACE,
                                   "Send", &call_err, NULL, "");
            if (r >= 0) {
                final_state = "sent";
            } else {
                fprintf(stderr, "matisse-dmail-telephony: Sms.Send failed: %s\n",
                        call_err.message ? call_err.message : strerror(-r));
            }
            sd_bus_error_free(&call_err);
            delete_mm_sms(ctx->bus, modem_path, sms_path);
        }
    } else {
        fprintf(stderr, "matisse-dmail-telephony: Messaging.Create failed: %s\n",
                call_err.message ? call_err.message : strerror(-r));
        sd_bus_error_free(&call_err);
    }

    db_update_msg_state(ctx->db, id, final_state);
    sd_bus_emit_signal(ctx->bus, ctx->obj_path, DMAIL_MSG_IFACE,
                       "MessageChanged", "ts", id, final_state);
    fprintf(stderr, "matisse-dmail-telephony: Send id=%llu to %s -> %s\n",
            (unsigned long long)id, peer, final_state);
    return sd_bus_reply_method_return(m, "t", id);
}

static int m_mark_read(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    const char *raw_peer = NULL;
    (void)err;
    if (sd_bus_message_read(m, "s", &raw_peer) < 0 || !raw_peer) return -EINVAL;
    char peer[64];
    normalize_peer(raw_peer, peer, sizeof(peer));
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(ctx->db, "UPDATE messages SET unread=0 WHERE peer=?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, peer, -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    sd_bus_emit_signal(ctx->bus, ctx->obj_path, DMAIL_MSG_IFACE, "ConversationRead", "s", peer);
    return sd_bus_reply_method_return(m, "");
}

static int m_delete_msg(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    uint64_t id = 0;
    (void)err;
    if (sd_bus_message_read(m, "t", &id) < 0) return -EINVAL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(ctx->db, "DELETE FROM messages WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    return sd_bus_reply_method_return(m, "");
}

static int m_delete_conv(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    const char *raw_peer = NULL;
    (void)err;
    if (sd_bus_message_read(m, "s", &raw_peer) < 0 || !raw_peer) return -EINVAL;
    char peer[64];
    normalize_peer(raw_peer, peer, sizeof(peer));
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(ctx->db, "DELETE FROM messages WHERE peer=?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, peer, -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(ctx->db, "DELETE FROM conversations WHERE peer=?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, peer, -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    sd_bus_emit_signal(ctx->bus, ctx->obj_path, DMAIL_MSG_IFACE, "ConversationDeleted", "s", peer);
    return sd_bus_reply_method_return(m, "");
}

static int m_set_archived(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    const char *raw_peer = NULL;
    int archived = 0;
    (void)err;
    if (sd_bus_message_read(m, "sb", &raw_peer, &archived) < 0 || !raw_peer) return -EINVAL;
    char peer[64];
    normalize_peer(raw_peer, peer, sizeof(peer));
    db_ensure_conv(ctx->db, peer, 0);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(ctx->db, "UPDATE conversations SET archived=? WHERE peer=?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int(st, 1, archived ? 1 : 0);
        sqlite3_bind_text(st, 2, peer, -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    sd_bus_emit_signal(ctx->bus, ctx->obj_path, DMAIL_MSG_IFACE,
                       "ConversationArchived", "sb", peer, archived ? 1 : 0);
    return sd_bus_reply_method_return(m, "");
}

/* FoundRow: (String peer, u64 id, bool outgoing, String text, i64 time, String state) => "(stbsxs)" */
static int m_search(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    const char *query = NULL;
    uint32_t limit = 50;
    (void)err;
    if (sd_bus_message_read(m, "su", &query, &limit) < 0 || !query) return -EINVAL;
    if (limit == 0 || limit > 200) limit = 50;

    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "(stbsxs)");
    if (r < 0) { sd_bus_message_unref(reply); return r; }

    char pat[256];
    snprintf(pat, sizeof(pat), "%%%s%%", query);
    sqlite3_stmt *st = NULL;
    const char *sql =
        "SELECT m.peer, m.id, m.outgoing, m.text, m.ts, m.state FROM messages m "
        "LEFT JOIN conversations c ON c.peer=m.peer "
        "WHERE COALESCE(c.blocked,0)=0 AND (m.text LIKE ? OR m.peer LIKE ?) "
        "ORDER BY m.id DESC LIMIT ?";
    if (sqlite3_prepare_v2(ctx->db, sql, -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, pat, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, pat, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 3, (int)limit);
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *peer = (const char *)sqlite3_column_text(st, 0);
            uint64_t id = (uint64_t)sqlite3_column_int64(st, 1);
            int outgoing = sqlite3_column_int(st, 2) != 0;
            const char *text = (const char *)sqlite3_column_text(st, 3);
            int64_t ts = sqlite3_column_int64(st, 4);
            const char *state = (const char *)sqlite3_column_text(st, 5);
            sd_bus_message_append(reply, "(stbsxs)",
                                  peer ? peer : "", id, outgoing,
                                  text ? text : "", ts, state ? state : "received");
        }
        sqlite3_finalize(st);
    }

    sd_bus_message_close_container(reply);
    r = sd_bus_send(ctx->bus, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int set_blocked_impl(sd_bus_message *m, struct matisse_telephony_ctx *ctx, int blocked) {
    const char *raw_peer = NULL;
    if (sd_bus_message_read(m, "s", &raw_peer) < 0 || !raw_peer) return -EINVAL;
    char peer[64];
    normalize_peer(raw_peer, peer, sizeof(peer));
    db_ensure_conv(ctx->db, peer, 0);
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(ctx->db, "UPDATE conversations SET blocked=? WHERE peer=?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int(st, 1, blocked ? 1 : 0);
        sqlite3_bind_text(st, 2, peer, -1, SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    if (!blocked) {
        if (sqlite3_prepare_v2(ctx->db, "UPDATE messages SET unread=0 WHERE peer=?", -1, &st, NULL) == SQLITE_OK) {
            sqlite3_bind_text(st, 1, peer, -1, SQLITE_TRANSIENT);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
    }
    sd_bus_emit_signal(ctx->bus, ctx->obj_path, DMAIL_MSG_IFACE, "BlockedChanged", "");
    return sd_bus_reply_method_return(m, "");
}

static int m_block(sd_bus_message *m, void *ud, sd_bus_error *err) {
    (void)err; return set_blocked_impl(m, ud, 1);
}
static int m_unblock(sd_bus_message *m, void *ud, sd_bus_error *err) {
    (void)err; return set_blocked_impl(m, ud, 0);
}

static int m_list_blocked(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    (void)err;
    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    sd_bus_message_open_container(reply, 'a', "s");
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(ctx->db, "SELECT peer FROM conversations WHERE blocked=1 ORDER BY peer", -1, &st, NULL) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            const char *peer = (const char *)sqlite3_column_text(st, 0);
            if (peer) sd_bus_message_append(reply, "s", peer);
        }
        sqlite3_finalize(st);
    }
    sd_bus_message_close_container(reply);
    r = sd_bus_send(ctx->bus, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int m_list_blocked_messages(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    uint64_t before = 0;
    uint32_t limit = 50;
    (void)err;
    if (sd_bus_message_read(m, "tu", &before, &limit) < 0) return -EINVAL;
    if (limit == 0 || limit > 200) limit = 50;
    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    sd_bus_message_open_container(reply, 'a', "(tssx)");
    sqlite3_stmt *st = NULL;
    const char *sql = before > 0
        ? "SELECT m.id, m.peer, m.text, m.ts FROM messages m JOIN conversations c ON c.peer=m.peer WHERE c.blocked=1 AND m.ts<? ORDER BY m.id DESC LIMIT ?"
        : "SELECT m.id, m.peer, m.text, m.ts FROM messages m JOIN conversations c ON c.peer=m.peer WHERE c.blocked=1 ORDER BY m.id DESC LIMIT ?";
    if (sqlite3_prepare_v2(ctx->db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (before > 0) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)before);
            sqlite3_bind_int(st, 2, (int)limit);
        } else {
            sqlite3_bind_int(st, 1, (int)limit);
        }
        while (sqlite3_step(st) == SQLITE_ROW) {
            sd_bus_message_append(reply, "(tssx)",
                                  (uint64_t)sqlite3_column_int64(st, 0),
                                  (const char *)sqlite3_column_text(st, 1),
                                  (const char *)sqlite3_column_text(st, 2),
                                  sqlite3_column_int64(st, 3));
        }
        sqlite3_finalize(st);
    }
    sd_bus_message_close_container(reply);
    r = sd_bus_send(ctx->bus, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int m_list_parts(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    uint64_t id = 0;
    (void)err;
    sd_bus_message_read(m, "t", &id);
    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    sd_bus_message_open_container(reply, 'a', "(sst)");
    sd_bus_message_close_container(reply);
    r = sd_bus_send(ctx->bus, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int m_list_conv_parts(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    const char *peer = NULL;
    (void)err;
    sd_bus_message_read(m, "s", &peer);
    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    sd_bus_message_open_container(reply, 'a', "(tusst)");
    sd_bus_message_close_container(reply);
    r = sd_bus_send(ctx->bus, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int m_open_part(sd_bus_message *m, void *ud, sd_bus_error *err) {
    (void)m; (void)ud;
    return sd_bus_error_set(err, SD_BUS_ERROR_INVALID_ARGS, "SMS has no attachment parts");
}

static const sd_bus_vtable g_messages_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("DeliveryReports", "b", p_delivery_reports, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_METHOD("SetDeliveryReports", "b", "", m_set_delivery_reports, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ListConversations", "", "a(ssxbu)", m_list_conversations, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ListArchivedConversations", "", "a(ssxbu)", m_list_archived_conversations, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ListMessages", "sxu", "a(tbsxs)", m_list_messages, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Send", "ss", "t", m_send, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("MarkRead", "s", "", m_mark_read, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Delete", "t", "", m_delete_msg, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("DeleteConversation", "s", "", m_delete_conv, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SetArchived", "sb", "", m_set_archived, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Search", "su", "a(stbsxs)", m_search, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Block", "s", "", m_block, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Unblock", "s", "", m_unblock, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ListBlocked", "", "as", m_list_blocked, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ListBlockedMessages", "tu", "a(tssx)", m_list_blocked_messages, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ListParts", "t", "a(sst)", m_list_parts, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ListConversationParts", "s", "a(tusst)", m_list_conv_parts, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("OpenPart", "tu", "h", m_open_part, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("MessageReceived", "ts", 0),
    SD_BUS_SIGNAL("MessageChanged", "ts", 0),
    SD_BUS_SIGNAL("ConversationRead", "s", 0),
    SD_BUS_SIGNAL("ConversationDeleted", "s", 0),
    SD_BUS_SIGNAL("ConversationArchived", "sb", 0),
    SD_BUS_SIGNAL("BlockedChanged", "", 0),
    SD_BUS_VTABLE_END
};

/* ---- org.dmail.Voice1 ---- */
static const char *mm_call_state_str(int32_t st) {
    switch (st) {
        case 1: return "dialing";
        case 2: return "alerting";
        case 3: return "incoming";
        case 4: return "active";
        case 5: return "held";
        case 6: return "waiting";
        case 7: return "ending";
        default: return "dialing";
    }
}

static struct active_call *find_call_by_path(struct matisse_telephony_ctx *ctx, const char *path) {
    for (int i = 0; i < MAX_ACTIVE_CALLS; i++)
        if (ctx->calls[i].used && strcmp(ctx->calls[i].mm_path, path) == 0)
            return &ctx->calls[i];
    return NULL;
}

static struct active_call *find_call_by_id(struct matisse_telephony_ctx *ctx, uint8_t id) {
    for (int i = 0; i < MAX_ACTIVE_CALLS; i++)
        if (ctx->calls[i].used && ctx->calls[i].id == id)
            return &ctx->calls[i];
    return NULL;
}

static struct active_call *alloc_call(struct matisse_telephony_ctx *ctx, const char *path,
                                      const char *number, const char *dir, const char *state) {
    struct active_call *c = find_call_by_path(ctx, path);
    if (c) return c;
    for (int i = 0; i < MAX_ACTIVE_CALLS; i++) {
        if (!ctx->calls[i].used) {
            c = &ctx->calls[i];
            memset(c, 0, sizeof(*c));
            c->used = true;
            if (ctx->next_call_id == 0) ctx->next_call_id = 1;
            c->id = ctx->next_call_id++;
            copy_str(c->mm_path, sizeof(c->mm_path), path);
            copy_str(c->number, sizeof(c->number), number);
            copy_str(c->direction, sizeof(c->direction), dir);
            copy_str(c->state, sizeof(c->state), state);
            c->started = now_unix();
            return c;
        }
    }
    return NULL;
}

static void emit_calls_changed(struct matisse_telephony_ctx *ctx) {
    sd_bus_emit_properties_changed(ctx->bus, ctx->obj_path, DMAIL_VOICE_IFACE, "Calls", NULL);
}

static void finalize_call(struct matisse_telephony_ctx *ctx, struct active_call *c, const char *outcome) {
    if (!c || !c->used) return;
    if (!c->logged) {
        c->logged = true;
        int64_t ended = now_unix();
        uint64_t log_id = db_insert_call(ctx->db, c->number, c->direction, outcome,
                                         c->started, c->connected, ended);
        if (log_id > 0)
            sd_bus_emit_signal(ctx->bus, ctx->obj_path, DMAIL_VOICE_IFACE,
                               "CallLogged", "t", log_id);
    }
    c->used = false;
    emit_calls_changed(ctx);
}

static void inspect_mm_call_and_track(struct matisse_telephony_ctx *ctx, const char *call_path) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    char number[64] = {0};
    int32_t dir_i = 2, st_i = 1;

    if (sd_bus_call_method(ctx->bus, MM_BUS_NAME, call_path,
                           "org.freedesktop.DBus.Properties", "GetAll",
                           &err, &reply, "s", MM_CALL_IFACE) >= 0) {
        if (sd_bus_message_enter_container(reply, 'a', "{sv}") >= 0) {
            while (sd_bus_message_enter_container(reply, 'e', "sv") > 0) {
                const char *k = NULL;
                if (sd_bus_message_read_basic(reply, 's', &k) > 0 && k) {
                    if (strcmp(k, "Number") == 0) {
                        if (sd_bus_message_enter_container(reply, 'v', "s") >= 0) {
                            const char *v = NULL;
                            if (sd_bus_message_read_basic(reply, 's', &v) > 0 && v)
                                copy_str(number, sizeof(number), v);
                            sd_bus_message_exit_container(reply);
                        } else sd_bus_message_skip(reply, "v");
                    } else if (strcmp(k, "Direction") == 0) {
                        if (sd_bus_message_enter_container(reply, 'v', "i") >= 0) {
                            sd_bus_message_read_basic(reply, 'i', &dir_i);
                            sd_bus_message_exit_container(reply);
                        } else sd_bus_message_skip(reply, "v");
                    } else if (strcmp(k, "State") == 0) {
                        if (sd_bus_message_enter_container(reply, 'v', "i") >= 0) {
                            sd_bus_message_read_basic(reply, 'i', &st_i);
                            sd_bus_message_exit_container(reply);
                        } else sd_bus_message_skip(reply, "v");
                    } else {
                        sd_bus_message_skip(reply, "v");
                    }
                }
                sd_bus_message_exit_container(reply);
            }
            sd_bus_message_exit_container(reply);
        }
        sd_bus_message_unref(reply);
    }
    sd_bus_error_free(&err);

    const char *dir = (dir_i == 1) ? "in" : "out";
    struct active_call *c = alloc_call(ctx, call_path, number, dir, mm_call_state_str(st_i));
    if (c) {
        if (st_i == 4 && c->connected == 0) c->connected = now_unix();
        emit_calls_changed(ctx);
    }
}

static int on_mm_call_added(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    const char *path = NULL;
    (void)err;
    if (sd_bus_message_read(m, "o", &path) < 0 || !path) return 0;
    inspect_mm_call_and_track(ctx, path);
    return 0;
}

static int on_mm_call_deleted(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    const char *path = NULL;
    (void)err;
    if (sd_bus_message_read(m, "o", &path) < 0 || !path) return 0;
    struct active_call *c = find_call_by_path(ctx, path);
    if (c) {
        const char *outcome = c->connected > 0 ? "answered"
                            : (strcmp(c->direction, "in") == 0 ? "missed" : "unanswered");
        finalize_call(ctx, c, outcome);
    }
    return 0;
}

static int on_mm_call_state_changed(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    const char *path = sd_bus_message_get_path(m);
    int32_t old_st = 0, new_st = 0;
    uint32_t reason = 0;
    (void)err;
    if (!path || sd_bus_message_read(m, "iiu", &old_st, &new_st, &reason) < 0)
        return 0;

    struct active_call *c = find_call_by_path(ctx, path);
    if (!c) {
        inspect_mm_call_and_track(ctx, path);
        c = find_call_by_path(ctx, path);
        if (!c) return 0;
    }

    if (new_st == 4 && c->connected == 0)
        c->connected = now_unix();
    if (new_st == 7) {
        const char *outcome = c->connected > 0 ? "answered"
                            : (strcmp(c->direction, "in") == 0 ? "missed" : "unanswered");
        finalize_call(ctx, c, outcome);
        char modem_path[128];
        if (find_modem_path(ctx->bus, modem_path, sizeof(modem_path))) {
            sd_bus_error derr = SD_BUS_ERROR_NULL;
            sd_bus_call_method(ctx->bus, MM_BUS_NAME, modem_path, MM_VOICE_IFACE,
                               "DeleteCall", &derr, NULL, "o", path);
            sd_bus_error_free(&derr);
        }
        return 0;
    }
    copy_str(c->state, sizeof(c->state), mm_call_state_str(new_st));
    emit_calls_changed(ctx);
    return 0;
}

static int p_calls(sd_bus *b, const char *p, const char *i, const char *pr,
                   sd_bus_message *reply, void *ud, sd_bus_error *e) {
    struct matisse_telephony_ctx *ctx = ud;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    int r = sd_bus_message_open_container(reply, 'a', "(ysssx)");
    if (r < 0) return r;
    for (int k = 0; k < MAX_ACTIVE_CALLS; k++) {
        if (!ctx->calls[k].used) continue;
        sd_bus_message_append(reply, "(ysssx)",
                              ctx->calls[k].id,
                              ctx->calls[k].number,
                              ctx->calls[k].direction,
                              ctx->calls[k].state,
                              ctx->calls[k].connected);
    }
    return sd_bus_message_close_container(reply);
}

static int m_dial(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    const char *raw_num = NULL;
    if (sd_bus_message_read(m, "s", &raw_num) < 0 || !raw_num)
        return sd_bus_error_set(err, SD_BUS_ERROR_INVALID_ARGS, "invalid number");
    char num[64];
    normalize_peer(raw_num, num, sizeof(num));
    if (!num[0])
        return sd_bus_error_set(err, SD_BUS_ERROR_INVALID_ARGS, "empty number");

    char modem_path[128];
    if (!find_modem_path(ctx->bus, modem_path, sizeof(modem_path)))
        return sd_bus_error_set(err, SD_BUS_ERROR_FAILED, "no modem found");

    sd_bus_error call_err = SD_BUS_ERROR_NULL;
    sd_bus_message *req = NULL, *reply = NULL;
    char call_path[128] = {0};

    int r = sd_bus_message_new_method_call(ctx->bus, &req, MM_BUS_NAME,
                                           modem_path, MM_VOICE_IFACE, "CreateCall");
    if (r >= 0) {
        sd_bus_message_open_container(req, 'a', "{sv}");
        sd_bus_message_append(req, "{sv}", "number", "s", num);
        sd_bus_message_close_container(req);
        r = sd_bus_call(ctx->bus, req, 10000000ULL, &call_err, &reply);
        sd_bus_message_unref(req);
    }
    if (r < 0) {
        int ret = sd_bus_error_setf(err, SD_BUS_ERROR_FAILED, "CreateCall failed: %s",
                                    call_err.message ? call_err.message : strerror(-r));
        sd_bus_error_free(&call_err);
        return ret;
    }
    const char *p = NULL;
    if (sd_bus_message_read_basic(reply, 'o', &p) > 0 && p)
        copy_str(call_path, sizeof(call_path), p);
    sd_bus_message_unref(reply);
    sd_bus_error_free(&call_err);

    struct active_call *c = alloc_call(ctx, call_path, num, "out", "dialing");
    uint8_t id = c ? c->id : 0;
    sd_bus_call_method(ctx->bus, MM_BUS_NAME, call_path, MM_CALL_IFACE, "Start", &call_err, NULL, "");
    sd_bus_error_free(&call_err);
    emit_calls_changed(ctx);
    return sd_bus_reply_method_return(m, "y", id);
}

static int call_simple_action(sd_bus_message *m, void *ud, sd_bus_error *err, const char *method) {
    struct matisse_telephony_ctx *ctx = ud;
    uint8_t id = 0;
    if (sd_bus_message_read(m, "y", &id) < 0) return -EINVAL;
    struct active_call *c = find_call_by_id(ctx, id);
    if (!c) return sd_bus_error_set(err, SD_BUS_ERROR_INVALID_ARGS, "unknown call id");
    sd_bus_error call_err = SD_BUS_ERROR_NULL;
    int r = sd_bus_call_method(ctx->bus, MM_BUS_NAME, c->mm_path, MM_CALL_IFACE,
                               method, &call_err, NULL, "");
    if (r < 0) {
        int ret = sd_bus_error_setf(err, SD_BUS_ERROR_FAILED, "%s failed: %s", method,
                                    call_err.message ? call_err.message : strerror(-r));
        sd_bus_error_free(&call_err);
        return ret;
    }
    sd_bus_error_free(&call_err);
    return sd_bus_reply_method_return(m, "");
}

static int m_answer(sd_bus_message *m, void *ud, sd_bus_error *err) { return call_simple_action(m, ud, err, "Accept"); }
static int m_hangup(sd_bus_message *m, void *ud, sd_bus_error *err) { return call_simple_action(m, ud, err, "Hangup"); }

static int m_send_dtmf(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    uint8_t id = 0;
    const char *digits = NULL;
    if (sd_bus_message_read(m, "ys", &id, &digits) < 0 || !digits) return -EINVAL;
    struct active_call *c = find_call_by_id(ctx, id);
    if (!c) return sd_bus_error_set(err, SD_BUS_ERROR_INVALID_ARGS, "unknown call id");
    sd_bus_error call_err = SD_BUS_ERROR_NULL;
    int r = sd_bus_call_method(ctx->bus, MM_BUS_NAME, c->mm_path, MM_CALL_IFACE,
                               "SendDtmf", &call_err, NULL, "s", digits);
    sd_bus_error_free(&call_err);
    if (r < 0) return sd_bus_error_set(err, SD_BUS_ERROR_FAILED, "SendDtmf failed");
    return sd_bus_reply_method_return(m, "");
}

static int m_hold(sd_bus_message *m, void *ud, sd_bus_error *err) {
    (void)m; (void)ud;
    return sd_bus_error_set(err, SD_BUS_ERROR_NOT_SUPPORTED, "Hold not supported by modem");
}

static int m_resume(sd_bus_message *m, void *ud, sd_bus_error *err) {
    (void)m; (void)ud;
    return sd_bus_error_set(err, SD_BUS_ERROR_NOT_SUPPORTED, "Resume not supported by modem");
}

static int m_list_call_log(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    uint64_t before = 0;
    uint32_t limit = 50;
    (void)err;
    if (sd_bus_message_read(m, "tu", &before, &limit) < 0) return -EINVAL;
    if (limit == 0 || limit > 200) limit = 50;

    sd_bus_message *reply = NULL;
    int r = sd_bus_message_new_method_return(m, &reply);
    if (r < 0) return r;
    sd_bus_message_open_container(reply, 'a', "(tsssxxx)");

    sqlite3_stmt *st = NULL;
    const char *sql = before > 0
        ? "SELECT id, number, direction, outcome, started, connected, ended FROM call_log WHERE id<? ORDER BY id DESC LIMIT ?"
        : "SELECT id, number, direction, outcome, started, connected, ended FROM call_log ORDER BY id DESC LIMIT ?";
    if (sqlite3_prepare_v2(ctx->db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (before > 0) {
            sqlite3_bind_int64(st, 1, (sqlite3_int64)before);
            sqlite3_bind_int(st, 2, (int)limit);
        } else {
            sqlite3_bind_int(st, 1, (int)limit);
        }
        while (sqlite3_step(st) == SQLITE_ROW) {
            sd_bus_message_append(reply, "(tsssxxx)",
                                  (uint64_t)sqlite3_column_int64(st, 0),
                                  (const char *)sqlite3_column_text(st, 1),
                                  (const char *)sqlite3_column_text(st, 2),
                                  (const char *)sqlite3_column_text(st, 3),
                                  sqlite3_column_int64(st, 4),
                                  sqlite3_column_int64(st, 5),
                                  sqlite3_column_int64(st, 6));
        }
        sqlite3_finalize(st);
    }

    sd_bus_message_close_container(reply);
    r = sd_bus_send(ctx->bus, reply, NULL);
    sd_bus_message_unref(reply);
    return r;
}

static int m_delete_logged_call(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct matisse_telephony_ctx *ctx = ud;
    uint64_t id = 0;
    (void)err;
    if (sd_bus_message_read(m, "t", &id) < 0) return -EINVAL;
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(ctx->db, "DELETE FROM call_log WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }
    sd_bus_emit_signal(ctx->bus, ctx->obj_path, DMAIL_VOICE_IFACE, "CallLogDeleted", "t", id);
    return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable g_voice_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Calls", "a(ysssx)", p_calls, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_METHOD("Dial", "s", "y", m_dial, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Answer", "y", "", m_answer, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Hangup", "y", "", m_hangup, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SendDtmf", "ys", "", m_send_dtmf, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Hold", "y", "", m_hold, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Resume", "y", "", m_resume, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ListCallLog", "tu", "a(tsssxxx)", m_list_call_log, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("DeleteLoggedCall", "t", "", m_delete_logged_call, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("CallLogged", "t", 0),
    SD_BUS_SIGNAL("CallLogDeleted", "t", 0),
    SD_BUS_VTABLE_END
};

int matisse_dmail_telephony_init(sd_bus *bus, sd_event *event,
                                 const char *obj_path,
                                 struct matisse_telephony_ctx **out) {
    struct matisse_telephony_ctx *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) return -ENOMEM;
    ctx->bus = bus;
    ctx->event = event;
    ctx->next_call_id = 1;
    copy_str(ctx->obj_path, sizeof(ctx->obj_path), obj_path);

    int r = init_db(ctx);
    if (r < 0) goto fail;

    r = sd_bus_add_object_vtable(bus, &ctx->msg_vtable_slot, obj_path,
                                 DMAIL_MSG_IFACE, g_messages_vtable, ctx);
    if (r < 0) goto fail;

    r = sd_bus_add_object_vtable(bus, &ctx->voice_vtable_slot, obj_path,
                                 DMAIL_VOICE_IFACE, g_voice_vtable, ctx);
    if (r < 0) goto fail;

    sd_bus_match_signal(bus, &ctx->sms_added_slot, MM_BUS_NAME, NULL,
                        MM_MESSAGING_IFACE, "Added", on_mm_sms_added, ctx);
    sd_bus_match_signal(bus, &ctx->call_added_slot, MM_BUS_NAME, NULL,
                        MM_VOICE_IFACE, "CallAdded", on_mm_call_added, ctx);
    sd_bus_match_signal(bus, &ctx->call_deleted_slot, MM_BUS_NAME, NULL,
                        MM_VOICE_IFACE, "CallDeleted", on_mm_call_deleted, ctx);
    sd_bus_match_signal(bus, &ctx->call_state_slot, MM_BUS_NAME, NULL,
                        MM_CALL_IFACE, "StateChanged", on_mm_call_state_changed, ctx);

    uint64_t now = 0;
    sd_event_now(event, CLOCK_MONOTONIC, &now);
    sd_event_add_time(event, &ctx->init_scan_timer, CLOCK_MONOTONIC,
                      now + 2000000ULL, 0, on_init_scan_timer, ctx);

    *out = ctx;
    fprintf(stderr, "matisse-dmail-telephony: serving %s & %s on %s\n",
            DMAIL_MSG_IFACE, DMAIL_VOICE_IFACE, obj_path);
    return 0;

fail:
    matisse_dmail_telephony_destroy(ctx);
    return r;
}

void matisse_dmail_telephony_destroy(struct matisse_telephony_ctx *ctx) {
    if (!ctx) return;
    if (ctx->init_scan_timer) sd_event_source_unref(ctx->init_scan_timer);
    if (ctx->call_state_slot) sd_bus_slot_unref(ctx->call_state_slot);
    if (ctx->call_deleted_slot) sd_bus_slot_unref(ctx->call_deleted_slot);
    if (ctx->call_added_slot) sd_bus_slot_unref(ctx->call_added_slot);
    if (ctx->sms_added_slot) sd_bus_slot_unref(ctx->sms_added_slot);
    if (ctx->voice_vtable_slot) sd_bus_slot_unref(ctx->voice_vtable_slot);
    if (ctx->msg_vtable_slot) sd_bus_slot_unref(ctx->msg_vtable_slot);
    if (ctx->db) sqlite3_close(ctx->db);
    free(ctx);
}
