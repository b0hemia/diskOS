/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "touch_scroll.h"
#include "frame_clock.h"
#include "frame_trace.h"
#include "motion.h"
#include "lvgl/src/indev/lv_indev_private.h"
#include "lvgl/src/core/lv_obj_scroll_private.h"
#include <math.h>
#include <stdlib.h>

static struct {
    lv_obj_t *list;
    lv_indev_t *indev;
    double from, position;
    motion_t motion;
    int64_t last_step_us;
    uint32_t sequence;
    bool dragging, watching, paused, resuming;
} scroll;
static lv_obj_t *chain_boundary;
static lv_obj_flag_t chain_flags;

static void list_deleted(lv_event_t *event)
{
    if(lv_event_get_target(event) == scroll.list)
        scroll = (typeof(scroll)){0};
}

#define TOUCH_LIST_ADOPTED LV_OBJ_FLAG_WIDGET_1
#define TOUCH_LIST_ARMED LV_OBJ_FLAG_WIDGET_2

void touch_scroll_attach(lv_obj_t *list)
{
    lv_obj_add_flag(list, TOUCH_LIST_ADOPTED);
    lv_obj_remove_flag(list, LV_OBJ_FLAG_SCROLL_MOMENTUM);
}

static bool adopted(lv_obj_t *obj)
{
    return lv_obj_get_class(obj) == &lv_obj_class &&
           lv_obj_has_flag(obj, TOUCH_LIST_ADOPTED) &&
           lv_obj_has_flag(obj, LV_OBJ_FLAG_SCROLLABLE) &&
           lv_obj_get_scroll_dir(obj) == LV_DIR_VER &&
           lv_obj_get_scroll_snap_y(obj) == LV_SCROLL_SNAP_NONE;
}

void touch_scroll_arm_list(lv_obj_t *list)
{
    if(list) lv_obj_add_flag(list, TOUCH_LIST_ARMED);
}

bool touch_scroll_list_armed(lv_obj_t *list)
{
    return list && lv_obj_is_valid(list) &&
           lv_obj_has_flag(list, TOUCH_LIST_ARMED);
}

void touch_scroll_model_reset(lv_obj_t *list)
{
    if(!list) return;
    lv_obj_remove_flag(list, TOUCH_LIST_ARMED);
    if(scroll.list == list) touch_scroll_cancel();
}

lv_obj_t *touch_scroll_hit(lv_indev_t *in, lv_point_t point)
{
    lv_display_t *display = lv_indev_get_display(in);
    lv_obj_t *layers[] = {lv_display_get_layer_sys(display), lv_display_get_layer_top(display),
                          lv_display_get_screen_active(display), lv_display_get_layer_bottom(display)};
    for(unsigned i = 0; i < sizeof layers / sizeof layers[0]; i++){
        lv_obj_t *hit = lv_indev_search_obj(layers[i], &point);
        if(hit) return hit;
    }
    return NULL;
}

static void chain_deleted(lv_event_t *event)
{
    (void)event;
    chain_boundary = NULL;
}

void touch_scroll_restore_chain(void)
{
    if(!chain_boundary) return;
    lv_obj_add_flag(chain_boundary, chain_flags);
    lv_obj_remove_event_cb_with_user_data(chain_boundary, chain_deleted, NULL);
    chain_boundary = NULL;
}

lv_obj_t *touch_scroll_candidate(lv_obj_t *hit, bool *native_control)
{
    lv_obj_t *child = NULL;
    bool native = *native_control;
    for(lv_obj_t *obj = hit; obj; child = obj, obj = lv_obj_get_parent(obj)){
        if(adopted(obj)){
            if(!native){
                touch_scroll_arm_list(obj);
                return obj;
            }
            *native_control = true;
            if(child){
                chain_flags = 0;
                if(lv_obj_has_flag(child, LV_OBJ_FLAG_SCROLL_CHAIN_HOR)) chain_flags |= LV_OBJ_FLAG_SCROLL_CHAIN_HOR;
                if(lv_obj_has_flag(child, LV_OBJ_FLAG_SCROLL_CHAIN_VER)) chain_flags |= LV_OBJ_FLAG_SCROLL_CHAIN_VER;
                if(chain_flags){
                    chain_boundary = child;
                    lv_obj_add_event_cb(child, chain_deleted, LV_EVENT_DELETE, NULL);
                    lv_obj_remove_flag(child, chain_flags);
                }
            }
            return NULL;
        }
        lv_dir_t dir = lv_obj_get_scroll_dir(obj);
        if(lv_obj_has_flag(obj, LV_OBJ_FLAG_SCROLLABLE) &&
           (((dir & LV_DIR_VER) && (lv_obj_get_scroll_top(obj) > 0 || lv_obj_get_scroll_bottom(obj) > 0 ||
                                  lv_obj_get_scroll_snap_y(obj) != LV_SCROLL_SNAP_NONE)) ||
            ((dir & LV_DIR_HOR) && (lv_obj_get_scroll_left(obj) > 0 || lv_obj_get_scroll_right(obj) > 0 ||
                                  lv_obj_get_scroll_snap_x(obj) != LV_SCROLL_SNAP_NONE))))
            native = true;
    }
    return NULL;
}

