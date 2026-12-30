// SPDX-License-Identifier: GPL-2.0-only
/*
 * matisse-imsd: Redmi K50 Pro (matisse / MT6983 / MOLY.NR16.R1.MP3)
 * 轻量纯事件驱动 VoLTE/IMS MIPC 守护进程。
 *
 * 职责：
 *   1. 打开 /dev/ttyCMIPC5（释放 /dev/ttyCMIPC1 给 ModemManager 移动数据，不占用 /dev/ttyCCCI0）；
 *   2. 完成 MIPC OPEN、订阅 IMS/DATA IND、注册 0x8305 XFRM SPI 预留服务；
 *   3. 下发 AT+CIREG=2、AT+CEVDP=3 及 MIPC_IMS_SET_CONFIG_REQ(0x0a00)；
 *   4. 按需激活 "ims" PDN（精确 stock 8-bucket wire order）；
 *   5. 稳态下纯 poll(-1) 阻塞等待 MIPC 帧，零轮询、零额外唤醒。
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/xfrm.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <systemd/sd-bus.h>
#include <time.h>
#include <unistd.h>

#define MIPC_DEV                "/dev/ttyCMIPC5"
#define MIPC_MAGIC              0x24541984u
#define MIPC_HEADER_SIZE        16
#define MIPC_SLOT               1
#define MIPC_BUF_MAX            65536

/* MIPC message IDs */
#define MIPC_AT_REQ             0x0003
#define MIPC_AT_CNF             0x0004
#define MIPC_DATA_ACT_REQ       0x0201
#define MIPC_DATA_ACT_CNF       0x0202
#define MIPC_OPEN_REQ           0x0301
#define MIPC_OPEN_CNF           0x0302
#define MIPC_CLOSE_REQ          0x0303
#define MIPC_CLOSE_CNF          0x0304
#define MIPC_TEST_REQ           0x0305
#define MIPC_TEST_CNF           0x0306
#define MIPC_REG_IND_REQ        0x0307
#define MIPC_REG_IND_CNF        0x0308
#define MIPC_REG_CMD_REQ        0x030b
#define MIPC_REG_CMD_CNF        0x030c
#define MIPC_IMS_SET_CFG_REQ    0x0a00
#define MIPC_IMS_SET_CFG_CNF    0x0a01
#define MIPC_IMS_GET_FEAT_REQ   0x0a02
#define MIPC_IMS_GET_FEAT_CNF   0x0a03
#define MIPC_IMS_GET_STATE_REQ  0x0a04
#define MIPC_IMS_GET_STATE_CNF  0x0a05

#define MIPC_SPI_CMD            0x8305
#define MIPC_SPI_RSP            0x8306
#define MIPC_SPI_ALLOC          0
#define MIPC_SPI_FREE           1

#define MIPC_CALL_APPROVE_CMD   0x8901
#define MIPC_CALL_APPROVE_RSP   0x8902

/* Unsolicited IND IDs */
#define IND_DATA_ACT_CALL       0x4201
#define IND_DATA_DEACT_CALL     0x4202
#define IND_DATA_MD_ACT_CALL    0x420a
#define IND_DATA_MD_DEACT_CALL  0x420b
#define IND_NW_REGISTER         0x4401
#define IND_IMS_STATE           0x4a01
#define IND_IMS_SUPPORT_ECC     0x4a02
#define IND_IMS_PDN             0x4a03
#define IND_IMS_NAPTR           0x4a04
#define IND_IMS_REG             0x4a05
#define IND_IMS_SIP_REG_INFO    0x4a06
#define IND_IMS_VOPS            0x4a07
#define IND_IMS_REG_REMAIN_TIME 0x4a08
#define IND_IMS_UI              0x4a09

#define MIPC_TLV_RESULT         0x0000
#define MIPC_URSP_DESC_SIZE     672
#define MAX_RETRY_COUNT         5

static volatile sig_atomic_t g_stop = 0;

struct imsd_state {
	int fd;
	sd_bus *bus;
	uint16_t next_tx;
	uint8_t rx_buf[MIPC_BUF_MAX];
	size_t rx_len;

	bool ims_registered;
	uint32_t ims_ext;
	uint32_t ims_expires;
	bool ims_pdn_up;
	int ims_cid;
	int retry_count;
	bool retry_scheduled;
	uint64_t next_retry_ms;
	bool waiting_for_nw;
	uint64_t last_ind_emit_ms;
};

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint64_t mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static inline uint16_t rd_u16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr_u16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)(v >> 8);
}

static inline void wr_u32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)((v >> 8) & 0xff);
	p[2] = (uint8_t)((v >> 16) & 0xff);
	p[3] = (uint8_t)((v >> 24) & 0xff);
}

/* 8 字节对齐 TLV 追加 */
static bool buf_append_tlv(uint8_t *dst, size_t cap, size_t *len,
			   uint16_t kind, const void *val, uint16_t vlen)
{
	size_t blk = 4 + (size_t)vlen;
	size_t pad = (8 - (blk % 8)) % 8;
	if (*len + blk + pad > cap)
		return false;
	wr_u16(dst + *len, kind);
	wr_u16(dst + *len + 2, vlen);
	if (vlen > 0)
		memcpy(dst + *len + 4, val, vlen);
	if (pad > 0)
		memset(dst + *len + blk, 0, pad);
	*len += blk + pad;
	return true;
}

