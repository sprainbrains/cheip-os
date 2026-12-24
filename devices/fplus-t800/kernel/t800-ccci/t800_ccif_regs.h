/* SPDX-License-Identifier: GPL-2.0-only */
/* CCIF register map from MT6771 vendor source ccif_hif_platform.h. */
#ifndef T800_CCIF_REGS_H
#define T800_CCIF_REGS_H
#define T800_CCIF_REG_CON	0x00
#define T800_CCIF_REG_BUSY	0x04
#define T800_CCIF_REG_START	0x08
#define T800_CCIF_REG_TCHNUM	0x0c
#define T800_CCIF_REG_RCHNUM	0x10
#define T800_CCIF_REG_ACK	0x14
#define T800_CCIF_REG_CHDATA	0x100
#define T800_CCIF_CH_NUM	24
#define T800_CCIF_H2D_RINGQ0	0
#define T800_CCIF_H2D_SRAM	15
#define T800_CCIF_AP_MD_CCB_WAKEUP	7
#endif
