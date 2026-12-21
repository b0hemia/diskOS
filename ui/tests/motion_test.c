/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Host tests for motion.c: velocity from noisy and coalesced report traces, the
 * still-finger rule, the rubber band's limits, coast distance and duration, frame-rate independence (cutoff and edge
 * times solved inside the frame), spring settle and bounce bounds, Animations off, and determinism. */
#include "motion.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(c, ...) do{ checks++; if(!(c)){ fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                          printf(__VA_ARGS__); printf("\n"); } }while(0)
#define NEAR(a, b, tol) (fabs((double)(a) - (double)(b)) <= (tol))

static uint32_t rng;
static uint32_t rnd(void){ rng = rng * 1664525u + 1013904223u; return rng >> 8; }
static double urand(double lo, double hi){ return lo + (hi - lo) * (rnd() / 16777216.0); }

static const double W = MOTION_SPRING_W, E = 2.718281828459045;

/* One fling: constant velocity (vx, vy) for 200 ms at hz, every report displaced by up to noise px in a random
 * direction, the lift report continuing the motion. Reports are read in batches of 2-3 (a late loop coalescing them).
 * stamp 0: each report keeps its kernel event time; stamp 1: dequeue time, a batch sharing the time of its last report
 * plus 1 ms (the design's weaker fallback when kernel times cannot be trusted). */
static void fling(motion_track_t *k, double hz, double vx, double vy, double noise, int stamp){
    motion_track_reset(k);
    int n = (int)(0.2 * hz) + 1;
    int64_t t[64]; double x[64], y[64];
    for(int i = 0; i < n; i++){
        double ts = i / hz;
        t[i] = (int64_t)llround(ts * 1e6) + 3000000;
        double r = noise * sqrt(urand(0, 1)), a = urand(0, 6.283185307179586);
        x[i] = 180 + vx * ts + r * cos(a);
        y[i] = 120 + vy * ts + r * sin(a);
    }
    for(int i = 0; i < n;){
        int b = 2 + (int)(rnd() % 2);
        if(i + b > n) b = n - i;
        int64_t ts = stamp ? t[i + b - 1] + 1000 : 0;
        for(int j = 0; j < b; j++) motion_track_add(k, stamp ? ts : t[i + j], x[i + j], y[i + j]);
        i += b;
    }
}

/* Bounded noise of n px moves a least-squares slope by at most n * sum|t - mean| / sum (t - mean)^2: for the 60 Hz
 * layout of the 80 ms window (5 reports) that is 72 px/s, so 5 % holds from about 1440 px/s; slower drags are checked
 * against that absolute bound instead. */
