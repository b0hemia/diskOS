#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 diskOS contributors
"""Exercise shared transport and pause feedback, with IPC failures and storage holds."""
from pathlib import Path
import os,subprocess,tempfile
app=Path(__file__).resolve().parents[1]
s=(app/'main.c').read_text();hint=s[s.index('static int      g_pp_hint'):s.index('/* set absolute volume')]
scan=s[s.index('void ui_rescan_library(void)'):s.index('/* Poll for scan completion')]
startup=s[s.index('enum startup_action {'):s.index('static void localplayer_workmode_cb(')]
s=(app/'ui.c').read_text();start=s.index('int ui_transport_command(')
local_start=s.index('static int transport_local(',start)
action=s[start:s.index('\n}',local_start)+2]
headers=r'''
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#define LV_SYMBOL_PAUSE "pause"
#define LV_SYMBOL_PLAY "play"
static int g_playing,local=1,book,send_fail,seeks,commands,cancelled,disarmed,hints;
static int scan_busy,scan_fail,sd_allowed=1,scans;
static uint32_t now;
static long g_seek_target_ms,requested_seek;
static uint32_t g_seek_hold_until;
static char *btn_pp="";
static char toast[100],glyph[20];
static unsigned generation, g_play_sent_gen=UINT32_MAX, transport, serial, media, library;
static void ui_note_transport_sent(void){g_play_sent_gen=generation;}
static int modes_output_busy(void){ return 0; }   /* no output switch in flight: the transport path is under test */
static int ui_receiver_active(void){ return 0; }   /* Local transport under test: no receiver owns playback */
static int ui_receiver_transport(const char *c){ (void)c; return -1; }
static int cancel_ok=1,cancels; static int scanner_cancel(void){ cancels++; return cancel_ok; }   /* Rescan during a scan = Stop */
typedef struct { char path[40]; long position_ms,duration_ms; int have_track,state; } track_state_t;
static track_state_t state;
static uint32_t lv_tick_get(void){return now;}
static int ui_is_playing(void){return g_playing;}
static int ui_local_playback_allowed(void){return local;}
static void ui_toast(const char *s){snprintf(toast,sizeof toast,"%s",s);}
static void ui_defer_sleep(void){}
static void ipc_get_state(track_state_t *s){*s=state;}
static int mdb_is_book_path(const char *s){(void)s;return book;}
static int ipc_send_cmd(const char *s){(void)s;commands++;return send_fail?-1:0;}
static int ui_seek_to(long p){seeks++;requested_seek=p;return send_fail?-1:0;}
static void ui_book_user_seeked(long p){(void)p;hints++;}
static void ui_cancel_book_resume(void){cancelled++;}
static void ui_disarm_book_eoc(void){disarmed++;}
static void ui_pp_glyph(const char *obj,int playing){(void)obj;snprintf(glyph,sizeof glyph,"%s",playing?LV_SYMBOL_PAUSE:LV_SYMBOL_PLAY);}
static int scanner_active(void){return scan_busy;}
static int sd_io_allowed(void){return sd_allowed;}
static int scanner_start(void){scans++;return scan_fail?-1:0;}
int ui_pp_icon_playing(int real);
#define PB_E_NOSINK (-2)   /* LOCAL source: the facade calls the local function unchanged */
static int transport_local(const char *cmd);
int ui_transport_command(const char *cmd);

#define TRACK_PATH_MAX 1024
enum { OUT_INTERNAL, OUT_USB, PW_OFF=0 };
static int version=257, output, confirmed, probes, g_sd_quiesce, poweroff;
static char g_route_mac[20];
static unsigned ipc_generation(void){return generation;}
static int fw_os_ver(void){return version;}
static int modes_output_route(void){return output;}
static int local_start_blocked(void){return !local;}
static int ui_receiver_in_use(void){return !local;}
static int ui_cast_session_active(void){return !local;}
static unsigned ipc_transport_seq(void){return transport;}
static unsigned sd_io_generation(void){return media;}
static unsigned ipc_library_epoch(void){return library;}
static unsigned ipc_poweroff_announced(unsigned *gen){(void)gen;return poweroff;}
static int power_shutdown_phase(void){return poweroff;}
static uint32_t lv_tick_elaps(uint32_t t){return now-t;}
static int ipc_confirmed_snapshot(unsigned *gen){if(gen)*gen=generation;return confirmed;}
static int ipc_resume_snapshot(track_state_t *out,unsigned *seq,unsigned *toggle,unsigned *after){
    *out=state;*seq=serial;*toggle=*after=0;return confirmed;
}
static int ipc_send_probe(const char *s){assert(!strcmp(s,"02020008"));probes++;return 0;}
static int lists,jumps,books,pos;
static char title[TRACK_PATH_MAX];
static int ui_play_list_ex(int type,const char *name,int row,int index){
    assert(type==3 && index==-1);lists++;pos=row;strcpy(title,name);return 1;
}
static int ui_queue_jump(int row){jumps++;pos=row;return 0;}
static int ui_play_book(const char *path,long ms){books++;pos=ms;strcpy(title,path);return 1;}
static int playback_command(const char *c,int (*f)(const char *)){return f(c);}
'''
tests=r'''
int main(void){
    g_playing=1; now=1000;
    assert(ui_transport_command("0201000C0000")==0);
    assert(!strcmp(glyph,"play") && ui_pp_icon_playing(1)==0);
    now=1100; assert(ui_transport_command("0201000C0000")==0);
    assert(!strcmp(glyph,"pause") && ui_pp_icon_playing(0)==1);
    now=1200; assert(ui_transport_command("0201000C0000")==0);
    assert(ui_pp_icon_playing(1)==0);
    now=3000; assert(ui_pp_icon_playing(0)==0); /* no bounce at the inference grace */
    now=3401; assert(ui_pp_icon_playing(1)==1); /* reconcile after hold */
    now=UINT32_MAX-100; ui_pp_tap_hint(); now=50;
    assert(ui_pp_icon_playing(1)==0); now=2300; assert(ui_pp_icon_playing(1)==1);
    puts("PASS instant feedback, rapid repeated taps, reconciliation and tick wrap");

    send_fail=1; g_pp_hint=-1; assert(ui_transport_command("0201000C0000")<0);
    assert(g_pp_hint==-1 && !strcmp(toast,"Player busy - try again"));
    int sent=commands; local=0;
    assert(ui_transport_command("0201000C0000")<0);
    assert(ui_transport_command("0201000C0001")<0);
    assert(commands==sent && seeks==0);
    puts("PASS no optimistic success on IPC failure and no commands during USB ownership");

    local=1; send_fail=0; book=1; state.position_ms=10000;state.duration_ms=20000;
    assert(ui_transport_command("0201000C0002")==0 && requested_seek==0);
    assert(ui_transport_command("0201000C0001")==0 && requested_seek==20000);
    assert(commands==sent && hints==2 && !cancelled && !disarmed);
    send_fail=1; assert(ui_transport_command("0201000C0001")<0 && hints==2);
    book=0; assert(ui_transport_command("0201000C0001")<0 && !cancelled && !disarmed);
    send_fail=0;assert(ui_transport_command("0201000C0001")==0 && cancelled==1 && disarmed==1);
    puts("PASS bounded book seeks, failed seek preserves resume, successful music skip clears it");

    local=0; ui_rescan_library(); assert(scans==0);
    local=1;scan_busy=1;toast[0]=0;ui_rescan_library();assert(scans==0 && cancels==1 && !strcmp(toast,"Cancelling scan..."));
    cancel_ok=0;toast[0]=0;ui_rescan_library();assert(scans==0 && cancels==2 && toast[0]==0);   /* committing: refused, completion reports */
    cancel_ok=1;
    scan_busy=0;sd_allowed=0;ui_rescan_library();assert(scans==0 && strstr(toast,"not ready"));
    sd_allowed=1;scan_fail=1;ui_rescan_library();assert(scans==1 && strstr(toast,"Couldn't start"));
    scan_fail=0;ui_rescan_library();assert(scans==2 && !strcmp(toast,"Scanning library..."));
    puts("PASS honest scan admission, busy/error feedback and the started toast");
    generation++; now=UINT32_MAX-4000; g_playing=0; state.state=2; sent=commands;
    assert(!startup_waiting()); /* legacy firmware */
    version=273; output=OUT_USB; assert(!startup_waiting());
    output=OUT_INTERNAL;
    assert(startup_waiting());
    startup_queue(START_LIST,"first",3,1,-1,0);
    char album[]="second";
    startup_queue(START_LIST,album,3,7,-1,0); album[0]=0;
    startup_play_tick(generation-1);
    assert(!probes && !lists && commands==sent);
    now+=9000;confirmed=1;serial=12;
    startup_play_tick(generation);
    assert(probes==1 && !lists);
    state.position_ms+=1000;now+=500;startup_play_tick(generation);
    assert(!lists);
    serial++;state.state=3;startup_play_tick(generation);assert(!lists);
    serial++;state.state=2;startup_play_tick(generation);startup_play_tick(generation);
    assert(lists==1 && pos==7 && !strcmp(title,"second") && !startup_waiting());
    assert(ui_transport_command("0201000C0000")==0 && commands==sent+1);
    puts("PASS cold request waits for init and fresh A2, last selection starts once, warm transport immediate");

    generation++; sent=commands;
    assert(ui_transport_command("0201000C0000")==0 && commands==sent);
    assert(ui_transport_command("0201000C0000")==0 && !g_start.action && commands==sent);
    for(int i=0;i<8;i++){
        generation++;
        startup_queue(START_LIST,"cancel",3,1,-1,0); startup_play_tick(generation);
        switch(i){
        case 0: generation++; break;
        case 1: output=OUT_USB;break;
        case 2: media++;break;
        case 3: library++;break;
        case 4: transport++;break;
        case 5: now+=20000;break;
        case 6: local=0;break;
        case 7: poweroff=1;break;
        }
        serial++;startup_play_tick(generation);assert(!g_start.action && lists==1);
        output=OUT_INTERNAL;local=1;poweroff=0;
    }
    puts("PASS cancellation, reconnect, output, SD, library, transport, timeout, source, shutdown");
    generation++;startup_queue(START_BOOK,"chapter.m4b",0,0,0,42000);
    startup_play_tick(generation);serial++;startup_play_tick(generation);
    assert(books==1 && pos==42000 && !strcmp(title,"chapter.m4b"));
    generation++;startup_queue(START_JUMP,"",0,9,0,0);
    startup_play_tick(generation);serial++;startup_play_tick(generation);
    assert(jumps==1 && pos==9);
    generation++;assert(ui_transport_command("0201000C0001")==0 && commands==sent);
    startup_play_tick(generation);serial++;startup_play_tick(generation);
    assert(commands==sent+1 && !g_start.action);
    puts("PASS startup book resume, queue jump and transport");
    puts("HARNESS COMPLETE");
}
'''
def run_harness(exe, timeout):
    """Run a compiled harness; its LAST stdout line must be HARNESS COMPLETE, so an early return 0 fails."""
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=timeout)
    print(r.stdout, end='')
    if r.stderr:
        print(r.stderr, end='')
    if r.returncode != 0:
        raise SystemExit(f'FAIL harness exited {r.returncode}')
    lines = r.stdout.strip().splitlines()
    if not lines or lines[-1] != 'HARNESS COMPLETE':
        raise SystemExit('FAIL harness did not reach its HARNESS COMPLETE line')


with tempfile.TemporaryDirectory(prefix='diskos-transport-test-') as t:
    p=Path(t);(p/'test.c').write_text(headers+hint+startup+action+scan+tests)
    subprocess.run([os.environ.get('CC','cc'),'-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(p/'test.c'),'-o',str(p/'test')],check=True)
    run_harness(p/'test', 10)

print('COMPLETE transport_test.py')   # last line: the runner requires it, so an early clean exit cannot pass
