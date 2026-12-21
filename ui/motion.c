/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Touch physics (see motion.h). */
#include "motion.h"
#include <math.h>
#include <stddef.h>

/* ---- velocity -------------------------------------------------------------------------------------------------- */

void motion_track_reset(motion_track_t *k){ k->head = 0; k->n = 0; }

void motion_track_add(motion_track_t *k, int64_t t_us, double x, double y){
    if(k->n){
        if(t_us < k->s[k->head].t_us) t_us = k->s[k->head].t_us;
        k->head = (k->head + 1) % MOTION_TRACK_LEN;
    }
    k->s[k->head] = (motion_sample_t){ t_us, x, y };
    if(k->n < MOTION_TRACK_LEN) k->n++;
}

static const motion_sample_t *nth(const motion_track_t *k, int i){   /* 0 = newest */
    return &k->s[(k->head - i + MOTION_TRACK_LEN) % MOTION_TRACK_LEN];
}

void motion_track_velocity(const motion_track_t *k, double *vx, double *vy){
    *vx = *vy = 0;
    if(k->n < 2) return;
    const motion_sample_t *nw = nth(k, 0);
    /* A still finger: every sample of the last 50 ms, and the one that was current when that window opened, lies
     * within 3 px of the newest (the lift) sample. */
    bool moved = false;
    for(int i = 1; i < k->n && !moved; i++){
        const motion_sample_t *s = nth(k, i);
        double dx = s->x - nw->x, dy = s->y - nw->y;
        moved = dx * dx + dy * dy > MOTION_STILL_PX * MOTION_STILL_PX;
        if(nw->t_us - s->t_us >= MOTION_STILL_US) break;
    }
    if(!moved) return;
    /* Least squares over the last 80 ms; times relative to the newest sample, positions relative to it too. */
    int n = 0;
    double st = 0, sx = 0, sy = 0;
    for(; n < k->n; n++){
        const motion_sample_t *s = nth(k, n);
        if(nw->t_us - s->t_us > MOTION_VEL_WINDOW_US) break;
        st += (double)(s->t_us - nw->t_us) * 1e-6; sx += s->x - nw->x; sy += s->y - nw->y;
    }
    double fx = 0, fy = 0;
    bool fit = false;
    if(n >= MOTION_VEL_MIN_FIT){
        double mt = st / n, mx = sx / n, my = sy / n, stt = 0, stx = 0, sty = 0;
        for(int i = 0; i < n; i++){
            const motion_sample_t *s = nth(k, i);
            double dt = (double)(s->t_us - nw->t_us) * 1e-6 - mt;
            stt += dt * dt; stx += dt * (s->x - nw->x - mx); sty += dt * (s->y - nw->y - my);
        }
        if(stt > 0){ fx = stx / stt; fy = sty / stt; fit = true; }
    }
    if(!fit){
        /* Two points: the newest and the oldest earlier sample at most 50 ms before it. */
        const motion_sample_t *o = NULL;
        for(int i = 1; i < k->n; i++){
            const motion_sample_t *s = nth(k, i);
            if(nw->t_us - s->t_us > MOTION_VEL_PAIR_US) break;
            if(s->t_us < nw->t_us) o = s;
        }
        if(!o) return;
        double dt = (double)(nw->t_us - o->t_us) * 1e-6;
        fx = (nw->x - o->x) / dt; fy = (nw->y - o->y) / dt;
    }
    double mag = sqrt(fx * fx + fy * fy);
    if(mag > MOTION_VEL_MAX){ fx *= MOTION_VEL_MAX / mag; fy *= MOTION_VEL_MAX / mag; }
    *vx = fx; *vy = fy;
}

/* ---- coast ----------------------------------------------------------------------------------------------------- */

double motion_decel_tau_ms(void){ return -1.0 / log(MOTION_DECEL_PER_MS); }
static double tau_s(void){ return motion_decel_tau_ms() / 1000.0; }

double motion_coast_distance(double v0){
    double a = fabs(v0);
    if(a < MOTION_COAST_MIN) return 0;
    double d = tau_s() * (a - MOTION_COAST_STOP);
    return v0 < 0 ? -d : d;
}

int64_t motion_coast_duration_us(double v0){
    double a = fabs(v0);
    if(a < MOTION_COAST_MIN) return 0;
    return (int64_t)llround(motion_decel_tau_ms() * 1000.0 * log(a / MOTION_COAST_STOP));
}

/* ---- rubber band ----------------------------------------------------------------------------------------------- */

double motion_rubber(double x, double d){
    if(!(d > 0)) return 0;
    double o = d * (1.0 - 1.0 / (1.0 + MOTION_RUBBER_C * fabs(x) / d));
    return x < 0 ? -o : o;
}

double motion_rubber_inv(double o, double d){
    if(!(d > 0)) return 0;
    double a = fabs(o);
    if(a >= d) return copysign(INFINITY, o);
    double x = d * a / (MOTION_RUBBER_C * (d - a));
    return o < 0 ? -x : x;
}

double motion_drag_position(double raw, double lo, double hi, double d){
    if(hi < lo) hi = lo;
    if(raw < lo) return lo - motion_rubber(lo - raw, d);
    if(raw > hi) return hi + motion_rubber(raw - hi, d);
    return raw;
}

/* ---- spring ---------------------------------------------------------------------------------------------------- */

double motion_spring_x(double x0, double v0, double t_s){
    const double w = MOTION_SPRING_W;
    return (x0 + (v0 + w * x0) * t_s) * exp(-w * t_s);
}

