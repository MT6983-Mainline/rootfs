#ifndef MATISSE_DMAIL_TELEPHONY_H
#define MATISSE_DMAIL_TELEPHONY_H

#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>

struct matisse_telephony_ctx;

/* 在已打开的 system sd_bus 与 sd_event 上注册 org.dmail.Messages1 与 org.dmail.Voice1 */
int matisse_dmail_telephony_init(sd_bus *bus, sd_event *event,
                                 const char *obj_path,
                                 struct matisse_telephony_ctx **out);

/* 释放资源并关闭 SQLite 数据库 */
void matisse_dmail_telephony_destroy(struct matisse_telephony_ctx *ctx);

#endif
