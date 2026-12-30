/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "storelink.h"
#include "appstore.h"
#include "cardapps.h"
#include "fwcaps.h"
#include "jsread.h"
#include "sdio.h"
#include "storewire.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

/* The built-in store: its address and the text of its store.pub. A test build defines both; both empty = no store. */
#ifndef STORE_ADDRESS
#define STORE_ADDRESS "https://b0hemia.github.io/diskos-apps/"
#endif
#ifndef STORE_KEY
#define STORE_KEY "-----BEGIN PUBLIC KEY-----\nMFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEsm6ucnwwvKOT026viqvH+GHpkOyV\nnhAKurcWybLa+hV87Wk+no78uZawqvmpdDTmBPa7XZSZue5d2j7P4U9kUQ==\n-----END PUBLIC KEY-----\n"
#endif
#define CLOCK_KNOWN 1798243200L             /* 2026-12-26: an earlier time is certainly wrong */
#define RECOVER_AGAIN_MS 5000u
#define PROGRESS_MS 200u

static int g_updates;
int storelink_exists(void){
#ifdef DISKOS_HOST                          /* pictures of the Apps page: a store with this many updates, or none */
    const char *updates = getenv("DISKOS_HOST_STORE");
    if(updates) g_updates = atoi(updates);
    return updates != NULL;
#else
    return STORE_ADDRESS[0] && STORE_KEY[0];
#endif
}
static appst_store_t store(void){
    static char fw[16];
    if(!fw[0]) snprintf(fw, sizeof fw, "%d.%02d", fw_os_ver() / 100, fw_os_ver() % 100);
    return (appst_store_t){ STORE_ADDRESS, STORE_KEY, fw, 1 };
}
const char *storelink_address(void){ return STORE_ADDRESS; }
const char *storelink_key(void){ return STORE_KEY; }
const char *storelink_firmware(void){ return store().firmware; }

/* ---- text for the store ---- */
typedef struct { char *b; size_t n, cap; int bad; } text_t;
static void put(text_t *t, const char *s, size_t n){
    if(t->n + n > t->cap){
        size_t cap = t->cap * 2 > t->n + n ? t->cap * 2 : t->n + n + 1024;
        char *b = realloc(t->b, cap);
        if(!b){ t->bad = 1; return; }
        t->b = b; t->cap = cap;
    }
    memcpy(t->b + t->n, s, n);
    t->n += n;
}
static void put_text(text_t *t, const char *key, const char *s){
    if(!s || !js_text_ok(s)) return;                           /* no TAB and no line end can get in */
    put(t, "\t", 1); put(t, key, strlen(key)); put(t, "=", 1); put(t, s, strlen(s));
}
static void put_int(text_t *t, const char *key, long long v){
    char s[24]; snprintf(s, sizeof s, "%lld", v);
    put_text(t, key, s);
}
static void put_flag(text_t *t, const char *key, int on){ if(on) put_int(t, key, 1); }

/* ---- the worker: one job at a time; J.done hands everything back to the UI thread ---- */
enum { J_NONE, J_RECOVER, J_SAVED, J_FETCH, J_GET, J_REMOVE };
static struct {
    int kind, ours, r, updates, failed;     /* ours: asked for by the store that is open now; failed: the first store that did */
    char id[40];
    appst_prog_t pg;
    text_t out, kinds;                      /* kinds: a line for each app on the card, its kind and its folder */
    _Atomic int done;
} J;
/* The stores and their lists: ours, then those the user added. They belong to the worker while a job runs. */
static appsrc_t *S; static appst_list_t L[1 + APPSRC_MAX]; static int g_n;

