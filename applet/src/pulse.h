/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * pulse.h - the applet's PulseAudio side. SPEC.md D2.
 */

#ifndef BTMGR_PULSE_H_
#define BTMGR_PULSE_H_

#include <pulse/glib-mainloop.h>
#include <pulse/pulseaudio.h>

#include "proto.h"

#define	PULSE_OUTPUTS_MAX	8
#define	PULSE_SINK_NAME_MAX	(BTMGR_AUDIO_DEVICE_MAX + 16)

struct pulse;

struct pulse_output {
	int		 used;
	int		 loading;	/* load requests are on their way */
	struct pulse	*pulse;		/* the owner, for the server info reply */
	bdaddr_t	 address;
	char		 device[BTMGR_AUDIO_DEVICE_MAX];
	char		 volume_sink[PULSE_SINK_NAME_MAX];
	/* Each is PA_INVALID_INDEX until loaded. */
	uint32_t	 oss_module;
	uint32_t	 volume_module;	/* the null sink MATE controls */
	uint32_t	 loopback_module;
};

struct pulse {
	pa_glib_mainloop	*mainloop;
	pa_context		*context;	/* NULL between connections */
	guint			 retry;		/* timer source, 0 when none */
	char			 previous_default[256];	/* empty when none */
	struct pulse_output	 outputs[PULSE_OUTPUTS_MAX];
};

struct pulse	*pulse_open(void);
void		 pulse_close(struct pulse *pulse);
void		 pulse_add_output(struct pulse *pulse, const bdaddr_t *address, const char *device);
void		 pulse_remove_output(struct pulse *pulse, const bdaddr_t *address);
void		 pulse_remove_all(struct pulse *pulse);

#endif /* !BTMGR_PULSE_H_ */
