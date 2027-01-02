// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Freestanding shim libraries for the stock MT6771 VENC HAL.
 *
 * The vendor libvcodecdrv/libvcodec_utility need Android property, logging,
 * BWC, power-hal and ION symbols.  These stubs replace the Android services
 * with the T800 /dev/Vcodec DMA allocator and no-op performance hints.
 * The same source is linked into each stub SONAME so every NEEDED library
 * resolves against the same implementation.  Only the H.264 encode path is
 * supported: ashmem_create_region uses memfd_create, while ion_open and the
 * decode-only custom ioctls return errors instead of pretending success.
 */
#include "t800_venc_abi.h"

#define O_RDWR 2
#define O_CLOEXEC 0x80000
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_FAILED ((void *)-1)

extern int open(const char *path, int flags, ...);
extern int close(int fd);
extern int ioctl(int fd, unsigned long request, ...);
extern void *mmap64(void *addr, t800_size_t len, int prot, int flags,
		    int fd, t800_off64_t offset);
extern int munmap(void *addr, t800_size_t len);
extern long syscall(long number, ...);
extern int ftruncate64(int fd, long long length);
extern long read(int fd, void *buf, t800_size_t count);
extern long write(int fd, const void *buf, t800_size_t count);
extern int vsnprintf(char *buf, t800_size_t size, const char *fmt,
		     t800_va_list ap);
extern char *getenv(const char *name);
extern void abort(void);

static t800_size_t slen(const char *s)
{
	t800_size_t n = 0;

	if (!s)
		return 0;
	while (s[n])
		n++;
	return n;
}

static int seq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

static void scopy(char *dst, const char *src, t800_size_t cap)
{
	t800_size_t i = 0;

	if (!cap)
		return;
	if (!src)
		src = "";
	while (i + 1 < cap && src[i]) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = 0;
}

static void log_write(const char *buf, t800_size_t len)
{
	while (len) {
		long n = write(2, buf, len);

		if (n <= 0)
			break;
		buf += n;
		len -= (t800_size_t)n;
	}
}

static void log_v(int prio, const char *tag, const char *fmt,
		  t800_va_list ap)
{
	static int debug = -1;
	char buf[1024];
	int n;

	if (debug < 0) {
		char *e = getenv("T800_VENC_DEBUG");

		debug = (e && e[0] == '1') ? 1 : 0;
	}
	if (!debug && prio < 5)
		return;

	n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
	if (n < 0)
		return;
	if ((t800_size_t)n > sizeof(buf) - 3)
		n = (int)(sizeof(buf) - 3);
	buf[n++] = '\n';
	buf[n] = 0;
	(void)tag;
	log_write(buf, (t800_size_t)n);
}

/* ---------- liblog ---------- */
int __android_log_print(int prio, const char *tag, const char *fmt, ...)
{
	t800_va_list ap;

	__builtin_va_start(ap, fmt);
	log_v(prio, tag, fmt, ap);
	__builtin_va_end(ap);
	return 0;
}

int __android_log_vprint(int prio, const char *tag, const char *fmt,
			 t800_va_list ap)
{
	log_v(prio, tag, fmt, ap);
	return 0;
}

int __android_log_write(int prio, const char *tag, const char *text)
{
	return __android_log_print(prio, tag, "%s", text);
}

int __android_log_buf_print(int id, int prio, const char *tag,
			    const char *fmt, ...)
{
	t800_va_list ap;

	(void)id;
	__builtin_va_start(ap, fmt);
	log_v(prio, tag, fmt, ap);
	__builtin_va_end(ap);
	return 0;
}

int __android_log_buf_write(int id, int prio, const char *tag,
			    const char *text)
{
	(void)id;
	return __android_log_write(prio, tag, text);
}

void __android_log_assert(const char *cond, const char *tag, const char *fmt,
			  ...)
{
	t800_va_list ap;

	__builtin_va_start(ap, fmt);
	log_v(6, tag, fmt, ap);
	__builtin_va_end(ap);
	(void)cond;
	abort();
}

