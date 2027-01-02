// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * t800-venc-enc: hardware H.264 encoder bridge for the Fplus T800.
 *
 * Runs as a 32-bit bionic process (via the stock linker) and drives the
 * vendor MT6771 VENC HAL through /dev/Vcodec.  Protocol on stdin/stdout:
 *   stdin:  tightly packed I420 frames (width * height * 3 / 2 bytes)
 *   stdout: "VEN1" once the encoder is ready, then for every input frame
 *           a little-endian u32 length followed by that frame's Annex-B
 *           bytes (SPS/PPS prepended to key frames).  A zero length means
 *           the frame could not be encoded.
 * stderr: diagnostics (the HAL log is quiet unless T800_VENC_DEBUG=1).
 */
#include "t800_venc_abi.h"

#define O_RDWR 2
#define O_CLOEXEC 0x80000
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_SHARED 1
#define MAP_FAILED ((void *)-1)
/* LP32 bionic values */
#define RTLD_NOW 0
#define RTLD_GLOBAL 2

extern int open(const char *path, int flags, ...);
extern int close(int fd);
extern int ioctl(int fd, unsigned long request, ...);
extern void *mmap64(void *addr, t800_size_t len, int prot, int flags,
		    int fd, t800_off64_t offset);
extern int munmap(void *addr, t800_size_t len);
extern long read(int fd, void *buf, t800_size_t count);
extern long write(int fd, const void *buf, t800_size_t count);
extern int atoi(const char *s);
extern int vsnprintf(char *buf, t800_size_t size, const char *fmt,
		     t800_va_list ap);
extern void *memcpy(void *dst, const void *src, t800_size_t n);
extern void *memset(void *dst, int c, t800_size_t n);
extern void *malloc(t800_size_t size);
extern void free(void *ptr);
extern void *dlopen(const char *name, int flags);
extern void *dlsym(void *handle, const char *name);
extern char *dlerror(void);
extern int dup(int fd);
extern int dup2(int oldfd, int newfd);
extern int *__errno(void);

#define T800_EINTR 4

typedef int (*venc_create_t)(void **handle, int codec_id);
typedef int (*venc_init_t)(void *handle);
typedef int (*venc_setparam_t)(void *handle, int id, void *param, int res);
typedef int (*venc_encode_t)(void *handle, int opt, void *frm, void *bs,
			     void *result);
typedef int (*venc_deinit_t)(void *handle);
typedef int (*venc_release_t)(void *handle, int codec_id);

static void logf(const char *fmt, ...)
{
	char buf[512];
	t800_va_list ap;
	int n;

	__builtin_va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
	__builtin_va_end(ap);
	if (n < 0)
		return;
	if ((t800_size_t)n > sizeof(buf) - 3)
		n = (int)(sizeof(buf) - 3);
	buf[n++] = '\n';
	for (int off = 0; off < n;) {
		long w = write(2, buf + off, (t800_size_t)(n - off));

		if (w <= 0)
			break;
		off += (int)w;
	}
}

static int write_all(int fd, const void *buf, t800_size_t len)
{
	const u8 *p = (const u8 *)buf;

	while (len) {
		long n = write(fd, p, len);

		if (n < 0 && *__errno() == T800_EINTR)
			continue;
		if (n <= 0)
			return -1;
		p += n;
		len -= (t800_size_t)n;
	}
	return 0;
}

/* 1 = full frame, 0 = clean EOF at start, -1 = partial/error */
static int read_frame(int fd, void *buf, t800_size_t len)
{
	u8 *p = (u8 *)buf;
	t800_size_t got = 0;

	while (got < len) {
		long n = read(fd, p + got, len - got);

		if (n < 0 && *__errno() == T800_EINTR)
			continue;
		if (n <= 0)
			return got == 0 ? 0 : -1;
		got += (t800_size_t)n;
	}
	return 1;
}

struct dma_buf {
	void *va;
	u32 iova;
	t800_size_t size;
};

static int alloc_dma(int fd, t800_size_t size, struct dma_buf *b)
{
	struct t800_val_memory32 mem;

	memset(b, 0, sizeof(*b));
	memset(&mem, 0, sizeof(mem));
	mem.eMemType = 3;
	mem.u4MemSize = (u64)size;
	mem.eAlignment = 0x20;
	mem.eMemCodec = 0;
	if (ioctl(fd, VCODEC_ALLOC_NON_CACHE_BUFFER, &mem) < 0) {
		logf("t800-venc: DMA alloc %lu failed", (unsigned long)size);
		return -1;
	}
	b->size = size;
	b->iova = (u32)mem.pvMemPa;
	b->va = mmap64(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		       (t800_off64_t)(u64)b->iova);
	if (b->va == MAP_FAILED) {
		logf("t800-venc: DMA mmap 0x%x failed", b->iova);
		b->va = 0;
		return -1;
	}
	return 0;
}

static void free_dma(int fd, struct dma_buf *b)
{
	struct t800_val_memory32 mem;

	if (b->va) {
		munmap(b->va, b->size);
		b->va = 0;
	}
	if (!b->iova)
		return;
	memset(&mem, 0, sizeof(mem));
	mem.pvMemPa = (u64)b->iova;
	ioctl(fd, VCODEC_FREE_NON_CACHE_BUFFER, &mem);
	b->iova = 0;
}

