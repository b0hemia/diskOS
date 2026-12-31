# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
# Off-device host tests for diskOS pure-logic modules (arch#5 harness).
# Native x86-64 build with sanitizers + CFG_* paths pointed at a temp dir. Does NOT touch the
# device build (separate dir, separate Makefile). Run: make -C tests run
CC ?= cc
CFLAGS := -g -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
TDIR := /tmp/diskos_cfgtest
DEFS := -DCFG_PATH='"$(TDIR)/diskos.conf"' -DCFG_DIR='"$(TDIR)"' \
        -DLEGACY_CONF='"$(TDIR)/nolegacy1"' -DLEGACY_SWIPE='"$(TDIR)/nolegacy2"'
DEP_OUT ?= ../../../scratch/native-deps
ARTDEC_MBEDCRYPTO := $(DEP_OUT)/host/libmbedcrypto.a
ARTDEC_TEST_CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Werror

config_test: ../config.c config_test.c ../config.h
	$(CC) $(CFLAGS) $(DEFS) -I.. ../config.c config_test.c -o $@

playstate_test: ../playstate.c playstate_test.c ../playstate.h
	$(CC) $(CFLAGS) -I.. ../playstate.c playstate_test.c -o $@

motion_test: ../motion.c motion_test.c ../motion.h
	$(CC) $(CFLAGS) -ffp-contract=off -I.. ../motion.c motion_test.c -o $@ -lm

wifiscan_test: ../wifiscan.c wifiscan_test.c ../wifiscan.h ../wifi.c
	{ cat wifiscan_test.c; sed -n '/^static int wifi_scan_snapshot(/,/^}/p' ../wifi.c; } | \
	    $(CC) $(CFLAGS) -I.. ../wifiscan.c -x c - -o $@

$(ARTDEC_MBEDCRYPTO):
	$(MAKE) --no-print-directory -C .. TLS_ARCH=host DEP_OUT="$(abspath $(DEP_OUT))" tls-host

artdec_coverart_test: ../tools/diskos_artdec.c ../tools/stb_image.h ../art_identity.h $(ARTDEC_MBEDCRYPTO)
	$(CC) $(ARTDEC_TEST_CFLAGS) -I.. -I../third_party/mbedtls-3.6.7/include \
	    -I../third_party/mbedconfig -DMBEDTLS_CONFIG_FILE='"airplay_mbedtls_config.h"' \
	    -o $@ ../tools/diskos_artdec.c $(ARTDEC_MBEDCRYPTO) -lm

.PHONY: run clean
run: config_test playstate_test motion_test wifiscan_test artdec_coverart_test
	./config_test
	@echo "--- playstate ---"
	./playstate_test
	@echo "--- motion ---"
	./motion_test
	@echo "--- wifiscan ---"
	./wifiscan_test
	@echo "--- Ogg artwork ---"
	python3 -I -B artdec_coverart_test.py ./artdec_coverart_test

clean:
	rm -f config_test playstate_test motion_test wifiscan_test artdec_coverart_test
