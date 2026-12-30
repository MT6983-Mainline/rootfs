/*
 * matisse-voiceaudiod.c
 *
 * MT6983 (Redmi K50 Pro / matisse) 纯事件驱动 VoLTE/语音音频守护进程。
 * 接管 /dev/ccci_aud (MTK Gen98 SpeechMessengerNormal 协议)、
 * ALSA kcontrols (MD1_TO_I2S3 / ADDA_UL_TO_MD1 / Right TFA Profile)
 * 及 Hostless_Speech PCM (hw:0,33)，并监听 ModemManager 通话状态自动开关语音通路。
 * 对外在系统总线提供 org.matisse.VoiceAudio1 (/org/matisse/VoiceAudio)。
 */

#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>
#include <time.h>
#include <unistd.h>

#define BUS_NAME       "org.matisse.VoiceAudio"
#define OBJ_PATH       "/org/matisse/VoiceAudio"
#define IFACE          "org.matisse.VoiceAudio1"

#define CCCI_AUD_DEV   "/dev/ccci_aud"
#define CCCI_PCM_TX    5U
#define SYNC_AP2MD     0xA2A2U
#define SYNC_MD2AP     0x1234U

/* Speech 消息 ID (源自原厂 audio.primary.mediatek.so 反汇编) */
#define MSG_M2A_MD_ALIVE       0xAFA0U
#define MSG_A2M_MD_ALIVE_ACK   0x2FA0U
#define MSG_A2M_SPH_ON         0x2F20U
#define MSG_M2A_SPH_ON_ACK     0xAF20U
#define MSG_A2M_SPH_OFF        0x2F21U
#define MSG_M2A_SPH_OFF_ACK    0xAF21U
#define MSG_A2M_SPH_DEV_CHANGE 0x2F2BU
#define MSG_M2A_SPH_DEV_ACK    0xAF2BU
#define MSG_A2M_UL_MUTE        0x2F02U
#define MSG_A2M_DL_MUTE        0x2F03U
#define MSG_A2M_DL_GAIN        0x2F00U
#define MSG_A2M_UL_GAIN        0x2F01U
#define MSG_A2M_UL_SRC_MUTE    0x2F08U

#define SPH_DATA_TYPE_INFO     0x0019U
#define SPH_INFO_SIZE          0x0080U
#define SPH_RATE_48K_ENUM      3U
#define SPH_PATH_HANDSET       0U
#define SPH_PATH_SPEAKER       2U

#define ALSA_CARD              "hw:0"
#define ALSA_HOSTLESS_SPEECH   "hw:0,33"
#define MAX_CALLS              8

/* ModemManager Call 状态枚举 */
#define MM_CALL_STATE_UNKNOWN     0
#define MM_CALL_STATE_DIALING     1
#define MM_CALL_STATE_RINGING_OUT 2
#define MM_CALL_STATE_RINGING_IN  3
#define MM_CALL_STATE_ACTIVE      4
#define MM_CALL_STATE_HELD        5
#define MM_CALL_STATE_WAITING     6
#define MM_CALL_STATE_TERMINATED  7

struct call_entry {
    bool used;
    char path[128];
    int32_t state;
};

struct va_ctx {
    sd_bus          *bus;
    sd_event        *event;
    sd_event_source *aud_io;
    sd_event_source *aud_retry_timer;
    sd_event_source *mm_scan_timer;
    int              aud_fd;

    snd_pcm_t       *pcm_pb;
    snd_pcm_t       *pcm_cap;

    bool             modem_alive;
    bool             active;
    bool             speaker;
    bool             muted;
    uint32_t         volume;
    uint32_t         volume_max;
    uint16_t         md_head_ver;
    uint16_t         md_ver;

    struct call_entry calls[MAX_CALLS];
};

static inline void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static inline void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static inline uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---------- ALSA kcontrol 辅助 ---------- */

static int ctl_set_int(snd_ctl_t *ctl, const char *name, long val) {
    snd_ctl_elem_id_t *id;
    snd_ctl_elem_info_t *info;
    snd_ctl_elem_value_t *ev;
    int r;

    snd_ctl_elem_id_alloca(&id);
    snd_ctl_elem_info_alloca(&info);
    snd_ctl_elem_value_alloca(&ev);

    snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
    snd_ctl_elem_id_set_name(id, name);
    snd_ctl_elem_info_set_id(info, id);
    r = snd_ctl_elem_info(ctl, info);
    if (r < 0)
        return r;

    snd_ctl_elem_value_set_id(ev, id);
    snd_ctl_elem_type_t t = snd_ctl_elem_info_get_type(info);
    if (t == SND_CTL_ELEM_TYPE_BOOLEAN)
        snd_ctl_elem_value_set_boolean(ev, 0, val ? 1 : 0);
    else if (t == SND_CTL_ELEM_TYPE_INTEGER)
        snd_ctl_elem_value_set_integer(ev, 0, val);
    else if (t == SND_CTL_ELEM_TYPE_ENUMERATED)
        snd_ctl_elem_value_set_enumerated(ev, 0, (unsigned int)val);
    else
        return -EINVAL;

    return snd_ctl_elem_write(ctl, ev);
}

