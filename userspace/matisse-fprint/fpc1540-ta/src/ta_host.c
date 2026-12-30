// ta_host.c - load FPC TEE trustlet (ET_EXEC, 4RE/uClibc) and drive its internal
// functions under qemu-aarch64, with stub implementations of its imports.
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/un.h>
#include <dirent.h>
#include <malloc.h>
#include <time.h>

/* Install-time defaults.  PREFIX mirrors the Makefile's PREFIX (the helper is
 * installed to $(PREFIX)/bin and the trustlet to $(PREFIX)/ta).  Runtime state
 * (wrapped DB, generated HMAC key) lives in /var/lib/fpc1540ta; the socket is
 * /run/fpc1540ta.sock.  Every path can be overridden by the listed env var. */
#ifndef FPC1540TA_PREFIX
#define FPC1540TA_PREFIX "/opt/fpc1540ta"
#endif
#define FPC1540TA_RUNDIR  "/var/lib/fpc1540ta"

/* fpc1540 raw SPI bridge (see include/uapi/linux/fpc1540.h) */
struct fpc1540_raw_xfer { uint32_t tx_len; uint32_t rx_len; uint64_t tx; uint64_t rx; };
#define FPC1540_IOC_RAW_XFER _IOWR(0xfc, 0x0a, struct fpc1540_raw_xfer)
#define FPC1540_IOC_POWER    _IOW(0xfc, 0x01, uint32_t)
static int g_spifd = -1;
#include <signal.h>
#include <ucontext.h>
#include <elf.h>

static void segv(int sig, siginfo_t*si, void*uc){
    ucontext_t*u=(ucontext_t*)uc;
    fprintf(stderr,"[SIG%s] pc=%#llx lr=%#llx sp=%#llx x0=%#llx x1=%#llx\n",
        sig==SIGSEGV?"SEGV":"BUS",(unsigned long long)u->uc_mcontext.pc,
        (unsigned long long)u->uc_mcontext.regs[30],(unsigned long long)u->uc_mcontext.sp,
        (unsigned long long)u->uc_mcontext.regs[0],(unsigned long long)u->uc_mcontext.regs[1]);
    _exit(139);
}

static unsigned char *g_file;
static size_t g_file_sz;
static int g_fd;
#define G_ALGO    0x768ad0UL
#define SCRATCH   0x30000000UL
#define G_ALGO_PTR (G_ALGO+264)   /* [0x768bd8] algo instance */
#define G_INPUT   0x768bf0UL      /* [0x768bf8] input/image pointer */

/* ---------------- stub imports ---------------- */
static int stub_log(const char *tag, uint64_t a, uint64_t b, uint64_t c) {
    fprintf(stderr, "[stub] %-22s a=%#llx b=%#llx c=%#llx\n", tag,
            (unsigned long long)a, (unsigned long long)b, (unsigned long long)c);
    return 0;
}
/* ---------------- keymaster service emulation ----------------
 * The FPC trustlet fetches its long-term HMAC key from a separate keymaster
 * trustlet: TEE_OpenTASession(uuid=c09c9c5d-aa50-4b78-b0e4-6eda61556c3a) then
 * TEE_InvokeTACommand(cmd=1001, paramTypes=0x62).  That trustlet ships only as
 * a TAC-encrypted blob the TEE OS decrypts, so we answer the call here with a
 * deterministic 32-byte key kept in a file.  The FPC TA then derives stable
 * token/DB keys and its gallery survives helper restarts. */
