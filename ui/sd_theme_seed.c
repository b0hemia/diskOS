/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "sd_theme_seed.h"
#include "sdio.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
#define THEMES_DIR "Themes"
#define STARTER_FILE "Starter.disktheme"

extern const unsigned char disktheme_starter[], disktheme_starter_end[];

static int sync_directory(int fd){
    if(fsync(fd) == 0 || errno == EINVAL || errno == ENOSYS || errno == EOPNOTSUPP) return 0;
    return errno;
}

int sd_theme_open_dir(int root, bool create){
    int themes = openat(root, THEMES_DIR, DIR_FLAGS);
    if(themes >= 0 || errno != ENOENT) return themes;

    /* FAT and exFAT normally resolve the first lookup case-insensitively.
     * Also reuse an existing spelling on case-sensitive filesystems. */
    int fd = openat(root, ".", DIR_FLAGS);
    if(fd < 0) return -1;
    DIR *entries = fdopendir(fd);
    if(!entries){
        int err = errno;
        close(fd);
        errno = err;
        return -1;
    }
    errno = 0;
    struct dirent *entry;
    while((entry = readdir(entries))){
        if(strcasecmp(entry->d_name, THEMES_DIR) == 0){
            themes = openat(root, entry->d_name, DIR_FLAGS);
            int err = errno;
            closedir(entries);
            errno = err;
            return themes;
        }
    }
    int err = errno;
    closedir(entries);
    if(err){
        errno = err;
        return -1;
    }
    if(!create){ errno = ENOENT; return -1; }
    if(mkdirat(root, THEMES_DIR, 0755) == 0){
        err = sync_directory(root);
        if(err){
            errno = err;
            return -1;
        }
    } else if(errno != EEXIST) return -1;
    return openat(root, THEMES_DIR, DIR_FLAGS);
}

static int write_starter(int themes){
    int fd = openat(themes, STARTER_FILE,
                    O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                    0644);
    if(fd < 0) return errno == EEXIST ? 0 : errno;

    size_t size = (uintptr_t)disktheme_starter_end -
                  (uintptr_t)disktheme_starter;
    size_t offset = 0;
    int err = 0;

    while(offset < size){
        ssize_t n = write(fd, disktheme_starter + offset, size - offset);
        if(n < 0 && errno == EINTR) continue;
        if(n <= 0){
            err = n < 0 ? errno : EIO;
            break;
        }
        offset += (size_t)n;
    }

    if(!err && fsync(fd) != 0) err = errno;
    if(close(fd) != 0 && !err) err = errno;
    if(!err && syncfs(themes) != 0) err = errno;
    return err;
}

static int seed_card(int root){
    struct statvfs space;
    if(fstatvfs(root, &space) != 0) return errno;
    if(space.f_flag & ST_RDONLY) return EROFS;
    if(!space.f_bavail) return ENOSPC;

    int themes = sd_theme_open_dir(root, true);
    if(themes < 0) return errno;
    struct stat card_stat, themes_stat;
    int err;
    if(fstat(root, &card_stat) != 0 || fstat(themes, &themes_stat) != 0) err = errno;
    else if(card_stat.st_dev != themes_stat.st_dev) err = EXDEV;
    else err = write_starter(themes);
    close(themes);
    return err;
}

static int seed_mount(const sd_close_mount_t *expected, int *closed){
    if(!expected->id) return ENODEV;
    if(expected->ro) return EROFS;
    if(!sd_io_begin_with_state(closed)) return EBUSY;

    sd_close_mount_t current;
    int pin = -1, err = EBUSY;
    if(sd_close_capture(&current, &pin) && sd_close_same_mount(expected, &current)){
        int root = openat(pin, ".", DIR_FLAGS);
        err = root < 0 ? errno : seed_card(root);
        if(root >= 0) close(root);
    }
    if(pin >= 0) close(pin);
    sd_io_end();
    return err;
}

static pthread_mutex_t seed_reload_mu = PTHREAD_MUTEX_INITIALIZER;

int sd_theme_seed_reload_begin(void){
    return pthread_mutex_trylock(&seed_reload_mu) == 0;
}

void sd_theme_seed_reload_end(void){
    pthread_mutex_unlock(&seed_reload_mu);
}

static void *seed_worker(void *arg){
    (void)arg;
    sd_close_mount_t previous = {0};
    int last_valid = -1;
    sd_io_wait_allowed();
    for(;;){
        /* Subscribe before inspecting the mount, so an insert during seeding wakes us. */
        int mounts = open("/proc/self/mounts", O_RDONLY | O_CLOEXEC);
        if(mounts < 0){
            fprintf(stderr, "SD themes: skipped (%s)\n", strerror(errno));
            return NULL;
        }
        sd_close_mount_t current = {0};
        int valid = sd_close_snapshot(&current);
        if(valid != last_valid || !sd_close_same_mount(&previous, &current) || previous.ro != current.ro){
            int err = EBUSY, closed = 0;
            if(valid){
                pthread_mutex_lock(&seed_reload_mu);
                err = seed_mount(&current, &closed);
                pthread_mutex_unlock(&seed_reload_mu);
            }
            if(closed){
                /* Re-snapshot after admission opens: the card may have changed while held. */
                close(mounts);
                sd_io_wait_allowed();
                continue;
            }
            if(err) fprintf(stderr, "SD themes: skipped (%s)\n", strerror(err));
            previous = current;
            last_valid = valid;
        }
        struct pollfd event = { .fd = mounts, .events = POLLPRI };
        int ready;
        do { ready = poll(&event, 1, -1); } while(ready < 0 && errno == EINTR);
        close(mounts);
        if(ready < 0) return NULL;
    }
}

void sd_theme_seed_start(void){
    pthread_t worker;
    int err = pthread_create(&worker, NULL, seed_worker, NULL);
    if(!err) pthread_detach(worker);
    else fprintf(stderr, "SD themes: skipped (%s)\n", strerror(err));
}