static bool tlv_find(const uint8_t *pl, size_t plen, uint16_t kind,
		     const uint8_t **out_val, uint16_t *out_len)
{
	size_t pos = 0;
	while (pos + 4 <= plen) {
		uint16_t k = rd_u16(pl + pos);
		uint16_t l = rd_u16(pl + pos + 2);
		size_t blk = 4 + (size_t)l;
		size_t pad = (8 - (blk % 8)) % 8;
		if (pos + blk > plen)
			return false;
		if (k == kind) {
			if (out_val)
				*out_val = pl + pos + 4;
			if (out_len)
				*out_len = l;
			return true;
		}
		if (pos + blk + pad > plen)
			break;
		pos += blk + pad;
	}
	return false;
}

static bool tlv_get_u32(const uint8_t *pl, size_t plen, uint16_t kind, uint32_t *out)
{
	const uint8_t *v = NULL;
	uint16_t l = 0;
	if (!tlv_find(pl, plen, kind, &v, &l) || l != 4)
		return false;
	*out = rd_u32(v);
	return true;
}

static bool tlv_get_u8(const uint8_t *pl, size_t plen, uint16_t kind, uint8_t *out)
{
	const uint8_t *v = NULL;
	uint16_t l = 0;
	if (!tlv_find(pl, plen, kind, &v, &l) || l != 1)
		return false;
	*out = v[0];
	return true;
}

static uint16_t next_txid(struct imsd_state *st)
{
	uint16_t t = ++st->next_tx;
	t &= 0x7fff;
	if (t == 0)
		t = st->next_tx = 1;
	return t;
}

static int send_frame(struct imsd_state *st, uint16_t msg_id, uint8_t ps,
		      uint16_t txid, const uint8_t *pl, size_t plen)
{
	uint8_t wire[MIPC_HEADER_SIZE + 2048];
	if (plen > 2048)
		return -EMSGSIZE;
	memset(wire, 0, MIPC_HEADER_SIZE);
	wr_u32(wire, MIPC_MAGIC);
	wire[8] = ps;
	wr_u16(wire + 10, msg_id);
	wr_u16(wire + 12, txid);
	wr_u16(wire + 14, (uint16_t)plen);
	if (plen > 0)
		memcpy(wire + MIPC_HEADER_SIZE, pl, plen);

	size_t total = MIPC_HEADER_SIZE + plen;
	size_t off = 0;
	while (off < total && !g_stop) {
		ssize_t n = write(st->fd, wire + off, total - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN) {
				struct pollfd p = { .fd = st->fd, .events = POLLOUT };
				poll(&p, 1, 500);
				continue;
			}
			return -errno;
		}
		off += (size_t)n;
	}
	return 0;
}

/* ---------------- XFRM SPI 预留服务 (0x8305 -> 0x8306) ---------------- */

static int xfrm_xfer(uint16_t type, const void *payload, size_t plen,
		     struct xfrm_usersa_info *out_sa)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_XFRM);
	if (fd < 0)
		return -errno;

	struct sockaddr_nl local = { .nl_family = AF_NETLINK };
	if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
		int e = -errno;
		close(fd);
		return e;
	}

	struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	uint8_t tx[512];
	memset(tx, 0, sizeof(tx));
	struct nlmsghdr *h = (struct nlmsghdr *)tx;
	h->nlmsg_len = NLMSG_LENGTH(plen);
	h->nlmsg_type = type;
	h->nlmsg_flags = NLM_F_REQUEST | (type == XFRM_MSG_DELSA ? NLM_F_ACK : 0);
	h->nlmsg_seq = 1;
	memcpy(NLMSG_DATA(h), payload, plen);

	struct sockaddr_nl dst = { .nl_family = AF_NETLINK };
	if (sendto(fd, tx, h->nlmsg_len, 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
		int e = -errno;
		close(fd);
		return e;
	}

	uint8_t rx[2048];
	ssize_t n = recv(fd, rx, sizeof(rx), 0);
	int saved = -errno;
	close(fd);
	if (n < (ssize_t)sizeof(struct nlmsghdr))
		return saved < 0 ? saved : -EIO;

	struct nlmsghdr *rh = (struct nlmsghdr *)rx;
	if (rh->nlmsg_type == NLMSG_ERROR) {
		struct nlmsgerr *err = (struct nlmsgerr *)NLMSG_DATA(rh);
		return err->error;
	}
	if (rh->nlmsg_type == XFRM_MSG_NEWSA && out_sa &&
	    rh->nlmsg_len >= NLMSG_LENGTH(sizeof(*out_sa))) {
		memcpy(out_sa, NLMSG_DATA(rh), sizeof(*out_sa));
		return 1;
	}
	return 0;
}

static uint32_t xfrm_alloc_spi(int alen, const uint8_t *src, const uint8_t *dst,
			       uint8_t proto, uint8_t mode,
			       uint32_t min_spi, uint32_t max_spi, uint32_t reqid)
{
	struct xfrm_userspi_info q;
	struct xfrm_usersa_info sa;
	memset(&q, 0, sizeof(q));
	memset(&sa, 0, sizeof(sa));

	q.info.family = (alen == 4) ? AF_INET : AF_INET6;
	q.info.id.proto = proto;
	q.info.mode = mode;
	q.info.reqid = reqid ? reqid : 1;
	memcpy(&q.info.saddr, src, (size_t)alen);
	memcpy(&q.info.id.daddr, dst, (size_t)alen);
	q.min = min_spi;
	q.max = max_spi;

	int r = xfrm_xfer(XFRM_MSG_ALLOCSPI, &q, sizeof(q), &sa);
	if (r == 1)
		return ntohl(sa.id.spi);
	fprintf(stderr, "matisse-imsd: XFRM_MSG_ALLOCSPI failed: %d\n", r);
	return 0;
}

