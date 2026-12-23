/* Cheip OS Fplus T800 fence: FocalTech FT9348/FT9391 capture helper.
 *
 * Loaded with LD_PRELOAD into the bundled Android bionic linker64 + sh
 * (the vendor fingerprint.default.so only runs there).  The vendor HAL
 * normally talks to the fingerprint security chip through Android's
 * proprietary TEE trustlet, which Linux does not have; here its trustlet
 * transport GOT entries are redirected to a GPIO bit-bang SPI bus on the
 * T800 (CS 86, CLK 88, MOSI 87, MISO 85, PWR 79, RST 162).
 *
 * Reads FP_OUT (default /run/cheip-fingerprint/scan.raw) and writes the
 * normalized 40x196 grayscale frame (7840 bytes).  Exit 0 on success.
 */
#include <stdint.h>
#include <stddef.h>

#define RTLD_NOW 2
#define RTLD_GLOBAL 0x100
#define PROT_READ 1
#define PROT_WRITE 2

#define O_RDONLY 0
#define O_WRONLY 1
#define O_CREAT 0100
#define O_TRUNC 01000
#define O_RDWR 2
#define MAP_SHARED 1
#define MAP_FAILED ((void *)-1)

#define GPIOHANDLES_MAX 64
#define GPIO_MAX_NAME_SIZE 32
#define GPIOHANDLE_REQUEST_INPUT (1UL << 0)
#define GPIOHANDLE_REQUEST_OUTPUT (1UL << 1)
#define GPIO_GET_LINEHANDLE_IOCTL 0xc16cb403UL
#define GPIOHANDLE_GET_LINE_VALUES_IOCTL 0xc040b408UL
#define GPIOHANDLE_SET_LINE_VALUES_IOCTL 0xc040b409UL

struct gpiohandle_request {
    uint32_t lineoffsets[GPIOHANDLES_MAX];
    uint32_t flags;
    uint8_t default_values[GPIOHANDLES_MAX];
    char consumer_label[GPIO_MAX_NAME_SIZE];
    uint32_t lines;
    int fd;
};

struct gpiohandle_data {
    uint8_t values[GPIOHANDLES_MAX];
};

extern long write(int, const void *, size_t);
extern void _exit(int);
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern int snprintf(char *, size_t, const char *, ...);
extern void *malloc(size_t);
extern int mprotect(void *, size_t, int);
extern int open(const char *, int, ...);
extern long read(int, void *, size_t);
extern int close(int);
extern int ioctl(int, unsigned long, ...);
extern int usleep(unsigned int);
extern void *memset(void *, int, size_t);
extern void *mmap(void *, size_t, int, int, int, long);
extern int munmap(void *, size_t);
struct timespec { long tv_sec; long tv_nsec; };
extern int clock_gettime(int, struct timespec *);
#define CLOCK_MONOTONIC 1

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

static int debug_on;

#define LOG(fmt, ...) do { \
    if (debug_on) { \
        char b[384]; \
        int n = snprintf(b, sizeof(b), fmt, ##__VA_ARGS__); \
        if (n > 0) write(2, b, (size_t)n); \
    } \
} while (0)

#define ERR(fmt, ...) do { \
    char b[256]; \
    int n = snprintf(b, sizeof(b), fmt, ##__VA_ARGS__); \
    if (n > 0) write(2, b, (size_t)n); \
} while (0)

static int gpio_fd = -1;
static int out_fd = -1;
static int in_fd = -1;
static struct gpiohandle_data out_data;
static int xfer_count;
static long long xfer_tx_bytes, xfer_rx_bytes;
static inline double now_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0; }
static volatile uint32_t *mmio;
static int use_mmio;

/* MT8183/MT6771 pinctrl block at 0x10005000: GPIO DO/DI registers for
 * pin group 2 (64..95) at 0x120/0x220, group 5 (160..191) at 0x150.
 * Pins: PWR=79 (DO2 bit15), MISO=85 (DI2 bit21), CS=86 (DO2 bit22),
 * MOSI=87 (DO2 bit23), CLK=88 (DO2 bit24), RST=162 (DO5 bit2). */
#define MMIO_BASE 0x10005000UL
#define MMIO_DO2 (0x120 / 4)
#define MMIO_DI2 (0x220 / 4)
#define MMIO_DO5 (0x150 / 4)
#define PIN_PWR (1u << 15)
#define PIN_CS (1u << 22)
#define PIN_MOSI (1u << 23)
#define PIN_CLK (1u << 24)
#define PIN_MISO (1u << 21)
#define PIN_RST (1u << 2)