static int ctl_set_enum_str(snd_ctl_t *ctl, const char *name, const char *item_name) {
    snd_ctl_elem_id_t *id;
    snd_ctl_elem_info_t *info;
    snd_ctl_elem_value_t *ev;
    int r;

    snd_ctl_elem_id_alloca(&id);
    snd_ctl_elem_info_alloca(&info);
    snd_ctl_elem_value_alloca(&ev);

    snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
    snd_ctl_elem_id_set_name(id, name);
    snd_ctl_elem_info_set_id(info, id);
    r = snd_ctl_elem_info(ctl, info);
    if (r < 0)
        return r;

    unsigned int items = snd_ctl_elem_info_get_items(info);
    for (unsigned int i = 0; i < items; i++) {
        snd_ctl_elem_info_set_item(info, i);
        if (snd_ctl_elem_info(ctl, info) < 0)
            continue;
        const char *cur = snd_ctl_elem_info_get_item_name(info);
        if (cur && strcmp(cur, item_name) == 0) {
            snd_ctl_elem_value_set_id(ev, id);
            snd_ctl_elem_value_set_enumerated(ev, 0, i);
            return snd_ctl_elem_write(ctl, ev);
        }
    }
    return -ENOENT;
}

static void ctl_try_int(snd_ctl_t *ctl, const char *name, long val) {
    int r = ctl_set_int(ctl, name, val);
    if (r < 0)
        fprintf(stderr, "matisse-voiceaudiod: ctl '%s'=%ld failed: %s\n", name, val, snd_strerror(r));
}

static void ctl_try_enum(snd_ctl_t *ctl, const char *name, const char *val) {
    int r = ctl_set_enum_str(ctl, name, val);
    if (r < 0)
        fprintf(stderr, "matisse-voiceaudiod: ctl '%s'='%s' failed: %s\n", name, val, snd_strerror(r));
}

static void ctl_set_md_version(uint16_t head_ver, uint16_t ver) {
    snd_ctl_t *ctl = NULL;
    if (snd_ctl_open(&ctl, ALSA_CARD, 0) < 0)
        return;
    ctl_set_int(ctl, "Speech_MD_HeadVersion", head_ver);
    ctl_set_int(ctl, "Speech_MD_Version", ver);
    snd_ctl_close(ctl);
}

static void apply_alsa_tfa_profile(bool speaker) {
    snd_ctl_t *ctl = NULL;
    if (snd_ctl_open(&ctl, ALSA_CARD, 0) < 0) {
        fprintf(stderr, "matisse-voiceaudiod: snd_ctl_open failed for tfa profile\n");
        return;
    }
    ctl_try_enum(ctl, "Right TFA Profile", speaker ? "stereo" : "handset");
    snd_ctl_close(ctl);
    fprintf(stderr, "matisse-voiceaudiod: Right TFA Profile -> %s\n", speaker ? "stereo" : "handset");
}

static void apply_alsa_call_routes(bool enable, bool speaker) {
    snd_ctl_t *ctl = NULL;
    if (snd_ctl_open(&ctl, ALSA_CARD, 0) < 0) {
        fprintf(stderr, "matisse-voiceaudiod: snd_ctl_open failed\n");
        return;
    }
    if (enable) {
        ctl_try_enum(ctl, "Right TFA Profile", speaker ? "stereo" : "handset");
        ctl_try_int(ctl, "I2S3_CH1 PCM_2_CAP_CH1", 1);
        ctl_try_int(ctl, "I2S3_CH2 PCM_2_CAP_CH1", 1);
        ctl_try_enum(ctl, "MISO0_MUX", "UL1_CH1");
        ctl_try_enum(ctl, "MISO1_MUX", "UL1_CH1");
        ctl_try_enum(ctl, "ADC_L_Mux", "Left Preamplifier");
        ctl_try_enum(ctl, "PGA_L_Mux", "AIN0");
        ctl_try_int(ctl, "PGA1 Volume", 3);
        ctl_try_int(ctl, "PCM_2_PB_CH1 ADDA_UL_CH1", 1);
        ctl_try_int(ctl, "PCM_2_PB_CH2 ADDA_UL_CH1", 1);
        ctl_set_int(ctl, "Speech_MD_Status", 1);
    } else {
        ctl_try_int(ctl, "I2S3_CH1 PCM_2_CAP_CH1", 0);
        ctl_try_int(ctl, "I2S3_CH2 PCM_2_CAP_CH1", 0);
        ctl_try_int(ctl, "PCM_2_PB_CH1 ADDA_UL_CH1", 0);
        ctl_try_int(ctl, "PCM_2_PB_CH2 ADDA_UL_CH1", 0);
        ctl_try_enum(ctl, "Right TFA Profile", "stereo");
        ctl_set_int(ctl, "Speech_MD_Status", 0);
    }
    snd_ctl_close(ctl);
}

/* ---------- Hostless_Speech PCM (hw:0,33) ---------- */

