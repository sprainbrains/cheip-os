// SPDX-License-Identifier: GPL-2.0-only
#include <stdint.h>
#include <string.h>

#include "modemd.h"

#define MODEMD_RIL_SETUP_DATA_CALL	27
#define MODEMD_RIL_DEACTIVATE_DATA_CALL	41

int modemd_ril_request(struct modemd *m, uint32_t request,
		       const void *payload, size_t payload_len,
		       void *reply, size_t *reply_len)
{
	(void)reply_len;
	if (!m)
		return -1;
	if (request == MODEMD_RIL_SETUP_DATA_CALL) {
		const char *apn = payload ? (const char *)payload : "internet";

		if (payload_len && ((const char *)payload)[payload_len - 1] != 0) {
			/* malformed payload */
		}
		return modemd_data_up(m, apn, NULL, NULL) < 0 ? -1 : 0;
	}
	if (request == MODEMD_RIL_DEACTIVATE_DATA_CALL) {
		(void)reply;
		return modemd_data_down(m);
	}
	return -1;
}
