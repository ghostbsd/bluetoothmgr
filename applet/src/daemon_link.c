/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * daemon_link.c - the daemon connection both applets share. PLAN.md M6.
 *
 * common/ipc_client.c owns no event loop, so the fd goes to GLib here.
 */

#include <string.h>

#include <glib.h>
#include <glib-unix.h>

#include "daemon_link.h"
#include "ipc_client.h"
#include "proto.h"

/* How often to retry a daemon that is not running, in seconds. */
#define	RETRY_SECONDS	5

/*
 * common/ipc_client.c only expires a request from inside its dispatch, which
 * runs when the fd is readable. A daemon that accepts the probe and then goes
 * quiet never makes it readable, so the deadline needs a timer of its own.
 */
#define	EXPIRY_SECONDS	(BTMGR_REQUEST_TIMEOUT_SEC + 1)

/* B2.1 makes the daemon greet us, so silence this long means something. */
#define	HANDSHAKE_SECONDS	10

struct daemon_link {
	daemon_link_changed	 changed;
	void			*data;
	daemon_link_event	 event_handler;	/* NULL when none */
	void			*event_data;
	struct btmgr_ipc	*conn;
	guint			 watch;		/* fd source, 0 when none */
	guint			 retry;		/* timer source, 0 when none */
	guint			 expiry;	/* get_state deadline, 0 = none */
	guint			 handshake;	/* hello deadline, 0 when none */
	guint			 renew;		/* A5.4 lease renewal, 0 = none */
	int			 got_state;	/* state since the last get_state */
	int			 asked;		/* get_state already sent */
	int			 probe_failed;	/* act once dispatch has returned */
	char			 failure[128];	/* why, for the tooltip */
	int			 has_adapter;	/* adapter holds a state */
	struct proto_adapter_state adapter;
};

static void	 report(struct daemon_link *link, enum applet_state state,
		     const char *detail);
static void	 disconnect(struct daemon_link *link, const char *why);
static void	 ask_state(struct daemon_link *link);
static int	 send_get_state(struct daemon_link *link);
static void	 on_reply(const struct proto_msg *reply, void *data);
static void	 on_event(const struct proto_msg *event, void *data);
static gboolean	 on_readable(gint fd, GIOCondition cond, gpointer data);
static gboolean	 on_retry(gpointer data);
static gboolean	 on_expiry(gpointer data);
static gboolean	 on_handshake_timeout(gpointer data);
static gboolean	 on_renew(gpointer data);
static void	 connect_daemon(struct daemon_link *link);

static void
report(struct daemon_link *link, enum applet_state state, const char *detail)
{

	link->changed(state, detail, link->data);
}

static void
disconnect(struct daemon_link *link, const char *why)
{

	if (link->watch != 0) {
		g_source_remove(link->watch);
		link->watch = 0;
	}
	if (link->expiry != 0) {
		g_source_remove(link->expiry);
		link->expiry = 0;
	}
	if (link->handshake != 0) {
		g_source_remove(link->handshake);
		link->handshake = 0;
	}
	if (link->renew != 0) {
		g_source_remove(link->renew);
		link->renew = 0;
	}
	if (link->conn != NULL) {
		btmgr_ipc_close(link->conn);
		link->conn = NULL;
	}
	link->asked = 0;
	link->probe_failed = 0;
	link->got_state = 0;
	link->has_adapter = 0;

	report(link, APPLET_ABSENT, why);

	if (link->retry == 0)
		link->retry = g_timeout_add_seconds(RETRY_SECONDS, on_retry, link);
}

/* Sent once the hello lands: B2.1 refuses anything earlier with ENOTCONN. */
static void
ask_state(struct daemon_link *link)
{

	if (link->asked || !btmgr_ipc_is_ready(link->conn))
		return;

	/* The hello arrived, so the handshake deadline has done its job. */
	if (link->handshake != 0) {
		g_source_remove(link->handshake);
		link->handshake = 0;
	}

	if (send_get_state(link) != 0)
		return;

	link->asked = 1;
	if (link->expiry == 0)
		link->expiry = g_timeout_add_seconds(EXPIRY_SECONDS, on_expiry, link);

	/* A5.4: the lease lapses without this, and the events stop. */
	if (link->renew == 0)
		link->renew = g_timeout_add_seconds(BTMGR_RENEW_SEC, on_renew, link);
}

static int
send_get_state(struct daemon_link *link)
{
	struct proto_cmd	 cmd;

	memset(&cmd, 0, sizeof(cmd));
	(void)strlcpy(cmd.name, "get_state", sizeof(cmd.name));

	return (btmgr_ipc_request(link->conn, &cmd, on_reply, link));
}

static gboolean
on_renew(gpointer data)
{
	struct daemon_link	*link = data;

	if (link->conn == NULL || !btmgr_ipc_is_ready(link->conn)) {
		link->renew = 0;
		return (G_SOURCE_REMOVE);
	}

	/* Every get_state earns a state event, so silence means a wedged daemon. */
	if (send_get_state(link) == 0) {
		link->got_state = 0;
		if (link->expiry == 0)
			link->expiry = g_timeout_add_seconds(EXPIRY_SECONDS,
			    on_expiry, link);
	}

	return (G_SOURCE_CONTINUE);
}

/*
 * Cannot close the connection here: ipc_client.h forbids it from a callback,
 * because the dispatch loop is still walking this connection. The caller
 * disconnects once it has returned, which puts the retry back on one path.
 */