static void test_velocity(void){
    static const double hzs[] = { 60, 100, 125 };
    static const double vs[][2] = { { 0, 1500 }, { 0, -2500 }, { 1200, 900 }, { -3000, 0 }, { 0, 300 }, { 250, -150 } };
    motion_track_t k;
    for(int h = 0; h < 3; h++) for(int s = 0; s < 2; s++) for(int v = 0; v < 6; v++){
        double worst = 0, worst_abs = 0, speed = hypot(vs[v][0], vs[v][1]);
        for(int seed = 0; seed < 200; seed++){
            rng = 77u + (uint32_t)seed * 2654435761u + (uint32_t)(h * 31 + s * 7 + v);
            fling(&k, hzs[h], vs[v][0], vs[v][1], 2.0, s);
            double ex, ey; motion_track_velocity(&k, &ex, &ey);
            CHECK(isfinite(ex) && isfinite(ey), "non-finite velocity");
            double e = hypot(ex - vs[v][0], ey - vs[v][1]);
            if(e > worst_abs) worst_abs = e;
            if(e / speed > worst) worst = e / speed;
        }
        printf("velocity %3.0f Hz %-14s v=(%5.0f,%5.0f): worst error %5.2f %% (%5.1f px/s) over 200 noisy traces%s\n",
               hzs[h], s ? "dequeue time" : "kernel time", vs[v][0], vs[v][1], worst * 100, worst_abs,
               s ? " (fallback, information only)" : "");
        if(s) continue;
        if(speed >= 1500) CHECK(worst <= 0.05, "velocity error %.2f %% at %.0f Hz", worst * 100, hzs[h]);
        else CHECK(worst_abs <= 72.1, "slow drag error %.1f px/s at %.0f Hz", worst_abs, hzs[h]);
    }
    /* exact without noise, both stampings */
    rng = 1; fling(&k, 100, 0, 1500, 0, 0);
    double vx, vy; motion_track_velocity(&k, &vx, &vy);
    CHECK(NEAR(vy, 1500, 1e-6) && NEAR(vx, 0, 1e-6), "noiseless kernel fit %.9f", vy);

    /* reports sharing a time (a coalesced batch stamped at dequeue): the fit is the ordinary least-squares slope over
     * all samples in the 80 ms window, checked against a slope computed here */
    {
        static const double tt[] = { 0, 0, 0.010, 0.010, 0.010, 0.020, 0.020, 0.030 };
        static const double yy[] = { 0, 4, 9, 15, 18, 26, 29, 40 };
        motion_track_reset(&k);
        for(int i = 0; i < 8; i++) motion_track_add(&k, 7000000 + (int64_t)llround(tt[i] * 1e6), 50, 100 + yy[i]);
        double mt = 0, my = 0, num = 0, den = 0;
        for(int i = 0; i < 8; i++){ mt += tt[i] / 8; my += yy[i] / 8; }
        for(int i = 0; i < 8; i++){ num += (tt[i] - mt) * (yy[i] - my); den += (tt[i] - mt) * (tt[i] - mt); }
        motion_track_velocity(&k, &vx, &vy);
        CHECK(NEAR(vy, num / den, 1e-6) && vx == 0, "repeated-time fit %.6f, independent slope %.6f", vy, num / den);
    }

    /* the lift sample counts: a fling that speeds up on its last report shows it */
    motion_track_reset(&k);
    for(int i = 0; i < 10; i++) motion_track_add(&k, 1000000 + i * 10000, 100, 100 + 10.0 * i);
    double before; motion_track_velocity(&k, &vx, &before);
    motion_track_add(&k, 1000000 + 10 * 10000, 100, 100 + 90 + 30);
    motion_track_velocity(&k, &vx, &vy);
    CHECK(vy > before + 100, "lift sample ignored: %.1f vs %.1f", vy, before);
}

