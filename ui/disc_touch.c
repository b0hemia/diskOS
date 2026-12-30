/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "disc_touch.h"

#if LV_USE_EVDEV
#include "frame_trace.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#if defined(__mips__)
/* The Disc's evdev records are 16 bytes with type at offset 8. Older Linux headers built against time64 musl
 * would shift the fields, and touch would read garbage. */
_Static_assert(sizeof(struct input_event) == 16 && offsetof(struct input_event, type) == 8,
               "Disc evdev requires 16-byte input_event; use time64-aware Linux UAPI headers");
#endif

typedef struct {
    int fd;
    bool swap;
    bool trace_dropped;     /* traced reader only: the next sample follows a SYN_DROPPED (in the padding after swap,
                               so the size and the offsets the ordinary reader uses stay as they were) */
    int x0, y0, x1, y1;
    lv_point_t raw, reported, origin;
    bool down, report_down;
    bool dropping, wait_up;
    bool release_cancelled;
    bool frame_managed, frame_released, failed;
    int32_t travel;
    int64_t contact_start_us;
    int64_t last_contact_us;
    bool monotonic, pending, remapped;
    int64_t batch_us;
    int clock_error;
    disc_touch_sample_t sample;
    lv_indev_data_t delivered;
    void (*finish)(void);
    void (*filter)(lv_indev_t *, lv_indev_data_t *, bool);
} disc_touch_t;

static lv_point_t mapped(lv_indev_t *in, const disc_touch_t *s, lv_point_t raw){
    lv_display_t *d = lv_indev_get_display(in);
    int x = lv_display_get_offset_x(d);
    int y = lv_display_get_offset_y(d);
    int right = x + lv_display_get_horizontal_resolution(d) - 1;
    int bottom = y + lv_display_get_vertical_resolution(d) - 1;
    return (lv_point_t){
        lv_map(s->swap ? raw.y : raw.x, s->x0, s->x1, x, right),
        lv_map(s->swap ? raw.x : raw.y, s->y0, s->y1, y, bottom)
    };
}

static int64_t monotonic_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void request_monotonic(disc_touch_t *s)
{
    int clk = CLOCK_MONOTONIC;
    s->monotonic = ioctl(s->fd, EVIOCSCLOCKID, &clk) == 0;
    s->clock_error = s->monotonic ? 0 : -errno;
}

/* The kernel leaves out a position that did not change, also for a program that has just opened the screen. */
static void last_position(disc_touch_t *s)
{
    int slot[2] = {ABS_MT_POSITION_X, -1};
    if(ioctl(s->fd, EVIOCGMTSLOTS(sizeof slot), slot) == 0)
        s->raw.x = slot[1];
    slot[0] = ABS_MT_POSITION_Y;
    if(ioctl(s->fd, EVIOCGMTSLOTS(sizeof slot), slot) == 0)
        s->raw.y = slot[1];
}

static void recover_drop(disc_touch_t *s)
{
    int slot[2] = {ABS_MT_TRACKING_ID, -1};
    unsigned char keys[KEY_MAX / 8 + 1] = {0};

    s->down = false;
    s->wait_up = true;
    if(ioctl(s->fd, EVIOCGMTSLOTS(sizeof slot), slot) == 0){
        s->wait_up = slot[1] != -1;
        last_position(s);
    } else if(ioctl(s->fd, EVIOCGKEY(sizeof keys), keys) == 0){
        s->wait_up = (keys[BTN_TOUCH / 8] & (1u << (BTN_TOUCH % 8))) != 0;
    }
}

static inline __attribute__((always_inline)) void report(lv_indev_t *in, disc_touch_t *s){
    s->reported = s->raw;
    lv_point_t p = mapped(in, s, s->reported);
    if(s->down && !s->report_down){
        s->origin = p;
        s->travel = lv_indev_get_state(in) == LV_INDEV_STATE_PRESSED
                  ? INT32_MAX : 0;
    } else if(s->report_down){
        int32_t dx = LV_ABS(p.x - s->origin.x);
        int32_t dy = LV_ABS(p.y - s->origin.y);
        s->travel = LV_MAX(s->travel, LV_MAX(dx, dy));
    }
    s->report_down = s->down;
}

