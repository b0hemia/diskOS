/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "touch_scroll.h"
#include "fwcaps.h"
#include "device_names_ui.h"
#include "i18n.h"
#include "procrun.h"
#include "ui_wake.h"
#include "radio_monitor.h"
#include "wifi.h"
#include "ipc.h"
#include "screens.h"
extern int ui_screen_backlight_on(void);
#include "theme.h"
#include "theme_kit.h"
#include "config.h"       /* cfg_get_int/cfg_set_int: persist the BT on/off intent */
#include "bt_codec_observe.h"
#include "bt_prepare.h"
#include "musicdb.h"
#include "modes.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>

/* Bluetooth settings (SCR_BT) + a details screen (SCR_BT_INFO).
 * The BT chip (BCM43438 / AP6212, 2.4GHz-only) sits on UART /dev/ttyS0. RE of the
 * stock mq_player (NOT BSA - bsa_server is dead code for the wrong chip) shows the
 * stock production stack is ALSO bluez, but it FIRST downloads the chip firmware
 * patch with `brcm_patchram_plus ... --patchram <BCM4343A1...hcd> /dev/ttyS0` @3Mbaud
 * to create a working hci0 - nothing attaches hci0 at boot (bcmdhd.ko only loads the
 * driver/GPIOs). Without that patchram step inquiry/scan is broken, which is why our
 * earlier bluez-only bring-up scanned poorly. bt_enable() now mirrors stock exactly:
 * patchram -> /usr/project/bluetoothd (a2dp,avrcp,source) -> hciconfig up/piscan/class
 * -> bluetoothctl agent. `bluetoothctl` drives scan/pair/connect; `bluealsa` is the
 * a2dp-source audio engine (SBC/LDAC).  Layout matches the Wi-Fi page (control row in the
 * centre band; the list carries on/scanning/empty state; connected checkmark row taps
 * through to details).  NOTE: routing the player's audio onto a connected BT
 * sink is the stock mq_player's job (it has bluealsa support) - building the
 * profile here is stage 1; confirm real headphone playback with the user. */

static lv_obj_t *g_sw, *g_list, *g_info_list;
static lv_timer_t *g_scan_timer;
static lv_timer_t *g_scanwait_timer;   /* bt_open's non-destructive "wait for adapter then scan" poll */
static uint32_t    g_scanwait_start;
static lv_timer_t *g_bt_autoroute_timer;
static int g_autoroute_wait;
static char g_sel_mac[20];     /* device selected for the details screen */
static char g_bt_autorouted[20];
/* ---- routing ownership ---- */
/* A connected sink is routed automatically, the last chosen one first. Held back are: every sink while an attempt runs;
 * a device the person disconnected or forgot, until that link has left the list; and a cancelled attempt, whose link
 * may still come up late, for BT_LATE_MS. A device that connects again later is a new link and is routed. */
#ifndef BT_LATE_MS
#define BT_LATE_MS 30000
#endif
static char g_route_auth[20];   /* last chosen device */
static int  g_route_wait;       /* an attempt runs */
static struct { char mac[20]; uint32_t at; int late, seen; } g_route_held[4];
static int bt_route_held(const char *mac){
    for(int i = 0; i < 4; i++) if(!strcmp(mac, g_route_held[i].mac)) return i + 1;
    return 0;
}
static void bt_route_own(const char *mac){
    int i = bt_route_held(mac);
    if(i) g_route_held[i - 1].mac[0] = 0;
    g_route_wait = 0;
    snprintf(g_route_auth, sizeof g_route_auth, "%s", mac);
}
static void bt_route_revoke(const char *mac, int late){
    int k = bt_route_held(mac) - 1;
    if(k < 0) for(int i = k = 0; i < 4; i++){   /* a free entry, else the oldest */
        if(!g_route_held[i].mac[0]){ k = i; break; }
        if((int32_t)(g_route_held[i].at - g_route_held[k].at) < 0) k = i;
    }
    snprintf(g_route_held[k].mac, sizeof g_route_held[k].mac, "%s", mac);
    g_route_held[k].at = lv_tick_get(); g_route_held[k].late = late;
    if(!strcmp(mac, g_route_auth)) g_route_auth[0] = 0;
}
static int bt_route_allowed(const char *mac){ return !g_route_wait && !bt_route_held(mac); }
/* After a complete list: let go what may be let go. 1 = look again, no Bluetooth event will tell. */
static int bt_route_held_step(void){
    int again = 0;
    for(int i = 0; i < 4; i++){
        if(!g_route_held[i].mac[0]) continue;
        if(g_route_held[i].late ? lv_tick_elaps(g_route_held[i].at) >= BT_LATE_MS : !g_route_held[i].seen){
            g_route_held[i].mac[0] = 0;
            again |= g_route_held[i].late;
        } else again |= g_route_held[i].late;
        g_route_held[i].seen = 0;
    }
    return again;
}
/* ---- end routing ownership ---- */

static void start_scan(void);             /* fwd */
static void scan_timer_cb(lv_timer_t *t);  /* fwd */
static void scan_abort(void);             /* fwd */
static void scan_kick(void);
static void search_end(void);
static void search_again(void);
static void scan_after_action(const char *mac, int forgotten);
static void bt_autoroute_start(void);      /* fwd */
static void bt_autoroute_stop(void);       /* fwd */
static void bootrestore_cancel(void);      /* fwd - every explicit enable/disable supersedes boot observation */
void bt_boot_off_cancel(void);

/* The refresh glyph INSIDE the "Scanning" message spins while a scan runs. It lives
 * in g_list, so it must be stopped before g_list is cleaned (else the anim references
 * a freed object). scan_stop() is called at the top of every g_list-clearing path. */
static lv_obj_t *g_scan_icon;
static void spin_anim_cb(void *o, int32_t v){ lv_obj_set_style_transform_rotation((lv_obj_t*)o, v, 0); }
static void scan_stop(void){
    if(g_scan_icon){ lv_anim_delete(g_scan_icon, spin_anim_cb); g_scan_icon = NULL; }
}

/* ---- header helpers (local copies) -------------------------------------- */

/* UI polling never waits for a child. Separate keys preserve the existing timer callers. */
enum { JOB_DRAIN = 1, JOB_FORGET, JOB_DISCONNECT };
static void bt_job_add(unsigned h, int kind, const char *mac);
static struct { char cmd[512]; unsigned handle; } g_queries[4];
static void bt_capture_drop_except(const char *keep){
    for(int i = 0; i < 4; i++){
        if(!g_queries[i].handle || (keep && !strcmp(g_queries[i].cmd, keep))) continue;
        proc_cancel(g_queries[i].handle);
        bt_job_add(g_queries[i].handle, JOB_DRAIN, NULL);
        g_queries[i].handle = 0; g_queries[i].cmd[0] = 0;
    }
}
static int run_cap_bounded(const char *cmd, char *out, int cap, int timeout_ms){
    out[0] = 0;
    if(strlen(cmd) >= sizeof g_queries[0].cmd) return PROC_FAILED;
    int i = -1;
    for(int k = 0; k < 4; k++)
        if(!strcmp(g_queries[k].cmd, cmd)){ i = k; break; }
    if(i < 0) for(int k = 0; k < 4; k++)
        if(!g_queries[k].cmd[0]){ i = k; break; }
    if(i >= 0){
        if(!g_queries[i].handle){
            strcpy(g_queries[i].cmd, cmd);
            g_queries[i].handle = proc_start(cmd, timeout_ms, cap);
            return g_queries[i].handle ? 0 : PROC_FAILED;
        }
        int r = proc_poll(g_queries[i].handle, out, cap);
        if(!r) return 0;
        g_queries[i].handle = 0; g_queries[i].cmd[0] = 0;
        if(r != PROC_COMPLETE) out[0] = 0; /* incomplete query is unknown */
        return r;
    }
    return PROC_FAILED;
}
static void scan_spin_start(void){
    if(!g_scan_icon)return;
    lv_anim_delete(g_scan_icon,spin_anim_cb);
    lv_anim_t a; lv_anim_init(&a); lv_anim_set_var(&a, g_scan_icon);
    lv_anim_set_exec_cb(&a, spin_anim_cb);
    lv_anim_set_values(&a, 0, 3600); lv_anim_set_time(&a, 900);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
}
static void scan_spinner_sync(int visible){
    static int was_visible=1;
    if(visible==was_visible)return;
    was_visible=visible;
    if(!g_scan_icon)return;
    if(visible)scan_spin_start();else lv_anim_delete(g_scan_icon,spin_anim_cb);
}
/* Legacy workflows and scan/codec workers: bounded wait; their state migration is separate. */
static int bt_capture_wait(const char *cmd, char *out, int cap, int timeout_ms){
    unsigned h = proc_start(cmd, timeout_ms, cap);
    out[0] = 0;
    if(!h) return 0;
    int r;
    r = proc_wait(h, out, cap);
    if(r != PROC_COMPLETE) out[0] = 0;
    return (int)strlen(out);
}
int ui_run_cap_bounded(const char *cmd, char *out, int cap, int timeout_ms){ return bt_capture_wait(cmd, out, cap, timeout_ms); }
static int run_cap(const char *cmd, char *out, int cap){ return bt_capture_wait(cmd, out, cap, 1000); }

/* a single status message (Scanning / off / empty) - centered in the list area */
static void list_msg(const char *m){
    if(!g_list) return;
    touch_scroll_model_reset(g_list);
    scan_stop();
    lv_obj_clean(g_list);
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *e = lv_label_create(g_list);
    lv_label_set_text(e, tr(m));   /* a catalog key, or text already translated by the caller */
    lv_obj_set_style_text_color(e, TC(TEXT_MUTED), 0);
    lv_obj_set_style_text_font(e, TF(UI_14), 0);
}
/* "Scanning" + a spinning refresh glyph, centered in the list area */
static void list_msg_scanning(void){
    if(!g_list) return;
    touch_scroll_model_reset(g_list);
    scan_stop();
    lv_obj_clean(g_list);
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *row = lv_obj_create(g_list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 8, 0);
    lv_obj_t *t = lv_label_create(row);
    lv_label_set_text(t, tr("Scanning"));
    lv_obj_set_style_text_color(t, TC(TEXT_MUTED), 0);
    lv_obj_set_style_text_font(t, TF(UI_14), 0);
    lv_obj_t *ic = lv_label_create(row);
    lv_label_set_text(ic, LV_SYMBOL_REFRESH);
    lv_obj_set_size(ic, 24, 24);
    lv_obj_set_style_text_align(ic, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(ic, TC(TEXT_MUTED), 0);
    lv_obj_set_style_text_font(ic, TF(UI_14), 0);
    g_scan_icon = ic;
    lv_obj_set_style_transform_pivot_x(ic, lv_pct(50), 0);
    lv_obj_set_style_transform_pivot_y(ic, lv_pct(50), 0);
    if(ui_screen_backlight_on() && screen_current()==SCR_BT)scan_spin_start();
}

/* powered = bluetoothd up AND adapter Powered: yes */
static int g_bt_probe_pending;
static int bt_on(void){
    static int last;static unsigned seen=~0u;static uint32_t retry;
    unsigned revision=radio_monitor_revision();
    if(!g_bt_probe_pending && seen==revision && (radio_monitor_ready() || (int32_t)(lv_tick_get()-retry)<0))return last;
    seen=revision;
    char s[2048];int result=run_cap_bounded("bluetoothctl show 2>/dev/null",s,sizeof s,250);
    g_bt_probe_pending=result==0;
    if(result){retry=lv_tick_get()+1000;if(s[0])last=strstr(s,"Powered: yes")!=NULL;}
    return last;
}

/* Linux HCI ioctl ABI (BlueZ hci.h). The device toolchain ships no BlueZ headers.
 * Only hci0's UP bit and the first link are needed. */
static int bt_hci_up(int require_idle){
    struct {
        uint16_t dev_id;
        char name[8];
        uint8_t addr[6];
        uint32_t flags;
        uint8_t type, features[8];
        uint32_t pkt_type, link_policy, link_mode;
        uint16_t acl_mtu, acl_pkts, sco_mtu, sco_pkts;
        uint32_t stats[10];
    } dev = {0};
    struct {
        uint16_t dev_id, count;
        struct {
            uint16_t handle;
            uint8_t addr[6], type, outgoing;
            uint16_t state;
            uint32_t link_mode;
        } link;
    } links = { .count = 1 };
    int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, 1); /* BTPROTO_HCI */
    if(fd < 0) return 0;
    int up = ioctl(fd, _IOR('H', 211, int), &dev) == 0 && (dev.flags & 1u); /* HCI_UP */
    if(up && require_idle)
        up = ioctl(fd, _IOR('H', 212, int), &links) == 0 && links.count == 0;
    close(fd);
    return up;
}

/* The Wi-Fi boot worker keeps its rfkill observation. */
static atomic_int g_bt_radio_observed;
static int bt_radio_native(void){
    int found = 0;
    for(int i = 0; i < 12; i++){
        char p[64]; snprintf(p, sizeof p, "/sys/class/rfkill/rfkill%d/type", i);
        FILE *f = fopen(p, "r"); if(!f) continue;
        char t[16] = {0}; char *r = fgets(t, sizeof t, f); fclose(f);
        if(!r || strncmp(t, "bluetooth", 9) != 0) continue;
        found = 1;
        snprintf(p, sizeof p, "/sys/class/rfkill/rfkill%d/soft", i);
        f = fopen(p, "r"); if(!f) continue;
        int soft = 1; if(fscanf(f, "%d", &soft) != 1) soft = 1; fclose(f);
        if(soft != 0) return 0;   /* any bluetooth rfkill soft-blocked -> BT off */
    }
    return found ? 1 : -1;
}
int bt_radio_on(void){
    int on = bt_radio_native();
    if(on < 0) on = cfg_get_int("bt_on", 0);
    atomic_store(&g_bt_radio_observed, on);
    return bt_hci_up(0);
}
int bt_radio_cached(void){return atomic_load(&g_bt_radio_observed);}
int bt_radio_probe(void){int on=bt_radio_native();return on<0 ? bt_radio_cached() : on;}
/* What the page's switch and the Settings row's switch show: the saved intent OR the live radio (see bt_open). */
int bt_control_on(void){ return cfg_get_int("bt_on", 0) || bt_radio_on(); }

