/* Cheip OS Fplus T800 fingerprint: FocalTech FT9348/FT9391 template helper.
 *
 * Loaded with LD_PRELOAD into the bundled Android bionic linker64 + sh
 * because the vendor ff_ta.elf (FocalTech algorithm) is an Android bionic
 * binary.  It configures the algorithm with the vendor HAL defaults,
 * enrolls one captured image or verifies one against the saved template.
 *
 * Environment:
 *   FP_ACTION    enroll | verify
 *   FP_IMAGE     normalized 40x196 image (7840 bytes, from libfplus-t800-fp-capture)
 *   FP_TEMPLATE  template file (default /var/lib/cheip/fp/template.bin)
 *   FP_TA        ff_ta.elf path (default /usr/lib/fplus-t800-fp/ff_ta.elf)
 *   FP_CFG       HAL default config (default /usr/lib/fplus-t800-fp/halcfg.bin)
 *   FP_DEBUG     if set, verbose log to stderr
 *
 * Exit codes:
 *   0 matched (verify) / enrolled (enroll)
 *   2 no match
 *   3 image too poor (no finger or bad placement)
 *   4 template missing or invalid
 *   5 TA or argument error
 */
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

#define RTLD_NOW 2
#define O_RDONLY 0
#define O_WRONLY 1
#define O_CREAT 0100
#define O_TRUNC 01000

extern long write(int, const void *, size_t);
extern void _exit(int);
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern int snprintf(char *, size_t, const char *, ...);
extern int open(const char *, int, ...);
extern long read(int, void *, size_t);
extern int close(int);
extern int rename(const char *, const char *);
extern void *malloc(size_t);
extern int vsnprintf(char *, size_t, const char *, va_list);

/* Constructors of LD_PRELOAD libraries run before bionic libc sets up
 * environ, so getenv() returns NULL there. Read /proc/self/environ instead. */
static char g_envbuf[16384];
static size_t g_envlen;
static int g_envdone;

static const char *fp_getenv(const char *name)
{
    if (!g_envdone) {
        g_envdone = 1;
        int fd = open("/proc/self/environ", O_RDONLY);
        if (fd >= 0) {
            while (g_envlen < sizeof(g_envbuf) - 1) {
                long n = read(fd, g_envbuf + g_envlen, sizeof(g_envbuf) - 1 - g_envlen);
                if (n <= 0) break;
                g_envlen += (size_t)n;
            }
            close(fd);
        }
        g_envbuf[g_envlen] = 0;
    }
    size_t i = 0;
    while (i < g_envlen) {
        size_t start = i;
        while (i < g_envlen && g_envbuf[i] != 0) i++;
        size_t len = i - start;
        const char *e = g_envbuf + start;
        size_t k = 0;
        while (k < len && name[k] != 0 && e[k] == name[k]) k++;
        if (name[k] == 0 && k < len && e[k] == '=') return e + k + 1;
        i++;
    }
    return 0;
}

static void fp_err(const char *fmt, ...)
{
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n > 0) write(2, b, (size_t)n);
}

static long stub0(void) { return 0; }

static long read_file(const char *path, void *buf, size_t max)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    unsigned char *p = (unsigned char *)buf;
    size_t off = 0;
    while (off < max) {
        long r = read(fd, p + off, max - off);
        if (r < 0) { close(fd); return -1; }
        if (r == 0) break;
        off += (size_t)r;
    }
    close(fd);
    return (long)off;
}

static int write_file_atomic(const char *path, const void *buf, size_t len)
{
    char tmp[512];
    int n = snprintf(tmp, sizeof(tmp), "%s.new", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp)) return -1;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    const unsigned char *p = (const unsigned char *)buf;
    size_t off = 0;
    int bad = 0;
    while (off < len) {
        long w = write(fd, p + off, len - off);
        if (w <= 0) { bad = 1; break; }
        off += (size_t)w;
    }
    close(fd);
    if (bad) return -1;
    return rename(tmp, path);
}

