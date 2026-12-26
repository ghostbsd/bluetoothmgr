/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * bluetoothmgrd - BluetoothMgr daemon.
 *
 * One kqueue loop over the listening socket, each client, the passive HCI
 * socket and signals. The tick is kevent()'s timeout, not an EVFILT_TIMER,
 * which stops firing across a suspend.
 *
 *	bluetoothmgrd -f
 *	nc -U /var/run/bluetoothmgr.sock
 */

#include <sys/types.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <libutil.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "btmgr.h"
#include "hcsecdctl.h"
#include "inflight.h"
#include "pairing.h"
#include "paths.h"
#include "ipc.h"
#include "devd.h"
#include "audio.h"
#include "listen.h"
#include "proto.h"
#include "sdprecord.h"
#include "session.h"
#include "state.h"
#include "storefile.h"

/* After the system headers: it redefines malloc. */
#include "memcheck.h"	/* IWYU pragma: keep */

#define	SOCKET_PATH	"/var/run/bluetoothmgr.sock"
#define	PIDFILE_PATH	"/var/run/bluetoothmgrd.pid"

/* A5.1: the mode is not the boundary, A5.3 is. Narrower refuses a GUI user. */
#define	SOCKET_MODE	0666
#define	RECONCILE_SEC	5		/* SPEC.md C2.1: the safety net */

/* An hour. Generous for a UI that offers minutes, and bounds the arithmetic. */
#define	BTMGR_DISCOVER_MAX_SEC	3600

#define	SCAN_DEFAULT_SEC	10

/* The HCI length rounds up, so 61 s asks the controller for 61.44 s. */
#define	SCAN_MARGIN_SEC		5

/* Command_Status comes back in milliseconds; this only covers a lost one. */
#define	SCAN_STATUS_TIMEOUT_SEC	3

/* C3.3: one bit per adapter read still waiting for its reply. */
#define	DETAIL_NAME		0x1
#define	DETAIL_SCAN		0x2
#define	DETAIL_CLASS		0x4
#define	DETAILS_ALL		(DETAIL_NAME | DETAIL_SCAN | DETAIL_CLASS)
#define	DETAILS_TIMEOUT_SEC	3

/* A8.5.7. A start is 1 to 3 s; every hccontrol timing out is about 40. */
#define	POWER_TIMEOUT_SEC	60

/* The HCI headers have no names for these statuses. */
#define	HCI_STATUS_PAGE_TIMEOUT		0x04
#define	HCI_STATUS_AUTH_FAILURE		0x05	/* Authentication Failure */
#define	HCI_STATUS_KEY_MISSING		0x06	/* PIN or Key Missing */
#define	HCI_STATUS_COMMAND_DISALLOWED	0x0c
#define	HCI_STATUS_PAIRING_NOT_ALLOWED	0x18
#define	MAX_EVENTS	32

/* B4.13. Every client connect in flight, and the one D1.10 call. */
#define	HELD_PAGES_MAX	(INFLIGHT_MAX + 1)

/* A5.1 leaves the socket open to any local user. 32 * 320 KiB of buffer. */
#define	MAX_CLIENTS	32

/* Of those, the share a peer A5.3 would refuse may take. */
#define	MAX_UNADMITTED_CLIENTS	8

/*
 * How long a parked pairing waits for Link_Key_Notification. The user has to
 * read a PIN off a screen and type it on the device, so this is generous
 * compared with INFLIGHT_TIMEOUT_SEC, which only waits on the controller.
 */
#define	PAIRING_TIMEOUT_SEC	60
#define	SEEN_MAX		256

/* A device that is out of range answers with a page timeout, about 5 s. */
#define	NAME_TIMEOUT_SEC	15
#define	NAME_TRIES_MAX		3	/* B7.3 */

/* The inquiry a pair runs for a device no scan has seen. It stops when the device answers. */
#define	PAIR_INQUIRY_SEC	10

/* D1.11: how long a virtual_oss gets to exit at shutdown, and how often it is looked at. */
#define	AUDIO_EXIT_WAIT_MS	5000
#define	AUDIO_EXIT_POLL_MS	100

/*
 * D1.12. The device must take the stream's close before the link goes. Android leaves the link 4 s after the
 * last channel closes. The kernel's own idle disconnect covers only the links this side opened.
 */
#define	HANG_UP_WAIT_SEC	4

/* D1.13. hcsecd answers with the stored key at once, so this is only for a device that says nothing. */
#define	LINK_CHECK_SEC		10

/* One for each link there can be, so there is always room. */
#define	LINK_CHECKS_MAX		BTMGR_MAX_CONNS

/* kqueue returns the pointer we registered, so an address names a source. */
static int	tag_listen_sock;	/* the IPC listening socket */
static int	tag_hci;		/* the passive HCI event socket */
static int	tag_power;		/* the service bluetooth child */
static int	tag_devd;		/* devd's event socket */
static int	tag_audio;		/* a virtual_oss child */
static int	tag_audio_log;		/* the output pipe of a virtual_oss */

/* A device from one of our scans, so pairing it can record its type. */
struct seen_device {
	uint8_t		address[BTMGR_ADDRESS_LEN];
	uint8_t		device_class[NG_HCI_CLASS_SIZE];
	char		name[BTMGR_NAME_SIZE];	/* empty until the inquiry result or B7.3 gives it */
	int		name_tries;	/* name requests sent so far */
	int		found_in_scan;	/* the scan_number that found it last, 0 for none */
	uint8_t		page_scan_rep_mode;
	uint8_t		page_scan_mode;
	uint16_t	clock_offset;
};

/* A pair request waiting for an inquiry or Remote_Name_Request before A6. */
struct pair_naming {
	int		 active;
	int		 asked;
	int		 inquiring;	/* waiting for the device to answer an inquiry */
	int		 inquiry_waiting;	/* a name request is still out */
	int		 found;		/* found; waiting for the cancel to complete */
	time_t		 inquiry_until;
	struct client	*client;
	int		 id;
	bdaddr_t	 address;
	int		 has_name;
	char		 name[BTMGR_NAME_SIZE];
	int		 has_pin;
	char		 pin[BTMGR_PIN_MAX + 1];
};

/* A6.2 allows one at a time. client may die first, so use client_alive(). */
struct parked_pairing {
	struct pair_state	 state;
	struct client		*client;
	int			 id;		/* the client's request id */
	uint16_t		 handle;	/* 0 until the link is up */
	time_t			 deadline;
	char			 name[BTMGR_NAME_SIZE];
	const char		*type;
};

/* D1.13: a link to an audio device this side opened, until its authentication is done. */
struct link_check {
	time_t		 until;		/* the deadline, and once it failed, when to hang up again */
	bdaddr_t	 address;
	uint16_t	 handle;
	int		 used;
	int		 failed;	/* the entry now waits for the link to go */
};

struct daemon {
	int		 kq;
	int		 lfd;		/* IPC listening socket */
	int		 hci;		/* passive HCI event socket */
	char		 node[HCI_DEVNAME_SIZE];
	struct client	*clients;
	struct client	*dropped;	/* freed at the end of each loop pass */
	struct state	 last;		/* last snapshot sent to clients */
	struct adapter_cache adapter_cache;
	struct store	*store;		/* A4, NULL until loaded */
	void		*sdp_session;	/* holds the Audio Source record (D3.1) */
	int		 have_last;
	int		 dirty;
	struct btmgr_paths paths;	/* where the config files are */
	struct inflight_table	pending;
	struct hcsecd_ctl	hcsecd;		/* A8.1, the real pair_ops */
	struct parked_pairing	pairing;
	struct pair_naming	pair_naming;
	int		 clients_full;	/* so a connection flood logs once */
	int		 unadmitted_full;
	time_t		 discoverable_until;	/* 0 when not reverting */
	int		 scanning;
	int		 scan_extended;		/* our scan set the extended inquiry mode */
	time_t		 scan_until;
	struct client	*scan_client;
	int		 scan_id;
	int		 scan_duration;
	int		 scan_number;		/* counts the scans, so B7.3 knows which one found a device */
	time_t		 scan_status_until;	/* 0 when nothing is waiting */
	int		 scan_stopping;
	pid_t		 power_pid;		/* 0 when none is running */
	struct client	*power_client;
	int		 power_id;
	time_t		 power_until;
	pid_t		 power_reaping;
	int		 details_pending;
	time_t		 details_until;
	struct seen_device seen[SEEN_MAX];
	int		 seen_count;
	int		 seen_next;
	int		 call_count;		/* D1.10 */
	int		 call_next;
	time_t		 call_until;		/* 0 when no call is out */
	time_t		 naming_until;		/* 0 when no name request is out */
	struct audio_table	audio;		/* here, before the byte arrays, as it holds a time_t */
	struct link_check	link_checks[LINK_CHECKS_MAX];
	uint8_t		 naming_address[BTMGR_ADDRESS_LEN];
	uint8_t		 call_queue[BTMGR_MAX_DEVICES][BTMGR_ADDRESS_LEN];
	bdaddr_t	 held_pages[HELD_PAGES_MAX];	/* B4.13: connects waiting for the scan to stop */
	int		 held_page_count;
	bdaddr_t	 sent_pages[HELD_PAGES_MAX];	/* D1.13: sent, with no Connection_Complete yet */
	int		 sent_page_count;
	int		 devd;
	volatile int	 quit;
};

static void	usage(void);
static int	kq_add(int kq, uintptr_t ident, short filter, void *udata);
static int	kq_del(int kq, uintptr_t ident, short filter);
static void	broadcast(struct daemon *d, const char *line);
static int	client_alive(struct daemon *d, const struct client *c);
static void	drop_client(struct daemon *d, struct client *c);
static void	free_dropped_clients(struct daemon *d);
static void	handle_line(struct daemon *d, struct client *c,
		    const char *line, size_t len);
static void	service_client(struct daemon *d, struct client *c);
static void	do_accept(struct daemon *d);
static void	reconcile(struct daemon *d);
static void	refresh_hci(struct daemon *d);
static void	reply(struct daemon *d, struct client *c, char *line);
static int	blocked_while_pairing(const char *cmd);
static time_t	now_mono(void);
static int	client_leased(const struct client *c, time_t now);
static int	client_count(const struct daemon *d);
static int	unadmitted_client_count(const struct daemon *d);
static time_t	next_deadline(const struct daemon *d);
static void	tick(struct daemon *d, time_t now);
static struct pair_ops	pair_ops_for(struct daemon *d);
static void	finish_pairing(struct daemon *d, const bdaddr_t *address);
static void	abandon_pairing(struct daemon *d, const char *code,
		    const char *why);
static void	do_pair(struct daemon *d, struct client *c,
		    const struct proto_cmd *cmd);
static void	do_remove(struct daemon *d, struct client *c,
		    const struct proto_cmd *cmd);
static void	on_completion(const struct listen_report *r, void *arg);
static void	on_expired(const struct inflight *f, void *arg);
static void	do_set_power(struct daemon *d, struct client *c,
		    const struct proto_cmd *cmd);
static int	start_power_change(struct daemon *d, int on);
static void	finish_power_change(struct daemon *d, int status);
static void	expire_power_change(struct daemon *d);
static int	power_change_running(const struct daemon *d);
static void	apply_detail(struct daemon *d, const struct listen_report *r);
static void	load_store(struct daemon *d);
static void	remember_seen(struct daemon *d, const struct listen_report *r);
static const char *seen_type(const struct daemon *d, const uint8_t *address);
static const char *seen_name(const struct daemon *d, const uint8_t *address);
static void	ask_next_name(struct daemon *d);
static void	apply_remote_name(struct daemon *d, const struct listen_report *r);
static void	start_pairing(struct daemon *d, struct client *c, int id,
		    const bdaddr_t *address, const char *name, const char *pin);
static void	finish_pair_naming(struct daemon *d, const char *name);
static void	fail_pair_naming(struct daemon *d, const char *code,
		    const char *detail);
static void	name_then_pair(struct daemon *d);
static void	start_pair_inquiry(struct daemon *d);
static void	send_pair_inquiry(struct daemon *d);
static void	name_request_done(struct daemon *d);
static void	pair_inquiry_found(struct daemon *d);
static void	pair_inquiry_done(struct daemon *d);
static void	naming_failed(struct daemon *d);
static void	start_extended_inquiry(struct daemon *d);
static void	end_extended_inquiry(struct daemon *d);
static void	finish_scan_start(struct daemon *d, int status);
static void	finish_scan_stop(struct daemon *d, int status);
static int	connect_running(const struct daemon *d);
static int	cancel_scan_for_connect(struct daemon *d, int unsure);
static int	page_start(struct daemon *d, const bdaddr_t *address);
static void	fail_page(struct daemon *d, const bdaddr_t *address, const char *code, const char *detail);
static void	release_held_pages(struct daemon *d, const char *code, const char *detail);
static int	send_page(struct daemon *d, const bdaddr_t *address);
static int	take_sent_page(struct daemon *d, const bdaddr_t *address);
static void	remember_scan(struct daemon *d, int inquiry_scan,
		    int page_scan);
static void	open_devd(struct daemon *d);
static void	on_devd(enum devd_event event, int unit, const char *cdev, void *arg);
static int	is_connected(const struct daemon *d, const bdaddr_t *address);
static void	hold_for_audio(struct daemon *d, struct client *c, int id, const bdaddr_t *address);
static void	answer_audio(struct daemon *d, const bdaddr_t *address, const char *failure);
static int	audio_ready(struct daemon *d, const bdaddr_t *address);
static void	audio_device_created(struct daemon *d, const char *cdev);
static void	broadcast_audio(struct daemon *d, const char *event_name, const struct audio_stream *stream);
static void	announce_audio(struct daemon *d, struct audio_stream *stream);
static void	replay_audio(struct daemon *d, struct client *c);
static void	sync_audio(struct daemon *d);
static void	start_audio(struct daemon *d, const bdaddr_t *address, const char *alias);
static void	hang_up_link(struct daemon *d, const bdaddr_t *address);
static void	start_link_check(struct daemon *d, const bdaddr_t *address, uint16_t handle);
static struct link_check *find_link_check(struct daemon *d, uint16_t handle);
static int	link_check_waits(const struct daemon *d, const bdaddr_t *address);
static void	expire_link_check(struct daemon *d, struct link_check *check);
static void	fail_link_check(struct daemon *d, struct link_check *check, const char *detail);
static void	fail_waiting_audio(struct daemon *d, const bdaddr_t *address, const char *detail);
static void	finish_audio(struct daemon *d, pid_t pid, int status);
static void	stop_all_audio(struct daemon *d);
static void	queue_audio_calls(struct daemon *d);
static void	call_next_audio(struct daemon *d);
static int	call_is_out(const struct daemon *d, const bdaddr_t *address);

