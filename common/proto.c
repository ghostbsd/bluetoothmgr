/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * proto.c - encode and decode the IPC wire format. SPEC.md Part B.
 *
 * Built on jansson. Chosen over json-glib because it is plain C with no GLib
 * dependency, which lets this file link into the GLib-free daemon and the GTK
 * clients alike. See PLAN.md, dependencies.
 *
 * A note on jansson's reference counting, since it is the one thing that
 * surprises people. json_object_set_new() and json_array_append_new() steal
 * the reference you pass them, so the value is freed when its parent is. The
 * plain set()/append() variants do not steal, leaving you to decref yourself.
 * Everything below uses the _new() forms, so exactly one json_decref() on the
 * root frees the whole tree.
 */

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jansson.h>

#include "btaddr.h"
#include "btmgr.h"
#include "proto.h"
#include "sanitise.h"
#include "state.h"

/*
 * Must come after the system headers: it redefines malloc and friends. The
 * pragma says so to clang-include-cleaner, which sees no direct use of this
 * header because the use is macro replacement of malloc(), not a symbol.
 */
#include "memcheck.h"	/* IWYU pragma: keep */

static int	 pin_is_sendable(const char *pin);
static int	 set_string(json_t *obj, const char *key, const char *value);
static int	 read_boolean(json_t *obj, const char *key, int *out);
static int	 read_int(json_t *value, int *out);
static int	 json_string_is(json_t *value, const char *want);
static int	 read_adapter(json_t *obj, struct proto_adapter_state *out);
static int	 read_connection(json_t *obj, struct proto_connection *out);
static const char *string_without_nul(json_t *value);
static int	 read_text(json_t *obj, const char *key, char *out,
		     size_t out_size);
static int	 read_device(json_t *obj, struct proto_device *out);
static int	 read_device_class(const char *text, uint8_t *device_class);
static int	 read_found_device(json_t *obj, struct proto_found_device *out);
static char	*render(json_t *root);
static json_t	*adapter_json(const struct btmgr_adapter *a);
static json_t	*conn_json(const struct btmgr_conn *c);
static int	 has_control(const char *text);
static json_t	*device_json(const struct state_device *device);

/*
 * A name is cosmetic, so A7.1 transliterates it. A PIN is an exact secret and
 * hcsecd_set() runs it through the same sanitiser, so anything A7.1 would
 * rewrite is refused. Shared by both directions, so a frontend learns at once
 * rather than after a round trip.
 */
static int
pin_is_sendable(const char *pin)
{
	size_t	 i, len;

	len = strlen(pin);
	if (len == 0 || len > BTMGR_PIN_MAX)
		return (0);

	for (i = 0; i < len; i++) {
		unsigned char ch = (unsigned char)pin[i];

		if (ch == '"' || ch == '\\' || ch < 0x20 || ch == 0x7f)
			return (0);
	}

	return (1);
}

/*
 * Serialise a tree to one line, append the newline, and free the tree.
 *
 * Takes ownership of root, so callers never have to think about the failure
 * paths. Returns a malloc'd string the caller frees, or NULL.
 */
static char *
render(json_t *root)
{
	char	*body, *line;
	size_t	 len;

	if (root == NULL)
		return (NULL);

	/* JSON_COMPACT keeps lines short; the format is machine facing. */
	body = json_dumps(root, JSON_COMPACT);
	json_decref(root);
	if (body == NULL)
		return (NULL);

	len = strlen(body);

	/* +2 for the '\n' and the NUL. */
	line = malloc(len + 2);
	if (line == NULL) {
		free(body);
		return (NULL);
	}

	memcpy(line, body, len);
	line[len] = '\n';
	line[len + 1] = '\0';

	free(body);

	return (line);
}