static void
on_reply(const struct proto_msg *reply, void *data)
{
	struct daemon_link	*link = data;
	const char		*why;

	if (reply->succeeded)
		return;

	/* A5.3. Worth saying out loud: the icon alone cannot show it. */
	why = reply->error_detail[0] != '\0' ? reply->error_detail :
	    reply->error_code;

	(void)g_strlcpy(link->failure, why, sizeof(link->failure));
	link->probe_failed = 1;

	report(link, APPLET_ABSENT, link->failure);
}

static void
on_event(const struct proto_msg *event, void *data)
{
	struct daemon_link	*link = data;
	enum applet_state	 state;

	if (!event->has_state) {
		if (link->event_handler != NULL)
			link->event_handler(event, link->event_data);
		return;
	}

	link->got_state = 1;
	link->adapter = event->state;
	link->has_adapter = 1;
	if (link->expiry != 0) {
		g_source_remove(link->expiry);
		link->expiry = 0;
	}

	if (!event->state.adapter_present)
		state = APPLET_ABSENT;
	else if (!event->state.powered)
		state = APPLET_OFF;
	else if (event->state.connection_count > 0)
		state = APPLET_CONNECTED;
	else
		state = APPLET_ON;

	report(link, state, state == APPLET_ABSENT ?
	    "No Bluetooth adapter" : "Bluetooth");
}

static gboolean
on_readable(gint fd, GIOCondition cond, gpointer data)
{
	struct daemon_link	*link = data;

	(void)fd;

	/* Dispatch first, so a reply that arrived just before a close is read. */
	if (btmgr_ipc_dispatch(link->conn, on_event, link) < 0 ||
	    (cond & (G_IO_HUP | G_IO_ERR)) != 0) {
		link->watch = 0;		/* returning REMOVE frees it */
		disconnect(link, link->probe_failed ? link->failure :
		    "Lost the BluetoothMgr daemon");
		return (G_SOURCE_REMOVE);
	}

	/*
	 * A refusal is not permanent: it reflects whether our session was
	 * recognised at the moment we asked. Reconnecting re-probes it.
	 */
	if (link->probe_failed) {
		link->watch = 0;
		disconnect(link, link->failure);
		return (G_SOURCE_REMOVE);
	}

	ask_state(link);

	return (G_SOURCE_CONTINUE);
}

static gboolean
on_retry(gpointer data)
{
	struct daemon_link	*link = data;

	link->retry = 0;
	connect_daemon(link);

	return (G_SOURCE_REMOVE);
}

static gboolean
on_expiry(gpointer data)
{
	struct daemon_link	*link = data;

	/* Cleared first: disconnect() must not remove a source mid-callback. */
	link->expiry = 0;

	(void)btmgr_ipc_expire_requests(link->conn);

	/*
	 * Unconditional, because every way of getting here means no state
	 * arrived: a lost reply, a reply with no state behind it, or a clock
	 * change that left the request short of its deadline.
	 */
	if (!link->got_state)
		disconnect(link, link->failure[0] != '\0' ? link->failure :
		    "BluetoothMgr sent no state");

	return (G_SOURCE_REMOVE);
}

static gboolean
on_handshake_timeout(gpointer data)
{
	struct daemon_link	*link = data;

	link->handshake = 0;

	if (!btmgr_ipc_is_ready(link->conn))
		disconnect(link, "BluetoothMgr accepted us but never answered");

	return (G_SOURCE_REMOVE);
}

static void
connect_daemon(struct daemon_link *link)
{

	link->conn = btmgr_ipc_open(NULL);
	if (link->conn == NULL) {
		disconnect(link, "BluetoothMgr is not running");
		return;
	}

	/* poll reports HUP and ERR whether or not they were asked for. */
	link->watch = g_unix_fd_add(btmgr_ipc_fd(link->conn), G_IO_IN,
	    on_readable, link);

	/* Silence after accept never makes the fd readable, so the greeting
	 * needs a deadline of its own. */
	link->handshake = g_timeout_add_seconds(HANDSHAKE_SECONDS,
	    on_handshake_timeout, link);
}

struct daemon_link *
daemon_link_new(daemon_link_changed changed, void *data)
{
	struct daemon_link	*link;

	link = g_new0(struct daemon_link, 1);
	link->changed = changed;
	link->data = data;

	report(link, APPLET_ABSENT, "Connecting to BluetoothMgr");
	connect_daemon(link);

	return (link);
}

void
daemon_link_set_event_handler(struct daemon_link *link,
    daemon_link_event handler, void *data)
{

	link->event_handler = handler;
	link->event_data = data;
}

void
daemon_link_free(struct daemon_link *link)
{

	if (link->retry != 0)
		g_source_remove(link->retry);
	if (link->watch != 0)
		g_source_remove(link->watch);
	if (link->expiry != 0)
		g_source_remove(link->expiry);
	if (link->handshake != 0)
		g_source_remove(link->handshake);
	if (link->renew != 0)
		g_source_remove(link->renew);
	if (link->conn != NULL)
		btmgr_ipc_close(link->conn);

	g_free(link);
}

const struct proto_adapter_state *
daemon_link_adapter(const struct daemon_link *link)
{

	return (link->has_adapter ? &link->adapter : NULL);
}

int
daemon_link_request(struct daemon_link *link, struct proto_cmd *cmd,
    btmgr_reply_fn on_reply, void *data)
{

	if (link->conn == NULL || !btmgr_ipc_is_ready(link->conn))
		return (-1);

	return (btmgr_ipc_request(link->conn, cmd, on_reply, data));
}