static void
usage(void)
{
	(void)fprintf(stderr,
	    "usage: bluetoothmgrd [-f] [-n]\n"
	    "\t-f\tstay in the foreground\n"
	    "\t-n\tdry run: report what would be written, write nothing\n");
	exit(1);
}

static int
kq_add(int kq, uintptr_t ident, short filter, void *udata)
{
	struct kevent	kev;

	EV_SET(&kev, ident, filter, EV_ADD | EV_ENABLE, 0, 0, udata);

	return (kevent(kq, &kev, 1, NULL, 0, NULL));
}

static int
kq_del(int kq, uintptr_t ident, short filter)
{
	struct kevent	kev;

	EV_SET(&kev, ident, filter, EV_DELETE, 0, 0, NULL);

	/* Deleting something already gone is not worth reporting. */
	return (kevent(kq, &kev, 1, NULL, 0, NULL));
}

/*
 * A5.4. Events go to the process that opened the connection, which A5.5 binds
 * every send to, and only while that process is still admitted and its lease
 * is current.
 */
static int
client_leased(const struct client *c, time_t now)
{

	if (c->lease == 0 || now - c->lease > BTMGR_LEASE_SEC)
		return (0);

	return (btmgr_session_peer_allowed(c->uid, c->pid));
}

/*
 * Send a line to every client, dropping any that cannot take it.
 *
 * Note the saved next pointer. drop_client() frees c, so reading c->next
 * afterwards would be a use-after-free. This is the standard shape for
 * deleting from a linked list while walking it.
 */
static void
broadcast(struct daemon *d, const char *line)
{
	struct client	*c, *next;
	time_t		 now;

	if (line == NULL)
		return;

	now = now_mono();

	for (c = d->clients; c != NULL; c = next) {
		next = c->next;

		/* Skipped, not dropped: a renewal brings the client back. */
		if (!client_leased(c, now))
			continue;

		if (ipc_client_send(c, line) < 0) {
			drop_client(d, c);
			continue;
		}
		if (c->want_write)
			(void)kq_add(d->kq, (uintptr_t)c->fd, EVFILT_WRITE, c);
	}
}

/* C3.3: the poll no longer reads scan enable, so record what we wrote. */
static void
remember_scan(struct daemon *d, int inquiry_scan, int page_scan)
{

	d->adapter_cache.adapter.inquiry_scan = inquiry_scan;
	d->adapter_cache.adapter.page_scan = page_scan;
	d->dirty = 1;
}

/* C3.4. Quiet on failure: the tick retries every few seconds. */
static void
open_devd(struct daemon *d)
{
	int	fd;

	if (d->devd >= 0)
		return;

	fd = devd_open();
	if (fd < 0)
		return;

	if (kq_add(d->kq, (uintptr_t)fd, EVFILT_READ, &tag_devd) < 0) {
		(void)close(fd);
		return;
	}

	d->devd = fd;
	syslog(LOG_INFO, "watching devd");

	/* C3.4. A detach while devd was away went unseen. */
	d->adapter_cache.valid = 0;
	d->adapter_cache.details_read = 0;
	d->dirty = 1;
}

static void
on_devd(enum devd_event event, int unit, const char *cdev, void *arg)
{
	struct daemon	*d = arg;

	if (event == DEVD_CDEV_CREATE) {
		audio_device_created(d, cdev);
		return;
	}

	syslog(LOG_INFO, "ubt%d %s", unit,
	    event == DEVD_ATTACH ? "attached" : "detached");

	/* A8.5.5: a detached adapter's identity must not carry over. */
	if (event == DEVD_DETACH && unit == d->adapter_cache.unit)
		d->adapter_cache.valid = 0;
	d->adapter_cache.details_read = 0;

	/* Now, not at the end of the pass: a later request reads d->last. */
	reconcile(d);
}

/* Everything on a schedule. now is monotonic, see now_mono(). */
static void
tick(struct daemon *d, time_t now)
{
	struct audio_stream	*stream;
	int			 stream_index, check_index;

	inflight_expire(&d->pending, now, on_expired, d);

	/* D1.12: the stream was closed HANG_UP_WAIT_SEC ago, so the link goes now. */
	for (stream_index = 0; stream_index < AUDIO_MAX; stream_index++) {
		stream = &d->audio.streams[stream_index];
		if (stream->used && stream->hang_up_at != 0 && now >= stream->hang_up_at) {
			/* Again later if this one fails. sync_audio() forgets the entry once the link is gone. */
			stream->hang_up_at = now + HANG_UP_WAIT_SEC;
			hang_up_link(d, &stream->address);
		}
	}

	for (check_index = 0; check_index < LINK_CHECKS_MAX; check_index++)
		if (d->link_checks[check_index].used && now >= d->link_checks[check_index].until)
			expire_link_check(d, &d->link_checks[check_index]);

	if (d->pairing.state.active && now >= d->pairing.deadline)
		abandon_pairing(d, "timeout", "no link key arrived");

	if (d->discoverable_until != 0 && now >= d->discoverable_until) {
		syslog(LOG_INFO, "discoverable timeout");
		d->discoverable_until = 0;
		if (d->last.powered &&
		    btmgr_set_scan(d->last.adapter.node, 0, 1) == 0)
			remember_scan(d, 0, 1);
	}

	if (d->scanning && now >= d->scan_until) {
		syslog(LOG_INFO, "scan ended with no inquiry complete");
		d->scanning = 0;
		d->scan_until = 0;
		end_extended_inquiry(d);
		ask_next_name(d);
		/* B4.13: the controller said nothing, so the held connects wait for a cancel's answer. */
		if (d->held_page_count != 0 && cancel_scan_for_connect(d, 1) < 0)
			release_held_pages(d, "io_error", "could not stop the scan");
	}

	if (d->naming_until != 0 && now >= d->naming_until) {
		syslog(LOG_INFO, "remote name request got no answer");
		naming_failed(d);
	}

	if (d->pair_naming.inquiring && now >= d->pair_naming.inquiry_until) {
		if (d->pair_naming.found)
			pair_inquiry_done(d);
		else
			fail_pair_naming(d, "not_in_pairing_mode",
			    "the device was not found; turn it on and put it in pairing mode");
	}

	if (d->scan_status_until != 0 && now >= d->scan_status_until) {
		if (d->scan_stopping)
			finish_scan_stop(d, -1);
		else
			finish_scan_start(d, -1);
	}

	if (d->power_pid != 0 && now >= d->power_until)
		expire_power_change(d);

	if (d->call_until != 0 && now >= d->call_until)
		call_next_audio(d);

	/* C3.3: no retry; the cache keeps what did arrive. */
	if (d->details_pending != 0 && now >= d->details_until) {
		syslog(LOG_INFO, "adapter details incomplete");
		d->details_pending = 0;
		d->details_until = 0;
	}

	open_devd(d);

	d->dirty = 1;
}

/* Every deadline uses this. CLOCK_MONOTONIC covers a suspend on FreeBSD. */
static time_t
now_mono(void)
{
	struct timespec	 now;

	(void)clock_gettime(CLOCK_MONOTONIC, &now);

	return (now.tv_sec);
}

/* The earliest deadline to wake for, or 0. The tick alone is too coarse. */
static time_t
next_deadline(const struct daemon *d)
{
	time_t	earliest, candidate;
	int	stream_index, check_index;

	earliest = inflight_next_deadline(&d->pending);

	for (stream_index = 0; stream_index < AUDIO_MAX; stream_index++) {
		candidate = d->audio.streams[stream_index].used ? d->audio.streams[stream_index].hang_up_at : 0;
		if (candidate != 0 && (earliest == 0 || candidate < earliest))
			earliest = candidate;
	}

	for (check_index = 0; check_index < LINK_CHECKS_MAX; check_index++) {
		candidate = d->link_checks[check_index].used ? d->link_checks[check_index].until : 0;
		if (candidate != 0 && (earliest == 0 || candidate < earliest))
			earliest = candidate;
	}

	candidate = d->pairing.state.active ? d->pairing.deadline : 0;
	if (candidate != 0 && (earliest == 0 || candidate < earliest))
		earliest = candidate;

	candidate = d->discoverable_until;
	if (candidate != 0 && (earliest == 0 || candidate < earliest))
		earliest = candidate;

	candidate = d->scanning ? d->scan_until : 0;
	if (candidate != 0 && (earliest == 0 || candidate < earliest))
		earliest = candidate;

	candidate = d->scan_status_until;
	if (candidate != 0 && (earliest == 0 || candidate < earliest))
		earliest = candidate;

	candidate = d->power_pid != 0 ? d->power_until : 0;
	if (candidate != 0 && (earliest == 0 || candidate < earliest))
		earliest = candidate;

	candidate = d->details_pending != 0 ? d->details_until : 0;
	if (candidate != 0 && (earliest == 0 || candidate < earliest))
		earliest = candidate;

	candidate = d->naming_until;
	if (candidate != 0 && (earliest == 0 || candidate < earliest))
		earliest = candidate;

	candidate = d->call_until;
	if (candidate != 0 && (earliest == 0 || candidate < earliest))
		earliest = candidate;

	candidate = d->pair_naming.inquiring ? d->pair_naming.inquiry_until : 0;
	if (candidate != 0 && (earliest == 0 || candidate < earliest))
		earliest = candidate;

	return (earliest);
}

/* Walked rather than counted, so there is no tally to keep in step. */
static int
client_count(const struct daemon *d)
{
	const struct client	*c;
	int			 n = 0;

	for (c = d->clients; c != NULL; c = c->next)
		n++;

	return (n);
}

static int
unadmitted_client_count(const struct daemon *d)
{
	const struct client	*c;
	int			 n = 0;

	for (c = d->clients; c != NULL; c = c->next)
		if (!c->peer_in_gui_session)
			n++;

	return (n);
}

static void
drop_client(struct daemon *d, struct client *c)
{
	struct client	**pp;

	(void)kq_del(d->kq, (uintptr_t)c->fd, EVFILT_READ);
	if (c->want_write)
		(void)kq_del(d->kq, (uintptr_t)c->fd, EVFILT_WRITE);

	/*
	 * Unlink. The pointer-to-pointer walk avoids a special case for
	 * removing the head, which is why C code does it this way.
	 */
	for (pp = &d->clients; *pp != NULL; pp = &(*pp)->next) {
		if (*pp == c) {
			*pp = c->next;
			break;
		}
	}

	/*
	 * Drop anything this client was waiting on. Without this, a
	 * completion arriving after it disconnected would dereference freed
	 * memory.
	 */
	inflight_drop_client(&d->pending, c);

	/*
	 * Same hazard for the parked pairing, and malloc reusing the address
	 * would make client_alive() hand this reply to an unrelated client.
	 * The pairing itself continues: the config is already written and the
	 * device may still deliver a key, so rolling back would lose it.
	 */
	if (d->pairing.client == c)
		d->pairing.client = NULL;
	if (d->pair_naming.client == c)
		d->pair_naming.client = NULL;
	if (d->power_client == c)
		d->power_client = NULL;
	if (d->scan_client == c)
		d->scan_client = NULL;

	/* Freed later, so no new client can take this address within a batch. */
	c->next = d->dropped;
	d->dropped = c;
}

static void
free_dropped_clients(struct daemon *d)
{
	struct client	*client, *next;

	for (client = d->dropped; client != NULL; client = next) {
		next = client->next;
		ipc_client_free(client);
	}
	d->dropped = NULL;
}

/*
 * Send a line the caller owns, free it, and drop the client if it could not
 * be queued. Folding the three together removes the repeated free-then-drop
 * dance every command handler would otherwise need.
 */
static void
reply(struct daemon *d, struct client *c, char *line)
{
	if (line == NULL)
		return;			/* allocation failed; say nothing */

	if (ipc_client_send(c, line) < 0) {
		free(line);
		drop_client(d, c);
		return;
	}
	free(line);

	if (c->want_write)
		(void)kq_add(d->kq, (uintptr_t)c->fd, EVFILT_WRITE, c);
}

/*
 * SPEC.md B4.7. Listed by name rather than tested per handler so that a
 * command added later is covered by editing this list, not by remembering.
 * Four of these are not implemented yet.
 */
static int
blocked_while_pairing(const char *cmd)
{
	static const char *const blocked[] = {
		"pair", "remove", "set_alias", "set_trusted", "set_power"
	};
	size_t	 i;

	for (i = 0; i < sizeof(blocked) / sizeof(blocked[0]); i++) {
		if (strcmp(cmd, blocked[i]) == 0)
			return (1);
	}

	return (0);
}

static struct pair_ops
pair_ops_for(struct daemon *d)
{
	struct pair_ops	 ops;

	ops.reload = hcsecd_ctl_reload;
	ops.hcsecd_running = hcsecd_ctl_running;
	ops.context = &d->hcsecd;

	return (ops);
}

/* A6 steps 6 and 7, on Link_Key_Notification for the device we are pairing. */
static void
finish_pairing(struct daemon *d, const bdaddr_t *address)
{
	struct pair_ops		 ops = pair_ops_for(d);
	struct pair_report	 report;
	struct client		*c = d->pairing.client;
	enum pair_result	 r;
	int			 id = d->pairing.id;

	if (!d->pairing.state.active)
		return;
	if (memcmp(d->pairing.state.address, address, BTMGR_ADDRESS_LEN) != 0)
		return;			/* some other device's key */

	r = pairing_complete(&d->paths, &ops, &d->pairing.state,
	    d->pairing.name, d->pairing.type,
	    (int64_t)time(NULL), &report);

	memset(&d->pairing, 0, sizeof(d->pairing));
	ask_next_name(d);

	if (r == PAIR_DONE && report.detail[0] != '\0')
		syslog(LOG_WARNING, "paired, but %s", report.detail);

	/* pairing_complete() wrote the new device to devices.json. */
	if (r == PAIR_DONE)
		load_store(d);

	if (!client_alive(d, c))
		return;

	if (r == PAIR_DONE)
		reply(d, c, proto_ok(id));
	else
		reply(d, c, proto_error(id, "io_error",
		    report.detail[0] != '\0' ? report.detail : NULL));
}

