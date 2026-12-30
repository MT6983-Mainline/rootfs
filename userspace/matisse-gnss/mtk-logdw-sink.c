/*
 * 轻量 /dev/socket/logdw DGRAM 吞吐接收器。
 * 避免原厂 mnld 每次写 Android logcat 日志时重试并 nanosleep(200ms) 阻塞，
 * 同时将启动前 150 条日志与关键排查行写入 /run/matisse-gnss/mnld-debug.log（128 KiB 滚动）。
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define DEBUG_LOG_DIR  "/run/matisse-gnss"
#define DEBUG_LOG_PATH "/run/matisse-gnss/mnld-debug.log"
#define DEBUG_LOG_MAX  (128 * 1024)
#define BOOT_KEEP_MAX  150

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static bool has_keyword(const char *tag, const char *msg) {
    static const char *const keys[] = {
        "NVRam", "nvram", "C0", "eLNA", "PMTKAGC", "PMTKAG5",
        "clock", "GSV", "SV", "error", "fail", "ERR",
        "MNL_Config", "reset", "inject_time", "almanac",
        NULL
    };
    for (int i = 0; keys[i]; i++) {
        if ((tag && strstr(tag, keys[i])) || (msg && strstr(msg, keys[i])))
            return true;
    }
    return false;
}

static void sanitize_text(char *dst, size_t dst_sz, const char *src, size_t src_len) {
    size_t i, o = 0;
    if (dst_sz == 0)
        return;
    for (i = 0; i < src_len && o + 1 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\0')
            break;
        if (c == '\n' || c == '\r' || c == '\t')
            dst[o++] = ' ';
        else if (c >= 0x20 && c < 0x7f)
            dst[o++] = (char)c;
        else
            dst[o++] = '.';
    }
    dst[o] = '\0';
}

static int open_debug_log(bool truncate) {
    mkdir(DEBUG_LOG_DIR, 0755);
    int flags = O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | (truncate ? O_TRUNC : 0);
    return open(DEBUG_LOG_PATH, flags, 0644);
}

static void write_debug_line(int *log_fd, off_t *cur_size, uint32_t sec,
                             unsigned char prio, const char *tag, const char *msg) {
    char line[1024];
    int n = snprintf(line, sizeof(line), "[%u] P%u %s: %s\n", sec, (unsigned)prio, tag, msg);
    if (n <= 0)
        return;
    if (n >= (int)sizeof(line))
        n = (int)sizeof(line) - 1;

    if (*log_fd < 0) {
        *log_fd = open_debug_log(false);
        if (*log_fd < 0)
            return;
        struct stat st;
        *cur_size = (fstat(*log_fd, &st) == 0) ? st.st_size : 0;
    }

    if (*cur_size + n > DEBUG_LOG_MAX) {
        close(*log_fd);
        *log_fd = open_debug_log(true);
        *cur_size = 0;
        if (*log_fd < 0)
            return;
    }

    ssize_t w = write(*log_fd, line, (size_t)n);
    if (w > 0)
        *cur_size += w;
}

int main(int argc, char **argv) {
    const char *sock_path = (argc > 1) ? argv[1] : "/opt/mtk-gnss/rootfs/dev/socket/logdw";
    struct sockaddr_un addr;
    unsigned char buf[4096];
    uint32_t total_seen = 0;
    off_t log_size = 0;
    int log_fd = -1;
    int fd;

    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    unlink(sock_path);
    fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        perror("socket");
        return 1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "socket path too long: %s\n", sock_path);
        close(fd);
        return 1;
    }
    strcpy(addr.sun_path, sock_path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(fd);
        return 1;
    }
    chmod(sock_path, 0666);

    /* 启动时重置诊断日志便于排查当前会话 */
    log_fd = open_debug_log(true);
    log_size = 0;

    while (!g_stop) {
        ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        buf[n] = '\0';

        /* Android logdw DGRAM 格式：id(1) + tid(2) + sec(4) + nsec(4) + prio(1) + tag\0 + msg\0 */
        if (n < 13)
            continue;
        uint32_t sec = 0;
        memcpy(&sec, buf + 3, 4);
        unsigned char prio = buf[11];

        const char *payload = (const char *)(buf + 12);
        size_t avail = (size_t)(n - 12);
        const char *nul = memchr(payload, '\0', avail);
        char tag[128];
        char msg[768];

        if (nul) {
            size_t tag_len = (size_t)(nul - payload);
            sanitize_text(tag, sizeof(tag), payload, tag_len);
            const char *msg_ptr = nul + 1;
            size_t msg_avail = avail - tag_len - 1;
            sanitize_text(msg, sizeof(msg), msg_ptr, msg_avail);
        } else {
            snprintf(tag, sizeof(tag), "log");
            sanitize_text(msg, sizeof(msg), payload, avail);
        }

        total_seen++;
        if (total_seen <= BOOT_KEEP_MAX || has_keyword(tag, msg)) {
            write_debug_line(&log_fd, &log_size, sec, prio, tag, msg);
        }
    }

    if (log_fd >= 0)
        close(log_fd);
    close(fd);
    unlink(sock_path);
    return 0;
}