typedef union {
    struct { void *buffer; uint32_t size; } memref;
    struct { uint32_t a, b; } value;
} tee_param_t;
#define KM_SESSION_HANDLE 0x4b4d0001UL
#define KM_CMD_GET_HMAC_KEY 1001
static uint8_t g_km_key[32];
static int g_km_key_loaded;
static void km_load_key(void){
    if (g_km_key_loaded) return;
    const char *path = getenv("KM_HMAC_KEY_FILE");
    if (!path) path = FPC1540TA_RUNDIR "/hmac.key";
    FILE *f = fopen(path, "rb");
    if (f && fread(g_km_key,1,32,f)==32){ fclose(f); g_km_key_loaded=1; return; }
    if (f) fclose(f);
    for (int i=0;i<32;i++) g_km_key[i]=(uint8_t)(0xA5 ^ (i*0x5B) ^ 0x3C);
    f = fopen(path, "wb");
    if (f){ fwrite(g_km_key,1,32,f); fclose(f); }
    g_km_key_loaded = 1;
    fprintf(stderr,"[km] generated deterministic HMAC key at %s\n", path);
}
long TEE_OpenTASession(uint64_t uuid,uint64_t timeout,uint64_t ptypes,uint64_t params,uint64_t sess_out,uint64_t origin){
    fprintf(stderr,"[km] OpenTASession uuid=%p ptypes=%#lx (emulated keymaster)\n",(void*)uuid,(unsigned long)ptypes);
    if (origin) *(uint32_t*)origin = 0;
    if (sess_out) *(uint64_t*)sess_out = KM_SESSION_HANDLE;
    return 0;
}
long TEE_InvokeTACommand(uint64_t sess,uint64_t timeout,uint64_t cmd,uint64_t ptypes,uint64_t params,uint64_t origin){
    if (origin) *(uint32_t*)origin = 0;
    fprintf(stderr,"[km] InvokeTACommand sess=%#lx cmd=%lu ptypes=%#lx params=%p\n",
            (unsigned long)sess,(unsigned long)cmd,(unsigned long)ptypes,(void*)params);
    if (cmd == KM_CMD_GET_HMAC_KEY) {
        tee_param_t *p = (tee_param_t*)params;
        km_load_key();
        if (p[1].memref.buffer) {
            uint32_t n = p[1].memref.size; if (n > 32) n = 32;
            memcpy(p[1].memref.buffer, g_km_key, n);
            p[1].memref.size = 32;
        }
        p[0].value.a = 0;
        return 0;
    }
    return 0xffff0000UL;   /* TEE_ERROR_NOT_IMPLEMENTED */
}
long TEE_CloseTASession(uint64_t sess){
    fprintf(stderr,"[km] CloseTASession sess=%#lx\n",(unsigned long)sess);
    return 0;
}
static unsigned char g_raw[262144];
static long g_rawlen=0;
static const unsigned char g_otp[32] = {0x01,0x53,0x34,0x35,0x00,0x25,0x11,0x1a,
                                        0x29,0x88,0x2c,0xbd,0,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
static int g_otp_idx=0;
static long g_spi_n=0;
static unsigned char g_spi_last[16];
long ut_pf_spi_send_and_receive(void *tx, void *rx, uint32_t txlen, uint32_t rxlen, void *desc, uint32_t flags){
    g_spi_n++;
    if (g_spifd >= 0) {                     /* bridge to the real sensor */
        static unsigned char tmp[131072];
        unsigned char txb[8];
        struct fpc1540_raw_xfer x;
        const void *use_tx = tx;
        uint32_t use_txlen = txlen, rn;
        int r;
        /* 依据 fpc1540.ta 反汇编（0x407780 写 / 0x407858 读 / 0x43c498 读图）精确对齐半双工 RAW_XFER：
         *   1) 纯写（rxlen == 0）：严禁额外多打 1 字节时钟；
         *   2) 0xC4 读图（txlen==1, rxlen>=2）：发送 {0xC4, 0x00} 后接收 rxlen-1 字节，
         *      TA 在 0x43c4ec 从 rx[2] 开始 memmove(buf, buf + 2, image_size)；
         *   3) 其他读（rxlen > 0）：0x407858 在 tx 中传入完整 total=txlen+rxlen 字节，
         *      扫描末尾非零字节以保留多字节命令，并返回前 use_txlen 字节 0x00 + rn 字节数据。 */
        int is_img_read = (txlen == 1 && rxlen >= 2 && ((const unsigned char *)tx)[0] == 0xC4);
        if (rxlen == 0) {
            use_tx = tx;
            use_txlen = txlen;
            rn = 0;
        } else if (is_img_read) {
            txb[0] = 0xC4;
            txb[1] = 0x00;
            use_tx = txb;
            use_txlen = 2;
            rn = rxlen - 1;
            if (rn > sizeof(tmp)) rn = sizeof(tmp);
        } else {
            uint32_t total = txlen + rxlen;
            const unsigned char *tb = (const unsigned char *)tx;
            uint32_t last_nz = txlen > 0 ? txlen - 1 : 0;
            for (uint32_t i = txlen; i < total; i++) {
                if (tb[i] != 0) last_nz = i;
            }
            int seen_zero = 0, interleaved = 0;
            for (uint32_t i = 0; i <= last_nz && i < total; i++) {
                if (tb[i] == 0) seen_zero = 1;
                else if (seen_zero) interleaved = 1;
            }
            if (last_nz >= txlen) {
                use_tx = tx;
                use_txlen = last_nz + 1;
                rn = (total > use_txlen) ? (total - use_txlen) : 0;
                static int g_multi_tx_log = 0;
                if (g_multi_tx_log < 50) {
                    g_multi_tx_log++;
                    fprintf(stderr, "[spi_multi_tx] n=%ld tl=%u rl=%u use_tl=%u rn=%u interleaved=%d tx=",
                            g_spi_n, txlen, rxlen, use_txlen, rn, interleaved);
                    for (uint32_t i = 0; i < total && i < 16; i++) fprintf(stderr, "%02x ", tb[i]);
                    fprintf(stderr, "\n");
                }
            } else {
                use_tx = tx;
                use_txlen = txlen;
                rn = rxlen;
            }
            if (rn > sizeof(tmp)) rn = sizeof(tmp);
        }
        x.tx_len = use_txlen; x.rx_len = rn;
        x.tx = (uint64_t)(uintptr_t)use_tx; x.rx = (uint64_t)(uintptr_t)tmp;
        r = ioctl(g_spifd, FPC1540_IOC_RAW_XFER, &x);
        if (!r && rxlen) {
            unsigned char *d = rx;
            if (is_img_read) {
                d[0] = 0x00;
                d[1] = 0x00;
                if (rn) memcpy(d + 2, tmp, rn);
            } else {
                memset(d, 0, use_txlen);
                if (rn) memcpy(d + use_txlen, tmp, rn);
            }
        }
        static int g_dbg_spi = -1;
        if (g_dbg_spi < 0) { const char *e = getenv("TA_DEBUG_SPI"); g_dbg_spi = (e && e[0] == '1') ? 1 : 0; }
        int interesting = g_dbg_spi && (txlen>=1 && (((unsigned char*)tx)[0]==0xC4 ||
                          ((unsigned char*)tx)[0]==0x38 || ((unsigned char*)tx)[0]==0x01 ||
                          g_spi_n>150));
        if (!r && txlen>=1 && ((unsigned char*)tx)[0]==0xC4 && rxlen>=1000) {
            unsigned int mn=255, mx=0, c0=0, cff=0;
            unsigned long sum=0;
            for (uint32_t i=0; i<rn; i++) {
                unsigned int v = tmp[i];
                if (v < mn) mn = v;
                if (v > mx) mx = v;
                if (v == 0) c0++;
                if (v == 0xff) cff++;
                sum += v;
            }
            fprintf(stderr,"[spi_img] n=%ld rn=%u min=%u max=%u mean=%lu cnt00=%u cntFF=%u b0=%02x b32=%02x\n",
                    g_spi_n, rn, mn, mx, rn ? sum/rn : 0, c0, cff,
                    rn>0 ? tmp[0] : 0, rn>32 ? tmp[32] : 0);
            if (rn >= 9000) {
                FILE *rf = fopen("/tmp/fp_spi_9600.raw", "wb");
                if (rf) { fwrite(tmp, 1, rn, rf); fclose(rf); }
            }
        }
        if (interesting || r) {
            fprintf(stderr,"[spi#%ld] REAL tl=%u rl=%u tx=",g_spi_n,txlen,rxlen);
            for(uint32_t i=0;i<txlen && i<8;i++) fprintf(stderr,"%02x ",((unsigned char*)tx)[i]);
            fprintf(stderr,"rx=");
            for(uint32_t i=0;i<rxlen && i<12;i++) fprintf(stderr,"%02x ",((unsigned char*)rx)[i]);
            fprintf(stderr,"raw=");
            for(uint32_t i=0;i<rn && i<12;i++) fprintf(stderr,"%02x ",tmp[i]);
            fprintf(stderr,"-> %d\n",r);
        }
        return r;
    }
    for(uint32_t i=0;i<txlen && i<16;i++) g_spi_last[i]=((unsigned char*)tx)[i];
    if(g_spi_n<400 || (g_spi_n%1000000==0)){
        fprintf(stderr,"[spi#%ld] txlen=%u rxlen=%u tx=",g_spi_n,txlen,rxlen);
        for(uint32_t i=0;i<txlen && i<12;i++) fprintf(stderr,"%02x ",((unsigned char*)tx)[i]);
        fprintf(stderr,"\n");
    }
    if(g_spi_n==3000000){ fprintf(stderr,"[spi] 3M calls - aborting (likely retry loop), last tx="); for(int i=0;i<8;i++) fprintf(stderr,"%02x ",g_spi_last[i]); fprintf(stderr,"\n"); _exit(3); }
    if(rx && rxlen){
        memset(rx,0,rxlen);
        if(txlen>=1){
            unsigned char reg=((unsigned char*)tx)[0];
            if(reg==0x0C){
                if(txlen>=2) g_otp_idx=((unsigned char*)tx)[1] & 0x1f;
                else if(rxlen>=2) ((unsigned char*)rx)[1]=g_otp[g_otp_idx];
            } else if(reg==0xC4){
                uint32_t n = rxlen < (uint32_t)g_rawlen ? rxlen : (uint32_t)g_rawlen;
                if(g_rawlen>0){ memcpy(rx,g_raw,n); fprintf(stderr,"[spi] << injected %u bytes from raw capture (%ld)\n",n,g_rawlen); }
                else fprintf(stderr,"[spi] << C4 read but no raw capture loaded\n");
            } else {
                static const struct { unsigned char reg, n; unsigned char v[8]; } g_regs[] = {
                    {0xfc, 3, {0x11,0x18,0x00,0,0,0,0,0}},
                    {0x04, 6, {0x00,0x00,0x18,0x00,0x00,0x00,0,0}},
                    {0x54, 8, {0x00,0x00,0x00,0x00,0x58,0x00,0x70,0x00}},
                    {0x14, 8, {0x00,0x00,0x0E,0x00,0x00,0x00,0x00,0x00}},
                    {0x18, 8, {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF}},
                    {0x1c, 8, {0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF}},
                };
                for(unsigned i=0;i<sizeof(g_regs)/sizeof(g_regs[0]);i++)
                    if(g_regs[i].reg==reg){
                        uint32_t n=g_regs[i].n;   /* may exceed rxlen within the rounded heap buffer */
                        if(n>8) n=8;
                        memcpy(rx,g_regs[i].v,n);
                    }
            }
        }
    }
    return 0;
}
/* Microtrust crypto provider (ut_pf_cp_*).  The TEE key manager is absent, so
 * implement a deterministic software provider: mc_* key derivation returns a
 * fixed 32-byte value and the symmetric cipher sc_* is a byte pass-through.
 * Wrap and unwrap therefore stay consistent - all the stock DB blob needs. */
static int g_cp_n;
long ut_pf_cp_sc_start(uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t f){ return 0; }
long ut_pf_cp_sc_update(uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t f){
    uint32_t n=(uint32_t)c;
    if(b&&d&&n) memcpy((void*)d,(void*)b,n);
    if(e) *(uint32_t*)e=n;
    return 0;
}
long ut_pf_cp_sc_finish(uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t f){ return 0; }
long ut_pf_cp_mc_start(uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t f){ return 0; }
long ut_pf_cp_mc_update(uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t f){ return 0; }
long ut_pf_cp_mc_finish(uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t f){
    if(b) memset((void*)b,0x11,32);
    if(c) *(uint32_t*)c=32;
    return 0;
}
/* ut_pf_info_get_deviceinfo(void **info): sets *info to a struct with a u32
 * length at +8 and data at +0xc.  Deterministic device info is enough here. */
static struct { uint64_t reserved; uint32_t len; uint8_t data[64]; } g_devinfo;
long ut_pf_info_get_deviceinfo(uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t f){
    if(!g_devinfo.len){
        g_devinfo.len=32;
        for(int i=0;i<32;i++) g_devinfo.data[i]=(uint8_t)(0x10+i);
    }
    /* The TA frees the pointer we return (the TEE original is TEE_Malloc'd),
     * so hand back a heap copy.  Returning &g_devinfo made the TA free .bss. */
    if(a){
        void *p=malloc(sizeof g_devinfo);
        if(!p) return -1;
        memcpy(p,&g_devinfo,sizeof g_devinfo);
        *(uint64_t*)a=(uint64_t)p;
    }
    return 0;
}
/* ut_pf_time_get_system_time(u32 *sec, u32 *ms) - 使用单调真实时钟，从 1000ms 起步避免 0 边界。 */
long ut_pf_time_get_system_time(uint64_t a, uint64_t b){
    static int t_init = 0;
    static uint64_t base_ns = 0;
    static uint64_t last_ms = 0;
    static int same_cnt = 0;
    static int log_cnt = 0;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    if (!t_init) { base_ns = now_ns; t_init = 1; }
    uint64_t ms_now = 1000ULL + (now_ns - base_ns) / 1000000ULL;
    if (ms_now == last_ms) {
        same_cnt++;
        if (same_cnt > 2) {
            usleep(100);
            clock_gettime(CLOCK_MONOTONIC, &ts);
            now_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
            ms_now = 1000ULL + (now_ns - base_ns) / 1000000ULL;
        }
    } else {
        same_cnt = 0;
        last_ms = ms_now;
    }
    if (a) *(uint32_t*)a = (uint32_t)(ms_now/1000ULL);
    if (b) *(uint32_t*)b = (uint32_t)(ms_now%1000ULL);
    if (log_cnt++ < 8) fprintf(stderr,"[stub] time -> %llu s %llu ms\n",
                               (unsigned long long)(ms_now/1000ULL),(unsigned long long)(ms_now%1000ULL));
    return 0;
}
long ut_pf_cp_rd_random(uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t f){
    if(b) memset((void*)b,0x42,(size_t)c); return 0;
}
long ut_pf_cp_close(uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t f){ return 0; }
long ut_pf_cp_open(uint64_t a,uint64_t b,uint64_t c,uint64_t d,uint64_t e,uint64_t f){
    void *s=calloc(1,16); if(a) *(uint64_t*)a=(uint64_t)s;
    if(g_cp_n++<12) fprintf(stderr,"[cp] open type=%lu algo=%#lx\n",(unsigned long)b,(unsigned long)c);
    return s?0:-1;
}
static long g_free_n;
static void dbg_free(void *p){
    fprintf(stderr,"[free#%ld] %p usable=%zu\n", g_free_n, p, p?malloc_usable_size(p):0);
    g_free_n++;
    free(p);
}
static int g_log_n;
long ut_pf_log_msg(int level, const char *fmt, ...){
    g_log_n++;
    if (g_log_n < 500) {
        va_list ap; va_start(ap,fmt);
        fprintf(stderr,"[log%d] ",level);
        vfprintf(stderr,fmt,ap);
        if (!fmt || !fmt[0] || fmt[strlen(fmt)-1]!='\n') fprintf(stderr,"\n");
        va_end(ap);
    }
    return 0;
}
void __uClibc_main(void){ fprintf(stderr,"[stub] __uClibc_main -> abort\n"); abort(); }
void __stack_chk_fail(void){ fprintf(stderr,"[stub] __stack_chk_fail\n"); abort(); }

static const struct { const char *name; void *fn; } g_stubs[] = {
    {"memmove",(void*)memmove},{"memcpy",(void*)memcpy},{"memset",(void*)memset},
    {"memcmp",(void*)memcmp},{"strlen",(void*)strlen},{"strcmp",(void*)strcmp},
    {"strncpy",(void*)strncpy},{"malloc",(void*)malloc},{"calloc",(void*)calloc},
    {"free",(void*)free},{"qsort",(void*)qsort},{"vsprintf",(void*)vsprintf},
    {"abort",(void*)abort},
    {"TEE_InvokeTACommand",(void*)TEE_InvokeTACommand},
    {"TEE_CloseTASession",(void*)TEE_CloseTASession},
    {"TEE_OpenTASession",(void*)TEE_OpenTASession},
    {"ut_pf_spi_send_and_receive",(void*)ut_pf_spi_send_and_receive},
    {"ut_pf_cp_sc_update",(void*)ut_pf_cp_sc_update},
    {"ut_pf_cp_mc_finish",(void*)ut_pf_cp_mc_finish},
    {"ut_pf_cp_mc_update",(void*)ut_pf_cp_mc_update},
    {"ut_pf_cp_sc_finish",(void*)ut_pf_cp_sc_finish},
    {"ut_pf_info_get_deviceinfo",(void*)ut_pf_info_get_deviceinfo},
    {"ut_pf_time_get_system_time",(void*)ut_pf_time_get_system_time},
    {"ut_pf_cp_rd_random",(void*)ut_pf_cp_rd_random},
    {"ut_pf_cp_close",(void*)ut_pf_cp_close},
    {"ut_pf_cp_mc_start",(void*)ut_pf_cp_mc_start},
    {"ut_pf_cp_sc_start",(void*)ut_pf_cp_sc_start},
    {"ut_pf_cp_open",(void*)ut_pf_cp_open},
    {"ut_pf_log_msg",(void*)ut_pf_log_msg},
    {"__uClibc_main",(void*)__uClibc_main},
    {"__stack_chk_fail",(void*)__stack_chk_fail},
};
static void *resolve(const char *n){
    for (unsigned i=0;i<sizeof(g_stubs)/sizeof(g_stubs[0]);i++)
        if (!strcmp(n,g_stubs[i].name)) return g_stubs[i].fn;
    fprintf(stderr,"[loader] UNRESOLVED import: %s\n",n);
    return (void*)stub_log;
}
/* --------------------------------------------- */
static void die(const char *m){ perror(m); exit(1); }

static void map_segments(void){
    Elf64_Ehdr *eh=(Elf64_Ehdr*)g_file;
    Elf64_Phdr *ph=(Elf64_Phdr*)(g_file+eh->e_phoff);
    for (int i=0;i<eh->e_phnum;i++){
        if (ph[i].p_type!=PT_LOAD) continue;
        uint64_t pg=4096;
        uint64_t vaddr=ph[i].p_vaddr & ~(pg-1);
        uint64_t off  =ph[i].p_offset & ~(pg-1);
        uint64_t end  =ph[i].p_vaddr + ph[i].p_memsz;
        size_t len    =(size_t)((end - vaddr + pg-1) & ~(pg-1));
        void *p=mmap((void*)vaddr,len,PROT_READ|PROT_WRITE|PROT_EXEC,
                     MAP_FIXED|MAP_PRIVATE,g_fd,off);
        if (p==MAP_FAILED){ fprintf(stderr,"mmap %#llx len %#zx\n",(unsigned long long)vaddr,len); die("mmap"); }
        uint64_t fend=ph[i].p_vaddr+ph[i].p_filesz;
        if (end>fend) memset((void*)fend,0,end-fend);
        fprintf(stderr,"[loader] LOAD %#llx-%#llx filesz=%#llx\n",
            (unsigned long long)vaddr,(unsigned long long)end,(unsigned long long)ph[i].p_filesz);
    }
}

static void relocate(void){
    Elf64_Ehdr *eh=(Elf64_Ehdr*)g_file;
    Elf64_Shdr *sh=(Elf64_Shdr*)(g_file+eh->e_shoff);
    const char *shstr=(const char*)(g_file+sh[eh->e_shstrndx].sh_offset);
    Elf64_Sym *dynsym=NULL; const char *dynstr=NULL;
    for (int i=0;i<eh->e_shnum;i++){
        const char *nm=shstr+sh[i].sh_name;
        if (!strcmp(nm,".dynsym")) dynsym=(Elf64_Sym*)(g_file+sh[i].sh_offset);
        else if (!strcmp(nm,".dynstr")) dynstr=(const char*)(g_file+sh[i].sh_offset);
    }
    for (int i=0;i<eh->e_shnum;i++){
        const char *nm=shstr+sh[i].sh_name;
        if (strcmp(nm,".rela.plt")&&strcmp(nm,".rela.dyn")) continue;
        Elf64_Rela *r=(Elf64_Rela*)(g_file+sh[i].sh_offset);
        size_t n=sh[i].sh_size/sizeof(Elf64_Rela);
        for (size_t k=0;k<n;k++){
            unsigned sym=ELF64_R_SYM(r[k].r_info);
            unsigned type=ELF64_R_TYPE(r[k].r_info);
            const char *sn=dynstr+dynsym[sym].st_name;
            if (type==R_AARCH64_COPY) continue;
            if (type==R_AARCH64_RELATIVE) continue;
            void *fn=resolve(sn);
            *(uint64_t*)r[k].r_offset=(uint64_t)fn;
            fprintf(stderr,"[reloc] %-28s @%#llx -> %p\n",sn,(unsigned long long)r[k].r_offset,fn);
        }
    }
}

typedef long (*fn6_t)(long,long,long,long,long,long);
static long call6(uint64_t a,long*av){ return ((fn6_t)a)(av[0],av[1],av[2],av[3],av[4],av[5]); }

static void dumpmem(FILE *out,uint64_t addr,size_t n){
    for(size_t i=0;i<n;i+=16){
        fprintf(out,"%016llx:",(unsigned long long)(addr+i));
        for(size_t j=0;j<16&&i+j<n;j++) fprintf(out," %02x",((unsigned char*)addr)[i+j]);
        fprintf(out,"\n");
    }
}

static long run_route(unsigned mod, unsigned sub){
    memset((void*)SCRATCH,0,0x1000);
    *(uint32_t*)SCRATCH=mod; *(uint32_t*)(SCRATCH+4)=sub;
    fprintf(stderr,"[route] module=%#x sub=%#x\n",mod,sub);
    long r=((fn6_t)0x401330UL)(SCRATCH,0x100,0,0,0,0);
    fprintf(stderr,"[route] ret=%ld (%#lx)\n",r,(unsigned long)r);
    return r;
}

/* ---- per-GID "fingerprint set" helpers (vendor set_active_group flow) ---- */
static long do_set_gid(unsigned gid){
    memset((void*)SCRATCH,0,0x1000);
    *(uint32_t*)SCRATCH=0xb; *(uint32_t*)(SCRATCH+4)=0x14;
    *(uint32_t*)(SCRATCH+8)=gid;
    return ((fn6_t)0x401330UL)(SCRATCH,0x100,0,0,0,0);
}
static long do_db_export(const char *path){
    long r=run_route(0x4,6);
    uint32_t sz=*(uint32_t*)(SCRATCH+12);
    memset((void*)SCRATCH,0,0x1000);
    *(uint32_t*)SCRATCH=0x4; *(uint32_t*)(SCRATCH+4)=0xe;
    *(uint32_t*)(SCRATCH+12)=0; *(uint32_t*)(SCRATCH+16)=sz;
    r=((fn6_t)0x401330UL)(SCRATCH,0x1000,0,0,0,0);
    FILE *f=fopen(path,"wb"); if(!f) return -1;
    uint32_t got=0;
    while(got<sz){
        uint32_t chunk=sz-got; if(chunk>0x400) chunk=0x400;
        memset((void*)SCRATCH,0,0x1000);
        *(uint32_t*)SCRATCH=0x4; *(uint32_t*)(SCRATCH+4)=0x10;
        *(uint32_t*)(SCRATCH+12)=chunk;
        r=((fn6_t)0x401330UL)(SCRATCH,(long)(0x10+chunk),0,0,0,0);
        if(r<0 || (uint32_t)r>sz){ fprintf(stderr,"[db_export] read error %ld at %u\n",r,got); break; }
        fwrite((void*)(SCRATCH+16),1,chunk,f);
        got+=chunk;
    }
    fclose(f);
    run_route(0x4,0xf);
    return got;
}
static long do_db_import(const char *path){
    FILE *f=fopen(path,"rb"); if(!f) return -1;
    fseek(f,0,SEEK_END); long sz=ftell(f); fseek(f,0,SEEK_SET);
    if(sz<=0){ fclose(f); return -1; }
    void *buf=malloc(sz);
    if(fread(buf,1,sz,f)!=(size_t)sz) perror("fread");
    fclose(f);
    run_route(0x4,0);
    memset((void*)SCRATCH,0,0x1000);
    *(uint32_t*)SCRATCH=0x4; *(uint32_t*)(SCRATCH+4)=0xe;
    *(uint32_t*)(SCRATCH+12)=1; *(uint32_t*)(SCRATCH+16)=(uint32_t)sz;
    long r=((fn6_t)0x401330UL)(SCRATCH,0x1000,0,0,0,0);
    long off=0;
    while(off<sz){
        long chunk=sz-off; if(chunk>0x400) chunk=0x400;
        memset((void*)SCRATCH,0,0x1000);
        *(uint32_t*)SCRATCH=0x4; *(uint32_t*)(SCRATCH+4)=0x11;
        *(uint32_t*)(SCRATCH+12)=(uint32_t)chunk;
        memcpy((void*)(SCRATCH+16),(char*)buf+off,chunk);
        r=((fn6_t)0x401330UL)(SCRATCH,(long)(0x10+chunk),0,0,0,0);
        if(r<0 || (uint32_t)r>sz){ fprintf(stderr,"[db_import] write error %ld at %ld\n",r,off); break; }
        off+=chunk;
    }
    run_route(0x4,0xf);
    free(buf);
    return off;
}
/* get_finger_ids for the active set -> count + ids */
static uint32_t do_get_ids(uint32_t *ids, uint32_t max){
    static unsigned char gbuf[16];
    memset(gbuf,0,sizeof gbuf);
    memset((void*)SCRATCH,0,0x1000);
    *(uint32_t*)SCRATCH=0xb; *(uint32_t*)(SCRATCH+4)=8;
    *(uint64_t*)(SCRATCH+8)=(uint64_t)gbuf; *(uint32_t*)(SCRATCH+16)=4;
    long r=((fn6_t)0x401330UL)(SCRATCH,0x100,0,0,0,0);
    uint32_t n=(uint32_t)r==0 ? *(uint32_t*)(SCRATCH+8) : 0;
    if(n>max) n=max;
    for(uint32_t i=0;i<n;i++) ids[i]=*(uint32_t*)(SCRATCH+12+4*i);
    return n;
}

static void load_ta(void){
    const char *ta=getenv("TA_FILE"); if(!ta) ta=FPC1540TA_PREFIX "/ta/fpc1540.ta";
    g_fd=open(ta,O_RDONLY); if(g_fd<0) die("open ta");
    struct stat st; if(fstat(g_fd,&st)) die("fstat");
    g_file_sz=st.st_size;
    g_file=mmap(NULL,g_file_sz,PROT_READ,MAP_PRIVATE,g_fd,0);
    if(g_file==MAP_FAILED) die("mmap file");
    void *kip=mmap((void*)0xb0000000UL,0x10000,PROT_READ|PROT_WRITE,
                   MAP_FIXED|MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    void *scr=mmap((void*)SCRATCH,0x100000,PROT_READ|PROT_WRITE,
                   MAP_FIXED|MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    fprintf(stderr,"[loader] kip=%p scratch=%p\n",kip,scr);
    struct sigaction sa; memset(&sa,0,sizeof sa); sa.sa_sigaction=segv; sa.sa_flags=SA_SIGINFO;
    sigaction(SIGSEGV,&sa,0); sigaction(SIGBUS,&sa,0);
    map_segments();
    relocate();
    /* The stock TA validates Android HMAC tokens against a key fetched from a
     * separate key-manager trustlet (TEE_OpenTASession/InvokeTACommand), which
     * we cannot emulate.  Neutralise validate_incoming_token() to return 0. */
    *(uint32_t*)0x408b20UL = 0x52800000;   /* mov w0, #0   */
    *(uint32_t*)0x408b24UL = 0xd65f03c0;   /* ret          */
    fprintf(stderr,"[loader] token validation disabled\n");
}

/* Re-map the trustlet from disk for a pristine TA context.  The TA keeps
 * enroll/matcher state in its own globals; in particular a successful identify
 * leaves it such that the next begin_enroll fails with 0xf11fc064, and re-running
 * bio_init on that context does not help.  Discarding the whole context (a fresh
 * ELF load) is equivalent to restarting the helper, without dropping the socket.
 * The old file mapping is unmapped; the old TA heap allocations leak, which is
 * bounded by one per enrollment. */
static void reload_ta(void){
    if(g_fd>=0) close(g_fd);
    if(g_file && g_file!=(unsigned char*)MAP_FAILED) munmap(g_file,g_file_sz);
    load_ta();
}

/* Power-cycle the sensor, re-init it and re-run bio_init.  Returns the sensor
 * init status (0 = ok).  Shared by the "open" command and the per-enroll reset. */
static long ta_open(void){
    if(g_spifd<0) g_spifd=open("/dev/fpc1540",O_RDWR);
    long a=0,b=-1,c=0;
    for(int attempt=0; attempt<4; attempt++){
        if(g_spifd>=0){ unsigned m0=0,m2=2;
            ioctl(g_spifd,FPC1540_IOC_POWER,&m0); usleep(400000);
            ioctl(g_spifd,FPC1540_IOC_POWER,&m2); usleep(400000); }
        a=((fn6_t)0x401288UL)(0,0,0,0,0,0);
        b=run_route(0xa,0);
        if(b==0) break;
        fprintf(stderr,"[open] sensor init attempt %d failed %ld\n",attempt,b);
    }
    if(b==0){
        c=run_route(0xb,0);
        if(c!=0){ uint64_t cfg=*(uint64_t*)0x768d10UL;
                  if(cfg){ *(uint32_t*)(cfg+0x3c)=0x1e; c=run_route(0xb,0);} }
    }
    fprintf(stderr,"[open] init=%ld sensor=%ld bio=%ld\n",a,b,c);
    return b;
}

static int g_active_gid = -1;   /* set currently loaded into the TA */

/* Try one set file with a single capture; emits the "result" line and returns
 * 1 on a match.  Shared by identify_sets (explicit gid list or directory scan). */

static int client_cancelled(FILE *in){
    int fd = in ? fileno(in) : -1;
    if(fd < 0) return 0;
    struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLHUP | POLLRDHUP };
    int r = poll(&pfd, 1, 0);
    if(r > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR | POLLRDHUP))){
        if(pfd.revents & POLLIN){
            char b;
            ssize_t n = recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
            if(n <= 0) return 1;
        }
        return 1;
    }
    return 0;
}