static uint32_t xfrm_free_spi(int alen, const uint8_t *dst, uint8_t proto, uint32_t spi)
{
	struct xfrm_usersa_id q;
	memset(&q, 0, sizeof(q));
	q.family = (alen == 4) ? AF_INET : AF_INET6;
	q.proto = proto;
	q.spi = htonl(spi);
	memcpy(&q.daddr, dst, (size_t)alen);
	int r = xfrm_xfer(XFRM_MSG_DELSA, &q, sizeof(q), NULL);
	return (r == 0) ? 1 : 0;
}

static void handle_spi_cmd(struct imsd_state *st, uint8_t ps, uint16_t txid,
			   const uint8_t *pl, size_t plen)
{
	uint32_t req_txid = 0, action = 0;
	const uint8_t *src_tlv = NULL, *dst_tlv = NULL;
	uint16_t slen = 0, dlen = 0;
	uint8_t proto = 0;

	if (!tlv_get_u32(pl, plen, 0x0100, &req_txid) ||
	    !tlv_get_u32(pl, plen, 0x0101, &action) ||
	    !tlv_find(pl, plen, 0x8102, &src_tlv, &slen) || slen != 20 ||
	    !tlv_find(pl, plen, 0x8103, &dst_tlv, &dlen) || dlen != 20 ||
	    !tlv_get_u8(pl, plen, 0x0104, &proto)) {
		fprintf(stderr, "matisse-imsd: malformed SPI_CMD\n");
		return;
	}

	uint32_t alen = rd_u32(src_tlv);
	uint32_t res = 0;
	if ((alen == 4 || alen == 16) && alen == rd_u32(dst_tlv) &&
	    (proto == 50 || proto == 51)) {
		if (action == MIPC_SPI_ALLOC) {
			uint8_t mode = 0;
			uint32_t min_spi = 0, max_spi = 0;
			if (tlv_get_u8(pl, plen, 0x0105, &mode) &&
			    tlv_get_u32(pl, plen, 0x0106, &min_spi) &&
			    tlv_get_u32(pl, plen, 0x0107, &max_spi) &&
			    mode <= 1 && min_spi >= 0x100 && min_spi <= max_spi) {
				res = xfrm_alloc_spi((int)alen, src_tlv + 4, dst_tlv + 4,
						     proto, mode, min_spi, max_spi,
						     0x1000u + (req_txid & 0xffu));
				printf("matisse-imsd: SPI_ALLOC proto=%u mode=%u -> 0x%x\n",
				       proto, mode, res);
			}
		} else if (action == MIPC_SPI_FREE) {
			uint32_t spi = 0;
			if (tlv_get_u32(pl, plen, 0x8108, &spi) && spi >= 0x100) {
				res = xfrm_free_spi((int)alen, dst_tlv + 4, proto, spi);
				printf("matisse-imsd: SPI_FREE spi=0x%x -> %u\n", spi, res);
			}
		}
	}

	uint8_t rsp[64];
	size_t rlen = 0;
	uint8_t tmp[4];
	uint8_t act_b = (uint8_t)action;
	wr_u32(tmp, req_txid);
	buf_append_tlv(rsp, sizeof(rsp), &rlen, 0x0100, tmp, 4);
	buf_append_tlv(rsp, sizeof(rsp), &rlen, 0x0101, &act_b, 1);
	wr_u32(tmp, res);
	buf_append_tlv(rsp, sizeof(rsp), &rlen, 0x8102, tmp, 4);
	send_frame(st, MIPC_SPI_RSP, ps, txid, rsp, rlen);
}

/* ---------------- VoLTE 来电审批服务 (0x8901 -> 0x8902) ---------------- */
/*
 * 反汇编原厂 libmtkmipc-ril.so 确认：
 *   MIPC_CALL_APPROVE_CMD (0x8901):
 *     0x0100 (u32) call_id, 0x0102 (u32) toa, 0x0103 (u32) seq_no,
 *     0x0104 (u32) mode, 0x0105 (u8) evoltesiFlow
 *   MIPC_CALL_APPROVE_RSP (0x8902):
 *     0x0100 (u8) approve = 1 (ALLOW！注意与 AT+EAIC=0 相反),
 *     0x0102 (u32) call_id, 0x0103 (u32) seq_no
 */
static bool connect_bus(struct imsd_state *st)
{
	if (st->bus) {
		sd_bus_flush_close_unref(st->bus);
		st->bus = NULL;
	}
	int r = sd_bus_open_system(&st->bus);
	if (r < 0) {
		fprintf(stderr, "matisse-imsd: warn sd_bus_open_system failed: %s\n", strerror(-r));
		st->bus = NULL;
		return false;
	}
	const char *uname = NULL;
	r = sd_bus_get_unique_name(st->bus, &uname);
	if (r < 0) {
		fprintf(stderr, "matisse-imsd: warn D-Bus Hello/unique_name failed: %s\n", strerror(-r));
		sd_bus_flush_close_unref(st->bus);
		st->bus = NULL;
		return false;
	}
	printf("matisse-imsd: D-Bus connected as %s\n", uname ? uname : "?");
	return true;
}