static int open_and_start_pcm(snd_pcm_t **out, snd_pcm_stream_t stream, const char *label) {
    snd_pcm_t *pcm = NULL;
    snd_pcm_hw_params_t *hw = NULL;
    snd_pcm_format_t fmts[2] = { SND_PCM_FORMAT_S16_LE, SND_PCM_FORMAT_S32_LE };
    int r = -EINVAL;

    r = snd_pcm_open(&pcm, ALSA_HOSTLESS_SPEECH, stream, SND_PCM_NONBLOCK);
    if (r < 0) {
        fprintf(stderr, "matisse-voiceaudiod: snd_pcm_open(%s %s) failed: %s\n",
                ALSA_HOSTLESS_SPEECH, label, snd_strerror(r));
        return r;
    }

    snd_pcm_hw_params_alloca(&hw);
    for (int i = 0; i < 2; i++) {
        r = snd_pcm_hw_params_any(pcm, hw);
        if (r < 0)
            continue;
        r = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
        if (r < 0)
            continue;
        r = snd_pcm_hw_params_set_format(pcm, hw, fmts[i]);
        if (r < 0)
            continue;
        unsigned int rate = 48000;
        r = snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, NULL);
        if (r < 0)
            continue;
        r = snd_pcm_hw_params_set_channels(pcm, hw, 2);
        if (r < 0)
            continue;
        snd_pcm_uframes_t period = 1024;
        snd_pcm_uframes_t buffer = 4096;
        snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL);
        snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer);
        r = snd_pcm_hw_params(pcm, hw);
        if (r == 0) {
            fprintf(stderr, "matisse-voiceaudiod: %s hw_params ok (fmt=%s rate=%u ch=2 period=%lu buf=%lu)\n",
                    label, snd_pcm_format_name(fmts[i]), rate,
                    (unsigned long)period, (unsigned long)buffer);
            break;
        }
    }
    if (r < 0) {
        fprintf(stderr, "matisse-voiceaudiod: %s hw_params failed: %s\n", label, snd_strerror(r));
        snd_pcm_close(pcm);
        return r;
    }

    {
        snd_pcm_sw_params_t *sw = NULL;
        snd_pcm_uframes_t boundary = 0;
        snd_pcm_sw_params_alloca(&sw);
        if (snd_pcm_sw_params_current(pcm, sw) == 0) {
            snd_pcm_sw_params_get_boundary(sw, &boundary);
            snd_pcm_sw_params_set_start_threshold(pcm, sw, 1);
            if (boundary > 0)
                snd_pcm_sw_params_set_stop_threshold(pcm, sw, boundary);
            snd_pcm_sw_params_set_silence_threshold(pcm, sw, 0);
            snd_pcm_sw_params_set_silence_size(pcm, sw, 0);
            int swr = snd_pcm_sw_params(pcm, sw);
            fprintf(stderr, "matisse-voiceaudiod: %s sw_params rc=%d boundary=%lu\n",
                    label, swr, (unsigned long)boundary);
        } else {
            fprintf(stderr, "matisse-voiceaudiod: %s sw_params_current failed\n", label);
        }
    }

    r = snd_pcm_prepare(pcm);
    if (r < 0) {
        fprintf(stderr, "matisse-voiceaudiod: %s prepare failed: %s\n", label, snd_strerror(r));
        snd_pcm_close(pcm);
        return r;
    }
    r = snd_pcm_start(pcm);
    if (r < 0) {
        fprintf(stderr, "matisse-voiceaudiod: %s start failed: %s\n", label, snd_strerror(r));
        snd_pcm_close(pcm);
        return r;
    }
    *out = pcm;
    return 0;
}

static void close_pcm(snd_pcm_t **p, const char *label) {
    if (*p) {
        snd_pcm_drop(*p);
        snd_pcm_close(*p);
        *p = NULL;
        fprintf(stderr, "matisse-voiceaudiod: %s closed\n", label);
    }
}

/* ---------- /dev/ccci_aud Speech 协议 ---------- */

static int aud_send_mailbox(struct va_ctx *ctx, uint16_t msg_id, uint16_t param16, uint32_t param32) {
    if (ctx->aud_fd < 0) {
        fprintf(stderr, "matisse-voiceaudiod: aud_fd not open, skip mailbox 0x%04x\n", msg_id);
        return -ENODEV;
    }
    uint8_t buf[16];
    memset(buf, 0, sizeof(buf));
    put_le32(&buf[0], 0xFFFFFFFFU);
    put_le16(&buf[4], param16);
    put_le16(&buf[6], msg_id);
    put_le32(&buf[8], CCCI_PCM_TX);
    put_le32(&buf[12], param32);

    ssize_t n = write(ctx->aud_fd, buf, sizeof(buf));
    if (n != (ssize_t)sizeof(buf)) {
        fprintf(stderr, "matisse-voiceaudiod: TX mailbox 0x%04x failed: n=%zd err=%s\n",
                msg_id, n, strerror(errno));
        return -EIO;
    }
    fprintf(stderr, "matisse-voiceaudiod: TX mailbox msg=0x%04x p16=0x%04x p32=0x%08x\n",
            msg_id, param16, param32);
    return 0;
}

