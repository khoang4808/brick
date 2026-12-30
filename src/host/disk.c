/*
 * Brick - Host Disk Image Backing Store (CD-ROM ISO & SATA/IDE HDD).
 */

#include "brick_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool brick_disk_create_raw(const char *path, uint64_t size_mb, char *err, size_t err_cap) {
    if (!path || path[0] == '\0' || size_mb == 0ULL) {
        if (err && err_cap > 0u) {
            snprintf(err, err_cap, "invalid disk path or size");
        }
        return false;
    }
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        if (err && err_cap > 0u) {
            snprintf(err, err_cap, "create('%s') failed: %s", path, strerror(errno));
        }
        return false;
    }
    off_t bytes = (off_t)(size_mb << 20);
    if (ftruncate(fd, bytes) != 0) {
        if (err && err_cap > 0u) {
            snprintf(err, err_cap, "ftruncate('%s', %llu MiB) failed: %s",
                     path, (unsigned long long)size_mb, strerror(errno));
        }
        close(fd);
        unlink(path);
        return false;
    }
    close(fd);
    return true;
}

bool brick_disk_open(brick_disk_t *d, const char *path, bool writable,
                     char *err, size_t err_cap) {
    memset(d, 0, sizeof(*d));
    d->fd = -1;

    if (!path || path[0] == '\0') {
        return true; /* Unattached drive */
    }

    int flags = writable ? O_RDWR : O_RDONLY;
    int fd = open(path, flags);
    if (fd < 0) {
        if (err && err_cap > 0u) {
            snprintf(err, err_cap, "open('%s') failed: %s", path, strerror(errno));
        }
        return false;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        if (err && err_cap > 0u) {
            snprintf(err, err_cap, "fstat('%s') failed: %s", path, strerror(errno));
        }
        close(fd);
        return false;
    }

    d->fd       = fd;
    d->size     = (uint64_t)st.st_size;
    d->writable = writable;
    return true;
}

void brick_disk_close(brick_disk_t *d) {
    if (!d || d->fd < 0) {
        return;
    }
    if (d->writable) {
        fsync(d->fd);
    }
    close(d->fd);
    d->fd       = -1;
    d->size     = 0ULL;
    d->writable = false;
}

uint64_t brick_disk_size(const brick_disk_t *d) {
    if (!d || d->fd < 0) {
        return 0ULL;
    }
    return d->size;
}

bool brick_disk_read(const brick_disk_t *d, uint64_t off, uint32_t len, void *dst) {
    if (!d || d->fd < 0 || !dst) {
        return false;
    }
    if (off >= d->size) {
        memset(dst, 0, len);
        return true;
    }

    uint64_t avail = d->size - off;
    uint32_t to_read = (avail < (uint64_t)len) ? (uint32_t)avail : len;
    uint8_t *p = (uint8_t *)dst;
    uint32_t done = 0u;

    while (done < to_read) {
        ssize_t n = pread(d->fd, p + done, to_read - done, (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            break;
        }
        done += (uint32_t)n;
    }
    if (done < len) {
        memset(p + done, 0, len - done);
    }
    return true;
}

bool brick_disk_write(const brick_disk_t *d, uint64_t off, uint32_t len, const void *src) {
    if (!d || d->fd < 0 || !d->writable || !src) {
        return false;
    }
    if (off + (uint64_t)len > d->size) {
        return false;
    }

    const uint8_t *p = (const uint8_t *)src;
    uint32_t done = 0u;
    while (done < len) {
        ssize_t n = pwrite(d->fd, p + done, len - done, (off_t)(off + done));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        done += (uint32_t)n;
    }
    return true;
}