static void emit_call_event(struct imsd_state *st, uint32_t msg_id, uint32_t call_id, bool throttle)
{
	uint64_t now = mono_ms();
	if (throttle && st->last_ind_emit_ms && (now - st->last_ind_emit_ms) < 150)
		return;
	if (!st->bus && !connect_bus(st))
		return;
	int r = sd_bus_emit_signal(st->bus, "/org/matisse/Ims", "org.matisse.Ims1",
				   "CallEvent", "uu", msg_id, call_id);
	if (r >= 0)
		r = sd_bus_flush(st->bus);
	if (r < 0) {
		fprintf(stderr, "matisse-imsd: CallEvent failed (%s), reconnecting D-Bus and retrying\n",
			strerror(-r));
		if (!connect_bus(st))
			return;
		r = sd_bus_emit_signal(st->bus, "/org/matisse/Ims", "org.matisse.Ims1",
					   "CallEvent", "uu", msg_id, call_id);
		if (r >= 0)
			r = sd_bus_flush(st->bus);
	}
	if (r < 0) {
		fprintf(stderr, "matisse-imsd: warn emit CallEvent failed after retry: %s\n", strerror(-r));
		return;
	}
	if (throttle)
		st->last_ind_emit_ms = now;
	printf("matisse-imsd: emitted CallEvent msg=0x%04x call_id=%u\n", msg_id, call_id);
}

static void handle_call_approve_cmd(struct imsd_state *st, uint8_t ps, uint16_t txid,
				    const uint8_t *pl, size_t plen)
{
	uint32_t call_id = 0, toa = 0, seq_no = 0, mode = 0;
	uint8_t evoltesi = 0;

	if (!tlv_get_u32(pl, plen, 0x0100, &call_id)) {
		fprintf(stderr, "matisse-imsd: malformed CALL_APPROVE_CMD\n");
		return;
	}
	(void)tlv_get_u32(pl, plen, 0x0102, &toa);
	(void)tlv_get_u32(pl, plen, 0x0103, &seq_no);
	(void)tlv_get_u32(pl, plen, 0x0104, &mode);
	(void)tlv_get_u8(pl, plen, 0x0105, &evoltesi);

	uint8_t rsp[64];
	size_t rlen = 0;
	uint8_t approve = 1;
	uint8_t tmp[4];

	buf_append_tlv(rsp, sizeof(rsp), &rlen, 0x0100, &approve, 1);
	wr_u32(tmp, call_id);
	buf_append_tlv(rsp, sizeof(rsp), &rlen, 0x0102, tmp, 4);
	wr_u32(tmp, seq_no);
	buf_append_tlv(rsp, sizeof(rsp), &rlen, 0x0103, tmp, 4);

	/* 原厂 mipcSlotIdChangeToSlotId(ps) 按低 4 位映射，slot0 对应 ps=1，避免回填 0x11 */
	uint8_t rsp_ps = (ps & 0x0fu) ? (uint8_t)(ps & 0x0fu) : MIPC_SLOT;
	int rc = send_frame(st, MIPC_CALL_APPROVE_RSP, rsp_ps, txid, rsp, rlen);
	printf("matisse-imsd: CALL_APPROVE call_id=%u seq=%u mode=%u evoltesi=%u in_ps=%u rsp_ps=%u txid=%u -> allow(1) rc=%d\n",
	       call_id, seq_no, mode, (unsigned)evoltesi, (unsigned)ps, (unsigned)rsp_ps, (unsigned)txid, rc);
	emit_call_event(st, MIPC_CALL_APPROVE_CMD, call_id, false);
}

/* ---------------- 帧接收与未请求事件处理 ---------------- */

static void schedule_retry(struct imsd_state *st, const char *reason)
{
	if (st->retry_count >= MAX_RETRY_COUNT) {
		if (!st->waiting_for_nw) {
			printf("matisse-imsd: %s; reached %d retries, waiting for NW/VoPS event\n",
			       reason, MAX_RETRY_COUNT);
			st->waiting_for_nw = true;
		}
		st->retry_scheduled = false;
		return;
	}
	static const uint64_t delays_ms[MAX_RETRY_COUNT] = { 5000, 15000, 30000, 30000, 30000 };
	uint64_t delay = delays_ms[st->retry_count++];
	st->retry_scheduled = true;
	st->waiting_for_nw = false;
	st->next_retry_ms = mono_ms() + delay;
	printf("matisse-imsd: %s; scheduling IMS retry #%d in %llu ms\n",
	       reason, st->retry_count, (unsigned long long)delay);
}