static int aud_send_payload(struct va_ctx *ctx, uint16_t msg_id, uint16_t data_type,
                            const uint8_t *payload, uint16_t payload_size) {
    if (ctx->aud_fd < 0) {
        fprintf(stderr, "matisse-voiceaudiod: aud_fd not open, skip payload 0x%04x\n", msg_id);
        return -ENODEV;
    }
    uint16_t total_len = (uint16_t)(16 + 6 + payload_size);
    uint16_t ccci_len = (uint16_t)(payload_size + 6);
    uint8_t buf[512];
    if (total_len > sizeof(buf))
        return -EINVAL;
    memset(buf, 0, total_len);
    put_le32(&buf[0], 0U);
    put_le32(&buf[4], ccci_len);
    put_le32(&buf[8], CCCI_PCM_TX);
    put_le16(&buf[12], ccci_len);
    put_le16(&buf[14], msg_id);
    put_le16(&buf[16], SYNC_AP2MD);
    put_le16(&buf[18], data_type);
    put_le16(&buf[20], payload_size);
    if (payload && payload_size > 0)
        memcpy(&buf[22], payload, payload_size);

    ssize_t n = write(ctx->aud_fd, buf, total_len);
    if (n != (ssize_t)total_len) {
        fprintf(stderr, "matisse-voiceaudiod: TX payload 0x%04x failed: n=%zd/%u err=%s\n",
                msg_id, n, total_len, strerror(errno));
        return -EIO;
    }
    fprintf(stderr, "matisse-voiceaudiod: TX payload msg=0x%04x type=0x%04x size=%u\n",
            msg_id, data_type, payload_size);
    return 0;
}

static void build_sph_info(uint8_t out[SPH_INFO_SIZE], bool speaker) {
    memset(out, 0, SPH_INFO_SIZE);
    out[0] = 0;                                   /* app: 正常语音通话 */
    out[1] = 0;                                   /* bt: 无 BT */
    out[2] = SPH_RATE_48K_ENUM;                   /* rate_enum: 48000 Hz */
    out[3] = 0;                                   /* opendsp: 0 */
    out[4] = speaker ? SPH_PATH_SPEAKER : SPH_PATH_HANDSET;
    out[5] = 0;                                   /* param_emi_valid: 0 */
    put_le16(&out[18], 0x0000U);                  /* enh_dynamic_ctrl: 无EMI增强参数时关闭DMNR避免抵消单麦复制人声 */
    out[84] = 2;                                  /* smartpa_config: 双 TFA9874 */
}

static void apply_voice_gains_and_mutes(struct va_ctx *ctx);

static int16_t volume_to_qdb(uint32_t vol) {
    if (vol == 0)
        return -256;
    if (vol > 15)
        vol = 15;
    return (int16_t)(-((int)(15 - vol) * 12));
}

static void handle_aud_packet(struct va_ctx *ctx, const uint8_t *buf, ssize_t n) {
    if (n < 16) {
        fprintf(stderr, "matisse-voiceaudiod: RX short packet %zd bytes\n", n);
        return;
    }
    uint32_t data0 = get_le32(&buf[0]);
    uint32_t data1 = get_le32(&buf[4]);
    uint32_t ch = get_le32(&buf[8]);
    uint32_t resv = get_le32(&buf[12]);

    if (data0 == 0xFFFFFFFFU) {
        uint16_t msg_id = (uint16_t)((data1 >> 16) & 0xFFFFU);
        uint16_t param16 = (uint16_t)(data1 & 0xFFFFU);
        fprintf(stderr, "matisse-voiceaudiod: RX mailbox msg=0x%04x p16=0x%04x p32=0x%08x ch=%u\n",
                msg_id, param16, resv, ch);
        if (msg_id == MSG_M2A_SPH_ON_ACK) {
            fprintf(stderr, "matisse-voiceaudiod: ACK SPH_ON (0x%04x)\n", msg_id);
            if (ctx->active)
                apply_voice_gains_and_mutes(ctx);
        }
        else if (msg_id == MSG_M2A_SPH_OFF_ACK)
            fprintf(stderr, "matisse-voiceaudiod: ACK SPH_OFF (0x%04x)\n", msg_id);
        else if (msg_id == MSG_M2A_SPH_DEV_ACK)
            fprintf(stderr, "matisse-voiceaudiod: ACK SPH_DEV_CHANGE (0x%04x)\n", msg_id);
        return;
    }

    uint16_t msg_id = (uint16_t)((resv >> 16) & 0xFFFFU);
    uint16_t sync = (n >= 18) ? get_le16(&buf[16]) : 0;
    uint16_t dtype = (n >= 20) ? get_le16(&buf[18]) : 0;
    uint16_t dsize = (n >= 22) ? get_le16(&buf[20]) : 0;

    fprintf(stderr, "matisse-voiceaudiod: RX payload %zdB msg=0x%04x sync=0x%04x type=0x%04x dsize=%u ch=%u\n",
            n, msg_id, sync, dtype, dsize, ch);

    if (msg_id == MSG_M2A_MD_ALIVE && sync == SYNC_MD2AP) {
        if (n >= 26) {
            ctx->md_head_ver = get_le16(&buf[22]);
            ctx->md_ver = get_le16(&buf[24]);
            fprintf(stderr, "matisse-voiceaudiod: M2A_MD_ALIVE head_ver=0x%04x ver=0x%04x\n",
                    ctx->md_head_ver, ctx->md_ver);
            ctl_set_md_version(ctx->md_head_ver, ctx->md_ver);
        }
        aud_send_mailbox(ctx, MSG_A2M_MD_ALIVE_ACK, 0, 0);
        if (!ctx->modem_alive) {
            ctx->modem_alive = true;
            if (ctx->bus)
                sd_bus_emit_properties_changed(ctx->bus, OBJ_PATH, IFACE, "ModemAlive", NULL);
        }
    }
}