static json_t *
adapter_json(const struct btmgr_adapter *a)
{
	char	address_text[BTMGR_ADDRESS_STRSIZE];
	char	name[BTMGR_NAME_SIZE];
	json_t	*o;

	o = json_object();
	if (o == NULL)
		return (NULL);

	/*
	 * B1.4. a->name is whatever the controller reported. Replacing here
	 * rather than at the caller means no future filler of this struct can
	 * reintroduce a name that json_string() refuses, which would discard
	 * the whole state event and silently stop every client's updates.
	 */
	if (btmgr_sanitise_utf8(a->name, name, sizeof(name)) != 0)
		name[0] = '\0';

	if (set_string(o, "address", bt_ntoa(&a->bdaddr, address_text)) != 0 ||
	    set_string(o, "name", name) != 0 ||
	    set_string(o, "node", a->node) != 0) {
		json_decref(o);
		return (NULL);
	}

	return (o);
}

static json_t *
conn_json(const struct btmgr_conn *c)
{
	char	address_text[BTMGR_ADDRESS_STRSIZE];
	json_t	*o;

	o = json_object();
	if (o == NULL)
		return (NULL);

	if (set_string(o, "address", bt_ntoa(&c->bdaddr, address_text)) != 0 ||
	    json_object_set_new(o, "handle", json_integer(c->handle)) != 0 ||
	    set_string(o, "link", c->acl ? "acl" : "sco") != 0 ||
	    json_object_set_new(o, "encrypted",
	    json_boolean(c->encrypted)) != 0 ||
	    set_string(o, "role", c->master ? "master" : "slave") != 0) {
		json_decref(o);
		return (NULL);
	}

	return (o);
}

static int
has_control(const char *text)
{

	for (; *text != '\0'; text++)
		if ((unsigned char)*text < 0x20 || *text == 0x7f)
			return (1);

	return (0);
}

static json_t *
device_json(const struct state_device *device)
{
	char	 address[BTMGR_ADDRESS_BUFSZ];
	json_t	*object;

	object = json_object();
	if (object == NULL)
		return (NULL);

	btmgr_address_format(device->address, address, sizeof(address));

	if (set_string(object, "address", address) != 0 ||
	    set_string(object, "name", device->name) != 0 ||
	    set_string(object, "alias", device->alias) != 0 ||
	    set_string(object, "type", device->type) != 0) {
		json_decref(object);
		return (NULL);
	}

	return (object);
}

/* Length included, so a NUL inside the string cannot truncate the test. */
static int
json_string_is(json_t *value, const char *want)
{
	size_t	 len = strlen(want);

	return (json_string_length(value) == len &&
	    memcmp(json_string_value(value), want, len) == 0);
}

/* The adapter object. Every field is required, as in a connection. */
static int
read_adapter(json_t *obj, struct proto_adapter_state *out)
{
	json_t	*value;

	if (!json_is_object(obj))
		return (-1);

	value = json_object_get(obj, "address");
	if (!json_is_string(value) ||
	    !bt_aton(json_string_value(value), &out->address))
		return (-1);

	value = json_object_get(obj, "name");
	if (!json_is_string(value) ||
	    strlcpy(out->name, json_string_value(value), sizeof(out->name)) >=
	    sizeof(out->name))
		return (-1);

	value = json_object_get(obj, "node");
	if (!json_is_string(value) ||
	    strlcpy(out->node, json_string_value(value), sizeof(out->node)) >=
	    sizeof(out->node))
		return (-1);

	return (0);
}

/*
 * One connection object. Every field is required: a frontend that showed a
 * connection with a defaulted role or handle would be inventing it.
 */
static int
read_connection(json_t *obj, struct proto_connection *out)
{
	json_t		*value;
	json_int_t	 handle;

	if (!json_is_object(obj))
		return (-1);

	value = json_object_get(obj, "address");
	if (!json_is_string(value) ||
	    !bt_aton(json_string_value(value), &out->address))
		return (-1);

	value = json_object_get(obj, "handle");
	if (!json_is_integer(value))
		return (-1);
	handle = json_integer_value(value);
	if (handle < 0 || handle > UINT16_MAX)
		return (-1);
	out->handle = (int)handle;

	value = json_object_get(obj, "link");
	if (!json_is_string(value))
		return (-1);
	if (json_string_is(value, "acl"))
		out->acl = 1;
	else if (json_string_is(value, "sco"))
		out->acl = 0;
	else
		return (-1);

	value = json_object_get(obj, "role");
	if (!json_is_string(value))
		return (-1);
	if (json_string_is(value, "master"))
		out->master = 1;
	else if (json_string_is(value, "slave"))
		out->master = 0;
	else
		return (-1);

	return (read_boolean(obj, "encrypted", &out->encrypted));
}