static inline void dsb(void) { __asm__ __volatile__("dmb ish" ::: "memory"); }

static int init_mmio(void)
{
    int fd = open("/dev/mem", O_RDWR);
    if (fd < 0) { LOG("FP: /dev/mem unavailable, using slow gpio ioctl\n"); return -1; }
    void *p = mmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (long)MMIO_BASE);
    close(fd);
    if (p == MAP_FAILED) { LOG("FP: /dev/mem mmap failed, using slow gpio ioctl\n"); return -1; }
    mmio = (volatile uint32_t *)p;
    use_mmio = 1;
    return 0;
}

static inline void mmio_set_bus(int cs, int clk, int mosi)
{
    uint32_t v = mmio[MMIO_DO2] & ~(PIN_CS | PIN_CLK | PIN_MOSI);
    if (cs) v |= PIN_CS;
    if (clk) v |= PIN_CLK;
    if (mosi) v |= PIN_MOSI;
    mmio[MMIO_DO2] = v;
    dsb();
}

static inline int mmio_get_miso(void)
{
    return (mmio[MMIO_DI2] & PIN_MISO) ? 1 : 0;
}

static inline void mmio_power(int on)
{
    uint32_t v = mmio[MMIO_DO2] & ~PIN_PWR;
    if (on) v |= PIN_PWR;
    mmio[MMIO_DO2] = v;
    dsb();
}

static inline void mmio_reset(int on)
{
    uint32_t v = mmio[MMIO_DO5] & ~PIN_RST;
    if (on) v |= PIN_RST;
    mmio[MMIO_DO5] = v;
    dsb();
}

static int init_gpio(void)
{
    gpio_fd = open("/dev/gpiochip0", O_RDWR);
    if (gpio_fd < 0) { ERR("FP: open /dev/gpiochip0 failed\n"); return -1; }
    struct gpiohandle_request req;
    memset(&req, 0, sizeof(req));
    /* lines: 0=CS(86), 1=CLK(88), 2=MOSI(87), 3=PWR(79), 4=RST(162) */
    req.lineoffsets[0] = 86; req.lineoffsets[1] = 88; req.lineoffsets[2] = 87;
    req.lineoffsets[3] = 79; req.lineoffsets[4] = 162;
    req.lines = 5;
    req.flags = GPIOHANDLE_REQUEST_OUTPUT;
    /* idle: CS high, CLK low, MOSI low, PWR off, RST high */
    req.default_values[0] = 1; req.default_values[1] = 0; req.default_values[2] = 0;
    req.default_values[3] = 0; req.default_values[4] = 1;
    { const char *lbl = "cheipfp"; for (int i = 0; i < 8; i++) req.consumer_label[i] = lbl[i]; }
    if (ioctl(gpio_fd, GPIO_GET_LINEHANDLE_IOCTL, &req) < 0) {
        ERR("FP: acquire output GPIO lines failed\n"); return -1;
    }
    out_fd = req.fd;
    memset(&req, 0, sizeof(req));
    req.lineoffsets[0] = 85; /* MISO */
    req.lines = 1;
    req.flags = GPIOHANDLE_REQUEST_INPUT;
    { const char *lbl = "cheipfp"; for (int i = 0; i < 8; i++) req.consumer_label[i] = lbl[i]; }
    if (ioctl(gpio_fd, GPIO_GET_LINEHANDLE_IOCTL, &req) < 0) {
        ERR("FP: acquire input GPIO line failed\n"); return -1;
    }
    in_fd = req.fd;
    memset(&out_data, 0, sizeof(out_data));
    out_data.values[0] = 1; out_data.values[4] = 1;
    if (ioctl(out_fd, GPIOHANDLE_SET_LINE_VALUES_IOCTL, &out_data) < 0) {
        ERR("FP: set initial GPIO values failed\n"); return -1;
    }
    return 0;
}

static inline void set_bus(int cs, int clk, int mosi)
{
    if (use_mmio) { mmio_set_bus(cs, clk, mosi); return; }
    out_data.values[0] = (uint8_t)cs;
    out_data.values[1] = (uint8_t)clk;
    out_data.values[2] = (uint8_t)mosi;
    ioctl(out_fd, GPIOHANDLE_SET_LINE_VALUES_IOCTL, &out_data);
}

