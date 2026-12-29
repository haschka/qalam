bin_PROGRAMS = qalam
qalam_SOURCES = src/ui.h src/ui.c src/book.h src/book.c src/main.c
qalam_CPPFLAGS = -DVERSION='"$(PACKAGE_VERSION)"'
qalam_CFLAGS = -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation $(DEPS_CFLAGS)
qalam_LDADD = $(DEPS_LIBS)

dist_man_MANS = qalam.1
dist_doc_DATA = README.md

# no display, no pen needed
TESTS = tests/run.sh
AM_TESTS_ENVIRONMENT = PROGRAM='$(abs_builddir)/qalam$(EXEEXT)'; export PROGRAM;
EXTRA_DIST = autogen.sh LICENSE tests/run.sh docs/screenshot.png
