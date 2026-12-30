#ifndef _OSAL_TYPEDEF_H_
#define _OSAL_TYPEDEF_H_
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/string.h>
typedef signed char INT8;
typedef void VOID, *PVOID, **PPVOID;
typedef char *PINT8, **PPINT8;
typedef short INT16, *PINT16, **PPINT16;
typedef int INT32, *PINT32, **PPINT32;
typedef long LONG, *PLONG, **PPLONG;
typedef long long INT64, *PINT64, **PPINT64;
typedef unsigned char UINT8, *PUINT8, **PPUINT8;
typedef unsigned short UINT16, *PUINT16, **PPUINT16;
typedef unsigned int UINT32, *PUINT32, **PPUINT32;
typedef unsigned long ULONG, *PULONG, **PPULONG;
typedef unsigned long long UINT64, *PUINT64, **PPUINT64;
typedef size_t SIZE_T;
typedef int MTK_WCN_BOOL;
#define MTK_WCN_BOOL_FALSE ((MTK_WCN_BOOL)0)
#define MTK_WCN_BOOL_TRUE ((MTK_WCN_BOOL)1)
#endif
