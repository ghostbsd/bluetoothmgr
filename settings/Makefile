# bluetoothmgr-settings - the settings window (PLAN.md M7).

PREFIX?=	/usr/local
BINDIR=		${PREFIX}/bin

PROG=		bluetoothmgr-settings
MAN=

# device_text.c and daemon_link.c are shared with the panel applet.
.PATH:		${.CURDIR}/src ${.CURDIR}/../applet/src ${.CURDIR}/../common

SRCS=		settings.c \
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
CFLAGS+=	-Wall -Wextra

# See daemon/Makefile: a command-line CFLAGS assignment would replace the
# whole variable and silently drop the pkg-config flags above.
CFLAGS+=	${BTMGR_CFLAGS}

LDADD+=		${GTK_LIBS} -L/usr/local/lib -ljansson -lbluetooth

# bsd.prog.mk installs into directories but does not create them.
beforeinstall:
	${INSTALL} -d -o ${BINOWN} -g ${BINGRP} ${DESTDIR}${BINDIR}

.include <bsd.prog.mk>
