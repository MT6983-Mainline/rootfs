// SPDX-License-Identifier: GPL-2.0-only
/*
 * matisse-steinerd: Redmi K50 Pro (matisse / MT6983) 原生 org.steinerd 传感器服务
 *
 * 为 Denial (deniald / denial-apps/settings / denial-apps/sensors / Flutter 控制中心)
 * 提供兼容 org.steinerd.Sensors1 接口的系统 D-Bus 服务，并融合前置屏下 ALS
 * (matisse-als / tcs3701_als) 与后置 ALS (matisse-back-als / tcs3408_back)，
 * 实现 360° 双光感融合、快升稳降非对称滤波及屏下光感灵敏度标定。
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <time.h>
#include <unistd.h>
#include <systemd/sd-bus.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define STEINERD_BUS_NAME   "org.steinerd"
#define STEINERD_OBJ_PATH   "/org/steinerd"
#define STEINERD_IFACE      "org.steinerd.Sensors1"
#define IIO_BASE_DIR        "/sys/bus/iio/devices"
#define BL_POWER_PATH       "/sys/class/backlight/l11/bl_power"

#define MAX_CLAIMS          128
#define MAX_PATH_LEN        256
#define MAX_OWNER_LEN       64
#define MAX_LUX             30000.0

/* 传感器类型位掩码 */
enum sensor_kind {
	SENSOR_LIGHT       = 0,
	SENSOR_ORIENTATION = 1,
	SENSOR_PROXIMITY   = 2,
	SENSOR_ACCEL       = 3,
	SENSOR_GYRO        = 4,
	SENSOR_COMPASS     = 5,
	SENSOR_COUNT       = 6,
};

static const char *const sensor_names[SENSOR_COUNT] = {
	[SENSOR_LIGHT]       = "light",
	[SENSOR_ORIENTATION] = "orientation",
	[SENSOR_PROXIMITY]   = "proximity",
	[SENSOR_ACCEL]       = "accel",
	[SENSOR_GYRO]        = "gyro",
	[SENSOR_COMPASS]     = "compass",
};

struct claim_entry {
	bool used;
	char owner[MAX_OWNER_LEN];
	uint32_t mask; /* 位 i 表示已 claim sensor_kind i */
};

struct iio_dev_info {
	bool present;
	char path[MAX_PATH_LEN];
	double scale;
	double mount[9]; /* 行主序 3x3 旋转矩阵 */
	bool has_mount;
};

struct app_state {
	sd_bus *bus;
	sd_bus_slot *vtable_slot;
	sd_bus_slot *owner_slot;

	struct claim_entry claims[MAX_CLAIMS];
	int claim_counts[SENSOR_COUNT];

	/* 动态发现的 IIO 设备 */
	struct iio_dev_info als;
	struct iio_dev_info back_als;
	struct iio_dev_info accel;
	struct iio_dev_info gyro;
	struct iio_dev_info mag;
	double mag_rot_scale;
	bool mag_has_rot;

	/* 标定与滤波参数（可由 /etc/default/matisse-steinerd 覆盖） */
	double als_gain;
	double als_gamma;
	double als_back_weight;
	int poll_ms;

	/* 实时传感器对外属性状态 */
	double light_lux;
	bool light_emitted;
	double filtered_lux;
	bool filter_init;
	int dark_streak;
	double last_front_lux;
	double last_back_lux;
	double last_fused_lux;
	uint64_t last_light_log_ms;

	const char *orientation;
	const char *orient_candidate;
	int orient_streak;
	double accel_vec[3];
	double accel_emitted[3];
	bool accel_has_emitted;

	double gyro_vec[3];
	double gyro_emitted[3];
	bool gyro_has_emitted;

	double heading;
	uint8_t heading_accuracy;
	bool heading_has_emitted;

	/* 屏幕开关状态 */
	bool screen_on;
};

static volatile sig_atomic_t g_stop = 0;

static void handle_signal(int sig)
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

static int read_sysfs_str(const char *path, char *buf, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	ssize_t n = read(fd, buf, size - 1);
	int saved = errno;
	close(fd);
	if (n < 0)
		return -saved;

	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
		buf[--n] = '\0';
	return 0;
}

static int read_sysfs_double(const char *dir, const char *attr, double *out)
{
	char full[MAX_PATH_LEN];
	char buf[64];
	int ret;

	ret = snprintf(full, sizeof(full), "%s/%s", dir, attr);
	if (ret < 0 || (size_t)ret >= sizeof(full))
		return -ENAMETOOLONG;

	ret = read_sysfs_str(full, buf, sizeof(buf));
	if (ret < 0)
		return ret;

	char *end = NULL;
	errno = 0;
	double v = strtod(buf, &end);
	if (errno != 0 || end == buf)
		return -EINVAL;

	*out = v;
	return 0;
}

