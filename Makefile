# pg_refstats/Makefile

MODULE_big = pg_refstats
OBJS = \
	$(WIN32RES) \
	pg_refstats.o
PGFILEDESC = "pg_refstats - extended statistics on 1C reference column pairs"

EXTENSION = pg_refstats
DATA = pg_refstats--1.0.sql pg_refstats--1.0--1.1.sql

REGRESS = permanent temp functions composite
ISOLATION = concurrent_build

ifdef USE_PGXS
PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
else
subdir = contrib/pg_refstats
top_builddir = ../..
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
endif
