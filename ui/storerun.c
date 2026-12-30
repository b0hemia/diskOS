/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* The App Store as a program of its own: a panel page, touch and the connection to diskOS around storeapp.c. It reads the
 * same settings and theme as diskOS and writes nothing; nothing else of diskOS is started here. */
#include "storerun.h"
#include "storeapp.h"
#include "storewire.h"
#include "config.h"
#include "controls.h"
#include "disc_touch.h"
#include "fb_pan.h"
#include "fontft.h"
#include "screens.h"
#include "sdio.h"
#include "theme.h"
#include "theme_kit.h"
#include "theme_selection.h"
#include "touch_scroll.h"
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <unistd.h>

static struct { int known, rotation, accent, dark, hide; } H;
static int g_leave, g_down, g_wait_up;      /* g_wait_up: the finger that woke the screen is still on it */

static void hello(char *line){
    if(H.known) return;                     /* diskOS sends nothing else before our answer */
    if(!wire_is(line, "diskos") || wire_int(line, "v") != STORE_WIRE) return;
    H.known = 1;
    H.rotation = (int)wire_int(line, "rotation");
    H.dark = wire_int(line, "dark") == 1;
    size_t n; const char *v = wire_find(line, "accent", &n); unsigned rgb = 0;
    H.accent = v && n == 6 && sscanf(v, "%6x", &rgb) == 1 ? (int)rgb : -1;
}
static void line_out(const char *line);
static void line_in(char *line){
    if(!wire_is(line, "screen")){ storeapp_line(line); return; }
    H.dark = wire_int(line, "dark") == 1;
    g_wait_up = g_down;
    if(wire_int(line, "hide") == 1){ H.hide = 1; line_out("hidden"); }
    else if(H.hide && wire_int(line, "hide") == 0){
        H.hide = 0;
        lv_obj_invalidate(lv_screen_active()); lv_obj_invalidate(lv_layer_top()); lv_obj_invalidate(lv_layer_sys());
        lv_refr_now(NULL);
        fbpan_app_show();
    }
}
static void line_out(const char *line){
    char s[128]; int n = snprintf(s, sizeof s, "%s\n", line);
    if(n >= (int)sizeof s || send(STORE_FD, s, (size_t)n, MSG_NOSIGNAL) != n) g_leave = 1;
}
static void leave(void){ g_leave = 1; }

static void read_done(void){}
static void touch_filter(lv_indev_t *in, lv_indev_data_t *data, bool interrupted){
    (void)in; (void)interrupted;
    g_down = data->state == LV_INDEV_STATE_PRESSED;
    if(!g_down) g_wait_up = 0;
    if(H.dark || H.hide || g_wait_up) data->state = LV_INDEV_STATE_RELEASED;
}
static void swiped(lv_event_t *e){
    lv_indev_t *in = lv_event_get_user_data(e); lv_point_t from;
    if(lv_indev_get_gesture_dir(in) != LV_DIR_RIGHT || !disc_touch_press_origin(in, &from) || from.x >= BACK_START_MAX_X) return;
    lv_indev_wait_release(in);
    storeapp_back();
}
static int card_is_ours(void){ return 1; }  /* diskOS holds it for us until we say "store" */

static int run(void){
    static wire_t in;
    struct pollfd p[2] = { { STORE_FD, POLLIN, 0 }, { -1, POLLIN, 0 } };
    while(!H.known) if(poll(p, 1, 3000) <= 0 || !wire_read(STORE_FD, &in, hello)) return 1;
    cfg_load();
    ctl_rot_set(H.rotation);
    lv_init();
    if(!fbpan_create_app("/dev/fb0")) return 1;
    fontft_init();
    if(theme_selection_get().source == THEME_CARD){ sd_io_init(card_is_ours); sd_io_resume(); }
    theme_init_reader();
    if(H.accent >= 0) ui_set_accent_config(1, H.accent);
    line_out("store\tv=1");
    kit_install();
    lv_indev_t *touch = disc_touch_create("/dev/input/event1");
    p[1].fd = open("/dev/input/event1", O_RDONLY | O_NONBLOCK | O_CLOEXEC);      /* wakes us; the reader has its own */
    if(!touch || p[1].fd < 0) return 1;     /* it could not be closed by touch */
    fbpan_bind_touch(touch);
    disc_touch_set_filter(touch, touch_filter);
    disc_touch_stream(touch, read_done);
    lv_indev_set_mode(touch, LV_INDEV_MODE_EVENT);
    lv_indev_set_scroll_limit(touch, TOUCH_SCROLL_LIMIT);
    lv_indev_add_event_cb(touch, swiped, LV_EVENT_GESTURE, touch);
    storeapp_start(line_out, leave);
    lv_refr_now(NULL);
    fbpan_app_show();
    while(!g_leave){
        uint32_t wait = H.hide ? 1000 : lv_timer_handler();   /* the only place it draws */
        if(poll(p, 2, wait > 1000 ? 1000 : (int)wait) <= 0) continue;
        if(p[1].revents){                   /* before the lines: a touch that wakes the screen was made while it was dark */
            char drop[1024];
            while(read(p[1].fd, drop, sizeof drop) == (ssize_t)sizeof drop);
            disc_touch_read(touch);
        }
        if(p[0].revents && !wire_read(STORE_FD, &in, line_in)) return 0;         /* diskOS is gone or done with us */
    }
    return 0;
}
int storerun_dispatch(char **argv, int *status){
    if(!argv[0] || strcmp(argv[0], STORE_ARGV0)) return 0;
    *status = run();
    return 1;
}
