/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Off-device host test for wifiscan.c (when to read scan_results after a Wi-Fi scan).
 * Regression: a scan slower than the first-read timer used to be read once, stale, and its
 * completion event was then ignored, so the list stayed out of date until the next scan. */
#include <stdio.h>
#include "wifiscan.h"

static int fails = 0;
#define CHECK(c,m) do{ if(!(c)){ printf("  FAIL: %s\n", m); fails++; } }while(0)

int main(void){
    /* 1. fast scan: completion before the first timer -> one FINAL read, straight away */
    { wifiscan_t s = {0}; uint32_t t = 1000;
      wifiscan_start(&s, t);
      CHECK(wifiscan_placeholder(&s), "fresh scan shows Scanning");
      CHECK(wifiscan_tick(&s, t + 500) == WIFISCAN_NONE, "nothing due before event/timer");
      wifiscan_event(&s);
      CHECK((int32_t)(t + 1200 - wifiscan_due(&s)) >= 0, "event makes the read due now");
      CHECK(wifiscan_tick(&s, t + 1200) == WIFISCAN_FINAL, "event -> final read");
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
      CHECK(!wifiscan_busy(&s), "idle after final read"); }

    /* 3. completion event lost (monitor socket down): the cap forces the FINAL read */
    { wifiscan_t s = {0}; uint32_t t = 1000;
      wifiscan_start(&s, t);
      CHECK(wifiscan_tick(&s, t + WIFISCAN_FIRST_MS) == WIFISCAN_INTERIM, "interim at first timer");
      CHECK(wifiscan_due(&s) == t + WIFISCAN_CAP_MS, "final due at the cap");
      CHECK(wifiscan_tick(&s, t + WIFISCAN_CAP_MS - 1) == WIFISCAN_NONE, "not before the cap");
      CHECK(wifiscan_tick(&s, t + WIFISCAN_CAP_MS) == WIFISCAN_FINAL, "cap -> final read");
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

    if(fails){ printf("wifiscan_test: %d FAILED\n", fails); return 1; }
    printf("wifiscan_test: all passed\n");
    return 0;
}
