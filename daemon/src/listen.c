/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * listen.c - passive HCI event listener.
 *
 * See listen.h for why this never writes. Two further notes:
 *
 * SPEC.md C1: an unprivileged socket is refused Link_Key_Notification,
 * Return_Link_Keys and Vendor events by the kernel's security filter. We ask
 * for the first anyway, because as root we want it and as a normal user the
 * kernel simply never delivers it. Asking is not an error.
 *
 * SPEC.md C4: this socket comes from bt_devopen(), which connect()s exactly
 * once, so it does not suffer the unwritable-socket defect. We never write to
 * it regardless.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "btmgr.h"
#include "listen.h"

/*
 * Events we care about. Every one of these can change what a client should be
 * seeing, except PIN_Code_Request, which is there so the settings window can
 * honestly report "pairing in progress".
 */
static const uint8_t	watched[] = {
	NG_HCI_EVENT_CON_COMPL,
	NG_HCI_EVENT_DISCON_COMPL,
	NG_HCI_EVENT_CON_REQ,
	NG_HCI_EVENT_AUTH_COMPL,
	NG_HCI_EVENT_ENCRYPTION_CHANGE,
	NG_HCI_EVENT_PIN_CODE_REQ,
	NG_HCI_EVENT_LINK_KEY_REQ,
	NG_HCI_EVENT_LINK_KEY_NOTIFICATION,
	NG_HCI_EVENT_INQUIRY_RESULT,
	NG_HCI_EVENT_INQUIRY_COMPL,
	NG_HCI_EVENT_REMOTE_NAME_REQ_COMPL,
	NG_HCI_EVENT_COMMAND_STATUS,
	NG_HCI_EVENT_COMMAND_COMPL
};

int
listen_open(const char *node)
{
	struct bt_devfilter	f;
	size_t			i;
	int			s;

	s = bt_devopen(node);
	if (s < 0)
		return (-1);

	/*
	 * Start from the socket's current filter rather than a zeroed one, so
	 * we keep the Command_Complete and Command_Status bits the kernel sets
	 * by default and only add to them.
	 */
	if (bt_devfilter(s, NULL, &f) < 0)
		goto fail;

	bt_devfilter_pkt_set(&f, NG_HCI_EVENT_PKT);
	for (i = 0; i < sizeof(watched) / sizeof(watched[0]); i++)
		bt_devfilter_evt_set(&f, watched[i]);

	if (bt_devfilter(s, &f, NULL) < 0)
		goto fail;

	/*
	 * Non-blocking: the kqueue loop must never stall inside a read, even
	 * if it was told the socket was readable and the data then vanished.
	 */
	if (fcntl(s, F_SETFL, O_NONBLOCK) < 0)
		goto fail;

	return (s);

fail:
	{
		int saved = errno;

		bt_devclose(s);
		errno = saved;
	}
	return (-1);
}

void
listen_close(int fd)
{
	if (fd >= 0)
		bt_devclose(fd);
}

/*
 * Read and interpret everything queued on the socket.
 *
 * Loops until EAGAIN, because kqueue is edge-ish enough in practice that
 * leaving data unread risks not being woken again for it.
 */
