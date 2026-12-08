#
# Makefile for the cmsbatch manifest driven ICC conversion table tool
#

AUTOMAKE_OPTIONS = 1.7 foreign no-dependencies

AM_CPPFLAGS = -I$(top_builddir)/include -I$(top_srcdir)/include

bin_PROGRAMS = cmsbatch

cmsbatch_LDADD = $(top_builddir)/src/liblcms2.la @LCMS_LIB_DEPLIBS@
cmsbatch_LDFLAGS = @LDFLAGS@
cmsbatch_SOURCES = cmsbatch.c