/* TA offsets for ff_ta.elf (BuildID 845dc78dab6816db567482aca4eec7662ca3aadb). */
#define TA_BASE_FROM_MAIN 0x356e4UL
#define TA_SENSOR_RESOURCE_CREATE 0x5061cUL
#define TA_SYNC_CONFIG 0x2d150UL
#define TA_INIT_ALG_TPL 0x77910UL
#define TA_ENROLL 0x53584UL
#define TA_IDENTIFY 0x53e74UL
#define TA_SAVE_ALG_TPL 0x784d8UL
#define TA_G_DEVICE 0xee630UL
#define TA_LOG_MODE 0xefd68UL
#define TA_LOG_LEVEL_0 0xea2a4UL
#define TA_LOG_LEVEL_1 0xea2a8UL
#define TA_LOG_LEVEL_2 0xea2acUL

#define IMG_SIZE 7840
#define MAX_TPL 0x30000

static unsigned char g_cfg[0x240];
static unsigned char g_img[IMG_SIZE];
static unsigned char g_tpl[MAX_TPL];
static unsigned char g_out[MAX_TPL];
static unsigned char g_dev[0x1000];

static int ta_init(void *h, unsigned long base, unsigned char **out_base)
{
    int (*screate)(void) = (int (*)(void))(base + TA_SENSOR_RESOURCE_CREATE);
    int (*synccfg)(void *) = (int (*)(void *))(base + TA_SYNC_CONFIG);
    int r = screate();
    if (r != 0) { fp_err("cheip-fingerprint: TA resource create failed (%d)\n", r); return -1; }

    /* The TA expects its g_device set by the HAL; provide the sensor facts
     * and no-op power callbacks the algorithm needs. */
    *(void **)(base + TA_G_DEVICE) = g_dev;
    *(unsigned short *)(g_dev + 0x110) = 0x9391;
    *(unsigned short *)(g_dev + 0x112) = 0x9391;
    *(unsigned int *)(g_dev + 0x114) = 40;
    *(unsigned int *)(g_dev + 0x118) = 196;
    *(void **)(g_dev + 0x50) = (void *)stub0;
    *(void **)(g_dev + 0xe8) = (void *)stub0;

    r = synccfg(g_cfg);
    if (r != 0) { fp_err("cheip-fingerprint: TA config sync failed (%d)\n", r); return -1; }

    if (fp_getenv("FP_DEBUG")) {
        *(volatile unsigned int *)(base + TA_LOG_LEVEL_0) = 1;
        *(volatile unsigned int *)(base + TA_LOG_LEVEL_1) = 1;
        *(volatile unsigned int *)(base + TA_LOG_LEVEL_2) = 0;
        *(volatile unsigned char *)(base + TA_LOG_MODE) = 1;
    }
    *out_base = (unsigned char *)base;
    return 0;
}

