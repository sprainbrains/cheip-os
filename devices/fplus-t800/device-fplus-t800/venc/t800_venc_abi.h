/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * 32-bit ABI shared by the T800 hardware H.264 encoder helper and the
 * vendor MT6771 VENC HAL shim.  The structures mirror what the stock
 * libvcodec_utility.so expects on 32-bit bionic ARM.
 */
#ifndef T800_VENC_ABI_H
#define T800_VENC_ABI_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef signed int s32;
typedef unsigned long t800_size_t;
typedef long long t800_off64_t;
typedef __builtin_va_list t800_va_list;

#define VCODEC_LOCKHW                 0x40044d0dUL
#define VCODEC_WAITISR                0x40044d0bUL
#define VCODEC_UNLOCKHW               0x40044d33UL
#define VCODEC_INC_ENC_EMI_USER       0x40044d15UL
#define VCODEC_DEC_ENC_EMI_USER       0x40044d16UL
#define VCODEC_INC_DEC_EMI_USER       0x40044d17UL
#define VCODEC_DEC_DEC_EMI_USER       0x40044d18UL
#define VCODEC_INITHWLOCK             0x40044d20UL
#define VCODEC_DEINITHWLOCK           0x40044d21UL
#define VCODEC_ALLOC_NON_CACHE_BUFFER 0x40044d22UL
#define VCODEC_FREE_NON_CACHE_BUFFER  0x40044d23UL
#define VCODEC_SET_THREAD_ID          0x40044d24UL
#define VCODEC_INC_PWR_USER           0x40044d27UL
#define VCODEC_DEC_PWR_USER           0x40044d28UL
#define VCODEC_SET_FRAME_INFO         0x40044d37UL

struct t800_val_memory32 {
	u32 u4MemSign;
	u32 eMemType;
	u64 u4MemSize;
	u64 pvMemVa;
	u64 pvMemPa;
	u32 eAlignment;
	u32 pad0;
	u64 pvAlignMemVa;
	u64 pvAlignMemPa;
	u32 eMemCodec;
	u32 i4IonShareFd;
	u64 pIonBufhandle;
	u64 pvReserved;
	u64 u4ReservedSize;
	u32 i4IonDevFd;
	u32 pad1;
} __attribute__((aligned(8)));

_Static_assert(sizeof(struct t800_val_memory32) == 0x60, "VAL_MEMORY_T size");
_Static_assert(__builtin_offsetof(struct t800_val_memory32, pvMemPa) == 0x18,
	       "VAL_MEMORY_T pvMemPa");

static inline void t800_put32(void *base, u32 off, u32 v)
{
	*(volatile u32 *)((u8 *)base + off) = v;
}

static inline u32 t800_get32(const void *base, u32 off)
{
	return *(const volatile u32 *)((const u8 *)base + off);
}

#endif
