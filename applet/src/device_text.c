/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * device_text.c - how the menu and the settings window name a device and
 * pick its icon. PLAN.md M6 and M7.
 */

#include <string.h>

#include "btaddr.h"
#include "device_text.h"
#include "sanitise.h"

void
device_label(const struct proto_device *device, char *out, size_t out_size)
{

	/* A7.5 again: a name from devices.json or a client's pair did not pass the daemon's scan. */
	if (device->name[0] != '\0') {
		(void)strlcpy(out, device->name, out_size);
		if (btmgr_sanitise_display(out, out, out_size) == 0 && out[0] != '\0')
			return;
	}

	if (device->alias[0] != '\0')
		(void)strlcpy(out, device->alias, out_size);
	else
		btmgr_address_format(device->address.b, out, out_size);
}

const char *
device_icon(const struct proto_device *device)
{
	static const struct {
		const char	*type;
		const char	*icon;
	} icons[] = {
		{ "headset",	"audio-headset" },
		{ "headphones",	"audio-headphones" },
		{ "speaker",	"audio-speakers" },
		{ "keyboard",	"input-keyboard" },
		{ "mouse",	"input-mouse" },
		{ "phone",	"phone" },
		{ "computer",	"computer" },
		{ "av",		"video-display" },
	};
	size_t	 icon_index;

	for (icon_index = 0; icon_index < sizeof(icons) / sizeof(icons[0]);
	    icon_index++)
		if (strcmp(device->type, icons[icon_index].type) == 0)
			return (icons[icon_index].icon);

	return ("bluetooth");
}

int
device_connected(const struct proto_adapter_state *adapter,
    const bdaddr_t *address)
{
	int	 connection_index;

	for (connection_index = 0; connection_index < adapter->connection_count;
	    connection_index++)
		if (adapter->connections[connection_index].acl &&
		    memcmp(&adapter->connections[connection_index].address,
		    address, sizeof(*address)) == 0)
			return (1);

	return (0);
}

int
device_can_connect(const struct proto_device *device)
{

	return (strcmp(device->type, "keyboard") != 0 &&
	    strcmp(device->type, "mouse") != 0);
}

const char *
device_error_text(const char *code)
{
	static const struct {
		const char	*code;
		const char	*text;
	} error_texts[] = {
		{ "no_answer",		"Not responding" },
		{ "timeout",		"Timed out" },
		{ "audio_unavailable",	"No sound output" },
		{ "stale_link_key",	"Pair again" },
		{ "busy",		"Busy, try again" },
		{ "powered_off",	"Bluetooth is off" },
		{ "no_adapter",		"No adapter" },
		{ "not_permitted",	"Not allowed" },
		{ "not_found",		"Unknown device" },
		{ "pin_required",	"Needs a PIN" },
		{ "not_in_pairing_mode", "Not in pairing mode" },
		{ "already_paired",	"Already paired" },
		{ "hcsecd_unavailable",	"hcsecd is not running" },
	};
	size_t	 text_index;

	for (text_index = 0; text_index < sizeof(error_texts) / sizeof(error_texts[0]); text_index++)
		if (strcmp(code, error_texts[text_index].code) == 0)
			return (error_texts[text_index].text);

	return ("Failed");
}

const char *
device_error_tooltip(const char *code, const char *detail)
{

	if (strcmp(code, "no_answer") == 0)
		return ("Turn it on, bring it closer, or disconnect it from the other device.");
	if (strcmp(code, "pin_required") == 0)
		return ("Pair again and enter the PIN from the device's manual, often 0000.");
	if (strcmp(code, "not_in_pairing_mode") == 0)
		return ("Put the device in pairing mode, then try again.");

	return (detail[0] != '\0' ? detail : code);
}