static void init_identity_mount(double m[9])
{
	m[0] = 1.0; m[1] = 0.0; m[2] = 0.0;
	m[3] = 0.0; m[4] = 1.0; m[5] = 0.0;
	m[6] = 0.0; m[7] = 0.0; m[8] = 1.0;
}

/* 解析 IIO mount_matrix 格式: "a, b, c; d, e, f; g, h, i" */
static bool parse_mount_matrix(const char *dir, const char *attr, double m[9])
{
	char full[MAX_PATH_LEN];
	char buf[128];

	init_identity_mount(m);
	if (snprintf(full, sizeof(full), "%s/%s", dir, attr) >= (int)sizeof(full))
		return false;
	if (read_sysfs_str(full, buf, sizeof(buf)) < 0)
		return false;

	double tmp[9];
	int got = sscanf(buf, " %lf , %lf , %lf ; %lf , %lf , %lf ; %lf , %lf , %lf",
			 &tmp[0], &tmp[1], &tmp[2],
			 &tmp[3], &tmp[4], &tmp[5],
			 &tmp[6], &tmp[7], &tmp[8]);
	if (got != 9)
		return false;

	memcpy(m, tmp, sizeof(tmp));
	return true;
}

static void apply_mount_matrix(const struct iio_dev_info *dev,
			       double rx, double ry, double rz,
			       double *ox, double *oy, double *oz)
{
	const double *m = dev->mount;
	*ox = m[0] * rx + m[1] * ry + m[2] * rz;
	*oy = m[3] * rx + m[4] * ry + m[5] * rz;
	*oz = m[6] * rx + m[7] * ry + m[8] * rz;
}

static void discover_iio_devices(struct app_state *st)
{
	DIR *dir = opendir(IIO_BASE_DIR);
	if (!dir) {
		fprintf(stderr, "matisse-steinerd: opendir %s failed: %s\n",
			IIO_BASE_DIR, strerror(errno));
		return;
	}

	init_identity_mount(st->accel.mount);
	init_identity_mount(st->gyro.mount);
	init_identity_mount(st->mag.mount);
	st->als.scale = 1.0;
	st->back_als.scale = 1.0;
	st->accel.scale = 0.001;
	st->gyro.scale = 0.000001;
	st->mag.scale = 0.001;
	st->mag_rot_scale = 0.000174533;

	struct dirent *ent;
	while ((ent = readdir(dir)) != NULL) {
		if (strncmp(ent->d_name, "iio:device", 10) != 0)
			continue;

		char dev_path[MAX_PATH_LEN];
		char name_path[MAX_PATH_LEN];
		char name[64];

		if (snprintf(dev_path, sizeof(dev_path), "%s/%s",
			     IIO_BASE_DIR, ent->d_name) >= (int)sizeof(dev_path))
			continue;
		if (snprintf(name_path, sizeof(name_path), "%s/name",
			     dev_path) >= (int)sizeof(name_path))
			continue;
		if (read_sysfs_str(name_path, name, sizeof(name)) < 0)
			continue;

		double scale = 0.0;
		if (strcmp(name, "matisse-als") == 0) {
			st->als.present = true;
			snprintf(st->als.path, sizeof(st->als.path), "%s", dev_path);
			if (read_sysfs_double(dev_path, "in_illuminance_scale", &scale) == 0 && scale > 0.0)
				st->als.scale = scale;
			printf("matisse-steinerd: found matisse-als at %s (scale=%.6f)\n",
			       dev_path, st->als.scale);
		} else if (strcmp(name, "matisse-back-als") == 0) {
			st->back_als.present = true;
			snprintf(st->back_als.path, sizeof(st->back_als.path), "%s", dev_path);
			if (read_sysfs_double(dev_path, "in_intensity_clear_scale", &scale) == 0 && scale > 0.0)
				st->back_als.scale = scale;
			printf("matisse-steinerd: found matisse-back-als at %s (scale=%.6f)\n",
			       dev_path, st->back_als.scale);
		} else if (strcmp(name, "matisse-accel") == 0) {
			st->accel.present = true;
			snprintf(st->accel.path, sizeof(st->accel.path), "%s", dev_path);
			if (read_sysfs_double(dev_path, "in_accel_scale", &scale) == 0 && scale > 0.0)
				st->accel.scale = scale;
			st->accel.has_mount = parse_mount_matrix(dev_path, "in_accel_mount_matrix", st->accel.mount);
			printf("matisse-steinerd: found matisse-accel at %s (scale=%.6f, mount=%d)\n",
			       dev_path, st->accel.scale, st->accel.has_mount);
		} else if (strcmp(name, "matisse-gyro") == 0) {
			st->gyro.present = true;
			snprintf(st->gyro.path, sizeof(st->gyro.path), "%s", dev_path);
			if (read_sysfs_double(dev_path, "in_anglvel_scale", &scale) == 0 && scale > 0.0)
				st->gyro.scale = scale;
			st->gyro.has_mount = parse_mount_matrix(dev_path, "in_anglvel_mount_matrix", st->gyro.mount);
			printf("matisse-steinerd: found matisse-gyro at %s (scale=%.6f, mount=%d)\n",
			       dev_path, st->gyro.scale, st->gyro.has_mount);
		} else if (strcmp(name, "matisse-mag") == 0) {
			st->mag.present = true;
			snprintf(st->mag.path, sizeof(st->mag.path), "%s", dev_path);
			if (read_sysfs_double(dev_path, "in_magn_scale", &scale) == 0 && scale > 0.0)
				st->mag.scale = scale;
			if (read_sysfs_double(dev_path, "in_rot_scale", &scale) == 0 && scale > 0.0) {
				st->mag_rot_scale = scale;
				st->mag_has_rot = true;
			}
			printf("matisse-steinerd: found matisse-mag at %s (rot=%d, rot_scale=%.9f)\n",
			       dev_path, st->mag_has_rot, st->mag_rot_scale);
		}
	}

	closedir(dir);
}