static void drain_aud_fd(struct va_ctx *ctx, int wait_ms) {
    if (ctx->aud_fd < 0)
        return;
    if (wait_ms > 0) {
        struct pollfd pfd = { .fd = ctx->aud_fd, .events = POLLIN };
        poll(&pfd, 1, wait_ms);
    }
    uint8_t buf[4096];
    for (int i = 0; i < 16; i++) {
        ssize_t n = read(ctx->aud_fd, buf, sizeof(buf));
        if (n > 0) {
            handle_aud_packet(ctx, buf, n);
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            break;
        break;
    }
}

static int schedule_aud_open(struct va_ctx *ctx, uint64_t delay_ms);

static int on_aud_io(sd_event_source *s, int fd, uint32_t revents, void *ud) {
    struct va_ctx *ctx = ud;
    (void)s;
    if (revents & (EPOLLERR | EPOLLHUP)) {
        fprintf(stderr, "matisse-voiceaudiod: /dev/ccci_aud HUP/ERR, reopening\n");
        ctx->aud_io = sd_event_source_unref(ctx->aud_io);
        close(ctx->aud_fd);
        ctx->aud_fd = -1;
        schedule_aud_open(ctx, 1000);
        return 0;
    }
    uint8_t buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            handle_aud_packet(ctx, buf, n);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else if (n == 0) {
            break;
        } else {
            fprintf(stderr, "matisse-voiceaudiod: read /dev/ccci_aud err: %s\n", strerror(errno));
            break;
        }
    }
    return 0;
}

