/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "theme_selection.h"
#include "config.h"
#include "embedded_helper.h"
#include "sd_theme_seed.h"
#include "sdio.h"
#include "screens.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mbedtls/sha256.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

static const char *const ids[] = {
    "diskos.halo", "diskos.something", "diskos.hifi", "diskos.terminal",
    "diskos.bauhaus", "diskos.blueprint", "diskos.stone", "diskos.zine"
};
_Static_assert(sizeof ids / sizeof *ids == THEME_PRESET_COUNT, "selection preset order");

static theme_selection_t running;
static bool fallback;
typedef struct {
    char selection[CFG_VALUE_CAP], preset[CFG_VALUE_CAP];
    bool has_selection, has_preset;
} saved_pair_t;

typedef struct {
    saved_pair_t choice;
    saved_pair_t before;
    char phase[48];
} theme_journal_t;

static theme_journal_t original;
static bool painting;
static bool pending;
static bool waiting;                              /* Halo is shown only because the card was closed */

#define THEME_CRASH_DIR "/usr/data"
#define THEME_CRASH_PATH THEME_CRASH_DIR "/diskos-theme-crash"

typedef struct {
    char version[4];
    unsigned char source, count;
    char id[65], digest[65];
} theme_crash_record_t;

static theme_crash_record_t next_crash;
static bool clear_crashes;
static atomic_int painted;
static atomic_int crash_dir, clear_on_exit;
static atomic_uchar published[sizeof(theme_crash_record_t)];
_Static_assert(ATOMIC_CHAR_LOCK_FREE == 2, "signal handler needs lock-free bytes");
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal handler needs lock-free atomics");

/* As in the config store, sync the file before rename and the directory after.
 * The UI has one writer. Only the first terminating handler may acquire it. */
