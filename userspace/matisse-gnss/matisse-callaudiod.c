/*
 * matisse-callaudiod.c
 *
 * 在会话总线上提供轻量的 org.callaudio.CallAudio1 (/org/callaudio) 适配服务，
 * 桥接系统总线 org.matisse.VoiceAudio1 (/org/matisse/VoiceAudio)，
 * 同步 Active/Speaker/Muted/Volume/VolumeMax 供 Denial 原生 Calls 与音量键无缝工作。
 */

#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>

#define BUS_NAME   "org.callaudio"
#define OBJ_PATH   "/org/callaudio"
#define IFACE      "org.callaudio.CallAudio1"

#define VA_BUS     "org.matisse.VoiceAudio"
#define VA_PATH    "/org/matisse/VoiceAudio"
#define VA_IFACE   "org.matisse.VoiceAudio1"

struct ca_ctx {
    sd_bus   *user_bus;
    sd_bus   *sys_bus;
    sd_event *event;
    bool      active;
    uint32_t  volume;
    uint32_t  volume_max;
    bool      muted;
    bool      speaker;
};

static int set_sys_prop_async(struct ca_ctx *ctx, const char *prop, const char *sig, ...) {
    if (!ctx->sys_bus)
        return -ENODEV;
    sd_bus_message *m = NULL;
    int r = sd_bus_message_new_method_call(ctx->sys_bus, &m, VA_BUS, VA_PATH,
                                           "org.freedesktop.DBus.Properties", "Set");
    if (r < 0)
        return r;
    r = sd_bus_message_append(m, "ss", VA_IFACE, prop);
    if (r >= 0)
        r = sd_bus_message_open_container(m, 'v', sig);
    if (r >= 0) {
        va_list ap;
        va_start(ap, sig);
        if (strcmp(sig, "b") == 0) {
            int bv = va_arg(ap, int);
            r = sd_bus_message_append_basic(m, 'b', &bv);
        } else if (strcmp(sig, "u") == 0) {
            uint32_t uv = va_arg(ap, uint32_t);
            r = sd_bus_message_append_basic(m, 'u', &uv);
        }
        va_end(ap);
    }
    if (r >= 0)
        r = sd_bus_message_close_container(m);
    if (r >= 0)
        r = sd_bus_call_async(ctx->sys_bus, NULL, m, NULL, NULL, 0);
    sd_bus_message_unref(m);
    return r;
}

static void sync_initial_from_sys(struct ca_ctx *ctx) {
    if (!ctx->sys_bus)
        return;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int b = 0;
    uint32_t u = 0;
    if (sd_bus_get_property_trivial(ctx->sys_bus, VA_BUS, VA_PATH, VA_IFACE, "Active", &err, 'b', &b) >= 0)
        ctx->active = b != 0;
    sd_bus_error_free(&err);
    if (sd_bus_get_property_trivial(ctx->sys_bus, VA_BUS, VA_PATH, VA_IFACE, "Speaker", &err, 'b', &b) >= 0)
        ctx->speaker = b != 0;
    sd_bus_error_free(&err);
    if (sd_bus_get_property_trivial(ctx->sys_bus, VA_BUS, VA_PATH, VA_IFACE, "Muted", &err, 'b', &b) >= 0)
        ctx->muted = b != 0;
    sd_bus_error_free(&err);
    if (sd_bus_get_property_trivial(ctx->sys_bus, VA_BUS, VA_PATH, VA_IFACE, "Volume", &err, 'u', &u) >= 0)
        ctx->volume = u;
    sd_bus_error_free(&err);
    if (sd_bus_get_property_trivial(ctx->sys_bus, VA_BUS, VA_PATH, VA_IFACE, "VolumeMax", &err, 'u', &u) >= 0 && u > 0)
        ctx->volume_max = u;
    sd_bus_error_free(&err);
}

