/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * applet_menu.c - the menu both front parts show, laid out as on macOS: a
 * Bluetooth row with a switch, then the paired devices, each with a switch.
 * PLAN.md M6.
 */

#include <string.h>

#include <gtk/gtk.h>

#include "applet_menu.h"
#include "btaddr.h"

/* The daemon's detail, or the hint for no_answer. */
#define	MENU_TEXT_SIZE	(BTMGR_DETAIL_MAX + 1)

/* Space between the icon, the name and the status in a row. */
#define	ROW_SPACING	8

/* Longer names end in "…". */
#define	NAME_CHARS	30

struct pending_device {
	bdaddr_t	address;
	int		connecting;	/* otherwise disconnecting */
};

/* A failed request, shown in its row until the next flip or the menu closes. */
struct row_error {
	const char	*text;		/* NULL = no error */
	char		 tooltip[MENU_TEXT_SIZE];
};

struct device_error {
	bdaddr_t		 address;
	struct row_error	 error;
};

/* One per request out, released by its reply or by a lost connection. */
struct menu_request {
	struct applet_menu	*menu;
	int			 in_use;
	int			 is_power;
	int			 has_address;
	bdaddr_t		 address;
};

struct applet_menu {
	struct daemon_link	*link;
	GtkWidget		*gtk_menu;	/* the open menu, or NULL */
	guint			 refill_source;	/* idle refill, 0 = none */
	int			 power_pending;	/* set_power is out */
	int			 power_wanted;
	struct row_error	 power_error;
	int			 pending_count;
	struct pending_device	 pending[BTMGR_MAX_PENDING_REQUESTS];
	int			 error_count;
	struct device_error	 errors[BTMGR_MAX_DEVICES];
	struct menu_request	 requests[BTMGR_MAX_PENDING_REQUESTS];
};

/* One per row with a switch, freed with its menu item. */
struct switch_row {
	struct applet_menu	*menu;
	GtkWidget		*toggle;
	int			 building;	/* the switch is being set up */
	int			 is_power;
	bdaddr_t		 address;
	char			 label[BTMGR_NAME_SIZE];
};

/* A device and its link state, for sorting. */
struct sorted_device {
	const struct proto_device	*device;
	int				 connected;
};

static void	 device_label(const struct proto_device *device, char *out,
		     size_t out_size);
static const char *device_icon(const struct proto_device *device);
static int	 device_can_connect(const struct proto_device *device);
static int	 device_connected(const struct proto_adapter_state *adapter,
		     const bdaddr_t *address);
static gint	 compare_devices(gconstpointer first, gconstpointer second,
		     gpointer data);
static const struct pending_device *find_pending(
		     const struct applet_menu *menu, const bdaddr_t *address);
static void	 forget_pending(struct applet_menu *menu,
		     const bdaddr_t *address);
static const char *error_text(const char *code);
static struct row_error *find_error(struct applet_menu *menu,
		     const bdaddr_t *address);
static struct row_error *new_error(struct applet_menu *menu,
		     const struct menu_request *request);
static void	 forget_error(struct applet_menu *menu,
		     const bdaddr_t *address);
static void	 set_error(struct row_error *error, const char *code,
		     const char *detail);
static int	 send_request(struct applet_menu *menu, struct proto_cmd *cmd);
static void	 on_reply(const struct proto_msg *reply, void *data);
static void	 flip_power(struct switch_row *row, int wanted);
static void	 flip_device(struct switch_row *row, int wanted);
static gboolean	 on_state_set(GtkSwitch *toggle, gboolean wanted,
		     gpointer data);
static void	 on_row_activate(GtkMenuItem *item, gpointer data);
static gboolean	 pointer_on_switch(GtkWidget *toggle, GdkEventButton *event);
static gboolean	 on_row_release(GtkWidget *widget, GdkEventButton *event,
		     gpointer data);
static void	 free_closure_data(gpointer data, GClosure *closure);
static GtkWidget *switch_item(struct switch_row *row, GtkWidget *content,
		     int state, int active);
static void	 append_text(GtkWidget *menu, const char *text);
static GtkWidget *two_lines(GtkWidget *title, const char *status_text);
static void	 append_power(struct applet_menu *menu,
		     const struct proto_adapter_state *adapter);
