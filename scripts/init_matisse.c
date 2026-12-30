/*
 * Redmi K50 Pro (matisse / MT6983) 无 libc 静态诊断 init (/init_matisse)
 * Phase 3A: 在 Phase 2 基础上验证 /sys/firmware/fdt、Clk、Pinctrl/GPIO、
 *           SCPSYS、SPMI 与 MT6363/MT6373/MT6685 Regulator 绑定后安全退回 Bootloader
 */

#define AT_FDCWD -100
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR 2
#define O_DIRECTORY 040000
#define O_NONBLOCK 04000
#define O_CLOEXEC 02000000

#define MS_NOSUID 2
#define MS_NODEV 4
#define MS_NOEXEC 8
#define MS_STRICTATIME (1UL << 24)

struct timespec {
	long tv_sec;
	long tv_nsec;
};

struct linux_dirent64 {
	unsigned long d_ino;
	long d_off;
	unsigned short d_reclen;
	unsigned char d_type;
	char d_name[];
};

static long ksys(long n, long a, long b, long c, long d, long e)
{
	register long x0 asm("x0") = a;
	register long x1 asm("x1") = b;
	register long x2 asm("x2") = c;
	register long x3 asm("x3") = d;
	register long x4 asm("x4") = e;
	register long x8 asm("x8") = n;
	asm volatile("svc 0"
		     : "+r"(x0)
		     : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8)
		     : "memory");
	return x0;
}

static long mount_(const char *src, const char *tgt, const char *fstype,
		   unsigned long flags, const void *data)
{
	return ksys(40, (long)src, (long)tgt, (long)fstype, flags, (long)data);
}

static long openat(long dirfd, const char *path, long flags, long mode)
{
	return ksys(56, dirfd, (long)path, flags, mode, 0);
}

static long close_(long fd)
{
	return ksys(57, fd, 0, 0, 0, 0);
}

static long getdents64_(long fd, void *dirp, unsigned long count)
{
	return ksys(61, fd, (long)dirp, count, 0, 0);
}

static long read_(long fd, void *buf, unsigned long len)
{
	return ksys(63, fd, (long)buf, len, 0, 0);
}

static long write_(long fd, const void *buf, unsigned long len)
{
	return ksys(64, fd, (long)buf, len, 0, 0);
}

static long readlinkat_(long dirfd, const char *path, char *buf, unsigned long bufsz)
{
	return ksys(78, dirfd, (long)path, (long)buf, bufsz, 0);
}

static long mkdirat(long dirfd, const char *path, long mode)
{
	return ksys(34, dirfd, (long)path, mode, 0, 0);
}

static long nanosleep_(const struct timespec *req)
{
	return ksys(101, (long)req, 0, 0, 0, 0);
}

static unsigned long slen(const char *s)
{
	unsigned long n = 0;
	while (s[n])
		n++;
	return n;
}

static int streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static int strcontains(const char *hay, const char *needle)
{
	unsigned long i, j;
	if (!*needle)
		return 1;
	for (i = 0; hay[i]; i++) {
		for (j = 0; needle[j] && hay[i + j] == needle[j]; j++)
			;
		if (!needle[j])
			return 1;
	}
	return 0;
}

static void sappend(char *dst, unsigned long max, const char *src)
{
	unsigned long d = slen(dst);
	unsigned long i = 0;
	while (src[i] && d + 1 < max)
		dst[d++] = src[i++];
	dst[d] = '\0';
}

static const char *basename_of(const char *p)
{
	const char *last = p;
	while (*p) {
		if (*p == '/')
			last = p + 1;
		p++;
	}
	return last;
}

static int g_kmsg_fd = -1;
static int g_tty_fd = -1;

static void log_str(const char *s)
{
	unsigned long n = slen(s);
	if (g_tty_fd >= 0)
		write_(g_tty_fd, s, n);
	if (g_kmsg_fd >= 0)
		write_(g_kmsg_fd, s, n);
}

static void log_uint(unsigned long v)
{
	char buf[24];
	int i = 0;
	if (v == 0) {
		log_str("0");
		return;
	}
	while (v > 0) {
		buf[i++] = '0' + (v % 10);
		v /= 10;
	}
	while (i > 0) {
		char c = buf[--i];
		if (g_tty_fd >= 0)
			write_(g_tty_fd, &c, 1);
		if (g_kmsg_fd >= 0)
			write_(g_kmsg_fd, &c, 1);
	}
}

