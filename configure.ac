AC_PREREQ([2.69])
AC_INIT([netglobe], [1.0], [https://github.com/haschka/global-network/issues],
        [netglobe], [https://github.com/haschka/global-network])
AC_CONFIG_SRCDIR([src/main.c])
AC_CONFIG_AUX_DIR([build-aux])
AM_INIT_AUTOMAKE([1.13 foreign subdir-objects -Wall dist-xz no-dist-gzip])
AM_SILENT_RULES([yes])

AC_PROG_CC
AC_PROG_MKDIR_P
PKG_PROG_PKG_CONFIG

dnl raw capture uses AF_PACKET sockets, which are Linux-only
AC_CHECK_HEADERS([linux/if_packet.h linux/if_ether.h ifaddrs.h], [],
	[AC_MSG_ERROR([missing $ac_header: netglobe needs Linux AF_PACKET sockets])])
AC_SEARCH_LIBS([sqrt], [m])
AC_SEARCH_LIBS([pthread_create], [pthread], [],
	[AC_MSG_ERROR([POSIX threads are required])])

PKG_CHECK_MODULES([DEPS], [sdl2 x11 freetype2 fontconfig])

dnl Only needed for "make update-db" / "make update-map"
AC_CHECK_PROGS([CURL], [curl])
AC_CHECK_PROGS([SETCAP], [setcap])

AC_CONFIG_FILES([Makefile])
AC_OUTPUT

AC_MSG_NOTICE([
  ${PACKAGE_NAME} ${PACKAGE_VERSION}
    prefix ...... ${prefix}
    compiler .... ${CC} ${CFLAGS}
    data dir .... ${datadir}/${PACKAGE}
])