static appst_store_t store_at(int i){
    appst_store_t st = store();
    return i ? (appst_store_t){ S[i - 1].address, S[i - 1].pub, st.firmware, 0 } : st;
}
static void drop_lists(void){ for(int i = 0; i < g_n; i++) appst_free(&L[i]); g_n = 0; }
static void read_lists(void){
    drop_lists();
    if(!S) S = malloc(sizeof *S * APPSRC_MAX);
    g_n = 1 + (S ? appsrc_load(S) : 0);
    for(int i = 0; i < g_n; i++){ appst_store_t st = store_at(i); (void)appst_saved(&st, &L[i]); }
}
static int list_of(const char *key){
    for(int i = 0; i < g_n; i++) if(L[i].app && !strcmp(L[i].key, key)) return i;
    return -1;
}
/* An app's id for the store program: a number and a dot before it when it is from an added store. */
static void put_id(text_t *t, int store, const char *id){
    char s[48]; snprintf(s, sizeof s, store ? "%d.%s" : "%.0d%s", store, id);
    put_text(t, "id", s);
}
static const char *bare(const char *id, int *store){
    *store = id[0] >= '1' && id[0] <= '9' && id[1] == '.' ? id[0] - '0' : 0;
    return *store ? id + 2 : id;
}
static const appst_app_t *entry(int store, const char *id){
    for(int i = 0; store < g_n && i < L[store].n; i++) if(!strcmp(L[store].app[i].id, id)) return &L[store].app[i];
    return NULL;
}
static void app_line(text_t *t, int store, const appst_app_t *a, const appst_inst_t *on){
    put(t, "app", 3);
    put_id(t, store, a ? a->id : on->id);
    if(store) put_text(t, "store", S[store - 1].name);
    if(a){
        put_text(t, "name", a->name); put_text(t, "author", a->author); put_text(t, "summary", a->summary);
        put_text(t, "version", a->version); put_int(t, "size", a->size); put_text(t, "category", a->category);
        put_text(t, "day", a->day); put_text(t, "licence", a->licence); put_text(t, "source", a->source);
        put_text(t, "about", a->about); put_text(t, "whats_new", a->whats_new);
        put_flag(t, "own_sound", a->own_sound); put_flag(t, "other_firmware", !a->fits);
        put_flag(t, "stopped", appst_stopped(a, on ? on->build : a->build));
    } else {                                /* the store no longer has it: what its own app.json says */
        char path[600]; capp_t *c = malloc(sizeof *c);
        snprintf(path, sizeof path, "%s/app.json", on->dir);
        int read = c && sd_io_begin();
        put_text(t, "name", read && !capp_read(path, c) ? c->name : on->id);
        if(read) sd_io_end();
        free(c);
        put_text(t, "author", on->author); put_text(t, "version", on->version);
        put_flag(t, "own_sound", on->own_sound); put_flag(t, "unlisted", 1);
    }
    if(on){
        put_text(t, "installed", on->version);
        put_flag(t, "update", appst_newer(&L[store], on) != NULL); put_flag(t, "broken", !on->whole);
    }
    put(t, "\n", 1);
}
static void *work(void *x){
    appst_inst_t *v = malloc(sizeof *v * CAPP_MAX);
    int n = 0, r = APPST_OK, some = 0, from; const char *id = bare(J.id, &from); const appst_app_t *a; (void)x;
    if(!g_n || J.kind == J_SAVED) read_lists();
    if(J.kind == J_RECOVER) r = appst_recover();
    else if(J.kind == J_FETCH) for(int i = 0; i < g_n; i++){       /* one that cannot be read does not hide the others */
        appst_store_t st = store_at(i); appst_list_t l;
        int one = appst_fetch(&st, &l, &J.pg);
        if(!one){ appst_free(&L[i]); L[i] = l; some = 1; }
        else if(!r){ r = one; J.failed = i; }
        if(one == APPST_CANCEL){ r = one; break; }
    }
    else if(J.kind == J_GET){
        if(!(a = entry(from, id))) r = APPST_NONE;
        else { appst_store_t st = store_at(from); r = appst_install(&st, a, &J.pg); }
    }
    if(v) n = appst_installed(v, CAPP_MAX);
    if(J.kind == J_REMOVE){
        r = !v ? APPST_IO : n < 0 ? APPST_CARD : APPST_NONE;
        for(int i = 0; i < n; i++) if(!strcmp(v[i].id, id) && list_of(v[i].key) == from){ r = appst_remove(&v[i], NULL); break; }
        if(v) n = appst_installed(v, CAPP_MAX);
    }
    J.updates = 0;
    for(int i = 0; i < n; i++){
        int k = list_of(v[i].key);
        if(k < 0) continue;
        J.updates += appst_newer(&L[k], &v[i]) != NULL;
        a = entry(k, v[i].id);
        if(!a || !a->category) continue;
        put(&J.kinds, !strcmp(a->category, "game") ? "g" : "t", 1);
        put(&J.kinds, v[i].dir, strlen(v[i].dir)); put(&J.kinds, "\n", 1);
    }
    put(&J.kinds, "", 1);
    if(J.kind >= J_SAVED && !(J.kind == J_FETCH && !some)){
        int one = J.kind >= J_GET, seen = 0, any = 0;
        for(int s = 0; s < g_n; s++) any |= L[s].app != NULL;
        if(!one && any){ put(&J.out, "list", 4); put_text(&J.out, "name", L[0].name); put_flag(&J.out, "official", store().official); put(&J.out, "\n", 1); }
        for(int s = 0; s < g_n; s++) if(L[s].app && (!one || s == from)){
            for(int i = 0; i < L[s].n; i++) if(!one || !strcmp(L[s].app[i].id, id)){
                const appst_inst_t *on = NULL;
                for(int k = 0; k < n; k++) if(!strcmp(v[k].id, L[s].app[i].id) && !strcmp(v[k].key, L[s].key)) on = &v[k];
                app_line(&J.out, s, &L[s].app[i], on);
                if(!one && L[s].app[i].icon){ put(&J.out, "icon", 4); put_id(&J.out, s, L[s].app[i].id); put_text(&J.out, "png", L[s].app[i].icon); put(&J.out, "\n", 1); }
                seen = 1;
            }
            for(int k = 0; k < n; k++) if(!strcmp(v[k].key, L[s].key) && !entry(s, v[k].id) && (!one || !strcmp(v[k].id, id))){
                app_line(&J.out, s, NULL, &v[k]);
                seen = 1;
            }
        }
        if(one && !seen){ put(&J.out, "gone", 4); put_text(&J.out, "id", J.id); put(&J.out, "\n", 1); }
    }
    free(v);
    J.r = r;
    atomic_store(&J.done, 1);
    return NULL;
}