static void handle_unsolicited(struct imsd_state *st, uint16_t msg_id, uint8_t ps,
			       uint16_t txid, const uint8_t *pl, size_t plen)
{
	if (msg_id == MIPC_SPI_CMD) {
		handle_spi_cmd(st, ps, txid, pl, plen);
		return;
	}
	if (msg_id == MIPC_CALL_APPROVE_CMD) {
		handle_call_approve_cmd(st, ps, txid, pl, plen);
		return;
	}
	if (msg_id >= 0x4900 && msg_id <= 0x49ff) {
		uint32_t call_id = 0;
		(void)tlv_get_u32(pl, plen, 0x0100, &call_id);
		printf("matisse-imsd: CALL_IND msg=0x%04x ps=%u call_id=%u len=%zu\n",
		       msg_id, (unsigned)ps, call_id, plen);
		emit_call_event(st, msg_id, call_id, true);
		return;
	}

	if (msg_id == IND_IMS_STATE) {
		uint8_t ev = 0, reg = 0;
		uint32_t ext = 0, expires = 0;
		if (tlv_get_u8(pl, plen, 0x0100, &ev)) {
			if (ev == 0 && tlv_get_u8(pl, plen, 0x0101, &reg)) {
				tlv_get_u32(pl, plen, 0x0102, &ext);
				bool prev = st->ims_registered;
				st->ims_registered = (reg == 1);
				st->ims_ext = ext;
				if (st->ims_registered) {
					st->retry_count = 0;
					st->retry_scheduled = false;
					st->waiting_for_nw = false;
					if (!prev)
						printf("matisse-imsd: IMS registered=1 ext=%u\n", ext);
				} else if (prev) {
					printf("matisse-imsd: IMS registered=0 ext=%u\n", ext);
					schedule_retry(st, "IMS state lost");
				}
			} else if (ev == 2 && tlv_get_u32(pl, plen, 0x0106, &expires)) {
				st->ims_expires = expires;
				printf("matisse-imsd: IMS URI updated (expires=%u)\n", expires);
			}
		}
		return;
	}

	if (msg_id == IND_IMS_REG) {
		uint8_t reg = 0;
		uint32_t ext = 0;
		if (tlv_get_u8(pl, plen, 0x0100, &reg)) {
			tlv_get_u32(pl, plen, 0x0102, &ext);
			st->ims_registered = (reg == 1);
			st->ims_ext = ext;
			printf("matisse-imsd: IMS_REG_IND reg=%u ext=%u\n", reg, ext);
			if (st->ims_registered) {
				st->retry_count = 0;
				st->retry_scheduled = false;
				st->waiting_for_nw = false;
			}
		}
		return;
	}

	if (msg_id == IND_IMS_VOPS) {
		uint8_t vops = 0;
		if (tlv_get_u8(pl, plen, 0x0100, &vops)) {
			printf("matisse-imsd: VoPS=%u\n", vops);
			if (vops == 1 && !st->ims_registered && st->waiting_for_nw) {
				st->retry_count = 0;
				st->waiting_for_nw = false;
				schedule_retry(st, "VoPS became available");
			}
		}
		return;
	}

	if (msg_id == IND_NW_REGISTER) {
		if (!st->ims_registered && st->waiting_for_nw) {
			st->retry_count = 0;
			st->waiting_for_nw = false;
			schedule_retry(st, "NW registration updated");
		}
		return;
	}

	if (msg_id == IND_DATA_DEACT_CALL || msg_id == IND_DATA_MD_DEACT_CALL) {
		uint32_t cid32 = 0;
		uint8_t cid8 = 0;
		int cid = -1;
		if (tlv_get_u32(pl, plen, 0x0100, &cid32))
			cid = (int)cid32;
		else if (tlv_get_u8(pl, plen, 0x0100, &cid8))
			cid = (int)cid8;
		if (st->ims_cid >= 0 && cid == st->ims_cid) {
			printf("matisse-imsd: ims PDN cid=%d deactivated\n", cid);
			st->ims_pdn_up = false;
			st->ims_cid = -1;
			st->ims_registered = false;
			schedule_retry(st, "ims PDN deactivated");
		}
		return;
	}
}

static bool pop_frame(struct imsd_state *st, uint16_t *msg_id, uint8_t *ps,
		      uint16_t *txid, uint8_t *out_pl, size_t out_cap, size_t *out_len)
{
	while (st->rx_len >= MIPC_HEADER_SIZE) {
		size_t idx = 0;
		while (idx + 4 <= st->rx_len && rd_u32(st->rx_buf + idx) != MIPC_MAGIC)
			idx++;
		if (idx > 0) {
			st->rx_len -= idx;
			memmove(st->rx_buf, st->rx_buf + idx, st->rx_len);
		}
		if (st->rx_len < MIPC_HEADER_SIZE)
			return false;

		uint16_t plen = rd_u16(st->rx_buf + 14);
		if (MIPC_HEADER_SIZE + (size_t)plen > MIPC_BUF_MAX) {
			/* 异常超长帧，丢弃 magic 字节重同步 */
			st->rx_len -= 4;
			memmove(st->rx_buf, st->rx_buf + 4, st->rx_len);
			continue;
		}
		if (st->rx_len < MIPC_HEADER_SIZE + (size_t)plen)
			return false;

		*ps = st->rx_buf[8];
		*msg_id = rd_u16(st->rx_buf + 10);
		*txid = rd_u16(st->rx_buf + 12);
		size_t copy_len = (plen <= out_cap) ? plen : out_cap;
		if (copy_len > 0)
			memcpy(out_pl, st->rx_buf + MIPC_HEADER_SIZE, copy_len);
		*out_len = copy_len;

		size_t consumed = MIPC_HEADER_SIZE + (size_t)plen;
		st->rx_len -= consumed;
		if (st->rx_len > 0)
			memmove(st->rx_buf, st->rx_buf + consumed, st->rx_len);
		return true;
	}
	return false;
}

static int read_into_buf(struct imsd_state *st)
{
	if (st->rx_len >= MIPC_BUF_MAX)
		return 0;
	ssize_t n = read(st->fd, st->rx_buf + st->rx_len, MIPC_BUF_MAX - st->rx_len);
	if (n < 0) {
		if (errno == EINTR || errno == EAGAIN)
			return 0;
		return -errno;
	}
	if (n == 0)
		return -EPIPE;
	st->rx_len += (size_t)n;
	return (int)n;
}