/* ---------- libcutils ---------- */
int property_get(const char *name, char *value, const char *default_value)
{
	const char *v = default_value ? default_value : "";

	if (name) {
		if (seq(name, "persist.vendor.mtk.venc.4k"))
			v = "0";
		else if (seq(name, "vendor.mtk.omx.venc.vfps.disable"))
			v = "1";
		else if (seq(name, "vendor.mtk.omx.venc.dynamicfps"))
			v = "0";
	}
	if (value) {
		scopy(value, v, 92);
		return (int)slen(value);
	}
	return (int)slen(v);
}

int property_set(const char *name, const char *value)
{
	(void)name;
	(void)value;
	return 0;
}

int ashmem_create_region(const char *name, t800_size_t size)
{
	int fd = (int)syscall(385, name ? name : "ashmem", 0);

	if (fd < 0)
		return -1;
	if (ftruncate64(fd, (long long)size) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

int ashmem_set_prot_region(int fd, int prot)
{
	(void)fd;
	(void)prot;
	return 0;
}

unsigned int atrace_get_enabled_tags(void) { return 0; }
void atrace_begin_body(const char *name) { (void)name; }
void atrace_end_body(void) {}
void atrace_int_body(const char *name, int value) { (void)name; (void)value; }
void atrace_int64_body(const char *name, long long value)
{
	(void)name;
	(void)value;
}

/* ---------- libmtk_drvb ---------- */
int sec_drv_base_check(void) { return 0; }
int sec_drv_info_update(void) { return 0; }

/* ---------- libbwc ---------- */
void bwc_profile_change(int type, int enable)
	__asm__("_ZN3BWC14Profile_ChangeE16BWC_PROFILE_TYPEb");
void bwc_profile_change(int type, int enable)
{
	(void)type;
	(void)enable;
}

void bwc_video_record_size_set(const void *size)
	__asm__("_ZN3BWC19VideoRecordSize_SetERK8BWC_SIZE");
void bwc_video_record_size_set(const void *size) { (void)size; }

void bwc_video_decode_codec_set(int type)
	__asm__("_ZN3BWC20VideoDecodeCodec_SetE15BWC_VCODEC_TYPE");
void bwc_video_decode_codec_set(int type) { (void)type; }

void bwc_video_encode_codec_set(int type)
	__asm__("_ZN3BWC20VideoEncodeCodec_SetE15BWC_VCODEC_TYPE");
void bwc_video_encode_codec_set(int type) { (void)type; }

/* ---------- libpowerhalwrap_vendor ---------- */
int PowerHal_Wrap_scnReg(void) { return 0; }
int PowerHal_Wrap_scnUnreg(void) { return 0; }
int PowerHal_Wrap_scnEnable(void) { return 0; }
int PowerHal_Wrap_scnDisable(void) { return 0; }
int PowerHal_Wrap_scnConfig(void) { return 0; }

/* ---------- libmtkperf_client_vendor ---------- */
int perf_lock_acq(void) { return 0; }
int perf_lock_rel(void) { return 0; }
int perf_cus_lock_hint(void) { return 0; }

/* ---------- libion / libion_mtk ---------- */
int mt_ion_open(const char *name)
{
	(void)name;
	return open("/dev/Vcodec", O_RDWR | O_CLOEXEC);
}

int mt_ion_close(int fd)
{
	return close(fd);
}

int ion_alloc_camera(int fd, t800_size_t size, t800_size_t align,
		     unsigned int heap_id, void **handle);
int ion_alloc_camera(int fd, t800_size_t size, t800_size_t align,
		     unsigned int heap_id, void **handle)
{
	struct t800_val_memory32 mem;

	(void)heap_id;
	for (t800_size_t i = 0; i < sizeof(mem); i++)
		((u8 *)&mem)[i] = 0;
	mem.eMemType = 3;
	mem.u4MemSize = (u64)size;
	mem.eAlignment = (u32)align;
	mem.eMemCodec = 0;
	if (ioctl(fd, VCODEC_ALLOC_NON_CACHE_BUFFER, &mem) < 0)
		return -1;
	if (handle)
		*handle = (void *)(t800_size_t)(u32)mem.pvMemPa;
	return 0;
}

int ion_share(int fd, void *handle, int *share_fd)
{
	(void)fd;
	if (share_fd)
		*share_fd = (int)(t800_size_t)handle;
	return 0;
}

int ion_share_close(int fd, int share_fd)
{
	(void)fd;
	(void)share_fd;
	return 0;
}

int ion_free(int fd, void *handle)
{
	struct t800_val_memory32 mem;

	for (t800_size_t i = 0; i < sizeof(mem); i++)
		((u8 *)&mem)[i] = 0;
	mem.pvMemPa = (u64)(t800_size_t)(u32)(t800_size_t)handle;
	if (ioctl(fd, VCODEC_FREE_NON_CACHE_BUFFER, &mem) < 0)
		return -1;
	return 0;
}

void *ion_mmap(int fd, void *addr, t800_size_t len, int prot, int flags,
	       int share_fd, t800_off64_t offset);
void *ion_mmap(int fd, void *addr, t800_size_t len, int prot, int flags,
	       int share_fd, t800_off64_t offset)
{
	if (offset != 0)
		return MAP_FAILED;
	return mmap64(addr, len, prot, flags, fd,
		      (t800_off64_t)(u64)(u32)share_fd);
}

int ion_munmap(int fd, void *addr, t800_size_t len)
{
	(void)fd;
	return munmap(addr, len);
}

int ion_custom_ioctl(int fd, int cmd, void *data)
{
	(void)fd;
	if (!data)
		return 0;
	if (cmd == 1)
		return 0;
	if (cmd == 0) {
		u32 sys_cmd = *(volatile u32 *)data;

		if (sys_cmd == 1) {
			u32 handle = *(volatile u32 *)((u8 *)data + 8);

			*(volatile u32 *)((u8 *)data + 0xc) = handle;
			return 0;
		}
		if (sys_cmd == 0)
			return 0;
		return -1;
	}
	return -1;
}

int ion_open(void) { return -1; }
int ion_close(int fd) { (void)fd; return 0; }
int ion_alloc(int fd, t800_size_t len, t800_size_t align,
	      unsigned int heap_mask, unsigned int flags, void **handle)
{
	(void)flags;
	return ion_alloc_camera(fd, len, align, heap_mask, handle);
}
int ion_alloc_fd(int fd, t800_size_t len, t800_size_t align,
		 unsigned int heap_mask, unsigned int flags, int *handle_fd)
{
	void *h = 0;

	(void)flags;
	if (ion_alloc_camera(fd, len, align, heap_mask, &h) < 0)
		return -1;
	*handle_fd = (int)(t800_size_t)h;
	return 0;
}
int ion_map(int fd, void *handle, t800_size_t length, int prot, int flags,
	    t800_off64_t offset, void **ptr)
{
	*ptr = ion_mmap(fd, 0, length, prot, flags,
			(int)(t800_size_t)handle, offset);
	return *ptr == MAP_FAILED ? -1 : 0;
}
int ion_sync_fd(int fd, int handle_fd)
{
	(void)fd;
	(void)handle_fd;
	return 0;
}
int ion_import(int fd, int handle_fd, void **handle)
{
	(void)fd;
	*handle = (void *)(t800_size_t)handle_fd;
	return 0;
}
int ion_is_legacy(void) { return 1; }
int ion_is_using_modular_heaps(void) { return 0; }
int ion_query_heap_cnt(int fd, int *cnt)
{
	(void)fd;
	*cnt = 0;
	return 0;
}
int ion_query_get_heaps(int fd, int cnt, void *heaps)
{
	(void)fd;
	(void)cnt;
	(void)heaps;
	return 0;
}