static void copy_i420(u8 *dst, const u8 *src, int w, int h, int bw, int bh)
{
	int cw = w / 2, ch = h / 2, cbw = bw / 2, cbh = bh / 2;
	const u8 *su = src + (t800_size_t)w * h;
	const u8 *sv = su + (t800_size_t)cw * ch;
	u8 *du = dst + (t800_size_t)bw * bh;
	u8 *dv = du + (t800_size_t)cbw * cbh;

	for (int y = 0; y < h; y++)
		memcpy(dst + (t800_size_t)y * bw, src + (t800_size_t)y * w,
		       (t800_size_t)w);
	for (int y = 0; y < ch; y++) {
		memcpy(du + (t800_size_t)y * cbw,
		       su + (t800_size_t)y * cw, (t800_size_t)cw);
		memcpy(dv + (t800_size_t)y * cbw,
		       sv + (t800_size_t)y * cw, (t800_size_t)cw);
	}
}

static void put_u32le(u8 *p, u32 v)
{
	p[0] = (u8)v;
	p[1] = (u8)(v >> 8);
	p[2] = (u8)(v >> 16);
	p[3] = (u8)(v >> 24);
}

int main(int argc, char **argv)
{
	int w, h, fps, bitrate;
	int profile = 16, level = 0xe;
	int bw, bh;
	t800_size_t in_size, frame_size;
	void *lib, *handle = 0;
	venc_create_t p_create;
	venc_init_t p_init;
	venc_setparam_t p_setparam;
	venc_encode_t p_encode;
	venc_deinit_t p_deinit;
	venc_release_t p_release;
	int vfd;
	struct dma_buf bs = {0, 0, 0}, frm = {0, 0, 0};
	u8 *inbuf = 0;
	u8 bs_desc[0x50], frm_desc[0x88], result[0x20], enc[0xe0], extra[0x20];
	u8 header[256];
	u32 hdr_size = 0;
	int ret, frame_idx = 0;

	if (argc < 5) {
		logf("usage: t800-venc-enc width height fps bitrate [profile level]");
		return 2;
	}
	/* Keep fd 1 exclusively for the binary protocol: the vendor libraries
	 * still call bionic printf/puts, which would corrupt the framing. */
	int proto_fd = dup(1);
	if (proto_fd < 0 || dup2(2, 1) < 0)
		return 1;
	w = atoi(argv[1]);
	h = atoi(argv[2]);
	fps = atoi(argv[3]);
	bitrate = atoi(argv[4]);
	if (argc > 5)
		profile = atoi(argv[5]);
	if (argc > 6)
		level = atoi(argv[6]);
	if (w < 16 || h < 16 || (w & 1) || (h & 1) || fps <= 0 || fps > 120 ||
	    bitrate < 100000) {
		logf("t800-venc: bad parameters %dx%d %dfps %dbps", w, h, fps,
		     bitrate);
		return 2;
	}
	bw = (w + 15) & ~15;
	bh = (h + 15) & ~15;
	if ((bw / 16) * (bh / 16) > 8192) {
		logf("t800-venc: %dx%d exceeds H.264 level 4.1", w, h);
		return 2;
	}

	lib = dlopen("libvcodecdrv.so", RTLD_NOW | RTLD_GLOBAL);
	if (!lib) {
		logf("t800-venc: dlopen libvcodecdrv.so failed: %s",
		     dlerror());
		return 1;
	}
	p_create = (venc_create_t)dlsym(lib, "eVEncDrvCreate");
	p_init = (venc_init_t)dlsym(lib, "eVEncDrvInit");
	p_setparam = (venc_setparam_t)dlsym(lib, "eVEncDrvSetParam");
	p_encode = (venc_encode_t)dlsym(lib, "eVEncDrvEncode");
	p_deinit = (venc_deinit_t)dlsym(lib, "eVEncDrvDeInit");
	p_release = (venc_release_t)dlsym(lib, "eVEncDrvRelease");
	if (!p_create || !p_init || !p_setparam || !p_encode || !p_deinit ||
	    !p_release) {
		logf("t800-venc: missing HAL symbols: %s", dlerror());
		return 1;
	}

	vfd = open("/dev/Vcodec", O_RDWR | O_CLOEXEC);
	if (vfd < 0) {
		logf("t800-venc: cannot open /dev/Vcodec");
		return 1;
	}

	int created = 0, inited = 0;
	ret = p_create(&handle, 5);
	if (ret != 0 || !handle) {
		logf("t800-venc: eVEncDrvCreate failed (%d)", ret);
		close(vfd);
		return 1;
	}
	created = 1;
	{
		u32 rec[4];

		rec[0] = (u32)w;
		rec[1] = (u32)h;
		rec[2] = (u32)bw;
		rec[3] = (u32)bh;
		ret = p_setparam(handle, 0x14, rec, 0);
		if (ret != 0) {
			logf("t800-venc: record size rejected (%d)", ret);
			goto fail_all;
		}
	}
	ret = p_init(handle);
	if (ret != 0) {
		logf("t800-venc: eVEncDrvInit failed (%d)", ret);
		goto fail_all;
	}
	inited = 1;

	memset(enc, 0, sizeof(enc));
	memset(extra, 0, sizeof(extra));
	t800_put32(extra, 0, (u32)(fps * 2));
	t800_put32(extra, 4, (u32)bitrate);
	t800_put32(extra, 8, (u32)fps << 16);
	t800_put32(enc, 0x00, 3); /* I420 */
	t800_put32(enc, 0x04, (u32)profile);
	t800_put32(enc, 0x08, (u32)level);
	t800_put32(enc, 0x0c, (u32)w);
	t800_put32(enc, 0x10, (u32)h);
	t800_put32(enc, 0x14, (u32)bw);
	t800_put32(enc, 0x18, (u32)bh);
	t800_put32(enc, 0x30, (u32)(t800_size_t)extra);
	ret = p_setparam(handle, 6, enc, 0);
	if (ret != 0) {
		logf("t800-venc: encoder parameters rejected (%d)", ret);
		goto fail_all;
	}

	frame_size = (t800_size_t)bw * bh * 3 / 2 + 4096;
	in_size = (t800_size_t)w * h * 3 / 2;
	inbuf = (u8 *)malloc(in_size);
	if (!inbuf) {
		logf("t800-venc: out of memory");
		goto fail_all;
	}
	if (alloc_dma(vfd, 2 * 1024 * 1024, &bs) < 0 ||
	    alloc_dma(vfd, frame_size, &frm) < 0)
		goto fail_all;
	memset(bs.va, 0, bs.size);
	memset(frm.va, 0, frm.size);

	memset(bs_desc, 0, sizeof(bs_desc));
	t800_put32(bs_desc, 0x00, (u32)(t800_size_t)bs.va);
	t800_put32(bs_desc, 0x08, bs.iova);
	t800_put32(bs_desc, 0x10, (u32)bs.size);
	memset(frm_desc, 0, sizeof(frm_desc));
	t800_put32(frm_desc, 0x00, (u32)(t800_size_t)frm.va);
	t800_put32(frm_desc, 0x08, frm.iova);
	memset(result, 0, sizeof(result));

	ret = p_encode(handle, 1, 0, bs_desc, result);
	hdr_size = t800_get32(bs_desc, 0x28);
	if (ret != 0 || hdr_size == 0 || hdr_size > sizeof(header)) {
		logf("t800-venc: header encode failed ret=%d size=%u", ret,
		     hdr_size);
		goto fail_all;
	}
	memcpy(header, bs.va, hdr_size);

	/* Ready handshake: the shell only starts feeding frames after this. */
	if (write_all(proto_fd, "VEN1", 4) < 0)
		goto fail_all;

	for (;;) {
		int rr = read_frame(0, inbuf, in_size);
		u32 code, size, key, rec;
		u8 lenbuf[4];

		if (rr <= 0)
			break;
		copy_i420((u8 *)frm.va, inbuf, w, h, bw, bh);
		t800_put32(frm_desc, 0x40,
			   (u32)(frame_idx * (1000000 / fps)));
		t800_put32(bs_desc, 0x28, 0);
		memset(result, 0, sizeof(result));
		ret = p_encode(handle, 4, frm_desc, bs_desc, result);
		code = t800_get32(result, 0);
		size = t800_get32(bs_desc, 0x28);
		key = result[0x18];
		if (ret == 0 && (code == 1 || code == 4) && size > 0 &&
		    size <= bs.size) {
			int send_hdr = (key != 0) || frame_idx == 0;

			rec = size + (send_hdr ? hdr_size : 0);
			put_u32le(lenbuf, rec);
			if (write_all(proto_fd, lenbuf, 4) < 0 ||
			    (send_hdr && write_all(proto_fd, header, hdr_size) < 0) ||
			    write_all(proto_fd, bs.va, size) < 0)
				break;
		} else {
			put_u32le(lenbuf, 0);
			if (write_all(proto_fd, lenbuf, 4) < 0)
				break;
			logf("t800-venc: frame %d failed ret=%d code=%u size=%u",
			     frame_idx, ret, code, size);
		}
		frame_idx++;
	}

	if (inited && p_deinit(handle) != 0)
		logf("t800-venc: eVEncDrvDeInit failed");
	if (created && p_release(handle, 5) != 0)
		logf("t800-venc: eVEncDrvRelease failed");
	free_dma(vfd, &frm);
	free_dma(vfd, &bs);
	if (inbuf)
		free(inbuf);
	close(vfd);
	return 0;

fail_all:
	if (inited && p_deinit(handle) != 0)
		logf("t800-venc: eVEncDrvDeInit failed");
	if (created && p_release(handle, 5) != 0)
		logf("t800-venc: eVEncDrvRelease failed");
	free_dma(vfd, &frm);
	free_dma(vfd, &bs);
	if (inbuf)
		free(inbuf);
	close(vfd);
	return 1;
}