static const char *
string_without_nul(json_t *value)
{

	if (!json_is_string(value) ||
	    strlen(json_string_value(value)) != json_string_length(value))
		return (NULL);

	return (json_string_value(value));
}

static int
read_text(json_t *obj, const char *key, char *out, size_t out_size)
{
	const char	*text = string_without_nul(json_object_get(obj, key));

	if (text == NULL || strlcpy(out, text, out_size) >= out_size)
		return (-1);

	return (0);
}

/* Every field is required, as in a connection. */
static int
read_device(json_t *obj, struct proto_device *out)
{
	const char	*address;

	if (!json_is_object(obj))
		return (-1);

	address = string_without_nul(json_object_get(obj, "address"));
	if (address == NULL || !bt_aton(address, &out->address))
		return (-1);

	if (read_text(obj, "name", out->name, sizeof(out->name)) != 0 ||
	    read_text(obj, "alias", out->alias, sizeof(out->alias)) != 0 ||
	    read_text(obj, "type", out->type, sizeof(out->type)) != 0)
		return (-1);

	return (0);
}

/* A missing or non-boolean key is a malformed message, not a false. */
static int
read_boolean(json_t *obj, const char *key, int *out)
{
	json_t	*value = json_object_get(obj, key);

	if (!json_is_boolean(value))
		return (-1);

	*out = json_is_true(value) ? 1 : 0;

	return (0);
}

/* json_int_t is 64-bit, so a cast to int alone would wrap a large value. */
static int
read_int(json_t *value, int *out)
{
	json_int_t	 number;

	if (!json_is_integer(value))
		return (-1);

	number = json_integer_value(value);
	if (number < INT_MIN || number > INT_MAX)
		return (-1);

	*out = (int)number;

	return (0);
}

/* "28:04:3c" is printed high byte first; HCI order is low byte first. */
static int
read_device_class(const char *text, uint8_t *device_class)
{
	size_t	byte, position;
	int	high, low;

	if (strlen(text) != sizeof("xx:xx:xx") - 1)
		return (-1);

	for (byte = 0; byte < NG_HCI_CLASS_SIZE; byte++) {
		position = byte * 3;
		high = btmgr_hex_digit(text[position]);
		low = btmgr_hex_digit(text[position + 1]);
		if (high < 0 || low < 0)
			return (-1);
		if (byte < NG_HCI_CLASS_SIZE - 1 && text[position + 2] != ':')
			return (-1);

		device_class[NG_HCI_CLASS_SIZE - 1 - byte] =
		    (uint8_t)(high * 16 + low);
	}

	return (0);
}

/* Every field but name is required, as in the adapter object. */
static int
read_found_device(json_t *obj, struct proto_found_device *out)
{
	json_t	*value;

	value = json_object_get(obj, "address");
	if (!json_is_string(value) ||
	    !bt_aton(json_string_value(value), &out->address))
		return (-1);

	value = json_object_get(obj, "class");
	if (!json_is_string(value) ||
	    read_device_class(json_string_value(value),
	    out->device_class) != 0)
		return (-1);

	value = json_object_get(obj, "type");
	if (!json_is_string(value) || json_string_value(value)[0] == '\0' ||
	    strlcpy(out->type, json_string_value(value), sizeof(out->type)) >=
	    sizeof(out->type))
		return (-1);

	/* B7.3: absent until the name is resolved. */
	out->name[0] = '\0';
	if (json_object_get(obj, "name") != NULL &&
	    read_text(obj, "name", out->name, sizeof(out->name)) != 0)
		return (-1);

	return (0);
}

