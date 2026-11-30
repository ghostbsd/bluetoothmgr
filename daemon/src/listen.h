/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * listen.h - passive HCI event listener.
 *
 * A raw HCI socket that only ever reads. SPEC.md C2: the kernel broadcasts
 * every event to every raw socket whose bind address and filter match, so we
 * can watch exactly what hcsecd watches without disturbing it.
 *
 * It must never reply. hcsecd owns the pairing replies in v1, and two agents
 * answering one PIN_Code_Request means the second gets Command_Disallowed.
 */

#ifndef BTMGRD_LISTEN_H_
#define	BTMGRD_LISTEN_H_

#include "btmgr.h"

/*
 * Open a listening socket on the given netgraph node, for example "ubt0hci".
 * Returns a file descriptor, or -1 with errno set.
 */
int	listen_open(const char *node);

/*
 * What a completion event told us. The daemon uses these to answer requests
 * parked in the in-flight table.
 */
enum listen_event {
	LISTEN_CONNECTION_COMPLETE = 1,
	LISTEN_DISCONNECTION_COMPLETE,
	LISTEN_AUTHENTICATION_COMPLETE,
	LISTEN_LINK_KEY,
	LISTEN_INQUIRY_RESULT,
	LISTEN_INQUIRY_COMPLETE,
	LISTEN_REMOTE_NAME,
	LISTEN_COMMAND_STATUS,
	LISTEN_COMMAND_COMPLETE
};

/*
 * Note what is missing: Link_Key_Notification carries the 16 byte link key
 * itself, and this struct deliberately does not. The daemon has no use for
 * the value. Only the fact that a key was learned, and for which device,
 * reaches the caller.
 */
struct listen_report {
	enum listen_event	kind;
	uint8_t			status;		/* 0 = success */
	bdaddr_t		address;
	uint16_t		handle;
	uint16_t		opcode;
	uint8_t			device_class[NG_HCI_CLASS_SIZE];
	uint8_t			page_scan_rep_mode;	/* inquiry results */
	uint8_t			page_scan_mode;
	uint16_t		clock_offset;
	uint8_t			scan_enable;
	char			name[NG_HCI_UNIT_NAME_SIZE + 1];
};

/*
 * Drain whatever has arrived and interpret it.
 *
 * Completion events are passed to cb as they are parsed, so the caller can
 * match them against pending requests. cb may be NULL.
 *
 * Returns 1 if something happened that could have changed the world, so the
 * caller should rebuild its snapshot. Returns 0 if nothing relevant arrived,
 * and -1 if the socket died and should be closed and reopened.
 */
int	listen_drain(int fd,
	    void (*cb)(const struct listen_report *, void *), void *arg);

void	listen_close(int fd);

#endif /* !BTMGRD_LISTEN_H_ */
