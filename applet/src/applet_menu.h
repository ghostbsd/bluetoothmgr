/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * applet_menu.h - the menu both front parts show: the power switch and the
 * paired devices, each with a connect switch. PLAN.md M6.
 */

#ifndef BTMGR_APPLET_MENU_H_
#define	BTMGR_APPLET_MENU_H_

#include <gtk/gtk.h>

#include "daemon_link.h"

struct applet_menu;

struct applet_menu	*applet_menu_new(struct daemon_link *link);

/* Free the daemon link first, so no reply arrives after this. */
void			 applet_menu_free(struct applet_menu *menu);

/* A new GtkMenu for the last state. The caller destroys it. */
GtkWidget		*applet_menu_build(struct applet_menu *menu);

/* Redraws the open menu from the last state. Call on every state change. */
void			 applet_menu_refresh(struct applet_menu *menu);

#endif /* !BTMGR_APPLET_MENU_H_ */
