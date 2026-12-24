/*
 * Minimal bionic property + Android log shim for vendor modem daemons.
 * Built freestanding for ARMv7 and loaded via LD_PRELOAD into ccci_mdinit.
 * No vendor blobs or Android property service are required.
 */
typedef unsigned int u32;
typedef __builtin_va_list va_list;

#define PROP_VALUE_MAX 128

struct prop_ent {
	const char *name;
	char value[PROP_VALUE_MAX];
};

static struct prop_ent g_props[] = {
	{ "vendor.service.nvram_init", "Ready" },
	{ "ro.vendor.mtk_md1_support", "10" },
	{ "ro.vendor.mtk_md3_support", "0" },
	{ "ro.vendor.mtk_eccci_c2k", "1" },
	{ "ro.vendor.mtk_md_sbp_custom_value", "" },
	{ "persist.vendor.mtk_usp_md_sbp_code", "938" },
	{ "persist.vendor.operator.subid", "" },
	{ "persist.vendor.ccci.md1.dbg_dump", "0" },
	{ "persist.vendor.md.fsd.debug", "0" },
	{ "persist.vendor.md.fsd.log", "0" },
	{ "persist.vendor.md.fsd.dis", "0" },
	{ "ro.property_service.version", "2" },
	{ "ro.vendor.mtk_lte_support", "1" },
	{ "ro.vendor.mtk_protocol1_rat_config", "Lf/Lt/W/T/G" },
	{ "ro.vendor.mtk_ps1_rat", "Lf/Lt/W/T/G" },
	{ "ro.vendor.mtk_c2k_lte_mode", "0" },
	{ "init.svc.vendor.ccci_fsd", "running" },
	{ "init.svc.vendor.ccci_rpcd", "stopped" },
	{ "init.svc.vendor.gsm0710muxd", "running" },
	{ "init.svc.vendor.ril-daemon-mtk", "running" },
	{ "init.svc.emdlogger1", "running" },
	{ "init.svc.vendor.mdlogger", "stopped" },
	{ "init.svc.vendor.ril-proxy", "stopped" },
	{ "vendor.mtk.md1.status", "init" },
	{ "ro.hardware", "mt8788" },
	{ "ro.boot.hardware", "mt8788" },
	{ "ro.product.device", "t800" },
};
#define PROP_COUNT (sizeof(g_props) / sizeof(g_props[0]))

static int s_eq(const char *a, const char *b)
{
	while (*a && *a == *b) { a++; b++; }
	return *a == *b;
}

static u32 s_len(const char *s)
{
	u32 n = 0;

	if (!s)
		return 0;
	while (s[n])
		n++;
	return n;
}

static void s_cpy_n(char *d, const char *s, u32 cap)
{
	u32 i = 0;

	if (!cap)
		return;
	if (!s)
		s = "";
	while (i + 1 < cap && s[i]) {
		d[i] = s[i];
		i++;
	}
	d[i] = 0;
}

static int sys_write(int fd, const char *buf, unsigned int len)
{
	register int r0 __asm__("r0") = fd;
	register const char *r1 __asm__("r1") = buf;
	register unsigned int r2 __asm__("r2") = len;
	register int r7 __asm__("r7") = 4; /* __NR_write */

	__asm__ volatile("svc 0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7)
			 : "memory");
	return r0;
}

static char *put_s(char *o, char *end, const char *s)
{
	if (!s)
		s = "(null)";
	while (*s && o < end)
		*o++ = *s++;
	return o;
}

static char *put_u(char *o, char *end, u32 v, int base)
{
	char tmp[16];
	int n = 0;

	if (!v)
		tmp[n++] = '0';
	while (v && n < 16) {
		u32 d = v % base;

		tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		v /= base;
	}
	while (n > 0 && o < end)
		*o++ = tmp[--n];
	return o;
}

static int fmt_args(char *out, int cap, const char *fmt, va_list ap)
{
	char *o = out, *end = out + cap - 1;

	while (*fmt && o < end) {
		if (*fmt != '%') {
			*o++ = *fmt++;
			continue;
		}
		fmt++;
		if (*fmt == '%') {
			*o++ = *fmt++;
			continue;
		}
		if (*fmt == 's') {
			o = put_s(o, end, __builtin_va_arg(ap, const char *));
			fmt++;
			continue;
		}
		if (*fmt == 'c') {
			*o++ = (char)__builtin_va_arg(ap, int);
			fmt++;
			continue;
		}
		if (*fmt == 'd' || *fmt == 'i') {
			int v = __builtin_va_arg(ap, int);

			if (v < 0) {
				*o++ = '-';
				v = -v;
			}
			o = put_u(o, end, (u32)v, 10);
			fmt++;
			continue;
		}
		if (*fmt == 'u') {
			o = put_u(o, end, __builtin_va_arg(ap, unsigned int),
				  10);
			fmt++;
			continue;
		}
		if (*fmt == 'x' || *fmt == 'X') {
			o = put_u(o, end, __builtin_va_arg(ap, unsigned int),
				  16);
			fmt++;
			continue;
		}
		if (*fmt == 'p') {
			*o++ = '0';
			*o++ = 'x';
			o = put_u(o, end, __builtin_va_arg(ap, unsigned int), 16);
			fmt++;
			continue;
		}
		*o++ = '%';
		*o++ = *fmt++;
	}
	*o = 0;
	return (int)(o - out);
}