static void	 append_device(struct applet_menu *menu,
		     const struct proto_device *device, int connected,
		     int powered);
static void	 destroy_child(GtkWidget *child, gpointer data);
static void	 fill(struct applet_menu *menu);
static gboolean	 on_refill(gpointer data);
static void	 schedule_refill(struct applet_menu *menu);
static void	 on_menu_destroy(GtkWidget *widget, gpointer data);

/* The friendly name, then the hosts alias, then the address. */
static void
device_label(const struct proto_device *device, char *out, size_t out_size)
{

	if (device->name[0] != '\0')
		(void)g_strlcpy(out, device->name, out_size);
	else if (device->alias[0] != '\0')
		(void)g_strlcpy(out, device->alias, out_size);
	else
		btmgr_address_format(device->address.b, out, out_size);
}

/* Icon names for the B5.3 types. */
static const char *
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

	for (icon_index = 0; icon_index < G_N_ELEMENTS(icons); icon_index++)
		if (strcmp(device->type, icons[icon_index].type) == 0)
			return (icons[icon_index].icon);

	return ("bluetooth");
}

/* E1.3, until M3c sends can_connect (B5.11). */
static int
device_can_connect(const struct proto_device *device)
{

	return (strcmp(device->type, "keyboard") != 0 &&
	    strcmp(device->type, "mouse") != 0);
}

static int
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

/* Connected first, then by name, as gnome-shell does. */
static gint
compare_devices(gconstpointer first, gconstpointer second, gpointer data)
{
	const struct sorted_device	*first_device = first;
	const struct sorted_device	*second_device = second;
	char				 first_label[BTMGR_NAME_SIZE];
	char				 second_label[BTMGR_NAME_SIZE];

	(void)data;
	if (first_device->connected != second_device->connected)
		return (second_device->connected - first_device->connected);

	device_label(first_device->device, first_label, sizeof(first_label));
	device_label(second_device->device, second_label,
	    sizeof(second_label));

	return (g_utf8_collate(first_label, second_label));
}

static const struct pending_device *
find_pending(const struct applet_menu *menu, const bdaddr_t *address)
{
	int	 pending_index;

	for (pending_index = 0; pending_index < menu->pending_count;
	    pending_index++)
		if (memcmp(&menu->pending[pending_index].address, address,
		    sizeof(*address)) == 0)
			return (&menu->pending[pending_index]);

	return (NULL);
}

static void
forget_pending(struct applet_menu *menu, const bdaddr_t *address)
{
	int	 pending_index;

	for (pending_index = 0; pending_index < menu->pending_count;
	    pending_index++) {
		if (memcmp(&menu->pending[pending_index].address, address,
		    sizeof(*address)) != 0)
			continue;
		menu->pending_count--;
		menu->pending[pending_index] =
		    menu->pending[menu->pending_count];
		return;
	}
}

/* Short words for the B6.1 codes, shown in the row. */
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
};

#define	TEXT_FAILED		"Failed"
#define	TEXT_CONNECTING		"Connecting…"
#define	TEXT_DISCONNECTING	"Disconnecting…"
#define	TEXT_CONNECTED		"Connected"
#define	TEXT_PAIRED		"Paired"
#define	TEXT_TURNING_ON		"Turning on…"
#define	TEXT_TURNING_OFF	"Turning off…"
#define	TEXT_ON			"On"
#define	TEXT_OFF		"Off"

static const char *
error_text(const char *code)
{
	size_t	 text_index;

	for (text_index = 0; text_index < G_N_ELEMENTS(error_texts);
	    text_index++)
		if (strcmp(code, error_texts[text_index].code) == 0)
			return (error_texts[text_index].text);

	return (TEXT_FAILED);
}

static struct row_error *
find_error(struct applet_menu *menu, const bdaddr_t *address)
{
	int	 error_index;

	for (error_index = 0; error_index < menu->error_count; error_index++)
		if (memcmp(&menu->errors[error_index].address, address,
		    sizeof(*address)) == 0)
			return (&menu->errors[error_index].error);

	return (NULL);
}