static void test_still_and_fallbacks(void){
    motion_track_t k; double vx, vy;
    /* moving for 150 ms, then held (reports with +-1 px jitter) for 50 ms, then lifted there: zero */
    rng = 5; motion_track_reset(&k);
    int64_t t = 2000000; double y = 100;
    for(int i = 0; i < 15; i++, t += 10000, y += 15) motion_track_add(&k, t, 180, y);
    double hold = y;
    for(int i = 0; i < 5; i++, t += 10000) motion_track_add(&k, t, 180 + urand(-1, 1), hold + urand(-1, 1));
    motion_track_add(&k, t, 180, hold);
    motion_track_velocity(&k, &vx, &vy);
    CHECK(vx == 0 && vy == 0, "held 50 ms with jitter: (%.1f, %.1f)", vx, vy);
    /* same, but the panel sends no reports while the finger rests: lift 60 ms after the last move */
    motion_track_reset(&k); t = 2000000; y = 100;
    for(int i = 0; i < 15; i++, t += 10000, y += 15) motion_track_add(&k, t, 180, y);
    motion_track_add(&k, t - 10000 + 60000, 180, y - 15);
    motion_track_velocity(&k, &vx, &vy);
    CHECK(vx == 0 && vy == 0, "held without reports: (%.1f, %.1f)", vx, vy);
    /* held only 30 ms: still moving inside the last 50 ms, so not zero */
    motion_track_reset(&k); t = 2000000; y = 100;
    for(int i = 0; i < 15; i++, t += 10000, y += 15) motion_track_add(&k, t, 180, y);
    for(int i = 0; i < 3; i++, t += 10000) motion_track_add(&k, t, 180, y - 15);
    motion_track_velocity(&k, &vx, &vy);
    CHECK(vy > 100, "held 30 ms gave %.1f", vy);
    /* a tap that moved 2 px: zero */
    motion_track_reset(&k);
    motion_track_add(&k, 0, 50, 50); motion_track_add(&k, 8000, 51, 51); motion_track_add(&k, 16000, 52, 50);
    motion_track_velocity(&k, &vx, &vy);
    CHECK(vx == 0 && vy == 0, "tap");
    /* two-point fallback within 50 ms; nothing from one sample, equal times or a pair 60 ms apart */
    motion_track_reset(&k);
    motion_track_add(&k, 0, 0, 0);
    motion_track_velocity(&k, &vx, &vy);
    CHECK(vx == 0 && vy == 0, "one sample");
    motion_track_add(&k, 20000, 0, 30);
    motion_track_velocity(&k, &vx, &vy);
    CHECK(NEAR(vy, 1500, 1e-9), "two-point %.6f", vy);
    motion_track_reset(&k);
    motion_track_add(&k, 5000, 0, 0); motion_track_add(&k, 5000, 0, 30);
    motion_track_velocity(&k, &vx, &vy);
    CHECK(vx == 0 && vy == 0, "equal times");
    motion_track_reset(&k);
    motion_track_add(&k, 0, 0, 0); motion_track_add(&k, 60000, 0, 90);
    motion_track_velocity(&k, &vx, &vy);
    CHECK(vx == 0 && vy == 0, "pair 60 ms apart");
    /* a time that runs backwards is taken as the newest time */
    motion_track_reset(&k);
    motion_track_add(&k, 10000, 0, 0); motion_track_add(&k, 20000, 0, 15); motion_track_add(&k, 15000, 0, 30);
    motion_track_velocity(&k, &vx, &vy);
    CHECK(isfinite(vy) && vy > 0, "backwards time %.1f", vy);
    /* the clamp keeps the direction */
    motion_track_reset(&k);
    for(int i = 0; i < 6; i++) motion_track_add(&k, i * 8000, 8000.0 * i * 0.008, -6000.0 * i * 0.008);
    motion_track_velocity(&k, &vx, &vy);
    CHECK(NEAR(hypot(vx, vy), MOTION_VEL_MAX, 1e-6) && NEAR(vx / vy, -8.0 / 6.0, 1e-9), "clamp (%.1f, %.1f)", vx, vy);
    /* the ring keeps the last MOTION_TRACK_LEN samples */
    motion_track_reset(&k);
    for(int i = 0; i < 100; i++) motion_track_add(&k, i * 8000, 0, i * 8.0);
    motion_track_velocity(&k, &vx, &vy);
    CHECK(k.n == MOTION_TRACK_LEN && NEAR(vy, 1000, 1e-6), "long trace %.3f", vy);
}

