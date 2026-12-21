/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Frame trace behind the /usr/data/frame_trace flag (see frame_trace.h). Everything here runs only after ftrace_init
 * found the flag: the display's flush callback is wrapped and three display events are watched (refresh start as a
 * preprocess callback, so it runs before the theme's own), the touch indev is switched to its traced reader, a sleeping
 * dump thread is started, and SIGTERM/SIGINT/SIGHUP/SIGQUIT (when still at their default) hand the dump to that thread,
 * which writes it under the record lock and then applies the default action. The exit dump is final: a signal that
 * arrived during it takes its default action once the file is closed. Times are CLOCK_MONOTONIC ns; CPU work is
 * CLOCK_THREAD_CPUTIME_ID ns of the thread that refreshes.
 * Dump lines (fields "-" when empty):
 *   F refr render first last done cpu copy_cpu copy pan wait damage_px flushed_px bands carried mode n in_seq in_deq
 *     content content_id flags delivered_seq index
 *     in_seq/in_deq: the touch sample whose dispatch scrolled this frame's content (a SCROLL of that object that LVGL
 *     attributes to the touch indev, while a fresh sample was dispatched) when the frame still shows the position it
 *     left; delivered_seq: the newest sample handed to LVGL, a diagnostic only.
 *     flags: 1 contact down, 2 animation running, 4 LVGL scrolling, 8 in_seq set
 *   S seq ev_us deq x y down dropped content content_id
 *   L seq ev_us deq vx_ev vy_ev vx_deq vy_deq content content_id
 *     one per lift: the finger velocity (px/s, motion.c's estimator, the lift sample included) fitted on the kernel
 *     event times and, separately, on the dequeue times; which one is trustworthy on the Disc is for P0 to settle. The
 *     four velocities are "-" when the contact was not measured cleanly (reports dropped, or the mapping changed, since
 *     it went down), so a lost contact is not mistaken for a still finger.
 * A frame counts once, at the completion of its last band; a refresh with nothing to draw is not a frame; a refresh run
 * inside another keeps its own record at any depth (the header's skipped_frames counts frames drawn when no record
 * could be allocated). The 5 s stderr line gives render (render start -> last band completion) percentiles as 1 ms
 * bucket upper edges, or the window's maximum when the percentile is 127 ms or more. */
#include "frame_trace.h"
#include "disc_touch.h"
#include "motion.h"
#include "lvgl/src/display/lv_display_private.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FT_FRAMES  4096
#define FT_SAMPLES 8192
#define FT_LIFTS   1024
#define FT_NEST    4
#define FT_SUMMARY_NS 5000000000LL
#define FT_EMPTY INT64_MIN

enum { FT_DOWN = 1, FT_ANIM = 2, FT_SCROLL = 4, FT_INPUT = 8 };

typedef struct {
    int64_t refr, render, first, last, done, cpu, copy_cpu, copy, pan, wait, in_deq;
    int32_t damage, flushed, carried, content;
    uint32_t in_seq, content_id, delivered_seq, index;
    uint16_t bands;
    int8_t mode, n;
    uint8_t flags;
} ft_frame_t;

typedef struct {
    int64_t ev_us, deq;
    uint32_t seq, content_id;
    int32_t x, y, content;
    uint8_t down, dropped;
} ft_sample_t;

typedef struct {
    int64_t ev_us, deq, vx_ev, vy_ev, vx_deq, vy_deq;
    uint32_t seq, content_id;
    int32_t content;
    uint8_t fit_valid;
} ft_lift_t;

typedef struct { ft_frame_t f; int64_t cpu0; bool active; } ft_ctx_t;   /* one refresh, nested ones stacked */

static pthread_mutex_t records_lock = PTHREAD_MUTEX_INITIALIZER;   /* ring publication and every dump */
static int stop_pipe[2] = { -1, -1 };
static volatile sig_atomic_t trace_pid, stop_writer = -1;
enum { FT_FINAL = -1 };
static atomic_int stop_state = ATOMIC_VAR_INIT(0);
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal state must be lock-free");

static struct {
    ft_frame_t *frames;
    ft_sample_t *samples;
    ft_lift_t *lifts;
    motion_track_t track_ev, track_deq;
    bool track_down, fit_valid;
    uint64_t nframes, nsamples, nlifts;
    ft_ctx_t ctx[FT_NEST];
    int depth, overflow;
    lv_display_t *disp;
    lv_display_flush_cb_t flush;
    lv_indev_t *touch;
    ftrace_content_cb_t content;
    lv_obj_t *hooked;                   /* the object whose SCROLL events are watched */
    bool fresh, delivered_down;
    uint32_t seq, delivered_seq;
    uint32_t cand_seq, applied_seq;     /* the dispatch candidate and the pending visual change */
    int32_t watched_y, applied_position;
    lv_obj_t *applied_obj;
    uint64_t skipped_frames;            /* frames drawn while no context could be allocated */
    int64_t cand_deq, applied_deq;
    lv_obj_t *cand_obj;
    int32_t cand_scroll;
    int evclock, mode, n;
    char path[160];
    int64_t win_t0, win_cpu, win_copy;
    uint32_t win_frames, win_moving, win_max, win_hist[128];
    uint64_t win_samples;
} ft;

static int64_t ft_clock(clockid_t id){
    struct timespec t;
    clock_gettime(id, &t);
    return (int64_t)t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int32_t ft_content(lv_obj_t **obj){
    *obj = NULL;
    return ft.content ? ft.content(obj) : INT32_MIN;
}

static uint32_t ft_percentile(uint32_t num, uint32_t den){
    uint32_t sum = 0;
    for(uint32_t b = 0; b < 127; b++){
        sum += ft.win_hist[b];
        if((uint64_t)sum * den >= (uint64_t)ft.win_frames * num) return b + 1;
    }
    return ft.win_max;   /* 127 ms or more: the window's maximum is the bound */
}

static void ft_summary(const ft_frame_t *f){
    if(!ft.win_t0){ ft.win_t0 = f->refr; ft.win_samples = ft.nsamples; }
    uint32_t ms = (uint32_t)((f->done - f->render) / 1000000);
    ft.win_hist[ms < 127 ? ms : 127]++;
    if(ms > ft.win_max) ft.win_max = ms;
    ft.win_cpu += f->cpu; ft.win_copy += f->copy_cpu;
    ft.win_frames++;
    if(f->flags & (FT_DOWN | FT_ANIM | FT_SCROLL)) ft.win_moving++;
    if(f->done - ft.win_t0 < FT_SUMMARY_NS) return;
    fprintf(stderr, "FTRACE win_ms=%lld frames=%u moving=%u render_p50_ms=%u render_p95_ms=%u render_max_ms=%u "
            "cpu_avg_us=%lld copy_cpu_avg_us=%lld samples=%llu frames_lost=%llu\n",
            (long long)((f->done - ft.win_t0) / 1000000), ft.win_frames, ft.win_moving, ft_percentile(1, 2),
            ft_percentile(19, 20), ft.win_max, (long long)(ft.win_cpu / ft.win_frames / 1000),
            (long long)(ft.win_copy / ft.win_frames / 1000), (unsigned long long)(ft.nsamples - ft.win_samples),
            (unsigned long long)(ft.nframes > FT_FRAMES ? ft.nframes - FT_FRAMES : 0));
    ft.win_t0 = 0; ft.win_cpu = ft.win_copy = 0; ft.win_frames = ft.win_moving = ft.win_max = 0;
    memset(ft.win_hist, 0, sizeof ft.win_hist);
}

typedef struct ft_extra {
    ft_ctx_t ctx;
    struct ft_extra *previous;
} ft_extra_t;

static ft_extra_t *extra;

static ft_ctx_t *ft_top(void)
{
    if (ft.overflow) return NULL;
    if (extra) return &extra->ctx;
    return ft.depth ? &ft.ctx[ft.depth - 1] : NULL;
}

static ft_ctx_t *ft_push(void)
{
    if (ft.overflow) {
        ft.overflow++;
        return NULL;
    }
    if (ft.depth < FT_NEST) return &ft.ctx[ft.depth++];

    ft_extra_t *node = malloc(sizeof *node);
    if (!node) {
        ft.overflow = 1;
        return NULL;
    }
    node->previous = extra;
    extra = node;
    return &node->ctx;
}

static void ft_pop(void)
{
    if (ft.overflow) {
        ft.overflow--;
    } else if (extra) {
        ft_extra_t *node = extra;
        extra = node->previous;
        free(node);
    } else if (ft.depth) {
        ft.depth--;
    }
}

static void ft_flush(lv_display_t *d, const lv_area_t *a, uint8_t *px){
    if (ft.overflow) {
        bool last = lv_display_flush_is_last(d);
        ft.flush(d, a, px);
        if (last) {
            ft.applied_seq = 0;
            pthread_mutex_lock(&records_lock);
            ft.skipped_frames++;
            pthread_mutex_unlock(&records_lock);
        }
        return;
    }
    ft_ctx_t *c = ft_top();
    if(!c || !c->active || !c->f.render){ ft.flush(d, a, px); return; }
    ft_frame_t *f = &c->f;
    bool last = lv_display_flush_is_last(d);
    int64_t t0 = ft_clock(CLOCK_MONOTONIC), c0 = ft_clock(CLOCK_THREAD_CPUTIME_ID);
    if(!f->first) f->first = t0;
    if(last) f->last = t0;
    f->bands++;
    f->flushed += (int32_t)lv_area_get_size(a);
    ft.flush(d, a, px);
    int64_t t1 = ft_clock(CLOCK_MONOTONIC), c1 = ft_clock(CLOCK_THREAD_CPUTIME_ID);
    f->copy += t1 - t0; f->copy_cpu += c1 - c0;
    if(!last) return;
    f->done = t1; f->cpu = c1 - c->cpu0;
    lv_obj_t *obj;
    f->content = ft_content(&obj);
    f->content_id = (uint32_t)(uintptr_t)obj;
    f->in_seq = 0; f->in_deq = 0; f->flags &= ~FT_INPUT;
    if (ft.applied_seq && obj && obj == ft.applied_obj &&
        f->content == ft.applied_position) {
        f->in_seq = ft.applied_seq;
        f->in_deq = ft.applied_deq;
        f->flags |= FT_INPUT;
    }
    ft.applied_seq = 0;
    c->active = false;   /* the context stays until its REFR_READY */
    pthread_mutex_lock(&records_lock);
    f->index = (uint32_t)(ft.nframes + 1);
    ft.frames[ft.nframes % FT_FRAMES] = *f;
    ft.nframes++;
    pthread_mutex_unlock(&records_lock);
    ft_summary(f);
}

static void ft_display_event(lv_event_t *e){
    lv_event_code_t code = lv_event_get_code(e);
    if(code == LV_EVENT_REFR_START){
        ft_ctx_t *c = ft_push(); if (!c) return;
        memset(c, 0, sizeof *c);
        ft_frame_t *f = &c->f;
        f->refr = ft_clock(CLOCK_MONOTONIC); c->cpu0 = ft_clock(CLOCK_THREAD_CPUTIME_ID);
        f->pan = f->wait = FT_EMPTY; f->carried = -1;
        f->mode = (int8_t)ft.mode; f->n = (int8_t)ft.n;
        f->delivered_seq = ft.delivered_seq;
        f->flags = (ft.delivered_down ? FT_DOWN : 0) | (lv_anim_count_running() ? FT_ANIM : 0) |
                   (ft.touch && lv_indev_get_scroll_obj(ft.touch) ? FT_SCROLL : 0);
        c->active = true;
    } else if(code == LV_EVENT_RENDER_START){
        ft_ctx_t *c = ft_top();
        if(!c) return;
        c->f.render = ft_clock(CLOCK_MONOTONIC);
        int64_t px = 0;
        for(uint32_t i = 0; i < ft.disp->inv_p; i++)
            if(!ft.disp->inv_area_joined[i]) px += lv_area_get_size(&ft.disp->inv_areas[i]);
        c->f.damage = (int32_t)(px < INT32_MAX ? px : INT32_MAX);
    } else if(code == LV_EVENT_REFR_READY){
        ft_pop();   /* nothing drawn: no frame */
    }
}

/* A SCROLL of the watched object that LVGL attributes to the touch indev (lv_obj_scroll_by_raw_from), during the
 * dispatch of a fresh sample, is that sample's visual change; any later change of the offset supersedes it. */
static void ft_obj_event(lv_event_t *e)
{
    lv_obj_t *o = lv_event_get_target(e);
    if (o != ft.hooked || o != lv_event_get_current_target(e)) return;

    if (lv_event_get_code(e) == LV_EVENT_DELETE) {
        ft.hooked = NULL;
        ft.cand_obj = NULL;
        ft.cand_seq = 0;
        ft.applied_seq = 0;
        return;
    }

    int32_t y = lv_obj_get_scroll_y(o);
    if (y == ft.watched_y) return;
    ft.watched_y = y;
    ft.applied_seq = 0;

    if (!ft.cand_seq || o != ft.cand_obj || !ft.touch ||
        lv_event_get_param(e) != ft.touch || y == ft.cand_scroll)
        return;

    ft.applied_seq = ft.cand_seq;
    ft.applied_deq = ft.cand_deq;
    ft.applied_obj = o;
    ft.applied_position = -y;
}

static void ft_watch(lv_obj_t *o){
    if(o == ft.hooked) return;
    if(ft.hooked) lv_obj_remove_event_cb_with_user_data(ft.hooked, ft_obj_event, &ft);
    ft.hooked = o;
    ft.applied_seq = 0;
    if(o){
        ft.watched_y = lv_obj_get_scroll_y(o);
        lv_obj_add_event_cb(o, ft_obj_event, LV_EVENT_SCROLL | LV_EVENT_PREPROCESS, &ft);
        lv_obj_add_event_cb(o, ft_obj_event, LV_EVENT_DELETE, &ft);
    }
}

void ftrace_touch_sample(int64_t ev_sec, int64_t ev_usec, int32_t x, int32_t y, bool down, bool dropped){
    if(!ft.samples) return;
    ft_sample_t s = { ev_sec * 1000000 + ev_usec, ft_clock(CLOCK_MONOTONIC), ++ft.seq, 0, x, y, 0, down, dropped };
    lv_obj_t *obj;
    s.content = ft_content(&obj);
    s.content_id = (uint32_t)(uintptr_t)obj;
    ft.fresh = true;
    bool is_lift = !down && ft.track_down;
    ft_lift_t lift = {0};
    if(down && !ft.track_down){   /* a new contact: measured cleanly unless it follows lost reports */
        motion_track_reset(&ft.track_ev); motion_track_reset(&ft.track_deq);
        ft.fit_valid = !dropped;
    }
    if(down || ft.track_down){
        motion_track_add(&ft.track_ev, s.ev_us, x, y);
        motion_track_add(&ft.track_deq, s.deq / 1000, x, y);
    }
    if (is_lift) {
        double vx, vy, wx, wy;
        motion_track_velocity(&ft.track_ev, &vx, &vy);
        motion_track_velocity(&ft.track_deq, &wx, &wy);
        lift = (ft_lift_t){
            s.ev_us, s.deq, llround(vx), llround(vy), llround(wx), llround(wy),
            s.seq, s.content_id, s.content, ft.fit_valid
        };
    }
    ft.track_down = down;

    pthread_mutex_lock(&records_lock);
    ft.samples[ft.nsamples % FT_SAMPLES] = s;
    ft.nsamples++;
    if (is_lift) {
        ft.lifts[ft.nlifts % FT_LIFTS] = lift;
        ft.nlifts++;
    }
    pthread_mutex_unlock(&records_lock);
}

/* Reports were lost or the coordinate mapping changed: the current contact's history is not one trace. */
void ftrace_touch_discontinuity(void)
{
    motion_track_reset(&ft.track_ev);
    motion_track_reset(&ft.track_deq);
    ft.fit_valid = false;
}

/* End of a read: LVGL now dispatches the returned state. A read with no new sample has no candidate. */
void ftrace_touch_delivered(void){
    if(!ft.samples) return;
    ft.cand_seq = 0;
    if(!ft.fresh || !ft.nsamples) return;
    ft.fresh = false;
    const ft_sample_t *s = &ft.samples[(ft.nsamples - 1) % FT_SAMPLES];
    ft.delivered_seq = s->seq; ft.delivered_down = s->down;
    lv_obj_t *obj;
    ft_content(&obj);
    ft_watch(obj);
    if(!obj) return;
    ft.cand_seq = s->seq; ft.cand_deq = s->deq; ft.cand_obj = obj; ft.cand_scroll = lv_obj_get_scroll_y(obj);
}

void ftrace_motion_applied(lv_obj_t *object, int32_t position, uint32_t sequence)
{
    if(!ft.samples || !sequence || sequence > ft.seq) return;
    unsigned age = ft.seq - sequence;
    if(age >= FT_SAMPLES || age >= ft.nsamples) return;
    const ft_sample_t *sample = &ft.samples[(ft.nsamples - 1 - age) % FT_SAMPLES];
    ft.applied_seq = sample->seq;
    ft.applied_deq = sample->deq;
    ft.applied_obj = object;
    ft.applied_position = position;
}

void ftrace_scroll_applied(lv_obj_t *list, uint32_t sequence)
{
    if(!ft.samples) return;
    ft_watch(list);
    ftrace_motion_applied(list, -lv_obj_get_scroll_y(list), sequence);
}

void ftrace_set_content_cb(ftrace_content_cb_t cb){ ft.content = cb; }
int32_t ftrace_scroll_position(lv_obj_t *o, lv_obj_t **obj){ *obj = o; return o ? -lv_obj_get_scroll_y(o) : INT32_MIN; }
void ftrace_frame_pan(int64_t ns){ ft_ctx_t *c = ft_top(); if(c) c->f.pan = ns; }
void ftrace_frame_wait(int64_t ns){ ft_ctx_t *c = ft_top(); if(c) c->f.wait = ns; }
void ftrace_frame_carried(int32_t bytes){ ft_ctx_t *c = ft_top(); if(c) c->f.carried = bytes; }
void ftrace_set_mode(int mode, int n){ ft.mode = mode; ft.n = n; }

/* Dump writer (called with records_lock held). */
typedef struct { int fd; bool err; size_t n; char b[4096]; } ft_out_t;
static void out_flush(ft_out_t *o){
    for(size_t off = 0; off < o->n && !o->err;){
        ssize_t w = write(o->fd, o->b + off, o->n - off);
        if(w > 0) off += (size_t)w;
        else if(w < 0 && errno == EINTR) continue;
        else o->err = true;
    }
    o->n = 0;
}
static void out_s(ft_out_t *o, const char *s){
    while(*s){ if(o->n == sizeof o->b) out_flush(o); o->b[o->n++] = *s++; }
}
static void out_i(ft_out_t *o, int64_t v, bool empty){
    char t[24]; int i = sizeof t; uint64_t u = v < 0 ? 0 - (uint64_t)v : (uint64_t)v;
    t[--i] = 0;
    if(empty){ out_s(o, " -"); return; }
    do t[--i] = (char)('0' + u % 10); while(u /= 10);
    if(v < 0) t[--i] = '-';
    t[--i] = ' ';
    out_s(o, t + i);
}

static int ft_write(void){
    if(!ft.frames) return -1;
    ft_out_t o = { open(ft.path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644), false, 0, {0} };
    if(o.fd < 0) return -1;
    uint64_t nf = ft.nframes, ns = ft.nsamples, nl = ft.nlifts;
    uint64_t f0 = nf > FT_FRAMES  ? nf - FT_FRAMES  : 0;
    uint64_t s0 = ns > FT_SAMPLES ? ns - FT_SAMPLES : 0;
    uint64_t l0 = nl > FT_LIFTS   ? nl - FT_LIFTS   : 0;
    out_s(&o, "# diskOS frame trace v1\n# pid"); out_i(&o, trace_pid, false);
    out_s(&o, " frames"); out_i(&o, (int64_t)nf, false); out_s(&o, " frames_lost"); out_i(&o, (int64_t)f0, false);
    out_s(&o, " skipped_frames"); out_i(&o, (int64_t)ft.skipped_frames, false);
    out_s(&o, " samples"); out_i(&o, (int64_t)ns, false); out_s(&o, " samples_lost"); out_i(&o, (int64_t)s0, false);
    out_s(&o, " lifts"); out_i(&o, (int64_t)nl, false); out_s(&o, " lifts_lost"); out_i(&o, (int64_t)l0, false);
    out_s(&o, " touch_clock"); out_i(&o, ft.evclock, ft.evclock > 0);
    out_s(&o, "\n# F refr render first last done cpu copy_cpu copy pan wait damage_px flushed_px bands carried mode n"
              " in_seq in_deq content content_id flags delivered_seq index\n"
              "# S seq ev_us deq x y down dropped content content_id\n"
              "# L seq ev_us deq vx_ev vy_ev vx_deq vy_deq content content_id\n");
    for(uint64_t i = f0; i < nf; i++){
        const ft_frame_t *f = &ft.frames[i % FT_FRAMES];
        out_s(&o, "F");
        out_i(&o, f->refr, false); out_i(&o, f->render, false); out_i(&o, f->first, false); out_i(&o, f->last, false);
        out_i(&o, f->done, false); out_i(&o, f->cpu, false); out_i(&o, f->copy_cpu, false); out_i(&o, f->copy, false);
        out_i(&o, f->pan, f->pan == FT_EMPTY); out_i(&o, f->wait, f->wait == FT_EMPTY);
        out_i(&o, f->damage, false); out_i(&o, f->flushed, false); out_i(&o, f->bands, false);
        out_i(&o, f->carried, f->carried < 0); out_i(&o, f->mode, f->mode < 0); out_i(&o, f->n, f->n < 0);
        out_i(&o, f->in_seq, !f->in_seq); out_i(&o, f->in_deq, !f->in_seq);
        out_i(&o, f->content, f->content == INT32_MIN); out_i(&o, f->content_id, f->content == INT32_MIN);
        out_i(&o, f->flags, false); out_i(&o, f->delivered_seq, !f->delivered_seq); out_i(&o, f->index, false);
        out_s(&o, "\n");
    }
    for(uint64_t i = s0; i < ns; i++){
        const ft_sample_t *s = &ft.samples[i % FT_SAMPLES];
        out_s(&o, "S");
        out_i(&o, s->seq, false); out_i(&o, s->ev_us, false); out_i(&o, s->deq, false); out_i(&o, s->x, false);
        out_i(&o, s->y, false); out_i(&o, s->down, false); out_i(&o, s->dropped, false);
        out_i(&o, s->content, s->content == INT32_MIN); out_i(&o, s->content_id, s->content == INT32_MIN);
        out_s(&o, "\n");
    }
    for(uint64_t i = l0; i < nl; i++){
        const ft_lift_t *l = &ft.lifts[i % FT_LIFTS];
        out_s(&o, "L");
        out_i(&o, l->seq, false); out_i(&o, l->ev_us, false); out_i(&o, l->deq, false);
        out_i(&o, l->vx_ev, !l->fit_valid); out_i(&o, l->vy_ev, !l->fit_valid);
        out_i(&o, l->vx_deq, !l->fit_valid); out_i(&o, l->vy_deq, !l->fit_valid);
        out_i(&o, l->content, l->content == INT32_MIN); out_i(&o, l->content_id, l->content == INT32_MIN);
        out_s(&o, "\n");
    }
    out_flush(&o);
    int close_result = close(o.fd);
    return o.err || close_result != 0 ? -1 : 0;
}

static void default_signal(int sig){
    struct sigaction sa = { .sa_handler = SIG_DFL };
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, NULL);
    sigset_t one;
    sigemptyset(&one);
    sigaddset(&one, sig);
    sigprocmask(SIG_UNBLOCK, &one, NULL);
    raise(sig);
}

/* Async-signal-safe: in the tracing process the first request only posts the signal to the dump thread; once the
 * final dump is done (or in a forked child that has not exec'd) the default action runs at once. */
static void ft_signal(int sig)
{
    int saved = errno;
    int expected = 0;

    if (getpid() != trace_pid) {
        default_signal(sig);
    } else if (atomic_compare_exchange_strong(&stop_state, &expected, sig)) {
        unsigned char value = (unsigned char)sig;
        ssize_t n;
        do {
            n = write(stop_writer, &value, sizeof value);
        } while (n < 0 && errno == EINTR);
    } else if (expected == FT_FINAL) {
        default_signal(sig);
    }

    errno = saved;
}

static void *dump_on_stop(void *unused){
    (void)unused;
    unsigned char sig;
    ssize_t n;
    do n = read(stop_pipe[0], &sig, sizeof sig); while(n < 0 && errno == EINTR);
    if(n == sizeof sig){
        pthread_mutex_lock(&records_lock);
        if (atomic_load(&stop_state) != FT_FINAL) {
            (void)ft_write();
            atomic_store(&stop_state, FT_FINAL);
            default_signal(sig);
        }
        pthread_mutex_unlock(&records_lock);
    }
    return NULL;
}

int ftrace_dump(void)
{
    if (getpid() != trace_pid || !ft.frames) return -1;
    pthread_mutex_lock(&records_lock);
    int rc = atomic_load(&stop_state) == FT_FINAL ? -1 : ft_write();
    pthread_mutex_unlock(&records_lock);
    return rc;
}

static void ft_atexit(void)
{
    if (getpid() != trace_pid) return;
    pthread_mutex_lock(&records_lock);
    (void)ft_write();
    int sig = atomic_exchange(&stop_state, FT_FINAL);
    if (sig > 0) default_signal(sig);
    pthread_mutex_unlock(&records_lock);
}

bool ftrace_init(lv_display_t *disp, lv_indev_t *touch, const char *flag, const char *dir){
    if(!disp || !flag || !dir || access(flag, F_OK) != 0) return false;
    if(ft.frames) return true;
    int len = snprintf(ft.path, sizeof ft.path, "%s/frame_trace.%d.txt", dir, (int)getpid());
    ft.frames = calloc(FT_FRAMES, sizeof *ft.frames);
    ft.samples = calloc(FT_SAMPLES, sizeof *ft.samples);
    ft.lifts = calloc(FT_LIFTS, sizeof *ft.lifts);
    pthread_t th;
    bool ok = len > 0 && (size_t)len < sizeof ft.path && ft.frames && ft.samples && ft.lifts && disp->flush_cb &&
              pipe2(stop_pipe, O_CLOEXEC) == 0;
    if(ok && fcntl(stop_pipe[1], F_SETFL, O_NONBLOCK) != 0) ok = false;
    if(ok){ trace_pid = getpid(); stop_writer = stop_pipe[1]; }
    if(ok && pthread_create(&th, NULL, dump_on_stop, NULL) != 0) ok = false;
    if(!ok){
        if(stop_pipe[0] >= 0){ close(stop_pipe[0]); close(stop_pipe[1]); stop_pipe[0] = stop_pipe[1] = -1; }
        free(ft.frames); free(ft.samples); free(ft.lifts); ft.frames = NULL; ft.samples = NULL; ft.lifts = NULL;
        fprintf(stderr, "frame trace: not started\n");
        return false;
    }
    pthread_detach(th);
    ft.disp = disp; ft.flush = disp->flush_cb; ft.mode = ft.n = -1;
    int evclock = 1;
    lv_display_set_flush_cb(disp, ft_flush);
    lv_display_add_event_cb(disp, ft_display_event, LV_EVENT_REFR_START | LV_EVENT_PREPROCESS, NULL);
    lv_display_add_event_cb(disp, ft_display_event, LV_EVENT_RENDER_START, NULL);
    lv_display_add_event_cb(disp, ft_display_event, LV_EVENT_REFR_READY, NULL);
#if LV_USE_EVDEV
    if(touch){ ft.touch = touch; evclock = disc_touch_trace(touch); }
#else
    (void)touch;
#endif
    pthread_mutex_lock(&records_lock);
    ft.evclock = evclock;
    pthread_mutex_unlock(&records_lock);
    static const int sigs[] = { SIGTERM, SIGINT, SIGHUP, SIGQUIT };
    for(size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++){
        struct sigaction old, sa;
        if(sigaction(sigs[i], NULL, &old) != 0 || (old.sa_flags & SA_SIGINFO) || old.sa_handler != SIG_DFL) continue;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = ft_signal;
        sa.sa_flags = SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(sigs[i], &sa, NULL);
    }
    atexit(ft_atexit);
    fprintf(stderr, "frame trace ON: %d frames, %d samples in RAM, dump %s, touch clock %d\n",
            FT_FRAMES, FT_SAMPLES, ft.path, ft.evclock);
    return true;
}
