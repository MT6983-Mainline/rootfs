// SPDX-License-Identifier: GPL-2.0
/*
 * RPMB for the Microtrust TEE.
 *
 * The TEE owns the RPMB key and builds the RPMB frames itself; the REE daemon
 * only moves 512-byte frames to the device and back. On UFS this is done from
 * userspace with SG_IO on the ufs-bsg node (/dev/bsg/0:0:0:49476, the RPMB
 * well-known LUN) - the same thing the stock teei_daemon does, so no vendor
 * kernel driver is involved.
 *
 * Wire format (recovered from libteei_daemon_vfs.so, see ref/teei-android):
 *
 *   rpmb frame (512 bytes, big endian fields):
 *     [228..483] data, [484..499] nonce, [500..503] write counter,
 *     [504..505] address, [506..507] block count, [508..509] result,
 *     [510..511] request/response type (0x0001..0x0004 / 0x0N00)
 *
 *   SCSI CDB (12 bytes, constant): b5|a2 ec 00 01 00 00 00 00 02 00 00 00
 *     SECURITY PROTOCOL OUT/IN, protocol 0xEC, spec 1, length 0x200 BE
 *
 * The frame is the TEE's: it computes the MAC over these bytes, so this daemon
 * copies it verbatim in both directions.
 *
 * TEE-facing layouts:
 *   0x300 open      : returns the device fd, which the TEE echoes back
 *   0x310 command   : [0..1] u16 command (0=transfer, 1=capability),
 *                     [4..5] u16 block count, [6..] frame; response at +0
 *   0x306 close     : the TEE wraps every transfer in open/close
 *   0x303/0x305 blk : [0..3] u32 byte length, [4..] frame; response at +4
 */

#include "teed.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RPMB_SZ			512
#define RPMB_BSG_NODE		"/dev/bsg/0:0:0:49476"
#define RPMB_BSG_NODE_ALT	"/dev/0:0:0:49476"
#define RPMB_DEFAULT_MAX_BLOCKS	0x1e	/* what the stock daemon reports */

struct sg_io_v4 {
	int32_t guard;
	uint32_t protocol, subprotocol;
	uint32_t request_len;
	uint64_t request;
	uint64_t request_tag;
	uint32_t request_attr, request_priority, request_extra;
	int32_t max_response_len;
	uint64_t response;
	uint32_t dout_iovec_count, dout_xfer_len, din_iovec_count, din_xfer_len;
	uint64_t dout_xferp, din_xferp;
	uint32_t timeout, flags;
	uint64_t usr_ptr;
	int32_t spare_in;
	uint32_t driver_status, transport_status, device_status, retry_delay;
	uint32_t info, duration, response_len;
	int32_t din_resid, dout_resid;
	uint64_t generated_tag;
};

#define SG_IO			0x2285
#define BSG_PROTOCOL_SCSI	0
#define BSG_SUB_PROTOCOL_SCSI_CMD 0

/* RPMB request/response types */
#define RPMB_REQ_WRITE_KEY	0x0001
#define RPMB_REQ_READ_CNT	0x0002
#define RPMB_REQ_WRITE		0x0003
#define RPMB_REQ_READ		0x0004
#define RPMB_REQ_RESULT_READ	0x0005

static int rpmb_fd = -1;
static int rpmb_max_blocks = RPMB_DEFAULT_MAX_BLOCKS;
static uint32_t rpmb_counter;

