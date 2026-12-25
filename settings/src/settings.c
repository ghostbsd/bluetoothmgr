/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * bluetoothmgr-settings - the BluetoothMgr settings window. PLAN.md M7.
 */

#include <stdlib.h>

#include <gtk/gtk.h>

#include "daemon_link.h"
#include "device_text.h"

#define	APPLICATION_ID	"org.ghostbsd.BluetoothMgr.Settings"

#define	WINDOW_WIDTH	480
#define	WINDOW_HEIGHT	520
#define	BORDER		12
#define	ROW_SPACING	8
#define	ROW_PADDING	6

#define	FOUND_MAX	32
#define	FOUND_MISSES	3	/* whole scans without an answer before a found device goes */
#define	SCAN_WHOLE_MS	8000	/* the daemon's scan is 10 s; a shorter one was stopped */
#define	PAIR_BUSY_MS	1000	/* between two tries of a pair refused with busy */
#define	PAIR_BUSY_TRIES	10	/* about two page timeouts, then the row says busy */
#define	SCAN_RETRY_MS	2000
#define	SCAN_PAUSE_MS	2000	/* the controller hears a device's call only between scans */

#define	TEXT_LOOKING	"Looking for devices…"
#define	TEXT_OFF	"Bluetooth is off"
#define	TEXT_RECONNECT	"Paired devices may not reconnect on their own while searching."

struct settings_ui;

/* A connect or disconnect that is out. */
struct device_action {
	bdaddr_t	address;
	int		connecting;	/* otherwise disconnecting */
};

/* A failed request, shown in its row until the next flip. */
struct device_failure {
	bdaddr_t	 address;
	const char	*text;
	char		 tooltip[128];
};

/* One per request out, released by its reply. */
struct device_request {
	struct settings_ui	*ui;
	int			 in_use;
	bdaddr_t		 address;
};

/* The device a row's switch or button acts on, freed with the widget. */
struct row_device {
	struct settings_ui	*ui;
	bdaddr_t		 address;
	char			 label[BTMGR_NAME_SIZE];
};

enum pair_stage {
	PAIR_NONE,
	PAIR_STOPPING_SCAN,	/* the daemon refuses pair while a scan runs */
	PAIR_SENT,
	PAIR_ASKING		/* the guessed PIN failed; the dialog comes next */
};

struct pair_request {
	enum pair_stage	 stage;
	int		 stop_sent;
	int		 stop_pending;	/* the stop has no reply yet */
	int		 busy_tries;	/* pairs the daemon refused with busy */
	guint		 retry_source;	/* the wait before the next one, 0 when none */
	int		 asked;		/* the PIN is the user's, so no dialog follows */
	int		 typed;		/* the PIN is typed on the device, so the row shows it */
	bdaddr_t	 address;
	char		 name[BTMGR_NAME_SIZE];
	char		 label[BTMGR_NAME_SIZE];
	char		 pin[BTMGR_PIN_MAX + 1];
};

struct settings_ui {
	GtkWidget		*window;	/* NULL until the first activate */
	GtkWidget		*lists;		/* hidden when there is no adapter */
	GtkWidget		*message;	/* shown instead of the lists */
	GtkWidget		*paired_list;
	GtkWidget		*found_list;
	GtkWidget		*found_placeholder;
	GtkWidget		*spinner;
	GtkWidget		*scan_error;
	GtkWidget		*reconnect_note;
	struct daemon_link	*link;
	char			 link_detail[128];	/* why there is no state */
	guint			 scan_retry;	/* retry or pause timer, 0 when none */
	int			 scan_asked;	/* a scan start is out */
	int			 held_for_scan;	/* the window is gone; the program waits for that start's reply */
	int			 was_scanning;
	guint			 refill_source;	/* idle refill, 0 when none */
	gint64			 scan_started;	/* monotonic, when the state last showed a scan begin */
	int			 found_count;
	int			 found_missed[FOUND_MAX];	/* whole scans since the device last answered */
	struct proto_device	 found[FOUND_MAX];
	int			 shown_count;
	bdaddr_t		 shown[FOUND_MAX];	/* the found list's rows, in order */
	struct pair_request	 pair;
	int			 action_count;
	struct device_action	 actions[BTMGR_MAX_PENDING_REQUESTS];
	int			 failure_count;
	struct device_failure	 failures[BTMGR_MAX_DEVICES];
	struct device_request	 requests[BTMGR_MAX_PENDING_REQUESTS];
};

struct sorted_device {
	const struct proto_device	*device;
	int				 connected;
};

static gint		 compare_labels(gconstpointer first,
			    gconstpointer second, gpointer data);
static int		 is_paired(const struct proto_adapter_state *adapter,
			    const bdaddr_t *address);
static GtkWidget	*device_row(const struct proto_device *device,
			    const char *status_text, const char *code);
static struct device_action *find_action(struct settings_ui *ui, const bdaddr_t *address);
static void		 forget_action(struct settings_ui *ui, const bdaddr_t *address);
static struct device_failure *find_failure(struct settings_ui *ui, const bdaddr_t *address);
static void		 forget_failure(struct settings_ui *ui, const bdaddr_t *address);
static void		 set_failure(struct settings_ui *ui, const bdaddr_t *address, const char *code,
			    const char *detail);
static int		 send_device_request(struct settings_ui *ui, struct proto_cmd *cmd);
static void		 on_device_reply(const struct proto_msg *reply, void *data);
static void		 flip_device(struct settings_ui *ui, const bdaddr_t *address, int wanted);
static gboolean		 on_state_set(GtkSwitch *toggle, gboolean wanted, gpointer data);
static void		 on_remove_clicked(GtkButton *button, gpointer data);
static struct row_device *new_row_device(struct settings_ui *ui, const struct proto_device *device);
static void		 pair_failed(struct settings_ui *ui, const char *code, const char *detail);
static void		 on_pair_reply(const struct proto_msg *reply, void *data);
static gboolean		 on_pair_retry(gpointer data);
static void		 on_pair_stop_reply(const struct proto_msg *reply, void *data);
static void		 continue_pair(struct settings_ui *ui);
static int		 ask_pin(struct settings_ui *ui, const char *label, char *pin, size_t pin_size);
static void		 start_pair(struct settings_ui *ui);
static gboolean		 on_ask_pin(gpointer data);
static void		 guess_pin(struct pair_request *pair, const char *type);
static void		 on_found_activated(GtkListBox *list, GtkListBoxRow *row, gpointer data);
static void		 free_closure_data(gpointer data, GClosure *closure);
static GtkWidget	*paired_row(struct settings_ui *ui, const struct proto_device *device, int connected,
			    int powered);