/* A6.4 via pairing_abort: roll both config files back and tell the client. */
static void
abandon_pairing(struct daemon *d, const char *code, const char *why)
{
	struct pair_ops		 ops = pair_ops_for(d);
	struct pair_report	 report;
	struct client		*c = d->pairing.client;
	int			 id = d->pairing.id;
	uint16_t		 handle = d->pairing.handle;

	if (!d->pairing.state.active)
		return;

	(void)pairing_abort(&d->paths, &ops, &d->pairing.state, &report);
	memset(&d->pairing, 0, sizeof(d->pairing));
	ask_next_name(d);

	/*
	 * Drop the link step 5 opened. A failed authentication leaves the ACL
	 * link up, and do_pair() refuses while one exists, so leaving it would
	 * block the retry. Any link here is ours for that same reason.
	 */
	if (handle != 0 && d->last.powered)
		(void)btmgr_disconnect_start(d->last.adapter.node, handle,
		    BTMGR_REASON_USER);

	syslog(LOG_INFO, "pairing abandoned: %s", why);

	if (client_alive(d, c))
		reply(d, c, proto_error(id, code, why));
}

/*
 * A completion arrived on the passive listener. Match it against whoever
 * asked for it and answer them. This is the other half of the asynchronous
 * design: the reply to a connect request is delivered here, seconds after
 * the request itself was accepted.
 */
static void
on_completion(const struct listen_report *r, void *arg)
{
	struct daemon		*d = arg;
	struct inflight		*f;
	struct link_check	*check;
	char			 detail[64];

	if (r->status != 0)
		(void)snprintf(detail, sizeof(detail),
		    "controller reported status 0x%02x", r->status);

	/*
	 * These two must return rather than fall through: the loop below reads
	 * "not a connection completion" as a disconnection, so either would be
	 * matched against the disconnect table by handle and silently consume
	 * someone's pending request.
	 */
	if (r->kind == LISTEN_LINK_KEY) {
		finish_pairing(d, &r->address);
		return;
	}

	if (r->kind == LISTEN_AUTHENTICATION_COMPLETE) {
		/* D1.13. sync_audio() starts the audio once the entry is gone. */
		check = find_link_check(d, r->handle);
		if (check != NULL) {
			if (check->failed)
				return;
			if (r->status != 0)
				fail_link_check(d, check, detail);
			else {
				syslog(LOG_INFO, "key check passed, handle %u", r->handle);
				memset(check, 0, sizeof(*check));
				d->dirty = 1;
			}
			return;
		}

		/*
		 * Success means the key is on its way, so there is nothing to
		 * do. Failure means it never will be, usually a refused or
		 * mistyped PIN.
		 */
		if (r->status == 0 || !d->pairing.state.active ||
		    d->pairing.handle != r->handle)
			return;
		if (r->status == HCI_STATUS_KEY_MISSING)
			abandon_pairing(d, "pin_required",
			    "the device asked for a PIN; try again with one, often 0000 (status 0x06)");
		else if (r->status == HCI_STATUS_AUTH_FAILURE)
			abandon_pairing(d, "pin_required",
			    "the device refused the PIN; try again with another (status 0x05)");
		else if (r->status == HCI_STATUS_PAIRING_NOT_ALLOWED)
			abandon_pairing(d, "not_in_pairing_mode",
			    "put the device in pairing mode and try again (status 0x18)");
		else
			abandon_pairing(d, "io_error", detail);
		return;
	}

	if (r->kind == LISTEN_INQUIRY_RESULT) {
		char	*line;

		if (!d->scanning && !d->pair_naming.inquiring)
			return;
		remember_seen(d, r);

		if (d->scanning) {
			line = proto_device_found_event(&r->address, r->device_class,
			    btmgr_type_name(btmgr_class_type(r->device_class)),
			    seen_name(d, (const uint8_t *)&r->address));
			broadcast(d, line);
			free(line);
		}
		if (d->pair_naming.inquiring && !d->pair_naming.found &&
		    bdaddr_same(&d->pair_naming.address, &r->address))
			pair_inquiry_found(d);
		return;
	}

	if (r->kind == LISTEN_INQUIRY_COMPLETE) {
		if (d->pair_naming.inquiring && !d->pair_naming.inquiry_waiting) {
			if (d->pair_naming.found)
				pair_inquiry_done(d);
			else if (r->status != 0)
				fail_pair_naming(d, "io_error", detail);
			else
				fail_pair_naming(d, "not_in_pairing_mode",
				    "the device was not found; turn it on and put it in pairing mode");
		}

		/* B7.2 */
		if (d->scanning && r->status != 0) {
			char	*line;

			syslog(LOG_WARNING, "scan failed, %s", detail);
			line = proto_scan_failed_event(detail);
			broadcast(d, line);
			free(line);
		}
		d->scanning = 0;
		d->scan_until = 0;
		d->dirty = 1;
		end_extended_inquiry(d);
		ask_next_name(d);
		release_held_pages(d, NULL, NULL);
		return;
	}

	if (r->kind == LISTEN_REMOTE_NAME) {
		apply_remote_name(d, r);
		return;
	}

	if (r->kind == LISTEN_COMMAND_STATUS) {
		if (d->naming_until != 0 && r->status != 0 &&
		    r->opcode == NG_HCI_OPCODE(NG_HCI_OGF_LINK_CONTROL,
		    NG_HCI_OCF_REMOTE_NAME_REQ)) {
			naming_failed(d);
			return;
		}
		if (d->scan_status_until != 0 && !d->scan_stopping &&
		    r->opcode == NG_HCI_OPCODE(NG_HCI_OGF_LINK_CONTROL,
		    NG_HCI_OCF_INQUIRY))
			finish_scan_start(d, r->status);
		else if (d->pair_naming.inquiring && !d->pair_naming.inquiry_waiting && r->status != 0 &&
		    r->opcode == NG_HCI_OPCODE(NG_HCI_OGF_LINK_CONTROL, NG_HCI_OCF_INQUIRY))
			fail_pair_naming(d, "io_error", detail);
		return;
	}

	if (r->kind == LISTEN_COMMAND_COMPLETE) {
		apply_detail(d, r);
		if (d->scan_status_until != 0 && d->scan_stopping &&
		    r->opcode == NG_HCI_OPCODE(NG_HCI_OGF_LINK_CONTROL,
		    NG_HCI_OCF_INQUIRY_CANCEL))
			finish_scan_stop(d, r->status);
		else if (d->pair_naming.found && r->opcode == NG_HCI_OPCODE(NG_HCI_OGF_LINK_CONTROL,
		    NG_HCI_OCF_INQUIRY_CANCEL))
			pair_inquiry_done(d);
		return;
	}

	if (r->kind != LISTEN_CONNECTION_COMPLETE &&
	    r->kind != LISTEN_DISCONNECTION_COMPLETE)
		return;

	if (r->kind == LISTEN_CONNECTION_COMPLETE && d->pairing.state.active &&
	    memcmp(d->pairing.state.address, &r->address, BTMGR_ADDRESS_LEN) == 0) {
		/*
		 * A6 step 5 is not done until the link is authenticated: a bare
		 * ACL link never exchanges a PIN, so no key would ever arrive.
		 * On failure abandon now, since waiting out the timeout would
		 * answer a page timeout with the unrelated "no link key".
		 */
		if (r->status == HCI_STATUS_PAGE_TIMEOUT)
			abandon_pairing(d, "io_error",
			    "the device did not answer; turn it on and put it in pairing mode (status 0x04)");
		else if (r->status != 0)
			abandon_pairing(d, "io_error", detail);
		else {
			d->pairing.handle = r->handle;
			if (btmgr_authenticate_start(d->last.adapter.node,
			    r->handle) < 0)
				abandon_pairing(d, "io_error",
				    "could not request authentication");
			else
				syslog(LOG_INFO, "authentication requested, "
				    "handle %u", r->handle);
		}
	}

	/* D1.13. From the pages sent, as the client or the D1.10 call that asked can be gone by now. */
	if (r->kind == LISTEN_CONNECTION_COMPLETE && take_sent_page(d, &r->address) && r->status == 0 &&
	    d->store != NULL && audio_type(store_type(d->store, (const uint8_t *)&r->address)))
		start_link_check(d, &r->address, r->handle);

	if (r->kind == LISTEN_DISCONNECTION_COMPLETE && r->status == 0) {
		check = find_link_check(d, r->handle);
		if (check != NULL) {
			if (!check->failed)
				fail_waiting_audio(d, &check->address, "the link was lost during the key check");
			memset(check, 0, sizeof(*check));
		}
	}

	/* D1.10: the call that is out has ended. A page to the next device would starve the audio of one that answered. */
	if (r->kind == LISTEN_CONNECTION_COMPLETE && call_is_out(d, &r->address)) {
		if (r->status == 0)
			d->call_next = d->call_count;
		call_next_audio(d);
	}

	/*
	 * Loop, because more than one request can be waiting on the same
	 * device: two clients, or one client retrying. A single
	 * Connection_Complete is the answer to all of them, so fan it out.
	 * Answering only the first would leave the rest to time out twenty
	 * seconds later with "timeout" even though the connection succeeded.
	 */
	for (;;) {
		if (r->kind == LISTEN_CONNECTION_COMPLETE)
			f = inflight_take(&d->pending, INFLIGHT_CONNECT,
			    &r->address);
		else
			f = inflight_take_handle(&d->pending,
			    INFLIGHT_DISCONNECT, r->handle);

		if (f == NULL)
			break;	/* nobody left waiting on this one */

		/* A client may have disconnected while we waited. */
		if (!client_alive(d, f->client))
			continue;

		if (r->status != 0)
			reply(d, f->client, proto_error(f->id,
			    r->kind == LISTEN_CONNECTION_COMPLETE &&
			    r->status == HCI_STATUS_PAGE_TIMEOUT ? "no_answer" :
			    "io_error", detail));
		else if (r->kind == LISTEN_CONNECTION_COMPLETE && d->store != NULL &&
		    audio_type(store_type(d->store, (const uint8_t *)&r->address)))
			hold_for_audio(d, f->client, f->id, &r->address);
		else
			reply(d, f->client, proto_ok(f->id));
	}
}

/*
 * A6 steps 1 to 5. pairing_begin does 1 to 4 and parks; this then issues
 * Create_Connection, which is step 5 and the thing no caller was doing.
 */
static void
do_pair(struct daemon *d, struct client *c, const struct proto_cmd *cmd)
{
	int	 i;

	if (!cmd->has_address) {
		reply(d, c, proto_error(cmd->id, "bad_address",
		    "pair requires address"));
		return;
	}

	/* A6.7 first: the most useful answer, and no name lookup for nothing. */
	if (pairing_is_paired(&d->paths, (const uint8_t *)&cmd->address)) {
		reply(d, c, proto_error(cmd->id, "already_paired",
		    "the device is already paired; remove it first"));
		return;
	}

	/*
	 * Create_Connection on an open link produces no Connection_Complete at
	 * all, so step 5 would wait out the whole timeout and then blame a
	 * missing key. Being connected is not being paired: see B5.2.
	 */
	for (i = 0; i < d->last.nconns; i++) {
		if (bdaddr_same(&d->last.conns[i].bdaddr, &cmd->address)) {
			reply(d, c, proto_error(cmd->id, "busy",
			    "already connected; disconnect before pairing"));
			return;
		}
	}

	if (d->scan_status_until != 0) {
		reply(d, c, proto_error(cmd->id, "busy",
		    "a scan change is waiting for the controller"));
		return;
	}
	/* A page during an inquiry can miss the device. */
	if (d->scanning) {
		reply(d, c, proto_error(cmd->id, "busy", "a scan is running; stop it first"));
		return;
	}
	memset(&d->pair_naming, 0, sizeof(d->pair_naming));
	d->pair_naming.active = 1;
	d->pair_naming.client = c;
	d->pair_naming.id = cmd->id;
	bdaddr_copy(&d->pair_naming.address, &cmd->address);
	if (cmd->has_device_name) {
		d->pair_naming.has_name = 1;
		(void)strlcpy(d->pair_naming.name, cmd->device_name,
		    sizeof(d->pair_naming.name));
	}
	if (cmd->has_pin) {
		d->pair_naming.has_pin = 1;
		(void)strlcpy(d->pair_naming.pin, cmd->pin,
		    sizeof(d->pair_naming.pin));
	}

	/* A6 step 1. The class comes only from an inquiry, so a device no scan has seen gets one first. */
	if (seen_type(d, (const uint8_t *)&cmd->address) == NULL)
		start_pair_inquiry(d);
	else
		name_then_pair(d);
}

/* The client's name, else the scan's, else ask the device. */
static void
name_then_pair(struct daemon *d)
{
	const char	*name = seen_name(d, (const uint8_t *)&d->pair_naming.address);

	if (d->pair_naming.has_name || name != NULL)
		finish_pair_naming(d, name);
	else
		ask_next_name(d);
}

/* The controller runs one of these at a time, so a name request still out goes first. */
static void
start_pair_inquiry(struct daemon *d)
{
	d->pair_naming.inquiring = 1;
	if (d->naming_until != 0) {
		d->pair_naming.inquiry_waiting = 1;
		d->pair_naming.inquiry_until = d->naming_until + PAIR_INQUIRY_SEC + SCAN_MARGIN_SEC;
		return;
	}
	send_pair_inquiry(d);
}

static void
send_pair_inquiry(struct daemon *d)
{
	d->pair_naming.inquiry_waiting = 0;
	d->pair_naming.inquiry_until = now_mono() + PAIR_INQUIRY_SEC + SCAN_MARGIN_SEC;
	if (btmgr_inquiry_start(d->last.adapter.node, PAIR_INQUIRY_SEC) < 0)
		fail_pair_naming(d, "io_error", "could not start the inquiry");
}

/* A name request ended: a waiting pair inquiry goes next, else the next name. */
static void
name_request_done(struct daemon *d)
{
	if (d->pair_naming.inquiry_waiting)
		send_pair_inquiry(d);
	else
		ask_next_name(d);
}

/* The device answered the pair's inquiry. A page sent before the cancel completes can miss it. */
static void
pair_inquiry_found(struct daemon *d)
{
	d->pair_naming.found = 1;
	if (btmgr_inquiry_cancel(d->last.adapter.node) < 0)
		fail_pair_naming(d, "io_error", "could not stop the inquiry");
}

/* The inquiry is over and the device was found, so its class is known. */
static void
pair_inquiry_done(struct daemon *d)
{
	d->pair_naming.inquiring = 0;
	d->pair_naming.found = 0;
	name_then_pair(d);
}