/* ---- enable / disable --------------------------------------------------- */
/* idempotent: ensure the pairing agent + a2dp-source audio endpoint are up.
 * Must run whenever the radio is on - without bt-agent pairing fails, and
 * without bluealsa there is no audio sink for the player to route to. */
/* a2dp-source audio engine. --sbc-quality=medium (bit-pool ~33) keeps SBC encode load
 * under this X2000 CPU's ceiling: stock's default-quality stereo SBC stutters, but medium
 * quality plays clean STEREO with headroom (on-device: ~86% idle). bluetoothctl's own agent
 * (set up in bt_enable) handles just-works pairing, so no separate bt-agent. */
static void bt_ensure_services(void){
    system("pidof bluealsa >/dev/null 2>&1 || bluealsa -S --device=hci0 --profile=a2dp-source "
           "--sbc-quality=medium --ldac-abr --ldac-quality=standard "
           "--codec=sbc --initial-volume=48 >/tmp/bluealsa.log 2>&1 &");
}
/* Stock V2.57 codec menu: mq_ui 0x455bd0, payloadless VALUE1 0..4.
 * Only a listener's Settings choice sends this command. The stock connection
 * worker owns saved-codec application; diskOS never reconciles it on a timer. */
const char *const BT_CODEC_LABEL[BT_CODEC_N] = { "SBC", "AAC", "LDAC Mobile", "LDAC Standard", "LDAC High" };
static int bt_mac_valid(const char *mac);
static int bt_codec_frame_value(const char *mac, int v, char *out, int cap){
    if(!bt_mac_valid(mac)) return -1;
    int r = snprintf(out, cap, "06b3%04X%04X%s", (unsigned)(12 + 17), (unsigned)v, mac);
    return (r > 0 && r < cap) ? 0 : -1;
}
/* Legacy routing retains its shipped SBC frame. */
int ui_bt_codec_frame(const char *mac, char *out, int cap){
    return bt_codec_frame_value(mac, 0, out, cap);
}
int ui_bt_codec_set(int value){
    if(!fw_bt_codec_settable() || value < 0 || value >= BT_CODEC_N) return -1;
    char frame[16]; snprintf(frame, sizeof frame, "06b3000C%04X", (unsigned)value);
    return ipc_send_cmd(frame);
}
static int64_t bt_probe_now(void){
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC, &t) != 0) return -1;
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
#ifdef DISKOS_TEST_BT_PREPARE
#define BTC_AAC  2u
#define BTC_LDAC 4u
static unsigned bt_codec_need(int v){ return v == 1 ? BTC_AAC : (v >= 2 && v <= 4) ? BTC_LDAC : 0u; }
/* The stock VALUE1 to send: the saved choice, or SBC when the sink is known not to offer that codec. */
int bt_codec_pick(int choice, unsigned avail, int avail_known){
    if(choice < 0 || choice >= BT_CODEC_N) return 0;
    unsigned need = bt_codec_need(choice);
    if(need && !(avail_known && (avail & need))) return 0;   /* offered, or unknown: SBC */
    return choice;
}
/* Codecs a sink offers, from `bluealsa-cli info <pcm>`: the words on the "Available codecs:" line and on the lines
 * after it that carry no ':'. *known = 0 when that header is missing (unparseable/failed query). */
unsigned bt_codec_parse_avail(const char *info, int *known){
    unsigned m = 0;
    if(known) *known = 0;
    const char *h = info ? strstr(info, "Available codecs:") : NULL;
    if(!h) return 0;
    if(known) *known = 1;
    const char *p = h + 17;
    for(int first = 1; *p;){
        const char *e = strchr(p, '\n'); size_t n = e ? (size_t)(e - p) : strlen(p);
        if(!first && memchr(p, ':', n)) break;
        first = 0;
        for(size_t i = 0; i < n;){
            size_t j = i;
            while(j < n && ((p[j]>='A'&&p[j]<='Z')||(p[j]>='a'&&p[j]<='z')||(p[j]>='0'&&p[j]<='9'))) j++;
            if(j - i == 3 && !strncasecmp(p + i, "AAC", 3)) m |= BTC_AAC;
            else if(j - i == 4 && !strncasecmp(p + i, "LDAC", 4)) m |= BTC_LDAC;
            i = j > i ? j : i + 1;
        }
        if(!e) break;
        p = e + 1;
    }
    return m;
}
/* Shell command that prints "PCM=<path>" then the A2DP source PCM's info for a device (MAC already validated);
 * it prints nothing while BlueALSA has no such PCM. */
static int bt_codec_query_cmd(const char *mac, char *out, int cap){
    if(!bt_mac_valid(mac)) return -1;
    char d[24]; int n = 0;
    for(int i = 0; i < 17; i++) d[n++] = mac[i] == ':' ? '_' : mac[i];
    d[n] = 0;
    int r = snprintf(out, cap, "p=$(bluealsa-cli list-pcms 2>/dev/null) || exit 1; "
                               "p=$(printf '%%s\\n' \"$p\" | grep -i '^/org/bluealsa/hci0/dev_%s/a2dpsrc/sink$' | head -n 1); "
                               "[ -n \"$p\" ] && { echo \"PCM=$p\"; bluealsa-cli info \"$p\" 2>/dev/null; }", d);
    return (r > 0 && r < cap) ? 0 : -1;
}
/* Thread-safe capture for the probe worker. Only complete zero-exit output is
 * evidence. One deadline covers output AND child exit, including EINTR and a
 * descendant holding stdout open. Failure discards all bytes and reaps the child. */
