AC_PREREQ([2.69])
AC_INIT([xunsearch2], m4_normalize(m4_include([VERSION])), [https://github.com/hightman/xunsearch2/issues])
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
XAPIAN_LIBS=`"$XAPIAN_CONFIG" --libs` || AC_MSG_ERROR([xapian-config --libs failed])
# Shared-library configurations can omit private dependencies. Ask the same
# selected installation for its complete flags rather than selecting another scws2.
xs_has_scws2=no
for xs_flag in $XAPIAN_LIBS; do
  AS_CASE([$xs_flag], [-lscws2|-l:libscws2.*|*/libscws2.*], [xs_has_scws2=yes])
done
AS_IF([test "x$xs_has_scws2" = xno], [
  XAPIAN_LIBS=`"$XAPIAN_CONFIG" --libs --static` || AC_MSG_ERROR([cannot obtain scws2 dependencies from the selected xapian-config])
  for xs_flag in $XAPIAN_LIBS; do
    AS_CASE([$xs_flag], [-lscws2|-l:libscws2.*|*/libscws2.*], [xs_has_scws2=yes])
  done
])
AS_IF([test "x$xs_has_scws2" = xno], [AC_MSG_ERROR([invalid Xapian installation: xapian-scws2 with scws2 enabled is required; the selected xapian-config reports no scws2 dependency])])

# Resolve the scws2 library in linker search order. Directory names have no
# meaning: Xapian and scws2 may share one prefix, including lib64/multiarch layouts.
xs_scws2_libdir=
for xs_flag in $XAPIAN_LIBS; do
  AS_CASE([$xs_flag], [*/libscws2.*], [
    AS_IF([test -f "$xs_flag"], [xs_scws2_libdir=`dirname "$xs_flag"`; break])
  ])
done
AS_IF([test -z "$xs_scws2_libdir"], [
  xs_next_libdir=no
  for xs_flag in $XAPIAN_LIBS; do
    xs_libdir=
    AS_IF([test "x$xs_next_libdir" = xyes], [xs_libdir=$xs_flag; xs_next_libdir=no], [
      AS_CASE([$xs_flag], [-L], [xs_next_libdir=yes], [-L*], [xs_libdir=`echo "$xs_flag" | sed 's/^-L//'`])
    ])
    AS_IF([test -n "$xs_libdir"], [
      for xs_library in "$xs_libdir/libscws2.so" "$xs_libdir/libscws2.dylib" "$xs_libdir/libscws2.a"; do
        AS_IF([test -f "$xs_library"], [xs_scws2_libdir=$xs_libdir; break])
      done
      AS_IF([test -n "$xs_scws2_libdir"], [break])
    ])
  done
])
XS_SCWS2_CPPFLAGS=
xs_scws2_include=
AS_IF([test -n "$xs_scws2_libdir"], [
  for xs_include in "$xs_scws2_libdir/../include" "$xs_scws2_libdir/../../include"; do
    AS_IF([test -f "$xs_include/scws2.h"], [xs_scws2_include=`cd "$xs_include" && pwd -P`; break])
  done
])
AS_IF([test -z "$xs_scws2_include"], [
  xs_next_include=no
  for xs_flag in $XAPIAN_CXXFLAGS; do
    xs_include=
    AS_IF([test "x$xs_next_include" = xyes], [xs_include=$xs_flag; xs_next_include=no], [
      AS_CASE([$xs_flag], [-I|-isystem], [xs_next_include=yes], [-I*], [xs_include=`echo "$xs_flag" | sed 's/^-I//'`])
    ])
    AS_IF([test -n "$xs_include" && test -f "$xs_include/scws2.h"], [xs_scws2_include=$xs_include; break])
  done
])
AS_IF([test -n "$xs_scws2_include"], [
  XS_SCWS2_CPPFLAGS="-I$xs_scws2_include"
], [
  AS_IF([test -n "$xs_scws2_libdir"], [AC_MSG_ERROR([invalid or incomplete Xapian installation: cannot find scws2.h from the selected Xapian flags or its scws2 library directory])])
])
AC_MSG_NOTICE([scws2 headers: ${xs_scws2_include:-compiler default include directories}])
XS_RPATH=
PKG_CHECK_MODULES([LIBEVENT], [libevent >= 2.1])
PKG_CHECK_MODULES([SQLITE], [sqlite3 >= 3.24])
PKG_CHECK_MODULES([CRYPTO], [libcrypto >= 3.0])
xs_next_libdir=no
for xs_flag in $XAPIAN_LIBS $LIBEVENT_LIBS $SQLITE_LIBS $CRYPTO_LIBS; do
  xs_libdir=
  AS_IF([test "x$xs_next_libdir" = xyes], [xs_libdir=$xs_flag; xs_next_libdir=no], [
    AS_CASE([$xs_flag], [-L], [xs_next_libdir=yes], [-L*], [xs_libdir=`echo "$xs_flag" | sed 's/^-L//'`])
  ])
  AS_IF([test -n "$xs_libdir"], [
    case " $XS_RPATH " in
      *" -Wl,-rpath,$xs_libdir "*) ;;
      *) XS_RPATH="$XS_RPATH -Wl,-rpath,$xs_libdir" ;;
    esac
  ])