static gboolean		 on_refill(gpointer data);
static void		 schedule_refill(struct settings_ui *ui);
static void		 destroy_child(GtkWidget *child, gpointer data);
static GtkWidget	*placeholder(const char *text);
static void		 fill_paired(struct settings_ui *ui,
			    const struct proto_adapter_state *adapter);
static void		 fill_found(struct settings_ui *ui,
			    const struct proto_adapter_state *adapter);
static void		 fill(struct settings_ui *ui);
static void		 show_scan_error(struct settings_ui *ui,
			    const char *detail);
static void		 start_scan(struct settings_ui *ui);
static void		 on_scan_reply(const struct proto_msg *reply,
			    void *data);
static gboolean		 on_scan_retry(gpointer data);
static void		 forget_found(struct settings_ui *ui, int found_index);
static void		 forget_missing(struct settings_ui *ui);
static void		 remember_found(struct settings_ui *ui,
			    const struct proto_found_device *found);
static void		 on_event(const struct proto_msg *event, void *data);
static void		 on_state_changed(enum applet_state state,
			    const char *detail, void *data);
static void		 on_window_destroy(GtkWidget *window, gpointer data);
static void		 send_scan_stop(struct settings_ui *ui);
static GtkWidget	*heading(const char *text);
static GtkWidget	*framed(GtkWidget *list);
static void		 build_window(struct settings_ui *ui,
			    GtkApplication *application);
static void		 on_activate(GtkApplication *application,
			    gpointer data);

static gint
compare_labels(gconstpointer first, gconstpointer second, gpointer data)
{
	const struct sorted_device	*first_device = first;
	const struct sorted_device	*second_device = second;
	char				 first_label[BTMGR_NAME_SIZE];
	char				 second_label[BTMGR_NAME_SIZE];

	(void)data;
	device_label(first_device->device, first_label, sizeof(first_label));
	device_label(second_device->device, second_label,
	    sizeof(second_label));

	return (g_utf8_collate(first_label, second_label));
}

static int
is_paired(const struct proto_adapter_state *adapter, const bdaddr_t *address)
{
	int	 device_index;

	for (device_index = 0; device_index < adapter->device_count;
	    device_index++)
		if (memcmp(&adapter->devices[device_index].address, address,
		    sizeof(*address)) == 0)
			return (1);

	return (0);
}

/* status_text NULL gives a one-line row. code is a PIN to read at a glance, or NULL. */
static GtkWidget *
device_row(const struct proto_device *device, const char *status_text, const char *code)
{
	GtkWidget	*row;
	GtkWidget	*lines;
	GtkWidget	*name;
	GtkWidget	*status;
	GtkWidget	*digits;
	size_t		 half;
	char		 grouped[BTMGR_PIN_MAX + 2];
	char		*markup;
	char		 label[BTMGR_NAME_SIZE];

	device_label(device, label, sizeof(label));

	name = gtk_label_new(label);
	gtk_label_set_xalign(GTK_LABEL(name), 0);
	gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);

	lines = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_valign(lines, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(lines), name, FALSE, FALSE, 0);
	if (status_text != NULL) {
		markup = g_markup_printf_escaped("<small>%s</small>",
		    status_text);
		status = gtk_label_new(NULL);
		gtk_label_set_markup(GTK_LABEL(status), markup);
		g_free(markup);
		gtk_label_set_xalign(GTK_LABEL(status), 0);
		gtk_style_context_add_class(
		    gtk_widget_get_style_context(status), "dim-label");
		gtk_box_pack_start(GTK_BOX(lines), status, FALSE, FALSE, 0);
	}
	/* Large and in two halves: the device waits only 30 s for it. */
	if (code != NULL) {
		/* Grouped first: g_markup_printf_escaped takes no "%.*s". */
		half = strlen(code) / 2;
		(void)g_snprintf(grouped, sizeof(grouped), "%.*s %s", (int)half, code, code + half);
		markup = g_markup_printf_escaped("<span size=\"xx-large\" weight=\"bold\" "
		    "font_features=\"tnum\">%s</span>", grouped);
		digits = gtk_label_new(NULL);
		gtk_label_set_markup(GTK_LABEL(digits), markup);
		g_free(markup);
		gtk_label_set_xalign(GTK_LABEL(digits), 0);
		gtk_box_pack_start(GTK_BOX(lines), digits, FALSE, FALSE, 0);
	}

	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, ROW_SPACING);
	g_object_set(row, "margin", ROW_PADDING, NULL);
	gtk_box_pack_start(GTK_BOX(row),
	    gtk_image_new_from_icon_name(device_icon(device),
	    GTK_ICON_SIZE_LARGE_TOOLBAR), FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(row), lines, TRUE, TRUE, 0);

	return (row);
}

static struct device_action *
find_action(struct settings_ui *ui, const bdaddr_t *address)
{
	int	 action_index;

	for (action_index = 0; action_index < ui->action_count; action_index++)
		if (memcmp(&ui->actions[action_index].address, address, sizeof(*address)) == 0)
			return (&ui->actions[action_index]);

	return (NULL);
}

static void
forget_action(struct settings_ui *ui, const bdaddr_t *address)
{
	struct device_action	*action;

	action = find_action(ui, address);
	if (action == NULL)
		return;
	ui->action_count--;
	*action = ui->actions[ui->action_count];
}

static struct device_failure *
find_failure(struct settings_ui *ui, const bdaddr_t *address)
{
	int	 failure_index;

	for (failure_index = 0; failure_index < ui->failure_count; failure_index++)
		if (memcmp(&ui->failures[failure_index].address, address, sizeof(*address)) == 0)
			return (&ui->failures[failure_index]);

	return (NULL);
}