static int bt_probe_run(const char *cmd, char *out, int cap, int timeout_ms){
    if(!out || cap < 1) return 0;
    out[0] = 0;
    if(!cmd || cap < 2 || timeout_ms <= 0 || timeout_ms > 30000) return 0;
    struct sigaction chld;
    if(sigaction(SIGCHLD, NULL, &chld) != 0 || chld.sa_handler != SIG_DFL ||
       (chld.sa_flags & SA_NOCLDWAIT)) return 0;
    int64_t start = bt_probe_now();
    if(start < 0) return 0;
    int64_t deadline = start + timeout_ms;
    int fds[2];
    if(pipe(fds) != 0) return 0;
    pid_t pid = fork();
    if(pid < 0){ close(fds[0]); close(fds[1]); return 0; }
    if(pid == 0){
        close(fds[0]);
        if(setpgid(0, 0) != 0 || dup2(fds[1], 1) < 0) _exit(127);
        close(fds[1]);
        execl("/bin/sh", "sh", "-c", cmd, (char*)NULL); _exit(127);
    }
    setpgid(pid, pid);
    close(fds[1]);
    int n = 0, eof = 0, reaped = 0, success = 0, status;
    for(;;){
        int64_t now = bt_probe_now();
        if(now < 0 || now >= deadline) break;
        int left = (int)(deadline - now);
        if(eof){
            pid_t r = waitpid(pid, &status, WNOHANG);
            if(r == pid){ reaped = 1; success = WIFEXITED(status) && WEXITSTATUS(status) == 0; break; }
            if(r < 0 && errno != EINTR) break;
            /* EOF alone does not mean the shell exited. Wait in bounded steps. */
            if(poll(NULL, 0, left < 10 ? left : 10) < 0 && errno != EINTR) break;
            continue;
        }
        struct pollfd pf = { fds[0], POLLIN, 0 };
        int ready = poll(&pf, 1, left);
        if(ready < 0){ if(errno == EINTR) continue; break; }
        if(!ready || (pf.revents & (POLLERR | POLLNVAL))) break;
        char chunk[256]; ssize_t r = read(fds[0], chunk, sizeof chunk);
        if(r < 0){ if(errno == EINTR) continue; break; }
        if(!r){ eof = 1; continue; }
        if(r > cap - 1 - n) break;
        memcpy(out + n, chunk, (size_t)r);
        n += r;
    }
    close(fds[0]);
    if(!reaped){
        kill(-pid, SIGKILL); kill(pid, SIGKILL);
        while(waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    out[success ? n : 0] = 0;
    return success ? n : 0;
}
/* A separate read-only job for the preparation owner. A cancelled worker keeps
 * the single busy latch until it exits, so route churn cannot accumulate jobs. */
static struct {
    pthread_mutex_t mu;
    uint64_t serial, id;
    unsigned generation;
    int busy, done, good, known;
    unsigned available;
    bc_snapshot selected;
} g_bp = {.mu = PTHREAD_MUTEX_INITIALIZER};
typedef struct { uint64_t id; char mac[18]; } bp_probe_arg;
static void *bt_prepare_probe_worker(void *arg){
    bp_probe_arg *a = arg;
    char cmd[384], info[4097]; bc_snapshot s = {0}; int n = 0, known = 0; unsigned avail = 0;
    if(bt_codec_query_cmd(a->mac, cmd, sizeof cmd) == 0) n = bt_probe_run(cmd, info, sizeof info, 700);
    int good = n > 0 && bc_parse(info, (size_t)n, a->mac, &s) == BC_OK && s.adapter == 0;
    if(good) avail = bt_codec_parse_avail(info, &known);
    pthread_mutex_lock(&g_bp.mu);
    if(g_bp.id == a->id){
        g_bp.selected = s; g_bp.known = known; g_bp.available = avail;
        g_bp.good = good; g_bp.done = 1;
    }
    g_bp.busy = 0;
    pthread_mutex_unlock(&g_bp.mu);
    free(a); return NULL;
}
int bt_prepare_probe_start(const char *mac, unsigned generation, uint64_t *id){
    if(!id || !bt_mac_valid(mac) || generation != ipc_generation()) return -1;
    bp_probe_arg *a = malloc(sizeof *a); if(!a) return -1;
    pthread_mutex_lock(&g_bp.mu);
    if(g_bp.busy || g_bp.serial == UINT64_MAX){
        int rc = g_bp.busy ? 1 : -1; pthread_mutex_unlock(&g_bp.mu); free(a); return rc;
    }
    a->id = ++g_bp.serial; snprintf(a->mac, sizeof a->mac, "%s", mac);
    g_bp.id = a->id; g_bp.generation = generation; g_bp.busy = 1; g_bp.done = 0;
    pthread_t thread;
    if(pthread_create(&thread, NULL, bt_prepare_probe_worker, a) != 0){
        g_bp.busy = 0; g_bp.id = 0; pthread_mutex_unlock(&g_bp.mu); free(a); return -1;
    }
    *id = a->id; pthread_detach(thread); pthread_mutex_unlock(&g_bp.mu); return 0;
}
int bt_prepare_probe_read(uint64_t id, unsigned generation, bc_snapshot *s, int *known, unsigned *avail){
    if(!s || !known || !avail) return -1;
    pthread_mutex_lock(&g_bp.mu);
    int rc = -1;
    if(id && id == g_bp.id && generation == g_bp.generation && generation == ipc_generation()){
        rc = g_bp.done ? (g_bp.good ? 1 : -1) : 0;
        if(rc == 1){ *s = g_bp.selected; *known = g_bp.known; *avail = g_bp.available; }
    }
    pthread_mutex_unlock(&g_bp.mu); return rc;
}
void bt_prepare_probe_cancel(uint64_t id){
    pthread_mutex_lock(&g_bp.mu);
    if(g_bp.id == id){ g_bp.id = 0; g_bp.done = 0; }
    pthread_mutex_unlock(&g_bp.mu);
}
int bt_prepare_codec_frame(const char *mac, int choice, char *out, int capacity){
    return choice < 0 || choice >= BT_CODEC_N ? -1 : bt_codec_frame_value(mac, choice, out, capacity);
}
#endif
/* Poll radio commands with the lock FD closed, using uptime in centiseconds.
 * The main thread publishes the ticket before dispatch. Workers only remove
 * their own files, so cleanup cannot clear the pending marker of a newer On. */
static void bt_power_shell(int on){
    const char *steps = on ?
        "  run 50 killall -9 fiio_bluetoothctl brcm_patchram_plus bluetoothd bluealsa bt-agent; "
        "  run 50 hciconfig hci0 down; "
        /* Reset the BT core before patchram, including on a warm restart. */
        "  run 50 rfkill block bluetooth; delay 100; "
        "  run 50 rfkill unblock bluetooth; delay 100; "
        "  start brcm_patchram_p /tmp/patchram.log "
        "    brcm_patchram_plus --enable_lpm --enable_hci --no2bytes --tosleep 200000 --baudrate 3000000 "
        "    --patchram /lib/firmware/bt_bcm/BCM4343A1_001.002.009.1026.1055.hcd /dev/ttyS0; "
        /* Leave time for both daemon execs, settling and both power attempts. */
        "  full_deadline=$deadline; deadline=$((deadline - 675)); ready=0; "
        "  while :; do "
        "    run 200 hciconfig hci0 up; "
        "    if run 50 hciconfig hci0 > \"$ticket.hci\"; then "
        "      while active && IFS= read -r line; do "
        "        case \"$line\" in *RUNNING*) ready=1; break;; esac; "
        "      done < \"$ticket.hci\"; "
        "    fi; "
        "    [ \"$ready\" = 1 ] && break; delay 50; "
        "  done; "
        "  deadline=$full_deadline; "
        "  start bluetoothd /tmp/btd.log "
        "    /usr/project/bluetoothd --noplugin=sap --plugin=a2dp,avrcp --mode=source; "
        "  start bluealsa /tmp/bluealsa.log "
        "    bluealsa -S --device=hci0 --profile=a2dp-source --sbc-quality=medium "
        "    --ldac-abr --ldac-quality=standard --codec=sbc --initial-volume=48; "
        /* HCI UP does not set BlueZ Powered. Give its D-Bus client an internal
         * timeout and allow a short grace period before the shell kills it.
         * Retry a failed power request once within the same bring-up deadline. */
        "  delay 100; "
        "  run 225 bluetoothctl --timeout 2 power on || run 225 bluetoothctl --timeout 2 power on; "
        "  run 100 hciconfig hci0 piscan; run 100 hciconfig hci0 class 0x200414; "
        "  run 125 bluetoothctl --timeout 1 agent on; "
        "  run 125 bluetoothctl --timeout 1 default-agent; "
        "  run 125 bluetoothctl --timeout 1 pairable on; " :
        /* Kill the daemons first so Off needs no BlueZ reply. */
        "  run 50 killall -9 bluealsa bluetoothd brcm_patchram_plus fiio_bluetoothctl bt-agent; "
        "  run 50 hciconfig hci0 down; "
        "  run 50 rfkill block bluetooth || run 50 rfkill block bluetooth; ";

    char cmd[4096];
    snprintf(cmd, sizeof cmd, "%s%s%s%s",
        on ? "intent=/tmp/bt_enabling; other=/tmp/bt_disabling; budget=2825; " :
             "intent=/tmp/bt_disabling; other=/tmp/bt_enabling; budget=2600; ",
        "ticket=$(mktemp /tmp/diskos-bt-power.XXXXXX) || exit; "
        "if ! ln -sfn \"$ticket\" \"$intent\" || ! rm -f \"$other\"; then rm -f \"$ticket\"; exit 1; fi; "
        "{ ( "
        "  ticks() { read -r uptime rest </proc/uptime || return 1; "
        "    clock=$((${uptime%.*} * 100 + 1${uptime#*.} - 100)); }; "
        "  ticks || exit; deadline=$((clock + budget)); "
        "  active() { [ \"$ticket\" -ef \"$intent\" ] && ticks && [ \"$clock\" -lt \"$deadline\" ]; }; "
        "  brief_sleep() { sleep 0.05 9>&-; }; "
        "  delay() { "
        "    active || exit; wake=$((clock + $1)); "
        "    while [ \"$clock\" -lt \"$wake\" ]; do brief_sleep; active || exit; done; "
        "  }; "
        "  active || exit; until flock -xn 9; do active || exit; brief_sleep; done; "
        /* A cancelled launcher must either have exec'd or be killed before
         * releasing the lock, so the next killall cannot miss a deferred exec. */
        "  start() { "
        "    expected=$1; log=$2; shift 2; active || exit; end=$((clock + 50)); "
        "    ( exec \"$@\" ) 9>&- >\"$log\" 2>&1 & pid=$!; "
        "    while kill -0 \"$pid\" 2>/dev/null; do "
        "      if ! active || [ \"$clock\" -ge \"$end\" ]; then kill -KILL \"$pid\" 2>/dev/null; exit; fi; "
        "      if { read -r name <\"/proc/$pid/comm\"; } 2>/dev/null && [ \"$name\" = \"$expected\" ]; then return; fi; "
        "      brief_sleep; "
        "    done; "
        "    active && wait \"$pid\" || exit; "
        "  }; "
        "  run() { "
        "    limit=$1; shift; active || exit; end=$((clock + limit)); "
        "    ( exec \"$@\" ) 9>&- & pid=$!; "
        "    while kill -0 \"$pid\" 2>/dev/null; do "
        "      if ! active || [ \"$clock\" -ge \"$end\" ]; then "
        "        kill -KILL \"$pid\" 2>/dev/null; active || exit; return 124; "
        "      fi; "
        "      brief_sleep; "
        "    done; "
        "    active || exit; wait \"$pid\"; "
        "  }; ",
        steps,
        ") 9>/tmp/diskos-bt-power.lock; rm -f \"$ticket.hci\" \"$ticket\"; } >/dev/null 2>&1 &");
    system(cmd);
}

static void bt_enable(void){
    bootrestore_cancel();   /* an explicit enable has its own radio poll */
    /* Publish a fresh ticket even if a previous worker left its marker behind. */
    bt_power_shell(1);
}
static void bt_disable(void){
    bootrestore_cancel();   /* Off must also cancel the independent boot observer */
#ifdef DISKOS_TEST_BT_PREPARE
    ui_bt_route_prepare_cancel();
#endif
    scan_abort();          /* cancel pending scans on the main thread, including on radio timeout */
    bt_autoroute_stop();
    bt_power_shell(0);
}

/* A Bluetooth MAC must be exactly AA:BB:CC:DD:EE:FF (hex + colons) before it is ever
 * interpolated into a bluetoothctl shell command. bluez scan output is already this
 * format, so this is defensive: a malformed/hostile address can carry no shell
 * metacharacters past this gate. */
static int bt_mac_valid(const char *mac){
    if(!mac || strlen(mac) != 17) return 0;
    for(int i = 0; i < 17; i++){
        char c = mac[i];
        if((i % 3) == 2){ if(c != ':') return 0; }
        else if(!((c>='0'&&c<='9')||(c>='A'&&c<='F')||(c>='a'&&c<='f'))) return 0;
    }
    return mac[17] == 0;
}

static int bt_info_prop(const char *buf, const char *key, char *out, int cap);
/* A missing PCM is not a missing radio link (codec rebuilds remove PCMs).
 * Return 1 for confirmed down, 0 for connected, -1 for unknown, -2 for pending. */
static int bt_link_disconnected(const char *mac, int timeout_ms){
    if(timeout_ms <= 0 || !bt_mac_valid(mac)) return -1;
    char cmd[160], info[4097], value[16], device[32];
    const char *marker = "\nDISKOS_INFO_DONE\n";
    snprintf(cmd, sizeof cmd, "bluetoothctl info %s 2>/dev/null && printf '\\nDISKOS_INFO_DONE\\n'", mac);
    bt_capture_drop_except(cmd);
    if(run_cap_bounded(cmd, info, sizeof info, timeout_ms) == 0) return -2;
    char *done = strstr(info, marker);
    if(!done || done[strlen(marker)]) return -1;
    *done = 0;
    snprintf(device, sizeof device, "Device %s", mac);
    size_t n = strlen(device);
    /* A Name/Alias containing a property is not evidence. A failed, truncated
     * or unrecognised query is unknown, never a confirmed disconnect. */
    if(strncasecmp(info, device, n) || (info[n] != ' ' && info[n] != '\r' && info[n] != '\n')) return -1;
    if(!bt_info_prop(info, "Connected:", value, sizeof value)) return -1;
    return !strcmp(value, "no") ? 1 : !strcmp(value, "yes") ? 0 : -1;
}

/* Route once per connected bluealsa A2DP sink. Keeping the MAC latched while the
 * PCM exists preserves a manual switch back to analog until the sink reconnects. */
static void bt_autoroute_poll_cb(lv_timer_t *t){
    if(t)lv_timer_pause(t);
    g_autoroute_wait=0;
    /* Receiver audio stays on the current route: no PCM probe, no route, and nothing latched, so the first poll
     * after Return to Local routes a connected speaker as usual (route_bt in main.c refuses it too). */
    if(ui_receiver_active()){ bt_capture_drop_except(NULL); return; }
    /* The post-restart settle guard lives in ui_route_bt (covers every routing path); this poll keeps
     * firing during the window and routes on the first tick past it (ui_route_bt returns "not routed"
     * meanwhile, so g_bt_autorouted is not latched and the retry stands). */
    static char missing[20];
    static unsigned misses, absent_polls;
    static int recovery_started;
    static uint32_t loss_sample_due;static int loss_sample_armed;
    char path[2048] = {0}, mac[20] = "";
    int found = 0, routed_found = 0;
    const char *routed = ui_route_mac();
    /* No pipeline: only the successful CLI's final marker confirms a full list.
     * A timeout, failed command or full capture without the marker is unknown. */
    uint32_t probe_start = lv_tick_get();
    int result = run_cap_bounded(
        "bluealsa-cli list-pcms 2>/dev/null && printf '\nDISKOS_LIST_DONE\n'",
        path, sizeof path, 250);
    if(!result){g_autoroute_wait=1;return;} /* Pending is not a completed unknown observation. */
    char *done = strstr(path, "\nDISKOS_LIST_DONE\n");
    if(!done || done[strlen("\nDISKOS_LIST_DONE\n")]){
        if(misses < 2) misses = 0;
        absent_polls = 0;
        if(t)lv_timer_resume(t);
        return;
    }
    *done = 0;
    for(char *line = path; line && *line; ){
        char *nl = strchr(line, '\n'); if(nl) *nl = 0;
        char *dev = strstr(line, "dev_");
        if(dev && strlen(dev + 4) >= 25 && !strncmp(dev + 21, "/a2dpsrc/", 9)){
            char candidate[20];
            memcpy(candidate, dev + 4, 17); candidate[17] = 0;
            for(int i = 0; i < 17; i++){
                if(candidate[i] == '_') candidate[i] = ':';
                if(candidate[i] >= 'a' && candidate[i] <= 'f') candidate[i] -= 32;
            }
            if(bt_mac_valid(candidate)){
                found = 1;
                if(bt_route_held(candidate)) g_route_held[bt_route_held(candidate) - 1].seen = 1;
                if(bt_route_allowed(candidate) && (!mac[0] || !strcmp(candidate, g_route_auth))) strcpy(mac, candidate);   /* routed_found stays complete */
                if(!strcmp(candidate, routed)) routed_found = 1;
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    if(bt_route_held_step() && t) lv_timer_resume(t);
    int loss_accepted = ui_route_bt_loss_accepted();
    if(routed_found || loss_accepted ||
       (!routed[0] && (found || !g_bt_autorouted[0])))
        bt_capture_drop_except(NULL);
    if(routed[0] && (!routed_found || loss_accepted)){
        if(t)lv_timer_resume(t);
        if(strcmp(missing, routed)){
            snprintf(missing, sizeof missing, "%s", routed);
            misses = absent_polls = 0; recovery_started = 0;loss_sample_armed=0;
        }
        if(loss_sample_armed && (int32_t)(lv_tick_get()-loss_sample_due)<0)return;
        loss_sample_armed=1;loss_sample_due=lv_tick_get()+3000;
        if(!loss_accepted){
            /* Share a 350 ms probe budget, reserving 100 ms for cleanup. */
            int left = 250 - (int)lv_tick_elaps(probe_start);
            int disconnected = bt_link_disconnected(routed, left);
            if(disconnected == 0){ misses = absent_polls = 0; recovery_started = 0; return; }
            if(absent_polls < 10) absent_polls++;
            if(disconnected == -2 && absent_polls < 10){g_autoroute_wait=1;return;}
            if(disconnected < 0){
                misses = 0;
                /* Ten consecutive successful lists missing this PCM. Pending
                 * list queries do not count. Brief rebuild gaps do not qualify;
                 * connected evidence or a returning PCM resets the grace. */
                if(absent_polls < 10) return;
                misses = 2;
            } else if(absent_polls >= 10) misses = 2;
        }
        /* Two confirmed-down polls, or the sustained unknown fallback.
         * Once accepted, finish teardown even if the PCM reappears. */
        if(misses < 2) misses++;
        if(misses == 2){
#ifdef DISKOS_TEST_BT_PREPARE
            ui_bt_route_prepare_cancel();
#endif
            int rc = ui_route_bt_lost(!recovery_started && !loss_accepted);
            recovery_started = 1;
            if(rc == 0){ g_bt_autorouted[0] = 0; misses = absent_polls = 0; missing[0] = 0; }
        }
        return;
    }
    misses = absent_polls = 0; missing[0] = 0; recovery_started = 0; loss_sample_armed=0;
    if(routed_found && bt_route_allowed(routed)) snprintf(mac, sizeof mac, "%s", routed);
    if(!found){
        /* PCM rebuilds do not end a manual Analog choice. Clear the latch only
         * after a full BlueZ snapshot establishes a disconnected link. */
        if(g_bt_autorouted[0]){
            int disconnected=bt_link_disconnected(g_bt_autorouted,250);
            if(disconnected==-2){g_autoroute_wait=1;return;}
            if(disconnected!=1){if(disconnected<0 && t)lv_timer_resume(t);return;}
        }
        g_bt_autorouted[0] = 0;
#ifdef DISKOS_TEST_BT_PREPARE
        ui_bt_route_prepare_cancel();
#endif
        return;
    }
    if(mac[0] && strcmp(mac, g_bt_autorouted)){
        if(ui_route_bt_automatic(mac) == 0)     /* latch only on a successful route, else retry on the next poll */
            snprintf(g_bt_autorouted, sizeof g_bt_autorouted, "%s", mac);
        else if(t)lv_timer_resume(t);
    }
}

static void bt_autoroute_start(void){
    if(g_bt_autoroute_timer) return;
    g_bt_autoroute_timer = lv_timer_create(bt_autoroute_poll_cb, 3000, NULL);
}
static void bt_autoroute_stop(void){
    bt_capture_drop_except(NULL);
    if(g_bt_autoroute_timer){ lv_timer_del(g_bt_autoroute_timer); g_bt_autoroute_timer = NULL; }
    g_bt_autorouted[0] = 0;
}
/* The player restarted: a fresh mq_player defaults to local/analog output, so any "already routed to X"
 * memory is stale. Forget it so the auto-route poll re-routes the still-connected speaker (and so the
 * local re-init isn't wrongly suppressed). If BT is on but the poll timer died, re-arm it. */
void bt_notify_player_restart(void){
#ifdef DISKOS_TEST_BT_PREPARE
    ui_bt_route_prepare_cancel();
#endif
    g_bt_autorouted[0] = 0;
    if(g_bt_autoroute_timer){lv_timer_resume(g_bt_autoroute_timer);lv_timer_ready(g_bt_autoroute_timer);}
    else if(bt_on())bt_autoroute_start();
}

/* ---- pair + connect ----------------------------------------------------- */
/* Extract a `bluetoothctl info` property value: the line whose first non-blank token is `key`
 * (e.g. "Connected:" / "Icon:"), returning its trimmed value. Line-anchored so a Name:/Alias:
 * value that merely CONTAINS the text can't spoof it. Fills out + returns 1 on match, else out="",0. */
static int bt_info_prop(const char *buf, const char *key, char *out, int cap){
    if(cap <= 0) return 0;
    size_t klen = strlen(key);
    for(const char *l = buf; l && *l; ){
        const char *p = l; while(*p==' '||*p=='\t') p++;
        if(!strncmp(p, key, klen)){
            p += klen; while(*p==' '||*p=='\t') p++;
            int i=0; while(p[i] && p[i]!='\n' && p[i]!='\r' && i<cap-1){ out[i]=p[i]; i++; }
            while(i>0 && (out[i-1]==' '||out[i-1]=='\t')) i--;   /* trim trailing whitespace so "yes " compares == "yes" */
            out[i]=0; return 1;
        }
        const char *nl = strchr(l, '\n'); l = nl ? nl+1 : NULL;
    }
    out[0]=0;
    return 0;
}
/* ---- operations: the details query and drained children ----------------------------------------------
 * Nothing here waits: a command goes to the bounded child facility (procrun.c) and one 200 ms UI timer polls the
 * handles. A handle is single-use and belongs to exactly one owner, so a cancelled query is only drained (its
 * result is read and thrown away) and can never change what the UI reports. */
#define BT_PAIR_MS    20000
#define BT_TRUST_MS    4000
#define BT_CONNECT_MS 12000
#define BT_ROUTE_MS    8000   /* the player finishes with the new link first (route_bt in main.c) */
#define BT_INFO_MS     1500
#define BT_JOB_MS      6000
enum { AT_IDLE, AT_PAIR, AT_TRUST, AT_CONNECT, AT_ROUTE };
static struct { unsigned h; int stage; char mac[20]; uint32_t begin; } g_at;   /* the one current attempt */
static unsigned g_radio_generation;   /* main thread, advanced when the radio is shut down */
static struct { unsigned h, radio_generation; int kind; char mac[20]; } g_jobs[PROC_SLOTS];                    /* each holds a facility slot */
static struct { unsigned h; int on; char cmd[128]; uint32_t begin; } g_inf;    /* the details query */
static lv_obj_t *g_row_obj, *g_row_val, *g_inf_name, *g_inf_conn, *g_inf_paired;   /* last info_row; details value labels */
static void info_row(const char *key, const char *val);   /* fwd */
static lv_timer_t *g_ops_timer;
static void bt_ops_ensure(void);

static void bt_job_add(unsigned h, int kind, const char *mac){
    if(!h) return;
    for(int i = 0; i < PROC_SLOTS; i++) if(!g_jobs[i].h){
        g_jobs[i].h = h;
        g_jobs[i].kind = kind;
        g_jobs[i].radio_generation = g_radio_generation;
        snprintf(g_jobs[i].mac, sizeof g_jobs[i].mac, "%s", mac ? mac : "");
        bt_ops_ensure();
        return;
    }
    proc_cancel(h);   /* unreachable: each entry holds one of the facility's PROC_SLOTS slots */
}
static int bt_job_pending(const char *mac){
    for(int i = 0; i < PROC_SLOTS; i++)
        if(g_jobs[i].h && !strcmp(g_jobs[i].mac, mac)) return 1;
    return 0;
}
static void bt_jobs_step(void){
    for(int i = 0; i < PROC_SLOTS; i++){
        char out[16];
        if(!g_jobs[i].h) continue;
        int r = proc_poll(g_jobs[i].h, out, sizeof out);
        if(!r) continue;
        int kind = g_jobs[i].kind;
        g_jobs[i].h = 0;
        if(kind == JOB_FORGET){
            search_again();
            ui_toast(r == PROC_COMPLETE ? "Device forgotten" : "Couldn't forget device");
            scan_after_action(r == PROC_COMPLETE ? g_jobs[i].mac : NULL, 1);
        } else if(kind == JOB_DISCONNECT && g_jobs[i].radio_generation == g_radio_generation){
            search_again();
            scan_kick();   /* read the actual link state even if the child timed out */
        }
    }
}
static int bt_disconnect_job(const char *mac, int kind){      /* 0: not submitted (every facility slot is in use) */
    char cmd[128];
    snprintf(cmd, sizeof cmd, "bluetoothctl disconnect %s >/dev/null 2>&1", mac);
    unsigned h = proc_start(cmd, BT_JOB_MS, 16);
    if(!h) return 0;
    bt_job_add(h, kind, mac);
    return 1;
}
static void bt_route_attempt_over(void){
    g_route_wait = 0;
    if(g_bt_autoroute_timer){ lv_timer_resume(g_bt_autoroute_timer); lv_timer_ready(g_bt_autoroute_timer); }
}
/* Cancel the current attempt: its child group is killed and its result drained. cleanup: also ask the daemon to drop
 * a connect that may still complete late (the killed client cannot take a Connect back). The device is
 * held back either way: a late Connected or PCM of this attempt must not route. */
static void bt_attempt_cancel(int cleanup){
    if(g_at.stage == AT_IDLE) return;
    if(g_at.h){ proc_cancel(g_at.h); bt_job_add(g_at.h, JOB_DRAIN, NULL); }
    bt_route_revoke(g_at.mac, g_at.stage != AT_ROUTE);   /* that late the link is up: held until it ends */
    bt_route_attempt_over();
    if(cleanup && g_at.stage == AT_CONNECT) bt_disconnect_job(g_at.mac, JOB_DRAIN);
    g_at.stage = AT_IDLE; g_at.h = 0;
}
static const char *bt_stage_error(int stage){
    switch(stage){
    case AT_PAIR:    return tr("Pairing failed");
    case AT_TRUST:   return tr("Trust failed");
    case AT_CONNECT: return tr("Connection failed");
    default:         return tr("Audio route failed");
    }
}
static void bt_attempt_fail(void){
    int stage = g_at.stage;
    g_at.stage = AT_IDLE; g_at.h = 0;
    bt_route_attempt_over();            /* a link that still comes up, or another device, may have the sound */
    ui_toast(bt_stage_error(stage));
    scan_kick();                        /* re-list the current devices, no fresh discovery */
}
static void bt_attempt_route(void){
    /* Connected at the BT layer. Only now authorize and route; a failed route keeps the authorization so the
     * autoroute poll retries (g_bt_autorouted stays unset). */
    char mac[20];
    snprintf(mac, sizeof mac, "%s", g_at.mac);
    bt_route_own(mac);
    int route_rc = ui_route_bt(mac);
    if(route_rc > 0 && lv_tick_elaps(g_at.begin) < BT_ROUTE_MS){ g_route_wait = 1; return; }   /* the player is not ready yet */
    g_at.stage = AT_IDLE;
    bt_route_attempt_over();
    if(route_rc == 0){
        snprintf(g_bt_autorouted, sizeof g_bt_autorouted, "%s", mac);
        ui_toast("Connected");
    } else if(route_rc > 0){
        ui_toast("Player busy - try again");
    } else {
        ui_toast(bt_stage_error(AT_ROUTE));
    }
    scan_after_action(mac, 0);
}
/* Each stage is "<verb> then bluetoothctl info" and passes only when info shows the property is "yes": a command's
 * exit status alone is never trusted. While it runs, only its own verified Connected routes. */
static void bt_attempt_step(void){
    static const struct { const char *verb, *prop; int ms; } S[] = {
        {0, 0, 0}, {"pair", "Paired:", BT_PAIR_MS}, {"trust", "Trusted:", BT_TRUST_MS}, {"connect", "Connected:", BT_CONNECT_MS} };
    if(g_at.stage == AT_IDLE) return;
    if(g_at.stage == AT_ROUTE){ bt_attempt_route(); return; }
    if(g_at.stage == AT_PAIR && !g_at.h && bt_job_pending(g_at.mac)){
        g_at.begin = lv_tick_get();
        return;
    }
    int left = S[g_at.stage].ms - (int)lv_tick_elaps(g_at.begin);
    if(!g_at.h){                        /* not submitted yet (or no facility slot free): retry until the stage budget ends */
        char cmd[256];
        if(left <= 0){ bt_attempt_fail(); return; }
        snprintf(cmd, sizeof cmd, "bluetoothctl %s %s >/dev/null 2>&1; bluetoothctl info %s 2>/dev/null",
                 S[g_at.stage].verb, g_at.mac, g_at.mac);
        g_at.h = proc_start(cmd, left, 2048);
        return;
    }
    char out[2048], v[32];
    int r = proc_poll(g_at.h, out, sizeof out);
    if(!r) return;
    g_at.h = 0;
    if(r != PROC_COMPLETE || !bt_info_prop(out, S[g_at.stage].prop, v, sizeof v) || strcmp(v, "yes")){ bt_attempt_fail(); return; }
    g_at.stage++; g_at.begin = lv_tick_get();
}
/* Details: a pending query shows "Checking..."; any incomplete query (timeout, failure, no slot) shows Unknown. */
static lv_obj_t *g_rename, *g_audio, *g_info_button, *g_info_button_label;
static int g_info_connected;
static char g_info_name[249];
static void bt_info_apply(const char *buf){
    char v[249];
    const char *display=
        ((bt_info_prop(buf,"Alias:",v,sizeof v) && v[0]) ||
         (bt_info_prop(buf,"Name:",v,sizeof v) && v[0])) ? v : buf && *buf ? g_sel_mac : tr("Unknown");
    snprintf(g_info_name,sizeof g_info_name,"%s",display);
    if(g_inf_name) lv_label_set_text(g_inf_name,g_info_name);
    int paired=bt_info_prop(buf,"Paired:",v,sizeof v) && !strcmp(v,"yes");
    if(g_rename) { if(paired) lv_obj_remove_state(g_rename,LV_STATE_DISABLED); else lv_obj_add_state(g_rename,LV_STATE_DISABLED); }
    g_info_connected=bt_info_prop(buf,"Connected:",v,sizeof v) && !strcmp(v,"yes");
    if(g_audio){ if(g_info_connected) lv_obj_remove_state(g_audio,LV_STATE_DISABLED); else lv_obj_add_state(g_audio,LV_STATE_DISABLED); }
    if(g_info_button_label) lv_label_set_text(g_info_button_label,tr(g_info_connected ? "Disconnect" : "Connect"));
    if(g_info_button){
        if(bt_info_prop(buf,"Connected:",v,sizeof v)) lv_obj_remove_state(g_info_button,LV_STATE_DISABLED);
        else lv_obj_add_state(g_info_button,LV_STATE_DISABLED);
    }
    if(g_inf_conn) lv_label_set_text(g_inf_conn, bt_info_prop(buf, "Connected:", v, sizeof v) ? tr(!strcmp(v, "yes") ? "Yes" : "No") : tr("Unknown"));
    if(g_inf_paired) lv_label_set_text(g_inf_paired, bt_info_prop(buf, "Paired:", v, sizeof v) ? tr(!strcmp(v, "yes") ? "Yes" : "No") : tr("Unknown"));
    if(g_inf_name && bt_info_prop(buf, "Icon:", v, sizeof v)){
        info_row("Type", v);
        lv_obj_move_to_index(g_row_obj, 4);   /* between Paired and Audio, as before */
    }
}
static void bt_info_cancel(void){
    if(g_inf.h){ proc_cancel(g_inf.h); bt_job_add(g_inf.h, JOB_DRAIN, NULL); }
    g_inf.h = 0; g_inf.on = 0;
}
void bt_info_close(void){ bt_info_cancel(); }
static void bt_info_begin(const char *mac){
    bt_info_cancel();
    snprintf(g_inf.cmd, sizeof g_inf.cmd, "bluetoothctl info %s 2>/dev/null", mac);
    g_inf.on = 1; g_inf.begin = lv_tick_get();
    g_inf.h = proc_start(g_inf.cmd, BT_INFO_MS, 2048);
    bt_ops_ensure();
}
static void bt_info_step(void){
    char out[2048];
    if(!g_inf.on) return;
    int left = BT_INFO_MS - (int)lv_tick_elaps(g_inf.begin);
    if(!g_inf.h){                       /* no facility slot yet: retry until the budget ends, then Unknown */
        if(left > 0){ g_inf.h = proc_start(g_inf.cmd, left, sizeof out); return; }
        out[0] = 0;
    } else {
        int r = proc_poll(g_inf.h, out, sizeof out);
        if(!r) return;
        if(r != PROC_COMPLETE) out[0] = 0;
    }
    g_inf.h = 0; g_inf.on = 0;
    bt_info_apply(out);
}
static int bt_ops_busy(void){
    for(int i = 0; i < PROC_SLOTS; i++) if(g_jobs[i].h) return 1;
    return g_at.stage != AT_IDLE || g_inf.on;
}
static void bt_ops_cb(lv_timer_t *t){
    for(int i=0;i<3;i++){
        int before=g_at.stage;bt_attempt_step();
        if(g_at.stage==before || g_at.h || g_at.stage==AT_IDLE)break;
    }
    bt_jobs_step();bt_info_step();
    if(!bt_ops_busy()){if(t)lv_timer_del(t);g_ops_timer=NULL;}
    else if(t){
        if((g_at.stage!=AT_IDLE && !g_at.h) || (g_inf.on && !g_inf.h))lv_timer_resume(t);
        else lv_timer_pause(t);
    }
}
static void bt_ops_ensure(void){ if(!g_ops_timer) g_ops_timer = lv_timer_create(bt_ops_cb, 200, NULL); }
/* ---- end operations ---- */

/* A new attempt (or a cancel) supersedes the old one; pairing can be slow, so each stage has its own budget. */
static void bt_connect(const char *mac){
    if(!bt_mac_valid(mac)){ ui_toast("Bad device address"); return; }
    bt_attempt_cancel(strcmp(g_at.mac, mac) != 0);   /* a re-tap of the same device needs no disconnect */
    g_route_wait = 1;                                 /* before submission: nothing is routed while this is pending */
    search_end();
    snprintf(g_at.mac, sizeof g_at.mac, "%s", mac);
    g_at.stage = AT_PAIR; g_at.h = 0; g_at.begin = lv_tick_get();
    ui_toast("Connecting...");
    bt_ops_ensure();
    bt_attempt_step();
}
static void bt_disconnect(const char *mac){
    if(!bt_mac_valid(mac)) return;
    if(!strcmp(mac, g_bt_autorouted)) g_bt_autorouted[0] = 0;
    bt_route_revoke(mac, 0);
    if(g_at.stage != AT_IDLE && !strcmp(g_at.mac, mac)) bt_attempt_cancel(0);
    if(!strcmp(mac, ui_route_mac())) ui_route_analog();
    ui_toast(bt_disconnect_job(mac, JOB_DISCONNECT) ? "Disconnecting..." : tr("Connection failed"));
}
/* Forget = remove (BlueZ drops the link first). The result toast arrives when the job finishes. */
static void bt_forget(const char *mac){
    if(!bt_mac_valid(mac)) return;
    if(!strcmp(mac, g_bt_autorouted)) g_bt_autorouted[0] = 0;
    bt_route_revoke(mac, 0);
    if(g_at.stage != AT_IDLE && !strcmp(g_at.mac, mac)) bt_attempt_cancel(0);
    if(!strcmp(mac, ui_route_mac())) ui_route_analog();
    char cmd[128];
    snprintf(cmd, sizeof cmd, "bluetoothctl remove %s >/dev/null 2>&1", mac);
    unsigned h = proc_start(cmd, BT_JOB_MS, 16);
    if(!h){ ui_toast("Couldn't forget device"); return; }
    bt_job_add(h, JOB_FORGET, mac);
}
/* Tapping a connected sink is an explicit choice: it replaces any earlier ownership, ends an older attempt and
 * authorizes this MAC. */
static void bt_route_select(const char *mac){
    if(bt_job_pending(mac)){
        bt_connect(mac);
        return;
    }
    bt_attempt_cancel(strcmp(g_at.mac, mac) != 0);
    bt_route_own(mac);
    int rc = ui_route_bt(mac);
    if(rc > 0){                         /* the player is not ready yet: go on as the last step of a connect */
        g_route_wait = 1; g_at.stage = AT_ROUTE; g_at.h = 0; g_at.begin = lv_tick_get();
        snprintf(g_at.mac, sizeof g_at.mac, "%s", mac);
        bt_ops_ensure();
    }
    else if(rc < 0) ui_toast(bt_stage_error(AT_ROUTE));
}

/* ---- details screen (SCR_BT_INFO) --------------------------------------- */
static void info_row(const char *key, const char *val){
    lv_obj_t *r = lv_obj_create(g_info_list);
    g_row_obj = r;
    kit_tag_fill(r, KIT_CARD, KIT_FILL_NEUTRAL);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, 250, 40);
    lv_obj_set_style_radius(r, 8, 0);
    lv_obj_set_style_bg_color(r, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_50, 0);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_t *k = lv_label_create(r);
    lv_label_set_text(k, tr(key));
    lv_obj_set_pos(k, 12, 11);
    lv_obj_set_style_text_font(k, TF(UI_14), 0);
    lv_obj_set_style_text_color(k, TC(TEXT_MUTED), 0);
    lv_obj_t *v = lv_label_create(r);
    g_row_val = v;
    lv_label_set_text(v, val && val[0] ? val : "-");
    lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(v, 96, 11); lv_obj_set_width(v, 142);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
    const lv_font_t *font = TF(USER_14);   /* "Name" value = device name: Cyrillic/CJK-capable (issue #3) */
    lv_obj_set_style_text_font(v, font, 0);
    /* The Name row sets a two-line height in bt_info_build. */
    lv_obj_set_height(v, lv_font_get_line_height(font));
    lv_obj_set_style_text_color(v, TC(TEXT_PRIMARY), 0);
}
/* Forget (unpair + untrust) the selected device, then return to the list + rescan (C13). */
static void info_forget_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    bt_info_cancel();
    bt_forget(g_sel_mac);       /* nonblocking: the result toast follows when the job ends */
    screen_back();
    if(g_scan_timer) lv_timer_del(g_scan_timer);
    g_scan_timer = lv_timer_create(scan_timer_cb, 3000, NULL);
    lv_timer_set_repeat_count(g_scan_timer, 1);
}
static void info_action_row(const char *label, lv_event_cb_t cb){
    lv_obj_t *r = lv_button_create(g_info_list);
    kit_tag_fill(r, KIT_ROW, KIT_FILL_NEUTRAL);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, 250, 44);
    lv_obj_set_style_radius(r, 8, 0);
    int danger=!strcmp(label,"Forget This Device");
    lv_obj_set_style_bg_color(r, danger ? TC(DANGER_SURFACE) : TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(r, TC(DANGER_SURFACE_PRESSED), LV_STATE_PRESSED);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    ui_on(r, cb, LV_EVENT_CLICKED, NULL, "bt.cb", UI_CORE);
    lv_obj_t *t = lv_label_create(r);
    lv_label_set_text(t, tr(label)); lv_obj_center(t);
    lv_obj_set_style_text_font(t, TF(UI_14), 0);
    lv_obj_set_style_text_color(t, danger ? TC(STATUS_DANGER) : TC(TEXT_PRIMARY), 0);
}
static void info_audio_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED || !g_info_connected) return;
    if(ui_receiver_active()) ui_toast("Return to Local first");
    else if(ui_cast_session_active()) ui_toast("Stop beaming to change this");
    else bt_route_select(g_sel_mac);
}
static void info_rename_cb(lv_event_t *e){
    if(lv_event_get_code(e)==LV_EVENT_CLICKED && g_inf_name)
        dnui_paired(g_sel_mac,g_info_name);
}
static void info_disc_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    bt_info_cancel();
    int was_connected = g_info_connected;
    if(was_connected) bt_disconnect(g_sel_mac); else bt_connect(g_sel_mac);
    screen_back();
    /* Disconnect refreshes when its job ends. Keep the early refresh for connects. */
    if(was_connected) return;
    if(g_scan_timer) lv_timer_del(g_scan_timer);
    g_scan_timer = lv_timer_create(scan_timer_cb, 4000, NULL);
    lv_timer_set_repeat_count(g_scan_timer, 1);
}
static void info_back_cb(lv_event_t *e){ if(lv_event_get_code(e)==LV_EVENT_CLICKED){ bt_info_cancel(); screen_back(); } }