static void
do_remove(struct daemon *d, struct client *c, const struct proto_cmd *cmd)
{
	struct pair_ops		 ops = pair_ops_for(d);
	struct pair_report	 report;
	int			 i;

	if (!cmd->has_address) {
		reply(d, c, proto_error(cmd->id, "bad_address",
		    "remove requires address"));
		return;
	}
	if (!pairing_is_paired(&d->paths, (const uint8_t *)&cmd->address)) {
		reply(d, c, proto_error(cmd->id, "not_found",
		    "the device is not paired"));
		return;
	}
	for (i = 0; i < d->last.nconns; i++) {
		if (bdaddr_same(&d->last.conns[i].bdaddr, &cmd->address)) {
			reply(d, c, proto_error(cmd->id, "busy",
			    "the device is connected; disconnect first"));
			return;
		}
	}
	if (inflight_has(&d->pending, INFLIGHT_CONNECT, &cmd->address) || call_is_out(d, &cmd->address)) {
		reply(d, c, proto_error(cmd->id, "busy",
		    "the device is connecting; try again later"));
		return;
	}

	switch (pairing_remove(&d->paths, &ops, (const uint8_t *)&cmd->address,
	    cmd->has_force && cmd->force, &report)) {
	case PAIR_DONE:
		load_store(d);
		d->dirty = 1;
		syslog(LOG_INFO, "device removed by uid %d%s", (int)c->uid,
		    cmd->has_force && cmd->force ? ", forced" : "");
		reply(d, c, proto_ok(cmd->id));
		return;
	case PAIR_REFUSED:
		reply(d, c, proto_error(cmd->id, "not_permitted", report.detail));
		return;
	default:
		reply(d, c, proto_error(cmd->id, "io_error",
		    report.detail[0] != '\0' ? report.detail : NULL));
		return;
	}
}

/* A6 from step 1. name may be NULL, which falls back to the address (A7.4). */
static void
start_pairing(struct daemon *d, struct client *c, int id,
    const bdaddr_t *address, const char *name, const char *pin)
{
	struct pair_ops		 ops = pair_ops_for(d);
	struct pair_report	 report;
	enum pair_result	 r;

	r = pairing_begin(&d->paths, &ops, (const uint8_t *)address, name, pin,
	    &d->pairing.state, &report);

	switch (r) {
	case PAIR_NO_HCSECD:
		reply(d, c, proto_error(id, "hcsecd_unavailable",
		    report.detail));
		return;
	case PAIR_REFUSED:
		reply(d, c, proto_error(id, "not_permitted", report.detail));
		return;
	case PAIR_ALREADY_PAIRED:
		reply(d, c, proto_error(id, "already_paired", report.detail));
		return;
	case PAIR_ERROR:
		reply(d, c, proto_error(id, "hcsecd_config_error",
		    report.detail[0] != '\0' ? report.detail : NULL));
		return;
	case PAIR_PARKED:
		break;
	default:
		reply(d, c, proto_error(id, "io_error", NULL));
		return;
	}

	d->pairing.client = c;
	d->pairing.id = id;
	d->pairing.deadline = now_mono() + PAIRING_TIMEOUT_SEC;
	if (name != NULL)
		(void)strlcpy(d->pairing.name, name, sizeof(d->pairing.name));
	else
		d->pairing.name[0] = '\0';
	d->pairing.type = seen_type(d, (const uint8_t *)address);
	if (d->pairing.type == NULL)
		d->pairing.type = btmgr_type_name(BTMGR_TYPE_UNKNOWN);

	/* Step 5. A6.1: only now, with the block on disk and hcsecd reloaded. */
	if (btmgr_connect_start(d->last.adapter.node, address) < 0) {
		int	 saved = errno;

		/* B3.2 allows one reply, and abandon_pairing sends its own. */
		d->pairing.client = NULL;
		abandon_pairing(d, "io_error",
		    "could not start the connection");
		reply(d, c, proto_error(id, "io_error", strerror(saved)));
		return;
	}

	/* The reply comes from finish_pairing() when the key arrives. */
	syslog(LOG_INFO, "pairing started by uid %d", (int)c->uid);
}

/* The name request in flight will not answer: move on without its name. */
static void
naming_failed(struct daemon *d)
{

	d->naming_until = 0;
	if (d->pair_naming.active && memcmp(&d->pair_naming.address,
	    d->naming_address, BTMGR_ADDRESS_LEN) == 0)
		fail_pair_naming(d, "io_error", "the device did not answer; turn it on and put it in pairing mode");
	else
		name_request_done(d);
}

/* The device to pair answered: pair it, under the client's name if it gave one. */
static void
finish_pair_naming(struct daemon *d, const char *name)
{
	struct pair_naming	 waiting = d->pair_naming;

	memset(&d->pair_naming, 0, sizeof(d->pair_naming));
	if (!client_alive(d, waiting.client))
		return;

	start_pairing(d, waiting.client, waiting.id, &waiting.address,
	    waiting.has_name ? waiting.name : name, waiting.has_pin ? waiting.pin : NULL);
}

/* The device to pair did not answer, so nothing is written. */
static void
fail_pair_naming(struct daemon *d, const char *code, const char *detail)
{
	struct pair_naming	 waiting = d->pair_naming;

	memset(&d->pair_naming, 0, sizeof(d->pair_naming));
	syslog(LOG_INFO, "pairing abandoned: %s", detail);
	if (client_alive(d, waiting.client))
		reply(d, waiting.client, proto_error(waiting.id, code, detail));
	ask_next_name(d);
}

/* A request outlived its deadline without a completion. */
static void
on_expired(const struct inflight *f, void *arg)
{
	struct daemon	*d = arg;

	if (!client_alive(d, f->client))
		return;

	/* Without devd, the device can be there unannounced. */
	if (f->kind == INFLIGHT_AUDIO) {
		if (audio_ready(d, &f->address)) {
			reply(d, f->client, proto_ok(f->id));
			announce_audio(d, audio_find(&d->audio, &f->address));
		} else
			reply(d, f->client, proto_error(f->id, "audio_unavailable",
			    "virtual_oss did not create its device"));
		return;
	}

	reply(d, f->client, proto_error(f->id, "timeout",
	    "no completion from the controller"));
}

/* A8.5. The reply comes from finish_power_change() once the script exits. */
static void
do_set_power(struct daemon *d, struct client *c, const struct proto_cmd *cmd)
{

	if (!cmd->has_on) {
		reply(d, c, proto_error(cmd->id, "bad_json",
		    "set_power requires on"));
		return;
	}
	/* A8.5.3 wins over every other refusal; powered is stale meanwhile. */
	if (power_change_running(d)) {
		reply(d, c, proto_error(cmd->id, "busy",
		    "a power change is running"));
		return;
	}
	if (!d->last.adapter_present) {
		reply(d, c, proto_error(cmd->id, "no_adapter", NULL));
		return;
	}
	/* A8.5.2 before B4.7: no change is not a teardown. */
	if (cmd->on == d->last.powered) {
		reply(d, c, proto_ok(cmd->id));
		return;
	}
	if (d->pairing.state.active || d->pair_naming.active) {
		reply(d, c, proto_error(cmd->id, "busy",
		    "a pairing is in progress"));
		return;
	}

	syslog(LOG_INFO, "power %s requested by uid %d",
	    cmd->on ? "on" : "off", (int)c->uid);

	d->power_client = c;
	d->power_id = cmd->id;
	if (start_power_change(d, cmd->on) < 0) {
		d->power_client = NULL;
		reply(d, c, proto_error(cmd->id, "io_error", strerror(errno)));
	}
}