static void
forget_failure(struct settings_ui *ui, const bdaddr_t *address)
{
	struct device_failure	*failure;

	failure = find_failure(ui, address);
	if (failure == NULL)
		return;
	ui->failure_count--;
	*failure = ui->failures[ui->failure_count];
}

static void
set_failure(struct settings_ui *ui, const bdaddr_t *address, const char *code, const char *detail)
{
	struct device_failure	*failure;

	failure = find_failure(ui, address);
	if (failure == NULL) {
		if (ui->failure_count >= BTMGR_MAX_DEVICES)
			return;
		failure = &ui->failures[ui->failure_count++];
		failure->address = *address;
	}
	failure->text = device_error_text(code);
	(void)g_strlcpy(failure->tooltip, device_error_tooltip(code, detail), sizeof(failure->tooltip));
}

/* 0 once the request is out; otherwise the row's failure is set. */
static int
send_device_request(struct settings_ui *ui, struct proto_cmd *cmd)
{
	struct device_request	*request;
	int			 request_index;

	request = NULL;
	for (request_index = 0; request_index < BTMGR_MAX_PENDING_REQUESTS; request_index++)
		if (!ui->requests[request_index].in_use) {
			request = &ui->requests[request_index];
			break;
		}
	if (request == NULL) {
		set_failure(ui, &cmd->address, "busy", "Too many requests out");
		return (-1);
	}

	request->ui = ui;
	request->in_use = 1;
	request->address = cmd->address;
	if (daemon_link_request(ui->link, cmd, on_device_reply, request) != 0) {
		request->in_use = 0;
		set_failure(ui, &cmd->address, "io_error", "BluetoothMgr is not reachable");
		return (-1);
	}

	return (0);
}

static void
on_device_reply(const struct proto_msg *reply, void *data)
{
	struct device_request	*request = data;
	struct settings_ui	*ui = request->ui;

	forget_action(ui, &request->address);
	if (!reply->succeeded)
		set_failure(ui, &request->address, reply->error_code, reply->error_detail);
	request->in_use = 0;
	schedule_refill(ui);
}

/* Decided from the state at the flip, not when the row was built. */
static void
flip_device(struct settings_ui *ui, const bdaddr_t *address, int wanted)
{
	const struct proto_adapter_state	*adapter;
	struct proto_cmd			 cmd;

	adapter = daemon_link_adapter(ui->link);
	if (adapter == NULL || find_action(ui, address) != NULL ||
	    wanted == device_connected(adapter, address) || ui->action_count >= BTMGR_MAX_PENDING_REQUESTS)
		return;

	memset(&cmd, 0, sizeof(cmd));
	(void)g_strlcpy(cmd.name, wanted ? "connect" : "disconnect", sizeof(cmd.name));
	cmd.has_address = 1;
	cmd.address = *address;

	forget_failure(ui, address);
	if (send_device_request(ui, &cmd) != 0)
		return;
	ui->actions[ui->action_count].address = *address;
	ui->actions[ui->action_count].connecting = wanted;
	ui->action_count++;
}

/*
 * TRUE keeps the trough at the real state while the knob shows the wanted one.
 * The refill then draws the switch from the state, so a refused flip goes back.
 */
static gboolean
on_state_set(GtkSwitch *toggle, gboolean wanted, gpointer data)
{
	struct row_device	*target = data;

	(void)toggle;
	flip_device(target->ui, &target->address, wanted);
	schedule_refill(target->ui);

	return (TRUE);
}

static void
on_remove_clicked(GtkButton *button, gpointer data)
{
	struct row_device	*target = data;
	struct settings_ui	*ui = target->ui;
	struct proto_cmd	 cmd;
	GtkWidget		*dialog;
	bdaddr_t		 address;
	int			 answer;

	(void)button;
	/* Copied, as the list can be redrawn while the dialog is open. */
	address = target->address;
	dialog = gtk_message_dialog_new(GTK_WINDOW(ui->window), GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
	    GTK_BUTTONS_NONE, "Remove %s?", target->label);
	gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog),
	    "You will need to pair it again to use it.");
	gtk_dialog_add_buttons(GTK_DIALOG(dialog), "_Cancel", GTK_RESPONSE_CANCEL, "_Remove", GTK_RESPONSE_ACCEPT,
	    NULL);
	answer = gtk_dialog_run(GTK_DIALOG(dialog));
	gtk_widget_destroy(dialog);
	if (answer != GTK_RESPONSE_ACCEPT || ui->window == NULL)
		return;

	memset(&cmd, 0, sizeof(cmd));
	(void)g_strlcpy(cmd.name, "remove", sizeof(cmd.name));
	cmd.has_address = 1;
	cmd.address = address;
	forget_failure(ui, &address);
	(void)send_device_request(ui, &cmd);
	schedule_refill(ui);
}

static struct row_device *
new_row_device(struct settings_ui *ui, const struct proto_device *device)
{
	struct row_device	*target;

	target = g_new0(struct row_device, 1);
	target->ui = ui;
	target->address = device->address;
	device_label(device, target->label, sizeof(target->label));

	return (target);
}

static void
free_closure_data(gpointer data, GClosure *closure)
{

	(void)closure;
	g_free(data);
}

