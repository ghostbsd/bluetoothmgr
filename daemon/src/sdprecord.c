/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * sdprecord.c - the Audio Source record in sdpd. SPEC.md D3.
 */

#define	L2CAP_SOCKET_CHECKED
#include <bluetooth.h>
#include <sdp.h>
#include <string.h>
#include <syslog.h>

#include "sdprecord.h"

#define	AVDTP_PSM		25
#define	AVDTP_VERSION		0x0103
#define	SOURCE_FEATURE_PLAYER	0x0001

void *
source_record_register(void)
{
	struct sdp_audio_source_profile	 source;
	uint32_t			 record_handle;
	void				*session;

	session = sdp_open_local(NULL);
	if (session == NULL) {
		syslog(LOG_WARNING, "audio source record: out of memory");
		return (NULL);
	}
	if (sdp_error(session) != 0) {
		syslog(LOG_WARNING, "audio source record: cannot reach sdpd: %s", strerror(sdp_error(session)));
		sdp_close(session);
		return (NULL);
	}

	source.psm = AVDTP_PSM;
	source.protover = AVDTP_VERSION;
	source.features = SOURCE_FEATURE_PLAYER;

	if (sdp_register_service(session, SDP_SERVICE_CLASS_AUDIO_SOURCE, NG_HCI_BDADDR_ANY, (uint8_t *)&source,
	    sizeof(source), &record_handle) != 0) {
		syslog(LOG_WARNING, "audio source record: %s", strerror(sdp_error(session)));
		sdp_close(session);
		return (NULL);
	}

	return (session);
}

void
source_record_remove(void *session)
{

	/* sdpd drops the record together with the session. */
	if (session != NULL)
		sdp_close(session);
}
