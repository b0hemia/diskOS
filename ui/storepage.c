/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "storepage.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PORT 8081
#define REQUEST 4096
#define ANSWER 24576                         /* APPSRC_MAX stores with long names, all of it escaped */

static pthread_t g_thread; static int g_live, g_fd = -1;
static _Atomic int g_run, g_gone;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static appsrc_t g_found; static int g_has;               /* under g_mu */
static appst_prog_t g_pg;
static char g_token[17], g_url[96], g_own[304], g_own_key[65], g_fw[16];

/* ---- text ---- */
typedef struct { char *b; int n, cap; } page_t;
static void add(page_t *p, const char *f, ...){
    va_list a; va_start(a, f);
    int k = vsnprintf(p->b + p->n, (size_t)(p->cap - p->n), f, a);
    va_end(a);
    p->n = k < 0 || k >= p->cap - p->n ? p->cap - 1 : p->n + k;
}
static void add_text(page_t *p, const char *s){
    for(; *s; s++){
        if(strchr("&<>\"'", *s)) add(p, "&#%d;", *s);
        else add(p, "%c", *s);
    }
}
static int hexv(char c){ return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
/* A field of a sent form, decoded; 0 = not there or too long. */
static int field(const char *body, const char *key, char *out, size_t cap){
    size_t k = strlen(key), n = 0;
    out[0] = 0;
    for(const char *p = body; p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL){
        if(strncmp(p, key, k) || p[k] != '=') continue;
        for(p += k + 1; *p && *p != '&' && *p != '\r' && *p != '\n'; p++){
            if(n + 1 >= cap){ out[0] = 0; return 0; }
            if(*p == '%' && hexv(p[1]) >= 0 && hexv(p[2]) >= 0){ out[n++] = (char)(hexv(p[1]) << 4 | hexv(p[2])); p += 2; }
            else out[n++] = *p == '+' ? ' ' : *p;
        }
        out[n] = 0;
        return strlen(out) == n;
    }
    return 0;
}

/* ---- the page ---- */
static const char HEAD[] = "<!doctype html><html lang=en><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'><title>App stores</title><style>"
    "body{font:16px/1.45 -apple-system,system-ui,sans-serif;max-width:30em;margin:0 auto;padding:2em 1.2em;color:#1d1a16;background:#faf8f4}"
    "h1{font-size:1.7em;margin:0}h2{font-size:1.15em;margin:1.8em 0 .2em}p{margin:.2em 0 1em;color:#6b645a}"
    ".s{display:flex;align-items:center;gap:1em;background:#fff;border:1px solid #e4dfd5;border-radius:14px;padding:.8em 1em;margin:.7em 0}"
    ".s div{flex:1;min-width:0;overflow-wrap:anywhere}.s b{display:block}.s span{color:#6b645a;font-size:.88em}"
    "input{width:100%;box-sizing:border-box;padding:.8em;font-size:1em;border:1px solid #8d857a;border-radius:14px;background:#fff;color:inherit}"
    "button{font:inherit;font-weight:600;border:0;border-radius:14px;padding:.85em;width:100%;margin-top:.8em;background:#c4660a;color:#fff}"
    ".s button{width:auto;margin:0;padding:.7em .2em;background:none;color:#b3361e}"
    ".m{background:#fff;border:1px solid #c4660a;border-radius:14px;padding:.8em 1em;color:#1d1a16}"
    "</style><h1>App stores</h1><p>on your Snowsky Disc</p>";
static void page(page_t *p, const char *say){
    char host[304]; appsrc_t *v = malloc(sizeof *v * APPSRC_MAX);
    int n = v ? appsrc_load(v) : 0;
    add(p, "%s", HEAD);
    if(say) add(p, "<p class=m role=status>%s</p>", say);
    add(p, "<div class=s><div><b>diskOS</b><span>Checked apps</span></div><span>Built in</span></div>");
    for(int i = 0; i < n; i++){
        add(p, "<form class=s method=post action='/%s/remove'><div><b>", g_token);
        add_text(p, v[i].name);
        add(p, "</b><span>");
        add_text(p, appsrc_host(v[i].address, host, sizeof host));
        add(p, "</span></div><input type=hidden name=key value=%s><button>Remove</button></form>", v[i].key);
    }
    add(p, "<form method=post action='/%s/add'><h2><label for=l>Add a store</label></h2><p>Paste the store's link</p>"
           "<input id=l name=link type=url placeholder='https://' maxlength=300 autocapitalize=off autocorrect=off spellcheck=false required>"
           "<button>Add store</button></form><p style='margin-top:1.4em'>Then say yes on the Disc. Apps from other stores aren't checked by diskOS.</p></html>", g_token);
    free(v);
}
static const char *why(int r){
    switch(r){
    case APPST_WRONG: return "That isn't a link to a store. It starts with https://";
    case APPST_NET: return "No store answered at this link. Check it and try again.";
    case APPST_CERT: return "The server's certificate isn't valid, or the date on the Disc is wrong.";
    case APPST_SCHEMA: return "This store needs a newer diskOS.";
    case APPST_BUSY: case APPST_CANCEL: return "The Disc is busy. Try again in a moment.";
    case APPST_OTHER: return "This store is on your Disc already.";
    case APPST_FULL: return "There is room for 8 stores. Remove one first.";
    case APPST_IO: return "Something went wrong. Try again.";
    default: return "There is no valid store at this link.";
    }
}
static int same_place(const char *a, const char *b){
    size_t n = strlen(a), m = strlen(b);
    while(n && a[n - 1] == '/') n--;
    while(m && b[m - 1] == '/') m--;
    return n && n == m && !strncasecmp(a, b, n);
}
static int add_store(const char *link){
    appsrc_t s, *v = malloc(sizeof *v * APPSRC_MAX);
    int n = v ? appsrc_load(v) : 0, r = !v ? APPST_IO : n >= APPSRC_MAX ? APPST_FULL : APPST_OK;
    for(int i = 0; i < n; i++) if(same_place(v[i].address, link)) r = APPST_OTHER;
    if(same_place(g_own, link)) r = APPST_OTHER;
    if(!r) r = appsrc_probe(link, g_fw, &s, &g_pg);           /* a cancel stays: nothing begins once the page is going */
    for(int i = 0; i < n && !r; i++) if(!strcmp(v[i].key, s.key)) r = APPST_OTHER;
    if(!r && !strcmp(g_own_key, s.key)) r = APPST_OTHER;      /* the built-in store, somewhere else */
    free(v);
    if(r) return r;
    pthread_mutex_lock(&g_mu);
    g_found = s; g_has = 1;
    pthread_mutex_unlock(&g_mu);
    return APPST_OK;
}
int storepage_answer(char *request, char *out, int cap){
    char *body = strstr(request, "\r\n\r\n"), base[40], text[1024]; const char *say = NULL, *status = "404 Not Found"; page_t p = { NULL, 0, ANSWER };
    size_t k = (size_t)snprintf(base, sizeof base, "/%s/", g_token);
    int post = !strncmp(request, "POST ", 5), get = !strncmp(request, "GET ", 4), ours = 0;
    const char *path = request + (post ? 5 : 4);
    if((post || get) && g_token[0] && !strncmp(path, base, k) && (p.b = malloc(ANSWER))){
        path += k; p.b[0] = 0;
        ours = get && *path == ' ';
        if(post && body && !strncmp(path, "add ", 4)){
            int r = field(body + 4, "link", text, sizeof text) ? add_store(text) : APPST_WRONG;
            say = r ? why(r) : "Found it. Now say yes on the Disc.";
            ours = 1;
        } else if(post && body && !strncmp(path, "remove ", 7)){
            int r = field(body + 4, "key", text, sizeof text) ? appsrc_remove(text) : APPST_NONE;
            if(!r) atomic_store(&g_gone, 1);
            say = r ? "It could not be removed." : "Removed. Its apps stay on the Disc.";
            ours = 1;
        }
        if(ours){ status = "200 OK"; page(&p, say); }
    }
    int n = snprintf(out, (size_t)cap, "HTTP/1.0 %s\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %d\r\nCache-Control: no-store\r\n"
                     "Referrer-Policy: no-referrer\r\nX-Frame-Options: DENY\r\nContent-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; form-action 'self'\r\n"
                     "Connection: close\r\n\r\n%s", status, ours ? p.n : 0, ours ? p.b : "");
    free(p.b);
    return n < cap ? n : cap - 1;
}

/* ---- the server ---- */
static long long now_ms(void){ struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000; }
static int ready(int fd, short what, long long until){
    while(atomic_load(&g_run) && now_ms() < until){
        struct pollfd p = { fd, what, 0 };
        if(poll(&p, 1, 100) > 0) return 1;
    }
    return 0;
}
static void serve(int c){
    static char in[REQUEST], out[ANSWER + 1024];
    long long until = now_ms() + 8000; int n = 0, whole = 0;
    if(!ready(c, POLLIN, now_ms() + 1000)) return;            /* browsers open a spare connection and say nothing on it */
    while(!whole && n < REQUEST - 1 && ready(c, POLLIN, until)){
        ssize_t k = recv(c, in + n, (size_t)(REQUEST - 1 - n), MSG_DONTWAIT);
        if(k <= 0) return;
        in[n += (int)k] = 0;
        char *end = strstr(in, "\r\n\r\n"), *len = strcasestr(in, "\r\ncontent-length:");
        whole = end && (!len || len > end || n - (end + 4 - in) >= atoi(len + 17));
    }
    if(!whole) return;
    n = storepage_answer(in, out, sizeof out);
    until = now_ms() + 8000;
    for(int at = 0; at < n && ready(c, POLLOUT, until); ){
        ssize_t k = send(c, out + at, (size_t)(n - at), MSG_DONTWAIT | MSG_NOSIGNAL);
        if(k <= 0) return;
        at += (int)k;
    }
}
static void *run(void *x){
    (void)x;
    while(atomic_load(&g_run)){
        struct pollfd p = { g_fd, POLLIN, 0 };
        if(poll(&p, 1, 200) <= 0) continue;
        int c = accept4(g_fd, NULL, NULL, SOCK_CLOEXEC);
        if(c >= 0){ serve(c); close(c); }
    }
    return NULL;
}
static int wifi_ip(struct in_addr *out){
#ifdef DISKOS_HOST                          /* tests and pictures: this computer only */
    if(getenv("DISKOS_HOST_STORE")) return inet_aton("127.0.0.1", out);
#endif
    struct ifreq r; int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), ok;
    memset(&r, 0, sizeof r);
    snprintf(r.ifr_name, sizeof r.ifr_name, "wlan0");
    ok = s >= 0 && !ioctl(s, SIOCGIFADDR, &r);
    if(s >= 0) close(s);
    if(ok) *out = ((struct sockaddr_in *)&r.ifr_addr)->sin_addr;
    return ok;
}
static int new_token(void){
    unsigned char b[8]; int f = open("/dev/urandom", O_RDONLY | O_CLOEXEC), ok = f >= 0 && read(f, b, sizeof b) == (ssize_t)sizeof b;
    if(f >= 0) close(f);
    for(int i = 0; i < 8 && ok; i++) sprintf(g_token + 2 * i, "%02x", b[i]);
    return ok;
}
int storepage_start(const char *own, const char *own_pub, const char *firmware){
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(PORT) }; int one = 1;
    if(g_live) return 0;
    snprintf(g_own, sizeof g_own, "%s", own); snprintf(g_fw, sizeof g_fw, "%s", firmware);
    if(appst_key(own_pub, g_own_key)) g_own_key[0] = 0;
    memset(&g_pg, 0, sizeof g_pg);
    if(!wifi_ip(&a.sin_addr) || !new_token()) return -1;
    g_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if(g_fd < 0) return -1;
    setsockopt(g_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    atomic_store(&g_run, 1);
    if(bind(g_fd, (struct sockaddr *)&a, sizeof a) || listen(g_fd, 4) || pthread_create(&g_thread, NULL, run, NULL)){
        close(g_fd); g_fd = -1; atomic_store(&g_run, 0); g_token[0] = 0;
        return -1;
    }
    g_live = 1;
    snprintf(g_url, sizeof g_url, "http://%s:%d/%s/", inet_ntoa(a.sin_addr), PORT, g_token);
    return 0;
}
void storepage_stop(void){
    if(g_live){
        atomic_store(&g_run, 0);
        (void)appst_cancel(&g_pg);
        pthread_join(g_thread, NULL);
        close(g_fd);
    }
    g_live = 0; g_fd = -1; g_url[0] = g_token[0] = 0;
    pthread_mutex_lock(&g_mu); g_has = 0; pthread_mutex_unlock(&g_mu);         /* nobody was asked */
}
const char *storepage_url(void){ return g_url; }
int storepage_found(appsrc_t *out){
    pthread_mutex_lock(&g_mu);
    int has = g_has;
    if(has) *out = g_found;
    g_has = 0;
    pthread_mutex_unlock(&g_mu);
    return has;
}
int storepage_removed(void){ return atomic_exchange(&g_gone, 0); }