static int try_open_aud(struct va_ctx *ctx) {
    if (ctx->aud_fd >= 0)
        return 0;
    int fd = open(CCCI_AUD_DEV, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    ctx->aud_fd = fd;
    int r = sd_event_add_io(ctx->event, &ctx->aud_io, fd, EPOLLIN, on_aud_io, ctx);
    if (r < 0) {
        close(fd);
        ctx->aud_fd = -1;
        return r;
    }
    fprintf(stderr, "matisse-voiceaudiod: opened %s fd=%d\n", CCCI_AUD_DEV, fd);
    return 0;
}

static int on_aud_retry_timer(sd_event_source *s, uint64_t usec, void *ud) {
    struct va_ctx *ctx = ud;
    (void)s; (void)usec;
    ctx->aud_retry_timer = sd_event_source_unref(ctx->aud_retry_timer);
    int r = try_open_aud(ctx);
    if (r < 0)
        schedule_aud_open(ctx, 500);
    return 0;
}

static int schedule_aud_open(struct va_ctx *ctx, uint64_t delay_ms) {
    uint64_t now = 0;
    sd_event_now(ctx->event, CLOCK_MONOTONIC, &now);
    if (ctx->aud_retry_timer)
        ctx->aud_retry_timer = sd_event_source_unref(ctx->aud_retry_timer);
    return sd_event_add_time(ctx->event, &ctx->aud_retry_timer, CLOCK_MONOTONIC,
                             now + delay_ms * 1000ULL, 0, on_aud_retry_timer, ctx);
}

/* ---------- 语音通路开关 ---------- */

static void apply_voice_gains_and_mutes(struct va_ctx *ctx) {
    aud_send_mailbox(ctx, MSG_A2M_UL_MUTE, ctx->muted ? 1 : 0, 0);
    aud_send_mailbox(ctx, MSG_A2M_UL_SRC_MUTE, ctx->muted ? 1 : 0, 0);
    aud_send_mailbox(ctx, MSG_A2M_DL_MUTE, 0, 0);
    aud_send_mailbox(ctx, MSG_A2M_UL_GAIN, 0, 0);
    aud_send_mailbox(ctx, MSG_A2M_DL_GAIN, (uint16_t)volume_to_qdb(ctx->volume), 0);
}

static void start_voice_call(struct va_ctx *ctx) {
    if (ctx->active)
        return;
    fprintf(stderr, "matisse-voiceaudiod: === start_voice_call (speaker=%d muted=%d vol=%u) ===\n",
            ctx->speaker, ctx->muted, ctx->volume);

    apply_alsa_call_routes(true, ctx->speaker);
    open_and_start_pcm(&ctx->pcm_pb, SND_PCM_STREAM_PLAYBACK, "Hostless_Speech_PB");
    open_and_start_pcm(&ctx->pcm_cap, SND_PCM_STREAM_CAPTURE, "Hostless_Speech_CAP");

    uint8_t info[SPH_INFO_SIZE];
    build_sph_info(info, ctx->speaker);
    aud_send_payload(ctx, MSG_A2M_SPH_ON, SPH_DATA_TYPE_INFO, info, SPH_INFO_SIZE);
    apply_voice_gains_and_mutes(ctx);

    ctx->active = true;
    if (ctx->bus)
        sd_bus_emit_properties_changed(ctx->bus, OBJ_PATH, IFACE, "Active", NULL);
}

static void stop_voice_call(struct va_ctx *ctx) {
    if (!ctx->active)
        return;
    fprintf(stderr, "matisse-voiceaudiod: === stop_voice_call ===\n");

    aud_send_mailbox(ctx, MSG_A2M_SPH_OFF, 0, 0);
    drain_aud_fd(ctx, 250);

    close_pcm(&ctx->pcm_pb, "Hostless_Speech_PB");
    close_pcm(&ctx->pcm_cap, "Hostless_Speech_CAP");
    apply_alsa_call_routes(false, false);

    ctx->active = false;
    ctx->speaker = false;
    ctx->muted = false;
    if (ctx->bus)
        sd_bus_emit_properties_changed(ctx->bus, OBJ_PATH, IFACE, "Active", "Speaker", "Muted", NULL);
}

static void apply_speaker(struct va_ctx *ctx, bool spk) {
    if (ctx->speaker == spk)
        return;
    ctx->speaker = spk;
    if (ctx->active) {
        apply_alsa_tfa_profile(spk);
        uint8_t info[SPH_INFO_SIZE];
        build_sph_info(info, spk);
        aud_send_payload(ctx, MSG_A2M_SPH_DEV_CHANGE, SPH_DATA_TYPE_INFO, info, SPH_INFO_SIZE);
    }
    if (ctx->bus)
        sd_bus_emit_properties_changed(ctx->bus, OBJ_PATH, IFACE, "Speaker", NULL);
}

static void apply_muted(struct va_ctx *ctx, bool m) {
    if (ctx->muted == m)
        return;
    ctx->muted = m;
    if (ctx->active) {
        aud_send_mailbox(ctx, MSG_A2M_UL_MUTE, m ? 1 : 0, 0);
        aud_send_mailbox(ctx, MSG_A2M_UL_SRC_MUTE, m ? 1 : 0, 0);
    }
    if (ctx->bus)
        sd_bus_emit_properties_changed(ctx->bus, OBJ_PATH, IFACE, "Muted", NULL);
}

static void apply_volume(struct va_ctx *ctx, uint32_t v) {
    if (v > ctx->volume_max)
        v = ctx->volume_max;
    if (ctx->volume == v)
        return;
    ctx->volume = v;
    if (ctx->active)
        aud_send_mailbox(ctx, MSG_A2M_DL_GAIN, (uint16_t)volume_to_qdb(v), 0);
    if (ctx->bus)
        sd_bus_emit_properties_changed(ctx->bus, OBJ_PATH, IFACE, "Volume", NULL);
}

/* ---------- ModemManager 通话状态表 ---------- */

static bool state_needs_audio(int32_t st) {
    return st == MM_CALL_STATE_DIALING ||
           st == MM_CALL_STATE_RINGING_OUT ||
           st == MM_CALL_STATE_ACTIVE;
}

static void evaluate_calls(struct va_ctx *ctx) {
    bool want = false;
    for (int i = 0; i < MAX_CALLS; i++) {
        if (ctx->calls[i].used && state_needs_audio(ctx->calls[i].state)) {
            want = true;
            break;
        }
    }
    if (want && !ctx->active)
        start_voice_call(ctx);
    else if (!want && ctx->active)
        stop_voice_call(ctx);
}

static struct call_entry *find_or_alloc_call(struct va_ctx *ctx, const char *path) {
    for (int i = 0; i < MAX_CALLS; i++) {
        if (ctx->calls[i].used && strcmp(ctx->calls[i].path, path) == 0)
            return &ctx->calls[i];
    }
    for (int i = 0; i < MAX_CALLS; i++) {
        if (!ctx->calls[i].used) {
            ctx->calls[i].used = true;
            snprintf(ctx->calls[i].path, sizeof(ctx->calls[i].path), "%s", path);
            ctx->calls[i].state = MM_CALL_STATE_UNKNOWN;
            return &ctx->calls[i];
        }
    }
    return NULL;
}

static void query_call_state(struct va_ctx *ctx, const char *path) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(ctx->bus, "org.freedesktop.ModemManager1", path,
                               "org.freedesktop.DBus.Properties", "Get",
                               &err, &reply, "ss", "org.freedesktop.ModemManager1.Call", "State");
    if (r >= 0) {
        int32_t st = 0;
        if (sd_bus_message_read(reply, "v", "i", &st) >= 0) {
            struct call_entry *ce = find_or_alloc_call(ctx, path);
            if (ce) {
                ce->state = st;
                fprintf(stderr, "matisse-voiceaudiod: call %s initial state=%d\n", path, st);
            }
        }
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    evaluate_calls(ctx);
}

static int on_mm_call_added(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct va_ctx *ctx = ud;
    const char *path = NULL;
    (void)err;
    if (sd_bus_message_read(m, "o", &path) < 0 || !path)
        return 0;
    fprintf(stderr, "matisse-voiceaudiod: MM CallAdded %s\n", path);
    find_or_alloc_call(ctx, path);
    query_call_state(ctx, path);
    return 0;
}

static int on_mm_call_deleted(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct va_ctx *ctx = ud;
    const char *path = NULL;
    (void)err;
    if (sd_bus_message_read(m, "o", &path) < 0 || !path)
        return 0;
    fprintf(stderr, "matisse-voiceaudiod: MM CallDeleted %s\n", path);
    for (int i = 0; i < MAX_CALLS; i++) {
        if (ctx->calls[i].used && strcmp(ctx->calls[i].path, path) == 0) {
            ctx->calls[i].used = false;
            ctx->calls[i].path[0] = '\0';
            ctx->calls[i].state = MM_CALL_STATE_UNKNOWN;
        }
    }
    evaluate_calls(ctx);
    return 0;
}

static int on_mm_call_state(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct va_ctx *ctx = ud;
    const char *path = sd_bus_message_get_path(m);
    int32_t old_st = 0, new_st = 0;
    uint32_t reason = 0;
    (void)err;
    if (!path || sd_bus_message_read(m, "iiu", &old_st, &new_st, &reason) < 0)
        return 0;
    fprintf(stderr, "matisse-voiceaudiod: MM CallState %s: %d -> %d (reason=%u)\n",
            path, old_st, new_st, reason);
    struct call_entry *ce = find_or_alloc_call(ctx, path);
    if (ce)
        ce->state = new_st;
    evaluate_calls(ctx);
    return 0;
}

static void scan_existing_mm_calls(struct va_ctx *ctx) {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(ctx->bus, "org.freedesktop.ModemManager1",
                               "/org/freedesktop/ModemManager1/Modem/0",
                               "org.freedesktop.ModemManager1.Modem.Voice",
                               "ListCalls", &err, &reply, "");
    if (r >= 0 && sd_bus_message_enter_container(reply, 'a', "o") >= 0) {
        const char *p = NULL;
        while (sd_bus_message_read(reply, "o", &p) > 0 && p)
            query_call_state(ctx, p);
        sd_bus_message_exit_container(reply);
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
}

static int on_mm_name_owner_changed(sd_bus_message *m, void *ud, sd_bus_error *err) {
    struct va_ctx *ctx = ud;
    const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
    (void)err;
    if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0 || !name)
        return 0;
    if (strcmp(name, "org.freedesktop.ModemManager1") == 0) {
        fprintf(stderr, "matisse-voiceaudiod: ModemManager NameOwnerChanged '%s' -> '%s'\n",
                old_owner ? old_owner : "", new_owner ? new_owner : "");
        if (new_owner && new_owner[0] != '\0')
            scan_existing_mm_calls(ctx);
    }
    return 0;
}

static int on_mm_scan_timer(sd_event_source *s, uint64_t usec, void *ud) {
    struct va_ctx *ctx = ud;
    (void)s; (void)usec;
    ctx->mm_scan_timer = sd_event_source_unref(ctx->mm_scan_timer);
    scan_existing_mm_calls(ctx);
    return 0;
}

/* ---------- D-Bus vtable ---------- */

static int p_get_active(sd_bus *b, const char *p, const char *i, const char *pr,
                        sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "b", ((struct va_ctx *)ud)->active ? 1 : 0);
}