bool touch_scroll_can_claim(int dx, int dy)
{
    return abs(dy) >= TOUCH_SCROLL_LIMIT && abs(dy) > 2 * abs(dx);
}

bool touch_scroll_hold(int dx, int dy)
{
    return abs(dy) >= TOUCH_SCROLL_LIMIT || abs(dx) >= TOUCH_SCROLL_LIMIT;
}

static double lower_bound(lv_obj_t *list)
{
    return -LV_MAX(0, lv_obj_get_scroll_top(list) + lv_obj_get_scroll_bottom(list));
}

static void write_position(double position)
{
    lv_obj_t *list = scroll.list;
    int dy = lv_obj_get_scroll_y(list) + (int)lround(position);
    if(dy == 0) return;
    if(lv_obj_scroll_by_raw(list, 0, dy) == LV_RESULT_INVALID){
        if(scroll.list == list) scroll = (typeof(scroll)){0};
        return;
    }
    if(scroll.list == list && scroll.sequence){
        ftrace_scroll_applied(list, scroll.sequence);
        if(!scroll.dragging) scroll.sequence = 0;
    }
}

static void scroll_end(void)
{
    lv_obj_t *list = scroll.list;
    lv_indev_t *in = scroll.indev;
    if(scroll.watching) lv_obj_remove_event_cb_with_user_data(list, list_deleted, NULL);
    scroll = (typeof(scroll)){0};
    if(list) lv_obj_send_event(list, LV_EVENT_SCROLL_END, in);
}

bool touch_scroll_begin(lv_obj_t *list, lv_indev_t *in)
{
    if(!list || !lv_obj_is_valid(list)) return false;
    if(scroll.paused){
        touch_scroll_cancel();
        if(!lv_obj_is_valid(list)) return false;
    }
    lv_indev_wait_release(in);
    if(in->pointer.act_obj) lv_obj_remove_state(in->pointer.act_obj, LV_STATE_PRESSED);
    scroll.list = list;
    scroll.indev = in;
    scroll.dragging = true;
    scroll.watching = true;
    lv_obj_add_event_cb(list, list_deleted, LV_EVENT_DELETE, NULL);
    if(lv_obj_send_event(list, LV_EVENT_SCROLL_BEGIN, NULL) == LV_RESULT_INVALID ||
       scroll.list != list) return false;
    /* Same destination deletes a pending programmatic Y animation. */
    lv_obj_scroll_to_y(list, lv_obj_get_scroll_y(list), LV_ANIM_OFF);
    if(scroll.list != list) return false;
    scroll.from = scroll.position = -lv_obj_get_scroll_y(list);
    frame_clock_activity();
    return true;
}

void touch_scroll_drag(double travel, uint32_t sequence)
{
    if(!scroll.dragging) return;
    double position = motion_drag_position(scroll.from + travel, lower_bound(scroll.list), 0,
                                           lv_obj_get_height(scroll.list));
    scroll.sequence = sequence;
    if(position == scroll.position) return;
    scroll.position = position;
    frame_clock_activity();
}

void touch_scroll_lift(int64_t time_us, double velocity, bool snap, uint32_t sequence)
{
    if(!scroll.dragging) return;
    scroll.dragging = false;
    scroll.sequence = sequence;
    double lo = lower_bound(scroll.list);
    if(scroll.position < lo || scroll.position > 0){
        double d = lv_obj_get_height(scroll.list);
        double pull = motion_rubber_inv(scroll.position < lo ? scroll.position - lo : scroll.position, d);
        double scale = 1.0 + MOTION_RUBBER_C * fabs(pull) / d;
        velocity *= MOTION_RUBBER_C / (scale * scale);
    }
    motion_release(&scroll.motion, time_us, scroll.position, velocity, lo, 0, snap);
    scroll.last_step_us = time_us;
    frame_clock_activity();
}

void touch_scroll_step(int64_t time_us)
{
    if(!scroll.list || (scroll.paused && !scroll.resuming)) return;
    if(scroll.resuming){
        int64_t paused_us = LV_MAX(0, time_us - scroll.last_step_us);
        scroll.motion.t0_us += paused_us;
        scroll.motion.t_end_us += paused_us;
        scroll.paused = scroll.resuming = false;
    }
    scroll.last_step_us = time_us;
    double position = scroll.dragging ? scroll.position : motion_step(&scroll.motion, time_us);
    write_position(position);
    if(scroll.list && !scroll.dragging && !motion_running(&scroll.motion)) scroll_end();
}

void touch_scroll_cancel(void)
{
    if(!scroll.list) return;
    scroll.sequence = 0;
    double position = -lv_obj_get_scroll_y(scroll.list);
    double bounded = LV_CLAMP(lower_bound(scroll.list), position, 0);
    write_position(bounded);
    scroll_end();
}

bool touch_scroll_pause(lv_obj_t *list)
{
    if(!list || scroll.list != list || scroll.dragging || !motion_running(&scroll.motion)) return false;
    scroll.paused = true;
    scroll.resuming = false;
    return true;
}

void touch_scroll_resume(void)
{
    if(!scroll.paused) return;
    scroll.resuming = true;
    frame_clock_activity();
}

bool touch_scroll_running(void){ return scroll.list && !scroll.dragging && (!scroll.paused || scroll.resuming); }
lv_obj_t *touch_scroll_target(void){ return scroll.list; }