static bool is_screen_on(void)
{
	char buf[32];
	if (read_sysfs_str(BL_POWER_PATH, buf, sizeof(buf)) < 0)
		return true; /* 无背光控制节点时默认视为亮屏 */
	return atoi(buf) == 0;
}

static int parse_sensor_kind(const char *name)
{
	if (!name)
		return -1;
	for (int i = 0; i < SENSOR_COUNT; i++) {
		if (strcmp(name, sensor_names[i]) == 0)
			return i;
	}
	return -1;
}

static bool any_claim_active(const struct app_state *st)
{
	for (int i = 0; i < SENSOR_COUNT; i++) {
		if (st->claim_counts[i] > 0)
			return true;
	}
	return false;
}

static void emit_prop(struct app_state *st, const char *prop)
{
	if (!st->bus)
		return;
	int r = sd_bus_emit_properties_changed(st->bus, STEINERD_OBJ_PATH,
					       STEINERD_IFACE, prop, NULL);
	if (r < 0) {
		fprintf(stderr, "matisse-steinerd: emit %s failed: %s\n",
			prop, strerror(-r));
	}
}

/* 360° 前后双光感融合 + 非对称灵敏滤波 + 屏下光感标定 */
static void sample_light(struct app_state *st, bool force_reset)
{
	if (!st->als.present)
		return;

	double raw_front = 0.0;
	int ret_front = read_sysfs_double(st->als.path, "in_illuminance_raw", &raw_front);
	double front_lux = 0.0;
	bool got_front = false;

	if (ret_front == 0 && isfinite(raw_front)) {
		front_lux = fmax(0.0, raw_front * st->als.scale);
		st->last_front_lux = front_lux;
		got_front = true;
	}

	double back_lux = 0.0;
	bool got_back = false;
	if (st->back_als.present) {
		double raw_back = 0.0;
		int ret_back = read_sysfs_double(st->back_als.path, "in_intensity_clear_raw", &raw_back);
		if (ret_back == 0 && isfinite(raw_back)) {
			back_lux = fmax(0.0, raw_back * st->back_als.scale);
			st->last_back_lux = back_lux;
			got_back = true;
		}
	}

	if (!got_front && !got_back) {
		/* 偶发读超时时保留上一次有效值，不归零 */
		return;
	}
	if (!got_front)
		front_lux = st->last_front_lux;
	if (!got_back)
		back_lux = st->last_back_lux;

	double fused_lux = fmax(front_lux, st->als_back_weight * back_lux);
	st->last_fused_lux = fused_lux;

	if (force_reset || !st->filter_init) {
		st->filtered_lux = fused_lux;
		st->dark_streak = 0;
		st->filter_init = true;
	} else if (fused_lux > st->filtered_lux) {
		st->dark_streak = 0;
		double alpha = (fused_lux > st->filtered_lux * 2.5 &&
				(fused_lux - st->filtered_lux) >= 8.0) ? 0.65 : 0.40;
		st->filtered_lux += alpha * (fused_lux - st->filtered_lux);
	} else if (fused_lux < st->filtered_lux) {
		st->dark_streak++;
		if (st->dark_streak >= 3) {
			double alpha = (fused_lux <= 0.5 && st->filtered_lux <= 2.0) ? 0.50 : 0.18;
			st->filtered_lux += alpha * (fused_lux - st->filtered_lux);
			if (st->filtered_lux < 0.05 && fused_lux == 0.0)
				st->filtered_lux = 0.0;
		}
	} else {
		st->dark_streak = 0;
	}

	double eff_lux = 0.0;
	if (st->filtered_lux > 0.0) {
		eff_lux = st->als_gain * pow(st->filtered_lux, st->als_gamma);
		if (eff_lux > MAX_LUX)
			eff_lux = MAX_LUX;
	}

	bool zero_cross = (st->light_lux == 0.0) != (eff_lux == 0.0);
	double delta = fabs(eff_lux - st->light_lux);
	double threshold = fmax(0.5, st->light_lux * 0.06);

	if (force_reset || !st->light_emitted || zero_cross || delta >= threshold) {
		uint64_t now = mono_ms();
		st->light_lux = eff_lux;
		st->light_emitted = true;
		emit_prop(st, "Light");

		if (force_reset || now - st->last_light_log_ms >= 500 || zero_cross) {
			st->last_light_log_ms = now;
			printf("matisse-steinerd: light front=%.1f back=%.1f fused=%.1f filt=%.1f eff=%.1f lux\n",
			       front_lux, back_lux, fused_lux, st->filtered_lux, eff_lux);
		}
	}
}