static int on_va_props_changed(sd_bus_message *m, void *ud, sd_bus_error *e) {
    struct ca_ctx *ctx = ud;
    const char *iface = NULL;
    (void)e;
    if (sd_bus_message_read(m, "s", &iface) < 0 || !iface || strcmp(iface, VA_IFACE) != 0)
        return 0;
    if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0)
        return 0;

    bool c_active = false, c_spk = false, c_mute = false, c_vol = false;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        const char *key = NULL;
        if (sd_bus_message_read(m, "s", &key) < 0 || !key) {
            sd_bus_message_exit_container(m);
            continue;
        }
        if (strcmp(key, "Active") == 0) {
            int v = 0;
            if (sd_bus_message_read(m, "v", "b", &v) >= 0 && ctx->active != (v != 0)) {
                ctx->active = v != 0;
                c_active = true;
            }
        } else if (strcmp(key, "Speaker") == 0) {
            int v = 0;
            if (sd_bus_message_read(m, "v", "b", &v) >= 0 && ctx->speaker != (v != 0)) {
                ctx->speaker = v != 0;
                c_spk = true;
            }
        } else if (strcmp(key, "Muted") == 0) {
            int v = 0;
            if (sd_bus_message_read(m, "v", "b", &v) >= 0 && ctx->muted != (v != 0)) {
                ctx->muted = v != 0;
                c_mute = true;
            }
        } else if (strcmp(key, "Volume") == 0) {
            uint32_t v = 0;
            if (sd_bus_message_read(m, "v", "u", &v) >= 0 && ctx->volume != v) {
                ctx->volume = v;
                c_vol = true;
            }
        } else {
            sd_bus_message_skip(m, "v");
        }
        sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);

    if (c_active) sd_bus_emit_properties_changed(ctx->user_bus, OBJ_PATH, IFACE, "Active", NULL);
    if (c_spk)    sd_bus_emit_properties_changed(ctx->user_bus, OBJ_PATH, IFACE, "Speaker", NULL);
    if (c_mute)   sd_bus_emit_properties_changed(ctx->user_bus, OBJ_PATH, IFACE, "Muted", NULL);
    if (c_vol)    sd_bus_emit_properties_changed(ctx->user_bus, OBJ_PATH, IFACE, "Volume", NULL);
    return 0;
}

static int p_get_active(sd_bus *b, const char *p, const char *i, const char *pr,
                        sd_bus_message *reply, void *ud, sd_bus_error *e) {
    struct ca_ctx *ctx = ud;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "b", ctx->active ? 1 : 0);
}

static int p_get_volume_max(sd_bus *b, const char *p, const char *i, const char *pr,
                            sd_bus_message *reply, void *ud, sd_bus_error *e) {
    struct ca_ctx *ctx = ud;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "u", ctx->volume_max);
}

static int p_get_volume(sd_bus *b, const char *p, const char *i, const char *pr,
                        sd_bus_message *reply, void *ud, sd_bus_error *e) {
    struct ca_ctx *ctx = ud;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "u", ctx->volume);
}

static int p_set_volume(sd_bus *b, const char *p, const char *i, const char *pr,
                        sd_bus_message *value, void *ud, sd_bus_error *e) {
    struct ca_ctx *ctx = ud;
    uint32_t v = 0;
    (void)p;(void)i;(void)pr;(void)e;
    if (sd_bus_message_read(value, "u", &v) < 0)
        return -EINVAL;
    if (v > ctx->volume_max)
        v = ctx->volume_max;
    if (v != ctx->volume) {
        ctx->volume = v;
        set_sys_prop_async(ctx, "Volume", "u", v);
        sd_bus_emit_properties_changed(b, OBJ_PATH, IFACE, "Volume", NULL);
    }
    return 0;
}

static int p_get_muted(sd_bus *b, const char *p, const char *i, const char *pr,
                       sd_bus_message *reply, void *ud, sd_bus_error *e) {
    struct ca_ctx *ctx = ud;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "b", ctx->muted ? 1 : 0);
}

static int p_set_muted(sd_bus *b, const char *p, const char *i, const char *pr,
                       sd_bus_message *value, void *ud, sd_bus_error *e) {
    struct ca_ctx *ctx = ud;
    int v = 0;
    (void)p;(void)i;(void)pr;(void)e;
    if (sd_bus_message_read(value, "b", &v) < 0)
        return -EINVAL;
    ctx->muted = v != 0;
    set_sys_prop_async(ctx, "Muted", "b", ctx->muted ? 1 : 0);
    int rc = system(ctx->muted
        ? "wpctl set-mute @DEFAULT_AUDIO_SOURCE@ 1 >/dev/null 2>&1"
        : "wpctl set-mute @DEFAULT_AUDIO_SOURCE@ 0 >/dev/null 2>&1");
    (void)rc;
    sd_bus_emit_properties_changed(b, OBJ_PATH, IFACE, "Muted", NULL);
    return 0;
}