/* The error slot of the request's row, or NULL when the list is full. */
static struct row_error *
new_error(struct applet_menu *menu, const struct menu_request *request)
{
	struct row_error	*error;

	if (request->is_power)
		return (&menu->power_error);
	if (!request->has_address)
		return (NULL);

	error = find_error(menu, &request->address);
	if (error != NULL || menu->error_count >= BTMGR_MAX_DEVICES)
		return (error);

	menu->errors[menu->error_count].address = request->address;
	return (&menu->errors[menu->error_count++].error);
}

static void
forget_error(struct applet_menu *menu, const bdaddr_t *address)
{
	int	 error_index;

	for (error_index = 0; error_index < menu->error_count; error_index++) {
		if (memcmp(&menu->errors[error_index].address, address,
		    sizeof(*address)) != 0)
			continue;
		menu->error_count--;
		menu->errors[error_index] = menu->errors[menu->error_count];
		return;
	}
}

/* The tooltip says what to do, or holds the daemon's detail. */
static void
set_error(struct row_error *error, const char *code, const char *detail)
{

	error->text = error_text(code);
	if (strcmp(code, "no_answer") == 0)
		detail = "Turn it on, bring it closer, or disconnect it from "
		    "the other device.";
	(void)g_strlcpy(error->tooltip, detail[0] != '\0' ? detail : code,
	    sizeof(error->tooltip));
}

/* 0 once the request is out; otherwise the row's error is set. */
static int
send_request(struct applet_menu *menu, struct proto_cmd *cmd)
{
	struct menu_request	 attempt;
	struct menu_request	*request;
	struct row_error	*error;
	int			 request_index;

	memset(&attempt, 0, sizeof(attempt));
	attempt.menu = menu;
	attempt.in_use = 1;
	attempt.is_power = strcmp(cmd->name, "set_power") == 0;
	attempt.has_address = cmd->has_address;
	attempt.address = cmd->address;

	request = NULL;
	for (request_index = 0; request_index < BTMGR_MAX_PENDING_REQUESTS;
	    request_index++)
		if (!menu->requests[request_index].in_use) {
			request = &menu->requests[request_index];
			break;
		}

	if (request == NULL) {
		error = new_error(menu, &attempt);
		if (error != NULL)
			set_error(error, "busy", "Too many requests out");
		return (-1);
	}

	*request = attempt;
	if (daemon_link_request(menu->link, cmd, on_reply, request) != 0) {
		request->in_use = 0;
		error = new_error(menu, &attempt);
		if (error != NULL)
			set_error(error, "io_error",
			    "BluetoothMgr is not reachable");
		return (-1);
	}

	return (0);
}

static void
on_reply(const struct proto_msg *reply, void *data)
{
	struct menu_request	*request = data;
	struct row_error	*error;

	if (request->is_power)
		request->menu->power_pending = 0;
	if (request->has_address)
		forget_pending(request->menu, &request->address);

	if (!reply->succeeded) {
		error = new_error(request->menu, request);
		if (error != NULL)
			set_error(error, reply->error_code,
			    reply->error_detail);
	}

	request->in_use = 0;
	schedule_refill(request->menu);
}

static void
flip_power(struct switch_row *row, int wanted)
{
	struct applet_menu			*menu = row->menu;
	const struct proto_adapter_state	*adapter;
	struct proto_cmd			 cmd;

	adapter = daemon_link_adapter(menu->link);
	if (adapter == NULL || menu->power_pending ||
	    wanted == adapter->powered)
		return;

	memset(&cmd, 0, sizeof(cmd));
	(void)strlcpy(cmd.name, "set_power", sizeof(cmd.name));
	cmd.has_on = 1;
	cmd.on = wanted;

	menu->power_error.text = NULL;
	if (send_request(menu, &cmd) != 0)
		return;
	menu->power_pending = 1;
	menu->power_wanted = wanted;
}

