/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * applet_icon.c - the icon both front parts show for a state. PLAN.md M6.
 */

#include <gtk/gtk.h>

#include "applet_icon.h"

/* Off and absent are drawn at this opacity, as the panel's greyed out look. */
#define	DIM_ALPHA	0.5

static gboolean	 state_dimmed(enum applet_state state);

/*
 * A name the theme lacks renders broken rather than falling back, and
 * Qogir-Dark has only "bluetooth", so every list ends there.
 */
static const char *const icons_absent[] = {
	"bluetooth-hardware-disabled-symbolic",
	"bluetooth-disconnected-symbolic",
	"bluetooth-disabled",
	"bluetooth",
	NULL
};

static const char *const icons_off[] = {
	"bluetooth-disabled",
	"bluetooth-disabled-symbolic",
	"bluetooth-inactive",
	"bluetooth",
	NULL
};

static const char *const icons_on[] = {
	"bluetooth",
	"bluetooth-symbolic",
	NULL
};

static const char *const icons_connected[] = {
	"bluetooth-active",
	"bluetooth-active-symbolic",
	"bluetooth-paired",
	"bluetooth",
	NULL
};

const char *
applet_state_icon(enum applet_state state)
{
	const char *const	*names;
	GtkIconTheme		*theme;
	int			 name_index;

	switch (state) {
	case APPLET_OFF:
		names = icons_off;
		break;
	case APPLET_ON:
		names = icons_on;
		break;
	case APPLET_CONNECTED:
		names = icons_connected;
		break;
	case APPLET_ABSENT:
	default:
		names = icons_absent;
		break;
	}

	theme = gtk_icon_theme_get_default();
	for (name_index = 0; names[name_index + 1] != NULL; name_index++)
		if (gtk_icon_theme_has_icon(theme, names[name_index]))
			return (names[name_index]);

	/* The last is taken whether the theme has it or not. */
	return (names[name_index]);
}

/* Off and absent must still differ from on, on a one-icon theme. */
static gboolean
state_dimmed(enum applet_state state)
{

	return (state != APPLET_ON && state != APPLET_CONNECTED);
}

cairo_surface_t *
applet_icon_surface(enum applet_state state, gint size, gint scale)
{
	cairo_surface_t	*loaded;
	cairo_surface_t	*dimmed;
	cairo_t		*context;
	double		 x_scale;
	double		 y_scale;

	loaded = gtk_icon_theme_load_surface(gtk_icon_theme_get_default(),
	    applet_state_icon(state), size, scale, NULL,
	    GTK_ICON_LOOKUP_FORCE_SIZE, NULL);
	if (loaded == NULL || !state_dimmed(state))
		return (loaded);

	/* Premultiplied pixels, so the whole surface is painted at half alpha. */
	dimmed = cairo_surface_create_similar_image(loaded, CAIRO_FORMAT_ARGB32,
	    cairo_image_surface_get_width(loaded),
	    cairo_image_surface_get_height(loaded));
	cairo_surface_get_device_scale(loaded, &x_scale, &y_scale);
	cairo_surface_set_device_scale(dimmed, x_scale, y_scale);

	context = cairo_create(dimmed);
	cairo_set_source_surface(context, loaded, 0, 0);
	cairo_paint_with_alpha(context, DIM_ALPHA);
	cairo_destroy(context);

	cairo_surface_destroy(loaded);

	return (dimmed);
}

/* For GtkStatusIcon, which takes only a pixbuf. */
GdkPixbuf *
applet_icon_pixbuf(enum applet_state state, gint size)
{
	cairo_surface_t	*surface;
	GdkPixbuf	*pixbuf;

	surface = applet_icon_surface(state, size, 1);
	if (surface == NULL)
		return (NULL);

	pixbuf = gdk_pixbuf_get_from_surface(surface, 0, 0,
	    cairo_image_surface_get_width(surface),
	    cairo_image_surface_get_height(surface));
	cairo_surface_destroy(surface);

	return (pixbuf);
}
