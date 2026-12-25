/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * proto.h - the IPC wire format. SPEC.md Part B, protocol version 0.
 *
 * One JSON object per line, newline terminated. Shared by the daemon and
 * every client, so that the encoder and the decoder can never disagree.
 *
 * Ownership: every proto_*_json() function returns a malloc'd, NUL terminated
 * string that the caller must free(). They return NULL on allocation failure.
 */

#ifndef BTMGR_PROTO_H_
#define	BTMGR_PROTO_H_

#include <stddef.h>

#include "btmgr.h"
#include "sanitise.h"

/*
 * Only proto_state_event() needs it, and only by pointer, so a frontend
 * including this does not drag in daemon/src/state.h.
 */
struct state;

/* SPEC.md B2. Bumped on any breaking change. */
#define	BTMGR_PROTO_VERSION	0

/* SPEC.md B1.3. A longer line closes the connection unparsed. */
#define	BTMGR_LINE_MAX		((size_t)64 * 1024)

/* A5.4: the event lease, and the interval a client should renew within. */
#define	BTMGR_LEASE_SEC		120
#define	BTMGR_RENEW_SEC		45

#define	BTMGR_CMD_NAME_MAX	32

/*
 * A legacy Bluetooth PIN is at most 16 bytes: NG_HCI_PIN_SIZE, the width of
 * the pin field in ng_hci_pin_code_rep_cp. A longer one could never be sent,
 * so it is refused here rather than truncated into a wrong secret.
 */
#define	BTMGR_PIN_MAX		16

enum proto_action {
	PROTO_ACTION_START = 1,
	PROTO_ACTION_STOP
};

/* A parsed command. SPEC.md B3 and B4. */
struct proto_cmd {
	int		id;
	char		name[BTMGR_CMD_NAME_MAX];

	/* Optional fields. has_* says whether the client supplied them. */
	int		has_address;
	bdaddr_t	address;
	int		has_timeout;
	int		timeout;
	int		has_on;
	int		on;
	int		has_pin;
	char		pin[BTMGR_PIN_MAX + 1];
	int		has_action;
	enum proto_action action;
	int		has_duration;
	int		duration;
	int		has_force;
	int		force;

	/* From the client's scan. Without it A2 aliases everything bt-xxxxxx. */
	int		has_device_name;
	char		device_name[BTMGR_NAME_SIZE];
};

/*
 * Parse one line into a command.
 *
 * Returns 0 on success. On failure returns -1 and writes a machine readable
 * error code (SPEC.md B6) into code, which must be at least 32 bytes. The id
 * is still filled in when it could be recovered, so the caller can address the
 * error reply to the right request.
 */
int	proto_parse_cmd(const char *line, size_t length,
	    struct proto_cmd *command, char *code, size_t code_size);

#define	BTMGR_ERROR_CODE_MAX	32
#define	BTMGR_DETAIL_MAX	256
#define	BTMGR_EVENT_NAME_MAX	32

/* SPEC.md B3.3: a message carrying id is a reply, one carrying event is not. */
enum proto_msg_kind {
	PROTO_MSG_REPLY = 1,
	PROTO_MSG_EVENT
};

/* One live connection from a state event, mirroring struct btmgr_conn. */
struct proto_connection {
	bdaddr_t	address;
	int		handle;
	int		acl;		/* link "acl", otherwise "sco" */
	int		encrypted;
	int		master;		/* role "master", otherwise "slave" */
};

#define	BTMGR_TYPE_NAME_MAX	16

/* One device from a state event's devices array. */
struct proto_device {
	bdaddr_t	address;
	char		name[BTMGR_NAME_SIZE];
	char		alias[BTMGR_ALIAS_BUFSZ];
	char		type[BTMGR_TYPE_NAME_MAX];
};

struct proto_adapter_state {
	int	adapter_present;
	int	powered;
	int	discoverable;
	int	scanning;

	/* The adapter object, present only while adapter_present. */
	bdaddr_t	address;
	char		name[BTMGR_NAME_SIZE];
	char		node[HCI_DEVNAME_SIZE];

	/*
	 * How many of connections[] were decoded, which is the array's length
	 * capped at BTMGR_MAX_CONNS. The daemon cannot report more than that,
	 * so a longer array means a daemon we do not understand, and dropping
	 * the tail beats discarding the event.
	 */
	int	connection_count;
	struct proto_connection connections[BTMGR_MAX_CONNS];

	/* As connections: a longer array is cut at the cap, not refused. */
	int	device_count;
	struct proto_device devices[BTMGR_MAX_DEVICES];
};

/* A device_found event. device_class is low byte first, as HCI sends it. */
struct proto_found_device {
	bdaddr_t	address;
	uint8_t		device_class[NG_HCI_CLASS_SIZE];
	char		type[BTMGR_TYPE_NAME_MAX];
	char		name[BTMGR_NAME_SIZE];	/* empty until the inquiry result or B7.3 gives it */
};

#define	BTMGR_AUDIO_DEVICE_MAX	64

/* D1.7: an audio_added or audio_removed event. */
struct proto_audio {
	bdaddr_t	address;
	char		device[BTMGR_AUDIO_DEVICE_MAX];	/* such as /dev/dsp_X */
};

struct proto_msg {
	enum proto_msg_kind	kind;

	/* PROTO_MSG_REPLY */
	int			request_id;
	int			succeeded;
	char			error_code[BTMGR_ERROR_CODE_MAX];
	char			error_detail[BTMGR_DETAIL_MAX];

	/* PROTO_MSG_EVENT */
	char			event_name[BTMGR_EVENT_NAME_MAX];

	/* Set for the hello event, which B2.1 makes the client check. */
	int			has_proto_version;
	int			proto_version;

	/* Set for the state event only. */
	int			has_state;
	struct proto_adapter_state state;

	/* Set for the device_found event only. */
	int			has_found_device;
	struct proto_found_device found_device;

	/* Set for audio_added and audio_removed only. */
	int			has_audio;
	struct proto_audio	audio;
};

/*
 * Decode one line from the daemon. Returns 0, or -1 when the line is not a
 * valid message. An event this build does not know still decodes, with
 * event_name set and nothing else, so new events in B7 do not break old
 * clients.
 */
int	proto_parse_msg(const char *line, size_t len, struct proto_msg *out);

/*
 * Client to daemon: the inverse of proto_parse_cmd, so a round trip through
 * both is what keeps the two from disagreeing. Only the fields proto_cmd
 * carries can be emitted, so set_alias and set_trusted wait until their
 * fields exist. Returns NULL on bad input or allocation failure.
 */
char	*proto_encode_cmd(const struct proto_cmd *cmd);

/* Daemon to client. Each returns a malloc'd line including its '\n'. */
char	*proto_hello(void);
char	*proto_state_event(const struct state *st);
char	*proto_device_found_event(const bdaddr_t *address,
	    const uint8_t *device_class, const char *type_name, const char *name);
char	*proto_scan_failed_event(const char *detail);
/* D1.7: event_name is audio_added or audio_removed, device a path such as /dev/dsp_X. */
char	*proto_audio_event(const char *event_name, const bdaddr_t *address, const char *device);
char	*proto_ok(int id);
char	*proto_error(int id, const char *code, const char *detail);

#endif /* !BTMGR_PROTO_H_ */