static int
read_audio(json_t *obj, struct proto_audio *out)
{
	const char	*address;

	address = string_without_nul(json_object_get(obj, "address"));
	if (address == NULL || !bt_aton(address, &out->address))
		return (-1);

	if (read_text(obj, "device", out->device, sizeof(out->device)) != 0 || out->device[0] == '\0')
		return (-1);

	return (0);
}

int
proto_parse_msg(const char *line, size_t len, struct proto_msg *out)
{
	json_error_t	 err;
	json_t		*root, *value;
	size_t		 i, n;

	memset(out, 0, sizeof(*out));

	root = json_loadb(line, len, 0, &err);
	if (root == NULL)
		return (-1);
	if (!json_is_object(root)) {
		json_decref(root);
		return (-1);
	}

	value = json_object_get(root, "id");
	if (json_is_integer(value)) {
		json_int_t	 id = json_integer_value(value);

		/* B3.3 makes the two kinds exclusive. */
		if (json_is_string(json_object_get(root, "event"))) {
			json_decref(root);
			return (-1);
		}

		/*
		 * Narrowing without this check lets id 4294967296 arrive as 0
		 * and complete whichever request holds that id.
		 */
		if (id < 0 || id > INT_MAX) {
			json_decref(root);
			return (-1);
		}

		out->kind = PROTO_MSG_REPLY;
		out->request_id = (int)id;

		/* B3's envelope: a reply without ok is malformed. */
		if (read_boolean(root, "ok", &out->succeeded) != 0) {
			json_decref(root);
			return (-1);
		}

		value = json_object_get(root, "error");
		if (json_is_string(value))
			strlcpy(out->error_code, json_string_value(value),
			    sizeof(out->error_code));

		value = json_object_get(root, "detail");
		if (json_is_string(value))
			strlcpy(out->error_detail, json_string_value(value),
			    sizeof(out->error_detail));

		json_decref(root);

		return (0);
	}

	value = json_object_get(root, "event");
	if (!json_is_string(value)) {
		json_decref(root);		/* neither a reply nor an event */
		return (-1);
	}

	out->kind = PROTO_MSG_EVENT;
	strlcpy(out->event_name, json_string_value(value),
	    sizeof(out->event_name));

	if (read_int(json_object_get(root, "proto"), &out->proto_version) == 0)
		out->has_proto_version = 1;

	/*
	 * Every field is required. Letting a missing adapter_present default
	 * to false would make a truncated event indistinguishable from an
	 * unplugged dongle, which is what the applet hides itself for.
	 */
	if (strcmp(out->event_name, "state") == 0) {
		value = json_object_get(root, "connections");
		if (!json_is_array(value) ||
		    read_boolean(root, "adapter_present",
		    &out->state.adapter_present) != 0 ||
		    read_boolean(root, "powered", &out->state.powered) != 0 ||
		    read_boolean(root, "discoverable",
		    &out->state.discoverable) != 0 ||
		    read_boolean(root, "scanning", &out->state.scanning) != 0) {
			json_decref(root);
			return (-1);
		}

		n = json_array_size(value);
		if (n > BTMGR_MAX_CONNS)
			n = BTMGR_MAX_CONNS;

		for (i = 0; i < n; i++) {
			if (read_connection(json_array_get(value, i),
			    &out->state.connections[i]) != 0) {
				json_decref(root);
				return (-1);
			}
		}

		value = json_object_get(root, "adapter");
		if (out->state.adapter_present &&
		    read_adapter(value, &out->state) != 0) {
			json_decref(root);
			return (-1);
		}

		out->state.connection_count = (int)n;

		/* An older daemon sends no devices at all. */
		value = json_object_get(root, "devices");
		if (value != NULL && !json_is_array(value)) {
			json_decref(root);
			return (-1);
		}
		n = json_array_size(value);
		if (n > BTMGR_MAX_DEVICES)
			n = BTMGR_MAX_DEVICES;
		for (i = 0; i < n; i++) {
			if (read_device(json_array_get(value, i),
			    &out->state.devices[i]) != 0) {
				json_decref(root);
				return (-1);
			}
		}
		out->state.device_count = (int)n;

		out->has_state = 1;
	}

	if (strcmp(out->event_name, "device_found") == 0) {
		if (read_found_device(root, &out->found_device) != 0) {
			json_decref(root);
			return (-1);
		}
		out->has_found_device = 1;
	}

	if (strcmp(out->event_name, "audio_added") == 0 || strcmp(out->event_name, "audio_removed") == 0) {
		if (read_audio(root, &out->audio) != 0) {
			json_decref(root);
			return (-1);
		}
		out->has_audio = 1;
	}

	/* B7.2. The detail shares the reply's field. */
	if (strcmp(out->event_name, "scan_failed") == 0) {
		value = json_object_get(root, "detail");
		if (!json_is_string(value)) {
			json_decref(root);
			return (-1);
		}
		strlcpy(out->error_detail, json_string_value(value),
		    sizeof(out->error_detail));
	}

	json_decref(root);

	return (0);
}