/* Decided from the state at the flip, not when the menu was built. */
static void
flip_device(struct switch_row *row, int wanted)
{
	struct applet_menu			*menu = row->menu;
	const struct proto_adapter_state	*adapter;
	struct proto_cmd			 cmd;

	adapter = daemon_link_adapter(menu->link);
	if (adapter == NULL || find_pending(menu, &row->address) != NULL ||
	    wanted == device_connected(adapter, &row->address) ||
	    menu->pending_count >= BTMGR_MAX_PENDING_REQUESTS)
		return;

	memset(&cmd, 0, sizeof(cmd));
	(void)strlcpy(cmd.name, wanted ? "connect" : "disconnect",
	    sizeof(cmd.name));
	cmd.has_address = 1;
	cmd.address = row->address;

	forget_error(menu, &row->address);
	if (send_request(menu, &cmd) != 0)
		return;

	menu->pending[menu->pending_count].address = row->address;
	menu->pending[menu->pending_count].connecting = wanted;
	menu->pending_count++;
}

/*
 * Every flip ends here: a click on the switch, or Enter on its row. TRUE
 * keeps the trough at the real state while the knob shows the wanted one.
 * The refill then draws the switch from the state, so a refused flip goes back.
 */
static gboolean
on_state_set(GtkSwitch *toggle, gboolean wanted, gpointer data)
{
	struct switch_row	*row = data;

	(void)toggle;
	if (row->building)
		return (TRUE);

	if (row->is_power)
		flip_power(row, wanted);
	else
		flip_device(row, wanted);

	schedule_refill(row->menu);

	return (TRUE);
}

static void
on_row_activate(GtkMenuItem *item, gpointer data)
{
	struct switch_row	*row = data;

	(void)item;
	gtk_switch_set_active(GTK_SWITCH(row->toggle),
	    !gtk_switch_get_active(GTK_SWITCH(row->toggle)));
}

/* The switch draws on its parent's window, where its allocation is given. */
static gboolean
pointer_on_switch(GtkWidget *toggle, GdkEventButton *event)
{
	GtkAllocation	 area;
	int		 x;
	int		 y;

	(void)gdk_window_get_device_position(gtk_widget_get_window(toggle),
	    event->device, &x, &y, NULL);
	gtk_widget_get_allocation(toggle, &area);

	return (x >= area.x && x < area.x + area.width &&
	    y >= area.y && y < area.y + area.height);
}

/*
 * Only a click on the switch flips it, so a click on the name does not
 * connect a device by mistake. Taken either way, so the menu stays open.
 */
static gboolean
on_row_release(GtkWidget *widget, GdkEventButton *event, gpointer data)
{
	struct switch_row	*row = data;

	if (event->button != 1)
		return (FALSE);

	if (pointer_on_switch(row->toggle, event))
		on_row_activate(GTK_MENU_ITEM(widget), data);

	return (TRUE);
}

static void
free_closure_data(gpointer data, GClosure *closure)
{

	(void)closure;
	g_free(data);
}

/*
 * A menu item holding content, with the switch on the right: the trough
 * shows the state, the knob shows active, which differ while a call is out.
 */
static GtkWidget *
switch_item(struct switch_row *row, GtkWidget *content, int state,
    int active)
{
	GtkWidget	*item;

	row->toggle = gtk_switch_new();
	g_signal_connect(row->toggle, "state-set", G_CALLBACK(on_state_set),
	    row);

	/* gtk_switch_set_state() moves the knob too, so it goes first. */
	row->building = 1;
	gtk_switch_set_state(GTK_SWITCH(row->toggle), state);
	gtk_switch_set_active(GTK_SWITCH(row->toggle), active);
	row->building = 0;

	gtk_widget_set_can_focus(row->toggle, FALSE);
	gtk_widget_set_valign(row->toggle, GTK_ALIGN_CENTER);
	gtk_box_pack_end(GTK_BOX(content), row->toggle, FALSE, FALSE, 0);

	item = gtk_menu_item_new();
	gtk_container_add(GTK_CONTAINER(item), content);
	/* Freed with the item, which outlives the switch inside it. */
	g_signal_connect_data(item, "activate", G_CALLBACK(on_row_activate),
	    row, free_closure_data, 0);
	g_signal_connect(item, "button-release-event",
	    G_CALLBACK(on_row_release), row);

	return (item);
}