static void read_trimmed(const char *path, char *out, unsigned long max)
{
	long fd = openat(AT_FDCWD, path, O_RDONLY | O_CLOEXEC, 0);
	out[0] = '\0';
	if (fd < 0)
		return;
	long n = read_(fd, out, max - 1);
	close_(fd);
	if (n <= 0) {
		out[0] = '\0';
		return;
	}
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
		n--;
	out[n] = '\0';
}

static void dump_file(const char *label, const char *path, long max_bytes)
{
	char buf[1024];
	long fd = openat(AT_FDCWD, path, O_RDONLY | O_CLOEXEC, 0);
	log_str(label);
	if (fd < 0) {
		log_str("(open failed)\n");
		return;
	}
	long n = read_(fd, buf, max_bytes < (long)sizeof(buf) - 1 ? max_bytes : (long)sizeof(buf) - 1);
	close_(fd);
	if (n > 0) {
		buf[n] = '\0';
		log_str(buf);
		if (buf[n - 1] != '\n')
			log_str("\n");
	} else {
		log_str("(empty)\n");
	}
}

static void check_fdt_sysfs(void)
{
	char buf[4096];
	long fd = openat(AT_FDCWD, "/sys/firmware/fdt", O_RDONLY | O_CLOEXEC, 0);
	unsigned long total = 0;

	log_str("[PHASE3A-FDT] /sys/firmware/fdt: ");
	if (fd < 0) {
		log_str("MISSING\n");
		return;
	}
	for (;;) {
		long n = read_(fd, buf, sizeof(buf));
		if (n <= 0)
			break;
		total += (unsigned long)n;
	}
	close_(fd);
	log_str("OK size=");
	log_uint(total);
	log_str(" bytes\n");
}

