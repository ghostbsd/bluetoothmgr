/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * bluetoothmgr-status-icon - the BluetoothMgr icon in the notification area,
 * like mate-volume-control-status-icon. PLAN.md M6.
 */

/* GtkStatusIcon is deprecated, as in mate-volume-control-status-icon. */
#define	GDK_DISABLE_DEPRECATION_WARNINGS

#include <gtk/gtk.h>

#include "applet_icon.h"
#include "applet_menu.h"
#include "daemon_link.h"

#define	APPLICATION_ID	"org.ghostbsd.BluetoothMgr.StatusIcon"

struct status_ui {
	GtkStatusIcon		*icon;
	struct daemon_link	*link;
	struct applet_menu	*menu;
	GtkWidget		*popup;		/* the open menu, or NULL */
	enum applet_state	 state;
};

static void		 show_state(struct status_ui *ui);
static void		 open_menu(struct status_ui *ui, guint button,
			    guint32 time);
static void		 on_activate(GtkStatusIcon *icon, gpointer data);
static void		 on_popup_menu(GtkStatusIcon *icon, guint button,
			    guint activate_time, gpointer data);
static void		 on_state_changed(enum applet_state state,
			    const char *detail, void *data);
static gboolean		 on_size_changed(GtkStatusIcon *icon, gint size,
			    gpointer data);
static void		 on_theme_changed(GtkIconTheme *theme, gpointer data);

/* GtkStatusIcon takes only a pixbuf, so no HiDPI scale here. */
static void
show_state(struct status_ui *ui)
{
	GdkPixbuf	*pixbuf;
	gint		 size;

	size = gtk_status_icon_get_size(ui->icon);

	pixbuf = NULL;
	if (size > 0)
		pixbuf = applet_icon_pixbuf(ui->state, size);

	if (pixbuf == NULL) {
		gtk_status_icon_set_from_icon_name(ui->icon,
		    applet_state_icon(ui->state));
		return;
	}

	gtk_status_icon_set_from_pixbuf(ui->icon, pixbuf);
	g_object_unref(pixbuf);
}

/*
 * At the icon's rectangle, as the applet does at its widget: unlike
 * gtk_menu_popup(), an open menu then keeps its width when a row changes.
 */
static void
open_menu(struct status_ui *ui, guint button, guint32 time)
{
	GdkScreen	*screen;
	GdkRectangle	 area;
	GdkEvent	*event;

	if (ui->popup != NULL)
		gtk_widget_destroy(ui->popup);
	ui->popup = applet_menu_build(ui->menu);

	if (!gtk_status_icon_get_geometry(ui->icon, &screen, &area, NULL)) {
		gtk_menu_popup(GTK_MENU(ui->popup), NULL, NULL,
		    gtk_status_icon_position_menu, ui->icon, button, time);
		return;
	}

	/* Below the icon; GTK flips it above when the panel is at the bottom. */
	event = gtk_get_current_event();
	gtk_menu_popup_at_rect(GTK_MENU(ui->popup),
	    gdk_screen_get_root_window(screen), &area, GDK_GRAVITY_SOUTH_WEST,
	    GDK_GRAVITY_NORTH_WEST, event);
	if (event != NULL)
		gdk_event_free(event);
}

static void
on_activate(GtkStatusIcon *icon, gpointer data)
{

	(void)icon;
	open_menu(data, 0, gtk_get_current_event_time());
}

static void
on_popup_menu(GtkStatusIcon *icon, guint button, guint activate_time,
    gpointer data)
{

	(void)icon;
	open_menu(data, button, activate_time);
}

/* Hidden while there is no adapter, or no daemon to ask. */
static void
on_state_changed(enum applet_state state, const char *detail, void *data)
{
	struct status_ui	*ui = data;

	ui->state = state;
	show_state(ui);
	gtk_status_icon_set_tooltip_text(ui->icon, detail);
	gtk_status_icon_set_visible(ui->icon, state != APPLET_ABSENT);
	if (ui->menu != NULL)
		applet_menu_refresh(ui->menu);
}

static gboolean
on_size_changed(GtkStatusIcon *icon, gint size, gpointer data)
{

	(void)icon;
	(void)size;
	show_state(data);

	return (TRUE);
}

static void
on_theme_changed(GtkIconTheme *theme, gpointer data)
{

	(void)theme;
	show_state(data);
}

int
main(int argc, char *argv[])
{
	struct status_ui	 ui;
	GApplication		*application;
	GError			*error;
	gulong			 theme_handler;

	gtk_init(&argc, &argv);

	/* One icon only, as mate-volume-control-status-icon does. */
	application = g_application_new(APPLICATION_ID,
	    G_APPLICATION_DEFAULT_FLAGS);
	error = NULL;
	if (!g_application_register(application, NULL, &error)) {
		g_printerr("bluetoothmgr-status-icon: %s\n", error->message);
		g_error_free(error);
		g_object_unref(application);
		return (1);
	}
	if (g_application_get_is_remote(application)) {
		g_printerr("bluetoothmgr-status-icon: already running\n");
		g_object_unref(application);
		return (0);
	}

	ui.state = APPLET_ABSENT;
	ui.popup = NULL;
	ui.menu = NULL;
	ui.icon = gtk_status_icon_new();
	gtk_status_icon_set_title(ui.icon, "Bluetooth");
	g_signal_connect(ui.icon, "size-changed", G_CALLBACK(on_size_changed),
	    &ui);
	g_signal_connect(ui.icon, "activate", G_CALLBACK(on_activate), &ui);
	g_signal_connect(ui.icon, "popup-menu", G_CALLBACK(on_popup_menu),
	    &ui);
	theme_handler = g_signal_connect(gtk_icon_theme_get_default(),
	    "changed", G_CALLBACK(on_theme_changed), &ui);

	ui.link = daemon_link_new(on_state_changed, &ui);
	ui.menu = applet_menu_new(ui.link);

	gtk_main();

	g_signal_handler_disconnect(gtk_icon_theme_get_default(),
	    theme_handler);
	if (ui.popup != NULL)
		gtk_widget_destroy(ui.popup);
	daemon_link_free(ui.link);
	applet_menu_free(ui.menu);
	g_object_unref(ui.icon);
	g_object_unref(application);

	return (0);
}