__attribute__((constructor)) static void run_match(void)
{
    const char *action = fp_getenv("FP_ACTION");
    const char *image_path = fp_getenv("FP_IMAGE");
    const char *tpl_path = fp_getenv("FP_TEMPLATE");
    const char *ta_path = fp_getenv("FP_TA");
    const char *cfg_path = fp_getenv("FP_CFG");
    if (!action) action = "";
    if (!tpl_path || !*tpl_path) tpl_path = "/var/lib/cheip/fp/template.bin";
    if (!ta_path || !*ta_path) ta_path = "/usr/lib/fplus-t800-fp/ff_ta.elf";
    if (!cfg_path || !*cfg_path) cfg_path = "/usr/lib/fplus-t800-fp/halcfg.bin";

    if (!image_path || !*image_path) {
        fp_err("cheip-fingerprint: FP_IMAGE not set\n"); _exit(5);
    }
    if (read_file(image_path, g_img, sizeof(g_img)) != IMG_SIZE) {
        fp_err("cheip-fingerprint: cannot read fingerprint image\n"); _exit(5);
    }
    if (read_file(cfg_path, g_cfg, sizeof(g_cfg)) != (long)sizeof(g_cfg)) {
        fp_err("cheip-fingerprint: cannot read HAL config\n"); _exit(5);
    }

    void *h = dlopen(ta_path, RTLD_NOW);
    if (!h) { fp_err("cheip-fingerprint: cannot load TA\n"); _exit(5); }
    void *mainfn = dlsym(h, "main");
    if (!mainfn) { fp_err("cheip-fingerprint: TA has no main symbol\n"); _exit(5); }
    unsigned long base = (unsigned long)mainfn - TA_BASE_FROM_MAIN;
    unsigned char *unused = 0;
    if (ta_init(h, base, &unused) != 0) _exit(5);

    if (action[0] == 'e' && action[1] == 'n') {
        int (*enroll)(const void *) = (int (*)(const void *))(base + TA_ENROLL);
        int (*savetpl)(int, unsigned char *, unsigned int *, void *) =
            (int (*)(int, unsigned char *, unsigned int *, void *))(base + TA_SAVE_ALG_TPL);
        int r = enroll(g_img);
        if (r != 0) {
            fp_err("cheip-fingerprint: enroll failed (%d)\n", r);
            _exit(r <= 0 ? (r == -7 ? 5 : 3) : 5);
        }
        unsigned char tpl_type = 0;
        unsigned int tpl_size = 0;
        r = savetpl(0, &tpl_type, &tpl_size, g_out);
        if (r != 0 || tpl_type != 0x79 || tpl_size < 16 || tpl_size > sizeof(g_out)) {
            fp_err("cheip-fingerprint: template save failed (%d type=%u size=%u)\n",
                r, tpl_type, tpl_size);
            _exit(5);
        }
        /* The frame must verify against the template just enrolled, in the
         * same process: saves a second TA startup during enrollment. */
        {
            int (*inittpl)(int, unsigned char, unsigned int, void *) =
                (int (*)(int, unsigned char, unsigned int, void *))(base + TA_INIT_ALG_TPL);
            int (*identify)(const void *) = (int (*)(const void *))(base + TA_IDENTIFY);
            r = inittpl(0, tpl_type, tpl_size, g_out);
            if (r == 0) r = identify(g_img);
            if (r != 0) _exit(r == -3 ? 3 : 5);
        }
        if (write_file_atomic(tpl_path, g_out, tpl_size) != 0) {
            fp_err("cheip-fingerprint: cannot write template %s\n", tpl_path);
            _exit(5);
        }
        _exit(0);
    }

    if (action[0] == 'v' && action[1] == 'e') {
        int (*inittpl)(int, unsigned char, unsigned int, void *) =
            (int (*)(int, unsigned char, unsigned int, void *))(base + TA_INIT_ALG_TPL);
        int (*identify)(const void *) = (int (*)(const void *))(base + TA_IDENTIFY);
        const char *manifest = fp_getenv("FP_TEMPLATES");
        if (manifest && *manifest) {
            /* Several templates of all enrolled fingers in one TA process */
            static char man[16384];
            long mlen = read_file(manifest, man, sizeof(man) - 1);
            if (mlen <= 0) _exit(4);
            man[mlen] = 0;
            int found = 0, loaded = 0, poor = 0, last = -2;
            char *p = man;
            while (*p) {
                char *e = p;
                while (*e && *e != '\n' && *e != '\r') e++;
                char save = *e;
                *e = 0;
                if (*p) {
                    found = 1;
                    long tlen = read_file(p, g_tpl, sizeof(g_tpl));
                    if (tlen >= 16) {
                        int r = inittpl(0, 0x79, (unsigned int)tlen, g_tpl);
                        if (r == 0) {
                            loaded = 1;
                            r = identify(g_img);
                            if (r == 0) _exit(0);
                            if (r == -3) { poor = 1; break; }
                            else if (r != -2) last = r;
                        }
                    }
                }
                if (!save) break;
                p = e + 1;
            }
            if (!found) _exit(4);
            if (!loaded) _exit(4);
            if (poor) _exit(3);
            if (last != -2) _exit(5);
            _exit(2);
        }
        long tlen = read_file(tpl_path, g_tpl, sizeof(g_tpl));
        if (tlen < 16) {
            fp_err("cheip-fingerprint: no fingerprint template file\n");
            _exit(4);
        }
        int r = inittpl(0, 0x79, (unsigned int)tlen, g_tpl);
        if (r != 0) {
            fp_err("cheip-fingerprint: template load failed (%d)\n", r);
            _exit(4);
        }
        r = identify(g_img);
        if (r == 0) _exit(0);
        if (r == -3) _exit(3);
        if (r == -2) _exit(2);
        fp_err("cheip-fingerprint: verify failed (%d)\n", r);
        _exit(5);
    }

    fp_err("cheip-fingerprint: unknown FP_ACTION\n");
    _exit(5);
}