/* 等待手指抬起：实测 FPC1552/1542_L11 上 route(0xa, 1) 返回 1 表示无手指 */
static int wait_finger_up(FILE *in){
    for(int i=0;i<310;i++){
        if(client_cancelled(in)) return -1;
        long fl=run_route(0xa,1);
        if(fl==1) return 0;
        if(client_cancelled(in)) return -1;
        usleep(80000);
    }
    return 0;
}

static int identify_one(unsigned gid, const char *path, FILE *in, FILE *out){
    if((int)gid != g_active_gid){
        do_set_gid(gid);
        do_db_import(path);
        run_route(0xb,0xa);
        g_active_gid=(int)gid;
    }
    run_route(0xb,0x13);
    for(int r=0;r<40;r++){
        long a=run_route(0xa,4);
        long b;
        if(a!=0){ if(client_cancelled(in)) return -1; usleep(150000); continue; }
        b=run_route(0xb,4);
        uint32_t tid=*(uint32_t*)(SCRATCH+8), score=*(uint32_t*)(SCRATCH+28);
        fprintf(stderr,"[identify_sets] gid=%u ret=%ld tid=%u score=%u\n",gid,b,tid,score);
        if(tid){ fprintf(out,"result %ld 1 %u %u\n",b,gid,score); fflush(out); return 1; }
        if((uint32_t)b==0) break;             /* clean no-match: next set */
        if((uint32_t)b==0xf11fc064){          /* not in identify state */
            run_route(0xb,0x13);              /* reload instance data, retry */
            continue;
        }
        if((uint32_t)b!=0xf0afc069) break;    /* hard error: next set */
    }
    return 0;
}

