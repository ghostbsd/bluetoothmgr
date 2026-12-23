/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * device_text.h - how the menu and the settings window name a device and
 * pick its icon. PLAN.md M6 and M7.
 */

#ifndef BTMGR_DEVICE_TEXT_H_
#define	BTMGR_DEVICE_TEXT_H_

#include <stddef.h>

#include "proto.h"

#define	TEXT_CONNECTING		"Connecting…"
#define	TEXT_DISCONNECTING	"Disconnecting…"
#define	TEXT_CONNECTED		"Connected"
#define	TEXT_PAIRED		"Paired"

/* The friendly name, then the hosts alias, then the address. */
void		 device_label(const struct proto_device *device, char *out,
		    size_t out_size);

/* The icon name for the B5.3 type, "bluetooth" for any other. */
const char	*device_icon(const struct proto_device *device);

int		 device_connected(const struct proto_adapter_state *adapter,
		    const bdaddr_t *address);

/* E1.3, until M3c sends can_connect (B5.11). */
int		 device_can_connect(const struct proto_device *device);

/* Short words for a B6.1 code, shown in a device's row. */
const char	*device_error_text(const char *code);

/* What to do, or the daemon's detail, or the code. */
const char	*device_error_tooltip(const char *code, const char *detail);

#endif /* !BTMGR_DEVICE_TEXT_H_ */