static void test_rubber(void){
    CHECK(NEAR(motion_rubber(100, 300), 46.48, 0.005), "rubber(100, 300) = %.4f", motion_rubber(100, 300));
    CHECK(NEAR(motion_rubber(-100, 300), -46.48, 0.005), "sign");
    CHECK(motion_rubber(0, 300) == 0 && motion_rubber(50, 0) == 0 && motion_rubber(50, -3) == 0, "zero cases");
    CHECK(NEAR(motion_rubber(0.001, 300) / 0.001, MOTION_RUBBER_C, 1e-5), "slope at the bound");
    double prev = 0;
    for(double x = 0.5; x < 1e7; x *= 1.5){
        double o = motion_rubber(x, 300);
        CHECK(o > prev && o < 300 && o < MOTION_RUBBER_C * x, "rubber(%.1f) = %.4f not in (prev, d) or above c*x", x, o);
        CHECK(NEAR(motion_rubber_inv(o, 300), x, 1e-6 * (x > 1 ? x : 1)) || x > 1e5, "inverse at %.1f", x);
        CHECK(motion_rubber(-x, 300) == -o, "odd");
        prev = o;
    }
    CHECK(motion_rubber_inv(300, 300) == INFINITY && motion_rubber_inv(-300, 300) == -INFINITY &&
          motion_rubber_inv(400, 300) == INFINITY, "the inverse has no finite value at or past d");
    {   /* inside the domain, closer to d than any clamp would allow: still the true inverse */
        double o = 300 - 3e-8, x = 300 * o / (MOTION_RUBBER_C * (300 - o)), got = motion_rubber_inv(o, 300);
        CHECK(fabs(got - x) <= 1e-6 * x, "inverse at d - 3e-8: %.9g, expected %.9g", got, x);
    }
    printf("rubber band d=300: 50 px -> %.2f, 100 -> %.2f, 300 -> %.2f, 1000 -> %.2f, 10000 -> %.2f\n",
           motion_rubber(50, 300), motion_rubber(100, 300), motion_rubber(300, 300), motion_rubber(1000, 300),
           motion_rubber(10000, 300));
    CHECK(motion_drag_position(150, 0, 900, 300) == 150, "in range");
    CHECK(NEAR(motion_drag_position(1000, 0, 900, 300), 946.48, 0.005), "past the end");
    CHECK(NEAR(motion_drag_position(-100, 0, 900, 300), -46.48, 0.005), "past the start");
    CHECK(motion_drag_position(900, 0, 900, 300) == 900 && motion_drag_position(0, 0, 900, 300) == 0, "at bounds");
    CHECK(NEAR(motion_drag_position(900.001, 0, 900, 300), 900, 0.001), "continuous");
    CHECK(NEAR(motion_drag_position(100, 0, -50, 300), motion_rubber(100, 300), 1e-9), "content shorter than view");
}

/* Steps a motion at a cadence (us; 0 = random 20-45 ms) until it ends; returns the final position. */
static double run(motion_t *m, int64_t t0, int64_t dt, double *pmax, double *pmin, int64_t *t_end){
    int64_t t = t0;
    double hi = -1e18, lo = 1e18, x = m->x;
    int guard = 0;
    while(motion_running(m) && guard++ < 100000){
        t += dt ? dt : 20000 + (int64_t)(rnd() % 25001);
        x = motion_step(m, t);
        if(x > hi) hi = x;
        if(x < lo) lo = x;
    }
    if(pmax) *pmax = hi;
    if(pmin) *pmin = lo;
    if(t_end) *t_end = m->t0_us;
    return x;
}

