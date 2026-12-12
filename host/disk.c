#include <fcntl.h>
#include <errno.h>
#include "../core/machine.h"
#include "disk.h"

#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <stdlib.h>
#include <unistd.h>

#define DISK_IO_CHUNK (128u << 20)

int hv_disk_open(HvDisk *d, const char *path, uint64_t offset, int readonly) {
    d->wfd = -1;
    d->fd = open(path, readonly ? O_RDONLY : O_RDWR);
    if (d->fd < 0) return -1;
    struct stat st;
    if (fstat(d->fd, &st) != 0 || (uint64_t)st.st_size < offset) {
        close(d->fd);
        d->fd = -1;
        return -1;
    }
    d->offset = offset;
    d->size = (uint64_t)st.st_size - offset;
    d->readonly = readonly;
    /* HV_WRITE_CACHE=0: writes skip the host's cache (F_NOCACHE), so a long run of them cannot pile up
       gigabytes of dirty pages; reads stay cached, and the kernel keeps the two coherent. Off by default:
       on the Mac bench big writes took 2-3x as long that way (2 GB + sync 4-6 s -> 9-17 s) and everyday
       work was no faster. The phone's installer turns it on for the restore, which writes ~15 GB at once. */
    const char *wc = getenv("HV_WRITE_CACHE");
    if (!readonly && wc && !atoi(wc)) {
        d->wfd = open(path, O_RDWR);
        if (d->wfd >= 0 && fcntl(d->wfd, F_NOCACHE, 1) == -1) {
            close(d->wfd);
            d->wfd = -1;
        }
    }
    return 0;
}

void hv_disk_close(HvDisk *d) {
    if (d->fd >= 0) close(d->fd);
    if (d->wfd >= 0) close(d->wfd);
    d->fd = d->wfd = -1;
}

int hv_disk_read(HvDisk *d, uint64_t off, void *buf, uint64_t len) {
    if (off > d->size || len > d->size - off) return -1;
    uint8_t *p = buf;
    while (len) {
        size_t count = len > DISK_IO_CHUNK ? DISK_IO_CHUNK : (size_t)len;
        ssize_t n = pread(d->fd, p, count, (off_t)(d->offset + off));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        off += (uint64_t)n;
        len -= (uint64_t)n;
    }
    return 0;
}

int hv_disk_write(HvDisk *d, uint64_t off, const void *buf, uint64_t len) {
    if (d->readonly || off > d->size || len > d->size - off) return -1;
    const uint8_t *p = buf;
    while (len) {
        size_t count = len > DISK_IO_CHUNK ? DISK_IO_CHUNK : (size_t)len;
        ssize_t n = pwrite(d->wfd >= 0 ? d->wfd : d->fd, p, count, (off_t)(d->offset + off));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        off += (uint64_t)n;
        len -= (uint64_t)n;
    }
    return 0;
}

static int disk_rwv(int fd, uint64_t file_off, const struct iovec *iov, int iovcnt, uint64_t len, int is_write) {
    if (len == 0 || iovcnt <= 0) return 0;
    if (iovcnt > 128) {
        for (int i = 0; i < iovcnt && len; i++) {
            uint64_t chunk = (uint64_t)iov[i].iov_len < len ? (uint64_t)iov[i].iov_len : len;
            uint8_t *p = (uint8_t *)iov[i].iov_base;
            uint64_t rem = chunk;
            while (rem) {
                size_t count = rem > DISK_IO_CHUNK ? DISK_IO_CHUNK : (size_t)rem;
                ssize_t n = is_write ? pwrite(fd, p, count, (off_t)file_off) : pread(fd, p, count, (off_t)file_off);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return -1;
                p += n;
                file_off += (uint64_t)n;
                rem -= (uint64_t)n;
                len -= (uint64_t)n;
            }
        }
        return len == 0 ? 0 : -1;
    }
    struct iovec cur[128];
    for (int i = 0; i < iovcnt; i++) cur[i] = iov[i];
    int idx = 0;
    uint64_t left = len;
    while (left > 0 && idx < iovcnt) {
        if (cur[idx].iov_len == 0) {
            idx++;
            continue;
        }
        int cnt = iovcnt - idx;
#ifdef IOV_MAX
        if (cnt > IOV_MAX) cnt = IOV_MAX;
#endif
        ssize_t n = is_write ? pwritev(fd, &cur[idx], cnt, (off_t)file_off)
                             : preadv(fd, &cur[idx], cnt, (off_t)file_off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        uint64_t done = (uint64_t)n;
        file_off += done;
        left = done >= left ? 0 : left - done;
        while (done > 0 && idx < iovcnt) {
            if (cur[idx].iov_len <= done) {
                done -= cur[idx].iov_len;
                idx++;
            } else {
                cur[idx].iov_base = (uint8_t *)cur[idx].iov_base + done;
                cur[idx].iov_len -= (size_t)done;
                done = 0;
            }
        }
    }
    return left == 0 ? 0 : -1;
}

int hv_disk_readv(HvDisk *d, uint64_t off, const struct iovec *iov, int iovcnt, uint64_t len) {
    if (off > d->size || len > d->size - off) return -1;
    if (iovcnt == 1) return hv_disk_read(d, off, iov[0].iov_base, len);
    return disk_rwv(d->fd, d->offset + off, iov, iovcnt, len, 0);
}

int hv_disk_writev(HvDisk *d, uint64_t off, const struct iovec *iov, int iovcnt, uint64_t len) {
    if (d->readonly || off > d->size || len > d->size - off) return -1;
    if (iovcnt == 1) return hv_disk_write(d, off, iov[0].iov_base, len);
    return disk_rwv(d->wfd >= 0 ? d->wfd : d->fd, d->offset + off, iov, iovcnt, len, 1);
}

/* HV_FLUSH: 0 fsync; 1 nothing here, what was written is safe in the host's cache as long as the
   host runs; 2 fcntl(F_BARRIERFSYNC). */
int hv_disk_flush(HvDisk *d) {
    if (d->readonly) return 0;
    switch (hv_knob[HV_K_FLUSH]) {
    case 1: return 0;
    case 2: return fcntl(d->fd, F_BARRIERFSYNC) == -1 ? -1 : 0;
    default: return fsync(d->fd);
    }
}