/* 带滞回与防晃动的屏幕方向判定（基于已乘 mount_matrix 的 (mx,my,mz)，对齐 iio-sensor-proxy 规范） */
static const char *calc_orientation(const char *current, double mx, double my, double mz)
{
	double norm = sqrt(mx * mx + my * my + mz * mz);
	if (norm < 5.5 || norm > 14.5)
		return current; /* 过滤剧烈运动/甩动加速度 */

	double mag_xy = hypot(mx, my);
	if (mag_xy < 4.5 || mag_xy < 0.65 * fabs(mz))
		return current; /* 过滤近水平放置（倾角约 <33°），防止临界抖动 */

	double abs_x = fabs(mx);
	double abs_y = fabs(my);

	if (strcmp(current, "normal") == 0 || strcmp(current, "bottom-up") == 0) {
		if (abs_x > abs_y * 1.4)
			return (mx >= 0.0) ? "left-up" : "right-up";
		return (my <= 0.0) ? "normal" : "bottom-up";
	} else if (strcmp(current, "left-up") == 0 || strcmp(current, "right-up") == 0) {
		if (abs_y > abs_x * 1.4)
			return (my <= 0.0) ? "normal" : "bottom-up";
		return (mx >= 0.0) ? "left-up" : "right-up";
	}

	/* undefined 初态 */
	if (abs_x > abs_y)
		return (mx >= 0.0) ? "left-up" : "right-up";
	return (my <= 0.0) ? "normal" : "bottom-up";
}

static void sample_accel_and_orientation(struct app_state *st, bool need_accel, bool need_orient)
{
	if (!st->accel.present)
		return;

	double rx = 0.0, ry = 0.0, rz = 0.0;
	if (read_sysfs_double(st->accel.path, "in_accel_x_raw", &rx) < 0 ||
	    read_sysfs_double(st->accel.path, "in_accel_y_raw", &ry) < 0 ||
	    read_sysfs_double(st->accel.path, "in_accel_z_raw", &rz) < 0)
		return;

	/* 对外 Acceleration 遵循 steiner.rs 约定：x 向右、y 向上、z 朝屏幕外（raw * scale） */
	double sx = rx * st->accel.scale;
	double sy = ry * st->accel.scale;
	double sz = rz * st->accel.scale;
	/* 方向判定使用经 mount_matrix 变换后的 (mx, my, mz)，对齐 iio-sensor-proxy */
	double mx = 0.0, my = 0.0, mz = 0.0;
	apply_mount_matrix(&st->accel, sx, sy, sz, &mx, &my, &mz);

	if (need_accel) {
		st->accel_vec[0] = sx;
		st->accel_vec[1] = sy;
		st->accel_vec[2] = sz;
		double diff = fabs(sx - st->accel_emitted[0]) +
			      fabs(sy - st->accel_emitted[1]) +
			      fabs(sz - st->accel_emitted[2]);
		if (!st->accel_has_emitted || diff >= 0.05) {
			st->accel_emitted[0] = sx;
			st->accel_emitted[1] = sy;
			st->accel_emitted[2] = sz;
			st->accel_has_emitted = true;
			emit_prop(st, "Acceleration");
		}
	}

	if (need_orient) {
		const char *next = calc_orientation(st->orientation, mx, my, mz);
		if (strcmp(next, st->orientation) == 0) {
			st->orient_candidate = NULL;
			st->orient_streak = 0;
		} else if (strcmp(st->orientation, "undefined") == 0) {
			/* 首帧从 undefined 直接生效，不延迟 */
			st->orientation = next;
			st->orient_candidate = NULL;
			st->orient_streak = 0;
			emit_prop(st, "Orientation");
			printf("matisse-steinerd: orientation -> %s (m=%.2f,%.2f,%.2f)\n",
			       next, mx, my, mz);
		} else {
			if (st->orient_candidate && strcmp(st->orient_candidate, next) == 0) {
				st->orient_streak++;
			} else {
				st->orient_candidate = next;
				st->orient_streak = 1;
			}
			if (st->orient_streak >= 2) {
				st->orientation = next;
				st->orient_candidate = NULL;
				st->orient_streak = 0;
				emit_prop(st, "Orientation");
				printf("matisse-steinerd: orientation -> %s (m=%.2f,%.2f,%.2f)\n",
				       next, mx, my, mz);
			}
		}
	}
}