static int p_get_speaker(sd_bus *b, const char *p, const char *i, const char *pr,
                         sd_bus_message *reply, void *ud, sd_bus_error *e) {
    struct ca_ctx *ctx = ud;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "b", ctx->speaker ? 1 : 0);
}

static int p_set_speaker(sd_bus *b, const char *p, const char *i, const char *pr,
                         sd_bus_message *value, void *ud, sd_bus_error *e) {
    struct ca_ctx *ctx = ud;
    int v = 0;
    (void)p;(void)i;(void)pr;(void)e;
    if (sd_bus_message_read(value, "b", &v) < 0)
        return -EINVAL;
    ctx->speaker = v != 0;
    set_sys_prop_async(ctx, "Speaker", "b", ctx->speaker ? 1 : 0);
    sd_bus_emit_properties_changed(b, OBJ_PATH, IFACE, "Speaker", NULL);
    return 0;
}

static const sd_bus_vtable g_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Active", "b", p_get_active, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("VolumeMax", "u", p_get_volume_max, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_WRITABLE_PROPERTY("Volume", "u", p_get_volume, p_set_volume, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_WRITABLE_PROPERTY("Muted", "b", p_get_muted, p_set_muted, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_WRITABLE_PROPERTY("Speaker", "b", p_get_speaker, p_set_speaker, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_VTABLE_END
};

static int on_exit_sig(sd_event_source *s, const struct signalfd_siginfo *si, void *ud) {
    (void)s; (void)si;
    sd_event_exit(((struct ca_ctx *)ud)->event, 0);
    return 0;
}

int main(void) {
    struct ca_ctx ctx = {
        .active = false,
        .volume = 12,
        .volume_max = 15,
        .muted = false,
        .speaker = false,
    };
    sd_bus_slot *slot = NULL, *sys_match = NULL;
    sd_event_source *s1 = NULL, *s2 = NULL;

    int r = sd_event_default(&ctx.event);
    if (r < 0) return 1;
    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGTERM);
    sigaddset(&ss, SIGINT);
    sigprocmask(SIG_BLOCK, &ss, NULL);
    sd_event_add_signal(ctx.event, &s1, SIGTERM, on_exit_sig, &ctx);
    sd_event_add_signal(ctx.event, &s2, SIGINT, on_exit_sig, &ctx);

    r = sd_bus_open_user(&ctx.user_bus);
    if (r < 0) {
        fprintf(stderr, "matisse-callaudiod: sd_bus_open_user failed: %s\n", strerror(-r));
        return 1;
    }
    if (sd_bus_open_system(&ctx.sys_bus) >= 0) {
        sync_initial_from_sys(&ctx);
        sd_bus_match_signal(ctx.sys_bus, &sys_match, VA_BUS, VA_PATH,
                            "org.freedesktop.DBus.Properties", "PropertiesChanged",
                            on_va_props_changed, &ctx);
        sd_bus_attach_event(ctx.sys_bus, ctx.event, 0);
    } else {
        fprintf(stderr, "matisse-callaudiod: warning: cannot open system bus\n");
    }

    r = sd_bus_add_object_vtable(ctx.user_bus, &slot, OBJ_PATH, IFACE, g_vtable, &ctx);
    if (r < 0) {
        fprintf(stderr, "matisse-callaudiod: vtable failed: %s\n", strerror(-r));
        return 1;
    }
    r = sd_bus_request_name(ctx.user_bus, BUS_NAME, 0);
    if (r < 0) {
        fprintf(stderr, "matisse-callaudiod: request_name failed: %s\n", strerror(-r));
        return 1;
    }
    r = sd_bus_attach_event(ctx.user_bus, ctx.event, 0);
    if (r < 0) return 1;

    fprintf(stderr, "matisse-callaudiod: serving %s %s %s (bridged to %s)\n",
            BUS_NAME, OBJ_PATH, IFACE, VA_BUS);
    sd_event_loop(ctx.event);

    sd_event_source_unref(s1);
    sd_event_source_unref(s2);
    sd_bus_slot_unref(sys_match);
    sd_bus_slot_unref(slot);
    if (ctx.sys_bus) sd_bus_flush_close_unref(ctx.sys_bus);
    sd_bus_flush_close_unref(ctx.user_bus);
    sd_event_unref(ctx.event);
    return 0;
}