static void shim_log(const char *tag, const char *fmt, va_list ap)
{
	char buf[512], *p = buf, *end = buf + sizeof(buf) - 2;
	int n;

	p = put_s(p, end, "[shim]");
	if (tag) {
		p = put_s(p, end, " ");
		p = put_s(p, end, tag);
		p = put_s(p, end, ": ");
	}
	n = fmt_args(p, (int)(end - p), fmt, ap);
	p += n;
	if (p < buf + sizeof(buf) - 1)
		*p++ = '\n';
	sys_write(2, buf, (unsigned int)(p - buf));
}

int __android_log_print(int prio, const char *tag, const char *fmt, ...)
{
	va_list ap;

	(void)prio;
	__builtin_va_start(ap, fmt);
	shim_log(tag, fmt, ap);
	__builtin_va_end(ap);
	return 0;
}

int __android_log_buf_print(int buf, int prio, const char *tag,
			    const char *fmt, ...)
{
	va_list ap;

	(void)buf;
	(void)prio;
	__builtin_va_start(ap, fmt);
	shim_log(tag, fmt, ap);
	__builtin_va_end(ap);
	return 0;
}

int __android_log_write(int prio, const char *tag, const char *text)
{
	char buf[512], *p = buf, *end = buf + sizeof(buf) - 1;

	(void)prio;
	p = put_s(p, end, "[shim] ");
	p = put_s(p, end, tag ? tag : "");
	p = put_s(p, end, ": ");
	p = put_s(p, end, text ? text : "");
	*p++ = '\n';
	sys_write(2, buf, (unsigned int)(p - buf));
	return 0;
}

int __android_log_vprint(int prio, const char *tag, const char *fmt,
			 va_list ap)
{
	(void)prio;
	shim_log(tag, fmt, ap);
	return 0;
}

static void log_simple(const char *prefix, const char *name, const char *value)
{
	char buf[256], *p = buf, *end = buf + sizeof(buf) - 1;

	p = put_s(p, end, "[shim] ");
	p = put_s(p, end, prefix);
	p = put_s(p, end, name ? name : "");
	p = put_s(p, end, " = ");
	p = put_s(p, end, value ? value : "");
	*p++ = '\n';
	sys_write(2, buf, (unsigned int)(p - buf));
}

int __system_property_get(const char *name, char *value)
{
	u32 i;

	for (i = 0; i < PROP_COUNT; i++) {
		if (s_eq(name, g_props[i].name)) {
			s_cpy_n(value, g_props[i].value, PROP_VALUE_MAX);
			log_simple("prop ", name, value);
			return (int)s_len(value);
		}
	}
	if (value)
		value[0] = 0;
	log_simple("prop ", name, "");
	return 0;
}

const void *__system_property_find(const char *name)
{
	u32 i;

	for (i = 0; i < PROP_COUNT; i++)
		if (s_eq(name, g_props[i].name))
			return (const void *)&g_props[i];
	return (const void *)0;
}

int __system_property_read(const void *pi, char *name, char *value)
{
	const struct prop_ent *p = (const struct prop_ent *)pi;

	if (!p)
		return 0;
	if (name)
		s_cpy_n(name, p->name, 92);
	if (value)
		s_cpy_n(value, p->value, PROP_VALUE_MAX);
	return (int)s_len(p->value);
}

void __system_property_read_callback(const void *pi,
	void (*cb)(void *, const char *, const char *, u32), void *cookie)
{
	const struct prop_ent *p = (const struct prop_ent *)pi;

	if (p && cb)
		cb(cookie, p->name, p->value, 1);
}

void __system_property_foreach(void (*propfn)(const void *, void *),
			       void *cookie)
{
	u32 i;

	if (!propfn)
		return;
	for (i = 0; i < PROP_COUNT; i++)
		propfn((const void *)&g_props[i], cookie);
}

int __system_property_set(const char *name, const char *value)
{
	u32 i;

	log_simple("setprop ", name, value ? value : "");
	for (i = 0; i < PROP_COUNT; i++) {
		if (s_eq(name, g_props[i].name)) {
			s_cpy_n(g_props[i].value, value, PROP_VALUE_MAX);
			return 0;
		}
	}
	return 0;
}

int __system_property_set_filename(const char *name)
{
	(void)name;
	return 0;
}

int __system_properties_init(void)
{
	return 0;
}

int property_get(const char *name, char *value, const char *def)
{
	u32 i;

	for (i = 0; i < PROP_COUNT; i++) {
		if (s_eq(name, g_props[i].name)) {
			s_cpy_n(value, g_props[i].value, PROP_VALUE_MAX);
			log_simple("prop ", name, value);
			return (int)s_len(value);
		}
	}
	if (def) {
		s_cpy_n(value, def, PROP_VALUE_MAX);
		return (int)s_len(value);
	}
	if (value)
		value[0] = 0;
	log_simple("prop ", name, "");
	return 0;
}

int property_set(const char *name, const char *value)
{
	return __system_property_set(name, value);
}
