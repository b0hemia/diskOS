/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* The connection between diskOS and the App Store, a program of its own (storerun.c, or a newer one built separately).
 * diskOS starts it as STORE_ARGV0 with its end of a socketpair as STORE_FD. The store only shows and asks; reading lists,
 * checking, installing and removing stay in diskOS (storelink.c).
 *
 * Text lines of at most STORE_LINE bytes with the '\n'. A line is a word and fields "key=value", all apart by a TAB.
 * Neither side trusts the other: a line that is too long, an unknown word and a line without a field it needs are left out,
 * an unknown key is skipped. So both sides can get new words and keys without a new number.
 *
 * The first line of each side holds the number of this connection:
 *   diskOS: diskos  v=1  rotation=0..3 (screen, as ctl_rot_set)  accent=RRGGBB  dark=0|1
 *   store:  store   v=1        sent when it no longer needs the card (its look can be a file on it)
 * id is a text of up to 39 characters that only diskOS reads; the same app of two stores has two of them.
 * Store to diskOS, one job at a time (a second one is answered with done result=busy):
 *   list                       the saved list at once, then a new one from the network
 *   get id= | update id=       install this app; both do the same
 *   remove id=
 *   cancel                     the job that is running, or reading the list
 *   add                        the user wants to add apps from the card: diskOS shows that once this store has ended
 *   home                       the user wants Home: diskOS shows that once this store has ended
 *   hidden                     the answer to screen hide=1: it no longer draws
 * diskOS to store:
 *   list  name= official=0|1   a list begins, everything known so far is replaced; then its app lines, then
 *   end   result= [store=NAME] all of it was sent. saved: this was the list we had, a new one is being read. Any other
 *                              result than ok and cancelled: there is no new one (of that store), the one before stays
 *   app   id= name= author= summary= version= size= [category=game|tool] [day=] [licence=] [source=] [about=] [whats_new=]
 *         [store=NAME]         it comes from a store the user added, which nobody at diskOS checks
 *         [own_sound=1]        it plays sound itself
 *         [installed=VERSION]  it is on the card
 *         [update=1]           and the list has a newer build that can be installed
 *         [broken=1]           and it is damaged: get it again, or remove it
 *         [stopped=1]          its store has stopped the build on the card, or else the one in the list
 *         [other_firmware=1]   the one in the list does not run on this firmware
 *         [unlisted=1]         it is on the card but no longer in the list
 *         an app with a known id is replaced
 *   icon  id= png=             its picture, a PNG in base64, up to 5464 characters; after its app line, when a list is sent
 *   gone  id=                  it is no longer in the list nor on the card
 *   progress  id= done= total= bytes  [final=1] = being put in place, can no longer be cancelled
 *   done  id= result= [need=BYTES]     after the app line of the new state
 *   screen  dark=0|1 [hide=0|1]  the screen went off: touches do not count. hide=1: another app gets the screen, 0: it is
 *                              yours again, draw everything; without hide nothing changes in that
 * result: ok cancelled busy offline network clock store newer damaged space card stopped firmware failed */
#ifndef DISKOS_STOREWIRE_H
#define DISKOS_STOREWIRE_H
#include <errno.h>
#include <string.h>
#include <sys/socket.h>

#define STORE_ARGV0 "diskos-store"
#define STORE_FD    3
#define STORE_WIRE  1
#define STORE_LINE  8192

typedef struct { char b[STORE_LINE]; size_t n; int skip; } wire_t;

/* Reads what is there and calls fn for each whole line, without its '\n'. 0 = the other side is gone. */
static inline int wire_read(int fd, wire_t *w, void (*fn)(char *line)){
    for(int turn = 0; turn < 16; turn++){                              /* a side that never stops must not hold us */
        ssize_t k = recv(fd, w->b + w->n, sizeof w->b - w->n, MSG_DONTWAIT);
        if(k < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
        if(k == 0) return 0;
        w->n += (size_t)k;
        char *p = w->b, *end = w->b + w->n, *nl;
        while((nl = memchr(p, '\n', (size_t)(end - p)))){
            *nl = 0;
            if(!w->skip && strlen(p) == (size_t)(nl - p)) fn(p);       /* a NUL inside: not a line of text */
            w->skip = 0;
            p = nl + 1;
        }
        w->n = (size_t)(end - p);
        memmove(w->b, p, w->n);
        if(w->n == sizeof w->b){ w->n = 0; w->skip = 1; }
    }
    return 1;
}
/* The value of a field, or NULL. The line stays as it is; *len is the length of the value. */
static inline const char *wire_find(const char *line, const char *key, size_t *len){
    size_t k = strlen(key);
    for(const char *p = strchr(line, '\t'); p; p = strchr(p, '\t')){
        p++;
        if(!strncmp(p, key, k) && p[k] == '='){ *len = strcspn(p + k + 1, "\t"); return p + k + 1; }
    }
    return NULL;
}
/* Copies it whole or not at all: 0 = not there, or longer than cap. */
static inline int wire_text(const char *line, const char *key, char *out, size_t cap){
    size_t n; const char *v = wire_find(line, key, &n);
    out[0] = 0;
    if(!v || n >= cap) return 0;
    memcpy(out, v, n); out[n] = 0;
    return 1;
}
/* A number from 0 to 999999999999, else -1. */
static inline long long wire_int(const char *line, const char *key){
    size_t n; const char *v = wire_find(line, key, &n); long long r = 0;
    if(!v || n < 1 || n > 12 || strspn(v, "0123456789") < n) return -1;
    while(n--) r = r * 10 + (*v++ - '0');
    return r;
}
static inline int wire_is(const char *line, const char *word){
    size_t n = strlen(word);
    return !strncmp(line, word, n) && (!line[n] || line[n] == '\t');
}
#endif
