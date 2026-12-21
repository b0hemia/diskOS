/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DISKOS_SDIO_H
#define DISKOS_SDIO_H
#include <stdint.h>

/* A lease covers the lifetime of every SD handle, including decoder children.
 * Closing admission and counting existing leases use the same mutex. */
void sd_io_init(int (*media_local)(void));
int sd_io_begin(void);
/* Report whether admission was closed at the lease attempt. */
int sd_io_begin_with_state(int *closed);
/* Worker-only wait. A wake still requires a fresh lease before touching SD. */
void sd_io_wait_allowed(void);
void sd_io_end(void);
void sd_io_hold(void);
unsigned sd_io_active(void);
int sd_io_resume(void);
int sd_io_allowed(void);
/* Generation shares the admission lock. Invalidate when cached sources change. */
uint64_t sd_io_generation(void);
/* UI snapshot only. Returns 0 on contention or closed admission, without probing media. */
int sd_io_try_generation(uint64_t *generation);
uint64_t sd_io_media_generation(void);
void sd_io_invalidate(void);
/* Observe mount identity on a worker or when validating an explicit Files tap.
 * Reads mountinfo without opening a card file. */
void sd_io_check_media(void);
/* An unaccounted decoder keeps ownership uncertain across UI restarts. */
void sd_io_fault(void);
/* Boot-scoped sender ownership, recorded before any child can open media.
 * A stale marker holds admission until reboot; only its live owner clears it. */
int sd_io_owner_begin(void);
void sd_io_owner_end(void);
int sd_io_healthy(void);

/* Snapshot of the physical card and its one local mount. */
typedef struct {
    uint64_t card_inode;
    unsigned disk_major, disk_minor, part_major, part_minor;
    unsigned id, major, minor;
    int ro;
} sd_close_mount_t;
typedef enum { SD_CLOSE_ERROR = -1, SD_CLOSE_ABSENT = 1, SD_CLOSE_RO, SD_CLOSE_RW } sd_close_result_t;
typedef struct {
    int (*verify)(const sd_close_mount_t *original, int mount_fd, int result);
    int (*flush)(int mount_fd, const sd_close_mount_t *original);
    int (*remount)(int mount_fd, int ro);
    int (*usb_busy)(void);
} sd_close_ops_t;
int sd_close_snapshot(sd_close_mount_t *out);
/* Capture owns a CLOEXEC mount fd on success, or returns -1 in mount_fd for no mount. */
int sd_close_capture(sd_close_mount_t *out, int *mount_fd);
int sd_close_same_card(const sd_close_mount_t *a, const sd_close_mount_t *b);
int sd_close_same_mount(const sd_close_mount_t *a, const sd_close_mount_t *b);
int sd_close_verify(const sd_close_mount_t *original, int mount_fd, int result);
int sd_close_work(const sd_close_ops_t *ops, const sd_close_mount_t *original, int mount_fd, int restore);
int sd_close_worker_start(const sd_close_mount_t *original, int mount_fd, int restore);
int sd_close_worker_dispatch(int argc, char **argv, int *status, int (*usb_busy)(void));
/* Exclusive boot-scoped hold, written before the worker can touch the mount. */
int sd_close_hold_present(void);
int sd_close_hold_take(void);
int sd_close_hold_drop(void);

#endif
