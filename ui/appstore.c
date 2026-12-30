/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "appstore.h"
#include "cardapps.h"
#include "jsread.h"
#include "sdio.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>

#ifndef APPST_APPS
#define APPST_APPS "/tmp/sdcard/Apps"
#endif
#ifndef APPST_DATA
#define APPST_DATA "/usr/data/appstores"      /* one file per store: its last good list */
#endif
#ifndef APPST_STALL_S
#define APPST_STALL_S 40                      /* no byte for this long = the network failed (as ota.c) */
#endif
#define LIST_MAX    (256 * 1024)
#define APPS_MAX    500
#define PACKAGE_MAX (64 * 1024 * 1024)
#define FILES_MAX   2000
#define NOTE_MAX    (640 * 1024)              /* FILES_MAX names of up to 255 bytes with their sizes */
#define MARGIN      (1024 * 1024)
#define SYNC_EVERY  (1024 * 1024)             /* the card gets the data as it comes, so closing it stays quick */

#define NOTE  ".store"                        /* every name of ours at the top of an app starts with this */
#define NEW   ".store.new"
#define NEXT  ".store.next"
#define GONE  ".store.gone"
#define PART  ".store.part"

const char *appst_reason(int r){
    static const char *const t[] = {
        "ok", "cancelled", "another job is running", "no answer from the server", "the server's certificate is not valid",
        "the store's key is not usable", "the list is not signed by this store", "the list needs a newer diskOS",
        "older than what is here", "the list is not valid", "not there", "the package is not the one in the list",
        "the package breaks the rules", "the store has stopped this build", "not for this firmware",
        "it came from another store", "the card is full", "the card is not ready or cannot be written",
        "the list of installed apps is full or cannot be read", "out of memory or processes" };
    return r >= 0 && r < (int)(sizeof t / sizeof t[0]) ? t[r] : "?";
}

/* ---- one job at a time ---- */
static pthread_mutex_t g_job = PTHREAD_MUTEX_INITIALIZER, g_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_dir[512];                       /* the app being changed now, for appst_may_open */
typedef struct { appst_prog_t *pg; int card; uint64_t media; } job_t;

static void working_on(const char *dir){
    pthread_mutex_lock(&g_mu);
    snprintf(g_dir, sizeof g_dir, "%s", dir);
    pthread_mutex_unlock(&g_mu);
}
static int job_begin(job_t *j, appst_prog_t *pg, int card){
    *j = (job_t){ pg, card, 0 };
    if(pthread_mutex_trylock(&g_job)) return APPST_BUSY;
    if(card && !sd_io_begin()){ pthread_mutex_unlock(&g_job); return APPST_CARD; }
    j->media = sd_io_media_generation();
    return APPST_OK;
}
static int job_end(job_t *j, int r){
    working_on("");
    if(j->card) sd_io_end();
    pthread_mutex_unlock(&g_job);
    return r;
}
static int gate(const job_t *j){
    if(j->card && (!sd_io_allowed() || sd_io_media_generation() != j->media)) return APPST_CARD;
    return j->pg && atomic_load(&j->pg->cancel) == 1 ? APPST_CANCEL : APPST_OK;
}
int appst_cancel(appst_prog_t *pg){
    int open = 0;
    return atomic_compare_exchange_strong(&pg->cancel, &open, 1) || open == 1;
}
static int card_error(void){ return errno == ENOSPC || errno == EDQUOT ? APPST_SPACE : APPST_CARD; }

/* ---- download ---- */
typedef int (*sink_fn)(void *ctx, const unsigned char *d, size_t n);

/* The Disc's wget checks the certificate and follows redirects, also to http: those are sent to a proxy that is not
 * there. limit counts for whatever the server says. */