static int p_get_modem_alive(sd_bus *b, const char *p, const char *i, const char *pr,
                             sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "b", ((struct va_ctx *)ud)->modem_alive ? 1 : 0);
}

static int p_get_speaker(sd_bus *b, const char *p, const char *i, const char *pr,
                         sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "b", ((struct va_ctx *)ud)->speaker ? 1 : 0);
}

static int p_set_speaker(sd_bus *b, const char *p, const char *i, const char *pr,
                         sd_bus_message *val, void *ud, sd_bus_error *e) {
    int v = 0;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    if (sd_bus_message_read(val, "b", &v) < 0)
        return -EINVAL;
    apply_speaker(ud, v != 0);
    return 0;
}

static int p_get_muted(sd_bus *b, const char *p, const char *i, const char *pr,
                       sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "b", ((struct va_ctx *)ud)->muted ? 1 : 0);
}

static int p_set_muted(sd_bus *b, const char *p, const char *i, const char *pr,
                       sd_bus_message *val, void *ud, sd_bus_error *e) {
    int v = 0;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    if (sd_bus_message_read(val, "b", &v) < 0)
        return -EINVAL;
    apply_muted(ud, v != 0);
    return 0;
}

static int p_get_volume(sd_bus *b, const char *p, const char *i, const char *pr,
                        sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "u", ((struct va_ctx *)ud)->volume);
}

static int p_set_volume(sd_bus *b, const char *p, const char *i, const char *pr,
                        sd_bus_message *val, void *ud, sd_bus_error *e) {
    uint32_t v = 0;
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    if (sd_bus_message_read(val, "u", &v) < 0)
        return -EINVAL;
    apply_volume(ud, v);
    return 0;
}

static int p_get_volume_max(sd_bus *b, const char *p, const char *i, const char *pr,
                            sd_bus_message *reply, void *ud, sd_bus_error *e) {
    (void)b;(void)p;(void)i;(void)pr;(void)e;
    return sd_bus_message_append(reply, "u", ((struct va_ctx *)ud)->volume_max);
}

static int m_start_call(sd_bus_message *m, void *ud, sd_bus_error *e) {
    (void)e;
    start_voice_call(ud);
    return sd_bus_reply_method_return(m, "");
}

