/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "sdio.h"
#include "ui_wake.h"
#include <pthread.h>
#include <assert.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <dirent.h>
#include <limits.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#ifndef SD_IO_OWNER_MARKER
#define SD_IO_OWNER_MARKER "/tmp/.diskos_sd_io_sender"
#endif
static int g_owner, g_orphan;
static int owner_present(void){
    return access(SD_IO_OWNER_MARKER, F_OK) == 0 || errno != ENOENT;
}
#ifndef SD_IO_FAULT_MARKER
#define SD_IO_FAULT_MARKER "/tmp/.diskos_sd_io_fault"
#endif
static int g_fault;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_admission = PTHREAD_COND_INITIALIZER;
static unsigned g_users;
static uint64_t g_generation;
static uint64_t g_media_generation;
static unsigned long g_mount_id;
static int g_allowed;
static int (*g_media_local)(void);
static void check_media_locked(void);

void sd_io_init(int (*media_local)(void)){
    pthread_mutex_lock(&g_mu);
    assert(g_users == 0);
    g_media_local = media_local;
    g_allowed = 0; g_generation++;
    g_orphan = g_orphan || (!g_owner && owner_present());
    g_fault = g_fault || access(SD_IO_FAULT_MARKER, F_OK) == 0 || g_orphan;
    pthread_mutex_unlock(&g_mu);
}
int sd_io_begin(void){
    return sd_io_begin_with_state(NULL);
}
int sd_io_begin_with_state(int *closed){
    pthread_mutex_lock(&g_mu);
    int ok = !g_fault && g_allowed && g_media_local && g_media_local();
    if(ok) g_users++;
    if(closed) *closed = !g_allowed;
    pthread_mutex_unlock(&g_mu);
    return ok;
}
void sd_io_wait_allowed(void){
    pthread_mutex_lock(&g_mu);
    while(!g_allowed) pthread_cond_wait(&g_admission, &g_mu);
    pthread_mutex_unlock(&g_mu);
}
void sd_io_end(void){
    pthread_mutex_lock(&g_mu);
    assert(g_users > 0);
    g_users--;
    pthread_mutex_unlock(&g_mu);
}
void sd_io_hold(void){
    pthread_mutex_lock(&g_mu);
    g_allowed = 0; g_generation++;
    g_orphan = g_orphan || (!g_owner && owner_present());
    g_fault = g_fault || access(SD_IO_FAULT_MARKER, F_OK) == 0 || g_orphan;
    pthread_mutex_unlock(&g_mu);
}
unsigned sd_io_active(void){
    pthread_mutex_lock(&g_mu);
    unsigned n = g_users + (g_orphan ? 1u : 0u);
    /* The owner spans the gaps before the first and after the final lease. */
    if(g_owner && !n) n = 1;
    pthread_mutex_unlock(&g_mu);
    return n;
}
int sd_io_resume(void){
    pthread_mutex_lock(&g_mu);
    int ok = !g_fault && !g_owner && !g_orphan && g_users == 0 && g_media_local && g_media_local();
    if(ok && !g_allowed){
        g_generation++;
        /* Establish mount identity before admitting leases or cached proofs.
         * A later first check must compare against this admitted mount, not 0.
         * Repeated resume while admitted must never absorb a replacement. */
        check_media_locked();
        g_allowed = 1;
        pthread_cond_broadcast(&g_admission);
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}
void sd_io_fault(void){
    pthread_mutex_lock(&g_mu);
    g_fault = 1; g_allowed = 0; g_generation++;
    int fd = open(SD_IO_FAULT_MARKER, O_WRONLY|O_CREAT|O_CLOEXEC, 0600);
    if(fd >= 0) close(fd);
    pthread_mutex_unlock(&g_mu);
}
int sd_io_healthy(void){
    pthread_mutex_lock(&g_mu);
    int ok = !g_fault;
    pthread_mutex_unlock(&g_mu);
    return ok;
}
int sd_io_allowed(void){
    pthread_mutex_lock(&g_mu);
    int ok = g_allowed;
    pthread_mutex_unlock(&g_mu);
    return ok;
}

int sd_io_owner_begin(void){
    pthread_mutex_lock(&g_mu);
    int ok = !g_fault && !g_owner && g_allowed && g_media_local && g_media_local();
    if(ok){
        int fd = open(SD_IO_OWNER_MARKER, O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW, 0600);
        if(fd < 0){ g_fault = 1; g_allowed = 0; g_generation++; ok = 0; }
        else { close(fd); g_owner = 1; }
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}
void sd_io_owner_end(void){
    pthread_mutex_lock(&g_mu);
    assert(g_owner);
    /* A fault never becomes a claim that ownership is known again. */
    if(!g_fault && unlink(SD_IO_OWNER_MARKER)){ g_fault = 1; g_allowed = 0; g_generation++; }
    if(g_fault) g_orphan = 1;
    g_owner = 0;
    pthread_mutex_unlock(&g_mu);
}

uint64_t sd_io_generation(void){
    pthread_mutex_lock(&g_mu);
    uint64_t n = g_generation;
    pthread_mutex_unlock(&g_mu);
    return n;
}
int sd_io_try_generation(uint64_t *generation){
    if(pthread_mutex_trylock(&g_mu) != 0) return 0;
    int ok = g_allowed && !g_fault;
    if(ok) *generation = g_generation;
    pthread_mutex_unlock(&g_mu);
    return ok;
}
void sd_io_invalidate(void){
    pthread_mutex_lock(&g_mu); g_generation++; pthread_mutex_unlock(&g_mu);
    ui_notify(UI_WAKE_FILES);
}
uint64_t sd_io_media_generation(void){
    pthread_mutex_lock(&g_mu);
    uint64_t n = g_media_generation;
    pthread_mutex_unlock(&g_mu);
    return n;
}
#ifndef SD_IO_MOUNTINFO
#define SD_IO_MOUNTINFO "/proc/self/mountinfo"
#endif
static void check_media_locked(void){
    /* Mount ID distinguishes successive mounts even at the same device/path.
     * Missing/unreadable mountinfo revokes cached identity, never admission. */
    FILE *f = fopen(SD_IO_MOUNTINFO, "r");
    unsigned long id = 0, candidate; char line[4096], path[1024];
    if(f){
        while(fgets(line, sizeof line, f))
            if(sscanf(line, "%lu %*u %*s %*s %1023s", &candidate, path) == 2 &&
               !strcmp(path, "/tmp/sdcard")){ id = candidate; break; }
        fclose(f);
    }
    if(id != g_mount_id || !f){
        g_mount_id = id; g_generation++; g_media_generation++;
    }
}
void sd_io_check_media(void){
    /* Serialize observation and publication with admission and other probes. */
    pthread_mutex_lock(&g_mu);
    uint64_t before = g_media_generation;
    check_media_locked();
    int changed = before != g_media_generation;
    pthread_mutex_unlock(&g_mu);
    if(changed) ui_notify(UI_WAKE_FILES);
}

#ifndef SD_CLOSE_MARKER
#define SD_CLOSE_MARKER "/tmp/.diskos_sd_close"
#endif
#ifndef SD_CLOSE_BLOCK
#define SD_CLOSE_BLOCK "/sys/class/block"
#endif
#define SD_CLOSE_PATH "/tmp/sdcard"

int sd_close_hold_present(void){
    struct stat st;
    return lstat(SD_CLOSE_MARKER, &st) == 0 || errno != ENOENT;
}
int sd_close_hold_take(void){
    int fd = open(SD_CLOSE_MARKER, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if(fd < 0) return 0;
    close(fd);
    return 1;
}
int sd_close_hold_drop(void){ return unlink(SD_CLOSE_MARKER) == 0; }

static int block_number(const char *path, unsigned *maj, unsigned *min){
    FILE *f = fopen(path, "r");
    if(!f) return errno == ENOENT ? 0 : -1;
    char tail;
    int ok = fscanf(f, "%u:%u%c", maj, min, &tail) == 3 && tail == '\n' && fgetc(f) == EOF && !ferror(f);
    fclose(f);
    return ok && *maj ? 1 : -1;
}
static int mount_access(const char *options){
    if(!strncmp(options, "ro", 2) && (!options[2] || options[2] == ',')) return 1;
    if(!strncmp(options, "rw", 2) && (!options[2] || options[2] == ',')) return 0;
    return -1;
}
static int sd_close_mountinfo(FILE *f, sd_close_mount_t *m){
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    int ok = 1, rows = 0, root = 0;
    while((n = getline(&line, &cap, f)) > 0){
        unsigned id, parent, maj, min;
        int end = 0;
        char path[4096], options[256], type[64], source[4096];
        if(line[n-1] != '\n' || strlen(line) != (size_t)n ||
           sscanf(line, "%u %u %u:%u %*s %4095s %255s%n", &id, &parent, &maj, &min, path, options, &end) != 6){
            ok = 0; break;
        }
        line[n-1] = 0;
        char *separator = strstr(line + end, " - ");
        int super = 0;
        if(!id || !separator || sscanf(separator + 3, "%63s %4095s %n", type, source, &super) != 2 ||
           !super || mount_access(options) < 0 || mount_access(separator + 3 + super) < 0){
            ok = 0; break;
        }
        rows++;
        root |= !strcmp(path, "/");
        int target = !strcmp(path, SD_CLOSE_PATH);
        int disk = m->disk_major && maj == m->disk_major && min == m->disk_minor;
        int part = m->part_major && maj == m->part_major && min == m->part_minor;
        int named = !strcmp(source, "/dev/mmcblk0") || !strncmp(source, "/dev/mmcblk0p", 13);
        if(target){
            int access = mount_access(options), sb = mount_access(separator + 3 + super);
            if(m->id || !(disk || part) || access != sb){ ok = 0; break; }
            m->id = id; m->major = maj; m->minor = min; m->ro = access;
        } else if(disk || part || named){ ok = 0; break; }
    }
    free(line);
    return ok && rows && root && feof(f) && !ferror(f);
}

int sd_close_snapshot(sd_close_mount_t *out){
    sd_close_mount_t m = {0};
    struct stat st;
    if(stat(SD_CLOSE_BLOCK, &st) || !S_ISDIR(st.st_mode)) return 0;
    if(stat(SD_CLOSE_BLOCK "/mmcblk0", &st) == 0){
        m.card_inode = st.st_ino;
        if(block_number(SD_CLOSE_BLOCK "/mmcblk0/dev", &m.disk_major, &m.disk_minor) != 1 ||
           block_number(SD_CLOSE_BLOCK "/mmcblk0p1/dev", &m.part_major, &m.part_minor) < 0) return 0;
    } else if(errno != ENOENT) return 0;
    FILE *f = fopen(SD_IO_MOUNTINFO, "r");
    if(!f) return 0;
    int ok = sd_close_mountinfo(f, &m);
    fclose(f);
    if(!ok) return 0;
    if(stat(SD_CLOSE_BLOCK "/mmcblk0", &st) == 0){
        if(!m.card_inode || m.card_inode != st.st_ino) return 0;
    } else if(errno != ENOENT || m.card_inode) return 0;
    *out = m;
    return 1;
}
int sd_close_same_card(const sd_close_mount_t *a, const sd_close_mount_t *b){
    return a->card_inode == b->card_inode && a->disk_major == b->disk_major && a->disk_minor == b->disk_minor &&
           a->part_major == b->part_major && a->part_minor == b->part_minor;
}
int sd_close_same_mount(const sd_close_mount_t *a, const sd_close_mount_t *b){
    return sd_close_same_card(a, b) && a->id == b->id && a->major == b->major && a->minor == b->minor;
}
static unsigned close_mount_id(int fd){
    char path[64], line[128];
    unsigned id = 0;
    snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fd);
    FILE *f = fopen(path, "re");
    if(!f) return 0;
    while(fgets(line, sizeof line, f))
        if(sscanf(line, "mnt_id: %u", &id) == 1) break;
    if(ferror(f)) id = 0;
    fclose(f);
    return id;
}
static int close_ref_matches(int fd, const sd_close_mount_t *m){
    if(!m->id) return fd < 0;
    struct stat st;
    return fd >= 0 && fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) &&
           major(st.st_dev) == m->major && minor(st.st_dev) == m->minor &&
           close_mount_id(fd) == m->id;
}
int sd_close_capture(sd_close_mount_t *out, int *mount_fd){
    /* Pin before reading mountinfo, so its ID cannot be reused between observations. */
    int fd = open(SD_CLOSE_PATH, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if(fd < 0 && errno != ENOENT) return 0;
    sd_close_mount_t m;
    if(!sd_close_snapshot(&m) || (m.id && !close_ref_matches(fd, &m))){
        if(fd >= 0) close(fd);
        return 0;
    }
    if(!m.id && fd >= 0){ close(fd); fd = -1; }
    *out = m;
    *mount_fd = fd;
    return 1;
}
int sd_close_verify(const sd_close_mount_t *original, int mount_fd, int result){
    sd_close_mount_t now;
    if(!close_ref_matches(mount_fd, original) || !sd_close_snapshot(&now) ||
       !sd_close_same_mount(original, &now)) return 0;
    if(result == SD_CLOSE_ABSENT) return !now.id && !now.card_inode;
    return (result == SD_CLOSE_RW || result == SD_CLOSE_RO) && now.id &&
           now.ro == (result == SD_CLOSE_RO);
}
int sd_close_work(const sd_close_ops_t *ops, const sd_close_mount_t *original, int mount_fd, int restore){
    int initial = original->id ? (original->ro ? SD_CLOSE_RO : SD_CLOSE_RW) : SD_CLOSE_ABSENT;
    if(!!original->id != (mount_fd >= 0) || (restore && initial != SD_CLOSE_RW) ||
       (initial == SD_CLOSE_ABSENT && original->card_inode) ||
       ops->usb_busy() || !ops->verify(original, mount_fd, restore ? SD_CLOSE_RO : initial))
        return SD_CLOSE_ERROR;

    int result = SD_CLOSE_RW;
    if(restore){
        if(ops->remount(mount_fd, 0)) return SD_CLOSE_ERROR;
    } else {
        if(!ops->flush(mount_fd, original)) return SD_CLOSE_ERROR;
        /* Our reference makes ordinary unmount busy. Remount through it. */
        if(initial == SD_CLOSE_RW &&
           (ops->usb_busy() || !ops->verify(original, mount_fd, initial) || ops->remount(mount_fd, 1)))
            return SD_CLOSE_ERROR;
        result = initial == SD_CLOSE_ABSENT ? SD_CLOSE_ABSENT : SD_CLOSE_RO;
    }
    return !ops->usb_busy() && ops->verify(original, mount_fd, result) ? result : SD_CLOSE_ERROR;
}
static int close_flush(int mount_fd, const sd_close_mount_t *original){
    if(mount_fd >= 0){
        int fd = openat(mount_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if(fd < 0) return 0;
        int ok = close_ref_matches(fd, original) && syncfs(fd) == 0;
        close(fd);
        if(!ok) return 0;
    }
    sync();
    return 1;
}
static int close_remount(int mount_fd, int ro){
    char path[64];
    snprintf(path, sizeof path, "/proc/self/fd/%d", mount_fd);
    return mount(NULL, path, NULL, MS_REMOUNT | (ro ? MS_RDONLY : 0), NULL);
}

enum { CLOSE_SNAPSHOT_FD = 3, CLOSE_MOUNT_FD = 4 };

int sd_close_worker_start(const sd_close_mount_t *original, int mount_fd, int restore){
    if(!!original->id != (mount_fd >= 0) || (restore && mount_fd < 0)) return -1;
    struct sigaction child;
    if(sigaction(SIGCHLD, NULL, &child) != 0 || child.sa_handler != SIG_DFL ||
       (child.sa_flags & SA_NOCLDWAIT)) return -1;
    int fd[2];
    if(pipe2(fd, O_CLOEXEC) != 0) return -1;
    /* One atomic write, with the reader still open. The exec starts with a clean libc. */
    ssize_t n = write(fd[1], original, sizeof *original);
    close(fd[1]);
    if(n != sizeof *original){ close(fd[0]); return -1; }
    pid_t parent = getpid();
    pid_t p = fork();
    if(p == 0){
        if(prctl(PR_SET_PDEATHSIG, SIGKILL, 0L, 0L, 0L) != 0 || getppid() != parent)
            _exit(127);
        char *args[] = { "diskos-sd-close", restore ? "--sd-restore" : "--sd-close", NULL };
        int pin = -1;
        if(mount_fd >= 0){
            /* The mount may already occupy the snapshot slot. */
            pin = fcntl(mount_fd, F_DUPFD_CLOEXEC, CLOSE_MOUNT_FD + 1);
            if(pin < 0) _exit(127);
        }
        if(dup2(fd[0], CLOSE_SNAPSHOT_FD) < 0 || fcntl(CLOSE_SNAPSHOT_FD, F_SETFD, 0) < 0 ||
           (pin >= 0 && dup2(pin, CLOSE_MOUNT_FD) < 0)) _exit(127);
        execv("/proc/self/exe", args);
        _exit(127);
    }
    close(fd[0]);
    return p;
}
int sd_close_worker_dispatch(int argc, char **argv, int *status, int (*usb_busy)(void)){
    if(argc != 2 || strcmp(argv[0], "diskos-sd-close") ||
       (strcmp(argv[1], "--sd-close") && strcmp(argv[1], "--sd-restore"))) return 0;
    *status = 127;
    sd_close_mount_t original;
    if(read(CLOSE_SNAPSHOT_FD, &original, sizeof original) != sizeof original || chdir("/") != 0) return 1;
    int mount_fd = original.id ? CLOSE_MOUNT_FD : -1;
    if(mount_fd >= 0 && fcntl(mount_fd, F_SETFD, FD_CLOEXEC) < 0) return 1;
    DIR *dir = opendir("/proc/self/fd");
    if(!dir) return 1;
    struct dirent *entry;
    int err;
    for(;;){
        errno = 0;
        entry = readdir(dir);
        if(!entry){ err = errno; break; }
        char *end;
        long fd = strtol(entry->d_name, &end, 10);
        if(!*end && fd >= 0 && fd <= INT_MAX && fd != dirfd(dir) && fd != mount_fd) close((int)fd);
    }
    closedir(dir);
    if(err) return 1;
    const sd_close_ops_t ops = { sd_close_verify, close_flush, close_remount, usb_busy };
    int r = sd_close_work(&ops, &original, mount_fd, !strcmp(argv[1], "--sd-restore"));
    if(mount_fd >= 0) close(mount_fd);
    if(r > 0) *status = r;
    return 1;
}
