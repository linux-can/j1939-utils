#
#  Copyright (c) 2002-2005 Volkswagen Group Electronic Research
#  All rights reserved.
#
#  Redistribution and use in source and binary forms, with or without
#  modification, are permitted provided that the following conditions
#  are met:
#  1. Redistributions of source code must retain the above copyright
#     notice, this list of conditions, the following disclaimer and
#     the referenced file 'COPYING'.
#  2. Redistributions in binary form must reproduce the above copyright
#     notice, this list of conditions and the following disclaimer in the
#     documentation and/or other materials provided with the distribution.
#  3. Neither the name of Volkswagen nor the names of its contributors
#     may be used to endorse or promote products derived from this software
#     without specific prior written permission.
#
#  Alternatively, provided that this notice is retained in full, this
#  software may be distributed under the terms of the GNU General
#  Public License ("GPL") version 2 as distributed in the 'COPYING'
#  file from the main directory of the linux kernel source.
#
#  The provided data structures and external interfaces from this code
#  are not restricted to be used by modules with a GPL compatible license.
#
#  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
#  "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
#  LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
#  A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
#  OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
#  SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
#  LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
#  DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
#  THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
#  (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
#  OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH
#  DAMAGE.
#
#  Send feedback to <linux-can@vger.kernel.org>

DESTDIR ?=
PREFIX ?= /usr/local

MAKEFLAGS := -k

CFLAGS := -O2 -Wall -Wno-parentheses -Wsign-compare

HAVE_LIBGPS := $(shell test -x "`which pkg-config`" && pkg-config --exists libgps && echo 1 || echo 0)

CPPFLAGS += \
	-I. \
	-Iinclude \
	-DAF_CAN=PF_CAN \
	-DPF_CAN=29 \
	-DSO_RXQ_OVFL=40 \
	-DSCM_TIMESTAMPING_OPT_STATS=54 \
	-DCLOCK_TAI=11 \
	-DSO_TXTIME=61 \
	-DSCM_TXTIME=SO_TXTIME \
	-D_FILE_OFFSET_BITS=64 \
	-D_GNU_SOURCE

PROGRAMS_J1939_TIMEDATE := \
	j1939-timedate-srv \
	j1939-timedate-cli

ifeq ($(HAVE_LIBGPS),1)
PROGRAMS_J1939_VEHICLE_POSITION := \
	j1939-vehicle-position-srv
endif

PROGRAMS_ISOBUSFS := \
	isobusfs-srv \
	isobusfs-cli

PROGRAMS := \
	$(PROGRAMS_J1939_TIMEDATE) \
	$(PROGRAMS_J1939_VEHICLE_POSITION) \
	$(PROGRAMS_ISOBUSFS)

all: $(PROGRAMS)

clean:
	rm -f $(PROGRAMS) *.o isobusfs/*.o j1939_timedate/*.o \
		j1939_vehicle_position/*.o

install:
	mkdir -p $(DESTDIR)$(PREFIX)/bin
	cp -f $(PROGRAMS) $(DESTDIR)$(PREFIX)/bin

distclean: clean
	rm -f $(PROGRAMS) $(LIBRARIES) *~

lib.o:		lib.h
libj1939.o:	lib.h libj1939.h
$(patsubst %.c,%.o,$(wildcard isobusfs/*.c)): $(wildcard isobusfs/*.h) lib.h libj1939.h
$(patsubst %.c,%.o,$(wildcard j1939_timedate/*.c)): $(wildcard j1939_timedate/*.h) lib.h libj1939.h
$(patsubst %.c,%.o,$(wildcard j1939_vehicle_position/*.c)): $(wildcard j1939_vehicle_position/*.h) lib.h libj1939.h

j1939-timedate-srv:	lib.o \
			libj1939.o \
			j1939_timedate/j1939_timedate_srv.o
		$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

j1939-timedate-cli:	lib.o \
			libj1939.o \
			j1939_timedate/j1939_timedate_cli.o
		$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

j1939-vehicle-position-srv: \
			lib.o \
			libj1939.o \
			j1939_vehicle_position/j1939_vehicle_position_srv.o
		$(CC) $(LDFLAGS) $^ $(LDLIBS) $(shell pkg-config --libs libgps) -o $@

isobusfs-srv:	lib.o \
		libj1939.o \
		isobusfs/isobusfs_cmn.o \
		isobusfs/isobusfs_srv.o \
		isobusfs/isobusfs_srv_cm.o \
		isobusfs/isobusfs_srv_cm_fss.o \
		isobusfs/isobusfs_srv_dh.o \
		isobusfs/isobusfs_srv_fa.o \
		isobusfs/isobusfs_srv_fh.o \
		isobusfs/isobusfs_srv_vh.o \
		isobusfs/isobusfs_cmn_dh.o
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@

isobusfs-cli:	lib.o \
		libj1939.o \
		isobusfs/isobusfs_cmn.o \
		isobusfs/isobusfs_cli.o \
		isobusfs/isobusfs_cli_cm.o \
		isobusfs/isobusfs_cli_dh.o \
		isobusfs/isobusfs_cli_fa.o \
		isobusfs/isobusfs_cli_selftests.o \
		isobusfs/isobusfs_cli_int.o
	$(CC) $(LDFLAGS) $^ $(LDLIBS) -o $@
