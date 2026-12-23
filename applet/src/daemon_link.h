/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * daemon_link.h - the daemon connection the panel applet and the status icon
 * share: connect, handshake, get_state, the A5.4 lease and reconnect, on the
 * GLib main loop.
 */

#ifndef BTMGR_DAEMON_LINK_H_
#define	BTMGR_DAEMON_LINK_H_

#include "ipc_client.h"
#include "proto.h"

enum applet_state {
	APPLET_ABSENT = 0,	/* no adapter, or no daemon */
	APPLET_OFF,		/* adapter present, stack down */
	APPLET_ON,		/* stack up, nothing connected */
	APPLET_CONNECTED
};

/* detail is the tooltip text, valid only during the call. */
typedef void	(*daemon_link_changed)(enum applet_state state,
		    const char *detail, void *data);

/* Every event but state, such as device_found; valid only during the call. */
typedef void	(*daemon_link_event)(const struct proto_msg *event,
		    void *data);

struct daemon_link;

/* Calls changed once before returning, then on every change. */
struct daemon_link	*daemon_link_new(daemon_link_changed changed,
			    void *data);
void			 daemon_link_free(struct daemon_link *link);
void			 daemon_link_set_event_handler(
			    struct daemon_link *link,
			    daemon_link_event handler, void *data);

/* The last state event, or NULL while there is none. */
const struct proto_adapter_state *daemon_link_adapter(
			    const struct daemon_link *link);

/* -1 when the daemon is not ready, or ipc_client refused the request. */
int			 daemon_link_request(struct daemon_link *link,
			    struct proto_cmd *cmd, btmgr_reply_fn on_reply,
			    void *data);

#endif /* !BTMGR_DAEMON_LINK_H_ */