/* Greyed while Bluetooth is off. A keyboard or mouse gets no switch to connect it (E1.3). */
static GtkWidget *
paired_row(struct settings_ui *ui, const struct proto_device *device, int connected, int powered)
{
	const struct device_action	*action;
	const struct device_failure	*failure;
	GtkWidget			*row;
	GtkWidget			*toggle;
	GtkWidget			*remove;
	const char			*status_text;
	int				 active;

	action = find_action(ui, &device->address);
	failure = find_failure(ui, &device->address);
	active = action != NULL ? action->connecting : connected;
	if (action != NULL)
		status_text = action->connecting ? TEXT_CONNECTING : TEXT_DISCONNECTING;
	else if (failure != NULL)
		status_text = failure->text;
	else
		status_text = connected ? TEXT_CONNECTED : TEXT_PAIRED;

	row = device_row(device, status_text, NULL);
	if (action == NULL && failure != NULL)
		gtk_widget_set_tooltip_text(row, failure->tooltip);

	/* Packed from the right: the button, then the switch to its left. */
	remove = gtk_button_new_from_icon_name("user-trash-symbolic", GTK_ICON_SIZE_BUTTON);
	gtk_button_set_relief(GTK_BUTTON(remove), GTK_RELIEF_NONE);
	gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
	if (connected || action != NULL) {
		gtk_widget_set_sensitive(remove, FALSE);
		gtk_widget_set_tooltip_text(remove, "Disconnect it first");
	} else
		gtk_widget_set_tooltip_text(remove, "Remove");
	g_signal_connect_data(remove, "clicked", G_CALLBACK(on_remove_clicked), new_row_device(ui, device),
	    free_closure_data, 0);
	gtk_box_pack_end(GTK_BOX(row), remove, FALSE, FALSE, 0);

	if (active || device_can_connect(device)) {
		toggle = gtk_switch_new();
		/* gtk_switch_set_state() moves the knob too, so it goes first. */
		gtk_switch_set_state(GTK_SWITCH(toggle), connected);
		gtk_switch_set_active(GTK_SWITCH(toggle), active);
		gtk_widget_set_valign(toggle, GTK_ALIGN_CENTER);

		g_signal_connect_data(toggle, "state-set", G_CALLBACK(on_state_set), new_row_device(ui, device),
		    free_closure_data, 0);
		gtk_box_pack_end(GTK_BOX(row), toggle, FALSE, FALSE, 0);
	}

	gtk_widget_set_sensitive(row, powered);
	return (row);
}

static gboolean
on_refill(gpointer data)
{
	struct settings_ui	*ui = data;

	ui->refill_source = 0;
	if (ui->window != NULL)
		fill(ui);

	return (G_SOURCE_REMOVE);
}

/* Later, so a switch is not destroyed inside its own handler. */
static void
schedule_refill(struct settings_ui *ui)
{

	if (ui->refill_source == 0)
		ui->refill_source = g_idle_add(on_refill, ui);
}

static void
pair_failed(struct settings_ui *ui, const char *code, const char *detail)
{

	set_failure(ui, &ui->pair.address, code, detail);
	ui->pair.stage = PAIR_NONE;
	schedule_refill(ui);
	start_scan(ui);
}

static void
on_pair_reply(const struct proto_msg *reply, void *data)
{
	struct settings_ui	*ui = data;
	struct device_failure	*failure;

	/* The code shown was typed wrong on the device. No dialog: the next click shows a new one. */
	if (!reply->succeeded && ui->pair.typed && strcmp(reply->error_code, "pin_required") == 0) {
		pair_failed(ui, reply->error_code, reply->error_detail);
		failure = find_failure(ui, &ui->pair.address);
		if (failure != NULL) {
			failure->text = "Wrong code";
			(void)g_strlcpy(failure->tooltip, "Click the device to try again with a new code.",
			    sizeof(failure->tooltip));
		}
		return;
	}
	/*
	 * B4.13: a connect is out, this window's, another client's or the daemon's own. It ends within a page
	 * timeout, so the pair waits for it instead of failing.
	 */
	if (!reply->succeeded && strcmp(reply->error_code, "busy") == 0 && ui->pair.busy_tries < PAIR_BUSY_TRIES) {
		ui->pair.busy_tries++;
		ui->pair.stage = PAIR_STOPPING_SCAN;
		ui->pair.stop_sent = 0;
		ui->pair.retry_source = g_timeout_add(PAIR_BUSY_MS, on_pair_retry, ui);
		return;
	}
	/* The guessed PIN was refused, or none was sent and the device wants one. */
	if (!reply->succeeded && !ui->pair.asked && strcmp(reply->error_code, "pin_required") == 0) {
		set_failure(ui, &ui->pair.address, reply->error_code, reply->error_detail);
		ui->pair.stage = PAIR_ASKING;
		(void)g_idle_add(on_ask_pin, ui);
		return;
	}
	if (!reply->succeeded) {
		pair_failed(ui, reply->error_code, reply->error_detail);
		return;
	}
	ui->pair.stage = PAIR_NONE;
	schedule_refill(ui);
	start_scan(ui);
}

static gboolean
on_pair_retry(gpointer data)
{
	struct settings_ui	*ui = data;

	ui->pair.retry_source = 0;
	continue_pair(ui);

	return (G_SOURCE_REMOVE);
}

static void
on_pair_stop_reply(const struct proto_msg *reply, void *data)
{
	struct settings_ui	*ui = data;

	ui->pair.stop_pending = 0;
	if (ui->pair.stage != PAIR_STOPPING_SCAN)
		return;
	if (!reply->succeeded) {
		pair_failed(ui, reply->error_code, reply->error_detail);
		return;
	}
	/* The state may have shown the scan ended before this came, and nothing else calls again. */
	continue_pair(ui);
}

/* Runs on each state change until no scan runs, then sends the pair. */
static void
continue_pair(struct settings_ui *ui)
{
	const struct proto_adapter_state	*adapter;
	struct proto_cmd			 cmd;

	/* B4.9: the daemon refuses a pair until the stop has its answer, whatever the state shows. */
	if (ui->pair.stage != PAIR_STOPPING_SCAN || ui->scan_asked || ui->pair.stop_pending ||
	    ui->pair.retry_source != 0)
		return;
	adapter = daemon_link_adapter(ui->link);
	if (adapter == NULL)
		return;

	memset(&cmd, 0, sizeof(cmd));
	if (adapter->scanning) {
		if (ui->pair.stop_sent)
			return;
		(void)g_strlcpy(cmd.name, "scan", sizeof(cmd.name));
		cmd.has_action = 1;
		cmd.action = PROTO_ACTION_STOP;
		if (daemon_link_request(ui->link, &cmd, on_pair_stop_reply, ui) != 0) {
			pair_failed(ui, "io_error", "BluetoothMgr is not reachable");
			return;
		}
		ui->pair.stop_sent = 1;
		ui->pair.stop_pending = 1;
		return;
	}

	(void)g_strlcpy(cmd.name, "pair", sizeof(cmd.name));
	cmd.has_address = 1;
	cmd.address = ui->pair.address;
	if (ui->pair.pin[0] != '\0') {
		cmd.has_pin = 1;
		(void)g_strlcpy(cmd.pin, ui->pair.pin, sizeof(cmd.pin));
	}
	if (ui->pair.name[0] != '\0') {
		cmd.has_device_name = 1;
		(void)g_strlcpy(cmd.device_name, ui->pair.name, sizeof(cmd.device_name));
	}
	if (daemon_link_request(ui->link, &cmd, on_pair_reply, ui) != 0) {
		pair_failed(ui, "io_error", "BluetoothMgr is not reachable");
		return;
	}
	ui->pair.stage = PAIR_SENT;
}