static inline int get_miso(void)
{
    if (use_mmio) return mmio_get_miso();
    struct gpiohandle_data d;
    memset(&d, 0, sizeof(d));
    if (ioctl(in_fd, GPIOHANDLE_GET_LINE_VALUES_IOCTL, &d) < 0) return 0;
    return d.values[0] & 1;
}

#ifndef FP_DELAY_ITERS
#define FP_DELAY_ITERS 20
#endif
static inline void fast_delay(void)
{
    for (volatile int i = 0; i < FP_DELAY_ITERS; i++) __asm__ __volatile__("nop");
}

static uint8_t spi_byte(uint8_t tx)
{
    uint8_t rx = 0;
    if (use_mmio) {
        for (int b = 7; b >= 0; b--) {
            int bit = (tx >> b) & 1;
            uint32_t v = mmio[MMIO_DO2] & ~(PIN_CS | PIN_CLK | PIN_MOSI);
            if (bit) v |= PIN_MOSI;
            mmio[MMIO_DO2] = v;
            dsb();
            fast_delay();
            v |= PIN_CLK;
            mmio[MMIO_DO2] = v;
            dsb();
            fast_delay();
            if (mmio[MMIO_DI2] & PIN_MISO) rx |= (uint8_t)(1u << b);
        }
        return rx;
    }
    for (int b = 7; b >= 0; b--) {
        int bit = (tx >> b) & 1;
        set_bus(0, 0, bit);
        fast_delay();
        set_bus(0, 1, bit);
        fast_delay();
        if (get_miso()) rx |= (uint8_t)(1u << b);
    }
    return rx;
}

int ff_trustlet_init_spi(void) { return 0; }
int ff_trustlet_free_spi(void) { return 0; }
int ff_trustlet_set_spi_speed(int sp) { (void)sp; return 0; }
int ff_trustlet_probe_chip(uint16_t *id) { if (id) *id = 0x9391; return 0; }

int ff_trustlet_xfer_spi_data(const uint8_t *tx, int txl, uint8_t *rx, int rxl)
{
    xfer_count++;
    xfer_tx_bytes += txl;
    xfer_rx_bytes += rxl;
    set_bus(0, 0, 0);
    usleep(5);
    if (tx) for (int i = 0; i < txl; i++) (void)spi_byte(tx[i]);
    if (rx) for (int i = 0; i < rxl; i++) rx[i] = spi_byte(0xff);
    set_bus(1, 0, 0);
    usleep(5);
    return 0;
}

static int save_file(const char *path, const void *buf, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) { ERR("FP: open %s failed\n", path); return -1; }
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        long w = write(fd, p + off, len - off);
        if (w <= 0) break;
        off += (size_t)w;
    }
    close(fd);
    return off == len ? 0 : -1;
}

static void power_reset(void)
{
    /* Verified T800 sequence: power high, reset high 1ms -> low 10ms -> high 10ms */
    if (use_mmio) {
        mmio_power(1);
        usleep(50000);
        mmio_reset(1); usleep(1000);

        mmio_reset(0); usleep(10000);
        mmio_reset(1); usleep(10000);
        return;
    }
    out_data.values[3] = 1;
    ioctl(out_fd, GPIOHANDLE_SET_LINE_VALUES_IOCTL, &out_data);
    usleep(50000);
    out_data.values[4] = 1;
    ioctl(out_fd, GPIOHANDLE_SET_LINE_VALUES_IOCTL, &out_data);
    usleep(1000);
    out_data.values[4] = 0;
    ioctl(out_fd, GPIOHANDLE_SET_LINE_VALUES_IOCTL, &out_data);
    usleep(10000);
    out_data.values[4] = 1;
    ioctl(out_fd, GPIOHANDLE_SET_LINE_VALUES_IOCTL, &out_data);
    usleep(10000);
}

static void power_off(void)
{
    /* release the sensor: CS high, clock low, power off */
    if (use_mmio) {
        mmio_set_bus(1, 0, 0);
        mmio_power(0);
        mmio_reset(1);
    } else {
        out_data.values[0] = 1; out_data.values[1] = 0; out_data.values[2] = 0;
        out_data.values[3] = 0; out_data.values[4] = 1;
        ioctl(out_fd, GPIOHANDLE_SET_LINE_VALUES_IOCTL, &out_data);
    }
    if (out_fd >= 0) close(out_fd);
    if (in_fd >= 0) close(in_fd);
    if (gpio_fd >= 0) close(gpio_fd);
}

