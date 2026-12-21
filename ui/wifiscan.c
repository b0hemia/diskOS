/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "wifiscan.h"

void wifiscan_start(wifiscan_t *s, uint32_t now){
    s->phase = WIFISCAN_FIRST; s->done = 0; s->start = now;
}
void wifiscan_event(wifiscan_t *s){
    if(s->phase == WIFISCAN_FIRST || s->phase == WIFISCAN_WAIT) s->done = 1;
}
void wifiscan_cancel(wifiscan_t *s){
    s->phase = WIFISCAN_IDLE; s->done = 0;
}
uint32_t wifiscan_due(const wifiscan_t *s){
    if(s->phase == WIFISCAN_RETRY) return s->start + WIFISCAN_RETRY_MS;
    if(s->done) return s->start;              /* already past: read now */
    return s->start + (s->phase == WIFISCAN_WAIT ? WIFISCAN_CAP_MS : WIFISCAN_FIRST_MS);
}
int wifiscan_tick(wifiscan_t *s, uint32_t now){
    if(s->phase == WIFISCAN_IDLE || (int32_t)(now - wifiscan_due(s)) < 0) return WIFISCAN_NONE;
    if(s->done || s->phase != WIFISCAN_FIRST ||
       (uint32_t)(now - s->start) >= WIFISCAN_CAP_MS) return WIFISCAN_FINAL;
    s->phase = WIFISCAN_WAIT;                  /* first timer, scan still running */
    return WIFISCAN_INTERIM;
}
void wifiscan_finish(wifiscan_t *s, uint32_t now, int success){
    if(success || s->phase == WIFISCAN_RETRY){
        wifiscan_cancel(s);
    } else {
        s->phase = WIFISCAN_RETRY;
        s->done = 0;
        s->start = now;
    }
}
int wifiscan_busy(const wifiscan_t *s){ return s->phase != WIFISCAN_IDLE; }
int wifiscan_placeholder(const wifiscan_t *s){ return s->phase == WIFISCAN_FIRST; }
