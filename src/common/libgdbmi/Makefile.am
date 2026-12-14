AM_CFLAGS = \
	$(WARNING_CFLAGS) \
	$(CODE_COVERAGE_CFLAGS)

AM_LDFLAGS = \
	$(CODE_COVERAGE_LIBS)

AM_CPPFLAGS = \
	$(CODE_COVERAGE_CPPFLAGS) \
	-I$(top_srcdir) \
	-I$(top_srcdir)/src/include \
	-I$(top_srcdir)/src/common/libccan \
	-I$(top_builddir)/src/common/libflux \
	$(JANSSON_CFLAGS)

noinst_LTLIBRARIES = libgdbmi.la
libgdbmi_la_SOURCES = \
	parse.c \
	parse.h \
	driver.c \
	driver.h \
	session.c \
	session.h \
	client.c \
	client.h \
	stack.c \
	stack.h \
	backtrace.c \
	backtrace.h

TESTS = \
	test_parse.t \
	test_driver.t \
	test_session.t \
	test_stack.t \
	test_backtrace.t

check_PROGRAMS = $(TESTS)

TEST_EXTENSIONS = .t
T_LOG_DRIVER = env AM_TAP_AWK='$(AWK)' $(SHELL) \
       $(top_srcdir)/config/tap-driver.sh

test_ldadd = \
	$(builddir)/libgdbmi.la \
	$(top_builddir)/src/common/libtap/libtap.la \
	$(top_builddir)/src/common/libflux-core.la \
	$(top_builddir)/src/common/libflux-internal.la \
	$(JANSSON_LIBS)

test_cppflags = \
	-I$(top_srcdir)/src/common/libtap \
	$(AM_CPPFLAGS)

test_ldflags = \
	-no-install

test_parse_t_SOURCES = test/parse.c
test_parse_t_CPPFLAGS = $(test_cppflags)
test_parse_t_LDFLAGS = $(test_ldflags)
test_parse_t_LDADD = $(test_ldadd)

test_driver_t_SOURCES = \
	test/driver.c \
	test/util.c \
	test/util.h
test_driver_t_CPPFLAGS = $(test_cppflags)
test_driver_t_LDFLAGS = $(test_ldflags)
test_driver_t_LDADD = \
	$(test_ldadd) \
	$(LIBPTHREAD)

test_session_t_SOURCES = \
	test/session.c \
	test/util.c \
	test/util.h
test_session_t_CPPFLAGS = $(test_cppflags)
test_session_t_LDFLAGS = $(test_ldflags)
test_session_t_LDADD = \
	$(test_ldadd) \
	$(LIBPTHREAD)

test_stack_t_SOURCES = test/stack.c
test_stack_t_CPPFLAGS = $(test_cppflags)
test_stack_t_LDFLAGS = $(test_ldflags)
test_stack_t_LDADD = $(test_ldadd)

test_backtrace_t_SOURCES = \
	test/backtrace.c \
	test/util.c \
	test/util.h
test_backtrace_t_CPPFLAGS = $(test_cppflags)
test_backtrace_t_LDFLAGS = $(test_ldflags)
test_backtrace_t_LDADD = \
	$(test_ldadd) \
	$(LIBPTHREAD)