/* 1 when the user chose Pair. pin is empty when none was typed. */
static int
ask_pin(struct settings_ui *ui, const char *label, char *pin, size_t pin_size)
{
	GtkWidget	*dialog;
	GtkWidget	*content;
	GtkWidget	*question;
	GtkWidget	*entry;
	char		*text;
	int		 answer;

	dialog = gtk_dialog_new_with_buttons("Pair", GTK_WINDOW(ui->window), GTK_DIALOG_MODAL, "_Cancel",
	    GTK_RESPONSE_CANCEL, "_Pair", GTK_RESPONSE_ACCEPT, NULL);
	gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);

	text = g_strdup_printf("%s needs a PIN. Look in its manual.", label);
	question = gtk_label_new(text);
	g_free(text);
	gtk_label_set_xalign(GTK_LABEL(question), 0);

	entry = gtk_entry_new();
	gtk_entry_set_max_length(GTK_ENTRY(entry), BTMGR_PIN_MAX);
	gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "PIN");
	gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);

	content = gtk_dialog_get_content_area(GTK_DIALOG(dialog));
	gtk_container_set_border_width(GTK_CONTAINER(content), BORDER);
	gtk_box_set_spacing(GTK_BOX(content), ROW_SPACING);
	gtk_box_pack_start(GTK_BOX(content), question, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(content), entry, FALSE, FALSE, 0);
	gtk_widget_show_all(dialog);

	answer = gtk_dialog_run(GTK_DIALOG(dialog));
	(void)g_strlcpy(pin, gtk_entry_get_text(GTK_ENTRY(entry)), pin_size);
	gtk_widget_destroy(dialog);

	return (answer == GTK_RESPONSE_ACCEPT);
}

static void
start_pair(struct settings_ui *ui)
{

	ui->pair.stage = PAIR_STOPPING_SCAN;
	ui->pair.stop_sent = 0;
	forget_failure(ui, &ui->pair.address);
	continue_pair(ui);
	schedule_refill(ui);
}

/* Run from idle, not inside the daemon's reply. The failure stays shown if the user cancels. */
static gboolean
on_ask_pin(gpointer data)
{
	struct settings_ui	*ui = data;
	char			 pin[BTMGR_PIN_MAX + 1];

	if (ui->window == NULL || ui->pair.stage != PAIR_ASKING) {
		ui->pair.stage = PAIR_NONE;
		return (G_SOURCE_REMOVE);
	}
	/* A lost daemon fails the pair with io_error too; by now daemon_link has dropped the state. */
	if (daemon_link_adapter(ui->link) == NULL) {
		ui->pair.stage = PAIR_NONE;
		schedule_refill(ui);
		return (G_SOURCE_REMOVE);
	}
	if (!ask_pin(ui, ui->pair.label, pin, sizeof(pin)) || pin[0] == '\0' || ui->window == NULL) {
		ui->pair.stage = PAIR_NONE;
		schedule_refill(ui);
		start_scan(ui);
		return (G_SOURCE_REMOVE);
	}

	(void)g_strlcpy(ui->pair.pin, pin, sizeof(ui->pair.pin));
	ui->pair.asked = 1;
	ui->pair.typed = 0;
	start_pair(ui);

	return (G_SOURCE_REMOVE);
}

/*
 * As BlueZ autopair does: a keyboard gets a random PIN typed on it, the rest 0000. A phone or a computer asks
 * its user for the PIN, so it gets one to show too.
 */
static void
guess_pin(struct pair_request *pair, const char *type)
{

	pair->typed = strcmp(type, "keyboard") == 0 || strcmp(type, "phone") == 0 || strcmp(type, "computer") == 0;
	if (pair->typed)
		(void)g_snprintf(pair->pin, sizeof(pair->pin), "%06u", (unsigned int)arc4random_uniform(1000000));
	else
		(void)g_strlcpy(pair->pin, "0000", sizeof(pair->pin));
}

static void
on_found_activated(GtkListBox *list, GtkListBoxRow *row, gpointer data)
{
	struct settings_ui	*ui = data;
	struct proto_device	 device;
	int			 row_index, found_index;

	(void)list;
	row_index = gtk_list_box_row_get_index(row);
	if (ui->pair.stage != PAIR_NONE || row_index < 0 || row_index >= ui->shown_count)
		return;

	/* A copy, as the list can change while the dialog is open. */
	for (found_index = 0; found_index < ui->found_count; found_index++)
		if (memcmp(&ui->found[found_index].address, &ui->shown[row_index],
		    sizeof(ui->shown[row_index])) == 0)
			break;
	if (found_index == ui->found_count)
		return;
	device = ui->found[found_index];

	memset(&ui->pair, 0, sizeof(ui->pair));
	ui->pair.address = device.address;
	(void)g_strlcpy(ui->pair.name, device.name, sizeof(ui->pair.name));
	device_label(&device, ui->pair.label, sizeof(ui->pair.label));
	guess_pin(&ui->pair, device.type);
	start_pair(ui);
}

static void
destroy_child(GtkWidget *child, gpointer data)
{

	(void)data;
	gtk_widget_destroy(child);
}

/* What an empty list shows. */
static GtkWidget *
placeholder(const char *text)
{
	GtkWidget	*label;

	label = gtk_label_new(text);
	g_object_set(label, "margin", ROW_PADDING * 2, NULL);
	gtk_style_context_add_class(gtk_widget_get_style_context(label),
	    "dim-label");
	gtk_widget_show(label);

	return (label);
}