static int mipc_exchange(struct imsd_state *st, uint16_t req_id, uint8_t ps,
			 const uint8_t *pl, size_t plen,
			 uint16_t expect_id, int timeout_ms,
			 uint8_t *rep_pl, size_t rep_cap, size_t *rep_len)
{
	uint16_t tx = next_txid(st);
	int r = send_frame(st, req_id, ps, tx, pl, plen);
	if (r < 0)
		return r;

	uint8_t tmp[4096];
	uint64_t deadline = mono_ms() + (uint64_t)timeout_ms;
	while (!g_stop) {
		uint16_t mid = 0, rtx = 0;
		uint8_t rps = 0;
		size_t rlen = 0;
		while (pop_frame(st, &mid, &rps, &rtx, tmp, sizeof(tmp), &rlen)) {
			if (mid == expect_id && rtx == tx) {
				if (rep_pl && rep_len) {
					size_t c = rlen <= rep_cap ? rlen : rep_cap;
					if (c > 0)
						memcpy(rep_pl, tmp, c);
					*rep_len = c;
				}
				return 0;
			}
			handle_unsolicited(st, mid, rps, rtx, tmp, rlen);
		}
		uint64_t now = mono_ms();
		if (now >= deadline)
			return -ETIMEDOUT;
		struct pollfd p = { .fd = st->fd, .events = POLLIN };
		int pr = poll(&p, 1, (int)(deadline - now));
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (pr > 0) {
			if (p.revents & (POLLERR | POLLHUP | POLLNVAL))
				return -EPIPE;
			int rr = read_into_buf(st);
			if (rr < 0)
				return rr;
		}
	}
	return -EINTR;
}

static int send_at(struct imsd_state *st, const char *cmd)
{
	uint8_t pl[160];
	size_t plen = 0;
	char line[128];
	int n = snprintf(line, sizeof(line), "%s\r", cmd);
	if (n < 0 || (size_t)n >= sizeof(line))
		return -EINVAL;
	buf_append_tlv(pl, sizeof(pl), &plen, 0x8100, line, (uint16_t)(n + 1));

	uint8_t rep[512];
	size_t rlen = 0;
	int r = mipc_exchange(st, MIPC_AT_REQ, MIPC_SLOT, pl, plen, MIPC_AT_CNF, 3000,
			      rep, sizeof(rep), &rlen);
	if (r < 0)
		return r;
	uint32_t res = 1;
	tlv_get_u32(rep, rlen, MIPC_TLV_RESULT, &res);
	return (res == 0) ? 0 : -EIO;
}

static int query_ims_state(struct imsd_state *st)
{
	uint8_t pl[16];
	size_t plen = 0;
	uint8_t ev = 0;
	buf_append_tlv(pl, sizeof(pl), &plen, 0x0100, &ev, 1);

	uint8_t rep[1024];
	size_t rlen = 0;
	int r = mipc_exchange(st, MIPC_IMS_GET_STATE_REQ, MIPC_SLOT, pl, plen,
			      MIPC_IMS_GET_STATE_CNF, 3000, rep, sizeof(rep), &rlen);
	if (r < 0)
		return r;

	uint32_t res = 1, ext = 0, expires = 0;
	uint8_t reg = 0;
	tlv_get_u32(rep, rlen, MIPC_TLV_RESULT, &res);
	if (res != 0)
		return -EIO;
	tlv_get_u8(rep, rlen, 0x0101, &reg);
	tlv_get_u32(rep, rlen, 0x0102, &ext);
	tlv_get_u32(rep, rlen, 0x0106, &expires);

	st->ims_registered = (reg == 1);
	st->ims_ext = ext;
	st->ims_expires = expires;
	printf("matisse-imsd: IMS state registered=%u ext=%u expires=%u\n",
	       reg, ext, expires);
	return 0;
}

/* 精确 stock 8-bucket wire order 激活 "ims" PDN */
static int activate_ims_pdn(struct imsd_state *st)
{
	uint8_t ursp[MIPC_URSP_DESC_SIZE];
	memset(ursp, 0, sizeof(ursp));
	ursp[1] = 3;
	memcpy(ursp + 4, "ims", 3);
	ursp[414] = 0xff;

	uint8_t pl[1024];
	size_t plen = 0;
	uint8_t zero = 0, fb = 127, pdp_ipv4v6 = 3, roaming = 3;
	uint8_t tmp[4];

	buf_append_tlv(pl, sizeof(pl), &plen, 0x8106, &zero, 1); /* user="" */
	wr_u32(tmp, 0);
	buf_append_tlv(pl, sizeof(pl), &plen, 0x010f, tmp, 4);   /* ursp_eval=0 */
	buf_append_tlv(pl, sizeof(pl), &plen, 0x8107, &zero, 1); /* password="" */
	buf_append_tlv(pl, sizeof(pl), &plen, 0x0108, &fb, 1);   /* ipv4v6_fb=127 */
	buf_append_tlv(pl, sizeof(pl), &plen, 0x0101, "ims", 4); /* apn="ims\0" */
	wr_u32(tmp, 0x7FFDFFFFu);
	buf_append_tlv(pl, sizeof(pl), &plen, 0x0109, tmp, 4);   /* bearer */
	wr_u32(tmp, 2);
	buf_append_tlv(pl, sizeof(pl), &plen, 0x0102, tmp, 4);   /* apn_type=IMS(2) */
	buf_append_tlv(pl, sizeof(pl), &plen, 0x010a, &zero, 1); /* reuse_flag=0 */
	buf_append_tlv(pl, sizeof(pl), &plen, 0x0103, &pdp_ipv4v6, 1);
	wr_u32(tmp, 0);
	buf_append_tlv(pl, sizeof(pl), &plen, 0x010c, tmp, 4);   /* apn_index=0 */
	buf_append_tlv(pl, sizeof(pl), &plen, 0x0104, &roaming, 1);
	buf_append_tlv(pl, sizeof(pl), &plen, 0x010d, ursp, sizeof(ursp));
	buf_append_tlv(pl, sizeof(pl), &plen, 0x0105, &zero, 1); /* auth=none */

	uint8_t rep[1024];
	size_t rlen = 0;
	int r = mipc_exchange(st, MIPC_DATA_ACT_REQ, MIPC_SLOT, pl, plen,
			      MIPC_DATA_ACT_CNF, 10000, rep, sizeof(rep), &rlen);
	if (r < 0) {
		fprintf(stderr, "matisse-imsd: DATA_ACT(ims) transport error: %d\n", r);
		return r;
	}

	uint32_t res = 1, ifid = 0;
	uint8_t cid = 0;
	tlv_get_u32(rep, rlen, MIPC_TLV_RESULT, &res);
	if (res != 0) {
		fprintf(stderr, "matisse-imsd: DATA_ACT(ims) refused: result=0x%x\n", res);
		return -EIO;
	}
	tlv_get_u8(rep, rlen, 0x0100, &cid);
	tlv_get_u32(rep, rlen, 0x0125, &ifid);
	st->ims_pdn_up = true;
	st->ims_cid = (int)cid;
	printf("matisse-imsd: ims PDN active cid=%u interface=ccmni%u\n", cid, ifid);
	return 0;
}

