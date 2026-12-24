// SPDX-License-Identifier: GPL-2.0-only
/* ttyC0..C6 service nodes; ttyC0 carries the modem AT channel (UART2). */
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/tty_flip.h>
#include <linux/tty_port.h>

#include "t800_ccci_tty.h"

#define T800_TTY_LINES 7

static struct tty_driver *t800_tty_drv;
static struct tty_port t800_tty_ports[T800_TTY_LINES];
static struct t800_ccci *t800_tty_ccci;

static int t800_tty_activate(struct tty_port *port, struct tty_struct *tty)
{
	return 0;
}

static void t800_tty_shutdown(struct tty_port *port)
{
}

static const struct tty_port_operations t800_tty_port_ops = {
	.activate = t800_tty_activate,
	.shutdown = t800_tty_shutdown,
};

static int t800_tty_install(struct tty_driver *driver, struct tty_struct *tty)
{
	int idx = tty->index;

	if (idx < 0 || idx >= T800_TTY_LINES)
		return -ENODEV;
	tty->driver_data = &t800_tty_ports[idx];
	return tty_port_install(&t800_tty_ports[idx], driver, tty);
}

static int t800_tty_open(struct tty_struct *tty, struct file *filp)
{
	struct tty_port *p = tty->driver_data;

	return tty_port_open(p, tty, filp);
}

static void t800_tty_close(struct tty_struct *tty, struct file *filp)
{
	tty_port_close(tty->driver_data, tty, filp);
}

static ssize_t t800_tty_write(struct tty_struct *tty, const u8 *buf,
			      size_t count)
{
	struct t800_ccci *c = t800_tty_ccci;
	int ret;

	if (!c)
		return -ENODEV;
	if (tty->index != 0)
		return count;
	if (!count)
		return 0;
	if (count > T800_CCCI_MTU)
		return -EMSGSIZE;
	ret = t800_ccci_send_packet(c, T800_Q_AT, T800_CH_UART2_TX, buf,
				    count);
	if (ret < 0)
		return ret;
	return count;
}

static unsigned int t800_tty_write_room(struct tty_struct *tty)
{
	return T800_CCCI_MTU;
}

static unsigned int t800_tty_chars_in_buffer(struct tty_struct *tty)
{
	return 0;
}

static void t800_tty_flush_buffer(struct tty_struct *tty)
{
}

static void t800_tty_set_termios(struct tty_struct *tty,
				 const struct ktermios *old)
{
}

static const struct tty_operations t800_tty_ops = {
	.install = t800_tty_install,
	.open = t800_tty_open,
	.close = t800_tty_close,
	.write = t800_tty_write,
	.write_room = t800_tty_write_room,
	.chars_in_buffer = t800_tty_chars_in_buffer,
	.flush_buffer = t800_tty_flush_buffer,
	.set_termios = t800_tty_set_termios,
};

int t800_ccci_tty_init(struct t800_ccci *c)
{
	int i, rc;

	t800_tty_ccci = c;
	t800_tty_drv = tty_alloc_driver(T800_TTY_LINES,
					TTY_DRIVER_RESET_TERMIOS |
					TTY_DRIVER_REAL_RAW);
	if (IS_ERR(t800_tty_drv))
		return PTR_ERR(t800_tty_drv);
	for (i = 0; i < T800_TTY_LINES; i++) {
		tty_port_init(&t800_tty_ports[i]);
		t800_tty_ports[i].ops = &t800_tty_port_ops;
	}
	t800_tty_drv->driver_name = "t800-ccci-tty";
	t800_tty_drv->name = "ttyC";
	t800_tty_drv->major = 0;
	t800_tty_drv->minor_start = 0;
	t800_tty_drv->type = TTY_DRIVER_TYPE_SERIAL;
	t800_tty_drv->subtype = SERIAL_TYPE_NORMAL;
	t800_tty_drv->init_termios = tty_std_termios;
	/* Raw 8-bit transport like the vendor CCCI tty (no CR/LF mangling). */
	t800_tty_drv->init_termios.c_iflag = 0;
	t800_tty_drv->init_termios.c_oflag = 0;
	t800_tty_drv->init_termios.c_lflag = 0;
	t800_tty_drv->ops = &t800_tty_ops;
	rc = tty_register_driver(t800_tty_drv);
	if (rc) {
		for (i = 0; i < T800_TTY_LINES; i++)
			tty_port_destroy(&t800_tty_ports[i]);
		tty_driver_kref_put(t800_tty_drv);
		t800_tty_drv = NULL;
		t800_tty_ccci = NULL;
	}
	return rc;
}

void t800_ccci_tty_exit(void)
{
	int i;

	if (!t800_tty_drv)
		return;
	tty_unregister_driver(t800_tty_drv);
	for (i = 0; i < T800_TTY_LINES; i++)
		tty_port_destroy(&t800_tty_ports[i]);
	tty_driver_kref_put(t800_tty_drv);
	t800_tty_drv = NULL;
	t800_tty_ccci = NULL;
}

void t800_ccci_tty_rx(struct t800_ccci *c, const u8 *data, size_t len)
{
	struct tty_port *port = &t800_tty_ports[0];
	struct tty_struct *tty;

	if (!len || !t800_tty_drv)
		return;
	tty = tty_port_tty_get(port);
	if (!tty)
		return;
	tty_insert_flip_string(port, data, len);
	tty_flip_buffer_push(port);
	tty_kref_put(tty);
}