static void sample_gyro(struct app_state *st)
{
	if (!st->gyro.present)
		return;

	double rx = 0.0, ry = 0.0, rz = 0.0;
	if (read_sysfs_double(st->gyro.path, "in_anglvel_x_raw", &rx) < 0 ||
	    read_sysfs_double(st->gyro.path, "in_anglvel_y_raw", &ry) < 0 ||
	    read_sysfs_double(st->gyro.path, "in_anglvel_z_raw", &rz) < 0)
		return;

	double gx = 0.0, gy = 0.0, gz = 0.0;
	apply_mount_matrix(&st->gyro,
			   rx * st->gyro.scale,
			   ry * st->gyro.scale,
			   rz * st->gyro.scale,
			   &gx, &gy, &gz);

	st->gyro_vec[0] = gx;
	st->gyro_vec[1] = gy;
	st->gyro_vec[2] = gz;
	double diff = fabs(gx - st->gyro_emitted[0]) +
		      fabs(gy - st->gyro_emitted[1]) +
		      fabs(gz - st->gyro_emitted[2]);
	if (!st->gyro_has_emitted || diff >= 0.005) {
		st->gyro_emitted[0] = gx;
		st->gyro_emitted[1] = gy;
		st->gyro_emitted[2] = gz;
		st->gyro_has_emitted = true;
		emit_prop(st, "RotationRate");
	}
}

static void sample_compass(struct app_state *st)
{
	if (!st->mag.present || !st->mag_has_rot)
		return;

	double raw = 0.0;
	if (read_sysfs_double(st->mag.path, "in_rot_from_north_magnetic_tilt_comp_raw", &raw) < 0)
		return;

	double deg = raw * st->mag_rot_scale * (180.0 / M_PI);
	while (deg < 0.0)
		deg += 360.0;
	while (deg >= 360.0)
		deg -= 360.0;

	if (!st->heading_has_emitted || fabs(deg - st->heading) >= 1.0) {
		st->heading = deg;
		st->heading_accuracy = 2;
		st->heading_has_emitted = true;
		emit_prop(st, "Heading");
		emit_prop(st, "HeadingAccuracy");
	}
}

static struct claim_entry *find_claim_entry(struct app_state *st, const char *owner, bool create)
{
	int free_idx = -1;
	for (int i = 0; i < MAX_CLAIMS; i++) {
		if (st->claims[i].used && strcmp(st->claims[i].owner, owner) == 0)
			return &st->claims[i];
		if (!st->claims[i].used && free_idx < 0)
			free_idx = i;
	}
	if (!create || free_idx < 0)
		return NULL;
	memset(&st->claims[free_idx], 0, sizeof(st->claims[free_idx]));
	st->claims[free_idx].used = true;
	snprintf(st->claims[free_idx].owner, sizeof(st->claims[free_idx].owner), "%s", owner);
	return &st->claims[free_idx];
}

static void release_all_for_owner(struct app_state *st, const char *owner)
{
	struct claim_entry *e = find_claim_entry(st, owner, false);
	if (!e)
		return;

	for (int i = 0; i < SENSOR_COUNT; i++) {
		if (e->mask & (1U << i)) {
			if (st->claim_counts[i] > 0)
				st->claim_counts[i]--;
			printf("matisse-steinerd: auto-release %s from vanished %s (count=%d)\n",
			       sensor_names[i], owner, st->claim_counts[i]);
		}
	}
	memset(e, 0, sizeof(*e));
}

