/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Off-device host test for wifiscan.c (when to read scan_results after a Wi-Fi scan).
 * Regression: a scan slower than the first-read timer used to be read once, stale, and its
 * completion event was then ignored, so the list stayed out of date until the next scan. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wifiscan.h"

static int fails = 0;
#define CHECK(c,m) do{ if(!(c)){ printf("  FAIL: %s\n", m); fails++; } }while(0)

/* Stubs for the worker's snapshot function included by the build. */
#define WCLI "wpa_cli "
#define WNET_NO_RSSI (-1000)
static const char scan_header[] = "bssid / frequency / signal level / flags / ssid\n";
static struct { int n, nets[2]; } g_work;
static enum { READ_OK, READ_TIMEOUT, READ_TRUNCATED, READ_PARTIAL, READ_NO_MEMORY } read_result;
static int reads, connected, lose_security, lose_rssi, secured_row, row_rssi;

static int wifi_list_ready(void){ return 1; }
static char *snapshot_malloc(size_t n){ return read_result == READ_NO_MEMORY ? NULL : malloc(n); }
static int run_cap(const char *cmd, char *out, int cap){
    out[0] = 0;
    if(strstr(cmd, "status")){
        if(lose_security){ lose_security = 0; return 0; }
        return connected ? snprintf(out, cap, "key_mgmt=WPA2-PSK\nwpa_state=COMPLETED\n") : 0;
    }
    if(strstr(cmd, "scan_results") == NULL) return 0;
    reads++;
    if(read_result == READ_TIMEOUT || read_result == READ_TRUNCATED) return 0;
    return snprintf(out, cap, "%s%s", scan_header, read_result == READ_PARTIAL ? "partial row" : "");
}
static int wifi_status(char *ssid, size_t ssid_cap, char *ip, size_t ip_cap){
    snprintf(ssid, ssid_cap, "%s", connected ? "Home" : "");
    if(ip_cap) ip[0] = 0;
    return connected;
}
static int wifi_cur_rssi(void){
    if(lose_rssi){ lose_rssi = 0; return WNET_NO_RSSI; }
    return -45;
}
static int wifi_status_secured(const char *status){ return strstr(status, "key_mgmt=WPA2-PSK") != NULL; }
static int wifi_scan_order(char *buf, const char *ssid, int rssi, int secured, int *nets){
    (void)buf;
    if(ssid[0]){ secured_row = secured; row_rssi = rssi; }
    nets[0] = 0;
    return 0;   /* header-only reply */
}
struct wifi_proc {int pid;unsigned long long start;};
static int wifi_proc_find(const char *s,struct wifi_proc *p){(void)s;(void)p;return 0;}
static int wifi_proc_eq(struct wifi_proc a,struct wifi_proc b){return a.pid==b.pid && a.start==b.start;}
static int wifi_scan_snapshot(const struct wifi_proc *owner);

static void final_read_failures(void){
    for(int failure = READ_TIMEOUT; failure <= READ_NO_MEMORY; failure++){
        uint32_t t = 0xFFFFFFFFu - 200u;
        wifiscan_t s = {0};
        wifiscan_start(&s, t - 3000u);
        CHECK(wifiscan_tick(&s, t - 1u) == WIFISCAN_INTERIM, "an early list was read");
        g_work.n = 1;
        g_work.nets[0] = 42;
        read_result = failure;
        reads = 0;
        wifiscan_event(&s);
        CHECK(wifiscan_tick(&s, t) == WIFISCAN_FINAL, "completion requests the final snapshot");
        int success = wifi_scan_snapshot(NULL) > 0;
        CHECK(!success, "failed final snapshot reported");
        CHECK(g_work.n == 1 && g_work.nets[0] == 42, "failed final read preserves the last good rows");
        CHECK(reads == (failure != READ_NO_MEMORY), "allocation failure makes no control request");
        wifiscan_finish(&s, t, success);
        CHECK(wifiscan_busy(&s), "failed final read leaves one retry pending");
        CHECK(wifiscan_due(&s) == t + WIFISCAN_RETRY_MS, "retry has one bounded deadline");
        wifiscan_event(&s);
        CHECK(wifiscan_tick(&s, t + WIFISCAN_RETRY_MS - 1) == WIFISCAN_NONE, "duplicate event cannot advance retry");
        CHECK(wifiscan_tick(&s, t + WIFISCAN_RETRY_MS) == WIFISCAN_FINAL, "retry still reads after tick wrap");
        if(failure == READ_NO_MEMORY) read_result = READ_OK;
        success = wifi_scan_snapshot(NULL) > 0;
        wifiscan_finish(&s, t + WIFISCAN_RETRY_MS, success);
        if(read_result == READ_OK) CHECK(success && !g_work.n, "a complete empty retry replaces the rows");
        else CHECK(!success && g_work.n == 1 && g_work.nets[0] == 42, "failed retry preserves the rows");
        CHECK(!wifiscan_busy(&s), "retry ends the scan even if it fails");
        CHECK(wifiscan_tick(&s, t + 10000u) == WIFISCAN_NONE, "never retry twice");
    }
}