/*
 * json_string() returns NULL for invalid UTF-8 as well as for allocation
 * failure, and set_new() then leaves the key out, so an unchecked insertion
 * renders a command with a field silently missing.
 */
static int
set_string(json_t *obj, const char *key, const char *value)
{
	json_t	*str = json_string(value);

	if (str == NULL)
		return (-1);

	/* Steals the reference even when it fails, so there is no leak. */
	return (json_object_set_new(obj, key, str));
}

char *
proto_encode_cmd(const struct proto_cmd *cmd)
{
	char	 address_text[BTMGR_ADDRESS_STRSIZE];
	json_t	*obj;

	if (cmd == NULL || cmd->id < 0 || cmd->name[0] == '\0')
		return (NULL);
	if (cmd->has_pin && !pin_is_sendable(cmd->pin))
		return (NULL);
	/* The parser refuses an empty name, so emitting one is a doomed send. */
	if (cmd->has_device_name && cmd->device_name[0] == '\0')
		return (NULL);
	if (cmd->has_action && cmd->action != PROTO_ACTION_START &&
	    cmd->action != PROTO_ACTION_STOP)
		return (NULL);

	obj = json_object();
	if (obj == NULL)
		return (NULL);

	if (json_object_set_new(obj, "id", json_integer(cmd->id)) != 0 ||
	    set_string(obj, "cmd", cmd->name) != 0)
		goto fail;

	if (cmd->has_address &&
	    set_string(obj, "address", bt_ntoa(&cmd->address, address_text)) != 0)
		goto fail;
	if (cmd->has_timeout &&
	    json_object_set_new(obj, "timeout",
	    json_integer(cmd->timeout)) != 0)
		goto fail;
	if (cmd->has_on &&
	    json_object_set_new(obj, "on", json_boolean(cmd->on)) != 0)
		goto fail;
	if (cmd->has_force &&
	    json_object_set_new(obj, "force", json_boolean(cmd->force)) != 0)
		goto fail;
	if (cmd->has_pin && set_string(obj, "pin", cmd->pin) != 0)
		goto fail;
	if (cmd->has_action && set_string(obj, "action",
	    cmd->action == PROTO_ACTION_STOP ? "stop" : "start") != 0)
		goto fail;
	if (cmd->has_duration &&
	    json_object_set_new(obj, "duration",
	    json_integer(cmd->duration)) != 0)
		goto fail;
	if (cmd->has_device_name &&
	    set_string(obj, "name", cmd->device_name) != 0)
		goto fail;

	return (render(obj));

fail:
	json_decref(obj);

	return (NULL);
}

char *
proto_hello(void)
{
	json_t	*o;

	o = json_object();
	if (o == NULL)
		return (NULL);

	if (set_string(o, "event", "hello") != 0 ||
	    json_object_set_new(o, "proto",
	    json_integer(BTMGR_PROTO_VERSION)) != 0 ||
	    set_string(o, "daemon", "bluetoothmgr/0.1.0") != 0) {
		json_decref(o);
		return (NULL);
	}

	return (render(o));
}