static int m_stop_call(sd_bus_message *m, void *ud, sd_bus_error *e) {
    (void)e;
    stop_voice_call(ud);
    return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable g_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("Active", "b", p_get_active, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("ModemAlive", "b", p_get_modem_alive, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_WRITABLE_PROPERTY("Speaker", "b", p_get_speaker, p_set_speaker, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_WRITABLE_PROPERTY("Muted", "b", p_get_muted, p_set_muted, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_WRITABLE_PROPERTY("Volume", "u", p_get_volume, p_set_volume, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("VolumeMax", "u", p_get_volume_max, 0, SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_METHOD("StartCall", "", "", m_start_call, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("StopCall", "", "", m_stop_call, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

static int on_exit_sig(sd_event_source *s, const struct signalfd_siginfo *si, void *ud) {
    (void)s; (void)si;
    sd_event_exit(((struct va_ctx *)ud)->event, 0);
    return 0;
}

int main(void) {
    struct va_ctx ctx = {
        .aud_fd = -1,
        .volume = 12,
        .volume_max = 15,
    };
    sd_bus_slot *slot = NULL, *m1 = NULL, *m2 = NULL, *m3 = NULL, *m4 = NULL;
    sd_event_source *s1 = NULL, *s2 = NULL;

    setvbuf(stderr, NULL, _IONBF, 0);

    int r = sd_event_default(&ctx.event);
    if (r < 0) return 1;

    sigset_t ss;
    sigemptyset(&ss);
    sigaddset(&ss, SIGTERM);
    sigaddset(&ss, SIGINT);
    sigprocmask(SIG_BLOCK, &ss, NULL);
    sd_event_add_signal(ctx.event, &s1, SIGTERM, on_exit_sig, &ctx);
    sd_event_add_signal(ctx.event, &s2, SIGINT, on_exit_sig, &ctx);

    r = sd_bus_open_system(&ctx.bus);
    if (r < 0) {
        fprintf(stderr, "matisse-voiceaudiod: sd_bus_open_system failed: %s\n", strerror(-r));
        return 1;
    }
    r = sd_bus_add_object_vtable(ctx.bus, &slot, OBJ_PATH, IFACE, g_vtable, &ctx);
    if (r < 0) {
        fprintf(stderr, "matisse-voiceaudiod: vtable failed: %s\n", strerror(-r));
        return 1;
    }
    r = sd_bus_request_name(ctx.bus, BUS_NAME, 0);
    if (r < 0) {
        fprintf(stderr, "matisse-voiceaudiod: request_name failed: %s\n", strerror(-r));
        return 1;
    }

    r = sd_bus_match_signal(ctx.bus, &m1, NULL, NULL,
                            "org.freedesktop.ModemManager1.Modem.Voice", "CallAdded",
                            on_mm_call_added, &ctx);
    fprintf(stderr, "matisse-voiceaudiod: match CallAdded r=%d\n", r);
    r = sd_bus_match_signal(ctx.bus, &m2, NULL, NULL,
                            "org.freedesktop.ModemManager1.Modem.Voice", "CallDeleted",
                            on_mm_call_deleted, &ctx);
    fprintf(stderr, "matisse-voiceaudiod: match CallDeleted r=%d\n", r);
    r = sd_bus_match_signal(ctx.bus, &m3, NULL, NULL,
                            "org.freedesktop.ModemManager1.Call", "StateChanged",
                            on_mm_call_state, &ctx);
    fprintf(stderr, "matisse-voiceaudiod: match StateChanged r=%d\n", r);
    r = sd_bus_match_signal(ctx.bus, &m4, "org.freedesktop.DBus",
                            "/org/freedesktop/DBus", "org.freedesktop.DBus",
                            "NameOwnerChanged", on_mm_name_owner_changed, &ctx);
    fprintf(stderr, "matisse-voiceaudiod: match NameOwnerChanged r=%d\n", r);

    r = sd_bus_attach_event(ctx.bus, ctx.event, 0);
    if (r < 0) return 1;

    if (try_open_aud(&ctx) < 0)
        schedule_aud_open(&ctx, 500);

    {
        uint64_t now = 0;
        sd_event_now(ctx.event, CLOCK_MONOTONIC, &now);
        sd_event_add_time(ctx.event, &ctx.mm_scan_timer, CLOCK_MONOTONIC,
                          now + 500000ULL, 0, on_mm_scan_timer, &ctx);
    }

    fprintf(stderr, "matisse-voiceaudiod: serving %s %s %s\n", BUS_NAME, OBJ_PATH, IFACE);
    sd_event_loop(ctx.event);

    stop_voice_call(&ctx);
    ctx.aud_io = sd_event_source_unref(ctx.aud_io);
    ctx.aud_retry_timer = sd_event_source_unref(ctx.aud_retry_timer);
    ctx.mm_scan_timer = sd_event_source_unref(ctx.mm_scan_timer);
    if (ctx.aud_fd >= 0)
        close(ctx.aud_fd);
    sd_event_source_unref(s1);
    sd_event_source_unref(s2);
    sd_bus_slot_unref(m1);
    sd_bus_slot_unref(m2);
    sd_bus_slot_unref(m3);
    sd_bus_slot_unref(m4);
    sd_bus_slot_unref(slot);
    sd_bus_flush_close_unref(ctx.bus);
    sd_event_unref(ctx.event);
    return 0;
}
