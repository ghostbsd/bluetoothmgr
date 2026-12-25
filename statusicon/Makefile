# bluetoothmgr-status-icon - the icon in the notification area (PLAN.md M6),
# like mate-volume-control-status-icon.

PREFIX?=	/usr/local
BINDIR=		${PREFIX}/bin

PROG=		bluetoothmgr-status-icon
MAN=

# applet_icon.c, applet_menu.c, device_text.c and daemon_link.c are shared
# with the panel applet.
.PATH:		${.CURDIR}/src ${.CURDIR}/data ${.CURDIR}/../applet/src \
		${.CURDIR}/../common

SRCS=		status_icon.c \
		applet_icon.c \
		applet_menu.c \
		device_text.c \
		daemon_link.c \
		ipc_client.c \
		linebuf.c \
		proto.c \
		sanitise.c \
		btaddr.c \
		memcheck.c

GTK_CFLAGS!=	pkg-config --cflags gtk+-3.0
GTK_LIBS!=	pkg-config --libs gtk+-3.0

CFLAGS+=	${GTK_CFLAGS}
CFLAGS+=	-I${.CURDIR}/../applet/src
CFLAGS+=	-I${.CURDIR}/../common
CFLAGS+=	-I${.CURDIR}/../lib/libbtmgr
# proto.c includes daemon/src/state.h, as in applet/Makefile.
CFLAGS+=	-I${.CURDIR}/../daemon/src
CFLAGS+=	-I/usr/local/include
CFLAGS+=	-DSETTINGS_PROGRAM=\"${PREFIX}/bin/bluetoothmgr-settings\"
CFLAGS+=	-Wall -Wextra

# See daemon/Makefile: a command-line CFLAGS assignment would replace the
# whole variable and silently drop the pkg-config flags above.
CFLAGS+=	${BTMGR_CFLAGS}

LDADD+=		${GTK_LIBS} -L/usr/local/lib -ljansson -lbluetooth

# Starts the icon at login.
FILESGROUPS=	FILES AUTOSTART
AUTOSTART=	bluetoothmgr-status-icon.desktop
AUTOSTARTDIR=	${PREFIX}/etc/xdg/autostart

# bsd.prog.mk installs into directories but does not create them.
beforeinstall:
	${INSTALL} -d -o ${BINOWN} -g ${BINGRP} ${DESTDIR}${BINDIR}
	${INSTALL} -d -o ${SHAREOWN} -g ${SHAREGRP} ${DESTDIR}${AUTOSTARTDIR}

.include <bsd.prog.mk>