double motion_spring_v(double x0, double v0, double t_s){
    const double w = MOTION_SPRING_W;
    return (v0 - w * (v0 + w * x0) * t_s) * exp(-w * t_s);
}

int64_t motion_spring_settle_us(double x0, double v0){
    /* The last time abs(x) falls through the threshold. A critically damped spring has at most one turning point
     * (v = 0 at t = v0 / (w * (v0 + w * x0)), when positive); the search starts there only when the displacement at it
     * actually reaches the threshold, otherwise at 0, so a turning point far in the future that never shows does not
     * hold the motion open. Exponential search, then bisection, in whole microseconds. */
    const double w = MOTION_SPRING_W;
    const double b = v0 + w * x0;
    const double turn = b != 0.0 ? v0 / (w * b) : 0.0;
    double start = 0.0;

    if(turn > 0.0 && fabs(motion_spring_x(x0, v0, turn)) >= MOTION_SETTLE_PX)
        start = turn;
    else if(fabs(x0) < MOTION_SETTLE_PX)
        return 0;

    int64_t lo = (int64_t)floor(start * 1e6);
    int64_t hi = lo + 1;
    int64_t stride = 1;
    while(fabs(motion_spring_x(x0, v0, hi * 1e-6)) >= MOTION_SETTLE_PX){
        lo = hi;
        stride *= 2;
        hi += stride;
    }
    while(hi - lo > 1){
        int64_t mid = lo + (hi - lo) / 2;
        if(fabs(motion_spring_x(x0, v0, mid * 1e-6)) >= MOTION_SETTLE_PX)
            lo = mid;
        else
            hi = mid;
    }
    return hi;
}

/* ---- motion ---------------------------------------------------------------------------------------------------- */

static double cap(double v){ return v > MOTION_IMPACT_MAX ? MOTION_IMPACT_MAX : v < -MOTION_IMPACT_MAX ? -MOTION_IMPACT_MAX : v; }

static void set_idle(motion_t *m, int64_t t_us, double x){
    m->phase = MOTION_IDLE; m->t0_us = m->t_end_us = t_us; m->x0 = m->x = x; m->v0 = 0; m->bounce = false;
}

static void spring_start(motion_t *m, int64_t t_us, double x, double v, double rest){
    m->phase = MOTION_SPRING; m->t0_us = t_us; m->x0 = m->x = x; m->v0 = v; m->rest = rest; m->bounce = false;
    m->t_end_us = t_us + motion_spring_settle_us(x - rest, v);
}

static void coast_start(motion_t *m, int64_t t_us, double x, double v){
    double ts = tau_s(), xe = x + motion_coast_distance(v), bound = v > 0 ? m->hi : m->lo;
    m->phase = MOTION_COAST; m->t0_us = t_us; m->x0 = m->x = x; m->v0 = v;
    m->bounce = v > 0 ? xe > bound : xe < bound;
    if(m->bounce){
        /* x(t) = x + v * ts * (1 - exp(-t / ts)) reaches the bound where 1 - exp(-t / ts) = q, at speed v * (1 - q) */
        double q = (bound - x) / (v * ts);
        m->t_end_us = t_us + (int64_t)llround(-ts * log1p(-q) * 1e6);
        m->x_end = bound; m->v_end = v * (1.0 - q);
    } else {
        m->t_end_us = t_us + motion_coast_duration_us(v);
        m->x_end = xe; m->v_end = v < 0 ? -MOTION_COAST_STOP : MOTION_COAST_STOP;
    }
}

void motion_release(motion_t *m, int64_t t_us, double x, double v, double lo, double hi, bool snap){
    if(hi < lo) hi = lo;
    m->lo = lo; m->hi = hi; m->snap = snap;
    if(x < lo || x > hi){
        double rest = x < lo ? lo : hi;
        /* the release velocity as given: the design caps only a coast's impact (below) */
        if(snap) set_idle(m, t_us, rest); else spring_start(m, t_us, x, v, rest);
    } else if(fabs(v) >= MOTION_COAST_MIN){
        coast_start(m, t_us, x, v);
    } else {
        set_idle(m, t_us, x);
    }
}

void motion_spring_to(motion_t *m, int64_t t_us, double x, double v, double rest, bool snap){
    m->snap = snap; m->lo = m->hi = rest;
    if(snap) set_idle(m, t_us, rest); else spring_start(m, t_us, x, v, rest);
}

double motion_step(motion_t *m, int64_t t_us){
    if(t_us < m->t0_us) t_us = m->t0_us;
    for(;;){
        if(m->phase == MOTION_IDLE) return m->x = m->x0;
        double dt = (double)(t_us - m->t0_us) * 1e-6;
        if(t_us < m->t_end_us){
            if(m->phase == MOTION_COAST){
                double ts = tau_s();
                m->x = m->x0 + m->v0 * ts * (1.0 - exp(-dt / ts));
            } else {
                m->x = m->rest + motion_spring_x(m->x0 - m->rest, m->v0, dt);
            }
            return m->x;
        }
        /* The phase ended at t_end_us, at or before this step: continue from there. */
        if(m->phase == MOTION_COAST && m->bounce && !m->snap)
            spring_start(m, m->t_end_us, m->x_end, cap(m->v_end), m->x_end);
        else
            set_idle(m, m->t_end_us, m->phase == MOTION_COAST ? m->x_end : m->rest);
    }
}

bool motion_running(const motion_t *m){ return m->phase != MOTION_IDLE; }
void motion_cancel(motion_t *m){ set_idle(m, m->t0_us, m->x); }
