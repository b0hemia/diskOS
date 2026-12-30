/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "cardapps.h"
#include "jsread.h"
#include "sdio.h"
#include "storewire.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef CAPP_LIST
#define CAPP_LIST "/usr/data/fiio/third_party_apps.json"
#endif
#ifndef CAPP_KEY_WRITE
#define CAPP_KEY_WRITE write
#endif

const char *capp_reason(int r){
    static const char *const t[] = {
        "ok", "not a plain folder on the card", "app.json is missing or too big", "app.json is not valid",
        "the program is missing or not allowed", "the card is not ready",
        "it may use the sound output, which music playback holds", "the power key cannot be watched",
        "it could not be started", "another app is open", "the list of apps cannot be read" };
    return r >= 0 && r < (int)(sizeof t / sizeof t[0]) ? t[r] : "?";
}

static void take_text(js_t *j, char out[CAPP_TEXT]){
    if(js_peek(j) != '"'){ js_skip(j, 0); return; }
    if(!js_str(j, out, CAPP_TEXT) || !js_text_ok(out)) out[0] = 0;
}

/* ---- app.json ---- */
typedef struct { capp_t *a; char program[CAPP_TEXT], icon[CAPP_TEXT]; int schema, refused; } doc_t;

/* "y" or "n"; anything else refuses the document, as the stock UI does. */
static int take_yn(js_t *j, doc_t *d){
    char s[4] = "";
    if(js_peek(j) != '"') js_skip(j, 0); else js_str(j, s, sizeof s);
    if(strcmp(s, "y") && strcmp(s, "n")) d->refused = 1;
    return s[0] == 'y';
}
static void doc_field(void *ctx, const char *key, js_t *j){
    doc_t *d = ctx; char s[16] = "";
    if(!strcmp(key, "schema_version")){
        int c = js_peek(j);
        if(c == '-' || (c >= '0' && c <= '9')) d->schema = js_num(j) == 1.0; else js_skip(j, 0);
    }
    else if(!strcmp(key, "name")) take_text(j, d->a->name);
    else if(!strcmp(key, "author")) take_text(j, d->a->author);
    else if(!strcmp(key, "version")) take_text(j, d->a->version);
    else if(!strcmp(key, "executable")) take_text(j, d->program);
    else if(!strcmp(key, "icon")) take_text(j, d->icon);
    else if(!strcmp(key, "power_manage")) d->a->power_manage = take_yn(j, d);
    else if(!strcmp(key, "long_press_exit")) d->a->long_press_exit = take_yn(j, d);
    else if(!strcmp(key, "silent")){ if(js_peek(j) == '"') js_str(j, s, sizeof s); else js_skip(j, 0); d->a->silent = !strcmp(s, "y"); }
    else if(!strcmp(key, "background")){ if(js_peek(j) == '"') js_str(j, s, sizeof s); else js_skip(j, 0); d->a->background = !strcmp(s, "y"); }
    else if(!strcmp(key, "audio_mode")){
        if(js_peek(j) == '"') js_str(j, s, sizeof s); else js_skip(j, 0);
        d->a->self_audio = !strcmp(s, "self");
        if(!d->a->self_audio && strcmp(s, "managed")) d->refused = 1;
    }
    else js_skip(j, 0);
}
/* Reads a whole regular file that is not a link. Returns its size (the buffer is NUL-ended), -1 = no, 0 never. */
static long read_file(const char *path, char *buf, long cap){
    struct stat st; long n = 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if(fd < 0) return -1;
    if(fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 1 || st.st_size > cap) n = -1;
    while(n >= 0 && n < st.st_size){
        ssize_t r = read(fd, buf + n, (size_t)(st.st_size - n));
        if(r < 0 && errno == EINTR) continue;
        n = r > 0 ? n + r : -1;
    }
    close(fd);
    if(n > 0) buf[n] = 0;
    return n;
}
/* A plain file directly in dir (which ends in '/'), not a link. */
static int plain_file(const char *dir, const char *name, int mode, char *out, size_t cap){
    struct stat st;
    int n = snprintf(out, cap, "%s%s", dir, name);
    if(n > 0 && (size_t)n < cap && !lstat(out, &st) && S_ISREG(st.st_mode) && !access(out, mode)) return 1;
    out[0] = 0;
    return 0;
}
int capp_read(const char *json_path, capp_t *out){
    char dir[sizeof out->path], real[PATH_MAX], text[4097];
    doc_t d = { .a = out };
    memset(out, 0, sizeof *out);
    out->self_audio = out->power_manage = out->long_press_exit = 1;   /* the stock defaults */
    const char *slash = strrchr(json_path, '/');
    if(strncmp(json_path, CAPP_CARD, sizeof CAPP_CARD - 1) || strcmp(slash, "/app.json") ||
       (size_t)(slash - json_path) + 1 >= sizeof dir || slash - json_path < (long)sizeof CAPP_CARD - 1) return CAPP_BAD_PLACE;
    memcpy(dir, json_path, (size_t)(slash - json_path)); dir[slash - json_path] = 0;
    if(!realpath(dir, real) || strcmp(dir, real)) return CAPP_BAD_PLACE;   /* no "..", no linked folder */
    strcat(dir, "/");
    long n = read_file(json_path, text, 4096);
    if(n < 0) return CAPP_NO_FILE;
    js_t j = { text, text + n, 0 };
    js_object(&j, doc_field, &d, 0);
    if(!js_end(&j) || d.refused || !d.schema) return CAPP_BAD_JSON;
    const char *p = d.program;
    if(!*p || !strcmp(p, ".") || !strcmp(p, "..") ||
       p[strspn(p, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")] ||
       !plain_file(dir, p, X_OK, out->path, sizeof out->path)) return CAPP_BAD_PROGRAM;
    size_t k = strlen(d.icon);
    if(k > 4 && !strchr(d.icon, '/') && !strcmp(d.icon + k - 4, ".png")) (void)plain_file(dir, d.icon, F_OK, out->icon, sizeof out->icon);
    if(!out->name[0]) memcpy(out->name, d.program, sizeof out->name);
    return CAPP_OK;
}

/* ---- the installed list ---- */
typedef struct { capp_t *a; int fits; } entry_t;
static void entry_field(void *ctx, const char *key, js_t *j){
    entry_t *e = ctx; char *s = NULL; size_t cap = 0; int *b = NULL;
    if(!strcmp(key, "path")){ s = e->a->path; cap = sizeof e->a->path; }
    else if(!strcmp(key, "name")){ s = e->a->name; cap = sizeof e->a->name; }
    else if(!strcmp(key, "icon")){ s = e->a->icon; cap = sizeof e->a->icon; }
    else if(!strcmp(key, "self_audio")) b = &e->a->self_audio;
    else if(!strcmp(key, "power_manage")) b = &e->a->power_manage;
    else if(!strcmp(key, "long_press_exit")) b = &e->a->long_press_exit;
    if(s && js_peek(j) == '"'){ if(!js_str(j, s, cap)) e->fits = 0; }
    else if(b) *b = js_word(j, "true") ? 1 : (js_skip(j, 0), 0);
    else js_skip(j, 0);
}
int capp_list(capp_t *v, int cap){
    struct stat st; int n = 0;
    if(lstat(CAPP_LIST, &st)) return errno == ENOENT ? 0 : -1;
    char *text = st.st_size > 0 && st.st_size <= 1 << 20 ? malloc((size_t)st.st_size + 1) : NULL;
    if(!text) return -1;
    long len = read_file(CAPP_LIST, text, (long)st.st_size);
    js_t j = { text, text + (len > 0 ? len : 0), len <= 0 };
    if(!js_take(&j, '[')) j.bad = 1;
    else if(!js_take(&j, ']')){
        do {
            if(n == cap){ j.bad = 1; break; }
            memset(&v[n], 0, sizeof v[n]);
            entry_t e = { &v[n], 1 };
            js_object(&j, entry_field, &e, 0);
            if(!e.fits || !v[n].path[0]) j.bad = 1;   /* an entry we could not write back: never touch the file */
            n++;
        } while(!j.bad && js_take(&j, ','));
        if(!js_take(&j, ']')) j.bad = 1;
    }
    if(!js_end(&j)) n = -1;
    free(text);
    return n;
}
static void put_str(FILE *f, const char *key, const char *s){
    fprintf(f, "\"%s\":\"", key);
    for(; *s; s++){
        if(*s == '"' || *s == '\\') fprintf(f, "\\%c", *s);
        else if((unsigned char)*s < 0x20) fprintf(f, "\\u%04x", *s);
        else fputc(*s, f);
    }
    fputs("\",", f);
}
static int list_write(const capp_t *v, int n){
    char tmp[] = CAPP_LIST ".XXXXXX";
    int fd = mkstemp(tmp);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "w");
    if(!f){ if(fd >= 0){ close(fd); unlink(tmp); } return CAPP_BAD_LIST; }
    fputc('[', f);
    for(int i = 0; i < n; i++){
        fputs(i ? ",{" : "{", f);
        put_str(f, "path", v[i].path); put_str(f, "name", v[i].name);
        if(v[i].icon[0]) put_str(f, "icon", v[i].icon);
        fprintf(f, "\"self_audio\":%s,\"power_manage\":%s,\"long_press_exit\":%s}", v[i].self_audio ? "true" : "false",
                v[i].power_manage ? "true" : "false", v[i].long_press_exit ? "true" : "false");
    }
    fputc(']', f);
    int ok = fflush(f) == 0 && !ferror(f) && fsync(fd) == 0;
    if(fclose(f)) ok = 0;
    if(ok && !rename(tmp, CAPP_LIST)){
        *strrchr(tmp, '/') = 0;                 /* the new name reaches the flash too */
        if((fd = open(tmp, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) >= 0){ fsync(fd); close(fd); }
        return CAPP_OK;
    }
    unlink(tmp);
    return CAPP_BAD_LIST;
}
static int same_folder(const char *a, const char *b){
    const char *s = strrchr(a, '/');
    return s && !strncasecmp(a, b, (size_t)(s - a) + 1) && !strchr(b + (s - a) + 1, '/');
}
/* A folder has one entry: its program may have got another name when a newer version was copied over it. */
static int list_change(const char *path, const capp_t *add){
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;   /* the store's worker changes the list too */
    pthread_mutex_lock(&one);
    capp_t *v = malloc(sizeof *v * CAPP_MAX);
    int n = v ? capp_list(v, CAPP_MAX) : -1, r = CAPP_BAD_LIST, k = 0, put = !add;
    for(int i = 0; i < n; i++){
        if(!same_folder(v[i].path, path)){ if(k != i) v[k] = v[i]; k++; }
        else if(!put){ v[k++] = *add; put = 1; }
    }
    if(n >= 0 && !put && k < CAPP_MAX){ v[k++] = *add; put = 1; }
    if(n >= 0 && put) r = !add && k == n ? CAPP_OK : list_write(v, k);
    free(v);
    pthread_mutex_unlock(&one);
    return r;
}
int capp_list_add(const capp_t *a){ return list_change(a->path, a); }
int capp_list_remove(const char *path){ return list_change(path, NULL); }

int capp_by_hand(const char *folder){
    static const char *const note[] = { ".store", ".store.new", ".store.next", ".store.gone", ".store.part" };   /* appstore.c */
    char p[600];
    for(unsigned i = 0; i < sizeof note / sizeof note[0]; i++)
        if(snprintf(p, sizeof p, "%s/%s", folder, note[i]) >= (int)sizeof p || !access(p, F_OK)) return 0;
    return 1;
}
static int by_name(const void *a, const void *b){ return strcasecmp(((const capp_t *)a)->name, ((const capp_t *)b)->name); }
int capp_found(capp_t *v, int cap){
    static const char *const place[] = { CAPP_CARD "Apps", CAPP_CARD "Games" };
    capp_t *have = malloc(sizeof *have * CAPP_MAX);
    int n = 0, m = have ? capp_list(have, CAPP_MAX) : -1;
    for(int i = 0; m >= 0 && i < 2; i++){
        DIR *d = opendir(place[i]);
        for(struct dirent *e; d && n < cap && (e = readdir(d)); ){
            char p[600]; int at = 0;
            if(e->d_name[0] == '.' || snprintf(p, sizeof p, "%s/%s", place[i], e->d_name) >= (int)sizeof p - 10 || !capp_by_hand(p)) continue;
            strcat(p, "/app.json");
            if(capp_read(p, &v[n])) continue;
            while(at < m && strcasecmp(have[at].path, v[n].path)) at++;   /* the card does not tell a from A */
            if(at == m) n++;
        }
        if(d) closedir(d);
    }
    free(have);
    if(m < 0) return -1;
    qsort(v, (size_t)n, sizeof *v, by_name);
    return n;
}

/* ---- the power key ----
 * mq_player powers the Disc off the moment it reads code 264 (power held; V2.57 0x4e7534, V2.73 0x5269ac), and neither
 * version grabs the key device. While an app is open the UI grabs it, keeps 264 for itself and hands every other key
 * back through the same device, so the player and the app still get volume, play and a short power press. The kernel has
 * already recorded a press when we read it and drops a repeat of the same state, so a press is handed back as release +
 * press; the release could not be handed back at all, so the grab stays lifted until every key is up again and the
 * release reaches everybody by itself. What we write also comes back to us: nothing read meanwhile is handed on, else
 * one press runs in a circle for ever (seen on the Disc 2026-12-26). */
#define KEY_POWER_HELD 264
#ifndef EVIOCGRAB
#define EVIOCGRAB _IOW('E', 0x90, int)
#endif
#ifndef EVIOCGKEY
#define EVIOCGKEY(len) _IOC(_IOC_READ, 'E', 0x18, len)
#endif
typedef struct { uint32_t sec, usec; uint16_t type, code; int32_t value; } capp_ev;   /* the kernel's 32-bit layout */
static struct { int fd, held, lifted, spent; uint32_t gone_at; } K = { -1, 0, 0, 0, 0 };   /* spent: this press has ended an app already */

static int keys_open(void){
    if(K.fd >= 0) return 1;
    for(int i = 0; i < 8; i++){
        char path[64], name[32] = "";
        snprintf(path, sizeof path, "/sys/class/input/event%d/device/name", i);
        FILE *f = fopen(path, "r"); if(!f) continue;
        int got = fgets(name, sizeof name, f) != NULL; fclose(f);
        if(!got || strcspn(name, "\n") != 9 || strncmp(name, "x2000_key", 9)) continue;
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        K.fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if(K.fd >= 0 && ioctl(K.fd, EVIOCGRAB, 1L)){ close(K.fd); K.fd = -1; }
        break;
    }
    K.held = K.lifted = K.spent = 0;
    return K.fd >= 0;
}
static void keys_close(void){
    if(K.fd < 0) return;
    (void)ioctl(K.fd, EVIOCGRAB, 0L);
    close(K.fd);
    K.fd = -1; K.held = K.lifted = 0;
}
/* 1 = this key is down, code < 0 = any key but the held power key; an unreadable state counts as up, so the grab always comes back. */
static int keys_down(int code){
    unsigned char bits[96] = { 0 };   /* KEY_CNT / 8 */
    if(ioctl(K.fd, EVIOCGKEY(sizeof bits), bits) < 0) return 0;
    if(code >= 0) return (size_t)code < sizeof bits * 8 && (bits[code / 8] >> (code % 8) & 1);
    bits[KEY_POWER_HELD / 8] &= (unsigned char)~(1u << (KEY_POWER_HELD % 8));
    for(size_t i = 0; i < sizeof bits; i++) if(bits[i]) return 1;
    return 0;
}
/* 1 = the power key was held, or the key can no longer be watched. */
static int keys_pump(void){
    capp_ev ev[16]; ssize_t n; int end = 0;
    while(K.fd >= 0 && (n = read(K.fd, ev, sizeof ev)) > 0){
        for(size_t i = 0; i < (size_t)n / sizeof ev[0]; i++){
            if(ev[i].type != 1) continue;   /* EV_KEY */
            if(ev[i].code == KEY_POWER_HELD){ K.held = ev[i].value != 0; if(!K.held) K.spent = 0; end |= K.held && !K.spent; continue; }
            if(K.lifted || K.held || ev[i].value != 1) continue;   /* held: a lifted grab would show the player the power key */
            int down = keys_down(ev[i].code);   /* already up again: press + release instead */
            capp_ev out[4] = { ev[i], { 0, 0, 0, 0, 0 }, ev[i], { 0, 0, 0, 0, 0 } };   /* + SYN_REPORT */
            out[0].value = !down; out[2].value = down;
            (void)ioctl(K.fd, EVIOCGRAB, 0L);
            K.lifted = 1;
            if(CAPP_KEY_WRITE(K.fd, out, sizeof out) < 0) fprintf(stderr, "app: a key could not be handed back: %s\n", strerror(errno));
        }
    }
    if(K.fd >= 0 && K.lifted && !keys_down(-1)){
        if(ioctl(K.fd, EVIOCGRAB, 1L)){ keys_close(); end = 1; }   /* the app took the key: no way out left */
        K.lifted = 0;
    }
    return end;
}

/* ---- the running app ---- */
#define PUSHY_MS    10000u
#define END_KEY_MS  1000u   /* as the stock launcher: SIGTERM, one second, SIGKILL */
#define END_ALERT_MS 5000u  /* it is only asked to make room for an alert: more time, it may be busy */
#define END_CARD_MS  500u   /* a power-off waits only 1500 ms for the card (POWER_ANNOUNCE_DRAIN_MS) */
#define END_KILL_MS 3000u
#define KEY_UP_MS   5000u
#ifndef CAPP_DEV_DIR
#define CAPP_DEV_DIR "/sys/dev/block"
#endif
typedef struct {
    pid_t pid; int reaped, result, why, killed, card; uint32_t t0, dev_at; uint64_t media; char dev[160];
    int fd;                                   /* a background app's connection, else -1 */
    int hiding, hidden;                       /* told to leave the screen (since t0); it has */
    int again;                                /* it left for another app and comes back after it */
    unsigned want;                            /* it wants the screen; the lowest number has waited longest */
    int back;                                 /* it only waits to come back: not while another app is open, and after all others */
    uint32_t left; int pushy;                 /* when it went behind; it came back by itself at once: the key ends it, for PUSHY_MS */
    int light;                                /* on the screen: it wants that lit */
    int store;                                /* the App Store: it is told by storelink.c, fd is -1 */
    int adopted;                              /* from the UI before a theme change: the card is still to be taken */
    char json[sizeof ((capp_t *)0)->path];
} run_t;
static run_t S = { .fd = -1 }, B[CAPP_BG_MAX];   /* on the screen, and behind it */
static unsigned g_wants;
static char g_turn = '2';
void capp_turn(int quarters){ g_turn = (char)('0' + (quarters & 3)); }
static int tell(run_t *r, char c){ return r->fd >= 0 && send(r->fd, &c, 1, MSG_NOSIGNAL | MSG_DONTWAIT) == 1; }
static char g_colors[2 + 6 * CAPP_COLORS];       /* "c" and the letters, "" = none set */
static int tell_look(run_t *r){
    size_t n = strlen(g_colors);
    return tell(r, g_turn) && (!n || send(r->fd, g_colors, n, MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t)n);
}
void capp_colors(const uint32_t rgb[CAPP_COLORS]){
    char now[sizeof g_colors] = "c";
    for(int i = 0; i < 6 * CAPP_COLORS; i++) now[1 + i] = (char)('A' + (rgb[i / 6] >> (20 - i % 6 * 4) & 15));
    if(!strcmp(now, g_colors)) return;
    memcpy(g_colors, now, sizeof now);
    if(S.pid > 0 && S.fd >= 0 && !S.hiding && !S.hidden && !S.why) (void)send(S.fd, now, sizeof now - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
}
#define ADOPT_CARD_MS 20000u

/* A card pulled out while the app runs from it stays mounted (the app keeps it busy), so only its device tells. */
static int card_gone(run_t *r, uint32_t now){
    if(!r->dev[0] || now - r->dev_at < 1000) return 0;
    r->dev_at = now;
    return access(r->dev, F_OK) != 0 && errno == ENOENT;
}
static void watch_card(run_t *r, uint32_t now){
    struct stat st;
    r->dev_at = now; r->dev[0] = 0;
    if(!stat(r->json, &st)) snprintf(r->dev, sizeof r->dev, CAPP_DEV_DIR "/%u:%u", major(st.st_dev), minor(st.st_dev));
    if(access(r->dev, F_OK)) r->dev[0] = 0;   /* no such device to watch */
}

int capp_active(void){ return S.pid > 0 || K.fd >= 0; }
int capp_key_fd(void){ return K.fd; }

/* path NULL: our own program as the App Store. conn >= 0: the connection it gets as STORE_FD. */
#define CONN_ARG "--diskos-fd=3"
_Static_assert(STORE_FD == 3, "CONN_ARG names it");
static void child(const char *path, pid_t parent, int conn){
    char dir[sizeof ((capp_t *)0)->path + 2]; struct sigaction sa; sigset_t none;
    setpgid(0, 0);
    prctl(PR_SET_PDEATHSIG, SIGKILL);        /* a UI that dies takes the app along: fiio_init starts a new UI at once */
    if(getppid() != parent) _exit(126);
    memset(&sa, 0, sizeof sa); sa.sa_handler = SIG_DFL;
    for(int s = 1; s < 32; s++) sigaction(s, &sa, NULL);   /* ignored signals would survive the exec */
    sigemptyset(&none); sigprocmask(SIG_SETMASK, &none, NULL);
    int fd = open("/proc/self/oom_score_adj", O_WRONLY);   /* short of memory: the app goes, not the player */
    if(fd >= 0){ (void)!write(fd, "800", 3); close(fd); }
    fd = open("/dev/null", O_RDWR);
    if(fd < 0) _exit(126);
    for(int i = 0; i < 3; i++) dup2(fd, i);
    if(conn >= 0 && (conn == STORE_FD ? fcntl(conn, F_SETFD, 0) : dup2(conn, STORE_FD)) < 0) _exit(126);
    for(int i = conn >= 0 ? STORE_FD + 1 : 3; i < 1024; i++) close(i);
    if(!path){ execl("/proc/self/exe", STORE_ARGV0, (char *)NULL); _exit(127); }
    char *slash = strrchr(strcpy(dir + 1, path), '/');
    *slash = 0;
    if(chdir(dir + 1)) _exit(126);
    *slash = '/'; slash[-1] = '.';           /* "./program", as the stock launcher starts it */
    execl(slash - 1, slash - 1, conn >= 0 ? CONN_ARG : (char *)NULL, (char *)NULL);
    _exit(127);
}
static void card_done(run_t *r){ if(r->card){ r->card = 0; sd_io_end(); } }
static int start(const char *path, int card, int conn){
    if(!keys_open()){ if(card) sd_io_end(); return CAPP_NO_KEYS; }
    memset(&S, 0, sizeof S);
    S.card = card; S.fd = -1;
    S.media = sd_io_media_generation();
    pid_t me = getpid();
    S.pid = fork();
    if(S.pid == 0) child(path, me, conn);
    if(S.pid < 0){ S.pid = 0; keys_close(); card_done(&S); return CAPP_NO_START; }
    setpgid(S.pid, S.pid);                    /* whichever of the two runs first */
    return CAPP_OK;
}
int capp_start(const capp_t *a, uint32_t now_ms){
    if(S.pid > 0) return CAPP_BUSY;
    if(!a->silent) return CAPP_HAS_SOUND;
    if(!sd_io_begin()) return CAPP_NO_CARD;   /* held until the app is gone: USB storage and a power-off wait for it */
    int s[2] = { -1, -1 };
    if(a->background && socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, s)){ sd_io_end(); return CAPP_NO_START; }
    int r = start(a->path, 1, s[1]);
    if(s[1] >= 0) close(s[1]);
    if(r != CAPP_OK){ if(s[0] >= 0) close(s[0]); return r; }
    S.fd = s[0];
    (void)tell_look(&S);
    snprintf(S.json, sizeof S.json, "%.*s/app.json", (int)(strrchr(a->path, '/') - a->path), a->path);
    watch_card(&S, now_ms);
    return CAPP_OK;
}
int capp_start_store(int fd){
    if(S.pid > 0) return CAPP_BUSY;
    if(!sd_io_begin()) return CAPP_NO_CARD;   /* its look can be a file on the card */
    int r = start(NULL, 1, fd);
    if(r == CAPP_OK){ S.store = 1; snprintf(S.json, sizeof S.json, CAPP_STORE_NAME); }
    return r;
}
static run_t *store_run(void){
    if(S.pid > 0 && S.store) return &S;
    for(int i = 0; i < CAPP_BG_MAX; i++) if(B[i].pid > 0 && B[i].store) return &B[i];
    return NULL;
}
int capp_store_open(void){ return store_run() != NULL; }
void capp_store_hidden(void){ if(S.pid > 0 && S.store && S.hiding){ S.hiding = 0; S.hidden = 1; } }
void capp_store_ready(void){ run_t *r = store_run(); if(r) card_done(r); }
static void end_app(run_t *r, int why, uint32_t now){
    if(r->why || r->reaped) return;
    r->why = why; r->t0 = now;
    kill(-r->pid, SIGTERM);
}
void capp_end_card(uint32_t now){ run_t *r = store_run(); if(r) end_app(r, CAPP_ENDED_CARD, now); }
static int finish(run_t *r, int result){
    if(r->fd >= 0) close(r->fd);
    r->fd = -1; r->pid = 0;
    return result;
}
static void hear(run_t *r){
    char b[64]; ssize_t n;
    if(r->fd < 0 || (n = recv(r->fd, b, sizeof b, MSG_DONTWAIT)) < 0) return;
    if(n == 0){ close(r->fd); r->fd = -1; return; }   /* it has closed its end, so it can no longer be hidden or shown */
    for(ssize_t i = 0; i < n; i++){
        if(b[i] == 'h'){ r->hiding = 0; r->hidden = 1; }      /* also without being told to */
        else if(b[i] == 's' && r->hidden){ if(!r->want || r->back) r->want = ++g_wants; r->back = 0; }
        else if(b[i] == 's') r->light = 1;
    }
}
static run_t *bg_free(void){ for(int i = 0; i < CAPP_BG_MAX; i++) if(B[i].pid <= 0) return &B[i]; return NULL; }
static run_t *bg_find(const char *json){ for(int i = 0; i < CAPP_BG_MAX; i++) if(B[i].pid > 0 && !strcmp(B[i].json, json)) return &B[i]; return NULL; }
static int run_tick(run_t *r, uint32_t now);

int capp_tick(uint32_t now){
    if(keys_pump() && S.pid > 0 && !S.why && (!S.hiding || S.again)){
        if(S.hiding && !S.store) S.t0 = now;       /* already asked, for another app: now it has only its time */
        else if(!(S.pushy && now - S.left < PUSHY_MS) && bg_free() && tell(&S, 'h')){ S.hiding = 1; S.t0 = now; }
        else end_app(&S, CAPP_ENDED_KEY, now);
        S.again = 0;
    }
    if(S.pid <= 0){
        /* Keep the key until the finger is up: its repeats would power the Disc off. */
        if(K.fd >= 0 && (!K.held || now - K.gone_at >= KEY_UP_MS)) keys_close();
        return CAPP_CLOSED;
    }
    int r = run_tick(&S, now);
    if(r == CAPP_RUNNING && S.hidden && !S.why && !S.reaped){
        run_t *b = bg_free();
        if(!b) end_app(&S, CAPP_ENDED_KEY, now);
        else {
            *b = S;
            b->light = 0; b->again = 0; b->left = now;
            b->back = S.again && !S.want;                          /* S.want: its s came together with its h */
            if(b->back) b->want = ++g_wants;
            K.spent = K.held;
            S.pid = 0; S.fd = -1; S.card = 0; S.hidden = 0;
            K.gone_at = now;
            return CAPP_HIDDEN;
        }
    }
    if(r != CAPP_RUNNING){ K.gone_at = now; K.spent = K.held; }
    return r;
}
static int run_tick(run_t *r, uint32_t now){
    if(!r->reaped) hear(r);
    if(r->hiding && !r->why && now - r->t0 >= (r->again ? END_ALERT_MS : END_KEY_MS)) end_app(r, CAPP_ENDED_KEY, now);
    if(r->adopted && (r->card = sd_io_begin())){ r->adopted = 0; r->media = sd_io_media_generation(); watch_card(r, now); }
    if(r->adopted && now - r->t0 >= ADOPT_CARD_MS) end_app(r, CAPP_ENDED_CARD, now);
    if(r->card && (!sd_io_allowed() || sd_io_media_generation() != r->media || card_gone(r, now))) end_app(r, CAPP_ENDED_CARD, now);
    if(!r->reaped){
        siginfo_t si; memset(&si, 0, sizeof si);
        if(!waitid(P_PID, (id_t)r->pid, &si, WEXITED | WNOHANG | WNOWAIT) && si.si_pid == r->pid){
            kill(-r->pid, SIGKILL);           /* what it left behind; its id is still taken, so this can hit nobody else */
            waitpid(r->pid, NULL, 0);
            r->reaped = 1; r->killed = 1; r->t0 = now;
            r->result = r->why ? r->why : si.si_code != CLD_EXITED ? CAPP_CRASHED : si.si_status == 0 ? CAPP_CLOSED :
                       si.si_status == 126 || si.si_status == 127 ? CAPP_NOT_STARTED : CAPP_CRASHED;
        }
    }
    if(r->reaped && kill(-r->pid, 0) && errno == ESRCH){
        card_done(r);
        return finish(r, r->result);
    }
    if(r->why && !r->killed && now - r->t0 >= (r->why == CAPP_ENDED_CARD ? END_CARD_MS : END_KEY_MS)){
        kill(-r->pid, SIGKILL); kill(r->pid, SIGKILL);
        r->killed = 1; r->t0 = now;
    }
    if(r->killed && now - r->t0 >= END_KILL_MS){
        if(r->card) sd_io_fault();            /* it still holds the card: no unmount this boot, the lease stays taken */
        return finish(r, CAPP_STUCK);
    }
    return CAPP_RUNNING;
}

/* ---- behind the other screens ---- */
int capp_bg_tick(uint32_t now){
    int ended = 0;
    for(int i = 0; i < CAPP_BG_MAX; i++) if(B[i].pid > 0) ended |= run_tick(&B[i], now) != CAPP_RUNNING;
    return ended;
}
int capp_bg_count(void){ int n = 0; for(int i = 0; i < CAPP_BG_MAX; i++) n += B[i].pid > 0; return n; }
int capp_bg_ending(void){ for(int i = 0; i < CAPP_BG_MAX; i++) if(B[i].pid > 0 && (B[i].why || B[i].reaped || B[i].adopted)) return 1; return 0; }
int capp_bg_fd(int i){ return i >= 0 && i < CAPP_BG_MAX && B[i].pid > 0 ? B[i].fd : -1; }
int capp_bg_running(const char *json){ run_t *r = bg_find(json); return r && !r->why && !r->reaped; }
const char *capp_bg_wants(void){
    const run_t *r = NULL;
    for(int i = 0; i < CAPP_BG_MAX; i++){
        const run_t *b = &B[i];
        if(b->pid <= 0 || !b->want || b->why || b->reaped || (b->back && S.pid > 0)) continue;
        if(!r || b->back < r->back || (b->back == r->back && b->want < r->want)) r = b;
    }
    return r ? r->json : NULL;
}
int capp_make_room(uint32_t now){
    if(S.pid <= 0 || S.why || S.reaped) return 0;
    if(S.hiding) return 1;
    if(!bg_free() || (!S.store && !tell(&S, 'h'))) return 0;
    S.hiding = S.again = 1; S.t0 = now;
    return S.store ? 2 : 1;
}
int capp_wants_light(int done){
    if(S.pid <= 0) return 0;
    if(done) S.light = 0;
    return S.light;
}
int capp_bg_show(const char *json, uint32_t now){
    run_t *r = bg_find(json);
    if(!r || r->why || r->reaped || S.pid > 0) return CAPP_BUSY;
    if(!keys_open()) return CAPP_NO_KEYS;
    r->pushy = r->want && !r->back && now - r->left < 3000;
    r->want = r->hidden = r->back = 0;
    S = *r;
    r->pid = 0; r->fd = -1; r->card = 0;
    if(!S.store && !(tell_look(&S) && tell(&S, 's'))) end_app(&S, CAPP_ENDED_KEY, now);   /* it no longer listens: capp_tick sees it end */
    return CAPP_OK;
}
void capp_bg_stop(const char *json, uint32_t now){
    for(int i = 0; i < CAPP_BG_MAX; i++) if(B[i].pid > 0 && (!json || !strcmp(B[i].json, json))) end_app(&B[i], CAPP_ENDED_KEY, now);
}
int capp_bg_stop_id(const char *id, uint32_t now){
    int left = 0; size_t n = strlen(id);
    for(int i = 0; i < CAPP_BG_MAX; i++){
        if(B[i].pid <= 0 || B[i].store) continue;
        const char *e = strrchr(B[i].json, '/'), *s = e;
        while(s && s > B[i].json && s[-1] != '/') s--;
        if(!s || strncmp(s, id, n) || s[n] != '.') continue;
        end_app(&B[i], CAPP_ENDED_KEY, now);
        left = 1;
    }
    return left;
}
#define KEEP_ENV "DISKOS_APPS_OPEN"
void capp_bg_keep(void){
    run_t *store = store_run();
    if(store){ kill(-store->pid, SIGKILL); waitpid(store->pid, NULL, 0); }   /* its connection does not go along */
    char all[CAPP_BG_MAX * (sizeof B[0].json + 32)] = "";
    for(int i = 0; i < CAPP_BG_MAX; i++){
        if(B[i].pid <= 0 || B[i].store) continue;
        if(B[i].why || B[i].reaped || B[i].fd < 0){      /* the new UI could not reach it, nor end it before the card is closed */
            if(!B[i].reaped){ kill(-B[i].pid, SIGKILL); waitpid(B[i].pid, NULL, 0); }
            continue;
        }
        size_t n = strlen(all);
        snprintf(all + n, sizeof all - n, "%d %d %u %s\n", (int)B[i].pid, B[i].fd, B[i].want, B[i].json);
        fcntl(B[i].fd, F_SETFD, 0);
    }
    if(all[0]) setenv(KEEP_ENV, all, 1); else unsetenv(KEEP_ENV);
}
void capp_bg_adopt(uint32_t now){
    const char *s = getenv(KEEP_ENV);
    for(int i = 0; s && *s && i < CAPP_BG_MAX; i++){
        run_t *r = &B[i]; int pid, at = 0; siginfo_t si;
        memset(r, 0, sizeof *r); r->fd = -1;
        if(sscanf(s, "%d %d %u %n", &pid, &r->fd, &r->want, &at) != 3 || !at) break;
        size_t n = strcspn(s + at, "\n");
        if(n < sizeof r->json && pid > 0 && !waitid(P_PID, (id_t)pid, &si, WEXITED | WNOHANG | WNOWAIT)){   /* our child */
            memcpy(r->json, s + at, n);
            fcntl(r->fd, F_SETFD, FD_CLOEXEC);
            r->hidden = r->adopted = 1; r->t0 = now; r->pid = pid;
            if(r->want > g_wants) g_wants = r->want;
        }
        s += at + n; if(*s) s++;
    }
    unsetenv(KEEP_ENV);
}