static int fetch(const char *url, long limit, sink_fn sink, void *ctx, const job_t *j){
    int p[2], r = APPST_OK, st = 0; long got = 0;
    if(pipe2(p, O_CLOEXEC)) return APPST_IO;
    pid_t pid = fork();
    if(pid < 0){ close(p[0]); close(p[1]); return APPST_IO; }
    if(pid == 0){
        setpgid(0, 0);
        int nul = open("/dev/null", O_RDWR);
        if(nul < 0 || dup2(nul, 0) < 0 || dup2(p[1], 1) < 0 || dup2(nul, 2) < 0) _exit(127);
        execlp("wget", "wget", "-q", "--no-hsts", "-T", "15", "-t", "1", "-e", "use_proxy=on", "-e", "http_proxy=127.0.0.1:9",
               "-e", "ftp_proxy=127.0.0.1:9", "-O", "-", url, (char *)NULL);
        _exit(127);
    }
    setpgid(pid, pid);
    close(p[1]);
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    time_t last = t.tv_sec;
    for(;;){
        unsigned char b[8192];
        struct pollfd pf = { p[0], POLLIN, 0 };
        if((r = gate(j))) break;
        int k = poll(&pf, 1, 50);
        clock_gettime(CLOCK_MONOTONIC, &t);
        if(k <= 0){ if(t.tv_sec - last >= APPST_STALL_S){ r = APPST_NET; break; } continue; }
        ssize_t n = read(p[0], b, sizeof b);
        if(n < 0 && errno == EINTR) continue;
        if(n <= 0) break;
        last = t.tv_sec;
        if((got += n) > limit){ r = APPST_WRONG; break; }
        if((r = sink(ctx, b, (size_t)n))) break;
        if(j->pg) atomic_store(&j->pg->done, got);
    }
    close(p[0]);
    if(r){ kill(-pid, SIGKILL); kill(pid, SIGKILL); }
    while(waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if(r) return r;
    if(!WIFEXITED(st)) return APPST_NET;
    st = WEXITSTATUS(st);
    return st == 0 ? APPST_OK : st == 5 ? APPST_CERT : st == 127 ? APPST_IO : APPST_NET;   /* GNU wget: 5 = certificate */
}
/* "https://..." or a path from the store's address. */
static int full_url(const appst_store_t *st, const char *path, char *out, size_t cap){
    size_t k = strlen(st->address);
    if(strncmp(st->address, "https://", 8)) return 0;
    int n = !strncmp(path, "https://", 8) ? snprintf(out, cap, "%s", path)
          : snprintf(out, cap, "%s%s%s", st->address, st->address[k - 1] == '/' ? "" : "/", path);
    return n > 0 && (size_t)n < cap;
}
typedef struct { char *b; size_t n; } mem_t;
static int to_mem(void *ctx, const unsigned char *d, size_t n){ mem_t *m = ctx; memcpy(m->b + m->n, d, n); m->n += n; return APPST_OK; }

/* ---- key and signature ---- */
static void hex(const unsigned char *d, size_t n, char *out){ for(size_t i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", d[i]); }

/* PEM to key; name = SHA-256 of its DER bytes, which is what tells stores apart. */
static int key_read(const char *pem, mbedtls_pk_context *pk, char name[65]){
    static const char head[] = "-----BEGIN PUBLIC KEY-----", foot[] = "-----END PUBLIC KEY-----";
    unsigned char der[256], sum[32]; size_t n = 0;
    const char *a = strstr(pem, head), *b = a ? strstr(a, foot) : NULL;
    if(!b) return APPST_KEY;
    a += sizeof head - 1;
    while(a < b && (*a == '\r' || *a == '\n')) a++;
    if(mbedtls_base64_decode(der, sizeof der, &n, (const unsigned char *)a, (size_t)(b - a)) ||
       mbedtls_pk_parse_public_key(pk, der, n) || !mbedtls_pk_can_do(pk, MBEDTLS_PK_ECDSA) ||
       mbedtls_ecp_keypair_get_group_id(mbedtls_pk_ec(*pk)) != MBEDTLS_ECP_DP_SECP256R1 ||
       mbedtls_sha256(der, n, sum, 0)) return APPST_KEY;
    hex(sum, sizeof sum, name);
    return APPST_OK;
}
static int key_name(const char *pem, char name[65]){
    mbedtls_pk_context pk; mbedtls_pk_init(&pk);
    int r = key_read(pem, &pk, name);
    mbedtls_pk_free(&pk);
    return r;
}
int appst_key(const char *pem, char name[65]){ return key_name(pem, name); }
static int signed_by(const char *pem, const mem_t *list, const mem_t *sig){
    mbedtls_pk_context pk; mbedtls_pk_init(&pk);
    char name[65]; unsigned char sum[32];
    int r = key_read(pem, &pk, name);
    if(!r && (mbedtls_sha256((const unsigned char *)list->b, list->n, sum, 0) ||
              mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, sum, sizeof sum, (const unsigned char *)sig->b, sig->n))) r = APPST_SIGN;
    mbedtls_pk_free(&pk);
    return r;
}

/* ---- the list ---- */
/* Text for the screen: up to max characters, single spaces, nothing invisible or that turns the direction (those can fake
 * a name) and none of our own icons. */
static int plain(const char *s, int max){
    int n = 0; unsigned before = ' ';
    if(!js_text_ok(s)) return 0;
    for(const unsigned char *p = (const unsigned char *)s; *p; n++){
        unsigned c = *p++;
        int more = c < 0x80 ? 0 : c < 0xE0 ? 1 : c < 0xF0 ? 2 : 3;
        if(more) c &= 0x3Fu >> more;
        while(more--) c = c << 6 | (*p++ & 0x3Fu);
        static const unsigned no[][2] = { {0xA0,0xA0}, {0xAD,0xAD}, {0x600,0x605}, {0x61C,0x61C}, {0x6DD,0x6DD}, {0x70F,0x70F},
            {0x890,0x891}, {0x8E2,0x8E2}, {0x1680,0x1680}, {0x180E,0x180E}, {0x2000,0x200F}, {0x2028,0x202F}, {0x205F,0x206F},
            {0x3000,0x3000}, {0xE000,0xF8FF}, {0xFEFF,0xFEFF}, {0xFFF0,0xFFFB}, {0xFFFE,0xFFFF}, {0xE0000,0x10FFFF} };
        for(size_t i = 0; i < sizeof no / sizeof no[0]; i++) if(c >= no[i][0] && c <= no[i][1]) return 0;
        if(c == ' ' && before == ' ') return 0;
        before = c;
    }
    return n <= max && before != ' ';
}
/* A string of up to max characters, decoded where it stands in the text of the list; NULL = something else. */
static const char *take_text(js_t *j, int max){
    if(js_peek(j) != '"'){ js_skip(j, 2); return NULL; }
    char *s = (char *)j->p;
    return js_str(j, s, (size_t)(j->end - j->p)) && plain(s, max) ? s : NULL;
}
static int take_int(js_t *j, long low, long high, long *out){
    const char *at = (js_peek(j), j->p), *p = at; long v = 0;
    while(p < j->end && *p >= '0' && *p <= '9' && p - at < 9) v = v * 10 + (*p++ - '0');
    js_skip(j, 2);
    *out = v;
    return !j->bad && p > at && j->p == p && (*at != '0' || p == at + 1) && v >= low && v <= high;
}
static int only(const char *s, const char *set, size_t low, size_t high){
    size_t n = strspn(s, set);
    return !s[n] && n >= low && n <= high;
}
#define DIGITS "0123456789"
static int id_ok(const char *s){ return only(s, "abcdefghijklmnopqrstuvwxyz" DIGITS "-", 2, 31) && *s != '-'; }
static int version_ok(const char *s){
    for(int part = 0; part < 3; part++){
        size_t n = strspn(s, DIGITS);
        if(n < 1 || n > 5) return 0;
        s += n;
        if(!*s) return 1;
        if(*s++ != '.') return 0;
    }
    return 0;
}
static int day_ok(const char *s){
    int y, m, d, n = 0;
    return strlen(s) == 10 && s[4] == '-' && s[7] == '-' && strspn(s, DIGITS "-") == 10 &&
           sscanf(s, "%4d-%2d-%2d%n", &y, &m, &d, &n) == 3 && n == 10 && m >= 1 && m <= 12 && d >= 1 && d <= 31;
}
static int category_ok(const char *s){ return !strcmp(s, "game") || !strcmp(s, "tool"); }
static int commit_ok(const char *s){ return only(s, DIGITS "abcdef", 40, 40); }
static int sha_ok(const char *s){ return only(s, DIGITS "abcdef", 64, 64); }
static int icon_ok(const char *s){ return !strncmp(s, "iVBORw0KGgo", 11) && !s[strspn(s, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz" DIGITS "+/=")]; }
static int url_ok(const char *s){ return !strncmp(s, "https://", 8) || (!strstr(s, "://") && *s != '/'); }

#define TEXT(f) offsetof(appst_app_t, f)
static const struct { const char *key; size_t at; int max; int (*ok)(const char *); } TEXTS[] = {
    { "id", TEXT(id), 31, id_ok }, { "name", TEXT(name), 24, NULL }, { "author", TEXT(author), 32, NULL },
    { "summary", TEXT(summary), 80, NULL }, { "version", TEXT(version), 17, version_ok }, { "url", TEXT(url), 500, url_ok },
    { "sha256", TEXT(sha256), 64, sha_ok },                                   /* up to here every app has them */
    { "licence", TEXT(licence), 40, NULL }, { "source", TEXT(source), 200, NULL }, { "commit", TEXT(commit), 40, commit_ok },
    { "about", TEXT(about), 600, NULL }, { "whats_new", TEXT(whats_new), 80, NULL }, { "category", TEXT(category), 4, category_ok },
    { "day", TEXT(day), 10, day_ok }, { "icon", TEXT(icon), 5464, icon_ok } };
enum { N_TEXTS = sizeof TEXTS / sizeof TEXTS[0], N_MUST = 7, F_BUILD = N_TEXTS, F_SIZE, F_SOUND, F_FIRMWARE, F_STOPPED };
#define MUST (((1u << N_MUST) - 1) | 1u << F_BUILD | 1u << F_SIZE | 1u << F_SOUND)

typedef struct { appst_app_t a; const char *firmware; unsigned seen; int bad; } app_in_t;
static void app_field(void *ctx, const char *key, js_t *j){
    app_in_t *in = ctx; appst_app_t *a = &in->a; int f = 0, ok = 0; long v = 0;
    while(f < N_TEXTS && strcmp(key, TEXTS[f].key)) f++;
    if(f < N_TEXTS){
        const char *s = take_text(j, TEXTS[f].max);
        ok = s && (!TEXTS[f].ok || TEXTS[f].ok(s));
        *(const char **)((char *)a + TEXTS[f].at) = s;
    }
    else if(!strcmp(key, "build")){ f = F_BUILD; ok = take_int(j, 1, 999999, &v); a->build = (int)v; }
    else if(!strcmp(key, "size")){ f = F_SIZE; ok = take_int(j, 1, PACKAGE_MAX, &a->size); }
    else if(!strcmp(key, "own_sound")){
        f = F_SOUND; ok = 1;
        if(js_word(j, "true")) a->own_sound = 1; else if(!js_word(j, "false")){ js_skip(j, 2); ok = 0; }
    }
    else if(!strcmp(key, "firmware") || !strcmp(key, "stopped")){
        int fw = key[0] == 'f';
        f = fw ? F_FIRMWARE : F_STOPPED; a->fits = fw ? 0 : a->fits;
        if(js_peek(j) != '[') js_skip(j, 2);
        else {
            if(!fw) a->stopped = j->p;
            j->p++;
            ok = !fw || js_peek(j) != ']';
            if(!js_take(j, ']')){
                do {
                    const char *s = fw ? take_text(j, 17) : NULL;
                    if(fw ? !s || !version_ok(s) : !take_int(j, 1, 999999, &v)) ok = 0;
                    else if(fw && !strcmp(s, in->firmware)) a->fits = 1;
                } while(!j->bad && js_take(j, ','));
                if(!js_take(j, ']')) j->bad = 1;
            }
        }
    }
    else { js_skip(j, 2); return; }
    if(!ok || in->seen & 1u << f) in->bad = 1;
    in->seen |= 1u << f;
}
typedef struct { appst_list_t *l; const char *firmware; int seen, bad; } list_in_t;
static void list_field(void *ctx, const char *key, js_t *j){
    list_in_t *in = ctx; appst_list_t *l = in->l; int f = 0;
    if(!strcmp(key, "store")){ f = 1; if(!(l->name = take_text(j, 24))) in->bad = 1; }
    else if(!strcmp(key, "serial")){ f = 2; if(!take_int(j, 0, 999999999, &l->serial)) in->bad = 1; }
    else if(!strcmp(key, "apps")){
        f = 4;
        if(in->seen & f || !js_take(j, '[')){ in->bad = 1; js_skip(j, 1); return; }
        if(!js_take(j, ']')){
            int total = 0;
            do {
                app_in_t a = { .a = { .fits = 1 }, .firmware = in->firmware };
                if(++total > APPS_MAX){ in->bad = 1; return; }
                if(js_peek(j) == '{') js_object(j, app_field, &a, 2); else { js_skip(j, 2); a.bad = 1; }
                for(int i = 0; i < l->n && !a.bad && a.a.id; i++) if(!strcmp(l->app[i].id, a.a.id)) a.bad = 1;
                if(a.bad || (a.seen & MUST) != MUST) l->skipped++;
                else l->app[l->n++] = a.a;
            } while(!j->bad && js_take(j, ','));
            if(!js_take(j, ']')) j->bad = 1;
        }
    }
    else js_skip(j, 1);
    if(in->seen & f) in->bad = 1;
    in->seen |= f;
}
static void schema_field(void *ctx, const char *key, js_t *j){
    long v;
    if(strcmp(key, "schema")){ js_skip(j, 1); return; }
    *(int *)ctx = !take_int(j, 1, 999999999, &v) ? -1 : v > 1 ? 2 : 1;
}
/* l->text holds n bytes and is decoded in place. A bad entry is left out and the others stay: one mistake of a store owner
 * must not hide updates and stopped builds of the other apps, and nothing of the entry is used. All else refuses the list. */
static int list_parse(const appst_store_t *st, appst_list_t *l, size_t n){
    int schema = 0;
    js_t j = { l->text, l->text + n, 0 };
    js_object(&j, schema_field, &schema, 0);
    if(!js_end(&j)) return APPST_LIST;
    if(schema != 1) return schema == 2 ? APPST_SCHEMA : APPST_LIST;
    if(!(l->app = calloc(APPS_MAX, sizeof *l->app))) return APPST_IO;
    list_in_t in = { l, st->firmware, 0, 0 };
    j = (js_t){ l->text, l->text + n, 0 };
    js_object(&j, list_field, &in, 0);
    if(!js_end(&j) || in.bad || in.seen != 7) return APPST_LIST;
    return !st->official && !strcasecmp(l->name, "diskOS") ? APPST_LIST : APPST_OK;
}
void appst_free(appst_list_t *l){ free(l->text); free(l->app); memset(l, 0, sizeof *l); }

static void saved_path(const char *key, char out[128]){ snprintf(out, 128, APPST_DATA "/%.16s.json", key); }
static int saved_read(const appst_store_t *st, const char *key, appst_list_t *out){
    char path[128]; struct stat s; int r = APPST_NONE;
    memset(out, 0, sizeof *out);
    snprintf(out->key, sizeof out->key, "%s", key);
    saved_path(key, path);
    FILE *f = fopen(path, "re");
    if(!f) return r;
    if(!fstat(fileno(f), &s) && s.st_size > 0 && s.st_size <= LIST_MAX && (out->text = malloc((size_t)s.st_size + 1)) &&
       fread(out->text, 1, (size_t)s.st_size, f) == (size_t)s.st_size) r = list_parse(st, out, (size_t)s.st_size);
    fclose(f);
    if(r) appst_free(out);
    return r ? APPST_NONE : r;
}
/* /usr/data is small: without room for it the old list stays. The new one is still shown. */
static void saved_write(const char *key, const mem_t *m){
    char path[128], part[140]; struct statvfs v;
    mkdir(APPST_DATA, 0700);
    saved_path(key, path);
    snprintf(part, sizeof part, "%s.part", path);
    int ok = !statvfs(APPST_DATA, &v) && (unsigned long long)v.f_bavail * v.f_frsize >= m->n + MARGIN;
    int fd = ok ? open(part, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600) : -1;
    ok = fd >= 0 && write(fd, m->b, m->n) == (ssize_t)m->n && !fsync(fd);
    if(fd >= 0 && close(fd)) ok = 0;
    if(!ok || rename(part, path)){ unlink(part); fprintf(stderr, "appstore: the list could not be kept\n"); }
}
int appst_saved(const appst_store_t *st, appst_list_t *out){
    char key[65];
    memset(out, 0, sizeof *out);
    int r = key_name(st->pub, key);
    return r ? r : saved_read(st, key, out);
}
void appst_forget(const appst_store_t *st){
    char key[65], path[128];
    if(!key_name(st->pub, key)){ saved_path(key, path); unlink(path); }
}
static int list_get(const appst_store_t *st, appst_list_t *out, appst_prog_t *pg, int keep){
    char url[1100], sigb[256]; job_t j; appst_list_t old;
    mem_t m = { NULL, 0 }, sig = { sigb, 0 };
    memset(out, 0, sizeof *out);
    int r = job_begin(&j, pg, 0);
    if(r) return r;
    r = key_name(st->pub, out->key);
    if(!r && !full_url(st, "index.json", url, sizeof url)) r = APPST_NET;
    if(!r && !(m.b = malloc(LIST_MAX))) r = APPST_IO;
    if(!r && (r = fetch(url, LIST_MAX, to_mem, &m, &j)) == APPST_WRONG) r = APPST_LIST;
    if(!r && full_url(st, "index.json.sig", url, sizeof url) && (r = fetch(url, sizeof sigb, to_mem, &sig, &j)) == APPST_WRONG) r = APPST_SIGN;
    if(!r) r = signed_by(st->pub, &m, &sig);
    if(!r && !(out->text = malloc(m.n + 1))) r = APPST_IO;
    if(!r){ memcpy(out->text, m.b, m.n); r = list_parse(st, out, m.n); }
    if(!r && keep && !saved_read(st, out->key, &old)){
        if(out->serial < old.serial) r = APPST_OLDER;
        appst_free(&old);
    }
    if(!r && keep) saved_write(out->key, &m);
    free(m.b);
    if(r) appst_free(out);
    return job_end(&j, r);
}
int appst_fetch(const appst_store_t *st, appst_list_t *out, appst_prog_t *pg){ return list_get(st, out, pg, 1); }

/* ---- stores the user added: three lines each, the address, the name and the key ---- */
#define ADDED APPST_DATA "/added"
static pthread_mutex_t g_src = PTHREAD_MUTEX_INITIALIZER;

/* "https://server[:port][/folder/]" from what was typed or pasted; 0 = not usable. No user names in it (they can look like
 * another server), no '?' and '#': file names are put behind it. */
static int address_ok(const char *link, char *out, size_t cap){
    static const char may[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz" DIGITS "-._~/%:+,=!$'()*;&[]";
    while(*link == ' ' || *link == '\t' || *link == '\r' || *link == '\n') link++;
    size_t n = strcspn(link, " \t\r\n");
    if(link[n + strspn(link + n, " \t\r\n")] || n + 2 > cap || strncasecmp(link, "https://", 8) || strspn(link, may) < n) return 0;
    snprintf(out, cap, "https://%.*s", (int)n - 8, link + 8);
    size_t host = strcspn(out + 8, "/:"), k = strlen(out);
    static const char *const own[] = { "index.html", "index.json", "store.pub" };
    for(size_t i = 0; i < 3; i++){ size_t e = strlen(own[i]); if(k > e + 8 && out[k - e - 1] == '/' && !strcmp(out + k - e, own[i])) out[k -= e] = 0; }
    if(!host || !memchr(out + 8, '.', host) || strspn(out + 8, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz" DIGITS "-.") < host) return 0;
    if(out[k - 1] != '/'){ out[k] = '/'; out[++k] = 0; }
    return k <= 8 + 70 + 1;                                        /* the question "Add this store?" shows all of it, with the warning below */
}
const char *appsrc_host(const char *address, char *out, size_t cap){
    const char *p = strncmp(address, "https://", 8) ? address : address + 8;
    snprintf(out, cap, "%.*s", (int)strcspn(p, "/"), p);
    return out;
}
static int added_read(appsrc_t v[APPSRC_MAX]){
    FILE *f = fopen(ADDED, "re"); int n = 0; char b[3][512];
    if(!f) return 0;
    while(n < APPSRC_MAX && fgets(b[0], sizeof b[0], f) && fgets(b[1], sizeof b[1], f) && fgets(b[2], sizeof b[2], f)){
        appsrc_t *s = &v[n];
        for(int i = 0; i < 3; i++) b[i][strcspn(b[i], "\n")] = 0;
        int k = snprintf(s->pub, sizeof s->pub, "-----BEGIN PUBLIC KEY-----\n%s\n-----END PUBLIC KEY-----\n", b[2]);
        if(!address_ok(b[0], s->address, sizeof s->address) || !plain(b[1], 24) || strlen(b[1]) >= sizeof s->name ||
           k >= (int)sizeof s->pub || key_name(s->pub, s->key)) continue;                 /* a damaged one is left out */
        strcpy(s->name, b[1]);
        n++;
    }
    fclose(f);
    return n;
}
static int added_write(const appsrc_t *v, int n){
    static const char head[] = "-----BEGIN PUBLIC KEY-----\n";
    mkdir(APPST_DATA, 0700);
    FILE *f = fopen(ADDED ".part", "we"); int ok = f != NULL;
    for(int i = 0; i < n && ok; i++){
        const char *k = v[i].pub + sizeof head - 1;                                        /* made by key_text: one line */
        ok = fprintf(f, "%s\n%s\n%.*s\n", v[i].address, v[i].name, (int)strcspn(k, "\n"), k) > 0;
    }
    if(f){ if(fflush(f) || fsync(fileno(f))) ok = 0; if(fclose(f)) ok = 0; }
    if(ok && !rename(ADDED ".part", ADDED)) return APPST_OK;
    unlink(ADDED ".part");
    return APPST_IO;
}
int appsrc_load(appsrc_t v[APPSRC_MAX]){
    pthread_mutex_lock(&g_src);
    int n = added_read(v);
    pthread_mutex_unlock(&g_src);
    return n;
}
int appsrc_add(const appsrc_t *s){
    appsrc_t *v = malloc(sizeof *v * (APPSRC_MAX + 1)); int r = v ? APPST_OK : APPST_IO;
    pthread_mutex_lock(&g_src);
    int n = v ? added_read(v) : 0;
    for(int i = 0; i < n; i++) if(!strcmp(v[i].key, s->key)) r = APPST_OTHER;
    if(!r && n == APPSRC_MAX) r = APPST_FULL;
    if(!r){ v[n] = *s; r = added_write(v, n + 1); }
    pthread_mutex_unlock(&g_src);
    free(v);
    return r;
}
int appsrc_remove(const char *key){
    appsrc_t *v = malloc(sizeof *v * APPSRC_MAX); int r = v ? APPST_NONE : APPST_IO;
    pthread_mutex_lock(&g_src);
    int n = v ? added_read(v) : 0;
    for(int i = 0; i < n; i++) if(!strcmp(v[i].key, key)){
        appsrc_t gone = v[i];
        appst_store_t st = { gone.address, gone.pub, "", 0 };
        memmove(&v[i], &v[i + 1], (size_t)(--n - i) * sizeof *v);
        if(!(r = added_write(v, n))) appst_forget(&st);
        break;
    }
    pthread_mutex_unlock(&g_src);
    free(v);
    return r;
}
/* The key as one line of base64 between the two marks, whatever the lines of the file looked like. */
static int key_text(const char *pem, char *out, size_t cap){
    const char *a = strstr(pem, "-----BEGIN PUBLIC KEY-----"), *b = a ? strstr(a, "-----END PUBLIC KEY-----") : NULL;
    size_t n = (size_t)snprintf(out, cap, "-----BEGIN PUBLIC KEY-----\n");
    if(!b) return 0;
    for(a += 26; a < b && n + 1 < cap; a++) if(*a != '\r' && *a != '\n') out[n++] = *a;
    return a == b && (size_t)snprintf(out + n, cap - n, "\n-----END PUBLIC KEY-----\n") < cap - n;
}
int appsrc_probe(const char *link, const char *firmware, appsrc_t *out, appst_prog_t *pg){
    char url[400], pem[1025] = ""; mem_t m = { pem, 0 }; job_t j; appst_list_t l;
    memset(out, 0, sizeof *out);
    if(!address_ok(link, out->address, sizeof out->address)) return APPST_WRONG;
    appst_store_t st = { out->address, out->pub, firmware, 0 };
    int r = job_begin(&j, pg, 0);
    if(r) return r;
    r = !full_url(&st, "store.pub", url, sizeof url) ? APPST_NET : fetch(url, sizeof pem - 1, to_mem, &m, &j);
    if(r == APPST_WRONG || (!r && (memchr(pem, 0, m.n) || !key_text(pem, out->pub, sizeof out->pub)))) r = APPST_KEY;
    if((r = job_end(&j, r)) || (r = key_name(out->pub, out->key)) || (r = list_get(&st, &l, pg, 0))) return r;      /* a copy of a store we have must not touch its list */
    snprintf(out->name, sizeof out->name, "%s", l.name);
    appst_free(&l);
    return APPST_OK;
}
int appst_stopped(const appst_app_t *a, int build){
    if(a->stopped) for(const char *p = a->stopped; *p != ']'; p++) if(*p >= '1' && *p <= '9'){
        char *e; if(strtol(p, &e, 10) == build) return 1;
        p = e - 1;
    }
    return 0;
}

/* ---- the note of what came with an app ---- */
typedef struct { char *text; size_t len, cap; struct { uint32_t at; int32_t size; } *e; int n; } files_t;   /* size -1 = a folder */
typedef struct { char key[65], id[32], version[20], author[132], program[CAPP_TEXT]; int build, own_sound; files_t f; } note_t;

static const char *path_of(const files_t *f, int i){ return f->text + f->e[i].at; }
static int files_has(const files_t *f, const char *path){           /* the card does not tell capitals apart */
    for(int i = 0; i < f->n; i++) if(!strcasecmp(path_of(f, i), path)) return 1;
    return 0;
}
static int files_add(files_t *f, const char *path, long size){
    size_t k = strlen(path) + 1;
    if(f->len + k > f->cap){
        char *t = realloc(f->text, f->cap + 4096 + k);
        if(!t) return 0;
        f->text = t; f->cap += 4096 + k;
    }
    if(!f->e && !(f->e = malloc(FILES_MAX * sizeof *f->e))) return 0;
    memcpy(f->text + f->len, path, k);
    f->e[f->n].at = (uint32_t)f->len; f->e[f->n++].size = (int32_t)size;
    f->len += k;
    return 1;
}
static void note_free(note_t *t){ free(t->f.text); free(t->f.e); memset(t, 0, sizeof *t); }

/* A name inside an app's folder that the card can hold and that is not one of ours. */
static int name_ok(const char *p){
    if(!js_text_ok(p) || strlen(p) > 255 || strpbrk(p, "\\:*?\"<>|") || !strncasecmp(p, NOTE, sizeof NOTE - 1)) return 0;
    for(;;){
        size_t n = strcspn(p, "/");
        if(!n || p[n - 1] == '.' || p[n - 1] == ' ') return 0;    /* also "." and ".."; FAT drops dots at the end */
        if(!p[n]) return 1;
        p += n + 1;
    }
}
static int note_read(int root, const char *name, note_t *t){
    struct stat s; int ok = 0, used = 0;
    memset(t, 0, sizeof *t);
    int fd = openat(root, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if(fd < 0) return 0;
    char *b = !fstat(fd, &s) && S_ISREG(s.st_mode) && s.st_size > 0 && s.st_size <= NOTE_MAX ? malloc((size_t)s.st_size + 1) : NULL;
    ssize_t n = 0, k = 0;
    while(b && n < s.st_size && (k = read(fd, b + n, (size_t)(s.st_size - n))) > 0) n += k;
    close(fd);
    if(b && n == s.st_size){
        b[n] = 0;
        ok = sscanf(b, "diskOS app 1\n%64[0-9a-f]\n%31[a-z0-9-]\n%d\n%19[0-9.]\n%d\n%127[^\n]\n%131[^\n]\n%n",
                    t->key, t->id, &t->build, t->version, &t->own_sound, t->program, t->author, &used) == 7 && used;
        char *p = b + used, *e;
        while(ok && strcmp(p, "end\n")){
            long size = strtol(p, &e, 10);
            char *nl = strchr(e, '\n');
            if(e == p || *e != ' ' || !nl || t->f.n == FILES_MAX || size < -1 || size > PACKAGE_MAX) ok = 0;
            else { *nl = 0; ok = name_ok(e + 1) && files_add(&t->f, e + 1, size); p = nl + 1; }
        }
    }
    free(b);
    if(!ok) note_free(t);
    return ok;
}
static int note_write(int root, const note_t *t){
    int fd = openat(root, PART, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "w");
    if(!f){ int r = card_error(); if(fd >= 0) close(fd); return r; }
    fprintf(f, "diskOS app 1\n%s\n%s\n%d\n%s\n%d\n%s\n%s\n", t->key, t->id, t->build, t->version, t->own_sound, t->program, t->author);
    for(int i = 0; i < t->f.n; i++) fprintf(f, "%ld %s\n", (long)t->f.e[i].size, path_of(&t->f, i));
    fputs("end\n", f);
    int ok = !fflush(f) && !ferror(f) && !fsync(fd), r = ok ? APPST_OK : card_error();
    if(fclose(f) && !r) r = card_error();
    if(!r && (renameat(root, PART, root, NEXT) || syncfs(root))) r = card_error();
    return r;
}

/* ---- the card: FAT or exFAT, so no rename over something that is there ---- */
static int there(int root, const char *p){ struct stat s; return !fstatat(root, p, &s, AT_SYMLINK_NOFOLLOW); }
static int is_dir(int root, const char *p){ struct stat s; return !fstatat(root, p, &s, AT_SYMLINK_NOFOLLOW) && S_ISDIR(s.st_mode); }

/* Something the person's own use of the app made is in the way of a new file: it gets another name. */
static int put_aside(int root, const char *path){
    char to[300];
    for(int i = 1; i < 100; i++){
        snprintf(to, sizeof to, "%s.old%d", path, i);
        if(!there(root, to)) return renameat(root, path, root, to) ? card_error() : APPST_OK;
    }
    return APPST_CARD;
}
/* The folders above path, and path itself when whole. */
static int make_dirs(int root, const char *path, int whole, int aside){
    char p[300]; int r;
    snprintf(p, sizeof p, "%s", path);
    for(char *s = p; ; s++){
        if(*s && *s != '/') continue;
        char c = *s;
        if(!c && !whole) return APPST_OK;
        *s = 0;
        if(!is_dir(root, p)){
            if(aside && there(root, p) && (r = put_aside(root, p))) return r;
            if(mkdirat(root, p, 0755)) return card_error();
        }
        if(!c) return APPST_OK;
        *s = c;
    }
}
static void drop_empty_dirs(int root, const char *path, int whole){
    char p[300]; char *s;
    snprintf(p, sizeof p, "%s", path);
    if(!whole){ if(!(s = strrchr(p, '/'))) return; *s = 0; }
    while(!unlinkat(root, p, AT_REMOVEDIR) && (s = strrchr(p, '/'))) *s = 0;
}
static void drop_file(int root, const char *path){ unlinkat(root, path, 0); drop_empty_dirs(root, path, 0); }

static int drop_tree(int at, const char *name, const job_t *j){
    int fd = openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC), r = APPST_OK;
    DIR *d = fd < 0 ? NULL : fdopendir(fd);
    if(!d){ if(fd >= 0) close(fd); return APPST_OK; }
    for(struct dirent *e; !r && (e = readdir(d)); ){
        if(!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        r = gate(j) == APPST_CARD ? APPST_CARD : is_dir(fd, e->d_name) ? drop_tree(fd, e->d_name, j) : (unlinkat(fd, e->d_name, 0), APPST_OK);
    }
    closedir(d);
    if(!r) unlinkat(at, name, AT_REMOVEDIR);
    return r;
}

/* ---- finish or clean up: every step may be done twice ---- */
static int put_file(int root, const char *path, int ours){       /* ours = the old version had it: it may go */
    char from[300]; int r;
    snprintf(from, sizeof from, NEW "/%s", path);
    if(!there(root, from)) return APPST_OK;                        /* done before the power went */
    if((r = make_dirs(root, path, 0, 1))) return r;
    if(is_dir(root, path) && unlinkat(root, path, AT_REMOVEDIR) && (r = put_aside(root, path))) return r;
    if(!ours && there(root, path) && (r = put_aside(root, path))) return r;
    unlinkat(root, path, 0);
    return renameat(root, from, root, path) ? card_error() : APPST_OK;
}
static int is_doc(const char *path){ return !strcasecmp(path, "app.json"); }
static int unlist(const char *dir, const char *program){
    char p[700];
    snprintf(p, sizeof p, "%s/%s", dir, program);
    if(!capp_list_remove(p)) return APPST_OK;
    fprintf(stderr, "appstore: the list of installed apps cannot be changed\n");
    return APPST_FULL;
}
static int finish_install(int root, const char *dir, const job_t *j){
    note_t now, old; capp_t *c = malloc(sizeof *c); char json[600]; struct stat s; int r = APPST_OK;
    if(!c || !note_read(root, NEXT, &now)){ r = c ? APPST_NONE : APPST_IO; free(c); return r; }
    int had = note_read(root, NOTE, &old);
    if(there(root, NEW "/app.json")) unlinkat(root, "app.json", 0);    /* from here until the last file nobody can open it */
    for(int i = old.f.n - 1; i >= 0 && !(r = gate(j)); i--) if(!files_has(&now.f, path_of(&old.f, i))){
        if(old.f.e[i].size < 0) drop_empty_dirs(root, path_of(&old.f, i), 1); else drop_file(root, path_of(&old.f, i));
    }
    for(int i = 0; i < now.f.n && !r && !(r = gate(j)); i++){
        const char *p = path_of(&now.f, i);
        r = now.f.e[i].size < 0 ? make_dirs(root, p, 1, 1) : is_doc(p) ? APPST_OK : put_file(root, p, had && files_has(&old.f, p));
    }
    for(int i = 0; i < now.f.n && !r; i++) if(now.f.e[i].size >= 0 && !is_doc(path_of(&now.f, i)) &&
        (fstatat(root, path_of(&now.f, i), &s, AT_SYMLINK_NOFOLLOW) || !S_ISREG(s.st_mode) || s.st_size != now.f.e[i].size)) r = APPST_CARD;
    if(!r && syncfs(root)) r = card_error();
    if(!r && !(r = put_file(root, "app.json", 1)) && syncfs(root)) r = card_error();
    snprintf(json, sizeof json, "%s/app.json", dir);
    if(!r && capp_read(json, c)) r = APPST_CARD;
    if(!r && capp_list_add(c)) r = APPST_FULL;
    if(!r) r = drop_tree(root, NEW, j);
    if(!r){ unlinkat(root, NOTE, 0); if(renameat(root, NEXT, root, NOTE) || syncfs(root)) r = card_error(); }
    note_free(&now); note_free(&old); free(c);
    return r;
}
static int finish_remove(int root, const char *dir, const job_t *j){
    note_t t; int r = APPST_OK, listed = APPST_OK;
    if(note_read(root, GONE, &t)){
        listed = unlist(dir, t.program);
        unlinkat(root, "app.json", 0);
        for(int i = t.f.n - 1; i >= 0 && !(r = gate(j)); i--){
            if(t.f.e[i].size < 0) drop_empty_dirs(root, path_of(&t.f, i), 1); else drop_file(root, path_of(&t.f, i));
        }
        note_free(&t);
    }
    if(!r && syncfs(root)) r = card_error();                       /* the note goes last: with it this is done again */
    if(!r && !(r = listed)) unlinkat(root, GONE, 0);
    return r;
}
static int clean(int root, const job_t *j){ unlinkat(root, PART, 0); return drop_tree(root, NEW, j); }

/* Brings the folder of one app back to a whole state. A new version whose note is damaged goes; one that cannot be finished
 * goes only when the app is about to be installed anew or removed (again). */
static int settle(int root, const char *dir, const job_t *j, int again){
    int r = APPST_OK;
    if(there(root, GONE)) r = finish_remove(root, dir, j);
    if(!r && there(root, NEXT) && (r = finish_install(root, dir, j)) && (again || r == APPST_NONE) && !gate(j)){
        unlinkat(root, NEXT, 0); r = APPST_OK;
    }
    return r || there(root, NEXT) ? r : clean(root, j);
}
static int app_dir(const char *dir){ return open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); }

/* The folder's name says which store and app it belongs to; a note in any other place was copied there by hand. */
static void dir_name(const char *id, const char *key, char *out, size_t cap){ snprintf(out, cap, APPST_APPS "/%s.%.8s", id, key); }

/* Calls fn for every folder in Apps that has something of ours in it. */
static void each_app(const job_t *j, int (*fn)(int root, const char *dir, const job_t *j, void *ctx), void *ctx){
    DIR *d = opendir(APPST_APPS);
    if(!d) return;
    int go = 1;
    for(struct dirent *e; go && !gate(j) && (e = readdir(d)); ){
        char dir[512];
        if(e->d_name[0] == '.' || snprintf(dir, sizeof dir, APPST_APPS "/%s", e->d_name) >= (int)sizeof dir) continue;
        int root = app_dir(dir);
        if(root < 0) continue;
        go = fn(root, dir, j, ctx);
        close(root);
    }
    closedir(d);
}
static int recover_one(int root, const char *dir, const job_t *j, void *ctx){
    const char *s = strrchr(dir, '.');
    if(!s || strlen(s) != 9 || strspn(s + 1, DIGITS "abcdef") != 8) return 1;     /* not a folder of ours (dir_name): a copy made by hand stays */
    if(there(root, GONE) || there(root, NEXT) || there(root, NEW) || there(root, PART)){
        working_on(dir);
        int r = settle(root, dir, j, 0);
        if(r){ *(int *)ctx = r; fprintf(stderr, "appstore: an app could not be finished: %s\n", appst_reason(r)); }
    }
    rmdir(dir);                                                                    /* only when nothing is in it */
    return 1;
}
int appst_recover(void){
    job_t j; int r = job_begin(&j, NULL, 1), bad = APPST_OK;
    if(r) return r;
    each_app(&j, recover_one, &bad);
    if(!bad) bad = gate(&j);
    return job_end(&j, bad);
}

/* ---- unpack ---- */
typedef struct {
    int root, fd, ended, entries, r;
    long left, body, pad, dirty;                /* of the package; of this file; of its filling; not on the card yet */
    unsigned char h[512]; size_t hn;
    mbedtls_sha256_context sha;
    files_t f;
} unpack_t;

static long octal(const unsigned char *p, int n){ /* -1 = not a plain number */
    long v = 0; int i = 0;
    while(i < n && p[i] == ' ') i++;
    for(; i < n && p[i] >= '0' && p[i] <= '7'; i++){ if(v > LONG_MAX >> 4) return -1; v = v * 8 + (p[i] - '0'); }
    while(i < n && (p[i] == 0 || p[i] == ' ')) i++;
    return i == n ? v : -1;
}
static int file_done(unpack_t *u){
    int fd = u->fd;
    u->fd = -1;
    return fd >= 0 && close(fd) ? card_error() : APPST_OK;
}
static int header(unpack_t *u){
    char name[260], at[300]; size_t n = 0; unsigned sum = 0, any = 0; int r;
    for(int i = 0; i < 512; i++){ any |= u->h[i]; sum += i >= 148 && i < 156 ? ' ' : u->h[i]; }
    if(!any){ u->ended = 1; return APPST_OK; }
    if(u->ended || memcmp(u->h + 257, "ustar", 6) || octal(u->h + 148, 8) != (long)sum || ++u->entries > FILES_MAX) return APPST_PACKAGE;
    if(u->h[345]) n = (size_t)snprintf(name, sizeof name, "%.155s/", u->h + 345);
    snprintf(name + n, sizeof name - n, "%.100s", u->h);
    char *p = !strncmp(name, "./", 2) ? name + 2 : name;
    long size = octal(u->h + 124, 12);
    int type = u->h[156];
    if(type == '5'){
        n = strlen(p);
        if(n && p[n - 1] == '/') p[n - 1] = 0;
        if(!*p || !strcmp(p, ".")) return size ? APPST_PACKAGE : APPST_OK;
    }
    if((type != '5' && type != '0' && type != 0) || (type == '5' && size) || size < 0 || size > u->left || !name_ok(p) || files_has(&u->f, p))
        return APPST_PACKAGE;
    snprintf(at, sizeof at, NEW "/%s", p);
    if((r = make_dirs(u->root, at, type == '5', 0))) return r == APPST_SPACE ? r : errno == EEXIST || errno == ENOTDIR ? APPST_PACKAGE : APPST_CARD;
    if(!files_add(&u->f, p, type == '5' ? -1 : size)) return APPST_IO;
    if(type == '5') return APPST_OK;
    u->fd = openat(u->root, at, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0755);
    if(u->fd < 0) return errno == EEXIST ? APPST_PACKAGE : card_error();   /* the card's own idea of the same name */
    u->body = size; u->pad = (512 - size % 512) % 512;
    return size ? APPST_OK : file_done(u);
}
static int unpack(void *ctx, const unsigned char *d, size_t n){
    unpack_t *u = ctx; int r = APPST_OK;
    mbedtls_sha256_update(&u->sha, d, n);
    while(n && !r){
        size_t k;
        if(u->body){
            k = (size_t)u->body < n ? (size_t)u->body : n;
            ssize_t w = write(u->fd, d, k);
            if(w < 0 && errno == EINTR) continue;
            if(w <= 0) return card_error();
            k = (size_t)w; u->body -= (long)k;
            if((u->dirty += (long)k) >= SYNC_EVERY){ u->dirty = 0; if(syncfs(u->fd)) return card_error(); }
            if(!u->body) r = file_done(u);
        } else if(u->pad){
            k = (size_t)u->pad < n ? (size_t)u->pad : n;
            u->pad -= (long)k;
        } else {
            k = 512 - u->hn < n ? 512 - u->hn : n;
            memcpy(u->h + u->hn, d, k);
            u->hn += k;
        }
        d += k; n -= k; u->left -= (long)k;
        if(u->hn == 512){ u->hn = 0; r = header(u); }
    }
    return r;
}
static int room(int root, long need, const job_t *j){
    struct statvfs v;
    if(fstatvfs(root, &v)) return APPST_CARD;
    if((unsigned long long)v.f_bavail * v.f_frsize >= (unsigned long long)need + MARGIN) return APPST_OK;
    if(j->pg) j->pg->need_free = (long long)need + MARGIN;
    return APPST_SPACE;
}
static int get_package(int root, const char *url, const appst_app_t *a, note_t *t, const job_t *j){
    unpack_t *u = calloc(1, sizeof *u); unsigned char sum[32]; char h[65];
    if(!u) return APPST_IO;
    u->root = root; u->fd = -1; u->left = a->size;
    mbedtls_sha256_init(&u->sha);
    mbedtls_sha256_starts(&u->sha, 0);
    int r = mkdirat(root, NEW, 0755) ? card_error() : fetch(url, a->size, unpack, u, j);
    file_done(u);
    mbedtls_sha256_finish(&u->sha, sum);
    mbedtls_sha256_free(&u->sha);
    hex(sum, sizeof sum, h);
    if(!r && (u->left || strcmp(h, a->sha256))) r = APPST_WRONG;
    if(!r && (u->body || u->pad || u->hn)) r = APPST_PACKAGE;
    if(!r && syncfs(root)) r = card_error();
    if(!r) r = room(root, 0, j);                                   /* the folders of the new version still need some */
    t->f = u->f;
    free(u);
    return r;
}

/* ---- install, remove, look ---- */
/* Room in the list of installed apps, asked before the download. */
static int listable(int had){
    capp_t *v = malloc(sizeof *v * CAPP_MAX);
    int n = v ? capp_list(v, CAPP_MAX) : -1;
    free(v);
    return n < 0 || (!had && n >= CAPP_MAX) ? APPST_FULL : APPST_OK;
}
static int install(int root, const char *dir, const char *url, const appst_app_t *a, note_t *t, const job_t *j){
    note_t old; char json[600]; int r = settle(root, dir, j, 1);
    if(r) return r;
    int had = note_read(root, NOTE, &old);
    if(had && strcmp(old.key, t->key)) r = APPST_OTHER;
    else if(had && a->build < old.build) r = APPST_OLDER;
    note_free(&old);
    if(r || (r = listable(had))) return r;
    if((r = room(root, a->size, j)) || (r = get_package(root, url, a, t, j))) return r;
    capp_t *c = malloc(sizeof *c);
    snprintf(json, sizeof json, "%s/" NEW "/app.json", dir);
    r = !c ? APPST_IO : capp_read(json, c) ? APPST_PACKAGE : APPST_OK;
    if(!r) snprintf(t->program, sizeof t->program, "%s", strrchr(c->path, '/') + 1);
    free(c);
    if(!r) r = gate(j);
    int open_ = 0;
    if(!r && j->pg && !atomic_compare_exchange_strong(&j->pg->cancel, &open_, 2)) r = APPST_CANCEL;
    if(r) return r;
    if(j->pg) atomic_store(&j->pg->phase, 2);
    if((r = note_write(root, t))) return r;
    return (r = finish_install(root, dir, j)) == APPST_NONE ? APPST_CARD : r;
}
int appst_install(const appst_store_t *st, const appst_app_t *a, appst_prog_t *pg){
    job_t j; note_t t; char dir[512], url[1100];
    memset(&t, 0, sizeof t);
    if(appst_stopped(a, a->build)) return APPST_STOPPED;
    if(!a->fits) return APPST_FIRMWARE;
    if(!full_url(st, a->url, url, sizeof url)) return APPST_NET;
    int r = key_name(st->pub, t.key);
    if(r || (r = job_begin(&j, pg, 1))) return r;
    if(pg){ atomic_store(&pg->total, a->size); atomic_store(&pg->phase, 1); }
    snprintf(t.id, sizeof t.id, "%s", a->id); snprintf(t.version, sizeof t.version, "%s", a->version);
    snprintf(t.author, sizeof t.author, "%s", a->author);
    t.build = a->build; t.own_sound = a->own_sound;
    dir_name(a->id, t.key, dir, sizeof dir);
    working_on(dir);
    mkdir(APPST_APPS, 0755);
    int root = mkdir(dir, 0755) && errno != EEXIST ? -1 : app_dir(dir);
    r = root < 0 ? card_error() : install(root, dir, url, a, &t, &j);
    if(root >= 0){
        if(r && gate(&j) != APPST_CARD && !there(root, NEXT)) clean(root, &j);
        close(root);
        if(r) rmdir(dir);
    }
    note_free(&t);
    return job_end(&j, r);
}
int appst_remove(const appst_inst_t *a, int *kept){
    job_t j; note_t t; int r = job_begin(&j, NULL, 1);
    if(r) return r;
    working_on(a->dir);
    int root = app_dir(a->dir);
    r = root < 0 ? APPST_NONE : settle(root, a->dir, &j, 1);
    if(!r && !note_read(root, NOTE, &t)) r = APPST_NONE; else if(!r) note_free(&t);
    if(!r && (renameat(root, NOTE, root, GONE) || syncfs(root))) r = card_error();
    if(!r) r = finish_remove(root, a->dir, &j);
    if(root >= 0) close(root);
    int left = !r && rmdir(a->dir);
    if(kept) *kept = left;
    return job_end(&j, r);
}

typedef struct { appst_inst_t *v; int n, cap; } look_t;
static int look(int root, const char *dir, const job_t *j, void *ctx){
    look_t *l = ctx; note_t t; char want[512]; (void)j;
    if(!note_read(root, NOTE, &t)) return 1;
    dir_name(t.id, t.key, want, sizeof want);
    if(!strcasecmp(want, dir) && l->n < l->cap){
        appst_inst_t *a = &l->v[l->n++];
        snprintf(a->dir, sizeof a->dir, "%s", dir); snprintf(a->key, sizeof a->key, "%s", t.key);
        snprintf(a->id, sizeof a->id, "%s", t.id); snprintf(a->version, sizeof a->version, "%s", t.version);
        snprintf(a->author, sizeof a->author, "%s", t.author);
        a->build = t.build; a->own_sound = t.own_sound; a->whole = there(root, "app.json");
    }
    note_free(&t);
    return l->n < l->cap;
}
int appst_installed(appst_inst_t *v, int cap){
    job_t j; look_t l = { v, 0, cap };
    if(job_begin(&j, NULL, 1)) return -1;
    each_app(&j, look, &l);
    int r = gate(&j);
    job_end(&j, 0);
    return r ? -1 : l.n;
}
const appst_app_t *appst_newer(const appst_list_t *l, const appst_inst_t *a){
    if(!strcmp(l->key, a->key)) for(int i = 0; i < l->n; i++) if(!strcmp(l->app[i].id, a->id))
        return l->app[i].build > a->build && l->app[i].fits && !appst_stopped(&l->app[i], l->app[i].build) ? &l->app[i] : NULL;
    return NULL;
}
int appst_may_open(const char *path, int *own_sound){
    static const appst_store_t any = { "", "", "", 1 };
    char dir[512]; note_t t; appst_list_t l; int r = APPST_OK;
    const char *s = strrchr(path, '/');
    *own_sound = -1;
    if(!s || snprintf(dir, sizeof dir, "%.*s", (int)(s - path), path) >= (int)sizeof dir) return APPST_OK;
    pthread_mutex_lock(&g_mu);
    if(!strcmp(g_dir, dir)) r = APPST_BUSY;
    pthread_mutex_unlock(&g_mu);
    if(r || !sd_io_begin()) return r;                              /* without the card it cannot be opened anyway */
    int root = app_dir(dir), known = root >= 0 && note_read(root, NOTE, &t);
    if(root >= 0) close(root);
    sd_io_end();
    if(!known) return APPST_OK;                                    /* put on the card by hand */
    *own_sound = t.own_sound;
    if(!saved_read(&any, t.key, &l)){
        for(int i = 0; i < l.n; i++) if(!strcmp(l.app[i].id, t.id) && appst_stopped(&l.app[i], t.build)) r = APPST_STOPPED;
        appst_free(&l);
    }
    note_free(&t);
    return r;
}