static void exec_loop(FILE *in, FILE *out){
#define printf(...) fprintf(out, __VA_ARGS__)
    char line[512];
    while (fgets(line,sizeof line,in)){
        char *s=line; while(*s==' '||*s=='\t')s++;
        if (*s=='\n'||*s=='#'||!*s) continue;
        char cmd[32]={0}; sscanf(s,"%31s",cmd);
        if (!strcmp(cmd,"call")){
            uint64_t a; long av[6]={0};
            int n=sscanf(s,"%*s %lx %lx %lx %lx %lx %lx %lx",&a,(unsigned long*)&av[0],(unsigned long*)&av[1],
                         (unsigned long*)&av[2],(unsigned long*)&av[3],(unsigned long*)&av[4],(unsigned long*)&av[5]);
            (void)n;
            fprintf(stderr,"[call] %#llx(%#lx,%#lx,%#lx,%#lx,%#lx,%#lx)\n",(unsigned long long)a,
                av[0],av[1],av[2],av[3],av[4],av[5]);
            long r=call6(a,av);
            fprintf(stderr,"[call] ret=%ld (%#lx)\n",r,(unsigned long)r);
            printf("ret=%ld\n",r);
        } else if (!strcmp(cmd,"init")){
            long r=((fn6_t)0x401288UL)(0,0,0,0,0,0);
            fprintf(stderr,"[init] ret=%ld\n",r);
        } else if (!strcmp(cmd,"dump")){
            uint64_t a; size_t n; sscanf(s,"%*s %lx %zx",&a,&n); dumpmem(out,a,n);
        } else if (!strcmp(cmd,"set")){
            uint64_t a,v; sscanf(s,"%*s %lx %lx",&a,&v); *(uint64_t*)a=v; printf("ok\n");
        } else if (!strcmp(cmd,"patch32")){
            uint64_t a; unsigned v; sscanf(s,"%*s %lx %x",&a,&v);
            fprintf(stderr,"[patch32] %#lx: %#x -> %#x\n",(unsigned long)a,*(uint32_t*)a,v);
            *(uint32_t*)a=v; printf("ok\n");
        } else if (!strcmp(cmd,"set32")){
            uint64_t a; unsigned v; sscanf(s,"%*s %lx %x",&a,&v); *(uint32_t*)a=v; printf("ok\n");
        } else if (!strcmp(cmd,"image")){
            char path[256]={0}; unsigned long long slot=G_INPUT+8;
            sscanf(s,"%*s %255s %llx",path,&slot);
            FILE *f=fopen(path,"rb"); if(!f){perror(path);continue;}
            fseek(f,0,SEEK_END); long sz=ftell(f); fseek(f,0,SEEK_SET);
            void *buf=malloc(sz); if(fread(buf,1,sz,f)!=(size_t)sz) perror("fread");
            fclose(f);
            fprintf(stderr,"[image] %s size=%ld buf=%p slot=%#llx\n",path,sz,buf,slot);
            *(uint64_t*)slot=(uint64_t)buf;
            printf("buf=%p size=%ld\n",buf,sz);
        } else if (!strcmp(cmd,"malloc")){
            size_t n; sscanf(s,"%*s %zx",&n); void*p=malloc(n);
            fprintf(stderr,"[malloc] %zx -> %p\n",n,p); printf("%p\n",p);
        } else if (!strcmp(cmd,"route")){
            unsigned mod,sub; sscanf(s,"%*s %x %x",&mod,&sub);
            long r=run_route(mod,sub);
            fprintf(stderr,"[route] out:");
            for (int i=0;i<16;i++) fprintf(stderr," %08x",*(uint32_t*)(SCRATCH+4*i));
            fprintf(stderr,"\n");
            printf("ret=%ld\n",r);
        } else if (!strcmp(cmd,"enroll_run")){
            /* 机器可读录入协议:
             *   stage <n> <pct> <rem>  每次成功采集到有效样本
             *   retry <b> <st>         本次按压未推进（重复/面积小/质量低）
             *   lift                   等待手指抬起
             *   result <status> <n>    录入结束（0 表示成功） */
            long br=run_route(0xb,1);
            if((uint32_t)br==0xf11fc064){
                run_route(0xb,3);
                br=run_route(0xb,1);
            }
            if((uint32_t)br){ printf("result %ld 0\n",br); fflush(out); continue; }
            int stage=0, completed=0, cancelled=0;
            uint32_t last_rem=~0u, last_pct=0;
            long fatal_err=0;
            for(int i=0;i<600;i++){
                if(client_cancelled(in)){ cancelled=1; break; }
                long a=run_route(0xa,4);
                if(a!=0){
                    if(client_cancelled(in)){ cancelled=1; break; }
                    usleep(120000);
                    continue;
                }
                long b=run_route(0xb,2);
                uint32_t *ed=(uint32_t*)0x768b30UL;
                uint32_t pct=ed[0];
                uint32_t st =ed[2];
                uint32_t rem=ed[6];
                fprintf(stderr,"[enroll_run] stage=%d d=[%u,%u,%u,%u,%u,%u,%u] enroll=%ld (0x%x)\n",
                        stage,ed[0],ed[1],ed[2],ed[3],ed[4],ed[5],ed[6],b,(uint32_t)b);
                uint8_t *timg=*(uint8_t**)0x768bf8UL;
                if(timg){
                    unsigned int mn=255, mx=0, c0=0, cff=0;
                    unsigned long sum=0;
                    for(size_t k=0;k<9600;k++){
                        unsigned int v=timg[k];
                        if(v<mn) mn=v; if(v>mx) mx=v;
                        if(v==0) c0++; if(v==0xff) cff++;
                        sum+=v;
                    }
                    fprintf(stderr,"[ta_img] min=%u max=%u mean=%lu cnt00=%u cntFF=%u\n",
                            mn,mx,sum/9600,c0,cff);
                    FILE *tf=fopen("/tmp/fp_ta_img.raw","wb");
                    if(tf){ fwrite(timg,1,9600,tf); fclose(tf); }
                }
                if((uint32_t)b>=0x80000000U){
                    /* 致命错误（如 0xe9c28137 失败中止 / 0xf11fc064 状态失效） */
                    fatal_err=b;
                    break;
                }
                int advanced=(b==0 || b==6 || b==8 || pct>last_pct ||
                              (last_rem!=~0u && rem<last_rem));
                if(last_rem==~0u && !advanced) last_rem=rem;
                if(advanced){
                    stage++;
                    last_pct=pct;
                    last_rem=rem;
                    printf("stage %d %u %u\n",stage,pct,rem); fflush(out);
                    if(b==0 || (rem==0 && pct>=100)){
                        completed=1;
                        break;
                    }
                } else {
                    printf("retry %ld %u\n",b,st); fflush(out);
                }
                /* 关键修复：每采完一帧必须等手指抬起，防止静止连拍触发算法 0xe9c28137 中止 */
                printf("lift\n"); fflush(out);
                if(wait_finger_up(in)<0){ cancelled=1; break; }
                usleep(80000);
            }
            if(completed){
                long e=run_route(0xb,3);
                fprintf(stderr,"[enroll_run] completed stages=%d end_enroll=%ld (0x%x)\n",
                        stage,e,(uint32_t)e);
                printf("result %ld %d\n",e,stage); fflush(out);
            } else {
                long out_err=cancelled ? -125 : (fatal_err ? fatal_err : -110);
                if((uint32_t)fatal_err!=0xf11fc064U){
                    run_route(0xb,3);
                }
                fprintf(stderr,"[enroll_run] aborted stages=%d err=%ld (0x%x) cancelled=%d\n",
                        stage,out_err,(uint32_t)out_err,cancelled);
                printf("result %ld %d\n",out_err,stage); fflush(out);
            }
        } else if (!strcmp(cmd,"identify_run")){
            /* Identify response (offset SCRATCH+8):
             *   p2 = matched template id (0 = no match)
             *   p3 = finger/subfactor, p4 = quality, p5 = 4095
             *   p6 = match flag (0/1), p7 = match score
             * Emit "result <status> <matched> <template_id> <score>". */
            long last=-1; uint32_t tid=0, score=0;
            int misses=0, stale=0;
            for(int i=0;i<400;i++){
                long a=run_route(0xa,4);
                long b;
                if(a!=0){ if(client_cancelled(in)){ last=-125; break; } usleep(150000); continue; }
                b=run_route(0xb,4);
                last=b;
                tid=*(uint32_t*)(SCRATCH+8);
                score=*(uint32_t*)(SCRATCH+28);
                if((uint32_t)b==0){
                    if(tid) break;                  /* matched */
                    if(++misses >= 12) break;       /* repeated clean no-match */
                    continue;                       /* marginal frame: try again */
                }
                if((uint32_t)b==0xf11fc064){
                    /* "not in identify state": reload the instance data and
                     * retry.  A single-set verify should not normally hit it. */
                    if(++stale > 4) break;
                    run_route(0xb,0x13);
                    continue;
                }
                if((uint32_t)b!=0xf0afc069) break;  /* not a retryable quality miss */
            }
            printf("result %ld %u %u %u p3=%u p4=%u p5=%u p6=%u\n",last,tid?1:0,tid,score,
                *(uint32_t*)(SCRATCH+12),*(uint32_t*)(SCRATCH+16),*(uint32_t*)(SCRATCH+20),
                *(uint32_t*)(SCRATCH+24)); fflush(out);
        } else if (!strcmp(cmd,"delete")){
            /* bio subcmd 9 = delete_template; template id at param+8. */
            unsigned id=0; sscanf(s,"%*s %u",&id);
            memset((void*)SCRATCH,0,0x1000);
            *(uint32_t*)SCRATCH=0xb; *(uint32_t*)(SCRATCH+4)=9;
            *(uint32_t*)(SCRATCH+8)=id;
            long r=((fn6_t)0x401330UL)(SCRATCH,0x100,0,0,0,0);
            g_active_gid=-1;
            fprintf(stderr,"[delete] id=%u ret=%ld\n",id,r);
            printf("result %ld\n",r); fflush(out);
        } else if (!strcmp(cmd,"identify_sets")){
            /* Capture per set, trying <dir>/set-<gid>.bin; emits
             * "result <status> <matched> <gid> <score>".
             * An explicit gid list may follow <dir>; only those sets are tried.
             * fprintd passes exactly the user's prints, so stale set files left
             * by earlier experiments are not matched by accident (that made an
             * identify fall back to an unrelated old template and report
             * no-match even though the finger was enrolled). */
            char dir[256]={0}; sscanf(s,"%*s %255s",dir);
            unsigned glist[64]; int ng=0;
            { const char *q=s;
              q=strchr(q,' ');                         /* skip command */
              if(q){ q++; while(*q==' ')q++; q=strchr(q,' '); } /* skip dir */
              while(q && *q){ while(*q==' ')q++;
                  if(*q<'0'||*q>'9') break;
                  char *en; unsigned g=strtoul(q,&en,10);
                  if(en==q) break; q=en;
                  if(ng<64) glist[ng++]=g; } }
            int found=0;
            if(ng){
                for(int i=0;i<ng && !found;i++){
                    char path[512];
                    snprintf(path,sizeof path,"%s/set-%u.bin",dir,glist[i]);
                    int rc=identify_one(glist[i],path,in,out); if(rc<0){found=-1;break;} if(rc>0){found=1;break;}
                }
            } else {
                DIR *dp=opendir(dir); struct dirent *e;
                while(dp && (e=readdir(dp))){
                    unsigned gid; char path[512];
                    if(sscanf(e->d_name,"set-%u.bin",&gid)!=1) continue;
                    snprintf(path,sizeof path,"%s/%s",dir,e->d_name);
                    int rc=identify_one(gid,path,in,out); if(rc<0){ found=-1; break; } if(rc>0){ found=1; break; }
                }
                if(dp) closedir(dp);
            }
            if(found<0){ printf("result -125 0 0 0\n"); fflush(out); }
            else if(!found){ printf("result 0 0 0 0\n"); fflush(out); }
        } else if (!strcmp(cmd,"new_set")){
            /* Create/select an empty set for a new finger:
             * set_gid -> load_empty_db -> set_active_group -> load_instance_data.
             * Start from a pristine TA: a successful identify on this same
             * connection poisons fpc_algo so begin_enroll fails with 0xf11fc064,
             * and re-running bio_init on the poisoned context does not help. */
            unsigned gid=0; sscanf(s,"%*s %u",&gid);
            reload_ta();
            long sb=ta_open();
            if(sb!=0){ printf("ret=%ld 0 0 0\n",sb); fflush(out); continue; }
            long r1=do_set_gid(gid);
            long r2=run_route(0xb,0x7);
            long r3=run_route(0xb,0xa);
            long r4=run_route(0xb,0x13);
            g_active_gid=(int)gid;
            fprintf(stderr,"[new_set] gid=%u %ld %ld %ld %ld\n",gid,r1,r2,r3,r4);
            printf("ret=%ld %ld %ld %ld\n",r1,r2,r3,r4);
        } else if (!strcmp(cmd,"use_set")){
            /* Select an existing set file: set_gid -> db_import -> set_active_group
             * -> load_instance_data */
            unsigned gid=0; char file[256]={0}; sscanf(s,"%*s %u %255s",&gid,file);
            long r1=0, r2=0, r3=0, r4;
            if ((int)gid != g_active_gid)
              {
                r1=do_set_gid(gid);
                r2=do_db_import(file);
                r3=run_route(0xb,0xa);
                g_active_gid=(int)gid;
              }
            r4=run_route(0xb,0x13);
            fprintf(stderr,"[use_set] gid=%u %ld %ld %ld %ld\n",gid,r1,r2,r3,r4);
            printf("ret=%ld %ld %ld %ld\n",r1,r2,r3,r4);
        } else if (!strcmp(cmd,"save_set")){
            char file[256]={0}; sscanf(s,"%*s %255s",file);
            long r=do_db_export(file);
            fprintf(stderr,"[save_set] %s -> %ld\n",file,r);
            printf("written=%ld\n",r);
        } else if (!strcmp(cmd,"get_ids")){
            uint32_t ids[16]={0};
            uint32_t n=do_get_ids(ids,16);
            printf("count %u\n",n);
            for(uint32_t i=0;i<n;i++) printf("id %u\n",ids[i]);
            printf("end\n"); fflush(out);
        } else if (!strcmp(cmd,"load_instance")){
            /* fpc_tee_load_instance_data (0xb/0x13) - the vendor set_active_group
             * flow calls this after set_active_group; it loads the templates
             * into the matcher.  Required for >1 template. */
            long r=run_route(0xb,0x13);
            fprintf(stderr,"[load_instance] ret=%ld\n",r);
            printf("ret=%ld\n",r);
        } else if (!strcmp(cmd,"set_group")){
            /* Vendor flow: fpc_tee_set_gid(gid) [0xb/0x14] then
             * fpc_tee_set_active_group() [0xb/0xa].  Used before an enrollment
             * so templates land in a distinguishable group. */
            unsigned gid=0; sscanf(s,"%*s %u",&gid);
            memset((void*)SCRATCH,0,0x1000);
            *(uint32_t*)SCRATCH=0xb; *(uint32_t*)(SCRATCH+4)=0x14;
            *(uint32_t*)(SCRATCH+8)=gid;
            long r1=((fn6_t)0x401330UL)(SCRATCH,0x100,0,0,0,0);
            long r2=run_route(0xb,0xa);
            fprintf(stderr,"[set_group] gid=%u set_gid=%ld set_active=%ld\n",gid,r1,r2);
            printf("ret=%ld %ld\n",r1,r2);
        } else if (!strcmp(cmd,"list")){
            /* "count <n>" then "id <x>" per template then "end". */
            static unsigned char gbuf[16];
            memset(gbuf,0,sizeof gbuf);
            memset((void*)SCRATCH,0,0x1000);
            *(uint32_t*)SCRATCH=0xb; *(uint32_t*)(SCRATCH+4)=8;
            *(uint64_t*)(SCRATCH+8)=(uint64_t)gbuf; *(uint32_t*)(SCRATCH+16)=4;
            long r=((fn6_t)0x401330UL)(SCRATCH,0x100,0,0,0,0);
            uint32_t n=(uint32_t)r==0 ? *(uint32_t*)(SCRATCH+8) : 0;
            printf("count %u\n",n);
            for(unsigned i=0;i<n && i<16;i++) printf("id %u\n",*(uint32_t*)(SCRATCH+12+4*i));
            printf("end\n"); fflush(out);
        } else if (!strcmp(cmd,"bio_begin")){
            printf("ret=%ld\n",run_route(0xb,1));
        } else if (!strcmp(cmd,"bio_enroll")){
            long a=run_route(0xa,4); long b=run_route(0xb,2);
            fprintf(stderr,"[bio_enroll] capture=%ld enroll=%ld\n",a,b);
            printf("capture=%ld enroll=%ld",a,b);
            for(int i=2;i<10;i++) printf(" p%d=%u",i,*(uint32_t*)(SCRATCH+4*i));
            printf("\n");
        } else if (!strcmp(cmd,"enroll_loop")){
            int ok=0;
            long br=run_route(0xb,1);   /* begin_enroll: sets algo ctx[32]=1 */
            fprintf(stderr,"[enroll_loop] begin_enroll=%ld\n",br);
            printf("begin=%ld\n",br); fflush(out);
            for(int i=0;i<900;i++){
                long a=run_route(0xa,4);
                if(a!=0){ usleep(150000); continue; }  /* keep the press window open */
                long b=run_route(0xb,2);
                uint32_t rem=*(uint32_t*)0x768b48UL;
                printf("i=%d enroll=%ld rem=%u\n",i,b,rem);
                fflush(out);
                ok++;
                if(rem==0) break;                          /* already complete */
                if((uint32_t)b==0xf11fc064 && ok>4) break; /* enroll not (re)started */
            }
            printf("done ok=%d\n",ok);
        } else if (!strcmp(cmd,"bio_end")){
            long r=run_route(0xb,3);
            printf("ret=%ld",r);
            for(int i=2;i<10;i++) printf(" p%d=%u",i,*(uint32_t*)(SCRATCH+4*i));
            printf("\n");
        } else if (!strcmp(cmd,"bio_identify")){
            long a=run_route(0xa,4); long b=run_route(0xb,4);
            fprintf(stderr,"[bio_identify] capture=%ld identify=%ld\n",a,b);
            printf("capture=%ld identify=%ld",a,b);
            for(int i=2;i<10;i++) printf(" p%d=%u",i,*(uint32_t*)(SCRATCH+4*i));
            printf("\n");
        } else if (!strcmp(cmd,"identify_loop")){
            int ok=0;
            for(int i=0;i<900;i++){
                long a=run_route(0xa,4);
                if(a!=0){ if(i<40) fprintf(stderr,"[identify_loop] capture=%ld\n",a); usleep(150000); continue; }
                long b=run_route(0xb,4);
                printf("i=%d identify=%ld p3=%u p4=%u p5=%u p7=%u\n",i,b,
                    *(uint32_t*)(SCRATCH+12),*(uint32_t*)(SCRATCH+16),
                    *(uint32_t*)(SCRATCH+20),*(uint32_t*)(SCRATCH+28));
                fflush(out);
                ok++;
                if(b==0) break;
            }
            printf("done ok=%d\n",ok);
        } else if (!strcmp(cmd,"bio_list_gid")){
            unsigned gid=0; sscanf(s,"%*s %x",&gid);
            static unsigned char gbuf[16];
            memset(gbuf,0,sizeof gbuf); *(uint32_t*)gbuf=gid;
            long r; uint32_t n=0, ids[16]={0};
            for (int layout=0; layout<2; layout++){
                memset((void*)SCRATCH,0,0x1000);
                *(uint32_t*)SCRATCH=0xb; *(uint32_t*)(SCRATCH+4)=8;
                if(layout==0){ *(uint64_t*)(SCRATCH+16)=(uint64_t)gbuf; *(uint32_t*)(SCRATCH+24)=4; }
                else        { *(uint64_t*)(SCRATCH+8) =(uint64_t)gbuf; *(uint32_t*)(SCRATCH+16)=4; }
                r=((fn6_t)0x401330UL)(SCRATCH,0x100,0,0,0,0);
                n=*(uint32_t*)(SCRATCH+8);
                for(unsigned i=0;i<8;i++) ids[i]=*(uint32_t*)(SCRATCH+12+4*i);
                fprintf(stderr,"[bio_list_gid] layout=%d gid=%u ret=%ld count=%u\n",layout,gid,r,n);
            }
            printf("ret=%ld count=%u ids=",r,n);
            for(unsigned i=0;i<n && i<8;i++) printf("%u ",ids[i]);
            printf("\n");
        } else if (!strcmp(cmd,"bio_list")){
            long r=run_route(0xb,8);
            unsigned n=*(uint32_t*)(SCRATCH+8);
            fprintf(stderr,"[bio_list] ret=%ld count=%u\n",r,n);
            printf("ret=%ld count=%u ids=",r,n);
            for (unsigned i=0;i<n && i<16;i++) printf("%u ",*(uint32_t*)(SCRATCH+12+4*i));
            printf("\n");
        } else if (!strcmp(cmd,"bio_clear")){
            printf("ret=%ld\n",run_route(0xb,7));
        } else if (!strcmp(cmd,"bio_setgid")){
            /* bio subcmd 0x14 = set_gid; u32 gid at param+8.  The gid becomes
             * the template identity, so each enrolled finger needs a distinct
             * one (the vendor HAL does the same). */
            unsigned gid=0; sscanf(s,"%*s %x",&gid);
            memset((void*)SCRATCH,0,0x1000);
            *(uint32_t*)SCRATCH=0xb; *(uint32_t*)(SCRATCH+4)=0x14;
            *(uint32_t*)(SCRATCH+8)=gid;
            long r=((fn6_t)0x401330UL)(SCRATCH,0x100,0,0,0,0);
            fprintf(stderr,"[set_gid] gid=%u ret=%ld\n",gid,r);
            printf("ret=%ld\n",r);
        } else if (!strcmp(cmd,"db_open")){
            /* db_blob module: sub 0xe = db_open.  Layout: [3]=mode, [4]=size. */
            unsigned mode=0,sz=0; sscanf(s,"%*s %x %u",&mode,&sz);
            memset((void*)SCRATCH,0,0x1000);
            *(uint32_t*)SCRATCH=0x4; *(uint32_t*)(SCRATCH+4)=0xe;
            *(uint32_t*)(SCRATCH+12)=mode; *(uint32_t*)(SCRATCH+16)=sz;
            long r=((fn6_t)0x401330UL)(SCRATCH,0x100,0,0,0,0);
            fprintf(stderr,"[db_open] mode=%u size=%u ret=%ld (%#lx)\n",mode,sz,r,(unsigned long)r);
            printf("ret=%ld\n",r);
        } else if (!strcmp(cmd,"db_size")){
            long r=run_route(0x4,6);
            printf("ret=%ld size=%u\n",r,*(uint32_t*)(SCRATCH+12));
        } else if (!strcmp(cmd,"db_read")){
            /* db_read: [3]=offset? [4]=chunk; data read into SCRATCH+16 */
            unsigned off=0,chunk=0; sscanf(s,"%*s %x %u",&off,&chunk);
            memset((void*)SCRATCH,0,0x1000);
            *(uint32_t*)SCRATCH=0x4; *(uint32_t*)(SCRATCH+4)=0x10;
            *(uint32_t*)(SCRATCH+12)=chunk;
            long r=((fn6_t)0x401330UL)(SCRATCH,(long)(0x10+chunk),0,0,0,0);
            fprintf(stderr,"[db_read] chunk=%u ret=%ld\n",chunk,r);
            printf("ret=%ld data=",r);
            for(unsigned i=0;i<chunk && i<16;i++) printf("%02x",((uint8_t*)SCRATCH)[16+i]);
            printf("\n");
        } else if (!strcmp(cmd,"db_export")){
            char path[256]={0}; sscanf(s,"%*s %255s",path);
            long r=run_route(0x4,6);
            uint32_t sz=*(uint32_t*)(SCRATCH+12);
            fprintf(stderr,"[db_export] get_db_blob_size ret=%ld size=%u\n",r,sz);
            /* db_open([3]=mode 0, [4]=size) then sequential db_read chunks. */
            memset((void*)SCRATCH,0,0x1000);
            *(uint32_t*)SCRATCH=0x4; *(uint32_t*)(SCRATCH+4)=0xe;
            *(uint32_t*)(SCRATCH+12)=0; *(uint32_t*)(SCRATCH+16)=sz;
            r=((fn6_t)0x401330UL)(SCRATCH,0x1000,0,0,0,0);
            fprintf(stderr,"[db_export] db_open size=%u ret=%ld\n",sz,r);
            FILE *f=fopen(path,"wb");
            uint32_t got=0;
            while(f && got<sz){
                uint32_t chunk=sz-got; if(chunk>0x400) chunk=0x400;
                memset((void*)SCRATCH,0,0x1000);
                *(uint32_t*)SCRATCH=0x4; *(uint32_t*)(SCRATCH+4)=0x10;
                *(uint32_t*)(SCRATCH+12)=chunk;
                r=((fn6_t)0x401330UL)(SCRATCH,(long)(0x10+chunk),0,0,0,0);
                /* db_read returns bytes still remaining (0 when done). */
                if(r<0 || (uint32_t)r>sz){ fprintf(stderr,"[db_export] db_read error %ld at %u\n",r,got); break; }
                fwrite((void*)(SCRATCH+16),1,chunk,f);
                got+=chunk;
            }
            if(f) fclose(f);
            run_route(0x4,0xf);
            fprintf(stderr,"[db_export] wrote %u/%u bytes to %s\n",got,sz,path);
            printf("size=%u written=%u\n",sz,got);
        } else if (!strcmp(cmd,"db_import")){
            char path[256]={0}; sscanf(s,"%*s %255s",path);
            FILE *f=fopen(path,"rb"); if(!f){perror(path);continue;}
            fseek(f,0,SEEK_END); long sz=ftell(f); fseek(f,0,SEEK_SET);
            void *buf=malloc(sz>0?sz:1);
            if(fread(buf,1,sz,f)!=(size_t)sz) perror("fread");
            fclose(f);
            run_route(0x4,0);
            memset((void*)SCRATCH,0,0x1000);
            /* mode 1 = allocate a wrapped-write buffer of the given size; mode 0
             * is read-only and derives remaining from the current (empty) DB. */
            *(uint32_t*)SCRATCH=0x4; *(uint32_t*)(SCRATCH+4)=0xe;
            *(uint32_t*)(SCRATCH+12)=1; *(uint32_t*)(SCRATCH+16)=(uint32_t)sz;
            long r=((fn6_t)0x401330UL)(SCRATCH,0x1000,0,0,0,0);
            fprintf(stderr,"[db_import] db_open(mode1,size=%ld) ret=%ld\n",sz,r);
            long off=0;
            while(off<sz){
                long chunk=sz-off; if(chunk>0x400) chunk=0x400;
                memset((void*)SCRATCH,0,0x1000);
                *(uint32_t*)SCRATCH=0x4; *(uint32_t*)(SCRATCH+4)=0x11;
                *(uint32_t*)(SCRATCH+12)=(uint32_t)chunk;
                memcpy((void*)(SCRATCH+16),(char*)buf+off,chunk);
                /* declared command length must cover the payload or the TA's
                 * byte_array_valid rejects it ("Insufficient command buffer size") */
                r=((fn6_t)0x401330UL)(SCRATCH,(long)(0x10+chunk),0,0,0,0);
                if(r<0 || (uint32_t)r>sz){ fprintf(stderr,"[db_import] db_write error %ld at %ld\n",r,off); break; }
                off+=chunk;
            }
            run_route(0x4,0xf);
            free(buf);
            fprintf(stderr,"[db_import] loaded %ld/%ld bytes from %s\n",off,sz,path);
            printf("size=%ld written=%ld\n",sz,off);
        } else if (!strcmp(cmd,"db_snapshot")){
            char path[256]={0}; sscanf(s,"%*s %255s",path);
            uint64_t desc=0x768cf8UL;
            uint64_t A=*(uint64_t*)(desc+0), B=*(uint64_t*)(desc+8);
            uint32_t capA=*(uint32_t*)(desc+16), capB=*(uint32_t*)(desc+20);
            FILE *f=fopen(path,"wb");
            if(!f){ printf("err open\n"); continue; }
            uint32_t hdr[2]={capA,capB};
            fwrite(hdr,4,2,f);
            if(A&&capA) fwrite((void*)A,1,capA,f);
            if(B&&capB) fwrite((void*)B,1,capB,f);
            fclose(f);
            fprintf(stderr,"[db_snapshot] A=%#llx/%u B=%#llx/%u -> %s\n",
                    (unsigned long long)A,capA,(unsigned long long)B,capB,path);
            printf("A=%u B=%u\n",capA,capB);
        } else if (!strcmp(cmd,"db_restore")){
            char path[256]={0}; sscanf(s,"%*s %255s",path);
            uint64_t desc=0x768cf8UL;
            uint64_t A=*(uint64_t*)(desc+0), B=*(uint64_t*)(desc+8);
            FILE *f=fopen(path,"rb");
            if(!f){ printf("err open\n"); continue; }
            uint32_t hdr[2]={0,0}; fread(hdr,4,2,f);
            if(A&&hdr[0]){ fread((void*)A,1,hdr[0],f); }
            if(B&&hdr[1]){ fread((void*)B,1,hdr[1],f); }
            fclose(f);
            fprintf(stderr,"[db_restore] A=%#llx/%u B=%#llx/%u <- %s\n",
                    (unsigned long long)A,hdr[0],(unsigned long long)B,hdr[1],path);
            printf("A=%u B=%u\n",hdr[0],hdr[1]);
        } else if (!strcmp(cmd,"tryprof")){
            unsigned lo,hi; sscanf(s,"%*s %x %x",&lo,&hi);
            uint64_t cfg=*(uint64_t*)0x768d10UL;
            fprintf(stderr,"[tryprof] cfg=%#llx\n",(unsigned long long)cfg);
            for(unsigned i=lo;i<=hi;i++){
                *(uint32_t*)(cfg+0x3c)=i;
                memset((void*)SCRATCH,0,0x1000);
                *(uint32_t*)SCRATCH=0xb; *(uint32_t*)(SCRATCH+4)=0;
                long r=((fn6_t)0x401330UL)(SCRATCH,0x100,0,0,0,0);
                fprintf(stderr,"[tryprof] prof=%#x ret=%#lx\n",i,(unsigned long)r);
                if(r==0){ printf("OK prof=%#x\n",i); break; }
            }
        } else if (!strcmp(cmd,"spidev")){
            char path[256]={0}; sscanf(s,"%*s %255s",path);
            g_spifd=open(path,O_RDWR);
            fprintf(stderr,"[spidev] open %s -> %d\n",path,g_spifd);
            printf("fd=%d\n",g_spifd);
        } else if (!strcmp(cmd,"fpcpower")){
            unsigned m; sscanf(s,"%*s %x",&m);
            if(g_spifd>=0){ int r=ioctl(g_spifd,FPC1540_IOC_POWER,&m); fprintf(stderr,"[fpcpower] %u -> %d\n",m,r); printf("ok\n"); }
        } else if (!strcmp(cmd,"rawfile")){
            char path[256]={0}; sscanf(s,"%*s %255s",path);
            FILE *f=fopen(path,"rb"); if(!f){perror(path);continue;}
            g_rawlen=fread(g_raw,1,sizeof g_raw,f); fclose(f);
            fprintf(stderr,"[rawfile] %s -> %ld bytes\n",path,g_rawlen);
        } else if (!strcmp(cmd,"open")){
            long b=ta_open();
            printf("open sensor=%ld spi=%d\n",b,g_spifd);
        } else if (!strcmp(cmd,"km_key")){
            /* call the TA's ut_pf_km_get_hmac_key() directly -> exercises the
             * TEE_OpenTASession/InvokeTACommand(1001) emulation. */
            uint8_t kbuf[64]; uint32_t klen=0;
            long r=((fn6_t)0x4a8158UL)((uint64_t)kbuf,(uint64_t)&klen,0,0,0,0);
            fprintf(stderr,"[km_key] ret=%ld len=%u\n",r,klen);
            printf("ret=%ld len=%u key=",r,klen);
            for(uint32_t i=0;i<klen && i<32;i++) printf("%02x",kbuf[i]);
            printf("\n");
        } else if (!strcmp(cmd,"ping")){
            printf("pong\n");
        } else if (!strcmp(cmd,"quit")){
            return;
        } else if (!strcmp(cmd,"echo")){
            fprintf(stderr,"%s",s);
        }
        fflush(out);
    }
#undef printf
}