static int enable_volte(struct imsd_state *st)
{
	if (send_at(st, "AT+CIREG=2") < 0)
		fprintf(stderr, "matisse-imsd: warn AT+CIREG=2 failed\n");
	if (send_at(st, "AT+CEVDP=3") < 0)
		fprintf(stderr, "matisse-imsd: warn AT+CEVDP=3 failed\n");

	uint8_t pl[64];
	size_t plen = 0;
	uint8_t tmp[4];
	uint8_t feat[6] = { 1, 0, 0, 0, 1, 1 }; /* VoLTE=1, eIMS=1, VoNR=1 */
	wr_u32(tmp, 0);
	buf_append_tlv(pl, sizeof(pl), &plen, 0x0100, tmp, 4);
	buf_append_tlv(pl, sizeof(pl), &plen, 0x0102, feat, sizeof(feat));

	uint8_t rep[256];
	size_t rlen = 0;
	int r = mipc_exchange(st, MIPC_IMS_SET_CFG_REQ, MIPC_SLOT, pl, plen,
			      MIPC_IMS_SET_CFG_CNF, 3000, rep, sizeof(rep), &rlen);
	if (r < 0)
		return r;
	uint32_t res = 1;
	tlv_get_u32(rep, rlen, MIPC_TLV_RESULT, &res);
	printf("matisse-imsd: IMS_SET_CONFIG result=%u\n", res);
	if (res != 0)
		return -EIO;

	/* 若尚未注册则激活 ims PDN */
	if (query_ims_state(st) == 0 && st->ims_registered) {
		st->retry_count = 0;
		st->retry_scheduled = false;
		st->waiting_for_nw = false;
		return 0;
	}
	return activate_ims_pdn(st);
}

