# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
# Off-device host tests for diskOS pure-logic modules (arch#5 harness).
# Native x86-64 build with sanitizers + CFG_* paths pointed at a temp dir. Does NOT touch the
# device build (separate dir, separate Makefile). Run: make -C tests run
CC ?= cc
CFLAGS := -g -O1 -Wall -Wextra -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
TDIR := /tmp/diskos_cfgtest
DEFS := -DCFG_PATH='"$(TDIR)/diskos.conf"' -DCFG_DIR='"$(TDIR)"' \
        -DLEGACY_CONF='"$(TDIR)/nolegacy1"' -DLEGACY_SWIPE='"$(TDIR)/nolegacy2"'

config_test: ../config.c config_test.c ../config.h
	$(CC) $(CFLAGS) $(DEFS) -I.. ../config.c config_test.c -o $@

playstate_test: ../playstate.c playstate_test.c ../playstate.h
	$(CC) $(CFLAGS) -I.. ../playstate.c playstate_test.c -o $@

ipc_metadata_test: ipc_metadata_test.c ../ipc.c ../ipc.h ../jsmn.h ../fwcaps.c ../fwcaps.h ../track_path.h
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -I.. ipc_metadata_test.c ../fwcaps.c -Wl,--gc-sections -pthread -lrt -o $@

.PHONY: run clean
run: config_test playstate_test ipc_metadata_test
	./config_test
	@echo "--- playstate ---"
	./playstate_test
	./ipc_metadata_test

clean:
	rm -f config_test playstate_test ipc_metadata_test
