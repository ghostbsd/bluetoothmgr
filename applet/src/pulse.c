/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * pulse.c - adds each audio device to PulseAudio. SPEC.md D2.
 */

#include <stdio.h>
#include <string.h>

#include <glib.h>

#include "pulse.h"

#define	PULSE_RETRY_SECONDS	5

static struct pulse_output *find_output(struct pulse *pulse, const bdaddr_t *address);
static void	 forget_output(struct pulse_output *output);
static int	 pulse_ready(struct pulse *pulse);
static void	 connect_pulse(struct pulse *pulse);
static void	 schedule_retry(struct pulse *pulse);
static gboolean	 on_retry(gpointer data);
static void	 on_context_state(pa_context *context, void *data);
static void	 load_output(struct pulse *pulse, struct pulse_output *output);
static void	 load_module(struct pulse *pulse, struct pulse_output *output, const char *name, const char *arguments,
		     pa_context_index_cb_t callback);
static int	 keep_module(pa_context *context, struct pulse_output *output, uint32_t module, uint32_t *slot);
static void	 on_oss_loaded(pa_context *context, uint32_t module, void *data);
static void	 on_volume_loaded(pa_context *context, uint32_t module, void *data);
static void	 on_loopback_loaded(pa_context *context, uint32_t module, void *data);
static void	 on_server_info(pa_context *context, const pa_server_info *info, void *data);
static void	 set_default(pa_context *context, const char *sink);
static void	 on_default_set(pa_context *context, int success, void *data);
static void	 unload_module(pa_context *context, uint32_t module);

struct pulse *
pulse_open(void)
{
	struct pulse	*pulse;
	int		 index;

	pulse = g_new0(struct pulse, 1);
	pulse->mainloop = pa_glib_mainloop_new(NULL);
	for (index = 0; index < PULSE_OUTPUTS_MAX; index++)
		forget_output(&pulse->outputs[index]);

	connect_pulse(pulse);

	return (pulse);
}

void
pulse_close(struct pulse *pulse)
{

	if (pulse->retry != 0)
		g_source_remove(pulse->retry);
	if (pulse->context != NULL) {
		pa_context_set_state_callback(pulse->context, NULL, NULL);
		pa_context_disconnect(pulse->context);
		pa_context_unref(pulse->context);
	}
	pa_glib_mainloop_free(pulse->mainloop);
	g_free(pulse);
}

void
pulse_add_output(struct pulse *pulse, const bdaddr_t *address, const char *device)
{
	struct pulse_output	*output;
	int			 index;

	/* The daemon announces every device again when our lease starts over. */
	if (find_output(pulse, address) != NULL)
		return;

	output = NULL;
	for (index = 0; index < PULSE_OUTPUTS_MAX; index++) {
		if (!pulse->outputs[index].used) {
			output = &pulse->outputs[index];
			break;
		}
	}
	if (output == NULL) {
		g_warning("No room for audio device %s", device);
		return;
	}

	output->used = 1;
	output->pulse = pulse;
	output->address = *address;
	(void)g_strlcpy(output->device, device, sizeof(output->device));

	if (pulse_ready(pulse))
		load_output(pulse, output);
}

void
pulse_remove_output(struct pulse *pulse, const bdaddr_t *address)
{
	struct pulse_output	*output;
	int			 index;
	int			 others;

	output = find_output(pulse, address);
	if (output == NULL)
		return;

	others = 0;
	for (index = 0; index < PULSE_OUTPUTS_MAX; index++) {
		if (pulse->outputs[index].used && &pulse->outputs[index] != output)
			others++;
	}

	/* Without a server the modules are gone already. */
	if (pulse_ready(pulse)) {
		/* Restored first, or PulseAudio picks a default of its own when the sink goes. */
		if (others == 0 && pulse->previous_default[0] != '\0') {
			set_default(pulse->context, pulse->previous_default);
			pulse->previous_default[0] = '\0';
		}
		unload_module(pulse->context, output->loopback_module);
		unload_module(pulse->context, output->volume_module);
		unload_module(pulse->context, output->oss_module);
		g_message("Removed %s from PulseAudio", output->device);
	}
	forget_output(output);
}