int
listen_drain(int fd, void (*cb)(const struct listen_report *, void *),
    void *arg)
{
	uint8_t				 buf[512];
	ng_hci_event_pkt_t		*e;
	struct listen_report		 rep;
	ssize_t				 n;
	int				 changed = 0;

	for (;;) {
		n = read(fd, buf, sizeof(buf));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN)
				break;		/* drained */
			return (-1);
		}
		if (n == 0)
			return (-1);		/* socket died */

		if ((size_t)n < sizeof(*e))
			continue;		/* runt, ignore */

		e = (ng_hci_event_pkt_t *)buf;
		if (e->type != NG_HCI_EVENT_PKT)
			continue;

		switch (e->event) {
		/*
		 * The two completions the daemon correlates against pending
		 * requests. Both carry their payload straight after the event
		 * header, which is what the (e + 1) cast reaches: adding 1 to
		 * a typed pointer advances by sizeof(*e), landing on the first
		 * payload byte.
		 *
		 * Connection_Complete carries the bdaddr even when status is
		 * non-zero, which is what lets a failed page be reported to
		 * whoever asked for it.
		 */
		case NG_HCI_EVENT_CON_COMPL: {
			ng_hci_con_compl_ep	*ep;

			changed = 1;
			if ((size_t)n < sizeof(*e) + sizeof(*ep))
				break;		/* truncated, ignore */

			ep = (ng_hci_con_compl_ep *)(e + 1);

			memset(&rep, 0, sizeof(rep));
			rep.kind = LISTEN_CONNECTION_COMPLETE;
			rep.status = ep->status;
			bdaddr_copy(&rep.address, &ep->bdaddr);
			rep.handle = le16toh(ep->con_handle);

			syslog(LOG_DEBUG, "connection complete, status %u",
			    ep->status);

			if (cb != NULL)
				cb(&rep, arg);
			break;
		}

		case NG_HCI_EVENT_DISCON_COMPL: {
			ng_hci_discon_compl_ep	*ep;

			changed = 1;
			if ((size_t)n < sizeof(*e) + sizeof(*ep))
				break;

			ep = (ng_hci_discon_compl_ep *)(e + 1);

			memset(&rep, 0, sizeof(rep));
			rep.kind = LISTEN_DISCONNECTION_COMPLETE;
			rep.status = ep->status;
			rep.handle = le16toh(ep->con_handle);

			syslog(LOG_DEBUG, "disconnection complete, status %u",
			    ep->status);

			if (cb != NULL)
				cb(&rep, arg);
			break;
		}

		case NG_HCI_EVENT_ENCRYPTION_CHANGE:
			changed = 1;
			break;

		/* A failure here is why a pairing will get no key. */
		case NG_HCI_EVENT_AUTH_COMPL: {
			ng_hci_auth_compl_ep	*ep;

			changed = 1;
			if ((size_t)n < sizeof(*e) + sizeof(*ep))
				break;

			ep = (ng_hci_auth_compl_ep *)(e + 1);

			memset(&rep, 0, sizeof(rep));
			rep.kind = LISTEN_AUTHENTICATION_COMPLETE;
			rep.status = ep->status;
			rep.handle = le16toh(ep->con_handle);

			syslog(LOG_DEBUG, "authentication complete, status %u",
			    ep->status);

			if (cb != NULL)
				cb(&rep, arg);
			break;
		}

		case NG_HCI_EVENT_CON_REQ:
			syslog(LOG_DEBUG, "incoming connection request");
			break;

		/*
		 * Observed, never answered. hcsecd replies to these, per
		 * SPEC.md C2.2.
		 */
		case NG_HCI_EVENT_PIN_CODE_REQ:
			syslog(LOG_INFO, "PIN code requested, hcsecd is "
			    "answering");
			break;

		case NG_HCI_EVENT_LINK_KEY_REQ:
			syslog(LOG_DEBUG, "link key requested");
			break;

		/*
		 * Root only. Its arrival means hcsecd just learned a key, and
		 * per F7 that key is only kept if the device already has a
		 * block in hcsecd.conf. This is A6 step 6, so the daemon
		 * finishes a parked pairing here.
		 *
		 * The payload also holds the key itself. It is not copied into
		 * the report: knowing a key arrived is all A6 needs.
		 */
		case NG_HCI_EVENT_LINK_KEY_NOTIFICATION: {
			ng_hci_link_key_notification_ep	*ep;

			changed = 1;
			if ((size_t)n < sizeof(*e) + sizeof(*ep))
				break;		/* truncated, ignore */

			ep = (ng_hci_link_key_notification_ep *)(e + 1);

			memset(&rep, 0, sizeof(rep));
			rep.kind = LISTEN_LINK_KEY;
			bdaddr_copy(&rep.address, &ep->bdaddr);

			syslog(LOG_INFO, "link key notification received");

			if (cb != NULL)
				cb(&rep, arg);
			break;
		}

		/* One packet can carry several devices. */
		case NG_HCI_EVENT_INQUIRY_RESULT: {
			ng_hci_inquiry_result_ep	*result;
			ng_hci_inquiry_response		*response;
			int				 i;

			if ((size_t)n < sizeof(*e) + sizeof(*result))
				break;

			result = (ng_hci_inquiry_result_ep *)(e + 1);
			response = (ng_hci_inquiry_response *)(result + 1);

			if ((size_t)n < sizeof(*e) + sizeof(*result) +
			    (size_t)result->num_responses * sizeof(*response))
				break;

			for (i = 0; i < result->num_responses; i++) {
				memset(&rep, 0, sizeof(rep));
				rep.kind = LISTEN_INQUIRY_RESULT;
				bdaddr_copy(&rep.address, &response[i].bdaddr);
				memcpy(rep.device_class, response[i].uclass,
				    sizeof(rep.device_class));
				rep.page_scan_rep_mode = response[i].page_scan_rep_mode;
				rep.page_scan_mode = response[i].page_scan_mode;
				rep.clock_offset = le16toh(response[i].clock_offset);

				if (cb != NULL)
					cb(&rep, arg);
			}
			break;
		}

		/* The name is raw device text; the daemon sanitises it per A7. */
		case NG_HCI_EVENT_REMOTE_NAME_REQ_COMPL: {
			ng_hci_remote_name_req_compl_ep	*name_complete;

			if ((size_t)n < sizeof(*e) + sizeof(*name_complete))
				break;

			name_complete = (ng_hci_remote_name_req_compl_ep *)(e + 1);

			memset(&rep, 0, sizeof(rep));
			rep.kind = LISTEN_REMOTE_NAME;
			rep.status = name_complete->status;
			bdaddr_copy(&rep.address, &name_complete->bdaddr);
			memcpy(rep.name, name_complete->name, NG_HCI_UNIT_NAME_SIZE);
			rep.name[NG_HCI_UNIT_NAME_SIZE] = '\0';

			if (cb != NULL)
				cb(&rep, arg);
			break;
		}

		case NG_HCI_EVENT_INQUIRY_COMPL: {
			ng_hci_inquiry_compl_ep	*complete;

			if ((size_t)n < sizeof(*e) + sizeof(*complete))
				break;

			complete = (ng_hci_inquiry_compl_ep *)(e + 1);

			memset(&rep, 0, sizeof(rep));
			rep.kind = LISTEN_INQUIRY_COMPLETE;
			rep.status = complete->status;

			syslog(LOG_DEBUG, "inquiry complete, status %u",
			    complete->status);

			if (cb != NULL)
				cb(&rep, arg);
			break;
		}

		/* Every command's status; the daemon picks out Inquiry's. */
		case NG_HCI_EVENT_COMMAND_STATUS: {
			ng_hci_command_status_ep	*command_status;

			if ((size_t)n < sizeof(*e) + sizeof(*command_status))
				break;

			command_status = (ng_hci_command_status_ep *)(e + 1);

			memset(&rep, 0, sizeof(rep));
			rep.kind = LISTEN_COMMAND_STATUS;
			rep.status = command_status->status;
			rep.opcode = le16toh(command_status->opcode);

			if (cb != NULL)
				cb(&rep, arg);
			break;
		}

		/* The status is the first return parameter. */
		case NG_HCI_EVENT_COMMAND_COMPL: {
			ng_hci_command_compl_ep		*command_complete;
			ng_hci_read_local_name_rp	*name_reply;
			ng_hci_read_scan_enable_rp	*scan_reply;
			ng_hci_read_unit_class_rp	*class_reply;
			uint8_t				*parameters;
			size_t				 available;

			if ((size_t)n < sizeof(*e) + sizeof(*command_complete) +
			    1)
				break;

			command_complete = (ng_hci_command_compl_ep *)(e + 1);
			parameters = (uint8_t *)(command_complete + 1);
			available = (size_t)n - sizeof(*e) -
			    sizeof(*command_complete);

			memset(&rep, 0, sizeof(rep));
			rep.kind = LISTEN_COMMAND_COMPLETE;
			rep.status = parameters[0];
			rep.opcode = le16toh(command_complete->opcode);

			/* C3.3: the adapter reads carry their value as well. */
			switch (rep.opcode) {
			case NG_HCI_OPCODE(NG_HCI_OGF_HC_BASEBAND,
			    NG_HCI_OCF_READ_LOCAL_NAME):
				if (available < sizeof(*name_reply))
					continue;
				name_reply = (ng_hci_read_local_name_rp *)
				    parameters;
				memcpy(rep.name, name_reply->name,
				    NG_HCI_UNIT_NAME_SIZE);
				rep.name[NG_HCI_UNIT_NAME_SIZE] = '\0';
				break;
			case NG_HCI_OPCODE(NG_HCI_OGF_HC_BASEBAND,
			    NG_HCI_OCF_READ_SCAN_ENABLE):
				if (available < sizeof(*scan_reply))
					continue;
				scan_reply = (ng_hci_read_scan_enable_rp *)
				    parameters;
				rep.scan_enable = scan_reply->scan_enable;
				break;
			case NG_HCI_OPCODE(NG_HCI_OGF_HC_BASEBAND,
			    NG_HCI_OCF_READ_UNIT_CLASS):
				if (available < sizeof(*class_reply))
					continue;
				class_reply = (ng_hci_read_unit_class_rp *)
				    parameters;
				memcpy(rep.device_class, class_reply->uclass,
				    sizeof(rep.device_class));
				break;
			default:
				break;
			}

			if (cb != NULL)
				cb(&rep, arg);
			break;
		}

		default:
			break;
		}
	}

	return (changed);
}