int main(void){
    /* 1. fast scan: completion before the first timer -> one FINAL read, straight away */
    { wifiscan_t s = {0}; uint32_t t = 1000;
      wifiscan_start(&s, t);
      CHECK(wifiscan_placeholder(&s), "fresh scan shows Scanning");
      CHECK(wifiscan_tick(&s, t + 500) == WIFISCAN_NONE, "nothing due before event/timer");
      wifiscan_event(&s);
      CHECK((int32_t)(t + 1200 - wifiscan_due(&s)) >= 0, "event makes the read due now");
      CHECK(wifiscan_tick(&s, t + 1200) == WIFISCAN_FINAL, "event -> final read");
      wifiscan_finish(&s, t + 1200, 1);
      CHECK(!wifiscan_busy(&s), "idle after final read");
      CHECK(wifiscan_tick(&s, t + 9000) == WIFISCAN_NONE, "no further reads"); }

    /* 2. slow scan (the bug): first timer fires first -> INTERIM, list shown, scan still tracked;
     *    the late completion event then triggers the FINAL read */
    { wifiscan_t s = {0}; uint32_t t = 1000;
      wifiscan_start(&s, t);
      CHECK(wifiscan_due(&s) == t + WIFISCAN_FIRST_MS, "first read due at the first timer");
      CHECK(wifiscan_tick(&s, t + WIFISCAN_FIRST_MS - 1) == WIFISCAN_NONE, "not before the first timer");
      CHECK(wifiscan_tick(&s, t + WIFISCAN_FIRST_MS) == WIFISCAN_INTERIM, "first timer -> interim read");
      CHECK(wifiscan_busy(&s), "still scanning after interim read");
      CHECK(!wifiscan_placeholder(&s), "interim results replace the Scanning placeholder");
      CHECK(wifiscan_tick(&s, t + 4000) == WIFISCAN_NONE, "no repeat interim read");
      wifiscan_event(&s);
      CHECK(wifiscan_tick(&s, t + 4100) == WIFISCAN_FINAL, "late completion event -> final read");
      wifiscan_finish(&s, t + 4100, 1);
      CHECK(!wifiscan_busy(&s), "idle after final read"); }

    /* 3. completion event lost (monitor socket down): the cap forces the FINAL read */
    { wifiscan_t s = {0}; uint32_t t = 1000;
      wifiscan_start(&s, t);
      CHECK(wifiscan_tick(&s, t + WIFISCAN_FIRST_MS) == WIFISCAN_INTERIM, "interim at first timer");
      CHECK(wifiscan_due(&s) == t + WIFISCAN_CAP_MS, "final due at the cap");
      CHECK(wifiscan_tick(&s, t + WIFISCAN_CAP_MS - 1) == WIFISCAN_NONE, "not before the cap");
      CHECK(wifiscan_tick(&s, t + WIFISCAN_CAP_MS) == WIFISCAN_FINAL, "cap -> final read");
      wifiscan_finish(&s, t + WIFISCAN_CAP_MS, 1);
      CHECK(!wifiscan_busy(&s), "idle after cap"); }

    /* 4. events while idle (supplicant background scans) are ignored */
    { wifiscan_t s = {0};
      wifiscan_event(&s);
      CHECK(!wifiscan_busy(&s) && !s.done, "idle event ignored");
      CHECK(wifiscan_tick(&s, 5000) == WIFISCAN_NONE, "idle never reads");
      wifiscan_start(&s, 6000);
      CHECK(wifiscan_tick(&s, 6100) == WIFISCAN_NONE, "an earlier idle event does not complete a new scan"); }

    /* 5. a new request restarts the timers; an event from the old scan does not leak into it */
    { wifiscan_t s = {0}; uint32_t t = 1000;
      wifiscan_start(&s, t);
      wifiscan_tick(&s, t + WIFISCAN_FIRST_MS);                 /* interim */
      wifiscan_event(&s);
      wifiscan_start(&s, t + 3000);                             /* user pressed refresh */
      CHECK(wifiscan_placeholder(&s), "restart shows Scanning again");
      CHECK(wifiscan_tick(&s, t + 3100) == WIFISCAN_NONE, "old event cleared by restart");
      CHECK(wifiscan_tick(&s, t + 3000 + WIFISCAN_FIRST_MS) == WIFISCAN_INTERIM, "timers restarted"); }

    /* 6. cancel (radio off) forgets the scan */
    { wifiscan_t s = {0};
      wifiscan_start(&s, 100);
      wifiscan_cancel(&s);
      CHECK(!wifiscan_busy(&s) && !wifiscan_placeholder(&s), "cancel -> idle");
      CHECK(wifiscan_tick(&s, 100 + WIFISCAN_CAP_MS) == WIFISCAN_NONE, "cancelled scan never reads"); }

    /* 7. tick counter wraparound */
    { wifiscan_t s = {0}; uint32_t t = 0xFFFFFFFFu - 1000u;
      wifiscan_start(&s, t);
      CHECK(wifiscan_tick(&s, t + 500) == WIFISCAN_NONE, "wrap: not due yet");
      CHECK(wifiscan_tick(&s, t + WIFISCAN_FIRST_MS) == WIFISCAN_INTERIM, "wrap: interim after wrap");
      CHECK(wifiscan_tick(&s, t + WIFISCAN_CAP_MS) == WIFISCAN_FINAL, "wrap: final after wrap"); }

    final_read_failures();

    read_result = READ_OK;
    connected = lose_security = 1;
    CHECK(wifi_scan_snapshot(NULL) > 0 && secured_row, "one lost STATUS retains the connected row lock");
    lose_rssi = 1;
    CHECK(wifi_scan_snapshot(NULL) > 0 && row_rssi == -45, "one lost SIGNAL_POLL retains the connected row signal");

    if(fails){ printf("wifiscan_test: %d FAILED\n", fails); return 1; }
    printf("wifiscan_test: all passed\n");
    return 0;
}

/* Apply the allocator stub only to the snapshot function below. */
#define malloc snapshot_malloc