static int sg_xfer(int out, const void *in, void *outb, size_t xfer_len)
{
	struct sg_io_v4 h;
	uint8_t sense[18];
	uint8_t cdb[12];
	int ret;

	memset(cdb, 0, sizeof(cdb));
	cdb[0] = out ? 0xB5 : 0xA2;	/* SECURITY PROTOCOL OUT / IN */
	cdb[1] = 0xEC;			/* JEDEC UFS RPMB */
	cdb[3] = 0x01;			/* protocol specific */
	cdb[6] = (uint8_t)((xfer_len >> 24) & 0xff);
	cdb[7] = (uint8_t)((xfer_len >> 16) & 0xff);
	cdb[8] = (uint8_t)((xfer_len >> 8) & 0xff);
	cdb[9] = (uint8_t)(xfer_len & 0xff);

	memset(&h, 0, sizeof(h));
	memset(sense, 0, sizeof(sense));
	h.guard = 'Q';
	h.protocol = BSG_PROTOCOL_SCSI;
	h.subprotocol = BSG_SUB_PROTOCOL_SCSI_CMD;
	h.request_len = sizeof(cdb);
	h.request = (uint64_t)(uintptr_t)cdb;
	h.max_response_len = sizeof(sense);
	h.response = (uint64_t)(uintptr_t)sense;
	h.timeout = 5000;
	if (out) {
		h.dout_xfer_len = (uint32_t)xfer_len;
		h.dout_xferp = (uint64_t)(uintptr_t)in;
	} else {
		h.din_xfer_len = (uint32_t)xfer_len;
		h.din_xferp = (uint64_t)(uintptr_t)outb;
	}

	ret = ioctl(rpmb_fd, SG_IO, &h);
	if (ret == 0 && h.device_status &&
	    (sense[2] & 0x0f) == 0x06 && (sense[12] == 0x29 || sense[12] == 0x28)) {
		/* UNIT ATTENTION (power-on/reset): the first RPMB command after
		 * boot always gets this; the SCSI layer would normally retry it
		 * for us, but bsg passthrough hands it straight up.
		 */
		h.device_status = h.transport_status = h.driver_status = 0;
		usleep(20000);
		ret = ioctl(rpmb_fd, SG_IO, &h);
		if (ret == 0 && h.device_status &&
		    (sense[2] & 0x0f) == 0x06 && sense[12] == 0x29) {
			h.device_status = h.transport_status = h.driver_status = 0;
			usleep(20000);
			ret = ioctl(rpmb_fd, SG_IO, &h);
		}
	}
	if (ret < 0) {
		teed_log(LOG_ERR, "rpmb: sg %s ioctl: %s", out ? "OUT" : "IN",
			 strerror(errno));
		return -errno;
	}
	if (h.device_status || h.transport_status || h.driver_status) {
		teed_log(LOG_ERR,
			 "rpmb: sg %s failed dev=0x%x trans=0x%x drv=0x%x sense[0..7]=%02x %02x %02x %02x %02x %02x %02x %02x",
			 out ? "OUT" : "IN", h.device_status, h.transport_status,
			 h.driver_status, sense[0], sense[1], sense[2], sense[3],
			 sense[4], sense[5], sense[6], sense[7]);
		teed_log(LOG_ERR, "rpmb: sense full: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
			 sense[0], sense[1], sense[2], sense[3], sense[4], sense[5],
			 sense[6], sense[7], sense[8], sense[9], sense[10], sense[11],
			 sense[12], sense[13], sense[14], sense[15], sense[16],
			 sense[17]);
		return -EIO;
	}
	return 0;
}

