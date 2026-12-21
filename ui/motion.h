/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Touch physics shared by the scroll engine, rim, Quick Settings sheet, interactive Back and Cover Flow.
 * Pure C: no LVGL, no clock reads, no global state, so the host tests drive it with exact times.
 * Units: times are int64 microseconds on one monotonic base, positions are px, velocities px/s. Every position is a
 * closed-form function of time since its phase started, so a motion ends in the same place at any frame cadence.
 * The constants are starting values, to be tuned on the Disc. */
#ifndef MOTION_H
#define MOTION_H
#include <stdbool.h>
#include <stdint.h>

/* Velocity from the sample stream */
#define MOTION_VEL_WINDOW_US  80000     /* least-squares slope over the samples of the last 80 ms ... */
#define MOTION_VEL_MIN_FIT    3         /* ... when there are at least 3 of them, */
#define MOTION_VEL_PAIR_US    50000     /* else the two-point slope over at most 50 ms */
#define MOTION_STILL_US       50000     /* zero when the finger stayed within 3 px for the last 50 ms */
#define MOTION_STILL_PX       3.0
#define MOTION_VEL_MAX        4000.0    /* clamp of the velocity's magnitude */
#define MOTION_TRACK_LEN      32

/* Coast (iOS-like: v(t) = v0 * 0.998^t_ms, tau = -1/ln(0.998) = 499.5 ms) */
#define MOTION_DECEL_PER_MS   0.998
#define MOTION_COAST_MIN      150.0     /* no coast below this release speed */
#define MOTION_COAST_STOP     20.0      /* the coast ends where its speed falls to this */

/* Rubber band: shown o = d * (1 - 1 / (1 + c * x / d)) for x px of travel past a bound, d = viewport height */
#define MOTION_RUBBER_C       0.55

/* Spring (critically damped): x(t) = (x0 + (v0 + w * x0) * t) * exp(-w * t) */
#define MOTION_SPRING_W       18.0      /* rad/s */
#define MOTION_SETTLE_PX      0.5       /* settled once the displacement stays below this */
#define MOTION_IMPACT_MAX     1500.0    /* speed cap for a coast impact handed to the spring */

typedef struct { int64_t t_us; double x, y; } motion_sample_t;
typedef struct { motion_sample_t s[MOTION_TRACK_LEN]; int head, n; } motion_track_t;

void motion_track_reset(motion_track_t *k);
/* Adds one sample (the lift sample too). A time older than the newest sample is taken as the newest's time. */
void motion_track_add(motion_track_t *k, int64_t t_us, double x, double y);
/* Velocity at the newest sample, px/s; 0 with fewer than two usable samples or a still finger. */
void motion_track_velocity(const motion_track_t *k, double *vx, double *vy);

double motion_decel_tau_ms(void);
double motion_coast_distance(double v0);        /* signed px to the cutoff; 0 below MOTION_COAST_MIN */
int64_t motion_coast_duration_us(double v0);    /* time to the cutoff; 0 below MOTION_COAST_MIN */

double motion_rubber(double x, double d);       /* signed overscroll shown for signed travel x past a bound */
double motion_rubber_inv(double o, double d);   /* travel that shows overscroll o; +-INFINITY when abs(o) >= d */
/* Displayed position for an unbounded drag position raw in [lo, hi] with the rubber band past either end. */
double motion_drag_position(double raw, double lo, double hi, double d);

double motion_spring_x(double x0, double v0, double t_s);   /* displacement from the rest position */
double motion_spring_v(double x0, double v0, double t_s);
int64_t motion_spring_settle_us(double x0, double v0);      /* last threshold crossing: abs(x) < MOTION_SETTLE_PX after */

typedef enum { MOTION_IDLE, MOTION_COAST, MOTION_SPRING } motion_phase_t;
typedef struct {
    motion_phase_t phase;
    int64_t t0_us, t_end_us;    /* phase start and end */
    double x0, v0;              /* position and velocity at the phase start */
    double lo, hi;              /* valid range (a coast that reaches a bound hands over to the spring there) */
    double rest;                /* spring rest position */
    double x_end, v_end;        /* coast: position and velocity where it ends (cutoff or bound) */
    double x;                   /* position at the last motion_step */
    bool bounce;                /* coast: ends at a bound and hands its velocity to the spring */
    bool snap;                  /* animations off: springs end at once, a coast stops at the bound it reaches */
} motion_t;

/* Release (finger lift) at t_us at position x with velocity v: spring back when outside [lo, hi] (with v as given),
 * else coast when abs(v) >= MOTION_COAST_MIN (an impact at a bound is capped at MOTION_IMPACT_MAX), else idle. */
void motion_release(motion_t *m, int64_t t_us, double x, double v, double lo, double hi, bool snap);
/* Spring from x with velocity v to rest (the sheet, Back and Cover Flow settles); v is used as given. */
void motion_spring_to(motion_t *m, int64_t t_us, double x, double v, double rest, bool snap);
/* Position at t_us (not before the previous step); phase changes happen at their exact times inside the step. */
double motion_step(motion_t *m, int64_t t_us);
bool motion_running(const motion_t *m);
void motion_cancel(motion_t *m);   /* stop where the last step left it */

#endif