/* Runs service bluetooth stop or start for the unit, without waiting. */
static int
start_power_change(struct daemon *d, int on)
{
	posix_spawn_file_actions_t	 actions;
	posix_spawnattr_t		 attributes;
	struct kevent			 change;
	char				 unit[HCI_DEVNAME_SIZE];
	char				*argv[5];
	char				*envp[2];
	size_t				 length;
	pid_t				 pid;
	int				 error;

	/* The script takes the unit, ubt0, not the node, ubt0hci. */
	length = strlen(d->last.adapter.node);
	if (length <= 3 ||
	    strcmp(d->last.adapter.node + length - 3, "hci") != 0) {
		errno = EINVAL;
		return (-1);
	}
	memcpy(unit, d->last.adapter.node, length - 3);
	unit[length - 3] = '\0';

	/* posix_spawn() takes char *, but never writes through it. */
	argv[0] = (char *)"service";
	argv[1] = (char *)"bluetooth";
	argv[2] = (char *)(on ? "start" : "stop");
	argv[3] = unit;
	argv[4] = NULL;
	envp[0] = (char *)"PATH=/sbin:/bin:/usr/sbin:/usr/bin";
	envp[1] = NULL;

	/* Returns an error number rather than setting errno. */
	error = posix_spawn_file_actions_init(&actions);
	if (error != 0) {
		errno = error;
		return (-1);
	}
	error = posix_spawnattr_init(&attributes);
	if (error != 0) {
		posix_spawn_file_actions_destroy(&actions);
		errno = error;
		return (-1);
	}

	/* Its own group, so A8.5.7 can kill hccontrol along with it. */
	error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
	if (error == 0)
		error = posix_spawnattr_setpgroup(&attributes, 0);
	if (error == 0)
		error = posix_spawn_file_actions_addopen(&actions, 0,
		    "/dev/null", O_RDONLY, 0);
	if (error == 0)
		error = posix_spawn_file_actions_addopen(&actions, 1,
		    "/dev/null", O_WRONLY, 0);
	if (error == 0)
		error = posix_spawn_file_actions_adddup2(&actions, 1, 2);
	/* The HCI listener is not close-on-exec, hccontrol must not get it. */
	if (error == 0)
		error = posix_spawn_file_actions_addclosefrom_np(&actions, 3);
	if (error == 0)
		error = posix_spawn(&pid, "/usr/sbin/service", &actions,
		    &attributes, argv, envp);
	posix_spawnattr_destroy(&attributes);
	posix_spawn_file_actions_destroy(&actions);
	if (error != 0) {
		errno = error;
		return (-1);
	}

	d->power_pid = pid;
	d->power_until = now_mono() + POWER_TIMEOUT_SEC;

	EV_SET(&change, (uintptr_t)pid, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0,
	    &tag_power);
	/* NOTE_EXIT also catches a child that has already exited. */
	if (kevent(d->kq, &change, 1, NULL, 0, NULL) < 0) {
		error = errno;
		(void)kill(-pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		d->power_pid = 0;
		d->power_until = 0;
		errno = error;
		return (-1);
	}

	return (0);
}

static void
finish_power_change(struct daemon *d, int status)
{
	int	succeeded;

	succeeded = status != -1 && WIFEXITED(status) &&
	    WEXITSTATUS(status) == 0;
	syslog(LOG_INFO, "power change %s", succeeded ? "done" : "failed");

	if (d->power_client != NULL)
		reply(d, d->power_client, succeeded ? proto_ok(d->power_id) :
		    proto_error(d->power_id, "io_error",
		    "service bluetooth failed"));

	d->power_pid = 0;
	d->power_client = NULL;
	d->power_until = 0;

	/* Now, not at the end of the pass: a later request reads powered. */
	reconcile(d);
}

/* A8.5.7. Busy until the killed child has really exited. */
static void
expire_power_change(struct daemon *d)
{

	syslog(LOG_ERR, "power change still running after %d s, killing it",
	    POWER_TIMEOUT_SEC);
	(void)kill(-d->power_pid, SIGKILL);

	if (d->power_client != NULL)
		reply(d, d->power_client, proto_error(d->power_id, "timeout",
		    "service bluetooth did not finish"));

	d->power_reaping = d->power_pid;
	d->power_pid = 0;
	d->power_client = NULL;
	d->power_until = 0;
}

static int
power_change_running(const struct daemon *d)
{

	return (d->power_pid != 0 || d->power_reaping != 0);
}

static int
is_connected(const struct daemon *d, const bdaddr_t *address)
{
	int	conn_index;

	for (conn_index = 0; conn_index < d->last.nconns; conn_index++) {
		if (bdaddr_same(&d->last.conns[conn_index].bdaddr, address))
			return (1);
	}
	return (0);
}

/* D1.3 and D1.5: a virtual_oss for each connected audio device, and none for the rest. */
static void
sync_audio(struct daemon *d)
{
	struct audio_stream	*stream;
	const bdaddr_t		*address;
	const char		*alias;
	int			 stream_index, conn_index;

	for (stream_index = 0; stream_index < AUDIO_MAX; stream_index++) {
		stream = &d->audio.streams[stream_index];
		if (!stream->used || is_connected(d, &stream->address))
			continue;
		if (stream->pid == 0)
			audio_forget(stream);
		else if (!stream->stopping) {
			syslog(LOG_INFO, "stopping virtual_oss for %s", stream->alias);
			audio_stop(stream);
		}
	}

	if (d->store == NULL)
		return;

	for (conn_index = 0; conn_index < d->last.nconns; conn_index++) {
		address = &d->last.conns[conn_index].bdaddr;
		if (!d->last.conns[conn_index].acl || audio_find(&d->audio, address) != NULL)
			continue;
		if (!audio_type(store_type(d->store, (const uint8_t *)address)))
			continue;
		if (link_check_waits(d, address))
			continue;
		alias = store_alias(d->store, (const uint8_t *)address);
		if (alias != NULL)
			start_audio(d, address, alias);
	}
}

static void
start_audio(struct daemon *d, const bdaddr_t *address, const char *alias)
{
	struct audio_stream	*stream;
	struct kevent		 change;
	pid_t			 pid;
	int			 log_fd;

	stream = audio_free_entry(&d->audio);
	if (stream == NULL) {
		syslog(LOG_ERR, "no room to start virtual_oss for %s", alias);
		answer_audio(d, address, "too many audio devices are connected");
		return;
	}

	pid = audio_spawn(alias, &log_fd);
	if (pid < 0) {
		syslog(LOG_ERR, "could not start virtual_oss for %s: %m", alias);
		answer_audio(d, address, "could not start virtual_oss");
		return;
	}

	/* NOTE_EXIT also catches a child that has already exited. */
	EV_SET(&change, (uintptr_t)pid, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, &tag_audio);
	if (kevent(d->kq, &change, 1, NULL, 0, NULL) < 0) {
		syslog(LOG_ERR, "kevent add virtual_oss: %m");
		(void)close(log_fd);
		(void)kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		answer_audio(d, address, "could not start virtual_oss");
		return;
	}

	/* Its output is only for the log, so virtual_oss runs without it. */
	if (kq_add(d->kq, (uintptr_t)log_fd, EVFILT_READ, &tag_audio_log) < 0) {
		syslog(LOG_WARNING, "kevent add virtual_oss output: %m");
		(void)close(log_fd);
		log_fd = -1;
	}

	stream->used = 1;
	bdaddr_copy(&stream->address, address);
	strlcpy(stream->alias, alias, sizeof(stream->alias));
	stream->pid = pid;
	stream->stopping = 0;
	stream->hang_up = 0;
	stream->hang_up_at = 0;
	stream->log_fd = log_fd;
	stream->log_length = 0;
	syslog(LOG_INFO, "started virtual_oss for %s, pid %d", alias, (int)pid);
}

/*
 * D1.13: ask for the authentication of a link this side opened. A device that calls in asks for it itself.
 * hcsecd answers with the stored key, and on_completion() gets the result.
 */
static void
start_link_check(struct daemon *d, const bdaddr_t *address, uint16_t handle)
{
	struct link_check	*check;
	int			 check_index;

	/* One with this handle is left from a link that is gone. */
	check = find_link_check(d, handle);
	for (check_index = 0; check == NULL && check_index < LINK_CHECKS_MAX; check_index++)
		if (!d->link_checks[check_index].used)
			check = &d->link_checks[check_index];
	if (check == NULL) {
		syslog(LOG_ERR, "no room for a key check, handle %u; hanging up", handle);
		(void)btmgr_disconnect_start(d->last.adapter.node, handle, BTMGR_REASON_USER);
		return;
	}

	memset(check, 0, sizeof(*check));
	check->used = 1;
	bdaddr_copy(&check->address, address);
	check->handle = handle;
	check->until = now_mono() + LINK_CHECK_SEC;

	if (btmgr_authenticate_start(d->last.adapter.node, handle) < 0) {
		/* Expired at once, so the tick fails it, after on_completion() has parked the connect for the audio. */
		syslog(LOG_WARNING, "could not request the key check: %m");
		check->until = now_mono();
		return;
	}
	syslog(LOG_INFO, "key check requested, handle %u", handle);
}

static struct link_check *
find_link_check(struct daemon *d, uint16_t handle)
{
	int	check_index;

	for (check_index = 0; check_index < LINK_CHECKS_MAX; check_index++)
		if (d->link_checks[check_index].used && d->link_checks[check_index].handle == handle)
			return (&d->link_checks[check_index]);

	return (NULL);
}

static int
link_check_waits(const struct daemon *d, const bdaddr_t *address)
{
	int	check_index;

	for (check_index = 0; check_index < LINK_CHECKS_MAX; check_index++)
		if (d->link_checks[check_index].used && bdaddr_same(&d->link_checks[check_index].address, address))
			return (1);

	return (0);
}

/*
 * The check got no answer, or the link of one that failed is still up. Looked up again before a second hang-up,
 * as the controller can give the handle of a link that is gone to a new one.
 */
static void
expire_link_check(struct daemon *d, struct link_check *check)
{
	int	conn_index;

	if (!check->failed) {
		fail_link_check(d, check, "the key check got no answer");
		return;
	}

	for (conn_index = 0; conn_index < d->last.nconns; conn_index++)
		if (d->last.conns[conn_index].handle == check->handle &&
		    bdaddr_same(&d->last.conns[conn_index].bdaddr, &check->address))
			break;
	if (conn_index == d->last.nconns) {
		memset(check, 0, sizeof(*check));
		return;
	}
	fail_link_check(d, check, "the link is still up");
}

/* The entry stays until the link has gone, so no audio starts on it meanwhile. */
static void
fail_link_check(struct daemon *d, struct link_check *check, const char *detail)
{

	syslog(LOG_WARNING, "key check failed, handle %u: %s", check->handle, detail);
	check->failed = 1;
	check->until = now_mono() + LINK_CHECK_SEC;
	if (btmgr_disconnect_start(d->last.adapter.node, check->handle, BTMGR_REASON_USER) < 0)
		syslog(LOG_WARNING, "could not send the disconnect: %m");

	fail_waiting_audio(d, &check->address, detail);
}

/* D1.13: the connects to a device whose key check did not pass. */
static void
fail_waiting_audio(struct daemon *d, const bdaddr_t *address, const char *detail)
{
	struct inflight	*waiting;

	while ((waiting = inflight_take(&d->pending, INFLIGHT_AUDIO, address)) != NULL)
		if (client_alive(d, waiting->client))
			reply(d, waiting->client, proto_error(waiting->id, "io_error", detail));
}

/*
 * D1.12: the virtual_oss of a device a client disconnects exited HANG_UP_WAIT_SEC ago, so the Disconnect goes
 * out. A link that dropped by itself meanwhile has answered the client through on_completion() already.
 */
static void
hang_up_link(struct daemon *d, const bdaddr_t *address)
{
	struct inflight	*f;
	uint16_t	 handle;
	int		 conn_index, saved;

	for (conn_index = 0; conn_index < d->last.nconns; conn_index++)
		if (bdaddr_same(&d->last.conns[conn_index].bdaddr, address))
			break;
	if (conn_index == d->last.nconns || !d->last.powered)
		return;

	handle = d->last.conns[conn_index].handle;
	if (btmgr_disconnect_start(d->last.adapter.node, handle, BTMGR_REASON_USER) == 0)
		return;

	saved = errno;
	syslog(LOG_WARNING, "could not send the disconnect: %m");
	while ((f = inflight_take_handle(&d->pending, INFLIGHT_DISCONNECT, handle)) != NULL)
		if (client_alive(d, f->client))
			reply(d, f->client, proto_error(f->id, "io_error", strerror(saved)));
}

static void
finish_audio(struct daemon *d, pid_t pid, int status)
{
	struct audio_stream	*stream;

	stream = audio_find_pid(&d->audio, pid);
	if (stream == NULL)
		return;

	if (stream->announced) {
		broadcast_audio(d, "audio_removed", stream);
		stream->announced = 0;
	}

	if (stream->stopping && stream->hang_up) {
		/*
		 * D1.12. The entry is kept until the link goes, so sync_audio() starts no other on a link
		 * about to drop; it forgets the entry then, with whatever still waits in it.
		 */
		syslog(LOG_INFO, "virtual_oss for %s stopped; the link goes in %d s", stream->alias,
		    HANG_UP_WAIT_SEC);
		stream->pid = 0;
		stream->stopping = 0;
		stream->hang_up_at = now_mono() + HANG_UP_WAIT_SEC;
	} else if (stream->stopping) {
		syslog(LOG_INFO, "virtual_oss for %s stopped", stream->alias);
		audio_forget(stream);
	} else {
		/* Kept until the link goes, so it is not restarted on every pass. */
		if (WIFSIGNALED(status))
			syslog(LOG_ERR, "virtual_oss for %s killed by signal %d (%s)",
			    stream->alias, WTERMSIG(status), strsignal(WTERMSIG(status)));
		else
			syslog(LOG_ERR, "virtual_oss for %s exited, status %d", stream->alias,
			    WIFEXITED(status) ? WEXITSTATUS(status) : -1);
		answer_audio(d, &stream->address, "virtual_oss exited");
		stream->pid = 0;
	}

	/* A link that came back while it was stopping needs a new one. */
	d->dirty = 1;
}

/* D1.11: a virtual_oss that is still closing holds the device names the next daemon's one needs. */
static void
stop_all_audio(struct daemon *d)
{
	const struct timespec	 poll_pause = { 0, AUDIO_EXIT_POLL_MS * 1000000L };
	struct audio_stream	*stream;
	int			 stream_index, waited_ms;

	for (stream_index = 0; stream_index < AUDIO_MAX; stream_index++) {
		if (d->audio.streams[stream_index].used && d->audio.streams[stream_index].pid != 0)
			audio_stop(&d->audio.streams[stream_index]);
	}

	for (stream_index = 0; stream_index < AUDIO_MAX; stream_index++) {
		stream = &d->audio.streams[stream_index];
		if (!stream->used || stream->pid == 0)
			continue;

		/* waitpid gives 0 while the child still runs. */
		for (waited_ms = 0; waitpid(stream->pid, NULL, WNOHANG) == 0; waited_ms += AUDIO_EXIT_POLL_MS) {
			if (waited_ms >= AUDIO_EXIT_WAIT_MS) {
				syslog(LOG_WARNING, "virtual_oss for %s did not stop, killing it", stream->alias);
				(void)kill(stream->pid, SIGKILL);
				(void)waitpid(stream->pid, NULL, 0);
				break;
			}
			(void)nanosleep(&poll_pause, NULL);
		}
	}
}

/* D1.10: the paired audio devices, to call one at a time. */
static void
queue_audio_calls(struct daemon *d)
{
	uint8_t	addresses[BTMGR_MAX_DEVICES][BTMGR_ADDRESS_LEN];
	size_t	address_count, address_index;

	d->call_count = 0;
	d->call_next = 0;
	d->call_until = 0;
	if (d->store == NULL)
		return;

	/* The total, which can exceed what fits. */
	address_count = store_addresses(d->store, addresses, BTMGR_MAX_DEVICES);
	if (address_count > BTMGR_MAX_DEVICES)
		address_count = BTMGR_MAX_DEVICES;

	for (address_index = 0; address_index < address_count; address_index++) {
		if (!audio_type(store_type(d->store, addresses[address_index])))
			continue;
		memcpy(d->call_queue[d->call_count], addresses[address_index], BTMGR_ADDRESS_LEN);
		d->call_count++;
	}
}

/* D1.10: the daemon's own call to this device is out. */
static int
call_is_out(const struct daemon *d, const bdaddr_t *address)
{

	return (d->call_until != 0 && bdaddr_same((const bdaddr_t *)d->call_queue[d->call_next - 1], address));
}

/* D1.10: a client's own call comes first. The call that is out ends by itself. */
static void
end_audio_calls(struct daemon *d)
{

	d->call_next = d->call_count;
	d->call_until = 0;
}

/* D1.10: call the next device of the queue. One call at a time, as the controller pages one device at a time. */
static void
call_next_audio(struct daemon *d)
{
	const bdaddr_t	*address;

	d->call_until = 0;
	while (d->call_next < d->call_count) {
		address = (const bdaddr_t *)d->call_queue[d->call_next];
		d->call_next++;

		/* Removed since the queue was made. */
		if (d->store == NULL || !store_has(d->store, (const uint8_t *)address))
			continue;
		/* A client's connect to the same device is the same call. */
		if (is_connected(d, address) || inflight_has(&d->pending, INFLIGHT_CONNECT, address))
			continue;
		/* Out for connect_running() before page_start(), which may hold it for a scan. */
		d->call_until = now_mono() + INFLIGHT_TIMEOUT_SEC;
		if (page_start(d, address) < 0) {
			syslog(LOG_ERR, "could not call an audio device: %m");
			d->call_until = 0;
			continue;
		}
		syslog(LOG_INFO, "calling an audio device, %d of %d", d->call_next, d->call_count);
		return;
	}
}

/* D1.6: connect answers once the virtual_oss device exists. */
static void
hold_for_audio(struct daemon *d, struct client *c, int id, const bdaddr_t *address)
{

	if (audio_ready(d, address))
		reply(d, c, proto_ok(id));
	else if (inflight_add(&d->pending, INFLIGHT_AUDIO, id, c, address, 0, now_mono()) < 0)
		reply(d, c, proto_error(id, "busy", "too many operations in flight"));
}

/* Answers every connect held for address: ok when failure is NULL, else audio_unavailable. */
static void
answer_audio(struct daemon *d, const bdaddr_t *address, const char *failure)
{
	struct inflight	*waiting;

	while ((waiting = inflight_take(&d->pending, INFLIGHT_AUDIO, address)) != NULL) {
		if (!client_alive(d, waiting->client))
			continue;
		if (failure == NULL)
			reply(d, waiting->client, proto_ok(waiting->id));
		else
			reply(d, waiting->client, proto_error(waiting->id, "audio_unavailable", failure));
	}
}

static int
audio_ready(struct daemon *d, const bdaddr_t *address)
{
	struct audio_stream	*stream;
	struct stat		 info;
	char			 path[64];

	stream = audio_find(&d->audio, address);
	if (stream == NULL || stream->pid == 0 || stream->stopping)
		return (0);
	(void)snprintf(path, sizeof(path), "/dev/dsp_%s", stream->alias);
	return (stat(path, &info) == 0);
}

static void
audio_device_created(struct daemon *d, const char *cdev)
{
	struct audio_stream	*stream;

	stream = audio_find_device(&d->audio, cdev);
	if (stream == NULL || stream->pid == 0 || stream->stopping)
		return;
	syslog(LOG_INFO, "/dev/%s is ready", cdev);
	answer_audio(d, &stream->address, NULL);
	announce_audio(d, stream);
}

/* D1.7: a client whose lease starts learns of the devices announced before it. */
static void
replay_audio(struct daemon *d, struct client *c)
{
	const struct audio_stream	*stream;
	char				 device[64];
	int				 stream_index;

	for (stream_index = 0; stream_index < AUDIO_MAX && client_alive(d, c); stream_index++) {
		stream = &d->audio.streams[stream_index];
		if (!stream->used || !stream->announced)
			continue;
		(void)snprintf(device, sizeof(device), "/dev/dsp_%s", stream->alias);
		reply(d, c, proto_audio_event("audio_added", &stream->address, device));
	}
}

static void
announce_audio(struct daemon *d, struct audio_stream *stream)
{

	if (stream == NULL || stream->announced)
		return;
	stream->announced = 1;
	broadcast_audio(d, "audio_added", stream);
}

static void
broadcast_audio(struct daemon *d, const char *event_name, const struct audio_stream *stream)
{
	char	 device[64];
	char	*line;

	(void)snprintf(device, sizeof(device), "/dev/dsp_%s", stream->alias);
	line = proto_audio_event(event_name, &stream->address, device);
	if (line != NULL) {
		broadcast(d, line);
		free(line);
	}
}

/* C3.3. A failed read keeps the cached value. */
static void
apply_detail(struct daemon *d, const struct listen_report *r)
{
	struct btmgr_adapter	*adapter = &d->adapter_cache.adapter;
	int			 bit;

	if (r->opcode == NG_HCI_OPCODE(NG_HCI_OGF_HC_BASEBAND,
	    NG_HCI_OCF_READ_LOCAL_NAME))
		bit = DETAIL_NAME;
	else if (r->opcode == NG_HCI_OPCODE(NG_HCI_OGF_HC_BASEBAND,
	    NG_HCI_OCF_READ_SCAN_ENABLE))
		bit = DETAIL_SCAN;
	else if (r->opcode == NG_HCI_OPCODE(NG_HCI_OGF_HC_BASEBAND,
	    NG_HCI_OCF_READ_UNIT_CLASS))
		bit = DETAIL_CLASS;
	else
		return;

	if ((d->details_pending & bit) == 0)
		return;
	d->details_pending &= ~bit;
	if (d->details_pending == 0)
		d->details_until = 0;

	if (r->status != 0)
		return;

	if (bit == DETAIL_NAME)
		memcpy(adapter->name, r->name, sizeof(adapter->name));
	else if (bit == DETAIL_SCAN) {
		adapter->inquiry_scan = (r->scan_enable & 0x01) ? 1 : 0;
		adapter->page_scan = (r->scan_enable & 0x02) ? 1 : 0;
	} else
		memcpy(adapter->devclass, r->device_class,
		    sizeof(adapter->devclass));

	d->dirty = 1;
}

/* Out of memory, the store already loaded is kept. */
static void
load_store(struct daemon *d)
{
	struct store	*store;

	store = store_load(&d->paths);
	if (store == NULL)
		return;

	store_free(d->store);
	d->store = store;
	reconcile(d);
}

/* Full, it overwrites the oldest entry. */
static void
remember_seen(struct daemon *d, const struct listen_report *r)
{
	struct seen_device	*entry = NULL;
	char			 name[BTMGR_NAME_SIZE];
	int			 i;

	for (i = 0; i < d->seen_count; i++)
		if (memcmp(d->seen[i].address, &r->address, BTMGR_ADDRESS_LEN) == 0)
			entry = &d->seen[i];

	if (entry == NULL) {
		entry = &d->seen[d->seen_next];
		d->seen_next = (d->seen_next + 1) % SEEN_MAX;
		if (d->seen_count < SEEN_MAX)
			d->seen_count++;
		memset(entry, 0, sizeof(*entry));
		memcpy(entry->address, &r->address, BTMGR_ADDRESS_LEN);
	} else if (entry->name[0] == '\0') {
		/* Seen again with no name yet: worth another round. */
		entry->name_tries = 0;
	}

	/* An Extended Inquiry Result names the device, so B7.3 skips it. */
	if (r->name[0] != '\0' &&
	    btmgr_sanitise_utf8(r->name, name, sizeof(name)) == 0 &&
	    btmgr_sanitise_display(name, name, sizeof(name)) == 0 &&
	    name[0] != '\0')
		(void)strlcpy(entry->name, name, sizeof(entry->name));

	/* The inquiry of a pair request is not a scan. */
	if (d->scanning)
		entry->found_in_scan = d->scan_number;
	memcpy(entry->device_class, r->device_class, NG_HCI_CLASS_SIZE);
	entry->page_scan_rep_mode = r->page_scan_rep_mode;
	entry->page_scan_mode = r->page_scan_mode;
	/* Bit 15 tells the controller the offset is valid. */
	entry->clock_offset = r->clock_offset | 0x8000;
}

/* NULL for a device no inquiry has found. */
static const struct seen_device *
find_seen(const struct daemon *d, const uint8_t *address)
{
	int	i;

	for (i = 0; i < d->seen_count; i++)
		if (memcmp(d->seen[i].address, address, BTMGR_ADDRESS_LEN) == 0)
			return (&d->seen[i]);

	return (NULL);
}

/* NULL for a device no scan has named. */
static const char *
seen_name(const struct daemon *d, const uint8_t *address)
{
	int	i;

	for (i = 0; i < d->seen_count; i++)
		if (memcmp(d->seen[i].address, address, BTMGR_ADDRESS_LEN) == 0 &&
		    d->seen[i].name[0] != '\0')
			return (d->seen[i].name);

	return (NULL);
}

/*
 * B7.3. One request at a time; the answer or the tick asks for the next. A
 * waiting pair goes first, even during a scan.
 */
static void
ask_next_name(struct daemon *d)
{
	struct seen_device	*entry, *candidate;
	int			 seen_index;

	if (d->naming_until != 0 || d->pair_naming.inquiring)
		return;

	if (d->pair_naming.active && !d->pair_naming.asked) {
		/* The inquiry's paging values; the defaults can miss the device. */
		const struct seen_device *seen = find_seen(d, (const uint8_t *)&d->pair_naming.address);

		d->pair_naming.asked = 1;
		memcpy(d->naming_address, &d->pair_naming.address,
		    BTMGR_ADDRESS_LEN);
		d->naming_until = now_mono() + NAME_TIMEOUT_SEC;
		/* Expired at once, so the tick finishes it, outside this call chain. */
		if (btmgr_remote_name_start(d->last.adapter.node, &d->pair_naming.address,
		    seen != NULL ? seen->page_scan_rep_mode : NG_HCI_SCAN_REP_MODE0,
		    seen != NULL ? seen->page_scan_mode : NG_HCI_MANDATORY_PAGE_SCAN_MODE,
		    seen != NULL ? seen->clock_offset : 0) < 0) {
			syslog(LOG_INFO, "remote name request: %m");
			d->naming_until = now_mono();
		}
		return;
	}

	if (!d->last.powered || d->scanning || d->pairing.state.active)
		return;

	/* The nameless device asked the fewest times goes next. */
	entry = NULL;
	for (seen_index = 0; seen_index < d->seen_count; seen_index++) {
		candidate = &d->seen[seen_index];
		if (candidate->name[0] != '\0' || candidate->name_tries >= NAME_TRIES_MAX)
			continue;
		/* B7.3: only the devices the last scan found. */
		if (candidate->found_in_scan == 0 || candidate->found_in_scan != d->scan_number)
			continue;
		if (entry == NULL || candidate->name_tries < entry->name_tries)
			entry = candidate;
	}
	if (entry == NULL)
		return;

	entry->name_tries++;
	memcpy(d->naming_address, entry->address, BTMGR_ADDRESS_LEN);
	d->naming_until = now_mono() + NAME_TIMEOUT_SEC;
	if (btmgr_remote_name_start(d->last.adapter.node, (const bdaddr_t *)entry->address,
	    entry->page_scan_rep_mode, entry->page_scan_mode, entry->clock_offset) < 0) {
		/* Expired at once, so the tick moves on to the next device. */
		syslog(LOG_INFO, "remote name request: %m");
		d->naming_until = now_mono();
	}
}

static void
apply_remote_name(struct daemon *d, const struct listen_report *r)
{
	struct seen_device	*entry = NULL;
	char			 name[BTMGR_NAME_SIZE];
	char			*line;
	int			 i, resolved;

	if (d->naming_until == 0 ||
	    memcmp(d->naming_address, &r->address, BTMGR_ADDRESS_LEN) != 0)
		return;
	d->naming_until = 0;

	resolved = r->status == 0 && r->name[0] != '\0' &&
	    btmgr_sanitise_utf8(r->name, name, sizeof(name)) == 0 &&
	    btmgr_sanitise_display(name, name, sizeof(name)) == 0 &&
	    name[0] != '\0';

	/* Whoever sent it, an answer for the waiting pair's device is its name. */
	if (d->pair_naming.active &&
	    bdaddr_same(&d->pair_naming.address, &r->address)) {
		if (r->status != 0) {
			char	 detail[96];

			(void)snprintf(detail, sizeof(detail), "the device did not answer; turn it on and "
			    "put it in pairing mode (status 0x%02x)", r->status);
			fail_pair_naming(d, "io_error", detail);
		} else
			finish_pair_naming(d, resolved ? name : NULL);
		return;
	}

	for (i = 0; i < d->seen_count; i++)
		if (memcmp(d->seen[i].address, &r->address, BTMGR_ADDRESS_LEN) == 0)
			entry = &d->seen[i];

	if (entry != NULL && resolved) {
		(void)strlcpy(entry->name, name, sizeof(entry->name));
		line = proto_device_found_event(&r->address, entry->device_class,
		    btmgr_type_name(btmgr_class_type(entry->device_class)),
		    entry->name);
		broadcast(d, line);
		free(line);
	}

	name_request_done(d);
}

/* NULL for a device none of our scans has seen. */
static const char *
seen_type(const struct daemon *d, const uint8_t *address)
{
	int	i;

	for (i = 0; i < d->seen_count; i++)
		if (memcmp(d->seen[i].address, address, BTMGR_ADDRESS_LEN) == 0)
			return (btmgr_type_name(btmgr_class_type(
			    d->seen[i].device_class)));

	return (NULL);
}

/*
 * Names arrive with the results, not after the scan. Sent before every scan,
 * since an HCI reset clears both. Without it the scan runs in the plain mode.
 */
static void
start_extended_inquiry(struct daemon *d)
{

	if (btmgr_set_event_mask(d->last.adapter.node,
	    NG_HCI_EVMSK_DEFAULT | BTMGR_EVMSK_EXT_INQUIRY_RESULT) < 0 ||
	    btmgr_set_inquiry_mode(d->last.adapter.node,
	    BTMGR_INQUIRY_MODE_EXTENDED) < 0) {
		syslog(LOG_INFO, "extended inquiry: %m; scanning without it");
		return;
	}
	d->scan_extended = 1;
}

/* Back to the mode hccontrol inquiry and bt_devinquiry understand. */
static void
end_extended_inquiry(struct daemon *d)
{

	if (!d->scan_extended)
		return;
	d->scan_extended = 0;
	if (btmgr_set_inquiry_mode(d->last.adapter.node,
	    BTMGR_INQUIRY_MODE_STANDARD) < 0)
		syslog(LOG_WARNING, "could not restore the inquiry mode: %m");
}

/* B4.8. status is the controller's Command_Status, or -1 if none came. */
static void
finish_scan_start(struct daemon *d, int status)
{
	struct client	*c = d->scan_client;
	char		 detail[64];
	int		 id = d->scan_id;

	d->scan_client = NULL;
	d->scan_status_until = 0;

	if (status == 0) {
		d->scanning = 1;
		d->scan_number++;
		d->scan_until = now_mono() + d->scan_duration + SCAN_MARGIN_SEC;
		d->dirty = 1;
		/* B4.13: a connect that came while the start waited could not cancel it. */
		if (connect_running(d) && cancel_scan_for_connect(d, 0) < 0)
			release_held_pages(d, "io_error", "could not stop the scan");
	}

	if (status != 0)
		end_extended_inquiry(d);
	/*
	 * B4.13: no status 0 is not proof that no inquiry runs: Command Disallowed is someone else's, and a
	 * timeout tells nothing. The held connects wait for the cancel's own answer.
	 */
	if (status != 0 && d->held_page_count != 0 && d->last.powered) {
		if (cancel_scan_for_connect(d, 1) < 0)
			release_held_pages(d, "io_error", "could not stop the scan");
	} else if (status < 0 && d->last.powered) {
		/* B4.8. The controller may still accept it; nothing may run unseen. */
		(void)btmgr_inquiry_cancel(d->last.adapter.node);
	}

	if (c == NULL)
		return;

	if (status == 0)
		reply(d, c, proto_ok(id));
	else if (status < 0)
		reply(d, c, proto_error(id, "timeout",
		    "no status from the controller"));
	else if (status == HCI_STATUS_COMMAND_DISALLOWED)
		reply(d, c, proto_error(id, "busy",
		    "another inquiry is running"));
	else {
		(void)snprintf(detail, sizeof(detail),
		    "controller reported status 0x%02x", status);
		reply(d, c, proto_error(id, "io_error", detail));
	}
}

/* B4.9. Command Disallowed means no inquiry ran, so it is stopped too. */
static void
finish_scan_stop(struct daemon *d, int status)
{
	struct client	*c = d->scan_client;
	char		 detail[64];
	int		 id = d->scan_id;
	int		 stopped;

	d->scan_client = NULL;
	d->scan_status_until = 0;
	d->scan_stopping = 0;

	stopped = status == 0 || status == HCI_STATUS_COMMAND_DISALLOWED;
	if (stopped) {
		d->scanning = 0;
		d->scan_until = 0;
		d->dirty = 1;
		end_extended_inquiry(d);
		ask_next_name(d);
	}
	release_held_pages(d, stopped ? NULL : "io_error", "could not stop the scan");

	if (c == NULL)
		return;

	if (stopped)
		reply(d, c, proto_ok(id));
	else if (status < 0)
		reply(d, c, proto_error(id, "timeout",
		    "no status from the controller"));
	else {
		(void)snprintf(detail, sizeof(detail),
		    "controller reported status 0x%02x", status);
		reply(d, c, proto_error(id, "io_error", detail));
	}
}

/* B4.13: a client's connect or a D1.10 call is out. */
static int
connect_running(const struct daemon *d)
{

	return (d->call_until != 0 || inflight_has_kind(&d->pending, INFLIGHT_CONNECT));
}

/*
 * B4.13: many controllers fail a page during an inquiry. finish_scan_stop() answers it. 0 when the cancel is
 * out or a scan change already waits for the controller, -1 with errno when it could not be sent.
 *
 * unsure is for a scan that ended with no word from the controller: the cancel goes out although scanning is
 * false, and its Command_Complete, Command Disallowed included, is the proof that no inquiry runs.
 */
static int
cancel_scan_for_connect(struct daemon *d, int unsure)
{
	int	saved;

	if ((!d->scanning && !unsure) || d->scan_status_until != 0)
		return (0);

	d->scan_client = NULL;
	d->scan_stopping = 1;
	d->scan_status_until = now_mono() + SCAN_STATUS_TIMEOUT_SEC;
	if (btmgr_inquiry_cancel(d->last.adapter.node) < 0) {
		saved = errno;
		syslog(LOG_WARNING, "could not stop the scan for a connect: %m");
		d->scan_status_until = 0;
		d->scan_stopping = 0;
		errno = saved;
		return (-1);
	}

	return (0);
}

/*
 * B4.13: send Create_Connection now, or hold it until the scan has stopped. 0 when it is sent or held, -1 with
 * errno. The caller has already made connect_running() true for it, or does so before the loop runs again.
 */
static int
page_start(struct daemon *d, const bdaddr_t *address)
{
	int	i;

	if (!d->scanning && d->scan_status_until == 0)
		return (send_page(d, address));

	/* A start that still waits for its status is cancelled by finish_scan_start(). */
	if (cancel_scan_for_connect(d, 0) < 0)
		return (-1);

	for (i = 0; i < d->held_page_count; i++)
		if (bdaddr_same(&d->held_pages[i], address))
			return (0);
	if (d->held_page_count == HELD_PAGES_MAX) {
		errno = EBUSY;
		return (-1);
	}
	d->held_pages[d->held_page_count++] = *address;

	return (0);
}

/* A connect that will get no Connection_Complete: answer its clients, and move D1.10 on. */
static void
fail_page(struct daemon *d, const bdaddr_t *address, const char *code, const char *detail)
{
	struct inflight	*f;

	while ((f = inflight_take(&d->pending, INFLIGHT_CONNECT, address)) != NULL)
		if (client_alive(d, f->client))
			reply(d, f->client, proto_error(f->id, code, detail));

	if (call_is_out(d, address))
		call_next_audio(d);
}

/*
 * B4.13: the scan has stopped, so the held connects go out. With code set they cannot, the scan would not stop
 * or the adapter went, and they fail with it instead. Does nothing while a scan still runs.
 */
static void
release_held_pages(struct daemon *d, const char *code, const char *detail)
{
	bdaddr_t	held[HELD_PAGES_MAX];
	int		count, i;

	if (code == NULL && (d->scanning || d->scan_status_until != 0))
		return;

	/* Copied out first: fail_page() can call the next audio device, which may be held in turn. */
	count = d->held_page_count;
	memcpy(held, d->held_pages, sizeof(held));
	d->held_page_count = 0;

	for (i = 0; i < count; i++) {
		/* Its client left, its wait ran out, or a client's connect ended the D1.10 calls. */
		if (!inflight_has(&d->pending, INFLIGHT_CONNECT, &held[i]) && !call_is_out(d, &held[i]))
			continue;

		if (code != NULL)
			fail_page(d, &held[i], code, detail);
		else if (send_page(d, &held[i]) < 0)
			fail_page(d, &held[i], "io_error", strerror(errno));
	}
}

/* Sends Create_Connection, and notes it for the key check of D1.13. 0, or -1 with errno. */
static int
send_page(struct daemon *d, const bdaddr_t *address)
{

	if (btmgr_connect_start(d->last.adapter.node, address) < 0)
		return (-1);

	(void)take_sent_page(d, address);
	/* Full only when the controller left some unanswered; the oldest goes. */
	if (d->sent_page_count == HELD_PAGES_MAX) {
		d->sent_page_count--;
		memmove(&d->sent_pages[0], &d->sent_pages[1], (size_t)d->sent_page_count * sizeof(d->sent_pages[0]));
	}
	d->sent_pages[d->sent_page_count++] = *address;

	return (0);
}

/* 1 when this side called the device, and forgets the call. */
static int
take_sent_page(struct daemon *d, const bdaddr_t *address)
{
	int	page_index;

	for (page_index = 0; page_index < d->sent_page_count; page_index++)
		if (bdaddr_same(&d->sent_pages[page_index], address)) {
			d->sent_page_count--;
			memmove(&d->sent_pages[page_index], &d->sent_pages[page_index + 1],
			    (size_t)(d->sent_page_count - page_index) * sizeof(d->sent_pages[0]));
			return (1);
		}

	return (0);
}

static void
handle_line(struct daemon *d, struct client *c, const char *line, size_t len)
{
	struct proto_cmd	 cmd;
	char			 code[32];
	int			 parsed;
	int			 lease_starts;

	/* Parsed only for the id, per B3.1; not acted on until A5.3 passes. */
	parsed = proto_parse_cmd(line, len, &cmd, code, sizeof(code));

	/*
	 * A5.3, re-checked per command per A9.7. The sender's own uid, not the
	 * one that connected: a root process can pass the socket on.
	 */
	if (!btmgr_session_peer_allowed(c->send_uid, c->send_pid)) {
		syslog(LOG_DEBUG, "refusing uid %d pid %d: not root and not in a GUI session",
		    (int)c->send_uid, (int)c->send_pid);
		reply(d, c, proto_error(cmd.id, "not_permitted",
		    "not root and not in a GUI session"));
		/* A5.3. reply() drops the client itself when the write fails. */
		if (client_alive(d, c))
			drop_client(d, c);
		return;
	}

	lease_starts = c->lease == 0 || now_mono() - c->lease > BTMGR_LEASE_SEC;
	c->lease = now_mono();		/* A5.4 */
	if (lease_starts) {
		replay_audio(d, c);
		if (!client_alive(d, c))
			return;
	}

	if (parsed < 0) {
		reply(d, c, proto_error(cmd.id, code, NULL));
		return;
	}

	if (strcmp(cmd.name, "get_state") == 0) {
		/*
		 * Reply, then push the state itself. The ok says the request
		 * was understood; the event carries the payload, in the same
		 * shape it would arrive unsolicited.
		 */
		reply(d, c, proto_ok(cmd.id));
		if (!client_alive(d, c))
			return;
		reply(d, c, proto_state_event(&d->last));
		return;
	}

	if (strcmp(cmd.name, "set_power") == 0) {
		do_set_power(d, c, &cmd);
		return;
	}

	/* A8.5.6. powered is stale until the script exits. */
	if (power_change_running(d)) {
		reply(d, c, proto_error(cmd.id, "busy",
		    "a power change is running"));
		return;
	}

	if (!d->last.adapter_present) {
		reply(d, c, proto_error(cmd.id, "no_adapter", NULL));
		return;
	}
	if (!d->last.powered) {
		reply(d, c, proto_error(cmd.id, "powered_off", NULL));
		return;
	}

	/* SPEC.md B4.7. A reload now would drop the in-flight pairing. */
	if ((d->pairing.state.active || d->pair_naming.active) &&
	    blocked_while_pairing(cmd.name)) {
		reply(d, c, proto_error(cmd.id, "busy",
		    "a pairing is in progress"));
		return;
	}

	if (strcmp(cmd.name, "pair") == 0) {
		/*
		 * B4.13, before end_audio_calls(): that forgets a D1.10 call the controller is still paging,
		 * and step 5 of A6 would page beside it.
		 */
		if (connect_running(d)) {
			reply(d, c, proto_error(cmd.id, "busy", "a device is connecting; try again when it has"));
			return;
		}
		end_audio_calls(d);
		do_pair(d, c, &cmd);
		return;
	}

	if (strcmp(cmd.name, "remove") == 0) {
		do_remove(d, c, &cmd);
		return;
	}

	if (strcmp(cmd.name, "connect") == 0) {
		if (!cmd.has_address) {
			reply(d, c, proto_error(cmd.id, "bad_address",
			    "connect requires address"));
			return;
		}
		end_audio_calls(d);

		/*
		 * Park the request BEFORE sending, so a completion that
		 * arrives implausibly fast still finds someone waiting.
		 */
		if (inflight_add(&d->pending, INFLIGHT_CONNECT, cmd.id, c,
		    &cmd.address, 0, now_mono()) < 0) {
			reply(d, c, proto_error(cmd.id, "busy",
			    "too many operations in flight"));
			return;
		}

		/* B4.13: held until a running scan has stopped. */
		if (page_start(d, &cmd.address) < 0) {
			int	page_error = errno;

			(void)inflight_take(&d->pending, INFLIGHT_CONNECT,
			    &cmd.address);
			reply(d, c, proto_error(cmd.id, "io_error",
			    strerror(page_error)));
			return;
		}

		/* No reply yet: it comes from on_completion(). */
		syslog(LOG_INFO, "connect requested by uid %d", (int)c->uid);
		return;
	}

	if (strcmp(cmd.name, "disconnect") == 0) {
		struct audio_stream	*stream;
		uint16_t		 handle = 0;
		int			 i, found = 0;

		if (!cmd.has_address) {
			reply(d, c, proto_error(cmd.id, "bad_address",
			    "disconnect requires address"));
			return;
		}

		/* The wire protocol speaks addresses; HCI wants a handle. */
		for (i = 0; i < d->last.nconns; i++) {
			if (bdaddr_same(&d->last.conns[i].bdaddr, &cmd.address)) {
				handle = d->last.conns[i].handle;
				found = 1;
				break;
			}
		}
		if (!found) {
			reply(d, c, proto_error(cmd.id, "not_found",
			    "no connection to that address"));
			return;
		}

		if (inflight_add(&d->pending, INFLIGHT_DISCONNECT, cmd.id, c,
		    &cmd.address, handle, now_mono()) < 0) {
			reply(d, c, proto_error(cmd.id, "busy", NULL));
			return;
		}

		syslog(LOG_INFO, "disconnect requested by uid %d",
		    (int)c->uid);

		/*
		 * D1.12: virtual_oss closes the stream as it exits, which the device must hear before the
		 * link goes. finish_audio() and then the tick send the Disconnect.
		 */
		stream = audio_find(&d->audio, &cmd.address);
		/* A second disconnect during the wait joins it, and the one Disconnect answers both. */
		if (stream != NULL && (stream->pid != 0 || stream->hang_up_at != 0)) {
			if (stream->pid != 0 && !stream->stopping) {
				syslog(LOG_INFO, "stopping virtual_oss for %s", stream->alias);
				audio_stop(stream);
			}
			stream->hang_up = 1;
			return;
		}

		if (btmgr_disconnect_start(d->last.adapter.node, handle,
		    BTMGR_REASON_USER) < 0) {
			(void)inflight_take_handle(&d->pending,
			    INFLIGHT_DISCONNECT, handle);
			reply(d, c, proto_error(cmd.id, "io_error",
			    strerror(errno)));
			return;
		}
		return;
	}

	if (strcmp(cmd.name, "scan") == 0) {
		int	duration;

		if (!cmd.has_action) {
			reply(d, c, proto_error(cmd.id, "bad_json",
			    "scan requires action"));
			return;
		}

		/* B4.8, B4.9 */
		if (d->scan_status_until != 0) {
			reply(d, c, proto_error(cmd.id, "busy",
			    "a scan change is waiting for the controller"));
			return;
		}

		if (cmd.action == PROTO_ACTION_STOP) {
			if (!d->scanning) {
				reply(d, c, proto_ok(cmd.id));
				return;
			}

			d->scan_client = c;
			d->scan_id = cmd.id;
			d->scan_stopping = 1;
			d->scan_status_until = now_mono() +
			    SCAN_STATUS_TIMEOUT_SEC;

			if (btmgr_inquiry_cancel(d->last.adapter.node) < 0) {
				d->scan_client = NULL;
				d->scan_status_until = 0;
				d->scan_stopping = 0;
				reply(d, c, proto_error(cmd.id, "io_error",
				    strerror(errno)));
			}
			return;
		}

		/* B4.13, before B4.2: the scan may still be on, its cancel sent or failed. */
		if (connect_running(d)) {
			reply(d, c, proto_error(cmd.id, "busy", "a device is connecting"));
			return;
		}
		/* B4.2 */
		if (d->scanning) {
			reply(d, c, proto_ok(cmd.id));
			return;
		}
		if (d->pair_naming.inquiring) {
			reply(d, c, proto_error(cmd.id, "busy", "a pairing is looking for its device"));
			return;
		}

		duration = cmd.has_duration ? cmd.duration : SCAN_DEFAULT_SEC;
		if (duration < 1 || duration > BTMGR_INQUIRY_MAX_SEC) {
			reply(d, c, proto_error(cmd.id, "bad_json",
			    "duration out of range"));
			return;
		}

		/* Parked before sending, as connect is. B4.8 replies later. */
		d->scan_client = c;
		d->scan_id = cmd.id;
		d->scan_duration = duration;
		d->scan_status_until = now_mono() + SCAN_STATUS_TIMEOUT_SEC;

		start_extended_inquiry(d);
		if (btmgr_inquiry_start(d->last.adapter.node, duration) < 0) {
			int	start_error = errno;

			d->scan_client = NULL;
			d->scan_status_until = 0;
			end_extended_inquiry(d);
			reply(d, c, proto_error(cmd.id, "io_error",
			    strerror(start_error)));
			return;
		}

		syslog(LOG_INFO, "scan requested by uid %d", (int)c->uid);
		return;
	}

	if (strcmp(cmd.name, "set_discoverable") == 0) {
		int	on;

		/*
		 * The parser treats both fields as optional because other
		 * commands use them, so the handler has to insist. Without
		 * this, a request carrying neither silently turned
		 * discoverability OFF and reported success, changing adapter
		 * state on a malformed message.
		 */
		if (!cmd.has_timeout && !cmd.has_on) {
			reply(d, c, proto_error(cmd.id, "bad_json",
			    "set_discoverable requires timeout or on"));
			return;
		}

		/*
		 * Range check before any arithmetic. cmd.timeout * 1000 in an
		 * int overflows for values above about 2.1 million, which is
		 * undefined behaviour reached from a single client message.
		 * A negative timeout is equally a protocol error rather than
		 * something to reinterpret.
		 */
		if (cmd.has_timeout &&
		    (cmd.timeout < 0 || cmd.timeout > BTMGR_DISCOVER_MAX_SEC)) {
			reply(d, c, proto_error(cmd.id, "bad_json",
			    "timeout out of range"));
			return;
		}

		on = cmd.has_timeout ? (cmd.timeout > 0) : cmd.on;

		/*
		 * Page scan stays on. Turning it off would make us
		 * unreachable even to already-paired devices, which is not
		 * what a user means by "not discoverable".
		 */
		if (btmgr_set_scan(d->last.adapter.node, on, 1) < 0) {
			reply(d, c, proto_error(cmd.id, "io_error",
			    strerror(errno)));
			return;
		}
		remember_scan(d, on, 1);

		/*
		 * A timeout re-arms the one-shot timer that turns it back
		 * off. EV_ONESHOT deletes the registration once it fires, so
		 * there is nothing to clean up afterwards.
		 */
		/* A deadline on the tick, for the same reason as the tick. */
		d->discoverable_until = 0;
		if (on && cmd.has_timeout && cmd.timeout > 0)
			d->discoverable_until = now_mono() + cmd.timeout;

		d->dirty = 1;
		reply(d, c, proto_ok(cmd.id));
		return;
	}

	reply(d, c, proto_error(cmd.id, "not_found", "unknown command"));
}

static void
service_client(struct daemon *d, struct client *c)
{
	char	*line;
	size_t	 len;

	if (ipc_client_read(c) < 0) {
		drop_client(d, c);
		return;
	}

	/* A5.5. Checked before any line, so a fragment cannot hold the slot. */
	if (c->send_mixed) {
		syslog(LOG_WARNING, "dropping client uid %d pid %d: sent by "
		    "another process", (int)c->uid, (int)c->pid);
		drop_client(d, c);
		return;
	}

	while (ipc_client_line(c, &line, &len)) {
		handle_line(d, c, line, len);

		/*
		 * handle_line() may have dropped the client, in which case c
		 * is freed and we must not touch it again. Re-find it in the
		 * list to be sure it is still alive.
		 */
		if (!client_alive(d, c))
			return;
	}
}

/*
 * Is this client still in the list? Cheap because the list is tiny, and it is
 * the honest way to ask "did the thing I just called free my pointer".
 */
static int
client_alive(struct daemon *d, const struct client *c)
{
	const struct client	*p;

	for (p = d->clients; p != NULL; p = p->next)
		if (p == c)
			return (1);

	return (0);
}

static void
do_accept(struct daemon *d)
{
	struct client	*c;
	char		*hello;

	for (;;) {
		c = ipc_accept(d->lfd);
		if (c == NULL) {
			if (errno == EAGAIN || errno == EINTR)
				return;
			syslog(LOG_ERR, "accept: %m");
			return;
		}

		c->peer_in_gui_session =
		    btmgr_session_peer_allowed(c->uid, c->pid);

		/* Logged once per episode, or a flood becomes a syslog flood. */
		if (client_count(d) >= MAX_CLIENTS) {
			if (!d->clients_full) {
				syslog(LOG_WARNING, "refusing connections: "
				    "%d clients already attached", MAX_CLIENTS);
				d->clients_full = 1;
			}
			ipc_client_free(c);
			continue;
		}
		d->clients_full = 0;

		if (!c->peer_in_gui_session &&
		    unadmitted_client_count(d) >= MAX_UNADMITTED_CLIENTS) {
			if (!d->unadmitted_full) {
				syslog(LOG_WARNING, "refusing unadmitted peers: "
				    "%d already attached", MAX_UNADMITTED_CLIENTS);
				d->unadmitted_full = 1;
			}
			ipc_client_free(c);
			continue;
		}
		d->unadmitted_full = 0;

		c->next = d->clients;
		d->clients = c;

		if (kq_add(d->kq, (uintptr_t)c->fd, EVFILT_READ, c) < 0) {
			syslog(LOG_ERR, "kevent add client: %m");
			drop_client(d, c);
			continue;
		}

		/* SPEC.md B2: the greeting comes first, before anything else. */
		hello = proto_hello();
		if (hello != NULL) {
			(void)ipc_client_send(c, hello);
			free(hello);
		}

		/* A5.4: no state until a send of theirs earns the lease. */
		if (c->want_write)
			(void)kq_add(d->kq, (uintptr_t)c->fd, EVFILT_WRITE, c);

		syslog(LOG_DEBUG, "client connected, uid %d", (int)c->uid);
	}
}

/*
 * Open or reopen the passive HCI socket to match the current adapter.
 *
 * Called whenever the adapter appears or goes away, which is how hotplug is
 * handled: devd has already built or torn down the netgraph stack by the time
 * we notice. See SPEC.md C3.
 */
static void
refresh_hci(struct daemon *d)
{
	const char	*want;

	want = d->last.powered ? d->last.adapter.node : "";

	if (strcmp(d->node, want) == 0)
		return;			/* already matching */

	d->scanning = 0;
	d->scan_until = 0;
	/* A powered off or new adapter starts in the standard mode. */
	d->scan_extended = 0;
	memset(d->link_checks, 0, sizeof(d->link_checks));
	d->sent_page_count = 0;
	d->naming_until = 0;
	d->call_count = 0;
	d->call_next = 0;
	d->call_until = 0;

	/* B4.13: a held connect was never sent, so no completion will answer it. */
	release_held_pages(d, d->last.adapter_present ? "powered_off" : "no_adapter",
	    "the adapter went away before the connect was sent");

	/* A pair cannot finish without the adapter it started on. */
	if (d->pair_naming.active)
		fail_pair_naming(d, d->last.adapter_present ? "powered_off" : "no_adapter",
		    "the adapter went away during the pairing");
	abandon_pairing(d, d->last.adapter_present ? "powered_off" : "no_adapter",
	    "the adapter went away during the pairing");

	/* reconcile() has already sent the old scanning, so send again. */
	d->dirty = 1;

	if (d->hci >= 0) {
		(void)kq_del(d->kq, (uintptr_t)d->hci, EVFILT_READ);
		listen_close(d->hci);
		d->hci = -1;
	}

	strlcpy(d->node, want, sizeof(d->node));

	if (want[0] == '\0') {
		syslog(LOG_INFO, "adapter gone");
		return;
	}

	d->hci = listen_open(want);
	if (d->hci < 0) {
		syslog(LOG_ERR, "listen_open %s: %m", want);
		d->node[0] = '\0';	/* retry on the next reconcile */
		return;
	}

	if (kq_add(d->kq, (uintptr_t)d->hci, EVFILT_READ, &tag_hci) < 0) {
		syslog(LOG_ERR, "kevent add hci: %m");
		listen_close(d->hci);
		d->hci = -1;
		d->node[0] = '\0';
		return;
	}

	syslog(LOG_INFO, "watching adapter %s", want);

	/* A daemon that died during a scan left the extended mode on, and the controller keeps it. */
	if (btmgr_set_inquiry_mode(want, BTMGR_INQUIRY_MODE_STANDARD) < 0)
		syslog(LOG_INFO, "could not set the standard inquiry mode: %m");

	queue_audio_calls(d);
	call_next_audio(d);
}

/*
 * Rebuild the snapshot and tell clients only if it actually changed.
 *
 * SPEC.md B7.1. Rebuilding once per loop iteration rather than once per event
 * is what keeps a burst of three HCI events from producing three identical
 * broadcasts.
 */
static void
reconcile(struct daemon *d)
{
	struct state	 now;
	char		*line;

	state_snapshot(&now, &d->adapter_cache);
	state_add_devices(&now, d->store);
	now.scanning = d->scanning && now.powered;

	/* C3.3: once per power-up, without waiting for the replies. */
	if (now.powered && !d->adapter_cache.details_read &&
	    btmgr_adapter_request_details(now.adapter.node) == 0) {
		d->adapter_cache.details_read = 1;
		d->details_pending = DETAILS_ALL;
		d->details_until = now_mono() + DETAILS_TIMEOUT_SEC;
	}

	if (d->have_last && state_equal(&now, &d->last)) {
		d->dirty = 0;
		sync_audio(d);
		return;
	}

	d->last = now;
	d->have_last = 1;
	d->dirty = 0;

	refresh_hci(d);
	sync_audio(d);

	line = proto_state_event(&d->last);
	if (line != NULL) {
		broadcast(d, line);
		free(line);
	}
}

int
main(int argc, char *argv[])
{
	struct daemon	 d;
	struct kevent	 events[MAX_EVENTS];
	struct client	*c;
	struct pidfh	*pfh;
	pid_t		 other;
	time_t		 last_tick;
	int		 ch, foreground = 0, dry_run = 0, i, n;

	memset(&d, 0, sizeof(d));
	d.kq = -1;
	d.lfd = -1;
	d.hci = -1;
	d.devd = -1;

	while ((ch = getopt(argc, argv, "fn")) != -1) {
		switch (ch) {
		case 'f':
			foreground = 1;
			break;
		case 'n':
			dry_run = 1;
			break;
		default:
			usage();
		}
	}
	if (optind != argc)
		usage();

	btmgr_paths_init(&d.paths, dry_run);

	/* A8.1. uid 0 because a real hcsecd must be root to open the socket. */
	if (hcsecd_ctl_init(&d.hcsecd, NULL, 0, dry_run) < 0)
		err(1, "hcsecd_ctl_init");

	/*
	 * SPEC.md C4. A raw HCI write can return EPIPE unexpectedly, and a
	 * root daemon that dies on a signal because of it is unacceptable.
	 * Ignoring it turns the failure into an errno we can actually handle.
	 */
	if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
		err(1, "signal SIGPIPE");

	/*
	 * EVFILT_SIGNAL does not replace the default disposition: without the
	 * SIG_IGN below, the process would still die on SIGTERM before kqueue
	 * ever reported it. Ignore first, then register.
	 */
	if (signal(SIGTERM, SIG_IGN) == SIG_ERR ||
	    signal(SIGINT, SIG_IGN) == SIG_ERR ||
	    signal(SIGHUP, SIG_IGN) == SIG_ERR)
		err(1, "signal");

	openlog("bluetoothmgrd", LOG_PID | (foreground ? LOG_PERROR : 0),
	    LOG_DAEMON);

	/*
	 * Before the socket: the lock is what stops a second daemon from
	 * unlinking the first one's socket on its way to binding its own.
	 */
	pfh = pidfile_open(PIDFILE_PATH, 0600, &other);
	if (pfh == NULL) {
		if (errno == EEXIST)
			errx(1, "already running as pid %d", (int)other);
		err(1, "pidfile %s", PIDFILE_PATH);
	}

	/*
	 * Bound before daemonising, since a socket that cannot be bound is the
	 * likeliest startup failure and err(3) still reaches the terminal
	 * here. An ordinary descriptor survives the fork.
	 */
	d.lfd = ipc_listen(SOCKET_PATH, SOCKET_MODE);
	if (d.lfd < 0) {
		pidfile_remove(pfh);
		err(1, "ipc_listen %s", SOCKET_PATH);
	}

	if (!foreground && daemon(0, 0) < 0) {
		pidfile_remove(pfh);
		err(1, "daemon");
	}

	/*
	 * After the fork, never before: kqueue(2) says the queue is not
	 * inherited by a child created with fork(2), so a queue made up here
	 * would leave every later kevent() failing with EINVAL.
	 *
	 * Past this point stderr is gone, so failures go to syslog.
	 */
	d.kq = kqueue();
	if (d.kq < 0) {
		syslog(LOG_ERR, "kqueue: %m");
		exit(1);
	}

	if (kq_add(d.kq, (uintptr_t)d.lfd, EVFILT_READ, &tag_listen_sock) < 0) {
		syslog(LOG_ERR, "kevent add listener: %m");
		exit(1);
	}

	if (kq_add(d.kq, SIGTERM, EVFILT_SIGNAL, NULL) < 0 ||
	    kq_add(d.kq, SIGINT, EVFILT_SIGNAL, NULL) < 0 ||
	    kq_add(d.kq, SIGHUP, EVFILT_SIGNAL, NULL) < 0) {
		syslog(LOG_ERR, "kevent add signals: %m");
		exit(1);
	}

	open_devd(&d);

	/*
	 * Last: the pid is the forked one, and SIGTERM is ignored until the
	 * filters above exist, so publishing earlier loses a stop sent in
	 * between.
	 */
	if (pidfile_write(pfh) < 0) {
		syslog(LOG_ERR, "pidfile %s: %m", PIDFILE_PATH);
		pidfile_remove(pfh);
		exit(1);
	}

	syslog(LOG_INFO, "started, socket %s", SOCKET_PATH);

	d.sdp_session = source_record_register();

	/* Prime the state before the first client can ask for it. */
	load_store(&d);
	reconcile(&d);

	last_tick = now_mono();

	while (!d.quit) {
		struct timespec	 wait;
		time_t		 now, since, deadline, until;

		/*
		 * The tick is a kevent() timeout rather than an EVFILT_TIMER.
		 * A periodic EVFILT_TIMER stops firing across a suspend and
		 * resume, measured here: the daemon kept serving requests with
		 * a snapshot frozen at the moment it went to sleep. Elapsed
		 * time cannot be lost the same way, and a resume shows up as a
		 * large gap that ticks immediately.
		 */
		now = now_mono();
		since = now - last_tick;
		if (since >= RECONCILE_SEC) {
			tick(&d, now);
			last_tick = now;
			since = 0;
		}

		/* Before blocking, or a tick's changes wait for the next pass. */
		if (d.dirty)
			reconcile(&d);

		wait.tv_sec = RECONCILE_SEC - since;
		wait.tv_nsec = 0;

		/* Wake on the nearest deadline when it falls sooner. */
		deadline = next_deadline(&d);
		if (deadline != 0) {
			until = deadline > now ? deadline - now : 0;
			if (until < wait.tv_sec)
				wait.tv_sec = until;
		}

		n = kevent(d.kq, NULL, 0, events, MAX_EVENTS, &wait);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			syslog(LOG_ERR, "kevent: %m");
			break;
		}

		for (i = 0; i < n; i++) {
			struct kevent	*ev = &events[i];

			if (ev->filter == EVFILT_SIGNAL) {
				if (ev->ident == SIGHUP) {
					syslog(LOG_INFO, "reload");
					load_store(&d);
					d.adapter_cache.details_read = 0;
					d.dirty = 1;
				} else {
					syslog(LOG_INFO, "shutting down");
					d.quit = 1;
				}
				continue;
			}

			if (ev->udata == &tag_listen_sock) {
				do_accept(&d);
				continue;
			}

			if (ev->udata == &tag_devd) {
				if (devd_drain(d.devd, on_devd, &d) < 0) {
					syslog(LOG_INFO, "devd went away");
					(void)kq_del(d.kq, (uintptr_t)d.devd,
					    EVFILT_READ);
					(void)close(d.devd);
					d.devd = -1;
				}
				continue;
			}

			if (ev->udata == &tag_power) {
				pid_t	child = (pid_t)ev->ident;
				int	status;

				if (waitpid(child, &status, WNOHANG) != child)
					continue;
				if (child == d.power_pid)
					finish_power_change(&d, status);
				else if (child == d.power_reaping) {
					/* A8.5.7: now it has stopped. */
					d.power_reaping = 0;
					reconcile(&d);
				}
				continue;
			}

			if (ev->udata == &tag_audio) {
				pid_t	child = (pid_t)ev->ident;
				int	status;

				if (waitpid(child, &status, WNOHANG) == child)
					finish_audio(&d, child, status);
				continue;
			}

			if (ev->udata == &tag_audio_log) {
				struct audio_stream	*stream;

				stream = audio_find_log(&d.audio, (int)ev->ident);
				if (stream == NULL) {
					(void)close((int)ev->ident);
					continue;
				}
				/* Closing the pipe also drops its event. */
				if (audio_log_read(stream) < 0) {
					(void)close(stream->log_fd);
					stream->log_fd = -1;
				}
				continue;
			}

			if (ev->udata == &tag_hci) {
				int r = listen_drain(d.hci, on_completion, &d);

				if (r < 0) {
					syslog(LOG_ERR, "hci socket lost");
					(void)kq_del(d.kq, (uintptr_t)d.hci,
					    EVFILT_READ);
					listen_close(d.hci);
					d.hci = -1;
					d.node[0] = '\0';
					d.dirty = 1;
				} else if (r > 0) {
					d.dirty = 1;
				}
				continue;
			}

			/* Anything else is a client, unless this batch already dropped it. */
			c = ev->udata;
			if (c == NULL || !client_alive(&d, c))
				continue;

			if (ev->filter == EVFILT_WRITE) {
				if (ipc_client_flush(c) < 0) {
					drop_client(&d, c);
					continue;
				}
				if (!c->want_write)
					(void)kq_del(d.kq, (uintptr_t)c->fd, EVFILT_WRITE);
				continue;
			}

			if (ev->filter == EVFILT_READ) {
				service_client(&d, c);
				continue;
			}
		}

		/*
		 * Coalesce: whatever happened above, rebuild and broadcast at
		 * most once per iteration.
		 */
		if (d.dirty)
			reconcile(&d);

		free_dropped_clients(&d);
	}

	stop_all_audio(&d);
	source_record_remove(d.sdp_session);

	while (d.clients != NULL)
		drop_client(&d, d.clients);
	free_dropped_clients(&d);

	if (d.hci >= 0)
		listen_close(d.hci);
	if (d.lfd >= 0)
		close(d.lfd);
	(void)unlink(SOCKET_PATH);		/* SPEC.md A5.2 */
	if (d.kq >= 0)
		close(d.kq);

	pidfile_remove(pfh);

	store_free(d.store);

	syslog(LOG_INFO, "stopped");
	closelog();

	return (0);
}