void
pulse_remove_all(struct pulse *pulse)
{
	int	index;

	for (index = 0; index < PULSE_OUTPUTS_MAX; index++) {
		if (pulse->outputs[index].used)
			pulse_remove_output(pulse, &pulse->outputs[index].address);
	}
}

static struct pulse_output *
find_output(struct pulse *pulse, const bdaddr_t *address)
{
	int	index;

	for (index = 0; index < PULSE_OUTPUTS_MAX; index++) {
		if (pulse->outputs[index].used && bdaddr_same(&pulse->outputs[index].address, address))
			return (&pulse->outputs[index]);
	}
	return (NULL);
}

static void
forget_output(struct pulse_output *output)
{

	memset(output, 0, sizeof(*output));
	output->oss_module = PA_INVALID_INDEX;
	output->volume_module = PA_INVALID_INDEX;
	output->loopback_module = PA_INVALID_INDEX;
}

static int
pulse_ready(struct pulse *pulse)
{

	return (pulse->context != NULL && pa_context_get_state(pulse->context) == PA_CONTEXT_READY);
}

static void
connect_pulse(struct pulse *pulse)
{

	pulse->context = pa_context_new(pa_glib_mainloop_get_api(pulse->mainloop), "BluetoothMgr");
	if (pulse->context == NULL) {
		schedule_retry(pulse);
		return;
	}

	pa_context_set_state_callback(pulse->context, on_context_state, pulse);
	if (pa_context_connect(pulse->context, NULL, PA_CONTEXT_NOFLAGS, NULL) < 0)
		schedule_retry(pulse);
}

static void
schedule_retry(struct pulse *pulse)
{

	if (pulse->retry == 0)
		pulse->retry = g_timeout_add_seconds(PULSE_RETRY_SECONDS, on_retry, pulse);
}

/* The old context is freed here, not in its own state callback. */
static gboolean
on_retry(gpointer data)
{
	struct pulse	*pulse = data;

	pulse->retry = 0;
	if (pulse->context != NULL) {
		pa_context_set_state_callback(pulse->context, NULL, NULL);
		pa_context_unref(pulse->context);
		pulse->context = NULL;
	}
	connect_pulse(pulse);

	return (G_SOURCE_REMOVE);
}

static void
on_context_state(pa_context *context, void *data)
{
	struct pulse		*pulse = data;
	struct pulse_output	*output;
	int			 index;

	switch (pa_context_get_state(context)) {
	case PA_CONTEXT_READY:
		for (index = 0; index < PULSE_OUTPUTS_MAX; index++) {
			output = &pulse->outputs[index];
			if (output->used && !output->loading && output->oss_module == PA_INVALID_INDEX)
				load_output(pulse, output);
		}
		break;
	case PA_CONTEXT_FAILED:
	case PA_CONTEXT_TERMINATED:
		/* The modules went with the server, so the next one needs them again. */
		for (index = 0; index < PULSE_OUTPUTS_MAX; index++) {
			output = &pulse->outputs[index];
			output->loading = 0;
			output->oss_module = PA_INVALID_INDEX;
			output->volume_module = PA_INVALID_INDEX;
			output->loopback_module = PA_INVALID_INDEX;
		}
		schedule_retry(pulse);
		break;
	default:
		break;
	}
}

/*
 * PulseAudio runs requests in order, so each one finds the sinks the earlier ones made.
 * MATE shows the null sink, whose volume works, and the loopback plays it into the device.
 */
