/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef T800_CCCI_TTY_H
#define T800_CCCI_TTY_H
#include "t800_ccci.h"
int t800_ccci_tty_init(struct t800_ccci *c);
void t800_ccci_tty_exit(void);
void t800_ccci_tty_rx(struct t800_ccci *c, const u8 *data, size_t len);
#endif