static void retire_reader(lv_indev_t *in, disc_touch_t *s)
{
    close(s->fd);
    s->fd = -1;
    lv_indev_set_mode(in, LV_INDEV_MODE_EVENT);
}

/* One parser for ordered delivery and the unregistered (coalescing) reader.
 * The traced callback also records the unmodified kernel timestamps. */
static inline __attribute__((always_inline)) void touch_read_body(lv_indev_t *in, lv_indev_data_t *data,
                                                                    const bool traced){
    disc_touch_t *s = lv_indev_get_driver_data(in);
    const bool stream = s->finish != NULL;
    if(stream && s->pending){
        s->pending = false;
        s->finish();
    }
    s->release_cancelled = false;
    s->sample.real = false;
    if(s->frame_released || s->fd < 0 || s->failed){
        /* LVGL initialized the point to the last delivered position. */
        data->state = LV_INDEV_STATE_RELEASED;
        if(traced) ftrace_touch_delivered();
        return;
    }

    const bool was_down = s->report_down;
    bool interrupted = s->remapped, lifted = false;
    s->remapped = false;
    struct input_event e;
    for(;;){
        ssize_t n = read(s->fd, &e, sizeof e);
        if(n < 0 && errno == EINTR) continue;
        if(n != sizeof e){
            s->batch_us = 0;
            if(n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)){
                /* evdev delivers whole records. A short record is a stream fault. */
                s->failed = true;
                s->dropping = false;
                s->down = false;
                s->wait_up = true;
                s->raw = s->reported;
                s->travel = INT32_MAX;
                s->last_contact_us = -1;
                if(was_down){
                    lv_indev_wait_release(in);
                    interrupted = true;
                }
                report(in, s);
                if(!stream) retire_reader(in, s);
            }
            break;
        }

        if(e.type == EV_SYN && e.code == SYN_DROPPED){
            interrupted = true;
            s->down = s->report_down = false;
            s->raw = s->reported;
            s->dropping = true;
            s->wait_up = true;
            s->travel = INT32_MAX;
            s->last_contact_us = -1;
            if(traced){ s->trace_dropped = true; ftrace_touch_discontinuity(); }
            if(was_down) lv_indev_wait_release(in);
            if(stream || was_down) break;
            continue;
        }
        if(s->dropping){
            if(e.type == EV_SYN && e.code == SYN_REPORT){
                s->dropping = false;
                recover_drop(s);
            }
            continue;
        }

        bool tracking = e.type == EV_ABS && e.code == ABS_MT_TRACKING_ID;
        bool button = e.type == EV_KEY && (e.code == BTN_TOUCH || e.code == BTN_MOUSE);
        if((tracking && e.value == -1) || (button && e.value == 0)){
            s->down = false;
            s->wait_up = false;
        } else if((tracking && e.value == 0) || (button && e.value == 1)){
            s->down = !s->wait_up;
        } else if(e.type == EV_ABS){
            if(e.code == ABS_MT_POSITION_X || e.code == ABS_X) s->raw.x = e.value;
            if(e.code == ABS_MT_POSITION_Y || e.code == ABS_Y) s->raw.y = e.value;
        } else if(e.type == EV_SYN && e.code == SYN_REPORT){
            int64_t report_us = (int64_t)e.input_event_sec * 1000000
                              + e.input_event_usec;
            int64_t contact_us = report_us;
            bool rejected = false;
            if(stream){
                if(!s->batch_us) s->batch_us = monotonic_us();

                int64_t t = report_us;
                if(!s->monotonic || t <= 0 || t < s->sample.time_us ||
                   (t > s->batch_us && t > monotonic_us())){
                    t = s->batch_us;
                    rejected = s->monotonic;
                }
                if(t < s->sample.time_us) t = s->sample.time_us;

                s->sample = (disc_touch_sample_t){t, s->sample.sequence + 1, true};
                report_us = t;
                /* Clock fallback still permits measuring a contact on the original
                 * clock. Only the interval, never that time origin, reaches gestures. */
                if(s->monotonic) contact_us = report_us;
            }
            if(s->down != s->report_down){
                if(s->down) s->contact_start_us = contact_us;
                else {
                    s->last_contact_us = contact_us - s->contact_start_us;
                    lifted = true;
                }
            }
            if(lifted && s->down) interrupted = true;
            report(in, s);
            if(traced){
                lv_point_t p = mapped(in, s, s->reported);
                if(rejected) ftrace_touch_discontinuity();
                ftrace_touch_sample(e.input_event_sec, e.input_event_usec, p.x, p.y, s->report_down,
                                    s->trace_dropped || rejected);
                s->trace_dropped = false;
            }
            if(stream || (was_down && lifted)) break;
        }
    }

    s->release_cancelled = interrupted && was_down && !s->report_down;
    s->frame_released = s->frame_managed && was_down && !s->report_down;
    data->continue_reading = stream && (s->sample.real || interrupted) && !s->frame_released && !s->failed;
    data->point = mapped(in, s, s->reported);
    data->state = s->report_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    if(s->filter && (!stream || s->sample.real || interrupted))
        s->filter(in, data, interrupted);
    if(stream){
        s->pending = s->sample.real || interrupted;
        if(s->pending) s->delivered = *data;
        else {
            data->point = s->delivered.point;
            data->state = s->delivered.state;
        }
    }
    if(traced) ftrace_touch_delivered();
}

