# SPDX-License-Identifier: GPL-2.0
top_srcdir = ../../../..
INSTALL_HDR_PATH = $(top_srcdir)/usr
LINUX_HDR_PATH = $(INSTALL_HDR_PATH)/include/

CFLAGS += -Wall -I$(LINUX_HDR_PATH) -pthread
LDLIBS += -lpthread

TEST_GEN_PROGS := sud_test sud_benchmark sud_ring_test sud_broker_test
include ../lib.mk