static int method_claim(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	const char *sensor = NULL;
	int r = sd_bus_message_read(m, "s", &sensor);
	if (r < 0)
		return r;

	int kind = parse_sensor_kind(sensor);
	if (kind < 0) {
		return sd_bus_error_set_const(ret_error, SD_BUS_ERROR_INVALID_ARGS,
					      "unknown sensor name");
	}

	const char *sender = sd_bus_message_get_sender(m);
	if (!sender || !sender[0])
		return sd_bus_error_set_const(ret_error, SD_BUS_ERROR_FAILED, "missing sender");

	struct claim_entry *e = find_claim_entry(st, sender, true);
	if (!e)
		return sd_bus_error_set_const(ret_error, SD_BUS_ERROR_LIMITS_EXCEEDED, "too many claims");

	uint32_t bit = 1U << kind;
	if (!(e->mask & bit)) {
		e->mask |= bit;
		int prev = st->claim_counts[kind]++;
		printf("matisse-steinerd: Claim(%s) by %s (count=%d)\n",
		       sensor_names[kind], sender, st->claim_counts[kind]);

		st->screen_on = is_screen_on();
		if (st->screen_on) {
			if (kind == SENSOR_LIGHT && prev == 0) {
				sample_light(st, true);
			} else if (kind == SENSOR_ORIENTATION || kind == SENSOR_ACCEL) {
				sample_accel_and_orientation(st,
					st->claim_counts[SENSOR_ACCEL] > 0,
					st->claim_counts[SENSOR_ORIENTATION] > 0);
			} else if (kind == SENSOR_GYRO && prev == 0) {
				sample_gyro(st);
			} else if (kind == SENSOR_COMPASS && prev == 0) {
				sample_compass(st);
			}
		}
	}

	return sd_bus_reply_method_return(m, "");
}

static int method_release(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	const char *sensor = NULL;
	int r = sd_bus_message_read(m, "s", &sensor);
	if (r < 0)
		return r;

	int kind = parse_sensor_kind(sensor);
	if (kind < 0) {
		return sd_bus_error_set_const(ret_error, SD_BUS_ERROR_INVALID_ARGS,
					      "unknown sensor name");
	}

	const char *sender = sd_bus_message_get_sender(m);
	if (!sender || !sender[0])
		return sd_bus_reply_method_return(m, "");

	struct claim_entry *e = find_claim_entry(st, sender, false);
	if (e) {
		uint32_t bit = 1U << kind;
		if (e->mask & bit) {
			e->mask &= ~bit;
			if (st->claim_counts[kind] > 0)
				st->claim_counts[kind]--;
			printf("matisse-steinerd: Release(%s) by %s (count=%d)\n",
			       sensor_names[kind], sender, st->claim_counts[kind]);
			if (e->mask == 0)
				memset(e, 0, sizeof(*e));
		}
	}

	return sd_bus_reply_method_return(m, "");
}

static int on_name_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
	(void)ret_error;

	if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0)
		return 0;
	if (old_owner && old_owner[0] && (!new_owner || !new_owner[0]))
		release_all_for_owner(st, old_owner);
	return 0;
}

static int prop_get_has_light(sd_bus *bus, const char *path, const char *iface,
			      const char *prop, sd_bus_message *reply, void *userdata,
			      sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)ret_error;
	int val = st->als.present ? 1 : 0;
	return sd_bus_message_append(reply, "b", val);
}

static int prop_get_light(sd_bus *bus, const char *path, const char *iface,
			  const char *prop, sd_bus_message *reply, void *userdata,
			  sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)ret_error;
	return sd_bus_message_append(reply, "d", st->light_lux);
}

static int prop_get_has_orientation(sd_bus *bus, const char *path, const char *iface,
				    const char *prop, sd_bus_message *reply, void *userdata,
				    sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)ret_error;
	int val = st->accel.present ? 1 : 0;
	return sd_bus_message_append(reply, "b", val);
}

static int prop_get_orientation(sd_bus *bus, const char *path, const char *iface,
				const char *prop, sd_bus_message *reply, void *userdata,
				sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)ret_error;
	return sd_bus_message_append(reply, "s", st->orientation);
}

static int prop_get_false(sd_bus *bus, const char *path, const char *iface,
			  const char *prop, sd_bus_message *reply, void *userdata,
			  sd_bus_error *ret_error)
{
	(void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)ret_error;
	return sd_bus_message_append(reply, "b", 0);
}

