/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef T800_CCCI_CCIF_H
#define T800_CCCI_CCIF_H

#include "t800_ccci.h"

int t800_ccci_ccif_init(struct t800_ccci *c);
int t800_ccci_ccif_irq_start(struct t800_ccci *c);
void t800_ccci_ccif_remove(struct t800_ccci *c);
int t800_ccci_ccif_send(struct t800_ccci *c, u8 ch, const void *buf, size_t len);
int t800_ccci_ccif_recv(struct t800_ccci *c, u8 ch, void *buf, size_t len);

#endif /* T800_CCCI_CCIF_H */