static void check_dir_items(const char *label, const char *dir_path)
{
	char dbuf[4096];
	long fd = openat(AT_FDCWD, dir_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	unsigned long count = 0;

	log_str(label);
	if (fd < 0) {
		log_str(" (open failed)\n");
		return;
	}
	log_str(": ");
	for (;;) {
		long n = getdents64_(fd, dbuf, sizeof(dbuf));
		long pos = 0;
		if (n <= 0)
			break;
		while (pos < n) {
			struct linux_dirent64 *d = (struct linux_dirent64 *)(dbuf + pos);
			if (!streq(d->d_name, ".") && !streq(d->d_name, "..")) {
				if (count > 0)
					log_str(", ");
				log_str(d->d_name);
				count++;
			}
			pos += d->d_reclen;
		}
	}
	close_(fd);
	log_str(" (total=");
	log_uint(count);
	log_str(")\n");
}

static void check_soc_driver(const char *devname)
{
	char path[256];
	char link[256];
	long n;

	path[0] = '\0';
	sappend(path, sizeof(path), "/sys/devices/platform/soc/");
	sappend(path, sizeof(path), devname);
	sappend(path, sizeof(path), "/driver");

	n = readlinkat_(AT_FDCWD, path, link, sizeof(link) - 1);
	log_str("  - ");
	log_str(devname);
	if (n > 0) {
		link[n] = '\0';
		log_str(" -> driver=");
		log_str(basename_of(link));
		log_str("\n");
	} else {
		log_str(" -> NO_DRIVER\n");
	}
}

static void check_spmi_and_regulators(void)
{
	char dbuf[4096];
	char pbuf[256];
	char link[256];
	char name_val[96];
	char uv_val[48];
	char st_val[48];
	long fd, n, pos;
	unsigned long total = 0;

	fd = openat(AT_FDCWD, "/sys/bus/spmi/devices", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	log_str("[PHASE3A-SPMI] devices:\n");
	if (fd < 0) {
		log_str("  (open /sys/bus/spmi/devices failed)\n");
	} else {
		while ((n = getdents64_(fd, dbuf, sizeof(dbuf))) > 0) {
			pos = 0;
			while (pos < n) {
				struct linux_dirent64 *d = (struct linux_dirent64 *)(dbuf + pos);
				if (!streq(d->d_name, ".") && !streq(d->d_name, "..")) {
					pbuf[0] = '\0';
					sappend(pbuf, sizeof(pbuf), "/sys/bus/spmi/devices/");
					sappend(pbuf, sizeof(pbuf), d->d_name);
					sappend(pbuf, sizeof(pbuf), "/driver");
					long ln = readlinkat_(AT_FDCWD, pbuf, link, sizeof(link) - 1);
					log_str("  - ");
					log_str(d->d_name);
					if (ln > 0) {
						link[ln] = '\0';
						log_str(" -> driver=");
						log_str(basename_of(link));
					} else {
						log_str(" -> NO_DRIVER");
					}
					log_str("\n");
				}
				pos += d->d_reclen;
			}
		}
		close_(fd);
	}

	fd = openat(AT_FDCWD, "/sys/class/regulator", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	log_str("[PHASE3A-REGULATOR] key rails:\n");
	if (fd < 0) {
		log_str("  (open /sys/class/regulator failed)\n");
		return;
	}
	while ((n = getdents64_(fd, dbuf, sizeof(dbuf))) > 0) {
		pos = 0;
		while (pos < n) {
			struct linux_dirent64 *d = (struct linux_dirent64 *)(dbuf + pos);
			if (!streq(d->d_name, ".") && !streq(d->d_name, "..")) {
				total++;
				pbuf[0] = '\0';
				sappend(pbuf, sizeof(pbuf), "/sys/class/regulator/");
				sappend(pbuf, sizeof(pbuf), d->d_name);
				sappend(pbuf, sizeof(pbuf), "/name");
				read_trimmed(pbuf, name_val, sizeof(name_val));
				if (strcontains(name_val, "vemc") ||
				    strcontains(name_val, "vufs") ||
				    strcontains(name_val, "vusb") ||
				    strcontains(name_val, "vio18") ||
				    strcontains(name_val, "vtp") ||
				    strcontains(name_val, "dummy")) {
					pbuf[0] = '\0';
					sappend(pbuf, sizeof(pbuf), "/sys/class/regulator/");
					sappend(pbuf, sizeof(pbuf), d->d_name);
					sappend(pbuf, sizeof(pbuf), "/microvolts");
					read_trimmed(pbuf, uv_val, sizeof(uv_val));

					pbuf[0] = '\0';
					sappend(pbuf, sizeof(pbuf), "/sys/class/regulator/");
					sappend(pbuf, sizeof(pbuf), d->d_name);
					sappend(pbuf, sizeof(pbuf), "/state");
					read_trimmed(pbuf, st_val, sizeof(st_val));

					log_str("  - ");
					log_str(d->d_name);
					log_str(" name=");
					log_str(name_val);
					log_str(" uV=");
					log_str(uv_val[0] ? uv_val : "?");
					log_str(" state=");
					log_str(st_val[0] ? st_val : "?");
					log_str("\n");
				}
			}
			pos += d->d_reclen;
		}
	}
	close_(fd);
	log_str("  total regulators=");
	log_uint(total);
	log_str("\n");
}

static void log_buf_lines(const char *prefix, const char *buf, long len, int max_lines)
{
	long i = 0;
	int line_no = 0;

	while (i < len) {
		long start = i;
		char line[256];
		long l = 0;

		while (i < len && buf[i] != '\n')
			i++;
		l = i - start;
		if (i < len && buf[i] == '\n')
			i++;

		if (l == 0)
			continue;
		if (l >= (long)sizeof(line))
			l = (long)sizeof(line) - 1;
		for (long k = 0; k < l; k++)
			line[k] = buf[start + k];
		line[l] = '\0';

		if (line_no < max_lines ||
		    strcontains(line, "sda") ||
		    strcontains(line, "sdb") ||
		    strcontains(line, "sdc") ||
		    strcontains(line, "boot_a") ||
		    strcontains(line, "expdb") ||
		    strcontains(line, "super") ||
		    strcontains(line, "userdata")) {
			log_str(prefix);
			log_str(line);
			log_str("\n");
		}
		line_no++;
	}
	log_str("[PHASE3B-UFS] /proc/partitions non-empty lines=");
	log_uint((unsigned long)line_no);
	log_str("\n");
}

static void check_ufs_readonly(void)
{
	char dbuf[4096];
	char pbuf[256];
	char val[96];
	char partbuf[4096];
	struct timespec wait_ts = { 1, 0 };
	long fd, n, pos, total_read = 0;
	int waited = 0;

	/* UFS 链路与 SCSI 磁盘扫描为异步，最多轮询等待 4 秒 */
	for (waited = 0; waited < 4; waited++) {
		fd = openat(AT_FDCWD, "/sys/block/sda", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
		if (fd >= 0) {
			close_(fd);
			break;
		}
		nanosleep_(&wait_ts);
	}

	log_str("[PHASE3B-UFS] /sys/block sd* devices (waited_s=");
	log_uint((unsigned long)waited);
	log_str("):\n");

	fd = openat(AT_FDCWD, "/sys/block", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	if (fd < 0) {
		log_str("  (open /sys/block failed)\n");
	} else {
		unsigned long sd_cnt = 0;
		while ((n = getdents64_(fd, dbuf, sizeof(dbuf))) > 0) {
			pos = 0;
			while (pos < n) {
				struct linux_dirent64 *d = (struct linux_dirent64 *)(dbuf + pos);
				if (d->d_name[0] == 's' && d->d_name[1] == 'd') {
					char vendor[48], model[48], rev[32], ro_val[16];
					sd_cnt++;

					pbuf[0] = '\0';
					sappend(pbuf, sizeof(pbuf), "/sys/block/");
					sappend(pbuf, sizeof(pbuf), d->d_name);
					sappend(pbuf, sizeof(pbuf), "/size");
					read_trimmed(pbuf, val, sizeof(val));

					pbuf[0] = '\0';
					sappend(pbuf, sizeof(pbuf), "/sys/block/");
					sappend(pbuf, sizeof(pbuf), d->d_name);
					sappend(pbuf, sizeof(pbuf), "/ro");
					read_trimmed(pbuf, ro_val, sizeof(ro_val));

					pbuf[0] = '\0';
					sappend(pbuf, sizeof(pbuf), "/sys/block/");
					sappend(pbuf, sizeof(pbuf), d->d_name);
					sappend(pbuf, sizeof(pbuf), "/device/vendor");
					read_trimmed(pbuf, vendor, sizeof(vendor));

					pbuf[0] = '\0';
					sappend(pbuf, sizeof(pbuf), "/sys/block/");
					sappend(pbuf, sizeof(pbuf), d->d_name);
					sappend(pbuf, sizeof(pbuf), "/device/model");
					read_trimmed(pbuf, model, sizeof(model));

					pbuf[0] = '\0';
					sappend(pbuf, sizeof(pbuf), "/sys/block/");
					sappend(pbuf, sizeof(pbuf), d->d_name);
					sappend(pbuf, sizeof(pbuf), "/device/rev");
					read_trimmed(pbuf, rev, sizeof(rev));

					log_str("  - ");
					log_str(d->d_name);
					log_str(" sectors=");
					log_str(val[0] ? val : "?");
					log_str(" ro=");
					log_str(ro_val[0] ? ro_val : "?");
					log_str(" vendor=");
					log_str(vendor[0] ? vendor : "?");
					log_str(" model=");
					log_str(model[0] ? model : "?");
					log_str(" rev=");
					log_str(rev[0] ? rev : "?");
					log_str("\n");
				}
				pos += d->d_reclen;
			}
		}
		close_(fd);
		log_str("  total sd devices=");
		log_uint(sd_cnt);
		log_str("\n");
	}

	fd = openat(AT_FDCWD, "/proc/partitions", O_RDONLY | O_CLOEXEC, 0);
	if (fd < 0) {
		log_str("[PHASE3B-UFS] /proc/partitions open failed\n");
		return;
	}
	while (total_read < (long)sizeof(partbuf) - 1) {
		n = read_(fd, partbuf + total_read, (unsigned long)((long)sizeof(partbuf) - 1 - total_read));
		if (n <= 0)
			break;
		total_read += n;
	}
	close_(fd);
	partbuf[total_read] = '\0';
	log_str("[PHASE3B-UFS] /proc/partitions (bytes=");
	log_uint((unsigned long)total_read);
	log_str("):\n");
	log_buf_lines("  ", partbuf, total_read, 25);
}

static void check_usb_gadget(void)
{
	char dbuf[4096];
	char pbuf[256];
	char state[48], cur_spd[48], max_spd[48], func[64];
	long fd, n, pos;
	unsigned long udc_cnt = 0;

	log_str("[PHASE3B-USB] /sys/class/udc:\n");
	fd = openat(AT_FDCWD, "/sys/class/udc", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	if (fd < 0) {
		log_str("  (open /sys/class/udc failed)\n");
	} else {
		while ((n = getdents64_(fd, dbuf, sizeof(dbuf))) > 0) {
			pos = 0;
			while (pos < n) {
				struct linux_dirent64 *d = (struct linux_dirent64 *)(dbuf + pos);
				if (!streq(d->d_name, ".") && !streq(d->d_name, "..")) {
					udc_cnt++;
					pbuf[0] = '\0';
					sappend(pbuf, sizeof(pbuf), "/sys/class/udc/");
					sappend(pbuf, sizeof(pbuf), d->d_name);
					sappend(pbuf, sizeof(pbuf), "/state");
					read_trimmed(pbuf, state, sizeof(state));

					pbuf[0] = '\0';
					sappend(pbuf, sizeof(pbuf), "/sys/class/udc/");
					sappend(pbuf, sizeof(pbuf), d->d_name);
					sappend(pbuf, sizeof(pbuf), "/current_speed");
					read_trimmed(pbuf, cur_spd, sizeof(cur_spd));

					pbuf[0] = '\0';
					sappend(pbuf, sizeof(pbuf), "/sys/class/udc/");
					sappend(pbuf, sizeof(pbuf), d->d_name);
					sappend(pbuf, sizeof(pbuf), "/maximum_speed");
					read_trimmed(pbuf, max_spd, sizeof(max_spd));

					pbuf[0] = '\0';
					sappend(pbuf, sizeof(pbuf), "/sys/class/udc/");
					sappend(pbuf, sizeof(pbuf), d->d_name);
					sappend(pbuf, sizeof(pbuf), "/function");
					read_trimmed(pbuf, func, sizeof(func));

					log_str("  - ");
					log_str(d->d_name);
					log_str(" state=");
					log_str(state[0] ? state : "?");
					log_str(" speed=");
					log_str(cur_spd[0] ? cur_spd : "?");
					log_str("/");
					log_str(max_spd[0] ? max_spd : "?");
					log_str(" func=");
					log_str(func[0] ? func : "?");
					log_str("\n");
				}
				pos += d->d_reclen;
			}
		}
		close_(fd);
		log_str("  total udc=");
		log_uint(udc_cnt);
		log_str("\n");
	}

	fd = openat(AT_FDCWD, "/dev/ttyGS0", O_RDONLY | O_NONBLOCK | O_CLOEXEC, 0);
	log_str("[PHASE3B-USB] /dev/ttyGS0: ");
	if (fd >= 0) {
		close_(fd);
		log_str("PRESENT\n");
	} else {
		log_str("ABSENT\n");
	}
}

static void check_drm_display(void)
{
	char val[128];

	log_str("[PHASE4B-DRM] display pipeline bindings:\n");
	check_soc_driver("14000000.dispsys_config");
	check_soc_driver("14001000.disp_mutex");
	check_soc_driver("14002000.disp_ovl");
	check_soc_driver("14006000.disp_rdma");
	check_soc_driver("14015000.disp_dsc_wrap");
	check_soc_driver("14017000.dsi");
	check_soc_driver("11e50000.mipi_tx_config");

	check_dir_items("[PHASE4B-DRM] /sys/class/drm", "/sys/class/drm");

	read_trimmed("/sys/class/drm/card0-DSI-1/status", val, sizeof(val));
	log_str("  card0-DSI-1 status=");
	log_str(val[0] ? val : "(none)");
	read_trimmed("/sys/class/drm/card0-DSI-1/enabled", val, sizeof(val));
	log_str(" enabled=");
	log_str(val[0] ? val : "(none)");
	log_str("\n");

	read_trimmed("/sys/class/drm/card0-DSI-1/modes", val, sizeof(val));
	log_str("  card0-DSI-1 modes=");
	log_str(val[0] ? val : "(none)");
	log_str("\n");

	check_dir_items("[PHASE4B-DRM] /sys/class/graphics", "/sys/class/graphics");
	read_trimmed("/sys/class/graphics/fb0/name", val, sizeof(val));
	log_str("  fb0 name=");
	log_str(val[0] ? val : "(none)");
	read_trimmed("/sys/class/graphics/fb0/virtual_size", val, sizeof(val));
	log_str(" virtual_size=");
	log_str(val[0] ? val : "(none)");
	log_str("\n");

	check_dir_items("[PHASE4B-DRM] /sys/class/backlight", "/sys/class/backlight");
}

static long reboot_bootloader(void)
{
	/* LINUX_REBOOT_MAGIC1=0xfee1dead, MAGIC2=0x28121969 (672274793),
	 * CMD_RESTART2=0xa1b2c3d4, SYS_reboot=142 on arm64 */
	return ksys(142, 0xfee1deadL, 672274793L, 0xa1b2c3d4L, (long)"bootloader", 0);
}

void _start(void)
{
	unsigned long tick = 0;
	struct timespec ts = { 2, 0 };

	mkdirat(AT_FDCWD, "/dev", 0755);
	mount_("devtmpfs", "/dev", "devtmpfs", MS_NOSUID | MS_STRICTATIME, "mode=0755");

	mkdirat(AT_FDCWD, "/proc", 0755);
	mount_("proc", "/proc", "proc", MS_NOSUID | MS_NOEXEC | MS_NODEV, 0);

	mkdirat(AT_FDCWD, "/sys", 0755);
	mount_("sysfs", "/sys", "sysfs", MS_NOSUID | MS_NOEXEC | MS_NODEV, 0);

	mkdirat(AT_FDCWD, "/sys/fs/pstore", 0755);
	mount_("pstore", "/sys/fs/pstore", "pstore", MS_NOSUID | MS_NOEXEC | MS_NODEV, 0);

	g_kmsg_fd = openat(AT_FDCWD, "/dev/kmsg", O_WRONLY | O_CLOEXEC, 0);
	g_tty_fd = openat(AT_FDCWD, "/dev/tty0", O_RDWR | O_CLOEXEC, 0);

	log_str("\n\n==============================================\n");
	log_str("  Redmi K50 Pro (matisse / MT6983) Mainline\n");
	log_str("  Linux v7.3 Phase 3A Core Bring-up Check\n");
	log_str("==============================================\n");

	dump_file("[VERSION] ", "/proc/version", 256);
	check_fdt_sysfs();

	log_str("[PHASE3A-SOC] platform driver bindings:\n");
	check_soc_driver("10000000.syscon");
	check_soc_driver("10001000.syscon");
	check_soc_driver("1000c000.syscon");
	check_soc_driver("11036000.syscon");
	check_soc_driver("1c013000.syscon");
	check_soc_driver("10005000.pinctrl");
	check_soc_driver("1c001000.power-controller");
	check_soc_driver("1c015000.spmi");

	log_str("[PHASE3B-SOC] platform driver bindings:\n");
	check_soc_driver("112b0000.ufshci");
	check_soc_driver("11e43000.usb-phy");
	check_soc_driver("11201000.usb");

	log_str("[PHASE4A-SOC] platform driver bindings:\n");
	check_soc_driver("1e800000.syscon");
	check_soc_driver("14000000.syscon");
	check_soc_driver("14400000.syscon");
	check_soc_driver("1e827000.mminfra-debug");
	check_soc_driver("1e801000.smi");
	check_soc_driver("1e80f000.smi");
	check_soc_driver("14021000.smi-larb");
	check_soc_driver("14022000.smi-larb");
	check_soc_driver("14421000.smi-larb");
	check_soc_driver("14422000.smi-larb");
	check_soc_driver("1e802000.iommu");
	check_soc_driver("1e810000.iommu");
	check_soc_driver("1e980000.gce");
	check_soc_driver("1e990000.gce");

	check_dir_items("[PHASE3A-GPIO] /sys/class/gpio", "/sys/class/gpio");
	check_spmi_and_regulators();
	check_ufs_readonly();
	check_usb_gadget();
	check_drm_display();

	log_str("\n[INFO] Phase 3B: printing 6 heartbeats then rebooting to bootloader...\n");

	for (tick = 0; tick < 6; tick++) {
		log_str("[matisse-init] alive heartbeat=");
		log_uint(tick);
		log_str("\n");
		nanosleep_(&ts);
	}

	log_str("[PHASE3B-USB-POST] re-checking UDC state after wait window:\n");
	check_usb_gadget();

	log_str("[matisse-init] calling SYS_reboot(bootloader)...\n");
	reboot_bootloader();

	log_str("[matisse-init] reboot returned! entering fallback heartbeat...\n");
	for (;;) {
		log_str("[matisse-init] fallback heartbeat=");
		log_uint(tick++);
		log_str("\n");
		nanosleep_(&ts);
	}
}