void bt_info_create(lv_obj_t *root){
    lv_obj_set_style_bg_color(root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    ui_header_cb(root, "Device", info_back_cb);   /* shared header */
    g_info_list = lv_obj_create(root);
    lv_obj_remove_style_all(g_info_list);
    lv_obj_set_pos(g_info_list, 55, 78); lv_obj_set_size(g_info_list, 250, 190);
    lv_obj_set_style_bg_opa(g_info_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_row(g_info_list, 8, 0);
    lv_obj_set_flex_flow(g_info_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_info_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_dir(g_info_list, LV_DIR_VER);
    touch_scroll_attach(g_info_list);
    lv_obj_set_scrollbar_mode(g_info_list, LV_SCROLLBAR_MODE_OFF);

    /* Disconnect button under the info rows */
    lv_obj_t *db = lv_button_create(root);
    kit_tag_fill(db, KIT_BUTTON, KIT_FILL_NEUTRAL);
    g_info_button=db;
    lv_obj_remove_style_all(db);
    lv_obj_set_pos(db, 188, 278); lv_obj_set_size(db, 108, 38);
    lv_obj_set_ext_click_area(db,6);
    lv_obj_set_style_radius(db, 12, 0);
    lv_obj_set_style_bg_color(db, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(db, LV_OPA_COVER, 0);
    ui_on(db, info_disc_cb, LV_EVENT_CLICKED, NULL, "bt.info_disc", UI_CORE);
    lv_obj_t *dl = lv_label_create(db);
    g_info_button_label=dl;
    lv_label_set_text(dl, tr("Disconnect"));
    lv_obj_center(dl);
    lv_obj_set_style_text_font(dl, TF(UI_14), 0);
    lv_obj_set_style_text_color(dl, TC(TEXT_PRIMARY), 0);
    g_rename=lv_button_create(root); lv_obj_remove_style_all(g_rename);
    kit_tag_fill(g_rename, KIT_BUTTON, KIT_FILL_NEUTRAL);
    lv_obj_set_pos(g_rename,64,278); lv_obj_set_size(g_rename,108,38);
    lv_obj_set_ext_click_area(g_rename,6);
    lv_obj_set_style_radius(g_rename,12,0);
    lv_obj_set_style_bg_color(g_rename,TC(SURFACE),0);
    lv_obj_set_style_bg_opa(g_rename,LV_OPA_COVER,0);
    ui_on(g_rename,info_rename_cb,LV_EVENT_CLICKED,NULL,"bt.rename",UI_CORE);
    lv_obj_t *rename_label=lv_label_create(g_rename); lv_label_set_text(rename_label,tr("Rename"));
    lv_obj_set_style_text_font(rename_label,TF(UI_14),0);
    lv_obj_set_style_text_color(rename_label,TC(TEXT_PRIMARY),0); lv_obj_center(rename_label);

}

static void bt_info_build(void){
    bt_info_cancel();
    touch_scroll_model_reset(g_info_list);
    lv_obj_clean(g_info_list);
    g_inf_name = g_inf_conn = g_inf_paired = NULL;
    g_info_name[0]=0;
    if(g_info_button) lv_obj_add_state(g_info_button,LV_STATE_DISABLED);
    const char *wait = tr("Checking...");   /* the query runs in the background: opening never waits for it */
    info_row("Name", wait);      g_inf_name = g_row_val;
    int lh=lv_font_get_line_height(lv_obj_get_style_text_font(g_inf_name,LV_PART_MAIN));
    int ls=lv_obj_get_style_text_line_space(g_inf_name,LV_PART_MAIN);
    lv_obj_set_height(g_inf_name,2*lh+ls);
    lv_obj_set_height(g_row_obj,2*lh+ls+22);
    info_row("Address", g_sel_mac);
    info_row("Connected", wait); g_inf_conn = g_row_val;
    info_row("Paired", wait);    g_inf_paired = g_row_val;
    info_row("Audio", tr("On"));
    info_action_row("Use for audio",info_audio_cb);
    g_audio=lv_obj_get_child(g_info_list,-1); lv_obj_add_state(g_audio,LV_STATE_DISABLED);
    if(g_rename) lv_obj_add_state(g_rename,LV_STATE_DISABLED);
    info_action_row("Forget This Device", info_forget_cb);   /* C13: unpair + untrust */
}
void bt_info_open(void){
    if(!g_info_list || !bt_mac_valid(g_sel_mac)) return;
    bt_info_build(); screen_show(SCR_BT_INFO); bt_info_begin(g_sel_mac);
}
#ifdef DISKOS_HOST
void bt_info_fixture(const char *alias,int connected){
    strcpy(g_sel_mac,"AA:BB:CC:DD:EE:FF"); bt_info_build();
    char info[768]; snprintf(info,sizeof info,"Device %s (public)\n\tAlias: %s\n\tName: Original headphones\n\tConnected: %s\n\tPaired: yes\n\tIcon: audio-headphones\n",g_sel_mac,alias,connected?"yes":"no");
    bt_info_apply(info); screen_show(SCR_BT_INFO);
}
#endif

void bt_info_refresh(void){
    if(g_inf_name) lv_label_set_text(g_inf_name,tr("Checking..."));
    bt_info_begin(g_sel_mac);
}

/* ---- device list -------------------------------------------------------- */
typedef struct { char mac[20], name[249]; int flags; } bt_row_t;
static int g_next_row;

static void scan_begin_rows(void){ g_next_row = 0; }
static void scan_end_rows(void){
    if((int)lv_obj_get_child_count(g_list) > g_next_row)
        touch_scroll_model_reset(g_list);
    while((int)lv_obj_get_child_count(g_list) > g_next_row)
        lv_obj_delete(lv_obj_get_child(g_list, -1));
}

static void row_free_cb(lv_event_t *e){ free(lv_obj_get_user_data(lv_event_get_target(e))); }
static void dev_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    lv_obj_t *row = lv_event_get_target(e);
    const bt_row_t *data = lv_obj_get_user_data(row);
    if(!data) return;
    const char *mac = data->mac;
    int connected = data->flags;
    if(connected){
        snprintf(g_sel_mac, sizeof g_sel_mac, "%s", mac);
        bt_info_open();
    } else {
        bt_connect(mac);
        char m[64]; snprintf(m, sizeof m, "%s " LV_SYMBOL_BLUETOOTH, tr("Connecting"));
        list_msg(m);
        /* re-list shortly so the new connection picks up its checkmark */
        if(g_scan_timer) lv_timer_del(g_scan_timer);
        g_scan_timer = lv_timer_create(scan_timer_cb, 4000, NULL);
        lv_timer_set_repeat_count(g_scan_timer, 1);
    }
}

static void add_dev_row(const char *mac, const char *name, int connected){
    lv_obj_t *r = NULL;
    bt_row_t *data = NULL;
    int count = (int)lv_obj_get_child_count(g_list);
    for(int i = g_next_row; i < count; ++i){
        lv_obj_t *child = lv_obj_get_child(g_list, i);
        bt_row_t *item = lv_obj_get_user_data(child);
        if(item && !strcasecmp(item->mac, mac)){ r = child; data = item; break; }
    }
    if(!r){
        data = calloc(1, sizeof *data);
        if(!data) return;
        r = lv_button_create(g_list);
        if(!r){ free(data); return; }
        snprintf(data->mac, sizeof data->mac, "%.17s", mac);
        data->flags = -1;
        lv_obj_set_user_data(r, data);
        ui_on(r, dev_cb, LV_EVENT_CLICKED, NULL, "bt.dev", UI_CORE);
        lv_obj_add_event_cb(r, row_free_cb, LV_EVENT_DELETE, NULL);
    }
    if(lv_obj_get_child(g_list, g_next_row) != r){
        touch_scroll_model_reset(g_list);
        lv_obj_move_to_index(r, g_next_row);
    }
    ++g_next_row;
    if(data->flags == connected && !strcmp(data->name, name)) return;
    data->flags = connected;
    snprintf(data->name, sizeof data->name, "%s", name);
    lv_obj_clean(r);
    lv_obj_remove_style_all(r);
    kit_tag_fill(r, KIT_ROW, KIT_FILL_NEUTRAL);
    lv_obj_set_size(r, 268, 46);
    lv_obj_set_style_radius(r, 8, 0);
    lv_obj_set_style_bg_color(r, ((connected&1) ? TC(CONNECTED_SURFACE) : TC(SURFACE)), 0);
    lv_obj_set_style_bg_opa(r, (connected&1) ? LV_OPA_COVER : LV_OPA_50, 0);
    lv_obj_set_style_bg_color(r, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);

    int tx = 12;
    if(connected & 1){
        lv_obj_t *ck = lv_label_create(r);
        lv_label_set_text(ck, LV_SYMBOL_OK);
        lv_obj_set_pos(ck, 12, 15);
        lv_obj_set_style_text_font(ck, TF(UI_14), 0);
        lv_obj_set_style_text_color(ck, TC(STATUS_INFO), 0);
        tx = 34;
    }
    lv_obj_t *t = lv_label_create(r);
    lv_label_set_text(t, name);
    lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
    lv_obj_set_pos(t, tx, 13); lv_obj_set_size(t, 220 - tx, 20);
    lv_obj_set_style_text_font(t, TF(USER_16), 0);   /* BT device names are user data: Cyrillic/CJK-capable (issue #3) */
    lv_obj_set_style_text_color(t, TC(TEXT_PRIMARY), 0);

    lv_obj_t *ic = lv_label_create(r);
    lv_label_set_text(ic, LV_SYMBOL_BLUETOOTH);
    lv_obj_set_pos(ic, 240, 14);
    lv_obj_set_style_text_font(ic, TF(UI_14), 0);
    lv_obj_set_style_text_color(ic, ((connected&1) ? TC(STATUS_INFO) : TC(TEXT_MUTED)), 0);
}

/* Workers query BlueZ; only the main thread touches the list. */
enum { SCAN_REFRESH = 1, SCAN_PAIRED, SCAN_DISCOVERY, SCAN_RECHECK };
static int64_t g_discovery_end;           /* g_scan_mu */
enum { SCAN_ROWS = 40, SCAN_SEEN = 320 };
typedef struct { char mac[20]; char name[249]; int connected; } bt_scan_dev_t;
static pthread_mutex_t g_scan_mu = PTHREAD_MUTEX_INITIALIZER;
static bt_scan_dev_t g_scan_res[SCAN_ROWS];
typedef struct scan_other {
    struct scan_other *next;
    char mac[20];
    int in_paired;
} scan_other_t;
static scan_other_t *g_scan_other;        /* g_scan_mu; pruned on each complete paired read */
static int g_scan_other_can_add;          /* g_scan_mu; a complete paired read enabled additions */
static unsigned g_scan_revision;         /* confirmed actions within a worker generation */
static int g_scan_n, g_scan_done, g_scan_dirty;
static unsigned g_scan_gen;
static int g_scan_phase;                  /* immutable for a worker's generation */
static lv_timer_t *g_scanpoll_timer;
static int g_scan_pending;                /* main thread: queued refresh or rescan */
static void scan_launch(int phase);

/* The search for new devices. Measured on the Disc (BlueZ 5.54, music playing): of a plain 13 s "scan on" only one 5 s
 * inquiry looks for audio devices, the rest is Bluetooth LE and a pause; it missed a discoverable device in more than half
 * the tries. 40 s of classic inquiry found it in 5 of 6. A search that runs during a connect makes that slow or fail, so
 * Connect, leaving the page and Bluetooth off end it: the session looks for its file five times a second. */
#define SEARCH_FILE "/tmp/.diskos_bt_search"
enum { SEARCH_S = 40, SEARCH_LIMIT_MS = 60000 };
static int search_start(void){
    char cmd[320];
    snprintf(cmd, sizeof cmd, ": >" SEARCH_FILE "; (printf 'menu scan\\ntransport bredr\\nback\\nscan on\\n'; i=0; "
             "while [ $i -lt %d ] && [ -e " SEARCH_FILE " ]; do usleep 200000; i=$((i+1)); done; echo quit) | bluetoothctl >/dev/null 2>&1 &", SEARCH_S * 5);
    return system(cmd) == 0;
}
static void search_end(void){
    unlink(SEARCH_FILE);
    if(g_scan_pending == SCAN_PAIRED) g_scan_pending = 0;
    pthread_mutex_lock(&g_scan_mu);
    if(g_scan_phase == SCAN_DISCOVERY) g_discovery_end = 0;
    pthread_mutex_unlock(&g_scan_mu);
}
/* After Disconnect or Forget: the list is read afresh now, not when the running search has ended, then the search goes on. */
static void search_again(void){
    if(!g_scanpoll_timer || g_scan_phase != SCAN_DISCOVERY) return;
    search_end();
    g_scan_pending = SCAN_PAIRED;
}
/* Quick Settings and the screensaver only cover the page: it is the same page when they go. */
static int search_page(void){
    static int page;
    int s = screen_current();
    if(s != SCR_QUICK && s != SCR_SAVER) page = s == SCR_BT || s == SCR_BT_INFO;
    return page;
}
/* Main loop: nobody looks at the list any more. */
void bt_search_page_tick(void){
    static int was;
    int on = search_page();
    if(was && !on) search_end();
    was = on;
}

static int scan_find(const bt_scan_dev_t *res, int n, const char *mac){
    for(int i = 0; i < n; i++) if(!strcasecmp(res[i].mac, mac)) return i;
    return -1;
}

static int scan_current(unsigned gen){
    pthread_mutex_lock(&g_scan_mu);
    int current = gen == g_scan_gen;
    pthread_mutex_unlock(&g_scan_mu);
    return current;
}

static int scan_sync_rows(unsigned *revision, bt_scan_dev_t *res, int *n){
    pthread_mutex_lock(&g_scan_mu);
    int changed = *revision != g_scan_revision;
    if(changed){
        *revision = g_scan_revision;
        *n = g_scan_n;
        memcpy(res, g_scan_res, *n * sizeof *res);
    }
    pthread_mutex_unlock(&g_scan_mu);
    return changed;
}

static void scan_publish(unsigned gen, unsigned revision, const bt_scan_dev_t *res, int n, int done){
    int wake = 0;
    pthread_mutex_lock(&g_scan_mu);
    if(gen == g_scan_gen){
        int fresh = res && revision == g_scan_revision && (g_scan_phase != SCAN_RECHECK || done);
        int changed = fresh && n != g_scan_n;
        for(int i = 0; fresh && !changed && i < n; ++i){
            changed = strcasecmp(res[i].mac, g_scan_res[i].mac) ||
                      strcmp(res[i].name, g_scan_res[i].name) ||
                      res[i].connected != g_scan_res[i].connected;
        }
        if(changed){
            memcpy(g_scan_res, res, n * sizeof *res);
            g_scan_n = n;
            g_scan_dirty = 1;
        }
        g_scan_done = done;
        wake = changed || done;
    }
    pthread_mutex_unlock(&g_scan_mu);
    if(wake) ui_notify(UI_WAKE_BT);
}

/* The caller holds g_scan_mu for lookup and mutation together. */
static scan_other_t **scan_other_slot(const char *mac){
    scan_other_t **p = &g_scan_other;
    while(*p && strcasecmp((*p)->mac, mac)) p = &(*p)->next;
    return p;
}

static void scan_other_drop(scan_other_t **p){
    scan_other_t *old = *p;
    if(old){ *p = old->next; free(old); }
}

static int scan_known_other(unsigned gen, const char *mac, int paired_read){
    pthread_mutex_lock(&g_scan_mu);
    scan_other_t *p = gen == g_scan_gen ? *scan_other_slot(mac) : NULL;
    int found = p != NULL;
    if(found && paired_read) p->in_paired = 1;
    pthread_mutex_unlock(&g_scan_mu);
    return found;
}

static void scan_note_other(unsigned gen, unsigned revision, const char *mac, int other){
    pthread_mutex_lock(&g_scan_mu);
    if(gen == g_scan_gen && revision == g_scan_revision){
        scan_other_t **p = scan_other_slot(mac);
        if(!other) scan_other_drop(p);
        else if(!*p && g_scan_other_can_add){
            *p = calloc(1, sizeof **p);
            if(*p){
                memcpy((*p)->mac, mac, 18);
                (*p)->in_paired = 1;
            }
        }
    }
    pthread_mutex_unlock(&g_scan_mu);
}

/* BlueZ 5.54 exposes the paired records with paired-devices. */
static char *scan_read_devices(unsigned gen, const char *cmd, char *small, int cap){
    char *out = small;
    for(;;){
        pthread_mutex_lock(&g_scan_mu);
        unsigned h = gen == g_scan_gen ? proc_start(cmd, 1000, cap) : 0;
        pthread_mutex_unlock(&g_scan_mu);
        int r = h ? proc_wait(h, out, cap) : PROC_FAILED;
        if(r == PROC_COMPLETE) return out;
        if(out != small) free(out);
        if(r != PROC_TRUNCATED || cap >= PROC_OUTPUT || !scan_current(gen)) return NULL;
        cap = cap > PROC_OUTPUT / 2 ? PROC_OUTPUT : cap * 2;
        out = malloc((size_t)cap);
        if(!out) return NULL;
    }
}

/* Paired records show at once; discovery's info removes the ones whose Icon is not audio. */
static void scan_paired(unsigned gen, unsigned revision, bt_scan_dev_t *res, int *n){
    char small[8192];
    char *buf = scan_read_devices(gen, "bluetoothctl paired-devices 2>/dev/null", small, sizeof small);
    if(!buf) return;
    pthread_mutex_lock(&g_scan_mu);
    if(gen == g_scan_gen)
        for(scan_other_t *p = g_scan_other; p; p = p->next) p->in_paired = 0;
    pthread_mutex_unlock(&g_scan_mu);
    bt_scan_dev_t paired[SCAN_ROWS] = {0};
    int count = 0;
    char *save;
    for(char *l = strtok_r(buf, "\r\n", &save); l && scan_current(gen); l = strtok_r(NULL, "\r\n", &save)){
        if(strncmp(l, "Device ", 7) || strlen(l) < 24) continue;
        char mac[20] = {0};
        memcpy(mac, l+7, 17);
        if(!bt_mac_valid(mac) || scan_known_other(gen, mac, 1) ||
           count == SCAN_ROWS || scan_find(paired, count, mac) >= 0) continue;
        bt_scan_dev_t *d = &paired[count];
        memcpy(d->mac, mac, sizeof mac);
        const char *name = l[24] == ' ' && l[25] ? l+25 : d->mac;
        snprintf(d->name, sizeof d->name, "%s", name);
        int old = scan_find(res, *n, d->mac);
        d->connected = 2 | (old >= 0 ? res[old].connected & 1 : 0);
        count++;
    }
    if(buf != small) free(buf);
    pthread_mutex_lock(&g_scan_mu);
    if(gen == g_scan_gen && revision == g_scan_revision){
        g_scan_other_can_add = 1;
        scan_other_t **p = &g_scan_other;
        while(*p){
            if(!(*p)->in_paired) scan_other_drop(p);
            else p = &(*p)->next;
        }
    }
    pthread_mutex_unlock(&g_scan_mu);
    memcpy(res, paired, count * sizeof *res);
    *n = count;
    scan_publish(gen, revision, res, *n, 0);
}

static int scan_nearby(unsigned gen, unsigned *revision, bt_scan_dev_t *res, int *n, char seen[][20], int *nseen, int recheck){
    char small[8192];
    char *buf = scan_read_devices(gen, "bluetoothctl devices 2>/dev/null", small, sizeof small);
    if(!buf) return 0;
    unsigned char visited[SCAN_ROWS] = {0};
    int pass_start = SCAN_SEEN;  /* unresolved MACs at the tail, for this pass only */
    char *save;
    for(char *l = strtok_r(buf, "\r\n", &save); l && scan_current(gen); l = strtok_r(NULL, "\r\n", &save)){
        if(strncmp(l, "Device ", 7) || strlen(l) < 24) continue;
        char mac[20] = {0};
        memcpy(mac, l+7, 17);
        if(!bt_mac_valid(mac)) continue;
        scan_sync_rows(revision, res, n);
        int row = scan_find(res, *n, mac);
        int saved_other = row < 0 && scan_known_other(gen, mac, 0);
        if(row < 0 && *n == SCAN_ROWS && !saved_other) continue;
        int i = 0;
        while(i < *nseen && strcasecmp(seen[i], mac)) i++;
        if(i < *nseen) continue;
        i = pass_start;
        while(i < SCAN_SEEN && strcasecmp(seen[i], mac)) i++;
        if(i < SCAN_SEEN) continue;
        /* A listed nearby speaker can outlast a failed info lookup. Restore its
         * last observation once; a later definite non-audio Icon removes it. */
        if(recheck){
            pthread_mutex_lock(&g_scan_mu);
            int old = gen == g_scan_gen && *revision == g_scan_revision
                      ? scan_find(g_scan_res, g_scan_n, mac) : -1;
            if(old >= 0 && !visited[old]){
                visited[old] = 1;
                if(row < 0 && !saved_other && *n < SCAN_ROWS && !(g_scan_res[old].connected & 2)){
                    row = (*n)++;
                    res[row] = g_scan_res[old];
                }
            }
            pthread_mutex_unlock(&g_scan_mu);
        }
        char cmd[128], info[2048], icon[64], cv[16], alias[249];
        snprintf(cmd, sizeof cmd, "bluetoothctl info %s 2>/dev/null", mac);
        if(!run_cap(cmd, info, sizeof info)) continue;
        int has_icon = bt_info_prop(info, "Icon:", icon, sizeof icon);
        /* An unresolved device may gain its icon in a later snapshot. */
        char pv[16];
        int have_paired = bt_info_prop(info, "Paired:", pv, sizeof pv);
        int paired = saved_other || (row >= 0 && (res[row].connected & 2));
        if(have_paired) paired = !strcmp(pv, "yes");
        if(*nseen < pass_start){
            int slot = has_icon ? (*nseen)++ : --pass_start;
            memcpy(seen[slot], mac, sizeof mac);
        }
        if(has_icon && strncmp(icon, "audio", 5)){
            if(have_paired || row >= 0) scan_note_other(gen, *revision, mac, paired);
            if(row < 0) continue;
            --*n;
            memmove(res + row, res + row + 1, (*n - row) * sizeof *res);
            scan_publish(gen, *revision, res, *n, 0);
            continue;
        }
        int provisional = saved_other && have_paired && paired;
        if(has_icon || have_paired) scan_note_other(gen, *revision, mac, 0);
        if(row < 0 && (*n == SCAN_ROWS || (!has_icon && !provisional))) continue;
        int flags = row < 0 ? (paired ? 2 : 0) : res[row].connected;
        if(row < 0) row = (*n)++;
        bt_scan_dev_t *d = &res[row];
        memcpy(d->mac, mac, sizeof mac);
        const char *name = l[24] == ' ' && l[25] ? l+25 : mac;
        if((bt_info_prop(info, "Alias:", alias, sizeof alias) && alias[0]) ||
           (bt_info_prop(info, "Name:", alias, sizeof alias) && alias[0])) name = alias;
        snprintf(d->name, sizeof d->name, "%s", name);
        if(bt_info_prop(info, "Connected:", cv, sizeof cv)) flags = (flags & 2) | !strcmp(cv, "yes");
        if(have_paired) flags = (flags & 1) | (paired ? 2 : 0);
        d->connected = flags;
        scan_publish(gen, *revision, res, *n, 0);
    }
    if(buf != small) free(buf);
    return 1;
}

static void *scan_worker(void *arg){
    unsigned gen = (unsigned)(intptr_t)arg;
    bt_scan_dev_t res[SCAN_ROWS];
    pthread_mutex_lock(&g_scan_mu);
    int current = gen == g_scan_gen;
    int phase = g_scan_phase, n = g_scan_n;
    unsigned revision = g_scan_revision;
    memcpy(res, g_scan_res, n * sizeof *res);
    pthread_mutex_unlock(&g_scan_mu);
    if(!current) return NULL;
    unsigned initial_revision = revision;
    int valid = 1;
    if(phase != SCAN_DISCOVERY){
        do {
            scan_paired(gen, revision, res, &n);
        } while(phase != SCAN_RECHECK && scan_current(gen) && scan_sync_rows(&revision, res, &n));
    }
    if(phase != SCAN_PAIRED){
        char seen[SCAN_SEEN][20]; int nseen = 0;
        /* Re-read during the search and once after its end, which search_end can bring forward. */
        while(scan_current(gen)){
            int64_t now = bt_probe_now();
            int recheck = phase == SCAN_RECHECK;
            if(!scan_nearby(gen, &revision, res, &n, seen, &nseen, recheck) && recheck) valid = 0;
            pthread_mutex_lock(&g_scan_mu);
            int64_t end = phase == SCAN_DISCOVERY ? g_discovery_end : -1;
            pthread_mutex_unlock(&g_scan_mu);
            if(now < 0 || now >= end) break;
            int64_t wait = end - bt_probe_now();
            if(wait > 2500) wait = 2500;
            if(wait > 0) usleep((useconds_t)wait * 1000);
        }
    }
    if(phase == SCAN_RECHECK) revision = initial_revision;
    scan_publish(gen, revision, valid ? res : NULL, n, 1);
    return NULL;
}

static void scan_render(void){
    if(!g_list) return;
    static bt_scan_dev_t local[SCAN_ROWS]; int n;
    pthread_mutex_lock(&g_scan_mu);
    n = g_scan_n;
    memcpy(local, g_scan_res, n * sizeof *local);
    pthread_mutex_unlock(&g_scan_mu);
    if(!n){ list_msg("No audio devices found"); return; }
    int scroll = lv_obj_get_scroll_y(g_list);
    scan_stop();
    scan_begin_rows();
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    for(int priority = 0; priority < 3; priority++){
        for(int i = 0; i < n; i++){
            int order = local[i].connected & 2 ? !(local[i].connected & 1) : 2;
            if(order == priority) add_dev_row(local[i].mac, local[i].name, local[i].connected);
        }
    }
    scan_end_rows();
    kit_list_model_changed(g_list);
    if(scroll > 0) lv_obj_scroll_to_y(g_list, scroll, LV_ANIM_OFF);
}

/* A timeout drops the worker generation and keeps the rows already published. */
static void scan_deliver(int timeout){
    if(!g_scanpoll_timer) return;
    pthread_mutex_lock(&g_scan_mu);
    int done = g_scan_done, dirty = g_scan_dirty, n = g_scan_n;
    g_scan_dirty = 0;
    if(timeout && !done) g_scan_gen++;
    pthread_mutex_unlock(&g_scan_mu);

    int complete = done || timeout;
    if(n && (dirty || timeout)) scan_render();
    else if(!n && complete && g_scan_phase != SCAN_PAIRED) scan_render();
    else if(!n && dirty && !g_scan_icon) list_msg_scanning();
    if(!complete) return;
    lv_timer_del(g_scanpoll_timer); g_scanpoll_timer = NULL;
    if(g_scan_phase == SCAN_PAIRED){
        if(!n && !g_scan_icon) list_msg_scanning();
        if(g_at.stage == AT_IDLE && search_page() && search_start()){
            scan_launch(SCAN_DISCOVERY);
            return;
        }
        if(!n) scan_render();
    }
    if(g_scan_pending){
        int phase = g_scan_pending; g_scan_pending = 0;
        scan_launch(phase);
    }
}

static void scanpoll_cb(lv_timer_t *t){
    if(t == g_scanpoll_timer) scan_deliver(1);
}

static void scan_launch(int phase){
    pthread_mutex_lock(&g_scan_mu);
    if(phase == SCAN_DISCOVERY) g_discovery_end = bt_probe_now() + SEARCH_S * 1000 + 500;
    else g_scan_other_can_add = 0;
    g_scan_phase = phase;
    g_scan_done = g_scan_dirty = 0;
    unsigned gen = ++g_scan_gen;
    pthread_mutex_unlock(&g_scan_mu);
    g_scanpoll_timer = lv_timer_create(scanpoll_cb, SEARCH_LIMIT_MS, NULL);
    if(!g_scanpoll_timer){
        g_scan_pending = 0;
        scan_render();   /* cached rows, or "No audio devices found" */
        return;
    }
    pthread_t th;
    if(pthread_create(&th, NULL, scan_worker, (void*)(intptr_t)gen) == 0) pthread_detach(th);
    else scan_deliver(1);
}

/* A confirmed action changes the cached row immediately. An in-flight read
 * predating it cannot overwrite it. Finish the pass before rechecking. */
static void scan_after_action(const char *mac, int forgotten){
    pthread_mutex_lock(&g_scan_mu);
    if(mac){
        ++g_scan_revision;
        if(forgotten) scan_other_drop(scan_other_slot(mac));
    }
    int i = mac ? scan_find(g_scan_res, g_scan_n, mac) : -1;
    if(i >= 0 && forgotten){
        --g_scan_n;
        memmove(g_scan_res + i, g_scan_res + i + 1,
                (g_scan_n - i) * sizeof *g_scan_res);
    } else if(i >= 0){
        g_scan_res[i].connected = 3;
    }
    int n = g_scan_n;
    pthread_mutex_unlock(&g_scan_mu);

    if(n) scan_render();
    else if(!g_scan_icon) list_msg_scanning();
    if(!g_scanpoll_timer) scan_launch(n ? SCAN_RECHECK : SCAN_REFRESH);
    else if(g_scan_phase != SCAN_PAIRED && !g_scan_pending) g_scan_pending = SCAN_RECHECK;
}

static void scan_kick(void){
    scan_after_action(NULL, 0);
}

static void scan_timer_cb(lv_timer_t *t){
    (void)t;
    if(g_scan_timer){ lv_timer_del(g_scan_timer); g_scan_timer = NULL; }
    scan_kick();   /* enumerate off-thread; scanpoll_cb renders when done (no main-thread freeze) */
}
/* Cancel every pending scan artifact and abandon any in-flight worker (bump gen so its
 * late result is dropped). Used when Bluetooth is turned off so a delayed scan can't
 * render device rows over the "Bluetooth is off" message. */
static void scan_abort(void){
    ++g_radio_generation;
    for(int i = 0; i < PROC_SLOTS; ++i){
        if(g_jobs[i].h && g_jobs[i].kind == JOB_FORGET)
            g_jobs[i].kind = JOB_DRAIN;
    }
    if(g_scan_timer){ lv_timer_del(g_scan_timer); g_scan_timer = NULL; }
    if(g_scanpoll_timer){ lv_timer_del(g_scanpoll_timer); g_scanpoll_timer = NULL; }
    if(g_scanwait_timer){ lv_timer_del(g_scanwait_timer); g_scanwait_timer = NULL; }  /* cancel the bt_open observer too */
    search_end();
    g_scan_pending = 0;
    pthread_mutex_lock(&g_scan_mu);
    while(g_scan_other) scan_other_drop(&g_scan_other);
    g_scan_gen++; g_scan_n = g_scan_dirty = g_scan_done = 0;
    pthread_mutex_unlock(&g_scan_mu);
}
static void start_scan(void){
    if(!bt_on()){ list_msg("Bluetooth is off"); return; }

    pthread_mutex_lock(&g_scan_mu);
    int n = g_scan_n;
    pthread_mutex_unlock(&g_scan_mu);

    if(n) scan_render();
    else if(!g_scan_icon) list_msg_scanning();

    if(g_scanpoll_timer){
        g_scan_pending = SCAN_PAIRED;
        return;
    }
    scan_launch(SCAN_PAIRED);
}

/* ---- radio toggle ------------------------------------------------------- */
/* bt_enable() is slow (rfkill cycle + patchram firmware download + hci0 bring-up,
 * several seconds). A fixed settle timer would either fire too early ("No audio
 * devices found" before the radio is up) or never actively scan. Poll bt_on()
 * until the adapter is Powered, then run a real scan. */
static lv_timer_t *g_radio_timer;
static uint32_t    g_radio_start;
static void radio_on_poll_cb(lv_timer_t *t){
    if(t != g_radio_timer) return;
    if(cfg_get_int("bt_on", 0) != 1){ lv_timer_del(t); g_radio_timer = NULL; return; }
    /* An earlier stack may still be Powered while this start waits for teardown. */
    if(access("/tmp/bt_enabling", F_OK) != 0 && bt_on()){
        lv_timer_del(g_radio_timer); g_radio_timer = NULL;
        bt_ensure_services();
        bt_autoroute_start();
        start_scan();
        return;
    }
    if(lv_tick_elaps(g_radio_start) > 30500){   /* give the 28.25s On worker time to publish its result */
        lv_timer_del(g_radio_timer); g_radio_timer = NULL;
        /* bring-up failed: drop the persisted intent so the QS tile + boot-restore don't keep
         * showing/enforcing "on" for a radio that never came up. Tear the stack down so the cleared
         * intent matches a real off state (a late/half-started enable can't linger powered), and
         * sync the screen switch. */
        cfg_set_int("bt_on", 0);
        if(g_sw) lv_obj_clear_state(g_sw, LV_STATE_CHECKED);
        bt_disable();
        list_msg("Couldn't turn on Bluetooth");
    }
}
/* The one Bluetooth power path. An explicit enable
 * replaces the boot-restore observer with its own radio poll (bt_enable); Off cancels both (bt_disable). */
int bt_power_pending(void){ return g_radio_timer != NULL; }   /* a start made here is still waiting for the adapter */
static int bt_power_off_ready(void){
    if(!ui_route_mac()[0] || ui_route_analog() == 0) return 1;
    if(g_sw) lv_obj_add_state(g_sw, LV_STATE_CHECKED);
    ui_toast(tr("Couldn't switch output - try again"));
    return 0;
}
int bt_power_set(int on){
    if(!on && !bt_power_off_ready()) return -1;
    bt_boot_off_cancel();
    if(on){
        cfg_set_int("bt_on", 1);atomic_store(&g_bt_radio_observed,1);   /* persist intent so boot restores it (mirror WiFi) */
        bt_enable();
        char m[64]; snprintf(m, sizeof m, "%s " LV_SYMBOL_BLUETOOTH, tr("Turning on"));
        list_msg(m);
        g_radio_start = lv_tick_get();
        if(g_scanwait_timer){ lv_timer_del(g_scanwait_timer); g_scanwait_timer = NULL; }  /* radio poll owns bring-up now - keep the two mutually exclusive */
        if(g_radio_timer) lv_timer_del(g_radio_timer);
        g_radio_timer = lv_timer_create(radio_on_poll_cb, 1000, NULL);
    } else {
        cfg_set_int("bt_on", 0);atomic_store(&g_bt_radio_observed,0);   /* OFF before teardown so boot-restore won't resurrect it */
        if(g_radio_timer){ lv_timer_del(g_radio_timer); g_radio_timer = NULL; }
        bt_attempt_cancel(0);  /* a pending attempt must not scan_kick() or route while BT is off */
        bt_disable();
        list_msg("Bluetooth is off");
    }
    /* a choice made on the Settings row also shows on the page's switch */
    if(g_sw){ if(on) lv_obj_add_state(g_sw, LV_STATE_CHECKED); else lv_obj_clear_state(g_sw, LV_STATE_CHECKED); }
    return on;
}
static void sw_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_VALUE_CHANGED) return;
    bt_power_set(lv_obj_has_state(g_sw, LV_STATE_CHECKED));
}

/* The Settings switch follows saved intent or the live controller. */
int bt_toggle(void){
    if(bt_power_pending()) return -1;
    int on = bt_power_set(!bt_control_on());
    if(on >= 0) ui_status_refresh();
    return on;
}

/* ---- Bluetooth persistence: restore the radio at boot if it was on (mirrors WiFi) -------
 * diskOS owns a "bt_on" intent (cfg), which starts OFF on a fresh install (bt_init_intent below - it is NOT
 * seeded from stock SYSCONFIG.BT_STATUS); the toggle above persists every change. bt_boot_restore() (called at startup) brings the stack up if
 * the intent is on - bluez then auto-reconnects trusted speakers and bt_autoroute picks them
 * up, so BT audio survives reboots with no BT-screen visit. Uses its OWN poll timer (not
 * g_radio_timer) and never scans (no BT screen at boot). */
void bt_init_intent(void){
    if(cfg_get_int("bt_on", -1) >= 0) return;             /* already owned by diskOS - keep the user's choice */
    /* Default OFF on a fresh diskOS: do NOT inherit stock's SYSCONFIG.BT_STATUS. BT on-by-default put
     * users one tap from the freeze bug (now fixed), and most listening here is wired - so a new install
     * starts with Bluetooth off and the user enables it when they want it. */
    cfg_set_int("bt_on", 0);
}
static lv_timer_t *g_bootrestore_timer;
static uint32_t    g_bootrestore_start;
static int         g_bootrestore_observe;
static void bootrestore_cancel(void){
    if(g_bootrestore_timer){ lv_timer_del(g_bootrestore_timer); g_bootrestore_timer = NULL; }
}
static void bootrestore_poll_cb(lv_timer_t *t){
    if(t != g_bootrestore_timer) return;
    if(cfg_get_int("bt_on", 0) != 1){ bootrestore_cancel(); return; }
    if(bt_on()){
        bootrestore_cancel();
        bt_ensure_services();
        bt_autoroute_start();          /* speaker auto-reconnects -> auto-route routes it */
        return;
    }
    if(g_bootrestore_observe && !g_bt_probe_pending){
        g_bootrestore_observe=0;
        bt_enable(); /* cancels this observer before starting bring-up */
        g_bootrestore_start=lv_tick_get();
        g_bootrestore_timer=lv_timer_create(bootrestore_poll_cb,1000,NULL);
        return;
    }
    if(lv_tick_elaps(g_bootrestore_start) > 30500){       /* patchram + power-on settle */
        bootrestore_cancel();
    }
}

/* Allow time for player connection, its 9s startup settle, and a late HCI attach. */
#define BT_BOOT_OFF_MS 30000u
#define BT_BOOT_OFF_SETTLE_MS 9000u
static lv_timer_t *g_boot_off_timer;
static uint32_t g_boot_off_start;
static uint32_t g_boot_off_confirmed_at;
static unsigned g_boot_off_gen;
static int g_boot_off_confirmed;

void bt_boot_off_cancel(void){
    if(g_boot_off_timer){ lv_timer_del(g_boot_off_timer); g_boot_off_timer = NULL; }
    g_boot_off_confirmed = 0;
}

static int bt_boot_off_source_ok(void){
    int mode = ipc_player_mode();
    return ui_get_source_mode() == 0 && (mode < 0 || mode == 8) &&
           !ui_receiver_in_use() && !ui_cast_session_active() && !ui_route_mac()[0];
}

static int bt_boot_off_allowed(void){
    return g_boot_off_timer && lv_tick_elaps(g_boot_off_start) < BT_BOOT_OFF_MS &&
           cfg_get_int("bt_on", 0) == 0 && bt_boot_off_source_ok();
}

static void boot_off_poll_cb(lv_timer_t *t){
    if(t != g_boot_off_timer) return;
    if(!bt_boot_off_allowed()){ bt_boot_off_cancel(); return; }
    unsigned generation;
    if(!ipc_confirmed_snapshot(&generation)){
        g_boot_off_confirmed = 0;
        ipc_send_probe("02020008");
        return;
    }
    /* The existing reconnect settle does not cover an initial IPC attachment. */
    if(!g_boot_off_confirmed || g_boot_off_gen != generation){
        g_boot_off_confirmed = 1;
        g_boot_off_gen = generation;
        g_boot_off_confirmed_at = lv_tick_get();
        return;
    }
    if(lv_tick_elaps(g_boot_off_confirmed_at) < BT_BOOT_OFF_SETTLE_MS) return;
    /* The Wi-Fi worker can still need Bluetooth's unblocked rfkill to identify
     * stock's both-On arbitration. An unresolved snapshot keeps BT alone. */
    if(fw_has_radio_boot_arbitration() && wifi_connectivity() < 0) return;
    if(!ipc_local_mode_confirmed(generation)){
        ipc_send_probe("02020008");
        return;
    }
    if(!bt_hci_up(1)) return;
    if(!bt_boot_off_allowed()){ bt_boot_off_cancel(); return; }
    if(!ipc_local_mode_confirmed(generation)) return;
    bt_boot_off_cancel();
    fprintf(stderr, "bt: turning off idle controller after stock startup\n");
    bt_disable();
    if(g_sw) lv_obj_clear_state(g_sw, LV_STATE_CHECKED);
    list_msg("Bluetooth is off");
}

void bt_boot_restore(void){
    bootrestore_cancel();   /* replacement/off/already-up paths must not leave an old observer */
    bt_init_intent();
    bt_boot_off_cancel();
    if(cfg_get_int("bt_on", 0) != 1){
        if(bt_boot_off_source_ok()){
            g_boot_off_start = lv_tick_get();
            g_boot_off_timer = lv_timer_create(boot_off_poll_cb, 1000, NULL);
        }
        return;
    }
    if(bt_on()){ bt_ensure_services(); bt_autoroute_start(); return; }   /* already up (UI restart) */
    g_bootrestore_observe=g_bt_probe_pending;
    if(!g_bootrestore_observe)bt_enable();
    g_bootrestore_start = lv_tick_get();
    if(g_bootrestore_timer) lv_timer_del(g_bootrestore_timer);
    g_bootrestore_timer = lv_timer_create(bootrestore_poll_cb, 1000, NULL);
}

static void rescan_cb(lv_event_t *e){ if(lv_event_get_code(e)==LV_EVENT_CLICKED) start_scan(); }
static void back_cb(lv_event_t *e){ if(lv_event_get_code(e)==LV_EVENT_CLICKED) screen_back(); }

void bt_create(lv_obj_t *root){
    lv_obj_set_style_bg_color(root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    ui_header_cb(root, "Bluetooth", back_cb);   /* shared header */

    /* control row: pill with [label + switch]; scan button OUTSIDE, to the
     * right of the switch (still inside the round screen). */
    lv_obj_t *trow = lv_obj_create(root);
    kit_tag_fill(trow, KIT_CARD, KIT_FILL_NEUTRAL);
    lv_obj_remove_style_all(trow);
    lv_obj_set_pos(trow, 50, 64); lv_obj_set_size(trow, 208, 48);
    lv_obj_set_style_radius(trow, 12, 0);
    lv_obj_set_style_bg_color(trow, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(trow, LV_OPA_70, 0);
    lv_obj_clear_flag(trow, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *tl = lv_label_create(trow);
    lv_label_set_text(tl, tr("Bluetooth"));
    lv_obj_set_pos(tl, 16, 14);
    lv_obj_set_style_text_font(tl, TF(UI_16), 0);
    lv_obj_set_style_text_color(tl, TC(TEXT_PRIMARY), 0);

    g_sw = lv_switch_create(trow);
    lv_obj_set_size(g_sw, 46, 24);
    lv_obj_set_ext_click_area(g_sw, 10);
    lv_obj_align(g_sw, LV_ALIGN_RIGHT_MID, -14, 0);
    ui_on(g_sw, sw_cb, LV_EVENT_VALUE_CHANGED, NULL, "bt.sw.value", UI_CORE);

    lv_obj_t *rb = lv_button_create(root);
    kit_tag_fill(rb, KIT_ICON_BUTTON, KIT_FILL_NEUTRAL);
    lv_obj_remove_style_all(rb);
    lv_obj_set_pos(rb, 266, 72); lv_obj_set_size(rb, 36, 32);
    lv_obj_set_ext_click_area(rb, 8);
    lv_obj_set_style_radius(rb, 10, 0);
    lv_obj_set_style_bg_color(rb, TC(SURFACE), 0);
    lv_obj_set_style_bg_opa(rb, LV_OPA_70, 0);
    lv_obj_set_style_bg_color(rb, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
    ui_on(rb, rescan_cb, LV_EVENT_CLICKED, NULL, "bt.rescan", UI_CORE);
    lv_obj_t *rl = lv_label_create(rb);
    lv_label_set_text(rl, LV_SYMBOL_REFRESH);
    lv_obj_set_style_text_font(rl, TF(UI_16), 0);
    lv_obj_set_style_text_color(rl, TC(TEXT_SECONDARY), 0);
    lv_obj_center(rl);

    lv_obj_t *note = lv_label_create(root);
    lv_label_set_text(note, tr("Connect a speaker to play audio"));
    lv_obj_set_pos(note, 30, 120); lv_obj_set_width(note, 300);   /* clear of the card (and a theme's edge under it) */
    lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(note, TF(UI_12), 0);
    lv_obj_set_style_text_color(note, TC(TEXT_FOOTNOTE), 0);

    g_list = lv_obj_create(root);
    lv_obj_remove_style_all(g_list);
    lv_obj_set_pos(g_list, 40, 138); lv_obj_set_size(g_list, 280, 180);
    lv_obj_set_style_pad_bottom(g_list, 44, 0);   /* last row scrolls clear of the round bottom bezel */
    lv_obj_set_style_bg_opa(g_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_row(g_list, 6, 0);
    lv_obj_set_flex_flow(g_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(g_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scroll_dir(g_list, LV_DIR_VER);
    touch_scroll_attach(g_list);
    lv_obj_set_scrollbar_mode(g_list, LV_SCROLLBAR_MODE_OFF);
}

/* Non-destructive "wait for the adapter, then scan" poll used when the BT screen is opened while the
 * radio is on/coming up (from a QS toggle, or brought up externally). Unlike radio_on_poll_cb it NEVER
 * powers BT off on a timeout - it just stops trying, so a flaky bt_on() probe can't kill a live radio. */
static void scanwait_poll_cb(lv_timer_t *t){
    (void)t;
    if(screen_current() != SCR_BT){                 /* user left the BT screen -> stop waiting */
        lv_timer_del(g_scanwait_timer); g_scanwait_timer = NULL; return;
    }
    if(bt_on()){
        lv_timer_del(g_scanwait_timer); g_scanwait_timer = NULL;
        bt_ensure_services(); bt_autoroute_start(); start_scan();
        return;
    }
    if(lv_tick_elaps(g_scanwait_start) > 30500){    /* gave up waiting - do NOT tear the radio down */
        lv_timer_del(g_scanwait_timer); g_scanwait_timer = NULL;
        list_msg(bt_radio_on() ? "Bluetooth is starting up" : "Bluetooth is off");
    }
}

void bt_open(void){
    /* "should BT be on" = the intent OR the live radio. Intent is the reliable signal right after a QS
     * toggle, because bt_enable() rfkill-blocks-then-unblocks, so bt_radio_on() reads 0 for a moment. */
    int want = bt_control_on();
    if(g_sw){
        if(want) lv_obj_add_state(g_sw, LV_STATE_CHECKED);
        else     lv_obj_clear_state(g_sw, LV_STATE_CHECKED);
    }
    screen_show(SCR_BT);
    if(g_scanwait_timer){ lv_timer_del(g_scanwait_timer); g_scanwait_timer = NULL; }
    /* The explicit start keeps its timer and owns the scan when ready. */
    if(bt_power_pending()){
        list_msg_scanning();
    } else if(bt_on()){                                   /* fully up -> scan immediately */
        bt_ensure_services(); bt_autoroute_start(); start_scan();
    } else if(want){                                /* on/coming up (e.g. just toggled from Quick Settings)
                                                     * -> poll until Powered, then scan. NON-destructive:
                                                     * unlike radio_on_poll_cb, this never powers BT off on a
                                                     * timeout, so observing an externally-enabled radio (or a
                                                     * flaky bt_on() probe) can't kill a working controller. */
        list_msg_scanning();
        g_scanwait_start = lv_tick_get();
        g_scanwait_timer = lv_timer_create(scanwait_poll_cb, 1000, NULL);
    } else {
        list_msg("Bluetooth is off");
    }
}

static int bt_monitor_wanted(void){
    return cfg_get_int("bt_on",0) || bt_radio_cached() || g_radio_timer ||
        g_bootrestore_timer || g_scanwait_timer || g_bt_autoroute_timer;
}
/* Main-thread delivery. Raw monitor text never drives routing directly. */
void bt_event_deliver(unsigned topics){
    scan_spinner_sync(ui_screen_backlight_on() && screen_current()==SCR_BT);
    static unsigned seen,player;static int receiver=-1;
    if(radio_monitor_quiescing())return;
    int watch=bt_monitor_wanted();radio_monitor_set_active(watch);
    if(watch && radio_monitor_start()<0 && g_bt_autoroute_timer)
        lv_timer_resume(g_bt_autoroute_timer); /* no worker: retain the original observation deadline */
    unsigned revision=radio_monitor_revision(),generation=ipc_generation();
    int rx=ui_receiver_active();
    int changed=revision!=seen || generation!=player || rx!=receiver;
    seen=revision;player=generation;receiver=rx;
    if(changed){bt_capture_drop_except(NULL);g_autoroute_wait=0;}
    if(g_ops_timer && (changed || (topics&UI_WAKE_BT)))bt_ops_cb(g_ops_timer);
    if(ui_screen_backlight_on()) scan_deliver(0);
    if(watch && (changed || (topics&UI_WAKE_BT)))(void)bt_on();
    if(changed){
        dnui_radio();
        if(g_scanwait_timer)lv_timer_ready(g_scanwait_timer);
    }
    if(g_bt_autoroute_timer && (changed || (g_autoroute_wait && (topics&UI_WAKE_BT))))bt_autoroute_poll_cb(g_bt_autoroute_timer);
}