__attribute__((constructor)) static void run_capture(void)
{
    const char *out_path = fp_getenv("FP_OUT");
    if (!out_path || !*out_path) out_path = "/run/cheip-fingerprint/scan.raw";
    debug_on = fp_getenv("FP_DEBUG") != 0;
    const char *hal_path = fp_getenv("FP_HAL");
    if (!hal_path || !*hal_path) hal_path = "/usr/lib/fplus-t800-fp/fingerprint.default.so";

    LOG("FP: start (out=%s)\n", out_path);
    if (init_gpio() < 0) _exit(10);
    init_mmio();
    LOG("FP: transport=%s\n", use_mmio ? "mmio" : "ioctl");

    void *h = dlopen(hal_path, RTLD_NOW | RTLD_GLOBAL);
    if (!h) { ERR("FP: dlopen HAL failed\n"); _exit(11); }
    void *capfn = dlsym(h, "fw9391_capture_image");
    if (!capfn) { ERR("FP: dlsym HAL failed\n"); _exit(12); }
    unsigned long base = (unsigned long)capfn - 0x2cec0UL;
    if (mprotect((void *)(base + 0x83000UL), 0x2000, PROT_READ | PROT_WRITE) != 0) {
        ERR("FP: mprotect GOT failed\n"); _exit(13);
    }
    /* Patch HAL trustlet transport GOT entries to our GPIO SPI bit-bang. */
    *(void **)(base + 0x84730UL) = (void *)ff_trustlet_init_spi;
    *(void **)(base + 0x847e0UL) = (void *)ff_trustlet_free_spi;
    *(void **)(base + 0x84130UL) = (void *)ff_trustlet_set_spi_speed;
    *(void **)(base + 0x847d0UL) = (void *)ff_trustlet_xfer_spi_data;
    *(void **)(base + 0x84aa8UL) = (void *)ff_trustlet_probe_chip;

    int (*fw_init)(void) = (int (*)(void))dlsym(h, "__fw9391_init__");
    int (*cfg_init)(void) = (int (*)(void))dlsym(h, "fw9391_cfg_init");
    int (*init_chip)(void) = (int (*)(void))dlsym(h, "fw9391_init_chip");
    int (*initmem)(void) = (int (*)(void))dlsym(h, "fw9391_init_image_memory");
    int (*imgget)(void *, int) = (int (*)(void *, int))dlsym(h, "fw9391_img_data_get");
    int (*fixb)(void *) = (int (*)(void *))dlsym(h, "fw9391_fix_boarder_line");
    int (*white)(void *) = (int (*)(void *))dlsym(h, "fw9391_white_Point_Handle");
    void (*norm)(void *, void *) = (void (*)(void *, void *))dlsym(h, "fw9391_img_normalize");
    unsigned short **ibp = (unsigned short **)dlsym(h, "ImgBase_back_9391");
    if (!fw_init || !cfg_init || !init_chip || !initmem || !imgget || !fixb || !white || !norm || !ibp) {
        ERR("FP: missing HAL symbols\n"); power_off(); _exit(14);
    }
    double t0 = now_ms();
    fw_init();
    cfg_init();
    init_chip();
    initmem();
    double t1 = now_ms();
    if (!ibp || !*ibp) { ERR("FP: image buffer null\n"); power_off(); _exit(15); }
    unsigned short *ib = *ibp;
    power_reset();
    double t2 = now_ms();
    LOG("FP: scanning (bit-bang)\n");
    imgget(ib, 1);
    double t3 = now_ms();
    LOG("FP: scan done, xfers=%d tx=%lld rx=%lld init=%.0fms reset=%.0fms scan=%.0fms\n", xfer_count, xfer_tx_bytes, xfer_rx_bytes, t1 - t0, t2 - t1, t3 - t2);
    fixb(ib);
    white(ib);
    uint8_t *out = (uint8_t *)malloc(16384);
    if (!out) { ERR("FP: out alloc failed\n"); power_off(); _exit(16); }
    for (int i = 0; i < 16384; i++) out[i] = 0;
    norm(ib, out);
    double t4 = now_ms();
    LOG("FP: post=%.0fms\n", t4 - t3);
    int rc = save_file(out_path, out, 7840);
    power_off();
    if (rc != 0) { ERR("FP: save failed\n"); _exit(17); }
    LOG("FP: captured raw0=%u raw1=%u\n", out[0], out[1]);
    _exit(0);
}