static void touch_read(lv_indev_t *in, lv_indev_data_t *data){ touch_read_body(in, data, false); }
static void touch_read_traced(lv_indev_t *in, lv_indev_data_t *data){ touch_read_body(in, data, true); }

static bool is_disc_touch(lv_indev_t *in){
    if(!in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return false;
    lv_indev_read_cb_t cb = lv_indev_get_read_cb(in);
    return cb == touch_read || cb == touch_read_traced;
}

void disc_touch_begin_frame(lv_indev_t *in)
{
    if(!is_disc_touch(in)) return;
    disc_touch_t *s = lv_indev_get_driver_data(in);
    s->frame_managed = true;
    if(s->frame_released) s->batch_us = 0;
    s->frame_released = false;
}

int disc_touch_deferred_fd(lv_indev_t *in)
{
    if(!is_disc_touch(in)) return -1;
    disc_touch_t *s = lv_indev_get_driver_data(in);
    return s->frame_released ? s->fd : -1;
}

bool disc_touch_release_cancelled(lv_indev_t *in)
{
    if(!is_disc_touch(in)) return false;
    disc_touch_t *s = lv_indev_get_driver_data(in);
    return s->release_cancelled;
}

bool disc_touch_live(lv_indev_t *in)
{
    if(!is_disc_touch(in)) return false;
    disc_touch_t *s = lv_indev_get_driver_data(in);
    return s->fd >= 0 && !s->failed;
}

void disc_touch_set_filter(lv_indev_t *in,
                           void (*filter)(lv_indev_t *, lv_indev_data_t *, bool))
{
    if(!is_disc_touch(in)) return;
    disc_touch_t *s = lv_indev_get_driver_data(in);
    s->filter = filter;
}

static void touch_deleted(lv_event_t *e){
    disc_touch_t *s = lv_event_get_user_data(e);
    if(s->fd >= 0) close(s->fd);
    free(s);
}

lv_indev_t *disc_touch_create(const char *path){
    int fd = open(path, O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if(fd < 0) return NULL;
    disc_touch_t *s = calloc(1, sizeof *s);
    if(!s){
        close(fd);
        return NULL;
    }
    lv_indev_t *in = lv_indev_create();
    if(!in){
        close(fd);
        free(s);
        return NULL;
    }
    s->fd = fd;
    last_position(s);
    lv_display_t *d = lv_indev_get_display(in);
    s->x1 = lv_display_get_horizontal_resolution(d) - 1;
    s->y1 = lv_display_get_vertical_resolution(d) - 1;
    lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
    lv_indev_set_driver_data(in, s);
    lv_indev_set_read_cb(in, touch_read);
    lv_indev_add_event_cb(in, touch_deleted, LV_EVENT_DELETE, s);
    return in;
}

void disc_touch_configure(lv_indev_t *in, bool swap,
                          int x0, int y0, int x1, int y1){
    disc_touch_t *s = lv_indev_get_driver_data(in);
    if(s->swap != swap || s->x0 != x0 || s->y0 != y0 || s->x1 != x1 || s->y1 != y1){
        if(s->finish && s->report_down) s->remapped = true;
        if(lv_indev_get_read_cb(in) == touch_read_traced) ftrace_touch_discontinuity();
    }
    s->swap = swap;
    s->x0 = x0;
    s->y0 = y0;
    s->x1 = x1;
    s->y1 = y1;
    if(s->report_down) s->travel = INT32_MAX;
}

int disc_touch_trace(lv_indev_t *in){
    if(!is_disc_touch(in)) return -EINVAL;
    disc_touch_t *s = lv_indev_get_driver_data(in);
    if(!s->finish) request_monotonic(s);
    lv_indev_set_read_cb(in, touch_read_traced);
    return s->clock_error;
}

void disc_touch_stream(lv_indev_t *in, void (*finish)(void))
{
    if(!is_disc_touch(in)) return;
    disc_touch_t *s = lv_indev_get_driver_data(in);
    s->finish = finish;
    request_monotonic(s);
}

disc_touch_sample_t disc_touch_sample(lv_indev_t *in)
{
    if(!is_disc_touch(in)) return (disc_touch_sample_t){0};
    disc_touch_t *s = lv_indev_get_driver_data(in);
    return s->sample;
}

void disc_touch_finish(lv_indev_t *in)
{
    if(!is_disc_touch(in)) return;
    disc_touch_t *s = lv_indev_get_driver_data(in);
    if(s->pending){
        s->pending = false;
        s->finish();
    }
    if(s->failed && s->fd >= 0) retire_reader(in, s);
}

void disc_touch_read(lv_indev_t *in)
{
    if(!is_disc_touch(in)) return;
    disc_touch_t *s = lv_indev_get_driver_data(in);
    do {
        s->sample.real = false;
        lv_indev_read(in);
        bool again = s->pending;
        disc_touch_finish(in);
        if(!again || s->frame_released || s->fd < 0 ||
           lv_indev_get_mode(in) != LV_INDEV_MODE_EVENT) break;
    } while(true);
}

int32_t disc_touch_press_travel(lv_indev_t *in){
    if(!is_disc_touch(in)) return 0;
    disc_touch_t *s = lv_indev_get_driver_data(in);
    return s->travel;
}

bool disc_touch_press_origin(lv_indev_t *in, lv_point_t *out)
{
    if(!is_disc_touch(in)) return false;
    disc_touch_t *s = lv_indev_get_driver_data(in);
    if(!s->report_down) return false;
    *out = s->origin;
    return true;
}

bool disc_touch_lift_timed_out(lv_indev_t *in, uint32_t limit_ms)
{
    if(!is_disc_touch(in)) return false;
    disc_touch_t *s = lv_indev_get_driver_data(in);
    return s->last_contact_us < 0 ||
           s->last_contact_us >= (int64_t)limit_ms * 1000;
}
#endif