done
AS_IF([test -n "$xs_scws2_libdir"], [
  case " $XS_RPATH " in
    *" -Wl,-rpath,$xs_scws2_libdir "*) ;;
    *) XS_RPATH="$XS_RPATH -Wl,-rpath,$xs_scws2_libdir" ;;
  esac
])
xs_saved_CPPFLAGS=$CPPFLAGS
xs_saved_LDFLAGS=$LDFLAGS
xs_saved_LIBS=$LIBS
CPPFLAGS="$XS_SCWS2_CPPFLAGS $XAPIAN_CXXFLAGS $CPPFLAGS"
LDFLAGS="$LDFLAGS $XS_RPATH"
LIBS="$XAPIAN_LIBS $LIBS"
AC_MSG_CHECKING([for xapian-scws2 query and synonym APIs])
AC_LINK_IFELSE([AC_LANG_PROGRAM([[#include <xapian.h>]], [[Xapian::QueryParser q; q.set_scws2_scale(1); q.set_syn_scale(1); q.set_synonym_flags(Xapian::QueryParser::SYNONYM_GLOBAL | Xapian::QueryParser::SYNONYM_MULTIWORD); q.clear(); Xapian::TermGenerator t; t.load_scws2();]])],
 [AC_MSG_RESULT([yes])], [AC_MSG_ERROR([invalid Xapian installation: required xapian-scws2 APIs are unavailable; ordinary Xapian is not supported])])
AC_MSG_CHECKING([for scws2.h and scws2_clone from the selected Xapian])
AC_LINK_IFELSE([AC_LANG_PROGRAM([[#include <scws2.h>]], [[scws2_t s=scws2_new(); scws2_t c=scws2_clone(s); scws2_free(c); scws2_free(s);]])],
 [AC_MSG_RESULT([yes])], [AC_MSG_ERROR([invalid or incomplete Xapian installation: matching scws2.h and scws2_clone are required from its scws2 dependency])])
# Patched builds can retain the public APIs while disabling their implementation.
# Test context adoption rather than loading a default dictionary at configure time.
AC_MSG_CHECKING([whether the selected Xapian actually enables scws2])
AC_RUN_IFELSE([AC_LANG_PROGRAM([[#include <xapian.h>
#include <scws2.h>]], [[
  scws2_t source = scws2_new();
  if (!source) return 1;
  try {
    Xapian::TermGenerator generator;
    generator.set_scws2(source);
    source = nullptr;
    scws2_t context = static_cast<scws2_t>(generator.get_scws2());
    if (!context) return 1;
    scws2_t clone = scws2_clone(context);
    if (!clone) return 1;
    Xapian::QueryParser parser;
    parser.set_scws2(clone);
    if (parser.get_scws2() != clone) return 1;
  } catch (...) {
    scws2_free(source);
    return 1;
  }
]])], [AC_MSG_RESULT([yes])],
 [AC_MSG_ERROR([invalid Xapian installation: scws2 is disabled or its contexts cannot be used])],
 [AC_MSG_ERROR([cannot verify xapian-scws2 while cross compiling; a native configure check is required])])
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
AC_SUBST([XS_SCWS2_CPPFLAGS])
xs_saved_prefix=$prefix
AS_IF([test "x$prefix" = xNONE], [prefix=$ac_default_prefix])
XS_DEFAULT_CONFIG=`eval echo "$sysconfdir/xunsearch2.conf"`
XS_DEFAULT_DATA=`eval echo "$localstatedir/lib/xunsearch2"`
prefix=$xs_saved_prefix
AC_SUBST([XS_DEFAULT_CONFIG])
AC_SUBST([XS_DEFAULT_DATA])
AC_CONFIG_FILES([Makefile etc/xunsearch2.conf])
AC_CONFIG_FILES([tools/xunsearch2ctl], [chmod +x tools/xunsearch2ctl])
AC_OUTPUT
