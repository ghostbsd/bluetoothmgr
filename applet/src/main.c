/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * bluetoothmgr-applet - the MATE panel applet. PLAN.md M6.
 *
 * In process: a module the panel loads, so a crash here takes the panel with
 * it. Out of process would be safer, but the panel launches such an applet
 * through D-Bus activation, which leaves it in the session bus's session
 * rather than the desktop's, and A5.3 then refuses it.
 */

#include <mate-panel-applet.h>

#include "applet_icon.h"
#include "applet_menu.h"
#include "daemon_link.h"

/* Breathing room so the icon does not touch the panel edges. */
#define	ICON_PADDING	4

struct applet_ui {
	MatePanelApplet		*applet;
	GtkWidget		*icon;
	struct daemon_link	*link;
	struct applet_menu	*menu;
	GtkWidget		*popup;		/* the open menu, or NULL */
	enum applet_state	 state;
	gulong			 theme_handler;	/* on the default theme */
};

static void	 show_state(struct applet_ui *ui);
static gboolean	 on_button_press(GtkWidget *widget, GdkEventButton *event,
		     gpointer data);
static void	 on_state_changed(enum applet_state state, const char *detail,
		     void *data);
static void	 on_change_size(MatePanelApplet *applet, guint size,
		     gpointer data);
static void	 on_scale_changed(GObject *object, GParamSpec *spec,
		     gpointer data);
static void	 on_theme_changed(GtkIconTheme *theme, gpointer data);
static void	 on_destroy(GtkWidget *widget, gpointer data);
static gboolean	 applet_fill(MatePanelApplet *applet, const gchar *iid,
		     gpointer data);

/* A surface at the widget's scale, so the icon stays sharp on HiDPI. */
static void
show_state(struct applet_ui *ui)
{
	cairo_surface_t	*surface;
	guint		 size;

	size = mate_panel_applet_get_size(ui->applet);
	if (size > ICON_PADDING)
		size -= ICON_PADDING;

	surface = applet_icon_surface(ui->state, (gint)size,
	    gtk_widget_get_scale_factor(ui->icon));
	if (surface == NULL) {
		gtk_image_set_from_icon_name(GTK_IMAGE(ui->icon),
		    applet_state_icon(ui->state), GTK_ICON_SIZE_MENU);
		gtk_image_set_pixel_size(GTK_IMAGE(ui->icon), (gint)size);
		return;
	}

	gtk_image_set_from_surface(GTK_IMAGE(ui->icon), surface);
	cairo_surface_destroy(surface);
}

/* Left click only: the right click is the panel's own menu. */
static gboolean
on_button_press(GtkWidget *widget, GdkEventButton *event, gpointer data)
{
	struct applet_ui	*ui = data;
	GdkGravity		 widget_anchor;
	GdkGravity		 menu_anchor;

	if (event->type != GDK_BUTTON_PRESS || event->button != 1)
		return (FALSE);

	/* Open away from the panel's screen edge. */
	switch (mate_panel_applet_get_orient(ui->applet)) {
	case MATE_PANEL_APPLET_ORIENT_UP:
		widget_anchor = GDK_GRAVITY_NORTH_WEST;
		menu_anchor = GDK_GRAVITY_SOUTH_WEST;
		break;
	case MATE_PANEL_APPLET_ORIENT_LEFT:
		widget_anchor = GDK_GRAVITY_NORTH_WEST;
		menu_anchor = GDK_GRAVITY_NORTH_EAST;
		break;
	case MATE_PANEL_APPLET_ORIENT_RIGHT:
		widget_anchor = GDK_GRAVITY_NORTH_EAST;
		menu_anchor = GDK_GRAVITY_NORTH_WEST;
		break;
	case MATE_PANEL_APPLET_ORIENT_DOWN:
	default:
		widget_anchor = GDK_GRAVITY_SOUTH_WEST;
		menu_anchor = GDK_GRAVITY_NORTH_WEST;
		break;
	}

	if (ui->popup != NULL)
		gtk_widget_destroy(ui->popup);
	ui->popup = applet_menu_build(ui->menu);
	gtk_menu_popup_at_widget(GTK_MENU(ui->popup), widget, widget_anchor,
	    menu_anchor, (GdkEvent *)event);

	return (TRUE);
}

/* detail becomes the tooltip, so a refusal does not look like a dead icon. */
static void
on_state_changed(enum applet_state state, const char *detail, void *data)
{
	struct applet_ui	*ui = data;

	ui->state = state;
	show_state(ui);
	gtk_widget_set_tooltip_text(GTK_WIDGET(ui->applet), detail);
	if (ui->menu != NULL)
		applet_menu_refresh(ui->menu);
}

static void
on_change_size(MatePanelApplet *applet, guint size, gpointer data)
{

	(void)applet;
	(void)size;
	show_state(data);
}

static void
on_scale_changed(GObject *object, GParamSpec *spec, gpointer data)
{

	(void)object;
	(void)spec;
	show_state(data);
}

static void
on_theme_changed(GtkIconTheme *theme, gpointer data)
{

	(void)theme;
	show_state(data);
}

static void
on_destroy(GtkWidget *widget, gpointer data)
{
	struct applet_ui	*ui = data;

	(void)widget;

	/* The default theme outlives the applet. */
	g_signal_handler_disconnect(gtk_icon_theme_get_default(),
	    ui->theme_handler);
	if (ui->popup != NULL)
		gtk_widget_destroy(ui->popup);
	daemon_link_free(ui->link);
	applet_menu_free(ui->menu);
	g_free(ui);
}

static gboolean
applet_fill(MatePanelApplet *applet, const gchar *iid, gpointer data)
{
	struct applet_ui	*ui;

	(void)data;

	/* The panel asks one factory for every applet it provides. */
	if (g_strcmp0(iid, "BluetoothMgrApplet") != 0)
		return (FALSE);

	ui = g_new0(struct applet_ui, 1);
	ui->applet = applet;
	ui->state = APPLET_ABSENT;
	ui->icon = gtk_image_new();

	gtk_container_add(GTK_CONTAINER(applet), ui->icon);

	/* So the applet follows a panel with a background image or colour. */
	mate_panel_applet_set_background_widget(applet, GTK_WIDGET(applet));

	g_signal_connect(applet, "change-size", G_CALLBACK(on_change_size), ui);
	g_signal_connect(applet, "destroy", G_CALLBACK(on_destroy), ui);
	g_signal_connect(applet, "button-press-event",
	    G_CALLBACK(on_button_press), ui);
	g_signal_connect(ui->icon, "notify::scale-factor",
	    G_CALLBACK(on_scale_changed), ui);
	ui->theme_handler = g_signal_connect(gtk_icon_theme_get_default(),
	    "changed", G_CALLBACK(on_theme_changed), ui);

	ui->link = daemon_link_new(on_state_changed, ui);
	ui->menu = applet_menu_new(ui->link);

	gtk_widget_show_all(GTK_WIDGET(applet));

	return (TRUE);
}

MATE_PANEL_APPLET_IN_PROCESS_FACTORY("BluetoothMgrAppletFactory",
    PANEL_TYPE_APPLET, "BluetoothMgr", applet_fill, NULL)
