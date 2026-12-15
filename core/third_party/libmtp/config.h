/*
 * Hand-written replacement for libmtp's autoconf config.h, valid on macOS
 * (Apple Silicon / Intel) and Linux. Mountoid builds libmtp from source so
 * that it can call PTP operations libmtp does not export (one-request
 * folder listing with GetObjPropList).
 */
#ifndef _LIBMTP_CONFIG_H
#define _LIBMTP_CONFIG_H 1

#define HAVE_ARPA_INET_H 1
#define HAVE_BASENAME 1
#define HAVE_CTYPE_H 1
#define HAVE_DLFCN_H 1
#define HAVE_ERRNO_H 1
#define HAVE_FCNTL_H 1
#define HAVE_GETOPT_H 1
#define HAVE_ICONV 1
#define HAVE_ICONV_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_LANGINFO_H 1
#define HAVE_LIBGEN_H 1
#define HAVE_LIBUSB1 /**/
#define HAVE_LIMITS_H 1
#define HAVE_LOCALE_H 1
#define HAVE_MEMSET 1
#define HAVE_MKSTEMP 1
#define HAVE_SELECT 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRDUP 1
#define HAVE_STRERROR 1
#define HAVE_STRINGS_H 1
#define HAVE_STRING_H 1
#define HAVE_STRNDUP 1
#define HAVE_STRRCHR 1
#define HAVE_STRTOUL 1
#define HAVE_STRUCT_STAT_ST_BLKSIZE 1
#define HAVE_ST_BLKSIZE 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TIME_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_SYS_UIO_H 1
#define HAVE_UNISTD_H 1
#define HAVE_USLEEP 1
#define ICONV_CONST
#define RETSIGTYPE void
#define STDC_HEADERS 1
#define TIME_WITH_SYS_TIME 1

#define PACKAGE "libmtp"
#define PACKAGE_BUGREPORT "libmtp-discuss@lists.sourceforge.net"
#define PACKAGE_NAME "libmtp"
#define PACKAGE_STRING "libmtp 1.1.23"
#define PACKAGE_TARNAME "libmtp"
#define PACKAGE_URL ""
#define PACKAGE_VERSION "1.1.23"
#define VERSION "1.1.23"

/* MTPZ (Zune authentication) needs libgcrypt: not used. */
#undef USE_MTPZ

#endif