static void
append_text(GtkWidget *menu, const char *text)
{
	GtkWidget	*item;

	item = gtk_menu_item_new_with_label(text);
	gtk_widget_set_sensitive(item, FALSE);
	gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
}

/* The title over a small grey status line, as in the Windows 11 list. */
static GtkWidget *
two_lines(GtkWidget *title, const char *status_text)
{
	GtkWidget	*lines;
	GtkWidget	*status;
	char		*markup;

	gtk_label_set_xalign(GTK_LABEL(title), 0.0F);

	status = gtk_label_new(NULL);
	markup = g_markup_printf_escaped("<small>%s</small>", status_text);
	gtk_label_set_markup(GTK_LABEL(status), markup);
	g_free(markup);
	gtk_label_set_xalign(GTK_LABEL(status), 0.0F);
	gtk_label_set_ellipsize(GTK_LABEL(status), PANGO_ELLIPSIZE_END);
	gtk_style_context_add_class(gtk_widget_get_style_context(status),
	    "dim-label");

	lines = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_pack_start(GTK_BOX(lines), title, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(lines), status, FALSE, FALSE, 0);

	return (lines);
}

/* "Bluetooth" in bold, with the switch on the right. */
static void
append_power(struct applet_menu *menu,
    const struct proto_adapter_state *adapter)
{
	struct switch_row	*row;
	GtkWidget		*content;
	GtkWidget		*title;
	GtkWidget		*item;
	const char		*status_text;
	int			 has_error;

	row = g_new0(struct switch_row, 1);
	row->menu = menu;
	row->is_power = 1;

	has_error = !menu->power_pending && menu->power_error.text != NULL;
	if (menu->power_pending)
		status_text = menu->power_wanted ? TEXT_TURNING_ON :
		    TEXT_TURNING_OFF;
	else if (has_error)
		status_text = menu->power_error.text;
	else
		status_text = adapter->powered ? TEXT_ON : TEXT_OFF;

	title = gtk_label_new(NULL);
	gtk_label_set_markup(GTK_LABEL(title), "<b>Bluetooth</b>");

	content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, ROW_SPACING);
	gtk_box_pack_start(GTK_BOX(content), two_lines(title, status_text),
	    TRUE, TRUE, 0);

	item = switch_item(row, content, adapter->powered,
	    menu->power_pending ? menu->power_wanted : adapter->powered);
	if (has_error)
		gtk_widget_set_tooltip_text(item, menu->power_error.tooltip);

	gtk_menu_shell_append(GTK_MENU_SHELL(menu->gtk_menu), item);
}

/*
 * The type icon, the name over its status, then the switch.
 * Greyed while Bluetooth is off.
 */
static void
append_device(struct applet_menu *menu, const struct proto_device *device,
    int connected, int powered)
{
	const struct pending_device	*pending;
	const struct row_error		*error;
	struct switch_row		*row;
	GtkWidget			*content;
	GtkWidget			*name;
	GtkWidget			*item;
	const char			*status_text;
	int				 active;

	row = g_new0(struct switch_row, 1);
	row->menu = menu;
	row->address = device->address;
	device_label(device, row->label, sizeof(row->label));

	pending = find_pending(menu, &device->address);
	active = pending != NULL ? pending->connecting : connected;

	error = find_error(menu, &device->address);
	if (pending != NULL)
		status_text = pending->connecting ? TEXT_CONNECTING :
		    TEXT_DISCONNECTING;
	else if (error != NULL)
		status_text = error->text;
	else
		status_text = connected ? TEXT_CONNECTED : TEXT_PAIRED;

	name = gtk_label_new(row->label);
	gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(name), NAME_CHARS);

	content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, ROW_SPACING);
	gtk_box_pack_start(GTK_BOX(content),
	    gtk_image_new_from_icon_name(device_icon(device),
	    GTK_ICON_SIZE_MENU), FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(content), two_lines(name, status_text),
	    TRUE, TRUE, 0);

	/* Packed from the right: the switch first, in switch_item. */
	if (!active && !device_can_connect(device)) {
		g_free(row);
		item = gtk_menu_item_new();
		gtk_container_add(GTK_CONTAINER(item), content);
	} else {
		item = switch_item(row, content, connected, active);
	}
	if (pending == NULL && error != NULL)
		gtk_widget_set_tooltip_text(item, error->tooltip);

	gtk_widget_set_sensitive(item, powered);
	gtk_menu_shell_append(GTK_MENU_SHELL(menu->gtk_menu), item);
}

