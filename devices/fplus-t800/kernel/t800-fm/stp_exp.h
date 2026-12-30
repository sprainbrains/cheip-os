#ifndef _STP_EXP_H_
#define _STP_EXP_H_
#include "osal_typedef.h"
#define FM_TASK_INDX 1
typedef VOID (*MTK_WCN_STP_EVENT_CB)(VOID);
extern INT32 mtk_wcn_stp_receive_data(UINT8 *buffer, UINT32 length, UINT8 type);
extern INT32 mtk_wcn_stp_send_data(const UINT8 *buffer, const UINT32 length, const UINT8 type);
extern INT32 mtk_wcn_stp_register_event_cb(INT32 type, MTK_WCN_STP_EVENT_CB func);
#endif
