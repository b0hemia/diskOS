#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""Bluetooth list refresh after a disconnect: driven by the job's real end, not a fixed timer.

Regression: Disconnect re-listed once on a 4 s timer while `bluetoothctl disconnect` may run for
BT_JOB_MS (6 s), so a slow disconnect left the device's checkmark up until the next scan. The real
bt_job_add / bt_jobs_step / bt_disconnect_job / bt_disconnect / info_disc_cb are sliced from bt.c
and run against stubs for the process facility, LVGL timers and the list."""
from pathlib import Path
import os, subprocess, tempfile, re

app = Path(__file__).resolve().parents[1]
s = (app / 'bt.c').read_text()

def cut(start, end):
    i = s.index(start)
    return s[i:s.index(end, i)]

enum = re.search(r'enum \{ JOB_DRAIN = 1[^\n]*\n', s).group(0)
jobs_struct = re.search(r'static struct [^\n]* g_jobs\[PROC_SLOTS\];[^\n]*\n', s).group(0)
generation = re.search(r'^static unsigned g_radio_generation;.*\n', s, re.M)
job_ms = re.search(r'#define BT_JOB_MS[^\n]*\n', s).group(0)
jobs = cut('static void bt_job_add(unsigned h, int kind, const char *mac){', '/* Cancel the current attempt')
disconnect = cut('static void bt_disconnect(const char *mac){', '/* Forget = remove')
abort = cut('static void scan_abort(void){', 'static void start_scan(void){')
info_disc = cut('static void info_disc_cb(lv_event_t *e){', 'static void info_back_cb')

headers = r'''
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#define PROC_SLOTS 4
enum { PROC_COMPLETE=1, PROC_FAILED, PROC_TIMED_OUT, PROC_TRUNCATED, PROC_CANCELLED };
enum { AT_IDLE, AT_PAIR, AT_TRUST, AT_CONNECT, AT_ROUTE };
typedef struct { int code; } lv_event_t;
typedef struct { int unused; } lv_timer_t;
typedef void (*lv_timer_cb_t)(lv_timer_t *);
#define LV_EVENT_CLICKED 7
static int fails;
#define CHECK(c,m) do{ if(!(c)){ printf("  FAIL: %s\n", m); fails++; } }while(0)
/* process facility: one pending result per handle, delivered when the test "finishes" the job */
static unsigned next_h = 1; static int result[64]; static char last_cmd[256];
static unsigned proc_start(const char *cmd, int ms, int cap){ (void)ms;(void)cap; snprintf(last_cmd,sizeof last_cmd,"%s",cmd); return next_h++; }
static int proc_poll(unsigned h, char *out, int cap){ (void)out;(void)cap; int r = result[h]; return r; }
static void proc_cancel(unsigned h){ (void)h; }
static void bt_ops_ensure(void){}
/* UI */
static int relists, timers; static char toast[64];
static void scan_kick(void){ relists++; }
static void search_end(void){}
static void search_again(void){}
static void scan_after_action(const char *mac, int forgotten){ (void)mac; (void)forgotten; scan_kick(); }
static pthread_mutex_t g_scan_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_scan_gen;
static int g_scan_n, g_scan_dirty, g_scan_done, g_scan_pending;
static int *g_scan_other;
static void scan_other_drop(int **other){ *other = NULL; }

static void ui_toast(const char *m){ snprintf(toast,sizeof toast,"%s",m); }
static const char *tr(const char *m){ return m; }
static void screen_back(void){}
static lv_timer_t timer_obj, *g_scan_timer, *g_scanpoll_timer, *g_scanwait_timer;
static void scan_timer_cb(lv_timer_t *t){ (void)t; }
static lv_timer_t *lv_timer_create(lv_timer_cb_t cb, uint32_t ms, void *u){ (void)cb;(void)ms;(void)u; timers++; return &timer_obj; }
static void lv_timer_del(lv_timer_t *t){ (void)t; }
static void lv_timer_set_repeat_count(lv_timer_t *t, int n){ (void)t;(void)n; }
static int lv_event_get_code(lv_event_t *e){ return e->code; }
/* Bluetooth state */
static struct { unsigned h; int stage; char mac[20]; uint32_t begin; } g_at;
static char g_sel_mac[20] = "AA:BB:CC:DD:EE:FF", g_bt_autorouted[20];
static int g_info_connected, connects;
static int bt_mac_valid(const char *m){ return strlen(m) == 17; }
static void bt_route_revoke(const char *m, int late){ (void)m; (void)late; }
static int g_route_wait;
static lv_timer_t *g_bt_autoroute_timer;
static void lv_timer_resume(lv_timer_t *t){ (void)t; }
static void lv_timer_ready(lv_timer_t *t){ (void)t; }
static void bt_attempt_cancel(int c){ (void)c; }
static const char *ui_route_mac(void){ return ""; }
static int ui_route_analog(void){ return 0; }
static void bt_info_cancel(void){}
static void bt_connect(const char *m){ (void)m; connects++; }
'''

tests = r'''
static void reset(void){ memset(result,0,sizeof result); relists=timers=connects=0; toast[0]=0; }
static void tap(void){ lv_event_t e = { LV_EVENT_CLICKED }; info_disc_cb(&e); }
int main(void){
    /* 1. Disconnect from the details screen: no fixed timer, and nothing re-lists until the job ends */
    reset(); g_info_connected = 1; unsigned h = next_h;
    tap();
    CHECK(timers == 0, "disconnect arms no fixed re-list timer");
    CHECK(strstr(last_cmd, "disconnect AA:BB:CC:DD:EE:FF") != NULL, "disconnect job submitted");
    CHECK(!strcmp(toast, "Disconnecting..."), "Disconnecting toast");
    bt_jobs_step(); bt_jobs_step();
    CHECK(relists == 0, "no re-list while the disconnect is still running");
    result[h] = PROC_COMPLETE; bt_jobs_step();
    CHECK(relists == 1, "re-list once when the disconnect ends");
    bt_jobs_step();
    CHECK(relists == 1, "a finished job re-lists only once");

    /* 2. a disconnect that times out still re-lists (the rows show the verified state) */
    reset(); h = next_h; bt_disconnect("AA:BB:CC:DD:EE:FF");
    result[h] = PROC_TIMED_OUT; bt_jobs_step();
    CHECK(relists == 1, "timed-out disconnect re-lists");

    /* 3. a cleanup disconnect (abandoned connect attempt) is only drained: no re-list */
    reset(); h = next_h; bt_disconnect_job("AA:BB:CC:DD:EE:FF", JOB_DRAIN);
    result[h] = PROC_COMPLETE; bt_jobs_step();
    CHECK(relists == 0, "drained cleanup disconnect does not re-list");

    /* Power-off abandons the radio generation, even if power is restored before the child exits. */
    for(int status = PROC_COMPLETE; status <= PROC_TIMED_OUT; status++){
        reset(); h = next_h; bt_disconnect(g_sel_mac);
        CHECK(bt_job_pending(g_sel_mac), "disconnect still occupies its job slot");
        scan_abort();
        result[h] = status; bt_jobs_step();
        CHECK(!bt_job_pending(g_sel_mac), "stale disconnect is drained");
        CHECK(relists == 0 && timers == 0, "disconnect ending after power-off cannot re-list");
    }

    /* 4. Connect from the details screen keeps its early re-list (frees the list during a long attempt) */
    reset(); g_info_connected = 0;
    tap();
    CHECK(connects == 1 && timers == 1, "connect still arms the early re-list");

    if(fails){ printf("bt_relist_test: %d FAILED\n", fails); return 1; }
    puts("HARNESS COMPLETE");
    return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='diskos-bt-relist-test-', dir=os.environ.get('TMPDIR')) as t:
    p = Path(t)
    (p / 'test.c').write_text(headers + job_ms + enum + (generation.group(0) if generation else '') +
                            jobs_struct + jobs + abort + disconnect + info_disc + tests)
    subprocess.run([os.environ.get('CC', 'cc'), '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-no-pie', '-pthread', str(p / 'test.c'), '-o', str(p / 'test')], check=True)
    r = subprocess.run([str(p / 'test')], capture_output=True, text=True, timeout=10)
    print(r.stdout, end=''); print(r.stderr, end='')
    lines = r.stdout.strip().splitlines()
    if r.returncode != 0 or not lines or lines[-1] != 'HARNESS COMPLETE':
        raise SystemExit('FAIL bt_relist_test harness')

print('COMPLETE bt_relist_test.py')   # last line: the runner requires it, so an early clean exit cannot pass