static void test_coast(void){
    double tau = motion_decel_tau_ms();
    CHECK(NEAR(tau, 499.4996, 0.0005), "tau %.6f", tau);
    CHECK(NEAR(motion_coast_distance(1000), 489.51, 0.005), "1000 px/s -> %.4f px", motion_coast_distance(1000));
    CHECK(NEAR(motion_coast_distance(-1000), -489.51, 0.005), "signed");
    CHECK(motion_coast_distance(149.99) == 0 && motion_coast_duration_us(149.99) == 0, "no coast below 150");
    CHECK(motion_coast_distance(150) > 0, "coast at 150");
    CHECK(NEAR(motion_coast_duration_us(1000), tau * 1000 * log(50.0), 1), "duration %lld",
          (long long)motion_coast_duration_us(1000));
    double pd = 0; int64_t pt = 0;
    for(double v = 150; v <= MOTION_VEL_MAX; v += 10){
        double d = motion_coast_distance(v); int64_t t = motion_coast_duration_us(v);
        CHECK(d > pd && t > pt && NEAR(d, tau / 1000 * (v - MOTION_COAST_STOP), 1e-9), "curve at %.0f", v);
        pd = d; pt = t;
    }
    printf("coast: v0 px/s -> distance px, duration ms:");
    for(double v = 150; v <= 4000; v *= 2) printf("  %.0f -> %.1f, %.0f", v, motion_coast_distance(v),
                                                     motion_coast_duration_us(v) / 1000.0);
    printf("  4000 -> %.1f, %.0f\n", motion_coast_distance(4000), motion_coast_duration_us(4000) / 1000.0);
    /* one fling of 1000 px/s, stepped at 60 Hz, 30 Hz and random 20-45 ms frames: the same end, 489.51 px away */
    static const int64_t cad[] = { 16667, 33333, 0, 0, 0 };
    double ends[5];
    for(int c = 0; c < 5; c++){
        rng = 1234u + (uint32_t)c;
        motion_t m; motion_release(&m, 5000000, 0, 1000, -1e6, 1e6, false);
        CHECK(m.phase == MOTION_COAST, "coast started");
        int64_t te;
        ends[c] = run(&m, 5000000, cad[c], NULL, NULL, &te);
        CHECK(NEAR(ends[c], 489.51, 1.0), "cadence %d ends at %.4f", c, ends[c]);
        CHECK(te == 5000000 + motion_coast_duration_us(1000), "cutoff inside the frame");
        CHECK(ends[c] == ends[0], "cadence %d end %.17g differs from %.17g", c, ends[c], ends[0]);
    }
    /* positions at shared times do not depend on the steps taken before */
    motion_t a, b;
    motion_release(&a, 0, 10, -2200, -1e6, 1e6, false);
    motion_release(&b, 0, 10, -2200, -1e6, 1e6, false);
    for(int64_t t = 16667; t < 3000000; t += 16667){
        double xa = motion_step(&a, t);
        if(t % 50001 == 0 || t % 33334 == 0 || t > 2900000){ double xb = motion_step(&b, t); CHECK(xa == xb, "t %lld", (long long)t); }
    }
    /* below the coast minimum the list stays where the finger left it */
    motion_t m; motion_release(&m, 0, 42, 149, 0, 1000, false);
    CHECK(!motion_running(&m) && motion_step(&m, 100000) == 42, "slow release");
}