static void
destroy_child(GtkWidget *child, gpointer data)
{

	(void)data;
	gtk_widget_destroy(child);
}

static void
fill(struct applet_menu *menu)
{
	const struct proto_adapter_state	*adapter;
	struct sorted_device			 sorted[BTMGR_MAX_DEVICES];
	int					 device_index;

	gtk_container_foreach(GTK_CONTAINER(menu->gtk_menu), destroy_child,
	    NULL);
	adapter = daemon_link_adapter(menu->link);

	if (adapter == NULL || !adapter->adapter_present) {
		append_text(menu->gtk_menu, adapter == NULL ?
		    "BluetoothMgr is not running" : "No Bluetooth adapter");
		gtk_widget_show_all(menu->gtk_menu);
		return;
	}

	append_power(menu, adapter);

	/* Listed while off too, so the power switch keeps the menu's height. */
	gtk_menu_shell_append(GTK_MENU_SHELL(menu->gtk_menu),
	    gtk_separator_menu_item_new());
	append_text(menu->gtk_menu, adapter->device_count == 0 ?
	    "No paired devices" : "Devices");

	for (device_index = 0; device_index < adapter->device_count;
	    device_index++) {
		sorted[device_index].device = &adapter->devices[device_index];
		sorted[device_index].connected = device_connected(adapter,
		    &adapter->devices[device_index].address);
	}
	g_sort_array(sorted, (size_t)adapter->device_count, sizeof(sorted[0]),
	    compare_devices, NULL);

	for (device_index = 0; device_index < adapter->device_count;
	    device_index++)
		append_device(menu, sorted[device_index].device,
		    sorted[device_index].connected, adapter->powered);

	gtk_widget_show_all(menu->gtk_menu);
}

static gboolean
on_refill(gpointer data)
{
	struct applet_menu	*menu = data;

	menu->refill_source = 0;
	if (menu->gtk_menu != NULL)
		fill(menu);

	return (G_SOURCE_REMOVE);
}

/* From idle, so no row is destroyed while its own signal runs. */
static void
schedule_refill(struct applet_menu *menu)
{

	if (menu->refill_source == 0)
		menu->refill_source = g_idle_add(on_refill, menu);
}

static void
on_menu_destroy(GtkWidget *widget, gpointer data)
{
	struct applet_menu	*menu = data;

	(void)widget;
	menu->gtk_menu = NULL;
	menu->power_error.text = NULL;
	menu->error_count = 0;
}

struct applet_menu *
applet_menu_new(struct daemon_link *link)
{
	struct applet_menu	*menu;

	menu = g_new0(struct applet_menu, 1);
	menu->link = link;

	return (menu);
}

void
applet_menu_free(struct applet_menu *menu)
{

	if (menu->refill_source != 0)
		(void)g_source_remove(menu->refill_source);
	if (menu->gtk_menu != NULL)
		(void)g_signal_handlers_disconnect_by_data(menu->gtk_menu,
		    menu);
	g_free(menu);
}

GtkWidget *
applet_menu_build(struct applet_menu *menu)
{

	if (menu->gtk_menu != NULL)
		(void)g_signal_handlers_disconnect_by_data(menu->gtk_menu,
		    menu);

	menu->gtk_menu = gtk_menu_new();
	g_signal_connect(menu->gtk_menu, "destroy",
	    G_CALLBACK(on_menu_destroy), menu);
	fill(menu);

	return (menu->gtk_menu);
}

void
applet_menu_refresh(struct applet_menu *menu)
{

	/*
	 * No state means the connection was closed, and btmgr_ipc_close()
	 * calls no callback, so the replies still out will never come.
	 */
	if (daemon_link_adapter(menu->link) == NULL) {
		memset(menu->requests, 0, sizeof(menu->requests));
		menu->power_pending = 0;
		menu->pending_count = 0;
	}

	schedule_refill(menu);
}