static void
fill_paired(struct settings_ui *ui, const struct proto_adapter_state *adapter)
{
	struct sorted_device	 sorted[BTMGR_MAX_DEVICES];
	int			 device_index;

	gtk_container_foreach(GTK_CONTAINER(ui->paired_list), destroy_child,
	    NULL);

	for (device_index = 0; device_index < adapter->device_count;
	    device_index++) {
		sorted[device_index].device = &adapter->devices[device_index];
		sorted[device_index].connected = device_connected(adapter,
		    &adapter->devices[device_index].address);
	}
	g_sort_array(sorted, (size_t)adapter->device_count, sizeof(sorted[0]),
	    compare_labels, NULL);

	for (device_index = 0; device_index < adapter->device_count;
	    device_index++)
		gtk_container_add(GTK_CONTAINER(ui->paired_list),
		    paired_row(ui, sorted[device_index].device, sorted[device_index].connected,
		    adapter->powered));

	gtk_widget_show_all(ui->paired_list);
}

/* A device paired since it was found moves to My Devices. */
static void
fill_found(struct settings_ui *ui, const struct proto_adapter_state *adapter)
{
	struct sorted_device		 sorted[FOUND_MAX];
	const struct device_failure	*failure;
	const bdaddr_t			*address;
	const char			*status_text;
	const char			*code;
	GtkWidget			*row;
	int				 found_index, sorted_count;

	gtk_container_foreach(GTK_CONTAINER(ui->found_list), destroy_child,
	    NULL);

	if (!adapter->powered) {
		ui->found_count = 0;
		ui->shown_count = 0;
		gtk_label_set_text(GTK_LABEL(ui->found_placeholder), TEXT_OFF);
		gtk_spinner_stop(GTK_SPINNER(ui->spinner));
		gtk_widget_hide(ui->scan_error);
		gtk_widget_hide(ui->reconnect_note);
		return;
	}
	gtk_widget_show(ui->reconnect_note);
	gtk_label_set_text(GTK_LABEL(ui->found_placeholder), TEXT_LOOKING);
	if (adapter->scanning)
		gtk_spinner_start(GTK_SPINNER(ui->spinner));
	else
		gtk_spinner_stop(GTK_SPINNER(ui->spinner));

	sorted_count = 0;
	for (found_index = 0; found_index < ui->found_count; found_index++) {
		if (is_paired(adapter, &ui->found[found_index].address))
			continue;
		sorted[sorted_count].device = &ui->found[found_index];
		sorted[sorted_count].connected = 0;
		sorted_count++;
	}
	g_sort_array(sorted, (size_t)sorted_count, sizeof(sorted[0]),
	    compare_labels, NULL);

	ui->shown_count = sorted_count;
	for (found_index = 0; found_index < sorted_count; found_index++) {
		address = &sorted[found_index].device->address;
		ui->shown[found_index] = *address;
		failure = find_failure(ui, address);
		code = NULL;
		if (ui->pair.stage != PAIR_NONE && memcmp(&ui->pair.address, address, sizeof(*address)) == 0) {
			status_text = "Pairing…";
			if (ui->pair.typed) {
				status_text = strcmp(sorted[found_index].device->type, "keyboard") == 0 ?
				    "Type this code on the keyboard, then press Enter" :
				    "Enter this code on the device when it asks";
				code = ui->pair.pin;
			}
		} else if (failure != NULL)
			status_text = failure->text;
		else
			status_text = NULL;

		row = device_row(sorted[found_index].device, status_text, code);
		if (status_text != NULL && failure != NULL)
			gtk_widget_set_tooltip_text(row, failure->tooltip);
		gtk_container_add(GTK_CONTAINER(ui->found_list), row);
	}

	gtk_widget_show_all(ui->found_list);
}

static void
fill(struct settings_ui *ui)
{
	const struct proto_adapter_state	*adapter;
	const char				*problem;

	adapter = daemon_link_adapter(ui->link);
	problem = NULL;
	if (adapter == NULL)
		problem = ui->link_detail[0] != '\0' ? ui->link_detail :
		    "BluetoothMgr is not running";
	else if (!adapter->adapter_present)
		problem = "No Bluetooth adapter";

	if (problem != NULL) {
		ui->found_count = 0;
		gtk_label_set_text(GTK_LABEL(ui->message), problem);
		gtk_widget_show(ui->message);
		gtk_widget_hide(ui->lists);
		return;
	}

	fill_paired(ui, adapter);
	fill_found(ui, adapter);
	gtk_widget_hide(ui->message);
	gtk_widget_show(ui->lists);
}

static void
show_scan_error(struct settings_ui *ui, const char *detail)
{

	gtk_widget_set_tooltip_text(ui->scan_error, detail);
	gtk_widget_show(ui->scan_error);
}

/* While the window is open, a new scan follows each one that ends. */
static void
start_scan(struct settings_ui *ui)
{
	const struct proto_adapter_state	*adapter;
	struct proto_cmd			 cmd;

	if (ui->window == NULL || ui->scan_asked || ui->scan_retry != 0 || ui->pair.stage != PAIR_NONE)
		return;
	adapter = daemon_link_adapter(ui->link);
	if (adapter == NULL || !adapter->adapter_present || !adapter->powered ||
	    adapter->scanning)
		return;

	memset(&cmd, 0, sizeof(cmd));
	(void)g_strlcpy(cmd.name, "scan", sizeof(cmd.name));
	cmd.has_action = 1;
	cmd.action = PROTO_ACTION_START;

	if (daemon_link_request(ui->link, &cmd, on_scan_reply, ui) != 0) {
		ui->scan_retry = g_timeout_add(SCAN_RETRY_MS, on_scan_retry, ui);
		return;
	}
	ui->scan_asked = 1;
}

/* busy is the controller paging a device, so only other errors show. */
static void
on_scan_reply(const struct proto_msg *reply, void *data)
{
	struct settings_ui	*ui = data;

	ui->scan_asked = 0;
	/* The window closed while the start was out; on_window_destroy kept the program for this. */
	if (ui->held_for_scan) {
		ui->held_for_scan = 0;
		g_application_release(g_application_get_default());
	}
	if (ui->window == NULL) {
		if (reply->succeeded)
			send_scan_stop(ui);
		return;
	}

	/* On ok, the state event that follows shows the scan, and continue_pair stops it. */
	if (!reply->succeeded)
		continue_pair(ui);
	if (reply->succeeded) {
		gtk_widget_hide(ui->scan_error);
		return;
	}
	if (strcmp(reply->error_code, "busy") != 0)
		show_scan_error(ui, reply->error_detail[0] != '\0' ?
		    reply->error_detail : reply->error_code);
	if (ui->scan_retry == 0)
		ui->scan_retry = g_timeout_add(SCAN_RETRY_MS, on_scan_retry, ui);
}

