AC_PREREQ([2.69])
AC_INIT([xunsearch2], [0.1.0])
AC_CONFIG_SRCDIR([src/main.cpp])
AC_CONFIG_AUX_DIR([build-aux])
AC_CONFIG_MACRO_DIR([m4])
AM_INIT_AUTOMAKE([foreign subdir-objects tar-ustar])
AM_MAINTAINER_MODE([disable])
AC_CANONICAL_HOST
AC_PROG_CXX
AM_PROG_AR
LT_INIT([disable-shared])
PKG_PROG_PKG_CONFIG
AC_LANG([C++])

AC_ARG_ENABLE([sanitize], AS_HELP_STRING([--enable-sanitize], [enable AddressSanitizer and UndefinedBehaviorSanitizer]), [], [enable_sanitize=no])
AS_CASE([$enable_sanitize], [yes|no], [], [AC_MSG_ERROR([--enable-sanitize expects yes or no])])
XS_CXXFLAGS="-std=c++17 -pthread -Wall -Wextra -Wpedantic"
XS_LDFLAGS="-pthread"
AS_IF([test "x$enable_sanitize" = xyes], [
  XS_CXXFLAGS="$XS_CXXFLAGS -fsanitize=address,undefined -fno-omit-frame-pointer"
  XS_LDFLAGS="$XS_LDFLAGS -fsanitize=address,undefined"
])
xs_saved_CXXFLAGS=$CXXFLAGS
CXXFLAGS="$XS_CXXFLAGS $CXXFLAGS"
AC_MSG_CHECKING([for C++17 and POSIX threads])
AC_LINK_IFELSE([AC_LANG_PROGRAM([[#include <filesystem>
#include <thread>]], [[std::thread t([] {}); t.join(); return std::filesystem::path(".").empty();]])],
 [AC_MSG_RESULT([yes])], [AC_MSG_ERROR([a C++17 compiler with std::filesystem and POSIX threads is required])])

AC_ARG_VAR([XAPIAN_CONFIG], [path to xapian-scws2 xapian-config])
AC_ARG_WITH([xapian], AS_HELP_STRING([--with-xapian=DIR], [xapian-scws2 installation prefix]), [
  AS_IF([test "x$withval" = xyes || test "x$withval" = xno], [AC_MSG_ERROR([--with-xapian requires an installation directory])])
  XAPIAN_CONFIG="$withval/bin/xapian-config"
])
AS_IF([test -z "$XAPIAN_CONFIG"], [AC_PATH_PROG([XAPIAN_CONFIG], [xapian-config])])
AS_IF([test -z "$XAPIAN_CONFIG" || test ! -x "$XAPIAN_CONFIG"], [AC_MSG_ERROR([cannot find xapian-config; use --with-xapian=DIR or XAPIAN_CONFIG])])
AC_ARG_VAR([XAPIAN_CHECK], [xapian-check executable for optional backup validation])
AS_IF([test -z "$XAPIAN_CHECK"], [
  xs_xapian_bindir=`dirname "$XAPIAN_CONFIG"`
  AS_IF([test -x "$xs_xapian_bindir/xapian-check"], [XAPIAN_CHECK="$xs_xapian_bindir/xapian-check"], [AC_PATH_PROG([XAPIAN_CHECK], [xapian-check], [no])])
])
XAPIAN_CXXFLAGS=`"$XAPIAN_CONFIG" --cxxflags` || AC_MSG_ERROR([xapian-config --cxxflags failed])
xs_xapian_libs=`"$XAPIAN_CONFIG" --libs` || AC_MSG_ERROR([xapian-config --libs failed])
XAPIAN_LIBS=
XS_RPATH=
for xs_flag in $xs_xapian_libs; do
  AS_CASE([$xs_flag], [-lscws2], [], [
    XAPIAN_LIBS="$XAPIAN_LIBS $xs_flag"
  ])
done
AC_ARG_VAR([SCWS2_CFLAGS], [scws2 include flags])
AC_ARG_VAR([SCWS2_LIBS], [scws2 link flags])
SCWS2_LDFLAGS=
SCWS2_PREFIX=
AC_ARG_WITH([scws2], AS_HELP_STRING([--with-scws2=DIR], [scws2 installation prefix, matching the library used by Xapian]), [
  AS_IF([test "x$withval" = xyes || test "x$withval" = xno], [AC_MSG_ERROR([--with-scws2 requires an installation directory])])
  SCWS2_PREFIX=$withval
  SCWS2_CFLAGS="-I$withval/include"
  SCWS2_LDFLAGS="-L$withval/lib"
  SCWS2_LIBS="-lscws2"
], [
  AS_IF([test -z "$SCWS2_CFLAGS"], [
    for xs_flag in $xs_xapian_libs; do
      AS_CASE([$xs_flag], [-L*], [
        xs_libdir=`echo "$xs_flag" | sed 's/^-L//'`
        AS_IF([test -f "$xs_libdir/../include/scws2.h"], [SCWS2_CFLAGS="$SCWS2_CFLAGS -I$xs_libdir/../include"])
      ])
    done
  ])
  AS_IF([test -z "$SCWS2_LIBS"], [SCWS2_LIBS=-lscws2])
])
PKG_CHECK_MODULES([LIBEVENT], [libevent >= 2.1])
PKG_CHECK_MODULES([SQLITE], [sqlite3 >= 3.24])
PKG_CHECK_MODULES([CRYPTO], [libcrypto >= 3.0])
for xs_flag in $SCWS2_LDFLAGS $XAPIAN_LIBS $SCWS2_LIBS $LIBEVENT_LIBS $SQLITE_LIBS $CRYPTO_LIBS; do
  AS_CASE([$xs_flag], [-L*], [
    xs_libdir=`echo "$xs_flag" | sed 's/^-L//'`
    case " $XS_RPATH " in
      *" -Wl,-rpath,$xs_libdir "*) ;;
      *) XS_RPATH="$XS_RPATH -Wl,-rpath,$xs_libdir" ;;
    esac
  ])
done
xs_saved_CPPFLAGS=$CPPFLAGS
xs_saved_LDFLAGS=$LDFLAGS
xs_saved_LIBS=$LIBS
CPPFLAGS="$CPPFLAGS $XAPIAN_CXXFLAGS $SCWS2_CFLAGS"
LDFLAGS="$LDFLAGS $SCWS2_LDFLAGS"
LIBS="$XAPIAN_LIBS $SCWS2_LIBS $LIBS"
AC_MSG_CHECKING([for matching scws2 headers and scws2_clone])
AC_LINK_IFELSE([AC_LANG_PROGRAM([[#include <scws2.h>]], [[scws2_t s=scws2_new(); scws2_t c=scws2_clone(s); scws2_free(c); scws2_free(s);]])],
 [AC_MSG_RESULT([yes])], [AC_MSG_ERROR([scws2_clone is required; use --with-scws2=DIR and the same library as xapian-scws2])])
AC_MSG_CHECKING([for xapian-scws2 query and synonym APIs])
AC_LINK_IFELSE([AC_LANG_PROGRAM([[#include <xapian.h>]], [[Xapian::QueryParser q; q.set_scws2_scale(1); q.set_syn_scale(1); q.set_synonym_flags(Xapian::QueryParser::SYNONYM_GLOBAL | Xapian::QueryParser::SYNONYM_MULTIWORD); q.clear(); Xapian::TermGenerator t; t.load_scws2();]])],
 [AC_MSG_RESULT([yes])], [AC_MSG_ERROR([xapian-scws2 APIs unavailable in the selected installation])])
AC_MSG_CHECKING([for the Xapian inmemory backend])
AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[#include <xapian.h>
#if !XAPIAN_HAS_INMEMORY_BACKEND
#error inmemory required
#endif]], [])], [AC_MSG_RESULT([yes])], [AC_MSG_ERROR([xapian-scws2 must enable its inmemory backend])])
CPPFLAGS=$xs_saved_CPPFLAGS
LDFLAGS=$xs_saved_LDFLAGS
LIBS=$xs_saved_LIBS
CXXFLAGS=$xs_saved_CXXFLAGS

AC_ARG_VAR([PYTHON], [Python 3.9+ for maintainer generation and optional Python tests])
AS_IF([test -z "$PYTHON"], [AC_PATH_PROGS([PYTHON], [python3], [no])])
AS_IF([test "x$PYTHON" != xno], [
  AS_IF([! "$PYTHON" -c 'import sys; sys.exit(sys.version_info < (3, 9))' >/dev/null 2>&1], [PYTHON=no])
])
AS_IF([test "x$USE_MAINTAINER_MODE" = xyes && test "x$PYTHON" = xno], [AC_MSG_ERROR([maintainer mode requires Python 3.9+])])
AM_CONDITIONAL([HAVE_PYTHON], [test "x$PYTHON" != xno])
AS_IF([test ! -f "$srcdir/generated/resources.hpp" || test ! -f "$srcdir/generated/pinyin/table.inc" || test ! -f "$srcdir/generated/pinyin/pinyin_data.hpp"],
 [AC_MSG_ERROR([generated resources are missing; run ./bootstrap in a Git checkout, or use a complete release archive])])
AC_SUBST([XS_CXXFLAGS])
AC_SUBST([XS_LDFLAGS])
AC_SUBST([XS_RPATH])
AC_SUBST([XAPIAN_CXXFLAGS])
AC_SUBST([XAPIAN_LIBS])
AC_SUBST([SCWS2_CFLAGS])
AC_SUBST([SCWS2_LIBS])
AC_SUBST([SCWS2_LDFLAGS])
AC_SUBST([SCWS2_PREFIX])
AC_CONFIG_FILES([Makefile etc/xunsearch2.conf])
AC_CONFIG_FILES([tools/xunsearch2ctl], [chmod +x tools/xunsearch2ctl])
AC_OUTPUT