static void
load_output(struct pulse *pulse, struct pulse_output *output)
{
	pa_operation	*operation;
	const char	*alias;
	char		 oss_sink[BTMGR_AUDIO_DEVICE_MAX];
	char		 arguments[512];

	/* The daemon names the device /dev/dsp_<alias>. */
	alias = strrchr(output->device, '/');
	alias = alias != NULL ? alias + 1 : output->device;
	if (strncmp(alias, "dsp_", 4) == 0)
		alias += 4;

	(void)snprintf(oss_sink, sizeof(oss_sink), "dsp_%s", alias);
	(void)snprintf(output->volume_sink, sizeof(output->volume_sink), "bluetoothmgr_%s", alias);

	output->loading = 1;

	/* Without a description, module-oss names it after the sound card whose unit ends the alias. */
	(void)snprintf(arguments, sizeof(arguments), "device=%s sink_name=%s record=0 sink_properties=device.description=%s",
	    output->device, oss_sink, oss_sink);
	load_module(pulse, output, "module-oss", arguments, on_oss_loaded);

	(void)snprintf(arguments, sizeof(arguments), "sink_name=%s sink_properties=device.description=%s",
	    output->volume_sink, alias);
	load_module(pulse, output, "module-null-sink", arguments, on_volume_loaded);

	(void)snprintf(arguments, sizeof(arguments), "source=%s.monitor sink=%s latency_msec=50", output->volume_sink,
	    oss_sink);
	load_module(pulse, output, "module-loopback", arguments, on_loopback_loaded);

	/* The default to restore later is read before the switch. */
	operation = pa_context_get_server_info(pulse->context, on_server_info, output);
	if (operation != NULL)
		pa_operation_unref(operation);
}

static void
on_server_info(pa_context *context, const pa_server_info *info, void *data)
{
	struct pulse_output	*output = data;
	struct pulse		*pulse;

	if (!output->used)
		return;
	pulse = output->pulse;

	/* A second speaker must not save the first one as the default to go back to. */
	if (info != NULL && info->default_sink_name != NULL &&
	    strncmp(info->default_sink_name, "bluetoothmgr_", strlen("bluetoothmgr_")) != 0)
		(void)g_strlcpy(pulse->previous_default, info->default_sink_name, sizeof(pulse->previous_default));

	set_default(context, output->volume_sink);
}

static void
set_default(pa_context *context, const char *sink)
{
	pa_operation	*operation;

	operation = pa_context_set_default_sink(context, sink, on_default_set, NULL);
	if (operation != NULL)
		pa_operation_unref(operation);
}

static void
load_module(struct pulse *pulse, struct pulse_output *output, const char *name, const char *arguments,
    pa_context_index_cb_t callback)
{
	pa_operation	*operation;

	operation = pa_context_load_module(pulse->context, name, arguments, callback, output);
	if (operation == NULL) {
		g_warning("PulseAudio refused %s for %s: %s", name, output->device,
		    pa_strerror(pa_context_errno(pulse->context)));
		return;
	}
	pa_operation_unref(operation);
}

/* An output removed while its loads were on the way gets each late module unloaded. */
static int
keep_module(pa_context *context, struct pulse_output *output, uint32_t module, uint32_t *slot)
{

	if (module == PA_INVALID_INDEX) {
		g_warning("PulseAudio could not load a module for %s: %s", output->device,
		    pa_strerror(pa_context_errno(context)));
		return (-1);
	}
	if (!output->used) {
		unload_module(context, module);
		return (-1);
	}

	*slot = module;
	return (0);
}

static void
on_oss_loaded(pa_context *context, uint32_t module, void *data)
{
	struct pulse_output	*output = data;

	(void)keep_module(context, output, module, &output->oss_module);
}

static void
on_volume_loaded(pa_context *context, uint32_t module, void *data)
{
	struct pulse_output	*output = data;

	(void)keep_module(context, output, module, &output->volume_module);
}

/* The loopback is the last of the three, so the output is done loading. */
static void
on_loopback_loaded(pa_context *context, uint32_t module, void *data)
{
	struct pulse_output	*output = data;

	output->loading = 0;
	if (keep_module(context, output, module, &output->loopback_module) == 0)
		g_message("Added %s to PulseAudio", output->device);
}

static void
on_default_set(pa_context *context, int success, void *data)
{

	(void)data;
	if (!success)
		g_warning("PulseAudio could not switch the default output: %s", pa_strerror(pa_context_errno(context)));
}

static void
unload_module(pa_context *context, uint32_t module)
{
	pa_operation	*operation;

	if (module == PA_INVALID_INDEX)
		return;

	operation = pa_context_unload_module(context, module, NULL, NULL);
	if (operation != NULL)
		pa_operation_unref(operation);
}