static int prop_get_has_accel(sd_bus *bus, const char *path, const char *iface,
			      const char *prop, sd_bus_message *reply, void *userdata,
			      sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)ret_error;
	return sd_bus_message_append(reply, "b", st->accel.present ? 1 : 0);
}

static int prop_get_accel(sd_bus *bus, const char *path, const char *iface,
			  const char *prop, sd_bus_message *reply, void *userdata,
			  sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)ret_error;
	return sd_bus_message_append(reply, "(ddd)",
				     st->accel_vec[0], st->accel_vec[1], st->accel_vec[2]);
}

static int prop_get_has_gyro(sd_bus *bus, const char *path, const char *iface,
			     const char *prop, sd_bus_message *reply, void *userdata,
			     sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)ret_error;
	return sd_bus_message_append(reply, "b", st->gyro.present ? 1 : 0);
}

static int prop_get_gyro(sd_bus *bus, const char *path, const char *iface,
			 const char *prop, sd_bus_message *reply, void *userdata,
			 sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)ret_error;
	return sd_bus_message_append(reply, "(ddd)",
				     st->gyro_vec[0], st->gyro_vec[1], st->gyro_vec[2]);
}

static int prop_get_has_compass(sd_bus *bus, const char *path, const char *iface,
				const char *prop, sd_bus_message *reply, void *userdata,
				sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)ret_error;
	return sd_bus_message_append(reply, "b", (st->mag.present && st->mag_has_rot) ? 1 : 0);
}

static int prop_get_heading(sd_bus *bus, const char *path, const char *iface,
			    const char *prop, sd_bus_message *reply, void *userdata,
			    sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)ret_error;
	return sd_bus_message_append(reply, "d", st->heading);
}

static int prop_get_heading_accuracy(sd_bus *bus, const char *path, const char *iface,
				     const char *prop, sd_bus_message *reply, void *userdata,
				     sd_bus_error *ret_error)
{
	struct app_state *st = userdata;
	(void)bus; (void)path; (void)iface; (void)prop; (void)ret_error;
	return sd_bus_message_append(reply, "y", st->heading_accuracy);
}