/* ---- the connection ---- */
static struct {
    int fd, hello, dark;
    wire_t in;
    text_t out; size_t sent;
    uint32_t told_at; long told;
    int want; char want_id[40];             /* asked for while something of ours still ran */
} C = { .fd = -1 };
static char *g_kinds; static int g_recovered; static uint64_t g_media; static uint32_t g_recover_at;

int storelink_fd(void){ return C.fd; }
int storelink_busy(void){ return J.kind == J_RECOVER || J.kind >= J_GET; }
int storelink_updates(void){ return g_updates; }
int storelink_kind(const char *dir){
    size_t n = strlen(dir);
    for(const char *p = g_kinds; p && *p; p = strchr(p, '\n') + 1) if(!strncmp(p + 1, dir, n) && p[1 + n] == '\n') return *p;
    return 0;
}

static void say(const char *word){ put(&C.out, word, strlen(word)); }
static void say_end(void){ put(&C.out, "\n", 1); }
static void flush(void){
    while(C.fd >= 0 && C.sent < C.out.n){
        ssize_t k = send(C.fd, C.out.b + C.sent, C.out.n - C.sent, MSG_DONTWAIT | MSG_NOSIGNAL);
        if(k <= 0) return;
        C.sent += (size_t)k;
    }
    C.out.n = C.sent = 0;
}
static const char *result(int r, int online){
    switch(r){
    case APPST_OK: return "ok";
    case APPST_CANCEL: return "cancelled";
    case APPST_BUSY: return "busy";
    case APPST_NET: return online ? "network" : "offline";
    case APPST_CERT: return time(NULL) < CLOCK_KNOWN ? "clock" : "store";
    case APPST_KEY: case APPST_SIGN: case APPST_LIST: case APPST_OLDER: return "store";
    case APPST_SCHEMA: return "newer";
    case APPST_WRONG: case APPST_PACKAGE: return "damaged";
    case APPST_STOPPED: return "stopped";
    case APPST_FIRMWARE: return "firmware";
    case APPST_SPACE: return "space";
    case APPST_CARD: return "card";
    default: return "failed";
    }
}
static void say_result(int kind, const char *id, const char *word){
    say(kind >= J_GET ? "done" : "end");
    if(kind >= J_GET) put_text(&C.out, "id", id);
    put_text(&C.out, "result", word);
    if(kind == J_FETCH && J.r && J.failed) put_text(&C.out, "store", S[J.failed - 1].name);
    if(kind == J_GET && !strcmp(word, "space")) put_int(&C.out, "need", J.pg.need_free);
    say_end();
}
static void run(int kind, const char *id){
    pthread_t t; pthread_attr_t a;
    free(J.out.b); free(J.kinds.b);
    memset(&J, 0, sizeof J);
    J.kind = kind; J.ours = kind != J_RECOVER;
    snprintf(J.id, sizeof J.id, "%s", id);
    C.told = -1;
    pthread_attr_init(&a); pthread_attr_setstacksize(&a, 256 * 1024); pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if(pthread_create(&t, &a, work, NULL)){ J.r = APPST_IO; atomic_store(&J.done, 1); }
    pthread_attr_destroy(&a);
}
static int g_add, g_home;
int storelink_add(void){ int add = g_add; g_add = 0; return add; }
int storelink_home(void){ int home = g_home; g_home = 0; return home; }
static void line_in(char *line){
    if(!C.hello){
        if(!wire_is(line, "store") || wire_int(line, "v") != STORE_WIRE) return;
        C.hello = 1;
        capp_store_ready();
        return;
    }
    if(wire_is(line, "cancel")){
        if(C.want){                                             /* it still waits for a refresh to end */
            int kind = C.want;
            C.want = J_NONE;
            say_result(kind, C.want_id, "cancelled");
            return;
        }
        if(J.kind && J.ours) (void)appst_cancel(&J.pg);
        return;
    }
    if(wire_is(line, "hidden")){ capp_store_hidden(); return; }
    if(wire_is(line, "add")){ g_add = 1; return; }
    if(wire_is(line, "home")){ g_home = 1; return; }
    int kind = wire_is(line, "list") ? J_SAVED : wire_is(line, "get") || wire_is(line, "update") ? J_GET :
               wire_is(line, "remove") ? J_REMOVE : J_NONE;
    char id[40];
    if(!kind || (!wire_text(line, "id", id, sizeof id) && kind != J_SAVED)) return;
    if(C.want || (J.kind >= J_GET && J.ours)){ say_result(kind, id, "busy"); return; }
    if(J.kind == J_FETCH) (void)appst_cancel(&J.pg);
    C.want = kind;
    memcpy(C.want_id, id, sizeof id);
}
int storelink_open(int rotation, uint32_t accent, int dark){
    int s[2]; char hello[80];
    storelink_close();
    g_add = g_home = 0;
    if(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s)) return -1;
    C.fd = s[0]; C.dark = dark;
    snprintf(hello, sizeof hello, "diskos\tv=%d\trotation=%d\taccent=%06x\tdark=%d\n", STORE_WIRE, rotation, (unsigned)accent & 0xFFFFFF, dark);
    say(hello);
    flush();
    return s[1];
}
void storelink_hide(int on){ if(C.fd >= 0){ say("screen"); put_int(&C.out, "dark", C.dark); put_int(&C.out, "hide", on); say_end(); flush(); } }
void storelink_close(void){
    if(C.fd >= 0){ (void)wire_read(C.fd, &C.in, line_in); close(C.fd); }      /* its last words */
    if(J.kind && J.ours){ (void)appst_cancel(&J.pg); J.ours = 0; }
    free(C.out.b);
    memset(&C, 0, sizeof C);
    C.fd = -1;
}
static int job_over(int online){
    int changed = J.kind >= J_GET || J.updates != g_updates, kind = J.kind;
    g_updates = J.updates;
    if(J.kinds.b && !J.kinds.bad){
        changed |= !g_kinds || strcmp(g_kinds, J.kinds.b);
        free(g_kinds); g_kinds = J.kinds.b; J.kinds.b = NULL;
    }
    if(J.r) fprintf(stderr, "appstore: job %d: %s\n", kind, appst_reason(J.r));
    if(kind == J_RECOVER && (J.r == APPST_CARD || J.r == APPST_BUSY)) g_recovered = 0;
    J.kind = J_NONE;
    if(C.fd >= 0 && J.ours){
        int bad = J.out.bad;                                    /* run() below starts J anew */
        put(&C.out, J.out.b ? J.out.b : "", J.out.n);
        if(kind == J_SAVED && !C.want){
            if(J.out.n) say_result(kind, "", "saved");
            run(J_FETCH, "");
        }
        else say_result(kind, J.id, result(J.r, online));
        if(bad || C.out.bad) storelink_close();                /* no memory for the answer: the store closes, not diskOS */
    } else if(C.fd < 0) drop_lists();
    return changed && C.fd < 0;
}
int storelink_tick(uint32_t now, int online, int dark){
    int changed = 0, from;
    if(!storelink_exists()) return 0;
    if(J.kind && atomic_load(&J.done)) changed = job_over(online);
    if(C.fd >= 0){
        if(C.dark != dark){ C.dark = dark; say("screen"); put_int(&C.out, "dark", dark); say_end(); }
        long got = atomic_load(&J.pg.done); int final = atomic_load(&J.pg.phase) == 2;
        if(J.kind == J_GET && J.ours && atomic_load(&J.pg.phase) && (got + final != C.told) && now - C.told_at >= PROGRESS_MS){
            C.told = got + final; C.told_at = now;
            say("progress"); put_text(&C.out, "id", J.id); put_int(&C.out, "done", got);
            put_int(&C.out, "total", atomic_load(&J.pg.total)); put_flag(&C.out, "final", final); say_end();
        }
        flush();
        /* A store that does not read gets no more answers, so nothing can pile up here. */
        if(C.sent == C.out.n && !wire_read(C.fd, &C.in, line_in)){ close(C.fd); C.fd = -1; C.want = 0; }
        flush();
    }
    if(!J.kind && C.want && !(C.want >= J_GET && capp_bg_stop_id(bare(C.want_id, &from), now))){
        int kind = C.want;
        C.want = J_NONE;
        run(kind, C.want_id);
    }
    if(!J.kind && (C.fd >= 0 || !capp_active()) && sd_io_allowed() && (!g_recovered || sd_io_media_generation() != g_media) &&
       (!g_recover_at || now - g_recover_at >= RECOVER_AGAIN_MS)){
        g_recovered = 1; g_media = sd_io_media_generation(); g_recover_at = now | 1;
        run(J_RECOVER, "");
    }
    return changed;
}