static gboolean
on_scan_retry(gpointer data)
{
	struct settings_ui	*ui = data;

	ui->scan_retry = 0;
	start_scan(ui);

	return (G_SOURCE_REMOVE);
}

static void
forget_found(struct settings_ui *ui, int found_index)
{
	size_t	 after;

	after = (size_t)(ui->found_count - found_index - 1);
	memmove(&ui->found[found_index], &ui->found[found_index + 1], after * sizeof(ui->found[0]));
	memmove(&ui->found_missed[found_index], &ui->found_missed[found_index + 1],
	    after * sizeof(ui->found_missed[0]));
	ui->found_count--;
}

/*
 * A whole scan has ended: a device that answered none of the last FOUND_MISSES is gone. One scan can miss a
 * device that is there, so one is not enough. The device being paired stays, as its row shows the pairing.
 */
static void
forget_missing(struct settings_ui *ui)
{
	int	 found_index;

	for (found_index = ui->found_count - 1; found_index >= 0; found_index--) {
		if (ui->pair.stage != PAIR_NONE && memcmp(&ui->found[found_index].address, &ui->pair.address,
		    sizeof(ui->pair.address)) == 0)
			continue;
		if (++ui->found_missed[found_index] >= FOUND_MISSES)
			forget_found(ui, found_index);
	}
}

/* The same device comes again in every result; only new facts redraw. */
static void
remember_found(struct settings_ui *ui, const struct proto_found_device *found)
{
	struct proto_device	*entry;
	int			 found_index;

	entry = NULL;
	for (found_index = 0; found_index < ui->found_count; found_index++)
		if (memcmp(&ui->found[found_index].address, &found->address,
		    sizeof(found->address)) == 0) {
			entry = &ui->found[found_index];
			ui->found_missed[found_index] = 0;
		}

	if (entry == NULL) {
		/* Full: the oldest goes, and comes back if a later scan still finds it. */
		if (ui->found_count == FOUND_MAX) {
			found_index = 0;
			if (ui->pair.stage != PAIR_NONE &&
			    memcmp(&ui->found[0].address, &ui->pair.address, sizeof(ui->pair.address)) == 0)
				found_index = 1;
			forget_found(ui, found_index);
		}
		ui->found_missed[ui->found_count] = 0;
		entry = &ui->found[ui->found_count++];
		memset(entry, 0, sizeof(*entry));
		entry->address = found->address;
	} else if (found->name[0] == '\0' ||
	    strcmp(entry->name, found->name) == 0)
		return;

	if (found->name[0] != '\0')
		(void)g_strlcpy(entry->name, found->name, sizeof(entry->name));
	(void)g_strlcpy(entry->type, found->type, sizeof(entry->type));

	fill_found(ui, daemon_link_adapter(ui->link));
}

static void
on_event(const struct proto_msg *event, void *data)
{
	struct settings_ui	*ui = data;

	if (ui->window == NULL || daemon_link_adapter(ui->link) == NULL)
		return;

	if (event->has_found_device)
		remember_found(ui, &event->found_device);
	else if (strcmp(event->event_name, "scan_failed") == 0)
		show_scan_error(ui, event->error_detail);
}

/* The first call comes from daemon_link_new, before ui->link is set. */
static void
on_state_changed(enum applet_state state, const char *detail, void *data)
{
	struct settings_ui			*ui = data;
	const struct proto_adapter_state	*adapter;
	int					 scanning;

	(void)state;
	(void)g_strlcpy(ui->link_detail, detail != NULL ? detail : "",
	    sizeof(ui->link_detail));
	if (ui->link == NULL || ui->window == NULL)
		return;

	adapter = daemon_link_adapter(ui->link);
	scanning = adapter != NULL && adapter->scanning;
	if (ui->was_scanning && !scanning && ui->scan_retry == 0)
		ui->scan_retry = g_timeout_add(SCAN_PAUSE_MS, on_scan_retry, ui);
	if (!ui->was_scanning && scanning)
		ui->scan_started = g_get_monotonic_time();
	/* A scan cut short for a pair or a connect proves nothing about who is there. */
	if (ui->was_scanning && !scanning &&
	    g_get_monotonic_time() - ui->scan_started >= SCAN_WHOLE_MS * G_TIME_SPAN_MILLISECOND)
		forget_missing(ui);
	ui->was_scanning = scanning;

	if (adapter == NULL && ui->pair.stage == PAIR_STOPPING_SCAN)
		pair_failed(ui, "io_error", "BluetoothMgr is not reachable");
	continue_pair(ui);
	fill(ui);
	start_scan(ui);
}

/* The scan would otherwise run on for up to its whole length. */
static void
on_window_destroy(GtkWidget *window, gpointer data)
{
	struct settings_ui			*ui = data;
	const struct proto_adapter_state	*adapter;

	(void)window;
	ui->window = NULL;
	if (ui->scan_retry != 0) {
		g_source_remove(ui->scan_retry);
		ui->scan_retry = 0;
	}
	if (ui->refill_source != 0) {
		g_source_remove(ui->refill_source);
		ui->refill_source = 0;
	}
	if (ui->pair.retry_source != 0) {
		g_source_remove(ui->pair.retry_source);
		ui->pair.retry_source = 0;
	}
	if (ui->pair.stage == PAIR_STOPPING_SCAN)
		ui->pair.stage = PAIR_NONE;

	/* B4.8 refuses a stop while the start waits, so it goes from on_scan_reply. */
	if (ui->scan_asked) {
		if (!ui->held_for_scan) {
			ui->held_for_scan = 1;
			g_application_hold(g_application_get_default());
		}
		return;
	}
	adapter = daemon_link_adapter(ui->link);
	if (adapter != NULL && adapter->scanning)
		send_scan_stop(ui);
}

