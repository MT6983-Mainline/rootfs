#ifndef MATISSE_DMAIL_MODEM_H
#define MATISSE_DMAIL_MODEM_H

#include <systemd/sd-bus.h>
#include <systemd/sd-event.h>

struct matisse_modem_ctx;

/* 在已打开的 system sd_bus 与 sd_event 上注册 org.dmail.Modem1 与 org.dmail.Data1 */
int matisse_dmail_modem_init(sd_bus *bus, sd_event *event,
                             const char *obj_path,
                             struct matisse_modem_ctx **out);

/* 释放资源 */
/* 亮屏瞬间立即刷新并恢复 2s 轮询 */
void matisse_dmail_modem_wake_refresh(struct matisse_modem_ctx *ctx);

void matisse_dmail_modem_destroy(struct matisse_modem_ctx *ctx);

#endif
