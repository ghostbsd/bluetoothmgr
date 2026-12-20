/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * applet_icon.h - the icon both front parts show for a state, dimmed the same
 * way in both. PLAN.md M6.
 */

#ifndef BTMGR_APPLET_ICON_H_
#define	BTMGR_APPLET_ICON_H_

#include <gtk/gtk.h>

#include "daemon_link.h"

const char	*applet_state_icon(enum applet_state state);

/* NULL when the theme has no icon to load: show applet_state_icon() then. */
cairo_surface_t	*applet_icon_surface(enum applet_state state, gint size,
		    gint scale);
GdkPixbuf	*applet_icon_pixbuf(enum applet_state state, gint size);

#endif /* !BTMGR_APPLET_ICON_H_ */