static const sd_bus_vtable steinerd_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_METHOD("Claim", "s", "", method_claim, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("Release", "s", "", method_release, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_PROPERTY("HasLight", "b", prop_get_has_light, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("Light", "d", prop_get_light, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("HasOrientation", "b", prop_get_has_orientation, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("Orientation", "s", prop_get_orientation, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("HasProximity", "b", prop_get_false, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("Near", "b", prop_get_false, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("HasAccel", "b", prop_get_has_accel, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("Acceleration", "(ddd)", prop_get_accel, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("HasGyro", "b", prop_get_has_gyro, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("RotationRate", "(ddd)", prop_get_gyro, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("HasCompass", "b", prop_get_has_compass, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("Heading", "d", prop_get_heading, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("HeadingAccuracy", "y", prop_get_heading_accuracy, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_VTABLE_END
};

static double getenv_double(const char *name, double def, double minv, double maxv)
{
	const char *s = getenv(name);
	if (!s || !s[0])
		return def;
	char *end = NULL;
	errno = 0;
	double v = strtod(s, &end);
	if (errno != 0 || end == s || !isfinite(v) || v < minv || v > maxv)
		return def;
	return v;
}

static int getenv_int(const char *name, int def, int minv, int maxv)
{
	const char *s = getenv(name);
	if (!s || !s[0])
		return def;
	char *end = NULL;
	errno = 0;
	long v = strtol(s, &end, 10);
	if (errno != 0 || end == s || v < minv || v > maxv)
		return def;
	return (int)v;
}

int main(void)
{
	struct app_state st;
	memset(&st, 0, sizeof(st));
	setlinebuf(stdout);
	setlinebuf(stderr);

	signal(SIGINT, handle_signal);
	signal(SIGTERM, handle_signal);
	signal(SIGPIPE, SIG_IGN);

	st.orientation = "undefined";
	st.heading = -1.0;
	st.heading_accuracy = 0;
	st.als_gain = getenv_double("MATISSE_ALS_GAIN", 2.2, 0.1, 50.0);
	st.als_gamma = getenv_double("MATISSE_ALS_GAMMA", 1.12, 0.5, 2.5);
	st.als_back_weight = getenv_double("MATISSE_ALS_BACK_WEIGHT", 0.75, 0.0, 2.0);
	st.poll_ms = getenv_int("MATISSE_ALS_POLL_MS", 200, 50, 5000);
	st.screen_on = is_screen_on();

	printf("matisse-steinerd: starting (gain=%.2f gamma=%.2f back_weight=%.2f poll_ms=%d)\n",
	       st.als_gain, st.als_gamma, st.als_back_weight, st.poll_ms);

	discover_iio_devices(&st);

	int r = sd_bus_open_system(&st.bus);
	if (r < 0) {
		fprintf(stderr, "matisse-steinerd: sd_bus_open_system failed: %s\n", strerror(-r));
		return 1;
	}

	r = sd_bus_add_object_vtable(st.bus, &st.vtable_slot,
				     STEINERD_OBJ_PATH, STEINERD_IFACE,
				     steinerd_vtable, &st);
	if (r < 0) {
		fprintf(stderr, "matisse-steinerd: add_object_vtable failed: %s\n", strerror(-r));
		goto out;
	}

	r = sd_bus_match_signal(st.bus, &st.owner_slot,
				"org.freedesktop.DBus", "/org/freedesktop/DBus",
				"org.freedesktop.DBus", "NameOwnerChanged",
				on_name_owner_changed, &st);
	if (r < 0) {
		fprintf(stderr, "matisse-steinerd: match NameOwnerChanged failed: %s\n", strerror(-r));
		goto out;
	}

	r = sd_bus_request_name(st.bus, STEINERD_BUS_NAME, SD_BUS_NAME_REPLACE_EXISTING);
	if (r < 0) {
		fprintf(stderr, "matisse-steinerd: request_name(%s) failed: %s\n",
			STEINERD_BUS_NAME, strerror(-r));
		goto out;
	}

	printf("matisse-steinerd: ready on %s %s (HasLight=%d HasOrientation=%d HasProximity=0 HasCompass=%d)\n",
	       STEINERD_BUS_NAME, STEINERD_OBJ_PATH,
	       st.als.present, st.accel.present, (st.mag.present && st.mag_has_rot));

	uint64_t next_sample_ms = 0;
	while (!g_stop) {
		while ((r = sd_bus_process(st.bus, NULL)) > 0)
			;
		if (r < 0) {
			fprintf(stderr, "matisse-steinerd: sd_bus_process error: %s\n", strerror(-r));
			break;
		}
		if (g_stop)
			break;

		if (!any_claim_active(&st)) {
			/* 无任何客户端 claim 时完全阻塞，零轮询零唤醒 */
			r = sd_bus_wait(st.bus, UINT64_MAX);
			if (r < 0 && r != -EINTR) {
				fprintf(stderr, "matisse-steinerd: sd_bus_wait error: %s\n", strerror(-r));
				break;
			}
			next_sample_ms = 0;
			continue;
		}

		uint64_t now = mono_ms();
		if (next_sample_ms == 0 || now >= next_sample_ms) {
			bool prev_on = st.screen_on;
			bool cur_on = is_screen_on();
			st.screen_on = cur_on;

			if (!cur_on) {
				if (prev_on)
					printf("matisse-steinerd: screen off, pausing sensor polling\n");
				/* 息屏时不触碰 IIO/SCP，仅按 1s 慢检 bl_power（s2idle 时 CLOCK_MONOTONIC 冻结不唤醒 SoC） */
				next_sample_ms = now + 1000ULL;
			} else {
				bool resumed = !prev_on;
				if (resumed)
					printf("matisse-steinerd: screen on, resuming sensor polling\n");

				if (st.claim_counts[SENSOR_LIGHT] > 0)
					sample_light(&st, resumed);
				if (st.claim_counts[SENSOR_ACCEL] > 0 ||
				    st.claim_counts[SENSOR_ORIENTATION] > 0)
					sample_accel_and_orientation(&st,
						st.claim_counts[SENSOR_ACCEL] > 0,
						st.claim_counts[SENSOR_ORIENTATION] > 0);
				if (st.claim_counts[SENSOR_GYRO] > 0)
					sample_gyro(&st);
				if (st.claim_counts[SENSOR_COMPASS] > 0)
					sample_compass(&st);

				next_sample_ms = mono_ms() + (uint64_t)st.poll_ms;
			}
		}

		uint64_t after = mono_ms();
		uint64_t wait_us = (next_sample_ms > after) ? (next_sample_ms - after) * 1000ULL : 0;
		r = sd_bus_wait(st.bus, wait_us);
		if (r < 0 && r != -EINTR) {
			fprintf(stderr, "matisse-steinerd: sd_bus_wait error: %s\n", strerror(-r));
			break;
		}
	}

	printf("matisse-steinerd: exiting\n");
	r = 0;

out:
	sd_bus_slot_unref(st.owner_slot);
	sd_bus_slot_unref(st.vtable_slot);
	sd_bus_unref(st.bus);
	return r < 0 ? 1 : 0;
}