static void
send_scan_stop(struct settings_ui *ui)
{
	struct proto_cmd	 cmd;

	memset(&cmd, 0, sizeof(cmd));
	(void)g_strlcpy(cmd.name, "scan", sizeof(cmd.name));
	cmd.has_action = 1;
	cmd.action = PROTO_ACTION_STOP;
	(void)daemon_link_request(ui->link, &cmd, NULL, NULL);
}

static GtkWidget *
heading(const char *text)
{
	GtkWidget	*label;
	char		*markup;

	label = gtk_label_new(NULL);
	markup = g_markup_printf_escaped("<b>%s</b>", text);
	gtk_label_set_markup(GTK_LABEL(label), markup);
	g_free(markup);
	gtk_label_set_xalign(GTK_LABEL(label), 0);

	return (label);
}

static GtkWidget *
framed(GtkWidget *list)
{
	GtkWidget	*frame;

	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list),
	    GTK_SELECTION_NONE);
	frame = gtk_frame_new(NULL);
	gtk_container_add(GTK_CONTAINER(frame), list);

	return (frame);
}

static void
build_window(struct settings_ui *ui, GtkApplication *application)
{
	GtkWidget	*found_heading;
	GtkWidget	*scrolled;
	GtkWidget	*outer;
	char		*markup;

	ui->window = gtk_application_window_new(application);
	g_signal_connect(ui->window, "destroy", G_CALLBACK(on_window_destroy),
	    ui);
	gtk_window_set_title(GTK_WINDOW(ui->window), "Bluetooth");
	gtk_window_set_icon_name(GTK_WINDOW(ui->window), "bluetooth");
	gtk_window_set_default_size(GTK_WINDOW(ui->window), WINDOW_WIDTH,
	    WINDOW_HEIGHT);

	ui->paired_list = gtk_list_box_new();
	gtk_list_box_set_placeholder(GTK_LIST_BOX(ui->paired_list),
	    placeholder("No paired devices"));

	ui->found_list = gtk_list_box_new();
	ui->found_placeholder = placeholder(TEXT_LOOKING);
	gtk_list_box_set_placeholder(GTK_LIST_BOX(ui->found_list),
	    ui->found_placeholder);
	g_signal_connect(ui->found_list, "row-activated", G_CALLBACK(on_found_activated), ui);

	ui->spinner = gtk_spinner_new();
	found_heading = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, ROW_SPACING);
	gtk_box_pack_start(GTK_BOX(found_heading), heading("Other Devices"),
	    FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(found_heading), ui->spinner, FALSE, FALSE,
	    0);

	ui->scan_error = gtk_label_new("Could not look for devices");
	gtk_label_set_xalign(GTK_LABEL(ui->scan_error), 0);
	gtk_style_context_add_class(
	    gtk_widget_get_style_context(ui->scan_error), "dim-label");
	gtk_widget_set_no_show_all(ui->scan_error, TRUE);

	markup = g_markup_printf_escaped("<small>%s</small>", TEXT_RECONNECT);
	ui->reconnect_note = gtk_label_new(NULL);
	gtk_label_set_markup(GTK_LABEL(ui->reconnect_note), markup);
	g_free(markup);
	gtk_label_set_xalign(GTK_LABEL(ui->reconnect_note), 0);
	gtk_label_set_line_wrap(GTK_LABEL(ui->reconnect_note), TRUE);
	gtk_style_context_add_class(
	    gtk_widget_get_style_context(ui->reconnect_note), "dim-label");
	gtk_widget_set_no_show_all(ui->reconnect_note, TRUE);

	ui->lists = gtk_box_new(GTK_ORIENTATION_VERTICAL, ROW_SPACING);
	gtk_container_set_border_width(GTK_CONTAINER(ui->lists), BORDER);
	gtk_box_pack_start(GTK_BOX(ui->lists), heading("My Devices"), FALSE,
	    FALSE, 0);
	gtk_box_pack_start(GTK_BOX(ui->lists), framed(ui->paired_list), FALSE,
	    FALSE, 0);
	gtk_box_pack_start(GTK_BOX(ui->lists), found_heading, FALSE, FALSE,
	    BORDER);
	gtk_box_pack_start(GTK_BOX(ui->lists), ui->reconnect_note, FALSE, FALSE,
	    0);
	gtk_box_pack_start(GTK_BOX(ui->lists), ui->scan_error, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(ui->lists), framed(ui->found_list), FALSE,
	    FALSE, 0);

	scrolled = gtk_scrolled_window_new(NULL, NULL);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
	    GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_container_add(GTK_CONTAINER(scrolled), ui->lists);

	ui->message = gtk_label_new(NULL);
	gtk_style_context_add_class(gtk_widget_get_style_context(ui->message),
	    "dim-label");

	outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_pack_start(GTK_BOX(outer), scrolled, TRUE, TRUE, 0);
	gtk_box_pack_start(GTK_BOX(outer), ui->message, TRUE, TRUE, 0);
	gtk_container_add(GTK_CONTAINER(ui->window), outer);

	gtk_widget_show_all(ui->window);
}

/* A second start of the program ends here too, in the first one. */
static void
on_activate(GtkApplication *application, gpointer data)
{
	struct settings_ui	*ui = data;

	if (ui->window == NULL) {
		build_window(ui, application);
		/* The link is still there when the window reopens during the wait of on_window_destroy. */
		if (ui->link == NULL) {
			ui->link = daemon_link_new(on_state_changed, ui);
			daemon_link_set_event_handler(ui->link, on_event, ui);
		}
		fill(ui);
		start_scan(ui);
	}
	gtk_window_present(GTK_WINDOW(ui->window));
}

int
main(int argc, char *argv[])
{
	struct settings_ui	 ui;
	GtkApplication		*application;
	int			 status;

	memset(&ui, 0, sizeof(ui));

	application = gtk_application_new(APPLICATION_ID,
	    G_APPLICATION_DEFAULT_FLAGS);
	g_signal_connect(application, "activate", G_CALLBACK(on_activate),
	    &ui);
	status = g_application_run(G_APPLICATION(application), argc, argv);

	if (ui.link != NULL)
		daemon_link_free(ui.link);
	g_object_unref(application);

	return (status);
}