static void test_spring_and_edges(void){
    /* from 60 px at rest: below 0.5 px by 400 ms, never past rest */
    int64_t st = motion_spring_settle_us(60, 0);
    CHECK(st > 370000 && st <= 400000, "settle from 60 px at %lld us", (long long)st);
    CHECK(fabs(motion_spring_x(60, 0, 0.4)) < 0.5, "x(400 ms) = %.4f", motion_spring_x(60, 0, 0.4));
    for(double t = 0; t < 3; t += 0.0005) CHECK(motion_spring_x(60, 0, t) >= 0, "crossed rest at %.4f", t);
    /* a turning point far in the future that never reaches the threshold does not hold the spring open: from 60 px at
     * -1080.001 px/s (v0 + w x0 = -0.001) the turn is 60000 s away but the spring is below 0.5 px by 266 ms */
    CHECK(motion_spring_settle_us(60, -1080.001) < 266000, "late settle %lld", (long long)motion_spring_settle_us(60, -1080.001));
    CHECK(motion_spring_settle_us(-60, 1080.001) < 266000, "late settle (reversed)");
    CHECK(motion_spring_settle_us(0.3, 0) == 0 && motion_spring_settle_us(0, 0) == 0, "already settled");
    for(double v0 = -1081; v0 <= -1079; v0 += 0.0625){   /* around b = 0 the settle time is continuous and short */
        int64_t s = motion_spring_settle_us(60, v0);
        CHECK(s > 200000 && s < 300000, "settle near b = 0: v0 %.4f -> %lld us", v0, (long long)s);
        CHECK(fabs(motion_spring_x(60, v0, s * 1e-6)) < MOTION_SETTLE_PX &&
              fabs(motion_spring_x(60, v0, (s - 1) * 1e-6)) >= MOTION_SETTLE_PX, "settle is the crossing at %.4f", v0);
    }
    printf("spring w=%.0f/s: 60 px settles below %.1f px at %.1f ms; peak bounce at %.0f px/s = %.3f px\n", W,
           MOTION_SETTLE_PX, st / 1000.0, MOTION_IMPACT_MAX, MOTION_IMPACT_MAX / (W * E));
    /* bounds over a grid: abs(x) <= abs(x0) + abs(v0)/(w e); no crossing unless moving toward rest faster than w*x0 */
    for(double x0 = -100; x0 <= 100; x0 += 12.5) for(double v0 = -3000; v0 <= 3000; v0 += 250){
        double bound = fabs(x0) + fabs(v0) / (W * E) + 1e-9;
        bool cross_ok = x0 * v0 < 0 && fabs(v0) > W * fabs(x0);
        int64_t settle = motion_spring_settle_us(x0, v0);
        for(double t = 0; t < 2.5; t += 0.001){
            double x = motion_spring_x(x0, v0, t);
            CHECK(fabs(x) <= bound, "x0 %.1f v0 %.0f t %.3f: %.4f beyond %.4f", x0, v0, t, x, bound);
            if(!cross_ok && x0 != 0) CHECK(x * x0 >= 0, "x0 %.1f v0 %.0f crossed rest at %.3f", x0, v0, t);
            if(t * 1e6 >= settle) CHECK(fabs(x) < MOTION_SETTLE_PX, "x0 %.1f v0 %.0f after settle", x0, v0);
        }
        double h = 1e-6, num = (motion_spring_x(x0, v0, 0.1 + h) - motion_spring_x(x0, v0, 0.1 - h)) / (2 * h);
        CHECK(NEAR(num, motion_spring_v(x0, v0, 0.1), 1e-3 * (1 + fabs(num))), "v(t) is dx/dt");
    }
    /* a coast reaching the end: impact speed capped, peak 30.66 px past the bound, rests on it, never back inside */
    static const int64_t cad[] = { 16667, 33333, 0, 0 };
    double ends[4];
    for(int c = 0; c < 4; c++){
        rng = 99u + (uint32_t)c;
        motion_t m; motion_release(&m, 0, 0, 3000, 0, 300, false);
        CHECK(m.bounce && m.phase == MOTION_COAST, "bounce planned");
        int64_t t_hit = m.t_end_us;
        double vh = m.v_end;
        double hi, lo; ends[c] = run(&m, 0, cad[c], &hi, &lo, NULL);
        CHECK(vh > MOTION_IMPACT_MAX, "impact %.1f above the cap", vh);
        CHECK(ends[c] == 300 && lo >= 0, "rests at %.6f", ends[c]);
        CHECK(hi <= 300 + MOTION_IMPACT_MAX / (W * E) + 1e-9, "peak %.4f", hi - 300);
        /* the exact peak, on a fine grid after the hit */
        motion_t f; motion_release(&f, 0, 0, 3000, 0, 300, false);
        double peak = 0, back = 1e9;
        for(int64_t t = 0; t < t_hit + 600000; t += 100){
            double x = motion_step(&f, t);
            if(x > peak) peak = x;
            if(t > t_hit && x < back) back = x;
        }
        CHECK(NEAR(peak - 300, 30.66, 0.01), "bounce peak %.4f", peak - 300);
        CHECK(back >= 300 - 1e-9, "went back inside: %.6f", back);
    }
    /* a sub-cap impact, from values computed here: 1000 px/s toward a bound 100 px away, both directions */
    for(int dir = -1; dir <= 1; dir += 2){
        double tau = -0.001 / log(0.998);
        int64_t t_hit = llround(-1e6 * tau * log1p(-100 / (1000 * tau)));
        double v_hit = 1000 - 100 / tau;
        motion_t s; motion_release(&s, 0, 0, dir * 1000.0, dir > 0 ? -1e6 : -100, dir > 0 ? 100 : 1e6, false);
        CHECK(s.bounce && s.t_end_us == t_hit && NEAR(s.v_end, dir * v_hit, 1e-6) && s.x_end == dir * 100.0,
              "sub-cap impact dir %d: t %lld (%lld) v %.6f (%.6f)", dir, (long long)s.t_end_us, (long long)t_hit,
              s.v_end, dir * v_hit);
        motion_step(&s, t_hit + 1);
        CHECK(s.phase == MOTION_SPRING && s.t0_us == t_hit && NEAR(s.v0, dir * v_hit, 1e-6), "handed over uncapped");
    }
    /* released past the end: springs back to it; a release while overscrolled keeps its velocity (the design caps only a
     * coast's impact), so a fast inward release overshoots at most abs(v0) / (w e) */
    motion_t m; motion_release(&m, 0, 340, 0, 0, 300, false);
    double hi, lo, end = run(&m, 0, 16667, &hi, &lo, NULL);
    CHECK(end == 300 && lo >= 300 && hi <= 340, "spring back %.4f [%.4f, %.4f]", end, lo, hi);
    motion_release(&m, 0, 340, -5000, 0, 300, false);
    CHECK(m.v0 == -5000, "release velocity as given");
    end = run(&m, 0, 1000, &hi, &lo, NULL);
    CHECK(end == 300 && lo >= 300 - 5000 / (W * E) - 1e-9, "inward overshoot %.4f", 300 - lo);
    motion_release(&m, 0, -25, 800, 0, 300, false);
    end = run(&m, 0, 16667, &hi, &lo, NULL);
    CHECK(end == 0 && m.phase == MOTION_IDLE, "start side %.4f", end);
    /* the sheet / Back settle uses the release velocity as given */
    motion_spring_to(&m, 0, 100, 2500, 360, false);
    CHECK(m.v0 == 2500, "spring_to keeps v");
    end = run(&m, 0, 16667, &hi, &lo, NULL);
    CHECK(end == 360, "spring_to rests at %.4f", end);
}