static int open_and_handshake(struct imsd_state *st)
{
	int fd = open(MIPC_DEV, O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	st->fd = fd;
	st->rx_len = 0;
	st->next_tx = 0;

	uint8_t rep[256];
	size_t rlen = 0;
	(void)mipc_exchange(st, MIPC_TEST_REQ, 0xff, NULL, 0,
			    MIPC_TEST_CNF, 2000, rep, sizeof(rep), &rlen);

	uint8_t open_pl[128];
	size_t oplen = 0;
	uint8_t ver[4];
	uint8_t usir = 1;
	wr_u32(ver, 2);
	buf_append_tlv(open_pl, sizeof(open_pl), &oplen, 0x0100, ver, 4);
	buf_append_tlv(open_pl, sizeof(open_pl), &oplen, 0x8101, "matisse-ims", 12);
	buf_append_tlv(open_pl, sizeof(open_pl), &oplen, 0x0102, &usir, 1);

	int r = mipc_exchange(st, MIPC_OPEN_REQ, 0xff, open_pl, oplen,
			      MIPC_OPEN_CNF, 3000, rep, sizeof(rep), &rlen);
	if (r < 0)
		return r;
	uint32_t res = 1;
	tlv_get_u32(rep, rlen, MIPC_TLV_RESULT, &res);
	if (res != 0) {
		fprintf(stderr, "matisse-imsd: OPEN refused result=%u\n", res);
		return -EIO;
	}

	static const uint16_t inds[] = {
		IND_IMS_STATE, IND_IMS_SUPPORT_ECC, IND_IMS_PDN, IND_IMS_NAPTR,
		IND_IMS_REG, IND_IMS_SIP_REG_INFO, IND_IMS_VOPS,
		IND_IMS_REG_REMAIN_TIME, IND_IMS_UI,
		IND_NW_REGISTER,
		IND_DATA_ACT_CALL, IND_DATA_DEACT_CALL,
		IND_DATA_MD_ACT_CALL, IND_DATA_MD_DEACT_CALL,
		0x4901, 0x4902, 0x4908, 0x4909, 0x490a, 0x490b, 0x490c,
	};
	int sub_ok = 0;
	for (size_t i = 0; i < sizeof(inds) / sizeof(inds[0]); i++) {
		uint8_t spl[16], idb[2];
		size_t slen = 0;
		wr_u16(idb, inds[i]);
		buf_append_tlv(spl, sizeof(spl), &slen, 0x0100, idb, 2);
		if (mipc_exchange(st, MIPC_REG_IND_REQ, 0xff, spl, slen,
				  MIPC_REG_IND_CNF, 1500, rep, sizeof(rep), &rlen) == 0) {
			uint32_t sr = 1;
			if (tlv_get_u32(rep, rlen, MIPC_TLV_RESULT, &sr) && sr == 0)
				sub_ok++;
		}
	}

	uint8_t cpl[16], cidb[2];
	size_t clen = 0;
	uint32_t spi_res = 1;
	wr_u16(cidb, MIPC_SPI_CMD);
	buf_append_tlv(cpl, sizeof(cpl), &clen, 0x0100, cidb, 2);
	if (mipc_exchange(st, MIPC_REG_CMD_REQ, 0xff, cpl, clen,
			  MIPC_REG_CMD_CNF, 2000, rep, sizeof(rep), &rlen) == 0)
		tlv_get_u32(rep, rlen, MIPC_TLV_RESULT, &spi_res);

	clen = 0;
	uint32_t call_res = 1;
	wr_u16(cidb, MIPC_CALL_APPROVE_CMD);
	buf_append_tlv(cpl, sizeof(cpl), &clen, 0x0100, cidb, 2);
	if (mipc_exchange(st, MIPC_REG_CMD_REQ, 0xff, cpl, clen,
			  MIPC_REG_CMD_CNF, 2000, rep, sizeof(rep), &rlen) == 0)
		tlv_get_u32(rep, rlen, MIPC_TLV_RESULT, &call_res);

	printf("matisse-imsd: MIPC ready (IND %d/%zu, SPI_CMD_REG=%u, CALL_APPROVE_REG=%u)\n",
	       sub_ok, sizeof(inds) / sizeof(inds[0]), spi_res, call_res);
	return 0;
}

int main(void)
{
	struct imsd_state st;
	memset(&st, 0, sizeof(st));
	st.fd = -1;
	st.ims_cid = -1;

	setlinebuf(stdout);
	setlinebuf(stderr);
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGPIPE, SIG_IGN);

	printf("matisse-imsd: starting on %s\n", MIPC_DEV);
	(void)connect_bus(&st);

	while (!g_stop) {
		if (st.fd < 0) {
			int r = open_and_handshake(&st);
			if (r < 0) {
				if (st.fd >= 0) {
					close(st.fd);
					st.fd = -1;
				}
				fprintf(stderr, "matisse-imsd: handshake failed (%d), retrying in 5s\n", r);
				struct pollfd dummy = { .fd = -1 };
				poll(&dummy, 0, 5000);
				continue;
			}
			if (enable_volte(&st) < 0)
				schedule_retry(&st, "initial VoLTE activation failed");
		}

		/* 主事件循环：稳态下 poll(-1) 完全阻塞，零轮询零唤醒 */
		int timeout_ms = -1;
		if (st.retry_scheduled) {
			uint64_t now = mono_ms();
			timeout_ms = (st.next_retry_ms > now) ? (int)(st.next_retry_ms - now) : 0;
		}

		struct pollfd p[2];
		nfds_t nfds = 1;
		p[0].fd = st.fd;
		p[0].events = POLLIN;
		p[0].revents = 0;
		int bfd = st.bus ? sd_bus_get_fd(st.bus) : -1;
		if (bfd >= 0) {
			p[1].fd = bfd;
			p[1].events = (short)sd_bus_get_events(st.bus);
			p[1].revents = 0;
			nfds = 2;
		}
		int pr = poll(p, nfds, timeout_ms);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			fprintf(stderr, "matisse-imsd: poll error: %s\n", strerror(errno));
			close(st.fd);
			st.fd = -1;
			continue;
		}
		if (pr == 0 && st.retry_scheduled) {
			st.retry_scheduled = false;
			if (!st.ims_registered) {
				if (enable_volte(&st) < 0)
					schedule_retry(&st, "IMS retry failed");
			}
			continue;
		}
		if (pr > 0) {
			if (nfds == 2 && p[1].revents != 0) {
				if (p[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
					fprintf(stderr, "matisse-imsd: D-Bus fd closed, will reconnect on next event\n");
					sd_bus_flush_close_unref(st.bus);
					st.bus = NULL;
				} else {
					int dr;
					while (st.bus && (dr = sd_bus_process(st.bus, NULL)) > 0)
						;
					if (dr < 0 && st.bus) {
						fprintf(stderr, "matisse-imsd: D-Bus process err: %s\n", strerror(-dr));
						sd_bus_flush_close_unref(st.bus);
						st.bus = NULL;
					}
				}
			}
			if (p[0].revents != 0) {
				if (p[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
					fprintf(stderr, "matisse-imsd: %s hung up, reconnecting\n", MIPC_DEV);
					close(st.fd);
					st.fd = -1;
					continue;
				}
				if (read_into_buf(&st) < 0) {
					fprintf(stderr, "matisse-imsd: read error, reconnecting\n");
					close(st.fd);
					st.fd = -1;
					continue;
				}
				uint16_t mid = 0, rtx = 0;
				uint8_t rps = 0;
				uint8_t pl[4096];
				size_t plen = 0;
				while (pop_frame(&st, &mid, &rps, &rtx, pl, sizeof(pl), &plen))
					handle_unsolicited(&st, mid, rps, rtx, pl, plen);
			}
		}
	}

	/* 优雅退出：仅发 CLOSE_REQ，不主动去激活 ims PDN */
	if (st.fd >= 0) {
		uint8_t rep[128];
		size_t rlen = 0;
		(void)mipc_exchange(&st, MIPC_CLOSE_REQ, 0xff, NULL, 0,
				    MIPC_CLOSE_CNF, 1000, rep, sizeof(rep), &rlen);
		close(st.fd);
	}
	sd_bus_flush_close_unref(st.bus);
	printf("matisse-imsd: exited cleanly\n");
	return 0;
}