/* The state event. SPEC.md B5. devices comes from the A4 store. */
char *
proto_state_event(const struct state *st)
{
	json_t	*o, *devices, *conns, *adapter, *one;
	int	 i;

	o = json_object();
	if (o == NULL)
		return (NULL);

	if (set_string(o, "event", "state") != 0 ||
	    json_object_set_new(o, "adapter_present",
	    json_boolean(st->adapter_present)) != 0 ||
	    json_object_set_new(o, "powered",
	    json_boolean(st->powered)) != 0 ||
	    json_object_set_new(o, "discoverable",
	    json_boolean(st->discoverable)) != 0 ||
	    json_object_set_new(o, "scanning",
	    json_boolean(st->scanning)) != 0)
		goto fail;

	adapter = st->adapter_present ? adapter_json(&st->adapter) :
	    json_null();
	if (adapter == NULL || json_object_set_new(o, "adapter", adapter) != 0)
		goto fail;

	/* Inserted before filling, so the array is owned by o on any failure. */
	conns = json_array();
	if (conns == NULL || json_object_set_new(o, "connections", conns) != 0)
		goto fail;
	for (i = 0; i < st->nconns; i++) {
		one = conn_json(&st->conns[i]);
		if (one == NULL || json_array_append_new(conns, one) != 0)
			goto fail;
	}

	devices = json_array();
	if (devices == NULL ||
	    json_object_set_new(o, "devices", devices) != 0)
		goto fail;
	for (i = 0; i < st->ndevices; i++) {
		one = device_json(&st->devices[i]);
		if (one == NULL || json_array_append_new(devices, one) != 0)
			goto fail;
	}

	return (render(o));

fail:
	json_decref(o);

	return (NULL);
}

/* The class prints high byte first, as B5 shows it. */
char *
proto_device_found_event(const bdaddr_t *address, const uint8_t *device_class,
    const char *type_name, const char *name)
{
	char	 address_text[BTMGR_ADDRESS_STRSIZE];
	char	 class_text[sizeof("xx:xx:xx")];
	json_t	*o;

	(void)snprintf(class_text, sizeof(class_text), "%02x:%02x:%02x",
	    device_class[2], device_class[1], device_class[0]);

	o = json_object();
	if (o == NULL)
		return (NULL);

	if (set_string(o, "event", "device_found") != 0 ||
	    set_string(o, "address", bt_ntoa(address, address_text)) != 0 ||
	    set_string(o, "class", class_text) != 0 ||
	    set_string(o, "type", type_name) != 0 ||
	    (name != NULL && set_string(o, "name", name) != 0)) {
		json_decref(o);
		return (NULL);
	}

	return (render(o));
}

char *
proto_scan_failed_event(const char *detail)
{
	json_t	*o;

	o = json_object();
	if (o == NULL)
		return (NULL);

	if (set_string(o, "event", "scan_failed") != 0 ||
	    set_string(o, "detail", detail) != 0) {
		json_decref(o);
		return (NULL);
	}

	return (render(o));
}

char *
proto_audio_event(const char *event_name, const bdaddr_t *address, const char *device)
{
	char	 address_text[BTMGR_ADDRESS_STRSIZE];
	json_t	*o;

	o = json_object();
	if (o == NULL)
		return (NULL);

	if (set_string(o, "event", event_name) != 0 ||
	    set_string(o, "address", bt_ntoa(address, address_text)) != 0 ||
	    set_string(o, "device", device) != 0) {
		json_decref(o);
		return (NULL);
	}

	return (render(o));
}

char *
proto_ok(int id)
{
	json_t	*o;

	o = json_object();
	if (o == NULL)
		return (NULL);

	if (json_object_set_new(o, "id", json_integer(id)) != 0 ||
	    json_object_set_new(o, "ok", json_true()) != 0) {
		json_decref(o);
		return (NULL);
	}

	return (render(o));
}