static void test_animations_off(void){
    motion_t m;
    motion_release(&m, 0, 340, 0, 0, 300, true);
    CHECK(!motion_running(&m) && motion_step(&m, 1) == 300, "overscroll snaps to the bound");
    motion_release(&m, 0, 0, 3000, 0, 300, true);
    CHECK(motion_running(&m) && m.phase == MOTION_COAST, "coasting stays with animations off");
    int64_t t_hit = m.t_end_us;
    double hi, lo, end = run(&m, 0, 16667, &hi, &lo, NULL);
    CHECK(end == 300 && hi <= 300, "a coast that reaches the end stops there (%.4f, max %.4f)", end, hi);
    CHECK(m.t0_us == t_hit, "stopped at the hit time");
    motion_release(&m, 0, 0, 1000, -1e6, 1e6, true);
    end = run(&m, 0, 33333, NULL, NULL, NULL);
    CHECK(NEAR(end, 489.51, 0.01), "free coast unchanged %.4f", end);
    motion_spring_to(&m, 0, 100, 2500, 360, true);
    CHECK(!motion_running(&m) && motion_step(&m, 5) == 360, "settle snaps");
}

static void test_determinism(void){
    double out[2][512];
    for(int r = 0; r < 2; r++){
        rng = 4242u; memset(out[r], 0, sizeof out[r]);
        motion_track_t k; fling(&k, 100, 0, -2600, 2.0, 1);
        double vx, vy; motion_track_velocity(&k, &vx, &vy);
        motion_t m; motion_release(&m, 0, 200, -vy, 0, 1500, false);
        int i = 0; int64_t t = 0;
        out[r][i++] = vy;
        while(motion_running(&m) && i < 512){ t += 20000 + (int64_t)(rnd() % 25001); out[r][i++] = motion_step(&m, t); }
        CHECK(!motion_running(&m), "ends");
    }
    CHECK(memcmp(out[0], out[1], sizeof out[0]) == 0, "two runs differ");
    motion_track_t k; rng = 3; fling(&k, 125, 700, -1900, 2, 0);
    double a1, b1, a2, b2; motion_track_velocity(&k, &a1, &b1); motion_track_velocity(&k, &a2, &b2);
    CHECK(a1 == a2 && b1 == b2, "velocity has no hidden state");
}

int main(void){
    test_velocity();
    test_still_and_fallbacks();
    test_rubber();
    test_coast();
    test_spring_and_edges();
    test_animations_off();
    test_determinism();
    printf("motion: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
