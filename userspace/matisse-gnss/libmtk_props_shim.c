/*
 * 零依赖 freestanding Android 属性拦截库（libmtk_props_shim.so）。
 * 供只读 Bionic 沙箱内的原厂 mnld 使用，返回 MT6983 / MT6637 必需的系统属性。
 */

struct prop_entry {
    const char *key;
    const char *val;
};

static const struct prop_entry g_props[] = {
    { "persist.vendor.connsys.chipid",  "0x6983" },
    { "vendor.connsys.adie.chipid",     "0x6637" },
    { "vendor.connsys.driver.ready",    "yes" },
    { "vendor.service.nvram_init",      "Ready" },
    { "ro.vendor.gps.chrdev",           "gps_drv_dl_v050" },
    { "ro.vendor.mtk_gps_support",      "1" },
    { "ro.vendor.mtk_agps_app",         "0" },
    { "vendor.debug.gps.support.l5",    "1" },
    { "persist.vendor.radio.mnl.prop",  "00000000" },
    { "ro.boot.fstab_suffix",           "mt6983" },
    { "ro.boot.hardware",               "mt6983" },
    { "ro.hardware",                    "mt6983" },
    { "ro.boot.slot_suffix",            "_a" },
    { 0, 0 }
};

static int shim_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return (*a == '\0' && *b == '\0');
}

static int shim_copy(char *dst, const char *src, int maxlen) {
    int i = 0;
    if (!dst || !src || maxlen <= 0) return 0;
    while (src[i] && i < maxlen - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
    return i;
}

static const struct prop_entry *shim_lookup_entry(const char *name) {
    int i;
    if (!name) return 0;
    for (i = 0; g_props[i].key; i++) {
        if (shim_streq(name, g_props[i].key))
            return &g_props[i];
    }
    return 0;
}

static const char *shim_lookup(const char *name) {
    const struct prop_entry *e = shim_lookup_entry(name);
    return e ? e->val : 0;
}

/* Bionic libc 属性查找接口（供 libbase GetProperty 使用） */
const void *__system_property_find(const char *name) {
    return (const void *)shim_lookup_entry(name);
}

void __system_property_read_callback(
    const void *pi,
    void (*callback)(void *cookie, const char *name, const char *value, unsigned int serial),
    void *cookie) {
    const struct prop_entry *e = (const struct prop_entry *)pi;
    if (!e || !callback)
        return;
    callback(cookie, e->key, e->val, 1U);
}

int __system_property_read(const void *pi, char *name, char *value) {
    const struct prop_entry *e = (const struct prop_entry *)pi;
    if (!e)
        return 0;
    if (name)
        shim_copy(name, e->key, 92);
    if (value)
        return shim_copy(value, e->val, 92);
    return 0;
}

/* Bionic libc 属性读取接口（PROP_VALUE_MAX = 92） */
int __system_property_get(const char *name, char *value) {
    const char *v = shim_lookup(name);
    if (!v) {
        if (value) value[0] = '\0';
        return 0;
    }
    return shim_copy(value, v, 92);
}

/* libcutils 属性读取接口 */
int property_get(const char *key, char *value, const char *default_value) {
    const char *v = shim_lookup(key);
    if (v) return shim_copy(value, v, 92);
    if (default_value) return shim_copy(value, default_value, 92);
    if (value) value[0] = '\0';
    return 0;
}

/* 忽略属性写入，返回成功避免 mnld 中止 */
int property_set(const char *key, const char *value) {
    (void)key;
    (void)value;
    return 0;
}