char *
proto_error(int id, const char *code, const char *detail)
{
	json_t	*o;

	o = json_object();
	if (o == NULL)
		return (NULL);

	if (json_object_set_new(o, "id", json_integer(id)) != 0 ||
	    json_object_set_new(o, "ok", json_false()) != 0 ||
	    set_string(o, "error", code) != 0 ||
	    (detail != NULL && set_string(o, "detail", detail) != 0)) {
		json_decref(o);
		return (NULL);
	}

	return (render(o));
}

/* The line is a slice of the caller's buffer, not NUL terminated. */
int
proto_parse_cmd(const char *line, size_t length, struct proto_cmd *command,
    char *code, size_t code_size)
{
	json_error_t	 parse_error;
	json_t		*root, *value;
	const char	*failure = "bad_json";
	const char	*text;

	memset(command, 0, sizeof(*command));
	command->id = -1;

	root = json_loadb(line, length, 0, &parse_error);
	if (root == NULL || !json_is_object(root))
		goto bad;

	/* B3.1: the id first, so even an error reply can be matched. */
	(void)read_int(json_object_get(root, "id"), &command->id);
	if (command->id < 0) {
		failure = "missing_id";
		goto bad;
	}

	value = json_object_get(root, "cmd");
	if (!json_is_string(value)) {
		failure = "missing_cmd";
		goto bad;
	}
	if (strlcpy(command->name, json_string_value(value),
	    sizeof(command->name)) >= sizeof(command->name)) {
		failure = "not_found";
		goto bad;
	}

	/* A malformed optional field is an error, never read as absent. */
	value = json_object_get(root, "address");
	if (value != NULL) {
		if (!json_is_string(value) ||
		    !bt_aton(json_string_value(value), &command->address)) {
			failure = "bad_address";
			goto bad;
		}
		command->has_address = 1;
	}

	value = json_object_get(root, "timeout");
	if (value != NULL) {
		if (read_int(value, &command->timeout) != 0)
			goto bad;
		command->has_timeout = 1;
	}

	value = json_object_get(root, "on");
	if (value != NULL) {
		if (!json_is_boolean(value))
			goto bad;
		command->on = json_is_true(value) ? 1 : 0;
		command->has_on = 1;
	}

	value = json_object_get(root, "force");
	if (value != NULL) {
		if (!json_is_boolean(value))
			goto bad;
		command->force = json_is_true(value) ? 1 : 0;
		command->has_force = 1;
	}

	value = json_object_get(root, "action");
	if (value != NULL) {
		if (json_string_is(value, "start"))
			command->action = PROTO_ACTION_START;
		else if (json_string_is(value, "stop"))
			command->action = PROTO_ACTION_STOP;
		else
			goto bad;
		command->has_action = 1;
	}

	value = json_object_get(root, "duration");
	if (value != NULL) {
		if (read_int(value, &command->duration) != 0)
			goto bad;
		command->has_duration = 1;
	}

	/* A PIN is exact, so anything A7.1 would rewrite is refused. */
	value = json_object_get(root, "pin");
	if (value != NULL) {
		if (!json_is_string(value))
			goto bad;
		text = json_string_value(value);
		if (!pin_is_sendable(text) ||
		    strlcpy(command->pin, text, sizeof(command->pin)) >=
		    sizeof(command->pin))
			goto bad;
		command->has_pin = 1;
	}

	/* Absent is how "no name" is spelled, so an empty one is refused. */
	value = json_object_get(root, "name");
	if (value != NULL) {
		if (!json_is_string(value))
			goto bad;
		text = json_string_value(value);
		if (text[0] == '\0' || has_control(text) ||
		    strlcpy(command->device_name, text,
		    sizeof(command->device_name)) >=
		    sizeof(command->device_name))
			goto bad;
		command->has_device_name = 1;
	}

	json_decref(root);

	return (0);

bad:
	strlcpy(code, failure, code_size);
	json_decref(root);

	return (-1);
}
