/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * inflight.h - operations whose reply arrives later.
 *
 * Create_Connection returns Command_Status immediately and Connection_Complete
 * seconds afterwards. The daemon cannot block waiting for that, so a request
 * is parked here and answered when the passive listener sees the completion.
 *
 * Correlation is by remote address. Connection_Complete carries the bdaddr
 * even when status is non-zero, which is what makes this work for failures as
 * well as successes.
 *
 * Entries also carry a deadline. If a completion never arrives, the tick
 * expires the entry and the client gets a timeout rather than waiting forever.
 */

#ifndef BTMGRD_INFLIGHT_H_
#define	BTMGRD_INFLIGHT_H_

#include <time.h>

#include "btmgr.h"

/*
 * Small on purpose. A user cannot meaningfully have more than a couple of
 * connection attempts running at once, and a bounded table means a client
 * cannot make the daemon allocate by spamming requests.
 */
#define	INFLIGHT_MAX		8

/*
 * Longer than the controller's page timeout, so the controller gets to report
 * its own failure before we give up on it.
 *
 * The default page timeout is 5.12 seconds: 0x2000 baseband slots at 0.625ms.
 * Measured against a CSR8510 A10, a connect to an absent address came back
 * with status 0x04 (Page timeout) at 5.14s, so the margin here is about 4x
 * rather than the 2x an earlier comment assumed from reading the source.
 *
 * That margin is the point. Because the controller does answer for an absent
 * device, this deadline is not the ordinary failure path at all: it only
 * fires when no completion arrives whatsoever, such as a controller reset or
 * the dongle being unplugged mid-page. Verified at 19.57s by resetting the
 * controller a second after a connect.
 */
#define	INFLIGHT_TIMEOUT_SEC	20

struct client;

enum inflight_kind {
	INFLIGHT_CONNECT = 1,
	INFLIGHT_DISCONNECT,
	INFLIGHT_AUDIO		/* a connect waiting for its virtual_oss device, D1.6 */
};

struct inflight {
	int			 used;
	enum inflight_kind	 kind;
	int			 id;		/* the client's request id */
	struct client		*client;	/* who asked. May die first */
	bdaddr_t		 address;	/* correlation key */
	uint16_t		 handle;	/* for disconnect */
	time_t			 deadline;
};

struct inflight_table {
	struct inflight	e[INFLIGHT_MAX];
};

/*
 * Park a request. Returns 0 on success, -1 if the table is full, which the
 * caller should report as "busy" per SPEC.md B6.
 */
int	inflight_add(struct inflight_table *t, enum inflight_kind kind,
	    int id, struct client *c, const bdaddr_t *address, uint16_t handle,
	    time_t now);

/*
 * Find and remove the entry matching this address and kind.
 * Returns a pointer to a detached copy, or NULL if nothing matched.
 * The pointer is valid until the next call.
 */
struct inflight *inflight_take(struct inflight_table *t,
	    enum inflight_kind kind, const bdaddr_t *address);

/* 1 when an entry matches this address and kind, without removing it. */
int	inflight_has(const struct inflight_table *t, enum inflight_kind kind,
	    const bdaddr_t *address);

/* 1 when any entry is of this kind. */
int	inflight_has_kind(const struct inflight_table *t, enum inflight_kind kind);

/* Same as inflight_take, by connection handle, for disconnect completions. */
struct inflight *inflight_take_handle(struct inflight_table *t,
	    enum inflight_kind kind, uint16_t handle);

/*
 * Expire anything past its deadline. Calls cb once per expired entry.
 * Called from the reconcile tick, so no extra timer is needed.
 */
void	inflight_expire(struct inflight_table *t, time_t now,
	    void (*cb)(const struct inflight *, void *), void *arg);

/*
 * Forget every entry belonging to a client that is going away, so a
 * completion arriving later does not write to freed memory.
 */
void	inflight_drop_client(struct inflight_table *t, const struct client *c);

/* The earliest deadline in the table, or 0 when it is empty. */
time_t	inflight_next_deadline(const struct inflight_table *t);

#endif /* !BTMGRD_INFLIGHT_H_ */