static void serve(const char *path){
    int srv=socket(AF_UNIX,SOCK_STREAM,0);
    if(srv<0) die("socket");
    unlink(path);
    struct sockaddr_un sa; memset(&sa,0,sizeof sa);
    sa.sun_family=AF_UNIX;
    strncpy(sa.sun_path,path,sizeof(sa.sun_path)-1);
    if(bind(srv,(struct sockaddr*)&sa,sizeof sa)) die("bind");
    chmod(path, 0660);
    if(listen(srv,4)) die("listen");
    fprintf(stderr,"[helper] listening on %s\n",path);
    fflush(stderr);
    for(;;){
        int c=accept(srv,NULL,NULL);
        if(c<0) continue;
        /* Serve every connection in a forked child.  The child gets a
         * copy-on-write copy of the already-loaded trustlet, i.e. a pristine
         * TA context: bio_init succeeds and no enrollment state leaks into the
         * next client.  Sharing one TA made the 2nd+ enrollment fail with
         * 0xf11fc064 once the first client had enrolled. */
        pid_t pid=fork();
        if(pid<0){ close(c); continue; }
        if(pid==0){
            close(srv);
            fprintf(stderr,"[helper] client connected\n");
            FILE *f=fdopen(c,"r+");
            if(f){ exec_loop(f,f); fclose(f); }
            else close(c);
            fprintf(stderr,"[helper] client gone\n");
            _exit(0);
        }
        close(c);
        int st; waitpid(pid,&st,0);   /* one TA client at a time */
    }
}

int main(int argc,char**argv){
    signal(SIGPIPE, SIG_IGN);   /* a client may disconnect mid-operation */
    load_ta();
    if (argc>=3 && !strcmp(argv[1],"--serve")){
        serve(argv[2]);
    } else {
        FILE *in=stdin;
        if (argc>=2){ in=fopen(argv[1],"r"); if(!in) die("script"); }
        exec_loop(in,stdout);
    }
    return 0;
}