static void write_crash_record(bool failed)
{
    unsigned char bytes[sizeof published / sizeof published[0]];
    for (size_t i = 0; i < sizeof bytes; ++i)
        bytes[i] = failed ? atomic_load_explicit(&published[i], memory_order_relaxed) : 0;
    int dir = atomic_load(&crash_dir);
    int fd = openat(dir, "diskos-theme-crash.tmp",
                  O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    if (fd >= 0) {
        bool written = eh_write_all(fd, bytes, sizeof bytes) == 0 &&
                       fsync(fd) == 0;
        if (close(fd) == 0 && written && renameat(dir, "diskos-theme-crash.tmp", dir, "diskos-theme-crash") == 0)
            (void)fsync(dir);
    }
}

static bool take_painted(void)
{
    int owner = (int)getpid();
    return atomic_compare_exchange_strong(&painted, &owner, 0);
}

void theme_selection_crashed(void)
{
    if (take_painted()) write_crash_record(true);
}

void theme_selection_healthy(void)
{
    if (take_painted() && atomic_load(&clear_on_exit)) write_crash_record(false);
}

void theme_selection_painted(void)
{
    const theme_engine_t *engine = theme_engine_active();
    if (!fallback && next_crash.count && engine && !strcmp(engine->id, running.id)) {
        int dir = open(THEME_CRASH_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dir < 0) return;
        const unsigned char *bytes = (const unsigned char *)&next_crash;
        for (size_t i = 0; i < sizeof next_crash; ++i)
            atomic_store_explicit(&published[i], bytes[i], memory_order_relaxed);
        atomic_store(&crash_dir, dir);
        atomic_store(&clear_on_exit, clear_crashes);
        if (clear_crashes) {
            char owner[32];
            snprintf(owner, sizeof owner, "%ld", (long)getpid());
            (void)setenv("DISKOS_THEME_CLEAN_EXEC", owner, 1);
        }
        atomic_store(&painted, (int)getpid());
    }
}

static bool prepare_crash_record(const theme_selection_t *s)
{
    static const char version[] = {'D', 'T', 'C', '1'};
    theme_crash_record_t last;
    int fd = open(THEME_CRASH_PATH, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    ssize_t n = -1;
    if (fd >= 0) {
        do n = read(fd, &last, sizeof last); while (n < 0 && errno == EINTR);
        close(fd);
    }
    clear_crashes = n == (ssize_t)sizeof last && !memcmp(last.version, version, sizeof version) &&
                    last.count > 0 && last.count <= 2;
    next_crash = (theme_crash_record_t){.source = s->source, .count = 1};
    memcpy(next_crash.version, version, sizeof version);
    strcpy(next_crash.id, s->id);
    strcpy(next_crash.digest, s->digest);
    if (clear_crashes && last.source == next_crash.source &&
        !memcmp(last.id, next_crash.id, sizeof last.id) &&
        !memcmp(last.digest, next_crash.digest, sizeof last.digest)) {
        if (last.count == 2 && (s->source != THEME_BUILTIN || s->preset != 0)) return false;
        next_crash.count = 2;
    }
    return true;
}

theme_selection_t theme_selection_builtin(int preset)
{
    if ((unsigned)preset >= THEME_PRESET_COUNT) preset = 0;
    theme_selection_t s = {.source = THEME_BUILTIN, .preset = preset};
    snprintf(s.id, sizeof s.id, "%s", ids[preset]);
    return s;
}

theme_selection_t theme_selection_get(void)
{
    const char *value = cfg_get_str("theme_sel", NULL);
    if (!value) {
        int preset = cfg_get_int("theme_preset", 0);
        if (preset == THEME_PRESET_CUSTOM)
            return (theme_selection_t){.source = THEME_LEGACY, .preset = THEME_PRESET_CUSTOM};
        return theme_selection_builtin(preset);
    }
    if (!strcmp(value, "{\"src\":\"legacy\"}"))
        return (theme_selection_t){.source = THEME_LEGACY, .preset = THEME_PRESET_CUSTOM};

    theme_selection_t s = {.source = THEME_CARD};
    int end = 0;
    if (sscanf(value, "{\"src\":\"card\",\"id\":\"%64[a-z0-9.-]\",\"file\":\"%64[A-Za-z0-9._-]\",\"sha256\":\"%64[0-9a-f]\"}%n",
               s.id, s.file, s.digest, &end) == 3 && end && !value[end] &&
        strlen(s.digest) == 64 && disktheme_filename_valid(s.file))
        return s;
    char record[80];
    for (int i = 0; i < THEME_PRESET_COUNT; ++i) {
        snprintf(record, sizeof record, "{\"src\":\"builtin\",\"id\":\"%s\"}", ids[i]);
        if (!strcmp(value, record)) return theme_selection_builtin(i);
    }
    return theme_selection_builtin(0);
}

bool theme_selection_matches(const theme_selection_t *a, const theme_selection_t *b)
{
    return a->source == b->source && !strcmp(a->id, b->id) && !strcmp(a->file, b->file);
}

bool theme_selection_is_running(const theme_selection_t *s)
{
    if (fallback) return s->source == THEME_BUILTIN && s->preset == 0;
    if (s->source == THEME_BUILTIN && running.source == THEME_BUILTIN)
        return s->preset == theme_preset();
    return theme_selection_matches(s, &running) &&
           (s->source != THEME_CARD || !strcmp(s->digest, running.digest));
}

typedef struct {
    int themes;
#ifndef DISKOS_HOST
    bool leased;
    sd_close_mount_t mount;
#endif
} card_t;

#define THEMES_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
static card_t card_open(void)
{
    card_t card = {.themes = -1};
    int root = -1;
#ifdef DISKOS_HOST
    const char *fixture = getenv("DISKOS_HOST_ROOT");
    if (fixture) root = open("/tmp/sdcard", THEMES_FLAGS);
    else errno = ENOENT;
#else
    if (!(card.leased = sd_io_begin())) { errno = ENOENT; return card; }
    if (!sd_close_capture(&card.mount, &root)) errno = EIO;
    else if (root < 0) errno = ENOENT;
#endif
    if (root >= 0) {
        card.themes = sd_theme_open_dir(root, false);
        int why = errno;
        struct stat a, b;
        if (card.themes >= 0 && (fstat(root, &a) || fstat(card.themes, &b) || a.st_dev != b.st_dev)) {
            close(card.themes);
            card.themes = -1;
            why = EIO;
        }
        close(root);
        errno = why;
    }
    return card;
}

static bool card_still_present(const card_t *card)
{
    if (card->themes < 0) return false;
#ifdef DISKOS_HOST
    card_t now = card_open();
    struct stat old, current;
    bool same = now.themes >= 0 && !fstat(card->themes, &old) && !fstat(now.themes, &current) &&
                old.st_dev == current.st_dev && old.st_ino == current.st_ino;
    if (now.themes >= 0) close(now.themes);
    return same;
#else
    sd_close_mount_t now;
    return sd_close_snapshot(&now) && sd_close_same_mount(&card->mount, &now);
#endif
}

static void card_close(card_t *card)
{
    if (card->themes >= 0) close(card->themes);
#ifndef DISKOS_HOST
    if (card->leased) sd_io_end();
#endif
}

static void file_error(disktheme_finding_t *error, const char *file, const char *message)
{
    *error = (disktheme_finding_t){.code = DT_E_FILE};
    snprintf(error->path, sizeof error->path, "Themes/%s", file);
    snprintf(error->message, sizeof error->message, "%s", message);
}

static void *read_file(int directory, const char *file, size_t *size,
                       disktheme_finding_t *error, bool *missing)
{
    enum { LIMIT = 2 * 1024 * 1024 };
    *missing = false;
    int fd = openat(directory, file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        *missing = errno == ENOENT;
        file_error(error, file, *missing ? "file not found" : "could not open file");
        return NULL;
    }
    struct stat st;
    void *bytes = NULL;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0) {
        file_error(error, file, "expected a regular file");
    } else if (st.st_size > LIMIT) {
        file_error(error, file, "file exceeds 2097152 bytes");
    } else if (!(bytes = disktheme_budget_alloc(theme_engine_budget(), st.st_size ? (size_t)st.st_size : 1))) {
        *error = (disktheme_finding_t){.code = DT_E_RESOURCE, .path = "$", .message = "theme allocation budget exceeded"};
    } else {
        *size = (size_t)st.st_size;
        size_t read_bytes = 0;
        while (read_bytes < *size) {
            ssize_t n = read(fd, (char *)bytes + read_bytes, *size - read_bytes);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            read_bytes += (size_t)n;
        }
        char extra;
        ssize_t last = -1;
        if (read_bytes == *size) {
            do last = read(fd, &extra, 1);
            while (last < 0 && errno == EINTR);
        }
        bool complete = last == 0;
        if (!complete) {
            disktheme_budget_free(bytes);
            bytes = NULL;
            file_error(error, file, "could not read the complete file");
        }
    }
    close(fd);
    return bytes;
}

static bool digest_file(const void *bytes, size_t length, char digest[65])
{
    unsigned char binary_digest[32];
    if (mbedtls_sha256(bytes, length, binary_digest, 0)) return false;
    for (unsigned i = 0; i < sizeof binary_digest; ++i)
        snprintf(digest + 2 * i, 3, "%02x", binary_digest[i]);
    return true;
}

/* A cold start draws before the card may be read. The chosen theme's bytes are
 * kept here, and only bytes with the chosen digest are ever used. */
#define THEME_COPY_DIR "/usr/data"
#define THEME_COPY "diskos-theme-card"

static void keep_copy(const void *bytes, size_t length, const char *digest)
{
    int dir = open(THEME_COPY_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return;
    disktheme_finding_t error;
    bool missing;
    size_t old_length;
    char old[65] = "";
    void *before = read_file(dir, THEME_COPY, &old_length, &error, &missing);
    if (before) digest_file(before, old_length, old);
    disktheme_budget_free(before);
    struct statvfs room;
    if (strcmp(old, digest) && !fstatvfs(dir, &room) &&
        (unsigned long long)room.f_bavail * room.f_frsize >= length + 4ull * 1024 * 1024) {
        int fd = openat(dir, THEME_COPY ".tmp",
                        O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
        if (fd >= 0) {
            bool written = eh_write_all(fd, bytes, length) == 0 && fsync(fd) == 0;
            if (close(fd) == 0 && written && renameat(dir, THEME_COPY ".tmp", dir, THEME_COPY) == 0)
                (void)fsync(dir);
            else
                (void)unlinkat(dir, THEME_COPY ".tmp", 0);
        }
    }
    close(dir);
}

typedef struct { void *bytes; size_t length; } held_t;

static theme_engine_t *load_card(const card_t *card, theme_selection_t *s,
                                disktheme_finding_t *error, bool *missing, held_t *held)
{
    size_t length;
    void *bytes = read_file(card->themes, s->file, &length, error, missing);
    if (!bytes) return NULL;
    theme_engine_t *model = NULL;
    if (!digest_file(bytes, length, s->digest))
        file_error(error, s->file, "could not check file digest");
    else
        model = theme_engine_read(bytes, length, false, theme_fixed_palette(), error);
    if (model && held && !strcmp(s->id, model->id)) *held = (held_t){bytes, length};
    else disktheme_budget_free(bytes);
    if (!model) return NULL;
    if (s->id[0] && strcmp(s->id, model->id)) {
        *error = (disktheme_finding_t){.code = DT_E_ID, .path = "id",
                                      .message = "file now has a different theme ID"};
        theme_engine_discard(model);
        return NULL;
    }
    strcpy(s->id, model->id);
    return model;
}

static theme_engine_t *load_copy(const theme_selection_t *chosen)
{
    card_t copy = {.themes = open(THEME_COPY_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    if (copy.themes < 0) return NULL;
    theme_selection_t s = *chosen;
    strcpy(s.file, THEME_COPY);
    disktheme_finding_t error;
    bool missing;
    theme_engine_t *model = load_card(&copy, &s, &error, &missing, NULL);
    close(copy.themes);
    if (model && strcmp(s.digest, chosen->digest)) {
        theme_engine_discard(model);
        model = NULL;
    }
    return model;
}

bool theme_selection_available(const theme_selection_t *s)
{
    if (s->source != THEME_CARD) return true;
    card_t card = card_open();
    struct stat st;
    bool ok = card.themes >= 0 && !fstatat(card.themes, s->file, &st, AT_SYMLINK_NOFOLLOW) &&
              S_ISREG(st.st_mode) && card_still_present(&card);
    card_close(&card);
    return ok;
}

/* Same bytes as the validated preview are sufficient. Avoid decoding a second
 * copy of the candidate's images while its preview and the live theme exist. */
bool theme_selection_same_bytes(const theme_selection_t *s, bool *missing)
{
    *missing = false;
    if (s->source != THEME_CARD) return true;
    card_t card = card_open();
    disktheme_finding_t error;
    size_t length;
    void *bytes = NULL;
    if (card.themes < 0) *missing = errno == ENOENT;
    else bytes = read_file(card.themes, s->file, &length, &error, missing);
    char digest[65];
    bool same = bytes && digest_file(bytes, length, digest) && !strcmp(digest, s->digest);
    if (card.themes >= 0 && !card_still_present(&card)) {
        *missing = true;
        same = false;
    }
    disktheme_budget_free(bytes);
    card_close(&card);
    return same;
}

static theme_engine_t *load(theme_selection_t *s, disktheme_finding_t *error, bool *missing,
                            held_t *held, bool *closed)
{
    *missing = *closed = false;
    if (s->source == THEME_LEGACY) return theme_legacy_engine(error);
    if (s->source == THEME_BUILTIN) {
        size_t length;
        const void *bytes = theme_engine_builtin(s->preset, &length);
        return theme_engine_read(bytes, length, true, theme_fixed_palette(), error);
    }
    if (!disktheme_filename_valid(s->file)) {
        file_error(error, s->file, "invalid file name");
        return NULL;
    }
    card_t card = card_open();
    theme_engine_t *model = NULL;
    if (card.themes < 0) {
        *missing = errno == ENOENT;
        *closed = true;
        file_error(error, s->file, *missing ? "file not found" : "could not read Themes");
    } else {
        model = load_card(&card, s, error, missing, held);
        if (!card_still_present(&card)) {
            theme_engine_discard(model);
            model = NULL;
            *missing = true;
            file_error(error, s->file, "SD card not found");
        }
    }
    card_close(&card);
    return model;
}

theme_engine_t *theme_selection_load(theme_selection_t *s, disktheme_finding_t *error, bool *missing)
{
    bool closed;
    return load(s, error, missing, NULL, &closed);
}

bool theme_selection_waiting(void)
{
    if (!waiting) return false;
    theme_selection_t s = theme_selection_get();
    return s.source == THEME_CARD && theme_selection_available(&s);
}

static saved_pair_t read_pair(const char *selection_key, const char *preset_key)
{
    saved_pair_t pair = {0};
    const char *s = cfg_get_str(selection_key, NULL);
    const char *p = cfg_get_str(preset_key, NULL);

    if (s) {
        pair.has_selection = true;
        strcpy(pair.selection, s);
    }
    if (p) {
        pair.has_preset = true;
        strcpy(pair.preset, p);
    }
    return pair;
}

static saved_pair_t encode_pair(const theme_selection_t *s)
{
    saved_pair_t pair = {.has_selection = true, .has_preset = true};

    if (s->source == THEME_CARD) {
        snprintf(pair.selection, sizeof pair.selection,
                 "{\"src\":\"card\",\"id\":\"%s\",\"file\":\"%s\",\"sha256\":\"%s\"}",
                 s->id, s->file, s->digest);
    } else if (s->source == THEME_LEGACY) {
        strcpy(pair.selection, "{\"src\":\"legacy\"}");
    } else {
        snprintf(pair.selection, sizeof pair.selection,
                 "{\"src\":\"builtin\",\"id\":\"%s\"}", s->id);
    }
    snprintf(pair.preset, sizeof pair.preset, "%d", s->preset);
    return pair;
}

static theme_journal_t read_journal(void)
{
    theme_journal_t j = {
        .choice = read_pair("theme_sel", "theme_preset"),
        .before = read_pair("theme_before", "theme_before_p")
    };
    snprintf(j.phase, sizeof j.phase, "%s", cfg_get_str("theme_trial", ""));
    return j;
}

static void set_optional(const char *key, bool present, const char *value)
{
    if (present) cfg_set_str_deferred(key, value);
    else cfg_unset_deferred(key);
}

static void stage_journal(const theme_journal_t *j)
{
    /* Release unused slots before adding keys to a nearly full store. */
    if (!j->choice.has_selection) cfg_unset_deferred("theme_sel");
    if (!j->choice.has_preset) cfg_unset_deferred("theme_preset");
    if (!j->before.has_selection) cfg_unset_deferred("theme_before");
    if (!j->before.has_preset) cfg_unset_deferred("theme_before_p");
    if (!j->phase[0]) cfg_unset_deferred("theme_trial");

    set_optional("theme_sel", j->choice.has_selection, j->choice.selection);
    set_optional("theme_preset", j->choice.has_preset, j->choice.preset);
    set_optional("theme_before", j->before.has_selection, j->before.selection);
    set_optional("theme_before_p", j->before.has_preset, j->before.preset);
    set_optional("theme_trial", j->phase[0] != 0, j->phase);
}

static int write_journal(const theme_journal_t *j)
{
    cfg_begin();
    stage_journal(j);
    return cfg_commit();
}

static bool restore_journal(const theme_journal_t *j)
{
    /* Keep the intended restoration dirty in memory if the media write fails. */
    stage_journal(j);
    return cfg_flush() == 0;
}

static int save(const theme_selection_t *s)
{
    theme_journal_t j = read_journal();
    j.choice = encode_pair(s);
    return write_journal(&j);
}

static bool recover_before(theme_journal_t *j)
{
    theme_journal_t previous = {.choice = j->before};
    bool durable = restore_journal(&previous);
    *j = previous;
    return durable;
}

static bool read_only;
void theme_selection_read_only(void) { read_only = true; }
static bool read_saved(theme_selection_t *selection, int *preset)
{
    disktheme_finding_t error;
    bool missing;
    *preset = selection->preset;
    theme_engine_t *engine = theme_selection_load(selection, &error, &missing);
    if (engine) theme_engine_install(engine);
    return engine != NULL;
}

bool theme_selection_startup(theme_selection_t *selection, int *preset)
{
    if (read_only) return read_saved(selection, preset);
    theme_journal_t j = read_journal();
    const char *previous = getenv("DISKOS_THEME_CLEAN_EXEC");
    if (previous) {
        char owner[32];
        snprintf(owner, sizeof owner, "%ld", (long)getpid());
        if (!strcmp(previous, owner) && getenv("DISKOS_THEME_RELOAD")) {
            int dir = open(THEME_CRASH_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (dir >= 0) {
                if (!unlinkat(dir, "diskos-theme-crash", 0)) (void)fsync(dir);
                close(dir);
            }
        }
        unsetenv("DISKOS_THEME_CLEAN_EXEC");
    }
    bool armed = !strcmp(j.phase, "armed");
    bool trial = armed && getenv("DISKOS_THEME_RELOAD") != NULL;
    bool interrupted = !strcmp(j.phase, "painting") || (armed && !trial);
    bool recovering = false;
    painting = false;
    next_crash.count = 0;
    if (!strcmp(j.phase, "loading")) {
        painting = true;
        goto halo;
    }

    for (;;) {
        if (interrupted) {
            if (!recover_before(&j)) goto halo;
            *selection = theme_selection_get();
            interrupted = false;
            recovering = true;
            trial = false;
        }

        running = *selection;
        fallback = false;
        *preset = selection->preset;

        if (trial || selection->source != THEME_BUILTIN) {
            strcpy(j.phase, trial ? "painting" : "loading");
            if (write_journal(&j) != 0) {
                if (trial) {
                    interrupted = true;
                    continue;
                }
                goto halo;
            }
            painting = true;
        } else {
            if (!recovering && !cfg_get_str("theme_sel", NULL)) save(selection);
            size_t length;
            const void *bytes = theme_engine_builtin(running.preset, &length);
            if (bytes && digest_file(bytes, length, running.digest) && !prepare_crash_record(&running))
                goto halo;
            return false;
        }

        bool missing, closed;
        disktheme_finding_t error;
        held_t held = {0};
        theme_engine_t *engine = load(&running, &error, &missing, &held, &closed);
        if (closed && !trial) {
            engine = load_copy(&running);
            waiting = !engine && !getenv("DISKOS_THEME_RELOAD");      /* one more try, never a loop */
        }
        bool wrong_bytes = engine && selection->source == THEME_CARD &&
                           (trial || recovering) &&
                           strcmp(running.digest, selection->digest) != 0;
        if (held.bytes && engine && !wrong_bytes) keep_copy(held.bytes, held.length, running.digest);
        disktheme_budget_free(held.bytes);
        if (wrong_bytes) {
            theme_engine_discard(engine);
            engine = NULL;
        }

        if (!engine && trial) {
            painting = false;
            interrupted = true;
            continue;
        }
        if (!engine) {
            if (!recovering && !cfg_get_str("theme_sel", NULL)) save(selection);
            if (!wrong_bytes)
                fprintf(stderr, "theme: %s: %s: %s; using Halo\n",
                        disktheme_code_name(error.code), error.path, error.message);
            goto halo;
        }

        if (running.source == THEME_BUILTIN) {
            size_t length;
            const void *bytes = theme_engine_builtin(running.preset, &length);
            if (bytes) digest_file(bytes, length, running.digest);
        } else if (running.source == THEME_LEGACY) {
            /* Hash the installed legacy palette and accent policy. */
            uint32_t palette[2 * THEME_CLR_COUNT + 1];
            memcpy(palette, engine->palette, sizeof engine->palette);
            palette[2 * THEME_CLR_COUNT] = engine->fixed_accent;
            digest_file(palette, sizeof palette, running.digest);
        }
        if (running.digest[0] && !prepare_crash_record(&running)) {
            theme_engine_discard(engine);
            if (trial) {
                interrupted = true;
                painting = false;
                continue;
            }
            goto halo;
        }

        if (!recovering && (!cfg_get_str("theme_sel", NULL) ||
                            (running.source == THEME_CARD &&
                             strcmp(running.digest, selection->digest) != 0))) {
            if (save(&running) != 0) {
                theme_engine_discard(engine);
                goto halo;
            }
        }
        theme_engine_install(engine);
        return true;
    }

halo:
    fallback = true;
    *preset = 0;
    return false;
}

void theme_selection_first_frame(void)
{
    if (!painting) return;
    theme_journal_t j = read_journal();
    if (!strcmp(j.phase, "armed")) return;
    j.phase[0] = 0;
    j.before = (saved_pair_t){0};
    if (write_journal(&j) == 0) painting = false;
}

static int compare_entries(const void *left, const void *right)
{
    const theme_picker_entry_t *a = left, *b = right;
    int names = strcasecmp(a->name, b->name);
    return names ? names : strcmp(a->selection.file, b->selection.file);
}

static void read_entry(const card_t *card, theme_picker_entry_t *row, const char *file,
                       const theme_selection_t *selected)
{
    *row = (theme_picker_entry_t){.selection.source = THEME_CARD};
    strcpy(row->selection.file, file);
    strcpy(row->name, file);
    theme_engine_t *model = load_card(card, &row->selection, &row->error, &row->missing, NULL);
    if (model) {
        strcpy(row->name, model->name);
        strcpy(row->author, model->author);
        const uint32_t *palette = model->palette[theme_variant()];
        row->swatch[0] = palette[THEME_CLR_CANVAS];
        row->swatch[1] = palette[THEME_CLR_SURFACE_RAISED];
        row->swatch[2] = palette[THEME_CLR_ACCENT_PRIMARY];
        if (selected && strcmp(selected->id, model->id))
            row->error = (disktheme_finding_t){.code = DT_E_ID, .path = "id",
                                              .message = "file now has a different theme ID"};
        theme_engine_discard(model);
    } else if (row->error.display_name[0]) strcpy(row->name, row->error.display_name);
    if (selected) row->selection = *selected;
}

unsigned theme_selection_scan(theme_picker_entry_t rows[THEME_CARD_MAX + 1], bool *more)
{
    *more = false;
    theme_selection_t saved = theme_selection_get();
    card_t card = card_open();
    unsigned count = 0;
    bool seen = false;
    int fd = card.themes < 0 ? -1 : openat(card.themes, ".", THEMES_FLAGS);
    DIR *dir = fd < 0 ? NULL : fdopendir(fd);
    if (fd >= 0 && !dir) close(fd);
    struct dirent *entry;
    while (dir && (entry = readdir(dir))) {
        const char *file = entry->d_name;
        struct stat st;
        if (!disktheme_filename_valid(file) ||
            fstatat(card.themes, file, &st, AT_SYMLINK_NOFOLLOW) || !S_ISREG(st.st_mode)) continue;
        if (count == THEME_CARD_MAX) { *more = true; break; }
        bool selected = saved.source == THEME_CARD && !strcmp(saved.file, file);
        read_entry(&card, &rows[count++], file, selected ? &saved : NULL);
        seen |= selected;
    }
    if (dir) closedir(dir);

    if (card.themes >= 0 && !seen && saved.source == THEME_CARD) {
        struct stat st;
        if (fstatat(card.themes, saved.file, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISREG(st.st_mode)) {
            unsigned slot = count < THEME_CARD_MAX ? count++ : count - 1;
            read_entry(&card, &rows[slot], saved.file, &saved);
            seen = true;
        }
    }
    if (!card_still_present(&card)) { count = 0; seen = false; *more = false; }
    card_close(&card);
    qsort(rows, count, sizeof *rows, compare_entries);
    if (!seen && saved.source == THEME_CARD) {
        memmove(rows + 1, rows, count * sizeof *rows);
        rows[0] = (theme_picker_entry_t){.selection = saved, .missing = true};
        strcpy(rows[0].name, saved.file);
        ++count;
    }
    return count;
}

void theme_selection_rollback(void)
{
    if (!pending) return;
    pending = false;
    if (!restore_journal(&original))
        ui_toast("Could not restore saved theme");
}

bool theme_selection_apply(const theme_selection_t *selection, const char *destination)
{
    if (selection->source == THEME_CARD) {
        bool missing;
        if (!theme_selection_same_bytes(selection, &missing)) {
            ui_toast(missing ? "Theme not found" : "The theme file changed - preview it again");
            return false;
        }
    } else {
        theme_selection_t checked = *selection;
        disktheme_finding_t error;
        bool missing;
        theme_engine_t *engine = theme_selection_load(&checked, &error, &missing);
        if (!engine) { ui_toast("Can't use this theme"); return false; }
        theme_engine_discard(engine);
    }

    theme_journal_t previous = read_journal();
    theme_journal_t next = previous;
    next.choice = encode_pair(selection);
    if (!pending) next.before = previous.choice;
    strcpy(next.phase, "armed");

    int result = write_journal(&next);
    if (result != 0) {
        if (result == -2 && !restore_journal(&previous))
            ui_toast("Could not restore saved theme");
        else
            ui_toast("Could not save");
        return false;
    }

    result = ui_theme_reload(destination);
    if (result != 0) {
        if (!restore_journal(&previous))
            ui_toast("Could not restore saved theme");
        return false;
    }
    if (ui_theme_reload_pending()) {
        if (!pending) original = previous;
        pending = true;
    }
    return true;
}

void theme_selection_cycle(void)
{
    theme_selection_t current = theme_selection_get();
    theme_selection_t next = theme_selection_builtin(current.source == THEME_BUILTIN
        ? (current.preset + 1) % THEME_PRESET_COUNT : 0);
    theme_selection_apply(&next, "quick");
}
