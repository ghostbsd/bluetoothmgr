/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * btmgr.h - BluetoothMgr HCI layer.
 *
 * This is the read-only half of the project. Everything declared here works
 * as an ordinary user: enumeration, adapter state, the connection list and
 * inquiry are all on the kernel's unprivileged allowlist. See SPEC.md C1.
 *
 * Conventions used throughout, fixed here and followed by every later module:
 *
 *   1. The caller provides the array. Functions that return a list take
 *      (T *out, int *n), where *n is the capacity going in and the number
 *      of entries filled coming out. Nothing below allocates on the caller's
 *      behalf, so there is nothing for the caller to free.
 *
 *   2. Return 0 on success, -1 on failure with errno set. Same convention as
 *      libbluetooth, so the two compose without a translation layer.
 *
 *   3. The structs here mirror SPEC.md B5 rather than libbluetooth's, so the
 *      wire protocol is not hostage to a kernel header.
 */

#ifndef BTMGR_H_
#define	BTMGR_H_

#include <sys/types.h>

#include <stdint.h>

/*
 * bluetooth.h emits a #warning unless this is defined first. It is the header
 * author's way of asking you to acknowledge that sockaddr_l2cap grew a field.
 * libbluetooth's own sources do exactly this.
 */
#define	L2CAP_SOCKET_CHECKED
#include <bluetooth.h>				/* IWYU pragma: export */

/*
 * The HCI types and opcodes. bluetooth.h pulls this in anyway, but the structs
 * below use NG_HCI_CLASS_SIZE and NG_HCI_UNIT_NAME_SIZE, so the dependency is
 * ours and is named here rather than inherited by luck.
 *
 * Both are exported: btmgr.h is the single entry point for this layer, so a
 * caller including it is entitled to the HCI vocabulary it is built from.
 */
#include <netgraph/bluetooth/include/ng_hci.h>	/* IWYU pragma: export */

/*
 * Not standalone: it wants u_char, bitstr_t and the ng_hci types in scope
 * already, which is why it goes here and not in the files that use it.
 */
#include <netgraph/bluetooth/include/ng_btsocket.h>	/* IWYU pragma: export */

/*
 * Array bounds. These are the sizes a caller must allocate.
 *
 * BTMGR_MAX_CONNS is deliberately not NG_HCI_MAX_CON_NUM, which is 3276 and
 * would be 64KB of stack. A BR/EDR adapter addresses at most 7 active ACL
 * links (the LT_ADDR field is 3 bits), so 32 cannot be reached in practice.
 * The kernel clamps its copyout to whatever capacity we pass, so a smaller
 * value is safe rather than an overflow.
 */
#define	BTMGR_MAX_ADAPTERS	HCI_DEVMAX		/* 32 */
#define	BTMGR_MAX_CONNS		32
#define	BTMGR_MAX_SCAN		64
#define	BTMGR_MAX_DEVICES	64

#define	BTMGR_NAME_SIZE		(NG_HCI_UNIT_NAME_SIZE + 1)	/* 249 */
#define	BTMGR_ADDRESS_STRSIZE	18	/* "00:11:22:33:44:55" + NUL */

/*
 * Device type, derived from the class of device. SPEC.md B5.3.
 * Provisional vocabulary; expect it to grow.
 */
enum btmgr_type {
	BTMGR_TYPE_UNKNOWN = 0,
	BTMGR_TYPE_COMPUTER,
	BTMGR_TYPE_PHONE,
	BTMGR_TYPE_HEADSET,
	BTMGR_TYPE_HEADPHONES,
	BTMGR_TYPE_SPEAKER,
	BTMGR_TYPE_AV,
	BTMGR_TYPE_KEYBOARD,
	BTMGR_TYPE_MOUSE
};

/* A local HCI adapter. */
struct btmgr_adapter {
	char		node[HCI_DEVNAME_SIZE];	/* netgraph name, "ubt0hci" */
	bdaddr_t	bdaddr;
	char		name[BTMGR_NAME_SIZE];	/* friendly name */
	uint8_t		devclass[NG_HCI_CLASS_SIZE];
	int		inited;			/* stack is up */
	int		inquiry_scan;		/* discoverable */
	int		page_scan;		/* connectable */
};

/* One live baseband connection, as the kernel sees it. */
struct btmgr_conn {
	bdaddr_t	bdaddr;
	uint16_t	handle;
	int		acl;			/* 1 = ACL, 0 = SCO */
	int		encrypted;
	int		master;			/* we are master */
};

/* A remote device seen during inquiry. */
struct btmgr_device {
	bdaddr_t	bdaddr;
	char		name[BTMGR_NAME_SIZE];
	uint8_t		devclass[NG_HCI_CLASS_SIZE];
	enum btmgr_type	type;
};

__BEGIN_DECLS

/* adapter.c */
int		 btmgr_adapter_list(struct btmgr_adapter *, int *);
int		 btmgr_adapter_get(const char *, struct btmgr_adapter *);
int		 btmgr_adapter_read_details(struct btmgr_adapter *);
int		 btmgr_adapter_request_details(const char *);

/* conn.c */
int		 btmgr_conn_list(const char *, struct btmgr_conn *, int *);

/* scan.c */
#define	BTMGR_INQUIRY_MAX_SEC	61	/* 0x30 units of 1.28 s */

int		 btmgr_scan(const char *, int, struct btmgr_device *, int *);
int		 btmgr_inquiry_start(const char *, int);
int		 btmgr_inquiry_cancel(const char *);

/* class.c */
enum btmgr_type	 btmgr_class_type(const uint8_t *);
const char	*btmgr_type_name(enum btmgr_type);

/*
 * ops.c - privileged. Every one of these needs root; the kernel's security
 * filter refuses them to an ordinary user. See SPEC.md C1.
 *
 * The two _start() calls hand the command to the controller and return
 * without waiting for it to finish, because Create_Connection can take the
 * full page timeout when a device is off and a daemon that blocked would
 * stall its event loop. Watch for the completion event instead.
 */
#define	BTMGR_REASON_USER	0x13	/* remote user terminated */

int		 btmgr_connect_start(const char *, const bdaddr_t *);
int		 btmgr_remote_name_start(const char *, const bdaddr_t *, uint8_t,
		     uint8_t, uint16_t);
int		 btmgr_disconnect_start(const char *, uint16_t, uint8_t);
int		 btmgr_authenticate_start(const char *, uint16_t);
int		 btmgr_set_scan(const char *, int, int);

/*
 * Extended Inquiry Result is event mask bit 46. FreeBSD's ng_hci.h has every
 * bit from Synchronous_Connection_Complete (43) on one too high.
 */
#define	BTMGR_EVMSK_EXT_INQUIRY_RESULT	0x0000400000000000ULL

/* Write_Inquiry_Mode is missing from ng_hci.h. */
#define	BTMGR_OCF_WRITE_INQUIRY_MODE	0x0045
#define	BTMGR_INQUIRY_MODE_STANDARD	0x00
#define	BTMGR_INQUIRY_MODE_EXTENDED	0x02	/* with RSSI, and EIR when sent */

/* Wait for the controller's answer; -1 with errno EIO when it refuses. */
int		 btmgr_set_event_mask(const char *, uint64_t);
int		 btmgr_set_inquiry_mode(const char *, uint8_t);

__END_DECLS

#endif /* !BTMGR_H_ */