static uint16_t be16(const uint8_t *p)
{
	return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

/*
 * The frame belongs to the TEE and is covered by the MAC the TEE computed over
 * exactly these bytes - including bytes 484..499, the nonce.  Nothing in this
 * daemon may edit it: substituting a "nicer" nonce invalidates the MAC and the
 * device answers with 0x0002 (authentication failure), which the TEE reports as
 * TEE_ERROR_COMMUNICATION.  That is exactly what broke every SST write (the TEE
 * legitimately sends a zero nonce for write requests, where the write counter
 * provides the freshness).
 */
/*
 * Send one RPMB request and collect the response into the same frame.
 * Returns 0 on success, or the negative RPMB result code.
 */
static int rpmb_transfer(uint8_t *frame, uint16_t count)
{
	uint16_t type = be16(frame + 510);
	static uint8_t rsp[32 * RPMB_SZ];
	size_t out_len = RPMB_SZ;
	size_t in_len = RPMB_SZ;
	uint16_t result;
	int ret;

	if (!count)
		count = 1;
	if (count > 32)
		return -EINVAL;

	if (type < RPMB_REQ_WRITE_KEY || type > RPMB_REQ_READ)
		return -EINVAL;

	if (type == RPMB_REQ_WRITE)
		out_len = (size_t)count * RPMB_SZ;
	else if (type == RPMB_REQ_READ)
		in_len = (size_t)count * RPMB_SZ;

	ret = sg_xfer(1, frame, NULL, out_len);
	if (ret) {
		teed_log(LOG_ERR, "rpmb: type 0x%04x OUT (%zu B) failed", type, out_len);
		return ret;
	}

	if (type == RPMB_REQ_WRITE || type == RPMB_REQ_WRITE_KEY) {
		uint8_t res_req[RPMB_SZ];

		memset(res_req, 0, sizeof(res_req));
		res_req[510] = 0x00;
		res_req[511] = RPMB_REQ_RESULT_READ;
		ret = sg_xfer(1, res_req, NULL, RPMB_SZ);
		if (ret) {
			teed_log(LOG_ERR, "rpmb: type 0x%04x RESULT_READ OUT failed", type);
			return ret;
		}
	}

	memset(rsp, 0, in_len);
	ret = sg_xfer(0, NULL, rsp, in_len);
	if (ret) {
		teed_log(LOG_ERR, "rpmb: type 0x%04x IN (%zu B) failed", type, in_len);
		return ret;
	}

	memcpy(frame, rsp, in_len);

	if (type == RPMB_REQ_READ)
		result = be16(frame + (size_t)(count - 1) * RPMB_SZ + 508);
	else
		result = be16(frame + 508);
	if (result)
		return -(int)result;
	return 0;
}

/* vfs 0x300: the TEE opens the RPMB and echoes the returned fd back to us */
int rpmb_open_device(struct teed_ctx *ctx)
{
	(void)ctx;
	rpmb_fd = open(RPMB_BSG_NODE, O_RDWR);
	if (rpmb_fd < 0)
		rpmb_fd = open(RPMB_BSG_NODE_ALT, O_RDWR);
	if (rpmb_fd < 0) {
		teed_log(LOG_ERR, "rpmb: no bsg node (%s): %s", RPMB_BSG_NODE,
			 strerror(errno));
		return -1;
	}
	teed_log(LOG_INFO, "rpmb: %s (fd %d), max %d blocks", RPMB_BSG_NODE,
		 rpmb_fd, rpmb_max_blocks);
	return 0;
}

/* 0x310: {u16 cmd; u16 pad; u16 count; frame[512]} */
static int rpmb_command(struct teed_ctx *ctx, uint8_t *payload, int len)
{
	uint16_t cmd = (uint16_t)(payload[0] | (payload[1] << 8));
	uint16_t count = (uint16_t)(payload[4] | (payload[5] << 8));
	int ret;

	if (cmd == 1) {
		/* capability: the stock daemon answers 16 zero bytes, then
		 * max_block, then two bytes; the TEE takes the max block count
		 * from offset 16.
		 */
		uint8_t rsp[19];

		if (len < 19)
			return -EINVAL;
		memset(rsp, 0, sizeof(rsp));
		rsp[16] = (uint8_t)rpmb_max_blocks;
		rsp[17] = 1;
		rsp[18] = 0;
		memcpy(payload, rsp, sizeof(rsp));
		teed_log(LOG_DBG, "rpmb: capability -> max_block %d",
			 rpmb_max_blocks);
		return 0;
	}

	if (cmd != 0)
		return -EINVAL;
	if (!count)
		count = 1;

	uint16_t req_type = be16(payload + 6 + 510);

	/* the TEE leaves the count in its header, not in the frame */
	if (req_type == 3 || req_type == 4) {
		payload[6 + 506] = (uint8_t)(count >> 8);
		payload[6 + 507] = (uint8_t)(count & 0xff);
	}
	teed_log(LOG_DBG, "  req: type=0x%04x addr=%u cnt=%u wc=%u nonce=%02x%02x%02x%02x",
		 req_type, be16(payload + 6 + 504),
		 be16(payload + 6 + 506), be32(payload + 6 + 500),
		 payload[6 + 484], payload[6 + 485], payload[6 + 486],
		 payload[6 + 487]);
	teed_log(LOG_DBG, "rpmb: command transfer, %u block(s), type@+6=0x%04x type@+0=0x%04x",
		 count, req_type, be16(payload + 510));

	ret = rpmb_transfer(payload + 6, count);
	teed_log(LOG_DBG, "  rsp: type=0x%04x result=0x%04x cnt=%u addr=%u ret=%d",
		 be16(payload + 6 + 510), be16(payload + 6 + 508),
		 be16(payload + 6 + 506), be16(payload + 6 + 504), ret);

	/* response frame is handed back at the start of the payload */
	if (!ret) {
		size_t rsp_len = (req_type == RPMB_REQ_READ) ? (size_t)count * RPMB_SZ : RPMB_SZ;
		memmove(payload, payload + 6, rsp_len);
	}
	return ret;
}

/* 0x303 / 0x305: {u32 byte length; frame[512]} */
static int rpmb_blocks(uint8_t *payload)
{
	uint32_t len = (uint32_t)payload[0] | ((uint32_t)payload[1] << 8) |
		       ((uint32_t)payload[2] << 16) | ((uint32_t)payload[3] << 24);

	if (len < RPMB_SZ || len > 32 * RPMB_SZ)
		return -EINVAL;

	/* response lands in place at payload + 4 */
	return rpmb_transfer(payload + 4, (uint16_t)(len / RPMB_SZ));
}

int rpmb_handle(struct teed_ctx *ctx, struct teei_vfs_cmd *cmd, uint8_t *data)
{
	uint32_t a0 = (uint32_t)cmd->args.read_args.fd;

	switch (cmd->func) {
	case TZ_VFS_RPMB_OPEN:
		if (rpmb_fd < 0 && rpmb_open_device(ctx))
			return -ENODEV;
		return rpmb_fd;

	case TZ_VFS_RPMB_GET_CNT:
		/* sample the device counter straight from the hardware */
		memset(data, 0, 4);
		if (rpmb_fd < 0)
			return -ENODEV;
		{
			uint8_t frame[RPMB_SZ];
			int r;

			memset(frame, 0, sizeof(frame));
			frame[511] = RPMB_REQ_READ_CNT;
			r = rpmb_transfer(frame, 1);
			if (r)
				return r;
			rpmb_counter = be32(frame + 500);
			memcpy(data, &rpmb_counter, sizeof(rpmb_counter));
		}
		return 0;

	case TZ_VFS_RPMB_PROG_KEY:
		/* the key is programmed by the TEE, not by us */
		return 0;

	case TZ_VFS_RPMB_MISC:		/* 0x310 */
		return rpmb_command(ctx, data, (int)cmd->cmd_size);

	case TZ_VFS_RPMB_WRITE2:	/* 0x306: close (OPEN/transfer/CLOSE) */
		if (rpmb_fd >= 0) {
			close(rpmb_fd);
			rpmb_fd = -1;
		}
		return 0;

	case TZ_VFS_RPMB_READ:		/* 0x303 */
	case TZ_VFS_RPMB_READ2:		/* 0x305 */
	case TZ_VFS_RPMB_WRITE:		/* 0x304 */
		return rpmb_blocks(data);
	}

	teed_log(LOG_ERR, "rpmb: unsupported func 0x%x (args 0x%x)", cmd->func, a0);
	return -ENOSYS;
}

int rpmb_init(struct teed_ctx *ctx)
{
	srand((unsigned)getpid() ^ (unsigned)time(NULL));
	rpmb_open_device(ctx);
	return 0;
}
